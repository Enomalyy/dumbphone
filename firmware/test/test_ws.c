/* test_ws.c — hal_ws POSIX loopback and the WebSocket message-assembly
 * tests. Split from test_host.c by subsystem (local track); shared
 * declarations live in test_host_internal.h. Pure code-move. */
#include "test_host_internal.h"

/* ---------------------------------------------------------------------- */
/* hal_ws_posix — a loopback RFC 6455 handshake + frame exchange         */
/* (Phase 3, item 1). One process: listen on 127.0.0.1:0, then connect   */
/* with hal_ws_connect(), answer the handshake server-side, then verify  */
/* a masked client->server text frame and a server->client text frame,  */
/* and the teardown on CLOSE.                                            */
/* ---------------------------------------------------------------------- */
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <hal/hal_ws.h>
#include <hal/ws_msg_asm.h>   /* M28(e): the ESP32 fragmentation state machine */
#include <hal/ws_rx_session.h> /* S7a/N1: the extracted RX session (ring + assembler) */
#include <hal/ws_tx_queue.h>   /* S7a/N4+N13: the extracted TX queue (auth gate, deferred frames) */

void test_hal_ws_posix_loopback(void)
{
    CHECK(hal_ws_connect("not-a-url") < 0,
          "hal_ws loopback: bad URL rejected");
    CHECK(hal_ws_state() == HAL_WS_CLOSED,
          "hal_ws loopback: bad URL leaves state CLOSED");
    CHECK(hal_ws_send_text("x", 1) < 0,
          "hal_ws loopback: send on closed socket rejected");

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "hal_ws loopback: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0,
          "hal_ws loopback: bind");
    CHECK(listen(lfd, 1) == 0, "hal_ws loopback: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0,
          "hal_ws loopback: getsockname");
    int port = ntohs(sa.sin_port);

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "hal_ws loopback: connect initiated");
    CHECK(hal_ws_state() == HAL_WS_CONNECTING,
          "hal_ws loopback: state CONNECTING");

    int conn = -1;
    char req[1024];
    size_t req_len = 0;
    int handshake_sent = 0;
    char out[256];
    int out_len = 0;
    int open_ok = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !open_ok; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        if (conn < 0) {
            conn = accept(lfd, NULL, NULL);
            if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                conn = -1;
            }
        }
        if (conn >= 0 && !handshake_sent) {
            char buf[512];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof req - req_len;
                if ((size_t)n <= room) {
                    memcpy(req + req_len, buf, (size_t)n);
                    req_len += (size_t)n;
                    if (strstr((const char *)req, "\r\n\r\n") != NULL) {
                        static const char resp[] =
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                            "\r\n";
                        send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
                        handshake_sent = 1;
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        if (hal_ws_state() == HAL_WS_OPEN) {
            open_ok = 1;
        }
        usleep(1000);
    }
    CHECK(open_ok, "hal_ws loopback: handshake completes to OPEN");

    /* --- masked client->server text frame --- */
    CHECK(hal_ws_state() == HAL_WS_OPEN &&
          hal_ws_send_text("ping", 4) == 0,
          "hal_ws loopback: send initiated");

    int verified = 0;
    char frame_buf[128];
    size_t frame_len = 0;
    for (int i = 0; i < 5000 && !verified; i++) {
        if (conn >= 0) {
            char buf[128];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof frame_buf - frame_len;
                if ((size_t)n <= room) {
                    memcpy(frame_buf + frame_len, buf, (size_t)n);
                    frame_len += (size_t)n;
                    if (frame_len >= 6) {
                        uint8_t b0 = (uint8_t)frame_buf[0];
                        uint8_t b1 = (uint8_t)frame_buf[1];
                        int masked = b1 & 0x80;
                        uint8_t len = b1 & 0x7F;
                        if (b0 == 0x81 && masked && len == 4 &&
                            frame_len >= (size_t)(2 + 4 + 4)) {
                            const uint8_t *key = (const uint8_t *)(frame_buf + 2);
                            const uint8_t *payload = (const uint8_t *)(frame_buf + 6);
                            uint8_t unmasked[4];
                            for (int j = 0; j < 4; j++) {
                                unmasked[j] = payload[j] ^ key[j & 3];
                            }
                            if (memcmp(unmasked, "ping", 4) == 0) {
                                verified = 1;
                            }
                        }
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        usleep(1000);
    }
    CHECK(verified, "hal_ws loopback: masked ping frame verified");

    /* --- server->client text frame --- */
    const char *msg = "hello from server";
    size_t msglen = strlen(msg);
    char sframe[64];
    sframe[0] = (char)0x81;
    sframe[1] = (char)(uint8_t)msglen;
    memcpy(sframe + 2, msg, msglen);
    ssize_t wr = send(conn, sframe, 2 + msglen, MSG_NOSIGNAL);
    CHECK(wr == (ssize_t)(2 + msglen), "hal_ws loopback: server frame sent");

    int got = 0;
    for (int i = 0; i < 5000 && !got; i++) {
        int r = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (r > 0 && (size_t)out_len == msglen &&
            memcmp(out, msg, msglen) == 0) {
            got = 1;
        }
        usleep(1000);
    }
    CHECK(got, "hal_ws loopback: server text frame received");

    /* --- CLOSE frame: state must tear down --- */
    {
        static const unsigned char close_f[2] = { 0x88, 0x00 };
        (void)send(conn, close_f, sizeof close_f, MSG_NOSIGNAL);
    }
    int closed = 0;
    for (int i = 0; i < 5000; i++) {
        int r = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (r < 0) {
            closed = 1;
            break;
        }
        usleep(1000);
    }
    CHECK(closed, "hal_ws loopback: CLOSE frame tears down");
    CHECK(hal_ws_state() == HAL_WS_CLOSED,
          "hal_ws loopback: state CLOSED after CLOSE");

    if (conn >= 0) {
        close(conn);
    }
    close(lfd);
}

/* === RX backpressure (the burst fix) =================================================
 * A second loopback harness on top of the same socket path: the server pushes
 * many frames totalling more than the 32 KB RX ring while the consumer polls
 * slowly. The client must not drop the connection, must not lose or
 * corrupt any frame, and must keep state OPEN. The ring is never enlarged —
 * the consumer drains by parsing one complete frame per call.
 *
 * Server thread: accept, answer the handshake, then send 150 frames of
 * 200 payload bytes (~31 KB + 4-byte seq header each = ~45 KB total,
 * exceeding the 32 KB ring) with plain blocking send(). The client reads
 * slowly (usleep per poll tick) so the kernel/ring backs up and backpressure
 * kicks in. Every frame carries a 4-byte big-endian sequence prefix; the
 * client verifies count, order and content.
 */
#define BP_PAYLOAD 200
#define BP_COUNT   200

typedef struct {
    int lfd;
    volatile int send_done;
} bp_server_args;

static void *bp_server_thread(void *arg)
{
    bp_server_args *a = (bp_server_args *)arg;
    int conn = -1;
    for (int i = 0; i < 5000 && conn < 0; i++) {
        conn = accept(a->lfd, NULL, NULL);
        if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            conn = -1;
            break;
        }
        usleep(2000);
    }
    if (conn < 0) {
        return NULL;
    }
    /* Answer the HTTP 101 handshake. */
    char req[1024];
    size_t req_len = 0;
    for (int i = 0; i < 5000 && !strstr((const char *)req, "\r\n\r\n"); i++) {
        char buf[512];
        ssize_t n = recv(conn, buf, sizeof buf, 0);
        if (n <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            close(conn);
            return NULL;
        }
        size_t room = sizeof req - req_len;
        if ((size_t)n <= room) {
            memcpy(req + req_len, buf, (size_t)n);
            req_len += (size_t)n;
        }
    }
    static const char resp[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
        "\r\n";
    (void)send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);

    /* Send the frames — blocking, so a full kernel buffer / client ring
     * throttles the server. send() may return partial; retry. */
    for (int i = 0; i < BP_COUNT; i++) {
        uint8_t frame[4 + BP_PAYLOAD];
        frame[0] = 0x81;                     /* FIN|TEXT */
        /* len = BP_PAYLOAD (>= 126): unmasked 16-bit header */
        uint16_t len = BP_PAYLOAD;
        frame[1] = 0x7E;                     /* 126, unmasked */
        frame[2] = (uint8_t)(len >> 8);
        frame[3] = (uint8_t)(len & 0xFF);
        frame[4] = (uint8_t)((i >> 24) & 0xFF);
        frame[5] = (uint8_t)((i >> 16) & 0xFF);
        frame[6] = (uint8_t)((i >> 8) & 0xFF);
        frame[7] = (uint8_t)(i & 0xFF);
        for (size_t j = 8; j < sizeof frame; j++) {
            frame[j] = (uint8_t)(0x41 + ((j - 8) % 26));
        }
        size_t remaining = sizeof frame;
        const uint8_t *p = frame;
        while (remaining > 0) {
            ssize_t n = send(conn, p, remaining, MSG_NOSIGNAL);
            if (n > 0) {
                p += n;
                remaining -= (size_t)n;
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                usleep(1000);
                continue;
            }
            close(conn);
            return NULL;
        }
    }
    close(conn);
    a->send_done = 1;
    return NULL;
}

static int g_bp_got = 0;
static int g_bp_mismatch = 0;

/* Shared verification for both the handshake loop (which must also drain
 * complete frames that land in the same poll) and the main slow-poll loop. */
static void bp_verify_frame(char *out, int out_len)
{
    if (g_bp_mismatch || out_len != BP_PAYLOAD) {
        if (!g_bp_mismatch) g_bp_mismatch = 1;
        return;
    }
    uint32_t seq = ((uint8_t)out[0] << 24) | ((uint8_t)out[1] << 16) |
                   ((uint8_t)out[2] << 8) | (uint8_t)out[3];
    if ((int)seq != g_bp_got) {
        g_bp_mismatch = 1;
        return;
    }
    for (size_t j = 4; j < (size_t)out_len; j++) {
        uint8_t expected_fill = (uint8_t)(0x41 + ((j - 4) % 26));
        if ((uint8_t)out[j] != expected_fill) {
            g_bp_mismatch = 1;
            break;
        }
    }
    if (g_bp_mismatch) {
        return;
    }
    g_bp_got++;
}

void test_hal_ws_posix_backpressure(void)
{
    g_bp_got = 0;
    g_bp_mismatch = 0;
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "backpressure: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0, "backpressure: bind");
    CHECK(listen(lfd, 1) == 0, "backpressure: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0, "backpressure: getsockname");
    int port = ntohs(sa.sin_port);

    bp_server_args args;
    args.lfd = lfd;
    args.send_done = 0;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, bp_server_thread, &args) == 0,
          "backpressure: server thread spawned");

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "backpressure: connect initiated");

    char out[BP_PAYLOAD + 16];
    int out_len = 0;
    int open_ok = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !open_ok; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc > 0) {
            bp_verify_frame(out, out_len);   /* frames can land during handshake */
        }
        if (hal_ws_state() == HAL_WS_OPEN) {
            open_ok = 1;
        }
        usleep(1000);
    }
    CHECK(open_ok, "backpressure: handshake completes to OPEN");
    CHECK(!g_bp_mismatch, "backpressure: no frame corrupted during the handshake");

    /* The server pushes ~45 KB of frames; poll slowly and verify every
     * one of them arrived, in order, with no corruption and no drop. */
    int dropped_mid_burst = 0;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (g_bp_got < BP_COUNT) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - t0.tv_sec >= 20) {
            break;
        }
        int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc > 0) {
            bp_verify_frame(out, out_len);
        }
        if (hal_ws_state() != HAL_WS_OPEN && g_bp_got < BP_COUNT) {
            dropped_mid_burst = 1;
            break;
        }
        usleep(2000);   /* slow consumer — force backpressure */
    }
    CHECK(g_bp_got == BP_COUNT, "backpressure: every frame received (none dropped)");
    CHECK(g_bp_mismatch == 0, "backpressure: no frame was corrupted (count, order, content)");
    CHECK(!dropped_mid_burst, "backpressure: the connection never dropped mid-burst");

    /* The server thread must see every frame sent (or be blocked on a full
     * buffer, which means the client can never complete — that is the bug). */
    int waited = 0;
    while (!args.send_done && ++waited < 2000) {
        usleep(10000);
    }
    CHECK(args.send_done, "backpressure: server completed the whole burst with a slow consumer");

    hal_ws_close();
    pthread_join(th, NULL);
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* M28(a): the fragmented-message contract. The server sends ONE message   */
/* as TEXT(fin=0) + CONT(fin=1), then a second complete message. The       */
/* client must emit exactly two frames — "frag-A-B" and "second" — never   */
/* a concatenation of the two, and never hang waiting for a fragment that  */
/* already arrived. (Pre-fix the CONT(fin=1) fragment was buffered like    */
/* any continuation, so message 1 never completed; message 2's TEXT frame  */
/* completed it by concatenation.)                                         */
/* ---------------------------------------------------------------------- */
void test_hal_ws_posix_fragmented(void)
{
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "fragmented: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0, "fragmented: bind");
    CHECK(listen(lfd, 1) == 0, "fragmented: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0,
          "fragmented: getsockname");
    int port = ntohs(sa.sin_port);

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "fragmented: connect initiated");

    int conn = -1;
    char req[1024];
    size_t req_len = 0;
    int handshake_sent = 0;
    char out[256];
    int out_len = 0;
    int open_ok = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !open_ok; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        if (conn < 0) {
            conn = accept(lfd, NULL, NULL);
            if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                conn = -1;
            }
        }
        if (conn >= 0 && !handshake_sent) {
            char buf[512];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof req - req_len;
                if ((size_t)n <= room) {
                    memcpy(req + req_len, buf, (size_t)n);
                    req_len += (size_t)n;
                    if (strstr((const char *)req, "\r\n\r\n") != NULL) {
                        static const char resp[] =
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                            "\r\n";
                        send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
                        handshake_sent = 1;
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        if (hal_ws_state() == HAL_WS_OPEN) {
            open_ok = 1;
        }
        usleep(1000);
    }
    CHECK(open_ok, "fragmented: handshake completes to OPEN");
    CHECK(hal_ws_state() == HAL_WS_OPEN, "fragmented: state OPEN before the wire bytes");

    /* One message as TEXT(fin=0) + CONT(fin=1), then a second message —
     * all three frames in a single TCP write so the parser sees them
     * together (the pre-fix bug is intra-burst, not a timing artefact). */
    static const uint8_t wire[] = {
        0x01, 6, 'f', 'r', 'a', 'g', '-', 'A',   /* TEXT, fin=0: "frag-A" */
        0x80, 2, '-', 'B',                       /* CONT, fin=1: "-B"     */
        0x81, 6, 's', 'e', 'c', 'o', 'n', 'd',   /* TEXT, fin=1: "second" */
    };
    ssize_t wr = send(conn, wire, sizeof wire, MSG_NOSIGNAL);
    CHECK(wr == (ssize_t)sizeof wire, "fragmented: wire bytes sent");

    char got[2][64];
    int got_len[2] = { 0, 0 };
    int nframes = 0;
    int done = 0;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !done; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 3) {
            break;
        }
        int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc > 0) {
            if (nframes < 2) {
                size_t cl = (size_t)out_len < sizeof got[0] ? (size_t)out_len : sizeof got[0];
                memcpy(got[nframes], out, cl);
                got_len[nframes] = (int)cl;
            }
            nframes++;
            if (nframes >= 2) {
                done = 1;
            }
        }
        usleep(1000);
    }
    CHECK(nframes == 2,
          "fragmented: exactly two frames emitted (no hang, no concatenation)");
    if (nframes >= 1) {
        CHECK(got_len[0] == 8 && memcmp(got[0], "frag-A-B", 8) == 0,
              "fragmented: message 1 reassembled as TEXT+CONT(fin)");
    }
    if (nframes >= 2) {
        CHECK(got_len[1] == 6 && memcmp(got[1], "second", 6) == 0,
              "fragmented: message 2 is its own frame");
    }
    /* No third frame may appear: the pre-fix bug left the reassembly
     * state desynchronised, which would desynchronise every later frame. */
    for (int i = 0; i < 20; i++) {
        int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        CHECK(rc <= 0, "fragmented: no spurious frame after the pair");
        if (rc < 0) {
            break;
        }
        usleep(1000);
    }

    hal_ws_close();
    if (conn >= 0) {
        close(conn);
    }
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* S7c/N26 scaffolding: a loopback listener + completed WebSocket handshake,
 * returning the server-side socket. The client HAL polls while the server
 * side accepts and answers the upgrade — the same dance the fragmented
 * test does inline, factored out for the N26 protocol-error tests.        */
