/*
 * ui_status_bar.h — modular, table-driven top status bar.
 *
 * Adding, removing, or reordering any status-bar indicator is a single-line
 * edit in k_sb_slots[] inside ui_status_bar.c. Both left and right clusters
 * use LVGL flex rows so hidden items collapse cleanly with zero gaps and zero
 * hardcoded X coordinates, and every dynamic indicator updates in place with
 * zero steady-state allocations.
 */
#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SB_ITEM_SIGNAL = 0,     /* cellular signal bars glyph                */
    SB_ITEM_NETWORK,        /* "4G" network tag (swaps with [!SD])       */
    SB_ITEM_SD_BADGE,       /* "[!SD]" accent badge when SD absent       */
    SB_ITEM_WIFI,           /* live Wi-Fi glyph from hal_net_state()     */
    SB_ITEM_TRANSPORT,      /* short backend tag ("RL"), hidden if empty */
    SB_ITEM_MODE,           /* "<lang>/<mode>" e.g. En/T9, עב/ABC       */
    SB_ITEM_UNREAD_DOT,     /* 8x8 accent dot when any chat has unread   */
    SB_ITEM_RINGER,         /* sound / vibrate / mute glyph              */
    SB_ITEM_BATT_ICON,      /* battery glyph                             */
    SB_ITEM_BATT_PCT,       /* live battery percentage ("76%")           */
    SB_ITEM_CLOCK,          /* "HH:MM" wall clock                        */
    SB_ITEM__COUNT
} sb_item_id_t;

/* Build the status bar at (0, 0) inside `parent` with width `panel_w` and
 * height `bar_h`. `seed_clock` is the initial "HH:MM" string. */
void ui_status_bar_build(lv_obj_t *parent, int panel_w, int bar_h,
                         const char *seed_clock);

/* Poll all dynamic indicators (mode, Wi-Fi, SD, unread dot, ringer, battery).
 * Called once per UI iteration; compares against cached state and updates only
 * on change (zero steady-state allocations). */
void ui_status_bar_poll(void);

/* Re-apply theme colours and fonts after a theme/appearance change. */
void ui_status_bar_restyle(void);

/* Update the clock text ("HH:MM") in place (zero allocations). */
void ui_status_bar_set_clock(const char *hhmm);

/* Set the short live-transport label ("" hides the slot). Safe before build. */
void ui_status_bar_set_transport(const char *name);

/* Test seams (used by test_ui.c / ui_shell.h). */
const char *ui_status_bar_test_mode_readout(void);
bool        ui_status_bar_test_sd_badge_shown(void);
bool        ui_status_bar_test_item_visible(sb_item_id_t id);

#ifdef __cplusplus
}
#endif
