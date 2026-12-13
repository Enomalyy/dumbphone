/*
 * ui_port_esp32.c — the device side of the seam (ui/ui_port.h).
 *
 * The same five things the simulator's port owns, implemented for the chip:
 *
 *   - tick: esp_timer_get_time()/1000. Not the FreeRTOS tick count — LVGL's
 *     animation clocks must measure real elapsed time, and the UI task is not
 *     the only thing in the image.
 *   - display + draw buffer: PSRAM (ui-architecture.md §11), allocated once at
 *     init. Same shape as the simulator's, so the flush path behaves identically
 *     on both targets and the region contract is testable on Tier 1.
 *   - font: the face read straight out of the copy embedded in the image
 *     (hal/esp32s3/hal_fonts.h). No filesystem, and the UI's one text path is
 *     unchanged — role_face() calls ui_port_font() and cannot tell where the
 *     bytes came from.
 *   - UI-thread guard: the FreeRTOS task handle recorded at init.
 *   - lock: one FreeRTOS mutex, taken on the UI task (spec §16.2). Producers on
 *     another task use it for the request slot; they never touch LVGL.
 *
 * The wall clock is the RTC. Whatever sets it (SNTP, the relay, a manual edit)
 * is outside the seam, and the timezone is the app layer's business. Until the
 * RTC is set, ui_port_now() reports the boot time — which is the honest answer,
 * not a placeholder.
 */

#include <stdint.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "lvgl.h"

#include "hal/esp32s3/hal_fonts.h"
#include "hal/hal_display.h"
#include "hal/hal_net.h"
#include "hal/hal_storage.h"
#include "model/dp_mem_budget.h"
#include "ui/ui_port.h"

static const char *TAG = "dp-port";

static lv_display_t   *port_display;
static uint8_t        *draw_buf;
static uint8_t        *draw_buf2;
static uint16_t        panel_w, panel_h;

static TaskHandle_t    port_task;             /* the one task allowed to touch LVGL */
static SemaphoreHandle_t port_mutex;

/* LVGL tick source: elapsed time, not a tick count. */
static uint32_t tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

