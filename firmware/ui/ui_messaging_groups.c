/*
 * ui_messaging_groups.c — the Messaging sidebar's Groups sub-page (issue #28).
 *
 * Read-only: one row per group chat in the current snapshot. No actions —
 * group management (add/remove, exit, mute, invite link) needs a real
 * backing first; this page only shows what the snapshot already says.
 */

#include <stdio.h>

#include "model/chat_model.h"
#include "ui/ui_messaging_groups.h"
#include "ui/ui_keymap.h"

#define GROUPS_MAX 32

static const keymap_t km_groups = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static ui_chat_list_t g_snapshot;                 /* static: rows borrow it  */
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
    if (model_chats_snapshot(&g_snapshot) != 0) {
        g_page.n_items = 0;
        return;
    }
    for (int i = 0; i < g_snapshot.count && g_n < GROUPS_MAX; i++) {
        const ui_chat_t *c = &g_snapshot.chats[i];
        if (!c->group || !c->name[0]) {
            continue;
        }
        snprintf(g_meta[g_n], sizeof g_meta[0], "%u unread", (unsigned)c->unread);
        g_items[g_n].label  = c->name;
        g_items[g_n].icon   = "";
        g_items[g_n].target = PAGE_NONE;
        g_items[g_n].meta   = g_meta[g_n];
        g_n++;
    }
    g_page.n_items = g_n;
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
