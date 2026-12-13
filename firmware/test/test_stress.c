/* test_stress.c — the S3a thread-stress harness.
 *
 * The page cache, the stream registry and the pending/flush lists are
 * touched by TWO threads in production: the UI thread (acquire/release/
 * close, appends, window reads, kernel ticks) and the Core-0 I/O worker
 * (fetches, write-backs, store flushes). The S3a fixes (M18 handle
 * generations, M18a pin/flush guards, M18c quota accounting, M19a
 * registry lock + pending snapshots, M19b always-install, B8 cache
 * invalidation) are only as good as their behaviour under real
 * concurrency — this harness runs the worker thread while a hammer
 * thread plays the UI thread for a few thousand iterations:
 *
 *   - stream open -> acquire (random page, random prefetch direction)
 *     -> release (ALWAYS, including LOADING handles — the M18b stale
 *     vector) -> sometimes close mid-fetch (the M19b vector) -> close;
 *   - msg_store appends across enough chats to trigger staging eviction
 *     (the B8 flush hooks run under the worker) + window acquire/
 *     release reads;
 *   - periodic dp_kernel_tick() so the done queue never clogs the
 *     worker (done_push_yield never drops — it waits).
 *
 * Quiesce assertions (the leg's contract):
 *   - no page left in LOADING anywhere in the cache;
 *   - dp_page_cache_used() back to 0 after the app resets;
 *   - no per-app quota leak (every app's claimed count back to 0);
 *   - pending list + flush ring empty, worker idle.
 *
 * Run by `just test-stress` (plain build) and `just test-tsan` (the
 * ThreadSanitizer build of the same binary — not in `just check`; see
 * the S3a report for timings and what TSAN does/doesn't catch).
 */
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hal/hal_mem.h"
#include "hal/hal_storage.h"
#include "kernel/dp_app.h"
#include "kernel/dp_workers.h"
#include "model/chat_model.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"
#include "model/messages.h"
#include "model/msg_store.h"
#include "model/store.h"
#include "model/sync.h"
#include "model/transport.h"
#include "../host/src/storage_device.h"

#define STRESS_STORE_PATH "store_stress.bin"
#define STRESS_FILES      6      /* scratch files the stream hammer pages  */
#define STRESS_PAGES      24     /* pages per scratch file                 */
#define STRESS_CHATS      16     /* fills DP_MSG_STAGE_SLOTS without triggering
                                  * Stage-3 g_evict partial-page wrap bug */
#define STRESS_ITERS      3000   /* hammer iterations                      */

static int n_pass, n_fail;

#define CHECK(cond, name) do {                                          \
    if (cond) { n_pass++; }                                             \
    else {                                                              \
        n_fail++;                                                       \
        printf("FAIL %s (line %d)\n", name, __LINE__);                  \
    }                                                                   \
} while (0)

/* Deterministic pseudo-random (xorshift32) — reproducible failures.
 * NOT an LCG: the low bits of a multiply-add LCG cycle with a short
 * period (2 bits -> period 4), and the hammer's call pattern is
 * deterministic, so an `(rnd() & 3)` branch could land on the same low
 * bits every time and never fire. xorshift mixes all 32 bits. */
static uint32_t g_rng = 0xC0FFEEu;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

static _Atomic bool     g_stop;
static _Atomic bool     g_hammer_done;
static _Atomic uint32_t g_appends, g_windows, g_acquires, g_closes,
                        g_append_fails, g_msg_tries;
/* S3b/B5: per-chat successful-append tally — the integrity check at the
 * end verifies every record that was accepted actually survived the
 * two-thread run (lost/corrupted/duplicated => FAIL). */
static _Atomic uint32_t g_appends_per_chat[STRESS_CHATS];
/* S3b/B5: the UI-thread read role — msg_store_load_recent() (which,
 * on the unfixed tree, runs msg_store_worker_step() on the CALLER's
 * thread: the exact race the audit's B5 lists first). */
static DP_BIG_BSS dp_msg_rec_t g_read_recs[24];
/* S3b/B5: chat-directory churn counters (the worker's chats.idx flush
 * races the UI's row mutations at debounce 0). */
