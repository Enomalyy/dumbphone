/*
 * test_load_harness.c — the 4-profile load harness (Phase 4, commit F7).
 *
 * The roadmap's Phase 4 promise, measured: the paged store absorbs the
 * real messaging workload without ever blocking the UI thread. Four
 * profiles, each printing one machine-readable line
 * (PROFILE n: PASS name=... metric=...) the same way the gate markers
 * do:
 *
 *   Profile 1 — sustained:  100 msgs/hour compressed into 60 one-minute
 *              ticks across one hot chat + nine others. Zero UI-thread
 *              flash writes, steady-state app allocations at the scene
 *              ceiling (the chat/conv scenes are exact-0), msg_seq
 *              continuity everywhere.
 *   Profile 2 — burst:      50 messages in 60 s with a 15/s peak. <= 8
 *              events drained per tick (DP_BURST_DRAIN_MAX), redraws
 *              coalesced to 4 Hz (DP_BURST_REDRAW_MS — observed through
 *              the NOTIF-3 pin, which only a refresh updates), the
 *              viewport stays pinned with the correct "↓ N" count,
 *              nothing dropped.
 *   Profile 3 — first-sync backfill: 5,000 messages across 100 chats
 *              loaded as fast as the store allows. Ordering stability
 *              (SYNC-2: an older backfill never reshuffles the list),
 *              the page-cache hit rate (measured; the floor is the
 *              measured value, defended in the commit message), total
 *              time and peak pinned pages, and the app's 128-page
 *              quota never exceeded.
 *   Profile 4 — audio + burst: 16 kHz IMA-ADPCM page streaming (8 KB/s,
 *              one 4 KB page consumed per 512 ms) through dp_stream,
 *              interleaved with a 50-message burst sharing the same
 *              worker pump. No audio page starves past its consumption
 *              period; UI stalls stay at zero.
 *
 * Plus the uid-equality proof: the firmware's chat_uid_of() must agree
 * with tools/import_waha_to_sd.py's fnv1a_32() (the same table lives in
 * both), and the committed fixture (firmware/fixtures/wa_import/,
 * compiled by the Python tool) must load through the REAL store: the
 * chats.idx header + CRC, the partitioned directory, the 340 B records
 * with their CRC32s, the 4 KB page framing, and the spilled-body side
 * object.
 *
 * Worker model: the harness IS the worker — it acts through the
 * documented test seams (msg_store_service_sync for the store's flush
 * pass, the inline dp_stream pump for fetch retries, the same model the
 * WASM build runs). Deterministic by design; `just check` runs it
 * offline, no device, no simulator, no network.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../host/src/storage_device.h"

#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_mem.h"
#include "hal/hal_storage.h"
#include "model/chat_dir.h"
#include "model/chat_model.h"
#include "model/dp_mem_budget.h"
#include "model/dp_msg_rec.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"
#include "model/messages.h"
#include "model/msg_store.h"
#include "model/store.h"
#include "model/sync.h"
#include "model/transport.h"
#include "ui/ui_chat_view.h"
#include "ui/ui_compose.h"
#include "ui/ui_field.h"
#include "ui/ui_shell.h"
#include "ui/ui_port.h"
#include "../kernel/dp_app.h"

/* The committed gate fixture, compiled by tools/import_waha_to_sd.py
 * --small (CMake defines LH_FIXTURE_DIR from ${FW_DIR}). */
#ifndef LH_FIXTURE_DIR
#define LH_FIXTURE_DIR "fixtures/wa_import"
#endif

#define LH_STORE_PATH "load_harness.bin"

/* The shell-boot seam (test_host.c owns the g_shell_up guard). */
void lh_shell_ensure_init(void);

/* ------------------------------------------------------------------ */
/* Plumbing                                                            */
/* ------------------------------------------------------------------ */

static int lh_pass, lh_fail;

/* The harness's own chat ids — every one it may ever append to.
 * lh_clean_stale() below deletes their pages/tails/spills, because a
 * previous run that died mid-profile leaves files behind and the store
 * does NOT clean them up at the next boot: derive_cold() would happily
 * derive a phantom next_seq from last run's tail mirror (the F7 leg
 * caught exactly this: chat 30's first append saw seq 52 from a dead
 * run's tail_*.dat). The sweep only ever touches the harness's own uids
 * — never the live simulator's chats.
 *
 * B2: tail mirrors live on the flash tier now (msg_store's flash_part()
 * moved HAL_STORAGE_SYSTEM -> HAL_STORAGE_USER), so the sweep removes
 * each tail from BOTH tiers — the SYSTEM line clears pre-B2 leftovers,
 * the USER line the current ones. */
