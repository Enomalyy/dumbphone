/*
 * messages.h — the per-chat message store (spec §14.7, built on §16.4).
 *
 * Messages belong to a chat. Phase 4 (F5a): a chat's identity is its
 * STABLE uid (chat_dir.h), so every call here takes a chat_uid_t and the
 * RAM ring is found by uid — never by a list position. The list re-sorts
 * under the user's eyes; a ring is keyed by who the chat is, so it is
 * never invalidated by a re-sort.
 *
 * F5b: the ring is GONE. History lives on 4 KB pages over DP_TIER_SD
 * (msg_store.h), with a flash hot-tail mirror for the 16 most recently
 * active chats and a circular WAL for power-cut recovery. Reads come in
 * two shapes:
 *   - ui_chat_messages_load(): the transitional synchronous facade the
 *     UI pages still call (bounded: staging + the pages behind it);
 *   - model_messages_acquire_window(): the non-blocking window API —
 *     pinned pages + a window descriptor, DP_WIN_LOADING while a fetch
 *     is in flight (render a skeleton), DP_WIN_MEDIA_ABSENT when the SD
 *     card is gone and only the tail mirror answers (Rule D4: older
 *     history is explicitly unavailable, never fabricated).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/chat_dir.h"   /* chat_uid_t */
#include "model/msg_store.h"  /* dp_msg_window_t + the window API */

#ifdef __cplusplus
extern "C" {
#endif

#define UI_MSG_MAX_PER_CHAT 24   /* per-chat message cap               */
#define UI_MSG_BODY_LEN     256  /* long messages wrap, not truncate   */
#define UI_MSG_FROM_LEN     16   /* group sender name ("" in 1:1)      */
#define UI_MSG_ID_LEN       24   /* stable message id (transport seam) */

/* F5a's ring capacity, kept as a name only: F5b deleted the ring
 * (g_store[32], 233,600 B) with the paged store. The window API's cap
 * is DP_MSG_WINDOW_MAX (msg_store.h). */
#define UI_MSG_RING_SLOTS 32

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

/* A display cut (the UI record's ceiling, the expand buffer's) must never
 * end mid-sequence: back over a trailing continuation run and drop an
 * incomplete lead sequence. Returns the safe length (<= n). Eli 10/12:
 * the ellipsis at a cut point has to sit on a character boundary. */
static inline size_t utf8_safe_cut(const char *s, size_t n)
{
    if (n == 0) {
        return 0;
    }
    size_t i = n - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) {
        i--;                       /* over the continuation run */
    }
    unsigned char c = (unsigned char)s[i];
    if ((c & 0x80) == 0x00) {
        return n;                  /* ASCII lead: the char is complete */
    }
    int need = (c & 0xE0) == 0xC0 ? 2
             : (c & 0xF0) == 0xE0 ? 3
             : (c & 0xF8) == 0xF0 ? 4 : 1;
    size_t have = n - i;           /* bytes of this char inside the cut */
    return have >= (size_t)need ? n : i;
}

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

/* MSG-7: bounded PENDING lifetime. An outgoing message that is still
 * PENDING after this many seconds flips to FAILED (! mark, text intact)
 * and never accepts a later ack. The NUMBER's authority is
 * docs/constraints.json ("ui_msg_pending_timeout_s", roadmap Rule 3);
 * this mirror is asserted equal to the generated DP_CONSTRAINT_ macro in
 * test_host.c. The sweep runs from the shell's 1 s clock tick and only
 * while a transport has been seen (a pure-JSON demo never sweeps). */
#define UI_MSG_PENDING_TIMEOUT_S 20u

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
    /* Leg 2 (chat D-pad nav): the store's own sequence number of this
     * record — the identity msg_store_read_body() needs to fetch a spilled
     * body back in full. 0 for records that never came from the store (the
     * JSON seam, synthetic test records). */
    uint32_t seq;
    /* The body is INCOMPLETE: the record stopped short of the stored text
     * (a spill whose side object did not come back, or a body cut at the
     * record's ceiling) and the truncation marker is in `body`. The reader
     * may expand the message (msg_store_read_body) to see all of it. */
    bool     body_truncated;
    /* Leg 3 (chat D-pad nav): reply metadata — the id of the message this
     * one answers ("" = plain) and a snippet of the answered message.
     * The store record carries both; the thread does not render the quote
     * yet, but the metadata round-trips so a reply survives a reboot. */
    char     reply_to_id[DP_MSG_ID_LEN];
    char     reply_preview[DP_MSG_REPLY_PREVIEW];
} ui_message_t;

typedef struct {
    chat_uid_t   uid;    /* the chat this ring belongs to (0 = free slot) */
    ui_message_t msgs[UI_MSG_MAX_PER_CHAT];
    int          count;   /* oldest first                       */
} ui_chat_msgs_t;

/* Target-source seam (host: the JSON parser). reset() clears every ring
 * for a fresh load; set() fills one chat's ring and orders it oldest
 * first. Both run before any page reads the store. */
void model_messages_reset(void);

