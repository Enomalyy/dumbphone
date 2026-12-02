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

/* A bezel lookup: given a window point, report whether it lands on a
 * physical bezel button and, if so, the HAL key it fires. The desktop
 * server installs this at startup (the real hit test); without it, every
 * point is treated as panel/touch space. Returning false-positive `hit` is
 * the only error the route must respect — anything else must be a no-op. */
typedef hal_key_t (*frame_route_bezel_hit_fn)(int wx, int wy, bool *hit);
void frame_route_set_bezel_hit(frame_route_bezel_hit_fn fn);

/* Name -> HAL key resolution for browser-sent keys. Exported for the frame
 * server, which tracks which keys each client holds. */
bool frame_route_key_from_name(const char *name, hal_key_t *out);

/* Route one JSON input message. Returns true when the message was consumed
 * by the pointer/key path (the caller must not fall through); false when it
 * is a legacy tap/bezel message the caller still owns.
 *
 * Pointer messages are routed through the bezel first: a point on a physical
 * button injects that button's key, a panel point injects a touch, and a
 * point on neither is consumed and dropped — it is NEVER clamped onto the
 * LCD edge. */
bool frame_route_message(const char *json, size_t len);
