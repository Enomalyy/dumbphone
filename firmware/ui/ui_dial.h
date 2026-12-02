/*
 * ui_dial.h — the dial screen (issue #22): a number line over live matches.
 *
 * A digit TAP on HOME opens this page with that digit already typed. The
 * number line is the shared editor (ui_field, NUM mode — the third binding
 * after the search box #29 and the compose row #25); the rows under it are
 * the contacts the digits point at, through model/dial.c's ranked matcher,
 * so a name is found by its T9 key (Mom = 666) as well as by its number.
 *
 * Keys: digits/0/1 append; `*`/`#` are reserved and do nothing here
 * (issue #22's own option); UP/DOWN move the selection; OK or the right
 * softkey/CALL places the call; BACK and END delete one digit and leave for
 * HOME when the number is empty. Nothing here dials: the call is the same
 * honest stub the shortcut call action opens, until R5b.
 *
 * Owns: the page's menu_t, its field and its keymap. Must not touch: the
 * navigation stack, the shell's bars, any other page.
 */
#pragma once

#include "lvgl.h"
#include "ui_field.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the page under the shell's content area. Returns NULL on failure. */
list_page_t *ui_dial_build(lv_obj_t *parent);

/* The page handle (NULL until built). */
list_page_t *ui_dial_page(void);

/* The number-line field this page owns (the shell's EDITOR-kind dispatch
 * reads it). NUM mode: only digits ever live here. */
ui_field_t  *ui_dial_field(void);

/* The page's contextual keymap. */
const keymap_t *ui_dial_keymap(void);

/* The raw-key hook: digits, BACK and END. Everything it declines stays the
 * shell's (UP/DOWN move the list, OK/CALL activate, END goes home on an
 * empty number). */
bool ui_dial_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms);

/* Open with a clean number line holding `seed` (the digit tapped on HOME;
 * NULL or "" opens empty). The caller then pushes UI_SCREEN_DIAL. */
void ui_dial_open(const char *seed);

/* The selected row's call target: the contact's name, or the typed number
 * when the selection is the typed-number row. "" when there is nothing to
 * call. The shell titles the stub call page with it. */
const char *ui_dial_call_title(void);

/* The number as typed (the host tests read it). */
const char *ui_dial_number(void);

/* Host-test seams: the label/sub of row `idx` as rendered. NULL if out of
 * range. No behaviour of their own. */
const char *ui_dial_row_label(int idx);
const char *ui_dial_row_sub(int idx);

/* Appearance / geometry passes (spec §14.9). */
void ui_dial_restyle(void);
void ui_dial_relayout(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_dial;

#ifdef __cplusplus
}
#endif
