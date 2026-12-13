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
#include "model/chat_dir.h"   /* chat_uid_t (F5a) */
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

/* Open chat `uid`'s conversation (F5a: the STABLE uid, not a position):
 * load its messages from the model,
 * rebuild the bubble chain and restyle it, and land scrolled to the latest
 * message. A chat with no messages shows an honest empty state. */
void ui_chatview_open(chat_uid_t uid, const char *name);

/* NAV-1/NAV-2 (spec §3): the page's two key zones as explicit states — the
 * compose field's focus is the single truth, derived here in one place.
 * THREAD: UP/DOWN move the message selection. FIELD: UP/DOWN are the
 * field's keys (caret line, word composition). */
typedef enum {
    NAV_ZONE_THREAD = 0,
    NAV_ZONE_FIELD
} nav_zone_t;
nav_zone_t ui_chatview_nav_zone(void);

/* Pass 1 (navigation vs. typing): the page's two modes, named for what the
 * reader is doing. CHAT_MODE_NAV is the default when a chat opens — the
 * newest message is selected, UP/DOWN walk the thread, SHOULDER-L is
 * OPTIONS. CHAT_MODE_TYPE is the compose field focused — UP/DOWN are the
 * field's keys, SHOULDER-L is DELETE. The field's focus is the single
 * truth behind both (the mode is derived from it, never stored twice);
 * a typing key or a tap on the compose box enters TYPE, BACK exits to
 * NAV (the draft survives), and a second BACK leaves the page. */
typedef enum {
    CHAT_MODE_NAV = 0,
    CHAT_MODE_TYPE
} chat_mode_t;
chat_mode_t ui_chatview_mode(void);

/* The selected message's index in the open thread (0 = oldest resident,
 * g_count-1 = newest), or -1 when nothing is selected (empty thread, or
 * TYPE mode has not been entered since the thread emptied). Test seam and
 * the strip's companion state. */
int ui_chatview_selected(void);

/* NAV-1: scroll the thread by dy pixels (negative = up), clamped at both
 * ends. Held-key repeat rides the shell's §14.8 engine through the same
 * call; so does the "↓ N new" pin's tap (via scroll_to_bottom). */
void ui_chatview_scroll(int dy);

/* Host-test seams: the thread's current scroll offset, NOTIF-3's pin count
 * (messages that arrived above a held viewport), and whether the "↓ N new"
 * chip is on screen. */
int ui_chatview_scroll_y(void);
int ui_chatview_new_pending(void);
bool ui_chatview_chip_shown(void);

/* Leg 2 seams: the expanded message's chain index (-1: none expanded), and
 * the slot bubble objects — a test sends LV_EVENT_RELEASED on one to drive
 * the real tap handler. */
int ui_chatview_expanded(void);
bool ui_chatview_reader_open(void);
int ui_chatview_reader_page(void);
int ui_chatview_reader_pages(void);
uint32_t ui_chatview_reader_total_bytes(void);
lv_obj_t *ui_chatview_test_bubble(int idx);
const char *ui_chatview_test_expanded_text(void);
/* BUG-A: the bubble's laid-out height — the geometry half of the expansion
 * contract. The text seam above is the content half; Eli's web test caught
 * a bubble whose label carried the full text but whose box never grew. */
int ui_chatview_test_bubble_h(int idx);
/* The slot's body label — the object an ACTUAL finger/mouse press lands
 * on (LVGL targets the deepest object under the pointer). on_bubble_tap
 * must resolve through it, or tap-to-expand dies on real input. */
lv_obj_t *ui_chatview_test_label(int idx);
/* #1.5: the text the bubble's label renders (the honest "full body is
 * displayed" assert). */
const char *ui_chatview_test_body_text(int idx);
/* Test seam: forget the open chat so the next open() is a fresh open
 * (g_uid persists across tests; a same-uid open keeps the mode). */
void ui_chatview_test_forget(void);

/* Leg 3 — the OPTIONS sidebar's command entries (NAV face only; the same
 * actions the RIGHT/LEFT/OK keys carry): reply to the selection, forward
 * the selection, toggle the selection's expansion. */
void ui_chatview_cmd_reply(void);
void ui_chatview_cmd_forward(void);
void ui_chatview_cmd_expand(void);

/* F5c seams (visible-degradation contract):
 *  - ui_chatview_skeleton_shown(): the loading placeholder is on screen
 *    (the window reported DP_WIN_LOADING with nothing resident).
 *  - ui_chatview_sd_chip_shown(): the "SD card unavailable" divider chip
 *    is on screen (SD gone, older history exists, reader at the top).
 *  - ui_chatview_slot_obj(i): the i-th bubble container — its POINTER is
 *    the slot's identity; the skeleton->chain transition must not replace
 *    it ("replaced in place, not rebuilt").
 *  - ui_chatview_last_seq(): the open window's newest msg_seq (the pin's
 *    exact counting base). */
bool ui_chatview_skeleton_shown(void);
bool ui_chatview_sd_chip_shown(void);
/* S3b/M20(d): the "No messages" empty label is on screen. */
bool ui_chatview_empty_shown(void);
lv_obj_t *ui_chatview_slot_obj(int i);
uint32_t ui_chatview_last_seq(void);

/* N18 seams (local track): the cold-window resolve contract.
 *  - ui_chatview_test_load_retry(): run ONE iteration of the 50 ms
 *    re-acquire loop (deterministic cold-resolve driving).
 *  - ui_chatview_load_retries(): consecutive LOADING attempts so far.
 *  - ui_chatview_load_loop_live(): the retry loop's run state (the cap
 *    stops it; a terminal status stops it; on_hide pauses it).
 *  - ui_chatview_acquire_count(): every window acquire the page made —
 *    on_show re-acquire is observable as the count moving. */
void ui_chatview_test_load_retry(void);
int ui_chatview_load_retries(void);
bool ui_chatview_load_loop_live(void);
uint32_t ui_chatview_acquire_count(void);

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
