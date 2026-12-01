/*
 * ui_messaging_about.c — the Messaging sidebar's About sub-page (issue #28).
 *
 * Read-only version/build rows — a sibling of the Settings > Storage page.
 * No actions: there is nothing to toggle or undo here, and no inert
 * controls. The build id is honestly "none" — the product is a prototype
 * with no versioned build stamp yet; claiming one would be invented.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include <stdio.h>
#include "ui/ui_messaging_about.h"
#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"

/* Rows — value rows, display-only. */
enum {
    ABOUT_ROW_VERSION = 0,
    ABOUT_ROW_BUILD,
    ABOUT_ROW_PROTOTYPE,
    N_ABOUT_ROWS
};

static menu_item_t g_about_items[N_ABOUT_ROWS] = {
    { .label = "Version",          .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Build",            .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Prototype-only",   .icon = "", .target = UI_SCREEN_NONE },
};

/* Meta strings must live in static storage. */
static char g_version_meta[32];
static char g_build_meta[32];
static char g_proto_meta[48];

static const keymap_t km_about = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static menu_t g_about_page = {
    .title   = "ABOUT",
    .items   = g_about_items,
    .n_items = N_ABOUT_ROWS,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_about,
};

static void refresh(void)
{
    const char *versions[] = { "0.1.0-prototype" };
    const char *builds[] = { "none (unstamped)" };
    const char *proto[] = { "socket/demo only" };
    snprintf(g_version_meta, sizeof(g_version_meta), "%s", versions[0]);
    snprintf(g_build_meta, sizeof(g_build_meta), "%s", builds[0]);
    snprintf(g_proto_meta, sizeof(g_proto_meta), "%s", proto[0]);
    g_about_items[ABOUT_ROW_VERSION].meta = g_version_meta;
    g_about_items[ABOUT_ROW_BUILD].meta = g_build_meta;
    g_about_items[ABOUT_ROW_PROTOTYPE].meta = g_proto_meta;
}

menu_t *ui_messaging_about_page(void)
{
    refresh();
    return &g_about_page;
}

void ui_messaging_about_activate(uint8_t sel)
{
    (void)sel; /* read-only rows */
}

void ui_messaging_about_refresh(void)
{
    refresh();
}

const keymap_t *ui_messaging_about_keymap(void)
{
    return &km_about;
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static list_page_t *g_msg_about_list;

static lv_obj_t *msg_about_build(void)
{
    g_msg_about_list = ui_list_build(ui_shell_content_area(), ui_messaging_about_page());
    return g_msg_about_list ? ui_list_root(g_msg_about_list) : NULL;
}

static menu_t *msg_about_menu(void)
{
    return ui_messaging_about_page();
}

static list_page_t *msg_about_list(void)
{
    return g_msg_about_list;
}

static void msg_about_activate(void)
{
    if (!g_msg_about_list) {
        return;
    }
    ui_messaging_about_activate(ui_list_sel(g_msg_about_list));
    ui_messaging_about_refresh();
    ui_list_refresh(g_msg_about_list);
}

const ui_page_t ui_page_messaging_about = {
    .name    = "about",
    .screen  = UI_SCREEN_MESSAGING_ABOUT,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = msg_about_build,
    .menu    = msg_about_menu,
    .list    = msg_about_list,
    .keymap  = ui_messaging_about_keymap,
    .activate = msg_about_activate,
    .options = ui_opts_messaging_settings,
};
