/*
 * ui_storage.h — the storage page (issue #50, Settings > Storage).
 *
 * A canonical menu_t page rendered by the shared list renderer: the INTERNAL
 * and SD volume rows (used/free, journal bytes, message count) and two
 * actions — FILL (grow the user volume to 70/90/100 % of the cap so the
 * full-flash state can be seen and photographed) and EJECT/INSERT (the SD
 * card). This module is LVGL-free; the shell builds the renderer.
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
 * pointers). Rows 0-3 are value rows (inert); row 4 is FILL, row 5 is
 * EJECT/INSERT — each CENTER press on them applies the action. */
menu_t *ui_storage_page(void);

/* CENTER on row `sel`. Applies the action (FILL cycles 70 -> 90 -> 100 -> 70
 * ...; EJECT/INSERT toggles SD presence). Returns nothing: the shell refreshes
 * the rows via ui_list_refresh. UI thread or before it starts. */
void ui_storage_activate(uint8_t sel);

/* Re-derive the rows' metas (the shell calls it before ui_list_refresh).
 * UI thread or before it starts. */
void ui_storage_refresh(void);

/* The page's contextual keymap. */
const keymap_t *ui_storage_keymap(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_storage;

#ifdef __cplusplus
}
#endif
