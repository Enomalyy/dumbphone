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
#include "hal/hal_notify.h"  /* NOTIF-5: the sound/vibration seam          */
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

/* The transport's first CHAT or MESSAGE event takes ownership of the message
 * store: if the UI fell back to the JSON source before any transport data
 * arrived (an empty live store), that fallback wrote into the same per-chat
 * slots the transport will fill — clear them once so a chat is never
 * half-JSON, half-transport, and so a MESSAGE replayed before the first CHAT
 * in offline.log is not wiped when that CHAT arrives. */
static bool g_chat_seen = false;

/* MSG-7: the PENDING sweep only runs once the transport has taken the
 * store — a pure-JSON demo (no transport ever) never sweeps its fixture
 * bubbles to FAILED. Set by claim_store(), cleared by sync_reset(). */
static bool g_transport_seen = false;

static bool g_dirty = false;

void sync_reset(void)
{
    memset(g_seen, 0, sizeof g_seen);
    g_seen_n = 0;
    g_seen_head = 0;
    g_chat_seen = false;
    g_transport_seen = false;
    g_dirty = false;
}

static void claim_store(void)
{
    g_transport_seen = true;
    if (!g_chat_seen) {
        g_chat_seen = true;
        /* F5b: the claim clears what the JSON source wrote (staging +
         * meta), never the durable history — the WAL and the SD pages
         * outlive the claim by design. */
        model_messages_clear_if_json();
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
                             ev->group || ev->sms || ev->muted > 0;
        if (!has_row_state && ev->gm >= 0) {
            /* Mask-only event (the server's group confirmation): the chat
             * row is untouched; apply the mask for a chat already in the
             * list, and let the carousel redraw. A chat that is NOT in the
             * list is skipped — the mask is applied when the CHAT event
             * that carries it arrives. */
            if (model_chat_uid_by_id(ev->chat_id) != DP_CHAT_UID_NONE) {
                model_group_set_mask(ev->chat_id, (uint8_t)ev->gm);
                g_dirty = true;
            }
            break;
        }
        /* The event carries the row's full state as the backend knows it:
         * name, kind and curation flags plus snippet/time/unread. The uid
         * is stable (F5a): the partition is chosen by ev->sms at insert,
         * and a chat that changes transport moves partitions in place. */
        chat_uid_t uid = model_chat_upsert(ev->chat_id, ev->name, ev->group,
                                           ev->sms);
        if (uid != DP_CHAT_UID_NONE) {
            model_chat_set_sms(uid, ev->sms);
            /* M32: model_chat_set_row rewrites the chat's flag byte from the
             * row snapshot, which carries no mute, so the row update wipes
             * the local mute. Capture it first so a frame that carries no
             * mute (a relay chat frame) can leave the user's mute alone. */
            const bool muted_now = model_chat_is_muted(uid);
            model_chat_set_row(uid, ev->last, ev->time, ev->unread,
                               ev->mine, ev->family, ev->favorite);
            /* NOTIF-6 / M32: the mute flag is row state like the curation
             * flags — when an event CARRIES it (a backend mute notification,
             * a journal replay) the backend's view wins and the
             * journal/replay carry it. A relay chat frame carries no mute
             * (muted = -1), so it must not touch the local mute: only
             * overwrite when the event actually carries the field. */
            if (ev->muted >= 0) {
                model_chat_set_muted(uid, ev->muted != 0);
            } else if (muted_now) {
                /* The event carried no mute: put back what set_row cleared. */
                model_chat_set_muted(uid, true);
            }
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
        chat_uid_t uid = model_chat_uid_by_id(ev->chat_id);
        if (uid == DP_CHAT_UID_NONE) {
            /* A message for a chat that was never announced: create it.
             * The name (when known) comes with the event, so the row is
             * not left blank when the CHAT event lags behind. A demoted
             * chat coming back is a PROMOTION (the upsert promotes it);
             * the partitions are chosen by ev->sms, never by insertion
             * order (F5a / decisions §34). */
            uid = model_chat_upsert(ev->chat_id, ev->name, false, ev->sms);
        }
        if (uid == DP_CHAT_UID_NONE) {
            return;   /* the partition is full of pinned chats: refused */
        }
        ui_message_t m;
        memset(&m, 0, sizeof m);
        snprintf(m.id, sizeof m.id, "%s", ev->msg_id);
        snprintf(m.from, sizeof m.from, "%s", ev->from);
        /* Display copy: the bubble shows at most the record ceiling. The
         * event body rides at the store's spill ceiling (Eli #1.5), so an
         * explicit bounded copy says "truncation is the point" — the
         * format-truncation diagnostic is right about the widths and wrong
         * about the intent. The FULL body goes to the store below. */
        {
            size_t elen = strlen(ev->body);
            size_t cap = sizeof m.body - 1;
            if (elen > cap) {
                elen = cap;
            }
            memcpy(m.body, ev->body, elen);
            m.body[elen] = '\0';
        }
        m.ts = ev->ts;
        m.mine = ev->mine;
        m.ack = ev->ack;
        /* Leg 3: reply metadata rides the event into the record. */
        snprintf(m.reply_to_id, sizeof m.reply_to_id, "%s", ev->reply_to_id);
        snprintf(m.reply_preview, sizeof m.reply_preview, "%s", ev->reply_preview);

        /* Belt-and-braces guard (Fix 1): an outgoing message echoed back
         * by the relay can land here before the SENT_ID that renamed our
         * pending bubble with the server's id (or it can arrive from a
         * reconnect that re-sends an outgoing message). The pending bubble
         * is PENDING, carries the very same body and timestamp, and still
         * holds the local id — rekey it in place instead of appending a
         * second bubble. The ack also advances to the event's view (the
         * scale only moves forward), so the rekeyed bubble is never left
         * PENDING. This is a guard, not the primary mechanism: the relay's
         * sent-frame re-emission (see relay/relay_core.py) is what keeps
         * the echo from arriving as a duplicate in the first place.
         *
         * Narrow by construction: only a MINE message, only while it is
         * PENDING, only when its body and ts match the event, and only
         * when the id differs (an id that already matches is the dedup
         * path below, not this one). */
        bool echo_consumed = false;
        if (m.mine) {
            /* F5b: the guard is the store's own scan now — a PENDING
             * outgoing message with the same ts and body but a different
             * id, rekeyed in the staging page and acked in one step. */
            if (model_messages_consume_echo(uid, m.ts, m.body, m.id, m.ack)) {
                echo_consumed = true;
            }
        }
        if (echo_consumed) {
            seen_record(ev->msg_id);
            g_dirty = true;
            store_journal(ev);
            store_journal_row(uid);
            break;
        }
        /* SYNC-1/SYNC-2: the chat's recency is its NEWEST KNOWN message
         * time, not the moment we learned a message. Capture the previous
         * newest ts BEFORE the append so the bump decision below can tell a
         * live arrival from an older backfill: a historical message landing
         * in the window must never move its chat (that was the "backfill
         * keeps shuffling chats" defect). Equal ts keeps the arrival order
         * on top (SYNC-4: the physical position is the monotonic counter). */
        uint32_t prev_last_ts = model_messages_last_ts(uid);
        bool newest_known = m.ts >= prev_last_ts;
        /* Stale-redelivery guard — the old ring's dropped_old, adapted
         * to the paged store. A message older than the chat's newest
         * window, whose id dedup (staging/tail) missed, is a redelivery
         * from before the window: the ring dropped it without journaling,
         * and so does the paged store — no append, no journal, no badge.
         * The cutoff is 0 while the window is not full (every id is
         * still resident and dedup catches redeliveries), so live and
         * backfill arrivals within the window are never touched. */
        if (!newest_known) {
            uint32_t cutoff = model_messages_stale_cutoff_ts(uid);
            if (cutoff && m.ts < cutoff) {
                seen_record(ev->msg_id);
                break;
            }
        }
        /* Long relay messages (> 255 B, up to 64 KB) stream their full text
         * directly to SD via msg_store_stream_body_chunk() and carry their
         * full byte length in ev->body_len. Short/inline messages use the
         * regular append path. */
        int rc = (ev->body_len > strlen(ev->body))
               ? model_messages_append_streamed(uid, &m, ev->body_len)
               : model_messages_append_ext(uid, &m, ev->body);
        if (rc == -2) {
            /* Evicted from g_seen[] after >1024 ids, caught by the message
             * store's own dedup: re-remember in the ring. A redelivery of
             * an outgoing message may still carry a NEWER ack — advance it
             * (the scale never moves back), never regress. A duplicate for
             * an incoming message is inert: it changes nothing. */
            if (m.mine && m.ack > 0 &&
                model_messages_ack(uid, ev->msg_id, m.ack)) {
                g_dirty = true;
            }
            seen_record(ev->msg_id);
            break;
        }
        if (rc != 0) {
            /* F5b: the append was refused (EBUSY — the staging tier is
             * full and the worker has not drained, or an argument error).
             * The message is not dropped silently: it stays in the
             * transport's path (the relay retries undelivered sends), and
             * nothing is journalled for a message that never landed. */
            break;
        }
        seen_record(ev->msg_id);
        /* Order previews by message timestamp, not arrival order: an older
         * historical backfill must not overwrite a newer snippet. */
        if (m.ts >= model_messages_last_ts(uid)) {
            model_chat_set_last(uid, &m);
        }
        /* Only a LIVE incoming message raises the badge: replayed
         * history carries its own count in the CHAT event. During store
         * replay the fresh bit reproduces the chat-ORDER bumps (SYNC-5),
         * but the badge itself comes from the ROW record that follows each
         * fresh message — a torn ROW record must never invent a badge
         * (f12-d2), so the bump is gated on !store_replaying(). */
        if (ev->fresh && !m.mine && !store_replaying()) {
            if (!model_chat_is_open(ev->chat_id)) {
                model_chat_bump_unread(uid);
                /* NOTIF-5/NOTIF-6: a badging arrival is the moment for
                 * sound + vibration; a muted chat stays silent (the badge
                 * still rises). The seam is fire-and-forget: the simulator
                 * records the request, the device logs it — no audio
                 * hardware is wired yet (§14.2's open question). */
                if (!model_chat_is_muted(uid)) {
                    hal_notify_request(HAL_NOTIFY_SOUND);
                    hal_notify_request(HAL_NOTIFY_VIBRATE);
                }
            }
            /* NOTIF-3: a fresh message in the conversation the user is
             * READING must not badge its own chat — nothing is unseen.
             * The chat still moves to the top (bump_activity below) and
             * its preview still updates (set_last above); the page
             * re-reads through the dirty flag and its pin chip counts
             * what arrived above the reader's viewport. */
        }
        /* SYNC-2, spec-literal: a chat moves up when a LIVE message newer
         * than its current newest arrives — the receive and the local send
         * alike (compose_send() applies its bubble through this path).
         * Older backfill never moves a chat (that was the "backfill keeps
         * shuffling chats" defect); neither do the guard/redelivery paths
         * above — nothing new arrived. Equal times keep the arrival order:
         * the physical move IS the monotonic counter (SYNC-4). The bump runs
         * LAST — it reorders the store — so every index-based row/message
         * update above used the pre-bump (correct) index. */
        if ((ev->fresh || m.mine) && newest_known) {
            model_chats_bump_activity(uid);
        }
        g_dirty = true;
        store_journal(ev);
        /* F5b: the row is the journal's unit now — every message journals
         * the row's new state (snippet/time/unread/flags) right after it,
         * so a cut between the message and the row never leaves a row
         * describing a message that is not there. The badge is row state:
         * journaling it here (not from the message) keeps f12-d2's rule —
         * a replayed message never invents a badge, the ROW record does. */
        store_journal_row(uid);
        break;
    }
    case TR_EV_SENT_ID: {
        /* The server assigned the real id for a message we queued locally
         * (msg_id = the LOCAL id, server_id = the server's). Rename in
         * place; the ACK that follows will arrive with the server id, and
         * model_messages_ack() then advances the right message. Unknown
         * local ids are a no-op — never add a message here. */
        chat_uid_t uid = model_chat_uid_by_id(ev->chat_id);
        if (uid == DP_CHAT_UID_NONE) {
            break;
        }
        if (model_messages_rekey_id(uid, ev->msg_id, ev->server_id)) {
            g_dirty = true;
        }
        /* MSG-3/MSG-4: the relay's sent frame may carry the ack level the
         * server reported for the send ("a"). Apply it to the message under
         * the SERVER id — that covers the rekeyed bubble and the dedup case
         * where the echo landed first. An absent ack (0) is skipped, and
         * the scale only advances, so a stale or repeated level is inert. */
        if (ev->ack > UI_MSG_ACK_PENDING &&
            model_messages_ack(uid, ev->server_id, ev->ack)) {
            g_dirty = true;
            tr_event_t ae = *ev;
            ae.kind = TR_EV_ACK;
            snprintf(ae.msg_id, sizeof ae.msg_id, "%s", ev->server_id);
            store_journal(&ae);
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
        chat_uid_t uid = model_chat_uid_by_id(ev->chat_id);
        if (uid != DP_CHAT_UID_NONE &&
            model_messages_ack(uid, ev->msg_id, ev->ack)) {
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

void sync_pending_sweep(void)
{
    if (!g_transport_seen) {
        return;   /* MSG-7: no transport ever — the JSON demo is untouched */
    }
    uint32_t now = ui_msg_now();
    char id[UI_MSG_ID_LEN];
    int n = model_chats_live_count();
    for (int i = 0; i < n; i++) {
        /* One message per call: the sweep is honest and bounded — a chat
         * with several stuck sends takes one pass per message. The uid is
         * read per position (F5a): the view order is the directory's,
         * stable under the sweep's own mutations. */
        chat_uid_t uid = chat_dir_uid_at_view(i);
        if (uid == DP_CHAT_UID_NONE) {
            continue;
        }
        while (model_messages_expire_pending(uid, now, UI_MSG_PENDING_TIMEOUT_S,
                                             id, sizeof id)) {
            g_dirty = true;
            tr_event_t e;
            memset(&e, 0, sizeof e);
            e.kind = TR_EV_ACK;
            snprintf(e.chat_id, sizeof e.chat_id, "%s", model_chat_id(uid));
            snprintf(e.msg_id, sizeof e.msg_id, "%s", id);
            e.ack = UI_MSG_ACK_FAILED;
            store_journal(&e);
        }
    }
}
