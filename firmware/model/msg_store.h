/*
 * msg_store.h — the paged message store (Phase 4, commit F5b).
 *
 * F5a gave every chat a stable uid and a durable directory; F5b gives
 * every chat a durable HISTORY: 4 KB pages of 12 x 340 B
 * dp_msg_rec_t records on DP_TIER_SD at /sdcard/wa/chat_<uid8>.dat,
 * with the flash hot-tail mirror (/flash/tail_<uid8>.dat, the newest
 * 12 messages of the 16 most recently active chats) and a circular
 * /flash/wal.log for power-cut recovery of in-flight records.
 *
 * THE WRITE PATH NEVER TOUCHES STORAGE ON THE CALLING THREAD. An
 * append lands in the chat's RAM staging page (one of 16 slots, two
 * pages each — the same 16 chats the tail mirror covers), and every
 * flash/SD write happens later on the Core-0 io_worker (dp_workers.c
 * calls msg_store_worker_step()), debounced per the flush discipline:
 * only when the bus has been idle >= 500 ms, at most once per 10 s,
 * plus an immediate (forced) flush on screen lock. The UI thread's
 * worst case is a memcpy into a staging page.
 *
 * THE READ PATH IS NON-BLOCKING. msg_store_acquire_window() serves a
 * window of messages from the staging pages (RAM) and the dp_page_cache
 * (dp_stream) — a cache miss returns DP_PAGE_LOADING and posts the
 * fetch; it never waits on storage. With the SD card absent (Rule D4),
 * the newest page falls back to the staging/tail mirror and older
 * pages report DP_PAGE_ERR_MEDIA_ABSENT — never fabricated history.
 *
 * DURABILITY LAYERS, in the order a power cut meets them:
 *   1. the staging page (RAM — lost on a cut),
 *   2. /flash/wal.log (circular, CRC-framed slots — the worker drains
 *      it on the debounce; every append is journalled here FIRST),
 *   3. the SD page files (the history itself, debounced),
 *   4. /flash/tail_<uid8>.dat (the hot tail, debounced).
 * Boot recovery (store_init -> msg_store_wal_recover) replays WAL
 * records that never reached an SD page (dedup by message id against
 * the chat's last page), dropping torn slots by CRC — the journal's
 * torn-tail repair, on the new layout.
 *
 * BODY SPILL (§34 R3): a UTF-8 body longer than the inline 216 B
 * stores a UTF-8-safe prefix inline + DP_MSG_FLAG_BODY_SPILL +
 * media_size_bytes = the FULL length; the whole text goes to a side
 * object /sdcard/wa/body_<uid8>_<seq>.txt (one per spilled message,
 * written through the worker). Reading it back goes through
 * msg_store_read_body() (the dp_stream side-object path; Phase 6 media
 * reuses the same shape). SD absent ⇒ the inline prefix plus an
 * explicit truncated marker from the caller — never a silent cut.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/chat_dir.h"    /* chat_uid_t */
#include "model/dp_msg_rec.h"

/* The app id this store's streams/pages are owned by: DP_APP_MESSAGING.
 * The model boundary cannot include the kernel boundary, so the number
 * is mirrored here and dp_workers.c static-asserts the mirror at the
 * seam (same pattern as DP_STREAM_IO_* <-> dp_io_status_t). */
#define DP_MSG_STORE_APP 1u

