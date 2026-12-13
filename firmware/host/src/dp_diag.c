/* dp_diag.c — developer telemetry snapshot (dumbphone Phase 2, item 5).
 *
 * Source-of-truth rules (the audit B6/B3 lesson): every field comes from
 * the existing accounting; nothing here adds a counter that nothing else
 * measures. Where a number has no honest source it is omitted (see the
 * commit body).
 *
 * EMISSION IS EXTERNALLY CLOCK-DRIVEN. Consumers read once a second
 * (frame_server.c's send_telemetry() and the browser page's paintHud()
 * poll, both 1 Hz). dp_diag_sample() runs on every UI tick (~5 ms) and
 * feeds two views off the same per-frame counters:
 *   per-frame (allocs_*_tick, ui_stall_us, worker_io_us) — the gate's
 *   counters, labelled /F; and
 *   since-last-read aggregates (allocs_*_agg, ui_stall_agg_us, ...) — the
 *   window since the last dp_diag_take(), labelled /s.
 * The 1 Hz consumers call dp_diag_take() at the top of their emission,
 * which closes the window, publishes it, and starts a fresh one — so an
 * idle second reports 0 rather than repeating the last burst. Readers
 * that are not 1 Hz consumers (the bezel strip, shot mode) read the live
 * view via dp_diag_last()/dp_diag_format() without take(); they show the
 * live per-frame tick and the window as it grows. All state access is
 * under a short lock so a server-thread read can never see a torn
 * accumulator. The snapshot is safe to read at any time — it never
 * depends on a frame having been rendered since the last read.
 */
#include "dp_diag.h"

#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "dp_sim_clock.h"
#include "model/dp_mem_budget.h"
#include "dp_constraints.h"
#include "ui/ui_shell.h"
#include "ui/ui_screens.h"

/* Per-tick delta baseline: dp_mem_frame_allocs_app()/_render() are session
 * cumulative, so the per-frame value is the delta since the previous call. */
static uint32_t s_prev_app;
static uint32_t s_prev_render;

/* --- Since-last-read window (accumulated in dp_diag_sample, zeroed by
 * dp_diag_take — the 1 Hz consumer publishes it at the top of their
 * emission). --- */
static uint32_t s_frames;
static uint32_t s_app_agg, s_render_agg, s_app_max, s_render_max;
static uint32_t s_ui_stall_agg, s_worker_io_agg, s_ui_stall_max, s_worker_io_max;

/* Staleness counters + lock. The lock covers the accumulator pair, the
 * published snapshot, and the sequence stamps — taken briefly by both the
 * UI thread (sample) and 1 Hz consumers (take). */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t s_sample_seq;
static uint32_t s_take_seq;
static uint64_t s_last_sample_ms;  /* steady clock, ms */

static uint64_t steady_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* The harness scene ("" in live mode). Static storage so the pointer in the
 * snapshot is always valid. */
static char s_scene[96] = "";

/* Cumulative model totals. */
static dp_diag_snapshot_t s_snap;

static const char *screen_name(ui_screen_id_t id)
{
    switch (id) {
    case UI_SCREEN_NONE:              return "none";
    case UI_SCREEN_HOME:              return "home";
    case UI_SCREEN_CHATLIST:          return "chatlist";
    case UI_SCREEN_MENU:              return "menu";
    case UI_SCREEN_DISPLAY:           return "display";
    case UI_SCREEN_THEME:             return "theme";
    case UI_SCREEN_FONT:              return "font";
    case UI_SCREEN_FONT_DETAIL:       return "font-detail";
    case UI_SCREEN_SHORTCUTS:         return "shortcuts";
    case UI_SCREEN_SHORTCUT_PICK:     return "shortcut-pick";
    case UI_SCREEN_CALLHIST:          return "callhist";
    case UI_SCREEN_CONTACTS:          return "contacts";
    case UI_SCREEN_STUB:              return "stub";
    case UI_SCREEN_LOCK:              return "lock";
    case UI_SCREEN_CONV:              return "conv";
    case UI_SCREEN_FIELD:             return "field";
    case UI_SCREEN_DIAL:              return "dial";
    case UI_SCREEN_STORAGE:           return "storage";
    case UI_SCREEN_MESSAGING_SETTINGS: return "messaging-settings";
    case UI_SCREEN_MESSAGING_ABOUT:   return "about";
    case UI_SCREEN_MESSAGING_GROUPS:  return "groups";
    case UI_SCREEN_MESSAGING_CALLS:   return "calls";
    case UI_SCREEN_WALLPAPER:         return "wallpaper";
    case UI_SCREEN_FLAVOUR_TEXT:      return "flavour-text";
    case UI_SCREEN_WIFI:              return "wifi";
    case UI_SCREEN_WIFI_PASS:         return "wifi-pass";
    case UI_SCREEN_COUNT:             return "count";
    }
    return "?";
}

