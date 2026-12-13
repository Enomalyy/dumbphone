/*
 * dp_page_cache.c — the 1.0 MB PSRAM page cache (Phase 4, commit F3).
 *
 * See dp_page_cache.h for the contract and the eviction policy. The
 * shape in one paragraph: 256 fixed slots of 4096 B (g_page_mem,
 * DP_BIG_BSS — PSRAM on the S3), a parallel metadata table (also
 * DP_BIG_BSS: the ~9.7 KB of internal-SRAM headroom cannot carry it),
 * per-app claimed counters, a global LRU clock, and a 64-deep flush
 * list through which every evicted DIRTY page passes on its way to the
 * worker's write-back. Storage I/O never happens under the lock and
 * never happens on the thread that called pin() — pin() claims a slot
 * and returns; the Core-0 worker does the read.
 *
 * Quota accounting counts CLAIMED pages (LOADING + VALID + DIRTY), so
 * an app can never overshoot its manifest's max_cache_pages even with
 * fetches in flight: the claim itself is the reservation.
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else
#include <pthread.h>
#endif

#include "hal/hal_mem.h"      /* DP_BIG_BSS */
#include "model/dp_page_cache.h"

/* The cache never includes kernel/dp_app.h (model must not depend on the
 * kernel boundary): app ids arrive as plain uint8_t and are clamped to
 * this ceiling. Every real dp_app_id_t fits. */
#define DP_CACHE_MAX_APPS 8

#define DP_PAGE_CACHE_FLUSH_DEPTH 64   /* pending write-backs (power of 2) */

/* ------------------------------------------------------------------ */
/* The statics — PSRAM on the S3, plain .bss on host/web               */
/* ------------------------------------------------------------------ */

static DP_BIG_BSS uint8_t g_page_mem[DP_PAGE_CACHE_PAGES][DP_PAGE_BYTES];
static DP_BIG_BSS dp_page_meta_t g_meta[DP_PAGE_CACHE_PAGES];

static uint32_t g_quota[DP_CACHE_MAX_APPS];
static uint32_t g_claimed[DP_CACHE_MAX_APPS];   /* LOADING+VALID+DIRTY     */
static const char *g_names[DP_CACHE_MAX_APPS];  /* K5: refusals name them  */
static uint32_t g_lru_clock;
static bool g_cache_up;
static char g_err[128];

/* F5c: a quota refusal is an event. The shell registers this at init and
 * turns the refusal into the visible outcome it owes the user (close the
 * app, toast "<App> closed: memory limit"). Fired AFTER the lock is
 * released — the handler may call back into the cache. */
static dp_page_cache_violation_cb g_violation_cb;

static void fire_violation(uint8_t app)
{
    if (g_violation_cb) {
        g_violation_cb(app, app < DP_CACHE_MAX_APPS ? g_names[app] : NULL);
    }
}

void dp_page_cache_set_violation_cb(dp_page_cache_violation_cb cb)
{
    g_violation_cb = cb;
}

/* The dirty list: slot NUMBERS only (dp_stream resolves the paths while
 * the streams are still open — see dp_page_cache.h). Single producer
 * (the UI thread — eviction and app_reset), single consumer (the worker
 * via dp_stream). Same lock-free SPSC shape as the kernel's I/O queues. */
#define DP_FLQ_HEAD 64u
#define DP_FLQ_MASK (DP_FLQ_HEAD - 1)
static DP_BIG_BSS uint32_t g_dirty_q[DP_FLQ_HEAD];
static _Atomic uint32_t g_flq_head;   /* producer */
static _Atomic uint32_t g_flq_tail;   /* consumer */
static uint32_t g_flush_drops;        /* queue overflow / lost writes      */

