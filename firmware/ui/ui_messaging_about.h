/*
 * ui_messaging_about.h — the Messaging sidebar's About sub-page (issue #28,
 * the nested-page checklist's "About" entry).
 *
 * A canonical menu_t page rendered by the shared list renderer, like
 * Settings > Storage: the rows are read-only value rows (version, build,
 * prototype-only features). This module is LVGL-free; the shell builds it.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ui_menu.h"
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The page: title + rows, refreshed every call (the renderer borrows the
 * pointers). All rows are value rows — inert, display-only. */
menu_t *ui_messaging_about_page(void);

/* CENTER on row `sel`: no action — the rows are read-only. */
void ui_messaging_about_activate(uint8_t sel);

/* Re-derive the rows' metas. UI thread or before it starts. */
void ui_messaging_about_refresh(void);

/* The page's contextual keymap. */
const keymap_t *ui_messaging_about_keymap(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_messaging_about;

#ifdef __cplusplus
}
#endif
