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
#include <stdio.h>
#include <string.h>

#include "model/transport.h"
#include "model/chat_groups.h"
#include "hal/hal_ws.h"
#include "hal/hal_storage.h"

#if !defined(__EMSCRIPTEN__) && !defined(ESP_PLATFORM)
#include <time.h>
#endif

/* ---------------------------------------------------------------- */
/* Bounded state                                                     */
/* ---------------------------------------------------------------- */

#define TR_RELAY_Q_MAX        256u   /* events queued between pumps     */
#define TR_RELAY_FRAME_CAP    4096u  /* max bytes accepted per frame    */
#define TR_RELAY_BACKOFF_MS   1000u  /* first reconnect wait            */
#define TR_RELAY_BACKOFF_CAP  30000u /* hard cap (§10)                  */
#define TR_RELAY_TOKEN_MAX    64u    /* hex token (64 chars + NUL)      */
#define TR_RELAY_CMD_MAX      16u    /* outbound command ring slots     */
#define TR_RELAY_CURSOR_FILE    "relay_cursor.bin"  /* the cursor file, USER tier */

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

static tr_event_t r_q[TR_RELAY_Q_MAX];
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

/* Cursor persistence state. r_cursor_flushed is the value last written to
 * the cursor file; r_cursor_flush_ms is the last time it was written. */
static uint32_t r_cursor_flushed = 0;
static uint32_t r_cursor_flush_ms = 0;

/* ---------------------------------------------------------------- */
/* Event queue (mirrors transport_fixture.c — never blocks the UI)   */
/* ---------------------------------------------------------------- */

static void r_q_push(const tr_event_t *ev)
{
    if (r_n >= (int)TR_RELAY_Q_MAX) {
        return;   /* over-capacity: drop newest; the store keeps its state */
    }
    r_q[r_tail] = *ev;
    r_tail = (r_tail + 1) % (int)TR_RELAY_Q_MAX;
    r_n++;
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
    snprintf(r_status, sizeof r_status, "%s", text);
}

/* ------------------------------------------------------------------ */
/* Cursor persistence (relay_cursor.bin, 8-byte little-endian u64)    */
/* ------------------------------------------------------------------ */

/* Write the current cursor to storage. Errors are swallowed on purpose:
 * a cursor file that cannot be written is no worse than one that did not
 * exist (the auth frame carries l: 0), and nothing on the wire may depend
 * on flash succeeding. */
static void r_cursor_flush(void)
{
    uint8_t buf[8];
    uint64_t v = (uint64_t)r_cursor;
    for (int i = 0; i < 8; i++) {
        buf[i] = (uint8_t)(v >> (8 * i));
    }
    (void)hal_storage_write_file(HAL_STORAGE_USER, TR_RELAY_CURSOR_FILE, buf, sizeof buf);
    r_cursor_flushed = r_cursor;
}

/* Flush the cursor when it advanced and the last flush was >= 1 s ago
 * (or never happened). Batched so a burst of frames does not hammer the
 * flash tier. Called from the pump; stop() forces a write. */
static void r_cursor_maybe_flush(uint32_t now_ms)
{
    if (r_cursor == r_cursor_flushed) {
        return;
    }
    if (r_cursor_flush_ms != 0 &&
        now_ms - r_cursor_flush_ms < 1000u) {
        return;
    }
    r_cursor_flush();
    r_cursor_flush_ms = now_ms;
}

/* Load the persisted cursor. Missing/corrupt file -> 0 (start from scratch). */
static void r_cursor_load(void)
{
    uint8_t buf[8];
    size_t out_len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, TR_RELAY_CURSOR_FILE,
                              buf, sizeof buf, &out_len) != 0 ||
        out_len != sizeof buf) {
        r_cursor = 0;
        return;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)buf[i] << (8 * i);
    }
    r_cursor = (v > 4294967295ull) ? 4294967295u : (uint32_t)v;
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
                ch = (cp < 0x7F) ? (int)cp : '?';
                break;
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

