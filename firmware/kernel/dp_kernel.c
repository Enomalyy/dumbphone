/*
 * dp_kernel.c — the app kernel (Phase 4, commit F4).
 *
 * MEMORY ACCOUNTING (the F4 budget decision — read before changing):
 *
 * The roadmap's F4 text asks for `static DP_BIG_BSS uint8_t
 * g_app_arena[2 * 1024 * 1024]` plus a 32 KB internal-SRAM pool. At this
 * HEAD neither static fits, and the numbers say so:
 *
 *   * SRAM: budget-check measures .iram0.text+.dram0.* = 133,612 B of the
 *     143,360 B ceiling — 9,748 B of headroom. A static g_app_sram[32768]
 *     overruns it by ~23 KB and fails the gate on day one.
 *   * PSRAM: .ext_ram.bss = 1,519,556 B of the 3,407,872 B ceiling —
 *     1,888,316 B of headroom. A static 2 MB arena overruns it by
 *     208,836 B, because F5's reclamation (g_store 233,600 B + g_buf
 *     524,288 B = 757,888 B) has not landed yet.
 *
 * So both regions are DYNAMIC, taken at the first dp_kernel_launch():
 *
 *   * the 2 MB arena comes from dp_psram_alloc(DP_MEM_SUBSYS_APP, 2 MB) —
 *     heap_caps_malloc(MALLOC_CAP_SPIRAM) on the chip, malloc on the host —
 *     charged to dp_mem_budget's PSRAM liveness, NOT the static ceiling;
 *   * the 32 KB SRAM pool comes from dp_sram_alloc(DP_MEM_SUBSYS_APP,
 *     32 KB) — heap_caps_malloc(MALLOC_CAP_INTERNAL|8BIT|DMA) on the chip,
 *     malloc on the host — charged to sram_dynamic_live_max_bytes
 *     (204,800 B; measured host peak 15,360 B before this, 48,160 B with
 *     the pool live).
 *
 * When F5 lands its 757,888 B reclamation, the arena CAN become a static
 * DP_BIG_BSS block; that switch belongs to the commit that re-proves
 * psram_static_bss_max_bytes (Rule 3), not to this one. Until then a static
 * arena would be a silent ceiling breach, which the brief forbids.
 *
 * The arena and the pool are single bump cursors because the foreground is
 * ONE app at a time (K3): dp_app_free_all() is a cursor restore — O(1), no
 * per-block bookkeeping, and a closed app's blocks simply cease to exist.
 *
 * EXCLUSIVE PANEL (K4): entering pauses LVGL's timers with lv_timer_enable
 * (widget trees and the wallpaper timer survive — nothing is destroyed),
 * drains in-flight panel DMA first, and routes hal_input_poll() straight to
 * the app. HAL_KEY_END is trapped HERE, before the app ever sees it: the
 * exit (on_close, free_all, generation bump, DMA drain, timer resume,
 * screen restore through the shell hook) completes inside the same tick,
 * i.e. within one 16.6 ms frame — the roadmap's <= 32 ms bound.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "kernel/dp_app.h"
#include "kernel/dp_workers.h"
#include "model/chat_dir.h"
#include "model/dp_mem_budget.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"
#include "lvgl.h"

/* The shared foreground arena: 2 MB, PSRAM-resident, one bump cursor. */
#define DP_APP_ARENA_TOTAL_BYTES (2u * 1024u * 1024u)
/* The internal-SRAM app pool: 32 KB, one bump cursor. */
#define DP_APP_SRAM_POOL_TOTAL_BYTES (32u * 1024u)

/* Completions delivered per tick (bounded so a burst cannot starve the
 * frame; the rest waits in the queue — the UI never blocks, K3). */
#define DP_KERNEL_IO_PER_TICK 8

/* ------------------------------------------------------------------ */
/* Per-app runtime state                                               */
/* ------------------------------------------------------------------ */

struct dp_app {
    dp_app_id_t              id;
    const dp_app_manifest_t *manifest;   /* NULL until registered (never)   */
    bool                     open;
    uint32_t                 generation; /* bumped at launch AND at close   */
    uint32_t                 arena_base; /* arena cursor when it launched   */
    uint32_t                 sram_base;  /* SRAM cursor when it launched    */
    uint32_t                 arena_used;
    uint32_t                 sram_used;
};

static struct dp_app g_app_objs[DP_APP__COUNT];

/* The regions. NULL until the first launch takes them (see the header
 * note): a static block here would breach a constraints.json ceiling. */
