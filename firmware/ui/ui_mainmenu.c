/*
 * ui_mainmenu.c — main menu: the category carousel (spec §2).
 * (layout: classic SMS menu / gen-09; language: concept 07)
 *
 * Owns: the category/item tables, the page's menu_t + its contextual
 * keymap, category cycling, and the settings-driven layout sync. Exposes:
 * ui_mainmenu_build / ui_mainmenu_keymap / ui_mainmenu_cycle_cat /
 * ui_mainmenu_sync_layout (ui_mainmenu.h). Must not touch: navigation
 * state, the screen stack, key routing — those live in ui_shell.c;
 * appearance in ui_theme.h + ui_menu.c.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdint.h>

#include "lvgl.h"

#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_settings.h"   /* menu style: carousel vs grid */
#include "ui_mainmenu.h"
#include "ui_options.h"    /* ui_opts_menu()            */
#include "ui_pages.h"      /* ui_page_t                */
#include "ui_shell.h"      /* seams                    */

/* The page this module owns. */
static list_page_t *g_menu;

/* Main menu: d-pad L/R cycles the category strip, up/down moves the item
 * selection, center opens the selected item, shoulder-R goes back. */
static const keymap_t km_menu = {
    .shoulder_l = ACT_OPEN_OPTIONS, /* options sidebar (spec §1)     */
    .shoulder_r = ACT_GO_BACK,     /* back to the previous page       */
    .center     = ACT_ACTIVATE,
    .call       = ACT_NOOP,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
    .left       = ACT_CYCLE_CAT_PREV,   /* previous category           */
    .right      = ACT_CYCLE_CAT_NEXT,   /* next category               */
    .t9         = { ACT_NOOP },
};

/* Category strip: icon + label per category. Messaging is the default. */
static const menu_cat_t g_cats[] = {
    { "MESSAGING", I_COMMENT },
    { "CALLS",     I_PHONE   },
    { "MAPS",      I_MAP_PIN },
    { "SETTINGS",  I_GEAR    },
};

/* Per-category item lists. Chats leads Messaging (spec: chats first). */
static const menu_item_t cat_messaging[] = {
    { .label = "Chats",         .icon = I_COMMENT,  .target = UI_SCREEN_CHATLIST },
    { .label = "New Message",   .icon = I_ENVELOPE, .target = UI_SCREEN_STUB, .stub_title = "New Message" },
    { .label = "Others",        .icon = I_ELLIPSIS, .target = UI_SCREEN_NONE  },
};

static const menu_item_t cat_calls[] = {
    { .label = "Call History",  .icon = I_PHONE,    .target = UI_SCREEN_CALLHIST },
    { .label = "New Call",      .icon = I_BOLT,     .target = UI_SCREEN_STUB, .stub_title = "New Call" },
    { .label = "Contacts",      .icon = I_USERS,    .target = UI_SCREEN_CONTACTS },
};

static const menu_item_t cat_maps[] = {
    { .label = "Search",           .icon = I_MAP_PIN,  .target = UI_SCREEN_STUB, .stub_title = "Search" },
    { .label = "Transit Payments", .icon = I_BOLT,     .target = UI_SCREEN_STUB, .stub_title = "Transit Payments" },
    { .label = "Routes",           .icon = I_CARET_R,  .target = UI_SCREEN_STUB, .stub_title = "Routes" },
    { .label = "Lines",            .icon = I_SIGNAL,   .target = UI_SCREEN_STUB, .stub_title = "Lines" },
    { .label = "Stations",         .icon = I_JOURNAL,  .target = UI_SCREEN_STUB, .stub_title = "Stations" },
};

/* The SETTINGS category IS the settings list (spec §14.13 — there is no
 * settings-tree page): each item carries its real target, and Call
 * Preference is a value, not a page — CENTER toggles it in place and the
 * row's `meta` column shows the current setting. The items are mutable for
 * that meta pointer (refresh_meta() repoints it). */
