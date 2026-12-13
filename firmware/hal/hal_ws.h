/*
 * hal_ws.h — non-blocking WebSocket HAL (RFC 6455).
 *
 * One state machine, three backends:
 *   - firmware/host/src/hal_ws_posix.c (desktop, ASan/UBSan tests): real
 *     non-blocking POSIX TCP socket.
 *   - firmware/host/src/hal_ws_web.c (Emscripten/WASM): in-memory ring; the
 *     page owns the actual WebSocket, so frames are pushed in and commands
 *     pulled out of the ring.
 *   - firmware/hal/esp32s3/hal_ws_esp32.c (device): esp_websocket_client;
 *     the client's own task parses, and an internal ws_tx task drains a
 *     bounded TX queue, so no hal_ws.h call ever blocks on the socket.
 *
 * The HAL is non-blocking throughout: callers poll hal_ws_poll_frame() from
 * their own frame/pump loop. No threads, no signal handlers, no hidden
 * timers. Every function is re-entrant-free (a single static connection —
 * one websocket per device, v1), and no function uses a large stack frame
 * (keep every function well under 2048 B for -fstack-usage).
 *
 * Text frames only (opcode 0x1, plus continuation 0x0 and control frames
 * PING/PONG/CLOSE/TEXT for framing sanity). Binary frames are treated as a
 * protocol error (see the POSIX backend).
 *
 * Fragmentation contract (S7c/N26 — identical on all three backends):
 * a fragmented message is TEXT(fin=0), any number of CONT frames, the
 * last with fin=1 (RFC 6455 §5.4). A CONT with no open message, or a new
 * data frame mid-fragment, is a protocol error: the connection moves to
 * HAL_WS_ERROR and hal_ws_poll_frame() returns < 0. A zero-length chunk
 * is a legal empty fragment — an empty CONT(fin=1) completes the message
 * (N26(a)). A completed zero-length text message (empty TEXT, or a
 * fragmented message that accumulated nothing) is NOT emitted as a frame
 * on any backend — poll keeps returning 0.
 *
 * Frame-size caps (S7c/N26(b)): the largest frame the relay actually
 * sends measures 4,415 B worst case (a msg frame with a 256-char emoji
 * body under JSON escaping; measurement in hal/ws_rx_session.h). The
 * ESP32 RX cap and the transport's TR_RELAY_FRAME_CAP are both 6,144 B;
 * the POSIX/WASM reassembly rings are 16 KB. Size the `out` buffer of
 * hal_ws_poll_frame() at >= 6,145 B to accept any valid relay frame.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAL_WS_CLOSED = 0,
    HAL_WS_CONNECTING,
    HAL_WS_OPEN,
    HAL_WS_ERROR,
} hal_ws_state_t;

/*
 * hal_ws_connect — initiate a non-blocking connection to `url`
 * ("ws://host[:port][/path]"; default port 80, default path "/").
 *
 * Returns 0 on initiated/ok (state HAL_WS_CONNECTING). Returns < 0 on a bad
 * URL or fatal error (state HAL_WS_CLOSED / HAL_WS_ERROR).
 *
 * The TCP connect + HTTP 101 handshake happen asynchronously across
 * hal_ws_poll_frame() calls; the caller should poll until state == HAL_WS_OPEN
 * (or until a poll returns < 0).
 */
int  hal_ws_connect(const char *url);

/*
 * hal_ws_send_text — send one text frame.
 *
 * Returns 0 on ok (frame queued / sent). Returns < 0 if the socket is not
 * open, the payload does not fit the backend's TX buffer (POSIX backend:
 * payload <= 16000 bytes, 7-bit/16-bit lengths only, so < 65536), or a write
 * error occurred.
 *
 * ESP32 backend (M28-f): the payload (<= 2048 bytes) is queued into a
 * bounded TX queue and a worker task performs the blocking write — this
 * function never blocks on the socket. A full queue returns -1 (backpressure;
 * the caller retries). The queue survives hal_ws_close(): messages queued
 * just before a drop go out on the next connection (at-least-once; the relay
 * protocol dedupes by client id).
 *
 * N4 (S7a, ESP32 backend): no frame is ever written to a socket before the
 * transport has authenticated on that socket. The ESP32 drain is gated per
 * socket session — the gate opens on the first send after a connect (the
 * transport's auth frame), and frames queued before a drop are deferred and
 * re-sent only after auth. The POSIX and WASM backends write/push directly
 * and keep no queue that survives a close, so the invariant holds there
 * trivially; nothing in this contract is backend-specific.
 */
