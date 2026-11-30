/*
 * transport_waha.c — the WAHA implementation of the messaging seam.
 *
 * A background worker owns all network I/O: an initial HTTP pull (chat
 * overview + recent messages per chat), then a WebSocket for live events
 * (message, message.ack). tr_send / tr_mark_read enqueue commands the
 * worker executes; the UI thread never touches a socket. Events land in a
 * ring the UI drains with tr_poll(). A dead server is an ERROR event and a
 * reconnect loop — never a hang.
 *
 * WAHA specifics (verified against the running instance):
 *   GET  /api/default/chats/overview?limit=N   chat id, name, lastMessage
 *   GET  /api/default/chats/{jid}/messages     flattened messages: id,
 *        ?limit=N                              timestamp, fromMe, body, ack
 *   POST /api/sendText                         {session,chatId,text} ->
 *                                              WAMessage (key.id)
 *   POST /api/default/chats/{jid}/messages/read
 *   WS   /ws?x-api-key=KEY&events=message,message.any,message.ack,...
 *        envelope {event, payload}; the key goes in the QUERY STRING, not a
 *        header (header auth gets an "Unauthorized" close).
 *
 * Message ids: WAHA's composite ids ("true_<jid>_<key.id>") exceed
 * UI_MSG_ID_LEN, so the seam uses the trailing key.id everywhere — it is
 * stable per message and is exactly what the ack events carry (as the tail
 * of their composite id). Chat jids are normalised (@s.whatsapp.net ->
 * @c.us, .device stripped) so a message's remoteJid matches its chat.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "host/include/transport_ops.h"
#include "model/transport.h"

/* ------------------------------------------------------------------ */
/* Minimal JSON DOM (the worker parses one response at a time).        */
/* ------------------------------------------------------------------ */

typedef enum { JV_NULL, JV_BOOL, JV_NUM, JV_STR, JV_ARR, JV_OBJ } jv_type_t;

typedef struct jv {
    jv_type_t type;
    int      b;
    double   num;
    char    *str;              /* JV_STR */
    struct jv **items;         /* JV_ARR / JV_OBJ values */
    char   **keys;             /* JV_OBJ keys (NULL for JV_ARR) */
    int     n, cap;
} jv_t;

static jv_t *jv_new(jv_type_t t)
{
    jv_t *v = calloc(1, sizeof *v);
    if (v) {
        v->type = t;
    }
    return v;
}

static void jv_free(jv_t *v)
{
    if (!v) {
        return;
    }
    for (int i = 0; i < v->n; i++) {
        jv_free(v->items[i]);
        free(v->keys ? v->keys[i] : NULL);
    }
    free(v->items);
    free(v->keys);
    free(v->str);
    free(v);
}

#ifdef DP_WAHA_TEST
/* Host-test fault injection (test/test_waha.c only): the Nth allocation in
 * jv_add() returns NULL. The production build never sees this. */
int wa_test_allocs = 0;
int wa_test_fail_alloc_at = 0;

static void *jv_alloc(size_t n)
{
    if (++wa_test_allocs == wa_test_fail_alloc_at) {
        return NULL;
    }
    return malloc(n);
}
#else
#define jv_alloc(n) malloc(n)
#endif

/* Append val under key (NULL for arrays). Growth is all-or-nothing: the old
 * arrays are released only after both replacements exist, so a failed grow
 * leaves the node exactly as it was — never pointing at freed memory. */
static void jv_add(jv_t *v, const char *key, jv_t *val)
{
    if (v->n == v->cap) {
        int nc = v->cap ? v->cap * 2 : 8;
        int want_keys = (v->keys != NULL || v->type == JV_OBJ);
        jv_t **ni = jv_alloc((size_t)nc * sizeof *ni);
        char  **nk = want_keys ? jv_alloc((size_t)nc * sizeof *nk) : NULL;
        if (!ni || (want_keys && !nk)) {   /* OOM: keep the node as it was */
            free(ni);
            free(nk);
            jv_free(val);
            return;
        }
        if (v->n > 0) {
            memcpy(ni, v->items, (size_t)v->n * sizeof *ni);
            if (want_keys) {
                memcpy(nk, v->keys, (size_t)v->n * sizeof *nk);
            }
        }
        free(v->items);
        free(v->keys);
        v->items = ni;
        v->keys  = nk;
        v->cap   = nc;
    }
    v->items[v->n] = val;
    if (key && v->keys) {
        v->keys[v->n] = strdup(key);
    }
    v->n++;
}

static const char *jskip(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

/* Encode one code point as UTF-8 into buf (>=4 bytes); returns length. */
static int utf8_encode(unsigned cp, char *buf)
{
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (char)(0xF0 | (cp >> 18));
    buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= (unsigned)(c - 'A' + 10);
        } else {
            return -1;
        }
    }
    *out = v;
    return 0;
}

/* Parse a "..." string starting at the opening quote. On success *pp
 * points past the closing quote and returns a malloc'd NUL-terminated copy
 * (surrogate pairs folded); on failure NULL. */
