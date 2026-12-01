/*
 * ui_messaging_settings.h — the Messaging settings page (issue #30, the
 * overflow for rarely-changed messaging settings — the Options panel keeps
 * the everyday ones).
 *
 * A canonical menu_t page rendered by the shared list renderer, like
 * Settings > Storage: this module is LVGL-free. Every listed row is a
 * VALUE row that toggles in place through the model (`msg_read_receipts`)
 * and refreshes itself. New rows go in here when they have a real backing;
 * nothing inert is listed.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ui_menu.h"
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

menu_t *ui_messaging_settings_page(void);

/* CENTER on row `sel`: toggles the value. The shell refreshes rows after. */
void ui_messaging_settings_activate(uint8_t sel);
/* Re-derive row metas. UI thread or before it starts. */
void ui_messaging_settings_refresh(void);

const keymap_t *ui_messaging_settings_keymap(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_messaging_settings;

#ifdef __cplusplus
}
#endif
