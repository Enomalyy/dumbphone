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
#include "ui/ui_port.h"

static const char *TAG = "dp-port";

static lv_display_t   *port_display;
static uint8_t        *draw_buf;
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

    /* Fixed 48-line partial buffer (320*48*2 = 30,720 B) in internal DMA SRAM
     * (roadmap §4 item 3: kills the 307,200 B PSRAM full-frame draw buffer).
     * LVGL renders into it in partial mode and hands dirty rectangles to the
     * backend's own bounce buffer, so only this one needs internal memory. */
    size_t line_count = 48;
    size_t bytes = (size_t)panel_w * line_count * 2;   /* RGB565, 2 bytes/px */

    draw_buf = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!draw_buf) {
        ESP_LOGE(TAG, "draw buffer: %zu bytes in internal DMA SRAM failed", bytes);
        return -1;
    }

    port_display = lv_display_create(panel_w, panel_h);
    lv_display_set_color_format(port_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(port_display, draw_buf, NULL, bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(port_display, ui_port_flush);

    ESP_LOGI(TAG, "port: %dx%d bpp=%d, draw buffer %zu bytes (%zu lines, internal DMA)",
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
