/*
 * dp_page_cache.h — the 1.0 MB PSRAM page cache (Phase 4, commit F3;
 * Rule D2: "the cache is the memory manager").
 *
 * 256 fixed 4 KB slots (g_page_mem, 1,048,576 B) with per-page metadata
 * (stream_id, page_no, owner_app, pin_count, lru_clock, state). The
 * eviction policy lives in THIS file and nowhere else (Rule D2), and it
 * is measured, not hoped for:
 *
 *   - a pinned page is never evicted (pin_count > 0);
 *   - an app never holds more than its manifest's max_cache_pages
 *     (the enforcement F4 deferred): claiming a slot for an app at its
 *     cap first evicts that app's own least-recently-used unpinned page;
 *   - when the cache is full and an app below its cap needs a slot, the
 *     LRU unpinned page of ANOTHER app goes first — a third app's pages
 *     are evicted before the requesting app's own;
 *   - dirty pages are never dropped silently: evicting one queues it on
 *     the flush list; the Core-0 worker writes it back (bounded budget,
 *     never a synchronous write on the UI thread) and the slot frees
 *     when the write completes.
 *
 * THREADING: the UI thread pins/releases/marks dirty; the Core-0 worker
 * installs fetches, claims prefetch slots and drains flushes. All
 * metadata mutations take the cache's spinlock; storage I/O always
 * happens OUTSIDE the lock (a slow card must never hold the cache).
 *
 * PSRAM ACCOUNTING: g_page_mem and the metadata table are DP_BIG_BSS —
 * external RAM on the S3, plain .bss on host/web. The static PSRAM
 * ceiling (psram_static_bss_max_bytes = 3,407,872 B) carried 1,519,556 B
 * before F3; the 1 MB block + ~7 KB of metadata fit with ~870 KB to
 * spare (budget_check.py measures the real ELF every gate run). Nothing
 * here may move into internal SRAM: the .iram0/.dram0 headroom is
 * ~9.7 KB and the metadata alone would eat it.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_storage.h"   /* dp_tier_t */