#ifdef __cplusplus
extern "C" {
#endif

/* Window size bounds: a window never asks for more than the conversation
 * page's working set (UI_MSG_MAX_PER_CHAT == 24) and can straddle at
 * most DP_MSG_WINDOW_MAX_PAGES pages (24 records span <= 3; the fourth
 * is headroom for a straddling pair). */
#define DP_MSG_WINDOW_MAX       24
#define DP_MSG_WINDOW_MAX_PAGES 4

/* The largest spilled body the side-object path carries (a 3-part
 * concatenated SMS is ~459 GSM-7 chars / ~900 UTF-8 bytes; 1 KB is the
 * round ceiling). A longer body is refused at append (-DP_MSG_ENOROOM),
 * never silently cut. */
#define DP_MSG_SPILL_MAX       1024
/* Full-body SD stream ceiling (64 KB — matches WhatsApp's real message limit).
 * Long bodies stream in chunks straight to /sdcard/wa/b_<hash>.txt on arrival
 * instead of sitting in RAM event/spill queues. */
#define DP_MSG_BODY_STREAM_MAX 65536u

/* Append results. */
#define DP_MSG_OK        0
#define DP_MSG_EBADARG  (-1)
#define DP_MSG_EDUP     (-2)   /* duplicate id: the seam may redeliver   */
#define DP_MSG_EBUSY    (-3)   /* staging full, worker has not drained:  *
                                * the append is refused, never dropped   *
                                * silently — the caller retries          */
#define DP_MSG_ENOROOM  (-4)   /* body over DP_MSG_SPILL_MAX             */

/* One append request. `body` is the full UTF-8 text; the store decides
 * inline vs spill. `msg_seq` is assigned by the store (out_seq). */
typedef struct {
    uint32_t ts;
    char     id[DP_MSG_ID_LEN];
    char     reply_to_id[DP_MSG_ID_LEN];
    char     reply_preview[DP_MSG_REPLY_PREVIEW];
    char     from[DP_MSG_FROM_LEN];
    const char *body;          /* NUL-terminated UTF-8                   */
    uint8_t  ack;
    bool     mine;
    uint16_t media_dur_sec;
    uint32_t media_size_bytes; /* media size (Phase 6); 0 for text       */
} dp_msg_in_t;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* Bring the store up (idempotent): brings the stream/page-cache layer
 * up if the kernel has not already, and reserves the Messaging quota
 * for the read path. Call before the first append/window. */
int  msg_store_init(void);

/* Wipe the RAM state (staging, meta, WAL mirror head, queues).
 * delete_files: also remove every SD/tail file this process wrote
 * (the fixture/test-isolation reset — a fresh load owns the store).
 * The reboot path passes false: SD history outlives a power cycle. */
void msg_store_reset(bool delete_files);

/* ------------------------------------------------------------------ */
/* Write path (UI thread — staging + WAL journal only, never storage)  */
/* ------------------------------------------------------------------ */

int  msg_store_append(chat_uid_t uid, const dp_msg_in_t *in,
                      uint32_t *out_seq);
/* Advance one message's ack (never back — the scale only advances).
 * 1 applied, 0 unknown/no-advance. */
int  msg_store_ack(chat_uid_t uid, const char *msg_id, uint8_t ack);
/* Rename one message id in place (the relay rekey). 1 renamed, 0 no. */
int  msg_store_rekey(chat_uid_t uid, const char *old_id, const char *new_id);
/* MSG-7: flip the first PENDING outgoing message older than the
 * timeout to FAILED. 1 flipped (id written to out_id), 0 none. */
int  msg_store_expire_pending(chat_uid_t uid, uint32_t now,
                              uint32_t timeout_s, char *out_id, size_t cap);
/* The echo guard (sync.c Fix 1): find a PENDING outgoing message with
 * the same ts and body but a different id, rekey it to new_id and
 * advance its ack. 1 consumed, 0 none. Scans the RAM staging only —
 * an echo lands seconds after the send, while the bubble is still
 * staging-resident. */
int  msg_store_consume_echo(chat_uid_t uid, uint32_t ts, const char *body,
                            const char *new_id, uint8_t ack);

uint32_t msg_store_last_ts(chat_uid_t uid);
uint32_t msg_store_last_seq(chat_uid_t uid);

/* ------------------------------------------------------------------ */
/* Read path — the window API (non-blocking; replaces the copy-based   */
/* ui_chat_messages_load for everything that pages)                    */
/* ------------------------------------------------------------------ */

typedef enum {
    DP_WIN_OK = 0,             /* every page of the window resident      */
    DP_WIN_LOADING,            /* >= 1 page fetch in flight; `count` is  *
                                * what is resident — the caller renders   *
                                * the skeleton and retries on the         *
                                * completion (Rule D3)                    */
    DP_WIN_MEDIA_ABSENT,       /* Rule D4: an older page is unreachable   *
                                * (SD gone); the resident part of the     *
                                * window is still valid — never fabricate *
                                * the rest                                */
    DP_WIN_EMPTY,              /* the chat has no messages                */
    DP_WIN_EBADARG,
} dp_win_status_t;

/* A window descriptor. `recs` is caller-owned: put the descriptor in
 * DP_BIG_BSS (it carries 24 x 340 B), never on the task stack. */
typedef struct {
    chat_uid_t uid;
    dp_win_status_t status;
    int      count;            /* records filled (oldest first)          */
    uint32_t first_seq;        /* inclusive; 0 when count == 0           */
    uint32_t last_seq;         /* inclusive                              */
    /* Page provenance, parallel to the pages the window touched:
     * which pages came from where (diagnostics + the next leg's
     * skeleton rendering). */
    uint8_t  n_pages;
    uint32_t page_no[DP_MSG_WINDOW_MAX_PAGES];
    uint8_t  page_src[DP_MSG_WINDOW_MAX_PAGES]; /* 0 staging, 1 sealed,
                                                 * 2 cache, 3 tail file  */
    uint32_t handles[DP_MSG_WINDOW_MAX_PAGES];  /* pinned cache handles  *
                                                 * (0 = not pinned; the  *
                                                 * release unpins them)  */
    dp_msg_rec_t recs[DP_MSG_WINDOW_MAX];
} dp_msg_window_t;

/* Acquire a window. before_seq: exclusive upper bound (seqs < it);
 * 0 = the newest window. count <= DP_MSG_WINDOW_MAX. Never blocks:
 * a cold page posts a fetch and the window reports DP_WIN_LOADING.
 * SD absent: the newest page serves from the staging/tail mirror;
 * older pages report DP_WIN_MEDIA_ABSENT. */
dp_win_status_t msg_store_acquire_window(chat_uid_t uid,
                                         uint32_t before_seq, int count,
                                         dp_msg_window_t *out);
/* Unpin everything the window pinned. Idempotent; safe after a
 * partial acquire. */
void msg_store_release_window(dp_msg_window_t *out);

/* ------------------------------------------------------------------ */
/* Body spill reads (§34 R3)                                           */
/* ------------------------------------------------------------------ */

/* Read a spilled body back in full (from offset 0). *truncated: false when
 * the whole text fit in `buf` and came back; true when more bytes exist past
 * `cap - 1`, or when the SD card / streamed body is absent and only the inline
 * prefix is available (never a silent cut). Returns bytes written, or -1 when
 * unknown. */
int msg_store_read_body(chat_uid_t uid, uint32_t seq, char *buf,
                        size_t cap, bool *truncated);

/* Windowed/paged read of any stored message body (up to DP_MSG_BODY_STREAM_MAX).
 * Reads up to `cap - 1` bytes starting at `offset` into `buf` (NUL-terminated).
 * If `out_total` is non-NULL, receives the total stored byte length.
 * `*truncated` is true when bytes remain past `offset + got` OR when the full
 * SD body is absent and only the inline prefix was returned. */
int msg_store_read_body_range(chat_uid_t uid, uint32_t seq, uint32_t offset,
                              char *buf, size_t cap, uint32_t *out_total,
                              bool *truncated);

/* Stream one chunk of a long message body directly to the SD card
 * (/wa/b_<fnv64(msg_id)>.txt). `offset == 0` initializes an unsealed header;
 * `done == true` seals the header with the final byte length so power cuts or
 * mid-stream disconnects never expose partial data. Safe to call from the
 * relay task before sync_apply assigns a msg_seq. Returns 0 on success, <0 on
 * error (DP_MSG_EBADARG, DP_MSG_ENOROOM, or -1 if SD is absent / write fails). */
int msg_store_stream_body_chunk(const char *msg_id, uint32_t offset,
                                const char *data, size_t len, bool done);

/* S3b/M24: is `id` already resident in RAM for chat `uid` — a staging
 * slot, a queued seal, or a detached eviction-ring page? Exactly the set
 * an append can collide with (EDUP). RAM-only by construction: no I/O,
 * no UI-thread stall. The compose layer's local-id uniqueness check uses
 * this instead of loading every chat. */
bool msg_store_id_resident(chat_uid_t uid, const char *id);

/* The transitional synchronous facade (messages.c): copy the newest
 * <= max records of chat `uid` into out (oldest first), resolving
 * nothing — spilled bodies come back as their inline prefix; the
 * caller resolves side objects through msg_store_read_body(). Returns
 * the count, or -1 on a bad argument. Bounded: staging + at most a
 * couple of page reads; never unbounded, never a copy of the history. */
/* Per-chat (uid, newest-known-message-time) list for the chats that hold
 * messages. store.c uses it to restore the chat ORDER at boot: the old
 * design reproduced order through sync_apply message replay (the fresh
 * bit bumped activity); paged recovery replays MSG records straight into
 * staging, so order is rebuilt from the durable recency signal instead. */
int msg_store_chat_ts_list(chat_uid_t *out_uid, uint32_t *out_ts, int max);

/* Oldest ts among the chat's newest DP_MSG_WINDOW_MAX messages, or 0
 * when the chat holds fewer (nothing can be stale then — every id is
 * still resident and dedup catches it). The sync layer's stale-
 * redelivery guard: a message older than this cutoff, whose id dedup
 * missed, is a redelivery from before the window — dropped without
 * journaling, exactly the old ring's dropped_old. */
uint32_t msg_store_stale_cutoff_ts(chat_uid_t uid);

int msg_store_load_recent(chat_uid_t uid, dp_msg_rec_t *out, int max,
                          int *count);

/* ------------------------------------------------------------------ */
/* Flush discipline (the worker; see the header note)                  */
/* ------------------------------------------------------------------ */

/* Worker-context step (dp_workers.c calls it every pass): drains the
 * WAL mirror, the sealed-page flushes, the tail-mirror writes, the
 * spill writes and the pending fetch retries. `idle_ms` is how long
 * the UI/audio bus has been quiet; writes happen only when
 * idle_ms >= 500 AND >= 10 s passed since the last write, or when a
 * forced flush (screen lock / shutdown) is pending. */
void msg_store_worker_step(uint32_t idle_ms);

/* Ask for an immediate (debounce-bypassing) flush on the next worker
 * pass — the screen-lock / shutdown hook. Never writes on the caller's
 * thread. */
void msg_store_flush_request(void);

/* Test seam: run one worker step SYNCHRONOUSLY on the calling thread
 * with the debounce bypassed (the test harness acts as the worker).
 * Production code never calls this. */
void msg_store_service_sync(void);

/* ------------------------------------------------------------------ */
/* WAL (model/store.c owns the journal API; the storage lives here)    */
/* ------------------------------------------------------------------ */

/* WAL record kinds (the circular /flash/wal.log slot payloads). */
#define DP_WAL_KIND_MSG   1u   /* uid u32 + dp_msg_rec_t                 */
#define DP_WAL_KIND_ACK   2u   /* uid u32 + msg_id + ack                 */
#define DP_WAL_KIND_CHAT  3u   /* the journaled CHAT row blob (store.c)  */
#define DP_WAL_KIND_REKEY 4u   /* uid u32 + old_id + new_id (the relay
                                * rekey, recovered after the MSG record
                                * it renames)                            */