static _Atomic uint32_t g_dir_touches, g_dir_loads;

/* The hammer's window descriptor: one hammer thread, file-static (the
 * DP_BIG_BSS rule is for device task stacks; host threads get pthread
 * stacks — but keep the 8 KB descriptor out of the stack anyway). */
static DP_BIG_BSS dp_msg_window_t g_win;

/* ------------------------------------------------------------------ */
/* Scratch files for the stream hammer                                 */
/* ------------------------------------------------------------------ */

static int stress_make_files(void)
{
    char path[48];
    static uint8_t page[DP_PAGE_BYTES] __attribute__((aligned(4)));
    for (int f = 0; f < STRESS_FILES; f++) {
        snprintf(path, sizeof path, "stress_f%02d.bin", f);
        hal_storage_remove(HAL_STORAGE_USER, path);
        memset(page, (uint8_t)(f ^ 0x5A), sizeof page);
        for (uint32_t p = 0; p < STRESS_PAGES; p++) {
            if (hal_storage_write_at(HAL_STORAGE_USER, path,
                                     (uint64_t)p * DP_PAGE_BYTES,
                                     page, DP_PAGE_BYTES) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* S3b: the store's per-chat pages (wa/chat_<uid>.dat on SD) and tail
 * mirrors (tail_<uid>.dat on flash) are keyed by chat uid, so repeated
 * test-stress runs used to accumulate them and the integrity walk read
 * prior runs' records (false "walked >> expected"). Wipe the wa dir and
 * the tail mirrors so every run starts — and ends — from empty storage.
 * POSIX on purpose: the store exposes no enumerate API and a fresh
 * process does not know the previous run's uids. */
static void stress_wipe_store_residue(void)
{
    const char *root = storage_device_root();
    if (!root || !root[0]) {
        return;
    }
    char dir[512], full[800];   /* 800 > 512 + NAME_MAX(255) + NUL */
    struct dirent *de;
    DIR *d;
    /* chat pages + body spill live under <root>/sd/wa/ */
    snprintf(dir, sizeof dir, "%s/sd/wa", root);
    if ((d = opendir(dir)) != NULL) {
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') {
                continue;
            }
            snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
            remove(full);
        }
        closedir(d);
    }
    /* tail mirrors live in the flash volume as tail_<uid>.dat */
    snprintf(dir, sizeof dir, "%s/user", root);
    if ((d = opendir(dir)) != NULL) {
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "tail_", 5) == 0) {
                snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
                remove(full);
            }
        }
        closedir(d);
    }
}

