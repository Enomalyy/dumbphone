/*
 * dp_stream.c — the page-streaming API over the page cache (Phase 4,
 * commit F3; Rules D1–D4).
 *
 * Three moving parts, one per thread:
 *
 *   UI thread    acquire_page(): pin-or-claim on the cache, queue the
 *                fetch / read-ahead on the pending list, return. It
 *                never reads storage, never waits — DP_PAGE_LOADING is
 *                the miss answer, and the completion (kernel-delivered
 *                to the app's on_io_done) is the wake-up.
 *   UI thread    the dirty-list drain: evictions and app resets queue
 *                slot numbers on the cache; HERE — while the stream is
 *                still open — each slot is resolved to its (tier, path)
 *                and appended to the write-back ring with a path
 *                snapshot. The worker never has to resolve a sid.
 *   worker       run_pending() / run_flush(): the only place storage
 *                I/O happens. hal_storage_read_at/write_at at page
 *                granularity straight into/out of the cache's static
 *                windows — no staging buffer, no 4 KB stack frame.
 *
 * Rule D4 lives in two places: acquire_page() refuses an UNCACHED
 * DP_TIER_SD page with DP_PAGE_ERR_MEDIA_ABSENT when the card is gone
 * (cached pages never consult the medium — the cache is RAM), and a
 * failed write-back frees the slot counted rather than wedging it.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#include "hal/hal_mem.h"      /* DP_BIG_BSS */
#include "hal/hal_storage.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"

/* ------------------------------------------------------------------ */
/* The stream registry                                                 */
/*                                                                     */
/* S3a/M19a: the registry is MUTATED on the UI thread (open/close/     */
/* app_reset/deinit) and READ on the Core-0 worker (run_pending's      */
/* liveness probe, run_io's resolve) with no locking pre-fix — a torn  */
/* read of tier/path could send the worker to the wrong medium, and a  */
/* freed entry could be read mid-reuse. Every access is now under the  */
/* registry lock, and pending units carry their OWN (tier, path, owner)*/
/* snapshot taken at push time, so the worker's I/O path never touches */
/* the registry at all — the liveness probe is its only touch.         */
/* ------------------------------------------------------------------ */

#if defined(ESP_PLATFORM)
static portMUX_TYPE g_reg_lock = portMUX_INITIALIZER_UNLOCKED;
#define REG_LOCK()   portENTER_CRITICAL(&g_reg_lock)
#define REG_UNLOCK() portEXIT_CRITICAL(&g_reg_lock)
#else
#include <pthread.h>
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
#define REG_LOCK()   pthread_mutex_lock(&g_reg_lock)
#define REG_UNLOCK() pthread_mutex_unlock(&g_reg_lock)
#endif

typedef struct {
    uint32_t sid;             /* monotonic from 1; never reused         */
    bool     in_use;
    uint8_t  tier;            /* dp_tier_t                              */
    uint8_t  owner_app;
    uint16_t generation;
    char     path[DP_STREAM_PATH_MAX];
} dp_stream_ent_t;

static DP_BIG_BSS dp_stream_ent_t g_streams[DP_STREAM_MAX];
static uint32_t g_sid_next = 1;
static bool g_stream_up;

bool dp_stream_is_up(void)
{
    return g_stream_up;
}

/* ------------------------------------------------------------------ */
/* The pending list (UI thread produces, worker consumes)              */
/* ------------------------------------------------------------------ */

#define DP_PEND_DEPTH 32u
#define DP_PEND_MASK  (DP_PEND_DEPTH - 1)
static DP_BIG_BSS dp_stream_pending_t g_pend[DP_PEND_DEPTH];
static _Atomic uint32_t g_pend_head;   /* UI thread  */
static _Atomic uint32_t g_pend_tail;   /* worker     */

static bool pend_push(const dp_stream_pending_t *item)
{
    uint32_t h = atomic_load_explicit(&g_pend_head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_pend_tail, memory_order_acquire);
    if (h - t >= DP_PEND_DEPTH) return false;
    g_pend[h & DP_PEND_MASK] = *item;
    atomic_store_explicit(&g_pend_head, h + 1, memory_order_release);
    return true;
}

