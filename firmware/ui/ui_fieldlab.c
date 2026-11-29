/*
 * ui_fieldlab.c — the harness page for the shared T9 field (#34 P1b).
 *
 * Owns: one ui_field instance, its engine and the dictionary it reads, the
 * hint line, and the page's keymap. The key hook hands physical keys to the
 * field first (digits, 0, 1, *, #, OK, arrows, BACK-as-backspace) and lets
 * the shell take anything the field declines (END, shoulders).
 *
 * The dictionary is the host's job or the device's: the simulator passes a
 * sample blob through ui_fieldlab_set_dict() before the UI thread starts;
 * on the device this page maps the real `t9_dict` / `t9_dict_he` partition.
 * No file I/O happens here, so the page behaves the same on both targets.
 */

#include "ui_fieldlab.h"

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the engine is 43 KB */
#include "model/settings.h"
#include "ui_field.h"
#include "ui_geometry.h"
#include "ui_theme.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)

#define LAB_INSET_X   8
#define LAB_FIELD_Y   10
#define LAB_MODE_Y    118
#define LAB_MODE_W    66
#define LAB_HINT_X    78

static DP_BIG_BSS t9_t g_t9;        /* 43 KB: PSRAM on the chip, not DRAM */
static DP_BIG_BSS t9_dict_t g_dict; /* opened from the partition when used */
static const t9_dict_t *g_dict_p;   /* the one the field reads            */
static DP_BIG_BSS ui_field_t g_field;
static bool        g_inited;

static lv_obj_t *g_root;
static lv_obj_t *g_mode;
static lv_obj_t *g_hint;

static void ensure_init(void)
{
    if (g_inited) {
        return;
    }
    t9_reset(&g_t9);
    t9_lang_t lang = (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                         ? T9_LANG_HEBREW : T9_LANG_LATIN;
    t9_set_language(&g_t9, lang);

    const t9_dict_t *dict = g_dict_p;
    if (!dict) {
        const char *label = (lang == T9_LANG_HEBREW) ? "t9_dict_he" : "t9_dict";
        if (t9_dict_open_partition(&g_dict, label) == T9_DICT_OK) {
            dict = &g_dict;
        }
    }
    ui_field_init(&g_field, &g_t9, dict);
    g_inited = true;
}

void ui_fieldlab_set_dict(const t9_dict_t *dict)
{
    g_dict_p = dict;
}

/* The mode readout: T9 / ABC123 / SPELL, and the key legend beside it. */
static void refresh_labels(void)
{
    if (!g_root) {
        return;
    }
    const char *mode = "T9";
    if (g_field.spell) {
        mode = "SPELL";
    } else if (g_field.mode == UI_FIELD_MODE_ABC) {
        mode = "ABC";
    } else {
        mode = "T9";
    }
    lv_label_set_text_static(g_mode, mode);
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

    g_mode = lv_label_create(g_root);
    lv_obj_set_pos(g_mode, LAB_INSET_X, LAB_MODE_Y);
    lv_obj_set_width(g_mode, LAB_MODE_W);
    lv_obj_set_style_text_font(g_mode, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_mode, C_ACCENT, 0);
    lv_obj_remove_flag(g_mode, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_mode, "T9");

    g_hint = lv_label_create(g_root);
    lv_obj_set_pos(g_hint, LAB_HINT_X, LAB_MODE_Y);
    lv_obj_set_width(g_hint, UI_PANEL_W - LAB_HINT_X - LAB_INSET_X);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
    lv_obj_remove_flag(g_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_hint,
                             "2-9 type  0 space  1 punct\n"
                             "* next   # T9/ABC   hold # spell");

    refresh_labels();
    return g_root;
}

bool ui_fieldlab_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_inited) {
        return false;
    }
    bool consumed = ui_field_key(&g_field, key, held_ms, now_ms);
    if (consumed) {
        ui_field_refresh(&g_field);
        refresh_labels();
    }
    return consumed;
}

void ui_fieldlab_restyle(void)
{
    if (!g_root) {
        return;
    }
    ui_field_restyle(&g_field);
    lv_obj_set_style_text_font(g_mode, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_mode, C_ACCENT, 0);
    lv_obj_set_style_text_font(g_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_hint, C_TEXT_DIM, 0);
    refresh_labels();
}

void ui_fieldlab_relayout(void)
{
    if (!g_root) {
        return;
    }
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    ui_field_relayout(&g_field);
}
