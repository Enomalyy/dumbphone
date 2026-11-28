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
 * the speed-dial config sub-page (T9 1..9 names). HELDPRESS is the
 * held-press key config sub-page
 * (long-press remap, spec §2). CALLHIST / CONTACTS are the Calls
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
    UI_SCREEN_SPEEDDIALS,    /* speed-dial config sub-page (T9 1..9 names)       */
    UI_SCREEN_HELDPRESS,     /* held-press key config sub-page (spec §2)         */
    UI_SCREEN_CALLHIST,      /* Calls: recent calls list (spec §2)               */
    UI_SCREEN_CONTACTS,      /* Calls: contacts list (spec §2)                   */
    UI_SCREEN_STUB,          /* generic leaf page (title + "coming soon")       */
    UI_SCREEN_LOCK,          /* lock screen: keypad unlocks (spec §1)           */
    UI_SCREEN_CONV,          /* conversation: the selected chat's messages (§14.7) */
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

/* The battery percentage shown in the status bar AND on HOME's widget row
 * — one value, two readers (the simulator has no battery HAL). */
int ui_shell_battery_pct(void);

/* Bench seams (issue #19): the web harness's status devices. The device
 * will implement the same seam later (brightness is a PWM register there,
 * a multiplier here). */
void ui_shell_set_battery_pct(int pct);  /* 0..100, live in bar + HOME widget */
int  ui_shell_signal_bars(void);
void ui_shell_set_signal(int bars);      /* 0..5, shown as the band text     */
int  ui_shell_clock_speed(void);
void ui_shell_set_clock_speed(int x);    /* 0 = frozen, 1 = real, N = N×     */

#ifdef __cplusplus
}
#endif
