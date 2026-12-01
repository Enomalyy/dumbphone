/*
 * ui_shortcuts.c — the ONE shortcut menu and its picker (issue #23).
 *
 * See ui_shortcuts.h for the contract. Two canonical menu_t pages on the
 * generic renderer:
 *
 *   SHORTCUTS  one row per assignable key (left, right, up, down, 1..9);
 *              the meta column carries the live assignment; CENTER opens
 *              the picker for that row.
 *   PICKER     one row per thing a key can become: "(none)" (this is the
 *              clear action — the phone has no CLR key), the five pages a
 *              shortcut can open, then the contact book. CENTER assigns
 *              and the shell goes back.
 *
 * The assignment data lives in the model layer (model/settings.c) and
 * persists; this module maps it to pages and labels. No lv_* call lives
 * here, so the host tests link it.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include <stdio.h>

#include "model/contacts.h"
#include "model/settings.h"
#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"
#include "ui/ui_shortcuts.h"

/* Row labels: the key each slot stands for. */
static const char *const g_key_lbl[MODEL_SETTINGS_SHORTCUT_N] = {
    "LEFT", "RIGHT", "UP", "DOWN",
    "1", "2", "3", "4", "5", "6", "7", "8", "9",
};

/* The page values (model_shortcut_page_t) in picker order, with the short
 * label the config row's meta column draws (8 chars max: UI_ROW_META_W). */
static const char *const g_page_lbl[MODEL_SCP_COUNT] = {
    "(none)", "MSG", "CALL", "MAPS", "HIST", "PEOPLE",
};

static const char *const g_page_long[MODEL_SCP_COUNT] = {
    "(none)", "New Message", "New Call", "Maps Search", "Call History",
    "Contacts",
};

/* The screen each value opens. A page that does not exist yet opens the
 * stub screen — `title` is then its stub title (never NULL), and the
 * "page" renders as "Coming Soon"-style leaf. */
