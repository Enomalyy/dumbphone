/*
 * dp_app.h — the app/kernel contract (Phase 4, commit F4; rules K1–K5 in
 * docs/simulation-and-memory.md §6).
 *
 * An app is a module with a manifest: id, name, memory quota, worker need,
 * display mode, and its entry points. The kernel owns the lifecycle
 * (launch/close/suspend/resume), the two memory regions every app draws
 * from (the shared 2 MB foreground PSRAM arena and the 32 KB internal-SRAM
 * pool), the exclusive-panel mode (K4), and the I/O completion routing with
 * generation tagging so a closed app's late completions are dropped.
 *
 * The foreground is ONE app at a time (K3): the arena and the SRAM pool are
 * single bump cursors, and dp_app_free_all() is an O(1) cursor restore —
 * there is no per-block walk, because no two apps hold live blocks at once.
 *
 * Quota failures are loud and named (K5): every refusal writes into the
 * kernel's last-error string, which names the app ("Messaging: psram arena
 * quota ... exceeded"). test_host asserts the name.
 *
 * No LVGL widget knowledge lives here: the kernel pauses LVGL's timers with
 * lv_timer_enable() and hands the screen back through hooks the shell
 * registers at init (dp_kernel_hooks_t).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal/hal_input.h"   /* hal_key_t — on_key's currency */

