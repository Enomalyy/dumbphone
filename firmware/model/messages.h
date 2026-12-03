/*
 * messages.h — the per-chat message store (spec §14.7, built on §16.4).
 *
 * Messages belong to a chat: one slot per chat index (into ui_chat_list_t),
 * filled by the target's source (host: the JSON fixture parser) and read by
 * the conversation page. The model owns the storage and the pure helpers
 * over it; the UI renders, the relay will write later (spec §9).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_MSG_MAX_PER_CHAT 24   /* per-chat message cap               */
#define UI_MSG_BODY_LEN     256  /* long messages wrap, not truncate   */
#define UI_MSG_FROM_LEN     16   /* group sender name ("" in 1:1)      */
#define UI_MSG_ID_LEN       24   /* stable message id (transport seam) */

/* Delivery state on the WAHA WAMessageAck scale (outgoing only):
 * PENDING = nothing shown, SERVER = one mark, DEVICE = two marks,
 * READ/PLAYED = two accent marks. WAHA's ERROR (-1) has no value here —
 * a failed send is known locally by the sender and never reaches the
 * peer, so the store only carries 0..4. */
#define UI_MSG_ACK_PENDING 0
#define UI_MSG_ACK_SERVER  1
#define UI_MSG_ACK_DEVICE  2
#define UI_MSG_ACK_READ    3
#define UI_MSG_ACK_PLAYED  4

/* Two LOCAL-ONLY states, above the WA scale and never on the wire (#25):
 *
 *   UI_MSG_ACK_LOCAL  — there is nothing to deliver: a recorded voice note
 *                       with no audio path yet. Renders as a plain bubble.
 *   UI_MSG_ACK_FAILED — the transport refused to queue it. The text is kept
 *                       (losing what the user wrote would be the real bug) and
 *                       the bubble carries an attention mark. A failed message
 *                       is never acked afterwards: retrying sends a NEW
 *                       message, because the scale only advances. */
#define UI_MSG_ACK_LOCAL   254
#define UI_MSG_ACK_FAILED  255

/* A divider belongs between two consecutive messages when the gap exceeds
 * this many minutes (or they fall on different days). */
#define UI_MSG_GAP_MIN 10

typedef struct {
    uint32_t ts;     /* unix seconds; larger = newer (issue #35) */
    bool     mine;   /* true = outgoing (right bubble)          */
    uint8_t  ack;    /* WAHA WAMessageAck scale, outgoing only  */
    char     id[UI_MSG_ID_LEN];      /* stable id (transport seam) */
    char     from[UI_MSG_FROM_LEN];  /* group sender, "" in 1:1 */
    char     body[UI_MSG_BODY_LEN];
} ui_message_t;

typedef struct {
    ui_message_t msgs[UI_MSG_MAX_PER_CHAT];
    int          count;   /* oldest first                       */
} ui_chat_msgs_t;

/* Target-source seam (host: the JSON parser). reset() clears every slot
 * for a fresh load; set() fills one chat's slot and orders it oldest
 * first. Both run before any page reads the store. */
void model_messages_reset(void);
void model_messages_set(int chat_idx, const ui_message_t *msgs, int n);

/* Append one message to chat `chat_idx`'s slot in ts order (the oldest is
 * dropped when the slot is full; a message older than a full slot's oldest
 * is dropped without evicting anything). A duplicate id is a no-op — the
 * seam may redeliver. Returns 0 on append, -1 for an out-of-range index,
 * -2 for a duplicate id. */
int model_messages_append(int chat_idx, const ui_message_t *m);

/* Move one outgoing message's ack forward (never back — the scale only
 * advances). 1 when applied, 0 when the id is unknown or the ack did not
 * change. */
int model_messages_ack(int chat_idx, const char *msg_id, uint8_t ack);

/* Rename one message id in place (e.g. the local "relay-N" a send queued
 * with -> the server's id). Returns 1 if a message with old_id was found
 * and renamed, 0 otherwise. Refuses (returns 0) if new_id is empty or
 * old_id == new_id. */
int model_messages_rekey_id(int chat_idx, const char *old_id, const char *new_id);

/* Copy chat `chat_idx`'s messages into out (oldest first). Returns 0 on
 * success, <0 when the index is out of range or the chat has no
 * messages (the page then shows its honest empty state). */
int ui_chat_messages_load(int chat_idx, ui_chat_msgs_t *out);

/* The newest message's ts in the chat, 0 when it has none. Orders the
 * store's compaction (model/store.c keeps recent conversations first). */
uint32_t model_messages_last_ts(int chat_idx);

/* The store's ts is unix seconds (issue #35 item 3): sortable, never
 * clamped, and the same scale the relay's wire format carries (#36).
 * Rendering is local-time, so these helpers convert at the edge. */

/* The clock a NEW message is stamped with. time(NULL) by default; a frozen
 * harness run pins it (ui_shell_set_clock_freeze) so a message sent during a
 * scene carries the seeded moment instead of the wall clock, and its golden
 * frame stays reproducible minute to minute. */
uint32_t ui_msg_now(void);
void     ui_msg_set_clock(uint32_t (*fn)(void));   /* NULL = time(NULL) */

/* ts for local `days_ago` days ago at `hh:mm` — the fixture's day/time
 * pair (day 0 = today) and any target that has a wall clock. 0 when the
 * local calendar cannot represent it. */
uint32_t ui_msg_ts_from_local(int days_ago, int hh, int mm);

/* Format ts for display: "HH:MM" today, "yest HH:MM" yesterday,
 * "N d HH:MM" older. buf must hold at least 12 characters. */
void ui_msg_time_fmt(uint32_t ts, char *buf, size_t len);

/* True when a divider belongs between consecutive messages a (older) and
 * b (newer): the gap exceeds UI_MSG_GAP_MIN minutes or the local day
 * changes. */
bool ui_msg_needs_divider(const ui_message_t *a, const ui_message_t *b);

#ifdef __cplusplus
}
#endif
