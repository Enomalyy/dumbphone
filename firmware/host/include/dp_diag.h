/* dp_diag.h — developer telemetry snapshot (dumbphone Phase 2, item 5).
 *
 * One struct per frame, filled from the existing accounting — never
 * invented:
 *   SRAM/PSRAM live+peak — dp_mem_budget (the tracked regions)
 *   frame app/render allocs — dp_mem_budget frame counters (the value
 *     the per-scene ratchet in constraints.json enforces)
 *   UI stall / worker I/O  — dp_sim_clock (the Phase 0 Core-1 gate)
 *   font cache live/evictions — ui_shell's 8-slot LRU + Hebrew fallbacks
 *   page name + built page count — ui_shell's screen registry
 *
 * This file is host-only (desktop + WASM); it is not in the ESP32-S3 build.
 * It carries no SDL and no UI widgets — just the plain data plus two
 * formatters (text and JSON) so the HUD renderer and the frame-server
 * telemetry channel share one source of truth.
 */
#ifndef DP_DIAG_H
#define DP_DIAG_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t sram_live_bytes;
    uint32_t sram_peak_bytes;
    uint32_t sram_cap_bytes;
    uint32_t psram_live_bytes;
    uint32_t psram_peak_bytes;
    uint32_t psram_cap_bytes;
    /* LVGL custom allocator (model/dp_mem_budget.c) — the subsys whose
     * live bytes are what a page's widget cost actually is. Read from the
     * existing accounting; nothing new is counted. */
    uint32_t lvgl_live_bytes;
    uint32_t lvgl_peak_bytes;
    /* Session-cumulative allocations (dp_mem_budget's frame counters). */
    uint32_t allocs_app_total;
    uint32_t allocs_render_total;
    /* Delta since the previous dp_diag_sample() — the per-frame value the
     * per-scene ratchet in docs/constraints.json enforces. */
    uint32_t allocs_app_tick;
    uint32_t allocs_render_tick;
    uint32_t ui_stall_us;       /* this frame — dp_sim_clock */
    uint32_t worker_io_us;      /* this frame — dp_sim_clock */
    /* --- The since-last-read window ---
     * Summed by dp_diag_sample() over every frame since the last call to
     * dp_diag_take(). This is the window a 1 Hz consumer wants: "allocations
     * in the last second", not one arbitrary frame. Per-frame values stay
     * available too (per the gate, which is per-frame); label them /F and
     * the window /s. Safe to read at any time — it is a plain struct read
     * and never depends on a frame having been rendered since the last read. */
    uint32_t frames_agg;            /* samples since the last take */
    uint32_t allocs_app_agg;        /* sum of per-frame app allocs */
    uint32_t allocs_render_agg;     /* sum of per-frame render allocs */
    uint32_t allocs_app_max_frame;  /* worst single frame in the window */
    uint32_t allocs_render_max_frame;
    uint32_t ui_stall_agg_us;       /* sum of per-frame stalls */
    uint32_t worker_io_agg_us;
    uint32_t ui_stall_max_frame_us;  /* worst single frame in the window */
    uint32_t worker_io_max_frame_us;
    /* Progress counters — monotonic. sample_seq advances on every
     * dp_diag_sample(); take_seq on every dp_diag_take(). They are the
     * staleness signal: if the readout freezes, sample_seq freezes and
     * anyone can see it. sample_age_ms is the wall-clock age of the last
     * sample, computed at take time. */
    uint32_t sample_seq;
    uint32_t take_seq;
    uint32_t sample_age_ms;
    const char *screen;         /* current page (static string, never NULL) */
    const char *scene;          /* harness scene ("" outside shot mode) */
    int pages_built;            /* lazy-built pages (incl. HOME + CHATLIST) */
    int font_live;              /* live tiny_ttf faces (LRU + fallbacks) */
    uint32_t font_evictions;    /* tiny_ttf faces evicted since boot */
} dp_diag_snapshot_t;

/* Fill the snapshot. Call once per frame/tick from the simulator loop. */
void dp_diag_sample(void);

/* The last snapshot (never NULL). Written by the UI thread once per tick;
 * the web/frame-server readers may see a torn view of a few single words —
 * this is a developer HUD, not a lock. */
const dp_diag_snapshot_t *dp_diag_last(void);

/* Compact one-line text for the bezel strip. buf is always terminated. */
void dp_diag_format(char *buf, size_t cap);

/* JSON object for the frame-server telemetry channel. buf is terminated. */
void dp_diag_format_json(char *buf, size_t cap);

/* Two short lines for the bezel strip (line_a = bytes + allocs,
 * line_b = stalls + cache + page). Each buf is NUL-terminated. */
void dp_diag_format_bezel(char *line_a, size_t cap_a, char *line_b, size_t cap_b);

/* Harness seam: the scene this render is exercising ("" in live mode). */
void dp_diag_set_scene(const char *scene);

/* Exported for tests: reset the "delta since last sample" baseline. */
void dp_diag_reset_delta(void);

/* The 1 Hz consumer's read. Closes the current accumulation window,
 * publishes it as the snapshot the caller formats, and starts a new one —
 * so an idle second reports 0 rather than repeating the last burst. Safe to
 * call from any thread: the lock is held briefly and only the accumulator
 * pair is touched. The bezel strip and shot mode read the live view via
 * dp_diag_last()/dp_diag_format() without take() — they are continuous
 * displays, not 1 Hz consumers. */
const dp_diag_snapshot_t *dp_diag_take(void);

#endif /* DP_DIAG_H */