static char *jstring(const char **pp)
{
    const char *p = *pp;
    if (*p != '"') {
        return NULL;
    }
    p++;
    size_t cap = 32, len = 0;
    char *out = malloc(cap);
    if (!out) {
        return NULL;
    }
    out[0] = '\0';
    int ok = 1;
    while (*p && *p != '"') {
        unsigned cp = (unsigned)*p;
        p++;
        if (cp == '\\') {
            char e = *p;
            if (!e) {
                ok = 0;
                break;
            }
            p++;
            switch (e) {
            case '"':  cp = '"';  break;
            case '\\': cp = '\\'; break;
            case '/':  cp = '/';  break;
            case 'b':  cp = '\b'; break;
            case 'f':  cp = '\f'; break;
            case 'n':  cp = '\n'; break;
            case 'r':  cp = '\r'; break;
            case 't':  cp = '\t'; break;
            case 'u': {
                unsigned u;
                if (hex4(p, &u) != 0) {
                    ok = 0;
                    p = NULL;
                    break;
                }
                p += 4;
                /* UTF-16 surrogate pair? */
                if (u >= 0xD800 && u <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo;
                    if (hex4(p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    } else {
                        cp = 0xFFFD;   /* lone surrogate: replace */
                    }
                } else if (u >= 0xD800 && u <= 0xDFFF) {
                    cp = 0xFFFD;
                } else {
                    cp = u;
                }
                break;
            }
            default: ok = 0; p = NULL; break;
            }
            if (!ok) {
                break;
            }
        }
        int need = (cp < 0x80) ? 1 : (cp < 0x800) ? 2 : (cp < 0x10000) ? 3 : 4;
        if (len + (size_t)need + 1 > cap) {
            while (len + (size_t)need + 1 > cap) {
                cap *= 2;
            }
            char *no = realloc(out, cap);
            if (!no) {
                free(out);
                return NULL;
            }
            out = no;
        }
        len += (size_t)utf8_encode(cp, out + len);
    }
    if (!ok || !p || *p != '"') {
        free(out);
        return NULL;
    }
    *pp = p + 1;
    out[len] = '\0';
    return out;
}

static jv_t *jvalue(const char **pp)
{
    const char *p = jskip(*pp);
    jv_t *v = NULL;
    if (*p == '{') {
        p++;
        v = jv_new(JV_OBJ);
        *pp = p;   /* advance past the opening brace */
        if (v && *p != '}') {
            for (;;) {
                *pp = jskip(p);
                char *key = jstring(pp);
                if (!key) {
                    jv_free(v);
                    return NULL;
                }
                *pp = jskip(*pp);
                if (*(*pp) != ':') {
                    free(key);
                    jv_free(v);
                    return NULL;
                }
                (*pp)++;
                jv_t *val = jvalue(pp);
                if (!val) {
                    free(key);
                    jv_free(v);
                    return NULL;
                }
                jv_add(v, key, val);
                free(key);
                *pp = jskip(*pp);
                if (*(*pp) == ',') {
                    p = *pp + 1;
                    continue;
                }
                if (*(*pp) == '}') {
                    p = *pp + 1;
                    break;
                }
                jv_free(v);
                return NULL;
            }
        }
        *pp = p;
    } else if (*p == '[') {
        p++;
        v = jv_new(JV_ARR);
        *pp = p;   /* advance past the opening bracket */
        if (v && *p != ']') {
            for (;;) {
                jv_t *val = jvalue(pp);
                if (!val) {
                    jv_free(v);
                    return NULL;
                }
                jv_add(v, NULL, val);
                *pp = jskip(*pp);
                if (*(*pp) == ',') {
                    (*pp)++;
                    continue;
                }
                if (*(*pp) == ']') {
                    p = *pp + 1;
                    break;
                }
                jv_free(v);
                return NULL;
            }
        }
        *pp = p;
    } else if (*p == '"') {
        char *s = jstring(&p);
        if (!s) {
            return NULL;
        }
        v = jv_new(JV_STR);
        if (v) {
            v->str = s;
        } else {
            free(s);
        }
        *pp = p;
    } else if (*p == 't') {
        if (strncmp(p, "true", 4) == 0) {
            v = jv_new(JV_BOOL);
            if (v) {
                v->b = 1;
            }
            *pp = p + 4;
        }
    } else if (*p == 'f') {
        if (strncmp(p, "false", 5) == 0) {
            v = jv_new(JV_BOOL);
            *pp = p + 5;
        }
    } else if (*p == 'n') {
        if (strncmp(p, "null", 4) == 0) {
            v = jv_new(JV_NULL);
            *pp = p + 4;
        }
    } else {
        char *end = NULL;
        double d = strtod(p, &end);
        if (end != p) {
            v = jv_new(JV_NUM);
            if (v) {
                v->num = d;
            }
            *pp = end;
        }
    }
    return v;
}

static jv_t *jv_parse_doc(const char *text)
{
    const char *p = text;
    jv_t *v = jvalue(&p);
    return v;   /* trailing garbage is tolerated */
}

/* Object member lookup. */
static const jv_t *jv_get(const jv_t *obj, const char *key)
{
    if (!obj || obj->type != JV_OBJ) {
        return NULL;
    }
    for (int i = 0; i < obj->n; i++) {
        if (obj->keys[i] && strcmp(obj->keys[i], key) == 0) {
            return obj->items[i];
        }
    }
    return NULL;
}

static const char *jv_str(const jv_t *obj, const char *key)
{
    const jv_t *v = jv_get(obj, key);
    return (v && v->type == JV_STR) ? v->str : NULL;
}

static double jv_num(const jv_t *obj, const char *key, double dflt)
{
    const jv_t *v = jv_get(obj, key);
    if (v && v->type == JV_NUM) {
        return v->num;
    }
    if (v && v->type == JV_STR) {   /* WAHA sends some numbers as strings */
        return strtod(v->str, NULL);
    }
    return dflt;
}

static int jv_bool(const jv_t *obj, const char *key)
{
    const jv_t *v = jv_get(obj, key);
    return (v && v->type == JV_BOOL) ? v->b : 0;
}

/* ------------------------------------------------------------------ */
/* Small helpers.                                                      */
/* ------------------------------------------------------------------ */

/* Normalise a WhatsApp jid so message remoteJids match chat ids: strip a
 * ".device" suffix and map @s.whatsapp.net onto @c.us. */
static void norm_jid(const char *in, char *out, size_t n)
{
    if (n == 0) {
        return;
    }
    size_t len = strlen(in);
    if (len > 7 && strcmp(in + len - 7, ".device") == 0) {
        len -= 7;
    }
    char tmp[TR_CHAT_ID_LEN];
    if (len >= sizeof tmp) {
        len = sizeof tmp - 1;
    }
    memcpy(tmp, in, len);
    tmp[len] = '\0';
    size_t dlen = strlen(tmp);
    if (dlen > 15 && strcmp(tmp + dlen - 15, "@s.whatsapp.net") == 0) {
        memcpy(tmp + dlen - 15, "@c.us", 6);   /* the whole domain, plus NUL */
    }
    snprintf(out, n, "%s", tmp);
}

/* Unix seconds -> the store's ts (unix seconds; issue #35 item 3). The
 * only conversion left is clock skew: a future stamp becomes now, and a
 * missing/zero stamp stays zero. Nothing is clamped by age. */
static uint32_t unix_to_ts(long long unix_s)
{
    time_t now = time(NULL);
    if (unix_s <= 0) {
        return 0;
    }
    if (unix_s > (long long)now) {
        unix_s = (long long)now;
    }
    return (uint32_t)unix_s;
}

/* "HH:MM" display string for a unix timestamp. */
static void unix_to_hhmm(long long unix_s, char *buf, size_t n)
{
    time_t t = (time_t)unix_s;
    struct tm mt;
    localtime_r(&t, &mt);
    snprintf(buf, n, "%02d:%02d", mt.tm_hour, mt.tm_min);
}

/* The stable message id: the trailing key.id of a WAHA composite id
 * ("true_<jid>_<key.id>"), or the id itself when it is already short. */
static void msg_stable_id(const char *id, char *out, size_t n)
{
    if (!id || n == 0) {
        return;
    }
    const char *u = strrchr(id, '_');
    const char *tail = u ? u + 1 : id;
    snprintf(out, n, "%s", tail);
}

/* Split ""{fromMe}_{chatJid}_{keyId}[_{participant}]"" into up to four
 * segments. Returns the count (0 for a NULL id). Segment 1 is always the
 * chat jid, segment 2 the short key id — for both plain messages and acks. */
static int msg_id_parts(const char *id, char parts[4][TR_CHAT_ID_LEN])
{
    if (!id) {
        return 0;
    }
    int n = 0;
    const char *p = id;
    while (n < 4) {
        const char *u = strchr(p, '_');
        size_t len = u ? (size_t)(u - p) : strlen(p);
        if (len >= TR_CHAT_ID_LEN) {
            len = TR_CHAT_ID_LEN - 1;
        }
        memcpy(parts[n], p, len);
        parts[n][len] = 0;
        n++;   /* this segment is done — count it before the break */
        if (!u) {
            break;
        }
        p = u + 1;
    }
    return n;
}

/* JSON-escape a string into a double-quoted literal (body < n-1). */
static void json_escape(const char *in, char *out, size_t n)
{
    if (n == 0) {
        return;
    }
    if (n < 3) {   /* no room for quote + NUL */
        out[0] = '\0';
        return;
    }
    size_t o = 1;   /* room for the closing quote */
    out[0] = '"';
    for (const char *p = in; *p && o + 7 < n; p++) {
        unsigned char c = (unsigned char)*p;
        switch (c) {
        case '"':  out[o++] = '\\'; out[o++] = '"';  break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\b': out[o++] = '\\'; out[o++] = 'b';  break;
        case '\f': out[o++] = '\\'; out[o++] = 'f';  break;
        case '\n': out[o++] = '\\'; out[o++] = 'n';  break;
        case '\r': out[o++] = '\\'; out[o++] = 'r';  break;
        case '\t': out[o++] = '\\'; out[o++] = 't';  break;
        default:
            if (c < 0x20) {
                o += (size_t)snprintf(out + o, n - o, "\\u%04x", c);
            } else {
                out[o++] = (char)c;
            }
        }
    }
    out[o++] = '"';
    out[o] = '\0';
}

/* URL-encode a path component (a jid contains @ . -). */
static void url_encode(const char *in, char *out, size_t n)
{
    static const char hexd[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const char *p = in; *p && o + 3 < n; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out[o++] = *p;
        } else {
            out[o++] = '%';
            out[o++] = hexd[c >> 4];
            out[o++] = hexd[c & 0xF];
        }
    }
    out[o] = '\0';
}