#ifdef __cplusplus
extern "C" {
#endif

#define DP_PAGE_BYTES       4096u
#define DP_PAGE_CACHE_PAGES 256u          /* 256 x 4096 = 1,048,576 B */

/* Page states (the metadata's `state` field). */
typedef enum {
    DP_PAGE_STATE_FREE = 0,    /* unallocated                              */
    DP_PAGE_STATE_LOADING,     /* claimed by a miss fetch; install pending */
    DP_PAGE_STATE_VALID,       /* resident and clean                       */
    DP_PAGE_STATE_DIRTY,       /* resident and modified; flush before use  */
} dp_page_state_t;

/* What a pin attempt returned. DP_PAGE_LOADING is NOT an error: it is
 * the non-blocking miss contract — the fetch is queued, the caller
 * retries when the completion arrives (never spin, never block). */
typedef enum {
    DP_PAGE_OK = 0,
    DP_PAGE_LOADING,            /* miss: fetch queued, page not resident   */
    DP_PAGE_ERR_MEDIA_ABSENT,   /* Rule D4: uncached DP_TIER_SD, card gone */
    DP_PAGE_ERR_NO_STREAM,
    DP_PAGE_ERR_QUOTA,          /* app at cap, every one of its pages pinned */
    DP_PAGE_ERR_NO_SLOT,        /* cache full of dirty/pinned pages; retry  */
    DP_PAGE_ERR_ARGS,
} dp_page_status_t;

/* Per-slot metadata. PSRAM-resident on the S3 (see the header note). */
typedef struct {
    uint32_t stream_id;
    uint32_t page_no;
    uint8_t  owner_app;       /* dp_app_id_t — the quota owner             */
    uint8_t  state;           /* dp_page_state_t                           */
    uint8_t  pin_count;
    uint8_t  flush_pending;   /* queued for worker write-back; not reusable */
    uint8_t  tier;            /* dp_tier_t the page belongs to             */
    uint8_t  stale;           /* B8: the medium is authoritative — the
                                 cached copy is superseded; the last
                                 unpin (or flush completion) frees it
                                 WITHOUT writing the stale copy back   */
    uint16_t generation;      /* owner app's launch generation at claim    */
    uint32_t slot_gen;        /* M18b: this slot's occupancy generation —
                                 bumped on EVERY claim, carried in the
                                 low-free bits of every handle issued
                                 for the slot (see the handle note)      */
    uint32_t lru_clock;
} dp_page_meta_t;

/* ------------------------------------------------------------------ */
/* Handles (S3a M18b, S7c N2). A pin/claim handle is:                   */
/*                                                                      */
/*     (slot_generation << 9) | (slot + 1)                              */
/*                                                                      */
/* The slot's generation bumps on EVERY claim, so a handle issued for an */
/* earlier occupancy of a slot is rejected by release()/mark_dirty()     */
/* once the slot has been re-claimed — a stale handle (including one     */
/* handed out while the page was still LOADING) can never unpin or dirty */
/* a DIFFERENT owner's page (the ABA the audit item 18(b) describes).    */
/*                                                                      */
/* N2: the slot field is 9 BITS. The pre-fix 8-bit field packed         */
/* slot+1 (range 1..256), so slot 255 encoded a low byte of 0x00:       */
/* dp_page_handle_slot() returned 0xFFFFFFFF and release()/mark_dirty() */
/* silently no-op'd — the cache's last slot wedged in LOADING forever.  */
/* 0 stays the "no slot" sentinel and stays unambiguous: a valid handle */
/* always carries slot+1 in 1..256 in its low 9 bits, so it is never 0. */
/*                                                                      */
/* Generation-wrap arithmetic (23-bit gen field): a stale handle can    */
/* alias a NEW occupant of its slot only after 2^23 = 8,388,608         */
/* re-claims of that same slot between the handle's issue and its       */
/* stale use. One re-claim is one 4 KB page-fetch cycle, so aliasing    */
/* needs ~34 GB of page churn through ONE slot — weeks of the heaviest  */
/* chat scrolling, far beyond any session. Even if it aliased, the      */
/* damage is bounded: release() only decrements a positive pin_count    */
/* and mark_dirty() only flips a VALID pinned page. Widen the handle    */
/* to 64 bits if a workload ever approaches that.                       */
#define DP_PAGE_HANDLE_GEN_SHIFT 9u
#define DP_PAGE_HANDLE_GEN_MASK  0x7FFFFFu   /* 23 bits */
#define DP_PAGE_HANDLE_SLOT_MASK 0x1FFu      /* 9 bits — holds slot+1 (1..256) */

/* Decode a VALID handle (never 0) to the 0-based slot index that
 * data()/meta()/install() take. */
static inline uint32_t dp_page_handle_slot(uint32_t handle)
{
    return (handle & DP_PAGE_HANDLE_SLOT_MASK) - 1u;
}

/* Encode: the handle a pin/claim issues for `slot` at generation
 * `gen` (meta.slot_gen at issue time). */
static inline uint32_t dp_page_handle_encode(uint32_t gen, uint32_t slot)
{
    return ((gen & DP_PAGE_HANDLE_GEN_MASK) << DP_PAGE_HANDLE_GEN_SHIFT)
           | (slot + 1u);
}

/* True when `handle` names the CURRENT occupancy of its slot. */
static inline bool dp_page_handle_matches(uint32_t handle, uint32_t slot_gen)
{
    return (slot_gen & DP_PAGE_HANDLE_GEN_MASK) ==
           (handle >> DP_PAGE_HANDLE_GEN_SHIFT);
}

/* ---- lifecycle ---------------------------------------------------- */

/* Reset to a clean cache: every slot FREE, every counter zero. Idempotent.
 * Called by dp_kernel_init(); safe to call before the streams exist. */
int  dp_page_cache_init(void);

/* Quotas (Rule K5): the kernel wires each app's manifest max_cache_pages
 * at init, with the manifest's name so a refusal can name the app that
 * overran. An app with quota 0 can hold no pages. */
void dp_page_cache_set_quota(uint8_t app, uint32_t max_pages,
                             const char *name);
uint32_t dp_page_cache_quota(uint8_t app);

/* Liveness query (F5b: the message store brings the paging layer up
 * lazily when the kernel has not yet; it must not double-init). */
bool dp_page_cache_is_up(void);

/* ---- UI thread ----------------------------------------------------- */

/* Pin (stream_id, page_no) for `app`.
 *   hit      -> DP_PAGE_OK, *data = the 4096 B window, *handle = the
 *                release handle; pin_count incremented (O(1)).
 *   miss     -> claims a LOADING slot, *handle = that slot's handle, and
 *                returns DP_PAGE_LOADING. The caller (dp_stream) queues
 *                the fetch with that handle; the worker installs the page
 *                and the completion wakes the app. NEVER blocks, never
 *                allocates, never touches storage (Rules D3/K3).
 *   at cap   -> evicts the app's own LRU unpinned page first; if every
 *                page of the app is pinned: DP_PAGE_ERR_QUOTA and
 *                dp_page_cache_last_error() names the app (K5).
 *   full     -> DP_PAGE_LOADING once a dirty candidate is queued for
 *                write-back, else DP_PAGE_ERR_NO_SLOT.
 *
 * *claimed tells the caller whether THIS call claimed the slot: on a
 * miss-claim it is true and *handle identifies the in-flight fetch (the
 * caller queues exactly one fetch per claim); on an already-in-flight
 * LOADING page or a queued-dirty retry it is false — the caller must not
 * queue a second fetch. */
dp_page_status_t dp_page_cache_pin(uint8_t app, uint16_t generation,
                                   uint32_t stream_id, uint8_t tier,
                                   uint32_t page_no,
                                   const void **data, uint32_t *handle,
                                   bool *claimed);

/* Unpin. handle == 0 is a no-op; a handle whose slot went FREE in the
 * meantime is ignored (the app held a borrowed page — Rule D2). */
void dp_page_cache_release(uint32_t handle);

/* Mark a pinned page dirty (F5's write path). The page stays resident;
 * it joins the eviction/flush machinery when pressure comes. */
void dp_page_cache_mark_dirty(uint32_t handle);

/* Is (stream_id, page_no) resident or in flight? (read-ahead skipping) */
bool dp_page_cache_has(uint32_t stream_id, uint32_t page_no);

/* Force-free every page owned by `app` (app close / dp_app_free_all):
 * pins drop, LOADING slots die (a late install mismatches and is
 * dropped), DIRTY slots queue their write-back before freeing. */
void dp_page_cache_app_reset(uint8_t app);

/* ---- the dirty list (UI thread queues, worker drains via dp_stream) --
 *
 * The cache queues SLOT NUMBERS only: it knows neither paths nor
 * streams, and dp_stream (same boundary) resolves the path while the
 * stream is still open, then owns the write-back ring. A slot on the
 * dirty list keeps state DIRTY + flush_pending — not reusable — until
 * dp_page_cache_flush_done() ends its write-back. */

/* Pop the next evicted/app-reset DIRTY slot (false = list empty).
 * The slot stays DIRTY + flush_pending until flush_done(). */
bool dp_page_cache_take_dirty(uint32_t *slot_out);

/* Hand a popped DIRTY slot back to the dirty list untouched (its
 * flush_pending flag already marks it in-flight). The drain uses this
 * on its unreachable push-failure branch: a slot whose write-back is
 * outstanding is never freed or abandoned (audit B6). */
void dp_page_cache_requeue_dirty(uint32_t slot);
bool dp_page_cache_dirty_empty(void);

/* Find a DIRTY slot of a stream (dp_stream_close's force-flush path).
 * Marks it flush_pending and returns true; false when the stream has no
 * dirty page left. */
bool dp_page_cache_take_dirty_for(uint32_t stream_id, uint32_t *slot_out);

/* End a write-back: ok=true frees the slot (the page is on the medium);
 * ok=false frees it anyway and counts the loss (medium gone — Rule D4
 * degrades, never crashes). M18a: a slot whose owner STILL PINS is not
 * freed — it stays DIRTY (flush_pending cleared) until the last unpin,
 * which frees it. A slot marked stale (B8) is never written back again:
 * the medium holds newer content. */
void dp_page_cache_flush_done(uint32_t slot, bool ok);

/* B8: the medium was written behind the cache's back for
 * (stream_id, page_no) — every cached copy of that page is superseded.
 * An unpinned copy drops now (a late fetch install mismatches and is
 * dropped); a pinned copy is marked stale and frees on its last unpin.
 * A write-back already in flight is NOT run: the stale copy must never
 * overwrite the newer medium content. Called by msg_store's flush paths
 * after every successful chat-page write. */
void dp_page_cache_invalidate(uint32_t stream_id, uint32_t page_no);

/* B8: true when the slot's cached copy is superseded (the medium holds
 * newer content) — write-backs of such a slot are skipped. Locked read. */
bool dp_page_cache_is_stale(uint32_t slot);

/* Find any slot of (stream_id, page_no); *state_out optional. Used by
 * the external DP_IO_OP_FLUSH_PAGE path. */
bool dp_page_cache_find(uint32_t stream_id, uint32_t page_no, uint32_t *slot_out);

/* Mark a written-back slot clean again (VALID). */
void dp_page_cache_mark_clean(uint32_t slot);

/* ---- worker thread (Core 0 / WASM inline pump) ---------------------- */

/* Claim a slot for a worker-side fetch:
 *   - the page is already resident/in flight -> 0 (skip);
 *   - the app is at its cap -> 0 (read-ahead never evicts for an app
 *     that already holds its quota — Rule D3 is best-effort);
 *   - otherwise a FREE slot, else an LRU unpinned VALID page of another
 *     app first, then the app's own. Returns the slot's encoded handle
 *     (state LOADING; dp_page_handle_slot() for the 0-based index
 *     data()/meta()/install() take) or 0 when nothing is available —
 *     the same "0 = none" convention pin() uses (prefetch is silent
 *     about failure). S2/B4 made the handle 1-based so a claim on slot
 *     0 never collided with the sentinel; S3a/M18b gave it the slot
 *     generation (see the handle note above). */
uint32_t dp_page_cache_claim(uint8_t app, uint16_t generation,
                             uint32_t stream_id, uint8_t tier,
                             uint32_t page_no);

/* The data window of a slot (4096 B). The worker reads storage straight
 * into it — no staging buffer, no 4 KB stack frame. */
uint8_t *dp_page_cache_data(uint32_t slot);
/* THREAD CONTRACT (S3a): meta() hands out the raw slot — the worker is
 * the only thread that may read it (every production reader is
 * worker-side). A non-worker thread that polls a slot's state — the
 * test/harness wait-for-resident pattern — must use the LOCKED
 * dp_page_cache_state() accessor below; an unlocked read concurrent
 * with the worker's locked writes is a data race (TSAN, S3a stress).
 * The returned pointer stays valid (slots never move); only the read
 * of its fields needs the contract. */
const dp_page_meta_t *dp_page_cache_meta(uint32_t slot);
/* S3a: the locked state read for non-worker threads (tests, harnesses,
 * diagnostics). Returns DP_PAGE_STATE_FREE for an out-of-range slot. */
dp_page_state_t dp_page_cache_state(uint32_t slot);

/* Finish a claimed fetch. ok=true installs VALID (the page counts
 * against the app's quota from here); ok=false returns the slot to FREE
 * and un-counts it. A slot whose metadata no longer matches (the app was
 * reset while the fetch was in flight) drops the install silently. */
void dp_page_cache_install(uint32_t slot, uint8_t app, uint32_t stream_id,
                           uint32_t page_no, bool ok);

/* ---- accounting (tests, diagnostics) -------------------------------- */

uint32_t dp_page_cache_used(void);            /* slots not FREE           */
uint32_t dp_page_cache_app_used(uint8_t app); /* LOADING+VALID+DIRTY      */
uint32_t dp_page_cache_lru(void);             /* the clock's current value */
const char *dp_page_cache_last_error(void);   /* names the app that overran */

/* F5c: a quota refusal is an event, not just an error string. The callback
 * fires (on the refusing thread, AFTER the cache lock is released — the
 * handler may call back into the cache) with the app id and its registered
 * name. The shell uses it to close the app and toast "<App> closed:
 * memory limit". NULL = nobody listening; cleared by init. */
typedef void (*dp_page_cache_violation_cb)(uint8_t app, const char *name);
void dp_page_cache_set_violation_cb(dp_page_cache_violation_cb cb);

#ifdef __cplusplus
}
#endif