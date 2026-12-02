/*
 * ui_dial.c — the dial screen (issue #22). See ui_dial.h.
 *
 * One list page over the model's contact list, with the shared editor in the
 * renderer's header band: the number line is where the digits go, the rows
 * are the ranked matches. The number itself is the field's own text (NUM
 * mode), so the dial has no second buffer and no second caret.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "hal/hal_mem.h"      /* DP_BIG_BSS: pools live in PSRAM on the chip */
#include "model/contacts.h"
#include "model/dial.h"
#include "ui_field.h"
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_theme.h"         /* UI_PANEL_W */
#include "ui_typing.h"        /* the phone's one engine (name -> T9 digits) */
#include "ui_dial.h"
#include "ui/ui_pages.h"
#include "ui/ui_options.h"

#define DIAL_INSET_X  8   /* the field's inset from the panel edges */
#define DIAL_GAP_Y    6   /* clearance between the field and the rows */

/* Row text: one entry per drawn row (a contact's name + number, or the
 * typed number itself). File-static so the UI task's stack does not carry it
 * (issue #35 item 5). */
typedef struct {
    char name[64];
    char num[24];
} dial_text_t;

#define DIAL_ROWS (MODEL_CONTACTS_MAX + 1)

static DP_BIG_BSS dial_text_t  g_text[DIAL_ROWS];
static DP_BIG_BSS menu_item_t  g_items[DIAL_ROWS];
static DP_BIG_BSS int          g_row_contact[DIAL_ROWS];  /* -1 = typed number */
static DP_BIG_BSS ui_field_t   g_field;

static list_page_t *g_page;
static char g_number[UI_FIELD_NUM_MAX + 1];

/* The dial page's keys. The green key places the call (issue #22); the
 * right softkey is BACK (#46 — the call key must not be duplicated there). */
static const keymap_t km_dial = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .call       = ACT_CALL,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
    /* digits, * and # are the field's; nothing is bound as an action. */
};

static menu_t g_menu = {
    .title   = "DIAL",
    .items   = g_items,
    .n_items = 0,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_dial,
};

/* The number as typed. NUM mode writes ASCII only, so this is the digits. */
static void number_sync(void)
{
    ui_field_take_text(&g_field, g_number, sizeof g_number);
}

/* Rebuild the rows from the current number: matching contacts in rank order
 * (model/dial.c), or — when nothing matches — one honest row for the typed
 * number, so OK always has a target (issue #22: "calls the selected contact
 * (or the typed number)"). An empty number lists the whole contact book. */
static void fill_rows(void)
{
    number_sync();

    int hits[MODEL_CONTACTS_MAX];
    int n = model_dial_matches(ui_typing_engine(), g_number, hits,
                               MODEL_CONTACTS_MAX);

    memset(g_items, 0, sizeof g_items);
    for (int i = 0; i < DIAL_ROWS; i++) {
        g_row_contact[i] = -1;
    }

    int rows = 0;
    for (int i = 0; i < n; i++) {
        int ci = hits[i];
        snprintf(g_text[rows].name, sizeof g_text[rows].name, "%s",
                 model_contact_name(ci));
        snprintf(g_text[rows].num, sizeof g_text[rows].num, "%s",
                 model_contact_number(ci));
        g_items[rows].label = g_text[rows].name;
        g_items[rows].meta  = g_text[rows].num;
        g_items[rows].icon  = I_USER;
        g_items[rows].target = UI_SCREEN_NONE;
        g_row_contact[rows] = ci;
        rows++;
    }

    if (rows == 0) {
        if (g_number[0] == '\0') {
            /* No contact book at all: say so instead of an empty panel. */
            snprintf(g_text[0].name, sizeof g_text[0].name, "%s", "No contacts");
            g_items[0].icon = I_USERS;
        } else {
            snprintf(g_text[0].name, sizeof g_text[0].name, "%s", g_number);
            snprintf(g_text[0].num, sizeof g_text[0].num, "%s",
                     "Not saved");
            g_items[0].icon = I_PHONE;
        }
        g_items[0].label  = g_text[0].name;
        g_items[0].sub    = g_text[0].num;
        g_items[0].target = UI_SCREEN_NONE;
        rows = 1;
    }

    g_menu.items   = g_items;
    g_menu.n_items = (uint8_t)rows;
    g_menu.sel     = 0;   /* the list just changed: start at the best match */
}

/* Reserve exactly the band the number line needs (the text line; NUM mode has
 * no ribbon, so the band never grows). */
static void dial_layout(void)
{
    if (!g_page || !g_field.root) {
        return;
    }
    ui_field_move(&g_field, DIAL_INSET_X, ui_list_head_y(g_page));
    ui_list_set_head_h(g_page, ui_field_height(&g_field) + DIAL_GAP_Y);
}

/* Apply a key the field took: redraw the line, re-rank the rows. */
static void after_edit(void)
{
    ui_field_refresh(&g_field);
    dial_layout();
    fill_rows();
    ui_list_refresh(g_page);
}

