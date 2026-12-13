/*
 * hal_ws_web.c — non-blocking WebSocket HAL for Emscripten/WASM.
 *
 * Backs hal_ws.h on the browser build. There is no socket in the page:
 * the page's own WebSocket (owned by web/index.html and driven from the page's
 * rAF loop) is the transport, exactly like the relay transport's JS adapter.
 * This TU is the in-memory half of that contract:
 *
 *   - hal_ws_connect() just parks the URL and reports HAL_WS_CONNECTING.
 *   - The page calls hal_ws_web_set_state(HAL_WS_OPEN) when its socket opens
 *     (and HAL_WS_CLOSED/HAL_WS_ERROR when it reverts), then feeds server
 *     frames in with hal_ws_web_push_rx() and pulls device->server frames out
 *     with hal_ws_web_pop_tx(). The page sends whatever pull_tx hands back
 *     via a plain ws.send() — the browser applies the mask for us.
 *   - hal_ws_poll_frame() parses the RX ring (7-bit/16-bit/64-bit lengths,
 *     TEXT/continuation with static reassembly, PING -> drop, CLOSE ->
 *     state transition + < 0, PONG -> drop) and returns complete text
 *     frames. One pop per call; state machine always advances.
 *
 * No raw frames are ever emitted from here — text payloads only, so the
 * JS adapter never touches mask bytes (the browser does all the framing).
 *
 * Stack frames are small (payloads live in static rings): no function uses
 * more than a few hundred bytes.
 */

#include <emscripten.h>

#include "hal/hal_ws.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* RX ring: bytes pushed in by the page, drained by hal_ws_poll_frame(). */
static uint8_t s_rx[32768];
static size_t  s_rx_len = 0;
static size_t  s_rx_off = 0;

/* TX ring: text payloads queued by hal_ws_send_text(), drained by
 * hal_ws_web_pop_tx(). */
static uint8_t s_tx[16384];
static size_t  s_tx_len = 0;
static size_t  s_tx_off = 0;

/* Fragmented text reassembly. */
static uint8_t s_reassembly[16384];
static size_t  s_reassembly_len = 0;
/* N26(c) (S7c): true while a fragmented message is open — same rules as
 * the POSIX backend (orphan CONT / mid-fragment TEXT = protocol error).
 * The browser reassembles fragments before delivering a message event, so
 * a conforming page never feeds these frames; the parser enforces the same
 * contract anyway so the "identical to the POSIX backend" claim holds. */
static int     s_frag_active = 0;

/* Per-frame scratch (one frame at a time). */
static uint8_t s_scratch[16384];

static char             s_url[128] = "";
static hal_ws_state_t   s_state = HAL_WS_CLOSED;

static void ws_web_reset_rx(void)
{
    s_rx_len = 0;
    s_rx_off = 0;
    s_reassembly_len = 0;
    s_frag_active = 0;
}

static void ws_web_reset_tx(void)
{
    s_tx_len = 0;
    s_tx_off = 0;
}

int hal_ws_connect(const char *url)
{
    /* Web backend: no actual network. Validate the URL shape (a syntactically
     * well-formed ws:// URL) and stay in CONNECTING until the page reports
     * the socket is open. */
    if (url == NULL || strncmp(url, "ws://", 5) != 0) {
        s_state = HAL_WS_CLOSED;
        return -1;
    }
    size_t n = strlen(url);
    if (n == 0 || n >= sizeof s_url) {
        s_state = HAL_WS_CLOSED;
        return -1;
    }
    memcpy(s_url, url, n + 1);
    s_url[n] = '\0';
    s_state = HAL_WS_CONNECTING;
    ws_web_reset_rx();
    ws_web_reset_tx();
    return 0;
}

int hal_ws_send_text(const char *data, size_t len)
{
    if (s_state != HAL_WS_OPEN) {
        return -1;
    }
    if (data == NULL && len > 0) {
        return -1;
    }
    /* The web page owns the WebSocket (the browser applies the mask), so the
     * payload is just a text string. Cap it at the TX ring. An empty text
     * frame is a no-op (there is nothing to send). */
    if (len > 15000) {
        return -1;
    }
    if (s_tx_off < s_tx_len) {
        return -1;   /* TX ring already holds an unsent payload */
    }
    if (len == 0) {
        return 0;    /* empty text: nothing to queue */
    }
    memcpy(s_tx, data, len);
    s_tx_len = len;
    s_tx_off = 0;
    return 0;
}

