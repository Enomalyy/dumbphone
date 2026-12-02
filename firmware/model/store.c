/*
 * store.c — the on-device offline store (see store.h for the contract).
 *
 * One file of framed records in HAL_STORAGE_USER. Every record is
 *
 *     magic u32 | kind u16 | payload len u16 | CRC32(payload) u32 | payload
 *
 * so replay can stop at the first record that does not check out (a torn
 * write from a power cut) and keep everything before it. Records are the
 * events model/sync.c applied — the journal and the live model therefore
 * cannot disagree about what an SMS or a WhatsApp message is: both are
 * TR_EV_MESSAGE. Replay is the same sync_apply() the UI thread calls, with
 * the replay guard set so replayed events are not journalled again.
 *
 * All little-endian, written byte by byte: the host is x86-64 and the chip
 * is Xtensa, both little-endian today, but the file format should not depend
 * on that staying true (and ASan/UBSan builds must not see unaligned casts).
 */

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"       /* DP_BIG_BSS: the replay/compaction buffer */
#include "hal/hal_storage.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/store.h"
#include "model/sync.h"

/* "DPS1" in file order: bump when the record layout changes. */
#define STORE_MAGIC   0x31535044u
#define STORE_HDR_LEN 12u

typedef enum {
    STORE_REC_META    = 1,   /* u16 archived_count                       */
    STORE_REC_CHAT    = 2,   /* one chat row's full state                */
    STORE_REC_MESSAGE = 3,   /* one message                              */
    STORE_REC_ACK     = 4,   /* one outgoing message's ack moved forward */
} store_rec_kind_t;

/* CHAT flags. */
#define STORE_CHAT_GROUP    0x01u
#define STORE_CHAT_SMS      0x02u
#define STORE_CHAT_FAMILY   0x04u
#define STORE_CHAT_FAVORITE 0x08u
#define STORE_CHAT_MINE     0x10u
/* MESSAGE flags. */
#define STORE_MSG_MINE      0x01u

/* The largest payload: a MESSAGE record at the model's field widths
 * (24+24+4+1+1 + 16 + 256 plus the length prefixes). 512 is the round cap. */
#define STORE_REC_MAX 512u

static DP_BIG_BSS uint8_t        g_buf[STORE_MAX_BYTES];
static DP_BIG_BSS ui_chat_msgs_t g_snap_msgs;

static const char *g_path = STORE_PATH;
static char   g_tmp_path[64] = STORE_PATH ".tmp";
static size_t  g_cap = STORE_MAX_BYTES;   /* lowered to the backend's replaceable size */
static size_t  g_used;        /* valid bytes at the head of g_buf/the file */
static bool    g_ready;
static bool    g_replaying;
static uint32_t g_errors;
static uint32_t g_evicted;    /* chats/history dropped by a bounded compaction */
static int     g_restored;    /* chats replayed at boot */

/* ------------------------------------------------------------------ */
/* little-endian readers and writers over byte buffers                 */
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

static void w_u32(wr_t *w, uint32_t v)
{
    w_u8(w, (uint8_t)(v & 0xFF));
    w_u8(w, (uint8_t)((v >> 8) & 0xFF));
    w_u8(w, (uint8_t)((v >> 16) & 0xFF));
    w_u8(w, (uint8_t)((v >> 24) & 0xFF));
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
    uint16_t lo = r_u8(r);
    return (uint16_t)(lo | ((uint16_t)r_u8(r) << 8));
}

static uint32_t r_u32(rd_t *r)
{
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        v |= (uint32_t)r_u8(r) << (8 * k);
    }
    return v;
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