/* DUMBPHONE_WAHA_DEBUG=1 traces the worker to stderr. */
static int dbg(void)
{
    static int d = -1;
    if (d < 0) {
        const char *v = getenv("DUMBPHONE_WAHA_DEBUG");
        d = (v && v[0] == '1') ? 1 : 0;
    }
    return d;
}

#define D(fmt, ...) do { if (dbg()) fprintf(stderr, "[waha] " fmt, ##__VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ */
/* HTTP client (worker thread only; blocking with timeouts).           */
/* ------------------------------------------------------------------ */

#define WA_HTTP_TIMEOUT_MS 5000

static int sock_timeout(int fd)
{
    struct timeval tv = { WA_HTTP_TIMEOUT_MS / 1000,
                          (WA_HTTP_TIMEOUT_MS % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return 0;
}

static int tcp_connect(const char *host, int port)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char portstr[8];
    snprintf(portstr, sizeof portstr, "%d", port);
    int grc = getaddrinfo(host, portstr, &hints, &res);
    D("tcp_connect %s:%d getaddrinfo=%d\n", host, port, grc);
    if (grc != 0 || !res) {
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    int crc = (fd >= 0) ? connect(fd, res->ai_addr, res->ai_addrlen) : -1;
    D("tcp_connect socket=%d connect=%d\n", fd, crc);
    if (fd >= 0 && crc == 0) {
        freeaddrinfo(res);
        sock_timeout(fd);
        return fd;
    }
    if (fd >= 0) {
        close(fd);
    }
    freeaddrinfo(res);
    return -1;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Read until the CRLFCRLF header end; returns the body start offset into
 * buf, or -1. */
/* Read until the CRLFCRLF header end; NUL-terminates buf and returns its
 * length, or -1. */
static int read_headers(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = recv(fd, buf + len, 1, 0);
        if (n <= 0) {
            return -1;
        }
        len++;
        if (len > 4 && memcmp(buf + len - 4, "\r\n\r\n", 4) == 0) {
            buf[len] = '\0';
            return (int)len;
        }
    }
    return -1;
}

/* Append one header line, clamping instead of wrapping. Returns the new
 * offset (always < cap), or -1 when the line did not fit — a truncated
 * request must fail before it is written, not go on the wire half-built. */
static int hdr_add(char *hdr, size_t cap, int hl, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (hl < 0 || (size_t)hl + 1 >= cap) {
        return -1;
    }
    va_start(ap, fmt);
    n = vsnprintf(hdr + hl, cap - (size_t)hl, fmt, ap);
    va_end(ap);
    if (n < 0) {
        hdr[hl] = '\0';
        return -1;
    }
    if ((size_t)n >= cap - (size_t)hl) {   /* truncated */
        return -1;
    }
    return hl + n;
}

/* Build the whole request head. Returns its length, or -1 when it does not
 * fit in cap (never a length >= cap, so sizeof cap - hl cannot wrap). */
static int build_http_headers(char *hdr, size_t cap, const char *method,
                              const char *path, const char *host, int port,
                              const char *api_key, const char *body)
{
    if (cap == 0) {
        return -1;
    }
    hdr[0] = '\0';
    int hl = snprintf(hdr, cap,
                      "%s %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Connection: close\r\n",
                      method, path, host, port);
    if (hl < 0 || (size_t)hl >= cap) {
        return -1;
    }
    if (api_key && api_key[0]) {
        hl = hdr_add(hdr, cap, hl, "x-api-key: %s\r\n", api_key);
        if (hl < 0) {
            return -1;
        }
    }
    if (body) {
        hl = hdr_add(hdr, cap, hl,
                     "Content-Type: application/json\r\n"
                     "Content-Length: %zu\r\n", strlen(body));
        if (hl < 0) {
            return -1;
        }
    }
    return hdr_add(hdr, cap, hl, "\r\n");
}

/* One CRLF-terminated line, NUL-terminated, CR stripped. -1 on EOF/error. */
static int recv_line(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = recv(fd, buf + len, 1, 0);
        if (n <= 0) {
            return -1;
        }
        if (buf[len] == '\n') {
            if (len > 0 && buf[len - 1] == '\r') {
                len--;
            }
            buf[len] = '\0';
            return (int)len;
        }
        len++;
    }
    return -1;
}

/* Read the body until the peer closes (Connection: close framing). */
static int read_to_eof(int fd, char **out)
{
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return -1;
    }
    for (;;) {
        if (len + 1 >= cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap *= 2;
        }
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
        if (n < 0) {
            free(buf);
            return -1;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    buf[len] = '\0';
    *out = buf;
    return 0;
}

/* Decode a Transfer-Encoding: chunked body into one NUL-terminated string. */
static int read_chunked_body(int fd, char **out)
{
    size_t cap = 1024, len = 0;
    char line[64];
    char *buf = malloc(cap);
    if (!buf) {
        return -1;
    }
    for (;;) {
        if (recv_line(fd, line, sizeof line) < 0) {
            free(buf);
            return -1;
        }
        char *end = NULL;
        unsigned long sz = strtoul(line, &end, 16);
        if (end == line || sz > 0x7FFFFFFF) {   /* not a chunk size */
            free(buf);
            return -1;
        }
        if (sz == 0) {   /* last chunk: skip trailers up to the blank line */
            while (recv_line(fd, line, sizeof line) > 0 && line[0]) {
                /* trailer header */
            }
            break;
        }
        if (len + (size_t)sz + 1 > cap) {
            while (len + (size_t)sz + 1 > cap) {
                cap *= 2;
            }
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
        }
        size_t got = 0;
        while (got < sz) {
            ssize_t n = recv(fd, buf + len + got, sz - got, 0);
            if (n <= 0) {
                free(buf);
                return -1;
            }
            got += (size_t)n;
        }
        len += (size_t)sz;
        if (recv_line(fd, line, sizeof line) < 0) {   /* CRLF after data */
            free(buf);
            return -1;
        }
    }
    buf[len] = '\0';
    *out = buf;
    return 0;
}

/* One HTTP request; on success *out is a malloc'd NUL-terminated body and
 * 0 is returned (2xx/3xx). <0 on any failure. */
static int http_request(const char *host, int port, const char *method,
                        const char *path, const char *api_key,
                        const char *body, char **out)
{
    int fd = tcp_connect(host, port);
    if (fd < 0) {
        return -1;
    }
    char hdr[512];
    int hl = build_http_headers(hdr, sizeof hdr, method, path, host, port,
                                api_key, body);
    if (hl < 0) {
        D("http %s: request head does not fit\n", path);
        close(fd);
        return -1;
    }
    if (send_all(fd, hdr, (size_t)hl) != 0 ||
        (body && send_all(fd, body, strlen(body)) != 0)) {
        close(fd);
        return -1;
    }

    char buf[8192];
    int hlen = read_headers(fd, buf, sizeof buf);
    D("http %s: headers=%d\n", path, hlen);
    if (hlen < 0) {
        close(fd);
        return -1;
    }
    /* Status line: "HTTP/1.1 200 OK" */
    int status = 0;
    sscanf(buf, "HTTP/%*f %d", &status);
    D("http %s: status=%d\n", path, status);
    if (status < 200 || status >= 300) {
        close(fd);
        return -1;
    }
    const char *cl = strcasestr(buf, "Content-Length:");
    const char *te = strcasestr(buf, "Transfer-Encoding:");
    D("http %s: cl=%s te=%s\n", path, cl ? "yes" : "no", te ? "yes" : "no");
    if (!cl && te && strcasestr(te, "chunked")) {
        /* Chunked framing carries the body's length in the body itself. */
        int rc = read_chunked_body(fd, out);
        close(fd);
        return rc;
    }
    if (cl) {
        size_t want = (size_t)strtoul(cl + 15, NULL, 10);
        D("http %s: want=%zu\n", path, want);
        size_t have = 0;
        char *body_out = malloc(want + 1);
        if (!body_out) {
            close(fd);
            return -1;
        }
        while (have < want) {
            ssize_t n = recv(fd, body_out + have, want - have, 0);
            D("http %s: recv=%zd (have %zu/%zu)\n", path, n, have, want);
            if (n <= 0) {
                free(body_out);
                close(fd);
                return -1;
            }
            have += (size_t)n;
        }
        body_out[have] = '\0';
        close(fd);
        *out = body_out;
        return 0;
    }
    /* Neither header: we asked for Connection: close, so EOF is the body's
     * end. Never report an unframeable response as an empty success. */
    D("http %s: close-delimited body\n", path);
    int rc = read_to_eof(fd, out);
    close(fd);
    return rc;
}

static int http_get(const char *host, int port, const char *path,
                    const char *key, char **out)
{
    return http_request(host, port, "GET", path, key, NULL, out);
}

static int http_post(const char *host, int port, const char *path,
                     const char *key, const char *body, char **out)
{
    return http_request(host, port, "POST", path, key, body, out);
}

/* ------------------------------------------------------------------ */
/* WebSocket client (worker thread only).                              */
/* ------------------------------------------------------------------ */

static int ws_base64(const unsigned char *in, size_t n, char *out)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        int rem = 1;   /* bytes in this group */
        if (i + 1 < n) {
            v |= (unsigned)in[i + 1] << 8;
            rem = 2;
        }
        if (i + 2 < n) {
            v |= in[i + 2];
            rem = 3;
        }
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        out[o++] = (rem > 1) ? tbl[(v >> 6) & 0x3F] : '=';
        out[o++] = (rem > 2) ? tbl[v & 0x3F] : '=';
    }
    out[o] = '\0';
    return (int)o;
}

