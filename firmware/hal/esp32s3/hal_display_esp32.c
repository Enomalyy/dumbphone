/*
 * hal_display_esp32.c — the S3 display backend (hal/hal_display.h).
 *
 * Panel: the Waveshare ESP32-S3-Touch-LCD-3.5 — a 320x480 ST7796S over 4-wire
 * SPI, BGR, inversion on, reset behind a TCA9554 expander. IDF core carries no
 * ST7796 driver we use, so this backend drives the controller through esp_lcd's
 * panel-IO layer directly: window commands (CASET/RASET) plus one color
 * transaction per region. That is exactly the contract hal_display.h defines —
 * LVGL hands a dirty rectangle, the backend sends only that window — so the
 * region path is the real path here, not a full-frame fallback.
 *
 * Three buffers:
 *   - the port's 48-line internal DMA draw buffer (ui_port_esp32.c), which
 *     LVGL renders into;
 *   - this backend's own shadow panel (PSRAM, 320 x 480 x 2 = 307,200 B),
 *     the readback source for hal_display_framebuffer() — the DMA no longer
 *     reads from it;
 *   - a fixed 15,360 B internal DMA bounce buffer (s_dma_bounce), which the
 *     SPI layer actually reads: every blit copies its region out of the
 *     shadow into 24-row strips of this buffer and queues one window + one
 *     tx_color per strip (psram_dma_direct is off).
 * The region is copied (and byte-swapped: the controller takes RGB565 MSB-first
 * while LVGL's buffer is native-endian) into the shadow before the transaction
 * is queued, so LVGL is free to overwrite its buffer immediately. The shadow
 * is NOT free to be overwritten before the previous transfer has finished,
 * which was a real race once: the copy happens before the CASET command, so a
 * queued tx_color can still be reading the bytes the next blit is rewriting.
 * `tx_done` (an on_color_trans_done callback) now closes that window: a blit
 * takes the token before it touches the shadow and the ISR gives it back.
 *
 * Partial rectangles are sent as contiguous runs (issue #35 item 1): a
 * full-width band in one transaction, a narrow rectangle one row at a time —
 * hal_gram.h holds that arithmetic and the host tests prove it, because
 * `w*h*2` bytes starting at `(y*width + x)` is only the rectangle when w is
 * the full width.
 *
 * What is NOT proven here: everything on the wire. Issue #17 puts flush
 * throughput, PSRAM bandwidth and panel timing out of scope; this file has
 * compiled and never run on the board. The pins, the clock, the init table, the
 * BGR order, the inversion and the expander reset are transcribed from the
 * vendor BSP at github.com/waveshareteam/ESP32-S3-Touch-LCD-3.5 @ c7dc9f78
 * (examples/factory/components/esp32_s3_touch_lcd_3_5/esp32_s3_touch_lcd_3_5.cpp,
 * components/esp_lcd_st7796/esp_lcd_st7796.c, include/bsp/esp32_s3_touch_lcd_3_5.h)
 * and are catalogued, with the conflicts between the vendor's own examples, in
 * dumbphone/docs/board-bringup.md. The panel reset is not a GPIO: it is TCA9554
 * P1, pulsed in dp_board_esp32.c before the first SPI byte. The one thing that
 * cannot be settled from source is orientation — MADCTL 0x48 is the vendor's
 * panel-level end state, and DP_MADCTL_FINAL is the single constant to change if
 * the first frame on glass is mirrored.
 */

#include <stdlib.h>
#include <string.h>

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_io_spi.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"      /* vTaskDelay for the vendor command delays */

#include "dp_board_esp32.h"     /* I2C0 + TCA9554 panel reset (shared with input) */
#include "dp_delay.h"           /* B3: tick-safe vTaskDelay wrapper          */
#include "hal/hal_display.h"
#include "hal/hal_gram.h"
#include "model/dp_mem_budget.h" /* internal-SRAM accounting for s_dma_bounce (audit B1) */

static const char *TAG = "dp-display";

/* Module map — Waveshare ESP32-S3-Touch-LCD-3.5, from the vendor BSP's board
 * header (include/bsp/esp32_s3_touch_lcd_3_5.h). -1 = not driven from a GPIO. */
#define DP_SPI_HOST    SPI2_HOST
#define DP_PIN_CLK     5
#define DP_PIN_MOSI    1
/* The factory BSP sets miso_io_num = -1; the Arduino demos wire GPIO2. Nothing
 * on the panel drives it, so keeping 2 matches the two-wire-plus-DC reality the
 * demos document and costs nothing. */
