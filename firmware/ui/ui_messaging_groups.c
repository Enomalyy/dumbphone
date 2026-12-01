/*
 * ui_messaging_groups.c — the Messaging sidebar's Groups sub-page (issue #28).
 *
 * Read-only: one row per strip cell — the catch-all ("All"), the device's
 * named chat groups, and Archived — with how many chats each holds and how
 * many are unread. A "group" is WhatsApp's folder notion (a bunch of chats),
 * not a group chat; the rows come from model/chat_groups.c, the same table the
 * chat list's strip is built from, so the two can never disagree.
 *
 * No actions yet: adding/removing a group and moving chats between them needs
 * a real backing first (stage 4b imports WhatsApp's own assignments). This page
 * only shows what the device holds today.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdio.h>

#include "model/chat_groups.h"
#include "model/chat_model.h"
#include "ui/ui_messaging_groups.h"
#include "ui/ui_keymap.h"

#define GROUPS_MAX 8   /* the strip's whole budget: catch-all + groups + Archived */

static const keymap_t km_groups = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static ui_chat_list_t g_snapshot;                 /* static: rows borrow it  */
static char g_label[GROUPS_MAX][48];
static char g_meta[GROUPS_MAX][24];
static menu_item_t g_items[GROUPS_MAX];
static int g_n = 0;
static menu_t g_page = {
    .title   = "GROUPS",
    .items   = g_items,
    .n_items = 0,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_groups,
};

static void refresh(void)
{
    g_n = 0;
    model_strip_cell_t cells[GROUPS_MAX];
    /* The live store is the only snapshot this page reads: the JSON fixture
     * is not re-loaded here (a load would rebuild the model's message store
     * under the chat page). Without a live store the groups still list, with
     * zero counts — the honest "no chats yet" state. */
    const bool live = model_chats_snapshot(&g_snapshot) == 0;
    int n = model_groups_strip(live ? &g_snapshot : NULL, live, cells,
                               GROUPS_MAX);
    for (int i = 0; i < n && g_n < GROUPS_MAX; i++) {
        snprintf(g_label[g_n], sizeof g_label[0], "%s", cells[i].name);
        int count = cells[i].count;
        if (cells[i].kind == MODEL_STRIP_ARCHIVED) {
            snprintf(g_meta[g_n], sizeof g_meta[0], "%d archived", count);
        } else if (cells[i].unread > 0) {
            snprintf(g_meta[g_n], sizeof g_meta[0], "%d unread", cells[i].unread);
        } else {
            snprintf(g_meta[g_n], sizeof g_meta[0], "%d chats", count);
        }
        g_items[g_n].label  = g_label[g_n];
        g_items[g_n].icon   = "";
        g_items[g_n].target = UI_SCREEN_NONE;
        g_items[g_n].meta   = g_meta[g_n];
        g_n++;
    }
    g_page.n_items = (uint8_t)g_n;
}

menu_t *ui_messaging_groups_page(void)
{
    refresh();
    return &g_page;
}

void ui_messaging_groups_activate(uint8_t sel)
{
    (void)sel; /* read-only rows */
}

void ui_messaging_groups_refresh(void)
{
    refresh();
}

const keymap_t *ui_messaging_groups_keymap(void)
{
    return &km_groups;
}