static int ws_recv_n(int fd, unsigned char *buf, size_t n, int timeout_ms)
{
    while (n > 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        int r = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            return 0;   /* timed out */
        }
        ssize_t got = recv(fd, buf, n, 0);
        if (got <= 0) {
            return -1;
        }
        buf += (size_t)got;
        n -= (size_t)got;
    }
    return 1;
}

/* Send a masked client frame. opcode: 0x1 text, 0xA pong. */
static int ws_send(int fd, int opcode, const void *payload, size_t len)
{
    unsigned char hdr[14];
    size_t hl = 0;
    hdr[hl++] = (unsigned char)(0x80 | opcode);   /* FIN + opcode */
    unsigned char mask = 0x80;
    if (len < 126) {
        hdr[hl++] = (unsigned char)(mask | len);
    } else if (len < 65536) {
        hdr[hl++] = mask | 126;
        hdr[hl++] = (unsigned char)(len >> 8);
        hdr[hl++] = (unsigned char)(len & 0xFF);
    } else {
        return -1;   /* WAHA frames are small */
    }
    unsigned int mkey = (unsigned int)rand();
    memcpy(hdr + hl, &mkey, 4);
    hl += 4;
    if (send_all(fd, hdr, hl) != 0) {
        return -1;
    }
    if (len > 0) {
        unsigned char *masked = malloc(len);
        if (!masked) {
            return -1;
        }
        const unsigned char *p = payload;
        for (size_t i = 0; i < len; i++) {
            masked[i] = p[i] ^ ((const unsigned char *)&mkey)[i & 3];
        }
        int ok = send_all(fd, masked, len) == 0;
        free(masked);
        if (!ok) {
            return -1;
        }
    }
    return 0;
}