/* ------------------------------------------------------------------ */
/* The write-back ring (UI thread produces with path snapshots,        */
/* worker consumes)                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t slot;
    uint8_t  app;
    uint8_t  tier;
    uint16_t generation;
    uint32_t sid;
    uint32_t page_no;
    char     path[DP_STREAM_PATH_MAX];
} dp_stream_flush_ent_t;

#define DP_FLUSH_DEPTH 32u
#define DP_FLUSH_MASK  (DP_FLUSH_DEPTH - 1)
static DP_BIG_BSS dp_stream_flush_ent_t g_flush[DP_FLUSH_DEPTH];
static _Atomic uint32_t g_flush_head;  /* UI thread  */
static _Atomic uint32_t g_flush_tail;  /* worker     */

static bool flush_push(const dp_stream_flush_ent_t *item)
{
    uint32_t h = atomic_load_explicit(&g_flush_head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_flush_tail, memory_order_acquire);
    if (h - t >= DP_FLUSH_DEPTH) return false;
    g_flush[h & DP_FLUSH_MASK] = *item;
    atomic_store_explicit(&g_flush_head, h + 1, memory_order_release);
    return true;
}

/* ------------------------------------------------------------------ */
/* Stats (atomic: the UI thread and the worker both increment)         */
/* ------------------------------------------------------------------ */

static _Atomic uint32_t s_hits, s_misses, s_loads, s_pf_posted,
                      s_pf_done, s_pf_skipped, s_flushes, s_media_absent,
                      s_quota_errors;

void dp_stream_stats(dp_stream_stats_t *out)
{
    if (!out) return;
    out->hits           = atomic_load_explicit(&s_hits, memory_order_relaxed);
    out->misses         = atomic_load_explicit(&s_misses, memory_order_relaxed);
    out->loads          = atomic_load_explicit(&s_loads, memory_order_relaxed);
    out->prefetch_posted = atomic_load_explicit(&s_pf_posted, memory_order_relaxed);
    out->prefetch_done  = atomic_load_explicit(&s_pf_done, memory_order_relaxed);
    out->prefetch_skipped = atomic_load_explicit(&s_pf_skipped, memory_order_relaxed);
    out->flushes        = atomic_load_explicit(&s_flushes, memory_order_relaxed);
    out->media_absent   = atomic_load_explicit(&s_media_absent, memory_order_relaxed);
    out->quota_errors   = atomic_load_explicit(&s_quota_errors, memory_order_relaxed);
}

void dp_stream_reset_stats(void)
{
    atomic_store_explicit(&s_hits, 0, memory_order_relaxed);
    atomic_store_explicit(&s_misses, 0, memory_order_relaxed);
    atomic_store_explicit(&s_loads, 0, memory_order_relaxed);
    atomic_store_explicit(&s_pf_posted, 0, memory_order_relaxed);
    atomic_store_explicit(&s_pf_done, 0, memory_order_relaxed);
    atomic_store_explicit(&s_pf_skipped, 0, memory_order_relaxed);
    atomic_store_explicit(&s_flushes, 0, memory_order_relaxed);
    atomic_store_explicit(&s_media_absent, 0, memory_order_relaxed);
    atomic_store_explicit(&s_quota_errors, 0, memory_order_relaxed);
}

#define STAT_INC(counter) atomic_fetch_add_explicit(&(counter), 1, \
                                    memory_order_relaxed)

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

int dp_stream_init(void)
{
    memset(g_streams, 0, sizeof g_streams);
    atomic_store_explicit(&g_pend_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_pend_tail, 0, memory_order_relaxed);
    atomic_store_explicit(&g_flush_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_flush_tail, 0, memory_order_relaxed);
    g_sid_next = 1;
    dp_stream_reset_stats();
    g_stream_up = true;
    return 0;
}

void dp_stream_deinit(void)
{
    /* Drop every stream and every queued unit: a deinit mid-flight must
     * not leave the worker chasing ghosts. */
    g_stream_up = false;
    REG_LOCK();
    for (uint32_t i = 0; i < DP_STREAM_MAX; i++) {
        g_streams[i].in_use = false;
    }
    REG_UNLOCK();
    atomic_store_explicit(&g_pend_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_pend_tail, 0, memory_order_relaxed);
    atomic_store_explicit(&g_flush_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_flush_tail, 0, memory_order_relaxed);
}