/* ---------------------------------------------------------------------- */
static int ws_posix_open_loopback(int *lfd_out)
{
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (lfd < 0) {
        return -1;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0 ||
        listen(lfd, 1) != 0) {
        close(lfd);
        return -1;
    }
    socklen_t salen = sizeof sa;
    if (getsockname(lfd, (struct sockaddr *)&sa, &salen) != 0) {
        close(lfd);
        return -1;
    }
    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", ntohs(sa.sin_port));
    if (hal_ws_connect(url) != 0) {
        close(lfd);
        return -1;
    }
    int conn = -1;
    static char req[1024];
    size_t req_len = 0;
    int hs = 0;
    static char out[64];
    int out_len = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && hal_ws_state() != HAL_WS_OPEN; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        if (conn < 0) {
            conn = accept(lfd, NULL, NULL);
            if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                conn = -1;
            }
        }
        if (conn >= 0 && !hs) {
            char buf[512];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof req - req_len;
                if ((size_t)n <= room) {
                    memcpy(req + req_len, buf, (size_t)n);
                    req_len += (size_t)n;
                    if (strstr(req, "\r\n\r\n") != NULL) {
                        static const char resp[] =
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                            "\r\n";
                        send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
                        hs = 1;
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        usleep(1000);
    }
    *lfd_out = lfd;
    if (hal_ws_state() != HAL_WS_OPEN) {
        if (conn >= 0) {
            close(conn);
        }
        close(lfd);
        return -1;
    }
    return conn;
}

/* ---------------------------------------------------------------------- */
/* S7c/N26(c): an orphan CONT (no preceding TEXT) and a mid-fragment TEXT   */
/* are forbidden by RFC 6455 §5.4. Pre-fix the POSIX backend concatenated   */
/* both into the open (nonexistent) message: an orphan CONT(fin=1) emitted  */
/* as a message, and a mid-fragment TEXT silently joined the open fragment. */
/* Both must now be protocol errors: state HAL_WS_ERROR, poll < 0, no       */
/* frame emitted.                                                           */
/* ---------------------------------------------------------------------- */
void test_hal_ws_posix_orphan_cont(void)
{
    int lfd = -1;
    int conn = ws_posix_open_loopback(&lfd);
    CHECK(conn >= 0, "n26c: loopback open");
    if (conn < 0) {
        return;
    }
    /* CONT(fin=1, "xyz") with no TEXT before it. */
    static const uint8_t wire[] = { 0x80, 3, 'x', 'y', 'z' };
    CHECK(send(conn, wire, sizeof wire, MSG_NOSIGNAL) == (ssize_t)sizeof wire,
          "n26c: orphan CONT sent");
    static char out[64];
    int out_len = 0;
    int rc = 0;
    for (int i = 0; i < 3000; i++) {
        rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc != 0) {
            break;
        }
        usleep(1000);
    }
    CHECK(rc < 0,
          "n26c: an orphan CONT is a protocol error (poll < 0, no frame emitted)");
    CHECK(hal_ws_state() == HAL_WS_ERROR,
          "n26c: state HAL_WS_ERROR after an orphan CONT");
    hal_ws_close();
    close(conn);
    close(lfd);
}