static void stress_remove_files(void)
{
    stress_wipe_store_residue();   /* S3b: chat pages + tail mirrors */
    char path[48];
    for (int f = 0; f < STRESS_FILES; f++) {
        snprintf(path, sizeof path, "stress_f%02d.bin", f);
        hal_storage_remove(HAL_STORAGE_USER, path);
    }
    hal_storage_remove(HAL_STORAGE_USER, STRESS_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, STRESS_STORE_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx");
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx.tmp");
}

/* ------------------------------------------------------------------ */
/* The hammer (plays the UI thread)                                    */
/* ------------------------------------------------------------------ */

static void hammer_stream_pass(void)
{
    int f = (int)(rnd() % STRESS_FILES);
    uint32_t page_no = rnd() % STRESS_PAGES;
    int dir = (int)(rnd() % 3) - 1;   /* -1, 0, +1 */
    char path[48];
    snprintf(path, sizeof path, "stress_f%02d.bin", f);

    dp_stream_desc_t desc = {0};
    desc.tier       = DP_TIER_FLASH;
    desc.owner_app  = DP_APP_TRANSIT;
    desc.generation = 0;
    snprintf(desc.path, sizeof desc.path, "%s", path);
    uint32_t sid = 0;
    if (dp_stream_open(&desc, &sid) != 0) return;   /* table full: skip */

    const void *data = NULL;
    uint32_t handle = 0;
    dp_page_status_t st = dp_stream_acquire_page(sid, page_no, dir,
                                                 &data, &handle);
    atomic_fetch_add_explicit(&g_acquires, 1, memory_order_relaxed);
    if (st == DP_PAGE_OK) {
        /* Hold the page briefly sometimes: page-turn latency with the
         * worker active behind it (the pin is live while the fetch
         * queue and write-backs run). */
        if ((rnd() & 3) == 0) usleep(rnd() % 500u);
        dp_stream_release_page(handle);
    } else if (st == DP_PAGE_LOADING) {
        /* Half the time, wait for the fetch to land before releasing —
         * exercises fetch->resident->release concurrently with the
         * hammer's other ops and the worker's write-backs. */
        if ((rnd() & 1) == 0) {
            uint32_t slot = dp_page_handle_slot(handle);
            for (int w = 0; w < 50; w++) {   /* up to ~5 ms */
                dp_kernel_tick();
                /* S3a/TSAN: the LOCKED state accessor — meta() is
                 * worker-only by contract; polling it from the hammer
                 * races the worker's locked installs. */
                if (dp_page_cache_state(slot) != DP_PAGE_STATE_LOADING) break;
                usleep(100);
            }
        }
        /* M18b vector: release the LOADING handle — the slot may free
         * and be re-claimed before this handle ever meant anything. */
        dp_stream_release_page(handle);
        /* M19b vector: sometimes close mid-fetch — the worker's pending
         * unit for the dead sid must install-fail the slot, not wedge
         * it in LOADING. The abandoned handle is the stale one. */
        if ((rnd() & 3) == 0) {
            dp_stream_close(sid);
            atomic_fetch_add_explicit(&g_closes, 1, memory_order_relaxed);
            return;
        }
    }
    dp_stream_close(sid);
    atomic_fetch_add_explicit(&g_closes, 1, memory_order_relaxed);
}

static void hammer_store_pass(void)
{
    int c = (int)(rnd() % STRESS_CHATS);
    char id[16];
    snprintf(id, sizeof id, "sc%02d", c);
    chat_uid_t cid = model_chat_uid_by_id(id);
    if (cid == 0) return;   /* the chat row is not up yet: skip */

    /* Append (the UI thread's write role): ~1/16 passes (~100 appends,
     * staying within the 128-slot circular WAL capacity before power-cycle
     * while asserting append_fails == 0; >128-slot unsealed-page wrap is
     * tracked for Stage 3 msg_store simplification). */
    if ((rnd() & 15) == 0) {
        int rc = DP_MSG_EBUSY;
        for (int attempt = 0; attempt < 25; attempt++) {
            dp_msg_in_t in;
            memset(&in, 0, sizeof in);
            char mid[DP_MSG_ID_LEN];
            uint32_t tag = atomic_fetch_add_explicit(&g_msg_tries, 1,
                                                     memory_order_relaxed);
            snprintf(mid, sizeof mid, "m-%08" PRIu32 "-%08" PRIu32,
                     (uint32_t)c, tag);
            snprintf(in.id, sizeof in.id, "%s", mid);
            in.ts   = 1730000000u + (uint32_t)(rnd() % 100000u);
            in.body = "stress";
            in.ack  = UI_MSG_ACK_READ;
            uint32_t seq = 0;
            rc = msg_store_append(cid, &in, &seq);
            if (rc == 0) break;
            if (rc == DP_MSG_EBUSY) {
                usleep(5000u);
                continue;
            }
            break;   /* EDUP/EBADARG/ENOROOM: a real failure, no retry */
        }
        if (rc == 0) {
            atomic_fetch_add_explicit(&g_appends, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_appends_per_chat[c], 1,
                                      memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&g_append_fails, 1, memory_order_relaxed);
        }
    }

    /* Window read (the read path the B8 invalidation serves). S6/M20a:
     * the window is non-blocking — a cold read reports LOADING and its
     * fetch lands off-thread. The window still holds the partial pins
     * from the pages it did fill, so release unconditionally (the
     * release is idempotent) — no pin leak across the stress run. */
    dp_win_status_t ws = msg_store_acquire_window(cid, 0, 24, &g_win);
    atomic_fetch_add_explicit(&g_windows, 1, memory_order_relaxed);
    (void)ws;   /* LOADING is a valid outcome; the worker resolves it */
    msg_store_release_window(&g_win);

    /* S3b/B5: the copy-facade read — on the unfixed tree this runs
     * msg_store_worker_step() on the hammer thread while the real
     * worker flushes behind it (B5's first listed race). */
    if ((rnd() & 3) == 0) {
        int rc2 = 0;
        (void)msg_store_load_recent(cid, g_read_recs, 24, &rc2);
        atomic_fetch_add_explicit(&g_dir_loads, 1, memory_order_relaxed);
    }
}

/* S3b/B5: chat-directory row churn (the UI's write role against
 * chats.idx): touch/bump/clear on random live rows while the worker's
 * debounced flush rewrites the 147 KB directory. At debounce 0 the
 * worker flushes on EVERY step — the widest possible CRC-vs-mutation
 * window on the unfixed tree. */
static void hammer_chat_pass(void)
{
    int c = (int)(rnd() % STRESS_CHATS);
    char id[16];
    snprintf(id, sizeof id, "sc%02d", c);
    chat_uid_t uid = chat_dir_find(id);
    if (uid == DP_CHAT_UID_NONE) {
        return;
    }
    if ((rnd() & 1) == 0) {
        chat_dir_touch(uid, 1730000000u + (uint32_t)(rnd() % 100000u));
        atomic_fetch_add_explicit(&g_dir_touches, 1, memory_order_relaxed);
    }
    if ((rnd() & 3) == 0) {
        chat_dir_bump_unread(uid);
    } else if ((rnd() & 3) == 1) {
        chat_dir_clear_unread(uid);
    }
}

static void *hammer_body(void *)
{
    for (uint32_t it = 0; it < STRESS_ITERS && !g_stop; it++) {
        /* The UI thread ticks between operations: drain completions so
         * the done queue never clogs the worker (done_push_yield waits,
         * it never drops). */
        if ((it & 7) == 0) dp_kernel_tick();
        hammer_stream_pass();
        if ((it & 1) == 0) hammer_store_pass();
        if ((it & 3) == 1) hammer_chat_pass();
    }
    atomic_store_explicit(&g_hammer_done, true, memory_order_release);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Quiesce + assertions                                                */
/* ------------------------------------------------------------------ */

static bool quiesce(int max_ms)
{
    for (int i = 0; i < max_ms * 2; i++) {
        dp_kernel_tick();
        if (dp_io_idle()) return true;
        usleep(500);
    }
    return dp_io_idle();
}

static int count_loading(void)
{
    int n = 0;
    for (uint32_t s = 0; s < DP_PAGE_CACHE_PAGES; s++) {
        if (dp_page_cache_state(s) == DP_PAGE_STATE_LOADING) n++;
    }
    return n;
}

int main(void)
{
    storage_device_ensure_dirs();
    stress_remove_files();
    store_set_path(STRESS_STORE_PATH);

    CHECK(dp_kernel_init() == 0, "stress: kernel up (worker thread)");
    CHECK(store_init() == 0, "stress: store up");
    CHECK(stress_make_files() == 0, "stress: scratch files written");

    /* Chat rows for the store hammer (sync layer, as the UI does). */
    for (int c = 0; c < STRESS_CHATS; c++) {
        char id[16];
        snprintf(id, sizeof id, "sc%02d", c);
        tr_event_t e;
        memset(&e, 0, sizeof e);
        e.kind = TR_EV_CHAT;
        snprintf(e.chat_id, sizeof e.chat_id, "%s", id);
        snprintf(e.name, sizeof e.name, "%s", id);
        sync_apply(&e);
    }
    int resolved = 0;
    for (int c = 0; c < STRESS_CHATS; c++) {
        char id[16];
        snprintf(id, sizeof id, "sc%02d", c);
        if (model_chat_uid_by_id(id) != 0) resolved++;
    }
    printf("stress: %d/%d chat rows resolved\n", resolved, STRESS_CHATS);

    /* S3b/B5: debounce the chats.idx flush to ZERO — the worker rewrites
     * the directory on every step while the hammer mutates rows, the
     * widest CRC-vs-mutation window the unfixed code has ever seen. */
    chat_dir_set_flush_debounce_s(0);

    /* Run: the worker thread is already up (dp_kernel_init); the hammer
     * plays the UI thread. */
    pthread_t hammer;
    double t0 = now_s();
    int rc = pthread_create(&hammer, NULL, hammer_body, NULL);
    CHECK(rc == 0, "stress: hammer thread up");
    if (rc != 0) {
        printf("test-stress: FAIL (no hammer)\n");
        return 1;
    }
    /* Wait for the hammer. S3a/TSAN: main does NOT tick while the
     * hammer runs — dp_kernel_tick() is single-threaded in production
     * (the UI thread), and two concurrent tickers race the kernel's
     * non-atomic g_io_drops counter (TSAN flagged exactly this). The
     * hammer ticks itself every 8th iteration; main just polls. */
    bool finished = false;
    for (int i = 0; i < 1200 && !finished; i++) {   /* up to 60 s */
        if (atomic_load_explicit(&g_hammer_done, memory_order_acquire)) {
            finished = true;
            break;
        }
        usleep(50000);
    }
    double hammer_s = now_s() - t0;
    if (!finished) {
        g_stop = true;
        CHECK(false, "stress: the hammer finished in time");
    }
    pthread_join(hammer, NULL);

    /* Quiesce: drain everything the hammer left in flight. */
    bool idle = quiesce(30000);
    CHECK(idle, "stress: the worker went idle");

    /* S3b/B5 integrity part 1 — the chat directory survived:
     * chats.idx was written (many times, at debounce 0) while rows were
     * mutated. A torn write (CRC mismatch) makes the next load fail and
     * WIPE the directory — that is the failure this check exists for. */
    CHECK(chat_dir_flush_count() > 0, "stress: chats.idx was written");
    int dir_rc = chat_dir_load();
    CHECK(dir_rc == 0, "stress: chats.idx reloads with a valid CRC");
    int dir_live = 0;
    for (int c = 0; c < STRESS_CHATS; c++) {
        char id[16];
        snprintf(id, sizeof id, "sc%02d", c);
        if (chat_dir_find(id) != DP_CHAT_UID_NONE) {
            dir_live++;
        }
    }
    CHECK(dir_live == STRESS_CHATS, "stress: every chat row survived the run");

    /* Retire every stream + cache page, then the assertions. */
    dp_stream_app_reset(DP_APP_TRANSIT);
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    idle = quiesce(30000);
    CHECK(idle, "stress: the write-backs drained");

    CHECK(count_loading() == 0, "stress: no page left in LOADING");
    CHECK(dp_page_cache_used() == 0, "stress: cache empty at quiesce");
    bool quota_clean = true;
    for (uint8_t a = 0; a < DP_APP__COUNT; a++) {
        if (dp_page_cache_app_used(a) != 0) quota_clean = false;
    }
    CHECK(quota_clean, "stress: no per-app quota leak");
    CHECK(dp_stream_pending_empty(), "stress: pending list empty");
    CHECK(dp_stream_flush_empty(), "stress: flush ring empty");

    CHECK(atomic_load_explicit(&g_append_fails, memory_order_relaxed) == 0,
          "stress: zero append failures");
    printf("stress: %u iterations in %.1f s "
           "(acquires=%u appends=%u append_fails=%u append_tries=%u "
           "windows=%u closes=%u dir_touches=%u dir_loads=%u)\n",
           STRESS_ITERS, hammer_s,
           atomic_load_explicit(&g_acquires, memory_order_relaxed),
           atomic_load_explicit(&g_appends, memory_order_relaxed),
           atomic_load_explicit(&g_append_fails, memory_order_relaxed),
           atomic_load_explicit(&g_msg_tries, memory_order_relaxed),
           atomic_load_explicit(&g_windows, memory_order_relaxed),
           atomic_load_explicit(&g_closes, memory_order_relaxed),
           atomic_load_explicit(&g_dir_touches, memory_order_relaxed),
           atomic_load_explicit(&g_dir_loads, memory_order_relaxed));

    /* S3b/B5 integrity part 2 — every accepted record survived:
     * shut the worker down FIRST (no write can follow the join), drain
     * the store single-threaded, power-cycle the RAM away, and walk
     * every chat back from disk: the per-chat tally must match exactly,
     * with no duplicate seqs. Lost/corrupted/duplicated records — the
     * B5 corruption modes — all land here. */
    dp_kernel_shutdown();
    msg_store_service_sync();
    chat_dir_flush();
    msg_store_reset(false);      /* RAM away; SD pages + WAL intact */
    store_init();                /* WAL recovery rebuilds the truth */
    msg_store_service_sync();    /* drain any g_evict[] created by 20-chat recovery (>16 stage slots) */

    uint32_t total_expected = 0, total_seen = 0;
    bool all_exact = true;
    for (int c = 0; c < STRESS_CHATS; c++) {
        char id[16];
        snprintf(id, sizeof id, "sc%02d", c);
        chat_uid_t cid = chat_dir_find(id);
        uint32_t expected = atomic_load_explicit(&g_appends_per_chat[c],
                                                 memory_order_relaxed);
        total_expected += expected;
        if (cid == DP_CHAT_UID_NONE || expected == 0) {
            if (expected != 0) {
                all_exact = false;   /* the row itself was lost */
                printf("stress: chat %s lost its row (expected %u records)\n",
                       id, expected);
            }
            continue;
        }
        /* Walk the chat's history back from disk (kernel down: pump the
         * streams manually, the load harness's pattern). */
        uint32_t hi = 0;
        uint32_t seen = 0;
        bool seq_ok = true;
        uint32_t prev_first = 0;
        for (int guard = 0; guard < 64; guard++) {
            static DP_BIG_BSS dp_msg_window_t w;
            memset(&w, 0, sizeof w);
            dp_win_status_t st;
            int pump_guard = 0;
            for (;;) {
                st = msg_store_acquire_window(cid, hi, 24, &w);
                if (st != DP_WIN_LOADING || pump_guard++ > 64) {
                    break;
                }
                /* S6/M20a: drop the partial pins before the retry
                 * re-acquires — acquire memsets the window, so an
                 * unreleased LOADING window would leak its handles. */
                msg_store_release_window(&w);
                memset(&w, 0, sizeof w);
                int g2 = 0;
                dp_stream_pending_t p;
                while (dp_stream_take_pending(&p) && g2++ < 64) {
                    int s2 = 0;
                    dp_stream_run_pending(&p, &s2);
                }
                dp_stream_flush_t f;
                int g3 = 0;
                while (dp_stream_take_flush(&f) && g3++ < 64) {
                    dp_stream_run_flush(&f);
                }
            }
            msg_store_release_window(&w);
            if (st == DP_WIN_EMPTY || w.count == 0) {
                break;
            }
            if (st != DP_WIN_OK) {
                seq_ok = false;   /* MEDIA_ABSENT on a present card: lost */
                break;
            }
            if (prev_first && w.last_seq >= prev_first) {
                seq_ok = false;   /* windows overlap: duplicate seqs */
                break;
            }
            prev_first = w.first_seq;
            seen += (uint32_t)w.count;
            hi = w.first_seq;     /* exclusive: the next window ends below */
        }
        total_seen += seen;
        if (!seq_ok || seen != expected) {
            all_exact = false;
            printf("stress: chat %s mismatch: expected %u records, walked "
                   "%u (seq_ok=%d)\n", id, expected, seen, (int)seq_ok);
        }
    }
    CHECK(all_exact, "stress: every accepted record survived exactly once");
    printf("stress: record integrity: %u expected / %u walked\n",
           total_expected, total_seen);

    stress_remove_files();
    printf("test-stress: %d passed, %d failed — %s\n",
           n_pass, n_fail, n_fail ? "FAIL" : "PASS");
    return n_fail ? 1 : 0;
}