static void lh_clean_stale(void)
{
    char id[24];
    char path[64];
    for (int i = 0; i < 10; i++) {
        snprintf(id, sizeof id, "p1-chat-%d", i);
        chat_uid_t uid = chat_uid_of(id);
        snprintf(path, sizeof path, "wa/chat_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SD, path);
        snprintf(path, sizeof path, "tail_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SYSTEM, path);
        hal_storage_remove(HAL_STORAGE_USER, path);
    }
    const char *single[] = {"p2-main", "p4-burst"};
    for (int s = 0; s < 2; s++) {
        chat_uid_t uid = chat_uid_of(single[s]);
        snprintf(path, sizeof path, "wa/chat_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SD, path);
        snprintf(path, sizeof path, "tail_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SYSTEM, path);
        hal_storage_remove(HAL_STORAGE_USER, path);
        for (uint32_t seq = 1; seq <= 4; seq++) {
            snprintf(path, sizeof path, "wa/body_%08x_%u.txt",
                     (unsigned)uid, (unsigned)seq);
            hal_storage_remove(HAL_STORAGE_SD, path);
        }
    }
    for (int i = 0; i < 100; i++) {
        snprintf(id, sizeof id, "p3-c%03d", i);
        chat_uid_t uid = chat_uid_of(id);
        snprintf(path, sizeof path, "wa/chat_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SD, path);
        snprintf(path, sizeof path, "tail_%08x.dat", (unsigned)uid);
        hal_storage_remove(HAL_STORAGE_SYSTEM, path);
        hal_storage_remove(HAL_STORAGE_USER, path);
    }
}

#define LCHK(cond, name) do {                                        \
    if (cond) {                                                      \
        lh_pass++;                                                   \
    } else {                                                         \
        lh_fail++;                                                   \
        printf("FAIL %s (line %d)\n", name, __LINE__);               \
    }                                                                \
} while (0)

static long long lh_sd_file_size(chat_uid_t uid)
{
    char path[64];
    snprintf(path, sizeof path, "wa/chat_%08x.dat", (unsigned)uid);
    size_t len = 0;
    if (hal_storage_size(HAL_STORAGE_SD, path, &len) == 0) {
        return (long long)len;
    }
    return -1;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* The event builders (the same shapes test_host.c uses). */
static tr_event_t lh_ev_chat(const char *id, const char *name, bool group,
                             bool sms)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_CHAT;
    snprintf(e.chat_id, sizeof e.chat_id, "%s", id);
    snprintf(e.name, sizeof e.name, "%s", name);
    e.group = group;
    e.sms = sms;
    return e;
}

static tr_event_t lh_ev_msg(const char *id, const char *chat, const char *body,
                            uint32_t ts, bool fresh)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_MESSAGE;
    snprintf(e.msg_id, sizeof e.msg_id, "%s", id);
    snprintf(e.chat_id, sizeof e.chat_id, "%s", chat);
    snprintf(e.body, sizeof e.body, "%s", body);
    e.ts = ts;
    e.fresh = fresh;
    return e;
}

/* A full reset on the harness's own path (the store_test_reset pattern,
 * plus the model resets the profiles need between themselves). */
static void lh_store_reset(void)
{
    hal_storage_remove(HAL_STORAGE_USER, LH_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, LH_STORE_PATH ".tmp");
    hal_storage_remove(HAL_STORAGE_SYSTEM, LH_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, LH_STORE_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH ".repair");
    msg_store_reset(true);
    msg_store_reset_stats();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    store_set_journaling(true);
    store_set_path(LH_STORE_PATH);
    store_init();
}

/* The inline worker pump (the WASM model): run every queued stream unit
 * to completion. Production hosts this on the Core-0 io_worker; the
 * harness IS the worker, so the profiles stay deterministic. */
static void lh_pump_streams(void)
{
    int guard = 0;
    dp_stream_pending_t p;
    while (dp_stream_take_pending(&p) && guard++ < 4096) {
        int st = 0;
        dp_stream_run_pending(&p, &st);
    }
    guard = 0;
    dp_stream_flush_t f;
    while (dp_stream_take_flush(&f) && guard++ < 4096) {
        dp_stream_run_flush(&f);
    }
}

/* S6/M20a: the window API is non-blocking (MEM-4) — a cold window
 * reports DP_WIN_LOADING and posts its fetches. The harness's data
 * checks verify the FIXTURE's records, not the async contract, so they
 * drive the worker on the test thread and re-acquire until the window
 * resolves (the production retry loop's pump). LOADING after the budget
 * is a genuine failure and returns for the caller's LCHK to catch. */
static dp_win_status_t lh_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                         int count, dp_msg_window_t *out)
{
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 512; i++) {
        dp_win_status_t st =
            msg_store_acquire_window(uid, before_seq, count, out);
        if (st != DP_WIN_LOADING) {
            return st;   /* the caller owns the window (and its handles) */
        }
        msg_store_release_window(out);   /* drop the partial pins */
        memset(out, 0, sizeof *out);
        lh_pump_streams();
    }
    return DP_WIN_LOADING;
}

/* Walk one chat's whole history backwards, 24 at a time. Every record's
 * body must read "<tag> <seq-1>" — the scheme every profile uses — so a
 * dropped, duplicated, reordered or CRC-broken record fails the walk.
 * Returns the number of records walked, or a negative encoding of the
 * window that failed to complete. *peak_pages samples the app's cache
 * use after every acquire (the quota proof). */
static int lh_walk(chat_uid_t uid, const char *tag, bool *order_ok,
                   bool *seq_ok, bool *body_ok, uint32_t *peak_pages)
{
    static DP_BIG_BSS dp_msg_window_t w;
    *order_ok = true;
    *seq_ok = true;
    *body_ok = true;
    uint32_t hi = 0;
    int walked = 0;
    int dbg = getenv("LH_DEBUG") != NULL;
    for (int guard = 0; guard < 2048; guard++) {
        memset(&w, 0, sizeof w);
        dp_win_status_t s = msg_store_acquire_window(uid, hi,
                                                     DP_MSG_WINDOW_MAX, &w);
        if (dbg) {
            fprintf(stderr, "[walk] uid=%08X hi=%u s=%d count=%d "
                    "first=%u last=%u cache_used=%u\n", (unsigned)uid,
                    hi, (int)s, w.count, (unsigned)w.first_seq,
                    (unsigned)w.last_seq,
                    (unsigned)dp_page_cache_app_used(DP_MSG_STORE_APP));
        }
        if (peak_pages) {
            uint32_t used = dp_page_cache_app_used(DP_MSG_STORE_APP);
            if (used > *peak_pages) {
                *peak_pages = used;
            }
        }
        /* The worker's share: run the fetches this walk posted, so the
         * next window finds the page resident (the cache-warming model
         * the read path relies on in production). */
        lh_pump_streams();
        if (s == DP_WIN_LOADING) {
            /* S6/M20a: the window API is non-blocking (MEM-4) — a cold
             * window reports LOADING and posts its fetches. Retry the
             * SAME window after the pump landed them; the guard bounds
             * the retries and each pump makes the walk's pages
             * resident, so the window resolves a few retries in. */
            msg_store_release_window(&w);
            continue;
        }
        if (s == DP_WIN_EMPTY || w.count == 0) {
            msg_store_release_window(&w);
            break;
        }
        if (s != DP_WIN_OK) {
            msg_store_release_window(&w);
            return -walked - 1;
        }
        for (int i = 0; i < w.count; i++) {
            if (w.recs[i].msg_seq == 0) {
                *seq_ok = false;
                break;
            }
            if (i > 0) {
                if (w.recs[i].ts < w.recs[i - 1].ts) {
                    *order_ok = false;
                }
                if (w.recs[i].msg_seq != w.recs[i - 1].msg_seq + 1) {
                    *seq_ok = false;
                }
            }
            char want[48];
            snprintf(want, sizeof want, "%s %u", tag,
                     (unsigned)(w.recs[i].msg_seq - 1));
            if (strcmp(w.recs[i].body, want) != 0) {
                *body_ok = false;
            }
        }
        if (w.first_seq != w.recs[0].msg_seq ||
            w.last_seq != w.recs[w.count - 1].msg_seq) {
            *seq_ok = false;
        }
        walked += w.count;
        uint32_t first = w.first_seq;   /* read before the release */
        msg_store_release_window(&w);
        if (first == 1) {
            break;
        }
        hi = first;
    }
    return walked;
}

/* ------------------------------------------------------------------ */
/* The uid-equality proof + the committed-fixture load                 */
/* ------------------------------------------------------------------ */

/* The same table tools/import_waha_to_sd.py checks in --self-test. The
 * Python tool computes fnv1a_32(chat_id); the firmware must agree — and
 * the fixture load below proves it end to end: the fixture's file names
 * ARE the uids, and the store resolves every window through them. */
static const struct {
    const char *id;
    uint32_t    uid;
} lh_uid_table[] = {
    {"9725000001@c.us",           0x65917778u},
    {"9725000002@c.us",           0x96FC56B3u},
    {"9725000003@c.us",           0xB27F99D6u},
    {"9725000004@c.us",           0x477ABD09u},
    {"120363000000000001@g.us",   0xA1F5D3E8u},
    {"120363000000000002@g.us",   0xF36F0F63u},
    {"972541112233",              0xFBEF48DBu},
    {"97251000000@c.us",          0xC8DCA988u},
    {"97251000001@c.us",          0xC626EDDDu},
};

static void lh_test_uid_equality(void)
{
    for (size_t i = 0; i < sizeof lh_uid_table / sizeof lh_uid_table[0];
         i++) {
        chat_uid_t got = chat_uid_of(lh_uid_table[i].id);
        if (got == lh_uid_table[i].uid) {
            lh_pass++;
        } else {
            lh_fail++;
            printf("FAIL f7-uid: chat_uid_of(\"%s\") = 0x%08X, the Python "
                   "tool's fnv1a_32 says 0x%08X (line %d)\n",
                   lh_uid_table[i].id, (unsigned)got,
                   (unsigned)lh_uid_table[i].uid, __LINE__);
        }
    }
}

/* Copy the committed fixture into a scratch storage root and load it
 * through the REAL store path — the byte-format proof. Chunked: the
 * chats.idx is 147 KB (20 B header + 576 x 256 B slots). */
static bool lh_copy_file(const char *src, hal_storage_part_t part,
                         const char *dst)
{
    static uint8_t buf[8192];
    FILE *f = fopen(src, "rb");
    if (!f) {
        return false;
    }
    bool ok = true;
    size_t off = 0;
    for (;;) {
        size_t n = fread(buf, 1, sizeof buf, f);
        if (n == 0) {
            break;
        }
        if (hal_storage_write_at(part, dst, off, buf, n) != 0) {
            ok = false;
            break;
        }
        off += n;
    }
    fclose(f);
    return ok && off > 0;
}

static void lh_test_fixture_load(void)
{
    /* A scratch root so the fixture never touches the live store. */
    storage_device_set_config(0, 0, 1, 0, "data-load-fixture");
    storage_device_ensure_dirs();

    bool ok = true;
    ok &= lh_copy_file(LH_FIXTURE_DIR "/user/chats.idx",
                       HAL_STORAGE_USER, "chats.idx");
    ok &= lh_copy_file(LH_FIXTURE_DIR "/sd/wa/chat_65917778.dat",
                       HAL_STORAGE_SD, "wa/chat_65917778.dat");
    ok &= lh_copy_file(LH_FIXTURE_DIR "/sd/wa/chat_a1f5d3e8.dat",
                       HAL_STORAGE_SD, "wa/chat_a1f5d3e8.dat");
    ok &= lh_copy_file(LH_FIXTURE_DIR "/sd/wa/chat_fbef48db.dat",
                       HAL_STORAGE_SD, "wa/chat_fbef48db.dat");
    ok &= lh_copy_file(LH_FIXTURE_DIR "/sd/wa/body_fbef48db_2.txt",
                       HAL_STORAGE_SD, "wa/body_fbef48db_2.txt");
    LCHK(ok, "f7-fixture: the committed fixture copied into the scratch root");
    if (!ok) {
        goto teardown;
    }

    {
        /* chats.idx: magic/version/slots/CRC must check out, and the
         * three chats must land with the right uids and partitions. */
        LCHK(chat_dir_load() == 0,
             "f7-fixture: chats.idx loads (header + CRC + shape)");
        chat_uid_t uid_dana = chat_uid_of("9725000001@c.us");
        chat_uid_t uid_grp = chat_uid_of("120363000000000001@g.us");
        chat_uid_t uid_sms = chat_uid_of("972541112233");
        LCHK(uid_dana == 0x65917778u && uid_grp == 0xA1F5D3E8u &&
             uid_sms == 0xFBEF48DBu,
             "f7-fixture: the fixture's uids are the fnv1a values");
        LCHK(chat_dir_find("9725000001@c.us") == uid_dana &&
             chat_dir_find("120363000000000001@g.us") == uid_grp &&
             chat_dir_find("972541112233") == uid_sms,
             "f7-fixture: every fixture chat resolves by id");

        store_init();

        /* The WA thread: 30 records, ordered, contiguous seqs. (The
         * fixture's bodies carry the "for Dana" suffix, so the walk's
         * "<tag> <seq-1>" body scheme does not apply here — count,
         * order and seq are the byte-format proof for this chat; the
         * body scheme is proven by profiles 1-4.) */
        bool order_ok, seq_ok, body_ok;
        int walked = lh_walk(uid_dana, "thread message", &order_ok, &seq_ok,
                             &body_ok, NULL);
        LCHK(walked == 30,
             "f7-fixture: Dana's 30 records are addressable");
        LCHK(seq_ok && order_ok,
             "f7-fixture: Dana's history is ordered with contiguous seqs");

        /* The group chat: 12 records, and the sender names survived in
         * from[] (the group fixture's defining feature). */
        walked = lh_walk(uid_grp, "thread message", &order_ok, &seq_ok,
                         &body_ok, NULL);
        LCHK(walked == 12,
             "f7-fixture: the group's 12 records are addressable");
        static DP_BIG_BSS dp_msg_window_t w;
        dp_win_status_t s = lh_acquire_window(uid_grp, 0, 4, &w);
        LCHK(s == DP_WIN_OK && w.count == 4,
             "f7-fixture: the group's newest window loads");
        bool senders_ok = (s == DP_WIN_OK);
        for (int i = 0; s == DP_WIN_OK && i < w.count; i++) {
            if (w.recs[i].from[0] == '\0') {
                senders_ok = false;
            }
        }
        LCHK(senders_ok,
             "f7-fixture: the group carries sender names in from[]");
        msg_store_release_window(&w);

        /* The SMS thread: 6 records, and the 3-part Hebrew message
         * (seq 2) spills — flagged, sized, and reads back in full from
         * the side object with no truncation. */
        s = lh_acquire_window(uid_sms, 0, DP_MSG_WINDOW_MAX, &w);
        LCHK(s == DP_WIN_OK && w.count == 6,
             "f7-fixture: the SMS thread's 6 records are addressable");
        bool spill_ok = false;
        for (int i = 0; s == DP_WIN_OK && i < w.count; i++) {
            if (w.recs[i].msg_seq == 2) {
                spill_ok = (w.recs[i].flags & DP_MSG_FLAG_BODY_SPILL) != 0 &&
                           w.recs[i].media_size_bytes >
                           DP_MSG_BODY_INLINE - 1;
            }
        }
        LCHK(spill_ok,
             "f7-fixture: the 3-part Hebrew message is flagged BODY_SPILL");
        msg_store_release_window(&w);

        char full[DP_MSG_SPILL_MAX + 1];
        bool truncated = true;
        int n = msg_store_read_body(uid_sms, 2, full, sizeof full,
                                    &truncated);
        LCHK(n > 0 && !truncated,
             "f7-fixture: the spilled body reads back in full (no marker)");
        /* The side object on the medium must equal what the read path
         * returns — the tool wrote the same bytes the store reads. */
        static uint8_t side[DP_MSG_SPILL_MAX + 1];
        size_t got = 0;
        LCHK(hal_storage_read_file(HAL_STORAGE_SD, "wa/body_fbef48db_2.txt",
                                   side, sizeof side - 1, &got) == 0 &&
             got == (size_t)n && memcmp(side, full, (size_t)n) == 0,
             "f7-fixture: the side object equals the read-back body");
    }

teardown:
    /* Teardown: the scratch root goes away entirely. */
    msg_store_reset(true);
    model_chats_live_reset();
    sync_reset();
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx");
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx.tmp");
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_SD, "wa/chat_65917778.dat");
    hal_storage_remove(HAL_STORAGE_SD, "wa/chat_a1f5d3e8.dat");
    hal_storage_remove(HAL_STORAGE_SD, "wa/chat_fbef48db.dat");
    hal_storage_remove(HAL_STORAGE_SD, "wa/body_fbef48db_2.txt");
    /* Restore the HARNESS root, not the stock one: this test runs inside
     * load_harness_run(), and a NULL here would drop every later profile
     * back onto data/ — where clean_stale (scratch root) can no longer
     * clear the profiles' files (F7: that stranding seeded phantom
     * next_seq values from stale runs and broke the backfill profile). */
    storage_device_set_config(0, 0, 1, 0, "data-load-harness");
    rmdir("data-load-fixture/user");
    rmdir("data-load-fixture/system");
    rmdir("data-load-fixture/sd/wa");
    rmdir("data-load-fixture/sd");
    rmdir("data-load-fixture");
    store_set_path(LH_STORE_PATH);
}

