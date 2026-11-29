/*
 * ui_field_view.c — the LVGL half of the shared T9 editor (#34 P1b).
 *
 * Everything that touches a widget: the text line and its caret, the four
 * candidate pills, their tap handler, and the appearance/geometry passes.
 * The logic lives in ui_field.c (no LVGL calls); this file only reads the
 * state it publishes and draws it. The split is what lets the host tests
 * drive the whole key surface without linking the shell.
 */

#include "ui_field_internal.h"

#include <stdio.h>

#include "ui_text.h"
#include "ui_theme.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_SURFACE     ui_color(UI_ROLE_SURFACE)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)
#define C_HIGHLIGHT   ui_color(UI_ROLE_HIGHLIGHT)
#define C_ON_HI       ui_color(UI_ROLE_ON_HIGHLIGHT)
#define C_ACCENT_ALT  ui_color(UI_ROLE_ACCENT_ALT)

/* Metrics (design note §5.1: pills are 42-48 px tall and generous). */
#define FIELD_PAD_X     10
#define FIELD_BOX_H     44
#define FIELD_GAP_Y     8
#define PILL_H          44
#define PILL_INSET_X    8
#define PILL_GAP        4
#define CARET_W         2
#define CARET_H         18

#define ADD_LABEL       "+ ADD"