#ifdef __cplusplus
extern "C" {
#endif

/* Contract ceilings (docs/constraints.json is the authority for the device
 * numbers; these bound what a MANIFEST may ask for). */
#define DP_APP_ARENA_MAX_BYTES    (2u * 1024u * 1024u)   /* <= 2 MB  */
#define DP_APP_SRAM_POOL_MAX_BYTES (32u * 1024u)         /* <= 32 KB */

/* ------------------------------------------------------------------ */
/* App identities                                                      */
/* ------------------------------------------------------------------ */

typedef enum {
    DP_APP_SYSTEM = 0,     /* the shell itself: chrome, status bar, pages   */
    DP_APP_MESSAGING,      /* retrofit: 128 cache pages, 256 KB arena (F5)  */
    DP_APP_CALLS,          /* retrofit: 16 cache pages, 64 KB arena         */
    DP_APP_TRANSIT,        /* declared now, implemented later               */
    DP_APP_GAMEBOY,        /* declared now (exclusive-panel emulator)       */
    DP_APP_TEST_EXCL,      /* the built-in exclusive-panel test app (F4)    */
    DP_APP__COUNT
} dp_app_id_t;

/* How an app owns the panel while it is foreground (K4). */
typedef enum {
    DP_DISPLAY_LVGL_CHROME = 0,   /* the shell draws; the app fills a page  */
    DP_DISPLAY_EXCLUSIVE_PANEL,   /* LVGL paused; the app owns raw frames   */
} dp_display_mode_t;

/* Worker need (K3). A DEDICATED worker requires a sentence in the commit
 * explaining why the shared Core-0 io_worker cannot carry it. */
typedef enum {
    DP_WORKER_NONE = 0,
    DP_WORKER_SHARED,             /* posts to the shared io_worker          */
    DP_WORKER_DEDICATED,
} dp_worker_policy_t;

/* ------------------------------------------------------------------ */
/* I/O contract — the payload the two Core-0 SPSC queues carry          */
/* (dp_workers.h owns the queues; this header owns the payload, so the */
/* manifest's on_io_done and the queue share one definition).          */
/* ------------------------------------------------------------------ */

typedef enum {
    DP_IO_OP_NOP = 0,             /* contract probe: completes DP_IO_OK     */
    DP_IO_OP_READ_PAGE = 1,       /* F3: fill one cached page (a miss)      */
    DP_IO_OP_PREFETCH_PAGE = 2,   /* F3: read-ahead (Rule D3), best-effort  */
    DP_IO_OP_FLUSH_PAGE = 3,      /* F3: write one dirty page back (F5)     */
    DP_IO_OP__COUNT
} dp_io_op_t;

typedef enum {
    DP_IO_OK = 0,
    DP_IO_ERR_BAD_OP = -1,
    DP_IO_ERR_NO_BACKEND = -2,    /* no stream registered for the sid       */
    DP_IO_ERR_MEDIA_ABSENT = -3,  /* Rule D4: the tier's medium is gone     */
    DP_IO_ERR_NO_PAGE = -4,       /* the page is beyond end-of-file         */
    DP_IO_ERR_NO_SLOT = -5,       /* cache full; the caller retries later   */
    DP_IO_ERR_IO = -6,            /* the storage backend failed             */
} dp_io_status_t;

/* A request. `generation` is the app's launch generation at post time; the
 * completion echoes it and the kernel drops completions whose generation no
 * longer matches the app's current one (the zombie contract). */
typedef struct {
    dp_app_id_t app;
    uint16_t    generation;
    uint16_t    op;               /* dp_io_op_t                             */
    uint8_t     prefetch_dir;     /* +1 / -1 / 0 — F3 read-ahead direction  */
    uint8_t     reserved;
    uint32_t    stream_id;        /* dp_stream sid (F3)                     */
    uint32_t    page_no;          /* 4096 B page index (F3)                 */
} dp_io_req_t;

/* A completion. Same tagging rule as the request. */
typedef struct {
    dp_app_id_t app;
    uint16_t    generation;
    int16_t     status;           /* dp_io_status_t                         */
    uint8_t     op;
    uint8_t     reserved;
    uint32_t    stream_id;
    uint32_t    page_no;
} dp_io_done_t;

/* ------------------------------------------------------------------ */
/* The manifest (K1: "an app is a module with a manifest ... nothing   */
/* else"). Every callback may be NULL; the kernel treats NULL as        */
/* "nothing to do". on_open returns 0 on success, <0 to refuse launch.  */
/* ------------------------------------------------------------------ */

typedef struct dp_app dp_app_t;

typedef struct {
    const char       *name;               /* failure messages name this      */
    uint32_t          psram_arena_bytes;  /* <= DP_APP_ARENA_MAX_BYTES       */
    uint32_t          sram_quota_bytes;   /* <= DP_APP_SRAM_POOL_MAX_BYTES   */
    uint32_t          max_cache_pages;    /* enforced by F3's page cache     */
    dp_worker_policy_t worker_policy;
    dp_display_mode_t  display_mode;

    int  (*on_open)(dp_app_t *app);
    void (*on_close)(dp_app_t *app);
    int  (*on_suspend)(dp_app_t *app);
    int  (*on_resume)(dp_app_t *app);
    bool (*on_key)(dp_app_t *app, hal_key_t key);
    void (*on_frame)(dp_app_t *app);
    void (*on_io_done)(dp_app_t *app, const dp_io_done_t *done);
} dp_app_manifest_t;

/* ------------------------------------------------------------------ */
/* Kernel lifecycle                                                    */
/* ------------------------------------------------------------------ */

/* Bring the kernel up (idempotent; called by ui_shell_init). Allocates no
 * memory: the arena and the SRAM pool are taken at the FIRST launch and
 * released by dp_kernel_shutdown() — see dp_kernel.c's accounting note. */
int  dp_kernel_init(void);

/* Close everything, release the arena + pool, stop the worker. */
void dp_kernel_shutdown(void);

/* Launch an app. Closes the current foreground app first (K3: one app owns
 * the foreground). For DP_DISPLAY_EXCLUSIVE_PANEL apps this enters exclusive
 * mode: in-flight display DMA drains, LVGL's timers pause (widget trees
 * survive), and hal_input_poll() routes to the app until HAL_KEY_END.
 * Returns 0 on success, <0 on refusal (dp_kernel_last_error names why). */
int  dp_kernel_launch(dp_app_id_t id);

/* Close an app: on_close, O(1) free of its regions, generation bump (late
 * I/O completions drop), and exclusive-mode exit if it held the panel. */
void dp_kernel_close(dp_app_id_t id);

/* Suspend / resume a running app (callbacks; the kernel keeps the app's
 * region ownership across the pair). */
int  dp_kernel_suspend(dp_app_id_t id);
int  dp_kernel_resume(dp_app_id_t id);

/* One UI-thread tick: in exclusive mode drains hal_input_poll() and routes
 * keys to the app (trapping HAL_KEY_END to force the exit), delivers up to
 * 8 generation-filtered I/O completions, and calls the exclusive app's
 * on_frame. In chrome mode it only delivers completions — it never
 * allocates, so the 92 zero-ceiling scenes stay at zero. */
void dp_kernel_tick(void);

/* True while an app holds the panel in exclusive mode, false when none
 * does (DP_DISPLAY_LVGL_CHROME apps never take it). A predicate, not an
 * app id — dp_kernel_foreground() is the id accessor (audit M34: the
 * header once promised "app id, or <0", which the code never did). */
bool dp_kernel_exclusive_active(void);

/* The foreground app id, or -1 when none is open. */
int  dp_kernel_foreground(void);

/* ------------------------------------------------------------------ */
/* Quota regions                                                       */
/* ------------------------------------------------------------------ */

const dp_app_manifest_t *dp_app_manifest(dp_app_id_t id);
const char *dp_app_name(dp_app_id_t id);

/* Bump allocations out of the shared 2 MB foreground PSRAM arena and the
 * 32 KB internal-SRAM pool, each bounded by the app's manifest quota.
 * NULL on refusal; dp_kernel_last_error() names the app and the numbers. */
void *dp_app_arena_alloc(dp_app_id_t id, size_t bytes, size_t align);
void *dp_app_sram_alloc(dp_app_id_t id, size_t bytes, size_t align);

/* O(1): returns the app's arena + SRAM region by restoring the bump cursors
 * it took at launch (single foreground app — K3 — so there is nothing to
 * walk). Called by dp_kernel_close(); callable directly by the tests. */
void  dp_app_free_all(dp_app_id_t id);

/* Telemetry. */
uint32_t dp_app_arena_used(dp_app_id_t id);
uint32_t dp_app_sram_used(dp_app_id_t id);
uint32_t dp_app_generation(dp_app_id_t id);

/* ------------------------------------------------------------------ */
/* Observability + shell hooks                                         */
/* ------------------------------------------------------------------ */

/* The last refusal/errror, e.g. "Messaging: psram arena quota 262144 B
 * exceeded (used 0 + request 307200)". Empty string = no recent failure. */
const char *dp_kernel_last_error(void);

/* I/O completion accounting (the generation filter's counters). */
uint32_t dp_kernel_io_drops(void);
uint32_t dp_kernel_io_delivered(void);

/* What the kernel asks of its environment. The shell registers these at
 * ui_shell_init(); every pointer may be NULL (the kernel then skips that
 * step — display drain falls back to hal_display_flush_wait()). */
typedef struct {
    void (*display_drain)(void);    /* drain in-flight panel DMA            */
    int  (*get_screen)(void);       /* current ui_screen_id_t as int        */
    void (*restore_screen)(int);    /* hand a screen id back to the shell   */
    /* F5c's violation hook: fired when an app overruns its memory limit
     * (psram arena quota, SRAM quota, or the shared arena's exhaustion).
     * The refusal already names the app (dp_kernel_last_error); the hook
     * lets the shell turn the refusal into the visible outcome it owes
     * the user — close the app and toast "<App> closed: memory limit".
     * Runs on the UI thread, inside the refusing alloc; the handler must
     * not allocate on its own account. NULL = nobody listening. */
    void (*quota_violation)(dp_app_id_t id);
} dp_kernel_hooks_t;

void dp_kernel_set_hooks(const dp_kernel_hooks_t *hooks);

#ifdef __cplusplus
}
#endif