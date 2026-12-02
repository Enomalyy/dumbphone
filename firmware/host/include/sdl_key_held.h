/*
 * sdl_key_held.h — pure held-key bookkeeping for the SDL backend.
 *
 * The SDL backend resolves a physical key (sym + shift) to a HAL key at
 * press time and must replay that SAME key on release — Shift held while
 * 8 is pressed resolves to STAR, and Shift being released first must not
 * turn the release into DIGIT_8. This tiny table owns exactly that: the
 * press records the resolution; the release and the focus-loss sweep replay
 * it. No SDL, no drivers — test-host links it directly.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_input.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SDL_KEY_HELD_MAX 16

/* Drop every record (a focus loss or a full reset). */
void sdl_key_held_reset(void);

/* Record a press: sym was resolved to `resolved` at press time. A
 * resolved == HAL_KEY__COUNT (unresolvable) is a no-op. */
void sdl_key_held_press(int sym, hal_key_t resolved);

/* Replay the resolution recorded for `sym`. Returns true if `sym` was
 * recorded and writes the press-time resolution to *out; false if it was
 * never pressed. */
bool sdl_key_held_release(int sym, hal_key_t *out);

/* Release everything recorded: writes each to `out` (at most `max`) and
 * returns the count. */
uint8_t sdl_key_held_release_all(hal_key_t *out, uint8_t max);

#ifdef __cplusplus
}
#endif
