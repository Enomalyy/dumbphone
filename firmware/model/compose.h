/*
 * compose.h — the outbound half of the messaging seam (issue #25).
 *
 * tr_send() (model/transport.h) is only the wire call: it queues text and
 * returns an id. What the user sees — an outgoing bubble in the open thread,
 * marked pending until the peer's acks arrive — is store state, and the
 * store's one writer is model/sync.c. This module is the bridge: it calls
 * tr_send(), then feeds the result back through sync_apply() as the very
 * event a transport would emit for our own message, so:
 *
 *   - the bubble, the chat row's snippet/time and the unread rules come from
 *     the same code path as an inbound message (no second writer);
 *   - the id is registered in sync's dedup table, so a backend that echoes
 *     our own message back (the fixture does, WAHA does) cannot duplicate it;
 *   - the journal (model/store.c) records it, so a sent message is still in
 *     the thread after a reboot, offline.
 *
 * A send that the transport never queued is NOT dropped: the bubble stays on
 * screen marked UI_MSG_ACK_FAILED, which is the honest state ("I have this
 * text, the backend refused it") and the thing the user can retry from.
 *
 * No LVGL here. Pure model code, so `just test-host` drives it.
 */
#pragma once

#include <stddef.h>

#include "model/chat_dir.h"   /* chat_uid_t */
#include "model/messages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Send `text` in chat `uid` (a stable directory uid, F5a; a JSON-source
 * conversation carries a synthesized uid and has no transport peer).
 *
 * Returns 0 when the transport accepted it (the bubble is PENDING and the
 * ack events will advance it); <0 when it did not (bad args, no transport,
 * or the backend refused) — in which case the bubble is still appended, with
 * ack UI_MSG_ACK_FAILED. `out_id` (optional, n bytes) receives the message id
 * either way, so a caller can find the bubble again. */
int compose_send(chat_uid_t uid, const char *text, char *out_id, size_t n);

/* The same send, answering another message (Leg 3): `reply_id` is the
 * answered message's stable id and `reply_preview` a snippet of its text
 * (either NULL for a plain send — which is all compose_send() does). The
 * metadata rides the record into the store, so the reply survives a reboot
 * and the thread can render the quote when it learns to. */
int compose_send_reply(chat_uid_t uid, const char *text,
                       const char *reply_id, const char *reply_preview,
                       char *out_id, size_t n);

/* A voice note the user recorded, for which no audio path exists yet (the
 * capture seam is host/relay work, issue #25's open questions). The thread
 * shows the recorded note as its own bubble, `secs` long; nothing leaves the
 * device, so the message carries UI_MSG_ACK_LOCAL and no delivery marks.
 * Returns 0 when appended, <0 on bad args. */
int compose_send_voice(chat_uid_t uid, unsigned secs, char *out_id, size_t n);

#ifdef __cplusplus
}
#endif