/* Build the auth frame: {"auth":{"v":1,"k":"<token>","l":<cursor>}} */
const char *tr_relay_auth_frame(char *out, size_t cap)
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
    int tail_len = snprintf(out + n, cap - n, "\",\"l\":%u}}",
                            (unsigned)r_cursor);
    (void)tail_len;
    if (n >= cap) {
        out[cap - 1] = '\0';
    }
    return out;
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
    rj_frame f;
    if (rj_parse(frame, len, &f) != 0) {
        r_ignored++;
        return -1;
    }

    if (f.kind == RR_RK_HELLO) {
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
        if (f.groups_seen) {
            const char *names[MODEL_GROUPS_MAX];
            for (int i = 0; i < f.n_groups; i++) {
                names[i] = f.groups[i][0] ? f.groups[i] : NULL;
            }
            model_groups_seed_names(names, f.n_groups);
        }
        return 0;
    }
    if (f.kind == RR_RK_PRES || f.kind == RR_RK_MEDIA) {
        /* Logged once at most; never leaves the queue. */
        if (f.kind == RR_RK_PRES && !r_pres_logged) {
            (void)fprintf(stderr, "[relay] pres frames ignored in v1\n");
            r_pres_logged = true;
        } else if (f.kind == RR_RK_MEDIA && !r_media_logged) {
            (void)fprintf(stderr, "[relay] media frames ignored in v1\n");
            r_media_logged = true;
        }
        r_ignored++;
        return 0;
    }
    if (f.kind == RR_RK_OTHER) {
        r_ignored++;
        return 0;
    }
    /* Anything else: it must be a live connection to apply frames to. */
    if (r_state != RR_ST_LIVE) {
        return 0;   /* not live yet — drop without applying, keep state */
    }
    if (f.s <= r_cursor) {
        return 0;   /* stale frame — drop, keep the cursor where it is */
    }

    switch (f.kind) {
    case RR_RK_CHAT: {
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_CHAT;
        ev.gm = -1;
        snprintf(ev.chat_id, sizeof ev.chat_id, "%s", f.c);
        snprintf(ev.name, sizeof ev.name, "%s", f.n);
        snprintf(ev.last, sizeof ev.last, "%s", f.last);
        snprintf(ev.time, sizeof ev.time, "%s", f.time);
        ev.unread = f.unread;
        ev.mine = f.last_mine != 0;
        ev.family = f.family != 0;
        ev.favorite = f.favorite != 0;
        ev.group = f.group != 0;
        ev.sms = f.sms != 0;
        /* The mask: present only when the frame carried "gm"; unset (-1)
         * leaves sync to apply nothing. */
        ev.gm = f.gm_set ? (int8_t)f.gm : -1;
        r_q_push(&ev);
        break;
    }
    case RR_RK_GROUP: {
        /* The server's group confirmation: the authoritative membership
         * mask for one chat. Emitted as a mask-only CHAT event — the row is
         * untouched (sync applies the mask without creating or rewriting a
         * row). A frame that arrived without "gm" carries no mask; it is
         * dropped rather than mis-read as a clear. */
        if (!f.gm_set) {
            break;
        }
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_CHAT;
        snprintf(ev.chat_id, sizeof ev.chat_id, "%s", f.c);
        ev.gm = (int8_t)f.gm;
        r_q_push(&ev);
        break;
    }
    case RR_RK_MSG: {
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_MESSAGE;
        ev.gm = -1;
        snprintf(ev.chat_id, sizeof ev.chat_id, "%s", f.c);
        snprintf(ev.msg_id, sizeof ev.msg_id, "%s", f.msg_id);
        snprintf(ev.name, sizeof ev.name, "%s", f.n);
        snprintf(ev.from, sizeof ev.from, "%s", f.from);
        snprintf(ev.body, sizeof ev.body, "%s", f.body);
        ev.ts = f.ts;
        ev.fresh = f.fresh != 0;
        ev.mine = f.mine != 0;
        ev.ack = f.ack;
        r_q_push(&ev);
        break;
    }
    case RR_RK_ACK: {
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_ACK;
        ev.gm = -1;
        snprintf(ev.chat_id, sizeof ev.chat_id, "%s", f.c);
        snprintf(ev.msg_id, sizeof ev.msg_id, "%s", f.msg_id);
        ev.ack = f.ack;
        r_q_push(&ev);
        break;
    }
    case RR_RK_SENT: {
        /* The server echoed our client id back. msg_id carries the local
         * id we gave the send ("relay-<seq>"); server_id is the WAHA id. */
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_SENT_ID;
        ev.gm = -1;
        snprintf(ev.chat_id, sizeof ev.chat_id, "%s", f.c);
        snprintf(ev.msg_id, sizeof ev.msg_id, "%s", f.ci);
        snprintf(ev.server_id, sizeof ev.server_id, "%s", f.msg_id);
        r_q_push(&ev);
        break;
    }
    case RR_RK_RESET: {
        /* A gap in the replay buffer: the snapshot that follows is
         * authoritative. sync.c clears the seen ring on TR_EV_RESET. */
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_RESET;
        ev.gm = -1;
        snprintf(ev.status, sizeof ev.status, "%s", f.text);
        r_q_push(&ev);
        break;
    }
    case RR_RK_STATUS: {
        r_set_status(f.text);
        r_push_status(f.text);
        break;
    }
    case RR_RK_ERR: {
        tr_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_ERROR;
        ev.gm = -1;
        snprintf(ev.status, sizeof ev.status, "%s", f.text);
        r_q_push(&ev);
        r_set_status(f.text);
        break;
    }
    default:
        return 0;   /* hello handled above; nothing else is valid */
    }

    r_cursor = f.s;
    return 0;
}