/* M19a: the locked snapshot the worker-facing paths consume. The entry
 * is copied out under the lock; the caller then works off the copy.
 * Paths are NUL-terminated inside the fixed array (snprintf'd at open),
 * so a memcpy is exact. */
typedef struct {
    uint32_t sid;
    uint8_t  tier;
    uint8_t  owner_app;
    uint16_t generation;
    char     path[DP_STREAM_PATH_MAX];
} dp_stream_snap_t;

static bool resolve_snapshot(uint32_t sid, dp_stream_snap_t *out)
{
    if (!out) return false;
    out->sid = 0;
    REG_LOCK();
    for (uint32_t i = 0; i < DP_STREAM_MAX; i++) {
        const dp_stream_ent_t *e = &g_streams[i];
        if (e->in_use && e->sid == sid) {
            out->sid        = e->sid;
            out->tier       = e->tier;
            out->owner_app  = e->owner_app;
            out->generation = e->generation;
            memcpy(out->path, e->path, sizeof out->path);
            break;
        }
    }
    REG_UNLOCK();
    return out->sid != 0;
}

/* M19b: the worker's liveness probe — the ONLY registry touch a pending
 * unit makes. A fetch whose stream closed still resolves its claim
 * (install-failed) instead of wedging the slot in LOADING. */
static bool stream_alive(uint32_t sid)
{
    dp_stream_snap_t snap;
    return resolve_snapshot(sid, &snap);
}

/* Write one dirty slot back to its stream's medium (tier+path arrive as
 * the caller's snapshot — S3a/M19a). */
static int writeback_path(uint8_t tier, const char *path, uint32_t slot,
                          uint32_t page_no);

/* Read one page from the medium straight into the claimed slot
 * (S3a/M19a: tier+path arrive as the pending unit's snapshot). */
static int read_page_into_path(uint8_t tier, const char *path,
                               uint32_t slot, uint32_t page_no);

static bool flush_ring_room(void)
{
    uint32_t h = atomic_load_explicit(&g_flush_head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_flush_tail, memory_order_acquire);
    return h - t < DP_FLUSH_DEPTH;
}

int dp_stream_open(const dp_stream_desc_t *desc, uint32_t *sid)
{
    if (!desc || !sid || !g_stream_up) return -1;
    if (desc->tier != DP_TIER_FLASH && desc->tier != DP_TIER_SD) return -1;
    if (desc->path[0] == '\0') return -1;
    /* Build the entry OUTSIDE the lock (the path snprintf is the only
     * heavy part), then install it under the registry lock (M19a). */
    dp_stream_ent_t ent;
    memset(&ent, 0, sizeof ent);
    ent.in_use     = true;
    ent.tier       = desc->tier;
    ent.owner_app  = desc->owner_app;
    ent.generation = desc->generation;
    snprintf(ent.path, sizeof ent.path, "%s", desc->path);
    REG_LOCK();
    dp_stream_ent_t *free_ent = NULL;
    for (uint32_t i = 0; i < DP_STREAM_MAX; i++) {
        if (!g_streams[i].in_use) { free_ent = &g_streams[i]; break; }
    }
    if (free_ent) {
        ent.sid = g_sid_next++;
        *free_ent = ent;
    }
    REG_UNLOCK();
    if (!free_ent) return -1;   /* the table is full: close something first */
    *sid = ent.sid;
    return 0;
}

/* ------------------------------------------------------------------ */
/* The dirty-list drain (UI thread): slot numbers -> path snapshots    */
/* ------------------------------------------------------------------ */