/* ------------------------------------------------------------------ */
/* The cache lock (S3a/M18d). Critical sections are pointer-chasing    */
/* only — no I/O, no allocation — so a section is bounded by a handful */
/* of instructions (worst case: the 2x256-slot eviction scan).         */
/*                                                                     */
/* Pre-fix this was a raw spinlock. A raw spinlock cannot stop a       */
/* same-core higher-priority task from pre-empting the HOLDER while it */
/* holds the lock and a lower-priority task spins for it — the classic */
/* priority-inversion deadlock (audit item 18(d)). On the S3 the lock  */
/* is a portMUX: the holder is uninterruptible for the section's       */
/* duration, so no same-core task can pre-empt it mid-section, and     */
/* ISRs that bump the same state simply wait a bounded number of       */
/* instructions. Precedent: dp_mem_budget.c's allocator lock.          */
/* Not host-reproducible — host threads schedule fairly and the race   */
/* window is nanoseconds (see the S3a report). On host/web a pthread   */
/* mutex guards the same sections; the TSAN target exercises it.       */
/* ------------------------------------------------------------------ */

#if defined(ESP_PLATFORM)
static portMUX_TYPE g_cache_lock = portMUX_INITIALIZER_UNLOCKED;
static void cache_lock(void)   { portENTER_CRITICAL(&g_cache_lock); }
static void cache_unlock(void) { portEXIT_CRITICAL(&g_cache_lock); }
#else
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static void cache_lock(void)   { pthread_mutex_lock(&g_cache_lock); }
static void cache_unlock(void) { pthread_mutex_unlock(&g_cache_lock); }
#endif

static void set_err(uint8_t app, uint32_t quota, uint32_t claimed)
{
    /* K5: the refusal names the app that overran. */
    const char *name = app < DP_CACHE_MAX_APPS ? g_names[app] : NULL;
    snprintf(g_err, sizeof g_err,
             "%s: page cache quota %" PRIu32 " pages exceeded (claimed %" PRIu32 ")",
             name ? name : "(app)", quota, claimed);
}

static uint8_t clamp_app(uint8_t app)
{
    return app < DP_CACHE_MAX_APPS ? app : (uint8_t)(DP_CACHE_MAX_APPS - 1);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

int dp_page_cache_init(void)
{
    cache_lock();
    memset(g_meta, 0, sizeof g_meta);          /* state 0 == FREE         */
    memset(g_quota, 0, sizeof g_quota);
    memset(g_claimed, 0, sizeof g_claimed);
    memset(g_names, 0, sizeof g_names);
    g_lru_clock = 0;
    g_err[0] = '\0';
    g_violation_cb = NULL;
    atomic_store_explicit(&g_flq_head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_flq_tail, 0, memory_order_relaxed);
    g_flush_drops = 0;
    g_cache_up = true;
    cache_unlock();
    return 0;
}

void dp_page_cache_set_quota(uint8_t app, uint32_t max_pages,
                             const char *name)
{
    app = clamp_app(app);
    cache_lock();
    g_quota[app] = max_pages;
    if (name) g_names[app] = name;
    cache_unlock();
}

bool dp_page_cache_is_up(void)
{
    return g_cache_up;
}

uint32_t dp_page_cache_quota(uint8_t app)
{
    return app < DP_CACHE_MAX_APPS ? g_quota[app] : 0;
}

/* ------------------------------------------------------------------ */
/* Internal helpers (callers hold the lock)                            */
/* ------------------------------------------------------------------ */

static bool meta_matches(uint32_t slot, uint32_t sid, uint32_t page_no)
{
    return g_meta[slot].state != DP_PAGE_STATE_FREE &&
           g_meta[slot].stream_id == sid &&
           g_meta[slot].page_no == page_no;
}

static bool find_page(uint32_t sid, uint32_t page_no, uint32_t *slot_out)
{
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
        if (meta_matches(i, sid, page_no)) {
            if (slot_out) *slot_out = i;
            return true;
        }
    }
    return false;
}

/* Eviction candidate scan. Returns the slot with the lowest lru_clock
 * among unpinned, non-flush-pending pages of the requested state,
 * PREFERING another app's page over the requesting app's own (a third
 * app's pages are evicted first — the F3 brief). `other_first` false
 * restricts the scan to the app's own pages (the at-cap path).
 * Returns UINT32_MAX when none exists. */
#define DP_NO_SLOT UINT32_MAX