int ui_port_init(void)
{
    port_task = xTaskGetCurrentTaskHandle();

    if (!port_mutex) {
        port_mutex = xSemaphoreCreateMutex();
        if (!port_mutex) return -1;
    }

    lv_init();
    lv_tick_set_cb(tick_get_cb);

    hal_display_info_t info;
    hal_display_info(&info);
    panel_w = info.width;
    panel_h = info.height;

    /* Two 24-line partial buffers (320*24*2 = 15,360 B each, 30,720 B total —
     * identical SRAM footprint to the old single 48-line buffer!) in internal
     * DMA SRAM so LVGL renders band N+1 on CPU while SPI DMA pushes band N to
     * the ST7796 panel in parallel (cuts DMA wait ~4x). */
    size_t line_count = 24;
    size_t bytes = (size_t)panel_w * line_count * 2;   /* RGB565, 2 bytes/px */

    draw_buf  = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_UI, bytes);
    draw_buf2 = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_UI, bytes);
    if (!draw_buf || !draw_buf2) {
        ESP_LOGE(TAG, "draw buffers: 2x %zu bytes in internal DMA SRAM failed", bytes);
        return -1;
    }

    port_display = lv_display_create(panel_w, panel_h);
    lv_display_set_color_format(port_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(port_display, draw_buf, draw_buf2, bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(port_display, ui_port_flush);

    ESP_LOGI(TAG, "port: %dx%d bpp=%d, draw buffers 2x %zu bytes (%zu lines, async internal DMA)",
            panel_w, panel_h, info.bpp, bytes, line_count);
    return 0;
}

lv_display_t *ui_port_display(void)
{
    return port_display;
}

/* A face from the copy embedded in the image — the device has no filesystem, so
 * this is the only text path. NULL when the face is not in the image; the
 * fallback policy is the UI's (ui_shell.c falls back to built-in Montserrat). */
lv_font_t *ui_port_font(const char *name, int px)
{
    const hal_font_entry_t *face = hal_font_find(name);
    if (!face) return NULL;

    lv_font_t *f = lv_tiny_ttf_create_data(face->data, face->size, px);
    if (!f) ESP_LOGW(TAG, "tiny_ttf could not read %s", name);
    return f;
}

void ui_port_now(struct tm *out)
{
    time_t now = time(NULL);
    localtime_r(&now, out);
}

bool ui_port_self_is_ui_thread(void)
{
    /* Before the scheduler starts there is no task to compare against; app_main
     * creates the UI task, and that is the only caller afterwards. */
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return true;
    return port_task == NULL || xTaskGetCurrentTaskHandle() == port_task;
}

void ui_port_lock(void)
{
    if (port_mutex) xSemaphoreTake(port_mutex, portMAX_DELAY);
}

void ui_port_unlock(void)
{
    if (port_mutex) xSemaphoreGive(port_mutex);
}

/* ---- real-time frame profiler & health telemetry (USB-serial) -------- */
extern void dp_display_perf_take(uint32_t *us, uint32_t *cnt, uint32_t *px);

static volatile bool s_health_req = false;

void dp_perf_request_health(void)
{
    s_health_req = true;
}

uint64_t dp_perf_us(void)
{
    return (uint64_t)esp_timer_get_time();
}

static void dp_health_emit(int screen_id)
{
    size_t sram_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t sram_min   = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    size_t ui_hwm     = (size_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
    int    net_st     = (int)hal_net_state();
    int    sd_ok      = hal_storage_present(HAL_STORAGE_SD) ? 1 : 0;

    ESP_LOGI("dp-health",
             "scr=%d sram=%u sram_min=%u psram=%u psram_min=%u ui_hwm=%u net=%d sd=%d",
             screen_id,
             (unsigned)sram_free, (unsigned)sram_min,
             (unsigned)psram_free, (unsigned)psram_min,
             (unsigned)ui_hwm, net_st, sd_ok);
    if (ui_hwm < 2048) {
        ESP_LOGW("dp-health", "LOW UI STACK HWM=%u B!", (unsigned)ui_hwm);
    }
}

void dp_perf_report(uint32_t in_us, uint32_t drain_us, uint32_t refr_us,
                    uint32_t lvgl_us, int screen_id)
{
    uint32_t flush_us = 0, flush_cnt = 0, flush_px = 0;
    dp_display_perf_take(&flush_us, &flush_cnt, &flush_px);

    int64_t now = esp_timer_get_time();
    static int64_t s_last_health_us = 0;
    if (s_health_req || (now - s_last_health_us >= 5000000)) {
        s_health_req = false;
        s_last_health_us = now;
        dp_health_emit(screen_id);
    }

    uint32_t total_us = in_us + drain_us + refr_us + lvgl_us;
    if (total_us < 20000) return; /* faster than 50 FPS: stay quiet */

    static int64_t s_last_log_us = 0;
    if (now - s_last_log_us < 250000) return; /* max 4 lines/sec */
    s_last_log_us = now;

    uint32_t cpu_us = (lvgl_us > flush_us) ? (lvgl_us - flush_us) : 0;
    ESP_LOGI("dp-perf",
             "scr=%d total=%.1fms (in=%.1f drain=%.1f refr=%.1f lvgl_cpu=%.1f dma=%.1f x%u %uKpx)",
             screen_id,
             (double)total_us / 1000.0,
             (double)in_us / 1000.0,
             (double)drain_us / 1000.0,
             (double)refr_us / 1000.0,
             (double)cpu_us / 1000.0,
             (double)flush_us / 1000.0,
             (unsigned)flush_cnt,
             (unsigned)((flush_px + 500) / 1000));
}