static void drain_dirty_list(void)
{
    uint32_t slot;
    /* Room BEFORE taking (audit B6): the ring is SPSC — the worker only
     * ever advances the tail — so a push that passes this check cannot
     * fail, and a drain that runs out of room simply stops: the slots
     * stay on the dirty list for the next drain. The old failure path
     * popped an unrelated slot, moved g_flush_head backwards and
     * flush_done()'d the wrong slot, losing write-backs and wedging
     * slots DIRTY+flush_pending forever. */
    while (flush_ring_room() && dp_page_cache_take_dirty(&slot)) {
        const dp_page_meta_t *m = dp_page_cache_meta(slot);
        if (!m) continue;
        dp_stream_snap_t snap;
        if (!resolve_snapshot(m->stream_id, &snap)) {
            /* The stream closed before the write-back could be queued:
             * the page cannot be written back — free it, counted. */
            dp_page_cache_flush_done(slot, false);
            continue;
        }
        dp_stream_flush_ent_t f = {
            .slot       = slot,
            .app        = m->owner_app,
            .tier       = m->tier,
            .generation = m->generation,
            .sid        = m->stream_id,
            .page_no    = m->page_no,
        };
        memcpy(f.path, snap.path, sizeof f.path);
        if (!flush_push(&f)) {
            /* Unreachable with a single producer; if it ever happens,
             * hand the slot back to the dirty list untouched and stop
             * — never free it, never move the head. */
            dp_page_cache_requeue_dirty(slot);
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* UI thread: acquire / release / dirty                                */
/* ------------------------------------------------------------------ */

/* Queue up to two directional read-ahead units (Rule D3: the worker
 * reads ahead in the direction of travel, never demands). S3a/M19a: the
 * unit carries the (tier, path, owner) snapshot — the worker never
 * resolves the registry for it. */
static void queue_readahead(const dp_stream_snap_t *snap, uint32_t page_no,
                            int dir)
{
    if (dir == 0) return;
    for (int k = 1; k <= 2; k++) {
        int64_t nb = (int64_t)page_no + (int64_t)dir * k;
        if (nb < 0) continue;
        if (nb > 0xFFFFFFFFll) break;
        if (dp_page_cache_has(snap->sid, (uint32_t)nb)) {
            STAT_INC(s_pf_skipped);
            continue;
        }
        dp_stream_pending_t p = {
            .op         = 1,          /* prefetch */
            .app        = snap->owner_app,
            .tier       = snap->tier,
            .generation = snap->generation,
            .sid        = snap->sid,
            .page_no    = (uint32_t)nb,
            .slot       = 0,          /* the worker claims */
        };
        memcpy(p.path, snap->path, sizeof p.path);
        if (!pend_push(&p)) {
            STAT_INC(s_pf_skipped);   /* the list is full: best-effort */
            continue;
        }
        STAT_INC(s_pf_posted);
    }
}

dp_page_status_t dp_stream_acquire_page(uint32_t sid, uint32_t page_no,
                                        int prefetch_dir,
                                        const void **data,
                                        uint32_t *handle)
{
    if (data) *data = NULL;
    if (handle) *handle = 0;
    /* M19a: resolve into a snapshot — everything pushed to the worker
     * from here carries it, and the worker's I/O never touches the
     * registry. */
    dp_stream_snap_t snap;
    if (!resolve_snapshot(sid, &snap)) return DP_PAGE_ERR_NO_STREAM;

    /* Rule D4: an ejected card is absence, not empty. Cached pages never
     * consult the medium (the cache is RAM) — only an uncached fetch
     * does, and it refuses here, without posting anything. */
    if (snap.tier == DP_TIER_SD && !hal_storage_present(HAL_STORAGE_SD) &&
        !dp_page_cache_has(sid, page_no)) {
        STAT_INC(s_media_absent);
        return DP_PAGE_ERR_MEDIA_ABSENT;
    }

    bool claimed = false;
    dp_page_status_t st = dp_page_cache_pin(snap.owner_app, snap.generation,
                                            sid, snap.tier, page_no,
                                            data, handle, &claimed);
    /* Whatever the outcome, evictions may have queued dirty slots:
     * resolve them to path snapshots while the stream is open. */
    drain_dirty_list();

    switch (st) {
    case DP_PAGE_OK:
        STAT_INC(s_hits);
        queue_readahead(&snap, page_no, prefetch_dir);
        return DP_PAGE_OK;
    case DP_PAGE_LOADING:
        STAT_INC(s_misses);
        if (claimed) {
            /* Exactly one fetch per claim: the completion wakes the app.
             * S3a/M19a: the unit carries its own (tier, path, owner). */
            dp_stream_pending_t p = {
                .op         = 0,          /* fetch */
                .app        = snap.owner_app,
                .tier       = snap.tier,
                .generation = snap.generation,
                .sid        = sid,
                .page_no    = page_no,
                .slot       = *handle ? dp_page_handle_slot(*handle) : 0,
            };
            memcpy(p.path, snap.path, sizeof p.path);
            if (!pend_push(&p)) {
                /* The pending list is full: drop the claim so the slot
                 * does not wedge in LOADING; the app retries. */
                dp_page_cache_install(p.slot, snap.owner_app, sid, page_no,
                                      false);
            }
        }
        return DP_PAGE_LOADING;
    case DP_PAGE_ERR_QUOTA:
        STAT_INC(s_quota_errors);
        return st;
    default:
        return st;
    }
}

int dp_stream_release_page(uint32_t handle)
{
    dp_page_cache_release(handle);
    return 0;
}

int dp_stream_dirty_page(uint32_t handle)
{
    dp_page_cache_mark_dirty(handle);
    return 0;
}

int dp_stream_close(uint32_t sid)
{
    dp_stream_snap_t snap;
    if (!resolve_snapshot(sid, &snap)) return -1;
    /* Force-flush the stream's dirty pages BEFORE the entry goes away:
     * the write-back ring carries the path snapshot, so a later flush
     * never depends on this entry surviving. */
    uint32_t slot;
    while (dp_page_cache_take_dirty_for(sid, &slot)) {
        if (!flush_ring_room()) {
            dp_page_cache_flush_done(slot, false);
            continue;
        }
        dp_stream_flush_ent_t f = {
            .slot       = slot,
            .app        = snap.owner_app,
            .tier       = snap.tier,
            .generation = snap.generation,
            .sid        = sid,
            .page_no    = dp_page_cache_meta(slot)->page_no,
        };
        memcpy(f.path, snap.path, sizeof f.path);
        flush_push(&f);   /* room checked: cannot fail here */
    }
    drain_dirty_list();
    /* M19a: the registry write is locked — the worker's liveness probe
     * and resolve_snapshot read the registry concurrently. */
    REG_LOCK();
    for (uint32_t i = 0; i < DP_STREAM_MAX; i++) {
        if (g_streams[i].in_use && g_streams[i].sid == sid) {
            g_streams[i].in_use = false;
        }
    }
    REG_UNLOCK();
    return 0;
}

void dp_stream_app_reset(uint8_t app)
{
    /* Pages first (they queue dirty slots while the streams still
     * resolve), then the drain, then the streams (locked, M19a). */
    dp_page_cache_app_reset(app);
    drain_dirty_list();
    REG_LOCK();
    for (uint32_t i = 0; i < DP_STREAM_MAX; i++) {
        if (g_streams[i].in_use && g_streams[i].owner_app == app) {
            g_streams[i].in_use = false;
        }
    }
    REG_UNLOCK();
}

/* ------------------------------------------------------------------ */
/* Worker drain API                                                    */
/* ------------------------------------------------------------------ */

bool dp_stream_take_pending(dp_stream_pending_t *out)
{
    if (!out) return false;
    uint32_t t = atomic_load_explicit(&g_pend_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_pend_head, memory_order_acquire);
    if (t == h) return false;
    *out = g_pend[t & DP_PEND_MASK];
    atomic_store_explicit(&g_pend_tail, t + 1, memory_order_release);
    return true;
}

bool dp_stream_pending_empty(void)
{
    uint32_t t = atomic_load_explicit(&g_pend_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_pend_head, memory_order_acquire);
    return t == h;
}

/* Read one page from the medium straight into the claimed slot.
 * Returns the dp_io_status_t; the caller installs per the result.
 * S3a/M19a: tier+path arrive as the pending unit's snapshot — the
 * worker never touches the registry for the I/O itself. */
static int read_page_into_path(uint8_t tier, const char *path,
                               uint32_t slot, uint32_t page_no)
{
    uint8_t *dst = dp_page_cache_data(slot);
    if (!dst) return DP_STREAM_IO_ERR_IO;
    hal_storage_part_t part = hal_storage_part_of_tier(tier);
    if (!hal_storage_present(part)) return DP_STREAM_IO_ERR_MEDIA_ABSENT;

    size_t got = 0;
    int rc = hal_storage_read_at(part, path,
                                 (uint64_t)page_no * DP_PAGE_BYTES,
                                 dst, DP_PAGE_BYTES, &got);
    if (rc != 0) return DP_STREAM_IO_ERR_IO;
    if (got == 0) return DP_STREAM_IO_ERR_NO_PAGE;   /* beyond end-of-file */
    if (got < DP_PAGE_BYTES) {
        /* Partial last page: zero-fill the tail so a page is always a
         * full 4096 B window (the store's page format owns the rest). */
        memset(dst + got, 0, DP_PAGE_BYTES - got);
    }
    return DP_STREAM_IO_OK;
}

void dp_stream_run_pending(const dp_stream_pending_t *p, int *out_status)
{
    if (!p) { if (out_status) *out_status = DP_STREAM_IO_ERR_ARGS; return; }
    /* M19b: the liveness probe is the unit's ONLY registry touch — the
     * I/O itself runs off the push-time snapshot (M19a). A fetch whose
     * stream closed while it sat in the list STILL RESOLVES its claim:
     * the slot is install-failed (freed, quota back), never left wedged
     * in LOADING with its quota leaked. Pre-fix the early return on a
     * dead sid skipped the install entirely. */
    bool alive = stream_alive(p->sid);
    if (p->op == 0) {
        /* Fetch (a miss the UI thread claimed). */
        int status;
        if (!alive) {
            status = DP_STREAM_IO_ERR_NO_BACKEND;
        } else {
            status = read_page_into_path(p->tier, p->path, p->slot,
                                         p->page_no);
        }
        dp_page_cache_install(p->slot, p->app, p->sid, p->page_no,
                              status == DP_STREAM_IO_OK);
        STAT_INC(s_loads);
        if (out_status) *out_status = status;
        return;
    }
    /* Read-ahead (Rule D3): best-effort, silent about failure.
     * claim() hands back the slot's encoded handle (0 = no slot). */
    if (!alive) {
        STAT_INC(s_pf_skipped);
        if (out_status) *out_status = DP_STREAM_IO_OK;
        return;
    }
    uint32_t handle = dp_page_cache_claim(p->app, p->generation,
                                          p->sid, p->tier, p->page_no);
    if (handle == 0) {
        STAT_INC(s_pf_skipped);
        if (out_status) *out_status = DP_STREAM_IO_OK;
        return;
    }
    uint32_t slot = dp_page_handle_slot(handle);
    int status = read_page_into_path(p->tier, p->path, slot, p->page_no);
    dp_page_cache_install(slot, p->app, p->sid, p->page_no,
                          status == DP_STREAM_IO_OK);
    if (status == DP_STREAM_IO_OK) STAT_INC(s_pf_done);
    else STAT_INC(s_pf_skipped);
    if (out_status) *out_status = status;
}

int dp_stream_run_io(uint8_t op, uint8_t app, uint16_t generation,
                     uint32_t sid, uint32_t page_no, int prefetch_dir)
{
    (void)generation;
    (void)prefetch_dir;
    /* M19a: snapshot first — the pending unit (and the flush path below)
     * carry tier/path from here; the registry is never read again on
     * this thread for the I/O. */
    dp_stream_snap_t snap;
    if (!resolve_snapshot(sid, &snap)) return DP_STREAM_IO_ERR_NO_BACKEND;
    if (op == DP_STREAM_OP_READ_PAGE || op == DP_STREAM_OP_PREFETCH_PAGE) {
        dp_stream_pending_t p = {
            .op         = op == DP_STREAM_OP_READ_PAGE ? 0 : 1,
            .app        = app,
            .tier       = snap.tier,
            .generation = generation,
            .sid        = sid,
            .page_no    = page_no,
            .slot       = 0,
        };
        memcpy(p.path, snap.path, sizeof p.path);
        if (op == DP_STREAM_OP_READ_PAGE) {
            /* An externally posted read claims its own slot.
             * claim() hands back the encoded handle (0 = no slot, B4). */
            uint32_t handle = dp_page_cache_claim(app, generation, sid,
                                                  snap.tier, page_no);
            if (handle == 0) return DP_STREAM_IO_ERR_NO_SLOT;
            p.slot = dp_page_handle_slot(handle);
        }
        int status = DP_STREAM_IO_OK;
        dp_stream_run_pending(&p, &status);
        return status;
    }
    if (op == DP_STREAM_OP_FLUSH_PAGE) {
        /* External flush request: write one dirty page back. */
        uint32_t slot;
        if (!dp_page_cache_find(sid, page_no, &slot)) return DP_STREAM_IO_ERR_NO_PAGE;
        if (dp_page_cache_is_stale(slot)) {
            /* B8: the medium holds newer content (a seal/eviction flush
             * wrote behind the cache's back) — writing the cache copy
             * would destroy it. Drop the superseded page instead. */
            dp_page_cache_invalidate(sid, page_no);
            return DP_STREAM_IO_OK;
        }
        const dp_page_meta_t *m = dp_page_cache_meta(slot);
        if (!m || m->state != DP_PAGE_STATE_DIRTY) return DP_STREAM_IO_ERR_IO;
        int status = writeback_path(snap.tier, snap.path, slot, page_no);
        if (status == DP_STREAM_IO_OK) dp_page_cache_mark_clean(slot);
        return status;
    }
    return DP_STREAM_IO_ERR_BAD_OP;
}

/* Write one claimed slot back to its medium (S3a/M19a: tier+path arrive
 * as the caller's snapshot). */
static int writeback_path(uint8_t tier, const char *path, uint32_t slot,
                          uint32_t page_no)
{
    const uint8_t *src = dp_page_cache_data(slot);
    if (!src) return DP_STREAM_IO_ERR_IO;
    hal_storage_part_t part = hal_storage_part_of_tier(tier);
    if (!hal_storage_present(part)) return DP_STREAM_IO_ERR_MEDIA_ABSENT;
    int rc = hal_storage_write_at(part, path,
                                  (uint64_t)page_no * DP_PAGE_BYTES,
                                  src, DP_PAGE_BYTES);
    return rc == 0 ? DP_STREAM_IO_OK : DP_STREAM_IO_ERR_IO;
}

bool dp_stream_take_flush(dp_stream_flush_t *out)
{
    if (!out) return false;
    uint32_t t = atomic_load_explicit(&g_flush_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_flush_head, memory_order_acquire);
    if (t == h) return false;
    const dp_stream_flush_ent_t *e = &g_flush[t & DP_FLUSH_MASK];
    out->slot       = e->slot;
    out->app        = e->app;
    out->tier       = e->tier;
    out->generation = e->generation;
    out->sid        = e->sid;
    out->page_no    = e->page_no;
    snprintf(out->path, sizeof out->path, "%s", e->path);
    atomic_store_explicit(&g_flush_tail, t + 1, memory_order_release);
    return true;
}

bool dp_stream_flush_empty(void)
{
    uint32_t t = atomic_load_explicit(&g_flush_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_flush_head, memory_order_acquire);
    return t == h;
}

/* Test seams (S2 B6): the UI-thread drain body, and a read-only view of
 * the flush ring's counters. The drain is safe to call at any time —
 * acquire/close/app_reset call it anyway; both counters are atomics. */
void dp_stream_drain_dirty_now(void)
{
    drain_dirty_list();
}

void dp_stream_flush_ring_state(uint32_t *head, uint32_t *tail)
{
    if (head) *head = atomic_load_explicit(&g_flush_head, memory_order_relaxed);
    if (tail) *tail = atomic_load_explicit(&g_flush_tail, memory_order_relaxed);
}

bool dp_stream_run_flush(const dp_stream_flush_t *f)
{
    if (!f) return false;
    /* B8: a STALE page's write-back is SKIPPED — the medium holds newer
     * content (the invalidate that marked it stale came from a medium
     * write). Writing the cache copy back would destroy that newer
     * content. The flush still ends the worker's ownership: flush_done()
     * frees the slot (or defers to the owner's last unpin when pinned). */
    bool stale = dp_page_cache_is_stale(f->slot);
    bool ok = false;
    if (stale) {
        ok = true;   /* the desired end state holds: medium authoritative */
    } else {
        hal_storage_part_t part = hal_storage_part_of_tier(f->tier);
        if (hal_storage_present(part)) {
            const uint8_t *src = dp_page_cache_data(f->slot);
            if (src) {
                ok = hal_storage_write_at(part, f->path,
                                          (uint64_t)f->page_no * DP_PAGE_BYTES,
                                          src, DP_PAGE_BYTES) == 0;
            }
        }
    }
    dp_page_cache_flush_done(f->slot, ok);
    if (ok && !stale) STAT_INC(s_flushes);
    return ok;
}