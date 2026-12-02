/*
 * hal_ws.h — non-blocking WebSocket HAL (RFC 6455).
 *
 * One state machine, two backends:
 *   - firmware/host/src/hal_ws_posix.c (desktop, ASan/UBSan tests): real
 *     non-blocking POSIX TCP socket.
 *   - firmware/host/src/hal_ws_web.c (Emscripten/WASM): in-memory ring; the
 *     page owns the actual WebSocket, so frames are pushed in and commands
 *     pulled out of the ring.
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
 */
int  hal_ws_send_text(const char *data, size_t len);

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
 * `out` at least as large as the largest inbound frame it expects.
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

#ifdef __cplusplus
}
#endif