/* Receive one frame. Returns 1 with the opcode, payload and length out
 * parameters set, 0 on timeout, -1 on close/error. The payload is
 * malloc'd (may be empty). */
static int ws_recv(int fd, int timeout_ms, int *opcode,
                   unsigned char **payload, size_t *len)
{
    unsigned char b[2];
    int r0 = ws_recv_n(fd, b, 2, timeout_ms);
    if (r0 < 0) {
        return -1;   /* real error: socket closed / reset */
    }
    if (r0 == 0) {
        return 0;   /* poll timeout — no frame yet, connection fine */
    }
    int op = b[0] & 0x0F;
    int masked = b[1] & 0x80;   /* server frames are unmasked */
    size_t n = b[1] & 0x7F;
    if (n == 126) {
        unsigned char e[2];
        if (ws_recv_n(fd, e, 2, timeout_ms) != 1) {
            return -1;   /* partial frame: treat as dead */
        }
        n = ((size_t)e[0] << 8) | e[1];
    } else if (n == 127) {
        return -1;   /* not expected from WAHA */
    }
    (void)masked;
    unsigned char *buf = malloc(n ? n : 1);
    if (!buf) {
        return -1;
    }
    if (n > 0 && ws_recv_n(fd, buf, n, timeout_ms) != 1) {
        free(buf);
        return -1;   /* partial frame: treat as dead */
    }
    *opcode = op;
    *payload = buf;
    *len = n;
    return 1;
}

/* Connect + handshake. The api key must already be in the path's QUERY
 * STRING — header auth gets an "Unauthorized" close frame. */
