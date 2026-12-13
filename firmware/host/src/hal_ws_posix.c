/*
 * hal_ws_posix.c — non-blocking RFC 6455 WebSocket client (POSIX desktop).
 *
 * Backs hal_ws.h on the host build. One connection at a time; all state is
 * static. Nothing here blocks: the HTTP/1.1 Upgrade handshake and the frame
 * read path both make progress inside hal_ws_poll_frame() as long as the
 * caller keeps calling it.
 *
 * Frame decoding handles 7-bit / 16-bit / 64-bit lengths, TEXT (0x1) and
 * continuation (0x0) frames with a small static reassembly buffer, and the
 * control frames: PING is answered with a masked PONG, CLOSE closes the
 * connection and returns < 0, PONG is dropped. Client -> server frames are
 * always masked (RFC 6455 §5.3), 7-bit / 16-bit length encoding (7-bit for
 * < 126, 16-bit for anything up to 16000; hal_ws_send_text() rejects larger
 * payloads).
 *
 * Stack frames are kept well under 2048 B (-fstack-usage): payloads live in
 * static rings, never on the stack.
 */

#include "hal/hal_ws.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* RX ring: every received byte lands here; parse consumes in place. */
static uint8_t  s_rx[32768];
static size_t   s_rx_len = 0;
static size_t   s_rx_off = 0;

/* Pending TX pipeline: handshake bytes or a complete masked frame queued by
 * hal_ws_send_text(). Single in-flight TX (a poll flushes as much as the
 * kernel accepts; anything unsent stays queued). */
static uint8_t  s_tx[16384];
static size_t   s_tx_len = 0;
static size_t   s_tx_off = 0;

/* Fragmented text reassembly (static, so the parser keeps a small stack). */
static uint8_t  s_reassembly[16384];
static size_t   s_reassembly_len = 0;
/* N26(c) (S7c): true while a fragmented message is open (TEXT(fin=0) or
 * CONT(fin=0) seen, fin=1 not yet). RFC 6455 §5.4: a CONT with no open
 * message, and any new data frame mid-fragment, are protocol errors —
 * pre-fix the parser concatenated both into the open message. */
static int      s_frag_active = 0;

/* Scratch for an unmasked frame payload (static; one frame at a time). */
static uint8_t  s_scratch[16384];

/* Handshake request bytes (opaque). */
static char     s_hs[1024];
static size_t   s_hs_len = 0;
static size_t   s_hs_off = 0;

static int            s_fd = -1;
static int            s_connecting = 0;
/* Set when the server closes the socket (clean EOF). Complete and partial
 * frames already in the RX ring are still drained before the connection is
 * torn down; only an empty ring or an un-completable remainder ends it. */
static int s_eof = 0;

static hal_ws_state_t s_state = HAL_WS_CLOSED;

/* ---- test-only seam (TEST_HOOKS=1; never defined in the real builds) ----
 * Enabled by the first hal_ws_test_force_state() call; disabled by
 * hal_ws_test_reset(). While enabled, the HAL returns the forced state and
 * records TX frames instead of doing real sockets. */
#ifdef TEST_HOOKS
static bool              s_test_enabled = false;
static hal_ws_state_t    s_test_state = HAL_WS_CLOSED;
static char              s_test_tx[2048];
static size_t            s_test_tx_len = 0;
static int               s_test_tx_count = 0;

void hal_ws_test_force_state(hal_ws_state_t st)
{
    s_test_state = st;
    s_test_enabled = true;
}

void hal_ws_test_reset(void)
{
    s_test_enabled = false;
    s_test_state = HAL_WS_CLOSED;
    s_test_tx_len = 0;
    s_test_tx[0] = '\0';
    s_test_tx_count = 0;
}

int hal_ws_test_tx_count(void)
{
    return s_test_tx_count;
}

const char *hal_ws_test_tx(void)
{
    return s_test_tx;
}

int hal_ws_test_tx_len(void)
{
    return (int)s_test_tx_len;
}

static void ws_test_tx_record(const char *data, size_t len)
{
    size_t n = len < sizeof(s_test_tx) - 1 ? len : sizeof(s_test_tx) - 1;
    if (n > 0) {
        memcpy(s_test_tx, data, n);
    }
    s_test_tx[n] = '\0';
    s_test_tx_len = n;
    s_test_tx_count++;
}
#endif

/* ---- helpers ------------------------------------------------------------ */