void test_hal_ws_posix_mid_fragment_text(void)
{
    int lfd = -1;
    int conn = ws_posix_open_loopback(&lfd);
    CHECK(conn >= 0, "n26c: loopback open");
    if (conn < 0) {
        return;
    }
    /* TEXT(fin=0, "AB") then TEXT(fin=1, "CD") — a new data frame
     * mid-fragment. Pre-fix: "ABCD" emitted as one message. */
    static const uint8_t wire[] = {
        0x01, 2, 'A', 'B',
        0x81, 2, 'C', 'D',
    };
    CHECK(send(conn, wire, sizeof wire, MSG_NOSIGNAL) == (ssize_t)sizeof wire,
          "n26c: mid-fragment TEXT sent");
    static char out[64];
    int out_len = 0;
    int rc = 0;
    for (int i = 0; i < 3000; i++) {
        rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc != 0) {
            break;
        }
        usleep(1000);
    }
    CHECK(rc < 0,
          "n26c: a mid-fragment TEXT is a protocol error (no concatenation)");
    CHECK(hal_ws_state() == HAL_WS_ERROR,
          "n26c: state HAL_WS_ERROR after a mid-fragment TEXT");
    hal_ws_close();
    close(conn);
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* S7c/N26(b) parity: a 3 000 B TEXT frame reaches poll_frame() intact      */
/* through the POSIX backend. The reassembly ring already covered this;     */
/* the test pins it so the N26(b) cap changes never silently regress the    */
/* POSIX path (and proves the transport-level end of the same fix).         */
/* ---------------------------------------------------------------------- */
void test_hal_ws_posix_large_frame(void)
{
    int lfd = -1;
    int conn = ws_posix_open_loopback(&lfd);
    CHECK(conn >= 0, "n26b: loopback open");
    if (conn < 0) {
        return;
    }
    /* One TEXT(fin=1) frame, 3 000 B payload, 16-bit length encoding. */
    static uint8_t wire[4 + 3000];
    wire[0] = 0x81;                       /* FIN + TEXT */
    wire[1] = 126;                        /* 16-bit length follows */
    wire[2] = (uint8_t)((3000u >> 8) & 0xFF);
    wire[3] = (uint8_t)(3000u & 0xFF);
    for (uint32_t i = 0; i < 3000; i++) {
        wire[4 + i] = (uint8_t)('A' + (i % 26));
    }
    CHECK(send(conn, wire, sizeof wire, MSG_NOSIGNAL) == (ssize_t)sizeof wire,
          "n26b: 3 000 B frame sent");
    static char out[4608];
    int out_len = 0;
    int got = 0;
    int rc = 0;
    for (int i = 0; i < 3000 && !got; i++) {
        rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc > 0) {
            got = 1;
        } else if (rc < 0) {
            break;
        }
        usleep(1000);
    }
    CHECK(got && rc > 0, "n26b: the 3 000 B frame was delivered");
    CHECK(out_len == 3000 && memcmp(out, wire + 4, 3000) == 0,
          "n26b: the 3 000 B frame is intact");
    hal_ws_close();
    close(conn);
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* M28(b): the handshake parser must not scan past the received bytes.     */
/* The server floods the RX ring with 40 KB of 'A' — no CRLFCRLF and no    */
/* NUL anywhere in the window. Pre-fix, strstr(s_rx, "\r\n\r\n") ran off  */
/* the end of the 32 KB ring (ASan: global-buffer-overflow). Post-fix the  */
/* scan is bounded: no match + ring past the 3600-byte cap => ERROR.       */
/* ---------------------------------------------------------------------- */
typedef struct {
    int lfd;
    volatile int done;
} flood_server_args;