static int ws_connect(const char *host, int port, const char *path)
{
    int fd = tcp_connect(host, port);
    if (fd < 0) {
        return -1;
    }
    unsigned char raw[16];
    for (int i = 0; i < 16; i++) {
        raw[i] = (unsigned char)rand();
    }
    char b64[32];
    ws_base64(raw, 16, b64);
    char req[512];
    int rl = snprintf(req, sizeof req,
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "\r\n",
                      path, host, port, b64);
    if (send_all(fd, req, (size_t)rl) != 0) {
        close(fd);
        return -1;
    }
    char buf[1024];
    int hlen = read_headers(fd, buf, sizeof buf);
    if (hlen < 0 || strcasestr(buf, "101") == NULL) {
        char rbody[256];
        ssize_t rn = recv(fd, rbody, sizeof rbody - 1, 0);
        if (rn > 0) {
            rbody[rn] = '\0';
            D("ws handshake failed: hlen=%d resp=%.120s body=[%s]\n",
              hlen, buf, rbody);
        } else {
            D("ws handshake failed: hlen=%d resp=%.200s\n", hlen, buf);
        }
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Event ring (worker -> UI) and command ring (UI -> worker).          */
/* ------------------------------------------------------------------ */

#define WA_Q_MAX 256

static tr_event_t g_q[WA_Q_MAX];
static int g_qh = 0, g_qt = 0, g_qn = 0;
static pthread_mutex_t g_qmu = PTHREAD_MUTEX_INITIALIZER;

static void q_push(tr_event_t *e)
{
    pthread_mutex_lock(&g_qmu);
    if (g_qn >= WA_Q_MAX) {   /* full: drop the oldest */
        g_qh = (g_qh + 1) % WA_Q_MAX;
        g_qn--;
    }
    g_q[g_qt] = *e;
    g_qt = (g_qt + 1) % WA_Q_MAX;
    g_qn++;
    pthread_mutex_unlock(&g_qmu);
}

static int q_pop(tr_event_t *out)
{
    pthread_mutex_lock(&g_qmu);
    int got = 0;
    if (g_qn > 0) {
        *out = g_q[g_qh];
        g_qh = (g_qh + 1) % WA_Q_MAX;
        g_qn--;
        got = 1;
    }
    pthread_mutex_unlock(&g_qmu);
    return got;
}

typedef struct {
    int  kind;   /* 0 = send, 1 = mark_read */
    char chat_id[TR_CHAT_ID_LEN];
    char text[UI_MSG_BODY_LEN];
    char pending[UI_MSG_ID_LEN];   /* the id waha_send() handed the store */
} wa_cmd_t;

#define WA_CMD_MAX 16

static wa_cmd_t g_cmds[WA_CMD_MAX];
static int g_ch = 0, g_ct = 0, g_cn = 0;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ccv = PTHREAD_COND_INITIALIZER;

/* 0 queued, -1 when the ring is full: the caller must not pretend a command
 * it could not queue was queued. */
static int cmd_push(wa_cmd_t *c)
{
    int ok = -1;
    pthread_mutex_lock(&g_cmu);
    if (g_cn < WA_CMD_MAX) {
        g_cmds[g_ct] = *c;
        g_ct = (g_ct + 1) % WA_CMD_MAX;
        g_cn++;
        pthread_cond_signal(&g_ccv);
        ok = 0;
    }
    pthread_mutex_unlock(&g_cmu);
    return ok;
}

/* Pop one command, waiting up to timeout_ms. 1 on success. */
static int cmd_pop(wa_cmd_t *out, int timeout_ms)
{
    pthread_mutex_lock(&g_cmu);
    int got = 0;
    if (g_cn == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_ccv, &g_cmu, &ts);
    }
    if (g_cn > 0) {
        *out = g_cmds[g_ch];
        g_ch = (g_ch + 1) % WA_CMD_MAX;
        g_cn--;
        got = 1;
    }
    pthread_mutex_unlock(&g_cmu);
    return got;
}

/* ------------------------------------------------------------------ */
/* The worker.                                                         */
/* ------------------------------------------------------------------ */

static char g_host[64] = "127.0.0.1";
static int  g_port = 3000;
static char g_key[128] = "";
static int  g_poll_ms = 2000;

/* msg_id -> chat_id: ack payloads carry no reliable chat jid (for our own
 * messages "from" is ourselves), so the transport remembers which chat
 * each message it emitted belongs to. */
#define WA_M2C_MAX 512
static char g_m2c[WA_M2C_MAX][UI_MSG_ID_LEN];
static char g_m2c_chat[WA_M2C_MAX][TR_CHAT_ID_LEN];
static int  g_m2c_n = 0;

static void m2c_remember(const char *msg_id, const char *chat_id)
{
    if (!msg_id[0]) {
        return;
    }
    for (int i = 0; i < g_m2c_n; i++) {
        if (strcmp(g_m2c[i], msg_id) == 0) {
            snprintf(g_m2c_chat[i], TR_CHAT_ID_LEN, "%s", chat_id);
            return;
        }
    }
    int slot = g_m2c_n < WA_M2C_MAX ? g_m2c_n : rand() % WA_M2C_MAX;
    snprintf(g_m2c[slot], UI_MSG_ID_LEN, "%s", msg_id);
    snprintf(g_m2c_chat[slot], TR_CHAT_ID_LEN, "%s", chat_id);
    if (g_m2c_n < WA_M2C_MAX) {
        g_m2c_n++;
    }
}

static const char *m2c_lookup(const char *msg_id)
{
    for (int i = 0; i < g_m2c_n; i++) {
        if (strcmp(g_m2c[i], msg_id) == 0) {
            return g_m2c_chat[i];
        }
    }
    return NULL;
}

static _Atomic int g_run = 0;
static pthread_t    g_thr;
static pthread_mutex_t g_smu = PTHREAD_MUTEX_INITIALIZER;
static char         g_status[TR_STATUS_LEN] = "waha: off";
static int          g_ws_fd = -1;

static void set_status(const char *s)
{
    pthread_mutex_lock(&g_smu);
    snprintf(g_status, sizeof g_status, "%s", s);
    pthread_mutex_unlock(&g_smu);
}

static void push_error(const char *msg)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_ERROR;
    snprintf(e.status, sizeof e.status, "%s", msg);
    q_push(&e);
}

/* The initial pull: chat overview, then recent messages per chat. */
static void initial_pull(void)
{
    D("initial pull start\n");
    char *body = NULL;
    if (http_get(g_host, g_port, "/api/default/chats/overview?limit=50",
                 g_key, &body) != 0) {
        set_status("waha: offline");
        push_error("waha: cannot reach the server");
        return;
    }
    jv_t *doc = jv_parse_doc(body);
    free(body);
    if (!doc || doc->type != JV_ARR) {
        jv_free(doc);
        set_status("waha: offline");
        push_error("waha: bad chat overview");
        return;
    }

    for (int i = 0; i < doc->n; i++) {
        const jv_t *c = doc->items[i];
        const char *cid = jv_str(c, "id");
        if (!cid) {
            continue;
        }
        char chat_id[TR_CHAT_ID_LEN];
        norm_jid(cid, chat_id, sizeof chat_id);

        tr_event_t e;
        memset(&e, 0, sizeof e);
        e.kind = TR_EV_CHAT;
        snprintf(e.chat_id, sizeof e.chat_id, "%s", chat_id);
        const char *name = jv_str(c, "name");
        if (name) {
            snprintf(e.name, sizeof e.name, "%s", name);
        }
        e.group = strstr(cid, "@g.us") != NULL;
        const jv_t *lm = jv_get(c, "lastMessage");
        if (lm) {
            const char *lb = jv_str(lm, "body");
            if (lb) {
                snprintf(e.last, sizeof e.last, "%.127s", lb);
            }
            long long ts = (long long)jv_num(lm, "timestamp", 0);
            if (ts > 0) {
                unix_to_hhmm(ts, e.time, sizeof e.time);
            }
            e.mine = jv_bool(lm, "fromMe");
        }
        q_push(&e);

        /* Recent history for this chat (fresh=false: replayed). */
        char path[256];
        char enc[TR_CHAT_ID_LEN * 3];
        url_encode(chat_id, enc, sizeof enc);
        snprintf(path, sizeof path,
                 "/api/default/chats/%s/messages?limit=15", enc);
        char *mb = NULL;
        if (http_get(g_host, g_port, path, g_key, &mb) == 0) {
            jv_t *arr = jv_parse_doc(mb);
            free(mb);
            if (arr && arr->type == JV_ARR) {
                for (int j = 0; j < arr->n; j++) {
                    const jv_t *m = arr->items[j];
                    const char *bid = jv_str(m, "id");
                    if (!bid) {
                        continue;
                    }
                    tr_event_t me;
                    memset(&me, 0, sizeof me);
                    me.kind = TR_EV_MESSAGE;
                    msg_stable_id(bid, me.msg_id, sizeof me.msg_id);
                    snprintf(me.chat_id, sizeof me.chat_id, "%s", chat_id);
                    const char *bbody = jv_str(m, "body");
                    if (bbody) {
                        snprintf(me.body, sizeof me.body, "%.255s", bbody);
                    }
                    long long ts = (long long)jv_num(m, "timestamp", 0);
                    me.ts = ts > 0 ? unix_to_ts(ts) : 0;
                    me.mine = jv_bool(m, "fromMe");
                    me.fresh = false;
                    me.ack = (uint8_t)jv_num(m, "ack", 0);
                    m2c_remember(me.msg_id, me.chat_id);
                    q_push(&me);
                }
            }
            jv_free(arr);
        }
    }
    jv_free(doc);
    D("initial pull done\n");
}