/* ------------------------------------------------------------------ */
/* Profile 1 — sustained: 100 msgs/hour, compressed into 60 ticks      */
/* ------------------------------------------------------------------ */

#define LH_P1_BASE 1796000000u

static void lh_profile1_sustained(void)
{
    lh_store_reset();

    /* One hot chat + nine others: the sustained mix. */
    enum { N = 10 };
    chat_uid_t uids[N];
    char ids[N][24];
    int per_chat[N] = {0};
    for (int i = 0; i < N; i++) {
        snprintf(ids[i], sizeof ids[i], "p1-chat-%d", i);
        tr_event_t c = lh_ev_chat(ids[i], i == 0 ? "Hot chat" : "Chat",
                                  false, false);
        sync_apply(&c);
        uids[i] = model_chat_uid_by_id(ids[i]);
        LCHK(uids[i] != DP_CHAT_UID_NONE, "p1: the chat is seeded");
    }

    /* 100 msgs/hour = 1.67/min: ticks 0..39 carry 2, ticks 40..59 carry
     * 1. One minute of wall clock per tick, compressed. */
    msg_store_reset_stats();
    uint64_t t0 = now_us();
    int appended = 0;
    for (int tick = 0; tick < 60; tick++) {
        int n = tick < 40 ? 2 : 1;
        for (int j = 0; j < n; j++) {
            int ci = appended % N;           /* round-robin the chats   */
            char id[24], body[32];
            snprintf(id, sizeof id, "p1-%d", appended);
            snprintf(body, sizeof body, "p1-chat-%d %d", ci, per_chat[ci]);
            tr_event_t e = lh_ev_msg(id, ids[ci], body,
                                     LH_P1_BASE + (uint32_t)tick * 60u +
                                     (uint32_t)j * 7u, true);
            sync_apply(&e);
            per_chat[ci]++;
            appended++;
        }
        msg_store_service_sync();   /* the worker catches up every tick  */
    }
    msg_store_service_sync();
    uint64_t elapsed_ms = (now_us() - t0) / 1000;

    msg_store_stats_t st;
    msg_store_stats(&st);
    bool writes_ok = (st.ui_thread_writes == 0);
    LCHK(writes_ok,
         "p1: zero storage writes on the UI thread (flush discipline)");
    LCHK(appended == 100, "p1: 100 messages appended");

    /* msg_seq continuity + order + bodies in every chat. */
    bool all_ok = true;
    int total_walked = 0;
    for (int i = 0; i < N; i++) {
        bool order_ok, seq_ok, body_ok;
        char tag[24];
        snprintf(tag, sizeof tag, "p1-chat-%d", i);
        int walked = lh_walk(uids[i], tag, &order_ok, &seq_ok, &body_ok,
                             NULL);
        if (walked != per_chat[i] || !order_ok || !seq_ok || !body_ok) {
            all_ok = false;
        }
        total_walked += walked;
    }
    LCHK(all_ok && total_walked == 100,
         "p1: every chat walks back intact (seq continuity, order, "
         "bodies)");

    /* Steady-state app allocations at the scene ceiling: the chat-list
     * and conversation scenes are exact-0 in constraints.json, so a
     * settled tick with no pending events must allocate nothing on the
     * app side. Two warm-up iterations first (lazy page build). */
    lh_shell_ensure_init();
    ui_shell_show_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    ui_shell_run_iteration();
    dp_mem_reset_frame_allocs();
    ui_shell_run_iteration();
    uint32_t steady_allocs = dp_mem_frame_allocs_app();
    LCHK(steady_allocs == 0,
         "p1: steady-state app allocations at the scene ceiling (0)");

    bool pass = writes_ok && all_ok && total_walked == 100 &&
                steady_allocs == 0;
    printf("PROFILE 1: %s name=sustained metric=msgs=100 ticks=60 "
           "ui_writes=%u steady_app_allocs=%u walked=%d time_ms=%llu\n",
           pass ? "PASS" : "FAIL", (unsigned)st.ui_thread_writes,
           (unsigned)steady_allocs, total_walked,
           (unsigned long long)elapsed_ms);

    lh_store_reset();
}