#define DP_PIN_MISO    2
/* No GPIO chip-select on this module: the panel is the only device on the bus
 * and the schematic pulls LCD_CS to GND through R16 (10k). -1 keeps the LCD IO
 * layer from toggling an unverified pin. #41 B5 — it was 14, a placeholder
 * nobody had measured. */
#define DP_PIN_CS      (-1)
#define DP_PIN_DC      3
#define DP_PIN_BL      6       /* LEDC PWM -> S8050 base resistor (R8, 1k) */

/* #41 B5: the panel IO must not claim a chip-select GPIO until the Waveshare
 * schematic (or the TCA9554 wiring) is in hand. Re-enabling it means editing
 * this line, which makes the decision visible in review. The schematic has now
 * been read and confirms the tied-low CS. */
_Static_assert(DP_PIN_CS < 0, "DP_PIN_CS: no verified CS GPIO on this module");

#define DP_PANEL_W     320
#define DP_PANEL_H     480
#define DP_BYTES_PP    2       /* RGB565 */
#define DP_SHADOW_ALIGN 64     /* cache line: the SPI DMA reads this buffer */

/* SPI clock: the vendor BSP's CONFIG_BSP_LCD_SPI_CLOCK_HZ default (80 MHz,
 * Kconfig range 10-80 MHz); the older example hard-codes the same number.
 * This is the vendor's number, not a measured one for our path: we DMA from a
 * fixed internal bounce buffer, and sdkconfig runs PSRAM at 80 MHz, so SPI2
 * DMA reads internal SRAM — immune to SPI flash/PSRAM cache stalls
 * (docs/board-bringup.md §12). */
#define DP_SPI_CLOCK_HZ 80000000

/* MADCTL bytes. 0x08 = BGR, which is how the vendor configures the panel
 * (include/bsp/display.h: LCD_RGB_ELEMENT_ORDER_BGR). 0x48 = BGR | MX, the
 * vendor's final state once esp_lcd_panel_mirror(true, false) has run after the
 * init table; swap_xy(false) leaves MV clear. */
#define DP_MADCTL_BGR       0x08
#define DP_MADCTL_FINAL     0x48

static esp_lcd_panel_io_handle_t panel_io;
static uint8_t *shadow;                     /* backend-owned, DMA source */
static size_t   shadow_len;
static int      shadow_w, shadow_h;
static bool     ready;
static uint8_t  bl_percent = 100;           /* last duty handed to LEDC */
static SemaphoreHandle_t tx_done;           /* one transfer at a time */

/* Fixed internal DMA bounce buffer (320 x 24 x 2 = 15,360 B). Every blit
 * chunk is copied here and sent through the DMA: with psram_dma_direct off,
 * the SPI layer cannot read from PSRAM directly. The 307,200 B shadow stays
 * in PSRAM for readback (hal_display_framebuffer) only. */
#define DMA_BOUNCE_BUF_BYTES (320 * 24 * 2)
static uint8_t *s_dma_bounce;

static void shadow_put(int x, int y, int w, int h, const uint8_t *px)
{
    /* The stride-aware, byte-swapping copy lives in hal_gram.c so the host
     * tests can check it (issue #35 item 1). */
    dp_gram_put(shadow, shadow_w, shadow_h, x, y, w, h, px);
}

/* The SPI transfer finished: the shadow is ours again. */
static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(tx_done, &woken);
    return woken == pdTRUE;
}

/* One command of the ST7796S power-on sequence. The vendor's driver is
 * table-driven too (st7796_lcd_init_cmd_t), so the numbers below are copied
 * line for line rather than folded into hand-written calls. */
typedef struct {
    uint8_t  cmd;
    uint8_t  len;       /* parameter bytes; 0 = none */
    uint16_t delay_ms;  /* wait AFTER the command, as the vendor does */
    uint8_t  data[16];
} dp_lcd_cmd_t;

/* The exact stream esp_lcd_panel_reset() + esp_lcd_panel_init() + the vendor
 * init table + invert/mirror produce on the stock firmware, in that order.
 * Sources: esp_lcd_st7796.c panel_st7796_reset/init/invert_color/mirror and
 * esp32_s3_touch_lcd_3_5.cpp bsp_display_new(). board-bringup.md §5 has the
 * same table with prose. Two quirks worth keeping: SLPOUT, INVON and DISPON are
 * each issued twice by the vendor (table + explicit call) — harmless, and the
 * shipped firmware does it; and COLMOD ends as 0x05, not the driver's 0x55. */
