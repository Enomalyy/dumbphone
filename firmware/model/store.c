/*
 * store.c — the on-device offline store (see store.h for the contract).
 *
 * F5b: the journal moved. The old store was one append-only file of framed
 * records in HAL_STORAGE_USER, replayed through sync_apply() at boot, with
 * a 512 KB RAM buffer (g_buf) for compaction and a snapshot copy of the
 * message rings. F5b deletes all of that:
 *
 *   - MESSAGE and ACK durability is the message store's own circular
 *     /flash/wal.log (msg_store.h): every append and every ack is a
 *     CRC-framed WAL slot, journalled BEFORE it lands in the staging
 *     page, and boot recovery (msg_store_wal_recover) replays the slots
 *     that never reached an SD page — deduped by message id against the
 *     chat's last page, torn slots dropped by CRC, the valid records
 *     rewritten under a temporary name and renamed in (#41 B7's
 *     rename-atomic repair, on the circular layout).
 *
 *   - CHAT-row durability stays here: the chat directory (chats.idx) is
 *     the live truth, and the WAL carries CHAT records (the same enc_chat
 *     blob the old journal wrote) so a boot with a torn tail still
 *     reproduces the row state — snippet, time, unread, flags — through
 *     the same sync_apply() path the live events take.
 *
 * The record encoders, the fixture-era exclusion (is_fixture_id) and the
 * replay guard are preserved byte for byte: a CHAT record written by this
 * build replays exactly as the old journal's CHAT record did. What is gone
 * is the 512 KB buffer, the compaction pass and the file journal itself —
 * 757,888 B of PSRAM reclaimed with the message rings (messages.c).
 */

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"
#include "hal/hal_storage.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/msg_store.h"
#include "model/store.h"
#include "model/sync.h"

/* CHAT flags — the old journal's bits, unchanged (a WAL CHAT record's
 * payload IS the old STORE_REC_CHAT payload). */
#define STORE_CHAT_GROUP    0x01u
#define STORE_CHAT_SMS      0x02u
#define STORE_CHAT_FAMILY   0x04u
#define STORE_CHAT_FAVORITE 0x08u
#define STORE_CHAT_MINE     0x10u
#define STORE_CHAT_MUTED    0x20u   /* NOTIF-6: per-chat mute (row state)  */

static bool    g_ready;
static bool    g_replaying;
/* False when the fixture transport runs: invented chats must never reach
 * the user journal. Default true (the live transports cache). */
static bool    g_journaling = true;
static uint32_t g_errors;
static int     g_restored;    /* chats replayed at boot */
static uint32_t g_foreign;    /* fixture-era records dropped by replay */

/* ------------------------------------------------------------------ */
/* little-endian writers over byte buffers (the encoders' currency)    */
/* ------------------------------------------------------------------ */

typedef struct { uint8_t *p; size_t cap, n; bool ok; } wr_t;

static void w_u8(wr_t *w, uint8_t v)
{
    if (w->n + 1 > w->cap) { w->ok = false; return; }
    w->p[w->n++] = v;
}

static void w_u16(wr_t *w, uint16_t v)
{
    w_u8(w, (uint8_t)(v & 0xFF));
    w_u8(w, (uint8_t)(v >> 8));
}

static void w_str(wr_t *w, const char *s)
{
    size_t len = s ? strlen(s) : 0;
    if (len > 0xFFFF) {
        len = 0xFFFF;
    }
    w_u16(w, (uint16_t)len);
    if (!w->ok || w->n + len > w->cap) { w->ok = false; return; }
    if (len) {
        memcpy(w->p + w->n, s, len);
        w->n += len;
    }
}

typedef struct { const uint8_t *p; size_t n, i; bool ok; } rd_t;

static uint8_t r_u8(rd_t *r)
{
    if (!r->ok || r->i + 1 > r->n) { r->ok = false; return 0; }
    return r->p[r->i++];
}

static uint16_t r_u16(rd_t *r)
{
    uint8_t lo = r_u8(r);
    return (uint16_t)(lo | ((uint16_t)r_u8(r) << 8));
}

