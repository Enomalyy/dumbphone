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
#include <string.h>
#include <stdlib.h>

#include "ui_text.h"
#include "ui_theme.h"
#include "ui_shell.h"
#include "ui_field.h"

/* #53: the blink phase is a 500 ms toggle driven by a shell timer. In a
 * frozen (harness) run the tick never fires and the caret stays as drawn,
 * so the goldens are deterministic. */
static void field_sync(ui_field_t *f);
static bool g_force_caret_off = false;

static bool caret_visible(const ui_field_t *f, bool focused, bool hint_shown)
{
    if (!focused || hint_shown) {
        return false;
    }
    return f->caret_on && !g_force_caret_off;
}

static void caret_blink_cb(lv_timer_t *timer)
{
    ui_field_t *f = lv_timer_get_user_data(timer);
    if (!f || !f->root || !f->focused) {
        return;
    }
    if (!lv_obj_is_visible(f->root)) {
        return;   /* hidden field: no layout, no label malloc */
    }
    if (ui_shell_clock_frozen()) {
        return;   /* harness run: the caret stands still */
    }
    f->caret_on = !f->caret_on;
    /* Toggle the caret's hidden flag only — a full sync re-lays the box and
     * mallocs a label text per blink. The blink never needs that. */
    bool hint_shown = f->placeholder && f->placeholder[0] &&
                      f->text[0] == '\0' && f->word[0] == '\0';
    if (caret_visible(f, f->focused, hint_shown)) {
        lv_obj_remove_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    }
}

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
#define FIELD_BOX_H     44   /* the one-line footprint; grown boxes are
                                FIELD_BOX_H + (rows-1) * UI_FIELD_LINE_H */
#define FIELD_GAP_Y     8
#define PILL_H          44
#define PILL_INSET_X    8
#define PILL_GAP        4
#define CARET_W         2
#define CARET_H         18
#define CARET_X_GAP     2

#define ADD_LABEL       "+ ADD"