static void *flood_server_thread(void *arg)
{
    flood_server_args *a = (flood_server_args *)arg;
    int conn = -1;
    for (int i = 0; i < 5000 && conn < 0; i++) {
        conn = accept(a->lfd, NULL, NULL);
        if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            break;
        }
        usleep(2000);
    }
    if (conn < 0) {
        a->done = 1;
        return NULL;
    }
    /* Read the client's handshake request (bounded wait), then flood. */
    char buf[512];
    for (int i = 0; i < 100; i++) {
        ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
        if (n > 0) {
            break;
        }
        usleep(1000);
    }
    static char flood[40960];
    memset(flood, 'A', sizeof flood);
    size_t off = 0;
    while (off < sizeof flood) {
        ssize_t n = send(conn, flood + off, sizeof flood - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            usleep(1000);
            continue;
        }
        break;
    }
    close(conn);
    a->done = 1;
    return NULL;
}

void test_hal_ws_posix_handshake_no_nul(void)
{
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "hs-flood: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0, "hs-flood: bind");
    CHECK(listen(lfd, 1) == 0, "hs-flood: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0,
          "hs-flood: getsockname");
    int port = ntohs(sa.sin_port);

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "hs-flood: connect initiated");

    flood_server_args args;
    args.lfd = lfd;
    args.done = 0;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, flood_server_thread, &args) == 0,
          "hs-flood: server thread");

    char out[256];
    int out_len = 0;
    int rc = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        rc = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (rc < 0) {
            break;
        }
        usleep(1000);
    }
    CHECK(rc < 0, "hs-flood: a handshake that never completes tears down");
    CHECK(hal_ws_state() == HAL_WS_ERROR,
          "hs-flood: state ERROR after the never-completing handshake");

    hal_ws_close();
    pthread_join(th, NULL);
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* M28(c): a frame whose payload exactly fills cap must never write        */
/* out[cap]. The contract: a message is emitted only when payload + NUL    */
/* fits out (payload <= cap - 1). A single frame that does not fit is      */
/* kept in the ring (poll reports "not ready" — backpressure); a           */
/* fragmented message that does not fit is dropped and the ring keeps      */
/* draining. Pre-fix the guards were n > cap / total > cap, so the == cap  */
/* case wrote the NUL one byte past the caller's buffer (ASan:             */
/* stack-buffer-overflow).                                                 */
/* ---------------------------------------------------------------------- */
void test_hal_ws_posix_exact_cap_frame(void)
{
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "exact-cap: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0, "exact-cap: bind");
    CHECK(listen(lfd, 1) == 0, "exact-cap: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0,
          "exact-cap: getsockname");
    int port = ntohs(sa.sin_port);

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "exact-cap: connect initiated");

    int conn = -1;
    char req[1024];
    size_t req_len = 0;
    int handshake_sent = 0;
    char out[64];                 /* cap == 64: the frames below fill it exactly */
    int out_len = 0;
    int open_ok = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !open_ok; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        if (conn < 0) {
            conn = accept(lfd, NULL, NULL);
            if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                conn = -1;
            }
        }
        if (conn >= 0 && !handshake_sent) {
            char buf[512];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof req - req_len;
                if ((size_t)n <= room) {
                    memcpy(req + req_len, buf, (size_t)n);
                    req_len += (size_t)n;
                    if (strstr((const char *)req, "\r\n\r\n") != NULL) {
                        static const char resp[] =
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                            "\r\n";
                        send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
                        handshake_sent = 1;
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        if (hal_ws_state() == HAL_WS_OPEN) {
            open_ok = 1;
        }
        usleep(1000);
    }
    CHECK(open_ok, "exact-cap: handshake completes to OPEN");

    /* 1. A fragmented message whose total == cap is dropped (not emitted),
     * and the ring keeps draining: the next message arrives alone.
     * Pre-fix the CONT(fin=1) fragment was buffered like any continuation,
     * so the marker TEXT frame "completed" the 67-byte message and the
     * whole thing was dropped — the marker never arrived. */
    {
        uint8_t f[2 + 40 + 2 + 24 + 2 + 3];
        size_t o = 0;
        f[o++] = 0x01; f[o++] = 40;  memset(f + o, 'Y', 40);  o += 40;  /* TEXT fin=0 */
        f[o++] = 0x80; f[o++] = 24;  memset(f + o, 'Z', 24);  o += 24;  /* CONT fin=1, total 64 == cap */
        f[o++] = 0x81; f[o++] = 3;   memcpy(f + o, "abc", 3); o += 3;   /* TEXT fin=1 */
        ssize_t wr = send(conn, f, o, MSG_NOSIGNAL);
        CHECK(wr == (ssize_t)o, "exact-cap: fragmented+marker bytes sent");
        int got = 0;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (int i = 0; i < 3000 && !got; i++) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec >= 3) {
                break;
            }
            int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
            if (rc > 0 && out_len == 3 && memcmp(out, "abc", 3) == 0) {
                got = 1;
            }
            usleep(1000);
        }
        CHECK(got, "exact-cap: fragmented total == cap is dropped; the next message arrives alone");
    }

    /* 2. A single frame whose payload == cap is never emitted: it stays in
     * the ring (backpressure), so neither it nor the marker behind it is
     * ever reported. Pre-fix the n == cap frame was emitted after writing
     * out[64] — the byte past the caller's buffer. */
    {
        uint8_t f[2 + 64 + 2 + 2];
        f[0] = 0x81; f[1] = 64;
        memset(f + 2, 'X', 64);
        f[66] = 0x81; f[67] = 2; f[68] = 'o'; f[69] = 'k';
        ssize_t wr = send(conn, f, sizeof f, MSG_NOSIGNAL);
        CHECK(wr == (ssize_t)sizeof f, "exact-cap: oversized+marker frame sent");
        int emitted = 0;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (int i = 0; i < 2000; i++) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec >= 2) {
                break;
            }
            int rc = hal_ws_poll_frame(out, sizeof out, &out_len);
            if (rc > 0) {
                emitted = 1;
                break;
            }
            usleep(1000);
        }
        CHECK(!emitted,
              "exact-cap: payload == cap is never emitted (stays in ring; no write past out[cap])");
    }

    hal_ws_close();
    if (conn >= 0) {
        close(conn);
    }
    close(lfd);
}

