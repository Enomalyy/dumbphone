/*
 * transport_ops.h — the transport implementations available on this target.
 * main.c selects one with tr_set_ops() at startup (spec §9, issue #20).
 */
#pragma once

#include "model/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* host/src/transport_fixture.c — a JSON file replayed as events. The
 * default everywhere there is no backend: the web demo, golden scenes and
 * unit tests all run through it. */
extern const tr_ops_t tr_fixture_ops;

#ifndef __EMSCRIPTEN__
/* host/src/transport_waha.c — HTTP + WebSocket against a WAHA instance
 * (the real backend on this machine). The web build has no sockets and
 * never links it. */
extern const tr_ops_t tr_waha_ops;
#endif

/* TR_ERR_NOT_SUPPORTED — a tr_ops_t entry point that refuses to do the
 * thing honestly (desktop stub, missing backend). Never a silent no-op. */
#define TR_ERR_NOT_SUPPORTED (-5)

/* model/transport_relay.c — the relay transport (issue #51). */
extern const tr_ops_t tr_relay_ops;
/* The JS adapter calls these; the page keeps the WebSocket itself (see
 * transport_relay.c for why). */
extern void tr_relay_pump(uint32_t now_ms);
extern int  tr_relay_feed(const char *frame, size_t len);
extern void tr_relay_note_drop(uint32_t now_ms);
extern const char *tr_relay_auth_frame(char *out, size_t cap);
extern const char *tr_relay_take_command(char *out, size_t cap);

#ifndef __EMSCRIPTEN__
/* model/transport_relay.c — the desktop ops: the same feed/state logic
 * over a real hal_ws socket (host/src/hal_ws_posix.c). */
extern const tr_ops_t tr_relay_host_ops;
#endif

#ifdef __cplusplus
}
#endif
