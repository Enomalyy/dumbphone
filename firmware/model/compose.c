/*
 * compose.c — the outbound half of the messaging seam (see compose.h).
 *
 * One shape for both kinds of send: build the TR_EV_MESSAGE that the
 * transport would have emitted, then let model/sync.c apply it. Sending is
 * therefore a model event, not a fourth writer of the store, and the
 * conversation page needs no special knowledge of pending bubbles.
 */

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"
#include "model/compose.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/sync.h"
#include "model/transport.h"

/* Local-only ids (a failed send, a voice note) must never collide with a
 * transport id or with a local id replayed from offline.log after a reboot:
 * stamp with ui_msg_now() as well as the session counter, and skip any id
 * already present in the live store (covers a cold reboot before RTC/NTP). */
static unsigned g_local_seq = 0;
static DP_BIG_BSS ui_chat_msgs_t g_chk_msgs;

static bool id_in_live_store(const char *id)
{
    if (!id || !id[0]) {
        return false;
    }
    int n = model_chats_live_count();
    for (int i = 0; i < n; i++) {
        if (ui_chat_messages_load(i, &g_chk_msgs) != 0) {
            continue;
        }
        for (int j = 0; j < g_chk_msgs.count; j++) {
            if (strcmp(g_chk_msgs.msgs[j].id, id) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void local_id(const char *tag, char *out, size_t n)
{
    uint32_t now = ui_msg_now();
    do {
        snprintf(out, n, "l%s-%x-%x", tag, (unsigned)now, ++g_local_seq);
    } while (n > 1 && id_in_live_store(out));
}

/* Append one outgoing message through the sync event path. `ack` is the
 * state the bubble starts in: PENDING (transport accepted), FAILED (it did
 * not), LOCAL (nothing to deliver). */
static int emit_mine(int chat_idx, const char *msg_id, const char *body,
                     uint8_t ack, char *out_id, size_t n)
{
    if (chat_idx < 0) {
        return -1;
    }
    const char *cid = model_chat_id(chat_idx);

    /* No live chat id: this conversation came from the JSON source (a run
     * with no transport data), so it has no peer to deliver to. The message
     * still belongs in the thread — append it to the model's own slot, which
     * is where that chat's messages live. There is nothing to journal: the
     * JSON source is not durable either. */
    if (!cid || !cid[0]) {
        ui_message_t m;
        memset(&m, 0, sizeof m);
        snprintf(m.id, sizeof m.id, "%s", msg_id);
        snprintf(m.body, sizeof m.body, "%s", body);
        m.ts   = ui_msg_now();
        m.mine = true;
        m.ack  = ack;
        if (model_messages_append(chat_idx, &m) != 0) {
            return -1;   /* bad index or duplicate: nothing to show */
        }
        if (out_id && n) {
            snprintf(out_id, n, "%s", msg_id);
        }
        return 0;
    }

    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_MESSAGE;
    snprintf(ev.chat_id, sizeof ev.chat_id, "%s", cid);
    snprintf(ev.msg_id, sizeof ev.msg_id, "%s", msg_id);
    snprintf(ev.body, sizeof ev.body, "%s", body);
    ev.ts     = ui_msg_now();
    ev.mine   = true;
    ev.fresh  = true;      /* our own message: no badge (mine is false-gated) */
    ev.ack    = ack;

    sync_apply(&ev);       /* the store's one writer: append + row + journal */

    if (out_id && n) {
        snprintf(out_id, n, "%s", msg_id);
    }
    return 0;
}

/* Trim only for the emptiness test: a message of spaces is nothing to send. */
static const char *first_non_space(const char *s)
{
    while (s && *s == ' ') {
        s++;
    }
    return s;
}

int compose_send(int chat_idx, const char *text, char *out_id, size_t n)
{
    if (chat_idx < 0 || !text) {
        return -1;
    }
    text = first_non_space(text);
    if (!*text) {
        return -1;
    }

    /* A chat that only exists in the JSON source has no transport peer;
     * emit_mine() keeps the text in its own slot (#25's failed path). */
    const char *cid = model_chat_id(chat_idx);

    char id[TR_MSG_ID_LEN];
    id[0] = '\0';
    int rc = tr_send(cid, text, id, sizeof id);

    if (rc == 0 && !id[0]) {
        /* A backend that queued the message without naming it: give it a
         * local name so the store can still dedup and journal it. */
        local_id("sent", id, sizeof id);
    }
    if (rc != 0) {
        local_id("fail", id, sizeof id);   /* the bubble is kept, marked */
    }

    /* A failed send is still this user's text: it is shown, and journalled,
     * so it is not lost when the screen changes. */
    uint8_t ack = (rc == 0) ? UI_MSG_ACK_PENDING : UI_MSG_ACK_FAILED;
    if (emit_mine(chat_idx, id, text, ack, out_id, n) != 0) {
        return -1;
    }
    return rc == 0 ? 0 : -1;
}

int compose_send_voice(int chat_idx, unsigned secs, char *out_id, size_t n)
{
    if (chat_idx < 0) {
        return -1;
    }
    if (secs > 999) {
        secs = 999;
    }
    /* The body is what the thread can honestly show without an audio path:
     * a note, with its length. Rendering a play affordance is transport work
     * (issue #25 open question 3), not a bubble change. */
    char body[UI_MSG_BODY_LEN];
    snprintf(body, sizeof body, "Voice note (%us)", secs);

    char id[TR_MSG_ID_LEN];
    local_id("vn", id, sizeof id);
    return emit_mine(chat_idx, id, body, UI_MSG_ACK_LOCAL, out_id, n);
}