/* CRC-32 (IEEE, as zlib: the same polynomial tools/t9_dict_build.py uses). */
static uint32_t crc32_of(const uint8_t *p, size_t len)
{
    static uint32_t table[256];
    static int ready = 0;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Write one framed record into w. False = the buffer is full (compaction
 * uses that to stop cleanly, see store_compact()). */
static bool frame(wr_t *w, uint16_t kind, const uint8_t *payload, size_t len)
{
    if (!w->ok || w->n + STORE_HDR_LEN + len > w->cap || len > 0xFFFF) {
        return false;
    }
    uint8_t *h = w->p + w->n;
    wr_t hw = { h, STORE_HDR_LEN, 0, true };
    w_u32(&hw, STORE_MAGIC);
    w_u16(&hw, kind);
    w_u16(&hw, (uint16_t)len);
    w_u32(&hw, crc32_of(payload, len));
    if (!hw.ok) {
        return false;
    }
    memcpy(h + STORE_HDR_LEN, payload, len);
    w->n += STORE_HDR_LEN + len;
    return true;
}

/* ------------------------------------------------------------------ */
/* payload encoders — one per record kind, from fields or from the model */
/* ------------------------------------------------------------------ */

static bool enc_chat(wr_t *w, const char *id, const char *name,
                     const char *last, const char *time, uint16_t unread,
                     bool group, bool sms, bool family, bool favorite,
                     bool mine)
{
    w_u8(w, (uint8_t)((group    ? STORE_CHAT_GROUP    : 0) |
                      (sms      ? STORE_CHAT_SMS      : 0) |
                      (family   ? STORE_CHAT_FAMILY   : 0) |
                      (favorite ? STORE_CHAT_FAVORITE : 0) |
                      (mine     ? STORE_CHAT_MINE     : 0)));
    w_u16(w, unread);
    w_str(w, id);
    w_str(w, name);
    w_str(w, last);
    w_str(w, time);
    return w->ok;
}

static bool enc_chat_event(wr_t *w, const tr_event_t *ev)
{
    return enc_chat(w, ev->chat_id, ev->name, ev->last, ev->time, ev->unread,
                    ev->group, ev->sms, ev->family, ev->favorite, ev->mine);
}

static bool enc_chat_row(wr_t *w, int idx)
{
    ui_chat_t row;
    bool sms = false;
    if (model_chat_get(idx, &row, &sms) != 0) {
        return false;
    }
    return enc_chat(w, model_chat_id(idx), row.name, row.last, row.time,
                    row.unread, row.group, sms, row.family, row.favorite,
                    row.mine);
}

static bool enc_message(wr_t *w, const char *chat_id, const ui_message_t *m)
{
    w_u32(w, m->ts);
    w_u8(w, (uint8_t)(m->mine ? STORE_MSG_MINE : 0));
    w_u8(w, m->ack);
    w_str(w, chat_id);
    w_str(w, m->id);
    w_str(w, m->from);
    w_str(w, m->body);
    return w->ok;
}

static bool enc_ack(wr_t *w, const char *chat_id, const char *msg_id, uint8_t ack)
{
    w_u8(w, ack);
    w_str(w, chat_id);
    w_str(w, msg_id);
    return w->ok;
}

/* ------------------------------------------------------------------ */
/* replay                                                              */
/* ------------------------------------------------------------------ */

/* Turn one decoded record back into the event sync_apply() understands. */
static int apply_record(uint16_t kind, const uint8_t *p, size_t len)
{
    rd_t r = { p, len, 0, true };
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);

    switch (kind) {
    case STORE_REC_META:
        model_chats_live_set_archived(r_u16(&r));
        if (!r.ok) {
            return -1;
        }
        break;

    case STORE_REC_CHAT: {
        uint8_t flags = r_u8(&r);
        ev.unread = r_u16(&r);
        r_str(&r, ev.chat_id, sizeof ev.chat_id);
        r_str(&r, ev.name, sizeof ev.name);
        r_str(&r, ev.last, sizeof ev.last);
        r_str(&r, ev.time, sizeof ev.time);
        if (!r.ok) {
            return -1;
        }
        ev.kind = TR_EV_CHAT;
        ev.group    = (flags & STORE_CHAT_GROUP) != 0;
        ev.sms      = (flags & STORE_CHAT_SMS) != 0;
        ev.family   = (flags & STORE_CHAT_FAMILY) != 0;
        ev.favorite = (flags & STORE_CHAT_FAVORITE) != 0;
        ev.mine     = (flags & STORE_CHAT_MINE) != 0;
        sync_apply(&ev);
        break;
    }

    case STORE_REC_MESSAGE: {
        uint8_t flags;
        ev.ts = r_u32(&r);
        flags = r_u8(&r);
        ev.ack = r_u8(&r);
        r_str(&r, ev.chat_id, sizeof ev.chat_id);
        r_str(&r, ev.msg_id, sizeof ev.msg_id);
        r_str(&r, ev.from, sizeof ev.from);
        r_str(&r, ev.body, sizeof ev.body);
        if (!r.ok) {
            return -1;
        }
        ev.kind = TR_EV_MESSAGE;
        ev.mine = (flags & STORE_MSG_MINE) != 0;
        /* fresh = false: the unread badge is restored by the CHAT records
         * (the live bump is journaled as a row, see store_journal_row), so
         * replay must not invent badges of its own. */
        sync_apply(&ev);
        break;
    }

    case STORE_REC_ACK:
        ev.ack = r_u8(&r);
        r_str(&r, ev.chat_id, sizeof ev.chat_id);
        r_str(&r, ev.msg_id, sizeof ev.msg_id);
        if (!r.ok) {
            return -1;
        }
        ev.kind = TR_EV_ACK;
        sync_apply(&ev);
        break;

    default:
        return -1;
    }
    return 0;
}