void dp_diag_set_scene(const char *scene)
{
    if (!scene) {
        s_scene[0] = '\0';
        return;
    }
    snprintf(s_scene, sizeof s_scene, "%s", scene);
}

void dp_diag_reset_delta(void)
{
    s_prev_app = dp_mem_frame_allocs_app();
    s_prev_render = dp_mem_frame_allocs_render();
}

const dp_diag_snapshot_t *dp_diag_take(void)
{
    /* The consumer's read: close the window, publish it, start a new one.
     * The per-frame delta baseline is reset too — the first tick after the
     * take reports only post-take allocations. */
    pthread_mutex_lock(&g_lock);
    s_snap.frames_agg          = s_frames;
    s_snap.allocs_app_agg      = s_app_agg;
    s_snap.allocs_render_agg   = s_render_agg;
    s_snap.allocs_app_max_frame = s_app_max;
    s_snap.allocs_render_max_frame = s_render_max;
    s_snap.ui_stall_agg_us     = s_ui_stall_agg;
    s_snap.worker_io_agg_us    = s_worker_io_agg;
    s_snap.ui_stall_max_frame_us = s_ui_stall_max;
    s_snap.worker_io_max_frame_us = s_worker_io_max;
    s_snap.take_seq            = ++s_take_seq;
    s_snap.sample_age_ms       = (uint32_t)(steady_now_ms() - s_last_sample_ms);
    s_frames = 0;
    s_app_agg = s_render_agg = 0;
    s_app_max = s_render_max = 0;
    s_ui_stall_agg = s_worker_io_agg = 0;
    s_ui_stall_max = s_worker_io_max = 0;
    s_prev_app    = dp_mem_frame_allocs_app();
    s_prev_render = dp_mem_frame_allocs_render();
    pthread_mutex_unlock(&g_lock);
    return &s_snap;
}

void dp_diag_sample(void)
{
    s_snap.sram_live_bytes  = dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    s_snap.sram_peak_bytes  = dp_mem_peak_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    s_snap.sram_cap_bytes   = DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES;
    s_snap.psram_live_bytes = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);
    s_snap.psram_peak_bytes = dp_mem_peak_bytes(DP_MEM_REGION_PSRAM);
    s_snap.psram_cap_bytes  = DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES;
    s_snap.lvgl_live_bytes = dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_LVGL);
    s_snap.lvgl_peak_bytes = dp_mem_peak_bytes_subsys(DP_MEM_SUBSYS_LVGL);

    pthread_mutex_lock(&g_lock);

    s_snap.allocs_app_total    = dp_mem_frame_allocs_app();
    s_snap.allocs_render_total = dp_mem_frame_allocs_render();
    s_snap.allocs_app_tick     = s_snap.allocs_app_total - s_prev_app;
    s_snap.allocs_render_tick  = s_snap.allocs_render_total - s_prev_render;
    s_prev_app    = s_snap.allocs_app_total;
    s_prev_render = s_snap.allocs_render_total;

    s_snap.ui_stall_us   = (uint32_t)dp_sim_clock_frame_ui_stall_us();
    s_snap.worker_io_us  = (uint32_t)dp_sim_clock_frame_worker_us();

    /* Accumulate the since-last-take window (the 1 Hz consumers publish it
     * via dp_diag_take; the bezel reads the live growing window). */
    s_frames++;
    s_app_agg += s_snap.allocs_app_tick;
    s_render_agg += s_snap.allocs_render_tick;
    if (s_snap.allocs_app_tick > s_app_max) s_app_max = s_snap.allocs_app_tick;
    if (s_snap.allocs_render_tick > s_render_max) s_render_max = s_snap.allocs_render_tick;
    s_ui_stall_agg += s_snap.ui_stall_us;
    s_worker_io_agg += s_snap.worker_io_us;
    if (s_snap.ui_stall_us > s_ui_stall_max) s_ui_stall_max = s_snap.ui_stall_us;
    if (s_snap.worker_io_us > s_worker_io_max) s_worker_io_max = s_snap.worker_io_us;
    /* Live window for continuous readers (the bezel). take() overwrites
     * these fields with the closed window at emission time. */
    s_snap.frames_agg = s_frames;
    s_snap.allocs_app_agg = s_app_agg;
    s_snap.allocs_render_agg = s_render_agg;
    s_snap.allocs_app_max_frame = s_app_max;
    s_snap.allocs_render_max_frame = s_render_max;
    s_snap.ui_stall_agg_us = s_ui_stall_agg;
    s_snap.worker_io_agg_us = s_worker_io_agg;
    s_snap.ui_stall_max_frame_us = s_ui_stall_max;
    s_snap.worker_io_max_frame_us = s_worker_io_max;

    s_snap.sample_seq   = ++s_sample_seq;
    s_last_sample_ms    = steady_now_ms();
    s_snap.screen       = screen_name(ui_shell_screen());
    s_snap.scene        = s_scene;
    s_snap.pages_built  = ui_shell_built_page_count();
    s_snap.font_live    = ui_shell_font_cache_live();
    s_snap.font_evictions = ui_shell_font_evict_count();

    pthread_mutex_unlock(&g_lock);
}

