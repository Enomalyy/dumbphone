/*
 * sync.h — apply transport events to the local store (spec §9, issue #20).
 *
 * The UI task drains tr_poll() and hands every event here; sync is the ONLY
 * writer of the live store (model/chat_model.c + model/messages.c) besides
 * the target source. It is pure model code — no sockets, no LVGL — so the
 * unit tests feed it a fake transport and assert on the store directly.
 *
 * Contract:
 *  - TR_EV_CHAT    upserts the chat (a non-empty name fills/updates it).
 *  - TR_EV_MESSAGE appends the message (deduped by id), updates the chat
 *                  row (snippet / time / mine / unread) and creates the
 *                  chat when it has not been announced yet.
 *  - TR_EV_ACK     moves one outgoing message's ack forward (never back).
 *  - TR_EV_STATUS / TR_EV_ERROR touch no store state — a dead transport
 *                  leaves the last good data in place (the offline rule).
 */
#pragma once

#include "model/transport.h"

/* Clear the dedup table (a fresh session; the stores are reset by the
 * caller through model_chats_live_reset / model_messages_reset). */
void sync_reset(void);

/* Apply one event to the store. Safe with any tr_event_t; unknown kinds
 * are ignored. */
void sync_apply(const tr_event_t *ev);

/* True when the store changed since the last call (the UI uses this to
 * refresh its pages). */
bool sync_take_dirty(void);
