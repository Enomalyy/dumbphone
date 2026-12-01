/*
 * ui_messaging_calls.c — the Messaging sidebar's Calls sub-page (issue #28).
 *
 * Read-only: one row per logged call (contact name + direction/time).
 * No actions — call history entries are inert here; call actions need a real
 * backing first.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdio.h>

#include "model/call_log.h"
#include "ui/ui_messaging_calls.h"
#include "ui/ui_keymap.h"

#define CALLS_MAX 16

static const keymap_t km_calls = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static char g_meta[CALLS_MAX][48];
static menu_item_t g_items[CALLS_MAX];
static int g_n = 0;
static menu_t g_page = {
    .title   = "CALLS",
    .items   = g_items,
    .n_items = 0,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_calls,
};

static void refresh(void)
{
    g_n = 0;
    int count = model_calls_count();
    if (count < 0) {
        g_page.n_items = 0;
        return;
    }
    for (int i = 0; i < count && g_n < CALLS_MAX; i++) {
        const char *name = model_call_name(i);
        const char *dir  = model_call_dir(i);
        const char *time = model_call_time(i);
        if (!name || !name[0]) {
            continue;
        }
        snprintf(g_meta[g_n], sizeof g_meta[0], "%s · %s",
                 dir ? dir : "", time ? time : "");
        g_items[g_n].label  = name;
        g_items[g_n].icon   = "";
        g_items[g_n].target = UI_SCREEN_NONE;
        g_items[g_n].meta   = g_meta[g_n];
        g_n++;
    }
    g_page.n_items = g_n;
}

menu_t *ui_messaging_calls_page(void)
{
    refresh();
    return &g_page;
}

void ui_messaging_calls_activate(uint8_t sel)
{
    (void)sel; /* read-only rows */
}

void ui_messaging_calls_refresh(void)
{
    refresh();
}

const keymap_t *ui_messaging_calls_keymap(void)
{
    return &km_calls;
}
