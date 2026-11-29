/*
 * ui_field_internal.h — the seam between the field's state machine
 * (ui_field.c, no LVGL calls) and its view (ui_field_view.c, all of them).
 *
 * Only these two files include it. The split exists so `just test-host` can
 * drive every key path without linking the widget code: referencing any
 * function defined in ui_field.c must not pull in ui_field_view.c.
 */
#pragma once

#include "ui_field.h"

/* Commit candidate `idx` of the current query (the tap path), or the active
 * word when idx < 0. Clears the composing state. */
void ui_field_commit_at(ui_field_t *f, int idx, bool with_space);

/* HOLD # (§5.2): move the current word into multi-tap spelling. */
void ui_field_spell_current(ui_field_t *f);

/* Ribbon layout facts the view draws from. */
int  ui_field_cand_slots(const ui_field_t *f);
bool ui_field_pill_is_add(const ui_field_t *f, int i);