/* Journal one record into the RAM WAL mirror; the worker drains it to
 * /flash/wal.log on the debounce. `wal_seq` is assigned here. */
int msg_store_wal_append(uint16_t kind, const void *payload, size_t len);

/* Boot recovery: scan /flash/wal.log, drop torn slots by CRC, replay
 * complete records. MSG records are applied through the append path
 * with id-dedup against the chat's last page (a record that already
 * reached an SD page is dropped, never duplicated); ACK records go
 * through msg_store_ack(). CHAT records are handed to `apply_chat`
 * (store.c replays them through sync_apply). Repair: when a torn slot
 * was found, the valid records are rewritten under a temporary name
 * and renamed in (#41 B7's rename-atomic repair, on the new layout).
 * Returns the number of records applied. */
int msg_store_wal_recover(int (*apply_chat)(const uint8_t *payload,
                                            size_t len), void *ud);

/* Drop the RAM staging + meta (the transport-claim clear): the WAL, SD
 * pages and tail mirrors stay. The next touch re-derives from durable
 * state. Used when the JSON source wrote before the transport took over. */
void msg_store_clear_staging(void);

/* The fixture/journaling gate: when journaling is off (the fixture
 * transport — invented chats must never reach the user journal), MSG and
 * ACK records are not journalled. store.c gates CHAT records with its
 * own copy of the same flag. */