/* Drop a torn or corrupt tail so the next append starts on a record
 * boundary. The live model already holds everything the valid prefix said.
 *
 * Written under the temporary name and renamed in (#41 B7). Repairing in place
 * ("wb" over the journal) truncates the only copy before the new bytes land, so
 * a brownout while the display and Wi-Fi come up — the worst moment for one —
 * left a 0-byte file where every cached chat had been. Now a cut costs a stale
 * temporary file, which the next boot removes, and the old journal is intact. */
static void repair_tail(void)
{
    if (g_used == 0) {
        hal_storage_remove(HAL_STORAGE_USER, g_path);
        return;
    }
    if (hal_storage_write_file(HAL_STORAGE_USER, g_tmp_path, g_buf, g_used) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, g_tmp_path);   /* torn temp: drop it */
        g_errors++;
        return;
    }
    if (hal_storage_rename(HAL_STORAGE_USER, g_tmp_path, g_path) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, g_tmp_path);
        g_errors++;
    }
}

int store_init(void)
{
    g_ready = false;
    g_replaying = true;      /* replay must not journal what it replays */
    g_used = 0;
    g_errors = 0;
    g_evicted = 0;
    g_restored = 0;
    g_cap = STORE_MAX_BYTES;

    hal_storage_init();      /* idempotent; the caller may have done it */
    /* A compaction that died before its rename leaves this behind; it is never
     * the live journal, so boot may always drop it. */
    hal_storage_remove(HAL_STORAGE_USER, g_tmp_path);

    /* The medium decides the cap (#41 B7): a backend that cannot hold and
     * replace the journal must not be half-used — NVS would fail appends
     * silently once old and new blobs compete for its pages, leaving a cache
     * that is stale in a way the user cannot see. Refusing means the phone
     * runs without a cache until the real filesystem backend exists, which is
     * the honest state, and the caller logs which one it got. */
    uint64_t backend_cap = 0;
    if (hal_storage_capacity(HAL_STORAGE_USER, &backend_cap) == 0 &&
        backend_cap < g_cap) {
        g_cap = backend_cap;
    }
    if (g_cap > STORE_MAX_BYTES) {
        g_cap = STORE_MAX_BYTES;   /* g_buf is STORE_MAX_BYTES */
    }

    /* A live journal is physically on the device; the minimum is a floor
     * for the EMPTY store, not a reason to drop records that are already
     * cached. Replay it and let appends refuse honestly instead. The cap is
     * never allowed past the buffer: an oversize journal is replay'd
     * partially and normalised right below. */
    size_t len = 0;
    hal_storage_size(HAL_STORAGE_USER, g_path, &len);
    if (len > g_cap) {
        g_cap = (len > STORE_MAX_BYTES) ? STORE_MAX_BYTES : len;
    }
    if (g_cap < STORE_MIN_BYTES && len == 0) {
        g_replaying = false;
        return STORE_INIT_NO_ROOM;
    }
    if (len == 0) {
        g_replaying = false;
        g_ready = true;
        return 0;            /* fresh device: an empty store, not an error */
    }

    size_t got = 0;
    if (hal_storage_read_head(HAL_STORAGE_USER, g_path, g_buf, g_cap, &got) != 0 ||
        got == 0) {
        /* Unreadable: start over rather than leaving the device unable to
         * cache. The live model is untouched (it is a cache, not the only
         * copy of anything the user made on the device). */
        hal_storage_remove(HAL_STORAGE_USER, g_path);
        g_errors++;
        g_replaying = false;
        g_ready = true;
        return -1;
    }
    /* The journal is longer than the cap — written by an older build or after
     * a cap shrank. Its head is all we can hold; the tail was never replayed.
     * (read_file() would have refused this file outright and the old code
     * deleted it: #41 B7.) */
    bool oversize = len > got;

    size_t off = 0;
    while (off + STORE_HDR_LEN <= got) {
        const uint8_t *h = g_buf + off;
        rd_t hr = { h, STORE_HDR_LEN, 0, true };
        uint32_t magic = r_u32(&hr);
        uint16_t kind  = r_u16(&hr);
        uint16_t plen  = r_u16(&hr);
        uint32_t crc   = r_u32(&hr);
        if (magic != STORE_MAGIC || off + STORE_HDR_LEN + plen > got) {
            break;           /* torn tail (or a shorter older format) */
        }
        const uint8_t *pl = h + STORE_HDR_LEN;
        if (crc32_of(pl, plen) != crc) {
            break;           /* power cut inside the payload */
        }
        if (apply_record(kind, pl, plen) != 0) {
            break;           /* unknown/corrupt record: keep the prefix */
        }
        off += STORE_HDR_LEN + plen;
    }

    g_used = off;
    g_replaying = false;
    g_ready = true;
    g_restored = model_chats_live_count();

    /* A cut or a full file: normalise it now, while we still hold the bytes,
     * so the next append has room without an extra read. An oversize journal
     * is rewritten as the snapshot of what its head replayed — the excess is
     * dropped, but the cache survives, which is what the old delete-the-file
     * answer got wrong. */
    if (oversize) {
        store_compact();
    } else if (off != got) {
        repair_tail();
    } else if (off + STORE_REC_MAX + STORE_HDR_LEN > g_cap) {
        store_compact();
    }
    return g_restored;
}