static void ws_reset_rx(void)
{
    s_rx_len = 0;
    s_rx_off = 0;
    s_reassembly_len = 0;
    s_frag_active = 0;
}

static void ws_fail(hal_ws_state_t st)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_connecting = 0;
    s_hs_len = 0;
    s_hs_off = 0;
    s_tx_len = 0;
    s_tx_off = 0;
    ws_reset_rx();
    s_eof = 0;
    s_state = st;
}

/* Parse "ws://host[:port][/path]" into pieces. Default port 80, path "/". */
static int ws_parse_url(const char *url, char *host, size_t hcap,
                        int *port, char *path, size_t pcap)
{
    if (url == NULL) {
        return -1;
    }
    if (strncmp(url, "ws://", 5) != 0) {
        return -1;
    }
    const char *p = url + 5;
    const char *slash = strchr(p, '/');
    size_t hostlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hostlen == 0 || hostlen >= hcap) {
        return -1;
    }
    memcpy(host, p, hostlen);
    host[hostlen] = '\0';

    char *colon = strrchr(host, ':');
    int prt = 80;
    if (colon != NULL) {
        *colon = '\0';
        char *end = NULL;
        long v = strtol(colon + 1, &end, 10);
        if (end == NULL || *end != '\0' || v < 1 || v > 65535) {
            return -1;
        }
        prt = (int)v;
    }
    if (host[0] == '\0') {
        return -1;
    }
    *port = prt;

    if (slash != NULL) {
        size_t plen = strlen(slash);
        if (plen >= pcap || plen == 0) {
            return -1;
        }
        memcpy(path, slash, plen + 1);
        if (path[0] != '/') {
            return -1;
        }
    } else {
        if (pcap < 2) {
            return -1;
        }
        path[0] = '/';
        path[1] = '\0';
    }
    return 0;
}

static int ws_base64(const unsigned char *in, size_t n, char *out)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        int rem = 1;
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

/* Issue a masked close frame (FIN|CLOSE, empty payload) — courtesy only,
 * errors are swallowed (the connection is already going away). */
static void ws_send_close_frame(void)
{
    if (s_fd < 0) {
        return;
    }
    const unsigned char close[2] = { 0x88, 0x00 };
    ssize_t r = send(s_fd, close, sizeof close, MSG_NOSIGNAL);
    (void)r;
}

/* Answer a PING with a masked PONG. Tiny (<= 125 payload) and direct; if a
 * text frame is pending in s_tx this is skipped (pong is courtesy). */
static void ws_send_pong(const uint8_t *payload, size_t len)
{
    if (s_fd < 0 || len > 125 || len > sizeof s_scratch - 14) {
        return;
    }
    if (s_tx_off < s_tx_len) {
        return;   /* don't trample the pending TX pipeline */
    }
    uint8_t key[4];
    for (int i = 0; i < 4; i++) { key[i] = (uint8_t)rand(); }
    uint8_t hdr[14];
    size_t hl = 0;
    hdr[hl++] = 0x8A;   /* FIN | PONG */
    hdr[hl++] = (unsigned char)(0x80 | (unsigned char)len);
    memcpy(hdr + hl, key, 4);
    hl += 4;
    memcpy(s_scratch, hdr, hl);
    size_t pos = hl;
    for (size_t i = 0; i < len; i++) {
        s_scratch[pos++] = payload[i] ^ key[i & 3];
    }
    ssize_t r = send(s_fd, s_scratch, pos, MSG_NOSIGNAL);
    (void)r;
}

/* Send a masked PING (empty payload, FIN). A 6-byte frame sent directly —
 * courtesy traffic that keeps the link alive; if a text frame is queued in
 * s_tx it is left alone rather than trampled. Never disturbs RX/state.
 * Returns 0 on ok (or a courtesy EAGAIN), -1 only when the socket is not
 * open or a hard write error occurred. */
int hal_ws_send_ping(void)
{
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        return 0;
    }
#endif
    if (s_fd < 0 || s_state != HAL_WS_OPEN) {
        return -1;
    }
    if (s_tx_off < s_tx_len) {
        return 0;   /* TX pipeline mid-flight — skip rather than violate frame order */
    }
    uint8_t key[4];
    for (int i = 0; i < 4; i++) { key[i] = (uint8_t)rand(); }
    uint8_t hdr[6] = { 0x89, 0x80, key[0], key[1], key[2], key[3] };
    ssize_t r = send(s_fd, hdr, sizeof hdr, MSG_NOSIGNAL);
    if (r < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
    return 0;
}

