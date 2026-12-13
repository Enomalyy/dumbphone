/*
 * ws_msg_asm.h — pure WebSocket message-assembly state machine (M28-e).
 *
 * Extracted from hal_ws_esp32.c's event handler so the fragmentation logic
 * is unit-testable on the host (no FreeRTOS, no IDF): test_host.c drives it
 * with synthetic frame sequences, hal_ws_esp32.c feeds it from the
 * websocket client's DATA events.
 *
 * IDF client semantics (esp_websocket_client v1.8.0): one WEBSOCKET_EVENT_DATA
 * fires per chunk of a frame. A frame whose payload exceeds the client buffer
 * arrives as several events with the same op_code/fin and an increasing
 * payload_offset (payload_len = the frame's total payload). A fragmented
 * message is several frames: TEXT(fin=0), then any number of CONT, the last
 * with fin=1.
 *
 * A message is complete exactly when the final frame's fin=1 chunk arrives
 * AND that frame's payload is fully delivered:
 *
 *     fin && payload_offset + data_len >= payload_len
 *
 * N26(a) (S7c): a zero-length chunk is a real chunk. RFC 6455 lets any
 * data frame carry an empty payload, so a fragmented message may end with
 * an empty CONT(fin=1) and a message may be an empty TEXT(fin=1). The
 * pre-fix feed rejected every data_len <= 0 BEFORE the state machine ran:
 * the empty final CONT dropped, `active` stayed true, and the message
 * wedged — every later frame inherited the stale session state. A
 * zero-length chunk now flows through the same completion test; an empty
 * message completes with len 0 and the CALLER decides delivery
 * (ws_rx_session_push drops len <= 0; the POSIX backend does not emit it).
 * Orphan zero-length CONTs are still dropped (no active message).
 *
 * M28-e: the completion test used to be `fin || payload complete`. Every
 * frame's payload completes on its own, so the `payload complete` arm fired
 * on the FIRST frame of a fragmented message: the message was truncated to
 * its first fragment and every later fragment was dropped as an orphan
 * continuation. It also truncated any frame larger than the client buffer
 * (each chunk "completed" the message in turn).
 *
 * The state machine is caller-synchronised: hal_ws_esp32.c calls it under
 * its RX mutex; host tests call it single-threaded.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef enum {
    WS_MSG_PARTIAL = 0,  /* chunk buffered; message incomplete           */
    WS_MSG_COMPLETE,     /* message complete in buf[0..len); read it,
                          * then call ws_msg_asm_reset()                 */
    WS_MSG_DROP,         /* chunk dropped; no message emitted            */
} ws_msg_asm_result_t;

typedef struct {
    uint8_t *buf;   /* capacity-byte reassembly buffer                    */
    size_t   cap;
    size_t   len;   /* bytes accumulated so far (valid on COMPLETE)       */
    bool     active;
} ws_msg_asm_t;

static inline void ws_msg_asm_init(ws_msg_asm_t *m, uint8_t *buf, size_t cap)
{
    m->buf = buf;
    m->cap = cap;
    m->len = 0;
    m->active = false;
}

static inline void ws_msg_asm_reset(ws_msg_asm_t *m)
{
    m->len = 0;
    m->active = false;
}

/* Feed one DATA-event chunk of one frame.
 *
 *   op_code        0x1 (TEXT) starts a new message on its FIRST chunk
 *                  (payload_offset == 0); later chunks of the same frame
 *                  keep op_code 0x1 but carry payload_offset > 0 and are
 *                  appended. 0x0 (CONT) continues the active message.
 *                  Any other opcode is dropped.
 *   fin            the frame's FIN flag.
 *   payload_offset / payload_len
 *                  this chunk's offset in, and the frame's total payload
 *                  length (IDF client fields; pass 0/0-style "all of it"
 *                  values — offset + data_len >= payload_len — for a
 *                  frame that arrived in a single chunk).
 *
 * Returns WS_MSG_COMPLETE when the message ends here (len holds it; the
 * caller reads buf[0..len) and resets). An over-capacity message is
 * dropped on the chunk that overflows and the buffer stays usable.
 */
static inline ws_msg_asm_result_t ws_msg_asm_feed(ws_msg_asm_t *m,
                                                  const uint8_t *data,
                                                  int data_len,
                                                  uint8_t op_code,
                                                  bool fin,
                                                  int payload_offset,
                                                  int payload_len)
{
    if (data_len < 0 || (data == NULL && data_len > 0)) {
        return WS_MSG_DROP;   /* N26(a): len 0 is an empty chunk, not a drop */
    }
    if (op_code != 0x1 && op_code != 0x0) {
        return WS_MSG_DROP;   /* PING/PONG/CLOSE/binary — caller ignores */
    }
    if (op_code == 0x1 && payload_offset == 0) {
        /* TEXT frame's FIRST chunk starts a new message. (payload_offset > 0
         * means a later chunk of the SAME frame — the IDF client keeps the
         * frame's opcode/fin across all its chunks, so resetting on every
         * 0x1 event would truncate a multi-chunk frame to its last chunk.) */
        m->len = 0;
        m->active = true;
    }
    if (!m->active) {
        return WS_MSG_DROP;   /* orphan continuation — drop */
    }
    if (m->len + (size_t)data_len > m->cap) {
        ws_msg_asm_reset(m);  /* over-capacity: drop the message, keep buffer */
        return WS_MSG_DROP;
    }
    if (data_len > 0) {       /* N26(a): a zero-length chunk copies nothing */
        memcpy(m->buf + m->len, data, (size_t)data_len);
        m->len += (size_t)data_len;
    }

    /* M28-e: complete only on the fin=1 chunk of the last frame AND once
     * that frame's payload is fully delivered. (Pre-fix: `fin ||` — see
     * the file comment.) */
    if (fin && (int)payload_offset + data_len >= payload_len) {
        m->active = false;    /* keep len — the caller reads it, then resets */
        return WS_MSG_COMPLETE;
    }
    return WS_MSG_PARTIAL;
}