bool store_ready(void)
{
    return g_ready;
}

void store_set_path(const char *path)
{
    g_path = (path && path[0]) ? path : STORE_PATH;
    /* The compaction scratch file sits beside the journal (a flat name: the
     * host backend does not create directories, and an NVS key truncates). */
    snprintf(g_tmp_path, sizeof g_tmp_path, "%s.tmp", g_path);
}

int store_log_size(size_t *out_len)
{
    size_t len = 0;
    int rc = hal_storage_size(HAL_STORAGE_USER, g_path, &len);
    if (out_len) {
        *out_len = len;
    }
    return rc;
}

uint32_t store_errors(void)
{
    return g_errors;
}

uint32_t store_evicted(void)
{
    return g_evicted;
}

/* ------------------------------------------------------------------ */
/* journal                                                             */
/* ------------------------------------------------------------------ */

/* Frame and append one record, compacting first when the cap would be
 * crossed. One hal_storage_append() call = one write = a torn tail at most,
 * which replay already knows how to drop. */
static int append_framed(uint16_t kind, const uint8_t *pl, size_t len)
{
    if (len > STORE_REC_MAX) {
        g_errors++;
        return -1;
    }
    size_t need = STORE_HDR_LEN + len;
    if (g_used + need > g_cap) {
        if (store_compact() != 0 || g_used + need > g_cap) {
            g_errors++;
            return -1;
        }
    }

    uint8_t rec[STORE_HDR_LEN + STORE_REC_MAX];
    wr_t hw = { rec, STORE_HDR_LEN, 0, true };
    w_u32(&hw, STORE_MAGIC);
    w_u16(&hw, kind);
    w_u16(&hw, (uint16_t)len);
    w_u32(&hw, crc32_of(pl, len));
    if (!hw.ok) {
        g_errors++;
        return -1;
    }
    memcpy(rec + STORE_HDR_LEN, pl, len);

    if (hal_storage_append(HAL_STORAGE_USER, g_path, rec, need) != 0) {
        g_errors++;
        return -1;
    }
    g_used += need;
    return 0;
}