/* A bounded string copy: an over-long stored string truncates rather than
 * failing — the record's CRC already proved it was written on purpose. */
static void r_str(rd_t *r, char *out, size_t cap)
{
    uint16_t len = r_u16(r);
    if (!r->ok || cap == 0) { r->ok = false; return; }
    if (r->i + len > r->n) { r->ok = false; out[0] = '\0'; return; }
    size_t k = len < cap - 1 ? len : cap - 1;
    if (k) {
        memcpy(out, r->p + r->i, k);
    }
    out[k] = '\0';
    r->i += len;
}

/* ------------------------------------------------------------------ */
/* payload encoders (the old journal's, unchanged)                     */
/* ------------------------------------------------------------------ */

static bool enc_chat(wr_t *w, const char *id, const char *name,
                     const char *last, const char *time, uint16_t unread,
                     bool group, bool sms, bool family, bool favorite,
                     bool mine, bool muted)
{
    w_u8(w, (uint8_t)((group    ? STORE_CHAT_GROUP    : 0) |
                      (sms      ? STORE_CHAT_SMS      : 0) |
                      (family   ? STORE_CHAT_FAMILY   : 0) |
                      (favorite ? STORE_CHAT_FAVORITE : 0) |
                      (mine     ? STORE_CHAT_MINE     : 0) |
                      (muted    ? STORE_CHAT_MUTED    : 0)));
    w_u16(w, unread);
    w_str(w, id);
    w_str(w, name);
    w_str(w, last);
    w_str(w, time);
    return w->ok;
}

static bool enc_chat_event(wr_t *w, const tr_event_t *ev)
{
    /* M32: a relay CHAT event carries no mute (muted = -1). The journal must
     * stay truthful, so resolve the chat's current mute from the model
     * instead of letting "absent" coerce into "muted" via the bool cast. */
    bool muted;
    if (ev->muted >= 0) {
        muted = (ev->muted != 0);
    } else {
        chat_uid_t muid = model_chat_uid_by_id(ev->chat_id);
        muted = (muid != DP_CHAT_UID_NONE) && model_chat_is_muted(muid);
    }
    return enc_chat(w, ev->chat_id, ev->name, ev->last, ev->time, ev->unread,
                    ev->group, ev->sms, ev->family, ev->favorite, ev->mine,
                    muted);
}

static bool enc_chat_row(wr_t *w, chat_uid_t uid)
{
    ui_chat_t row;
    bool sms = false;
    if (model_chat_get(uid, &row, &sms) != 0) {
        return false;
    }
    return enc_chat(w, model_chat_id(uid), row.name, row.last, row.time,
                    row.unread, row.group, sms, row.family, row.favorite,
                    row.mine, row.muted);
}

/* ------------------------------------------------------------------ */
/* replay                                                              */
/* ------------------------------------------------------------------ */

/* A chat id only the fixture transport can produce ("fx<i>", and its
 * "fx<i>-<j>" message ids). A real backend speaks WhatsApp JIDs, so these
 * rows can never be the user's conversations: they are the invented demo
 * chats of an earlier build. Replay drops them instead of resurrecting
 * them as live chats. */
static bool is_fixture_id(const char *id)
{
    if (id[0] != 'f' || id[1] != 'x') {
        return false;
    }
    const char *s = id + 2;
    bool digits = false;
    for (; *s >= '0' && *s <= '9'; s++) {
        digits = true;
    }
    if (!digits) {
        return false;
    }
    if (*s == '-') {
        s++;
        digits = false;
        for (; *s >= '0' && *s <= '9'; s++) {
            digits = true;
        }
    }
    return digits && *s == '\0';
}

/* The WAL recovery callback for CHAT records: decode the blob and hand it
 * to sync_apply() — the same path the live event took. Returns 1 applied,
 * 0 skipped (fixture-era), so msg_store_wal_recover counts honestly. */
