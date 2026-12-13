/*
 * ws_rx_session.h — pure WebSocket RX session: fragment assembly + frame ring
 * (extracted from hal_ws_esp32.c for host testability — S7a/N1).
 *
 * N1 (BLOCKER): the device shipped with `ws_msg_asm_t s_msg_asm` a
 * zero-initialised static and `ws_msg_asm_init()` never called — cap == 0,
 * so every inbound frame was dropped and the radio was deaf. `ring_clear()`
 * only resets len/active; it cannot bind a buffer that was never bound.
 * The fix is structural: a session becomes usable ONLY through
 * `ws_rx_session_begin()`, which is the single place that binds the
 * reassembly buffer and clears the ring, and the device calls it from the
 * connect path (`session_begin()` in hal_ws_esp32.c). The host tests in
 * test/test_host.c reproduce the deaf-radio pattern (zero-init + clear →
 * every frame dropped) and prove the bound session reassembles a
 * fragmented message end to end. The device-side wiring is locked by
 * tools/check-ws-wiring.sh (run by `just check`): a `ws_msg_asm_t` /
 * `ws_rx_session_t` static in device code with no begin/init call fails
 * the gate.
 *
 * Pure state machine — no FreeRTOS, no IDF, no heap. The slot arrays and
 * the reassembly buffer live in the caller's storage (DP_BIG_BSS/PSRAM on
 * the device, plain statics in the tests); the session holds pointers.
 * Caller-synchronised, exactly like ws_msg_asm.h: hal_ws_esp32.c calls
 * every entry point under its RX mutex; host tests call it single-threaded.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "ws_msg_asm.h"

#define WS_RX_SLOTS    16
/* N26(b) (S7c): the RX cap must admit the largest frame the relay sends.
 * Measured worst case (2026-12-07, relay/relay_common.py normalisers +
 * json.dumps default escaping — every BMP char \uXXXX = 6 B, every astral
 * char a surrogate pair = 12 B):
 *   msg frame  4,415 B — 256-char emoji body + max-length id/from/chat
 *   chat frame 2,408 B — 64-char name + 64-char snippet
 * 6,144 B covers the worst case with ~39 % margin; TR_RELAY_FRAME_CAP
 * (the transport parser) matches. PSRAM cost vs the old 2,048: ring
 * 16 x 4,096 = +65,536 B and the reassembly buffer +4,096 B, all in
 * DP_BIG_BSS (the ~384 KB PSRAM headroom absorbs it; budget_check.py
 * measures the real ELF every gate run). The old 2,048 cap silently
 * dropped every valid 2,049-4,096 B frame. */
#define WS_RX_SLOT_CAP 6144

typedef struct {
    uint8_t      *slot[WS_RX_SLOTS];   /* caller-owned frame storage       */
    int           slot_len[WS_RX_SLOTS];
    int           head, tail, count;
    ws_msg_asm_t  msg;                 /* fragment assembler — the ONLY
                                        * buffer binding is ws_rx_session_begin() */
} ws_rx_session_t;

/* Bind the frame storage and the reassembly buffer, and clear the ring.
 * The single place a session becomes usable (N1). Before this runs,
 * asm.cap == 0 and every inbound frame is dropped — the deaf-radio state. */
static inline void ws_rx_session_begin(ws_rx_session_t *s,
                                       uint8_t slots[][WS_RX_SLOT_CAP],
                                       uint8_t *msg_buf, size_t msg_cap)
{
    for (int i = 0; i < WS_RX_SLOTS; i++) {
        s->slot[i] = slots[i];
    }
    s->head = s->tail = s->count = 0;
    ws_msg_asm_init(&s->msg, msg_buf, msg_cap);
}

/* Clear the ring and reset the assembler; KEEPS the buffer binding.
 * Safe to call on a never-begun session (it only resets). */
static inline void ws_rx_session_clear(ws_rx_session_t *s)
{
    s->head = s->tail = s->count = 0;
    ws_msg_asm_reset(&s->msg);
}

/* Queue one complete frame. Returns true when accepted; a full ring or an
 * empty/oversized frame drops (a full ring beats a stall). */
static inline bool ws_rx_session_push(ws_rx_session_t *s,
                                      const uint8_t *data, int len)
{
    if (s->count >= WS_RX_SLOTS || len <= 0 || len > WS_RX_SLOT_CAP) {
        return false;
    }
    int slot = s->tail;
    memcpy(s->slot[slot], data, (size_t)len);
    s->slot_len[slot] = len;
    s->tail = (s->tail + 1) % WS_RX_SLOTS;
    s->count++;
    return true;
}

/* Feed one DATA-event chunk (ws_msg_asm.h semantics). On COMPLETE the
 * reassembled message is pushed to the ring and the assembler reset —
 * the caller never touches buf/len itself. */
static inline ws_msg_asm_result_t ws_rx_session_feed(ws_rx_session_t *s,
                                                     const uint8_t *data,
                                                     int data_len,
                                                     uint8_t op_code,
                                                     bool fin,
                                                     int payload_offset,
                                                     int payload_len)
{
    ws_msg_asm_result_t r = ws_msg_asm_feed(&s->msg, data, data_len,
                                            op_code, fin,
                                            payload_offset, payload_len);
    if (r == WS_MSG_COMPLETE) {
        (void)ws_rx_session_push(s, s->msg.buf, (int)s->msg.len);
        ws_msg_asm_reset(&s->msg);
    }
    return r;
}

/* Pop the next complete frame into `out` (NUL-terminated when cap > len).
 * Returns 1 when a frame was written; 0 when the ring was empty, or when
 * the frame did not fit cap — in the oversized case the frame is still
 * consumed and dropped (matching the device contract in hal_ws.h). */
static inline int ws_rx_session_pop(ws_rx_session_t *s, char *out, size_t cap,
                                    int *out_len)
{
    if (s->count <= 0) {
        return 0;
    }
    int slot = s->head;
    int len = s->slot_len[slot];
    int written = 0;
    if (len < (int)cap) {
        memcpy(out, s->slot[slot], (size_t)len);
        out[len] = '\0';
        *out_len = len;
        written = 1;
    }
    s->head = (s->head + 1) % WS_RX_SLOTS;
    s->count--;
    return written;
}