static menu_item_t cat_settings[] = {
    { .label = "Display",         .icon = I_PALETTE, .target = UI_SCREEN_DISPLAY },
    { .label = "Wi-Fi",           .icon = I_WIFI,    .target = UI_SCREEN_WIFI },
    { .label = "Call Preference", .icon = I_PHONE,   .target = UI_SCREEN_NONE },
    { .label = "Shortcuts",       .icon = I_BOLT,    .target = UI_SCREEN_SHORTCUTS },
    { .label = "Storage",         .icon = I_ARCHIVE, .target = UI_SCREEN_STORAGE },
    { .label = "Messaging",      .icon = I_COMMENT, .target = UI_SCREEN_MESSAGING_SETTINGS },
};

/* The settings row (a setting_id_t) each SETTINGS-category item stands for,
 * so the menu's rows and the settings state may be reordered independently.
 * One entry per cat_settings row. */
static const setting_id_t cat_settings_rows[] = {
    SETTING_DISPLAY,
    SETTING_WIFI,
    SETTING_CALL_PREF,
    SETTING_SHORTCUTS,
    SETTING_STORAGE,
    SETTING_MESSAGING,
};

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

_Static_assert(ARRAY_LEN(cat_settings_rows) == ARRAY_LEN(cat_settings),
               "every SETTINGS menu item needs a settings row");

static const struct {
    const menu_item_t *items;
    int n;
} g_cat_items[] = {
    { cat_messaging, ARRAY_LEN(cat_messaging) },
    { cat_calls,     ARRAY_LEN(cat_calls)     },
    { cat_maps,      ARRAY_LEN(cat_maps)      },
    { cat_settings,  ARRAY_LEN(cat_settings)  },
};

/* The main menu is one menu_t: a populated category strip whose item list
 * live-swaps as the category cycles. */
static menu_t g_menu_m = {
    .title    = "MENU",
    .items    = cat_messaging,
    .n_items  = ARRAY_LEN(cat_messaging),
    .sel      = 0,
    .cats     = g_cats,
    .n_cats   = ARRAY_LEN(g_cats),
    .cat_sel  = 0,
    .keys     = km_menu,
};

/* Point the menu at category `cat`: repoint its item list, reset selection,
 * then refresh the strip + rows. */
static void menu_set_cat(int cat)
{
    if (cat < 0) {
        cat = 0;
    }
    if (cat >= g_menu_m.n_cats) {
        cat = g_menu_m.n_cats - 1;
    }
    g_menu_m.items   = g_cat_items[cat].items;
    g_menu_m.n_items = (uint8_t)g_cat_items[cat].n;
    g_menu_m.sel     = 0;
    ui_list_set_category(g_menu, (uint8_t)cat);
}

static void menu_cycle_cat(int dir)
{
    int c = (g_menu_m.cat_sel + dir + g_menu_m.n_cats) % g_menu_m.n_cats;
    menu_set_cat(c);
}

/* Horizontal swipe on the row area cycles the category strip (spec §1):
 * swipe left = next, swipe right = previous — the d-pad L/R equivalents. */
static void menu_gesture(list_page_t *p, int dir)
{
    (void)p;
    menu_cycle_cat(dir);
}

/* Select category `cat` directly — the tray-cell tap target (spec §14.1).
 * This and menu_cycle_cat() both land in menu_set_cat(): tap and d-pad L/R
 * share one behaviour, there is no second selection path. */
void ui_mainmenu_select_cat(int cat)
{
    menu_set_cat(cat);
}

/* The strip's tap callback: the renderer reports the tapped cell's index,
 * we hand it to the same setter the d-pad cycle uses. */
static void menu_cat_tap(list_page_t *p, int idx)
{
    (void)p;
    ui_mainmenu_select_cat(idx);
}

