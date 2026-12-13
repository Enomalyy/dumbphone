/*
 * ui_shell.h — the phone UI shell (LVGL), target-agnostic.
 *
 * Runs entirely inside the UI task/thread. Everything crosses a queue:
 * input arrives as hal_input_event_t (see hal/hal_input.h) and is drained by
 * ui_shell_run_iteration(); no other thread ever touches LVGL.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "hal/hal_input.h"
#include "ui_field.h"
#include "ui_menu.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "ui_screens.h"   /* ui_screen_id_t: the one identity */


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

/* The strings the clock labels are BORN with. In frozen (harness) runs that
 * is the deterministic seed; on a device it is the model's current answer —
 * the sentinel before the first-ever sync — so no bogus date or time can
 * flash on the glass before the first tick. Call on the UI thread. */
void ui_shell_clock_seed(char *time_buf, size_t time_cap,
                         char *date_buf, size_t date_cap);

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
/* The stub leaf page (--screen stub / caller-chosen title). */
void ui_shell_request_stub(const char *title);

/* Show the generic leaf (stub) page titled for a given target page id.
 * UI thread. Used by the harness to capture a representative leaf page. */
void ui_shell_show_stub(const char *title);

/* --------------------------------------------------------------- */
/* Page-module seams — the self-contained page structs (ui_pages.h) */
/* live in their own modules and reach the shell through these. The */
/* modules own their widgets, callbacks and data; the shell owns the */
/* frame, the navigation stack and the appearance/layout passes. */
/* --------------------------------------------------------------- */

/* The content area every page builds into (UI thread). */
lv_obj_t *ui_shell_content_area(void);

/* The shared row-tap handler: a row tap = select + activate, routed to
 * the shell's own activate() (the same path CENTER uses). */
void ui_shell_row_tap(list_page_t *p, int idx);

/* Navigation — what the modules ask the shell to do with a target. */
void ui_shell_go_back(void);
void ui_shell_push_screen(ui_screen_id_t id);
void ui_shell_open_page(ui_screen_id_t id);
void ui_shell_show_stub_title(const char *title);

/* Shortcut dispatch (#23): a page's own key hook asks these first. */
bool ui_shell_fire_shortcut(hal_key_t key);
bool ui_shell_fire_shortcut_check(hal_key_t key);

/* The HOME wallpaper loop's sync — a page restyle/relayout pass that */
/* changed HOME's frame (the wallpaper) re-arms the tick here. */
void ui_shell_wallpaper_timer_sync(void);

/* The typing bar (#43): the strip's other face. A focused text field claims
 * it (left = input mode ABC/T9/123, right = language En/עברית); anything
 * else hands the caps back. Call after the page changes its focus state.
 * UI thread. */
void ui_shell_typing_sync(ui_field_t *field);

/* The battery percentage shown in the status bar AND on HOME's widget row
 * — one value, two readers (the simulator has no battery HAL). */
int ui_shell_battery_pct(void);

/* Name of the live transport for the status bar ("RL" for a relay backend,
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

/* Live font faces (test_mem_budget_and_font_lru): the 8-slot LRU plus the
 * Hebrew/emoji data-script fallback table (audit B2 / M6) — the observable
 * the Phase 0 gate asserts on. Builtin .rodata faces never appear here. */
int ui_shell_font_cache_live(void);

/* How many faces font_cache_evict() destroyed so far (host-test seam). */
uint32_t ui_shell_font_evict_count(void);

/* How many pages have been constructed so far (Phase 1 lazy build): the
 * boot path owns CHATLIST + HOME; everything else builds on first show. */
int ui_shell_built_page_count(void);

/* True while the HOME wallpaper tick timer is armed. */
bool ui_shell_wallpaper_timer_armed(void);

/* Feed one completed key press through the shell's KEY_UP path. */
void ui_shell_test_key(hal_key_t key, uint32_t held_ms);

/* Perform the HOME pull-down that opens the quick-actions sheet. */
void ui_shell_test_pull_down(void);

/* Feed one softkey-bar tap through the shell's funnel (the LVGL cap
 * callback's dispatch). */
void ui_shell_test_softkey_tap(hal_key_t key);

/* Force every font load to fail (audit B2): the load_font() fallback path.
 * Never called on the device. */
void ui_shell_test_font_fail(bool fail);

/* #45 — the mode readout's current text (the status-bar label). Test-only,
 * NULL before build. */
const char *ui_shell_test_mode_readout(void);

/* UI-1 — the status-bar mode readout's slot width in px. "En/T9" clipped to
 * "En/T" at the old 54 px; the longest readout, "En/ABC", MEASURES 70 px in
 * the chrome font (the diagnosed 64-66 px band was too narrow), so the slot
 * is 70 px. The six lang/mode readouts (En/עב x T9/ABC/123) must all
 * measure inside it (test_shell_mode_readout_fits). */
#define UI_SB_MODE_W 70

/* The takeover strip's centre cap — the conversation page wires its
 * send/voice-note gestures onto it. Both NULL before the bar is built.
 * Not test-only: the conversation page reads them at build time. */
lv_obj_t *ui_shell_centre_cap(void);
lv_obj_t *ui_shell_centre_cap_label(void);

/* Test-only — the centre cap's current text (NULL when hidden). */
const char *ui_shell_test_centre_cap(void);

/* ---- F5c: visible degradation ------------------------------------- */

/* Show a transient toast banner at the bottom of the panel for ~2.5 s.
 * Static text — never allocates. The quota-violation path calls this from
 * the iteration; any module may. */
void ui_shell_toast(const char *msg);

/* The last recorded quota violation ("<App> closed: memory limit"); returns
 * whether one has been recorded since the last clear. Test-only. */
bool ui_shell_test_quota_violation(char *buf, size_t n);
void ui_shell_test_clear_quota_violation(void);

/* The toast's current text, or NULL when hidden. Test-only. */
const char *ui_shell_test_toast(void);

/* Whether the [!SD] status-bar badge is on screen. Test-only. */
bool ui_shell_test_sd_badge_shown(void);

/* Re-install the shell's kernel + page-cache violation hooks after a
 * dp_kernel_init() has cleared them. Test-only. */
void ui_shell_test_install_hooks(void);

#ifdef __cplusplus
}
#endif
