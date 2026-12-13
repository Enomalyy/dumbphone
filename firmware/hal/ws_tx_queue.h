/*
 * ws_tx_queue.h — pure WebSocket TX queue with the per-session auth gate
 * (extracted from hal_ws_esp32.c for host testability — S7a/N4, N13).
 *
 * N4 (BLOCKER): the TX queue intentionally survives hal_ws_close()
 * (at-least-once), and WEBSOCKET_EVENT_CONNECTED woke the drain task —
 * so frames left from the previous connection went out as frame #1 on
 * the new socket, before the transport had authenticated. The relay
 * answers "expected auth frame" and drops the connection.
 *
 * The mechanism is a GATE + a DEFERRED queue:
 *
 *   - `ws_txq_session_begin()` (called from the connect path) moves every
 *     queued frame into a deferred "old" queue and CLOSES the gate. The
 *     stale frames are not lost — they are commands the transport already
 *     committed (hal_ws_send_text returning 0 commits its command ring),
 *     so dropping them would lose a command.
 *   - The drain task only peeks while the gate is open. The gate opens on
 *     the FIRST push of a session. The transport (r_esp_poll) always
 *     pushes its auth frame first on the OPEN edge, so "gate open" means
 *     "the transport has begun authenticating on this socket" and the
 *     first frame out is the auth frame — no stale frame can precede it.
 *   - When the active queue drains post-auth, `ws_txq_commit()` merges the
 *     deferred frames back in: commands queued before a drop go out AFTER
 *     auth on the next connection. FIFO order is preserved within the
 *     deferred set; a command is never lost unless the deferred queue
 *     itself overflows across two+ undelivered drops (the caller logs the
 *     dropped count — ws_txq_session_begin returns it).
 *
 * N13 (MAJOR): `ws_txq_retry_after_failure()` encodes the drain task's
 * post-send decision. Pre-fix, every failed send fell straight back to a
 * portMAX_DELAY semaphore wait with no wake source: a transient 250 ms
 * send timeout could park the task forever with frames still queued.
 *
 * Pure state machine — no FreeRTOS, no IDF, no heap. Slot storage is
 * caller-owned (DP_BIG_BSS/PSRAM on the device; plain statics in tests);
 * the queue holds pointers. Caller-synchronised like ws_msg_asm.h:
 * hal_ws_esp32.c calls every entry point under its mutex; host tests call
 * it single-threaded.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define WS_TX_SLOTS    8
#define WS_TX_SLOT_CAP 2048

typedef struct {
    uint8_t (*slots)[WS_TX_SLOT_CAP];  /* active queue — caller-owned     */
    int      slot_len[WS_TX_SLOTS];
    int      head, tail, count;
    uint8_t (*old_slots)[WS_TX_SLOT_CAP]; /* deferred (pre-drop) queue —
                                           * separate caller-owned storage:
                                           * a deferred move COPIES bytes,
                                           * it never re-points (aliasing the
                                           * active slots would let a later
                                           * push clobber deferred frames) */
    int      old_slot_len[WS_TX_SLOTS];
    int      old_head, old_tail, old_count;
    bool     gate;                     /* auth gate (N4): opens on the
                                        * first push of a socket session  */
} ws_tx_queue_t;

/* Bind both slot arrays. Call once. */
static inline void ws_txq_init(ws_tx_queue_t *q,
                               uint8_t (*slots)[WS_TX_SLOT_CAP],
                               uint8_t (*old_slots)[WS_TX_SLOT_CAP])
{
    q->slots = slots;
    q->old_slots = old_slots;
    q->head = q->tail = q->count = 0;
    q->old_head = q->old_tail = q->old_count = 0;
    q->gate = false;
}

/* The N4 session boundary — called from the connect path (and from
 * hal_ws_close, so the gate closes the moment the socket goes away).
 * Defers every active frame into the old queue and closes the gate.
 * Returns the number of frames dropped because the deferred queue was
 * full (oldest first) — 0 in every normal case; the caller logs it. */
