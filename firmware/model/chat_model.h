/*
 * chat_model.h — what the chat list renders, and where it comes from.
 *
 * The model layer is where phone data lives (spec §16.4): the UI reads it,
 * and the relay writes it later (spec §9). The shell owns the rendering;
 * the rows are data.
 *
 * Phase 4 (F5a): a chat's identity is a STABLE uid (chat_dir.h), never its
 * position in a list. Every public call here takes a chat_uid_t; the
 * directory (model/chat_dir.c) owns the 576-slot partitioned table
 * (512 WhatsApp + 64 SMS) and the recency sort both partitions share.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "model/chat_dir.h"   /* chat_uid_t, UI_CHAT_MAX, flags, dp_chat_hdr_t */
#include "model/messages.h"   /* ui_message_t (the live store's set_last) */

#ifdef __cplusplus
extern "C" {
#endif

#define UI_CHAT_ID_LEN     64
#define UI_CHAT_NAME_LEN   64
#define UI_CHAT_TEXT_LEN   128

typedef struct {
    chat_uid_t uid;                 /* stable identity (F5a)               */
    char     name[UI_CHAT_NAME_LEN];
    char     last[UI_CHAT_TEXT_LEN];   /* snippet as sent (may be "[image]") */
    char     time[8];                  /* "HH:MM"                            */
    uint16_t unread;
    bool     mine;                     /* last message was ours -> "You:"    */
    bool     group;
    bool     family;                   /* member of the FAMILY category      */
    bool     favorite;                 /* pinned to FAVORITES (= PINNED)     */
    bool     muted;                    /* NOTIF-6: no sound/vibration for new
                                          messages in this chat              */
    bool     sms;                      /* DP_CHAT_FLAG_SMS mirrored onto the
                                          row (the directory owns it; JSON
                                          fixture rows carry it directly)    */
} ui_chat_t;

typedef struct {
    ui_chat_t chats[UI_CHAT_MAX];
    int       count;
    int       archived_count;
} ui_chat_list_t;

/* The LIVE chat list, fed by the transport seam through model/sync.c
 * (spec §9 / issue #20). Transport events upsert chats and their messages
 * here; pages read a snapshot of it. An empty live store means "no
 * transport data yet" — callers fall back to the JSON source. */
void model_chats_live_reset(void);
int  model_chats_snapshot(ui_chat_list_t *out);   /* 0 = has chats, -1 = none */

/* Upsert a chat by id: create it (name may be "") or return the existing
 * uid; a non-empty name updates the stored one. The partition is chosen by
 * `sms` (DP_CHAT_FLAG_SMS), never by insertion order. Returns the uid, or
 * DP_CHAT_UID_NONE when the chosen partition is full of pinned chats. */
chat_uid_t model_chat_upsert(const char *id, const char *name, bool group,
                             bool sms);

/* The uid of chat `id` in the live directory, or DP_CHAT_UID_NONE. */
chat_uid_t model_chat_uid_by_id(const char *id);

/* The id behind a live uid ("" when unknown). */
const char *model_chat_id(chat_uid_t uid);

/* Fill out with the live uids in view order (most recent first); returns
 * the count written. The directory's own iteration for store compaction,
 * the storage page and the tests. */
int model_chats_uids(chat_uid_t *out, int max);

/* How many chats the live directory holds (0 = none yet). */
int  model_chats_live_count(void);

/* The live store's archived count: the directory's demoted-chat count when
 * there is one, else the JSON/META override (0 when unset). */
int  model_chats_live_archived(void);

/* Copy one live row out, plus its per-chat transport flag. 0 on success,
 * -1 when the uid is unknown. Read-only: the caller (model/store.c) needs
 * the row as the UI would see it. */
int  model_chat_get(chat_uid_t uid, ui_chat_t *out, bool *sms);

/* Apply one message to its chat row: last-message snippet, time, mine
 * flag; the recency key moves only forward (an older backfill never moves
 * a chat — SYNC-1/2). */
void model_chat_set_last(chat_uid_t uid, const ui_message_t *m);

/* Raise the unread count by one (a live incoming message; sync.c calls it
 * for fresh events only — replayed history carries its own count). */
void model_chat_bump_unread(chat_uid_t uid);

/* Apply a CHAT event's full row state (spec §9): the snippet, display time,
 * unread count and curation flags exactly as the backend announced them.
 * Called by sync.c; the chat must exist (model_chat_upsert first). */
void model_chat_set_row(chat_uid_t uid, const char *last, const char *time,
                        uint16_t unread, bool mine, bool family,
                        bool favorite);

/* Mark a chat active NOW (SYNC-2/4): a live message newer than its newest
 * known message arrived, or this user just sent one. The recency touch is
 * the monotonic counter that breaks same-ts ties — the uid never changes,
 * so an open conversation is never invalidated by the re-sort. */
void model_chats_bump_activity(chat_uid_t uid);
/* Set a chat's recency timestamp directly (the durable order signal):
 * used by the boot order-restore, where the ts IS the recency and the
 * touch counter alone would sort every chat at ts==0. */
void model_chats_set_recency(chat_uid_t uid, uint32_t ts);

/* Clear a chat's unread count (the user opened it). */
void model_chat_clear_unread(chat_uid_t uid);

/* ---- NOTIF-3/4: the open conversation and the global unseen state ------ */

/* Record which conversation the user is reading (the canonical chat id),
 * or NULL/"" when none is open. The conversation page sets this on open
 * and clears it on hide; sync.c reads it to keep a message in the open
 * chat from badging its own chat (NOTIF-3). Ids survive the list's
 * reorderings: the open chat is named, not indexed. */
void model_chats_set_open(const char *id);
bool model_chat_is_open(const char *id);

/* The live store's total unread straight from the rows (NOTIF-4): what the
 * status bar's unseen dot polls, once per iteration, without a snapshot
 * copy. Same scale as model_chats_unread_total(). */
int model_chats_unread_total_live(void);

/* ---- NOTIF-6: per-chat mute -------------------------------------------- */

/* Mute state is row state: it rides the CHAT event / ROW record like the
 * curation flags, and sync.c applies it from the backend's view. The setters
 * exist for the mute UI (a later phase) and the tests. */
void model_chat_set_muted(chat_uid_t uid, bool muted);
bool model_chat_is_muted(chat_uid_t uid);

/* The live store's archived-count field (the JSON source carries one). */
void model_chats_live_set_archived(int n);

/* Fill *out from this target's chat source. Returns 0 on success, <0 when
 * there is no data (the shell then renders an empty state). */
int ui_chat_source_load(ui_chat_list_t *out);

/* Point the source at an explicit file (the shot harness' --data flag):
 * it takes priority over the real-data/sample chain, so golden scenes are
 * deterministic on any machine. NULL restores the default chain. */
void ui_chat_source_set_path(const char *path);

/* Per-chat transport: the SMS flag lives in the directory's frozen flag
 * byte (DP_CHAT_FLAG_SMS) and picks the chat's partition. A JSON-fixture
 * chat (not in the directory) reads as not-SMS. */
void model_chat_set_sms(chat_uid_t uid, bool sms);
bool ui_chat_is_sms(chat_uid_t uid);

/* ---- per-category slice (spec §2) -------------------------------------- */

typedef enum {
    MODEL_CHAT_CAT_ALL = 0,
    MODEL_CHAT_CAT_FAMILY,
    MODEL_CHAT_CAT_UNREAD,
    MODEL_CHAT_CAT_FAVORITES,
    MODEL_CHAT_CAT_ARCHIVED,
    MODEL_CHAT_CAT_COUNT
} model_chat_cat_t;

/* A row in a category slice. Chat rows point into the caller's list;
 * synthetic rows carry no chat pointer. */
typedef enum {
    MODEL_CHAT_ROW_CHAT = 0,   /* .chat is valid            */
    MODEL_CHAT_ROW_NEW_CHAT,   /* trailing "New Chat" (ALL) */
    MODEL_CHAT_ROW_ARCHIVED,   /* summary, .archived_count  */
    MODEL_CHAT_ROW_NO_DATA     /* source unavailable        */
} model_chat_row_kind_t;

typedef struct {
    const ui_chat_t *chat;
    uint8_t kind;              /* model_chat_row_kind_t */
    int archived_count;        /* valid for MODEL_CHAT_ROW_ARCHIVED */
} model_chat_row_t;

/* Resolve `list` into the rows of category `cat`, in list order (ALL /
 * FAMILY / UNREAD / FAVORITES), capped at `max`. ALL appends one New Chat
 * row after the chats whenever the slice has room; ARCHIVED yields one
 * summary row when archived_count is non-zero. A NULL list yields a single
 * NO_DATA row — the honest empty state, not a fabricated demo list. */
int model_chats_slice(const ui_chat_list_t *list, model_chat_cat_t cat,
                      model_chat_row_t *rows, int max);

/* Total unread across all chats (0 for a NULL list). Feeds HOME's widget. */
int model_chats_unread_total(const ui_chat_list_t *list);

#ifdef __cplusplus
}
#endif