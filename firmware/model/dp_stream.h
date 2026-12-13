/*
 * dp_stream.h — the page-streaming API (Phase 4, commit F3; Rule D1:
 * "one streaming API, every app").
 *
 * A stream is a (tier, path) pair an app pages through: the paged chat
 * files (F5), the WAL, spilled bodies, Phase 6 media. Every app sees
 * the same four calls:
 *
 *   dp_stream_open(desc, &sid)                 -> a stream id
 *   dp_stream_acquire_page(sid, page, dir,
 *                        &data, &handle)       -> DP_PAGE_OK | DP_PAGE_LOADING
 *   dp_stream_release_page(handle)             -> give the page back
 *   dp_stream_close(sid)
 *
 * THE NON-BLOCKING CONTRACT (the F3 brief; Rules D3/K3): acquire_page()
 * NEVER waits on storage and NEVER touches storage itself. A hit pins
 * the page in O(1) and queues directional read-ahead (page_no + dir *
 * 1..2) on the pending list the Core-0 worker drains; a miss claims a
 * cache slot, queues IO_PREFETCH work, and returns DP_PAGE_LOADING
 * immediately. The worker fills the page and posts the completion; the
 * kernel delivers it to the owning app's on_io_done (generation-tagged,
 * dp_kernel_tick), and the app retries the acquire. The UI thread's
 * wait is zero by construction — the test gate measures it.
 *
 * RULE D4 (SD absence is a first-class state): with the card ejected,
 * cached pages keep returning DP_PAGE_OK (the cache is RAM), and an
 * UNCACHED DP_TIER_SD page returns DP_PAGE_ERR_MEDIA_ABSENT without
 * posting anything — the app shows the degradation, nothing crashes.
 *
 * The worker-facing drain API at the bottom is how the kernel's
 * io_worker_task reaches into this boundary WITHOUT this boundary
 * reaching back: model never calls kernel. The pending list is the
 * inversion of control — the UI thread appends work, the worker pops
 * and executes it.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_storage.h"   /* dp_tier_t, hal_storage_part_of_tier */
#include "model/dp_page_cache.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DP_STREAM_MAX      16u    /* concurrently open streams            */
#define DP_STREAM_PATH_MAX 64u

/* Tier aliases: the streams speak the HAL's tiers (DP_TIER_FLASH =
 * internal littlefs / data/user/, DP_TIER_SD = microSD / data/sd/). */
#define DP_STREAM_TIER_FLASH DP_TIER_FLASH
#define DP_STREAM_TIER_SD    DP_TIER_SD

typedef struct {
    uint8_t  tier;            /* DP_STREAM_TIER_FLASH / _SD               */
    uint8_t  owner_app;       /* dp_app_id_t — the quota owner            */
    uint16_t generation;      /* owner's launch generation at open time;  *
                               * completions carry it, the kernel's       *
                               * zombie filter honours it. F5 re-opens    *
                               * streams across relaunches.               */
    char     path[DP_STREAM_PATH_MAX];
} dp_stream_desc_t;

/* Status codes for the worker drain API. The model boundary cannot
 * include the kernel boundary, so this mirrors the kernel's
 * dp_io_status_t (kernel/dp_app.h) one-to-one; the kernel static-asserts
 * the mirror at the seam (dp_workers.c). DP_STREAM_IO_ERR_ARGS has no
 * kernel counterpart: it is stream-local and never posted as a
 * completion. */
typedef enum {
    DP_STREAM_IO_OK = 0,
    DP_STREAM_IO_ERR_BAD_OP       = -1,
    DP_STREAM_IO_ERR_NO_BACKEND   = -2,
    DP_STREAM_IO_ERR_MEDIA_ABSENT = -3,
    DP_STREAM_IO_ERR_NO_PAGE      = -4,
    DP_STREAM_IO_ERR_NO_SLOT      = -5,
    DP_STREAM_IO_ERR_IO           = -6,
    DP_STREAM_IO_ERR_ARGS         = -7,
} dp_stream_io_status_t;

/* Op codes for dp_stream_run_io(): same numbers as the kernel's
 * DP_IO_OP_* (mirrored, static-asserted at the seam). */
#define DP_STREAM_OP_NOP           0
#define DP_STREAM_OP_READ_PAGE     1
#define DP_STREAM_OP_PREFETCH_PAGE 2
#define DP_STREAM_OP_FLUSH_PAGE    3

/* A pending unit of worker work (the UI thread's append-only list).
 *
 * S3a/M19a: the unit carries its OWN (tier, path, owner) snapshot,
 * taken at push time while the stream registry entry is still valid.
 * Pre-fix the worker resolved (sid) -> registry entry on its own thread
 * with no locking while the UI thread mutated g_streams[] — a torn read
 * of tier/path could send the worker to the wrong medium/path, and a
 * freed entry could be read mid-reuse. The snapshot also lets the
 * worker's liveness probe (M19b) be the ONLY registry touch: a closed
 * stream fails its claimed slot instead of leaking a LOADING page. */