/* Execute one queued command (send / mark_read). */
static void run_cmd(const wa_cmd_t *c)
{
    D("cmd: %s %s\n", c->kind == 0 ? "send" : "read", c->chat_id);
    if (c->kind == 0) {   /* send */
        char textj[UI_MSG_BODY_LEN * 2];
        json_escape(c->text, textj, sizeof textj);
        char body[UI_MSG_BODY_LEN * 2 + TR_CHAT_ID_LEN + 96];
        snprintf(body, sizeof body,
                 "{\"session\":\"default\","
                 "\"chatId\":\"%s\",\"text\":%s}",
                 c->chat_id, textj);
        char *resp = NULL;
        if (http_post(g_host, g_port, "/api/sendText", g_key, body, &resp) == 0) {
            /* The response carries the real key.id — emit the sent message
             * under it so ack events match. (Pending-id replacement is the
             * compose stage's job.) */
            jv_t *doc = jv_parse_doc(resp);
            const jv_t *k = doc ? jv_get(doc, "key") : NULL;
            const char *kid = k ? jv_str(k, "id") : NULL;
            D("send response: %s\n", kid ? kid : "(no key.id)");
            if (kid) {
                tr_event_t e;
                memset(&e, 0, sizeof e);
                e.kind = TR_EV_MESSAGE;
                msg_stable_id(kid, e.msg_id, sizeof e.msg_id);
                snprintf(e.chat_id, sizeof e.chat_id, "%s", c->chat_id);
                snprintf(e.body, sizeof e.body, "%.255s", c->text);
                e.mine = true;
                e.fresh = true;
                e.ts = unix_to_ts((long long)time(NULL));
                m2c_remember(e.msg_id, e.chat_id);
                q_push(&e);
            }
            jv_free(doc);
        } else {
            /* The post never landed. Mark the bubble the store is already
             * showing as FAILED instead of leaving it pending forever. */
            if (c->pending[0]) {
                tr_event_t e;
                memset(&e, 0, sizeof e);
                e.kind = TR_EV_ACK;
                snprintf(e.msg_id, sizeof e.msg_id, "%s", c->pending);
                snprintf(e.chat_id, sizeof e.chat_id, "%s", c->chat_id);
                e.ack = UI_MSG_ACK_FAILED;
                q_push(&e);
            }
            push_error("waha: send failed");
        }
        free(resp);
    } else {   /* mark_read */
        char path[256];
        char enc[TR_CHAT_ID_LEN * 3];
        url_encode(c->chat_id, enc, sizeof enc);
        snprintf(path, sizeof path,
                 "/api/default/chats/%s/messages/read", enc);
        char *resp = NULL;
        http_post(g_host, g_port, path, g_key, "{}", &resp);
        free(resp);
    }
}

/* Handle one WS envelope {event, payload}.
 * The gows engine emits a flat payload: {id:"{fromMe}_{chat}_{keyId}
 * [_{participant}]", timestamp (seconds), from, fromMe, body, ack}.
 * "message" fires for others' messages; "message.any" for all of them. */
static void handle_ws_event(const char *text)
{
    D("ws event: %.300s\n", text);
    jv_t *doc = jv_parse_doc(text);
    if (!doc) {
        return;
    }
    const char *ev = jv_str(doc, "event");
    const jv_t *pl = jv_get(doc, "payload");
    if (ev && pl) {
        if (strcmp(ev, "message") == 0 || strcmp(ev, "message.any") == 0) {
            char parts[4][TR_CHAT_ID_LEN];
            int np = msg_id_parts(jv_str(pl, "id"), parts);
            if (np >= 3) {
                tr_event_t e;
                memset(&e, 0, sizeof e);
                e.kind = TR_EV_MESSAGE;
                snprintf(e.msg_id, sizeof e.msg_id, "%.23s", parts[2]);
                norm_jid(parts[1], e.chat_id, sizeof e.chat_id);
                const char *body = jv_str(pl, "body");
                if (body) {
                    snprintf(e.body, sizeof e.body, "%.255s", body);
                }
                long long ts = (long long)jv_num(pl, "timestamp", 0);
                e.ts = ts > 0 ? unix_to_ts(ts) : unix_to_ts((long long)time(NULL));
                e.mine = jv_bool(pl, "fromMe");
                e.fresh = true;
                const char *fr = jv_str(pl, "from");
                if (fr) {
                    snprintf(e.from, sizeof e.from, "%.15s", fr);
                }
                m2c_remember(e.msg_id, e.chat_id);
                q_push(&e);
            }
        } else if (strcmp(ev, "message.ack") == 0 ||
                   strcmp(ev, "message.ack.group") == 0) {
            char parts[4][TR_CHAT_ID_LEN];
            int np = msg_id_parts(jv_str(pl, "id"), parts);
            tr_event_t e;
            memset(&e, 0, sizeof e);
            e.kind = TR_EV_ACK;
            if (np >= 3) {
                snprintf(e.msg_id, sizeof e.msg_id, "%.23s", parts[2]);
                norm_jid(parts[1], e.chat_id, sizeof e.chat_id);
            } else {
                const char *aid = jv_str(pl, "id");
                if (aid) {
                    msg_stable_id(aid, e.msg_id, sizeof e.msg_id);
                }
                /* Fall back to the remembered chat for this message id. */
                const char *known = m2c_lookup(e.msg_id);
                if (known) {
                    snprintf(e.chat_id, sizeof e.chat_id, "%s", known);
                }
            }
            e.ack = (uint8_t)jv_num(pl, "ack", 0);
            q_push(&e);
        }
    }
    jv_free(doc);
}

