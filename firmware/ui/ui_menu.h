/*
 * ui_menu.h — the canonical menu object (ui-architecture.md §4).
 *
 * Every list-like page is an instance of menu_t: a title, an active item
 * list, an optional top category strip, and this page's contextual keymap.
 * The renderer (ui_menu.c) is generic; pages differ only in data. Adding a
 * page = fill in the blanks, not routing code.
 *
 * The MAIN MENU is one menu_t whose `cats` strip is populated: cycling the
 * category (d-pad L/R) repoints `items` to that category's list and live-
 * swaps the rows below it (LG-VX reference layout). A plain list page has
 * `cats == NULL`.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_input.h"
#include "ui_keymap.h"

/* Forward-declare LVGL's object handle so this header stays LVGL-light; the
 * renderer (ui_menu.c) includes lvgl.h for the real definition. */
struct _lv_obj_t;
typedef struct _lv_obj_t lv_obj_t;

/* The one page identity is the screen — defined once, in ui_screens.h;
 * the menu (and everything else that names pages) includes it. */
#include "ui_screens.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Physical row pool: the renderer holds this many row widgets at a time, and
 * every row array in it is this size. A list longer than this is VIRTUALIZED
 * — a scroll window of MENU_MAX_ITEMS rows moves through the whole item list
 * (win_start in ui_menu.c), so a page's n_items may exceed this freely (the
 * chat list reaches UI_CHAT_MAX). Bumping it grows every page's row arrays,
 * so raise it deliberately. */
#define MENU_MAX_ITEMS 33
/* Widest category strip: the chat list has five (ALL · FAMILY · UNREAD ·
 * FAVORITES · ARCHIVED); the main menu has four. Every tray-cell array in
 * the renderer is this size — a page with more categories is clamped at
 * build time (ui_list_build prints a message). */
#define MENU_MAX_CATS  8

/* Where a menu item's CENTER goes. The shell maps this to its own screen;
 * UI_SCREEN_NONE (-1) is an inert row (nothing to open). `stub_title`
 * (when non-NULL) outranks `target`: activation shows a stub leaf page
 * titled `stub_title` — a placeholder for a page that does not exist yet
 * (e.g. a future compose screen). */

/* One row of a list page. `sub`, `meta` and `badge` are optional: the
 * renderer draws them only when present, so a plain one-line item (the main
 * menu) and a two-line chat row (name + preview + time + unread) are the
 * same structure. */
/* `font_role`: which of the three adjustable faces the row's label is drawn
 * in. Only the Font page uses it, so each of its rows IS the level it names.
 * Kept as bytes (not ui_font_role_t) so a ZERO-INITIALISED item means "page
 * default" — TEXT — not "header": every item table in the app relies on
 * that. The mapping to the appearance layer lives in ui_menu.c. */
#define MENU_FONT_INHERIT 0
#define MENU_FONT_HEADER  1
#define MENU_FONT_TEXT    2
#define MENU_FONT_SUBTEXT 3

typedef struct {
    const char *label;   /* primary line ("Chats", a chat name)  */
    const char *sub;     /* optional second line (preview text) */
    const char *icon;    /* Font Awesome glyph string           */
    const char *meta;    /* optional right-aligned text (time)  */
    int         badge;   /* >0: unread count, drawn as [n]      */
    ui_screen_id_t target; /* where CENTER goes (UI_SCREEN_NONE: inert) */
    const char  *stub_title; /* non-NULL: activation opens a stub titled this */
    uint8_t     font_role; /* UI_FONT_* or MENU_FONT_INHERIT    */
} menu_item_t;

typedef struct {
    const char *label;   /* "MESSAGING" / a group name (text cells) */
    const char *icon;    /* Font Awesome glyph string  */
} menu_cat_t;

/* How a strip cell is drawn (issue #26): the classic icon tray, or a
 * rectangular text cell carrying a long name (the chat list's strip of
 * WhatsApp groups). */
typedef enum {
    CAT_STYLE_ICON = 0,
    CAT_STYLE_TEXT = 1,
} cat_style_t;

