/*
 * ui_messaging_groups.h — the Messaging sidebar's Groups sub-page (issue #28).
 *
 * A read-only list of the group chats in the current snapshot (one row per
 * group, the group name + the number of chats in it). Same shape as About:
 * LVGL-free module, the shell builds it via ui_list_build. No actions —
 * groups need a real backing (add/remove members, exit, mute, invite link)
 * before they can do anything.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ui_menu.h"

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

#ifdef __cplusplus
}
#endif