list_page_t *ui_mainmenu_build(lv_obj_t *parent)
{
    /* The main menu renders in whatever layout the settings say (spec §2:
     * carousel/grid are two renderings of the same menu_t data). */
    g_menu_m.layout = ui_settings_menu_style() == MENU_STYLE_GRID ? LAYOUT_GRID
                                                                  : LAYOUT_LIST;
    ui_mainmenu_refresh_meta();
    g_menu   = ui_list_build(parent, &g_menu_m);
    ui_list_set_gesture_cb(g_menu, menu_gesture);   /* swipes cycle cats */
    ui_list_set_cat_cb(g_menu, menu_cat_tap);       /* tappable strip (§14.1) */
    return g_menu;
}

const keymap_t *ui_mainmenu_keymap(void)
{
    return &km_menu;
}

void ui_mainmenu_cycle_cat(int dir)
{
    menu_cycle_cat(dir);
}

int ui_mainmenu_selected_setting(void)
{
    if (g_menu_m.items != cat_settings || g_menu_m.sel >= g_menu_m.n_items) {
        return -1;
    }
    return (int)cat_settings_rows[g_menu_m.sel];
}

/* Point the Call Preference row's meta at its live value string (the
 * settings module owns the strings; they are static and outlive this). */
void ui_mainmenu_refresh_meta(void)
{
    cat_settings[SETTING_CALL_PREF].meta = ui_settings_call_pref_name();
}

/* Re-apply the settings' menu style to the main menu. The toggle lives on
 * the Display page, so the layout is synced each time the menu is shown:
 * carousel/grid are two renderings of the same menu_t data (spec §2). */
void ui_mainmenu_sync_layout(void)
{
    if (!g_menu) {
        return;
    }
    menu_layout_t want = ui_settings_menu_style() == MENU_STYLE_GRID ? LAYOUT_GRID
                                                                     : LAYOUT_LIST;
    if (g_menu_m.layout != want) {
        g_menu_m.layout = want;
        ui_list_refresh(g_menu);   /* rebuild the rows in the new layout */
    }
}

/* ------------------------------------------------------------------ */
/* The self-contained page struct (ui_pages.h).                        */
/* ------------------------------------------------------------------ */

static lv_obj_t *menu_build(void)
{
    list_page_t *p = ui_mainmenu_build(ui_shell_content_area());
    return p ? ui_list_root(p) : NULL;
}

static menu_t *menu_menu(void)
{
    return &g_menu_m;
}

static list_page_t *menu_list(void)
{
    return g_menu;
}

static void menu_on_show(void)
{
    ui_mainmenu_sync_layout();
    ui_mainmenu_refresh_meta();
}

static void menu_activate(void)
{
    const char *stub_title = ui_list_selected_stub_title(g_menu);
    if (stub_title) {
        /* A stub row: a placeholder for a page that does not exist yet. */
        ui_shell_show_stub_title(stub_title);
        return;
    }
    ui_screen_id_t t = ui_list_selected_target(g_menu);
    if (t == UI_SCREEN_NONE) {
        /* A value item of the SETTINGS category: toggle in place through
         * the settings handler, then show the new value on the row's meta
         * column. UI_SCREEN_NONE elsewhere is inert. */
        int row = ui_mainmenu_selected_setting();
        if (row >= 0) {
            ui_settings_activate((uint8_t)row);
            ui_mainmenu_refresh_meta();
            ui_list_refresh(g_menu);
        }
        return;
    }
    ui_shell_open_page(t);   /* real target: Display / Shortcuts (#23) */
}

const ui_page_t ui_page_menu = {
    .name    = "menu",
    .screen  = UI_SCREEN_MENU,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = menu_build,
    .menu    = menu_menu,
    .list    = menu_list,
    .keymap  = ui_mainmenu_keymap,
    .activate = menu_activate,
    .cycle   = ui_mainmenu_cycle_cat,
    .options = ui_opts_menu,
    .on_show = menu_on_show,
};