/* How a page's item list is rendered (spec §2: the main menu's carousel and
 * grid are two renderings of the SAME menu_t data — only this differs). */
typedef enum {
    LAYOUT_LIST = 0,   /* vertical numbered rows (the default)     */
    LAYOUT_GRID       /* 3-column icon grid (classic app layout)   */
} menu_layout_t;

/* One list-like page. `items` points at the ACTIVE item list; when a category
 * strip is present, swapping categories repoints `items` to that category's
 * list (the shell does this) and calls ui_list_set_category() to refresh. */
typedef struct {
    const char        *title;
    const menu_item_t *items;   /* active item list            */
    uint16_t           n_items; /* may exceed MENU_MAX_ITEMS — the renderer
                                 * virtualizes a scroll window (M22)        */
    uint16_t           sel;     /* selected ITEM index (not a row index) */
    const menu_cat_t  *cats;    /* category strip (NULL = none)*/
    uint8_t            n_cats;
    uint8_t            cat_sel; /* selected category           */
    keymap_t           keys;    /* this page's contextual keys */
    menu_layout_t      layout;  /* list rows | icon grid       */
    cat_style_t        cat_style; /* icon tray | rectangular text */
} menu_t;

/* A rendered list page: the LVGL objects behind one menu_t. Built from a
 * small static pool (pages live for the app's lifetime). Rows are tappable:
 * a tap selects the row (touch is the universal fallback; keypad first).
 * The row area scrolls when the list is longer than the screen holds.
 *
 * Pointer swipes (spec §1): a vertical drag on a long list scrolls the row
 * area natively (LVGL scroll target); a horizontal swipe is detected by the
 * shell from the HAL touch points and fires this page's optional gesture
 * callback, so category strips can be cycled by dragging — the touch
 * equivalent of d-pad L/R. */
typedef struct ui_list_page list_page_t;

/* Horizontal-swipe handler for a page (set per page). Called with dir = +1
 * for a swipe to the left (next), -1 for a swipe to the right (previous).
 * Vertical swipes scroll natively and never reach it. */
typedef void (*ui_list_gesture_cb)(list_page_t *p, int dir);

/* Category-strip tap (spec §14.1): called with the tapped tray cell's index
 * when a category icon is pressed. The page wires this to the SAME setter
 * its d-pad cycle drives, so tap and keys share one behaviour — there is no
 * second selection path. */
typedef void (*ui_list_cat_cb)(list_page_t *p, int idx);

/* Tap-activate handler for a page (set per page). A tap on a row is the
 * touch equivalent of CENTER (spec §1): the renderer selects the row, then
 * calls this with the page and the tapped index. The shell registers it and
 * decides what activation means per page — the renderer stays dumb. It may
 * rebuild or replace the page, so the caller must not touch the page after
 * it returns (issue #13). */
typedef void (*ui_list_activate_cb)(list_page_t *p, int idx);

/* Paint one list-style row's base look — banded fill, green selection with
 * its bright edge, flat corners — the ONE shared "paint a row" helper: the
 * renderer uses it for every list row, and any overlay that draws list-
 * style rows (the options sidebar) must use it too, so the two can never
 * drift apart. Callers add their own text/icon styling on top. */
void ui_row_style(lv_obj_t *row, int idx, bool sel);

/* Build a rendered page under `parent` from `m`. The caller owns m (static
 * data); the page borrows its pointers. Returns NULL if the pool is full —
 * LIST_POOL in ui_menu.c bounds how many list pages the app can hold, so a
 * new page also needs that constant raised (the shell checks for NULL). */
list_page_t *ui_list_build(lv_obj_t *parent, menu_t *m);

/* Set the active category: restyles the strip and rebuilds the rows from the
 * current `items`. The shell must have repointed m->items / n_items / sel to
 * that category's list first. No-op when the page has no category strip. */
void ui_list_set_category(list_page_t *p, uint8_t cat);

/* Move / set selection within the active item list (clamped). */
void ui_list_move_sel(list_page_t *p, int step);
void ui_list_select(list_page_t *p, int idx);

/* Rebuild the rows from the page's current `items` after the data changed in
 * place (e.g. a settings value flipped). The selection is kept. */
