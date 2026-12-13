/*
 * transport.h — the messaging transport seam (spec §9, issue #20).
 *
 * The app talks to its messaging backend through exactly these calls and
 * nothing else: a network-shaped interface so "a message arrives" is an
 * EVENT regardless of where it came from — the relay backend (issue #51,
 * the web build and this desktop), the chip's own Wi-Fi stack (board week).
 * The UI task drains events with tr_poll() and applies them to the local store
 * through model/sync.c; it never blocks on the network. Inbound traffic lands
 * in a queue the implementation owns — the same shape the HAL input path uses,
 * and the only shape that survives a real radio (firmware-architecture.md:
 * drive the modem as an event, never poll it in a loop).
 *
 * No LVGL, no sockets in this header. Each target supplies one or more
 * implementations (a tr_ops_t) and selects one at startup:
 *
 *   host/src/transport_fixture.c  JSON file replayed as events (default;
 *                                 the public demo and every golden/unit test)
 *   model/transport_relay.c       the relay transport (WS + bounded frames)
 *   hal/esp32s3/transport_http.c  esp_http_client + esp_websocket_client
 *                                 (board week — the app does not change)
 *
 * tr_send() is asynchronous by contract: it returns an id the store marks
 * PENDING; the ack events later move it SERVER -> DEVICE -> READ, which is
 * exactly the ack scale ui_message_t.ack renders as delivery marks.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/chat_model.h"   /* UI_CHAT_NAME_LEN, UI_CHAT_ID_LEN        */
#include "model/messages.h"     /* UI_MSG_FROM_LEN, UI_MSG_BODY_LEN, acks  */

/* A chat's stable id (the relay jid; the fixture synthesizes one). */
#define TR_CHAT_ID_LEN  UI_CHAT_ID_LEN
/* A message's stable id (the relay key.id; the fixture synthesizes one). */
#define TR_MSG_ID_LEN   UI_MSG_ID_LEN
/* Status / error text carried by TR_EV_STATUS and TR_EV_ERROR. */
#define TR_STATUS_LEN   48

typedef enum {
    TR_EV_STATUS = 0,  /* transport status text changed (.status)        */
    TR_EV_CHAT,        /* upsert a chat (.chat_id, .name, .group, .sms)  */
    TR_EV_MESSAGE,     /* append a message (fields below)                */
    TR_EV_ACK,         /* move one outgoing message's ack forward        */
    TR_EV_ERROR,       /* transport failure (.status = the reason)       */
    TR_EV_SENT_ID,     /* the server assigned a real id for a queued msg */
    TR_EV_RESET,       /* the server replayed a gap: drop stale state   */
} tr_ev_kind_t;

/* One inbound event. Fields are per-kind; unused fields are zero. ts is
 * unix seconds, the store's own scale (model/messages.h) — rendering
 * converts to local time, so sync stays pure and deterministic. */
typedef struct {
    tr_ev_kind_t kind;
    char chat_id[TR_CHAT_ID_LEN];
    char msg_id[TR_MSG_ID_LEN];
    /* SENT_ID: the server's id. `msg_id` carries the LOCAL id we gave it
     * (e.g. "relay-1"); `server_id` is what the server assigned. */
    char server_id[TR_MSG_ID_LEN];
    char name[UI_CHAT_NAME_LEN];  /* CHAT: display name (""); MESSAGE: the
                                    chat's known name, so sync can fill a
                                    chat that arrived before its name did */
    char from[UI_MSG_FROM_LEN];   /* MESSAGE: group sender ("" in 1:1)     */
    /* Preview text (UI_MSG_BODY_LEN = 256 B). Long messages (> 255 B, up to
     * DP_MSG_BODY_STREAM_MAX = 64 KB) carry their preview here, their full
     * UTF-8 byte length in `body_len`, and stream their full text straight to
     * the SD card via msg_store_stream_body_chunk() — keeping r_q[256] lean. */
    char     body[UI_MSG_BODY_LEN];    /* MESSAGE: text or 255 B preview   */
    uint32_t body_len;                 /* MESSAGE: full byte len if >255, else 0 */
    char status[TR_STATUS_LEN];   /* STATUS / ERROR                       */
    /* MESSAGE (Leg 3): reply metadata — the id of the message being
     * answered and a snippet of it ("" = a plain message). A backend that
     * never fills these leaves a plain thread; the store persists whatever
     * an event carries. */
    char reply_to_id[DP_MSG_ID_LEN];
    char reply_preview[DP_MSG_REPLY_PREVIEW];
    /* CHAT: the row's full state as the backend knows it (the fixture
     * replays the JSON fields; the relay fills them from its snapshot). */
    char last[UI_CHAT_TEXT_LEN];   /* snippet ("" = none)                 */
    char time[8];                  /* "HH:MM" display string              */
    uint16_t unread;               /* unread count                        */
    bool family;                   /* member of the FAMILY category       */
    bool favorite;                 /* pinned to FAVORITES                 */
    /* CHAT: NOTIF-6 — the backend's mute state for this chat (row state,
     * like the curation flags). Tri-state like gm: -1 = the event does not
     * carry mute (a relay chat frame never does — leave the local mute
     * alone); 0/1 = present, this is the chat's mute. */
    int8_t muted;
    uint32_t ts;                  /* MESSAGE: unix seconds                */
    bool fresh;                   /* MESSAGE: arrived live (not replayed
                                    history) — only these bump unread      */
    bool mine;                    /* CHAT/MESSAGE: last was / is ours     */
    bool group;                   /* CHAT                                 */
    bool sms;                     /* CHAT: non-WhatsApp chat              */
    uint8_t ack;                  /* MESSAGE / ACK: UI_MSG_ACK_* scale    */
    /* CHAT: the chat's group bitmask — bit N set = member of chat_groups
     * index N (max 6 bits, the chat_groups cap). 0 = none; negative =
     * unset, leave existing assignments alone. */
    int8_t gm;
} tr_event_t;