void msg_store_set_journaling(bool enabled);

/* Size of the WAL file in bytes (0 when absent) — store_log_size(). */
int msg_store_log_size(size_t *out_len);

/* Diagnostics (tests + the HUD). */
typedef struct {
    uint32_t appends;          /* records appended (staging)            */
    uint32_t dupes;            /* rejected duplicates                    */
    uint32_t busy_refusals;    /* DP_MSG_EBUSY refusals                  */
    uint32_t wal_appends;      /* records journalled to the WAL mirror   */
    uint32_t wal_drops;        /* WAL mirror overflows (queue pressure)  */
    uint32_t page_flushes;     /* sealed pages written to SD             */
    uint32_t tail_flushes;     /* tail-mirror pages written to flash     */
    uint32_t tail_evictions;   /* tail slots evicted (17th chat)         */
    uint32_t tail_pressure_evictions; /* tail mirrors evicted by the F5c
                                       * flash-pressure reclaimer (>= 90%
                                       * internal-flash use)             */
    uint32_t spill_writes;     /* side objects written                   */
    uint32_t spill_absent;     /* spill reads refused (SD gone)          */
    uint32_t worker_writes;    /* storage writes the WORKER performed    */
    uint32_t ui_thread_writes; /* MUST stay 0 — the flush-discipline     *
                                * proof: any value here is a flash write *
                                * on the UI thread, by construction      *
                                * impossible; the counter exists so the *
                                * gate can assert it.                    */
    uint32_t recovered;        /* WAL records applied at recovery        */
    uint32_t recovered_dupes;  /* WAL records already on SD (dropped)    */
    uint32_t recovered_foreign;/* fixture-era records dropped at recovery */
    /* S3b/M16: patch queue (record updates for records the UI does not
     * own — sealed pages, worker-claimed slots, card-only records). */
    uint32_t patches_queued;
    uint32_t patches_applied;
    uint32_t patches_dropped;
    /* S3b/B5: ownership-handover counters */
    uint32_t evict_reclaims;   /* UI took a detached page back */
} msg_store_stats_t;

