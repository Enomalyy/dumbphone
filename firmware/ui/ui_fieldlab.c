/*
 * ui_fieldlab.c — the harness page for the shared T9 field (#34 P1b).
 *
 * Owns: one ui_field instance, its engine and the dictionary it reads, the
 * hint line, and the page's keymap. The key hook hands physical keys to the
 * field first (digits, 0, 1, *, #, OK, arrows, BACK-as-backspace) and lets
 * the shell take anything the field declines (END, shoulders).
 *
 * The engine and the dictionary are the phone's, not this page's: they come
 * from ui_typing.c so a word learned here is a candidate in the search box
 * (#29) and the compose row (#25) too. The simulator binds its sample blob
 * through ui_fieldlab_set_dict() before the UI thread starts; on the device
 * ui_typing maps the real `t9_dict` / `t9_dict_he` partition. No file I/O
 * happens in this page, so it behaves the same on both targets.
 */

#include "ui_fieldlab.h"
#include "ui/ui_pages.h"
#include "ui/ui_options.h"

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"   /* DP_BIG_BSS */
#include "ui_field.h"
#include "ui_geometry.h"
#include "ui_shell.h"   /* ui_shell_typing_sync — the strip shows the mode */
#include "ui_theme.h"
#include "ui_typing.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)

#define LAB_INSET_X   8
#define LAB_FIELD_Y   10
#define LAB_HINT_Y    120

static DP_BIG_BSS ui_field_t g_field;
static bool        g_inited;

static lv_obj_t *g_root;
static lv_obj_t *g_hint;

static void ensure_init(void)
{
    if (g_inited) {
        return;
    }
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    /* The demo keeps the pre-#48 blind cycle — its golden scenes pin it.
     * The compose row and search box use the #48 picker. */
    ui_field_set_picker_enabled(&g_field, false);
    g_inited = true;
}

void ui_fieldlab_set_dict(const t9_dict_t *dict)
{
    /* One binding for the whole phone: the search box (#29) and the compose
     * row (#25) type through the same engine. */
    ui_typing_set_dict(dict);
}

/* The typing strip's mode/language labels are the field's state, owned by
 * the shell; this page keeps no second readout. */
static void sync_strip(void)
{
    ui_shell_typing_sync(&g_field);
}

/* The page is a lab bench: two shoulders leave, END goes home, everything
 * else is the field's (the key hook runs before these bindings). */
static const keymap_t km_fieldlab = {
    .shoulder_l = ACT_GO_BACK,
    .shoulder_r = ACT_GOTO_HOME,
    .end        = ACT_GOTO_HOME,
    .t9         = { ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP },
};

const keymap_t *ui_fieldlab_keymap(void)
{
    return &km_fieldlab;
}

lv_obj_t *ui_fieldlab_build(lv_obj_t *parent)
{
    ensure_init();

    g_root = lv_obj_create(parent);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    ui_field_build(&g_field, g_root, LAB_INSET_X, LAB_FIELD_Y,
                   UI_PANEL_W - 2 * LAB_INSET_X);

    g_hint = lv_label_create(g_root);
    lv_obj_set_pos(g_hint, LAB_INSET_X, LAB_HINT_Y);
    lv_obj_set_width(g_hint, UI_PANEL_W - 2 * LAB_INSET_X);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
    lv_obj_remove_flag(g_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_hint,
                             "2-9 type  0 space  1 punct\n"
                             "* next  # mode  hold # language\n"
                             "hold # on an unknown word spells it");

    return g_root;
}

bool ui_fieldlab_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_inited) {
        return false;
    }
    /* On the device the Back shoulder is SHOULDER_R; the field's own BACK
     * is its backspace (same as the desktop BACK key). */
    if (key == HAL_KEY_SHOULDER_R) {
        key = HAL_KEY_BACK;
    }
    bool consumed = ui_field_key(&g_field, key, held_ms, now_ms);
    if (consumed) {
        ui_field_refresh(&g_field);
        sync_strip();
    }
    return consumed;
}

void ui_fieldlab_on_show(void)
{
    if (!g_inited) {
        return;
    }
    sync_strip();
}

void ui_fieldlab_restyle(void)
{
    if (!g_root) {
        return;
    }
    ui_field_restyle(&g_field);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
}

void ui_fieldlab_relayout(void)
{
    if (!g_root) {
        return;
    }
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    ui_field_relayout(&g_field);
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static lv_obj_t *fieldlab_build(void)
{
    return ui_fieldlab_build(ui_shell_content_area());
}

/* The field this page owns (the shell's EDITOR-kind dispatch reads it). */
ui_field_t *ui_fieldlab_field(void)
{
    return &g_field;
}

const ui_page_t ui_page_field = {
    .name      = "field",
    .screen    = UI_SCREEN_FIELD,
    .kind      = UI_PAGE_KIND_EDITOR,
    .build     = fieldlab_build,
    .keymap    = ui_fieldlab_keymap,
    .options   = ui_opts_field,
    .on_show   = ui_fieldlab_on_show,
    .field     = ui_fieldlab_field,
    .key       = ui_fieldlab_key,
    .restyle   = ui_fieldlab_restyle,
    .relayout  = ui_fieldlab_relayout,
};