static int apply_chat_record(const uint8_t *p, size_t len)
{
    rd_t r = { p, len, 0, true };
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    uint8_t flags = r_u8(&r);
    ev.unread = r_u16(&r);
    r_str(&r, ev.chat_id, sizeof ev.chat_id);
    r_str(&r, ev.name, sizeof ev.name);
    r_str(&r, ev.last, sizeof ev.last);
    r_str(&r, ev.time, sizeof ev.time);
    if (!r.ok) {
        g_errors++;
        return 0;
    }
    if (is_fixture_id(ev.chat_id)) {
        g_foreign++;
        return 0;
    }
    ev.kind = TR_EV_CHAT;
    ev.group    = (flags & STORE_CHAT_GROUP) != 0;
    ev.sms      = (flags & STORE_CHAT_SMS) != 0;
    ev.family   = (flags & STORE_CHAT_FAMILY) != 0;
    ev.favorite = (flags & STORE_CHAT_FAVORITE) != 0;
    ev.mine     = (flags & STORE_CHAT_MINE) != 0;
    ev.muted    = (flags & STORE_CHAT_MUTED) != 0;   /* NOTIF-6 */
    sync_apply(&ev);
    return 1;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* B9: see store.h. Fired by the SDMMC up-hook when the deferred mount
 * succeeds. The chat archive index is the piece of model state that lives on
 * the SD, so it is the piece that comes back now. WAL dedup and spilled-body
 * re-reads are deliberately NOT redone here — wal_recover already ran at boot
 * and a second pass cannot un-stage the records the first, SD-absent pass
 * applied — so those stay a bounded-probe concern (see the S1 report). */
void store_sd_reconcile(void)
{
    chat_dir_reload_archive();
}

int store_init(void)
{
    g_ready = false;
    g_replaying = true;      /* replay must not journal what it replays */
    g_errors = 0;
    g_restored = 0;
    g_foreign = 0;

    hal_storage_init();      /* idempotent; the caller may have done it */

    /* The message store brings the paging layer up (idempotent) and
     * recovers the WAL: MSG records land in staging (deduped by id
     * against durable pages), ACK and REKEY records are applied, CHAT
     * records come back through apply_chat_record -> sync_apply. A torn
     * slot is dropped by CRC; the valid records are renamed in as the
     * repaired file (msg_store_wal_recover). */
    if (msg_store_init() != 0) {
        g_errors++;
        g_replaying = false;
        g_ready = true;      /* the cache is a cache: run without it */
        return -1;
    }
    msg_store_wal_recover(apply_chat_record, NULL);

    /* F5b: restore the chat ORDER. The old design reproduced it through
     * message replay in sync_apply (the fresh bit bumped activity);
     * paged recovery replays MSG records straight into staging, so the
     * order is rebuilt from each chat's newest-known message time (the
     * SYNC-1/SYNC-2 rule): bump oldest-first, so the newest chat ends on
     * top. Ties keep list order (stable sort) — SYNC-4's physical
     * counter does not survive a restart; the ts is the durable
     * recency signal. Chats without messages keep their CHAT-replay
     * position. */
    {
        static DP_BIG_BSS chat_uid_t ord_uid[UI_CHAT_MAX];
        static DP_BIG_BSS uint32_t ord_ts[UI_CHAT_MAX];
        int n = msg_store_chat_ts_list(ord_uid, ord_ts, UI_CHAT_MAX);
        for (int i = 1; i < n; i++) {
            chat_uid_t ku = ord_uid[i];
            uint32_t kt = ord_ts[i];
            int j = i - 1;
            while (j >= 0 && ord_ts[j] > kt) {
                ord_ts[j + 1] = ord_ts[j];
                ord_uid[j + 1] = ord_uid[j];
                j--;
            }
            ord_ts[j + 1] = kt;
            ord_uid[j + 1] = ku;
        }
        for (int i = 0; i < n; i++) {
            model_chats_set_recency(ord_uid[i], ord_ts[i]);
        }
    }

    g_replaying = false;
    g_ready = true;
    g_restored = model_chats_live_count();
    return g_restored;
}

bool store_ready(void)
{
    return g_ready;
}

bool store_replaying(void)
{
    return g_replaying;
}

void store_set_path(const char *path)
{
    /* The journal IS the WAL now: the path names the circular log. A
     * NULL/empty path restores the default. */
    msg_store_set_paths((path && path[0]) ? path : MSG_STORE_WAL_PATH, NULL);
}

void store_set_journaling(bool enabled)
{
    g_journaling = enabled;
    msg_store_set_journaling(enabled);
}

int store_log_size(size_t *out_len)
{
    return msg_store_log_size(out_len);
}

uint32_t store_errors(void)
{
    return g_errors;
}

uint32_t store_foreign_records(void)
{
    /* CHAT-era refusals are counted here; MSG-era fixture refusals are
     * counted by the WAL recovery (msg_store) and added in. */
    msg_store_stats_t st;
    msg_store_stats(&st);
    return g_foreign + st.recovered_foreign;
}

uint32_t store_evicted(void)
{
    /* F5b: compaction is gone — the WAL is circular and the SD pages
     * hold the history, so nothing is ever evicted for want of room.
     * The counter stays (the HUD and the tests read it) and reads 0. */
    return 0;
}

/* ------------------------------------------------------------------ */
/* journal                                                             */
/* ------------------------------------------------------------------ */

/* M23: the largest CHAT record enc_chat() can emit, from the fixed field
 * bounds in tr_event_t / ui_chat_t — flags(1) + unread(2) + four
 * length-prefixed strings (2+len each): id[TR_CHAT_ID_LEN],
 * name[UI_CHAT_NAME_LEN], last[UI_CHAT_TEXT_LEN], time[8]. A realistic
 * Hebrew row (long id + Hebrew name + Hebrew snippet) encodes past the
 * old uint8_t pl[128], so store_journal() dropped it silently. */
#define STORE_JOURNAL_CHAT_MAX \
    (1 + 2 + (2 + TR_CHAT_ID_LEN) + (2 + UI_CHAT_NAME_LEN) + \
     (2 + UI_CHAT_TEXT_LEN) + (2 + 8))

int store_journal(const tr_event_t *ev)
{
    if (!g_ready || g_replaying || !ev) {
        return 1;            /* nothing durable to say (or no store yet) */
    }
    if (!g_journaling) {
        return 1;            /* fixture path: invented chats never cache */
    }

    switch (ev->kind) {
    case TR_EV_CHAT: {
        uint8_t pl[STORE_JOURNAL_CHAT_MAX];
        wr_t w = { pl, sizeof pl, 0, true };
        if (!enc_chat_event(&w, ev)) {
            g_errors++;
            return -1;
        }
        if (msg_store_wal_append(DP_WAL_KIND_CHAT, pl, w.n) != 0) {
            g_errors++;
            return -1;
        }
        return 0;
    }

    case TR_EV_MESSAGE:
        /* The message itself is journalled by the store it lands in
         * (msg_store's WAL MSG record, written before the staging
         * page). What is left to say here is the CHAT row's new state —
         * the caller journals it through store_journal_row(). */
        return 1;

    case TR_EV_ACK:
        /* Acks are journalled by msg_store_ack's WAL ACK record. */
        return 1;

    default:
        return 1;            /* STATUS / ERROR: no store state */
    }
}

int store_journal_row(chat_uid_t uid)
{
    if (!g_ready || g_replaying) {
        return 1;
    }
    if (!g_journaling) {
        return 1;            /* fixture path: invented chats never cache */
    }
    uint8_t pl[STORE_JOURNAL_CHAT_MAX];
    wr_t w = { pl, sizeof pl, 0, true };
    if (!enc_chat_row(&w, uid)) {
        return 1;            /* the row does not exist: nothing to record */
    }
    if (msg_store_wal_append(DP_WAL_KIND_CHAT, pl, w.n) != 0) {
        g_errors++;
        return -1;
    }
    return 0;
}