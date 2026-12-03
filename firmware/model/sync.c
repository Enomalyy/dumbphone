/*
 * sync.c — apply transport events to the local store (see sync.h).
 *
 * Pure model code: no sockets, no LVGL. The unit tests feed it a fake
 * transport and assert on the store, which is exactly what the real UI
 * thread does one level up (ui_shell drains tr_poll -> sync_apply).
 */

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"     /* DP_BIG_BSS: the store lives in PSRAM on the chip */
#include "model/sync.h"
#include "model/chat_model.h"
#include "model/chat_groups.h"
#include "model/messages.h"
#include "model/store.h"

/* The dedup table: message ids already applied. A transport may redeliver
 * (a reconnect re-sends the last page of messages); the store must not. */
#define SYNC_SEEN_MAX 1024
/* 24 KB of ids, read only by the UI task: PSRAM on the device, plain BSS on
 * the host (issue #35 item 5). */
static DP_BIG_BSS char g_seen[SYNC_SEEN_MAX][UI_MSG_ID_LEN];
static int  g_seen_n = 0;
static int  g_seen_head = 0;

/* Scratch slot for checking whether a full chat dropped an ancient message
 * (PSRAM on the device, never on the task stack). */
static DP_BIG_BSS ui_chat_msgs_t g_tmp_msgs;

/* The transport's first CHAT or MESSAGE event takes ownership of the message
 * store: if the UI fell back to the JSON source before any transport data
 * arrived (an empty live store), that fallback wrote into the same per-chat
 * slots the transport will fill — clear them once so a chat is never
 * half-JSON, half-transport, and so a MESSAGE replayed before the first CHAT
 * in offline.log is not wiped when that CHAT arrives. */
static bool g_chat_seen = false;

static bool g_dirty = false;

void sync_reset(void)
{
    memset(g_seen, 0, sizeof g_seen);
    g_seen_n = 0;
    g_seen_head = 0;
    g_chat_seen = false;
    g_dirty = false;
}

static void claim_store(void)
{
    if (!g_chat_seen) {
        g_chat_seen = true;
        model_messages_reset();
        model_chats_reset_sms();
    }
}

/* True when the id has already been seen in the ring. An empty id is never
 * deduped — a message without one is applied as-is. */
static bool seen_has(const char *id)
{
    if (!id[0]) {
        return false;
    }
    for (int i = 0; i < g_seen_n; i++) {
        if (strcmp(g_seen[i], id) == 0) {
            return true;
        }
    }
    return false;
}

static void seen_record(const char *id)
{
    if (!id[0]) {
        return;
    }
    snprintf(g_seen[g_seen_head], UI_MSG_ID_LEN, "%s", id);
    g_seen_head = (g_seen_head + 1) % SYNC_SEEN_MAX;
    if (g_seen_n < SYNC_SEEN_MAX) {
        g_seen_n++;
    }
}

