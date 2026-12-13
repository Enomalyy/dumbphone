/*
 * messages.c — the per-chat message store facade (messages.h contract).
 *
 * F5b: the 32-slot RAM ring (g_store[UI_MSG_RING_SLOTS], 233,600 B) is
 * GONE. Every function here is a facade over the paged store (msg_store.c):
 *
 *   - appends/acks/rekeys/expiries land in the chat's RAM staging page
 *     and are journalled to the circular /flash/wal.log — no flash write
 *     on this thread, ever (the worker does the storage I/O);
 *   - reads go through msg_store_load_recent() (the transitional
 *     synchronous facade the UI pages still call) or, for anything that
 *     pages, the window API (model_messages_acquire_window) — pinned
 *     pages + a window descriptor, never a copy of the history;
 *   - the ring's LRU eviction is replaced by the staging tier's eviction
 *     (the 16 most recently active chats) + the SD pages behind them:
 *     history is no longer RAM-resident, so nothing is evicted out of
 *     existence. A chat whose pages are cold reports DP_WIN_LOADING (the
 *     caller renders a skeleton) or DP_WIN_MEDIA_ABSENT when the SD card
 *     is gone and only the flash tail mirror answers (Rule D4).
 *
 * The record<->UI conversion lives here: dp_msg_rec_t (340 B, CRC'd,
 * spilled bodies) in, ui_message_t (the render record) out.
 */

#include "model/messages.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "hal/hal_mem.h"
#include "model/chat_model.h"      /* UI_CHAT_MAX */
#include "model/msg_store.h"

/* ------------------------------------------------------------------ */
/* record <-> UI conversion                                            */
/* ------------------------------------------------------------------ */

/* Copy a record's fields into the render record. A spilled body carries
 * only its inline prefix here — the callers that have the uid/seq resolve
 * the side object right after (see ui_chat_messages_load /
 * window_to_msgs); SD absent => the explicit truncated marker there. */
static void rec_to_ui(const dp_msg_rec_t *r, ui_message_t *m)
{
    memset(m, 0, sizeof *m);
    m->ts = r->ts;
    m->mine = (r->flags & DP_MSG_FLAG_MINE) != 0;
    m->ack = r->ack;
    snprintf(m->id, sizeof m->id, "%s", r->id);
    snprintf(m->from, sizeof m->from, "%s", r->from);
    snprintf(m->body, sizeof m->body, "%s", r->body);
    /* Leg 2: the store sequence is the reader's handle for fetching a
     * spilled body back in full (msg_store_read_body). */
    m->seq = r->msg_seq;
    /* Leg 3: reply metadata round-trips (the record carries it; the
     * thread does not render the quote yet). */
    snprintf(m->reply_to_id, sizeof m->reply_to_id, "%s", r->reply_to_id);
    snprintf(m->reply_preview, sizeof m->reply_preview, "%s", r->reply_preview);
}

/* ------------------------------------------------------------------ */
/* target-source seam                                                  */
/* ------------------------------------------------------------------ */

/* Set when the target source (the JSON fixture) loaded into the store.
 * The transport's first event claims the store and clears ONLY what the
 * source wrote (staging + meta) — durable history survives the claim. */
static bool g_json_load_pending;

void model_messages_reset(void)
{
    /* A fresh load owns the store: the RAM state AND the files this
     * process wrote go with it (the fixture/golden isolation reset).
     * Production boot never calls this — SD history outlives power
     * cycles by design. */
    g_json_load_pending = true;
    msg_store_reset(true);
}

void model_messages_clear_if_json(void)
{
    if (g_json_load_pending) {
        g_json_load_pending = false;
        msg_store_clear_staging();
    }
}