/* Flush the pending TX pipeline. EAGAIN/EINPROGRESS => return 0 (keeps the
 * remaining bytes queued). Hard error => -1. */
static int ws_flush_tx(void)
{
    while (s_tx_off < s_tx_len) {
        ssize_t n = send(s_fd, s_tx + s_tx_off, s_tx_len - s_tx_off,
                         MSG_NOSIGNAL);
        if (n > 0) {
            s_tx_off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        }
        if (n < 0 && errno == EINPROGRESS) {
            return 0;
        }
        return -1;
    }
    return 0;
}

/* Flush the handshake pipeline. Same contract as ws_flush_tx(). */
static int ws_flush_handshake(void)
{
    while (s_hs_off < s_hs_len) {
        ssize_t n = send(s_fd, s_hs + s_hs_off, s_hs_len - s_hs_off,
                         MSG_NOSIGNAL);
        if (n > 0) {
            s_hs_off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                      errno == EINPROGRESS)) {
            return 0;
        }
        return -1;
    }
    return 0;
}

/* Non-blocking recv into s_rx. Returns 0 on success. Returns -1 ONLY for a
 * fatal error (clean EOF / real socket error) — never for a full ring.
 * Backpressure contract: when the ring holds unconsumed bytes we stop
 * reading and return 0. The caller (poll_frame) keeps parsing the buffered
 * bytes, so the ring drains one complete frame per call; the kernel socket
 * buffer backs up until then, which throttles the server instead of
 * silently dropping frames. A partially-received frame is never discarded
 * here or in the parser: s_rx_off only advances past bytes that were fully
 * parsed. Must keep the caller inside poll_frame. */
static int ws_recv_available(void)
{
    for (;;) {
        size_t live = s_rx_len - s_rx_off;
        if (s_rx_off > 0) {
            memmove(s_rx, s_rx + s_rx_off, live);
            s_rx_len = live;
            s_rx_off = 0;
        }
        if (s_rx_len >= sizeof s_rx) {
            return 0;   /* ring full — stop reading (backpressure) */
        }
        ssize_t n = recv(s_fd, s_rx + s_rx_len, sizeof s_rx - s_rx_len, 0);
        if (n > 0) {
            s_rx_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            return -1;   /* clean EOF */
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        if (errno == EINPROGRESS) {
            return 0;
        }
        return -1;
    }
}

/* Compact the RX ring; return the number of live bytes. */
static size_t ws_compact(void)
{
    size_t live = s_rx_len - s_rx_off;
    if (s_rx_off > 0) {
        memmove(s_rx, s_rx + s_rx_off, live);
        s_rx_len = live;
        s_rx_off = 0;
    }
    return live;
}

/* ---- the API ------------------------------------------------------------ */

int hal_ws_connect(const char *url)
{
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        (void)url;   /* the test forces the state machine itself */
        return 0;
    }
#endif
    hal_ws_close();

    char host[128] = "";
    char path[256] = "/";
    int port = 80;
    if (ws_parse_url(url, host, sizeof host, &port, path, sizeof path) != 0) {
        s_state = HAL_WS_CLOSED;
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        s_state = HAL_WS_ERROR;
        return -2;
    }

    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);

    /* M28(d): getaddrinfo() blocks the calling thread for the duration of
     * a DNS lookup. Every real deployment address is a literal IP (the
     * relay is reached over Tailscale), so resolve literal IPv4 without
     * the resolver at all. Hostnames still take one blocking lookup per
     * connect attempt, on the thread calling hal_ws_connect; the ESP32
     * backend hands resolution to the websocket client's own task, so the
     * device UI thread never blocks on DNS either way. */
    struct in_addr lit;
    int rc;
    if (inet_pton(AF_INET, host, &lit) == 1) {
        struct sockaddr_in direct;
        memset(&direct, 0, sizeof direct);
        direct.sin_family = AF_INET;
        direct.sin_addr = lit;
        direct.sin_port = htons((uint16_t)port);
        rc = connect(fd, (struct sockaddr *)&direct, sizeof direct);
    } else {
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = NULL;
        int gai = getaddrinfo(host, port_str, &hints, &res);
        if (gai != 0 || res == NULL) {
            close(fd);
            s_state = HAL_WS_ERROR;
            return -3;
        }
        rc = connect(fd, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);
    }
    if (rc != 0 && errno != EINPROGRESS) {
        close(fd);
        s_state = HAL_WS_ERROR;
        return -4;
    }

    s_fd = fd;
    s_connecting = 1;

    unsigned char raw[16];
    for (int i = 0; i < 16; i++) { raw[i] = (uint8_t)rand(); }
    char b64[32];
    ws_base64(raw, 16, b64);
    int rl = snprintf(s_hs, sizeof s_hs,
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "\r\n",
                      path, host, port, b64);
    if (rl < 0 || (size_t)rl >= sizeof s_hs) {
        close(s_fd);
        s_fd = -1;
        s_state = HAL_WS_ERROR;
        return -5;
    }
    s_hs_len = (size_t)rl;
    s_hs_off = 0;
    s_state = HAL_WS_CONNECTING;
    return 0;
}

