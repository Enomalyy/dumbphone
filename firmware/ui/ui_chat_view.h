/*
 * ui_chat_view.h — the CONVERSATION page (spec §14.7).
 *
 * One screen, reached by activating a chat row: the chat's messages as
 * incoming/outgoing bubbles over a scrollable column. The page owns its
 * own LVGL objects (built once at boot like every other page) and is
 * registered in the one-row ui_pages[] table (spec §16.3).
 *
 * Bubbles are NOT menu_t rows: variable height, side alignment, grouping
 * and dividers do not fit the fixed label/sub/meta/badge slots, so this
 * module renders its own bubble chain inside a native LVGL scroll target
 * (the shared 10 px drag dead zone applies, spec §14.4). Every data string
 * goes through ui_text_set() — Hebrew/RTL and emoji ride the existing
 * direction rule and font fallback chain; there is no second text path.
 */
#pragma once

#include "lvgl.h"
#include "ui_keymap.h"
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the page's root (hidden) under parent. Called once at boot from
 * the page registry. */
lv_obj_t *ui_chatview_build(lv_obj_t *parent);

/* The page root (for show/hide by the shell). */
lv_obj_t *ui_chatview_root(void);

/* This page's contextual keymap (spec §4). The compose row (#25) owns the
 * keys it needs through the page's raw-key hooks (ui_chatview_key_down /
 * ui_chatview_key), so this table only keeps what the row declines. */
const keymap_t *ui_chatview_keymap(void);

/* Raw-key hooks, called by the shell's page registry: the conversation page
 * hands every key to its compose row, which owns the editor and the capture
 * gestures (#25). */
bool ui_chatview_key_down(hal_key_t key, uint32_t now_ms);
bool ui_chatview_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms);
bool ui_chatview_repeatable(hal_key_t key);

/* The page's touch back: the header band (caret + name) taps back to the chat
 * list. The strip keeps the BACK cap (#45), but the header band stays a free
 * touch route for it, and navigation belongs to the shell, so it hands the
 * callback in. */
void ui_chatview_set_back_cb(void (*cb)(void));

/* Open chat `chat_idx`'s conversation: load its messages from the model,
 * rebuild the bubble chain and restyle it, and land scrolled to the latest
 * message. A chat with no messages shows an honest empty state. */
void ui_chatview_open(int chat_idx, const char *name);

/* Re-load the open conversation from the model (a transport event was
 * applied while it was on screen). No-op when nothing is open. */
void ui_chatview_refresh(void);

/* Re-wear palette roles + font faces after a theme/font change (the shell's
 * appearance pass calls this). */
void ui_chatview_restyle(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_conv;

/* Re-derive sizes after a geometry change (the shell's relayout pass calls
 * this). Bubble widths depend only on the panel width, which is fixed per
 * run; the scroll view height follows the content area. */
void ui_chatview_relayout(void);

#ifdef __cplusplus
}
#endif