list_page_t *ui_dial_build(lv_obj_t *parent)
{
    /* The shared engine (name -> digits follows the keyboard language); the
     * dictionary itself is unused in NUM mode. */
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    ui_field_set_mode(&g_field, UI_FIELD_MODE_NUM);
    ui_field_set_placeholder(&g_field, "Number");

    fill_rows();
    g_page = ui_list_build(parent, &g_menu);
    if (!g_page) {
        return NULL;
    }
    ui_field_build(&g_field, ui_list_root(g_page), DIAL_INSET_X,
                   ui_list_head_y(g_page), UI_PANEL_W - 2 * DIAL_INSET_X);
    ui_field_refresh(&g_field);
    dial_layout();
    return g_page;
}

list_page_t *ui_dial_page(void)
{
    return g_page;
}

const keymap_t *ui_dial_keymap(void)
{
    return &km_dial;
}

bool ui_dial_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_field.root) {
        return false;
    }
    /* On the device the Back shoulder is SHOULDER_R; the field's own BACK
     * is its backspace (same as the desktop BACK key). Both delete the
     * last digit of the number line — the next row stays honest. */
    if (key == HAL_KEY_SHOULDER_R) {
        key = HAL_KEY_BACK;
    }
    /* The d-pad stays the list's: UP/DOWN never enter the number line. */
    if (key == HAL_KEY_UP || key == HAL_KEY_DOWN) {
        return false;
    }

    /* END clears one digit (issue #22) and leaves for HOME on an empty line:
     * it is BACK's delete, not backspace-the-page. */
    if (key == HAL_KEY_END) {
        if (!ui_field_key(&g_field, HAL_KEY_BACK, 0, now_ms)) {
            return false;   /* empty: the shell goes home */
        }
        after_edit();
        return true;
    }

    if (!ui_field_key(&g_field, key, held_ms, now_ms)) {
        return false;   /* OK/CALL, arrows, shoulders, empty BACK */
    }
    after_edit();
    return true;
}

void ui_dial_open(const char *seed)
{
    if (!g_field.root) {
        return;
    }
    ui_field_clear(&g_field);
    if (seed && seed[0] >= '0' && seed[0] <= '9') {
        ui_field_key(&g_field, (hal_key_t)(HAL_KEY_DIGIT_0 + (seed[0] - '0')),
                     0, 0);
    }
    after_edit();
}

const char *ui_dial_call_title(void)
{
    if (!g_page || g_menu.n_items == 0) {
        return "";
    }
    int row = ui_list_sel(g_page);
    if (row >= g_menu.n_items) {
        row = 0;
    }
    int ci = g_row_contact[row];
    if (ci >= 0) {
        return model_contact_name(ci);
    }
    return g_number;   /* the typed-number row (or an empty book) */
}

const char *ui_dial_number(void)
{
    return g_number;
}

/* Host-test seam: the label/sub of row `idx` as rendered (the contact's
 * name, or the typed number for the honest no-match row). NULL if out of
 * range. No behaviour of its own. */
const char *ui_dial_row_label(int idx)
{
    if (idx < 0 || idx >= (int)g_menu.n_items) {
        return NULL;
    }
    return g_items[idx].label;
}

const char *ui_dial_row_sub(int idx)
{
    if (idx < 0 || idx >= (int)g_menu.n_items) {
        return NULL;
    }
    return g_items[idx].sub;
}

void ui_dial_restyle(void)
{
    if (!g_field.root) {
        return;
    }
    ui_field_restyle(&g_field);
    dial_layout();   /* a HEADERS size change moves the band's top edge */
}

void ui_dial_relayout(void)
{
    dial_layout();
    ui_field_relayout(&g_field);
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static lv_obj_t *dial_build(void)
{
    list_page_t *p = ui_dial_build(ui_shell_content_area());
    return p ? ui_list_root(p) : NULL;
}

static list_page_t *dial_list(void)
{
    return ui_dial_page();
}

/* The dial page's OK / right softkey / CALL: the call is the honest stub
 * the shortcuts' call action opens — there is no modem until R5b (#22). */
static void dial_activate(void)
{
    const char *title = ui_dial_call_title();
    if (title[0]) {
        ui_shell_show_stub_title(title);
    }
}

/* The number-line field this page owns (the shell's EDITOR-kind dispatch
 * reads it). NUM mode: only digits ever live here. */
ui_field_t *ui_dial_field(void)
{
    return &g_field;
}

const ui_page_t ui_page_dial = {
    .name      = "dial",
    .screen    = UI_SCREEN_DIAL,
    .kind      = UI_PAGE_KIND_EDITOR,
    .build     = dial_build,
    .keymap    = ui_dial_keymap,
    .activate  = dial_activate,
    .list      = dial_list,
    .options   = ui_opts_dial,
    .field     = ui_dial_field,
    .key       = ui_dial_key,
    .relayout  = ui_dial_relayout,
};