/* ---------------------------------------------------------------------- */
/* M28(e): the message-assembly state machine extracted from the ESP32      */
/* backend (hal/ws_msg_asm.h). A fragmented message completes only on the   */
/* fin=1 chunk of its last frame. Pre-fix the ESP32 condition was           */
/* `fin || payload complete` — every frame's payload completes on its own,  */
/* so a fragmented message was truncated to its first fragment and later    */
/* fragments were dropped as orphans. Feeding the pre-fix condition the     */
/* sequence below completes after the FIRST chunk (test fails: the first    */
/* feed returns COMPLETE, not PARTIAL).                                     */
/* ---------------------------------------------------------------------- */
void test_ws_msg_asm_fragmented(void)
{
    static uint8_t buf[256];
    ws_msg_asm_t m;
    ws_msg_asm_init(&m, buf, sizeof buf);

    /* TEXT(fin=0, "frag-A") — first fragment of a two-fragment message. */
    ws_msg_asm_result_t r = ws_msg_asm_feed(&m, (const uint8_t *)"frag-A", 6,
                                            0x1, false, 0, 6);
    CHECK(r == WS_MSG_PARTIAL,
          "msg-asm: first fragment buffers (no premature completion)");

    /* CONT(fin=1, "-B") — final fragment; the message completes here. */
    r = ws_msg_asm_feed(&m, (const uint8_t *)"-B", 2, 0x0, true, 0, 2);
    CHECK(r == WS_MSG_COMPLETE, "msg-asm: CONT(fin=1) completes the message");
    CHECK(m.len == 8 && memcmp(buf, "frag-A-B", 8) == 0,
          "msg-asm: reassembled payload is TEXT+CONT concatenated");
    ws_msg_asm_reset(&m);

    /* The next message stands alone — no concatenation with the finished one. */
    r = ws_msg_asm_feed(&m, (const uint8_t *)"second", 6, 0x1, true, 0, 6);
    CHECK(r == WS_MSG_COMPLETE && m.len == 6 && memcmp(buf, "second", 6) == 0,
          "msg-asm: next message stands alone");
    ws_msg_asm_reset(&m);
}

/* A frame whose payload exceeds the client buffer arrives as several DATA
 * events with the same fin/op_code and an increasing payload_offset;
 * completion waits for the last chunk (pre-fix, each chunk "completed" the
 * message in turn, truncating it to the first chunk). */