static uint32_t scan_evict(uint8_t app, uint8_t state, bool other_first)
{
    uint32_t best = DP_NO_SLOT;
    for (int pass = 0; pass < 2; pass++) {
        bool want_other = other_first && pass == 0;
        for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
            const dp_page_meta_t *m = &g_meta[i];
            if (m->state != state) continue;
            if (m->pin_count > 0 || m->flush_pending) continue;
            bool is_other = m->owner_app != app;
            if (other_first) {
                if (want_other != is_other) continue;
            } else {
                if (is_other) continue;   /* own-pages-only scan */
            }
            if (best == DP_NO_SLOT || m->lru_clock < g_meta[best].lru_clock) {
                best = i;
            }
        }
        if (best != DP_NO_SLOT) break;   /* pass 0 found one; done */
    }
    return best;
}

/* Queue a DIRTY slot's write-back. Returns false when the dirty list is
 * full (the caller must then treat the slot as unavailable). */
static bool queue_flush(uint32_t slot)
{
    uint32_t h = atomic_load_explicit(&g_flq_head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_flq_tail, memory_order_acquire);
    if (h - t >= DP_FLQ_HEAD) {
        g_flush_drops++;
        return false;
    }
    g_dirty_q[h & DP_FLQ_MASK] = slot;
    g_meta[slot].flush_pending = 1;
    atomic_store_explicit(&g_flq_head, h + 1, memory_order_release);
    return true;
}

/* ------------------------------------------------------------------ */
/* UI thread: pin / release / dirty                                    */
/* ------------------------------------------------------------------ */

dp_page_status_t dp_page_cache_pin(uint8_t app, uint16_t generation,
                                   uint32_t stream_id, uint8_t tier,
                                   uint32_t page_no,
                                   const void **data, uint32_t *handle,
                                   bool *claimed)
{
    if (data) *data = NULL;
    if (handle) *handle = 0;
    if (claimed) *claimed = false;
    app = clamp_app(app);
    if (!g_cache_up) return DP_PAGE_ERR_ARGS;

    cache_lock();

    /* 1. Hit / in-flight. */
    uint32_t slot;
    if (find_page(stream_id, page_no, &slot)) {
        dp_page_meta_t *m = &g_meta[slot];
        if (m->state == DP_PAGE_STATE_LOADING) {
            /* A fetch is already in flight for this page: never queue a
             * second one; the caller retries on the completion. */
            if (handle) *handle = dp_page_handle_encode(m->slot_gen, slot);
            cache_unlock();
            return DP_PAGE_LOADING;
        }
        /* M18a: a slot queued for write-back is NOT pinnable — the
         * worker owns it now and flush_done() ends its residency;
         * pre-fix it freed the slot under the new owner's pin (the
         * pinned page vanished from under its owner). Retry on the
         * completion; claimed stays false (no slot claimed). */
        if (m->flush_pending) {
            if (handle) *handle = dp_page_handle_encode(m->slot_gen, slot);
            cache_unlock();
            return DP_PAGE_LOADING;   /* claimed=false: retry on done */
        }
        /* VALID or DIRTY: pin in O(1). */
        m->pin_count++;
        m->lru_clock = ++g_lru_clock;
        if (data) *data = g_page_mem[slot];
        /* M18b: the handle names this occupancy — slot + generation. */
        if (handle) *handle = dp_page_handle_encode(m->slot_gen, slot);
        cache_unlock();
        return DP_PAGE_OK;
    }

    /* 2. Miss: claim a slot. The claim IS the quota reservation. */
    uint32_t quota = g_quota[app];
    if (quota == 0) {
        set_err(app, 0, g_claimed[app]);
        cache_unlock();
        fire_violation(app);   /* F5c: the refusal is an event */
        return DP_PAGE_ERR_QUOTA;
    }

    uint32_t victim = DP_NO_SLOT;
    if (g_claimed[app] >= quota) {
        /* At cap: the app's own LRU page must make room first. */
        victim = scan_evict(app, DP_PAGE_STATE_VALID, false);
        if (victim == DP_NO_SLOT) {
            /* Dirty candidates free only after the write-back; queue one
             * and let the caller retry on the completion. */
            uint32_t dirty = scan_evict(app, DP_PAGE_STATE_DIRTY, false);
            if (dirty != DP_NO_SLOT && queue_flush(dirty)) {
                g_claimed[app]--;
                cache_unlock();
                return DP_PAGE_LOADING;   /* claimed=false: retry later  */
            }
            set_err(app, quota, g_claimed[app]);
            cache_unlock();
            fire_violation(app);   /* F5c: the refusal is an event */
            return DP_PAGE_ERR_QUOTA;
        }
        g_claimed[g_meta[victim].owner_app]--;
    } else {
        /* Below cap: a FREE slot if one exists, else evict — another
         * app's LRU page first, the app's own only as a last resort. */
        victim = DP_NO_SLOT;
        for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
            if (g_meta[i].state == DP_PAGE_STATE_FREE &&
                !g_meta[i].flush_pending) {
                victim = i;
                break;
            }
        }
        if (victim == DP_NO_SLOT) {
            victim = scan_evict(app, DP_PAGE_STATE_VALID, true);
            if (victim == DP_NO_SLOT) {
                uint32_t dirty = scan_evict(app, DP_PAGE_STATE_DIRTY, true);
                if (dirty != DP_NO_SLOT && queue_flush(dirty)) {
                    g_claimed[g_meta[dirty].owner_app]--;
                    cache_unlock();
                    return DP_PAGE_LOADING;   /* claimed=false; retry     */
                }
                /* Everything else is LOADING or pinned: a completion is
                 * coming; the caller retries on it. */
                cache_unlock();
                return DP_PAGE_LOADING;
            }
            g_claimed[g_meta[victim].owner_app]--;
        }
    }

    /* 3. Install the claim. */
    dp_page_meta_t *m = &g_meta[victim];
    m->stream_id     = stream_id;
    m->page_no       = page_no;
    m->owner_app     = app;
    m->state         = DP_PAGE_STATE_LOADING;
    m->pin_count     = 0;
    m->flush_pending = 0;
    m->stale         = 0;
    m->tier          = tier;
    m->generation    = generation;
    m->lru_clock     = ++g_lru_clock;
    /* M18b: every claim is a new occupancy — the generation bumps here,
     * so every handle issued for an earlier occupancy goes stale. */
    m->slot_gen++;
    g_claimed[app]++;
    if (handle) *handle = dp_page_handle_encode(m->slot_gen, victim);
    if (claimed) *claimed = true;
    cache_unlock();
    return DP_PAGE_LOADING;
}