/* ------------------------------------------------------------------ */
/* Profile 2 — burst: 50 messages in 60 s, peaks up to 15/s            */
/* ------------------------------------------------------------------ */

#define LH_QMAX 128
static tr_event_t lh_q[LH_QMAX];
static int lh_qh, lh_qt, lh_qn;

static int lh_poll(tr_event_t *out, int max)
{
    int got = 0;
    while (got < max && lh_qn > 0) {
        *out = lh_q[lh_qh];
        lh_qh = (lh_qh + 1) % LH_QMAX;
        lh_qn--;
        got++;
    }
    return got;
}

static int lh_depth(void) { return lh_qn; }
static const char *lh_status(void) { return "lh-burst"; }
static const tr_ops_t lh_ops = {
    .name = "lh-burst", .poll = lh_poll, .depth = lh_depth,
    .status = lh_status,
};

#define LH_P2_BASE 1796100000u

static void lh_profile2_burst(void)
{
    lh_store_reset();

    tr_event_t c = lh_ev_chat("p2-main", "Burst target", false, false);
    sync_apply(&c);
    chat_uid_t uid = model_chat_uid_by_id("p2-main");
    LCHK(uid != DP_CHAT_UID_NONE, "p2: the chat is seeded");

    /* 30 messages of history so the viewport can actually overflow.
     * Drained per append: the staging tier holds 24 records of headroom
     * per chat, and a refused append (EBUSY) is dropped by sync_apply
     * by design — the worker model says the store drains every pass. */
    for (int i = 0; i < 30; i++) {
        char id[16], body[24];
        snprintf(id, sizeof id, "p2-pre-%d", i);
        snprintf(body, sizeof body, "p2-main %d", i);
        tr_event_t e = lh_ev_msg(id, "p2-main", body,
                                 LH_P2_BASE + (uint32_t)i * 3u, true);
        sync_apply(&e);
        msg_store_service_sync();
    }
    msg_store_service_sync();

    /* Open the conversation and hold the viewport up (the F5c burst
     * test's exact pattern). */
    lh_shell_ensure_init();
    ui_chatview_set_back_cb(NULL);
    /* push, not show: the refresh gate reads screen_stack[stack_top]
     * (the invariant at ui_shell.c:494), and show_screen() alone leaves
     * the stack stale — the chatview would never get its coalesced
     * refresh during the flood. */
    ui_shell_push_screen(UI_SCREEN_CONV);
    ui_chatview_open(uid, "Burst target");
    ui_field_set_focus(ui_compose_field(), false);
    for (int i = 0; i < 5; i++) {
        ui_chatview_key(HAL_KEY_UP, 0, 7000u + (uint32_t)i);
    }

    /* Prime the 4 Hz gate: one NON-burst tick with a dirty event runs
     * the gated refresh, which stamps g_last_redraw_ms with the current
     * LVGL tick. Without the primer the stamp is 0 while the tick clock
     * sits at tens of thousands of ms (the sim clock seeds it), so
     * every flood tick would look "overdue" and the coalescing below
     * could never be observed. The CHAT event changes no message. */
    {
        tr_event_t up = lh_ev_chat("p2-main", "Burst target", false, false);
        sync_apply(&up);
        ui_shell_run_iteration();
        msg_store_service_sync();
    }

    /* The flood: 50 messages in 60 s — 15 in the first second (the
     * 15/s peak), then 5, 10, 10, 10 across the following seconds. */
    tr_set_ops(&lh_ops);
    lh_qh = lh_qt = lh_qn = 0;
    int injected = 0;
    const int waves[] = {15, 5, 10, 10, 10};
    for (int wv = 0; wv < 5; wv++) {
        for (int j = 0; j < waves[wv]; j++) {
            char id[16], body[24];
            snprintf(id, sizeof id, "p2-b-%d", injected);
            snprintf(body, sizeof body, "p2-main %d", 30 + injected);
            tr_event_t e = lh_ev_msg(id, "p2-main", body,
                                     LH_P2_BASE + 100u + (uint32_t)injected,
                                     true);
            if (lh_qn < LH_QMAX) {
                lh_q[lh_qt] = e;
                lh_qt = (lh_qt + 1) % LH_QMAX;
                lh_qn++;
            }
            injected++;
        }
    }
    LCHK(injected == 50 && lh_qn == 50, "p2: the flood is queued");

    /* Tick the pump. Two gates are observed here:
     *  - the drain cap: while the queue is deeper than the burst gate
     *    (4), a tick drains at most 8;
     *  - the 4 Hz redraw ceiling: with the LVGL tick FROZEN, a flood
     *    tick must not refresh (the NOTIF-3 pin — which only a refresh
     *    updates — stays put); once 250 ms pass, it fires. */
    int max_drained = 0;
    int ticks = 0;
    bool gate_observed = false;
    bool drain_capped = true;
    while (lh_qn > 0 && ticks < 40) {
        int before = lh_qn;
        int pending_before = ui_chatview_new_pending();
        ui_shell_run_iteration();
        /* The worker's share: the production io_worker drains the store
         * every pass; without it the staging tier fills (24 records of
         * headroom per chat) and sync_apply refuses the overflow by
         * design — the message "stays in the transport's path" (sync.c),
         * and this harness's queue transport has no retry. Draining per
         * tick IS the stated worker model. */
        msg_store_service_sync();
        int drained = before - lh_qn;
        ticks++;
        if (getenv("LH_DEBUG")) {
            fprintf(stderr, "[p2] tick %d drained %d left %d pending %d "
                    "tick_ms %u\n", ticks, drained, lh_qn, pending_before,
                    (unsigned)lv_tick_get());
        }
        if (drained > max_drained) {
            max_drained = drained;
        }
        if (before > 4 && drained > 8) {
            drain_capped = false;
        }
        if (!gate_observed && drained > 0 && lh_qn > 4) {
            /* Still flooding. With the tick frozen, the next tick must
             * NOT redraw: the pin stays put across two flood ticks... */
            int before2 = lh_qn;
            ui_shell_run_iteration();
            msg_store_service_sync();
            ticks++;
            int drained2 = before2 - lh_qn;
            if (drained2 > max_drained) {
                max_drained = drained2;
            }
            if (before2 > 4 && drained2 > 8) {
                drain_capped = false;
            }
            bool frozen = (ui_chatview_new_pending() == pending_before);
            if (getenv("LH_DEBUG")) {
                fprintf(stderr,
                        "[p2-gate] pending_before=%d frozen_now=%d "
                        "tick_ms=%u\n",
                        pending_before, (int)frozen,
                        (unsigned)lv_tick_get());
            }
            /* ...and once 250 ms (4 Hz) pass on the tick clock, it
             * fires: the pin jumps by the drained amount. The bias
             * seam is deterministic — the host tick is a monotonic
             * clock, lv_tick_inc() is inert once a tick source is
             * installed. */
            ui_port_test_tick_advance_ms(250);
            int before3 = lh_qn;
            ui_shell_run_iteration();
            msg_store_service_sync();
            ticks++;
            int drained3 = before3 - lh_qn;
            if (drained3 > max_drained) {
                max_drained = drained3;
            }
            if (before3 > 4 && drained3 > 8) {
                drain_capped = false;
            }
            bool fired = (ui_chatview_new_pending() > pending_before);
            if (getenv("LH_DEBUG")) {
                fprintf(stderr,
                        "[p2-gate] drained2=%d drained3=%d fired=%d "
                        "pending_now=%d tick_ms=%u scroll_y=%d\n",
                        drained2, drained3, (int)fired,
                        ui_chatview_new_pending(),
                        (unsigned)lv_tick_get(),
                        ui_chatview_scroll_y());
            }
            LCHK(frozen && fired,
                 "p2: the redraw coalesces to 4 Hz (pin frozen while the "
                 "tick is frozen, fires once 250 ms pass)");
            gate_observed = true;
        }
    }
    LCHK(drain_capped,
         "p2: every flood tick drains at most 8 events (DP_BURST_DRAIN_MAX)");
    LCHK(gate_observed,
         "p2: the 4 Hz gate was actually observed during the flood");
    LCHK(lh_qn == 0, "p2: the whole flood drained (nothing dropped)");

    /* Drain the rest, then the pin must read exactly the flood. */
    for (int i = 0; i < 20 && lh_qn > 0; i++) {
        ui_port_test_tick_advance_ms(250);
        ui_shell_run_iteration();
        msg_store_service_sync();
    }
    ui_chatview_refresh();
    LCHK(ui_chatview_chip_shown(),
         "p2: the scrolled-up reader gets the NOTIF-3 pin");
    int pending = ui_chatview_new_pending();
    LCHK(pending == 50, "p2: the pin counts exactly the 50 arrivals");

    tr_set_ops(NULL);
    lh_qh = lh_qt = lh_qn = 0;

    /* Nothing lost: 30 + 50 = 80 records, contiguous, intact. */
    msg_store_service_sync();
    bool order_ok, seq_ok, body_ok;
    int walked = lh_walk(uid, "p2-main", &order_ok, &seq_ok, &body_ok, NULL);
    bool intact = (walked == 80 && order_ok && seq_ok && body_ok);
    LCHK(intact,
         "p2: all 80 records walk back intact (nothing dropped or "
         "duplicated)");

    bool pass = drain_capped && gate_observed && lh_qn == 0 &&
                pending == 50 && intact && max_drained <= 8;
    printf("PROFILE 2: %s name=burst metric=msgs=50 ticks=%d "
           "max_drained_per_tick=%d pending=%d walked=%d\n",
           pass ? "PASS" : "FAIL", ticks, max_drained, pending, walked);

    lh_store_reset();
}

