/* dp_diag.c — developer telemetry snapshot (dumbphone Phase 2, item 5).
 *
 * Source-of-truth rules (the audit B6/B3 lesson): every field comes from
 * the existing accounting; nothing here adds a counter that nothing else
 * measures. Where a number has no honest source it is omitted (see the
 * commit body).
 */
#include "dp_diag.h"

#include <stdio.h>
#include <string.h>

#include "dp_sim_clock.h"
#include "model/dp_mem_budget.h"
#include "dp_constraints.h"
#include "ui/ui_shell.h"
#include "ui/ui_screens.h"

/* Per-tick delta baseline: dp_mem_frame_allocs_app()/_render() are session
 * cumulative, so the per-frame value is the delta since the previous call. */
static uint32_t s_prev_app;
static uint32_t s_prev_render;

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

void dp_diag_sample(void)
{
    s_snap.sram_live_bytes  = dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    s_snap.sram_peak_bytes  = dp_mem_peak_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    s_snap.sram_cap_bytes   = DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES;
    s_snap.psram_live_bytes = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);
    s_snap.psram_peak_bytes = dp_mem_peak_bytes(DP_MEM_REGION_PSRAM);
    s_snap.psram_cap_bytes  = DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES;

    s_snap.allocs_app_total    = dp_mem_frame_allocs_app();
    s_snap.allocs_render_total = dp_mem_frame_allocs_render();
    s_snap.allocs_app_tick     = s_snap.allocs_app_total - s_prev_app;
    s_snap.allocs_render_tick  = s_snap.allocs_render_total - s_prev_render;
    s_prev_app    = s_snap.allocs_app_total;
    s_prev_render = s_snap.allocs_render_total;

    s_snap.ui_stall_us   = (uint32_t)dp_sim_clock_frame_ui_stall_us();
    s_snap.worker_io_us  = (uint32_t)dp_sim_clock_frame_worker_us();

    s_snap.screen       = screen_name(ui_shell_screen());
    s_snap.scene        = s_scene;
    s_snap.pages_built  = ui_shell_built_page_count();
    s_snap.font_live    = ui_shell_font_cache_live();
    s_snap.font_evictions = ui_shell_font_evict_count();
}

const dp_diag_snapshot_t *dp_diag_last(void)
{
    return &s_snap;
}

void dp_diag_format(char *buf, size_t cap)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(buf, cap,
             "SRAM %u/%uKB  PSRAM %u/%uMB  ALLOCS/F app %u render %u  "
             "UI-IO %.1fms  W-IO %.1fms  %s  CACHE %d  EV %u",
             s->sram_live_bytes / 1024u, s->sram_cap_bytes / 1024u,
             s->psram_live_bytes / (1024u * 1024u), s->psram_cap_bytes / (1024u * 1024u),
             s->allocs_app_tick, s->allocs_render_tick,
             s->ui_stall_us / 1000.0, s->worker_io_us / 1000.0,
             s->screen, s->font_live, s->font_evictions);
}

void dp_diag_format_bezel(char *line_a, size_t cap_a, char *line_b, size_t cap_b)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(line_a, cap_a,
             "SRAM %u/%uKB PSRAM %u/%uMB ALLOCS/F app %u render %u",
             s->sram_live_bytes / 1024u, s->sram_cap_bytes / 1024u,
             s->psram_live_bytes / (1024u * 1024u), s->psram_cap_bytes / (1024u * 1024u),
             s->allocs_app_tick, s->allocs_render_tick);
    snprintf(line_b, cap_b,
             "UI-IO %.1fms W-IO %.1fms CACHE %d EV %u %s",
             s->ui_stall_us / 1000.0, s->worker_io_us / 1000.0,
             s->font_live, s->font_evictions, s->screen);
}

void dp_diag_format_json(char *buf, size_t cap)
{
    const dp_diag_snapshot_t *s = &s_snap;
    snprintf(buf, cap,
             "{\"sram_live\":%u,\"sram_peak\":%u,\"sram_cap\":%u,"
             "\"psram_live\":%u,\"psram_peak\":%u,\"psram_cap\":%u,"
             "\"allocs_app_tick\":%u,\"allocs_render_tick\":%u,"
             "\"allocs_app_total\":%u,\"allocs_render_total\":%u,"
             "\"ui_stall_us\":%u,\"worker_io_us\":%u,"
             "\"screen\":\"%s\",\"scene\":\"%s\","
             "\"pages_built\":%d,\"font_live\":%d,\"font_evictions\":%u}",
             s->sram_live_bytes, s->sram_peak_bytes, s->sram_cap_bytes,
             s->psram_live_bytes, s->psram_peak_bytes, s->psram_cap_bytes,
             s->allocs_app_tick, s->allocs_render_tick,
             s->allocs_app_total, s->allocs_render_total,
             s->ui_stall_us, s->worker_io_us,
             s->screen, s->scene,
             s->pages_built, s->font_live, s->font_evictions);
}
