/*
 * ui_shortcuts.h — the ONE shortcut menu (issue #23).
 *
 * Thirteen assignable keys: SHOULDER-L/R, d-pad UP/DOWN and T9 1..9. Each
 * slot holds either a page to open or a contact to call (the speed dial).
 * `0` is the quick actions sheet (#24), `*`/`#` are T9 modifiers — none of
 * them are assignable.
 *
 * An assigned arrow fires on a PLAIN press from HOME (nothing distinguishes
 * it from navigation, so the assignment takes over that arrow there); an
 * assigned digit requires a HOLD (a tap stays a digit — on HOME it opens the
 * dial screen, #22). The shell does the firing (ui_shell.c); this module only
 * answers "what is assigned" and owns the config page + picker.
 *
 * Both pages are canonical menu_t instances on the generic renderer; the
 * module is LVGL-free so the host tests link it.
 */
#pragma once

#include <stdint.h>

#include "hal/hal_input.h"
#include "ui_menu.h"   /* ui_screen_id_t */
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_SHORTCUT_N 13   /* L, R, UP, DOWN + T9 1..9 */

/* The key a slot stands for ("SH L", "UP", "1" …), or "" out of range. */
const char *ui_shortcut_key_label(int slot);

/* The assignment as it appears in the config row's meta column ("(none)",
 * "MSG", "CALL", "MAPS", "HIST", "PEOPLE", or the contact's name). */
const char *ui_shortcut_text(int slot);

/* True when the slot has any assignment. */
bool ui_shortcut_assigned(int slot);

/* What a physical key does. Exactly one of these answers for an assigned
 * key: the screen to open (UI_SCREEN_NONE when the slot calls instead; a
 * stub page opens the STUB screen — see ui_shortcut_stub_title), or the
 * contact index (-1 when the slot opens a page or is unassigned). */
ui_screen_id_t ui_shortcut_page_for(hal_key_t key);
/* The stub title for a stub-page assignment ("New Message", ...), or NULL
 * when the key opens a real page or calls a contact. */
const char   *ui_shortcut_stub_title(hal_key_t key);
int          ui_shortcut_contact_for(hal_key_t key);

/* The contact name a call slot dials ("" when it is not a call slot). */
const char *ui_shortcut_contact_name(int slot);

/* The config page: one row per assignable key, the live assignment in the
 * meta column. CENTER opens the picker for the selected row (the shell
 * calls ui_shortcuts_begin_pick() + opens the shortcut-picker page). */
menu_t *ui_shortcuts_page(void);

/* Repoint every row's meta at the live assignment (the shell calls it from
 * the page's on_show and after a pick, then ui_list_refresh()). */
void ui_shortcuts_refresh(void);

/* Arm the picker for `slot`: its rows are "(none)", the five assignable
 * pages and the contact book, and its title names the key. */
void ui_shortcuts_begin_pick(int slot);

/* The picker page (one canonical menu_t; rows refilled by begin_pick and
 * labelled by ui_shortcut_picker_refresh()). */
menu_t *ui_shortcut_picker_page(void);

/* Refill the picker's row labels for the armed slot. */
void ui_shortcut_picker_refresh(void);

/* Apply picker row `row` to the armed slot and save. */
void ui_shortcut_pick(int row);

/* The self-contained page structs (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_shortcuts;
extern const ui_page_t ui_page_shortcutpick;

#ifdef __cplusplus
}
#endif
