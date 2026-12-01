/*
 * ui_pages.h — the page registry (ui-architecture.md §16.3, issue #8).
 *
 * One row per page: the harness --screen name, the screen id (the single
 * identity — menu items target screens, never a second page enum), and the
 * callbacks the shell needs to show / keymap / activate / move / swipe /
 * option a page. The table itself (ui_pages[] in ui_shell.c) is the one
 * place that knows the app's page set — every dispatch in the shell is a
 * loop over it, and the renderer's list pool is sized from its length, so
 * a page not in the table cannot be reached and the pool cannot be
 * under-counted.
 */
#pragma once

#include "ui_keymap.h"  /* keymap_t */
#include "ui_menu.h"    /* menu_t, lv_obj_t (forward), ui_screen_id_t */
#include "ui_options.h" /* opt_entry_t */
#include "ui_shell.h"   /* ui_screen_id_t */

/* How the shell dispatches this page (roadmap Phase 1, work item 2): LIST
 * pages bind to the shared 3-slot list pool, PREVIEW pages keep a backdrop
 * visible underneath, EDITOR pages route BACK to the field's backspace,
 * MODAL pages push/pop a modal stack, and APP_VIEW pages own their own
 * layout. The dispatch is implemented by the kind handlers; the fields
 * below are what those handlers read. */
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
    ui_screen_id_t backdrop;                /* screen kept visible beneath (NULL) */
    menu_t *(*menu)(void);                   /* LIST: the menu_t this page renders */
    ui_field_t *(*field)(void);              /* EDITOR: the field this page owns */
    void (*restyle)(void);                   /* apply theme/font to this page */
    lv_obj_t *(*build)(void);              /* build under the content area */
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

extern const ui_page_t ui_pages[];

/* The table's length. UI_PAGE_COUNT is the compile-time constant usable as
 * an array bound in any TU (C forbids an extern const as a bound);
 * ui_page_count is the same value at runtime. A static assert in ui_shell.c
 * keeps the two in lockstep — adding a screen is one row plus the ASSERT
 * in ui_shell.c; forgetting either half fails the build. */
#define UI_PAGE_COUNT UI_SCREEN_COUNT
extern const int ui_page_count;             /* = ARRAY_LEN(ui_pages)       */

/* The row for a screen id (NULL if not a page). */
const ui_page_t *ui_page_for_screen(ui_screen_id_t screen);
/* The row with this harness --screen name (NULL if unknown). */
const ui_page_t *ui_page_by_name(const char *name);