static const dp_lcd_cmd_t dp_panel_init[] = {
    /* panel_st7796_reset(): with no reset GPIO the driver's software-reset
     * branch runs — SWRESET, then 20 ms. */
    { .cmd = 0x01, .len = 0, .delay_ms = 20 },
    /* panel_st7796_init(): sleep out, MADCTL = BGR, COLMOD = RGB565. */
    { .cmd = 0x11, .len = 0, .delay_ms = 100 },
    { .cmd = 0x36, .len = 1, .data = { DP_MADCTL_BGR } },
    { .cmd = 0x3A, .len = 1, .data = { 0x55 } },
    /* vendor_specific_init_default[] — verbatim, in order. */
    { .cmd = 0x11, .len = 0, .delay_ms = 120 },
    { .cmd = 0x3A, .len = 1, .data = { 0x05 } },
    { .cmd = 0xF0, .len = 1, .data = { 0xC3 } },
    { .cmd = 0xF0, .len = 1, .data = { 0x96 } },
    { .cmd = 0xB4, .len = 1, .data = { 0x01 } },
    { .cmd = 0xB7, .len = 1, .data = { 0xC6 } },
    { .cmd = 0xC0, .len = 2, .data = { 0x80, 0x45 } },
    { .cmd = 0xC1, .len = 1, .data = { 0x13 } },
    { .cmd = 0xC2, .len = 1, .data = { 0xA7 } },
    { .cmd = 0xC5, .len = 1, .data = { 0x0A } },
    { .cmd = 0xE8, .len = 8, .data = { 0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33 } },
    { .cmd = 0xE0, .len = 14, .data = { 0xD0, 0x08, 0x0F, 0x06, 0x06, 0x33,
                                       0x30, 0x33, 0x47, 0x17, 0x13, 0x13, 0x2B, 0x31 } },
    { .cmd = 0xE1, .len = 14, .data = { 0xD0, 0x0A, 0x11, 0x0B, 0x09, 0x07,
                                       0x2F, 0x33, 0x47, 0x38, 0x15, 0x16, 0x2C, 0x32 } },
    { .cmd = 0xF0, .len = 1, .data = { 0x3C } },
    { .cmd = 0xF0, .len = 1, .data = { 0x69 }, .delay_ms = 120 },
    { .cmd = 0x21, .len = 0 },   /* INVON — the panel is inverted */
    { .cmd = 0x29, .len = 0 },   /* DISPON */
    /* esp_lcd_panel_mirror(true, false) after init: BGR | MX. */
    { .cmd = 0x36, .len = 1, .data = { DP_MADCTL_FINAL } },
};

static uint32_t s_perf_flush_us;
static uint32_t s_perf_flush_cnt;
static uint32_t s_perf_flush_px;

void dp_display_perf_take(uint32_t *us, uint32_t *cnt, uint32_t *px)
{
    if (us)  *us  = s_perf_flush_us;
    if (cnt) *cnt = s_perf_flush_cnt;
    if (px)  *px  = s_perf_flush_px;
    s_perf_flush_us = 0;
    s_perf_flush_cnt = 0;
    s_perf_flush_px = 0;
}

static esp_err_t send_window(int x, int y, int w, int h)
{
    int x2 = x + w - 1, y2 = y + h - 1;
    const uint8_t case_param[4] = { (uint8_t)(x >> 8), (uint8_t)(x & 0xFF),
                                    (uint8_t)(x2 >> 8), (uint8_t)(x2 & 0xFF) };
    const uint8_t raset_param[4] = { (uint8_t)(y >> 8), (uint8_t)(y & 0xFF),
                                     (uint8_t)(y2 >> 8), (uint8_t)(y2 & 0xFF) };
    esp_err_t err = esp_lcd_panel_io_tx_param(panel_io, LCD_CMD_CASET, case_param, sizeof case_param);
    if (err) return err;
    return esp_lcd_panel_io_tx_param(panel_io, LCD_CMD_RASET, raset_param, sizeof raset_param);
}