const dp_diag_snapshot_t *dp_diag_last(void)
{
    return &s_snap;
}

void dp_diag_format(char *buf, size_t cap)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(buf, cap,
             "SRAM %u/%uKB  PSRAM %u/%uKB  LVGL %u/%uKB  PAGES %d  "
             "ALLOCS/s app %u render %u (worst %u/%u)  "
             "UI-IO/s %.1fms (worst %.1fms)  W-IO/s %.1fms (worst %.1fms)  "
             "%s  CACHE %d  EV %u  #%u",
             s->sram_live_bytes / 1024u, s->sram_cap_bytes / 1024u,
             s->psram_live_bytes / 1024u, s->psram_cap_bytes / 1024u,
             s->lvgl_live_bytes / 1024u, s->lvgl_peak_bytes / 1024u,
             s->pages_built,
             s->allocs_app_agg, s->allocs_render_agg,
             s->allocs_app_max_frame, s->allocs_render_max_frame,
             s->ui_stall_agg_us / 1000.0, s->ui_stall_max_frame_us / 1000.0,
             s->worker_io_agg_us / 1000.0, s->worker_io_max_frame_us / 1000.0,
             s->screen, s->font_live, s->font_evictions, s->sample_seq);
}

void dp_diag_format_bezel(char *line_a, size_t cap_a, char *line_b, size_t cap_b)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(line_a, cap_a,
             "SRAM %u/%uKB PSRAM %u/%uKB LVGL %u/%uKB",
             s->sram_live_bytes / 1024u, s->sram_cap_bytes / 1024u,
             s->psram_live_bytes / 1024u, s->psram_cap_bytes / 1024u,
             s->lvgl_live_bytes / 1024u, s->lvgl_peak_bytes / 1024u);
    snprintf(line_b, cap_b,
             "PAGES %d UI-IO/F %.1fms W-IO/F %.1fms %s #%u",
             s->pages_built,
             s->ui_stall_us / 1000.0, s->worker_io_us / 1000.0,
             s->screen, s->sample_seq);
}

void dp_diag_format_json(char *buf, size_t cap)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(buf, cap,
             "{\"sram_live\":%u,\"sram_peak\":%u,\"sram_cap\":%u,"
             "\"psram_live\":%u,\"psram_peak\":%u,\"psram_cap\":%u,"
             "\"lvgl_live\":%u,\"lvgl_peak\":%u,"
             "\"allocs_app_tick\":%u,\"allocs_render_tick\":%u,"
             "\"allocs_app_total\":%u,\"allocs_render_total\":%u,"
             "\"allocs_app_agg\":%u,\"allocs_render_agg\":%u,"
             "\"allocs_app_max_frame\":%u,\"allocs_render_max_frame\":%u,"
             "\"ui_stall_agg_us\":%u,\"worker_io_agg_us\":%u,"
             "\"ui_stall_max_frame_us\":%u,\"worker_io_max_frame_us\":%u,"
             "\"frames_agg\":%u,"
             "\"ui_stall_us\":%u,\"worker_io_us\":%u,"
             "\"sample_seq\":%u,\"take_seq\":%u,\"sample_age_ms\":%u,"
             "\"screen\":\"%s\",\"scene\":\"%s\","
             "\"pages_built\":%d,\"font_live\":%d,\"font_evictions\":%u}",
             s->sram_live_bytes, s->sram_peak_bytes, s->sram_cap_bytes,
             s->psram_live_bytes, s->psram_peak_bytes, s->psram_cap_bytes,
             s->lvgl_live_bytes, s->lvgl_peak_bytes,
             s->allocs_app_tick, s->allocs_render_tick,
             s->allocs_app_total, s->allocs_render_total,
             s->allocs_app_agg, s->allocs_render_agg,
             s->allocs_app_max_frame, s->allocs_render_max_frame,
             s->ui_stall_agg_us, s->worker_io_agg_us,
             s->ui_stall_max_frame_us, s->worker_io_max_frame_us,
             s->frames_agg,
             s->ui_stall_us, s->worker_io_us,
             s->sample_seq, s->take_seq, s->sample_age_ms,
             s->screen, s->scene,
             s->pages_built, s->font_live, s->font_evictions);
}