static void *worker(void *arg)
{
    (void)arg;
    while (atomic_load(&g_run)) {
        /* Commands first: they are user-visible and short. */
        wa_cmd_t cmd;
        if (cmd_pop(&cmd, 0)) {
            run_cmd(&cmd);
            continue;
        }

        if (g_ws_fd < 0) {
            initial_pull();
            char wspath[256];
            snprintf(wspath, sizeof wspath,
                     "/ws?x-api-key=%s&events=message,message.any,"
                     "message.ack,message.ack.group", g_key);
            g_ws_fd = ws_connect(g_host, g_port, wspath);
            D("ws connect: %d\n", g_ws_fd);
            if (g_ws_fd < 0) {
                set_status("waha: offline");
                push_error("waha: websocket refused");
                for (int i = 0; i < g_poll_ms / 10 && atomic_load(&g_run); i++) {
                    usleep(10000);
                }
                continue;
            }
            set_status("waha: live");
        }

        int op;
        unsigned char *pl = NULL;
        size_t pln = 0;
        int r = ws_recv(g_ws_fd, 200, &op, &pl, &pln);
        if (r < 0) {
            D("ws recv failed (r=%d) — dropping connection\n", r);
            close(g_ws_fd);
            g_ws_fd = -1;
            continue;   /* loop re-pulls and reconnects */
        }
        if (r == 0) {
            continue;   /* timeout: check commands / liveness */
        }
        if (op == 0x9) {           /* ping -> pong */
            ws_send(g_ws_fd, 0xA, pl, pln);
        } else if (op == 0x8) {    /* close */
            close(g_ws_fd);
            g_ws_fd = -1;
        } else if (op == 0x1 && pln > 0) {
            /* The whole frame, not a fixed-size prefix: large quoted/group
             * envelopes are valid JSON the parser can read. */
            char *text = malloc(pln + 1);
            if (text) {
                memcpy(text, pl, pln);
                text[pln] = '\0';
                handle_ws_event(text);
                free(text);
            }
        }
        free(pl);
    }
    if (g_ws_fd >= 0) {
        close(g_ws_fd);
        g_ws_fd = -1;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* The seam implementation.                                            */
/* ------------------------------------------------------------------ */

static int g_send_seq = 0;

static void waha_start(const tr_config_t *cfg)
{
    const char *url = cfg && cfg->url ? cfg->url : "http://127.0.0.1:3000";
    sscanf(url, "http://%63[^:/]", g_host);
    /* The port follows the LAST colon (the scheme's comes first). */
    const char *colon = strrchr(url, ':');
    int port = 3000;
    if (colon && colon[1]) {
        port = atoi(colon + 1);
    }
    if (port <= 0) {
        port = 3000;
    }
    g_port = port;
    snprintf(g_key, sizeof g_key, "%s", cfg && cfg->api_key ? cfg->api_key : "");
    g_poll_ms = (cfg && cfg->poll_ms > 0) ? cfg->poll_ms : 2000;

    if (!g_key[0]) {
        set_status("waha: no key");
        push_error("waha: WAHA_API_KEY not set");
        return;   /* nothing to poll; tr_poll stays empty */
    }
    g_run = 1;
    if (pthread_create(&g_thr, NULL, worker, NULL) != 0) {
        g_run = 0;
        set_status("waha: off");
        push_error("waha: worker thread failed");
    }
}

static void waha_stop(void)
{
    if (!atomic_load(&g_run)) {
        return;
    }
    g_run = 0;
    pthread_mutex_lock(&g_cmu);
    pthread_cond_signal(&g_ccv);
    pthread_mutex_unlock(&g_cmu);
    pthread_join(g_thr, NULL);
    set_status("waha: off");
}

static int waha_poll(tr_event_t *out, int max)
{
    if (max < 1) {
        return 0;
    }
    return q_pop(out) ? 1 : 0;
}

static int waha_send(const char *chat_id, const char *text,
                     char *out_id, size_t n)
{
    if (!chat_id || !text || !atomic_load(&g_run)) {
        return -1;
    }
    wa_cmd_t c;
    memset(&c, 0, sizeof c);
    c.kind = 0;
    snprintf(c.chat_id, sizeof c.chat_id, "%s", chat_id);
    snprintf(c.text, sizeof c.text, "%.255s", text);
    snprintf(c.pending, sizeof c.pending, "l%d", ++g_send_seq);
    if (cmd_push(&c) != 0) {
        return -1;   /* ring full: no pending bubble for a message never queued */
    }
    if (out_id && n > 0) {
        snprintf(out_id, n, "%s", c.pending);
    }
    return 0;
}

static int waha_mark_read(const char *chat_id)
{
    if (!chat_id || !atomic_load(&g_run)) {
        return -1;
    }
    wa_cmd_t c;
    memset(&c, 0, sizeof c);
    c.kind = 1;
    snprintf(c.chat_id, sizeof c.chat_id, "%s", chat_id);
    return cmd_push(&c);
}

static const char *waha_status(void)
{
    /* Snapshot under the lock: the worker rewrites g_status on every connect
     * attempt, and a torn read would ship half of two different messages. */
    static _Thread_local char snap[TR_STATUS_LEN];
    pthread_mutex_lock(&g_smu);
    memcpy(snap, g_status, sizeof snap);
    pthread_mutex_unlock(&g_smu);
    return snap;
}

const tr_ops_t tr_waha_ops = {
    .name      = "waha",
    .start     = waha_start,
    .stop      = waha_stop,
    .poll      = waha_poll,
    .send      = waha_send,
    .mark_read = waha_mark_read,
    .status    = waha_status,
};