void test_ws_msg_asm_multichunk(void)
{
    static uint8_t buf[512];
    ws_msg_asm_t m;
    ws_msg_asm_init(&m, buf, sizeof buf);
    static uint8_t chunk[64];
    memset(chunk, 'q', sizeof chunk);

    /* Three chunks of one fin=1 frame; payload_len 192. */
    CHECK(ws_msg_asm_feed(&m, chunk, 64, 0x1, true, 0, 192) == WS_MSG_PARTIAL,
          "msg-asm: multi-chunk frame chunk 1 buffers");
    CHECK(ws_msg_asm_feed(&m, chunk, 64, 0x1, true, 64, 192) == WS_MSG_PARTIAL,
          "msg-asm: multi-chunk frame chunk 2 buffers");
    CHECK(ws_msg_asm_feed(&m, chunk, 64, 0x1, true, 128, 192) == WS_MSG_COMPLETE,
          "msg-asm: last chunk completes the frame");
    CHECK(m.len == 192, "msg-asm: multi-chunk payload length is the total");
    ws_msg_asm_reset(&m);
}

void test_ws_msg_asm_edge(void)
{
    static uint8_t buf[64];
    ws_msg_asm_t m;
    ws_msg_asm_init(&m, buf, sizeof buf);

    /* Orphan CONT (no TEXT start) is dropped; state untouched. */
    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"x", 1, 0x0, true, 0, 1)
              == WS_MSG_DROP,
          "msg-asm: orphan continuation dropped");

    /* Non-text opcodes are dropped. */
    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"x", 1, 0x2, true, 0, 1)
              == WS_MSG_DROP,
          "msg-asm: binary frame dropped");

    /* Over-capacity message: dropped on the overflowing chunk; the buffer
     * stays usable for the next message. */
    static uint8_t big[80];
    memset(big, 'Z', sizeof big);
    CHECK(ws_msg_asm_feed(&m, big, 40, 0x1, false, 0, 40) == WS_MSG_PARTIAL,
          "msg-asm: first chunk of over-capacity message buffers");
    CHECK(ws_msg_asm_feed(&m, big, 40, 0x0, true, 0, 40) == WS_MSG_DROP,
          "msg-asm: over-capacity message dropped");
    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"ok", 2, 0x1, true, 0, 2)
              == WS_MSG_COMPLETE,
          "msg-asm: buffer reusable after an over-capacity drop");
    ws_msg_asm_reset(&m);
}

/* ---------------------------------------------------------------------- */
/* S7c/N26(a): the zero-length final continuation. RFC 6455 allows any      */
/* data frame to carry a zero-length payload, so a fragmented message may   */
/* end with an empty CONT(fin=1). Pre-fix ws_msg_asm_feed rejected every    */
/* data_len <= 0 chunk BEFORE the state machine ran: the final CONT dropped, */
/* `active` stayed true, and the message wedged — every later frame then    */
/* inherited the stale session state. The ESP32 event handler filtered      */
/* data_len <= 0 before the feed too (hal_ws_esp32.c); this test locks the  */
/* pure-logic half.                                                         */
/* ---------------------------------------------------------------------- */
void test_ws_msg_asm_zero_len_cont(void)
{
    static uint8_t buf[64];
    ws_msg_asm_t m;
    ws_msg_asm_init(&m, buf, sizeof buf);
    static const uint8_t empty[1] = { 0 };

    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"frag", 4, 0x1, false, 0, 4)
              == WS_MSG_PARTIAL,
          "n26a: first fragment buffers");
    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"-A", 2, 0x0, false, 0, 2)
              == WS_MSG_PARTIAL,
          "n26a: middle fragment buffers");
    /* The empty final CONT frame completes the message. */
    CHECK(ws_msg_asm_feed(&m, empty, 0, 0x0, true, 0, 0) == WS_MSG_COMPLETE,
          "n26a: zero-length CONT(fin=1) completes the message");
    CHECK(m.len == 6 && memcmp(buf, "frag-A", 6) == 0,
          "n26a: reassembled payload is intact");
    ws_msg_asm_reset(&m);

    /* After completion the session is inactive again: an orphan
     * zero-length CONT is still dropped, never a message from nowhere. */
    CHECK(ws_msg_asm_feed(&m, empty, 0, 0x0, true, 0, 0) == WS_MSG_DROP,
          "n26a: orphan zero-length CONT dropped, state untouched");

    /* A zero-length TEXT(fin=1) is an empty message: it completes with
     * len 0 (the caller decides delivery — ws_rx_session_push drops
     * len 0, and the POSIX backend does not emit it either). */
    CHECK(ws_msg_asm_feed(&m, empty, 0, 0x1, true, 0, 0) == WS_MSG_COMPLETE &&
              m.len == 0,
          "n26a: empty TEXT(fin=1) completes as an empty message");
    ws_msg_asm_reset(&m);

    /* A NULL data pointer with zero length is an empty chunk, not a
     * crash and not a drop-with-stale-state. */
    CHECK(ws_msg_asm_feed(&m, NULL, 0, 0x1, true, 0, 0) == WS_MSG_COMPLETE,
          "n26a: NULL data with len 0 is an empty chunk");
    ws_msg_asm_reset(&m);

    /* The negative-length guard still holds. */
    CHECK(ws_msg_asm_feed(&m, (const uint8_t *)"x", -1, 0x1, true, 0, 1)
              == WS_MSG_DROP,
          "n26a: negative length dropped");
    ws_msg_asm_reset(&m);
}

