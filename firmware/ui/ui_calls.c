/*
 * ui_calls.c — real content for the Calls category (spec §2).
 *
 * Two canonical menu_t pages over static mock data:
 *   - Call History: recent calls as two-line rows (name + direction, time in
 *     the renderer's meta column) — the same row shape as the chat list.
 *   - Contacts: name + number (the number in the renderer's meta column).
 *
 * Pages are data (spec §4): this file fills in the blanks; the generic
 * renderer (ui_menu.c) draws the rows and the shell routes keys through each
 * page's own keymap. Rows are inert (target UI_SCREEN_NONE) — opening a call or
 * composing a number is a later leg (charter scope: stubs are fine).
 *
 * The data lives in the model layer (model/call_log.c, model/contacts.c,
 * spec §16.4): static mock for now, standing in for the on-device store until
 * the WAHA backbone lands (spec §9). These pages read it through the
 * accessors and never own a copy.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stddef.h>

#include "model/call_log.h"
#include "model/contacts.h"
#include "ui/ui_calls.h"
#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"
#include "ui/ui_pages.h"
#include "ui/ui_shell.h"
#include "ui/ui_options.h"

/* Both pages share one keymap: back with shoulder-R, home with END,
 * up/down moves the selection. CENTER is inert — the rows have no target. */
static const keymap_t km_calls = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
    .call       = ACT_CALL,   /* #46: CALL places the call on the selection */
};

/* ------------------------------------------------------------------ */
/* Call History — recent calls, two-line rows like the chat list.     */
/* ------------------------------------------------------------------ */

/* The row pool is sized for the model's cap; the live count comes from the
 * model at page build time (fill_history), so real data (spec §9) needs no
 * page change. */
static menu_item_t g_hist_items[MODEL_CALLS_MAX];

static menu_t g_hist_page = {
    .title   = "CALL HISTORY",
    .items   = g_hist_items,
    .n_items = MODEL_CALLS_MAX,   /* fixed up by fill_history() */
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_calls,
};

/* Repoint each row at its entry: name + direction as the two lines, time in
 * the meta column (the renderer draws both from the same structure). */
static void fill_history(void)
{
    int n = model_calls_count();
    if (n > MODEL_CALLS_MAX) {
        n = MODEL_CALLS_MAX;
    }
    g_hist_page.n_items = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        g_hist_items[i].label  = model_call_name(i);
        g_hist_items[i].sub    = model_call_dir(i);
        g_hist_items[i].icon   = I_PHONE;
        g_hist_items[i].meta   = model_call_time(i);
        g_hist_items[i].target = UI_SCREEN_NONE;   /* opening a call: later leg */
    }
}

menu_t *ui_calls_history_page(void)
{
    fill_history();
    return &g_hist_page;
}

/* ------------------------------------------------------------------ */
/* Contacts — name + number (number in the meta column).              */
/* ------------------------------------------------------------------ */

/* The row pool is sized for the model's cap; the live count comes from the
 * model at page build time (fill_contacts; numbers stay hyphen-free — see
 * model/contacts.c). */
static menu_item_t g_contact_items[MODEL_CONTACTS_MAX];

static menu_t g_contact_page = {
    .title   = "CONTACTS",
    .items   = g_contact_items,
    .n_items = MODEL_CONTACTS_MAX,   /* fixed up by fill_contacts() */
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_calls,
};

static void fill_contacts(void)
{
    int n = model_contacts_count();
    if (n > MODEL_CONTACTS_MAX) {
        n = MODEL_CONTACTS_MAX;
    }
    g_contact_page.n_items = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        g_contact_items[i].label  = model_contact_name(i);
        g_contact_items[i].icon   = I_USER;
        g_contact_items[i].meta   = model_contact_number(i);
        g_contact_items[i].target = UI_SCREEN_NONE;   /* no compose screen yet */
    }
}

menu_t *ui_calls_contacts_page(void)
{
    fill_contacts();
    return &g_contact_page;
}

/* ----------------------------------------------------------------- */
/* The page structs — call history + contacts (ui_pages.h).           */
/* ----------------------------------------------------------------- */

static list_page_t *g_hist_list;
static list_page_t *g_contact_list;

static lv_obj_t *calls_history_build(void)
{
    g_hist_list = ui_list_build(ui_shell_content_area(), ui_calls_history_page());
    return g_hist_list ? ui_list_root(g_hist_list) : NULL;
}

static lv_obj_t *calls_contacts_build(void)
{
    g_contact_list = ui_list_build(ui_shell_content_area(), ui_calls_contacts_page());
    return g_contact_list ? ui_list_root(g_contact_list) : NULL;
}

static const keymap_t *calls_history_keymap(void)
{
    return &ui_calls_history_page()->keys;
}

static const keymap_t *calls_contacts_keymap(void)
{
    return &ui_calls_contacts_page()->keys;
}

static menu_t *calls_history_menu(void)
{
    return ui_calls_history_page();
}

static menu_t *calls_contacts_menu(void)
{
    return ui_calls_contacts_page();
}

static list_page_t *calls_history_list(void)
{
    return g_hist_list;
}

static list_page_t *calls_contacts_list(void)
{
    return g_contact_list;
}

/* #46: CALL places the call on the selected row of the call history /
 * contacts pages — the honest stub, same as the dial. */
static void calls_history_activate(void)
{
    int sel = ui_list_sel(g_hist_list);
    if (sel < model_calls_count()) {
        ui_shell_show_stub_title(model_call_name(sel));
    }
}

static void calls_contacts_activate(void)
{
    int sel = ui_list_sel(g_contact_list);
    if (sel < model_contacts_count()) {
        ui_shell_show_stub_title(model_contact_name(sel));
    }
}

const ui_page_t ui_page_callhist = {
    .name    = "callhist",
    .screen  = UI_SCREEN_CALLHIST,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = calls_history_build,
    .menu    = calls_history_menu,
    .list    = calls_history_list,
    .keymap  = calls_history_keymap,
    .activate = calls_history_activate,
    .options = ui_opts_callhist,
};

const ui_page_t ui_page_contacts = {
    .name    = "contacts",
    .screen  = UI_SCREEN_CONTACTS,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = calls_contacts_build,
    .menu    = calls_contacts_menu,
    .list    = calls_contacts_list,
    .keymap  = calls_contacts_keymap,
    .activate = calls_contacts_activate,
    .options = ui_opts_contacts,
};