void model_messages_set(chat_uid_t uid, const ui_message_t *msgs, int n)
{
    msg_store_init();   /* lazy bring-up (see model_messages_append) */
    if (!msgs || uid == DP_CHAT_UID_NONE) {
        return;
    }
    if (n < 0) {
        n = 0;
    }
    if (n > UI_MSG_MAX_PER_CHAT) {
        n = UI_MSG_MAX_PER_CHAT;
    }
    /* Oldest first: append in order; the store assigns seqs and sorts
     * nothing (the page layout IS the order). A duplicate id is a no-op
     * (the store's dedup), so a re-set after a partial failure is safe. */
    for (int i = 0; i < n; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = msgs[i].ts;
        in.ack = msgs[i].ack;
        in.mine = msgs[i].mine;
        snprintf(in.id, sizeof in.id, "%s", msgs[i].id);
        snprintf(in.from, sizeof in.from, "%s", msgs[i].from);
        in.body = msgs[i].body;
        uint32_t seq = 0;
        msg_store_append(uid, &in, &seq);
    }
}

/* ------------------------------------------------------------------ */
/* the write path                                                      */
/* ------------------------------------------------------------------ */

int model_messages_append(chat_uid_t uid, const ui_message_t *m)
{
    return model_messages_append_ext(uid, m, NULL);
}

int model_messages_append_ext(chat_uid_t uid, const ui_message_t *m,
                              const char *full_body)
{
    if (!m || uid == DP_CHAT_UID_NONE) {
        return -1;
    }
    /* Lazy bring-up: production boots through store_init() ->
     * msg_store_init(); tests and early callers get the store on first
     * touch. Idempotent by contract. */
    msg_store_init();
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = m->ts;
    in.ack = m->ack;
    in.mine = m->mine;
    snprintf(in.id, sizeof in.id, "%s", m->id);
    snprintf(in.from, sizeof in.from, "%s", m->from);
    in.body = full_body ? full_body : m->body;
    /* Leg 3: reply metadata rides the record into the store. */
    snprintf(in.reply_to_id, sizeof in.reply_to_id, "%s", m->reply_to_id);
    snprintf(in.reply_preview, sizeof in.reply_preview, "%s", m->reply_preview);
    uint32_t seq = 0;
    int rc = msg_store_append(uid, &in, &seq);
    switch (rc) {
    case DP_MSG_OK:
        return 0;
    case DP_MSG_EDUP:
        return -2;
    default:
        /* EBADARG / EBUSY / ENOROOM: the append is refused, never
         * dropped silently — the caller (sync.c) sees the refusal and
         * the message stays in the transport's retry path. */
        return -1;
    }
}

int model_messages_append_streamed(chat_uid_t uid, const ui_message_t *m,
                                   uint32_t full_body_len)
{
    if (!m || uid == DP_CHAT_UID_NONE) {
        return -1;
    }
    msg_store_init();
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = m->ts;
    in.ack = m->ack;
    in.mine = m->mine;
    snprintf(in.id, sizeof in.id, "%s", m->id);
    snprintf(in.from, sizeof in.from, "%s", m->from);
    in.body = m->body;
    in.media_size_bytes = full_body_len;
    snprintf(in.reply_to_id, sizeof in.reply_to_id, "%s", m->reply_to_id);
    snprintf(in.reply_preview, sizeof in.reply_preview, "%s", m->reply_preview);
    uint32_t seq = 0;
    int rc = msg_store_append(uid, &in, &seq);
    switch (rc) {
    case DP_MSG_OK:
        return 0;
    case DP_MSG_EDUP:
        return -2;
    default:
        return -1;
    }
}

uint32_t model_messages_stale_cutoff_ts(chat_uid_t uid)
{
    return msg_store_stale_cutoff_ts(uid);
}

int model_messages_ack(chat_uid_t uid, const char *msg_id, uint8_t ack)
{
    if (!msg_id || !msg_id[0] || uid == DP_CHAT_UID_NONE) {
        return 0;
    }
    return msg_store_ack(uid, msg_id, ack);
}

int model_messages_expire_pending(chat_uid_t uid, uint32_t now,
                                  uint32_t timeout_s, char *out_id, size_t cap)
{
    if (!out_id || cap == 0 || uid == DP_CHAT_UID_NONE) {
        return 0;
    }
    out_id[0] = '\0';
    return msg_store_expire_pending(uid, now, timeout_s, out_id, cap);
}

