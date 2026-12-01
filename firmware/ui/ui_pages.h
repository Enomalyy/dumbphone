/*
 * ui_pages.h — the page registry (ui-architecture.md §16.3, issue #8).
 *
 * The registry is the ONE place that knows the app's page set: one self-
 * contained struct per page, owned by the page's own module (ui_<name>.c),
 * indexed by ui_screen_id_t in the shell's table. Every dispatch in the shell
 * is a look-up by screen id — never a switch over screens.
 */
#pragma once

#include "ui_keymap.h"  /* keymap_t */
#include "ui_menu.h"    /* menu_t, lv_obj_t (forward), ui_screen_id_t */
#include "ui_options.h" /* opt_entry_t */
#include "ui_shell.h"   /* ui_screen_id_t */
#include "ui_field.h"   /* ui_field_t (forward) */

/* How the shell dispatches this page (roadmap Phase 1, work item 2): LIST
 * pages are rendered through the shared renderer from their `menu`; PREVIEW
 * pages are shown over a backdrop page (the selector floats on HOME);
 * EDITOR pages own a live text field; MODAL pages push a modal stack;
 * APP_VIEW pages own their layout. The fields below are what the kind
 * dispatch reads. */
typedef enum {
    UI_PAGE_KIND_LIST = 0,
    UI_PAGE_KIND_PREVIEW,
    UI_PAGE_KIND_EDITOR,
    UI_PAGE_KIND_MODAL,
    UI_PAGE_KIND_APP_VIEW,
} ui_page_kind_t;

typedef struct {
    const char *name;                       /* harness --screen name        */
    ui_screen_id_t screen;                  /* the screen on display        */
    ui_page_kind_t kind;                    /* how the shell dispatches it  */
    ui_screen_id_t backdrop;                /* screen kept visible beneath (UI_SCREEN_NONE) */
    menu_t *(*menu)(void);                  /* LIST: the menu_t this page renders */
    list_page_t *(*list)(void);             /* LIST: the rendered list handle */
    ui_field_t *(*field)(void);             /* EDITOR: the field this page owns */
    void (*restyle)(void);                  /* apply theme/font to this page */
    lv_obj_t *(*build)(void);               /* build under the content area */
    const keymap_t *(*keymap)(void);        /* contextual keys for this page */
    void (*activate)(void);                 /* CENTER / tap semantics (NULL: none) */
    void (*cycle)(int dir);                 /* category-strip cycling (NULL: none) */
    const opt_entry_t *(*options)(int *n);  /* SHOULDER-L sidebar rows      */
    void (*on_show)(void);                  /* extra work when the page is shown (NULL: none) */
    /* Extra work when the page leaves the screen (NULL: none) — drafts and
     * timers are torn down here, never left alive (#14) */
    void (*on_hide)(void);
    /* Raw-key hook (P1b, #34): a page that owns a live text field consumes
     * the keys it needs BEFORE the action layer — digits, 0, 1, *, #, OK,
     * arrows, BACK-as-backspace. `held_ms` is the measured press duration
     * (hold-# = spell the current word). true = consumed; false lets the
     * shell do what it normally does with that key. `now_ms` is the UI
     * clock at release (multi-tap's same-key timeout). NULL: no raw
     * handling. */
    bool (*key)(hal_key_t key, uint32_t held_ms, uint32_t now_ms);
    /* The DOWN half of the same hook (#25): a page whose control is
     * press-sensitive — the voice note and Whisper STT start on the press,
     * not on the release — sees the press here. true = consumed. NULL: the
     * page only cares about releases. */
    bool (*key_down)(hal_key_t key, uint32_t now_ms);
    /* May this key repeat while held? The shell's §14.8 repeat engine asks
     * this before a press starts repeating; the repeat then goes back
     * through `key`, so a page keeps one key handler. NULL: only UP/DOWN
     * repeat (the list scroll). */
    bool (*repeatable)(hal_key_t key);
    /* The page replaces the softkey strip with its own bottom furniture
     * (#25's compose row): the shell gives it the strip's height and hides
     * the bar while it is on top. */
    bool full_height;
    /* Position the page after the content area moved — a full-height page
     * sizes itself instead of the shared area (NULL: nothing to do). */
    void (*relayout)(void);
} ui_page_t;

/* The table's length, used as an array bound everywhere. UI_PAGE_COUNT is
 * UI_SCREEN_COUNT — one row per screen. */
#define UI_PAGE_COUNT UI_SCREEN_COUNT

/* The table: indexed by ui_screen_id_t — the screen id IS the slot in the
 * array, so a lookup is one index, never a scan. Every row is a pointer to
 * the self-contained page struct in the page's own module. */
extern const ui_page_t *ui_pages[UI_PAGE_COUNT];
extern const int ui_page_count;             /* = UI_PAGE_COUNT            */

/* The row for a screen id (NULL if not a page). */
const ui_page_t *ui_page_for_screen(ui_screen_id_t screen);
/* The row with this harness --screen name (NULL if unknown). */
const ui_page_t *ui_page_by_name(const char *name);
