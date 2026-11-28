/*
 * chat_source_esp32.c — the device's chat data source (model/chat_model.h's
 * ui_chat_source_load contract).
 *
 * On the desktop the chats come from a JSON file read through the storage
 * backend (host/src/chat_source_json.c). On the device they arrive from the
 * relay, which is Phase 2 and not in this build — so this is the documented
 * stub the rules allow: it reports "no data", which the shell renders as the
 * empty state, and the UI keeps exactly one text/data path. The day real data
 * lands, this file is where the device reader goes; ui/ does not change.
 */

#include "model/chat_model.h"

static const char *g_path;

int ui_chat_source_load(ui_chat_list_t *out)
{
    (void)out;
    return -1;                      /* no data in this build */
}

void ui_chat_source_set_path(const char *path)
{
    g_path = path;                  /* kept for parity with the host source */
}
