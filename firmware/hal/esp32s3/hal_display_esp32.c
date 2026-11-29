/*
 * hal_display_esp32.c — the S3 display backend (hal/hal_display.h).
 *
 * Panel: the 3.5" module of Prototype #1 — ST7796U + GT911 over 4-wire SPI
 * (datasheets/HP35001-DCT-3.5in-IPS-cap-touch-datasheet.pdf). IDF core carries
 * no vendor driver for ST7796U, so this backend drives the controller through
 * esp_lcd's panel-IO layer directly: window commands (CASET/RASET) plus one
 * color transaction per region. That is exactly the contract hal_display.h
 * defines — LVGL hands a dirty rectangle, the backend sends only that window —
 * so the region path is the real path here, not a full-frame fallback.
 *
 * Two buffers, both in PSRAM:
 *   - the draw buffer the port allocates (ui_port_esp32.c), which LVGL renders
 *     into and may reuse as soon as the flush returns;
 *   - this backend's own shadow panel, which is what the DMA reads.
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
 * What is NOT proven here: nothing. Issue #17 puts flush throughput, PSRAM
 * bandwidth and panel timing out of scope; this file has compiled and never
 * run. The pin table is the Waveshare ESP32-S3-Touch-LCD-3.5 module's published
 * LVGL support map (SCK 5, MOSI 1, MISO 2, DC 3, backlight 6, I2C 7/8). Its CS
 * is not on a GPIO and its reset sits behind a TCA9554 expander, so there is no
 * GPIO reset to drive here: the init below is only the unambiguous subset —
 * Sleep Out, COLMOD = RGB565, Display On. The ST7796U vendor power table and the
 * verified pin map land with the board bring-up.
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
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "rom/ets_sys.h"   /* esp_rom_delay_us */

#include "hal/hal_display.h"
#include "hal/hal_gram.h"

static const char *TAG = "dp-display";

/* Module map — see the header note. -1 = not driven from a GPIO. */
#define DP_SPI_HOST    SPI2_HOST
#define DP_PIN_CLK     5
#define DP_PIN_MOSI    1
#define DP_PIN_MISO    2
/* No GPIO chip-select on this module (the panel is the only device on the
 * bus and its CS is tied low): -1 keeps the LCD IO layer from toggling an
 * unverified pin. #41 B5 — it was 14, a placeholder nobody had measured. */
#define DP_PIN_CS      (-1)
#define DP_PIN_DC      3
#define DP_PIN_BL      6

/* #41 B5: the panel IO must not claim a chip-select GPIO until the Waveshare
 * schematic (or the TCA9554 wiring) is in hand. Re-enabling it means editing
 * this line, which makes the decision visible in review. */
_Static_assert(DP_PIN_CS < 0, "DP_PIN_CS: no verified CS GPIO on this module");

#define DP_PANEL_W     320
#define DP_PANEL_H     480
#define DP_BYTES_PP    2       /* RGB565 */
#define DP_SHADOW_ALIGN 64     /* cache line: the SPI DMA reads this buffer */
#define DP_SLPOUT_DELAY_MS 120 /* ST7796U wakeup after Sleep Out */

static esp_lcd_panel_io_handle_t panel_io;
static uint8_t *shadow;                     /* backend-owned, DMA source */
static size_t   shadow_len;
static int      shadow_w, shadow_h;
static bool     ready;
static uint8_t  bl_percent = 100;           /* last duty handed to LEDC */
static SemaphoreHandle_t tx_done;           /* one transfer at a time */

/* Compact staging for a rectangle that is not full-width: the DMA can only
 * send one contiguous run per transaction, so a narrow rectangle is copied
 * here first (issue #35 item 1). Grown to the largest narrow rectangle seen —
 * at most one panel, when w == shadow_w - 1. */