void dp_page_cache_release(uint32_t handle)
{
    if (handle == 0) return;
    uint32_t slot = handle & DP_PAGE_HANDLE_SLOT_MASK;
    if (slot == 0 || slot > DP_PAGE_CACHE_PAGES) return;
    slot -= 1u;
    cache_lock();
    dp_page_meta_t *m = &g_meta[slot];
    /* M18b: a handle names ONE occupancy of its slot. A stale handle
     * (the slot went FREE and was re-claimed — possibly by another
     * owner: the audit's ABA) is ignored: it must never unpin the new
     * owner's page. Pre-fix release() trusted slot+1 blindly and
     * decremented whatever now occupied the slot. A handle whose slot
     * is still FREE with the same generation is also ignored: the app
     * held a BORROWED page (Rule D2). */
    if (!dp_page_handle_matches(handle, m->slot_gen)) {
        cache_unlock();
        return;
    }
    if (m->state != DP_PAGE_STATE_FREE && m->pin_count > 0) {
        m->pin_count--;
        /* B8: a page invalidated while pinned frees on its last unpin —
         * the medium holds newer content, so the stale copy is dropped,
         * never flushed back over it. A page whose write-back is still
         * queued stays until flush_done() ends it (the worker owns it
         * from queue_flush/take_dirty_for on). */
        if (m->pin_count == 0 && m->stale && !m->flush_pending) {
            if (g_claimed[m->owner_app] > 0) g_claimed[m->owner_app]--;
            m->state = DP_PAGE_STATE_FREE;
            m->stale = 0;
        }
    }
    cache_unlock();
}