int hal_ws_poll_frame(char *out, size_t cap, int *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (s_state == HAL_WS_CLOSED || s_state == HAL_WS_ERROR) {
        return -1;
    }
    /* Only CONNECTING or OPEN: both advance the ring / parse. No state
     * machine work happens here beyond that; the page reports socket
     * transitions via hal_ws_web_set_state(). */

    /* State machine only; no frame parsing without out. */
    if (!out || cap < 1) {
        return 0;
    }

    for (;;) {
        if (s_rx_len - s_rx_off < 2) {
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
                return 0;
            }
            len = ((uint64_t)frame[2] << 8) | frame[3];
            hdr_len = 4;
        } else if (len == 127) {
            if (s_rx_len - s_rx_off < 10) {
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
            return 0;
        }
        if (len > 0xFFFFFFFFULL) {
            s_state = HAL_WS_ERROR;
            return -1;
        }
        const uint8_t *payload = frame + hdr_len + mask_len;
        const uint8_t *mask = masked ? (const uint8_t *)(frame + hdr_len) : NULL;

        if (op == 0x8) {   /* CLOSE */
            s_rx_off += payload_total;
            s_state = HAL_WS_CLOSED;
            ws_web_reset_rx();
            return -1;
        }
        if (op == 0x9) {   /* PING: the browser auto-replies (spec); */
            s_rx_off += payload_total;   /* drop */
            continue;
        }
        if (op == 0xA) {   /* PONG */
            s_rx_off += payload_total;
            continue;
        }
        if (op != 0x1 && op != 0x0) {
            s_rx_off += payload_total;
            s_state = HAL_WS_ERROR;
            return -1;
        }

        size_t n = (size_t)len;
        const uint8_t *src = payload;
        if (masked) {
            if (n > sizeof s_scratch) {
                s_state = HAL_WS_ERROR;
                return -1;
            }
            for (size_t i = 0; i < n; i++) {
                s_scratch[i] = payload[i] ^ mask[i & 3];
            }
            src = s_scratch;
        }

        if (op == 0x0) {
            /* Continuation — N26(c): an orphan CONT (no open message)
             * is a protocol error, as in the POSIX backend. N26(a): a
             * zero-length final CONT completes the message. */
            if (!s_frag_active) {
                s_state = HAL_WS_ERROR;
                return -1;
            }
            if (s_reassembly_len + n > sizeof s_reassembly) {
                s_state = HAL_WS_ERROR;
                return -1;
            }
            memcpy(s_reassembly + s_reassembly_len, src, n);
            s_reassembly_len += n;
            s_rx_off += payload_total;
            if (!fin) {
                continue;
            }
            size_t total = s_reassembly_len;
            s_reassembly_len = 0;
            s_frag_active = 0;
            if (total == 0 || total >= cap) {
                /* Empty message: not emitted (hal_ws.h). Too big: drop,
                 * report "not ready" (this backend's oversized rule).
                 * >= cap so out[total] = '\0' never writes past the
                 * caller's buffer — the M28(c) rule, as in POSIX. */
                continue;
            }
            memcpy(out, s_reassembly, total);
            out[total] = '\0';
            if (out_len) {
                *out_len = (int)total;
            }
            return 1;
        }

        /* TEXT */
        s_rx_off += payload_total;
        if (s_frag_active) {
            /* N26(c): a new data frame mid-fragment is a protocol error. */
            s_state = HAL_WS_ERROR;
            return -1;
        }
        if (fin) {
            if (n == 0) {
                continue;   /* empty message: not emitted (hal_ws.h) */
            }
            if (n >= cap) {
                /* Too big: drop and report "not ready". >= cap so
                 * out[n] = '\0' never writes past the caller's buffer
                 * (the M28(c) rule, as in POSIX). */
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
            s_state = HAL_WS_ERROR;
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
    s_state = HAL_WS_CLOSED;
    s_url[0] = '\0';
    ws_web_reset_rx();
    ws_web_reset_tx();
}

hal_ws_state_t hal_ws_state(void)
{
    return s_state;
}

/* ---- web helpers (the JS-facing seam) ---------------------------------- */

EMSCRIPTEN_KEEPALIVE
void hal_ws_web_set_state(hal_ws_state_t st)
{
    s_state = st;
    if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
        ws_web_reset_rx();
        ws_web_reset_tx();
    }
}

EMSCRIPTEN_KEEPALIVE
void hal_ws_web_push_rx(const char *data, size_t len)
{
    if (!data || len == 0) {
        return;
    }
    if (s_state == HAL_WS_CLOSED || s_state == HAL_WS_ERROR) {
        return;   /* drop late frames — the connection is unusable */
    }
    size_t live = s_rx_len - s_rx_off;
    if (s_rx_off > 0) {
        memmove(s_rx, s_rx + s_rx_off, live);
        s_rx_len = live;
        s_rx_off = 0;
    }
    if (len > sizeof s_rx - s_rx_len) {
        return;   /* ring full: drop the newest batch rather than corrupt */
    }
    memcpy(s_rx + s_rx_len, data, len);
    s_rx_len += len;
}

EMSCRIPTEN_KEEPALIVE
int hal_ws_send_ping(void)
{
    /* No socket in the page: the page owns the WS and applies the mask
     * (and the keepalive) — this is a no-op. */
    return 0;
}

int hal_ws_web_pop_tx(char *out, size_t cap)
{
    if (!out || cap < 1 || s_tx_off >= s_tx_len) {
        return 0;   /* nothing queued */
    }
    size_t live = s_tx_len - s_tx_off;
    if (live >= cap) {
        return 0;   /* caller's buffer too small — size `out` larger */
    }
    memcpy(out, s_tx + s_tx_off, live);
    out[live] = '\0';
    s_tx_off = s_tx_len;
    return (int)live;
}