/* Reconnect timer advance. Emits the connecting status exactly once per
 * transition. */
void tr_relay_pump(uint32_t now_ms)
{
    r_cursor_maybe_flush(now_ms);
    if (r_state == RR_ST_IDLE) {
        return;
    }
    if (r_state == RR_ST_RECONNECTING && now_ms >= r_deadline) {
        r_state = RR_ST_CONNECTING;
        r_set_status("relay: connecting");
        r_push_status("relay: connecting");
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
    r_send_seq = 0;
    r_url[0] = '\0';
    r_token[0] = '\0';
    r_status[0] = '\0';
    /* Resume from the persisted cursor; a missing/corrupt file starts at 0. */
    r_cursor_load();
    r_cursor_flushed = r_cursor;
    r_cursor_flush_ms = 0;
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
    /* Persist the cursor before tearing down; it is the resume point for
     * the next start. Commands are discarded only here. */
    r_cursor_flush();
    r_head = r_tail = r_n = 0;
    r_state = RR_ST_IDLE;
    r_cmd_head = r_cmd_tail = r_cmd_n = 0;
    r_cursor = 0;
    r_cursor_flushed = 0;
    r_cursor_flush_ms = 0;
    r_deadline = 0;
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
    .send      = r_send,
    .mark_read = r_mark_read,
    .status    = r_status_fn,
    .group_set = r_group_set,
};

/* ---------------------------------------------------------------- */
/* Desktop — the host path, driven over hal/hal_ws.h (POSIX backend). */
/*                                                                   */
/* The pure logic above stays unchanged and is shared with the tests  */
/* and the WASM feed seam; these ops add the socket on top of it:     */
/*                                                                   */
/*   r_host_start  -> r_start() (reset + misconfigured check), then  */
/*                    hal_ws_connect() (real TCP handshake).         */
/*   r_host_poll   -> drives the HAL (advances CONNECTING, drains    */
/*                    inbound frames, flushes outbound commands).    */
/*   r_host_stop   -> hal_ws_close() + r_stop().                     */
/*   send / mark_read reuse r_send / r_mark_read untouched.           */
/*                                                                   */
/* Host-only: the WASM build keeps the page-driven feed seam (the    */
/* WebSocket lives in the browser) and the ESP32-S3 build wires no    */
/* transport yet, so this block is compiled only for the desktop.    */
/* ---------------------------------------------------------------- */
#if !defined(__EMSCRIPTEN__) && !defined(ESP_PLATFORM)

/* Monotonic milliseconds (the same CLOCK_MONOTONIC the host UI thread
 * uses for its clock source). */
static uint32_t r_host_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000u));
}