/* ------------------------------------------------------------------ */
/* Profile 3 — first-sync backfill: 5,000 messages / 100 chats         */
/* ------------------------------------------------------------------ */

#define LH_P3_BASE 1796200000u
#define LH_P3_CHATS 100
#define LH_P3_PER_CHAT 50

static void lh_profile3_backfill(void)
{
    lh_store_reset();

    char ids[LH_P3_CHATS][24];
    chat_uid_t uids[LH_P3_CHATS];
    for (int i = 0; i < LH_P3_CHATS; i++) {
        snprintf(ids[i], sizeof ids[i], "p3-c%03d", i);
        tr_event_t c = lh_ev_chat(ids[i], i == 0 ? "Backfill hot" : "C",
                                  false, false);
        sync_apply(&c);
        uids[i] = model_chat_uid_by_id(ids[i]);
    }

    /* The backfill: 5,000 records through the append path, the worker
     * draining every 12 (the staging tier's cadence). */
    uint64_t t0 = now_us();
    int appended = 0;
    int since_drain = 0;
    bool append_ok = true;
    for (int i = 0; i < LH_P3_CHATS && append_ok; i++) {
        for (int j = 0; j < LH_P3_PER_CHAT; j++) {
            dp_msg_in_t in;
            memset(&in, 0, sizeof in);
            char id[24], body[32];
            snprintf(id, sizeof id, "p3-%03d-%02d", i, j);
            snprintf(body, sizeof body, "p3-c%03d %d", i, j);
            in.ts = LH_P3_BASE + (uint32_t)i * 11u + (uint32_t)j;
            snprintf(in.id, sizeof in.id, "%s", id);
            in.body = body;
            in.ack = UI_MSG_ACK_READ;
            uint32_t seq = 0;
            int rc = msg_store_append(uids[i], &in, &seq);
            if (rc != 0) {
                lh_pump_streams();
                msg_store_service_sync();
                rc = msg_store_append(uids[i], &in, &seq);
            }
            if (rc != 0 || seq != (uint32_t)j + 1) {
                if (getenv("LH_DEBUG")) {
                    fprintf(stderr, "[p3] append FAIL chat=%d msg=%d rc=%d "
                            "seq=%u cache_used=%u uid=0x%08x last_seq=%u "
                            "sd_size=%lld\n", i, j, rc,
                            (unsigned)seq,
                            (unsigned)dp_page_cache_app_used(
                                DP_MSG_STORE_APP),
                            (unsigned)uids[i],
                            (unsigned)msg_store_last_seq(uids[i]),
                            (long long)lh_sd_file_size(uids[i]));
                }
                append_ok = false;
                break;
            }
            appended++;
            if (++since_drain >= 12) {
                since_drain = 0;
                msg_store_service_sync();
            }
        }
    }
    msg_store_service_sync();
    uint64_t load_ms = (now_us() - t0) / 1000;
    LCHK(append_ok && appended == 5000, "p3: 5,000 messages appended");
    if (getenv("LH_DEBUG")) {
        static uint8_t probe[DP_MSG_PAGE_BYTES * 6];
        size_t got = 0;
        char p[48];
        snprintf(p, sizeof p, "wa/chat_%08x.dat", (unsigned)uids[0]);
        hal_storage_read_at(HAL_STORAGE_SD, p, 0, probe, sizeof probe, &got);
        fprintf(stderr, "[p3] chat0 sd file: %s -> %zu bytes (expect 20480)\n",
                p, got);
        got = 0;
        snprintf(p, sizeof p, "tail_%08x.dat", (unsigned)uids[0]);
        hal_storage_read_at(HAL_STORAGE_USER, p, 0, probe, sizeof probe,
                            &got);
        fprintf(stderr, "[p3] chat0 tail: %s -> %zu bytes\n", p, got);
        dp_msg_window_t *w = NULL;
        static DP_BIG_BSS dp_msg_window_t w2;
        w = &w2;
        dp_win_status_t s = lh_acquire_window(uids[0], 0,
                                              DP_MSG_WINDOW_MAX, w);
        fprintf(stderr, "[p3] chat0 first window: s=%d count=%d\n", (int)s,
                w->count);
        msg_store_release_window(w);
    }
    if (!append_ok) {
        goto teardown;
    }

    /* Two full walks: the cold pass (misses + loads) then the warm pass
     * (the hit rate the cache actually delivers). The walk pumps the
     * stream layer after every window — the worker's share — so the
     * cache warms as the walk progresses, exactly as it does in
     * production. */
    uint32_t peak_pages = 0;
    bool all_ok = true;
    int walked_total = 0;
    uint32_t warm_hits = 0, warm_misses = 0;
    for (int pass = 0; pass < 2; pass++) {
        dp_stream_stats_t s0, s1;
        dp_stream_reset_stats();
        dp_stream_stats(&s0);
        for (int i = 0; i < LH_P3_CHATS; i++) {
            bool order_ok, seq_ok, body_ok;
            char tag[24];
            snprintf(tag, sizeof tag, "p3-c%03d", i);
            int walked = lh_walk(uids[i], tag, &order_ok, &seq_ok,
                                 &body_ok, &peak_pages);
            if (walked != LH_P3_PER_CHAT || !order_ok || !seq_ok ||
                !body_ok) {
                all_ok = false;
            }
            if (pass == 0) {
                walked_total += walked;
            }
        }
        dp_stream_stats(&s1);
        warm_hits = s1.hits - s0.hits;
        warm_misses = s1.misses - s0.misses;
    }
    uint64_t walk_ms = (now_us() - t0) / 1000 - load_ms;
    uint32_t warm_total = warm_hits + warm_misses;
    float warm_rate = warm_total ? 100.0f * (float)warm_hits /
                                   (float)warm_total : 0.0f;
    LCHK(all_ok && walked_total == 5000,
         "p3: 5,000/5,000 backfill messages addressable after the "
         "backfill");
    LCHK(peak_pages <= 128,
         "p3: the app's 128-page cache quota is never exceeded");

    /* The hit-rate floor. The warm pass rewalks ~600 page touches
     * through a 128-page LRU — a sequential scan whose working set
     * exceeds the quota thrashes BY DESIGN, so the rate is bounded by
     * the locality the mechanism actually keeps (window overlap within
     * a chat + prefetch): measured 29.2% on the F7 reference run.
     * The floor guards regressions (cache disabled or LRU broken would
     * drop it toward 0), not the locality number itself. */
    LCHK(warm_rate >= 25.0f,
         "p3: the warm-pass page-cache hit rate holds its floor (25%)");

    /* SYNC-2 — ordering stability: an OLD-ts backfill message must
     * never reshuffle the chat list (the recency key only moves
     * forward). Checked after the walks so the walk's own appends (the
     * seq-51 record) cannot confuse the order snapshot. */
    static uint16_t order_before[LH_P3_CHATS + 8];
    static chat_uid_t snapshot[LH_P3_CHATS + 8];
    int n_before = chat_dir_view(order_before);
    for (int i = 0; i < n_before; i++) {
        snapshot[i] = chat_dir_uid_at_view(order_before[i]);
    }
    {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        char id[24];
        snprintf(id, sizeof id, "p3-old-1");
        in.ts = LH_P3_BASE - 100000u;          /* older than all   */
        snprintf(in.id, sizeof in.id, "%s", id);
        in.body = "old backfill";
        in.ack = UI_MSG_ACK_READ;
        uint32_t seq = 0;
        /* EBUSY is the documented refusal: after the backfill every
         * staging slot holds a dirty active page, and the F7 fix keeps
         * an evicted entry CLAIMED until the worker flushes it. The
         * retry path IS the worker model (sync.c: the message "stays in
         * the transport's retry path"): drain, then append again. */
        int arc = DP_MSG_EBUSY;
        for (int attempt = 0; attempt < 8 && arc == DP_MSG_EBUSY;
             attempt++) {
            arc = msg_store_append(uids[0], &in, &seq);
            if (arc == DP_MSG_EBUSY) {
                msg_store_service_sync();
            }
        }
        if (getenv("LH_DEBUG")) {
            fprintf(stderr, "[p3] old backfill: rc=%d seq=%u (want 0/51)\n",
                    arc, seq);
        }
        LCHK(arc == 0 && seq == 51,
             "p3: the old backfill appends after the history");
    }
    msg_store_service_sync();
    static uint16_t order_after[LH_P3_CHATS + 8];
    int n_after = chat_dir_view(order_after);
    bool order_stable = (n_after == n_before);
    for (int i = 0; order_stable && i < n_before; i++) {
        if (chat_dir_uid_at_view(order_after[i]) != snapshot[i]) {
            order_stable = false;
        }
    }
    LCHK(order_stable,
         "p3: SYNC-2 — an older backfill never reshuffles the list");

    /* Corruption guard (F7 store bug #2): the old backfill re-staged
     * chat 0 with its last page already on the card. Force that page
     * to seal and flush, then prove seq 49/50 survived the re-seal —
     * the pre-fix store zeroed the active buffer and the seal of page
     * 4 would have clobbered them. */
    bool guard_ok = true;
    {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = LH_P3_BASE + 60000u;
        in.body = "fill page";
        in.ack = UI_MSG_ACK_READ;
        /* seq 52..61: page 4 (seq 49-60) fills at 60; the append of
         * 61 seals it and starts page 5. */
        for (uint32_t s = 52; s <= 61 && guard_ok; s++) {
            char id[24];
            snprintf(id, sizeof id, "p3-fill-%u", (unsigned)s);
            snprintf(in.id, sizeof in.id, "%s", id);
            uint32_t got = 0;
            int rc2 = DP_MSG_EBUSY;
            for (int attempt = 0; attempt < 8 && rc2 == DP_MSG_EBUSY;
                 attempt++) {
                rc2 = msg_store_append(uids[0], &in, &got);
                if (rc2 == DP_MSG_EBUSY) {
                    msg_store_service_sync();
                }
            }
            if (rc2 != 0 || got != s) {
                guard_ok = false;
                break;
            }
        }
        msg_store_service_sync();   /* the sealed page 4 -> SD */
        static DP_BIG_BSS dp_msg_window_t w;
        dp_win_status_t st = lh_acquire_window(
              uids[0], 51, DP_MSG_WINDOW_MAX, &w);
        bool has49 = false, has50 = false;
        if (st == DP_WIN_OK) {
            for (int i = 0; i < w.count; i++) {
                if (w.recs[i].msg_seq == 49) has49 = true;
                if (w.recs[i].msg_seq == 50) has50 = true;
            }
            msg_store_release_window(&w);
        }
        guard_ok = guard_ok && st == DP_WIN_OK && has49 && has50;
    }
    LCHK(guard_ok,
         "p3: seq 49/50 survived the re-seal flush (no page clobber)");

    bool pass = all_ok && walked_total == 5000 && peak_pages <= 128 &&
                warm_rate >= 25.0f && order_stable && guard_ok;
    printf("PROFILE 3: %s name=backfill metric=msgs=%d/5000 time_ms=%llu "
           "load_ms=%llu peak_pinned_pages=%u quota=128 "
           "warm_hit_rate=%.1f%% (%u/%u)\n",
           pass ? "PASS" : "FAIL", walked_total,
           (unsigned long long)walk_ms, (unsigned long long)load_ms,
           (unsigned)peak_pages, warm_rate, (unsigned)warm_hits,
           (unsigned)warm_total);

teardown:
    lh_store_reset();
}

