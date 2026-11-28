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

#ifdef __cplusplus
}
#endif
