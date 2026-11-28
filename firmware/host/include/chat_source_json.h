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
