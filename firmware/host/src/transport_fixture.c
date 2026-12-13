/*
 * transport_fixture.c — the fixture transport (spec §9, issue #20): a JSON
 * file replayed as transport events.
 *
 * The default implementation on every target that has no backend of its
 * own: the public web demo, the golden scenes, and the unit tests all run
 * through it, so "a message arrives" is exercised end-to-end without a
 * network. It reuses the chat source's tolerant scanner (chat_json_replay)
 * — one parser, two entry points — and turns each parsed chat into the
 * same TR_EV_CHAT / TR_EV_MESSAGE events a real backend would emit.
 *
 * start() runs on the main thread before the UI thread exists, so the event
 * queue it fills needs no lock: pthread_create is the happens-before edge,
 * and only the UI thread ever drains it.
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "host/include/chat_source_json.h"
#include "model/sync.h"
#include "model/store.h"
#include "model/transport.h"

#define FIX_Q_MAX 1024   /* 32 chats * (1 + 24) events, rounded up */

static tr_event_t g_q[FIX_Q_MAX];
static int g_head = 0;   /* next to read    */
static int g_tail = 0;   /* next to write   */
static int g_n = 0;      /* queued          */

static int fixture_poll(tr_event_t *out, int max);

static void q_push(const tr_event_t *ev)
{
    if (g_n >= FIX_Q_MAX) {
        return;   /* over-capacity: drop, the store keeps what it has */
    }
    g_q[g_tail] = *ev;
    g_tail = (g_tail + 1) % FIX_Q_MAX;
    g_n++;
}

/* One parsed chat -> a CHAT event plus one MESSAGE event per message. The
 * ids are synthesized ("fx<i>", "fx<i>-<j>") — stable within a run, which
 * is all the dedup table needs. */
static void on_chat(int idx, const ui_chat_t *chat, bool sms,
                    const ui_message_t *msgs, int n_msgs, void *ud)
{
    (void)ud;
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_CHAT;
    snprintf(ev.chat_id, sizeof ev.chat_id, "fx%d", idx);
    snprintf(ev.name, sizeof ev.name, "%s", chat->name);
    /* The row's full state, exactly as the JSON carries it — the replay
     * must reproduce the source frame-for-frame. */
    snprintf(ev.last, sizeof ev.last, "%s", chat->last);
    snprintf(ev.time, sizeof ev.time, "%s", chat->time);
    ev.unread = chat->unread;
    ev.mine = chat->mine;
    ev.family = chat->family;
    ev.favorite = chat->favorite;
    ev.group = chat->group;
    ev.sms = sms;
    q_push(&ev);

    for (int j = 0; j < n_msgs; j++) {
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_MESSAGE;
        snprintf(ev.chat_id, sizeof ev.chat_id, "fx%d", idx);
        snprintf(ev.msg_id, sizeof ev.msg_id, "fx%d-%d", idx, j);
        snprintf(ev.name, sizeof ev.name, "%s", chat->name);
        snprintf(ev.from, sizeof ev.from, "%s", msgs[j].from);
        /* Eli 10/12: the event carries the file's FULL text — the record's
         * 256 B body is a display copy; feeding it to the store is what
         * starved expansion (the same silent cut the relay side had). */
        if (!chat_json_full_body(j, ev.body, sizeof ev.body)) {
            snprintf(ev.body, sizeof ev.body, "%s", msgs[j].body);
        }
        ev.ts = msgs[j].ts;
        ev.mine = msgs[j].mine;
        ev.ack = msgs[j].ack;
        q_push(&ev);
    }
}

static void fixture_start(const tr_config_t *cfg)
{
    /* A fresh session owns a fresh store: the replay is the whole history.
     * The journal belongs to the live device: the fixture replays invented
     * chats, and they must never reach the user journal (offline.log). */
    store_set_journaling(false);
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    g_head = g_tail = g_n = 0;

    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_STATUS;
    snprintf(ev.status, sizeof ev.status, "fixture");
    q_push(&ev);

    int archived = 0;
    if (chat_json_replay(cfg && cfg->data_path ? cfg->data_path : NULL,
                         on_chat, NULL, &archived) == 0) {
        model_chats_live_set_archived(archived);
    } else {
        memset(&ev, 0, sizeof ev);
        ev.kind = TR_EV_ERROR;
        snprintf(ev.status, sizeof ev.status, "fixture: no data");
        q_push(&ev);
    }

    /* start() runs before the UI thread exists (single-threaded up to here),
     * so drain the whole replay through the seam now: by the time the first
     * build_chat_items() runs, the live store is complete and the JSON
     * fallback can never write into the same slots. The queue then stays
     * empty for the life of the process — tr_poll() returns 0. */
    while (fixture_poll(&ev, 1) > 0) {
        sync_apply(&ev);
    }
}

static void fixture_stop(void)
{
    g_head = g_tail = g_n = 0;
}

static int fixture_poll(tr_event_t *out, int max)
{
    int got = 0;
    while (got < max && g_n > 0) {
        *out = g_q[g_head];
        g_head = (g_head + 1) % FIX_Q_MAX;
        g_n--;
        got++;
        out++;
    }
    return got;
}

/* F5c's burst gate: the queue's honest depth. */
static int fixture_depth(void)
{
    return g_n;
}

static int fixture_send(const char *chat_id, const char *text,
                        char *out_id, size_t n)
{
    if (!chat_id || !chat_id[0] || !text || !text[0]) {
        return -1;
    }

    /* The fixture has no peer, so it plays one: the message comes straight
     * back as the transport event a real backend emits for our own send
     * (echoing WAHA's behaviour, and what --send-test checks). The caller's
     * store already holds the bubble under this id — sync's dedup table makes
     * the echo a no-op — so the queue stays honest without duplicating it. */
    static unsigned seq = 0;
    char id[TR_MSG_ID_LEN];
    snprintf(id, sizeof id, "fx-send-%u", ++seq);

    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_MESSAGE;
    snprintf(ev.chat_id, sizeof ev.chat_id, "%s", chat_id);
    snprintf(ev.msg_id, sizeof ev.msg_id, "%s", id);
    snprintf(ev.body, sizeof ev.body, "%s", text);
    ev.ts = (uint32_t)time(NULL);
    ev.mine = true;
    ev.ack = UI_MSG_ACK_PENDING;
    q_push(&ev);

    if (out_id && n) {
        snprintf(out_id, n, "%s", id);
    }
    return 0;
}

static int fixture_mark_read(const char *chat_id)
{
    (void)chat_id;
    return 0;
}

static const char *fixture_status(void)
{
    return "fixture";
}

const tr_ops_t tr_fixture_ops = {
    .name      = "fixture",
    .start     = fixture_start,
    .stop      = fixture_stop,
    .poll      = fixture_poll,
    .depth     = fixture_depth,
    .send      = fixture_send,
    .mark_read = fixture_mark_read,
    .status    = fixture_status,
};
