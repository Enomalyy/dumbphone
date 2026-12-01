/*
 * frame_route.h — display-free JSON dispatch for the desktop frame server.
 *
 * The browser sends pointer/key events as small JSON messages over the
 * WebSocket. This TU owns the parsing and classification of those messages
 * and the exact panel-space coordinates that reach the HAL injection
 * points; it does NOT own the socket loop, the bezel drawing, or the
 * legacy tap/bezel paths (those stay in frame_server.c, which falls through
 * to them when this function returns false). Exported so test-host can
 * drive the same code path the server does.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal/hal_input.h"

/* The injection seam both binaries link: hal_input_inject_touch/key.
 * Declared here (not in hal_sdl_host.h, which drags SDL2 in) so frame_route.c
 * stays display-free. */
void hal_input_inject_touch(uint16_t x, uint16_t y, bool down);
void hal_input_inject_key(hal_key_t key, bool down);

/* Window size in pixels, for clamping x/y to the frame. Set once at startup.
 * A zero size disables the clamp (the panel clamp still applies). */
void frame_route_set_window(int w, int h);

/* Panel rect in window pixels plus the window->panel scale. Set once after
 * the bezel is up. Defaults: panel at (0,0), scale 1.0 (panel == window). */
void frame_route_set_panel(int px, int py, float scale);

/* Route one JSON input message. Returns true when the message was consumed
 * by the pointer/key path (the caller must not fall through); false when it
 * is a legacy tap/bezel message the caller still owns. */
bool frame_route_message(const char *json, size_t len);