static uint8_t *g_arena;
static uint8_t *g_sram_pool;
static uint32_t g_arena_cursor;
static uint32_t g_sram_cursor;

static int  g_foreground = -1;   /* dp_app_id_t or -1 */
static int  g_exclusive  = -1;   /* the app holding the panel, or -1       */
static int  g_excl_prev_screen = -1;
static bool g_kernel_up;

static char g_err[128];
static uint32_t g_io_drops;
static uint32_t g_io_delivered;

static dp_kernel_hooks_t g_hooks;

/* The built-in exclusive-panel test app (F4 item 5). */
extern const dp_app_manifest_t dp_app_test_excl_manifest;

/* ------------------------------------------------------------------ */
/* Manifests — the retrofit table (F4 item 5).                          */
/*                                                                     */
/* Messaging and Calls carry the roadmap's Phase 4 numbers; their        */
/* max_cache_pages is enforced by F3's dp_page_cache (not yet built),    */
/* and their worker_policy says SHARED so F5 posts through the Core-0    */
/* io_worker. Transit/GameBoy are declared identities with honest        */
/* small quotas — no implementation exists yet, and a manifest that      */
/* promised more than the kernel could give would be a lie.              */
/* ------------------------------------------------------------------ */

static const dp_app_manifest_t g_manifest_system = {
    .name = "System",
    .psram_arena_bytes = 64u * 1024u,
    .sram_quota_bytes  = 4u * 1024u,
    .max_cache_pages   = 0,
    .worker_policy     = DP_WORKER_NONE,
    .display_mode      = DP_DISPLAY_LVGL_CHROME,
};

static const dp_app_manifest_t g_manifest_messaging = {
    .name = "Messaging",
    .psram_arena_bytes = 256u * 1024u,   /* roadmap F4 retrofit           */
    .sram_quota_bytes  = 16u * 1024u,
    .max_cache_pages   = 128u,           /* roadmap F4 retrofit (F3)      */
    .worker_policy     = DP_WORKER_SHARED,
    .display_mode      = DP_DISPLAY_LVGL_CHROME,
};

static const dp_app_manifest_t g_manifest_calls = {
    .name = "Calls",
    .psram_arena_bytes = 64u * 1024u,    /* roadmap F4 retrofit           */
    .sram_quota_bytes  = 8u * 1024u,
    .max_cache_pages   = 16u,            /* roadmap F4 retrofit (F3)      */
    .worker_policy     = DP_WORKER_SHARED,
    .display_mode      = DP_DISPLAY_LVGL_CHROME,
};

static const dp_app_manifest_t g_manifest_transit = {
    .name = "Transit",
    .psram_arena_bytes = 256u * 1024u,
    .sram_quota_bytes  = 8u * 1024u,
    .max_cache_pages   = 64u,
    .worker_policy     = DP_WORKER_SHARED,
    .display_mode      = DP_DISPLAY_LVGL_CHROME,
};

static const dp_app_manifest_t g_manifest_gameboy = {
    .name = "GameBoy",
    .psram_arena_bytes = 512u * 1024u,
    .sram_quota_bytes  = 16u * 1024u,
    .max_cache_pages   = 0,
    .worker_policy     = DP_WORKER_NONE,
    .display_mode      = DP_DISPLAY_EXCLUSIVE_PANEL,  /* the emulator (K4) */
};

static const dp_app_manifest_t *g_manifests[DP_APP__COUNT] = {
    [DP_APP_SYSTEM]     = &g_manifest_system,
    [DP_APP_MESSAGING]  = &g_manifest_messaging,
    [DP_APP_CALLS]      = &g_manifest_calls,
    [DP_APP_TRANSIT]    = &g_manifest_transit,
    [DP_APP_GAMEBOY]    = &g_manifest_gameboy,
    [DP_APP_TEST_EXCL]  = &dp_app_test_excl_manifest,
};

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
}

/* F5c: a memory-limit refusal is an event, not just an error string. The
 * hook lets the shell close the app and toast "<App> closed: memory
 * limit" — the refusal already names the app (set_err above). Only the
 * LIMIT refusals fire it: bad-args and closed-app failures are the
 * caller's bug, not an overrun the user should hear about. */
static void memory_violation(dp_app_id_t id)
{
    if (g_hooks.quota_violation) {
        g_hooks.quota_violation(id);
    }
}

static bool app_valid(dp_app_id_t id)
{
    return id >= 0 && id < DP_APP__COUNT;
}