void dp_page_cache_mark_dirty(uint32_t handle)
{
    if (handle == 0) return;
    uint32_t slot = handle & DP_PAGE_HANDLE_SLOT_MASK;
    if (slot == 0 || slot > DP_PAGE_CACHE_PAGES) return;
    slot -= 1u;
    cache_lock();
    dp_page_meta_t *m = &g_meta[slot];
    /* M18b: only the CURRENT occupancy may be marked — a stale handle
     * (slot re-claimed by another owner) is ignored. */
    if (dp_page_handle_matches(handle, m->slot_gen) &&
        m->state == DP_PAGE_STATE_VALID && m->pin_count > 0) {
        m->state = DP_PAGE_STATE_DIRTY;
    }
    cache_unlock();
}

bool dp_page_cache_has(uint32_t stream_id, uint32_t page_no)
{
    cache_lock();
    bool found = find_page(stream_id, page_no, NULL);
    cache_unlock();
    return found;
}

void dp_page_cache_app_reset(uint8_t app)
{
    app = clamp_app(app);
    cache_lock();
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
        dp_page_meta_t *m = &g_meta[i];
        if (m->owner_app != app) continue;
        if (m->state == DP_PAGE_STATE_FREE) continue;
        if (m->state == DP_PAGE_STATE_DIRTY && !m->flush_pending) {
            /* Never drop a dirty page silently: queue the write-back.
             * The slot frees when the worker's flush completes. */
            if (!queue_flush(i)) {
                /* Flush list full: the write is lost, counted, and the
                 * slot frees now — louder than silent corruption. */
                g_flush_drops++;
                m->state = DP_PAGE_STATE_FREE;
                continue;
            }
            /* DIRTY + flush_pending: the worker finishes it. */
            m->pin_count = 0;
            continue;
        }
        /* VALID or LOADING: free now (a late install mismatches and is
         * dropped by dp_page_cache_install). */
        m->state = DP_PAGE_STATE_FREE;
        m->pin_count = 0;
        m->flush_pending = 0;
        m->stale = 0;
    }
    g_claimed[app] = 0;
    cache_unlock();
}

/* ------------------------------------------------------------------ */
/* Worker thread: claim / install / flush drain                        */
/* ------------------------------------------------------------------ */

uint32_t dp_page_cache_claim(uint8_t app, uint16_t generation,
                             uint32_t stream_id, uint8_t tier,
                             uint32_t page_no)
{
    app = clamp_app(app);
    cache_lock();

    if (find_page(stream_id, page_no, NULL)) {
        cache_unlock();
        return 0;   /* resident or in flight: read-ahead skips it */
    }
    /* Read-ahead never evicts for an app that already holds its quota:
     * prefetch is best-effort (Rule D3), never working-set thrash. */
    if (g_quota[app] == 0 || g_claimed[app] >= g_quota[app]) {
        cache_unlock();
        return 0;
    }

    uint32_t victim = DP_NO_SLOT;
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
        if (g_meta[i].state == DP_PAGE_STATE_FREE &&
            !g_meta[i].flush_pending) {
            victim = i;
            break;
        }
    }
    if (victim == DP_NO_SLOT) {
        victim = scan_evict(app, DP_PAGE_STATE_VALID, true);
        if (victim == DP_NO_SLOT) {
            cache_unlock();
            return 0;   /* nothing clean to evict: prefetch gives up */
        }
        g_claimed[g_meta[victim].owner_app]--;
    }

    dp_page_meta_t *m = &g_meta[victim];
    m->stream_id     = stream_id;
    m->page_no       = page_no;
    m->owner_app     = app;
    m->state         = DP_PAGE_STATE_LOADING;
    m->pin_count     = 0;
    m->flush_pending = 0;
    m->stale         = 0;
    m->tier          = tier;
    m->generation    = generation;
    m->lru_clock     = ++g_lru_clock;
    /* M18b: every claim is a new occupancy — the generation bumps here. */
    m->slot_gen++;
    g_claimed[app]++;
    cache_unlock();
    /* Encoded handle — the same convention pin() speaks (see the handle
     * note in dp_page_cache.h). 0 stays the "no slot" sentinel: pre-fix
     * a claim landing on slot 0 returned 0 and was indistinguishable
     * from failure (audit B4, S2). Callers use dp_page_handle_slot()
     * for the 0-based index that data()/meta()/install() take. */
    return dp_page_handle_encode(m->slot_gen, victim);
}