int store_journal(const tr_event_t *ev)
{
    if (!g_ready || g_replaying || !ev) {
        return 1;            /* nothing durable to say (or no store yet) */
    }

    uint8_t pl[STORE_REC_MAX];
    wr_t w = { pl, sizeof pl, 0, true };
    uint16_t kind;

    switch (ev->kind) {
    case TR_EV_CHAT:
        kind = STORE_REC_CHAT;
        if (!enc_chat_event(&w, ev)) {
            g_errors++;
            return -1;
        }
        break;

    case TR_EV_MESSAGE: {
        kind = STORE_REC_MESSAGE;
        ui_message_t m;
        memset(&m, 0, sizeof m);
        m.ts = ev->ts;
        m.mine = ev->mine;
        m.ack = ev->ack;
        snprintf(m.id, sizeof m.id, "%s", ev->msg_id);
        snprintf(m.from, sizeof m.from, "%s", ev->from);
        snprintf(m.body, sizeof m.body, "%s", ev->body);
        if (!enc_message(&w, ev->chat_id, &m)) {
            g_errors++;
            return -1;
        }
        break;
    }

    case TR_EV_ACK:
        kind = STORE_REC_ACK;
        if (!enc_ack(&w, ev->chat_id, ev->msg_id, ev->ack)) {
            g_errors++;
            return -1;
        }
        break;

    default:
        return 1;            /* STATUS / ERROR: no store state */
    }

    return append_framed(kind, pl, w.n);
}

int store_journal_row(int idx)
{
    if (!g_ready || g_replaying) {
        return 1;
    }
    uint8_t pl[STORE_REC_MAX];
    wr_t w = { pl, sizeof pl, 0, true };
    if (!enc_chat_row(&w, idx)) {
        return 1;            /* the row does not exist: nothing to record */
    }
    return append_framed(STORE_REC_CHAT, pl, w.n);
}

/* ------------------------------------------------------------------ */
/* compaction                                                          */
/* ------------------------------------------------------------------ */

/* Newest message in the chat, 0 when it has none. Compaction keeps the
 * newest conversations first, so an over-cap snapshot drops the oldest. */
static uint32_t chat_recency(int idx)
{
    return model_messages_last_ts(idx);
}

/* Size of one chat's snapshot in the journal, in bytes (a CHAT record plus
 * one MESSAGE record per stored message). Encoding into a scratch buffer is
 * how the two-pass compaction decides what fits without writing twice. */