int  hal_ws_send_text(const char *data, size_t len);

/*
 * hal_ws_send_ping — send one masked, empty-payload PING frame.
 * Non-blocking; courtesy traffic for keepalive (the relay server closes
 * an idle link after ~30 s). Returns 0 on ok (or a courtesy EAGAIN) and
 * < 0 when the socket is not open or the write hard-failed. The POSIX
 * backend sends the frame directly; it never disturbs the TX pipeline,
 * the RX ring or the state machine.
 */
int  hal_ws_send_ping(void);

/*
 * hal_ws_poll_frame — advance the state machine and (if a complete text
 * frame is ready) write its payload into `out`.
 *
 * Returns > 0 when a complete text frame was written into out (NUL-terminated
 * if cap > *out_len, and *out_len is set to the payload length). Returns 0
 * when no complete frame is ready yet — this also advances a non-blocking
 * connect / HTTP 101 handshake when in HAL_WS_CONNECTING. Returns < 0 on
 * disconnect or protocol error (and transitions state to HAL_WS_CLOSED /
 * HAL_WS_ERROR). A complete frame that does not fit `out` (len >= cap) is
 * consumed and dropped, and the function returns 0 — the caller should size
 * `out` at least as large as the largest inbound frame it expects. (ESP32
 * and WASM backends consume and drop the oversized frame; the POSIX backend
 * keeps a single oversized frame in the ring — backpressure, poll keeps
 * returning 0 — and drops an oversized fragmented message, M28(c).)
 *
 * The POSIX backend also answers server PINGs with a masked PONG. If either
 * out is NULL or cap < 1, only the state machine advances (returns 0).
 */
int  hal_ws_poll_frame(char *out, size_t cap, int *out_len);

/* hal_ws_close — close the connection if open; transitions to HAL_WS_CLOSED. */
void hal_ws_close(void);

/* hal_ws_state — current state (HAL_WS_CLOSED before connect / after close). */
hal_ws_state_t hal_ws_state(void);

/*
 * WASM-only helpers (defined by hal_ws_web.c; never present on desktop).
 * The page owns the real WebSocket and delegates the raw sockets to this HAL:
 *   - set_state(): report the page-side socket state (called from JS on
 *     open/close events) — e.g. HAL_WS_OPEN when the page's socket opens.
 *   - push_rx(): feed a raw server frame body in (the page calls this once
 *     per `message` event; the JS side is responsible for dropping anything
 *     else) — the RX ring is drained by hal_ws_poll_frame().
 *   - pop_tx(): pull the next queued TX payload (text payload only; the page
 *     sends it via ws.send()). Returns the payload length, or 0 when empty.
 * The frame parsing (PING/CLOSE/TEXT/continuation) is identical to the
 * POSIX backend.
 */
#ifdef __EMSCRIPTEN__
void hal_ws_web_set_state(hal_ws_state_t st);
void hal_ws_web_push_rx(const char *data, size_t len);
int  hal_ws_web_pop_tx(char *out, size_t cap);
#endif

/* Test-only seam (TEST_HOOKS=1; test-host only, never defined in the real
 * builds): the POSIX backend returns the forced state and records TX frames
 * instead of doing real sockets, so unit tests can drive the transport's
 * auth lifecycle with no sockets at all. Never set in production. */
#ifdef TEST_HOOKS
void hal_ws_test_force_state(hal_ws_state_t st);
void hal_ws_test_reset(void);
int  hal_ws_test_tx_count(void);
const char *hal_ws_test_tx(void);
int  hal_ws_test_tx_len(void);
#endif

#ifdef __cplusplus
}
#endif