uint8_t *dp_page_cache_data(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return NULL;
    return g_page_mem[slot];
}

const dp_page_meta_t *dp_page_cache_meta(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return NULL;
    return &g_meta[slot];
}

/* S3a: the LOCKED state read for non-worker threads. meta() hands out
 * the raw slot and its thread contract is worker-only (the header says
 * so); the test/harness wait-for-resident pattern polls from another
 * thread, and an unlocked read racing the worker's locked writes is a
 * data race — TSAN flagged exactly this in the S3a stress run. One
 * mutex hold per poll: cheap, and the poll loops are bounded anyway. */
dp_page_state_t dp_page_cache_state(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return DP_PAGE_STATE_FREE;
    cache_lock();
    dp_page_state_t st = (dp_page_state_t)g_meta[slot].state;
    cache_unlock();
    return st;
}

void dp_page_cache_install(uint32_t slot, uint8_t app, uint32_t stream_id,
                           uint32_t page_no, bool ok)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return;
    app = clamp_app(app);
    cache_lock();
    dp_page_meta_t *m = &g_meta[slot];
    if (m->state != DP_PAGE_STATE_LOADING ||
        m->stream_id != stream_id || m->page_no != page_no) {
        /* The slot was reset or re-claimed while the fetch was in
         * flight: the install drops silently (the fetch's completion
         * still tells the app what happened). */
        cache_unlock();
        return;
    }
    if (ok) {
        m->state = DP_PAGE_STATE_VALID;
        m->lru_clock = ++g_lru_clock;
    } else {
        m->state = DP_PAGE_STATE_FREE;
        if (g_claimed[app] > 0) g_claimed[app]--;
    }
    cache_unlock();
}

/* Hand a popped DIRTY slot back to the dirty list (audit B6's defensive
 * branch): the slot keeps its flush_pending flag, so this only re-pushes
 * it. Used when a drain could not queue a popped slot — the slot must
 * never be freed or abandoned while its write-back is outstanding. */
void dp_page_cache_requeue_dirty(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return;
    cache_lock();
    dp_page_meta_t *m = &g_meta[slot];
    if (m->state == DP_PAGE_STATE_DIRTY && !m->flush_pending) {
        m->flush_pending = 1;
    }
    queue_flush(slot);
    cache_unlock();
}

bool dp_page_cache_take_dirty(uint32_t *slot_out)
{
    if (!slot_out) return false;
    uint32_t t = atomic_load_explicit(&g_flq_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_flq_head, memory_order_acquire);
    if (t == h) return false;
    *slot_out = g_dirty_q[t & DP_FLQ_MASK];
    atomic_store_explicit(&g_flq_tail, t + 1, memory_order_release);
    return true;
}

bool dp_page_cache_dirty_empty(void)
{
    uint32_t t = atomic_load_explicit(&g_flq_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_flq_head, memory_order_acquire);
    return t == h;
}

bool dp_page_cache_take_dirty_for(uint32_t stream_id, uint32_t *slot_out)
{
    if (!slot_out) return false;
    cache_lock();
    bool found = false;
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
        const dp_page_meta_t *m = &g_meta[i];
        if (m->state != DP_PAGE_STATE_DIRTY || m->flush_pending) continue;
        if (m->stream_id != stream_id) continue;
        *slot_out = i;
        found = true;
        break;
    }
    if (found) {
        g_meta[*slot_out].flush_pending = 1;
        /* M18c: the write-back retires the page — its LOADING+VALID+
         * DIRTY claim ends here, exactly as the eviction path in pin()
         * decrements at queue time. Pre-fix NOTHING ever decremented
         * g_claimed[app] on this path: every dp_stream_close() with
         * dirty pages leaked the app's quota permanently (a long
         * session slowly loses Messaging's 128 pages). */
        uint8_t owner = g_meta[*slot_out].owner_app;
        if (owner < DP_CACHE_MAX_APPS && g_claimed[owner] > 0) {
            g_claimed[owner]--;
        }
    }
    cache_unlock();
    return found;
}