typedef struct {
    uint8_t  op;              /* 0 = fetch (miss), 1 = read-ahead         */
    uint8_t  app;             /* owner app at push time                   */
    uint8_t  tier;            /* M19a: snapshot — the worker never        */
    uint16_t generation;
    uint32_t sid;
    uint32_t page_no;
    uint32_t slot;            /* fetch: the slot pin() claimed; prefetch: 0 */
    char     path[DP_STREAM_PATH_MAX];   /* M19a: snapshot                */
} dp_stream_pending_t;

/* A queued write-back (UI thread produces with a path snapshot taken
 * while the stream is still open; the worker consumes and writes). */
typedef struct {
    uint32_t slot;
    uint8_t  app;
    uint8_t  tier;
    uint16_t generation;
    uint32_t sid;
    uint32_t page_no;
    char     path[DP_STREAM_PATH_MAX];
} dp_stream_flush_t;

/* Lifecycle. dp_kernel_init() brings these up; dp_kernel_shutdown()
 * takes them down. Idempotent. */
int  dp_stream_init(void);
void dp_stream_deinit(void);

/* Liveness query (F5b, same reason as dp_page_cache_is_up). */
bool dp_stream_is_up(void);

int  dp_stream_open(const dp_stream_desc_t *desc, uint32_t *sid);
int  dp_stream_close(uint32_t sid);

/* The F3 brief's four calls. acquire_page() never blocks (see the
 * header note); `data` points at the resident 4096 B window on
 * DP_PAGE_OK and is NULL otherwise; `handle` is the release handle
 * (valid on DP_PAGE_OK, and on DP_PAGE_LOADING it identifies the
 * in-flight fetch for diagnostics). */
dp_page_status_t dp_stream_acquire_page(uint32_t sid, uint32_t page_no,
                                        int prefetch_dir,
                                        const void **data,
                                        uint32_t *handle);
int  dp_stream_release_page(uint32_t handle);

/* F5's write path: mark a pinned page dirty. The write-back happens on
 * the worker when eviction (or app close) demands it — never here. */
int  dp_stream_dirty_page(uint32_t handle);

/* App teardown (the kernel calls this from dp_app_free_all): close the
 * app's streams and force-free its pages (dirty ones queue their
 * write-back first). */
void dp_stream_app_reset(uint8_t app);

/* ---- the worker drain API (kernel's io_worker_task / WASM pump) ----- */

/* Pop one pending unit (false = list empty). */
bool dp_stream_take_pending(dp_stream_pending_t *out);
bool dp_stream_pending_empty(void);

/* Execute one pending unit (WORKER CONTEXT ONLY — this is where storage
 * I/O happens). `out_status` is the dp_io_status_t for the completion
 * the worker posts; fetches always complete, prefetches complete with
 * DP_IO_OK when they did work. */
void dp_stream_run_pending(const dp_stream_pending_t *p, int *out_status);

/* Execute requests posted through the kernel's g_io_req_q (dp_io_post):
 * DP_IO_OP_READ_PAGE / DP_IO_OP_PREFETCH_PAGE / DP_IO_OP_FLUSH_PAGE.
 * Same worker-context rule. */
int dp_stream_run_io(uint8_t op, uint8_t app, uint16_t generation,
                     uint32_t sid, uint32_t page_no, int prefetch_dir);

/* The write-back ring (worker). take_flush() pops the next queued
 * write-back; run_flush() writes it to the medium and frees the slot
 * (a lost write — medium gone — frees it counted, Rule D4). */
bool dp_stream_take_flush(dp_stream_flush_t *out);
bool dp_stream_flush_empty(void);
bool dp_stream_run_flush(const dp_stream_flush_t *f);

/* Test seams (S2 B6): run the UI-thread dirty-list drain now, and read
 * the flush ring's SPSC counters. Both are safe at any time. */
void dp_stream_drain_dirty_now(void);
void dp_stream_flush_ring_state(uint32_t *head, uint32_t *tail);

/* Diagnostics (tests + the HUD): counters for the streaming path. */
typedef struct {
    uint32_t hits;             /* acquires that returned DP_PAGE_OK       */
    uint32_t misses;           /* acquires that returned DP_PAGE_LOADING  */
    uint32_t loads;            /* fetch completions delivered to apps     */
    uint32_t prefetch_posted;  /* read-ahead units queued                 */
    uint32_t prefetch_done;    /* read-ahead units that fetched a page    */
    uint32_t prefetch_skipped; /* read-ahead units skipped (resident/cap) */
    uint32_t flushes;          /* write-backs the worker performed        */
    uint32_t media_absent;     /* Rule D4 refusals                        */
    uint32_t quota_errors;     /* K5 refusals                             */
} dp_stream_stats_t;

void dp_stream_stats(dp_stream_stats_t *out);
void dp_stream_reset_stats(void);

#ifdef __cplusplus
}
#endif