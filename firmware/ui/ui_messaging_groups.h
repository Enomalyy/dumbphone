/*
 * ui_messaging_groups.h — the Messaging sidebar's Groups sub-page (issue #28).
 *
 * A read-only list of the device's chat GROUPS — the same cells the chat
 * list's strip shows (the catch-all, the named groups, Archived), each with how
 * many chats it holds. A group is WhatsApp's folder notion (a bunch of chats),
 * not a group chat. Same shape as About: LVGL-free module, the shell builds it
 * via ui_list_build. No actions — groups need a real backing (add/remove,
 * move chats) before they can do anything; stage 4b imports WhatsApp's own
 * assignments.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ui_menu.h"
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The page: title + rows, refreshed every call. Rows are display-only. */
menu_t *ui_messaging_groups_page(void);

/* CENTER on row `sel`: no action — read-only rows. */
void ui_messaging_groups_activate(uint8_t sel);

/* Re-derive the rows' metas. UI thread or before it starts. */
void ui_messaging_groups_refresh(void);

/* The page's contextual keymap. */
const keymap_t *ui_messaging_groups_keymap(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_messaging_groups;

#ifdef __cplusplus
}
#endif