/* ------------------------------------------------------------------ */
/* Profile 4 — audio page streaming interleaved with a message burst   */
/* ------------------------------------------------------------------ */

/* The stated model: 16 kHz mono 4-bit IMA-ADPCM = 8,000 B/s, so one
 * 4 KB page is consumed every 512 ms. The audio reader acquires each
 * page through dp_stream exactly when it is due; the fetch is served by
 * the worker pump (here: the inline pump — the same model the WASM
 * build runs). A page that is not resident within its consumption
 * period is an underrun. The message burst shares the same pump and
 * the same app quota; neither stream may starve the other. */

#define LH_P4_PAGES 16
#define LH_P4_PAGE_BUDGET_MS 512
#define LH_P4_BASE 1796300000u

static void lh_profile4_audio_burst(void)
{
    lh_store_reset();

    /* The synthetic audio file: 16 pages of pattern on the SD tier —
     * the whole file, not one page (a 4 KB file wedges every fetch past
     * page 0: read_page_into_slot reports NO_PAGE and the slot stays in
     * LOADING, claimed-but-unrefetchable). */
    static uint8_t audio[DP_MSG_PAGE_BYTES * LH_P4_PAGES];
    for (int i = 0; i < (int)sizeof audio; i++) {
        audio[i] = (uint8_t)(i * 7 + 3);
    }
    LCHK(hal_storage_write_file(HAL_STORAGE_SD, "lh_audio.pcm", audio,
                                sizeof audio) == 0,
         "p4: the synthetic audio file is on the card");

    dp_stream_desc_t desc;
    memset(&desc, 0, sizeof desc);
    desc.tier = DP_TIER_SD;
    desc.owner_app = DP_MSG_STORE_APP;
    desc.generation = 0;
    snprintf(desc.path, sizeof desc.path, "lh_audio.pcm");
    uint32_t sid = 0;
    LCHK(dp_stream_open(&desc, &sid) == 0 && sid != 0,
         "p4: the audio stream opens");

    /* The burst chat: 50 messages, injected in waves between audio
     * pages so the two workloads genuinely interleave. */
    tr_event_t c = lh_ev_chat("p4-burst", "Audio + burst", false, false);
    sync_apply(&c);
    chat_uid_t uid = model_chat_uid_by_id("p4-burst");
    LCHK(uid != DP_CHAT_UID_NONE, "p4: the burst chat is seeded");
    int injected = 0;
    int burst_msgs = 0;

    msg_store_reset_stats();
    uint64_t t0 = now_us();
    int underruns = 0;
    uint64_t max_lat_us = 0, sum_lat_us = 0;
    int pages_ok = 0;

    for (int p = 0; p < LH_P4_PAGES; p++) {
        /* The page is due now: acquire it, pumping the worker like the
         * Core-0 task does, until it is resident or the budget is out. */
        uint64_t t_due = now_us();
        const void *data = NULL;
        uint32_t handle = 0;
        dp_page_status_t st;
        int spins = 0;
        for (;;) {
            st = dp_stream_acquire_page(sid, (uint32_t)p, 1, &data, &handle);
            if (getenv("LH_DEBUG")) {
                fprintf(stderr, "[p4] page %d spin %d st=%d cache_used=%u\n",
                        p, spins, (int)st,
                        (unsigned)dp_page_cache_app_used(DP_MSG_STORE_APP));
            }
            if (st == DP_PAGE_OK) {
                break;
            }
            lh_pump_streams();
            msg_store_service_sync();
            uint64_t el = (now_us() - t_due) / 1000;
            if (el > LH_P4_PAGE_BUDGET_MS || spins++ > 20000) {
                underruns++;
                break;
            }
            usleep(100);
        }
        uint64_t lat = (now_us() - t_due) / 1000;
        if (st == DP_PAGE_OK) {
            pages_ok++;
            if (lat > max_lat_us) {
                max_lat_us = lat;
            }
            sum_lat_us += lat;
            dp_stream_release_page(handle);
        }

        /* Every 4th page: a wave of the burst through the same pump. */
        if ((p + 1) % 4 == 0 && injected < 50) {
            int wave = (50 - injected) >= 12 ? 12 : (50 - injected);
            for (int j = 0; j < wave; j++) {
                dp_msg_in_t in;
                memset(&in, 0, sizeof in);
                char id[24], body[24];
                snprintf(id, sizeof id, "p4-%d", injected);
                snprintf(body, sizeof body, "p4-burst %d", injected);
                in.ts = LH_P4_BASE + (uint32_t)injected;
                snprintf(in.id, sizeof in.id, "%s", id);
                in.body = body;
                in.ack = UI_MSG_ACK_READ;
                uint32_t seq = 0;
                int rc = msg_store_append(uid, &in, &seq);
                if (rc != 0) {
                    lh_pump_streams();
                    msg_store_service_sync();
                    rc = msg_store_append(uid, &in, &seq);
                }
                if (rc == 0) {
                    injected++;
                    burst_msgs++;
                }
            }
            msg_store_service_sync();
        }
    }
    /* The tail of the burst. */
    while (injected < 50) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        char id[24], body[24];
        snprintf(id, sizeof id, "p4-%d", injected);
        snprintf(body, sizeof body, "p4-burst %d", injected);
        in.ts = LH_P4_BASE + (uint32_t)injected;
        snprintf(in.id, sizeof in.id, "%s", id);
        in.body = body;
        in.ack = UI_MSG_ACK_READ;
        uint32_t seq = 0;
        int rc = msg_store_append(uid, &in, &seq);
        if (rc != 0) {
            lh_pump_streams();
            msg_store_service_sync();
            rc = msg_store_append(uid, &in, &seq);
        }
        if (rc == 0) {
            injected++;
            burst_msgs++;
        } else {
            break;
        }
    }
    msg_store_service_sync();
    uint64_t elapsed_ms = (now_us() - t0) / 1000;

    dp_stream_close(sid);
    hal_storage_remove(HAL_STORAGE_SD, "lh_audio.pcm");

    msg_store_stats_t st;
    msg_store_stats(&st);
    LCHK(underruns == 0,
         "p4: no audio page starved past its 512 ms consumption period");
    LCHK(pages_ok == LH_P4_PAGES,
         "p4: every audio page resolved through the shared pump");
    LCHK(burst_msgs == 50, "p4: the whole 50-message burst landed");
    LCHK(st.ui_thread_writes == 0,
         "p4: zero UI-thread storage writes under the interleaved load");

    bool order_ok, seq_ok, body_ok;
    int walked = lh_walk(uid, "p4-burst", &order_ok, &seq_ok, &body_ok,
                         NULL);
    bool intact = (walked == 50 && order_ok && seq_ok && body_ok);
    LCHK(intact,
         "p4: the burst walks back intact beside the audio stream");

    bool pass = underruns == 0 && pages_ok == LH_P4_PAGES &&
                burst_msgs == 50 && st.ui_thread_writes == 0 && intact;
    printf("PROFILE 4: %s name=audio_burst metric=pages=%d/%d "
           "underruns=%d max_page_latency_ms=%llu avg_page_latency_ms=%llu "
           "burst=%d ui_writes=%u time_ms=%llu\n",
           pass ? "PASS" : "FAIL", pages_ok, LH_P4_PAGES, underruns,
           (unsigned long long)max_lat_us,
           (unsigned long long)(pages_ok ? sum_lat_us / pages_ok : 0),
           burst_msgs, (unsigned)st.ui_thread_writes,
           (unsigned long long)elapsed_ms);

    lh_store_reset();
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int load_harness_run(void)
{
    lh_pass = lh_fail = 0;
    /* F7 isolation: the harness runs inside the full suite, and tests
     * before it leave state behind — an ejected SD, leaked cache pins
     * (P4's pages=0/16), files in the shared root. Point the storage
     * layer at a scratch root and reset the store app's cache/stream
     * state so the profiles always start from a known device. The root
     * is restored on the way out (the suite's hermetic exit then sees
     * the stock device). */
    storage_device_set_config(0, 0, 1, 0, "data-load-harness");
    storage_device_sd_insert();
    storage_device_ensure_dirs();
    /* F7: the suite's hermetic exit runs dp_kernel_shutdown(), which
     * tears the stream layer down (dp_stream_deinit). Standalone the
     * harness never sees that; in-suite every profile starved —
     * windows stuck at LOADING, P4's open failing, the chatview pin
     * counting 0. Bring the layer back up (init is idempotent) and
     * make sure the cache is too. */
    if (!dp_stream_is_up()) {
        dp_stream_init();
    }
    if (!dp_page_cache_is_up()) {
        dp_page_cache_init();
    }
    /* F7: tests before the harness leak stream slots and pinned cache
     * pages under OTHER app ids (CALLS/TRANSIT/exclusive-panel tests).
     * Both pools are shared: 16 stream slots, one cache. dp_stream_app_
     * reset(app) frees that app's slots AND drains its dirty-page list,
     * so reset every app or the profiles starve (P3 peak=0, P4 open
     * fail — measured in-suite). */
    for (uint8_t a = 0; a < DP_APP__COUNT; a++) {
        dp_stream_app_reset(a);
    }
    store_set_path(LH_STORE_PATH);
    lh_clean_stale();   /* dead runs' tails/pages must not seed phantoms */

    lh_test_uid_equality();
    lh_test_fixture_load();
    lh_profile1_sustained();
    lh_profile2_burst();
    lh_profile3_backfill();
    lh_profile4_audio_burst();

    storage_device_set_config(0, 0, 1, 0, NULL);   /* back to the stock root */
    printf("load harness: %d passed, %d failed\n", lh_pass, lh_fail);
    return lh_fail;
}