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
#include "model/messages.h"
#include "model/store.h"

/* The dedup table: message ids already applied. A transport may redeliver
 * (a reconnect re-sends the last page of messages); the store must not. */
#define SYNC_SEEN_MAX 1024
/* 24 KB of ids, read only by the UI task: PSRAM on the device, plain BSS on
 * the host (issue #35 item 5). */
static DP_BIG_BSS char g_seen[SYNC_SEEN_MAX][UI_MSG_ID_LEN];
static int  g_seen_n = 0;

/* The transport's first CHAT event takes ownership of the message store:
 * if the UI fell back to the JSON source before any transport data arrived
 * (an empty live store), that fallback wrote into the same per-chat slots
 * the transport will fill — clear them so a chat is never half-JSON,
 * half-transport. */
static bool g_chat_seen = false;

static bool g_dirty = false;

void sync_reset(void)
{
    memset(g_seen, 0, sizeof g_seen);
    g_seen_n = 0;
    g_chat_seen = false;
    g_dirty = false;
}

/* True when the id has not been seen (and is now recorded). An empty id is
 * never deduped — a message without one is applied as-is. */
static bool seen_add(const char *id)
{
    if (!id[0]) {
        return true;
    }
    for (int i = 0; i < g_seen_n; i++) {
        if (strcmp(g_seen[i], id) == 0) {
            return false;
        }
    }
    if (g_seen_n < SYNC_SEEN_MAX) {
        snprintf(g_seen[g_seen_n], UI_MSG_ID_LEN, "%s", id);
        g_seen_n++;
    }
    return true;
}

void sync_apply(const tr_event_t *ev)
{
    if (!ev) {
        return;
    }
    switch (ev->kind) {
    case TR_EV_CHAT: {
        if (!g_chat_seen) {
            g_chat_seen = true;
            model_messages_reset();
            model_chats_reset_sms();
        }
        /* The event carries the row's full state as the backend knows it:
         * name, kind and curation flags plus snippet/time/unread. */
        int idx = model_chat_upsert(ev->chat_id, ev->name, ev->group);
        if (idx >= 0) {
            model_chat_set_sms(idx, ev->sms);
            model_chat_set_row(idx, ev->last, ev->time, ev->unread,
                               ev->mine, ev->family, ev->favorite);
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
        if (!seen_add(ev->msg_id)) {
            return;   /* redelivery — the store already has it */
        }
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
        if (model_messages_append(idx, &m) != -1) {
            model_chat_set_last(idx, &m);
            /* Only a LIVE incoming message raises the badge: replayed
             * history carries its own count in the CHAT event. */
            if (ev->fresh && !m.mine) {
                model_chat_bump_unread(idx);
                /* The badge is row state, not message state: journal it as a
                 * row so a reboot restores the count the user actually saw. */
                store_journal_row(idx);
            }
            g_dirty = true;
            store_journal(ev);
        }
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
