/*
 * ui_shell.h — the phone UI shell (LVGL), target-agnostic.
 *
 * Runs entirely inside the UI task/thread. Everything crosses a queue:
 * input arrives as hal_input_event_t (see hal/hal_input.h) and is drained by
 * ui_shell_run_iteration(); no other thread ever touches LVGL.
 */
#pragma once

#include <stdbool.h>

#include "hal/hal_input.h"
#include "ui_field.h"
#include "ui_menu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The screens of the shell. HOME is its own screen (wallpaper + widgets,
 * spec §2): the base of the stack — END returns here from anywhere and a
 * second END on it locks. CHATLIST is the Messaging surface, reached only
 * through the main menu's MESSAGING category. MENU is the main-menu
 * category carousel, opened from HOME by CENTER. DISPLAY is the appearance
 * page of the menu's SETTINGS category (theme/font/menu/bar); SPEEDDIALS is
 * the shortcut config page (issue #23: the four arrows + T9 1..9, each
 * opening a page or calling a contact) and its picker. CALLHIST / CONTACTS
 * are the Calls
 * category's real pages (spec §2): the recent-calls list and the contacts
 * list. STUB is a generic leaf page for menu items whose real content
 * arrives in a later leg.
 */
typedef enum {
    UI_SCREEN_HOME = 0,      /* home: wallpaper + widgets (ui_home.c)        */
    UI_SCREEN_CHATLIST,      /* Messaging: WhatsApp-style chat list          */
    UI_SCREEN_MENU,          /* main-menu category carousel (concept gen-09/03) */
    UI_SCREEN_DISPLAY,       /* SETTINGS category: theme/font/menu/bar (spec §14) */
    UI_SCREEN_THEME,         /* Settings > Display > Theme: the named palettes */
    UI_SCREEN_FONT,          /* Settings > Display > Font: headers/text/subtext */
    UI_SCREEN_FONT_DETAIL,   /* Font > a role: Face and Size, independent (§14.12) */
    UI_SCREEN_SHORTCUTS,     /* the one shortcut menu (#23)                      */
    UI_SCREEN_SHORTCUT_PICK, /* Shortcuts > a key: the assignment picker (#23)   */
    UI_SCREEN_CALLHIST,      /* Calls: recent calls list (spec §2)               */
    UI_SCREEN_CONTACTS,      /* Calls: contacts list (spec §2)                   */
    UI_SCREEN_STUB,          /* generic leaf page (title + "coming soon")       */
    UI_SCREEN_LOCK,          /* lock screen: keypad unlocks (spec §1)           */
    UI_SCREEN_CONV,          /* conversation: the selected chat's messages (§14.7) */
    UI_SCREEN_FIELD,         /* the shared T9 field's harness page (#34 P1b)     */
    UI_SCREEN_DIAL,          /* the dial screen: number line + contact matches (#22) */
    UI_SCREEN_STORAGE,       /* Settings > Storage: flash + SD device model (#50)   */
    UI_SCREEN_MESSAGING_SETTINGS, /* Settings > Messaging (issue #30)          */
    UI_SCREEN_MESSAGING_ABOUT,   /* Messaging sidebar > About (issue #28)     */
    UI_SCREEN_MESSAGING_GROUPS,  /* Messaging sidebar > Groups (issue #28)      */
    UI_SCREEN_MESSAGING_CALLS,    /* Messaging sidebar > Calls (issue #28)      */
    UI_SCREEN_WALLPAPER,     /* Display > Wallpaper: the selector (stage 3)     */
    UI_SCREEN_FLAVOUR_TEXT,  /* Display > Flavour text: the editor (stage 2)    */
    UI_SCREEN_COUNT          /* not a screen — bound for coverage checks        */
} ui_screen_id_t;

/* Initialize LVGL, fonts, and both screens. Must run on the UI thread, after
 * hal_display_init(). Returns 0 on success. */
int  ui_shell_init(void);

/* Re-run the layout pass (content area + every built page). The softkey-bar
 * toggle calls it after ui_geometry_set_softkeys(). UI thread. */
void ui_shell_relayout(void);

/* Start on a given theme (harness/shot mode). Call BEFORE ui_shell_init();
 * the default is DARK, which is what every golden frame was shot with. */
void ui_shell_set_startup_theme(int theme_id);

/* Freeze the status-bar / lock clock at its seed value (20:36). Harness
 * only: keeps golden frames reproducible for runs longer than a second.
 * Call before the UI thread starts (shot mode does this for you). */
void ui_shell_set_clock_freeze(bool frozen);

/* True in harness/shot runs: animations stay pinned to their first frame so
 * golden frames are reproducible. */
bool ui_shell_clock_frozen(void);

/* Swap the content area to a screen. Must be called on the UI thread. */
void ui_shell_show_screen(ui_screen_id_t id);

/* One iteration: drain pending HAL input events, then tick LVGL.
 * Call in a loop from the UI thread. */
void ui_shell_run_iteration(void);

/* True once the POWER key asked to shut down (desktop: quit). */
bool ui_shell_quit_requested(void);

/* Thread-safe requests (any thread -> UI thread, applied on the next
 * iteration). The harness uses these to drive screens headlessly; the
 * device would use the same path for events from background services. */
void ui_shell_request_screen(ui_screen_id_t id);
void ui_shell_request_quit(void);
void ui_shell_request_stub(page_id_t id);

/* Show the generic leaf (stub) page titled for a given target page id.
 * UI thread. Used by the harness to capture a representative leaf page. */
void ui_shell_show_stub(page_id_t id);

/* The typing bar (#43): the strip's other face. A focused text field claims
 * it (left = input mode ABC/T9/123, right = language En/עברית); anything
 * else hands the caps back. Call after the page changes its focus state.
 * UI thread. */
void ui_shell_typing_sync(ui_field_t *field);

/* The battery percentage shown in the status bar AND on HOME's widget row
 * — one value, two readers (the simulator has no battery HAL). */
int ui_shell_battery_pct(void);

/* Name of the live transport for the status bar ("WA" for a WAHA backend,
 * "" for the fixture). Set before the UI thread starts; an empty name draws
 * nothing, so the default (fixture) golden frames are untouched. */
void ui_shell_set_transport(const char *name);

/* ------------------------------------------------------------------ */
/* Host-test seams (#57 / F13)                                        */
/*                                                                    */
/* The shell's key dispatch and the HOME pull-down are statics, and    */
/* test/test_host.c links this object rather than including it, so     */
/* these entries drive the production paths directly (a release as     */
/* ui_input reports it, and page_vswipe's downward half) and expose    */
/* the two observables the tests assert on. No behaviour of their own. */
/* ------------------------------------------------------------------ */

/* The page on top of the navigation stack (the screen on display). */
ui_screen_id_t ui_shell_screen(void);

/* Live cached font faces (test_mem_budget_and_font_lru): the 8-slot LRU
 * never holds more than the cap, and the count is the observable the
 * Phase 0 gate asserts on. */
int ui_shell_font_cache_live(void);

/* True while the HOME wallpaper tick timer is armed. */
bool ui_shell_wallpaper_timer_armed(void);

/* Feed one completed key press through the shell's KEY_UP path. */
void ui_shell_test_key(hal_key_t key, uint32_t held_ms);

/* Perform the HOME pull-down that opens the quick-actions sheet. */
void ui_shell_test_pull_down(void);

#ifdef __cplusplus
}
#endif