static inline int ws_txq_session_begin(ws_tx_queue_t *q)
{
    int dropped = 0;
    /* Active → deferred, FIFO (bytes copied into the deferred storage). */
    while (q->count > 0) {
        if (q->old_count >= WS_TX_SLOTS) {
            /* Deferred full: drop the OLDEST deferred frame to make room
             * (it has survived two undelivered drops already). */
            q->old_head = (q->old_head + 1) % WS_TX_SLOTS;
            q->old_count--;
            dropped++;
        }
        int src = q->head;
        memcpy(q->old_slots[q->old_tail], q->slots[src],
               (size_t)q->slot_len[src]);
        q->old_slot_len[q->old_tail] = q->slot_len[src];
        q->old_tail = (q->old_tail + 1) % WS_TX_SLOTS;
        q->old_count++;
        q->head = (q->head + 1) % WS_TX_SLOTS;
        q->count--;
    }
    q->gate = false;
    return dropped;
}

/* Enqueue one frame. Only meaningful when the socket is OPEN (the caller
 * checks state). Returns 0 on accept, -1 when the queue is full or the
 * frame does not fit a slot. The FIRST accepted push of a session opens
 * the auth gate: the transport pushes auth first on every OPEN edge, so
 * gate-open == "authentication of this socket has begun". */
static inline int ws_txq_push(ws_tx_queue_t *q, const uint8_t *data, int len)
{
    if (data == NULL || len <= 0 || len > WS_TX_SLOT_CAP) {
        return -1;
    }
    if (q->count >= WS_TX_SLOTS) {
        return -1;   /* backpressure — the caller retries */
    }
    int slot = q->tail;
    memcpy(q->slots[slot], data, (size_t)len);
    q->slot_len[slot] = len;
    q->tail = (q->tail + 1) % WS_TX_SLOTS;
    q->count++;
    q->gate = true;   /* N4: the first post-open push is the auth frame */
    return 0;
}

/* Peek the frame the drain task should send, WITHOUT popping. Returns a
 * pointer into the queue's storage and sets *out_len, or NULL when the
 * gate is closed (N4: nothing may be written to the socket before the
 * transport authenticates on it) or the active queue is empty. The pointer
 * stays valid until the next ws_txq_commit() (only a commit moves the
 * head; a concurrent push writes the tail). */
static inline const uint8_t *ws_txq_peek(ws_tx_queue_t *q, int *out_len)
{
    if (!q->gate || q->count <= 0) {
        return NULL;
    }
    *out_len = q->slot_len[q->head];
    return q->slots[q->head];
}

/* Pop the head after a successful send. When the active queue has fully
 * drained, the WHOLE deferred (pre-drop) set merges back in — it fits
 * (the active queue is empty and the deferred set holds at most
 * WS_TX_SLOTS frames) — preserving strict FIFO across the drop: the frames
 * queued before the drop go out after auth, before anything enqueued after
 * the reconnect (N4: a command queued before a reconnect is never lost,
 * and never jumps the queue). */
static inline void ws_txq_commit(ws_tx_queue_t *q)
{
    if (q->count <= 0) {
        return;
    }
    q->head = (q->head + 1) % WS_TX_SLOTS;
    q->count--;
    if (q->count == 0) {
        while (q->old_count > 0) {
            int src = q->old_head;
            memcpy(q->slots[q->tail], q->old_slots[src],
                   (size_t)q->old_slot_len[src]);
            q->slot_len[q->tail] = q->old_slot_len[src];
            q->tail = (q->tail + 1) % WS_TX_SLOTS;
            q->count++;
            q->old_head = (q->old_head + 1) % WS_TX_SLOTS;
            q->old_count--;
        }
    }
}

/* Frames waiting in the active queue (gate state included — use
 * ws_txq_peek() to decide whether a send is allowed). */
static inline int ws_txq_count(const ws_tx_queue_t *q)
{
    return q->count;
}

/* N13: the drain task's post-send decision, extracted so the host can
 * pin it. A transient send failure retries (after a bounded delay) only
 * while the client is still current, the socket is still OPEN, and frames
 * are still queued; anything else falls back to the semaphore wait.
 * Pre-fix behaviour (always fall back to portMAX_DELAY, even with frames
 * queued and the socket open) makes ws_txq_retry_after_failure() return
 * false where it must return true — the parked-forever state. */
static inline bool ws_txq_retry_after_failure(bool sent_ok, bool client_current,
                                              bool state_open, int queued)
{
    return !sent_ok && client_current && state_open && queued > 0;
}