void msg_store_stats(msg_store_stats_t *out);
void msg_store_reset_stats(void);

/* Test seam: list the uids currently held in the tail-mirror staging
 * (the 16 most recently active chats). Returns the count. */
int msg_store_tail_list(chat_uid_t *out, int max);

/* ---- F5c: visible-degradation levers (test seams) ------------------- */

/* Force msg_store_acquire_window() to report DP_WIN_LOADING (status only
 * — no records filled), so the conversation's skeleton path is
 * exercisable without a real cold read. Held until disarmed (the test
 * arms it, observes the skeleton, disarms it, then triggers the retry
 * that fills in place). Never called on the device. */
void msg_store_test_force_loading(bool on);

/* The internal-flash pressure thresholds (percent of total use). At or
 * above DP_MSG_FLASH_PRESSURE_PCT the store reclaims tail mirrors of
 * SD-durable chats, oldest first, until use drops below
 * DP_MSG_FLASH_PRESSURE_STOP_PCT (hysteresis) or no evictable mirror
 * remains. Exposed so a test can assert the same numbers. */
#define DP_MSG_FLASH_PRESSURE_PCT     90
#define DP_MSG_FLASH_PRESSURE_STOP_PCT 85

/* Paths (overridable for tests, store_set_path's pattern). */
#define MSG_STORE_WA_DIR      "wa"
#define MSG_STORE_WAL_PATH    "wal.log"
void msg_store_set_paths(const char *wal_path, const char *wa_dir);

#ifdef __cplusplus
}
#endif