int hal_ws_send_text(const char *data, size_t len)
{
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        if (data == NULL && len > 0) {
            return -1;
        }
        if (len > 16000) {
            return -1;
        }
        ws_test_tx_record(data, len);
        return 0;
    }
#endif
    if (s_state != HAL_WS_OPEN || s_fd < 0) {
        return -1;
    }
    if (data == NULL && len > 0) {
        return -1;
    }
    if (len > 16000) {
        return -1;   /* documented payload cap; s_tx would overflow */
    }
    if (s_tx_off < s_tx_len) {
        return -1;   /* TX pipeline already busy */
    }

    uint8_t hdr[14];
    size_t hl = 0;
    hdr[hl++] = 0x81;   /* FIN | TEXT */
    if (len < 126) {
        hdr[hl++] = (unsigned char)(0x80 | (unsigned char)len);
    } else {
        hdr[hl++] = 0x80 | 126;
        hdr[hl++] = (unsigned char)((uint16_t)len >> 8);
        hdr[hl++] = (unsigned char)((uint16_t)len & 0xFF);
    }
    uint8_t mask_key[4];
    for (int i = 0; i < 4; i++) { mask_key[i] = (uint8_t)rand(); }
    memcpy(hdr + hl, mask_key, 4);
    hl += 4;

    memcpy(s_tx, hdr, hl);
    size_t pos = hl;
    for (size_t i = 0; i < len; i++) {
        s_tx[pos++] = (unsigned char)((unsigned char)data[i] ^ mask_key[i & 3]);
    }
    s_tx_len = pos;
    s_tx_off = 0;

    /* Try to flush immediately; poll_frame() retries anything unsent. */
    if (ws_flush_tx() != 0) {
        s_tx_len = 0;
        s_tx_off = 0;
        ws_fail(HAL_WS_ERROR);
        return -1;
    }
    return 0;
}

int hal_ws_poll_frame(char *out, size_t cap, int *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        (void)out; (void)cap;   /* no sockets, no inbound frames */
        return 0;
    }
