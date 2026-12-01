/*
 * ui_home.h — HOME screen (spec §2): wallpaper + honest widgets.
 *
 * HOME is its own screen, not a list page: a flat pixel-art background
 * motif, one row of working widgets fed by data the shell already has
 * (date from the status-bar clock, unread total from the chat source,
 * battery from the shell's single value), and its own keymap — CENTER
 * opens the MAIN MENU, a held T9 digit is its shortcut (#23), CALL jumps to Calls.
 *
 * Owns: the home root object + widgets, its keymap. Exposes:
 * ui_home_build / ui_home_root / ui_home_keymap / ui_home_set_date /
 * ui_home_set_unread (this header). Must not touch: the navigation stack,
 * the status/softkey bars, any other screen.
 */
#pragma once

#include "lvgl.h"
#include "ui_keymap.h"
#include "ui_pages.h"

/* Build HOME under `parent` (the shell's content area). Returns the root
 * object; NULL on failure. Call AFTER ui_messaging_build() — the unread
 * widget reads the chat source's total. */
lv_obj_t *ui_home_build(lv_obj_t *parent);

/* The home root object (NULL until built). */
lv_obj_t *ui_home_root(void);

/* The key-affordance hint label (NULL until built) — the line that says what
 * the keys do from here ("OK: MENU  ·  END: LOCK"). */
lv_obj_t *ui_home_hint(void);

/* The contextual keymap for this screen. */
const keymap_t *ui_home_keymap(void);

/* Appearance apply pass: re-wear the current palette + faces. UI thread. */
void ui_home_restyle(void);

/* Re-layout after the content area changed height (softkey bar toggle). */
void ui_home_relayout(void);

/* Update the DATE widget (the shell's clock tick feeds it; same format as
 * the status bar / lock screen date). */
void ui_home_set_date(const char *date);

/* Update the UNREAD widget (issue #35 item 7): the chat list is the one
 * place that knows the total, and it re-resolves on every transport event,
 * so it feeds this. Negative values read as 0. */
void ui_home_set_unread(int n);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_home;
