/*
 * ui_port_host.c — the Tier-1 simulator's side of the seam (ui/ui_port.h).
 *
 * Everything here is what ui_shell.c used to own: display creation, the tick
 * source, the wall clock, the font source (a directory of TTFs through LVGL's
 * fs driver), the UI-thread guard and the request-slot lock. All of it is
 * simulator-only: a filesystem path, clock_gettime, pthread. The behaviour is
 * deliberately unchanged — the golden frames are the proof: this file moves
 * code, it does not change it.
 *
 * The device side (hal/esp32s3/ui_port_esp32.c) implements the same header with
 * esp_timer, an embedded font table and a FreeRTOS task handle, and the UI in
 * ui/ cannot tell the difference.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "lvgl.h"

#include "hal/hal_display.h"
#include "ui/ui_port.h"

static lv_display_t *port_display;
static uint8_t *draw_buf;
static uint16_t panel_w, panel_h;

static pthread_t port_thread;                 /* the one thread allowed to touch LVGL */
static bool port_thread_set = false;
static pthread_mutex_t port_lock = PTHREAD_MUTEX_INITIALIZER;

#ifdef UI_FLUSH_STATS
static void flush_stats_summary(void)
{
    printf("[flush] %u flushes, %llu bytes pushed via hal_display_blit*, "
           "largest area %ux%u px\n",
           ui_port_flush_count, (unsigned long long)ui_port_flush_bytes,
           ui_port_flush_max_w, ui_port_flush_max_h);
}
#endif

/* LVGL tick source: the monotonic clock. The device side of the seam points
 * this at esp_timer_get_time() / 1000. */
/* Test-seam offset: see ui_port_test_tick_advance_ms() in ui/ui_port.h. */
static uint32_t s_tick_bias_ms = 0;

static uint32_t tick_get_cb(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u)
           + s_tick_bias_ms;
}

void ui_port_test_tick_advance_ms(uint32_t ms)
{
    s_tick_bias_ms += ms;
}

int ui_port_init(void)
{
    port_thread = pthread_self();
    port_thread_set = true;

#ifdef UI_FLUSH_STATS
    atexit(flush_stats_summary);   /* the UI thread is joined before exit */
#endif

    lv_init();
    lv_tick_set_cb(tick_get_cb);

    hal_display_info_t info;
    hal_display_info(&info);
    panel_w = info.width;
    panel_h = info.height;

    /* Full-frame RGB565 draw buffer (2 bytes/px). Heap: the panel size is a
     * runtime value (ui_geometry.c, spec §15), so it cannot be a static array.
     * Allocated once here; no allocation in the hot path. The device target
     * (hal/esp32s3/ui_port_esp32.c) uses a 48-line partial buffer in internal
     * DMA SRAM via dp_sram_alloc(); the host keeps a full-frame buffer so LVGL
     * renders each invalidation in a single band (avoiding 48-line band-split
     * rounding against the committed golden frames). */
    draw_buf = malloc((size_t)panel_w * panel_h * 2);
    if (!draw_buf) {
        printf("ui_port: draw buffer allocation failed\n");
        return -1;
    }

    port_display = lv_display_create(panel_w, panel_h);
    lv_display_set_color_format(port_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(port_display, draw_buf, NULL,
                           (size_t)panel_w * panel_h * 2,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(port_display, ui_port_flush);
    return 0;
}

lv_display_t *ui_port_display(void)
{
    return port_display;
}

/* Load a TTF from the font dir (absolute path first, then a CWD-relative
 * assets/fonts path for a build tree run from another directory). NULL when
 * unavailable. Called on the UI thread, so the fonts are created in this LVGL
 * instance before any screen renders. */
lv_font_t *ui_port_font(const char *name, int px)
{
    char path[512];
    snprintf(path, sizeof path, "A:" FONT_DIR "/%s", name);
    lv_font_t *f = lv_tiny_ttf_create_file(path, px);
    if (!f) {
        snprintf(path, sizeof path, "A:assets/fonts/%s", name);
        f = lv_tiny_ttf_create_file(path, px);
    }
    return f;
}

void ui_port_now(struct tm *out)
{
    time_t now = time(NULL);
    localtime_r(&now, out);
}

bool ui_port_self_is_ui_thread(void)
{
    return !port_thread_set || pthread_equal(pthread_self(), port_thread);
}

void ui_port_lock(void)   { pthread_mutex_lock(&port_lock); }
void ui_port_unlock(void) { pthread_mutex_unlock(&port_lock); }