/* Round up to a power-of-two alignment (align == 0 behaves as 1). */
static uint32_t align_up(uint32_t v, uint32_t align)
{
    if (align <= 1) return v;
    return (v + align - 1) & ~(align - 1);
}

static bool region_ok(size_t bytes, size_t align)
{
    if (bytes == 0 || bytes > 0x40000000u) return false;
    if (align == 0) return true;
    return (align & (align - 1)) == 0;   /* powers of two only */
}

/* ------------------------------------------------------------------ */
/* Kernel lifecycle                                                    */
/* ------------------------------------------------------------------ */

int dp_kernel_init(void)
{
    if (g_kernel_up) return 0;
    memset(g_app_objs, 0, sizeof g_app_objs);
    for (int i = 0; i < DP_APP__COUNT; i++) {
        g_app_objs[i].id = (dp_app_id_t)i;
        g_app_objs[i].manifest = g_manifests[i];
    }
    g_err[0] = '\0';
    g_io_drops = g_io_delivered = 0;
    g_arena = NULL;
    g_sram_pool = NULL;
    g_arena_cursor = g_sram_cursor = 0;
    g_foreground = g_exclusive = -1;
    g_excl_prev_screen = -1;
    memset(&g_hooks, 0, sizeof g_hooks);

    /* F3: the page cache and the streaming API come up BEFORE the worker —
     * a completion posted by the worker runs storage through them. Quotas
     * are wired from the manifests (Rule K5: the manifest is the single
     * source; the cache refuses with the manifest's name). */
    if (dp_page_cache_init() != 0) {
        set_err("kernel: page cache did not come up");
        return -1;
    }
    if (dp_stream_init() != 0) {
        set_err("kernel: stream layer did not come up");
        return -1;
    }
    for (int i = 0; i < DP_APP__COUNT; i++) {
        const dp_app_manifest_t *m = g_manifests[i];
        if (m) {
            dp_page_cache_set_quota((uint8_t)i, m->max_cache_pages, m->name);
        }
    }

    if (dp_workers_init() != 0) {
        set_err("kernel: io worker did not come up");
        return -1;
    }
    g_kernel_up = true;
    return 0;
}

void dp_kernel_shutdown(void)
{
    if (!g_kernel_up) return;
    if (g_foreground >= 0) dp_kernel_close((dp_app_id_t)g_foreground);
    if (g_exclusive >= 0) {
        /* shutdown path: no screen to hand back, just resume LVGL. */
        g_exclusive = -1;
        hal_display_flush_wait();
        lv_timer_enable(true);
    }
    dp_workers_deinit();
    /* F5a: the final directory flush. The worker is stopped, so this is
     * the only writer — it catches the last debounced window before power
     * off. Runtime persistence is the debounced worker step; this is the
     * belt-and-braces write at shutdown. */
    if (chat_dir_dirty()) {
        chat_dir_flush();
    }
    dp_stream_deinit();
    if (g_sram_pool) { dp_mem_free(g_sram_pool); g_sram_pool = NULL; }
    if (g_arena)     { dp_mem_free(g_arena);     g_arena = NULL; }
    g_arena_cursor = g_sram_cursor = 0;
    g_foreground = g_exclusive = -1;
    g_kernel_up = false;
}

void dp_kernel_set_hooks(const dp_kernel_hooks_t *hooks)
{
    if (!hooks) {
        memset(&g_hooks, 0, sizeof g_hooks);
        return;
    }
    g_hooks = *hooks;
}

/* Take the two regions on first use. Dynamic by decision (see the header
 * note): the static alternatives breach sram_static_iram_dram_max_bytes
 * (pool: +23 KB over 9,748 B headroom) or psram_static_bss_max_bytes
 * (arena: +208,836 B over 1,888,316 B headroom) at this HEAD. */