void ui_list_refresh(list_page_t *p);

/* Host-test seam: the badge value the renderer holds for row `i` of the
 * active item list (>0 = unread count, the [n] the row draws), or -1 for an
 * out-of-range row. The rows are pooled widgets behind the opaque page;
 * this reads the menu model they are filled from — the same numbers the
 * refresh path writes (NOTIF-1's badge assertion). */
int ui_list_row_badge(list_page_t *p, int i);

/* Re-type the strip's cell labels from the page's (re-resolved) `cats`.
 * A data-driven label — a chat count, an archived total — shows the
 * freshest number, not the build-time one. Writes nothing in steady state
 * (unchanged labels are skipped, the banner re-checks its own text). */
void ui_list_refresh_cats(list_page_t *p);

/* Appearance apply pass: restyle every built list page (palette + faces).
 * The shell calls it after a theme or font change. UI thread. */
void ui_menu_restyle(void);

/* Re-layout every built list page after the content height changed. */
void ui_menu_relayout(void);

ui_screen_id_t ui_list_selected_target(const list_page_t *p);

/* Eli #5 (10/12): override the page's banner text (NULL clears it). While
 * set, the banner shows this string in place of the selected category's
 * label — the chat list uses it to read "Forward message" while the
 * forward picker is armed. The string must outlive the mode. */
void ui_list_banner_override(list_page_t *p, const char *text);

/* The page's current banner override, or NULL (test seam for #5). */
const char *ui_list_banner_override_get(const list_page_t *p);

/* The stub title of the selected row, or NULL (non-stub rows carry none).
 * The shell uses it to find out what CENTER on a stub row means. */
const char *ui_list_selected_stub_title(const list_page_t *p);

/* The selected row's label (NULL if the page has no rows). */
const char *ui_list_selected_label(const list_page_t *p);

/* Accessors. */
uint16_t ui_list_sel(const list_page_t *p);
uint8_t ui_list_cat(const list_page_t *p);
/* M22/N17: the scroll window's first ITEM index (the rows virtualize a
 * MENU_MAX_ITEMS-row window over the whole list). Exposed for the tests
 * that pin the selection/window model. */
uint16_t ui_list_win_start(const list_page_t *p);

/* The page's root LVGL object (the shell shows/hides it as a screen). */
lv_obj_t *ui_list_root(const list_page_t *p);

/* The scrollable row area (the LVGL scroll target). Exposed for the tests,
 * which read its scroll offset to prove a drag scrolls without activating
 * a row. NULL when the page is not built. */
lv_obj_t *ui_list_rows_box(const list_page_t *p);

/* Set the page's horizontal-swipe handler (NULL = no swipe handling). The
 * shell wires it for pages with a category strip. */
void ui_list_set_gesture_cb(list_page_t *p, ui_list_gesture_cb cb);

/* Set a page's tray-cell tap callback (spec §14.1). */
void ui_list_set_cat_cb(list_page_t *p, ui_list_cat_cb cb);

/* The page's horizontal-swipe handler (NULL if none). */
ui_list_gesture_cb ui_list_page_gesture_cb(const list_page_t *p);

/* Set the page's tap-activate handler (NULL = a tap only selects). The
 * shell wires it for every list page so a tap ends where CENTER does. */
void ui_list_set_activate_cb(list_page_t *p, ui_list_activate_cb cb);

/* ---- the header band (issue #29) ----------------------------------------
 * A page may put one widget of its own between the banner and the rows (the
 * messaging search box is the first). The page reserves `h` pixels for it:
 * the rendered rows box starts `h` lower and loses that height, and the row
 * scroll position is kept valid. The caller builds the widget itself under
 * ui_list_root() at ui_list_head_y(). h == 0 restores the plain layout — a
 * page that never calls this is pixel-identical to before the band existed. */
void ui_list_set_head_h(list_page_t *p, int h);

/* Where the band starts (page-root pixels): the rows' old top edge — the
 * first y a page may draw its band widget at. */
int ui_list_head_y(const list_page_t *p);

#ifdef __cplusplus
}
#endif
