/*
 * chat_source_json.h — the desktop chat source (host/data/chats.json,
 * falling back to the committed fixtures/chats.sample.json).
 *
 * Two entry points over one tolerant scanner: ui_chat_source_load() fills a
 * ui_chat_list_t straight into the model store (the JSON fallback path),
 * and chat_json_replay() hands every parsed chat to a callback — that is
 * how the fixture transport (host/src/transport_fixture.c) turns the same
 * file into transport events without a second parser.
 */
#pragma once

#include <stdbool.h>

#include "model/chat_model.h"
#include "model/messages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Eli 10/12 (expansion): the JSON scanner's message records cap their
 * body at the UI record's 256 B — the same silent cut that starved the
 * store on the relay side. The replay callback hands those records to the
 * fixture transport; this side channel carries each message's FULL text
 * (DP_MSG_SPILL_MAX ceiling) out of parse_messages so the transport can
 * feed the store what it really received. Valid only during the callback:
 * the buffers are re-filled per chat. Returns the copied length, 0 when
 * the index is out of range. */
int chat_json_full_body(int idx, char *out, size_t cap);

/* One parsed chat and its messages (copies — valid only during the call).
 * `idx` is the chat's order in the file. */
typedef void (*chat_json_cb)(int idx, const ui_chat_t *chat, bool sms,
                             const ui_message_t *msgs, int n_msgs, void *ud);

/* Parse the data file (explicit path > CHAT_DATA_PATH > sample) and call
 * `cb` for every chat that has a name. `archived_out` receives the file's
 * archived_count (may be NULL). Returns 0 when at least one chat parsed,
 * -1 when there is no data. */
int chat_json_replay(const char *explicit_path, chat_json_cb cb, void *ud,
                     int *archived_out);

#ifdef __cplusplus
}
#endif