static uint8_t *staging;
static size_t   staging_len;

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

    tx_done = xSemaphoreCreateBinary();
    if (!tx_done) {
        ESP_LOGE(TAG, "no semaphore for the transfer token");
        return -1;
    }
    xSemaphoreGive(tx_done);   /* the first blit may start immediately */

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
        .max_transfer_sz = (int)shadow_len,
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
        .pclk_hz           = 40000000,
        .trans_queue_depth = 4,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
        .flags.psram_dma_direct = 1,   /* the shadow lives in PSRAM */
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

    /* Unambiguous subset only — see the header note about the vendor table.
     * Sleep Out needs the ST7796U's ~120 ms before the next command; sending
     * COLMOD/DISPON into the wakeup window was issue #35 item 2. */
    static const uint8_t colmod_rgb565[1] = { 0x55 };
    esp_err_t err = esp_lcd_panel_io_tx_param(panel_io, LCD_CMD_SLPOUT, NULL, 0);
    if (err) ESP_LOGW(TAG, "SLPOUT failed (%s)", esp_err_to_name(err));
    esp_rom_delay_us(DP_SLPOUT_DELAY_MS * 1000);
    err = esp_lcd_panel_io_tx_param(panel_io, LCD_CMD_COLMOD, colmod_rgb565, 1);
    if (err) ESP_LOGW(TAG, "COLMOD failed (%s)", esp_err_to_name(err));
    err = esp_lcd_panel_io_tx_param(panel_io, LCD_CMD_DISPON, NULL, 0);
    if (err) ESP_LOGW(TAG, "DISPON failed (%s)", esp_err_to_name(err));

    /* The lamp comes up at full duty instead of never (issue #35 item 2).
     * #21 stores the user's choice and calls hal_display_set_backlight() once
     * settings are loaded — this default is what keeps a boot without that
     * call from leaving the panel dark. `ready` first: the setter refuses to
     * touch LEDC before the backend is usable. */
    if (backlight_init() != 0) ESP_LOGW(TAG, "backlight pwm failed");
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

    /* Copy first, then queue: the copy is what lets LVGL reuse its draw buffer
     * without waiting for the DMA (see the header note). */
    shadow_put((int)x, (int)y, (int)w, (int)h, (const uint8_t *)pixels);

    /* The bytes this transaction sends: the shadow itself for a full-width
     * band (contiguous there), or a compacted copy for anything narrower. */
    const uint8_t *run;
    size_t run_len;
    if (dp_gram_is_contiguous(shadow_w, (int)w)) {
        run = shadow + dp_gram_offset(shadow_w, (int)x, (int)y);
        run_len = (size_t)w * (size_t)h * DP_BYTES_PP;
    } else {
        run_len = (size_t)w * (size_t)h * DP_BYTES_PP;
        if (run_len > staging_len) {
            uint8_t *grown = heap_caps_aligned_alloc(DP_SHADOW_ALIGN, run_len,
                                                     MALLOC_CAP_SPIRAM);
            if (!grown) {
                ESP_LOGW(TAG, "no PSRAM for a %zu-byte staging run", run_len);
                xSemaphoreGive(tx_done);
                return -1;
            }
            heap_caps_free(staging);
            staging = grown;
            staging_len = run_len;
        }
        /* A compact w x h buffer is just a GRAM whose stride IS w. */
        if (dp_gram_put(staging, (int)w, (int)h, 0, 0, (int)w, (int)h,
                        (const uint8_t *)pixels) != 0) {
            xSemaphoreGive(tx_done);
            return -1;
        }
        run = staging;
    }

    esp_err_t err = send_window((int)x, (int)y, (int)w, (int)h);
    if (err == ESP_OK) {
        err = esp_lcd_panel_io_tx_color(panel_io, LCD_CMD_RAMWR, run, run_len);
    }
    if (err != ESP_OK) {
        /* Nothing was queued: take the token back so the next blit is not
         * blocked until the 1 s timeout. */
        xSemaphoreGive(tx_done);
        return -1;
    }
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
