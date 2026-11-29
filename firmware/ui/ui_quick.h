/*
 * ui_quick.h — the quick-actions sheet (issue #24).
 *
 * A full-panel overlay, in the spirit of Android's quick settings: a header,
 * a brightness slider, a volume slider and a 4 x 2 tile grid, one of whose
 * tiles is the ringer cycle (no sound -> vibration -> full sound). It covers
 * the whole panel — status bar and soft-key bar included — and the screen
 * underneath is neither paused nor rebuilt: it is simply hidden by it.
 *
 * Opened by a downward swipe that starts on the status bar (its own strip,
 * so a drag from a list's first row stays a scroll), on any screen, and by
 * the `0` key on every screen whose pad does not type a character (the shell
 * owns that rule; ui_shell.c). Closed by BACK, END, `0`, a shoulder press, or
 * an upward swipe.
 *
 * Owns: its widget tree, the selection, the live slider values and their
 * dirty flags. Exposes: build / open / close / is_open / key / repeatable /
 * restyle / ringer icon (ui_quick.h). Must not touch: the screen stack, the
 * status bar, or any page.
 *
 * The live values are written to the model on CLOSE, not per step: a held
 * arrow accelerates to a ~40 ms step and a settings save is a flash write.
 * The backlight itself is applied to the HAL on every step, so the screen
 * dims as the slider moves.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_input.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the sheet (hidden) as a child of the stable frame. It must be the
 * last child, so it draws over every page and both bars. UI thread. */
void ui_quick_build(lv_obj_t *parent);

bool ui_quick_is_open(void);
void ui_quick_open(void);
void ui_quick_close(void);

/* Feed a key while the sheet is open. Every key is consumed: it is a modal
 * overlay. UP/DOWN move between the four rows, LEFT/RIGHT adjust a slider or
 * move across a tile row, OK picks a tile, BACK/END/`0`/a shoulder closes. */
bool ui_quick_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms);

/* LEFT/RIGHT repeat while a slider is selected (the §14.8 engine gives the
 * smooth increase of speed the sketch asks for). */
bool ui_quick_repeatable(hal_key_t key);

/* Appearance apply pass: re-wear the palette. */
void ui_quick_restyle(void);

/* The status bar's ringer glyph for the model's current sound mode. */
const char *ui_quick_ringer_icon(void);

#ifdef __cplusplus
}
#endif