static ui_screen_id_t page_of(uint8_t v, const char **title)
{
    *title = NULL;
    switch ((model_shortcut_page_t)v) {
    case MODEL_SCP_NEW_MESSAGE:  *title = "New Message"; return UI_SCREEN_STUB;
    case MODEL_SCP_NEW_CALL:     *title = "New Call";    return UI_SCREEN_STUB;
    case MODEL_SCP_MAP_SEARCH:   *title = "Search";      return UI_SCREEN_STUB;
    case MODEL_SCP_CALL_HISTORY: return UI_SCREEN_CALLHIST;
    case MODEL_SCP_CONTACTS:     return UI_SCREEN_CONTACTS;
    default:                     return UI_SCREEN_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* The assignment, as the shell and the rows read it.                  */
/* ------------------------------------------------------------------ */

const char *ui_shortcut_key_label(int slot)
{
    if (slot < 0 || slot >= MODEL_SETTINGS_SHORTCUT_N) {
        return "";
    }
    return g_key_lbl[slot];
}

static bool slot_contact(int slot, int *contact)
{
    if (slot < 0 || slot >= MODEL_SETTINGS_SHORTCUT_N) {
        return false;
    }
    const model_shortcut_t *s = &model_settings()->shortcut[slot];
    if (s->kind != MODEL_SK_CONTACT) {
        return false;
    }
    *contact = s->value;
    return true;
}

bool ui_shortcut_assigned(int slot)
{
    if (slot < 0 || slot >= MODEL_SETTINGS_SHORTCUT_N) {
        return false;
    }
    return model_settings()->shortcut[slot].kind != MODEL_SK_NONE;
}

const char *ui_shortcut_text(int slot)
{
    if (slot < 0 || slot >= MODEL_SETTINGS_SHORTCUT_N) {
        return "";
    }
    const model_shortcut_t *s = &model_settings()->shortcut[slot];
    if (s->kind == MODEL_SK_PAGE && s->value < MODEL_SCP_COUNT) {
        return g_page_lbl[s->value];
    }
    if (s->kind == MODEL_SK_CONTACT) {
        return model_contact_name(s->value);
    }
    return g_page_lbl[MODEL_SCP_NONE];
}

static int slot_of(hal_key_t key)
{
    return model_settings_shortcut_slot((int)key);
}

ui_screen_id_t ui_shortcut_page_for(hal_key_t key)
{
    int slot = slot_of(key);
    if (slot < 0 || !ui_shortcut_assigned(slot)) {
        return UI_SCREEN_NONE;
    }
    const model_shortcut_t *s = &model_settings()->shortcut[slot];
    const char *title = NULL;
    return s->kind == MODEL_SK_PAGE ? page_of(s->value, &title) : UI_SCREEN_NONE;
}

const char *ui_shortcut_stub_title(hal_key_t key)
{
    int slot = slot_of(key);
    if (slot < 0 || !ui_shortcut_assigned(slot)) {
        return NULL;
    }
    const model_shortcut_t *s = &model_settings()->shortcut[slot];
    if (s->kind != MODEL_SK_PAGE) {
        return NULL;
    }
    const char *title = NULL;
    page_of(s->value, &title);
    return title;
}

int ui_shortcut_contact_for(hal_key_t key)
{
    int slot = slot_of(key);
    int c = -1;
    if (slot < 0 || !slot_contact(slot, &c)) {
        return -1;
    }
    return c;
}

const char *ui_shortcut_contact_name(int slot)
{
    int c = -1;
    if (!slot_contact(slot, &c)) {
        return "";
    }
    return model_contact_name(c);
}

/* ------------------------------------------------------------------ */
/* The config page                                                     */
/* ------------------------------------------------------------------ */

static const keymap_t km_shortcuts = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static menu_item_t g_items[MODEL_SETTINGS_SHORTCUT_N];

static menu_t g_page = {
    .title   = "SHORTCUTS",
    .items   = g_items,
    .n_items = MODEL_SETTINGS_SHORTCUT_N,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_shortcuts,
};

/* Repoint the rows at the live data (the meta text is the assignment; the
 * label is the key). */
void ui_shortcuts_refresh(void)
{
    for (int i = 0; i < MODEL_SETTINGS_SHORTCUT_N; i++) {
        g_items[i].label  = g_key_lbl[i];
        g_items[i].meta   = ui_shortcut_text(i);
        g_items[i].icon   = I_BOLT;
        g_items[i].target = UI_SCREEN_NONE;   /* activation = open the picker */
    }
}

menu_t *ui_shortcuts_page(void)
{
    ui_shortcuts_refresh();
    return &g_page;
}

/* ------------------------------------------------------------------ */
/* The picker                                                          */
/* ------------------------------------------------------------------ */

static const keymap_t km_picker = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

/* Row 0 is "(none)"; rows 1..5 the five pages; the rest the contact book,
 * clamped to the renderer's row pool. */
#define PICK_HEAD   (MODEL_SCP_COUNT)             /* row 0 + 5 pages   */
#define PICK_MAX    (PICK_HEAD + MODEL_CONTACTS_MAX)

static menu_item_t g_pick_items[PICK_MAX];
static char g_pick_title[24];

static menu_t g_pick_page = {
    .title   = "ASSIGN",
    .items   = g_pick_items,
    .n_items = 0,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_picker,
};

static int g_pick_slot = -1;

void ui_shortcuts_begin_pick(int slot)
{
    g_pick_slot = slot;
    snprintf(g_pick_title, sizeof g_pick_title, "ASSIGN %s",
             ui_shortcut_key_label(slot));
    g_pick_page.title = g_pick_title;
    g_pick_page.sel   = 0;
    ui_shortcut_picker_refresh();
}

/* Draw the armed slot's current assignment as "(now)" in its row's meta, so
 * the picker shows where you stand. */
void ui_shortcut_picker_refresh(void)
{
    int row = 0;
    const model_shortcut_t *cur = g_pick_slot >= 0
        ? &model_settings()->shortcut[g_pick_slot] : NULL;

    g_pick_items[row].label  = g_page_long[MODEL_SCP_NONE];
    g_pick_items[row].meta   = cur && cur->kind == MODEL_SK_NONE ? "(now)" : NULL;
    g_pick_items[row].icon   = I_ELLIPSIS;
    g_pick_items[row].target = UI_SCREEN_NONE;
    row++;

    for (int p = 1; p < MODEL_SCP_COUNT; p++) {
        g_pick_items[row].label  = g_page_long[p];
        g_pick_items[row].meta   = cur && cur->kind == MODEL_SK_PAGE &&
                                   cur->value == (uint8_t)p ? "(now)" : NULL;
        g_pick_items[row].icon   = I_BOLT;
        g_pick_items[row].target = UI_SCREEN_NONE;
        row++;
    }

    int n = model_contacts_count();
    if (n > MODEL_CONTACTS_MAX) {
        n = MODEL_CONTACTS_MAX;
    }
    for (int c = 0; c < n; c++) {
        g_pick_items[row].label  = model_contact_name(c);
        g_pick_items[row].meta   = cur && cur->kind == MODEL_SK_CONTACT &&
                                   cur->value == (uint8_t)c ? "(now)" : NULL;
        g_pick_items[row].icon   = I_USER;
        g_pick_items[row].target = UI_SCREEN_NONE;
        row++;
    }
    g_pick_page.n_items = (uint8_t)row;
}

menu_t *ui_shortcut_picker_page(void)
{
    return &g_pick_page;
}

void ui_shortcut_pick(int row)
{
    if (g_pick_slot < 0 || row < 0 || row >= g_pick_page.n_items) {
        return;
    }
    if (row == 0) {
        model_settings_set_shortcut(g_pick_slot, MODEL_SK_NONE, 0);
    } else if (row < PICK_HEAD) {
        model_settings_set_shortcut(g_pick_slot, MODEL_SK_PAGE, (uint8_t)row);
    } else {
        model_settings_set_shortcut(g_pick_slot, MODEL_SK_CONTACT,
                                    (uint8_t)(row - PICK_HEAD));
    }
}

/* ----------------------------------------------------------------- */
/* The page structs — the config + picker pages (ui_pages.h).        */
/* ----------------------------------------------------------------- */

static list_page_t *g_shortcuts_list;
static list_page_t *g_picker_list;

static lv_obj_t *shortcuts_build(void)
{
    g_shortcuts_list = ui_list_build(ui_shell_content_area(), ui_shortcuts_page());
    return g_shortcuts_list ? ui_list_root(g_shortcuts_list) : NULL;
}

static lv_obj_t *shortcutpick_build(void)
{
    g_picker_list = ui_list_build(ui_shell_content_area(), ui_shortcut_picker_page());
    return g_picker_list ? ui_list_root(g_picker_list) : NULL;
}

static const keymap_t *shortcuts_keymap(void)
{
    return &ui_shortcuts_page()->keys;
}

static const keymap_t *shortcutpick_keymap(void)
{
    return &ui_shortcut_picker_page()->keys;
}

static menu_t *shortcuts_menu(void)
{
    return ui_shortcuts_page();
}

static menu_t *shortcutpick_menu(void)
{
    return ui_shortcut_picker_page();
}

static list_page_t *shortcuts_list(void)
{
    return g_shortcuts_list;
}

static list_page_t *shortcutpick_list(void)
{
    return g_picker_list;
}

static void shortcuts_activate(void)
{
    /* CENTER on a key row arms the picker for it and opens it. */
    ui_shortcuts_begin_pick(ui_list_sel(g_shortcuts_list));
    ui_shell_open_page(UI_SCREEN_SHORTCUT_PICK);
}

static void shortcuts_on_show(void)
{
    ui_shortcuts_refresh();
    if (g_shortcuts_list) {
        ui_list_refresh(g_shortcuts_list);
    }
}

static void shortcutpick_on_show(void)
{
    ui_shortcut_picker_refresh();
    if (g_picker_list) {
        ui_list_refresh(g_picker_list);
    }
}

static void shortcutpick_activate(void)
{
    ui_shortcut_pick(ui_list_sel(g_picker_list));
    ui_shell_go_back();   /* back to the key list; its on_show re-reads the model */
}

const ui_page_t ui_page_shortcuts = {
    .name    = "shortcuts",
    .screen  = UI_SCREEN_SHORTCUTS,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = shortcuts_build,
    .menu    = shortcuts_menu,
    .list    = shortcuts_list,
    .keymap  = shortcuts_keymap,
    .activate = shortcuts_activate,
    .options = ui_opts_shortcuts,
    .on_show = shortcuts_on_show,
};

const ui_page_t ui_page_shortcutpick = {
    .name    = "shortcutpick",
    .screen  = UI_SCREEN_SHORTCUT_PICK,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = shortcutpick_build,
    .menu    = shortcutpick_menu,
    .list    = shortcutpick_list,
    .keymap  = shortcutpick_keymap,
    .activate = shortcutpick_activate,
    .options = ui_opts_shortcuts,
    .on_show = shortcutpick_on_show,
};
