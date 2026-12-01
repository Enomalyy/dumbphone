/*
 * ui_flavourtext.c — the HOME key-affordance line editor. See ui_flavourtext.h.
 *
 * The field is the phone's own editor (ui_field.c, #34 P1b) in ABC mode
 * with the punctuation picker (#48) — the same surface #25/#29 use. OK is
 * never the field's: it is the page's save action. BACK belongs to the
 * field (backspace) while the box holds more than the caret, and to the
 * page only when the box is empty — so a half-typed draft is never lost to
 * a single key press and the model is never written from a draft.
 *
 * Empty input is legal: the hint line shows nothing.
 */

#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS */
#include "model/settings.h"
#include "ui_field.h"
#include "ui_flavourtext.h"
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include "ui_geometry.h"
#include "ui_home.h"      /* ui_home_restyle — HOME re-wears on commit */
#include "ui_shell.h"     /* ui_shell_typing_sync — the strip */
#include "ui_theme.h"
#include "ui_typing.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)

#define FT_INSET_X   8
#define FT_TITLE_Y   10
#define FT_FIELD_Y   34
#define FT_HINT_Y    (UI_CONTENT_H - 42)

static DP_BIG_BSS ui_field_t g_field;
static bool        g_inited;

static lv_obj_t *g_root;
static lv_obj_t *g_title;
static lv_obj_t *g_hint;

static void ensure_init(void)
{
    if (g_inited) {
        return;
    }
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    /* ABC mode: this is a line of text, not a dial. The picker (#48) stays
     * on so punctuation is reachable without a mode switch. */
    ui_field_set_mode(&g_field, UI_FIELD_MODE_ABC);
    ui_field_set_placeholder(&g_field, "Flavour text");
    g_inited = true;
}

/* The typing strip claims the page (the shell clears it on every screen
 * switch, so the page re-claims it on show). */
static void sync_strip(void)
{
    ui_shell_typing_sync(&g_field);
}

/* The page is an editor, not a menu: two shoulders leave, END leaves,
 * CENTER saves. Digits / 0 / 1 / * / # / arrows are the field's. */
static const keymap_t km_flavour = {
    .shoulder_l = ACT_GO_BACK,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GO_BACK,
    .up         = ACT_NOOP,
    .down       = ACT_NOOP,
    .t9 = { ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
            ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
            ACT_NOOP, ACT_NOOP, ACT_NOOP },
};

const keymap_t *ui_flavourtext_keymap(void)
{
    return &km_flavour;
}

lv_obj_t *ui_flavourtext_build(lv_obj_t *parent)
{
    ensure_init();

    g_root = lv_obj_create(parent);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    g_title = lv_label_create(g_root);
    lv_obj_set_pos(g_title, FT_INSET_X, FT_TITLE_Y);
    lv_obj_set_width(g_title, UI_PANEL_W - 2 * FT_INSET_X);
    lv_obj_set_style_text_font(g_title, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_title, C_TEXT_DIM, 0);
    lv_obj_remove_flag(g_title, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_title, "FLAVOUR TEXT");

    ui_field_build(&g_field, g_root, FT_INSET_X, FT_FIELD_Y,
                   UI_PANEL_W - 2 * FT_INSET_X);

    g_hint = lv_label_create(g_root);
    lv_obj_set_pos(g_hint, FT_INSET_X, FT_HINT_Y);
    lv_obj_set_width(g_hint, UI_PANEL_W - 2 * FT_INSET_X);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
    lv_obj_set_style_text_align(g_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(g_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_hint, "OK: save  ·  BACK: cancel");

    return g_root;
}

lv_obj_t *ui_flavourtext_root(void)
{
    return g_root;
}

ui_field_t *ui_flavourtext_field(void)
{
    return &g_field;   /* the draft — tests read it, never write it */
}

void ui_flavourtext_on_show(void)
{
    if (!g_inited) {
        return;
    }
    /* Re-seed from the store: the model may have changed since the page was
     * built (or never touched — the field may still hold a previous draft). */
    const char *s = model_settings()->flavour_text;
    ui_field_clear(&g_field);
    if (s && s[0]) {
        ui_field_insert(&g_field, s);
    }
    ui_field_refresh(&g_field);
    sync_strip();
}

void ui_flavourtext_restyle(void)
{
    if (!g_root) {
        return;
    }
    ui_field_restyle(&g_field);
    lv_obj_set_style_text_font(g_title, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_title, C_TEXT_DIM, 0);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
}

bool ui_flavourtext_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_inited) {
        return false;
    }
    /* On the device the Back shoulder is SHOULDER_R; the field's own BACK
     * is its backspace (same as the desktop BACK key). */
    if (key == HAL_KEY_SHOULDER_R) {
        key = HAL_KEY_BACK;
    }
    if (key == HAL_KEY_OK && !ui_field_picker_open(&g_field)) {
        /* OK is the page's save action, not the field's word commit — let
         * the shell run ACT_ACTIVATE (which commits and pops). BACK stays
         * the field's backspace/cancel and falls through. */
        return false;
    }
    bool consumed = ui_field_key(&g_field, key, held_ms, now_ms);
    if (consumed) {
        ui_field_refresh(&g_field);
        sync_strip();
    }
    return consumed;
}

bool ui_flavourtext_commit(void)
{
    if (!g_inited) {
        return false;
    }
    char buf[UI_FIELD_TEXT_MAX + 1];
    ui_field_take_text(&g_field, buf, sizeof buf);
    if (strcmp(buf, model_settings()->flavour_text) == 0) {
        return false;   /* nothing to save */
    }
    model_settings_set_flavour_text(buf);  /* persists + clamps */
    ui_home_restyle();                     /* HOME shows the new line now */
    return true;
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static lv_obj_t *flavourtext_build(void)
{
    return ui_flavourtext_build(ui_shell_content_area());
}

/* OK commits and pops; BACK leaves without saving — the model is never
 * written from a draft, so the previous value stands. */
static void flavourtext_activate(void)
{
    ui_flavourtext_commit();   /* persists + re-wears HOME live (no-op if unchanged) */
    ui_shell_go_back();        /* back to Display, whatever the commit did */
}

const ui_page_t ui_page_flavour = {
    .name      = "flavour",
    .screen    = UI_SCREEN_FLAVOUR_TEXT,
    .kind      = UI_PAGE_KIND_EDITOR,
    .build     = flavourtext_build,
    .keymap    = ui_flavourtext_keymap,
    .activate  = flavourtext_activate,
    .options   = ui_opts_flavourtext,
    .field     = ui_flavourtext_field,
    .on_show   = ui_flavourtext_on_show,
    .key       = ui_flavourtext_key,
    .restyle   = ui_flavourtext_restyle,
};