int model_messages_rekey_id(chat_uid_t uid, const char *old_id,
                            const char *new_id)
{
    if (!old_id || !new_id || !old_id[0] || !new_id[0] ||
        strcmp(old_id, new_id) == 0 || uid == DP_CHAT_UID_NONE) {
        return 0;
    }
    return msg_store_rekey(uid, old_id, new_id);
}

/* The echo guard (sync.c Fix 1): consume a redelivered echo by ts+body. */
int model_messages_consume_echo(chat_uid_t uid, uint32_t ts, const char *body,
                                const char *new_id, uint8_t ack)
{
    if (!body || !new_id || uid == DP_CHAT_UID_NONE) {
        return 0;
    }
    return msg_store_consume_echo(uid, ts, body, new_id, ack);
}

/* ------------------------------------------------------------------ */
/* the read path                                                       */
/* ------------------------------------------------------------------ */

/* Convert store records to the UI array (oldest first, the order the
 * store guarantees). Spill bodies are resolved here through the sidecar
 * — the one place the 340 B record's inline body becomes the UI's 256 B
 * body. Shared by the copy façade (ui_chat_messages_load) and the F5c
 * window path (model_messages_window_to_msgs) so both render
 * byte-identically. Returns the number of messages stored. */
static int recs_to_msgs(chat_uid_t uid, const dp_msg_rec_t *recs, int count,
                        ui_chat_msgs_t *out)
{
    out->uid = uid;
    out->count = 0;
    for (int i = 0; i < count; i++) {
        rec_to_ui(&recs[i], &out->msgs[out->count]);
        const dp_msg_rec_t *r = &recs[i];
        if (r->flags & DP_MSG_FLAG_BODY_SPILL) {
            /* Read only the UI preview slice (UI_MSG_BODY_LEN = 256 B, safe on
             * the stack). msg_store_read_body() now always sets `truncated`
             * whenever the full body (up to 64 KB on SD) exceeds cap - 1. */
            char preview[UI_MSG_BODY_LEN];
            bool truncated = false;
            int got = msg_store_read_body(uid, r->msg_seq, preview,
                                          sizeof preview, &truncated);
            if (got > 0) {
                size_t cap = sizeof out->msgs[out->count].body;
                size_t n = truncated
                         ? ((size_t)got < cap - 4 ? (size_t)got : cap - 4)
                         : ((size_t)got < cap - 1 ? (size_t)got : cap - 1);
                n = utf8_safe_cut(preview, n);
                memcpy(out->msgs[out->count].body, preview, n);
                out->msgs[out->count].body[n] = '\0';
            }
            if (truncated) {
                size_t have = strlen(out->msgs[out->count].body);
                if (have + 4 <= sizeof out->msgs[out->count].body) {
                    memcpy(out->msgs[out->count].body + have, "...", 4);
                }
                out->msgs[out->count].body_truncated = true;
            }
        }
        /* A non-spilled record's 216 B inline body always fits the UI's
         * 256 B body — rec_to_ui's snprintf can never cut it, so
         * body_truncated stays false on that path. */
        out->count++;
    }
    return out->count;
}

int ui_chat_messages_load(chat_uid_t uid, ui_chat_msgs_t *out)
{
    if (!out || uid == DP_CHAT_UID_NONE) {
        return -1;
    }
    static DP_BIG_BSS dp_msg_rec_t recs[UI_MSG_MAX_PER_CHAT];
    int count = 0;
    int rc = msg_store_load_recent(uid, recs, UI_MSG_MAX_PER_CHAT, &count);
    if (rc < 0) {
        return -1;
    }
    int n = recs_to_msgs(uid, recs, count, out);
    return n > 0 ? 0 : -1;
}

int model_messages_window_to_msgs(const dp_msg_window_t *w,
                                  ui_chat_msgs_t *out)
{
    if (!w || !out || w->uid == DP_CHAT_UID_NONE || w->count <= 0) {
        return 0;
    }
    return recs_to_msgs(w->uid, w->recs, w->count, out);
}

