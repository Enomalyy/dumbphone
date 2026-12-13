/*
 * transport_relay.c — the relay transport (issue #51): the device half
 * of the WSS protocol in dumbphone/docs/relay-protocol.md.
 *
 * No threads on the UI path — this file is pure logic over a socket HAL:
 *   - Host (desktop): the tr_relay_host_ops desktop ops below drive the
 *     POSIX hal_ws client (hal/hal_ws.h, host/src/hal_ws_posix.c) directly:
 *     r_host_start() connects, r_host_poll() advances the handshake/frames,
 *     flushes device->server commands to the socket and feeds inbound frames
 *     into the parser. r_host_stop() closes the socket.
 *   - Web (WASM): the full logic above is compiled in; the page's own
 *     WebSocket is the transport (a static site cannot open one from C), so
 *     the page feeds server frames in with tr_relay_feed() and pulls
 *     device->server frames with tr_relay_take_command() / tr_relay_auth_frame()
 *     via web_hooks.c. tr_relay_pump(now_ms) is called once per rAF
 *     iteration (web_hooks.c) to advance the reconnect deadline and emit
 *     the right status events.
 *   - ESP32-S3: the same logic compiles in; main/main.c wires no transport
 *     on the device yet (Phase 3/4), so nothing selects these ops there.
 *
 * Auth (§4/§7): the first frame on a fresh connection is
 *   {"auth":{"v":1,"k":"<token>","l":"<cursor>"}}
 * — tr_relay_auth_frame() builds it, carrying the cursor the caller has last
 * applied. The relay answers with `hello`, after which chat/msg/sent/ack/
 * reset/status/err frames arrive and get applied in `s` order; the cursor
 * never advances while the connection is dead (§10).
 *
 * Outbound commands are a 16-slot ring: tr_send()/tr_mark_read() ENQUEUE
 * and return immediately (a local id like "relay-<seq>" is written on
 * success); the pump emits the frames. Queue entries survive a dead socket
 * and a restart — only tr_stop() discards them. The cursor is persisted to
 * HAL_STORAGE_USER ("relay_cursor.bin", an 8-byte little-endian u64),
 * reloaded at start, flushed from the pump at most once per second (and on
 * stop).
 *
 * Reconnect (§10): tr_relay_note_drop() is called when the WebSocket drops.
 * The backoff starts at 1 s and doubles to a 30 s cap, then the pump
 * transitions CONNECTING/LIVE -> CONNECTING emitting a status event; the
 * caller is responsible for actually re-opening the socket (the desktop ops
 * do it in r_host_poll(); the page does it in web_hooks.c).
 *
 * Bounded parsing: frames are hard-capped at 4 KiB, all fields live in
 * bounded structs (the spec's §5 caps), the token/next-id frames are filled
 * by snprintf into bounded buffers, and no dynamic allocation exists.
 *
 * Presence/media: ignored in v1 (the protocol defines them; the panel does
 * not render them yet). They are counted and logged once, never applied.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "model/transport.h"
#include "model/chat_groups.h"
#include "model/msg_store.h"
#include "hal/hal_mem.h"      /* DP_BIG_BSS */
#include "hal/hal_ws.h"
#include "hal/hal_storage.h"

#if !defined(__EMSCRIPTEN__) && !defined(ESP_PLATFORM)
#include <time.h>
#endif

/* ---------------------------------------------------------------- */
/* Bounded state                                                     */
/* ---------------------------------------------------------------- */

#define TR_RELAY_Q_MAX        256u   /* events queued between pumps     */
/* N26(b) (S7c): the largest frame the relay actually sends, measured
 * 2026-12-07 from relay/relay_common.py's normalisers + json.dumps'
 * default escaping (BMP char -> \uXXXX = 6 B, astral char -> surrogate
 * pair = 12 B): a msg frame with a 256-char emoji body and max-length
 * id/from/chat fields is 4,415 B; a chat frame is 2,408 B. The old
 * 4,096 cap silently dropped the former. 6,144 = WS_RX_SLOT_CAP, ~39 %
 * margin over the measured worst case (not a protocol constant — the
 * relay's own cap is MAX_FRAME_BYTES = 64 KB). */
#define TR_RELAY_FRAME_CAP    6144u  /* max bytes accepted per frame    */
#define TR_RELAY_BACKOFF_MS   1000u  /* first reconnect wait            */
#define TR_RELAY_BACKOFF_CAP  30000u /* hard cap (§10)                  */
#define TR_RELAY_TOKEN_MAX    64u    /* hex token (64 chars + NUL)      */
#define TR_RELAY_CMD_MAX      16u    /* outbound command ring slots     */
#define TR_RELAY_CURSOR_FILE    "relay_cursor.bin"  /* the cursor file, USER tier */
#define TR_RELAY_SEQ_FILE       "relay_sendseq.bin" /* send-seq high-water, USER tier */

enum {
    RR_ST_IDLE        = 0,
    RR_ST_CONNECTING  = 1,
    RR_ST_LIVE        = 2,
    RR_ST_RECONNECTING = 3,
};

enum {
    RR_CMD_NONE = 0,
    RR_CMD_SEND = 1,
    RR_CMD_READ = 2,
    RR_CMD_GROUP = 3,
};

/* The event queue is the transport's own bounded byte store (the same kind
 * of data the message store and the seen ring are) — it belongs in PSRAM on
 * the chip (DP_BIG_BSS), never in the internal DRAM the panel and task
 * stacks share. */
DP_BIG_BSS static tr_event_t r_q[TR_RELAY_Q_MAX];
static int        r_head = 0;
static int        r_tail = 0;
static int        r_n    = 0;
static uint32_t   r_cursor = 0;      /* last applied frame s (§8)  */
static uint32_t   r_backoff_ms = TR_RELAY_BACKOFF_MS;
static uint32_t   r_deadline = 0;    /* RECONNECTING -> CONNECTING  */
static uint8_t    r_state = RR_ST_IDLE;
static char       r_status[TR_STATUS_LEN] = "relay: stopped";
static char       r_url[128]  = "";
static char       r_token[TR_RELAY_TOKEN_MAX + 1] = "";
/* Per-connection auth flag (host/S3 paths only): the auth frame goes on the
 * socket exactly once per OPEN edge, so the relay never sees a second one
 * for the same socket and the device never spams the relay. */
static bool       r_auth_sent = false;
static unsigned   r_send_seq = 0;
static int        r_ignored = 0;     /* pres/media/unknown, total   */
static bool       r_pres_logged = false;
static bool       r_media_logged = false;

/* The outbound command ring (send / read), 16 slots. Commands are kept
 * queued across socket drops and restarts; only tr_stop() discards them.
 * The struct lives in file-static storage so no caller frame pays for it. */
typedef struct {
    int  kind;                    /* RR_CMD_SEND / RR_CMD_READ / RR_CMD_GROUP */
    char chat[TR_CHAT_ID_LEN];
    char body[UI_MSG_BODY_LEN];   /* SEND only */
    char ci[TR_MSG_ID_LEN];       /* SEND only: the local id ("relay-<seq>") */
    uint8_t gm;                   /* GROUP only: the membership mask */
} r_cmd_t;
static r_cmd_t r_cmd_q[TR_RELAY_CMD_MAX];
static int     r_cmd_head = 0;
static int     r_cmd_tail = 0;
static int     r_cmd_n = 0;

/* Cursor persistence (M26(c)): the UI pump only MARKS the cursor dirty and
 * publishes the value; the Core-0 worker (tr_relay_worker_step) pays the
 * flash stall. The handoff slots are atomic (UI -> worker); r_cursor itself
 * stays UI-thread-owned and the worker never reads it directly.
 * r_cursor_flush_ms is the worker's own 1 Hz throttle clock. */
static atomic_uint r_cursor_pending = 0;       /* value to write            */
static atomic_bool r_cursor_dirty = false;     /* a write is owed           */
static atomic_uint r_cursor_flushed_pub = 0;   /* value last written        */
static atomic_uint r_cursor_flush_ms = 0;      /* worker-owned throttle     */