void sync_apply(const tr_event_t *ev)
{
    if (!ev) {
        return;
    }
    switch (ev->kind) {
    case TR_EV_CHAT: {
        claim_store();
        bool has_row_state = ev->name[0] != '\0' || ev->last[0] != '\0' ||
                             ev->time[0] != '\0' || ev->unread != 0 ||
                             ev->mine || ev->family || ev->favorite ||
                             ev->group || ev->sms;
        if (!has_row_state && ev->gm >= 0) {
            /* Mask-only event (the server's group confirmation): the chat
             * row is untouched; apply the mask for a chat already in the
             * list, and let the carousel redraw. A chat that is NOT in the
             * list is skipped — the mask is applied when the CHAT event
             * that carries it arrives. */
            if (model_chat_index_by_id(ev->chat_id) >= 0) {
                model_group_set_mask(ev->chat_id, (uint8_t)ev->gm);
                g_dirty = true;
            }
            break;
        }
        /* The event carries the row's full state as the backend knows it:
         * name, kind and curation flags plus snippet/time/unread. */
        int idx = model_chat_upsert(ev->chat_id, ev->name, ev->group);
        if (idx >= 0) {
            model_chat_set_sms(idx, ev->sms);
            model_chat_set_row(idx, ev->last, ev->time, ev->unread,
                               ev->mine, ev->family, ev->favorite);
            /* The chat's group bitmask (bits 0..5 = groups 0..5). Unset
             * (-1) leaves the existing assignments alone; otherwise the
             * mask REPLACES the chat's membership. */
            if (ev->gm >= 0) {
                model_group_set_mask(ev->chat_id, (uint8_t)ev->gm);
            }
            g_dirty = true;
            /* Durable after the model took it, never before: the journal is
             * a record of applied state (model/store.c). */
            store_journal(ev);
        }
        break;
    }
    case TR_EV_MESSAGE: {
        if (!ev->chat_id[0]) {
            return;
        }
        if (seen_has(ev->msg_id)) {
            return;   /* redelivery — the store already has it */
        }
        claim_store();
        int idx = model_chat_index_by_id(ev->chat_id);
        if (idx < 0) {
            /* A message for a chat that was never announced: create it.
             * The name (when known) comes with the event, so the row is
             * not left blank when the CHAT event lags behind. */
            idx = model_chat_upsert(ev->chat_id, ev->name, false);
        }
        if (idx < 0) {
            return;   /* store full */
        }
        ui_message_t m;
        memset(&m, 0, sizeof m);
        snprintf(m.id, sizeof m.id, "%s", ev->msg_id);
        snprintf(m.from, sizeof m.from, "%s", ev->from);
        snprintf(m.body, sizeof m.body, "%s", ev->body);
        m.ts = ev->ts;
        m.mine = ev->mine;
        m.ack = ev->ack;

        bool dropped_old = (ui_chat_messages_load(idx, &g_tmp_msgs) == 0 &&
                            g_tmp_msgs.count == UI_MSG_MAX_PER_CHAT &&
                            m.ts < g_tmp_msgs.msgs[0].ts);
        int rc = model_messages_append(idx, &m);
        if (rc == -2) {
            /* Evicted from g_seen[] after >1024 ids, caught by the message
             * store's own dedup: re-remember in the ring and change nothing. */
            seen_record(ev->msg_id);
            break;
        }
        if (rc != 0) {
            break;
        }
        seen_record(ev->msg_id);
        if (dropped_old) {
            /* Older than a full 24-message window: model_messages_append()
             * dropped it without mutating the thread, so neither the row
             * nor the journal may record it. */
            break;
        }
        /* Order previews by message timestamp, not arrival order: an older
         * historical backfill must not overwrite a newer snippet. */
        if (m.ts >= model_messages_last_ts(idx)) {
            model_chat_set_last(idx, &m);
        }
        /* Only a LIVE incoming message raises the badge: replayed
         * history carries its own count in the CHAT event. */
        if (ev->fresh && !m.mine) {
            model_chat_bump_unread(idx);
        }
        g_dirty = true;
        store_journal(ev);
        if (ev->fresh && !m.mine) {
            /* The badge is row state, not message state: journal it as a
             * row AFTER the message so a cut between the two appends never
             * leaves a phantom badge for a message not on disk. */
            store_journal_row(idx);
        }
        break;
    }
    case TR_EV_SENT_ID: {
        /* The server assigned the real id for a message we queued locally
         * (msg_id = the LOCAL id, server_id = the server's). Rename in
         * place; the ACK that follows will arrive with the server id, and
         * model_messages_ack() then advances the right message. Unknown
         * local ids are a no-op — never add a message here. */
        int idx = model_chat_index_by_id(ev->chat_id);
        if (idx >= 0 && model_messages_rekey_id(idx, ev->msg_id, ev->server_id)) {
            g_dirty = true;
        }
        break;
    }
    case TR_EV_RESET: {
        /* The server replayed a gap; the snapshot that follows is authoritative
         * and nothing that arrives later may be treated as already-seen.
         * Honest minimal semantics: clear the dedup ring. (The live store is
         * left untouched — a resnapshot must not tear down existing state —
         * and the seen ring is the only 'already-seen' state sync holds.)
         * The one-shot store claim (g_chat_seen) is deliberately NOT reset:
         * that clearing re-runs only if the transport's first event arrives
         * in a pristine store. */
        memset(g_seen, 0, sizeof g_seen);
        g_seen_n = 0;
        g_seen_head = 0;
        break;
    }
    case TR_EV_ACK: {
        int idx = model_chat_index_by_id(ev->chat_id);
        if (idx >= 0 && model_messages_ack(idx, ev->msg_id, ev->ack)) {
            g_dirty = true;
            store_journal(ev);
        }
        break;
    }
    default:
        /* TR_EV_STATUS / TR_EV_ERROR: no store state — a dead transport
         * leaves the last good data in place (the offline rule). */
        break;
    }
}

bool sync_take_dirty(void)
{
    bool d = g_dirty;
    g_dirty = false;
    return d;
}