/* The transport-claim clear (sync.c): when the JSON source wrote into
 * the store before the transport took it over, clear what the source
 * wrote (staging + meta) — never the durable history. No-op unless a
 * source load happened since the last claim. */
void model_messages_clear_if_json(void);
void model_messages_set(chat_uid_t uid, const ui_message_t *msgs, int n);

/* Append one message to the chat `uid`'s ring in ts order (the oldest is
 * dropped when the ring is full; a message older than a full ring's oldest
 * is dropped without evicting anything). A duplicate id is a no-op — the
 * seam may redeliver. Returns 0 on append, -1 for an unknown/none uid,
 * -2 for a duplicate id. */
int model_messages_append(chat_uid_t uid, const ui_message_t *m);

/* Eli #1.5: append with the event's FULL body for the store, while the UI
 * record keeps its 256-byte display copy. full_body may be NULL (the
 * record's body is used). The store's spill ceiling decides what is kept;
 * the display copy decides what the collapsed bubble shows. */
int model_messages_append_ext(chat_uid_t uid, const ui_message_t *m,
                              const char *full_body);
/* Append a message whose full body (> 255 B, up to 64 KB) is streamed to the
 * SD card via msg_store_stream_body_chunk(): marks the record spilled with
 * `full_body_len` without consuming an in-RAM spill queue slot. */
int model_messages_append_streamed(chat_uid_t uid, const ui_message_t *m,
                                   uint32_t full_body_len);

/* Move one outgoing message's ack forward (never back — the scale only
 * advances). 1 when applied, 0 when the id is unknown or the ack did not
 * change. */
/* The stale-redelivery cutoff (msg_store_stale_cutoff_ts): oldest ts
 * among the newest window; 0 when the window is not full. */
uint32_t model_messages_stale_cutoff_ts(chat_uid_t uid);

int model_messages_ack(chat_uid_t uid, const char *msg_id, uint8_t ack);

/* MSG-7: flip the FIRST outgoing message of chat `uid` that is still
 * PENDING and older than `timeout_s` seconds (at `now`) to FAILED, in
 * place. Writes its id into out_id (NUL-terminated, truncated safely)
 * and returns 1; returns 0 when the chat has no expired PENDING message.
 * The text is kept — losing what the user wrote would be the real bug —
 * and a FAILED message never accepts a later ack (the scale only
 * advances, and FAILED sits above the wire scale). */
int model_messages_expire_pending(chat_uid_t uid, uint32_t now,
                                  uint32_t timeout_s, char *out_id, size_t cap);

/* Rename one message id in place (e.g. the local "relay-N" a send queued
 * with -> the server's id). Returns 1 if a message with old_id was found
 * and renamed, 0 otherwise. Refuses (returns 0) if new_id is empty or
 * old_id == new_id. */
int model_messages_rekey_id(chat_uid_t uid, const char *old_id, const char *new_id);

/* Copy chat `uid`'s messages into out (oldest first). Returns 0 on
 * success, <0 when the chat has no messages (the page then shows its
 * honest empty state). F5b: served by the paged store — staging pages
 * plus a bounded synchronous read of the pages behind them. */
int ui_chat_messages_load(chat_uid_t uid, ui_chat_msgs_t *out);

/* The echo guard (sync.c): find a PENDING outgoing message with the same
 * ts and body but a different id, rekey it to new_id and advance its ack.
 * 1 consumed, 0 none. Scans the RAM staging only — an echo lands seconds
 * after the send, while the bubble is still staging-resident. */
int model_messages_consume_echo(chat_uid_t uid, uint32_t ts, const char *body,
                                const char *new_id, uint8_t ack);

/* ---- the F5b window API (non-blocking; replaces the copy-based load
 * for anything that pages) -------------------------------------------
 *
 * out is caller-owned and carries 24 x 340 B: put it in DP_BIG_BSS,
 * never on the task stack. before_seq is the exclusive upper bound
 * (0 = the newest window); count <= DP_MSG_WINDOW_MAX. The call never
 * blocks: a cold page posts the fetch and the window reports
 * DP_WIN_LOADING (render a skeleton, retry on completion); with the SD
 * card gone the newest page serves from the staging/tail mirror and
 * older pages report DP_WIN_MEDIA_ABSENT. Release unpins the window's
 * pages. */
int model_messages_acquire_window(chat_uid_t uid, uint32_t before_seq,
                                  int count, dp_msg_window_t *out);
void model_messages_window_release(dp_msg_window_t *out);

/* F5c: convert an acquired window into the UI message array — the SAME
 * rules the façade applies (rec_to_ui + spill bodies resolved through
 * the sidecar), so the window API renders byte-identically to the copy
 * load. Sets out->uid and out->count; returns the number of messages
 * stored (0 = empty window). The chat view uses this to render the
 * window API's result without duplicating the conversion. */
int model_messages_window_to_msgs(const dp_msg_window_t *w,
                                  ui_chat_msgs_t *out);

/* The newest message's ts in the chat, 0 when it has none. Orders the
 * store's compaction (model/store.c keeps recent conversations first). */
uint32_t model_messages_last_ts(chat_uid_t uid);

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