static size_t chat_snapshot_bytes(int idx, ui_chat_msgs_t *msgs)
{
    uint8_t pl[STORE_REC_MAX];
    wr_t pw = { pl, sizeof pl, 0, true };
    if (!enc_chat_row(&pw, idx)) {
        return 0;
    }
    size_t total = STORE_HDR_LEN + pw.n;

    if (ui_chat_messages_load(idx, msgs) != 0) {
        return total;
    }
    for (int m = 0; m < msgs->count; m++) {
        pw.n = 0;
        pw.ok = true;
        if (!enc_message(&pw, model_chat_id(idx), &msgs->msgs[m])) {
            break;
        }
        total += STORE_HDR_LEN + pw.n;
    }
    return total;
}

int store_compact(void)
{
    if (!g_ready) {
        return -1;
    }

    /* Pass 1 — which chats fit, newest conversation first (the issue's
     * eviction rule: the oldest conversation is the one that goes). The
     * model's capacities fit under the cap in normal operation, so this only
     * decides anything if the limits are ever raised. */
    int order[UI_CHAT_MAX];
    int n = 0;
    int live = model_chats_live_count();
    for (int i = 0; i < live && i < UI_CHAT_MAX; i++) {
        uint32_t ts = chat_recency(i);
        int j = n++;
        while (j > 0 && chat_recency(order[j - 1]) < ts) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }

    bool keep[UI_CHAT_MAX];        /* indexed by model position, not order[] */
    memset(keep, 0, sizeof keep);
    size_t budget = g_cap - (STORE_HDR_LEN + 2);   /* META record */
    for (int k = 0; k < n; k++) {
        int idx = order[k];
        size_t need = chat_snapshot_bytes(idx, &g_snap_msgs);
        if (need == 0 || need > budget) {
            g_evicted++;           /* this chat does not fit: drop it */
            continue;
        }
        budget -= need;
        keep[idx] = true;
    }

    /* Pass 2 — emit in MODEL order, so a compaction never reshuffles the
     * list the user is looking at; only the set of chats can shrink. */
    wr_t w = { g_buf, g_cap, 0, true };

    uint8_t meta[2];
    meta[0] = (uint8_t)(model_chats_live_archived() & 0xFF);
    meta[1] = (uint8_t)((model_chats_live_archived() >> 8) & 0xFF);
    if (!frame(&w, STORE_REC_META, meta, sizeof meta)) {
        g_errors++;
        return -1;
    }

    for (int idx = 0; idx < live && idx < UI_CHAT_MAX; idx++) {
        if (!keep[idx]) {
            continue;
        }
        uint8_t pl[STORE_REC_MAX];
        wr_t pw = { pl, sizeof pl, 0, true };
        if (!enc_chat_row(&pw, idx) ||
            !frame(&w, STORE_REC_CHAT, pl, pw.n)) {
            g_errors++;
            return -1;
        }
        if (ui_chat_messages_load(idx, &g_snap_msgs) != 0) {
            continue;
        }
        for (int m = 0; m < g_snap_msgs.count; m++) {
            pw.n = 0;
            pw.ok = true;
            if (!enc_message(&pw, model_chat_id(idx), &g_snap_msgs.msgs[m]) ||
                !frame(&w, STORE_REC_MESSAGE, pl, pw.n)) {
                g_errors++;
                return -1;
            }
        }
    }

    /* Build under a temporary name, then swap it in: a power cut leaves the
     * previous journal (and everything the model already shows) intact. */
    if (hal_storage_write_file(HAL_STORAGE_USER, g_tmp_path, g_buf, w.n) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, g_tmp_path);   /* half-written tmp: drop it */
        g_errors++;
        return -1;
    }
    if (hal_storage_rename(HAL_STORAGE_USER, g_tmp_path, g_path) != 0) {
        hal_storage_remove(HAL_STORAGE_USER, g_tmp_path);
        g_errors++;
        return -1;
    }
    g_used = w.n;
    return 0;
}