/* ---------------------------------------------------------------------- */
/* S7c/N26(b): the 2 048 B cap silently dropped valid relay frames.         */
/* Measured worst case (2026-12-07, from relay/relay_common.py's            */
/* normalisers + json.dumps' default escaping — every BMP char becomes      */
/* \uXXXX (6 B), every astral char a surrogate pair (12 B)):                 */
/*   msg frame  4 415 B  — 256-char emoji body, max-length id/from/chat     */
/*   chat frame 2 408 B  — 64-char name + 64-char snippet                   */
/* The RX cap covers the worst case with margin and TR_RELAY_FRAME_CAP      */
/* (the transport parser) matches. Pre-fix both were 2 048 / 4 096.         */
/* ---------------------------------------------------------------------- */
void test_ws_msg_asm_relay_frame_cap(void)
{
    CHECK(WS_RX_SLOT_CAP >= 4608,
          "n26b: the RX cap covers the measured worst-case frame with margin");

    static uint8_t slots[WS_RX_SLOTS][WS_RX_SLOT_CAP];
    static uint8_t msg_buf[WS_RX_SLOT_CAP];
    ws_rx_session_t s;
    ws_rx_session_begin(&s, slots, msg_buf, sizeof msg_buf);

    /* A 3 000 B frame in one chunk. */
    static uint8_t big[3000];
    memset(big, 'x', sizeof big);
    CHECK(ws_rx_session_feed(&s, big, 3000, 0x1, true, 0, 3000)
              == WS_MSG_COMPLETE,
          "n26b: a 3 000 B frame reassembles (pre-fix: dropped at 2 048)");
    static char out[4608];
    int n = 0;
    CHECK(ws_rx_session_pop(&s, out, sizeof out, &n) == 1 && n == 3000,
          "n26b: the 3 000 B frame reaches the ring intact");

    /* The worst-case 4 415 B msg frame, split TEXT(fin=0) + CONT(fin=1)
     * — exactly how the IDF client delivers a frame larger than its own
     * buffer (multi-chunk DATA events). */
    static uint8_t worst[4415];
    memset(worst, 'z', sizeof worst);
    CHECK(ws_rx_session_feed(&s, worst, 2048, 0x1, false, 0, 4415)
              == WS_MSG_PARTIAL,
          "n26b: worst-case frame, first chunk buffers");
    CHECK(ws_rx_session_feed(&s, worst + 2048, 4415 - 2048, 0x0, true, 2048,
                             4415)
              == WS_MSG_COMPLETE,
          "n26b: the worst-case frame completes past the old cap");
    CHECK(ws_rx_session_pop(&s, out, sizeof out, &n) == 1 && n == 4415,
          "n26b: the 4 415 B frame reaches the ring intact");

    /* The ring slot cap must also admit it (push is the second gate). */
    CHECK(WS_RX_SLOT_CAP >= 4415,
          "n26b: the ring slot cap admits the worst-case frame");
}

/* ---------------------------------------------------------------------- */
/* S7a/N1 (BLOCKER): the deaf radio. The device shipped with a            */
/* zero-initialised ws_msg_asm_t and ws_msg_asm_init() never called —     */
/* cap == 0, so every inbound frame was dropped and the radio heard       */
/* nothing. ring_clear()/ws_msg_asm_reset() cannot fix that: they clear   */
/* len/active, not the missing buffer binding. The extracted session      */
/* (hal/ws_rx_session.h) makes the binding explicit: ws_rx_session_begin()*/
/* is the ONE place a session becomes usable, and the device calls it     */
/* from the connect path. PROVEN BY EXECUTION here; the device-side       */
/* wiring is locked by tools/check-ws-wiring.sh in `just check` (a        */
/* ws_msg_asm_t/ws_rx_session_t static with no begin/init call fails).    */
/* ---------------------------------------------------------------------- */
void test_ws_rx_session_n1(void)
{
    static uint8_t slots[WS_RX_SLOTS][WS_RX_SLOT_CAP];
    static uint8_t msg_buf[WS_RX_SLOT_CAP];
    ws_rx_session_t s;
    char out[64];
    int n = 0;

    /* --- reproduce: the pre-fix pattern (zero-init + clear only) -------- */
    memset(&s, 0, sizeof s);
    ws_rx_session_clear(&s);
    CHECK(s.msg.cap == 0, "N1 repro: a zero-init session has no buffer binding (cap 0)");
    CHECK(ws_rx_session_feed(&s, (const uint8_t *)"hello", 5,
                             0x1, true, 0, 5) == WS_MSG_DROP,
          "N1 repro: the unbound assembler drops every frame — the deaf radio");
    CHECK(ws_rx_session_pop(&s, out, sizeof out, &n) == 0 && s.count == 0,
          "N1 repro: nothing ever reaches the RX ring");

    /* --- fix: session_begin() binds the buffer, from the connect path --- */
    ws_rx_session_begin(&s, slots, msg_buf, sizeof msg_buf);
    CHECK(s.msg.cap == WS_RX_SLOT_CAP && s.msg.cap > 0,
          "N1 fix: session_begin binds cap > 0");

    /* A fragmented message reassembles end to end and reaches the ring. */
    CHECK(ws_rx_session_feed(&s, (const uint8_t *)"frag-A", 6,
                             0x1, false, 0, 6) == WS_MSG_PARTIAL,
          "N1 fix: first fragment buffers");
    CHECK(ws_rx_session_feed(&s, (const uint8_t *)"-B", 2,
                             0x0, true, 0, 2) == WS_MSG_COMPLETE,
          "N1 fix: final fragment completes the message");
    CHECK(ws_rx_session_pop(&s, out, sizeof out, &n) == 1 &&
          n == 8 && memcmp(out, "frag-A-B", 8) == 0,
          "N1 fix: the reassembled frame reaches the RX ring intact");

    /* A multi-chunk frame (payload > client buffer) survives too. */
    static uint8_t chunk[64];
    memset(chunk, 'k', sizeof chunk);
    CHECK(ws_rx_session_feed(&s, chunk, 64, 0x1, true, 0, 192) == WS_MSG_PARTIAL,
          "N1 fix: multi-chunk frame chunk 1 buffers");
    CHECK(ws_rx_session_feed(&s, chunk, 64, 0x1, true, 64, 192) == WS_MSG_PARTIAL,
          "N1 fix: multi-chunk frame chunk 2 buffers");
    CHECK(ws_rx_session_feed(&s, chunk, 64, 0x1, true, 128, 192) == WS_MSG_COMPLETE,
          "N1 fix: last chunk completes the frame");
    n = -1;
    CHECK(ws_rx_session_pop(&s, out, sizeof out, &n) == 0 && n == -1,
          "N1 fix: a 192 B frame is consumed (too large for the 64 B test out) — not truncated");
    CHECK(ws_rx_session_pop(&s, out, 256, &n) == 0 && s.count == 0,
          "N1 fix: ring empty after the oversized frame was dropped");
}

