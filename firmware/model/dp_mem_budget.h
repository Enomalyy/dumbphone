/*
 * dp_mem_budget.h — the region-tagged allocator and budget tracker (Phase 0).
 *
 * One allocation seam, one accounting: every byte the image touches is tagged
 * with a *region* (an internal-SRAM pool or the PSRAM pool, mirroring the
 * ESP32-S3's split) and a *subsys* (who spent it). Untagged `dp_mem_alloc()`
 * is untagged for API reasons only — it still lands in a region, because the
 * device has a hardware rule for it: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256
 * means anything <= 256 B an untagged call uses is served from internal SRAM,
 * and anything larger comes from PSRAM. Explicit `dp_sram_alloc()` /
 * `dp_psram_alloc()` pin the region instead. `dp_lv_*()` is the LVGL custom
 * allocator (LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM) and is always PSRAM,
 * tagged DP_MEM_SUBSYS_LVGL.
 *
 * This module deliberately never *fails* an allocation on its own: budget
 * enforcement is a separate tool (tools/budget_check.py, run by
 * `just budget-check`) reading the real ELF, and a test (test-host)
 * asserting peak liveness. The tracker is the instrumentation, not the
 * interlock.
 *
 * Headers (magic + region + subsys + size) are stored in the byte block we
 * allocate; the tracked record is the *requested* size, so a size check never
 * comes from a corrupt pointer.
 */
#ifndef DP_MEM_BUDGET_H
#define DP_MEM_BUDGET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DP_MEM_REGION_INTERNAL_SRAM = 0,   /* <= 256 B untagged, dp_sram_alloc */
    DP_MEM_REGION_PSRAM = 1,           /* everything else */
    DP_MEM_REGION_COUNT
} dp_mem_region_t;

typedef enum {
    DP_MEM_SUBSYS_OTHER = 0,
    DP_MEM_SUBSYS_LVGL,
    DP_MEM_SUBSYS_UI,
    DP_MEM_SUBSYS_MODEL,
    DP_MEM_SUBSYS_STORAGE,
    DP_MEM_SUBSYS_NET,
    DP_MEM_SUBSYS_AUDIO,
    DP_MEM_SUBSYS_APP,
    DP_MEM_SUBSYS_COUNT
} dp_mem_subsys_t;

/* Untagged convenience: "what does the hardware do with it?" */
void *dp_mem_alloc(size_t bytes);
void dp_mem_free(void *ptr);   /* NULL-safe; frees anything dp_mem_* returned */

/* Explicit-region allocations (what LVGL callers and the kernel use). */
void *dp_sram_alloc(dp_mem_subsys_t subsys, size_t bytes);
void *dp_psram_alloc(dp_mem_subsys_t subsys, size_t bytes);

/* LVGL custom allocator shim (see lv_conf.h). */
void *dp_lv_malloc(size_t bytes);
void *dp_lv_realloc(void *ptr, size_t new_size);
void dp_lv_free(void *ptr);

/* Telemetry — read-only, cheap. */
uint32_t dp_mem_live_bytes(dp_mem_region_t region);
uint32_t dp_mem_peak_bytes(dp_mem_region_t region);
uint32_t dp_mem_live_bytes_subsys(dp_mem_subsys_t subsys);
uint32_t dp_mem_peak_bytes_subsys(dp_mem_subsys_t subsys);
uint32_t dp_mem_total_live_bytes(void);
uint32_t dp_mem_total_peak_bytes(void);

/* Frame accounting: allocation events since the last reset.
 *
 * dp_mem_frame_allocs() counts every tracked allocation since the last
 * reset. The gate splits the count by call context (not subsys tag), so the
 * per-scene ceiling is the TOTAL while the app-side gate is the per-tick
 * count outside the render call:
 *
 *   app    — any tracked allocation outside the bracketed render window
 *            (dp_mem_enter_render / dp_mem_exit_render wrapping the display
 *            refresh in ui/ui_shell.c). Steady-state app mutations must be
 *            at or under the scene's per-scene ceiling (docs/constraints.json,
 *            steady_state_max_app_allocs_by_scene) — exact 0 for the 92
 *            scenes whose ceiling is 0, up to 129 for the 59 non-zero
 *            scenes. This is the gate the audit demanded.
 *   render — any tracked allocation made inside the render call, including
 *            LVGL's own widget bookkeeping made under the local LVGL patch
 *            set in vendor/local-patches (label text-set, style prop-array
 *            growth, timer lists, transition lists, glyph-cache fills).
 *            Counted in the totals; judged against the per-scene ceilings.
 *
 * A vendor path edit that is NOT in vendor/local-patches is a red flag:
 * the vendor tree is a pinned copy re-fetched by `just vendor`, so every
 * deviation from the pin is an explicit file in vendor/local-patches. */
void dp_mem_reset_frame_allocs(void);
uint32_t dp_mem_frame_allocs(void);
uint32_t dp_mem_total_frame_allocs(void);
uint32_t dp_mem_frame_allocs_app(void);
uint32_t dp_mem_frame_allocs_render(void);
void dp_mem_app_trace_arm(int on);


#ifdef __cplusplus
}
#endif

#endif /* DP_MEM_BUDGET_H */
