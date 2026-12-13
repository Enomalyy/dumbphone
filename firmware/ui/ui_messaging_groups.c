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
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include <stdio.h>

#include "model/chat_groups.h"
#include "model/chat_model.h"
#include "hal/hal_mem.h"   /* DP_BIG_BSS: the snapshot buffer lives in PSRAM */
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

/* F5a: UI_CHAT_MAX went 32 -> 576, so this grew to ~122 KB. Pure data the
 * renderer reads by pointer (LVGL DMAs from its own draw buffers, never from
 * this) — same contract as the model layer's DP_BIG_BSS tables. */
static DP_BIG_BSS ui_chat_list_t g_snapshot;      /* static: rows borrow it  */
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
    int n = model_groups_strip(live ? &g_snapshot : NULL, cells, GROUPS_MAX);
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

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static list_page_t *g_msg_groups_list;

static lv_obj_t *msg_groups_build(void)
{
    g_msg_groups_list = ui_list_build(ui_shell_content_area(), ui_messaging_groups_page());
    return g_msg_groups_list ? ui_list_root(g_msg_groups_list) : NULL;
}

static menu_t *msg_groups_menu(void)
{
    return ui_messaging_groups_page();
}

static list_page_t *msg_groups_list(void)
{
    return g_msg_groups_list;
}

static void msg_groups_activate(void)
{
    if (!g_msg_groups_list) {
        return;
    }
    ui_messaging_groups_activate(ui_list_sel(g_msg_groups_list));
    ui_messaging_groups_refresh();
    ui_list_refresh(g_msg_groups_list);
}

/* The rows are filled by an activate() call, so a re-show after transport
 * events must refresh them again, or they show stale boot-time rows. */
static void msg_groups_on_show(void)
{
    if (!g_msg_groups_list) {
        return;
    }
    ui_messaging_groups_refresh();
    ui_list_refresh(g_msg_groups_list);
}

const ui_page_t ui_page_messaging_groups = {
    .name    = "groups",
    .screen  = UI_SCREEN_MESSAGING_GROUPS,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = msg_groups_build,
    .menu    = msg_groups_menu,
    .list    = msg_groups_list,
    .keymap  = ui_messaging_groups_keymap,
    .activate = msg_groups_activate,
    .options = ui_opts_messaging_settings,
    .on_show = msg_groups_on_show,
};