static void on_cap_tap(lv_event_t *e);
/* #48: the ribbon shows the six picker caps instead of the candidate pills. */
static void paint_picker(ui_field_t *f)
{
    int w = lv_obj_get_width(f->ribbon);
    int n = UI_FIELD_PUNCT_N;
    int inner = w - 2 * PILL_INSET_X;
    int cap_w = (inner - (n - 1) * PILL_GAP) / n;
    for (int i = 0; i < n; i++) {
        lv_obj_remove_flag(f->cap[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(f->cap[i], cap_w, PILL_H);
        lv_obj_set_pos(f->cap[i], PILL_INSET_X + i * (cap_w + PILL_GAP), 0);
        lv_obj_set_style_bg_color(f->cap[i],
                                  i == f->picker_hi ? C_HIGHLIGHT : C_SURFACE, 0);
        lv_obj_set_style_bg_opa(f->cap[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(f->cap[i],
                                      i == f->picker_hi ? C_ACCENT_ALT : C_BORDER, 0);
        lv_obj_set_style_border_width(f->cap[i], 2, 0);
        char buf[4];
        buf[0] = UI_FIELD_PUNCT[i];   /* single-byte marks today */
        buf[1] = '\0';
        ui_text_set(f->cap_lbl[i], buf);
        lv_obj_set_width(f->cap_lbl[i], cap_w - 4);
        lv_obj_center(f->cap_lbl[i]);
        lv_obj_set_style_text_color(f->cap_lbl[i],
                                    i == f->picker_hi ? C_ON_HI : C_TEXT, 0);
        lv_obj_remove_flag(f->cap_lbl[i], LV_OBJ_FLAG_HIDDEN);
    }
    /* Hide the candidate pills and the indicator strip. */
    for (int i = 0; i < UI_FIELD_PILLS; i++) {
        lv_obj_add_flag(f->pill[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_add_flag(f->ind, LV_OBJ_FLAG_HIDDEN);
}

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

/* #53: the measured width of the text up to `caret_byte` — one measurement
 * path, shared by the single-line and the multi-line cases. */
static int32_t measure_prefix_w(const char *buf, int caret_byte)
{
    size_t len = strlen(buf);
    int n = caret_byte < 0 ? 0 : (caret_byte > (int)len ? (int)len : caret_byte);
    /* never split a UTF-8 sequence */
    while (n > 0 && n < (int)len && ((unsigned char)buf[n] & 0xC0) == 0x80) {
        n--;
    }
    char prefix[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
    memcpy(prefix, buf, (size_t)n);
    prefix[n] = '\0';
    lv_point_t sz;
    lv_text_get_size(&sz, prefix, ui_font_body_l(), 0, 0, LV_COORD_MAX, 0);
    return sz.x;
}

static int field_line_h(void)
{
    lv_font_t *font = ui_font_body_l();
    int lh = font ? (int)lv_font_get_line_height(font) : 24;
    return lh > 0 ? lh : 24;
}

/* Format the displayed line by splicing `f->word` at `f->caret_idx` (#10). */
static void field_display_buf(const ui_field_t *f, char *buf, size_t cap,
                              int *out_caret)
{
    if (!cap) {
        if (out_caret) {
            *out_caret = 0;
        }
        return;
    }
    if (!f) {
        buf[0] = '\0';
        if (out_caret) {
            *out_caret = 0;
        }
        return;
    }
    int tlen = f->len;
    if (tlen < 0) {
        tlen = 0;
    }
    if (tlen > (int)sizeof f->text - 1) {
        tlen = (int)sizeof f->text - 1;
    }
    int c = f->caret_idx;
    if (c < 0) {
        c = 0;
    }
    if (c > tlen) {
        c = tlen;
    }
    while (c > 0 && c < tlen && ((unsigned char)f->text[c] & 0xC0) == 0x80) {
        c--;
    }

    size_t max = cap - 1;
    size_t pre = (size_t)c < max ? (size_t)c : max;
    memcpy(buf, f->text, pre);
    size_t pos = pre;

    size_t wlen = strlen(f->word);
    if (wlen > max - pos) {
        wlen = max - pos;
    }
    if (wlen > 0) {
        memcpy(buf + pos, f->word, wlen);
        pos += wlen;
    }
    int caret_byte = (int)pos;

    size_t tail = (size_t)(tlen - c);
    if (tail > max - pos) {
        tail = max - pos;
    }
    if (tail > 0) {
        memcpy(buf + pos, f->text + c, tail);
        pos += tail;
    }
    while (pos > 0 && pos == max && ((unsigned char)buf[pos - 1] & 0xC0) == 0xC0) {
        pos--;
    }
    buf[pos] = '\0';
    if (out_caret) {
        *out_caret = caret_byte <= (int)pos ? caret_byte : (int)pos;
    }
}

/* Compute the candidate window start `w0`, whether the n/N indicator replaces
 * slot 3 (`out_ind`), and how many candidate slots are visible (`out_slots`). */
static int ribbon_window(const ui_field_t *f, bool *out_ind, int *out_slots)
{
    int p0 = ui_field_cand_slots(f);
    bool paged = f->ncand > p0 && f->hi >= p0;
    bool ind = paged && ui_field_total(f) > UI_FIELD_PILLS;
    int slots = (ind || p0 < UI_FIELD_PILLS) ? (UI_FIELD_PILLS - 1) : UI_FIELD_PILLS;
    int w0 = 0;
    if (paged) {
        int stride = UI_FIELD_PILLS - 1;
        w0 = p0 + ((f->hi - p0) / stride) * stride;
        if (f->ncand > slots && w0 + slots > f->ncand) {
            w0 = f->ncand - slots;
        }
    }
    if (out_ind) {
        *out_ind = ind;
    }
    if (out_slots) {
        *out_slots = slots;
    }
    return w0;
}

/* Fire the height-change hook when the field's view actually grew or
 * shrank — the embedding page re-anchors (compose row, header band). */
static void field_fire_change(int old_h, ui_field_t *f)
{
    if (!f->change_cb) {
        return;
    }
    int new_h = lv_obj_get_height(f->root);
    if (new_h != old_h) {
        f->change_cb(f, f->change_user);
    }
}

static void field_sync(ui_field_t *f)
{
    if (!f->root) {
        return;
    }
    int old_h = lv_obj_get_height(f->root);

    char buf[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
    int caret_byte = 0;
    field_display_buf(f, buf, sizeof buf, &caret_byte);

    /* #48: the box grows with the text, capped at five rows — measured,
     * not estimated, so a tall line never clips. The line count is derived
     * from the measured label height, so a fresh edit never looks one row. */
    ui_field_update_rows(f);
    int inner = lv_obj_get_width(f->box) - 2 * FIELD_PAD_X;
    int lh = field_line_h();
    int rows = 1;
    int content_h = 0;
    int box_h = 0;
    if (buf[0]) {
        lv_point_t sz;
        lv_text_get_size(&sz, buf, ui_font_body_l(), 0, 0, inner, 0);
        content_h = sz.y;
        int measured_rows = (content_h > 0) ? content_h / lh : 1;
        if (measured_rows < 1) {
            measured_rows = 1;
        }
        rows = measured_rows;
        /* A one-line box keeps the pre-wrap footprint exactly; a grown
         * box fits the measured content, capped at five rows. */
        box_h = (rows < 2) ? FIELD_BOX_H : 24 + content_h;
        int cap = 24 + UI_FIELD_MAX_ROWS * lh;
        if (cap < FIELD_BOX_H) {
            cap = FIELD_BOX_H;
        }
        if (box_h > cap) {
            box_h = cap;
        }
    } else {
        box_h = FIELD_BOX_H;
    }
    if (rows < 1) {
        rows = 1;
    }
    if (box_h <= 0) {
        box_h = FIELD_BOX_H;
    }
    lv_obj_set_height(f->box, box_h);
    lv_obj_set_pos(f->line, FIELD_PAD_X, 12);
    if (rows > 1) {
        /* Grown box: measured content, fully laid out — the box is the
         * scroll clip, not the label, so the text never clips. */
        lv_obj_set_size(f->line, inner, content_h);
        lv_label_set_long_mode(f->line, LV_LABEL_LONG_WRAP);
    } else {
        /* Auto sizing keeps the one-line path byte-identical to the
         * pre-wrap layout. */
        lv_obj_set_size(f->line, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_label_set_long_mode(f->line, LV_LABEL_LONG_CLIP);
    }
    lv_obj_set_height(f->root, 0);   /* recomputed below */

    /* #48: scrollable once the content can outgrow the box. */
    if (rows > 1 && (24 + content_h) > box_h) {
        lv_obj_add_flag(f->box, LV_OBJ_FLAG_SCROLLABLE);
    } else {
        lv_obj_remove_flag(f->box, LV_OBJ_FLAG_SCROLLABLE);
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
    if (caret_visible(f, f->focused, hint_shown)) {
        lv_obj_remove_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->caret, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_height(f->root, ui_field_height(f));
    lv_obj_set_pos(f->ribbon, 0, box_h + FIELD_GAP_Y);
    if (ui_field_ribbon_shown(f)) {
        lv_obj_remove_flag(f->ribbon, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->ribbon, LV_OBJ_FLAG_HIDDEN);
    }

    /* The text line: committed text with any composing word spliced at the
     * caret, and the caret sitting immediately after the composition. */
    ui_text_set(f->line, buf);
    lv_obj_update_layout(f->line);

    if (hint_shown) {
        ui_text_set(f->hint, f->placeholder);
        lv_obj_remove_flag(f->hint, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(f->hint, LV_OBJ_FLAG_HIDDEN);
    }

    /* The caret (#55): LVGL's own answer for where the caret is — exact
     * x/y with wrap, kerning and bidi handled, no character-count walk.
     * The single-line LTR path keeps its measured-prefix walk (it matches
     * the pre-wrap goldens byte-for-byte). */
    bool rtl = ui_text_base_dir(buf) == LV_BASE_DIR_RTL;
    int line_h = (rows > 0 && content_h > 0) ? content_h / rows : lh;
    int caret_top = 0;
    if (rows == 1 && !rtl) {
        /* One line, no wrap: the caret sits just right of the prefix. */
        int prefix_w = measure_prefix_w(buf, caret_byte);
        lv_obj_set_pos(f->caret, FIELD_PAD_X + prefix_w + CARET_X_GAP,
                       (FIELD_BOX_H - CARET_H) / 2);
    } else {
        /* byte index -> codepoint index (UTF-8 safe) */
        uint32_t char_id = 0;
        for (int b = 0; b < caret_byte && b < (int)strlen(buf); b++) {
            if (((unsigned char)buf[b] & 0xC0) != 0x80) {
                char_id++;
            }
        }
        lv_point_t pos = {0, 0};
        lv_label_get_letter_pos(f->line, char_id, &pos);
        int caret_y = 12 + pos.y + (line_h - CARET_H) / 2;
        lv_obj_set_pos(f->caret, FIELD_PAD_X + pos.x + CARET_X_GAP, caret_y);
        caret_top = 12 + pos.y;
    }

    /* Keep the caret inside the visible part of a capped box. */
    if (rows > 1 && (24 + content_h) > box_h) {
        int content_full = 24 + content_h;
        int view_h = box_h;
        int target = caret_top - view_h + line_h + 12;
        if (target < 0) {
            target = 0;
        }
        int max_target = content_full - view_h;
        if (max_target < 0) {
            max_target = 0;
        }
        if (target > max_target) {
            target = max_target;
        }
        lv_obj_scroll_to(f->box, 0, target, 0);
    }

    /* The ribbon: when the punctuation picker is open, the caps replace
     * the candidate pills. */
    if (f->picker) {
        paint_picker(f);
        lv_obj_set_height(f->root, ui_field_height(f));
        field_fire_change(old_h, f);
        return;
    }

    /* Caps hidden (picker closed). */
    for (int i = 0; i < UI_FIELD_PUNCT_N; i++) {
        lv_obj_add_flag(f->cap[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(f->cap_lbl[i], LV_OBJ_FLAG_HIDDEN);
    }
    /* The ribbon: a window of visible candidate slots containing the
     * highlight. When the set spills past page 0, the ribbon drops the 4th
     * pill to a tiny "n/N" strip so the user can see where they are (#44). */
    bool ind = false;
    int slots = 0;
    int w0 = ribbon_window(f, &ind, &slots);
    if (ind) {
        /* 3 pills + an indicator strip on the right. */
        int inner_r = lv_obj_get_width(f->ribbon) - 2 * PILL_INSET_X;
        int strip = 40;
        int pill_w = (inner_r - strip - 2 * PILL_GAP) / 3;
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
        if (i < slots && idx < f->ncand) {
            bool exact = (f->cand[idx].flags & T9_CAND_EXACT) != 0;
            pill_apply(f, i, f->cand[idx].word, true, idx == f->hi,
                       exact ? C_TEXT : C_TEXT_DIM);
        } else if (!ind && ui_field_pill_is_add(f, i)) {
            pill_apply(f, i, ADD_LABEL, true, false, C_ACCENT);
        } else {
            pill_apply(f, i, "", false, false, C_TEXT);
        }
    }

    field_fire_change(old_h, f);
}

static void on_line_tap(lv_event_t *e)
{
    /* A drag that started on the line is a scroll, not a tap. */
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    ui_field_t *f = (ui_field_t *)lv_event_get_user_data(e);
    if (!f) {
        return;
    }
    /* #55: tap-to-place-caret via LVGL's own inverse mapping — exact
     * codepoint for the finger's x/y, wrap, kerning and scroll included. */
    lv_indev_t *indev = lv_event_get_indev(e);
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t local;
    lv_obj_get_coords(f->box, &local);
    /* The label lives at (FIELD_PAD_X, 12) inside the box and scrolls with
     * it; the tap point must be in the label's own space. */
    lv_point_t lp = {p.x - local.x1 - FIELD_PAD_X,
                     p.y - local.y1 - 12 + lv_obj_get_scroll_y(f->box)};

    char buf[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
    field_display_buf(f, buf, sizeof buf, NULL);
    size_t len = strlen(buf);
    bool rtl = ui_text_base_dir(buf) == LV_BASE_DIR_RTL;

    uint32_t char_id = lv_label_get_letter_on(f->line, &lp, rtl);
    if (len == 0) {
        ui_field_set_caret(f, 0);
    } else {
        /* codepoint -> byte (never split a UTF-8 sequence). The byte is
         * into the display line — the committed text with the pending word
         * spliced at its anchor — which is exactly the content after the
         * pending word is committed, so it is also the byte the caret
         * should land on. */
        uint32_t seen = 0;
        int byte = 0;
        while (seen < char_id && byte < (int)len) {
            int k = 1;
            while (byte + k < (int)len && ((unsigned char)buf[byte + k] & 0xC0) == 0x80) {
                k++;
            }
            byte += k;
            seen++;
        }
        if (byte > (int)len) {
            byte = (int)len;
        }
        /* Touching the line ends the composition: the pending word is
         * committed at its anchor, and the caret lands where the finger
         * asked — never mid-text at a stale caret. */
        ui_field_place_caret(f, byte);
    }
    field_sync(f);
    if (f->tap_cb) {
        f->tap_cb(f, f->tap_user);
    }
}
/* Tapping a pill commits it and its space (§5.1); tapping "+ ADD" takes the
 * word over for spelling (§5.2's touch entry). */
/* #48: tapping a picker cap inserts that mark in place. */
static void on_cap_tap(lv_event_t *e)
{
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    lv_obj_t *cap = lv_event_get_current_target(e);
    ui_field_t *f = (ui_field_t *)lv_event_get_user_data(e);
    if (!f) {
        return;
    }
    for (int i = 0; i < UI_FIELD_PUNCT_N; i++) {
        if (f->cap[i] == cap) {
            ui_field_picker_tap(f, i);
            field_sync(f);
            if (f->tap_cb) {
                f->tap_cb(f, f->tap_user);
            }
            return;
        }
    }
}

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
    bool ind = false;
    int slots = 0;
    int w0 = ribbon_window(f, &ind, &slots);
    if (ind && idx >= 3) {
        return;
    }
    int global = w0 + idx;
    if (!ind && ui_field_pill_is_add(f, idx)) {
        ui_field_spell_current(f);
    } else if (idx < slots && global < f->ncand) {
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

    /* The picker caps (#48): six tappable punctuation caps across the
     * ribbon rect, built hidden. */
    for (int i = 0; i < UI_FIELD_PUNCT_N; i++) {
        lv_obj_t *cap = lv_obj_create(f->ribbon);
        lv_obj_set_style_radius(cap, 0, 0);
        lv_obj_set_style_pad_all(cap, 0, 0);
        lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(cap, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(cap, on_cap_tap, LV_EVENT_RELEASED, f);
        f->cap[i] = cap;

        lv_obj_t *cl = lv_label_create(cap);
        lv_obj_set_style_text_font(cl, ui_font_body_m(), 0);
        lv_obj_set_style_pad_all(cl, 0, 0);
        lv_label_set_long_mode(cl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(cl, LV_OBJ_FLAG_CLICKABLE);
        ui_text_set(cl, " ");
        f->cap_lbl[i] = cl;
    }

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

    /* #53: the blink timer. The callback is a no-op in frozen (harness)
     * runs, so goldens stay deterministic. */
    if (!f->blink_timer) {
        f->blink_timer = lv_timer_create(caret_blink_cb, 500, f);
    }

    field_sync(f);
}

/* #48: the grown box height is measured, not estimated — the text may wrap
 * taller or narrower than the coarse char-count estimate. Capped to five
 * rows; the view never exceeds that. The single-line and compact footprints
 * stay byte-identical to the pre-wrap build. */
static int field_box_height(const ui_field_t *f)
{
    if (!f || !f->root) {
        return FIELD_BOX_H;
    }
    char buf[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
    field_display_buf(f, buf, sizeof buf, NULL);
    if (!buf[0]) {
        return FIELD_BOX_H;
    }
    int max_w = lv_obj_get_width(f->root) - 2 * FIELD_PAD_X;
    if (max_w < 1) {
        max_w = 1;
    }
    int lh = field_line_h();
    lv_point_t sz = {0, 0};
    lv_text_get_size(&sz, buf, ui_font_body_l(), 0, 0, max_w, 0);
    int content_h = sz.y;
    int rows = (content_h > 0) ? content_h / lh : 1;
    if (rows < 1) {
        rows = 1;
    }
    /* A one-line box keeps the pre-wrap footprint exactly; a grown box
     * fits the actual wrapped content (capped at five rows). */
    int box = (rows < 2) ? FIELD_BOX_H : 24 + content_h;
    int cap = 24 + UI_FIELD_MAX_ROWS * lh;
    if (cap < FIELD_BOX_H) {
        cap = FIELD_BOX_H;
    }
    if (box > cap) {
        box = cap;
    }
    if (box < FIELD_BOX_H) {
        box = FIELD_BOX_H;
    }
    return box;
}

int ui_field_height(const ui_field_t *f)
{
    if (!f) {
        return FIELD_BOX_H;
    }
    /* The view measures the box; keep the estimate fresh first. A const
     * view pointer is logically read-only, but ui_field_update_rows only
     * rewrites the derived row count, which is harmless to refresh here. */
    ui_field_update_rows((ui_field_t *)f);
    int box = field_box_height(f);
    return ui_field_ribbon_shown(f) ? box + FIELD_GAP_Y + PILL_H : box;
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
    /* Audit B2: the picker caps and the page indicator strip also bind the
       SUBTEXT face — re-bind them too, or the picker/ind reads a freed face
       after the role is cycled past the LRU. */
    for (int i = 0; i < UI_FIELD_PUNCT_N; i++) {
        if (f->cap_lbl[i]) {
            lv_obj_set_style_text_font(f->cap_lbl[i], ui_font_body_m(), 0);
        }
    }
    if (f->ind) {
        lv_obj_set_style_text_font(f->ind, ui_font_body_m(), 0);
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

void ui_field_force_caret_off(bool on)
{
    g_force_caret_off = on;
}