/* Static RX scratch for the socket layer (never on the stack). */
static char r_host_rx[TR_RELAY_FRAME_CAP + 1u];

static void r_host_start(const tr_config_t *cfg)
{
    r_start(cfg);
    if (r_state == RR_ST_CONNECTING) {
        (void)hal_ws_connect(r_url);
    }
}

static void r_host_stop(void)
{
    hal_ws_close();
    r_stop();
}

static int r_host_poll(tr_event_t *out, int max)
{
    if (r_state == RR_ST_IDLE) {
        return 0;
    }
    uint32_t now = r_host_now_ms();

    /* Note a socket drop honestly BEFORE the pump: a closed/errored HAL
     * against a live relay state is an outage (§10). */
    if (r_state == RR_ST_LIVE || r_state == RR_ST_CONNECTING) {
        hal_ws_state_t st = hal_ws_state();
        if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
            tr_relay_note_drop(now);
        }
    }

    /* Backoff bookkeeping; emits the connecting status once per retry. */
    tr_relay_pump(now);

    /* (Re)initiate the socket if the relay is CONNECTING but the HAL is
     * not. A fresh CONNECTING after a drop goes back through hal_ws_connect. */
    if (r_state == RR_ST_CONNECTING) {
        hal_ws_state_t st = hal_ws_state();
        if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
            if (r_url[0] != '\0') {
                (void)hal_ws_connect(r_url);
            }
        }
    }

    /* Advance the socket and feed every complete inbound frame to the
     * parser. One complete frame per hal_ws_poll_frame() call; a 0/<0
     * return means nothing more can be read right now. */
    for (;;) {
        int out_len = 0;
        int rc = hal_ws_poll_frame(r_host_rx, sizeof r_host_rx, &out_len);
        if (rc > 0) {
            (void)tr_relay_feed(r_host_rx, (size_t)out_len);
            continue;
        }
        break;
    }

    /* Flush queued device->server commands ({"send":...} / {"read":...})
     * to the socket. A command is only consumed once it was sent; a failed
     * send keeps it queued for the next pump (never discarded on error). */
    for (;;) {
        char cmd[TR_RELAY_FRAME_CAP];
        const char *c = tr_relay_peek_command(cmd, sizeof cmd);
        if (c == NULL) {
            break;
        }
        if (hal_ws_send_text(c, strlen(c)) < 0) {
            break;   /* keep the command queued */
        }
        tr_relay_commit_command();
    }

    return r_poll(out, max);
}

static int r_host_send(const char *chat_id, const char *text,
                       char *out_id, size_t n)
{
    return r_send(chat_id, text, out_id, n);
}

static int r_host_mark_read(const char *chat_id)
{
    return r_mark_read(chat_id);
}

static int r_host_group_set(const char *chat_id, uint8_t mask)
{
    return r_group_set(chat_id, mask);
}

static const char *r_host_status(void)
{
    return r_status_fn();
}

const tr_ops_t tr_relay_host_ops = {
    .name      = "relay",
    .start     = r_host_start,
    .stop      = r_host_stop,
    .poll      = r_host_poll,
    .send      = r_host_send,
    .mark_read = r_host_mark_read,
    .status    = r_host_status,
    .group_set = r_host_group_set,
};
#endif