bool dp_page_cache_find(uint32_t stream_id, uint32_t page_no, uint32_t *slot_out)
{
    cache_lock();
    bool found = find_page(stream_id, page_no, slot_out);
    cache_unlock();
    return found;
}

void dp_page_cache_mark_clean(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return;
    cache_lock();
    if (g_meta[slot].state == DP_PAGE_STATE_DIRTY) {
        g_meta[slot].state = DP_PAGE_STATE_VALID;
        g_meta[slot].lru_clock = ++g_lru_clock;
    }
    cache_unlock();
}

void dp_page_cache_flush_done(uint32_t slot, bool ok)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return;
    cache_lock();
    dp_page_meta_t *m = &g_meta[slot];
    if (m->state == DP_PAGE_STATE_DIRTY && m->flush_pending) {
        m->flush_pending = 0;
        /* Written back (ok) or the medium is gone (Rule D4: absence
         * degrades, never crashes): either way the slot is no longer
         * owned by the worker. A lost write is counted for the
         * diagnostics. */
        if (!ok) g_flush_drops++;
        /* M18a: an owner that STILL PINS the page keeps it — the
         * write-back ended, the page stays DIRTY (a later eviction
         * re-queues it; the medium already holds the written copy).
         * Pre-fix this freed the slot under the owner's pin: the page
         * vanished from under a live handle (dp_stream_close's
         * force-flush takes dirty pages without checking pins). A
         * pinned STALE page (B8) also stays until its last unpin —
         * release() frees it without a write-back (the write-back was
         * skipped; the medium holds newer content). */
        if (m->pin_count == 0) {
            m->state = DP_PAGE_STATE_FREE;
            m->stale = 0;
        }
    }
    cache_unlock();
}

bool dp_page_cache_is_stale(uint32_t slot)
{
    if (slot >= DP_PAGE_CACHE_PAGES) return false;
    cache_lock();
    bool stale = g_meta[slot].stale != 0;
    cache_unlock();
    return stale;
}

void dp_page_cache_invalidate(uint32_t stream_id, uint32_t page_no)
{
    cache_lock();
    uint32_t slot;
    if (find_page(stream_id, page_no, &slot)) {
        dp_page_meta_t *m = &g_meta[slot];
        if (m->state == DP_PAGE_STATE_LOADING) {
            /* The fetch is still in flight: drop the claim now. The
             * late install mismatches a FREE slot and is dropped by
             * dp_page_cache_install(); the completion still reaches the
             * app, which retries. */
            if (g_claimed[m->owner_app] > 0) g_claimed[m->owner_app]--;
            m->state = DP_PAGE_STATE_FREE;
        } else if (m->state == DP_PAGE_STATE_FREE) {
            /* Nothing cached — nothing to do. */
        } else if (m->pin_count > 0 || m->flush_pending) {
            /* An owner holds the page, or a write-back is in flight:
             * mark it stale. The last unpin (or the flush completion)
             * frees it WITHOUT writing the stale copy back — the
             * caller guarantees the medium holds the newer content. */
            m->stale = 1;
        } else {
            /* Unpinned, no write-back in flight: drop it now. A DIRTY
             * copy is superseded by the medium write — dropped, never
             * flushed back over newer content. */
            if (g_claimed[m->owner_app] > 0) g_claimed[m->owner_app]--;
            m->state = DP_PAGE_STATE_FREE;
        }
    }
    cache_unlock();
}

/* ------------------------------------------------------------------ */
/* Accounting                                                          */
/* ------------------------------------------------------------------ */

uint32_t dp_page_cache_used(void)
{
    uint32_t n = 0;
    cache_lock();
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES; i++) {
        if (g_meta[i].state != DP_PAGE_STATE_FREE) n++;
    }
    cache_unlock();
    return n;
}

uint32_t dp_page_cache_app_used(uint8_t app)
{
    if (app >= DP_CACHE_MAX_APPS) return 0;
    cache_lock();
    uint32_t n = g_claimed[app];
    cache_unlock();
    return n;
}

uint32_t dp_page_cache_lru(void)
{
    return g_lru_clock;
}

const char *dp_page_cache_last_error(void)
{
    return g_err;
}