/* Startup configuration. The implementation reads only what it needs: the
 * fixture ignores url/api_key; the relay ignores data_path. */
typedef struct {
    const char *url;        /* backend base, e.g. "http://127.0.0.1:3000"  */
    const char *api_key;    /* NULL = none                                 */
    const char *data_path;  /* fixture JSON file (NULL = default chain)    */
    int         poll_ms;    /* reconnect / poll tuning (default 2000)     */
} tr_config_t;

/* One implementation of the seam. The dispatcher (model/transport.c) holds
 * the current ops; app code calls only the tr_* functions below. */
typedef struct {
    const char *name;   /* "fixture" | "relay" — shown in the bench/status  */
    void (*start)(const tr_config_t *cfg);
    void (*stop)(void);
    int  (*poll)(tr_event_t *out, int max);      /* drain; 0 = nothing new */
    int  (*depth)(void);                         /* queued events NOW (F5c:
                                                 * the burst gate reads it;
                                                 * NULL = unknown, reads 0) */
    int  (*send)(const char *chat_id, const char *text,
                 char *out_id, size_t n);        /* async; writes the id   */
    int  (*mark_read)(const char *chat_id);      /* fire-and-forget        */
    const char *(*status)(void);
    /* Fire-and-forget: set the given chat's group mask (bits 0..5 = the
     * chat_groups cap) and ask the backend to persist it. NULL-safe: an
     * implementation without the pointer refuses (-1). */
    int  (*group_set)(const char *chat_id, uint8_t mask);
} tr_ops_t;

/* Select the implementation (before tr_start). NULL restores "none". */
void tr_set_ops(const tr_ops_t *ops);

/* Bring the transport up. The implementation owns its thread/socket from
 * here on; this call returns without doing network I/O in the UI task. */
void tr_start(const tr_config_t *cfg);

/* Tear it down (clean shutdown). */
void tr_stop(void);

/* Drain up to `max` events into out (one per call). 0 = nothing new,
 * <0 = the transport died (the store keeps its last state — offline
 * behaviour from §9). The UI task calls this in a tight loop each
 * iteration; it must never block. */
int tr_poll(tr_event_t *out, int max);

/* How many events are queued inside the implementation RIGHT NOW
 * (F5c's burst gate: depth > 4 caps the pump's drain at 8/tick and
 * coalesces redraws to 4 Hz). 0 when the implementation does not
 * report one — the pump then behaves as before (drain-all, refresh
 * per dirty pass). */
int tr_queue_depth(void);

/* Send a text message. Asynchronous: on success writes a local id (n bytes
 * available) that the caller's store marks PENDING and returns 0; the ack
 * events later move it forward. <0 = not even queued (bad args / no
 * transport). */
int tr_send(const char *chat_id, const char *text, char *out_id, size_t n);

/* Mark a chat read on the backend (fire-and-forget; <0 = not queued). */
int tr_mark_read(const char *chat_id);

/* Tell the backend that `chat_id` is a member of the groups in `mask`
 * (bit N set = group N; 0 = no group). Fire-and-forget; the backend answers
 * with a `group` frame carrying the authoritative mask. <0 = not queued
 * (bad args, queue full, no transport). */
int tr_group_set(const char *chat_id, uint8_t mask);

/* One-line status for the bench/status: "fixture", "relay: live", ... */
const char *tr_status(void);

/* M26(c): the relay transport's persistence step — the Core-0 io worker
 * (kernel/dp_workers.c) and the WASM inline pump call this every pass. The
 * UI-thread pump only MARKS the cursor / send-seq high-water dirty; THIS is
 * where the flash writes happen, so no frame ever pays the I/O stall. Every
 * target links the model boundary (transport_relay.c), so the worker calls
 * it unconditionally; transports other than relay have no state here. */
void tr_relay_worker_step(uint32_t now_ms);