#endif
    if (s_fd < 0) {
        /* State says CONNECTING but no fd exists — stale; fail it. */
        if (s_state == HAL_WS_CONNECTING) {
            s_state = HAL_WS_ERROR;
        }
        return (s_state == HAL_WS_OPEN) ? 0 : -1;
    }

    /* --- CONNECTING: flush handshake, advance connect, parse 101 ------ */
    if (s_state == HAL_WS_CONNECTING) {
        if (ws_flush_handshake() != 0) {
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        if (s_connecting) {
            int err = 0;
            socklen_t errlen = sizeof err;
            if (getsockopt(s_fd, SOL_SOCKET, SO_ERROR, &err, &errlen) == 0) {
                if (err != 0) {
                    ws_fail(HAL_WS_ERROR);
                    return -1;
                }
                s_connecting = 0;
            }
        }
        if (ws_recv_available() != 0) {
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        /* M28(b): bounded handshake scan. strstr() on the ring would read
         * past the received bytes — into stale bytes left by a previous
         * connection (the ring is never zeroed), and on a ring full of
         * non-NUL bytes, past the ring itself (ASan: global-buffer-
         * overflow). Only s_rx[0..s_rx_len) is live; compact first so the
         * invariant is explicit rather than incidental. */
        ws_compact();
        const char *hstart = (const char *)s_rx;
        size_t live = s_rx_len;
        const char *hfound = NULL;
        for (size_t i = 0; i + 4 <= live; i++) {
            if (memcmp(hstart + i, "\r\n\r\n", 4) == 0) {
                hfound = hstart + i;
                break;
            }
        }
        if (hfound == NULL) {
            if (live > 3600) {
                ws_fail(HAL_WS_ERROR);   /* handshake never completed */
                return -1;
            }
            return 0;
        }
        size_t hdr_end = (size_t)(hfound - hstart) + 4;
        /* The status line must carry "101" — searched inside the header
         * window only, never past it. */
        int got_101 = 0;
        for (size_t i = 0; i + 3 <= hdr_end; i++) {
            if (memcmp(hstart + i, "101", 3) == 0) {
                got_101 = 1;
                break;
            }
        }
        if (!got_101) {
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        if (s_rx_len >= hdr_end) {
            size_t live_after = s_rx_len - hdr_end;
            memmove(s_rx, s_rx + hdr_end, live_after);
            s_rx_len = live_after;
            s_rx_off = 0;
        }
        s_connecting = 0;
        s_state = HAL_WS_OPEN;
        /* fall through to frame parsing */
    }

    /* --- OPEN: flush pending TX and recv ----------------------------- */
    if (s_state == HAL_WS_OPEN) {
        if (ws_flush_tx() != 0) {
            s_tx_len = 0;
            s_tx_off = 0;
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        if (ws_recv_available() != 0) {
            /* EOF or a hard recv error: remember it and continue — the
             * parser below still drains every complete frame left in the
             * ring (a partially received frame is never discarded); only an
             * empty ring or an un-completable remainder tears down. */
            s_eof = 1;
        }
    }

    if (s_state != HAL_WS_OPEN) {
        return 0;
    }

    /* State machine always advances; parsing needs out. */
    if (!out || cap < 1) {
        ws_compact();
        return 0;
    }

    /* Parse frames out of s_rx. One emission per call. */
    for (;;) {
        if (s_rx_len - s_rx_off < 2) {
            ws_compact();
            if (s_eof) {
                ws_fail(HAL_WS_CLOSED);
                return -1;
            }
            return 0;
        }
        const uint8_t *frame = s_rx + s_rx_off;
        uint8_t b0 = frame[0];
        uint8_t b1 = frame[1];
        int fin = (b0 & 0x80) != 0;
        int op = b0 & 0x0F;
        int masked = (b1 & 0x80) != 0;
        uint64_t len = b1 & 0x7F;
        size_t hdr_len = 2;
        if (len == 126) {
            if (s_rx_len - s_rx_off < 4) {
                if (s_eof) { ws_fail(HAL_WS_CLOSED); return -1; }
                return 0;
            }
            len = ((uint64_t)frame[2] << 8) | frame[3];
            hdr_len = 4;
        } else if (len == 127) {
            if (s_rx_len - s_rx_off < 10) {
                if (s_eof) { ws_fail(HAL_WS_CLOSED); return -1; }
                return 0;
            }
            len = ((uint64_t)frame[2] << 56) | ((uint64_t)frame[3] << 48) |
                  ((uint64_t)frame[4] << 40) | ((uint64_t)frame[5] << 32) |
                  ((uint64_t)frame[6] << 24) | ((uint64_t)frame[7] << 16) |
                  ((uint64_t)frame[8] << 8) | (uint64_t)frame[9];
            hdr_len = 10;
        }
        size_t mask_len = masked ? 4 : 0;
        size_t payload_total = hdr_len + mask_len + (size_t)len;
        if (s_rx_len - s_rx_off < payload_total) {
            if (s_eof) {
                /* Never completed: the server closed mid-frame — a complete
                 * frame is missing. Tear down rather than wait forever. */
                ws_fail(HAL_WS_CLOSED);
                return -1;
            }
            return 0;   /* incomplete frame — wait */
        }
        if (len > 0xFFFFFFFFULL) {
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        const uint8_t *payload = frame + hdr_len + mask_len;
        const uint8_t *mask = masked ? (const uint8_t *)(frame + hdr_len) : NULL;

        /* Control frames */
        if (op == 0x8) {   /* CLOSE */
            s_rx_off += payload_total;
            ws_send_close_frame();
            ws_fail(HAL_WS_CLOSED);
            return -1;
        }
        if (op == 0x9) {   /* PING -> masked PONG (courtesy) */
            size_t n = (size_t)len;
            if (n > sizeof s_scratch) {
                s_rx_off += payload_total;
                continue;
            }
            if (masked) {
                for (size_t i = 0; i < n; i++) {
                    s_scratch[i] = payload[i] ^ mask[i & 3];
                }
            } else {
                memcpy(s_scratch, payload, n);
            }
            ws_send_pong(s_scratch, n);
            s_rx_off += payload_total;
            continue;
        }
        if (op == 0xA) {   /* PONG */
            s_rx_off += payload_total;
            continue;
        }
        if (op != 0x1 && op != 0x0) {
            /* Unknown opcode: protocol error */
            s_rx_off += payload_total;
            ws_fail(HAL_WS_ERROR);
            return -1;
        }

        /* Non-masked or masked payload: copy into s_scratch for a
         * consistent unmasked view (bounded). */
        size_t n = (size_t)len;
        const uint8_t *src = payload;
        if (masked) {
            if (n > sizeof s_scratch) {
                ws_fail(HAL_WS_ERROR);
                return -1;
            }
            for (size_t i = 0; i < n; i++) {
                s_scratch[i] = payload[i] ^ mask[i & 3];
            }
            src = s_scratch;
        }

        if (op == 0x0) {
            /* Continuation frame. M28(a): FIN decides message completion
             * here. N26(c): a CONT with NO open message is an orphan —
             * RFC 6455 §5.4 forbids it; pre-fix it emitted as a message
             * of its own. Protocol error: tear down. */
            if (!s_frag_active) {
                ws_fail(HAL_WS_ERROR);
                return -1;
            }
            if (s_reassembly_len + n > sizeof s_reassembly) {
                ws_fail(HAL_WS_ERROR);
                return -1;
            }
            memcpy(s_reassembly + s_reassembly_len, src, n);
            s_reassembly_len += n;
            s_rx_off += payload_total;
            if (!fin) {
                continue;
            }
            /* Final fragment: the message is complete. */
            size_t total = s_reassembly_len;
            s_reassembly_len = 0;
            s_frag_active = 0;
            if (total == 0) {
                /* N26(a): an empty message (e.g. TEXT(fin=0) + empty
                 * CONT(fin=1)) completes but carries nothing — not
                 * emitted (hal_ws.h contract; every backend agrees). */
                continue;
            }
            if (total >= cap) {
                /* Does not fit out (payload + NUL): dropped per the
                 * fragmented-message contract; the ring keeps draining. */
                if (s_eof) { ws_fail(HAL_WS_CLOSED); return -1; }
                continue;
            }
            memcpy(out, s_reassembly, total);
            out[total] = '\0';
            if (out_len) {
                *out_len = (int)total;
            }
            return 1;
        }

        /* op == 0x1 (TEXT) */
        s_rx_off += payload_total;
        if (s_frag_active) {
            /* N26(c): a new data frame mid-fragment — RFC 6455 §5.4
             * protocol error. Pre-fix it silently concatenated into the
             * open message. */
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        if (fin) {
            if (n == 0) {
                /* N26(a): an empty text message completes but carries
                 * nothing — not emitted (hal_ws.h contract). */
                continue;
            }
            if (n >= cap) {
                /* M28(c): a frame is emitted only when payload + NUL fits
                 * out (payload <= cap - 1); n == cap would write out[cap],
                 * one byte past the caller's buffer. Keep the frame in the
                 * ring (do not consume it blindly): report "not ready" so
                 * the caller can size the buffer correctly. With EOF this
                 * is a fatal protocol state. */
                s_rx_off -= payload_total;
                if (s_eof) { ws_fail(HAL_WS_CLOSED); return -1; }
                return 0;
            }
            memcpy(out, src, n);
            out[n] = '\0';
            if (out_len) {
                *out_len = (int)n;
            }
            return 1;
        }
        /* fin == 0: the first fragment of a new message. */
        if (n > sizeof s_reassembly) {
            ws_fail(HAL_WS_ERROR);
            return -1;
        }
        memcpy(s_reassembly, src, n);
        s_reassembly_len = n;
        s_frag_active = 1;
        continue;
    }
}

void hal_ws_close(void)
{
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        s_test_state = HAL_WS_CLOSED;
        return;
    }
#endif
    if (s_fd >= 0) {
        if (s_state == HAL_WS_OPEN || s_state == HAL_WS_CONNECTING) {
            ws_send_close_frame();
        }
        close(s_fd);
        s_fd = -1;
    }
    s_connecting = 0;
    s_hs_len = 0;
    s_hs_off = 0;
    s_tx_len = 0;
    s_tx_off = 0;
    ws_reset_rx();
    s_eof = 0;
    s_state = HAL_WS_CLOSED;
}

hal_ws_state_t hal_ws_state(void)
{
#ifdef TEST_HOOKS
    if (s_test_enabled) {
        return s_test_state;
    }
#endif
    return s_state;
}