uint32_t model_messages_last_ts(chat_uid_t uid)
{
    if (uid == DP_CHAT_UID_NONE) {
        return 0;
    }
    return msg_store_last_ts(uid);
}

/* ------------------------------------------------------------------ */
/* the window API (F5b: replaces the copy-based load for paging UIs)   */
/* ------------------------------------------------------------------ */

int model_messages_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                  int count, dp_msg_window_t *out)
{
    (void)msg_store_acquire_window(uid, before_seq, count, out);
    return out->status == DP_WIN_OK || out->status == DP_WIN_LOADING ||
                   out->status == DP_WIN_MEDIA_ABSENT
               ? out->count : -1;
}

void model_messages_window_release(dp_msg_window_t *out)
{
    msg_store_release_window(out);
}

/* ------------------------------------------------------------------ */
/* clock helpers (unchanged)                                           */
/* ------------------------------------------------------------------ */

/* Local midnight of ts as a day number (days since the epoch in local
 * time). Rendering and dividers compare these, so a message is "today"
 * by the calendar, not by a rolling 24-hour window. */
static long local_day_number(uint32_t ts)
{
    time_t t = (time_t)ts;
    struct tm mt;
    if (!localtime_r(&t, &mt)) {
        return 0;
    }
    mt.tm_hour = 0;
    mt.tm_min  = 0;
    mt.tm_sec  = 0;
    mt.tm_isdst = -1;
    time_t mid = mktime(&mt);
    if (mid < 0) {
        return 0;
    }
    return (long)(mid / 86400);
}

static uint32_t (*g_clock)(void);   /* NULL: the libc wall clock */

void ui_msg_set_clock(uint32_t (*fn)(void))
{
    g_clock = fn;
}

uint32_t ui_msg_now(void)
{
    return g_clock ? g_clock() : (uint32_t)time(NULL);
}

uint32_t ui_msg_ts_from_local(int days_ago, int hh, int mm)
{
    if (days_ago < 0) {
        days_ago = 0;
    }
    time_t now = time(NULL);
    struct tm t;
    if (!localtime_r(&now, &t)) {
        return 0;
    }
    t.tm_mday -= days_ago;   /* mktime normalises month/year rollover */
    t.tm_hour = hh;
    t.tm_min  = mm;
    t.tm_sec  = 0;
    time_t r = mktime(&t);
    return (r < 0) ? 0 : (uint32_t)r;
}

void ui_msg_time_fmt(uint32_t ts, char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    time_t t = (time_t)ts;
    struct tm mt;
    if (!localtime_r(&t, &mt)) {
        snprintf(buf, len, "--:--");
        return;
    }
    /* Calendar days between the message and now. A future stamp (clock
     * skew) reads as today; nothing is ever clamped onto another day. */
    time_t now = time(NULL);
    struct tm nt;
    long days = 0;
    if (localtime_r(&now, &nt)) {
        days = local_day_number((uint32_t)now) - local_day_number(ts);
        if (days < 0) {
            days = 0;
        }
    }
    if (days <= 0) {
        snprintf(buf, len, "%02d:%02d", mt.tm_hour, mt.tm_min);
    } else if (days == 1) {
        snprintf(buf, len, "yest %02d:%02d", mt.tm_hour, mt.tm_min);
    } else {
        snprintf(buf, len, "%ld d %02d:%02d", days, mt.tm_hour, mt.tm_min);
    }
}

bool ui_msg_needs_divider(const ui_message_t *a, const ui_message_t *b)
{
    if (!a || !b) {
        return false;
    }
    if (local_day_number(b->ts) != local_day_number(a->ts)) {
        return true;   /* the local day changed */
    }
    if (b->ts <= a->ts) {
        return false;  /* out of order / same instant: no divider */
    }
    return (b->ts - a->ts) > (uint32_t)UI_MSG_GAP_MIN * 60u;
}