static bool ensure_regions(void)
{
    if (g_arena && g_sram_pool) return true;
    if (!g_sram_pool) {
        g_sram_pool = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_APP,
                                               DP_APP_SRAM_POOL_TOTAL_BYTES);
        if (!g_sram_pool) {
            set_err("kernel: 32 KB internal-SRAM pool allocation failed");
            return false;
        }
    }
    if (!g_arena) {
        g_arena = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_APP,
                                            DP_APP_ARENA_TOTAL_BYTES);
        if (!g_arena) {
            dp_mem_free(g_sram_pool);
            g_sram_pool = NULL;
            set_err("kernel: 2 MB PSRAM app arena allocation failed");
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Exclusive-panel mode (K4)                                           */
/* ------------------------------------------------------------------ */

static void drain_display(void)
{
    if (g_hooks.display_drain) {
        g_hooks.display_drain();
        return;
    }
    /* Default: the HAL's own drain. On the S3 the panel blit is already
     * synchronous per strip, so this waits out whatever the last flush left
     * in flight; the host backends have no async DMA and return at once. */
    (void)hal_display_flush_wait();
}

static void enter_exclusive(dp_app_t *app)
{
    g_excl_prev_screen = g_hooks.get_screen ? g_hooks.get_screen() : -1;
    drain_display();
    /* Pause, never destroy: lv_timer_enable(false) suspends the whole timer
     * dispatch (chrome timers, the wallpaper loop g_wp_timer, animations)
     * while every widget tree stays exactly as it was. Resume restores it. */
    lv_timer_enable(false);
    g_exclusive = (int)app->id;
}

static void exit_exclusive(void)
{
    if (g_exclusive < 0) return;
    g_exclusive = -1;
    drain_display();
    lv_timer_enable(true);
    if (g_hooks.restore_screen && g_excl_prev_screen >= 0) {
        g_hooks.restore_screen(g_excl_prev_screen);
    }
    g_excl_prev_screen = -1;
}

bool dp_kernel_exclusive_active(void)
{
    return g_exclusive >= 0;
}

/* ------------------------------------------------------------------ */
/* Launch / close / suspend / resume                                   */
/* ------------------------------------------------------------------ */

int dp_kernel_launch(dp_app_id_t id)
{
    if (!g_kernel_up) {
        set_err("kernel: not initialized");
        return -1;
    }
    if (!app_valid(id) || !g_manifests[id]) {
        set_err("kernel: bad app id %d", (int)id);
        return -1;
    }
    const dp_app_manifest_t *m = g_manifests[id];
    if (m->psram_arena_bytes > DP_APP_ARENA_MAX_BYTES ||
        m->sram_quota_bytes > DP_APP_SRAM_POOL_MAX_BYTES) {
        set_err("%s: manifest violates the kernel contract "
                "(arena %u > %u or sram %u > %u)", m->name,
                m->psram_arena_bytes, DP_APP_ARENA_MAX_BYTES,
                m->sram_quota_bytes, DP_APP_SRAM_POOL_MAX_BYTES);
        return -1;
    }

    /* K3: the foreground is one app. A launch closes whatever held it. */
    if (g_foreground >= 0) dp_kernel_close((dp_app_id_t)g_foreground);

    if (!ensure_regions()) return -1;

    struct dp_app *app = &g_app_objs[id];
    app->open = true;
    app->generation++;               /* a new session: old I/O is zombie   */
    app->arena_base = g_arena_cursor;
    app->sram_base  = g_sram_cursor;
    app->arena_used = app->sram_used = 0;
    g_foreground = (int)id;
    g_err[0] = '\0';

    if (m->display_mode == DP_DISPLAY_EXCLUSIVE_PANEL) {
        enter_exclusive(app);
    }

    if (m->on_open) {
        int rc = m->on_open(app);
        if (rc != 0) {
            /* Refused: roll the whole launch back, exclusive mode
             * included. free_all returns the arena/SRAM spans on_open
             * took and resets the app's streams + cache quota, and bumps
             * the generation (M27b/M27c) — without it a refused on_open
             * leaked its regions and stream slots. */
            if (g_exclusive == (int)id) exit_exclusive();
            dp_app_free_all(id);
            app->open = false;
            if (g_foreground == (int)id) g_foreground = -1;
            set_err("%s: on_open refused (%d)", m->name, rc);
            return -1;
        }
    }
    return 0;
}

void dp_kernel_close(dp_app_id_t id)
{
    if (!app_valid(id)) return;
    struct dp_app *app = &g_app_objs[id];
    if (!app->open) return;

    if (app->manifest && app->manifest->on_close) {
        app->manifest->on_close(app);
    }
    /* free_all returns the regions AND bumps the generation (M27c) — the
     * zombie contract: every queued completion tagged with the OLD
     * generation drops at delivery (dp_kernel_tick), so a late Core-0
     * completion from this generation can never reach the next occupant.
     * A closed app owns nothing afterwards. */
    dp_app_free_all(id);
    app->open = false;
    if (g_foreground == (int)id) g_foreground = -1;
    if (g_exclusive == (int)id) exit_exclusive();
}

int dp_kernel_suspend(dp_app_id_t id)
{
    if (!app_valid(id)) {
        set_err("kernel: bad app id %d", (int)id);
        return -1;
    }
    struct dp_app *app = &g_app_objs[id];
    if (!app->open) {
        set_err("%s: suspend on a closed app", app->manifest->name);
        return -1;
    }
    if (app->manifest->on_suspend) return app->manifest->on_suspend(app);
    return 0;
}

int dp_kernel_resume(dp_app_id_t id)
{
    if (!app_valid(id)) {
        set_err("kernel: bad app id %d", (int)id);
        return -1;
    }
    struct dp_app *app = &g_app_objs[id];
    if (!app->open) {
        set_err("%s: resume on a closed app", app->manifest->name);
        return -1;
    }
    if (app->manifest->on_resume) return app->manifest->on_resume(app);
    return 0;
}

int dp_kernel_foreground(void)
{
    return g_foreground;
}

/* ------------------------------------------------------------------ */
/* The tick (UI thread)                                                */
/* ------------------------------------------------------------------ */

void dp_kernel_tick(void)
{
    /* Exclusive mode: the kernel owns hal_input_poll() — keys go straight
     * to the app, and HAL_KEY_END is trapped HERE (the app never sees it)
     * to force the exit inside this same tick: one frame, <= 32 ms. */
    if (g_exclusive >= 0) {
        hal_input_event_t ev;
        while (hal_input_poll(&ev)) {
            if (ev.type != HAL_INPUT_KEY_DOWN) continue;
            hal_key_t key = ev.u.key;
            if (key == HAL_KEY_END) {
                int excl = g_exclusive;
                dp_kernel_close((dp_app_id_t)excl);
                break;   /* the app is gone; drain the rest of the ring    */
            }
            if (key < 0 || key >= HAL_KEY__COUNT) continue;
            struct dp_app *app = &g_app_objs[g_exclusive];
            if (app->open && app->manifest->on_key) {
                app->manifest->on_key(app, key);
            }
        }
        /* Touch events in exclusive mode: F4's apps own the panel raw; the
         * Phase 6 emulator adds its own touch routing when it exists. */
    }

    /* I/O completions: bounded per tick, generation-filtered. A completion
     * from a closed generation (app closed or relaunched since the post)
     * is dropped and counted — never delivered, never crashes. */
    dp_io_done_t done[DP_KERNEL_IO_PER_TICK];
    int n = dp_io_done_poll(done, DP_KERNEL_IO_PER_TICK);
    for (int i = 0; i < n; i++) {
        struct dp_app *app = NULL;
        if (app_valid(done[i].app)) app = &g_app_objs[done[i].app];
        if (!app || !app->open || done[i].generation != app->generation) {
            g_io_drops++;
            continue;
        }
        g_io_delivered++;
        if (app->manifest->on_io_done) app->manifest->on_io_done(app, &done[i]);
    }

    /* The exclusive app's frame hook: raw panel ownership (K4). Runs after
     * I/O delivery so an app can render what its worker just completed. */
    if (g_exclusive >= 0) {
        struct dp_app *app = &g_app_objs[g_exclusive];
        if (app->open && app->manifest->on_frame) app->manifest->on_frame(app);
    }
}

/* ------------------------------------------------------------------ */
/* Quota regions                                                       */
/* ------------------------------------------------------------------ */

const dp_app_manifest_t *dp_app_manifest(dp_app_id_t id)
{
    return app_valid(id) ? g_manifests[id] : NULL;
}

const char *dp_app_name(dp_app_id_t id)
{
    const dp_app_manifest_t *m = dp_app_manifest(id);
    return m ? m->name : "(invalid app)";
}

void *dp_app_arena_alloc(dp_app_id_t id, size_t bytes, size_t align)
{
    g_err[0] = '\0';
    if (!app_valid(id) || !g_manifests[id]) {
        set_err("kernel: bad app id %d", (int)id);
        return NULL;
    }
    struct dp_app *app = &g_app_objs[id];
    if (!app->open || !g_arena) {
        set_err("%s: arena alloc on a closed app", g_manifests[id]->name);
        return NULL;
    }
    if (!region_ok(bytes, align)) {
        set_err("%s: bad arena request (bytes=%u align=%u)",
                g_manifests[id]->name, (unsigned)bytes, (unsigned)align);
        return NULL;
    }
    uint32_t off = align_up(g_arena_cursor, (uint32_t)align);
    uint64_t end = (uint64_t)off + bytes;
    if (end > DP_APP_ARENA_TOTAL_BYTES) {
        set_err("%s: shared 2 MB arena exhausted (cursor %u + request %u)",
                g_manifests[id]->name, (unsigned)g_arena_cursor,
                (unsigned)bytes);
        memory_violation(id);
        return NULL;
    }
    /* M27d: the quota charges what the pool actually loses — the request
     * PLUS the alignment padding between the old cursor and `off`. */
    uint32_t charged = (uint32_t)end - g_arena_cursor;
    uint32_t quota = g_manifests[id]->psram_arena_bytes;
    if ((uint64_t)app->arena_used + charged > quota) {
        /* K5: the failure names the app that overran. */
        set_err("%s: psram arena quota %u B exceeded (used %u + request %u)",
                g_manifests[id]->name, quota,
                (unsigned)app->arena_used, charged);
        memory_violation(id);
        return NULL;
    }
    g_arena_cursor = (uint32_t)end;
    app->arena_used += charged;
    return g_arena + off;
}

void *dp_app_sram_alloc(dp_app_id_t id, size_t bytes, size_t align)
{
    g_err[0] = '\0';
    if (!app_valid(id) || !g_manifests[id]) {
        set_err("kernel: bad app id %d", (int)id);
        return NULL;
    }
    struct dp_app *app = &g_app_objs[id];
    if (!app->open || !g_sram_pool) {
        set_err("%s: sram alloc on a closed app", g_manifests[id]->name);
        return NULL;
    }
    if (!region_ok(bytes, align)) {
        set_err("%s: bad SRAM request (bytes=%u align=%u)",
                g_manifests[id]->name, (unsigned)bytes, (unsigned)align);
        return NULL;
    }
    uint32_t off = align_up(g_sram_cursor, (uint32_t)align);
    uint64_t end = (uint64_t)off + bytes;
    if (end > DP_APP_SRAM_POOL_TOTAL_BYTES) {
        set_err("%s: 32 KB SRAM pool exhausted (cursor %u + request %u)",
                g_manifests[id]->name, (unsigned)g_sram_cursor,
                (unsigned)bytes);
        memory_violation(id);
        return NULL;
    }
    /* M27d: same charging rule as the arena — request + padding. */
    uint32_t charged = (uint32_t)end - g_sram_cursor;
    uint32_t quota = g_manifests[id]->sram_quota_bytes;
    if ((uint64_t)app->sram_used + charged > quota) {
        set_err("%s: sram quota %u B exceeded (used %u + request %u)",
                g_manifests[id]->name, quota,
                (unsigned)app->sram_used, charged);
        memory_violation(id);
        return NULL;
    }
    g_sram_cursor = (uint32_t)end;
    app->sram_used += charged;
    return g_sram_pool + off;
}

void dp_app_free_all(dp_app_id_t id)
{
    if (!app_valid(id)) return;
    struct dp_app *app = &g_app_objs[id];
    if (!app->open) return;   /* already returned — free_all is idempotent */
    /* F3: the app's streams close and its pages return first — dirty ones
     * queue their write-back on the worker (UI thread context: the drain
     * resolves paths while the streams are still open). */
    dp_stream_app_reset((uint8_t)id);
    /* O(1) by construction: the foreground is one app (K3), so this app's
     * regions ARE the cursor span it took at launch. Restoring both cursors
     * returns every byte at once; there is no block list to walk. */
    g_arena_cursor = app->arena_base;
    g_sram_cursor  = app->sram_base;
    app->arena_used = app->sram_used = 0;
    /* M27c: the app's I/O identity dies with its regions — bump the
     * generation HERE so every free_all caller (not just
     * dp_kernel_close) retires in-flight completions from the old
     * session; the zombie contract belongs to free_all, not to one of
     * its callers. */
    app->generation++;
}

uint32_t dp_app_arena_used(dp_app_id_t id)
{
    return app_valid(id) ? g_app_objs[id].arena_used : 0;
}

uint32_t dp_app_sram_used(dp_app_id_t id)
{
    return app_valid(id) ? g_app_objs[id].sram_used : 0;
}

uint32_t dp_app_generation(dp_app_id_t id)
{
    return app_valid(id) ? g_app_objs[id].generation : 0;
}

const char *dp_kernel_last_error(void)
{
    return g_err;
}

uint32_t dp_kernel_io_drops(void)
{
    return g_io_drops;
}

uint32_t dp_kernel_io_delivered(void)
{
    return g_io_delivered;
}