/* Send-seq high-water (M26(a)): same UI -> worker handoff. The file keeps
 * the last persisted local id, so a fresh process never reissues the id of
 * a PENDING/FAILED row the store survived the reboot with. */
static atomic_uint r_sendseq_pending = 0;
static atomic_bool r_sendseq_dirty = false;

/* ---------------------------------------------------------------- */
/* Event queue (mirrors transport_fixture.c — never blocks the UI)   */
/* ---------------------------------------------------------------- */

static bool r_q_push(const tr_event_t *ev)
{
    if (r_n >= (int)TR_RELAY_Q_MAX) {
        return false;   /* over-capacity: drop newest; caller must not advance cursor */
    }
    r_q[r_tail] = *ev;
    r_tail = (r_tail + 1) % (int)TR_RELAY_Q_MAX;
    r_n++;
    return true;
}

static void r_push_status(const char *text)
{
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_STATUS;
    snprintf(ev.status, sizeof ev.status, "%s", text);
    r_q_push(&ev);
}

static void r_set_status(const char *text)
{
    snprintf(r_status, sizeof r_status, "%.*s", (int)(sizeof r_status - 1), text);
}

/* ------------------------------------------------------------------ */
/* Cursor persistence (relay_cursor.bin, 8-byte little-endian u64)    */
/* ------------------------------------------------------------------ */

/* Write one cursor value to storage. Errors are swallowed on purpose:
 * a cursor file that cannot be written is no worse than one that did not
 * exist (the auth frame carries l: 0), and nothing on the wire may depend
 * on flash succeeding. */
static bool r_cursor_write_value(uint32_t v)
{
    uint8_t buf[8];
    uint64_t v64 = (uint64_t)v;
    for (int i = 0; i < 8; i++) {
        buf[i] = (uint8_t)(v64 >> (8 * i));
    }
    if (hal_storage_write_file(HAL_STORAGE_USER, TR_RELAY_CURSOR_FILE, buf, sizeof buf) != 0) {
        return false;
    }
    atomic_store_explicit(&r_cursor_flushed_pub, v, memory_order_release);
    return true;
}

/* The UI-thread side (M26(c)): publish the current cursor for the worker.
 * NO I/O here — the pump runs every rAF on the UI thread; the flash write
 * belongs to tr_relay_worker_step() on the Core-0 worker. */
static void r_cursor_publish(void)
{
    if (r_cursor == atomic_load_explicit(&r_cursor_flushed_pub,
                                         memory_order_acquire)) {
        return;
    }
    atomic_store_explicit(&r_cursor_pending, r_cursor, memory_order_relaxed);
    atomic_store_explicit(&r_cursor_dirty, true, memory_order_release);
}

/* The send-seq high-water file (M26(a)): 4-byte little-endian u32. */
static uint32_t r_sendseq_read(void)
{
    uint8_t buf[4];
    size_t out_len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, TR_RELAY_SEQ_FILE,
                              buf, sizeof buf, &out_len) != 0 ||
        out_len != sizeof buf) {
        return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        v |= (uint32_t)buf[i] << (8 * i);
    }
    return v;
}

static bool r_sendseq_write_value(uint32_t v)
{
    uint8_t buf[4];
    for (int i = 0; i < 4; i++) {
        buf[i] = (uint8_t)(v >> (8 * i));
    }
    return hal_storage_write_file(HAL_STORAGE_USER, TR_RELAY_SEQ_FILE, buf, sizeof buf) == 0;
}

/* Read the persisted cursor from the cursor file. Missing/corrupt file -> 0.
 * Never touches the in-memory r_cursor — the auth frame's `l:` is built from
 * this read at send time (a reconnect after a gap resumes from the file,
 * not from a cursor that may have advanced past the last flush). */
static uint32_t r_cursor_read(void)
{
    uint8_t buf[8];
    size_t out_len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, TR_RELAY_CURSOR_FILE,
                              buf, sizeof buf, &out_len) != 0 ||
        out_len != sizeof buf) {
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)buf[i] << (8 * i);
    }
    return (v > 4294967295ull) ? 4294967295u : (uint32_t)v;
}

/* Load the persisted cursor into the in-memory value. Missing/corrupt file -> 0. */
static void r_cursor_load(void)
{
    r_cursor = r_cursor_read();
}

/* ---------------------------------------------------------------- */
/* Bounded JSON scanner — the only parser this file needs            */
/* ---------------------------------------------------------------- */

typedef struct {
    const char *cur;
    const char *end;
} rj_js;

static void rj_skip_ws(rj_js *j)
{
    while (j->cur < j->end) {
        char c = *j->cur;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            break;
        }
        j->cur++;
    }
}

static bool rj_eat_char(rj_js *j, char c)
{
    rj_skip_ws(j);
    if (j->cur < j->end && *j->cur == c) {
        j->cur++;
        return true;
    }
    return false;
}

static bool rj_literal_at(const rj_js *j, const char *lit)
{
    size_t n = strlen(lit);
    return (size_t)(j->end - j->cur) >= n && memcmp(j->cur, lit, n) == 0;
}