/* ---------------------------------------------------------------------- */
/* S7a/N4 (BLOCKER): stale frames sent before auth. The TX queue          */
/* survives hal_ws_close() (at-least-once) and the CONNECTED event woke   */
/* the drain — so frames from the previous connection went out as frame   */
/* #1 on the new socket and the relay answered "expected auth frame".     */
/* The fix (hal/ws_tx_queue.h): a per-session gate + a deferred queue.    */
/* session_begin() defers stale frames and closes the gate; the gate      */
/* opens on the FIRST push of a session — the transport's auth frame —    */
/* so auth is always frame #1; deferred frames merge back in only after   */
/* the active queue drains post-auth, so a command queued before a        */
/* reconnect is never lost. PROVEN BY EXECUTION here; the device drain    */
/* task that consumes these primitives is ESP-only (structure: S3 build   */
/* + test-qemu-boot).                                                     */
/* ---------------------------------------------------------------------- */
void test_ws_tx_queue_n4(void)
{
    static uint8_t slots[WS_TX_SLOTS][WS_TX_SLOT_CAP];
    static uint8_t old_slots[WS_TX_SLOTS][WS_TX_SLOT_CAP];
    ws_tx_queue_t q;
    ws_txq_init(&q, slots, old_slots);
    const uint8_t *f;
    int n = 0;

    /* Session 1: three frames queue, then the socket drops with them unsent. */
    CHECK(ws_txq_push(&q, (const uint8_t *)"cmd-1", 5) == 0,
          "N4: session-1 frame 1 queues");
    CHECK(ws_txq_push(&q, (const uint8_t *)"cmd-2", 5) == 0,
          "N4: session-1 frame 2 queues");
    CHECK(ws_txq_push(&q, (const uint8_t *)"cmd-3", 5) == 0,
          "N4: session-1 frame 3 queues");
    CHECK(ws_txq_peek(&q, &n) != NULL && n == 5,
          "N4: session-1 frames are visible to the drain");

    /* --- reproduce: the N4 boundary. Reconnect: session_begin() defers
     * the stale frames and closes the gate. Pre-fix, the CONNECTED event
     * woke the drain with the queue intact and cmd-1 went out as frame #1. */
    CHECK(ws_txq_session_begin(&q) == 0,
          "N4: session_begin defers without dropping (deferred queue had room)");
    CHECK(ws_txq_count(&q) == 0, "N4: stale frames leave the active queue");
    CHECK(q.old_count == 3, "N4: stale frames are deferred, not lost");
    CHECK(!q.gate, "N4: the auth gate is closed on the new session");
    CHECK(ws_txq_peek(&q, &n) == NULL,
          "N4 repro: with the gate closed the drain sees nothing to send — "
          "no frame can precede authentication on the new socket");

    /* --- fix: the transport's auth frame is the first push of the session. */
    static const char auth[] = "{\"t\":\"auth\",\"c\":\"dev-1\"}";
    CHECK(ws_txq_push(&q, (const uint8_t *)auth, (int)strlen(auth)) == 0,
          "N4: auth queues on the new session");
    CHECK(q.gate, "N4: the first push of the session opens the auth gate");
    f = ws_txq_peek(&q, &n);
    CHECK(f != NULL && n == (int)strlen(auth) && memcmp(f, auth, strlen(auth)) == 0,
          "N4 fix: auth is frame #1 on the new socket — no stale frame precedes it");
    ws_txq_commit(&q);   /* auth goes out; the drained queue merges the deferred set back in */

    /* A command queued before the reconnect is never lost: the deferred set
     * re-enters the moment the active queue drains post-auth. */
    CHECK(q.old_count == 0 && ws_txq_count(&q) == 3,
          "N4 fix: the three deferred frames re-enter post-auth — nothing lost");

    /* Order across the drop is strict FIFO: the deferred frames (queued
     * before the drop) precede anything enqueued after the reconnect. */
    CHECK(ws_txq_push(&q, (const uint8_t *)"cmd-4", 5) == 0,
          "N4: a new command queues after auth");
    const char *expect[4] = { "cmd-1", "cmd-2", "cmd-3", "cmd-4" };
    for (int i = 0; i < 4; i++) {
        f = ws_txq_peek(&q, &n);
        CHECK(f != NULL && n == 5 && memcmp(f, expect[i], 5) == 0,
              "N4 fix: strict FIFO across the drop — deferred first, new command last");
        ws_txq_commit(&q);
    }
    CHECK(q.old_count == 0 && ws_txq_count(&q) == 0,
          "N4: auth + 3 deferred + 1 new — everything went out, nothing left over");

    /* Deferred overflow: start from an empty deferred queue, drop a full
     * active queue into it (fits), then drop a second full queue: the
     * deferred queue is full, so the OLDEST frames are dropped and the
     * count reported — the queue can never wedge. */
    while (ws_txq_count(&q) > 0) {
        ws_txq_commit(&q);
    }
    CHECK(q.old_count == 0, "N4 overflow setup: deferred queue empty");
    for (int i = 0; i < WS_TX_SLOTS; i++) {
        char frame[8];
        int l = snprintf(frame, sizeof frame, "old-%d", i);
        CHECK(ws_txq_push(&q, (const uint8_t *)frame, l) == 0,
              "N4 overflow: active frame queues");
    }
    CHECK(ws_txq_session_begin(&q) == 0,
          "N4 overflow drop #1: all 8 fit the empty deferred queue");
    CHECK(q.old_count == WS_TX_SLOTS && ws_txq_count(&q) == 0,
          "N4 overflow setup: deferred queue full, active empty");
    for (int i = 0; i < WS_TX_SLOTS; i++) {
        char frame[8];
        int l = snprintf(frame, sizeof frame, "new-%d", i);
        CHECK(ws_txq_push(&q, (const uint8_t *)frame, l) == 0,
              "N4 overflow: second active frame queues");
    }
    int dropped = ws_txq_session_begin(&q);
    CHECK(dropped == WS_TX_SLOTS,
          "N4 overflow drop #2: a full deferred queue drops the oldest and reports the count");
    CHECK(q.old_count == WS_TX_SLOTS && ws_txq_count(&q) == 0,
          "N4 overflow drop #2: deferred holds exactly one full set");
    CHECK(q.old_slots[q.old_head] != NULL &&
          memcmp(q.old_slots[q.old_head], "new-0", 5) == 0,
          "N4 overflow drop #2: the survivors are the NEWEST frames (oldest dropped)");

    /* N13: the drain task's post-send retry decision. Pre-fix behaviour —
     * fall back to an unbounded semaphore wait on EVERY failure — parks the
     * task forever with frames queued and the socket open; the predicate
     * says retry exactly in that state. */
    CHECK(ws_txq_retry_after_failure(false, true, true, 3),
          "N13 fix: transient failure on a live open socket retries (pre-fix: parked forever)");
    CHECK(!ws_txq_retry_after_failure(false, false, true, 3),
          "N13: detached client does not retry");
    CHECK(!ws_txq_retry_after_failure(false, true, false, 3),
          "N13: socket down does not retry (reconnect owns the wake)");
    CHECK(!ws_txq_retry_after_failure(false, true, true, 0),
          "N13: empty queue does not retry");
    CHECK(!ws_txq_retry_after_failure(true, true, true, 3),
          "N13: a successful send never retries");
}