/* Backlight: LEDC 10-bit at 5 kHz on GPIO6, the vendor's numbers (factory
 * bsp_display_brightness_init: timer 1 / channel 1 because the camera XCLK owns
 * timer 0 / channel 0; timer 0 / channel 0 in the older 02_lvgl_example). We
 * have no camera, so the older pair is free and chosen here — one place to
 * change if a camera ever lands. GPIO6 drives an S8050 through a 1 k base
 * resistor, so higher duty is brighter (active-high).
 *
 * Called BEFORE the expander reset pulse: the vendor drives BL low first so the
 * panel is dark while its GRAM comes up ("Drive BL low before LCD reset",
 * esp32_s3_touch_lcd_3_5.cpp). The duty is 0 until hal_display_init() finishes,
 * then the existing contract (lamp at full, app_main overrides from settings) is
 * kept — the vendor's "off until the first frame" hold is documented as an open
 * item in docs/board-bringup.md §12, not implemented. */
static int backlight_init(void)
{
    ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num       = LEDC_TIMER_0,
        .freq_hz         = 5000,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&timer) != ESP_OK) return -1;

    ledc_channel_config_t ch = {
        .gpio_num   = DP_PIN_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = LEDC_CHANNEL_0,
        .timer_sel  = LEDC_TIMER_0,
        .duty       = 0,          /* raised to full by hal_display_init once
                                     the panel is awake (issue #35 item 2) */
    };
    return ledc_channel_config(&ch) == ESP_OK ? 0 : -1;
}

int hal_display_init(void)
{
    if (ready) return 0;

    shadow_w = DP_PANEL_W;
    shadow_h = DP_PANEL_H;
    shadow_len = (size_t)shadow_w * shadow_h * DP_BYTES_PP;

    /* The DMA reads from the shadow, so it must be in PSRAM: a full-frame
     * panel image does not fit in internal RAM. Cache-line aligned so a
     * partial write does not force the cache to read-modify-write a line the
     * DMA is about to send (issue #35 item 1). */
    shadow = heap_caps_aligned_alloc(DP_SHADOW_ALIGN, shadow_len, MALLOC_CAP_SPIRAM);
    if (!shadow) {
        ESP_LOGE(TAG, "no PSRAM for the shadow panel (%zu bytes)", shadow_len);
        return -1;
    }
    memset(shadow, 0, shadow_len);

    if (!s_dma_bounce) {
        s_dma_bounce = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_UI, DMA_BOUNCE_BUF_BYTES);
        if (!s_dma_bounce) {
            ESP_LOGE(TAG, "no internal DMA RAM for the bounce buffer (%zu bytes)",
                     (size_t)DMA_BOUNCE_BUF_BYTES);
            return -1;
        }
    }

    tx_done = xSemaphoreCreateBinary();
    if (!tx_done) {
        ESP_LOGE(TAG, "no semaphore for the transfer token");
        return -1;
    }
    xSemaphoreGive(tx_done);   /* the first blit may start immediately */

    /* Backlight to 0 duty, then release the panel from reset through the
     * expander: LCD_RST is TCA9554 P1, not a GPIO, and it also resets the
     * FT6336. No expander (QEMU, unpopulated board) means no panel is
     * connected at all — the SPI path below would block forever in the
     * vendor stream with no device to answer, so it is skipped entirely.
     * The image still boots headless: ready stays false and the blits no-op. */
    if (backlight_init() != 0) ESP_LOGW(TAG, "backlight pwm failed");
    if (dp_board_expander_reset_panel() != 0) {
        ESP_LOGW(TAG, "panel reset not pulsed (no TCA9554) — no panel connected, "
                    "skipping the SPI path; booting headless");
        return 0;
    }

    /* #41 B5: an omitted designated initializer is ZERO, and IDF treats a
     * quadwp/quadhd pin >= 0 as "use it" — so the four-line struct below
     * silently configured GPIO 0 (the BOOT strapping button) as WP/HD and
     * flagged the bus quad-capable. Every unused line is -1 out loud. */
    spi_bus_config_t bus = {
        .mosi_io_num     = DP_PIN_MOSI,
        .miso_io_num     = DP_PIN_MISO,
        .sclk_io_num     = DP_PIN_CLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .data4_io_num    = -1,
        .data5_io_num    = -1,
        .data6_io_num    = -1,
        .data7_io_num    = -1,
        .max_transfer_sz = 320 * 48 * DP_BYTES_PP,
    };
    /* IDF 5.5's third argument is the DMA channel selector, not a memory type. */
    if (spi_bus_initialize(DP_SPI_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi bus %d failed", (int)DP_SPI_HOST);
        return -1;
    }

    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num       = DP_PIN_CS,
        .dc_gpio_num       = DP_PIN_DC,
        .spi_mode          = 0,
        .pclk_hz           = DP_SPI_CLOCK_HZ,
        .trans_queue_depth = 4,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
    };
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)DP_SPI_HOST, &io_config, &panel_io) != ESP_OK) {
        ESP_LOGE(TAG, "panel io failed");
        return -1;
    }

    esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = on_color_trans_done,
    };
    if (esp_lcd_panel_io_register_event_callbacks(panel_io, &cbs, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "panel io callbacks failed");
        return -1;
    }

    /* The vendor's power-on stream, in order (doc §5): SWRESET, SLPOUT,
     * MADCTL=BGR, COLMOD, the 17-entry vendor table, INVON, DISPON, and the
     * final MADCTL=BGR|MX. Delays are the table's own, applied with vTaskDelay
     * exactly as esp_lcd_st7796.c does. A failed command is logged and the
     * stream continues: at bring-up a partial panel beats no boot. */
    for (size_t i = 0; i < sizeof dp_panel_init / sizeof dp_panel_init[0]; i++) {
        const dp_lcd_cmd_t *c = &dp_panel_init[i];
        esp_err_t err = esp_lcd_panel_io_tx_param(panel_io, c->cmd,
                                                  c->len ? c->data : NULL, c->len);
        if (err) {
            ESP_LOGW(TAG, "ST7796 cmd 0x%02X failed (%s)", c->cmd, esp_err_to_name(err));
        }
        if (c->delay_ms) DP_TASK_DELAY_MS(c->delay_ms);   /* B3: tick-safe */
    }

    /* The lamp comes up at full duty instead of never (issue #35 item 2).
     * #21 stores the user's choice and calls hal_display_set_backlight() once
     * settings are loaded — this default is what keeps a boot without that
     * call from leaving the panel dark. `ready` first: the setter refuses to
     * touch LEDC before the backend is usable. */
    ready = true;
    if (hal_display_set_backlight(100) != 0) {
        ESP_LOGW(TAG, "backlight stayed dark");
    }
    return 0;
}