static int rj_hexv(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

/* Reads a JSON string into out (bounded, NUL-terminated). Extra content
 * past cap is consumed but discarded. Returns false on malformed input. */
static bool rj_string(rj_js *j, char *out, size_t cap)
{
    rj_skip_ws(j);
    if (j->cur >= j->end || *j->cur != '"') {
        return false;
    }
    j->cur++;
    size_t n = 0;
    bool closed = false;
    while (j->cur < j->end) {
        int ch = (unsigned char)*j->cur++;
        if (ch == '"') {
            closed = true;
            break;
        }
        if (ch == '\\') {
            if (j->cur >= j->end) {
                return false;
            }
            int e = (unsigned char)*j->cur++;
            switch (e) {
            case 'n':  ch = '\n'; break;
            case 't':  ch = '\t'; break;
            case 'r':  ch = '\r'; break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'u': {
                if (j->cur + 4 > j->end) {
                    return false;
                }
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    int v = rj_hexv(*j->cur++);
                    if (v < 0) {
                        return false;
                    }
                    cp = cp * 16 + (unsigned)v;
                }
                /* Surrogate pair: \uD83D\uDE00 is ONE code point. Fold the
                 * low half in when it is right there. */
                if (cp >= 0xD800u && cp <= 0xDBFFu && j->cur + 6 <= j->end &&
                    j->cur[0] == '\\' && j->cur[1] == 'u') {
                    unsigned lo = 0;
                    bool ok = true;
                    for (int k = 0; k < 4; k++) {
                        int v = rj_hexv(j->cur[2 + k]);
                        if (v < 0) { ok = false; break; }
                        lo = lo * 16 + (unsigned)v;
                    }
                    if (ok && lo >= 0xDC00u && lo <= 0xDFFFu) {
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        j->cur += 6;
                    }
                }
                /* Every string here is UTF-8 (the panel's Hebrew face, the
                 * relay's own json.dumps with ensure_ascii, a user's contact
                 * name): writing one byte per code unit flattened every
                 * non-ASCII name to '?' on the device. Encode the code
                 * point, and only when it fits whole (never half a
                 * sequence into the buffer). */
                if (cp < 0x80u) {
                    ch = (int)cp;
                    break;
                }
                char seq[4];
                int len;
                if (cp < 0x800u) {
                    seq[0] = (char)(0xC0 | (cp >> 6));
                    seq[1] = (char)(0x80 | (cp & 0x3F));
                    len = 2;
                } else if (cp < 0x10000u) {
                    seq[0] = (char)(0xE0 | (cp >> 12));
                    seq[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    seq[2] = (char)(0x80 | (cp & 0x3F));
                    len = 3;
                } else {
                    seq[0] = (char)(0xF0 | (cp >> 18));
                    seq[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    seq[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    seq[3] = (char)(0x80 | (cp & 0x3F));
                    len = 4;
                }
                if (cap == 0 || n + (size_t)len + 1 >= cap) {
                    /* No room for the whole sequence: drop the rest of the
                     * string rather than emit a broken character. */
                    while (j->cur < j->end) {
                        int c2 = (unsigned char)*j->cur++;
                        if (c2 == '"') { closed = true; break; }
                        if (c2 == '\\' && j->cur < j->end) {
                            j->cur++;
                        }
                    }
                    break;
                }
                for (int k = 0; k < len; k++) {
                    out[n++] = seq[k];
                }
                continue;
            }
            default: ch = e; break;
            }
        }
        if (cap > 0 && n + 1 < cap) {
            out[n++] = (char)ch;
        }
    }
    if (!closed) {
        return false;
    }
    if (cap > 0) {
        out[n] = '\0';
    }
    return true;
}

/* Bounded number: sign + digits (+ optional fraction, dropped). */
static bool rj_number(rj_js *j, long long *out)
{
    rj_skip_ws(j);
    bool neg = false;
    if (j->cur < j->end && *j->cur == '-') {
        neg = true;
        j->cur++;
    } else if (j->cur < j->end && *j->cur == '+') {
        j->cur++;
    }
    long long v = 0;
    bool any = false;
    while (j->cur < j->end && *j->cur >= '0' && *j->cur <= '9') {
        if (v < 9000000000LL) {
            v = v * 10 + (long long)(*j->cur - '0');
        }
        j->cur++;
        any = true;
    }
    if (!any) {
        return false;
    }
    if (j->cur < j->end && *j->cur == '.') {
        j->cur++;
        while (j->cur < j->end && *j->cur >= '0' && *j->cur <= '9') {
            j->cur++;
        }
    }
    if (j->cur < j->end && (*j->cur == 'e' || *j->cur == 'E')) {
        j->cur++;
        if (j->cur < j->end && (*j->cur == '-' || *j->cur == '+')) {
            j->cur++;
        }
        while (j->cur < j->end && *j->cur >= '0' && *j->cur <= '9') {
            j->cur++;
        }
    }
    *out = neg ? -v : v;
    return true;
}

static bool rj_bool_or_num(rj_js *j, int *out)
{
    rj_skip_ws(j);
    if (rj_literal_at(j, "true")) {
        j->cur += 4;
        *out = 1;
        return true;
    }
    if (rj_literal_at(j, "false")) {
        j->cur += 5;
        *out = 0;
        return true;
    }
    long long v;
    if (!rj_number(j, &v)) {
        return false;
    }
    *out = v != 0;
    return true;
}

/* Skip an arbitrary JSON value (for keys we do not understand). */
static bool rj_skip_value(rj_js *j, int depth)
{
    if (depth > 8) {
        return false;
    }
    rj_skip_ws(j);
    if (j->cur >= j->end) {
        return false;
    }
    int ch = (unsigned char)*j->cur;
    if (ch == '"') {
        char tmp[2];
        return rj_string(j, tmp, sizeof tmp);
    }
    if (ch == '{' || ch == '[') {
        char close_ = (ch == '{') ? '}' : ']';
        j->cur++;
        rj_skip_ws(j);
        if (j->cur < j->end && *j->cur == close_) {
            j->cur++;
            return true;
        }
        for (;;) {
            if (ch == '{') {
                char keytmp[2];
                if (!rj_string(j, keytmp, sizeof keytmp)) {
                    return false;
                }
                rj_skip_ws(j);
                if (!rj_eat_char(j, ':')) {
                    return false;
                }
            }
            if (!rj_skip_value(j, depth + 1)) {
                return false;
            }
            rj_skip_ws(j);
            if (j->cur < j->end && *j->cur == ',') {
                j->cur++;
                continue;
            }
            if (j->cur < j->end && *j->cur == close_) {
                j->cur++;
                return true;
            }
            return false;
        }
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        long long v;
        return rj_number(j, &v);
    }
    if (rj_literal_at(j, "true")) {
        j->cur += 4;
        return true;
    }
    if (rj_literal_at(j, "false")) {
        j->cur += 5;
        return true;
    }
    if (rj_literal_at(j, "null")) {
        j->cur += 4;
        return true;
    }
    return false;
}

/* Object iterator: after the opening '{' the caller loops rj_obj_next(). */
typedef struct {
    bool first;
    char key[16];
} rj_objf;

static int rj_obj_next(rj_objf *o, rj_js *j)
{
    rj_skip_ws(j);
    if (j->cur < j->end && *j->cur == '}') {
        j->cur++;
        return 0;
    }
    if (!o->first) {
        if (!rj_eat_char(j, ',')) {
            return -1;
        }
        rj_skip_ws(j);
        if (j->cur < j->end && *j->cur == '}') {
            j->cur++;   /* trailing comma — tolerate */
            return 0;
        }
    }
    o->first = false;
    if (!rj_string(j, o->key, sizeof o->key)) {
        return -1;
    }
    rj_skip_ws(j);
    if (!rj_eat_char(j, ':')) {
        return -1;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* Frame model                                                       */
/* ---------------------------------------------------------------- */

enum {
    RR_RK_NONE = 0,
    RR_RK_CHAT,
    RR_RK_MSG,
    RR_RK_ACK,
    RR_RK_STATUS,
    RR_RK_ERR,
    RR_RK_HELLO,
    RR_RK_RESET,
    RR_RK_PRES,
    RR_RK_MEDIA,
    RR_RK_SENT,
    RR_RK_GROUP,
    RR_RK_BODY,
    RR_RK_OTHER,
};

typedef struct {
    uint32_t s;
    int kind;
    char c[TR_CHAT_ID_LEN];
    char n[UI_CHAT_NAME_LEN];
    uint8_t group, sms;
    char last[UI_CHAT_TEXT_LEN];
    char time[8];
    uint16_t unread;
    uint8_t family, favorite, last_mine;
    char msg_id[TR_MSG_ID_LEN];
    char from[UI_MSG_FROM_LEN];
    char body[UI_MSG_BODY_LEN];
    uint32_t body_len;            /* MSG: full UTF-8 byte len if streamed (>255) */
    uint32_t chunk_off;           /* BODY: byte offset in SD stream file */
    uint8_t  chunk_done;          /* BODY: 1 on final chunk */
    uint32_t ts;
    uint8_t fresh, mine, ack;
    char ci[TR_MSG_ID_LEN];       /* SENT only: our local id ("relay-<seq>") */
    char text[TR_STATUS_LEN];
    /* CHAT: the group mask if the frame carried "gm", else gm_set=false.
     * GROUP: the confirmation's authoritative mask + the chat id. */
    uint8_t gm;
    bool    gm_set;
    /* HELLO: the server's group names (indices 0..5). groups_seen tracks
     * whether the frame carried "groups" at all, so an empty array still
     * resets the device's table while a nameless hello leaves it alone. */
    char    groups[MODEL_GROUPS_MAX][MODEL_GROUP_NAME_LEN + 1];
    bool    groups_seen;
    int     n_groups;
} rj_frame;

/* tr_relay_feed() scratch (Eli #1.5): frame and event each carry a
 * DP_MSG_SPILL_MAX body now — on the stack they would blow the 2,048 B
 * frame ceiling (budget-check reads .su). The relay module is
 * single-consumer: the device's relay task, the single-threaded web build,
 * and the hand-driven tests are its only callers, so BSS scratch is safe
 * and costs nothing the budget does not already carry. */
DP_BIG_BSS static rj_frame   s_frame;
DP_BIG_BSS static tr_event_t s_ev;
DP_BIG_BSS static char       s_body_chunk[4096 + 1];

static bool rj_parse_chat(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "c") == 0) {
            if (!rj_string(j, f->c, sizeof f->c)) { return false; }
        } else if (strcmp(of.key, "n") == 0) {
            if (!rj_string(j, f->n, sizeof f->n)) { return false; }
        } else if (strcmp(of.key, "g") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->group = v;
        } else if (strcmp(of.key, "m") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->sms = v;
        } else if (strcmp(of.key, "l") == 0) {
            if (!rj_string(j, f->last, sizeof f->last)) { return false; }
        } else if (strcmp(of.key, "d") == 0) {
            if (!rj_string(j, f->time, sizeof f->time)) { return false; }
        } else if (strcmp(of.key, "u") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->unread = (uint16_t)(v > 0 ? (v < 65535 ? v : 65535) : 0);
        } else if (strcmp(of.key, "f") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->family = v;
        } else if (strcmp(of.key, "p") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->favorite = v;
        } else if (strcmp(of.key, "o") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->last_mine = v;
        } else if (strcmp(of.key, "gm") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            /* The mask is 6 bits (bits 0..5 = groups 0..5); clamp rather
             * than refuse — a corrupt frame must not kill the whole chat. */
            f->gm_set = true;
            f->gm = (uint8_t)(v < 0 ? 0 : (v > 0x3F ? 0x3F : v));
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

/* The hello frame's "groups" array: up to 6 short names, indices 0..5. */
static bool rj_parse_hello(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "groups") == 0) {
            rj_skip_ws(j);
            if (!rj_eat_char(j, '[')) {
                return false;
            }
            f->groups_seen = true;
            int n = 0;
            for (;;) {
                rj_skip_ws(j);
                if (j->cur < j->end && *j->cur == ']') {
                    j->cur++;
                    break;
                }
                if (n >= MODEL_GROUPS_MAX) {
                    /* Extras are ignored: keep walking the array so the
                     * frame still parses. */
                    char tmp[2];
                    if (!rj_string(j, tmp, sizeof tmp)) { return false; }
                    rj_skip_ws(j);
                    if (j->cur < j->end && *j->cur == ',') { j->cur++; continue; }
                    if (j->cur < j->end && *j->cur == ']') { break; }
                    return false;
                }
                if (!rj_string(j, f->groups[n], sizeof f->groups[n])) {
                    return false;
                }
                n++;
                rj_skip_ws(j);
                if (j->cur < j->end && *j->cur == ',') {
                    j->cur++;
                    continue;
                }
                if (j->cur < j->end && *j->cur == ']') {
                    j->cur++;
                    break;
                }
                return false;
            }
            f->n_groups = n;
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

/* The group-confirmation frame: {"group":{"c":"<chat>","gm":<mask>}}. */
static bool rj_parse_group(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "c") == 0) {
            if (!rj_string(j, f->c, sizeof f->c)) { return false; }
        } else if (strcmp(of.key, "gm") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->gm_set = true;
            f->gm = (uint8_t)(v < 0 ? 0 : (v > 0x3F ? 0x3F : v));
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

static bool rj_parse_msg(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "c") == 0) {
            if (!rj_string(j, f->c, sizeof f->c)) { return false; }
        } else if (strcmp(of.key, "i") == 0) {
            if (!rj_string(j, f->msg_id, sizeof f->msg_id)) { return false; }
        } else if (strcmp(of.key, "f") == 0) {
            if (!rj_string(j, f->from, sizeof f->from)) { return false; }
        } else if (strcmp(of.key, "b") == 0) {
            if (!rj_string(j, f->body, sizeof f->body)) { return false; }
        } else if (strcmp(of.key, "bl") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->body_len = (uint32_t)(v > 0 ? (v < (long long)DP_MSG_BODY_STREAM_MAX
                                                  ? v : (long long)DP_MSG_BODY_STREAM_MAX) : 0);
        } else if (strcmp(of.key, "t") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->ts = (uint32_t)(v > 0 ? (v < 4294967295LL ? v : 4294967295LL) : 0);
        } else if (strcmp(of.key, "F") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->fresh = v;
        } else if (strcmp(of.key, "o") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->mine = v;
        } else if (strcmp(of.key, "a") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->ack = (uint8_t)(v < 0 ? 0 : (v > 4 ? 4 : v));
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

/* Streamed body chunk frame: {"body":{"i":"<msg_id>","o":<off>,"d":"<chunk>","e":0|1}}. */
static bool rj_parse_body(rj_js *j, rj_frame *f)
{
    s_body_chunk[0] = '\0';
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "i") == 0) {
            if (!rj_string(j, f->msg_id, sizeof f->msg_id)) { return false; }
        } else if (strcmp(of.key, "o") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->chunk_off = (uint32_t)(v > 0 ? (v < (long long)DP_MSG_BODY_STREAM_MAX
                                                   ? v : (long long)DP_MSG_BODY_STREAM_MAX) : 0);
        } else if (strcmp(of.key, "d") == 0) {
            if (!rj_string(j, s_body_chunk, sizeof s_body_chunk)) { return false; }
        } else if (strcmp(of.key, "e") == 0) {
            int v;
            if (!rj_bool_or_num(j, &v)) { return false; }
            f->chunk_done = (uint8_t)(v != 0);
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

static bool rj_parse_ack(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "c") == 0) {
            if (!rj_string(j, f->c, sizeof f->c)) { return false; }
        } else if (strcmp(of.key, "i") == 0) {
            if (!rj_string(j, f->msg_id, sizeof f->msg_id)) { return false; }
        } else if (strcmp(of.key, "a") == 0) {
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->ack = (uint8_t)(v < 0 ? 0 : (v > 4 ? 4 : v));
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

static bool rj_parse_text(rj_js *j, char *out, size_t cap)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "t") == 0 || strcmp(of.key, "r") == 0) {
            if (!rj_string(j, out, cap)) { return false; }
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

static bool rj_parse_sent(rj_js *j, rj_frame *f)
{
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, j);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        if (strcmp(of.key, "c") == 0) {
            if (!rj_string(j, f->c, sizeof f->c)) { return false; }
        } else if (strcmp(of.key, "i") == 0) {
            if (!rj_string(j, f->msg_id, sizeof f->msg_id)) { return false; }
        } else if (strcmp(of.key, "ci") == 0) {
            if (!rj_string(j, f->ci, sizeof f->ci)) { return false; }
        } else if (strcmp(of.key, "a") == 0) {
            /* MSG-3/MSG-4: the ack level the server reported for the send.
             * Absent = 0 = "no ack info" — sync skips it, and the scale
             * only advances, so a stale level is inert. */
            long long v;
            if (!rj_number(j, &v)) { return false; }
            f->ack = (uint8_t)(v < 0 ? 0 : (v > 4 ? 4 : v));
        } else {
            if (!rj_skip_value(j, 1)) { return false; }
        }
    }
}

static bool rj_parse_nested(rj_js *j, int kind, rj_frame *f)
{
    if (!rj_eat_char(j, '{')) {
        return false;
    }
    if (kind == RR_RK_CHAT) {
        return rj_parse_chat(j, f);
    }
    if (kind == RR_RK_MSG) {
        return rj_parse_msg(j, f);
    }
    if (kind == RR_RK_ACK) {
        return rj_parse_ack(j, f);
    }
    if (kind == RR_RK_SENT) {
        return rj_parse_sent(j, f);
    }
    if (kind == RR_RK_GROUP) {
        return rj_parse_group(j, f);
    }
    if (kind == RR_RK_BODY) {
        return rj_parse_body(j, f);
    }
    /* status/err/reset: text */
    if (kind == RR_RK_STATUS || kind == RR_RK_ERR || kind == RR_RK_RESET) {
        return rj_parse_text(j, f->text, sizeof f->text);
    }
    /* hello: parse the "groups" names array (v1 renders none of it) */
    if (kind == RR_RK_HELLO) {
        return rj_parse_hello(j, f);
    }
    /* pres/media: ignore the whole object (v1 renders none of it) */
    rj_skip_ws(j);
    if (j->cur < j->end && *j->cur == '}') {
        j->cur++;
        return true;
    }
    for (;;) {
        char tmp[2];
        if (!rj_string(j, tmp, sizeof tmp)) {
            return false;
        }
        rj_skip_ws(j);
        if (!rj_eat_char(j, ':')) {
            return false;
        }
        if (!rj_skip_value(j, 1)) {
            return false;
        }
        rj_skip_ws(j);
        if (j->cur < j->end && *j->cur == ',') {
            j->cur++;
            continue;
        }
        if (j->cur < j->end && *j->cur == '}') {
            j->cur++;
            return true;
        }
        return false;
    }
}

static int rj_parse(const char *raw, size_t len, rj_frame *f)
{
    if (len > TR_RELAY_FRAME_CAP) {
        return -1;
    }
    rj_js j = { raw, raw + len };
    if (!rj_eat_char(&j, '{')) {
        return -1;
    }
    memset(f, 0, sizeof *f);
    rj_objf of = { true, "" };
    for (;;) {
        int r = rj_obj_next(&of, &j);
        if (r == 0) {
            break;
        }
        if (r < 0) {
            return -1;
        }
        if (strcmp(of.key, "s") == 0) {
            long long v;
            if (!rj_number(&j, &v)) {
                return -1;
            }
            if (v < 0 || v > 4294967295LL) {
                return -1;
            }
            f->s = (uint32_t)v;
        } else if (strcmp(of.key, "chat") == 0) {
            f->kind = RR_RK_CHAT;
            if (!rj_parse_nested(&j, RR_RK_CHAT, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "msg") == 0) {
            f->kind = RR_RK_MSG;
            if (!rj_parse_nested(&j, RR_RK_MSG, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "body") == 0) {
            f->kind = RR_RK_BODY;
            if (!rj_parse_nested(&j, RR_RK_BODY, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "ack") == 0) {
            f->kind = RR_RK_ACK;
            if (!rj_parse_nested(&j, RR_RK_ACK, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "status") == 0) {
            f->kind = RR_RK_STATUS;
            if (!rj_parse_nested(&j, RR_RK_STATUS, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "err") == 0) {
            f->kind = RR_RK_ERR;
            if (!rj_parse_nested(&j, RR_RK_ERR, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "hello") == 0) {
            f->kind = RR_RK_HELLO;
            if (!rj_parse_nested(&j, RR_RK_HELLO, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "reset") == 0) {
            f->kind = RR_RK_RESET;
            if (!rj_parse_nested(&j, RR_RK_RESET, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "pres") == 0) {
            f->kind = RR_RK_PRES;
            if (!rj_parse_nested(&j, RR_RK_PRES, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "media") == 0) {
            f->kind = RR_RK_MEDIA;
            if (!rj_parse_nested(&j, RR_RK_MEDIA, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "sent") == 0) {
            f->kind = RR_RK_SENT;
            if (!rj_parse_nested(&j, RR_RK_SENT, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "group") == 0) {
            f->kind = RR_RK_GROUP;
            if (!rj_parse_nested(&j, RR_RK_GROUP, f)) {
                return -1;
            }
        } else if (strcmp(of.key, "auth") == 0 ||
                   strcmp(of.key, "read") == 0 ||
                   strcmp(of.key, "v") == 0 ||
                   strcmp(of.key, "t") == 0 ||
                   strcmp(of.key, "u") == 0) {
            /* device-origin frames / other keys: irrelevant, skip */
            if (!rj_skip_value(&j, 1)) {
                return -1;
            }
        } else {
            if (!rj_skip_value(&j, 1)) {
                return -1;
            }
        }
    }
    rj_skip_ws(&j);
    if (j.cur != j.end) {
        return -1;   /* trailing garbage after the top-level object */
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Bounded JSON escape for the outbound (send) frame                  */
/* ---------------------------------------------------------------- */

static size_t rj_escape_into(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (cap <= 1) {
        if (cap) {
            out[0] = '\0';
        }
        return 0;
    }
    for (const char *p = in; *p; p++) {
        const char *rep;
        char hexa[7];
        size_t rep_len;
        switch (*p) {
        case '"':  rep = "\\\"";  rep_len = 2; break;
        case '\\': rep = "\\\\";  rep_len = 2; break;
        case '\n': rep = "\\n";   rep_len = 2; break;
        case '\r': rep = "\\r";   rep_len = 2; break;
        case '\t': rep = "\\t";   rep_len = 2; break;
        default:
            if ((unsigned char)*p < 0x20) {
                int m = snprintf(hexa, sizeof hexa, "\\u%04x", (unsigned char)*p);
                rep = hexa;
                rep_len = (m > 0) ? (size_t)m : 0;
            } else {
                if (n + 1 >= cap) {
                    continue;
                }
                out[n++] = *p;
                continue;
            }
            break;
        }
        for (size_t k = 0; k < rep_len; k++) {
            if (n + 1 < cap) {
                out[n++] = rep[k];
            }
        }
    }
    out[n] = '\0';
    return n;
}

/* ---------------------------------------------------------------- */
/* Public surface (feed / pump / note_drop / auth frame / commands)  */
/* ---------------------------------------------------------------- */

/* Build the auth frame with an explicit cursor:
 * {"auth":{"v":1,"k":"<token>","l":<cursor>}} — the single builder every
 * path uses (the WASM page, the desktop and the S3 paths), so the shape can
 * never drift. The WASM caller passes r_cursor; the socket paths pass a
 * fresh read of the cursor file. */
static const char *tr_relay_auth_frame_cursor(char *out, size_t cap,
                                              unsigned cursor)
{
    if (!out || cap < 8 || r_state == RR_ST_IDLE) {
        return NULL;
    }
    const char *pre = "{\"auth\":{\"v\":1,\"k\":\"";
    int pre_len = snprintf(out, cap, "%s", pre);
    size_t n = (pre_len < 0 || (size_t)pre_len >= cap) ? cap - 1 : (size_t)pre_len;
    const char *t = r_token;
    size_t tl = strlen(t);
    for (size_t i = 0; i < tl && n < cap - 1; i++) {
        out[n++] = t[i];
    }
    int tail_len = snprintf(out + n, cap - n, "\",\"l\":%u}}", cursor);
    (void)tail_len;
    if (n >= cap) {
        out[cap - 1] = '\0';
    }
    return out;
}

/* Build the auth frame: {"auth":{"v":1,"k":"<token>","l":<cursor>}} */
const char *tr_relay_auth_frame(char *out, size_t cap)
{
    return tr_relay_auth_frame_cursor(out, cap, r_cursor);
}

/* Build the next device->server command's frame WITHOUT consuming it.
 * Returns NULL when the ring is empty. Queued commands survive a dead
 * socket and a restart; only tr_stop() discards them. */
static const char *tr_relay_peek_command(char *out, size_t cap)
{
    if (!out || cap == 0 || r_cmd_n == 0) {
        return NULL;
    }
    const r_cmd_t *c = &r_cmd_q[r_cmd_head];
    size_t n = 0;
    if (c->kind == RR_CMD_SEND) {
        char esc[UI_MSG_BODY_LEN + 64];
        rj_escape_into(c->body, esc, sizeof esc);
        int w = snprintf(out, cap,
                         "{\"send\":{\"c\":\"%s\",\"t\":\"%s\",\"ci\":\"%s\"}}",
                         c->chat, esc, c->ci);
        n = (w < 0 || (size_t)w >= cap) ? cap - 1 : (size_t)w;
    } else if (c->kind == RR_CMD_GROUP) {
        int w = snprintf(out, cap,
                         "{\"group_set\":{\"c\":\"%s\",\"gm\":%u}}",
                         c->chat, (unsigned)c->gm);
        n = (w < 0 || (size_t)w >= cap) ? cap - 1 : (size_t)w;
    } else {
        int w = snprintf(out, cap, "{\"read\":{\"c\":\"%s\"}}",
                         c->chat);
        n = (w < 0 || (size_t)w >= cap) ? cap - 1 : (size_t)w;
    }
    if (n >= cap) {
        out[cap - 1] = '\0';
    }
    return out;
}

/* Drop the currently-peeked command (FIFO head). */
static void tr_relay_commit_command(void)
{
    r_cmd_head = (r_cmd_head + 1) % (int)TR_RELAY_CMD_MAX;
    r_cmd_n--;
}

/* Pull the next device->server command ({"send":...} or {"read":...}).
 * Pops one entry (FIFO) — returns NULL when the ring is empty. Queued
 * commands survive a dead socket and a restart; only tr_stop() discards. */
const char *tr_relay_take_command(char *out, size_t cap)
{
    const char *c = tr_relay_peek_command(out, cap);
    if (c == NULL) {
        return NULL;
    }
    tr_relay_commit_command();
    return out;
}

/* The event copies below are intentional bounded copies: every destination
 * is sized for its field, and a longer wire value is truncated by design
 * (the store enforces its own ceilings downstream, and the FULL body rides
 * through ev->body — Eli #1.5). GCC's format-truncation diagnostic is right
 * about the widths and wrong about the intent; it only fires now that frame
 * and event live in BSS scratch, which changes its bound analysis. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"

/* Feed one server->device frame. Returns 0 on success (including
 * pres/media/hello which carry no event), -1 on malformed frames. */
int tr_relay_feed(const char *frame, size_t len)
{
    if (!frame || len == 0) {
        return -1;
    }
    if (len > TR_RELAY_FRAME_CAP) {
        r_ignored++;
        return -1;
    }
    rj_frame *f = &s_frame;   /* single-consumer scratch — see s_frame */
    if (rj_parse(frame, len, f) != 0) {
        r_ignored++;
        return -1;
    }

    if (f->kind == RR_RK_HELLO) {
        /* Successful auth — cursor unchanged; the connection is up. */
        if (r_state == RR_ST_IDLE) {
            return 0;   /* never started — a stray hello must not light up */
        }
        r_state = RR_ST_LIVE;
        r_backoff_ms = TR_RELAY_BACKOFF_MS;
        r_set_status("relay: live");
        /* Seed the group names table so the device knows what the masks
         * mean. Only a frame that CARRIES a names array re-seeds; a
         * nameless hello leaves the table alone. */
        if (f->groups_seen) {
            const char *names[MODEL_GROUPS_MAX];
            for (int i = 0; i < f->n_groups; i++) {
                names[i] = f->groups[i][0] ? f->groups[i] : NULL;
            }
            model_groups_seed_names(names, f->n_groups);
        }
        return 0;
    }
    if (f->kind == RR_RK_PRES || f->kind == RR_RK_MEDIA) {
        /* Logged once at most; never leaves the queue. */
        if (f->kind == RR_RK_PRES && !r_pres_logged) {
            (void)fprintf(stderr, "[relay] pres frames ignored in v1\n");
            r_pres_logged = true;
        } else if (f->kind == RR_RK_MEDIA && !r_media_logged) {
            (void)fprintf(stderr, "[relay] media frames ignored in v1\n");
            r_media_logged = true;
        }
        r_ignored++;
        return 0;
    }
    if (f->kind == RR_RK_OTHER) {
        r_ignored++;
        return 0;
    }
    /* Anything else: it must be a live connection to apply frames to. */
    if (r_state != RR_ST_LIVE) {
        return 0;   /* not live yet — drop without applying, keep state */
    }
    /* B7: a server-restart reset frame has a fresh low `s` (e.g. s=1) while
     * r_cursor may still be high from the prior session; never drop RESET on
     * f->s <= r_cursor, and reset r_cursor to f->s when applied. */
    if (f->kind != RR_RK_RESET && f->s <= r_cursor) {
        return 0;   /* stale frame — drop, keep the cursor where it is */
    }

    bool applied = true;
    switch (f->kind) {
    case RR_RK_CHAT: {
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_CHAT;
        ev->gm = -1;
        snprintf(ev->chat_id, sizeof ev->chat_id, "%s", f->c);
        snprintf(ev->name, sizeof ev->name, "%s", f->n);
        snprintf(ev->last, sizeof ev->last, "%s", f->last);
        snprintf(ev->time, sizeof ev->time, "%s", f->time);
        ev->unread = f->unread;
        ev->mine = f->last_mine != 0;
        ev->family = f->family != 0;
        ev->favorite = f->favorite != 0;
        ev->group = f->group != 0;
        ev->sms = f->sms != 0;
        /* The mask: present only when the frame carried "gm"; unset (-1)
         * leaves sync to apply nothing. */
        ev->gm = f->gm_set ? (int8_t)f->gm : -1;
        /* M32: a relay chat frame never carries a mute field — mark mute
         * ABSENT (-1) so sync does not let this frame wipe a local mute
         * (NOTIF-6); the journal resolves it from the model. */
        ev->muted = -1;
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_GROUP: {
        /* The server's group confirmation: the authoritative membership
         * mask for one chat. Emitted as a mask-only CHAT event — the row is
         * untouched (sync applies the mask without creating or rewriting a
         * row). A frame that arrived without "gm" carries no mask; it is
         * dropped rather than mis-read as a clear. */
        if (!f->gm_set) {
            break;
        }
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_CHAT;
        ev->muted = -1;   /* M32: mask-only event carries no mute */
        snprintf(ev->chat_id, sizeof ev->chat_id, "%s", f->c);
        ev->gm = (int8_t)f->gm;
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_MSG: {
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_MESSAGE;
        ev->gm = -1;
        snprintf(ev->chat_id, sizeof ev->chat_id, "%s", f->c);
        snprintf(ev->msg_id, sizeof ev->msg_id, "%s", f->msg_id);
        snprintf(ev->name, sizeof ev->name, "%s", f->n);
        snprintf(ev->from, sizeof ev->from, "%s", f->from);
        snprintf(ev->body, sizeof ev->body, "%s", f->body);
        ev->body_len = f->body_len;
        ev->ts = f->ts;
        ev->fresh = f->fresh != 0;
        ev->mine = f->mine != 0;
        ev->ack = f->ack;
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_BODY: {
        /* Streamed full-body chunk: write straight to SD without touching r_q. */
        if (f->msg_id[0]) {
            (void)msg_store_stream_body_chunk(f->msg_id, f->chunk_off,
                                              s_body_chunk, strlen(s_body_chunk),
                                              f->chunk_done != 0);
        }
        applied = true;
        break;
    }
    case RR_RK_ACK: {
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_ACK;
        ev->gm = -1;
        snprintf(ev->chat_id, sizeof ev->chat_id, "%s", f->c);
        snprintf(ev->msg_id, sizeof ev->msg_id, "%s", f->msg_id);
        ev->ack = f->ack;
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_SENT: {
        /* The server echoed our client id back. msg_id carries the local
         * id we gave the send ("relay-<seq>"); server_id is the WAHA id.
         * f->ack carries the server's ack level for the send when the relay
         * included it ("a"), so sync can leave PENDING on the echo itself. */
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_SENT_ID;
        ev->gm = -1;
        snprintf(ev->chat_id, sizeof ev->chat_id, "%s", f->c);
        snprintf(ev->msg_id, sizeof ev->msg_id, "%s", f->ci);
        snprintf(ev->server_id, sizeof ev->server_id, "%s", f->msg_id);
        ev->ack = f->ack;
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_RESET: {
        /* A gap in the replay buffer: the snapshot that follows is
         * authoritative. sync.c clears the seen ring on TR_EV_RESET. */
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_RESET;
        ev->gm = -1;
        snprintf(ev->status, sizeof ev->status, "%s", f->text);
        applied = r_q_push(ev);
        break;
    }
    case RR_RK_STATUS: {
        r_set_status(f->text);
        r_push_status(f->text);
        break;
    }
    case RR_RK_ERR: {
        tr_event_t *ev = &s_ev;   /* scratch — see s_ev */
        memset(ev, 0, sizeof *ev);
        ev->kind = TR_EV_ERROR;
        ev->gm = -1;
        snprintf(ev->status, sizeof ev->status, "%s", f->text);
        applied = r_q_push(ev);
        r_set_status(f->text);
        break;
    }
    default:
        return 0;   /* hello handled above; nothing else is valid */
    }

    /* B7: only advance cursor when the frame was actually accepted into r_q. */
    if (applied) {
        r_cursor = f->s;
    }
    return 0;
}

#pragma GCC diagnostic pop

/* Reconnect timer advance. Emits the connecting status exactly once per
 * transition. M26(c): the pump no longer writes the cursor file — it only
 * publishes the cursor for the Core-0 worker (tr_relay_worker_step). */
void tr_relay_pump(uint32_t now_ms)
{
    r_cursor_publish();
    if (r_state == RR_ST_IDLE) {
        return;
    }
    if (r_state == RR_ST_RECONNECTING && now_ms >= r_deadline) {
        r_state = RR_ST_CONNECTING;
        r_set_status("relay: connecting");
        r_push_status("relay: connecting");
    }
}

/* M26(c)/(a): the relay's persistence step — the Core-0 io worker
 * (kernel/dp_workers.c) and the WASM inline pump call this; the UI thread
 * never writes the cursor or the send-seq high-water from the pump. The
 * cursor write keeps the old 1 Hz throttle (first write unthrottled); the
 * seq write goes whenever dirty (sends are rare; the flag coalesces a
 * burst into one write per pass). */
void tr_relay_worker_step(uint32_t now_ms)
{
    /* N15: acquire/release handoff + clear dirty BEFORE write so concurrent
     * UI bumps are never lost; re-dirty on storage write failure. */
    if (atomic_load_explicit(&r_cursor_dirty, memory_order_acquire)) {
        uint32_t last = atomic_load_explicit(&r_cursor_flush_ms,
                                             memory_order_relaxed);
        if (last == 0 || now_ms - last >= 1000u) {
            if (atomic_exchange_explicit(&r_cursor_dirty, false,
                                         memory_order_acq_rel)) {
                uint32_t val = atomic_load_explicit(&r_cursor_pending,
                                                    memory_order_relaxed);
                if (r_cursor_write_value(val)) {
                    atomic_store_explicit(&r_cursor_flush_ms, now_ms,
                                          memory_order_relaxed);
                } else {
                    atomic_store_explicit(&r_cursor_dirty, true,
                                          memory_order_release);
                }
            }
        }
    }
    if (atomic_exchange_explicit(&r_sendseq_dirty, false,
                                 memory_order_acq_rel)) {
        uint32_t s = atomic_load_explicit(&r_sendseq_pending,
                                          memory_order_relaxed);
        if (!r_sendseq_write_value(s)) {
            atomic_store_explicit(&r_sendseq_dirty, true,
                                  memory_order_release);
        }
    }
}

/* A server drop (the JS adapter calls this when the WS closes). */
void tr_relay_note_drop(uint32_t now_ms)
{
    if (r_state == RR_ST_IDLE) {
        return;
    }
    r_state = RR_ST_RECONNECTING;
    r_deadline = now_ms + r_backoff_ms;
    if (r_backoff_ms < TR_RELAY_BACKOFF_CAP) {
        r_backoff_ms *= 2;
        if (r_backoff_ms > TR_RELAY_BACKOFF_CAP) {
            r_backoff_ms = TR_RELAY_BACKOFF_CAP;
        }
    }
    r_set_status("relay: offline");
    r_push_status("relay: offline");
}

/* ---------------------------------------------------------------- */
/* The tr_ops_t                                                      */
/* ---------------------------------------------------------------- */

static void r_start(const tr_config_t *cfg)
{
    r_head = r_tail = r_n = 0;
    r_backoff_ms = TR_RELAY_BACKOFF_MS;
    r_deadline = 0;
    r_state = RR_ST_CONNECTING;
    r_pres_logged = r_media_logged = false;
    r_ignored = 0;
    /* M26(a): the send-seq high-water is loaded from the persisted file —
     * r_stop clears the in-process counter after writing it, so a fresh
     * incarnation resumes past every id the store may still hold as
     * PENDING/FAILED. max() guards a start that follows an unflushed run.
     * The residual window (unclean power loss between the last flush and
     * the next send) is bounded by the worker's dirty-flag flush. */
    {
        uint32_t persisted = r_sendseq_read();
        if (persisted > r_send_seq) {
            r_send_seq = persisted;
        }
        atomic_store_explicit(&r_sendseq_pending, r_send_seq, memory_order_relaxed);
        atomic_store_explicit(&r_sendseq_dirty, false, memory_order_relaxed);
    }
    r_url[0] = '\0';
    r_token[0] = '\0';
    r_status[0] = '\0';
    r_auth_sent = false;
    /* Resume from the persisted cursor; a missing/corrupt file starts at 0. */
    r_cursor_load();
    atomic_store_explicit(&r_cursor_flushed_pub, r_cursor, memory_order_relaxed);
    atomic_store_explicit(&r_cursor_dirty, false, memory_order_relaxed);
    atomic_store_explicit(&r_cursor_flush_ms, 0, memory_order_relaxed);
    if (cfg) {
        if (cfg->url) {
            snprintf(r_url, sizeof r_url, "%s", cfg->url);
        }
        if (cfg->api_key) {
            snprintf(r_token, sizeof r_token, "%s", cfg->api_key);
        }
    }
    if (r_token[0] == '\0' || r_url[0] == '\0') {
        /* The relay needs a token (§4) and a URL; without them there is
         * nothing to do. Report it honestly through the status bar. */
        r_state = RR_ST_IDLE;
        r_set_status("relay: misconfigured");
        return;
    }
    r_set_status("relay: connecting");
    r_push_status("relay: connecting");
}

static void r_stop(void)
{
    /* Persist the cursor AND the send-seq high-water before tearing down;
     * they are the resume points for the next start. Commands are discarded
     * only here. (Teardown is the one place the UI thread may still pay a
     * synchronous write — it is not a frame.) */
    r_cursor_write_value(r_cursor);
    atomic_store_explicit(&r_cursor_dirty, false, memory_order_relaxed);
    r_sendseq_write_value(r_send_seq);
    atomic_store_explicit(&r_sendseq_dirty, false, memory_order_relaxed);
    /* The high-water now lives in the file; clear the in-process counter so
     * the next r_start reloads it from durable state instead of inheriting
     * this incarnation's value (M26(a)). r_start re-reads the file, so a
     * reboot still resumes past every id this process ever issued. */
    r_send_seq = 0;
    atomic_store_explicit(&r_sendseq_pending, 0, memory_order_relaxed);
    r_head = r_tail = r_n = 0;
    r_state = RR_ST_IDLE;
    r_cmd_head = r_cmd_tail = r_cmd_n = 0;
    r_cursor = 0;
    atomic_store_explicit(&r_cursor_flushed_pub, 0, memory_order_relaxed);
    atomic_store_explicit(&r_cursor_flush_ms, 0, memory_order_relaxed);
    r_deadline = 0;
    r_auth_sent = false;
    r_set_status("relay: stopped");
}

static int r_poll(tr_event_t *out, int max)
{
    int got = 0;
    while (got < max && r_n > 0) {
        *out = r_q[r_head];
        r_head = (r_head + 1) % (int)TR_RELAY_Q_MAX;
        r_n--;
        got++;
        out++;
    }
    return got;
}

/* F5c's burst gate: the shared queue's honest depth (all three relay
 * variants drain the same r_q). */
static int r_depth(void)
{
    return r_n;
}

static int r_send(const char *chat_id, const char *text,
                      char *out_id, size_t n)
{
    if (!chat_id || !chat_id[0] || !text || !text[0]) {
        return -1;
    }
    if (r_state == RR_ST_IDLE) {
        return -1;   /* transport not up — refusal is honest, no id */
    }
    if (r_cmd_n >= (int)TR_RELAY_CMD_MAX) {
        return -1;   /* the ring is full — refuse loudly, never drop silently */
    }
    char id[TR_MSG_ID_LEN];
    snprintf(id, sizeof id, "relay-%u", ++r_send_seq);
    /* M26(a): hand the new high-water to the worker — the UI thread never
     * blocks on this write; r_stop and tr_relay_worker_step persist it. */
    atomic_store_explicit(&r_sendseq_pending, r_send_seq, memory_order_relaxed);
    atomic_store_explicit(&r_sendseq_dirty, true, memory_order_release);
    r_cmd_t *c = &r_cmd_q[r_cmd_tail];
    c->kind = RR_CMD_SEND;
    snprintf(c->chat, sizeof c->chat, "%s", chat_id);
    snprintf(c->body, sizeof c->body, "%s", text);
    snprintf(c->ci, sizeof c->ci, "%s", id);
    r_cmd_tail = (r_cmd_tail + 1) % (int)TR_RELAY_CMD_MAX;
    r_cmd_n++;
    if (out_id && n) {
        snprintf(out_id, n, "%s", id);
    }
    return 0;
}

static int r_mark_read(const char *chat_id)
{
    if (!chat_id || !chat_id[0]) {
        return -1;
    }
    if (r_state == RR_ST_IDLE) {
        return -1;
    }
    if (r_cmd_n >= (int)TR_RELAY_CMD_MAX) {
        return -1;   /* ring full — refuse loudly, never drop silently */
    }
    r_cmd_t *c = &r_cmd_q[r_cmd_tail];
    c->kind = RR_CMD_READ;
    snprintf(c->chat, sizeof c->chat, "%s", chat_id);
    c->body[0] = '\0';
    c->ci[0] = '\0';
    r_cmd_tail = (r_cmd_tail + 1) % (int)TR_RELAY_CMD_MAX;
    r_cmd_n++;
    return 0;
}

static int r_group_set(const char *chat_id, uint8_t mask)
{
    if (!chat_id || !chat_id[0]) {
        return -1;
    }
    if (r_state == RR_ST_IDLE) {
        return -1;
    }
    if (r_cmd_n >= (int)TR_RELAY_CMD_MAX) {
        return -1;
    }
    r_cmd_t *c = &r_cmd_q[r_cmd_tail];
    c->kind = RR_CMD_GROUP;
    snprintf(c->chat, sizeof c->chat, "%s", chat_id);
    c->body[0] = '\0';
    c->ci[0] = '\0';
    c->gm = (uint8_t)(mask & 0x3F);
    r_cmd_tail = (r_cmd_tail + 1) % (int)TR_RELAY_CMD_MAX;
    r_cmd_n++;
    return 0;
}

static const char *r_status_fn(void)
{
    return r_status;
}

const tr_ops_t tr_relay_ops = {
    .name      = "relay",
    .start     = r_start,
    .stop      = r_stop,
    .poll      = r_poll,
    .depth     = r_depth,
    .send      = r_send,
    .mark_read = r_mark_read,
    .status    = r_status_fn,
    .group_set = r_group_set,
};

/* ---------------------------------------------------------------- */
/* Unified socket driver — Desktop (POSIX) AND ESP32-S3 over hal_ws. */
/*                                                                   */
/* Stage 0: one driver for both targets (deleted duplicate r_esp_*). */
/* The only platform difference is r_ws_now_ms(). All large scratch  */
/* buffers live in static DP_BIG_BSS (never on the stack).           */
/* ---------------------------------------------------------------- */
#if !defined(__EMSCRIPTEN__)

#if defined(ESP_PLATFORM)
#include "esp_timer.h"
static uint32_t r_ws_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}
#else
static uint32_t r_ws_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000u));
}
#endif

/* Static RX/TX scratch for the socket layer (never on the stack; PSRAM on S3). */
DP_BIG_BSS static char r_ws_rx[TR_RELAY_FRAME_CAP + 1u];
DP_BIG_BSS static char r_ws_cmd[TR_RELAY_FRAME_CAP];
DP_BIG_BSS static char r_ws_aframe[192];

#define R_WS_KEEPALIVE_MS 20000u
static uint32_t r_ws_last_out_ms = 0;   /* 0 = nothing sent yet */

static void r_ws_start(const tr_config_t *cfg)
{
    r_start(cfg);
    r_ws_last_out_ms = 0;
    if (r_state == RR_ST_CONNECTING) {
        (void)hal_ws_connect(r_url);
    }
}

static void r_ws_stop(void)
{
    hal_ws_close();
    r_ws_last_out_ms = 0;
    r_stop();
}

static int r_ws_poll(tr_event_t *out, int max)
{
    if (r_state == RR_ST_IDLE) {
        return 0;
    }
    uint32_t now = r_ws_now_ms();

    /* Auth edge bookkeeping: reset whenever socket is not OPEN (§4). */
    if (hal_ws_state() != HAL_WS_OPEN) {
        r_auth_sent = false;
    }

    /* Note a socket drop honestly BEFORE the pump. */
    if (r_state == RR_ST_LIVE || r_state == RR_ST_CONNECTING) {
        hal_ws_state_t st = hal_ws_state();
        if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
            tr_relay_note_drop(now);
        }
    }

    /* Backoff bookkeeping; emits the connecting status once per retry. */
    tr_relay_pump(now);

    /* (Re)initiate the socket if relay is CONNECTING but HAL is not. */
    if (r_state == RR_ST_CONNECTING) {
        hal_ws_state_t st = hal_ws_state();
        if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
            if (r_url[0] != '\0') {
                (void)hal_ws_connect(r_url);
            }
        }
    }

    /* Send auth frame once per OPEN edge (§4). */
    if (hal_ws_state() == HAL_WS_OPEN && !r_auth_sent) {
        const char *af = tr_relay_auth_frame_cursor(r_ws_aframe,
                                                    sizeof r_ws_aframe,
                                                    r_cursor_read());
        if (af != NULL && hal_ws_send_text(af, strlen(af)) >= 0) {
            r_auth_sent = true;
            r_ws_last_out_ms = now;
        }
    }

    /* Keepalive: ping the link after 20 s of no outbound traffic. */
    if (hal_ws_state() == HAL_WS_OPEN &&
        (r_ws_last_out_ms == 0 ||
         now - r_ws_last_out_ms >= R_WS_KEEPALIVE_MS)) {
        (void)hal_ws_send_ping();
        r_ws_last_out_ms = now;
    }

    /* Drain inbound frames. */
    for (;;) {
        int out_len = 0;
        int rc = hal_ws_poll_frame(r_ws_rx, sizeof r_ws_rx, &out_len);
        if (rc > 0) {
            (void)tr_relay_feed(r_ws_rx, (size_t)out_len);
            continue;
        }
        break;
    }

    /* Flush queued device->server commands ONLY once LIVE (M26(b)). */
    if (r_state == RR_ST_LIVE) {
        for (;;) {
            const char *c = tr_relay_peek_command(r_ws_cmd, sizeof r_ws_cmd);
            if (c == NULL) {
                break;
            }
            if (hal_ws_send_text(c, strlen(c)) < 0) {
                break;   /* keep the command queued */
            }
            r_ws_last_out_ms = now;
            tr_relay_commit_command();
        }
    }

    return r_poll(out, max);
}
#define r_host_poll r_ws_poll

static int r_ws_send(const char *chat_id, const char *text,
                     char *out_id, size_t n)
{
    return r_send(chat_id, text, out_id, n);
}

static int r_ws_mark_read(const char *chat_id)
{
    return r_mark_read(chat_id);
}

static int r_ws_group_set(const char *chat_id, uint8_t mask)
{
    return r_group_set(chat_id, mask);
}

static const char *r_ws_status(void)
{
    return r_status_fn();
}

const tr_ops_t tr_relay_host_ops = {
    .name      = "relay",
    .start     = r_ws_start,
    .stop      = r_ws_stop,
    .poll      = r_ws_poll,
    .depth     = r_depth,
    .send      = r_ws_send,
    .mark_read = r_ws_mark_read,
    .status    = r_ws_status,
    .group_set = r_ws_group_set,
};

#if defined(ESP_PLATFORM)
const tr_ops_t tr_relay_esp_ops = {
    .name      = "relay",
    .start     = r_ws_start,
    .stop      = r_ws_stop,
    .poll      = r_ws_poll,
    .depth     = r_depth,
    .send      = r_ws_send,
    .mark_read = r_ws_mark_read,
    .status    = r_ws_status,
    .group_set = r_ws_group_set,
};
#endif

#endif
