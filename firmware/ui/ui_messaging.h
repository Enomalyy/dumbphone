/*
 * ui_messaging.h — Messaging: the unified WhatsApp surface (spec §2).
 *
 * The chat list is a PAGE, not HOME: it is reached from the main menu's
 * MESSAGING category and renders the chat source (host/data/chats.json on
 * desktop) through the shared renderer. Its strip is the device's chat
 * GROUPS (stage 4a, model/chat_groups.c) — the catch-all cell, the named
 * groups, and Archived as an ordinary cell — and the rows below are the
 * selected cell's chats.
 *
 * Owns: the page's menu_t, its keymap, the strip's cell set, the unread
 * total (for widgets), and the search box (#29) above the rows — the shared
 * ui_field (#34 P1b) with a live filter bound to it. Exposes: ui_messaging_
 * build / page / keymap / key / cycle_cat / cell_count / unread_total (this
 * header). Must not touch: the navigation stack, the status/softkey bars, or
 * any other screen.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "model/chat_dir.h"   /* chat_uid_t (F5a) */
#include "ui_field.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_pages.h"

/* Build the page under `parent` (the shell's content area). Returns the
 * list_page_t; NULL when the chat source is unavailable — the shell then
 * renders an empty state and the row pool stays hidden. */
list_page_t *ui_messaging_build(lv_obj_t *parent);

/* The page object (NULL until build succeeds). */
list_page_t *ui_messaging_page(void);

/* The contextual keymap for this screen. */
const keymap_t *ui_messaging_keymap(void);

/* Step the strip by `dir` (-1/1): selects the cell and re-fills the rows
 * with THAT cell's chats (the catch-all shows all, a group its members,
 * Archived the archived summary). Cycling wraps. */
void ui_messaging_cycle_cat(int dir);

/* How many cells the strip has (0 before the page is built). The cell set is
 * resolved from the group model once, at build; the rows re-slice freely. */
int ui_messaging_cell_count(void);

/* Re-resolve the rows after the live store changed (a transport event was
 * applied). The current group selection is kept (clamped to the new cell
 * count). Safe to call from the shell's iteration loop. */
void ui_messaging_refresh(void);

/* Total unread across all categories (0 when the source is unavailable).
 * Static per boot — the desktop source is a file read once at build time. */
int ui_messaging_unread_total(void);

/* The STABLE uid (F5a) of the selected row in the CURRENT cell, or
 * DP_CHAT_UID_NONE for synthetic rows (New Chat / Older chats / no data /
 * a contact hit / the empty search state). The shell uses it to open the
 * conversation (spec §14.7); a position would go stale under the list's
 * recency re-sort, a uid never does. */
chat_uid_t ui_messaging_selected_chat(void);

/* ---- the search box (#29) ----------------------------------------------- */

/* Raw-key hook, declared in the page's registry row (ui_pages.h): while the
 * box holds the keys, digits/0/1/star/hash/OK/arrows/BACK go to it; UP/DOWN
 * and (with nothing composing) LEFT/RIGHT stay the list's, and OK with
 * nothing to accept still opens the selected chat. Typing a key with the
 * list focused starts the search — tap is the finger's way in. */
bool ui_messaging_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms);

/* Empty the box and hand the keys back to the list — the page's on_show
 * does this so a filter never hides chats behind a screen change. */
void ui_messaging_clear_search(void);

/* Is a query active (the box holds text, committed or composing)? */
bool ui_messaging_search_active(void);

/* The query the rows are filtered by ("" when the box is empty). */
const char *ui_messaging_query(void);

/* The live search box (UI-7's owner-facing seam): its height is its
 * contents' — ribbon included — and tests measure it to prove the head
 * band re-reserves after a ribbon collapse. */
ui_field_t *ui_messaging_search_field(void);

/* Appearance / geometry passes (the shell calls these with the rest). */
void ui_messaging_restyle(void);
void ui_messaging_relayout(void);

/* ---- the forward picker (Leg 3, chat D-pad nav) ------------------------- */

/* Arm the list as a FORWARD TARGET picker: the conversation page hands the
 * text and the source chat, then pushes this page — row activation sends
 * the text to the selected chat (never the source) and lands the reader
 * back in the thread. BACK cancels: on_hide retires the mode, so a
 * cancelled forward never leaks into the next visit. */
void ui_messaging_forward_start(const char *text, chat_uid_t src_uid);
bool ui_messaging_forward_active(void);
void ui_messaging_forward_cancel(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_chatlist;
