/*
 * ui_messaging_calls.h — the Messaging sidebar's Calls sub-page (issue #28).
 *
 * A read-only list of the calls in the current call log: one row per call
 * (contact name + direction/time meta). Same shape as About/Groups: LVGL-free
 * module, the shell builds it via ui_list_build. No actions — call actions
 * need a real backing first; this page only shows what the model already says.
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
menu_t *ui_messaging_calls_page(void);

/* CENTER on row `sel`: no action — read-only rows. */
void ui_messaging_calls_activate(uint8_t sel);

/* Re-derive the rows' metas. UI thread or before it starts. */
void ui_messaging_calls_refresh(void);

/* The page's contextual keymap. */
const keymap_t *ui_messaging_calls_keymap(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_messaging_calls;

#ifdef __cplusplus
}
#endif
