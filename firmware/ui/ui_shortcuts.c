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

/* The page each value opens (PAGE_NONE = nothing to open). */
static page_id_t page_of(uint8_t v)
{
    switch ((model_shortcut_page_t)v) {
    case MODEL_SCP_NEW_MESSAGE:  return PAGE_NEW_MESSAGE;
    case MODEL_SCP_NEW_CALL:     return PAGE_NEW_CALL;
    case MODEL_SCP_MAP_SEARCH:   return PAGE_MAP_SEARCH;
    case MODEL_SCP_CALL_HISTORY: return PAGE_CALL_HISTORY;
    case MODEL_SCP_CONTACTS:     return PAGE_CONTACTS;
    default:                     return PAGE_NONE;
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

page_id_t ui_shortcut_page_for(hal_key_t key)
{
    int slot = slot_of(key);
    if (slot < 0 || !ui_shortcut_assigned(slot)) {
        return PAGE_NONE;
    }
    const model_shortcut_t *s = &model_settings()->shortcut[slot];
    return s->kind == MODEL_SK_PAGE ? page_of(s->value) : PAGE_NONE;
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
        g_items[i].target = PAGE_NONE;   /* activation = open the picker */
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
    g_pick_items[row].target = PAGE_NONE;
    row++;

    for (int p = 1; p < MODEL_SCP_COUNT; p++) {
        g_pick_items[row].label  = g_page_long[p];
        g_pick_items[row].meta   = cur && cur->kind == MODEL_SK_PAGE &&
                                   cur->value == (uint8_t)p ? "(now)" : NULL;
        g_pick_items[row].icon   = I_BOLT;
        g_pick_items[row].target = PAGE_NONE;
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
        g_pick_items[row].target = PAGE_NONE;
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