void hal_display_info(hal_display_info_t *out)
{
    if (!out) return;
    out->width  = (uint16_t)shadow_w;
    out->height = (uint16_t)shadow_h;
    out->bpp    = DP_BYTES_PP * 8;
}

int hal_display_blit_area(const void *pixels, uint16_t x, uint16_t y,
                          uint16_t w, uint16_t h)
{
    if (!ready || !pixels || !tx_done || !shadow) return -1;
    if (w == 0 || h == 0) return -1;
    if ((int)x + (int)w > shadow_w || (int)y + (int)h > shadow_h) return -1;

    /* Wait for the previous transfer: the copy below rewrites bytes that
     * transfer may still be reading (issue #35 item 1). */
    if (xSemaphoreTake(tx_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "panel transfer did not finish in 1 s");
        return -1;
    }

    /* Fast path: LVGL's double-buffered draw_buf/draw_buf2 live in internal
     * DMA-capable SRAM (ui_port_esp32.c). We already took `tx_done` above
     * (waiting for the PREVIOUS band's DMA, which overlapped with CPU render).
     * Byte-swap in place, kick off SPI DMA, and return immediately — the
     * on_color_trans_done ISR releases `tx_done` while LVGL renders the next
     * band into the other buffer in parallel! */
    size_t total_px = (size_t)w * (size_t)h;
    size_t total_bytes = total_px * DP_BYTES_PP;
    int64_t perf_t0 = esp_timer_get_time();
    if (esp_ptr_dma_capable(pixels) && total_bytes <= 320 * 48 * DP_BYTES_PP) {
        uint16_t *p16 = (uint16_t *)(uintptr_t)pixels;
        for (size_t i = 0; i < total_px; i++) {
            uint16_t v = p16[i];
            p16[i] = (uint16_t)((v >> 8) | (v << 8));
        }
        esp_err_t err = send_window((int)x, (int)y, (int)w, (uint16_t)h);
        if (err == ESP_OK) {
            err = esp_lcd_panel_io_tx_color(panel_io, LCD_CMD_RAMWR, p16, total_bytes);
        }
        if (err != ESP_OK) {
            xSemaphoreGive(tx_done);
            return -1;
        }
        /* Async DMA in flight: ISR gives tx_done when complete. */
        s_perf_flush_us  += (uint32_t)(esp_timer_get_time() - perf_t0);
        s_perf_flush_cnt += 1;
        s_perf_flush_px  += (uint32_t)total_px;
        return 0;
    }

    /* Fallback path (non-DMA / PSRAM caller or full-frame blit): copy through
     * shadow + 24-row internal bounce buffer. */
    shadow_put((int)x, (int)y, (int)w, (int)h, (const uint8_t *)pixels);

    /* Strip the region into 24-row chunks (320 x 24 x 2 = 15,360 B, the
     * fixed internal bounce buffer). Each strip is copied out of the shadow
     * and sent as its own window + color transaction, so the SPI layer never
     * touches PSRAM. The next blit cannot rewrite the shadow until every
     * strip has been acknowledged. */
    for (int strip_y = (int)y; strip_y < (int)y + (int)h; strip_y += 24) {
        int strip_h = (int)h - (strip_y - (int)y);
        if (strip_h > 24) strip_h = 24;
        size_t strip_len = (size_t)w * (size_t)strip_h * DP_BYTES_PP;
        /* The source is the (already byteswapped) shadow. A full-width band
         * is one contiguous run; a narrow strip is strided and copied row by
         * row into the compact bounce buffer — the exact rectangle the
         * controller wants (issue #35 item 1). */
        const uint8_t *run = shadow + dp_gram_offset(shadow_w, (int)x, strip_y);
        if (dp_gram_is_contiguous(shadow_w, (int)w)) {
            memcpy(s_dma_bounce, run, strip_len);
        } else {
            for (int row = 0; row < strip_h; row++) {
                memcpy(s_dma_bounce + (size_t)row * (size_t)w * DP_BYTES_PP,
                       run + (size_t)row * (size_t)shadow_w * DP_BYTES_PP,
                       (size_t)w * DP_BYTES_PP);
            }
        }

        esp_err_t err = send_window((int)x, strip_y, (int)w, (uint16_t)strip_h);
        if (err == ESP_OK) {
            err = esp_lcd_panel_io_tx_color(panel_io, LCD_CMD_RAMWR, s_dma_bounce, strip_len);
        }
        if (err != ESP_OK) {
            /* Nothing (or only part) was queued for this strip: hand the
             * token back so the next blit is not blocked until the 1 s
             * timeout. */
            xSemaphoreGive(tx_done);
            return -1;
        }
        /* Wait for this strip to finish before the next one: the token is
         * the blit's per-transfer handshake. */
        if (xSemaphoreTake(tx_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGW(TAG, "panel strip %d transfer did not finish in 1 s", strip_y);
            xSemaphoreGive(tx_done);
            return -1;
        }
    }
    /* Restore the 1-token invariant: the next blit takes this at its head. */
    xSemaphoreGive(tx_done);
    return 0;
}

int hal_display_blit(const void *pixels, size_t len_bytes)
{
    if (len_bytes != shadow_len) return -1;
    return hal_display_blit_area(pixels, 0, 0, (uint16_t)shadow_w, (uint16_t)shadow_h);
}

int hal_display_set_backlight(uint8_t percent)
{
    if (!ready) return -1;
    if (percent > 100) percent = 100;
    uint32_t duty = ((1u << 10) - 1) * percent / 100;
    if (ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (int)duty) != ESP_OK ||
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) != ESP_OK) {
        return -1;
    }
    bl_percent = percent;
    return 0;
}

uint8_t hal_display_get_backlight(void)
{
    return bl_percent;
}

const void *hal_display_framebuffer(void)
{
    return shadow;
}

int hal_display_flush_wait(void)
{
    /* The blit path is synchronous per strip (tx_done is the per-transfer
     * handshake), so between blits nothing is in flight; this still waits
     * out whatever the last flush left queued before an exclusive-mode app
     * takes the panel (F4: "drain in-flight SPI2 DMA"). */
    if (!ready) return 0;
    if (xSemaphoreTake(tx_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "panel drain did not finish in 1 s");
        return -1;
    }
    /* Restore the 1-token invariant: the next blit takes this at its head. */
    xSemaphoreGive(tx_done);
    return 0;
}