static void pill_apply(ui_field_t *f, int i, const char *label, bool shown,
                       bool sel, lv_color_t fg)
{
    lv_obj_t *pill = f->pill[i];
    if (!shown) {
        lv_obj_add_flag(pill, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_HIDDEN);
    ui_text_set(f->pill_lbl[i], label);
    lv_obj_center(f->pill_lbl[i]);

    lv_obj_set_style_bg_color(pill, sel ? C_HIGHLIGHT : C_SURFACE, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pill, sel ? C_ACCENT_ALT : C_BORDER, 0);
    lv_obj_set_style_border_width(pill, 2, 0);
    lv_obj_set_style_text_color(f->pill_lbl[i], sel ? C_ON_HI : fg, 0);
}

static void field_sync(ui_field_t *f)
{
    if (!f->root) {
        return;
    }

    /* The placeholder: shown only while the line is empty (committed text
     * and composing word both empty), whatever the focus. */
    bool hint_shown = f->placeholder && f->placeholder[0] &&
                      f->text[0] == '\0' && f->word[0] == '\0';

    /* Footprint (#29): the caret is drawn only while the field has the keys,
     * and the ribbon only while it has pills — the embedding page reserves
     * exactly ui_field_height(), so the two can never disagree. The caret is
     * NOT drawn over the placeholder (#25): the hint sits exactly where the
     * first character goes, so a caret there reads as a stray bar through the
     * word rather than as a cursor. */
    if (f->focused && !hint_shown) {
        lv_obj_remove_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_height(f->root, ui_field_height(f));
    if (ui_field_ribbon_shown(f)) {
        lv_obj_remove_flag(f->ribbon, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->ribbon, LV_OBJ_FLAG_HIDDEN);
    }

    /* The text line: committed text, then the word being composed. */
    char buf[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
    snprintf(buf, sizeof buf, "%s%s", f->text, f->word);
    ui_text_set(f->line, buf);
    lv_obj_update_layout(f->line);

    if (hint_shown) {
        ui_text_set(f->hint, f->placeholder);
        lv_obj_remove_flag(f->hint, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->hint, LV_OBJ_FLAG_HIDDEN);
    }

    int text_w = lv_obj_get_width(f->line);
    int cx = (ui_text_base_dir(buf) == LV_BASE_DIR_RTL)
                 ? FIELD_PAD_X - CARET_W - 2   /* logical end is the left */
                 : FIELD_PAD_X + text_w + 2;
    lv_obj_set_pos(f->caret, cx, (FIELD_BOX_H - CARET_H) / 2);

    /* The ribbon: a window of UI_FIELD_PILLS candidates starting at the page
     * containing the highlight. When the set spills past one page and the
     * highlight is on a later page, the ribbon drops the 4th pill to a tiny
     * "n/N" strip so the user can see where they are (#44). At page 0 the
     * ribbon looks exactly as it always has. */
    bool ind = ui_field_total(f) > UI_FIELD_PILLS && f->hi >= UI_FIELD_PILLS;
    int w0 = (f->hi / UI_FIELD_PILLS) * UI_FIELD_PILLS;
    if (f->ncand > UI_FIELD_PILLS && w0 + UI_FIELD_PILLS > f->ncand) {
        w0 = f->ncand - UI_FIELD_PILLS;
    }
    int cand_slots = ui_field_cand_slots(f);
    if (ind) {
        /* 3 pills + an indicator strip on the right. */
        int inner = lv_obj_get_width(f->ribbon) - 2 * PILL_INSET_X;
        int strip = 40;
        int pill_w = (inner - strip - 2 * PILL_GAP) / 3;
        for (int i = 0; i < 3; i++) {
            lv_obj_set_size(f->pill[i], pill_w, PILL_H);
            lv_obj_set_pos(f->pill[i], PILL_INSET_X + i * (pill_w + PILL_GAP), 0);
            lv_obj_set_width(f->pill_lbl[i], pill_w - 8);
        }
        lv_obj_add_flag(f->pill[3], LV_OBJ_FLAG_HIDDEN);
        char ind_txt[24];
        snprintf(ind_txt, sizeof ind_txt, "%d/%d", f->hi + 1, ui_field_total(f));
        ui_text_set(f->ind, ind_txt);
        lv_obj_remove_flag(f->ind, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(f->ind, C_TEXT_DIM, 0);
        lv_obj_set_pos(f->ind, PILL_INSET_X + 3 * (pill_w + PILL_GAP) + 2, (PILL_H - 18) / 2);
    } else {
        int pill_w = (lv_obj_get_width(f->ribbon) - 2 * PILL_INSET_X -
                      (UI_FIELD_PILLS - 1) * PILL_GAP) / UI_FIELD_PILLS;
        for (int i = 0; i < UI_FIELD_PILLS; i++) {
            lv_obj_set_size(f->pill[i], pill_w, PILL_H);
            lv_obj_set_pos(f->pill[i], PILL_INSET_X + i * (pill_w + PILL_GAP), 0);
            lv_obj_set_width(f->pill_lbl[i], pill_w - 8);
        }
        lv_obj_add_flag(f->ind, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < UI_FIELD_PILLS; i++) {
        int idx = w0 + i;
        if (ind && i >= 3) {
            continue;   /* the indicator strip occupies this slot */
        }
        if (i < cand_slots && idx < f->ncand) {
            bool exact = (f->cand[idx].flags & T9_CAND_EXACT) != 0;
            pill_apply(f, i, f->cand[idx].word, true, idx == f->hi,
                       exact ? C_TEXT : C_TEXT_DIM);
        } else if (!ind && ui_field_pill_is_add(f, i)) {
            pill_apply(f, i, ADD_LABEL, true, false, C_ACCENT);
        } else {
            pill_apply(f, i, "", false, false, C_TEXT);
        }
    }
}

static void on_line_tap(lv_event_t *e)
{
    /* A drag that started on the line is a scroll, not a tap. */
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    ui_field_t *f = (ui_field_t *)lv_event_get_user_data(e);
    if (f && f->tap_cb) {
        f->tap_cb(f, f->tap_user);
    }
}

/* Tapping a pill commits it and its space (§5.1); tapping "+ ADD" takes the
 * word over for spelling (§5.2's touch entry). */
static void on_pill_tap(lv_event_t *e)
{
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    lv_obj_t *pill = lv_event_get_current_target(e);
    ui_field_t *f = (ui_field_t *)lv_event_get_user_data(e);
    if (!f) {
        return;
    }
    int idx = -1;
    for (int i = 0; i < UI_FIELD_PILLS; i++) {
        if (f->pill[i] == pill) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return;
    }
    int w0 = (f->hi / UI_FIELD_PILLS) * UI_FIELD_PILLS;
    if (f->ncand > UI_FIELD_PILLS && w0 + UI_FIELD_PILLS > f->ncand) {
        w0 = f->ncand - UI_FIELD_PILLS;
    }
    int global = w0 + idx;
    if (ui_field_pill_is_add(f, idx)) {
        ui_field_spell_current(f);
    } else if (global < f->ncand) {
        ui_field_commit_at(f, global, true);
    }
    field_sync(f);
}

static lv_obj_t *mk_hint(lv_obj_t *parent)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_style_pad_all(lbl, 0, 0);
    lv_obj_set_pos(lbl, FIELD_PAD_X, (FIELD_BOX_H - 20) / 2);
    lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    ui_text_set(lbl, "");
    return lbl;
}

void ui_field_build(ui_field_t *f, lv_obj_t *parent, int x, int y, int w)
{
    if (!f || !parent || f->root) {
        return;
    }
    f->root = lv_obj_create(parent);
    lv_obj_remove_style_all(f->root);
    lv_obj_set_size(f->root, w, FIELD_BOX_H + FIELD_GAP_Y + PILL_H);
    lv_obj_set_pos(f->root, x, y);
    lv_obj_remove_flag(f->root, LV_OBJ_FLAG_SCROLLABLE);

    /* The text line box: where the message/query actually appears. */
    f->box = lv_obj_create(f->root);
    lv_obj_set_size(f->box, w, FIELD_BOX_H);
    lv_obj_set_pos(f->box, 0, 0);
    lv_obj_remove_flag(f->box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(f->box, 0, 0);
    lv_obj_set_style_pad_all(f->box, 0, 0);
    lv_obj_add_event_cb(f->box, on_line_tap, LV_EVENT_RELEASED, f);

    /* The hint sits in the line's own spot and never takes a tap. */
    f->hint = mk_hint(f->box);

    f->line = lv_label_create(f->box);
    lv_obj_set_style_text_font(f->line, ui_font_body_l(), 0);
    lv_obj_set_style_pad_all(f->line, 0, 0);
    lv_obj_set_pos(f->line, FIELD_PAD_X, (FIELD_BOX_H - 20) / 2);
    lv_label_set_long_mode(f->line, LV_LABEL_LONG_CLIP);
    ui_text_set(f->line, "");

    f->caret = lv_obj_create(f->box);
    lv_obj_remove_style_all(f->caret);
    lv_obj_set_size(f->caret, CARET_W, CARET_H);
    lv_obj_remove_flag(f->caret, LV_OBJ_FLAG_CLICKABLE);

    /* The candidate ribbon, pinned just under the text line (§5.1). */
    f->ribbon = lv_obj_create(f->root);
    lv_obj_remove_style_all(f->ribbon);
    lv_obj_set_size(f->ribbon, w, PILL_H);
    lv_obj_set_pos(f->ribbon, 0, FIELD_BOX_H + FIELD_GAP_Y);
    lv_obj_remove_flag(f->ribbon, LV_OBJ_FLAG_SCROLLABLE);

    int inner = w - 2 * PILL_INSET_X;
    int pill_w = (inner - (UI_FIELD_PILLS - 1) * PILL_GAP) / UI_FIELD_PILLS;
    for (int i = 0; i < UI_FIELD_PILLS; i++) {
        lv_obj_t *pill = lv_obj_create(f->ribbon);
        lv_obj_set_size(pill, pill_w, PILL_H);
        lv_obj_set_pos(pill, PILL_INSET_X + i * (pill_w + PILL_GAP), 0);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(pill, 0, 0);
        lv_obj_set_style_pad_all(pill, 0, 0);
        lv_obj_add_flag(pill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(pill, on_pill_tap, LV_EVENT_RELEASED, f);
        f->pill[i] = pill;

        lv_obj_t *lbl = lv_label_create(pill);
        lv_obj_set_style_text_font(lbl, ui_font_body_m(), 0);
        lv_obj_set_style_pad_all(lbl, 0, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, pill_w - 8);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
        ui_text_set(lbl, "");
        f->pill_lbl[i] = lbl;
    }

    f->ind = lv_label_create(f->ribbon);
    lv_obj_set_style_text_font(f->ind, ui_font_body_m(), 0);
    lv_obj_set_style_pad_all(f->ind, 0, 0);
    lv_obj_add_flag(f->ind, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(f->ind, LV_OBJ_FLAG_CLICKABLE);
    ui_text_set(f->ind, "");

    ui_field_restyle(f);
    field_sync(f);
}

int ui_field_height(const ui_field_t *f)
{
    return ui_field_ribbon_shown(f) ? FIELD_BOX_H + FIELD_GAP_Y + PILL_H
                                    : FIELD_BOX_H;
}

void ui_field_move(ui_field_t *f, int x, int y)
{
    if (f && f->root) {
        lv_obj_set_pos(f->root, x, y);
    }
}

void ui_field_refresh(ui_field_t *f)
{
    if (!f || !f->root) {
        return;
    }
    field_sync(f);
}

void ui_field_restyle(ui_field_t *f)
{
    if (!f || !f->root) {
        return;
    }
    lv_obj_set_style_bg_color(f->box, C_SURFACE, 0);
    lv_obj_set_style_bg_opa(f->box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(f->box, C_BORDER, 0);
    lv_obj_set_style_border_width(f->box, 2, 0);
    lv_obj_set_style_text_color(f->line, C_TEXT, 0);
    lv_obj_set_style_text_font(f->line, ui_font_body_l(), 0);
    lv_obj_set_style_text_color(f->hint, C_TEXT_DIM, 0);
    lv_obj_set_style_text_font(f->hint, ui_font_body_l(), 0);
    lv_obj_set_style_bg_color(f->caret, C_ACCENT, 0);
    lv_obj_set_style_bg_opa(f->caret, LV_OPA_COVER, 0);
    for (int i = 0; i < UI_FIELD_PILLS; i++) {
        lv_obj_set_style_text_font(f->pill_lbl[i], ui_font_body_m(), 0);
    }
    field_sync(f);
}

void ui_field_relayout(ui_field_t *f)
{
    if (!f || !f->root) {
        return;
    }
    field_sync(f);
}
