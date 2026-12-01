/*
 * ui_menu.c — the generic list-page renderer behind menu_t.
 *
 * One code path renders every list-like page. The MAIN MENU is this renderer
 * with a populated category strip, laid out after the classic SMS-menu concept
 * (concept-art/03): an icon tray across the top (one icon per category, the
 * active one highlighted), a centered category title flanked by << >> chevrons
 * as the L/R cycling affordance, and a numbered item list below it with a
 * full-width highlight bar on the selected row. Plain pages are the same
 * renderer with `cats == NULL`.
 *
 * Appearance comes from the theme layer (ui_theme.h): charcoal background,
 * cyan active accent, green selected fill, thin sage card borders — flat,
 * whole-pixel, no gradients (concept-art/07 design language).
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include "ui/ui_icons.h"
#include "ui/ui_menu.h"
#include "ui/ui_pages.h"
#include "ui/ui_settings.h"
#include "ui/ui_text.h"
#include "ui/ui_theme.h"

#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the page pool lives in PSRAM on the chip */
#include "lvgl.h"

/* Geometry — every value is a design token (ui_theme.h, the ONE place to
 * change any shared measurement). These aliases keep the call sites below
 * short; they carry no numbers of their own. */
#define PANEL_W       UI_PANEL_W
#define CONTENT_H     UI_CONTENT_H
#define TRAY_Y        UI_TRAY_Y
#define TITLE_Y       UI_TITLE_Y
#define ROWS_Y        UI_ROWS_Y     /* item rows start (with a strip)     */
#define ROW_H         UI_ROW_H
#define ROW_INSET_X   UI_ROW_INSET_X
#define ROW_INSET_W   UI_ROW_INSET_W
#define LABEL_X       UI_ROW_LABEL_X
#define SUB_X         UI_ROW_SUB_X
#define SUB_W         UI_ROW_SUB_W
#define META_X        UI_ROW_META_X
#define META_W        UI_ROW_META_W
#define BADGE_X       UI_ROW_BADGE_X
#define BADGE_W       UI_ROW_BADGE_W
#define RIGHT_PAD     UI_ROW_RIGHT_PAD
#define COL_GAP       UI_ROW_COL_GAP

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_GROUND      ui_color(UI_ROLE_GROUND)
#define C_SURFACE     ui_color(UI_ROLE_SURFACE)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)
#define C_HIGHLIGHT   ui_color(UI_ROLE_HIGHLIGHT)
#define C_ACCENT_ALT  ui_color(UI_ROLE_ACCENT_ALT)
#define C_ON_HL       ui_color(UI_ROLE_ON_HIGHLIGHT)

/* Grid layout (LAYOUT_GRID): the classic 3-wide app grid, one cell per
 * item in reading order. Both layouts render the same `items` data. */
#define GRID_COLS    UI_GRID_COLS
#define GRID_CELL_W  UI_GRID_CELL_W
#define GRID_ROW_H   UI_GRID_ROW_H

#define GLYPH_CARET_R u8"\uF0DA"   /* row selection caret          */
#define GLYPH_CHEV_L  u8"\uF100"   /* << chevrons-left             */
#define GLYPH_CHEV_R  u8"\uF101"   /* >> chevrons-right            */

/* The static pool of rendered list pages — sized from the page registry
 * (ui_pages.h), not counted by hand: a page that is not in the table cannot
 * be reached, so the pool can never be under-counted (spec §16.3). Non-list
 * pages (HOME, stub, lock) don't take slots; the spare capacity is deliberate
 * headroom. Pages are built once at startup and live for the process's
 * lifetime — this is the whole app's page budget. */
#define LIST_POOL UI_PAGE_COUNT

struct ui_list_page {
    menu_t   *m;
    lv_obj_t *root;
    lv_obj_t *cells[MENU_MAX_CATS];      /* icon-tray highlight boxes  */
    lv_obj_t *cell_icon[MENU_MAX_CATS];
    lv_obj_t *title_lbl;                 /* centered category title    */
    lv_obj_t *chev_l, *chev_r;           /* << >> cycling chevrons     */
    lv_obj_t *rows_box;                  /* scrollable row area        */
    int       head_h;                    /* reserved band under the
                                          * banner (page-owned widget,
                                          * e.g. the search box, #29)  */
    ui_list_gesture_cb gesture_cb;       /* horizontal-swipe handler   */
    ui_list_cat_cb     cat_cb;           /* tray-cell tap -> setter    */
    ui_list_activate_cb activate_cb;     /* tap-activate handler       */
    /* §14.2 moving carousel: while a slide is in flight, `strip_px` is the
     * offset (px) added to every cell's base x — it jumps to two thirds of
     * one column on a category change and settles to 0 after STRIP_ANIM_MS.
     * The state itself changes at the press; this is garnish only. */
    int          strip_px;        /* current slide offset (px)      */
    uint32_t     strip_anim_start;/* lv_tick when the slide began   */
    lv_timer_t  *strip_tmr;       /* settles the slide (UI thread)  */
    lv_obj_t *rows[MENU_MAX_ITEMS];
    lv_obj_t *row_caret[MENU_MAX_ITEMS];
    lv_obj_t *row_num[MENU_MAX_ITEMS];
    lv_obj_t *row_icon[MENU_MAX_ITEMS];
    lv_obj_t *row_lbl[MENU_MAX_ITEMS];
    lv_obj_t *row_sub[MENU_MAX_ITEMS];   /* optional second line       */
    lv_obj_t *row_meta[MENU_MAX_ITEMS];  /* optional right-hand value  */
    lv_obj_t *row_badge[MENU_MAX_ITEMS]; /* optional unread badge      */
};

static DP_BIG_BSS list_page_t g_pool[LIST_POOL];
static int         g_pool_n = 0;

/* ------------------------------------------------------------------ */
/* Where the rows start: the header slot is the title's own line height, so a
 * taller HEADERS face pushes the rows down instead of clipping the banner.
 * At the shipped preference this equals UI_ROWS_Y exactly, so no frame moves
 * (Eli, 27/11). */
static int header_h(void)
{
    /* The banner sits in a slot that follows the HEADERS size: one pixel of
     * extra row space per pixel the preference is bigger than the shipped
     * size. At the default the arithmetic is exactly UI_ROWS_Y, so no frame
     * moves; at a 32 px header the rows step down by eight and the banner is
     * never clipped (Eli, 27/11). Using the preference rather than the face's
     * line height keeps it deterministic when a shot run starts with --font. */
    int px = ui_font_pref(UI_FONT_HEADER).px;
    int extra = px - UI_FONT_TITLE_PX;
    return ROWS_Y + (extra > 0 ? extra : 0);
}

/* Rows start under the banner AND under the page's reserved band. A page
 * with no band (head_h == 0) is exactly where it always was. */
static int rows_y(const list_page_t *p)
{
    return header_h() + (p ? p->head_h : 0);
}

/* Small label helpers                                                 */
/* ------------------------------------------------------------------ */

static lv_obj_t *mk_label(lv_obj_t *parent, const char *text, lv_font_t *font,
                          lv_color_t color, int x, int y, int w)
{
    lv_obj_t *lbl = lv_label_create(parent);
    /* A NULL text must clear the label: a fresh LVGL label starts with
     * LV_LABEL_DEFAULT_TEXT ("Text"), and lv_label_set_text(NULL) keeps the
     * current text — so a row without an icon would draw a wrapped "Text"
     * in its icon column (first seen on the icon-less Theme page, #11). */
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(lbl, x, y);
    lv_obj_set_width(lbl, w);
    return lbl;
}

static lv_obj_t *mk_center_label(lv_obj_t *parent, const char *text, lv_font_t *font,
                                 lv_color_t color, int y)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, y);
    return lbl;
}

static int text_px(const char *s, const lv_font_t *font);

/* Title text with the same one-line idiom as a tray cell: short names draw
 * exactly as before (auto width, no truncation); only a title wider than the
 * panel clips, with an ellipsis rather than panelling the fat middle. */
static void set_title_text(lv_obj_t *lbl, const char *text)
{
    lv_label_set_text(lbl, text);
    const lv_font_t *f_ = lv_obj_get_style_text_font(lbl, 0);
    (void)f_;
    const lv_font_t *f = lv_obj_get_style_text_font(lbl, 0);
    if (text_px(text, f) > PANEL_W - 40) {
        int line_h = (int)lv_font_get_line_height(f);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(lbl, PANEL_W - 40);
        lv_obj_set_height(lbl, line_h);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }
    /* Short name: restore the exact state mk_center_label leaves (WRAP +
     * auto width), undoing anything a previous long-name call set. */
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_remove_style(lbl, NULL, LV_STYLE_TEXT_ALIGN);
    lv_obj_remove_style(lbl, NULL, LV_STYLE_WIDTH);
    lv_obj_remove_style(lbl, NULL, LV_STYLE_HEIGHT);
}

/* A DATA-bearing one-line label: chat names, previews, contact names and
 * live values go through ui_text_set(), which also picks the base direction
 * (ui_text.h). Chrome labels keep mk_label(). */
static lv_obj_t *mk_data_line_label(lv_obj_t *parent, const char *text,
                                    lv_font_t *font, lv_color_t color,
                                    int x, int y, int w, int h)
{
    lv_obj_t *lbl = mk_label(parent, "", font, color, x, y, w);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(lbl, h);
    ui_text_set(lbl, text);
    /* An RTL base direction makes LVGL's AUTO alignment right-align the
     * paragraph, which would slide a Hebrew name out of its column and up
     * against the time. The direction still orders the runs; the column
     * grid stays left-anchored for every language. (meta overrides this
     * with RIGHT below.) */
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_LEFT, 0);
    return lbl;
}

/* The face a row's label is drawn in: its own level when it names one (the
 * Font page), otherwise the page default, TEXT. */
static lv_font_t *item_label_font(uint8_t role)
{
    switch (role) {
    case MENU_FONT_HEADER:  return ui_font_of(UI_FONT_HEADER);
    case MENU_FONT_SUBTEXT: return ui_font_of(UI_FONT_SUBTEXT);
    case MENU_FONT_TEXT:    return ui_font_of(UI_FONT_TEXT);
    default:                return ui_font_body_l();
    }
}

/* ------------------------------------------------------------------ */
/* Row column sizing — measured, not reserved                          */
/* ------------------------------------------------------------------ */

/* Pixel width of `s` drawn on ONE line in `font`. Used to give a row's
 * label exactly the space the row's other columns leave it, in those
 * columns' own fonts (so a font change in Settings re-measures too). */
static int text_px(const char *s, const lv_font_t *font)
{
    lv_point_t sz = { 0, 0 };
    lv_text_get_size(&sz, s, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return sz.x;
}

/* How much of a `row_w`-wide row the label column may use.
 *
 * Rule: a row reserves only what it actually draws. No value and no badge
 * -> the label runs to the row's right pad. A value and/or a badge -> the
 * label stops COL_GAP short of the FIRST right-hand column, positioned from
 * that column's own measured width. The value column is still right-aligned
 * on META_X + META_W for every row (values stay in one column); what stops
 * is the over-reservation: a fixed 142 px label box truncated a 15-character
 * row label ("Call Prefer...") even when the row's value sat far to the
 * right of it. The ellipsis is now only for text that genuinely does not
 * fit beside what the row draws. */
static int label_width(const menu_item_t *it, int row_w)
{
    int right = row_w - RIGHT_PAD;

    if (it->meta && it->meta[0]) {
        int mx = META_X + META_W - text_px(it->meta, ui_font_chrome_s());
        if (mx < META_X) {
            mx = META_X;   /* over-long value: stays clipped at its box   */
        }
        if (mx < right) {
            right = mx;
        }
    }
    if (it->badge > 0) {
        char b[16]; /* "[%d]" of an int can be 12 bytes */
        snprintf(b, sizeof b, "[%d]", it->badge);
        int bx = BADGE_X + BADGE_W - text_px(b, ui_font_chrome_s());
        if (bx < right) {
            right = bx;
        }
    }

    int w = right - COL_GAP - LABEL_X;
    return w > 16 ? w : 16;
}

/* ------------------------------------------------------------------ */
/* Styling — appearance resolved through the theme                     */
/* ------------------------------------------------------------------ */

/* Tray-cell tap (spec §14.1): a pressed icon selects its category through
 * the page's own setter — the same function the d-pad cycle drives. Select
 * on RELEASE only (like on_row_tap): CREATED and other non-indev events
 * must not reach it, and a drag that started on the cell is not a tap. */
static void on_cell_tap(lv_event_t *e)
{
    list_page_t *p = lv_event_get_user_data(e);
    int idx = -1;
    for (int i = 0; i < p->m->n_cats; i++) {
        if (p->cells[i] == lv_event_get_target(e)) { idx = i; break; }
    }
    if (idx < 0 || lv_indev_get_press_moved(lv_event_get_indev(e))) return;
    if (p->cat_cb) p->cat_cb(p, idx);
}

/* The ink of a glyph is not its advance box: Font Awesome's glyphs carry
 * different side bearings, and tiny_ttf reports a 28-px advance for the 22-px
 * map-pin. Centre-aligning by advance therefore leaves each icon 1-5 px off
 * its cell centre, in a different direction per glyph (issue #27). LVGL knows
 * the real answer — ofs_x + box_w is the ink, adv_w is the advance (1/16 px) —
 * so the nudge is computed from the font instead of a hand-tuned table. */
static int icon_x_nudge(lv_font_t *f, const char *glyph, int clamp)
{
    /* One codepoint: every icon in ui_icons.h is a single UTF-8 rune. */
    const unsigned char *s = (const unsigned char *)glyph;
    if (!s || !*s) {
        return 0;
    }
    uint32_t cp = s[0];
    if (cp >= 0xF0) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
             ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
    } else if (cp >= 0xE0) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) |
             (uint32_t)(s[2] & 0x3F);
    } else if (cp >= 0xC0) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
    }
    lv_font_glyph_dsc_t d;
    if (!cp || !f || !lv_font_get_glyph_dsc(f, &d, cp, 0) || d.adv_w == 0) {
        return 0;
    }
    /* LVGL 9 reports adv_w in whole pixels (a map-pin at a 22-px em comes
     * back as 28, which is why this file needs a nudge at all). */
    int adv   = (int)d.adv_w;
    int ink_c = (int)d.ofs_x + (int)d.box_w / 2;   /* ink centre from the pen */
    int nudge = adv / 2 - ink_c;                   /* + = shift right        */
    /* Per-glyph residual table (issue #27): tiny_ttf's rounded bitmap boxes
     * leave up to ~1 px that the formula above cannot see. */
    nudge += ui_icon_x_nudge(cp);
    if (nudge > clamp) nudge = clamp;
    if (nudge < -clamp) nudge = -clamp;
    return nudge;
}

/* §14.5 / #26: how wide one strip cell is, and whether the strip moves.
 *
 * These two are the whole of the strip's geometry decision, and both the
 * static tray and the moving carousel go through them — a page never picks a
 * scroller of its own. An icon tray always fits (its cells are 28 px), so it
 * keeps PANEL_W/n columns. A TEXT strip keeps its cells legible: it is never
 * squeezed below UI_STRIP_TEXT_CELL_MIN_W, and when the cells no longer fit
 * at that width the strip becomes the menu's moving carousel rather than
 * shrinking every name into a stub (stage 4a: "we have to carousel through
 * the options, via the same exact code which is running the menu carousel"). */
static int strip_cell_w(const list_page_t *p)
{
    int n = p->m->n_cats > 0 ? p->m->n_cats : 1;
    int w = PANEL_W / n;
    if (p->m->cat_style == CAT_STYLE_TEXT && w < UI_STRIP_TEXT_CELL_MIN_W) {
        w = UI_STRIP_TEXT_CELL_MIN_W;
    }
    return w;
}

static bool strip_carousel(const list_page_t *p)
{
    if (p->m->cat_style == CAT_STYLE_TEXT && p->m->n_cats > 0 &&
        PANEL_W / p->m->n_cats < UI_STRIP_TEXT_CELL_MIN_W) {
        return true;   /* the cells cannot fit legibly: cycle through them */
    }
    return ui_settings_menu_style() == MENU_STYLE_MOVING;
}

/* §14.5: size + position ONE tray cell. The highlighted cell sits slightly
 * larger than its neighbours — same centre point, bigger box, bigger icon
 * face (tokens in ui_theme.h). layout_strip() is the only caller: nothing
 * else moves a cell, so the hi sizing can never drift from the geometry. */
static void place_cell(list_page_t *p, int idx, int cx)
{
    menu_t *m = p->m;
    bool sel = (idx == m->cat_sel);
    int w = sel ? UI_TRAY_CELL_HI_W : UI_TRAY_CELL_W;
    int h = sel ? UI_TRAY_CELL_HI_H : UI_TRAY_CELL_H;
    if (m->cat_style == CAT_STYLE_TEXT) {
        /* Rectangular text cell: wider than tall, fills the column with a
         * small inset; the selected cell gets a 4 px extra height. */
        w = strip_cell_w(p) - 6;
        h = sel ? UI_TRAY_CELL_HI_H + 4 : UI_TRAY_CELL_H + 4;
    }
    lv_obj_set_size(p->cells[idx], w, h);
    /* Centred on the NORMAL cell's centre: a taller hi box grows up and
     * down equally, so its neighbours never shift. */
    int y = TRAY_Y + (UI_TRAY_CELL_H - h) / 2;
    if (y < 0) {
        y = 0;
    }
    lv_obj_set_pos(p->cells[idx], cx - w / 2, y);

    lv_obj_t *ic = p->cell_icon[idx];
    if (m->cat_style == CAT_STYLE_TEXT) {
        /* Rectangular text cell: name centred, truncated with an ellipsis.
         * The label is inset 2 px per side, height pinned to one line of the
         * face in use — taller or auto, the dots logic never fires (text fits
         * the height, so it wraps instead). */
        lv_font_t *f = ui_font_chrome_s();
        int line_h = (int)lv_font_get_line_height(f);
        lv_obj_set_width(ic, w - 4);
        lv_obj_set_height(ic, line_h);
        lv_obj_set_pos(ic, 2, (h - line_h) / 2);
        lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(ic, f, 0);
        lv_label_set_long_mode(ic, LV_LABEL_LONG_MODE_DOTS);
        return;
    }
    /* Both sizes centre the glyph in the cell the same way (issue #27). The
     * non-selected branch used to be a 20-px left-aligned label at (4, 1):
     * the box was centred but the ink inside was not, so each glyph landed
     * 1-2 px right (or 1 px left for the narrow map-pin) depending on its
     * side bearings. A full-width, centre-aligned label puts every glyph on
     * the cell's centre; the vertical position comes from the face's own
     * line height rather than a hand-picked 1. */
    if (sel) {
        /* The bigger face, centred in the bigger box. */
        lv_font_t *f = ui_font_icon_l();
        lv_obj_set_style_text_font(ic, f, 0);
        int ih = (int)lv_font_get_line_height(f);
        lv_obj_set_width(ic, w - 4);
        lv_obj_set_pos(ic, icon_x_nudge(f, lv_label_get_text(ic), w / 2),
                       ih > h ? 0 : (h - ih) / 2);
        lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
    } else {
        /* Centre-align in the cell's own width (issue #27). Measured on the
         * committed frames, centring moves every tray glyph closer to its
         * cell centre than the old 20-px left-aligned label did (phone +2.5
         * -> +2.0, map-pin -1.5 -> +0.5, gear +2.5 -> +2.0, and the vertical
         * offset -0.5 -> +0.5). What is left is the glyph's own side
         * bearings inside its advance — tiny_ttf reports a 28-px advance for
         * the 22-px map-pin — so the last 1-2 px needs a per-glyph nudge
         * table or a pre-baked icon font (#40), not another layout guess. */
        lv_font_t *f = ui_font_icon();
        lv_obj_set_style_text_font(ic, f, 0);
        int ih = (int)lv_font_get_line_height(f);
        /* Width w-4 is the cell's content box (2-px border on each side), so
         * a centred label inside it lands on the cell's centre line; x stays 0
         * because child coordinates are already relative to that content box.
         * The nudge moves the text so its INK is centred, not its advance. */
        lv_obj_set_width(ic, w - 4);
        lv_obj_set_pos(ic, icon_x_nudge(f, lv_label_get_text(ic), w / 2),
                       ih > h ? 0 : (h - ih) / 2);
        lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
    }
}

/* The ONE source of tray-cell geometry: §14.5 sizing plus the cell's x.
 * Static carousel: even columns across the width (the shipped layout).
 * Moving carousel (§14.2): the selected cell sits at panel centre with its
 * neighbours one column to each side, and every cell carries the slide's
 * current offset while it is in flight. */
static void layout_strip(list_page_t *p)
{
    menu_t *m = p->m;
    if (!m || !m->cats || m->n_cats == 0) {
        return;
    }
    int n = m->n_cats;
    int cell_w = strip_cell_w(p);
    bool moving = strip_carousel(p);
    for (int i = 0; i < n; i++) {
        int cx;
        if (moving) {
            /* Shortest signed distance from the selected category: the
             * strip wraps, so a cell two away on one side is one away on
             * the other. The selected cell lands exactly at panel centre. */
            int d = (i - m->cat_sel + n) % n;
            if (d > n / 2) {
                d -= n;
            }
            cx = PANEL_W / 2 + d * cell_w + p->strip_px;
        } else {
            cx = cell_w * i + cell_w / 2;
        }
        place_cell(p, i, cx);
    }
}

static void style_cell(list_page_t *p, int idx)
{
    menu_t *m = p->m;
    bool sel = (idx == m->cat_sel);

    /* Active category: accent border box + accent icon (picture 7). The
     * hi sizing of the active cell is layout_strip()'s job (§14.5). */
    lv_obj_set_style_border_color(p->cells[idx], sel ? C_ACCENT : C_BORDER, 0);
    lv_obj_set_style_text_color(p->cell_icon[idx], sel ? C_ACCENT : C_TEXT_DIM, 0);
    if (p->m->cat_style == CAT_STYLE_TEXT) {
        lv_label_set_long_mode(p->cell_icon[idx], LV_LABEL_LONG_MODE_DOTS);
    }
}

/* The ONE shared "paint a row" helper (declared in ui_menu.h): the base
 * look every list-style row wears — banded fill, green selection with its
 * bright edge, flat corners. The renderer and the options sidebar both go
 * through it, so the two can never drift apart. Text/icon colour is the
 * caller's business (the sidebar re-styles its own labels on selection). */
void ui_row_style(lv_obj_t *row, int idx, bool sel)
{
    /* Unselected rows read as flat cards: a GROUND/SURFACE band fill
     * (alternating) with a thin BORDER frame. Selected: HIGHLIGHT fill with
     * a 2 px ACCENT_ALT frame. */
    lv_color_t band = (idx % 2) ? C_SURFACE : C_GROUND;
    lv_obj_set_style_bg_color(row, sel ? C_HIGHLIGHT : band, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(row, sel ? C_ACCENT_ALT : C_BORDER, 0);
    lv_obj_set_style_border_width(row, sel ? 2 : 1, 0);
    lv_obj_set_style_radius(row, 0, 0);
}

static void style_row(list_page_t *p, int idx)
{
    menu_t *m = p->m;
    bool sel = (idx == m->sel);
    lv_obj_t *row = p->rows[idx];
    if (!row) {
        return;
    }

    ui_row_style(row, idx, sel);

    /* Ink follows the fill: everything drawn ON a selected row is
     * ON_HIGHLIGHT — primary text, the dim second line/meta and the accent
     * badge alike. That is what makes a selection legible in BOTH palettes
     * (black on the light theme's orange, off-white on the dark theme's
     * green); TEXT_DIM on a highlight was 2.5:1 in the dark palette. */
    lv_color_t ink     = sel ? C_ON_HL : C_TEXT;
    lv_color_t ink_dim = sel ? C_ON_HL : C_TEXT_DIM;
    lv_color_t ink_acc = sel ? C_ON_HL : C_ACCENT;

    if (p->row_lbl[idx])   lv_obj_set_style_text_color(p->row_lbl[idx], ink, 0);
    if (p->row_icon[idx])  lv_obj_set_style_text_color(p->row_icon[idx], ink, 0);
    if (p->row_num[idx])   lv_obj_set_style_text_color(p->row_num[idx], ink_dim, 0);
    if (p->row_sub[idx])   lv_obj_set_style_text_color(p->row_sub[idx], ink_dim, 0);
    if (p->row_meta[idx])  lv_obj_set_style_text_color(p->row_meta[idx], ink_dim, 0);
    if (p->row_badge[idx]) lv_obj_set_style_text_color(p->row_badge[idx], ink_acc, 0);

    lv_obj_t *caret = p->row_caret[idx];
    if (!caret) {
        return;
    }
    lv_obj_set_style_text_color(caret, ink_acc, 0);
    if (sel) {
        lv_obj_remove_flag(caret, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(caret, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ------------------------------------------------------------------ */
/* Row rebuild — recreates the item rows from the current `items`      */
/* ------------------------------------------------------------------ */

/* Tap a row: touch is the universal fallback for every key action
 * (spec §1). The page pointer rides in user_data; the index is found by
 * matching the target object against the row table (no allocation).
 *
 * Select on RELEASE, not PRESS: a drag that starts on a row and then
 * scrolls (spec §1) must not select it — during a scroll the rows move with
 * the finger, so at release the finger is often over the same row again and
 * RELEASED fires on it. press_moved distinguishes the two: it is set once
 * any indev read moves more than the 10 px scroll limit.
 *
 * A tap is a highlight AND a press (issue #13): select, then hand the page
 * to its activate callback — the shell's, which runs the same activation
 * CENTER would. The renderer does not know what activation means; and the
 * callback may rebuild or replace this page, so p and its rows are not
 * touched after it returns. */
static void on_row_tap(lv_event_t *e)
{
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* it was a drag, not a tap */
    }
    list_page_t *p = lv_event_get_user_data(e);
    lv_obj_t *t = lv_event_get_target(e);
    for (int i = 0; i < MENU_MAX_ITEMS; i++) {
        if (p->rows[i] == t) {
            ui_list_select(p, i);
            if (p->activate_cb) {
                p->activate_cb(p, i);
            }
            return;
        }
    }
}

/* Keep the selected row inside the visible part of the scrollable row area.
 * A list shorter than the screen never scrolls, so this is a no-op there. */
static void ensure_visible(list_page_t *p)
{
    menu_t *m = p ? p->m : NULL;
    if (!p || !m || m->sel >= m->n_items || !p->rows[m->sel]) {
        return;
    }
    lv_obj_scroll_to_view(p->rows[m->sel], LV_ANIM_OFF);
}

/* §14.6 — the one shared centring rule for every menu type: a content
 * block of height bh inside a cell of height ch sits at (ch - bh) / 2,
 * so label and icon are optically centred in their cell. The full-width
 * layout already embodies it (its label box spans the row height and
 * LVGL centres the text in it); the grid cells apply it directly below. */
static int cell_center_top(int ch, int bh)
{
    return (ch - bh) / 2;
}

static void rebuild_rows(list_page_t *p)
{
    menu_t *m = p->m;

    for (int i = 0; i < MENU_MAX_ITEMS; i++) {
        if (p->rows[i]) {
            lv_obj_del(p->rows[i]);   /* children (caret/num/icon/lbl) go too */
        }
        p->rows[i] = p->row_caret[i] = p->row_num[i] = NULL;
        p->row_icon[i] = p->row_lbl[i] = p->row_sub[i] = NULL;
        p->row_meta[i] = p->row_badge[i] = NULL;
    }

    /* The row arrays are MENU_MAX_ITEMS wide; a list longer than that
     * (bad data) drops its overflow rows instead of writing past them. */
    for (int i = 0; i < m->n_items && i < MENU_MAX_ITEMS; i++) {
        const menu_item_t *it = &m->items[i];
        if (!it->label) {
            continue;   /* empty slot: leave the row blank */
        }

        /* Geometry per layout: full-width rows, or one 3-wide grid cell in
         * reading order. The tap handler and selection styling below are
         * layout-agnostic — they work off p->rows[i] either way. */
        int x, y, w, h;
        if (m->layout == LAYOUT_GRID) {
            x = (i % GRID_COLS) * GRID_CELL_W + 4;
            y = (i / GRID_COLS) * GRID_ROW_H + 3;
            w = GRID_CELL_W - 8;
            h = GRID_ROW_H - 6;
        } else {
            x = ROW_INSET_X;
            y = i * ROW_H;
            w = PANEL_W - ROW_INSET_W;
            h = ROW_H - 3;
        }
        lv_obj_t *row = lv_obj_create(p->rows_box);
        p->rows[i] = row;
        lv_obj_set_size(row, w, h);
        lv_obj_set_pos(row, x, y);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        /* Select on release: drags that start on the row scroll instead
         * (spec §1) and never select it. */
        lv_obj_add_event_cb(row, on_row_tap, LV_EVENT_RELEASED, p);

        if (m->layout == LAYOUT_GRID) {
            /* Cell: icon + label as ONE block, optically centred in the
             * cell (spec §14.6, shared rule cell_center_top). The label
             * wraps to two lines when it does not fit one; the block is
             * measured from the real face line heights, so a one-line and
             * a two-line label both sit centred. No number/caret — the
             * highlight box IS the selection. */
            lv_font_t *ic_f = ui_font_icon();
            lv_font_t *lb_f = ui_font_body_m();
            int icon_h = (int)lv_font_get_line_height(ic_f);
            int line_h = (int)lv_font_get_line_height(lb_f);
            int lines = text_px(it->label, lb_f) > w - 8 ? 2 : 1;
            int block_h = icon_h + UI_CELL_ICON_GAP + lines * line_h;
            int top = cell_center_top(h, block_h);
            if (top < 0) {
                top = 0;   /* over-long label: pin to the top, clip */
            }

            lv_obj_t *ic = mk_label(row, it->icon, ic_f, C_TEXT, 0, top, w);
            lv_obj_set_height(ic, icon_h);
            lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
            p->row_icon[i] = ic;

            lv_obj_t *lb = lv_label_create(row);
            lv_obj_set_style_text_font(lb, lb_f, 0);
            lv_obj_set_style_text_color(lb, C_TEXT, 0);
            lv_obj_remove_flag(lb, LV_OBJ_FLAG_CLICKABLE);
            lv_label_set_long_mode(lb, LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_pos(lb, 4, top + icon_h + UI_CELL_ICON_GAP);
            lv_obj_set_size(lb, w - 8, lines * line_h);
            lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
            ui_text_set(lb, it->label);
            p->row_lbl[i] = lb;
        } else {
            char num[8];
            snprintf(num, sizeof num, "%d.", i + 1);
            p->row_caret[i] = mk_label(row, GLYPH_CARET_R, ui_font_icon_s(), C_ACCENT,
                                       1, 18, 12);
            p->row_num[i]   = mk_label(row, num, ui_font_body_l(), C_TEXT_DIM,
                                       8, 1, 22);
            p->row_icon[i]  = mk_label(row, it->icon, ui_font_icon(), C_TEXT,
                                       32, 6, 26);
            /* A row draws its label in its own role face when it names one
             * (the Font page: each row IS the level it sets), otherwise in
             * the page default (TEXT). The label box spans the row height so
             * a larger HEADER preview is not clipped; the text still sits at
             * the same y, and DOTS still keeps it to one line. */
            lv_font_t *lbl_font = item_label_font(it->font_role);
            /* One line, tall enough for the face in use: a bigger TEXT or a
             * HEADER-sized preview must not be clipped by the box, and the
             * shipped VT323 24 works out to the original 26 px. */
            int lbl_h = (int)lv_font_get_line_height(lbl_font) + 2;
            if (lbl_h < 26) {
                lbl_h = 26;
            }
            if (lbl_h > h - 2) {
                lbl_h = h - 2;
            }
            p->row_lbl[i]   = mk_data_line_label(row, it->label, lbl_font,
                                                 C_TEXT, LABEL_X, 1,
                                                 label_width(it, w), lbl_h);

            /* Optional row extras: second line, right-aligned meta (time),
             * unread badge. Coords match the chat-row layout (gen-08). */
            if (it->sub && it->sub[0]) {
                p->row_sub[i] = mk_data_line_label(row, it->sub, ui_font_body_m(),
                                                   C_TEXT_DIM, SUB_X, 26, SUB_W, 22);
            }
            if (it->meta && it->meta[0]) {
                /* Right-aligned value/time column, one line only. The column
                 * ends 12 px inside the row (UI_ROW_META_W): it used to run
                 * into the row border, which clipped the last glyph — every
                 * contact number lost its final digit and chat times lost the
                 * last pixel of the minutes. The explicit height below
                 * is what makes LVGL's DOTS mode one line; without it an
                 * over-long value wrapped to a second line instead. */
                lv_obj_t *t = mk_data_line_label(row, it->meta, ui_font_chrome_s(),
                                                 C_TEXT_DIM, META_X, 4, META_W, 20);
                lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_RIGHT, 0);
                p->row_meta[i] = t;
            }
            if (it->badge > 0) {
                char b[16]; /* "[%d]" of an int can be 12 bytes */
                snprintf(b, sizeof b, "[%d]", it->badge);
                lv_obj_t *bd = mk_label(row, b, ui_font_chrome_s(), C_ACCENT,
                                        BADGE_X, 4, BADGE_W);
                lv_obj_set_style_text_align(bd, LV_TEXT_ALIGN_RIGHT, 0);
                p->row_badge[i] = bd;
            }
        }
    }

    for (int i = 0; i < m->n_items; i++) {
        style_row(p, i);
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

list_page_t *ui_list_build(lv_obj_t *parent, menu_t *m)
{
    if (g_pool_n >= LIST_POOL) {
        printf("ui_menu: page pool full (LIST_POOL=%d)\n", LIST_POOL);
        return NULL;
    }
    /* The row and tray arrays below are compile-time sizes. Clamp the page's
     * counts to them here, once, so nothing downstream (rebuild_rows,
     * style_cell, ui_list_set_category) can index past an array: an
     * over-wide category strip is silent memory corruption, not a visual
     * glitch. */
    if (m->n_cats > MENU_MAX_CATS) {
        printf("ui_menu: page '%s' has %u categories > MENU_MAX_CATS (%d) — "
               "raise it in ui_menu.h\n",
               m->title ? m->title : "?", (unsigned)m->n_cats, MENU_MAX_CATS);
        m->n_cats = MENU_MAX_CATS;
    }
    if (m->n_items > MENU_MAX_ITEMS) {
        printf("ui_menu: page '%s' has %u items > MENU_MAX_ITEMS (%d) — "
               "raise it in ui_menu.h\n",
               m->title ? m->title : "?", (unsigned)m->n_items, MENU_MAX_ITEMS);
        m->n_items = MENU_MAX_ITEMS;
    }
    if (m->cat_sel >= m->n_cats) {
        m->cat_sel = 0;
    }
    if (m->sel >= m->n_items) {
        m->sel = 0;
    }
    list_page_t *p = &g_pool[g_pool_n++];
    memset(p, 0, sizeof *p);
    p->m = m;

    p->root = lv_obj_create(parent);
    lv_obj_set_size(p->root, PANEL_W, CONTENT_H);
    lv_obj_set_pos(p->root, 0, 0);
    lv_obj_remove_flag(p->root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(p->root, C_GROUND, 0);
    lv_obj_set_style_bg_opa(p->root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p->root, 0, 0);

    if (m->cats && m->n_cats > 0) {
        const int n = m->n_cats;

        /* --- icon tray: one icon per category, active highlighted ---
         * (geometry comes from layout_strip() below, §14.5/§14.2) */
        for (int i = 0; i < n; i++) {
            lv_obj_t *box = lv_obj_create(p->root);
            p->cells[i] = box;
            lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(box, on_cell_tap, LV_EVENT_RELEASED, p);
            lv_obj_set_style_bg_color(box, C_GROUND, 0);
            lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(box, 2, 0);
            lv_obj_set_style_radius(box, 0, 0);
            if (m->cat_style == CAT_STYLE_TEXT) {
                /* Rectangular text cell (issue #26): the group name, one
                 * line, truncated with an ellipsis. mk_label sets the width
                 * once; refresh zeros keep it the same. */
                lv_obj_t *lbl = lv_label_create(box);
                lv_label_set_text(lbl, m->cats[i].label ? m->cats[i].label : "");
                lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_DOTS);
                lv_obj_set_style_text_font(lbl, ui_font_chrome_s(), 0);
                lv_obj_set_style_text_color(lbl, C_TEXT_DIM, 0);
                lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
                ui_text_set(lbl, m->cats[i].label ? m->cats[i].label : "");
                p->cell_icon[i] = lbl;
            } else {
                p->cell_icon[i] = mk_label(box, m->cats[i].icon, ui_font_icon(),
                                           C_ACCENT, 4, 1, 20);
            }
        }

        /* --- centered category title flanked by << >> chevrons --- */
        p->chev_l = mk_label(p->root, GLYPH_CHEV_L, ui_font_icon_s(), C_ACCENT,
                             4, TITLE_Y + 4, 16);
        p->chev_r = mk_label(p->root, GLYPH_CHEV_R, ui_font_icon_s(), C_ACCENT,
                             PANEL_W - 20, TITLE_Y + 4, 16);
        p->title_lbl = mk_center_label(p->root, m->cats[m->cat_sel].label,
                                       ui_font_title(), C_TEXT, TITLE_Y);
        set_title_text(p->title_lbl, m->cats[m->cat_sel].label);

        /* Size + position every cell (the selected one hi-sized, §14.5),
         * then paint the accent on the active one. */
        layout_strip(p);
        for (int i = 0; i < n; i++) {
            style_cell(p, i);
        }
    } else if (m->title) {
        /* No category strip, but the page still has a name. Without it two
         * four-row settings pages are visually identical, so DISPLAY reads
         * as a second copy of SETTINGS rather than a page inside it
         * (Eli, 27/11). Same slot as a strip page's title. */
        p->title_lbl = mk_center_label(p->root, m->title, ui_font_title(),
                                       C_TEXT, TITLE_Y);
        set_title_text(p->title_lbl, m->title);
    }

    /* --- scrollable row area: long lists (e.g. the chat list) hold more
     * items than fit on screen; short lists simply never scroll. The box is
     * a native LVGL scroll target, so pointer drags (swipes) scroll it for
     * free once gestures are wired. */
    int y0 = rows_y(p);  /* strip or title: both live in the header slot */
    p->rows_box = lv_obj_create(p->root);
    lv_obj_set_size(p->rows_box, PANEL_W, CONTENT_H - y0);
    lv_obj_set_pos(p->rows_box, 0, y0);
    lv_obj_set_scrollbar_mode(p->rows_box, LV_SCROLLBAR_MODE_OFF);  /* flat */
    lv_obj_set_style_bg_opa(p->rows_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p->rows_box, 0, 0);
    /* Vertical drags scroll this box natively (LVGL scroll target). The
     * horizontal-swipe half of spec §1 is detected by the shell from the
     * HAL touch points — LVGL's own gesture never fires while a scroll
     * target is under the finger, so it is not used here. */

    rebuild_rows(p);
    return p;
}

/* §14.2: the moving carousel's slide is two frames — on a category change
 * the strip jumps to two thirds of the way (immediate feedback) and settles
 * the rest after STRIP_ANIM_MS. The state itself changed at the press; this
 * is garnish and never blocks input. */
#define STRIP_ANIM_MS 200

static int strip_step_px(int dir, int cell_w)
{
    /* Two thirds of one column, rounded to whole pixels. */
    long a = (long)dir * cell_w * 2;
    long q = a / 3;
    long r = a % 3;
    if (r < 0) {
        r += 3;
    }
    return (int)(q + (r >= 2 ? (a > 0 ? 1 : -1) : 0));
}

static void strip_settle_cb(lv_timer_t *tmr)
{
    list_page_t *p = lv_timer_get_user_data(tmr);
    if (!p->strip_px) {
        return;   /* already settled */
    }
    if (lv_tick_get() - p->strip_anim_start < STRIP_ANIM_MS) {
        return;
    }
    p->strip_px = 0;
    layout_strip(p);
    p->strip_tmr = NULL;
    lv_timer_delete(tmr);
}

void ui_list_set_category(list_page_t *p, uint8_t cat)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || !m->cats || m->n_cats == 0) {
        return;
    }
    if (cat >= m->n_cats) {
        return;
    }
    uint8_t old = m->cat_sel;
    m->cat_sel = cat;

    /* §14.2: in the moving style a category change slides the strip —
     * two frames of garnish on top of the immediate state change. The
     * direction is the shortest way round the wrap, so a jump from the
     * last category to the first slides one column, not n-1. */
    if (cat != old && strip_carousel(p)) {
        int n = m->n_cats;
        int d = (cat - old + n) % n;
        if (d > n / 2) {
            d -= n;
        }
        p->strip_px = strip_step_px(d, strip_cell_w(p));
        p->strip_anim_start = lv_tick_get();
        if (!p->strip_tmr) {
            p->strip_tmr = lv_timer_create(strip_settle_cb, 16, p);
        }
    }

    for (int i = 0; i < m->n_cats; i++) {
        style_cell(p, i);
    }
    layout_strip(p);
    if (p->title_lbl) {
        set_title_text(p->title_lbl, m->cats[cat].label);
    }
    rebuild_rows(p);
    lv_obj_scroll_to_y(p->rows_box, 0, LV_ANIM_OFF);   /* new list: top */
}

void ui_list_move_sel(list_page_t *p, int step)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || m->n_items == 0) {
        return;
    }
    int s = (int)m->sel + step;
    if (s < 0) {
        s = 0;
    }
    if (s >= m->n_items) {
        s = m->n_items - 1;
    }
    if ((uint8_t)s == m->sel) {
        return;
    }
    /* Update sel FIRST: style_row decides "selected" from m->sel, so the
     * old row must be styled after the pointer moves, or it stays green
     * and both rows end up highlighted. */
    uint8_t old_sel = m->sel;
    m->sel = (uint8_t)s;
    style_row(p, old_sel);
    style_row(p, m->sel);
    ensure_visible(p);
}

void ui_list_select(list_page_t *p, int idx)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || m->n_items == 0) {
        return;
    }
    if (idx < 0 || idx >= m->n_items) {
        return;
    }
    if ((uint8_t)idx == m->sel) {
        return;
    }
    /* Update sel FIRST: style_row decides "selected" from m->sel, so the
     * old row must be styled after the pointer moves, or it stays green
     * and both rows end up highlighted. */
    uint8_t old_sel = m->sel;
    m->sel = (uint8_t)idx;
    style_row(p, old_sel);
    style_row(p, m->sel);
    ensure_visible(p);
}

/* Re-apply palette + faces to every built page. The row objects are rebuilt
 * (rebuild_rows recreates them from the current menu_t), so they pick up new
 * colours AND a new font size for free; the page furniture is restyled here.
 * This is the renderer's half of the appearance apply pass. */
void ui_menu_restyle(void)
{
    for (int i = 0; i < g_pool_n; i++) {
        list_page_t *p = &g_pool[i];
        if (!p->root) {
            continue;
        }
        lv_obj_set_style_bg_color(p->root, C_GROUND, 0);
        /* The rows start under the banner, whose slot follows the HEADERS
         * size (rows_y): a size change must move them in the same pass, or
         * a 32 px banner overlaps them until the next relayout. */
        if (p->rows_box) {
            int y0 = rows_y(p);
            lv_obj_set_pos(p->rows_box, 0, y0);
            lv_obj_set_size(p->rows_box, PANEL_W, CONTENT_H - y0);
        }
        if (p->title_lbl) {
            /* A page whose title is data (the Font role page names its role)
             * re-reads it here; a category page's title is owned by the
             * category switch (ui_list_set_category). */
            if (p->m->n_cats == 0 && p->m->title) {
                set_title_text(p->title_lbl, p->m->title);
            }
            lv_obj_set_style_text_color(p->title_lbl, C_TEXT, 0);
            /* The banner wears the HEADERS role, so a font change has to
             * reach it too — colours alone left every page title on the face
             * it was built with (Eli, 27/11). */
            lv_obj_set_style_text_font(p->title_lbl, ui_font_title(), 0);
        }
        if (p->chev_l) {
            lv_obj_set_style_text_color(p->chev_l, C_ACCENT, 0);
        }
        if (p->chev_r) {
            lv_obj_set_style_text_color(p->chev_r, C_ACCENT, 0);
        }
        for (int c = 0; c < p->m->n_cats; c++) {
            if (!p->cells[c]) {
                continue;
            }
            lv_obj_set_style_bg_color(p->cells[c], C_GROUND, 0);
            style_cell(p, c);
        }
        rebuild_rows(p);
    }
}

/* Re-layout every built page after the content area changed height (the
 * softkey bar toggle). Row offsets are relative to the rows box, so resizing
 * the box is the whole job; the page furniture is top-anchored. */
void ui_menu_relayout(void)
{
    for (int i = 0; i < g_pool_n; i++) {
        list_page_t *p = &g_pool[i];
        if (!p->root) {
            continue;
        }
        lv_obj_set_size(p->root, PANEL_W, CONTENT_H);
        if (p->rows_box) {
            int y0 = rows_y(p);
            lv_obj_set_pos(p->rows_box, 0, y0);
            lv_obj_set_size(p->rows_box, PANEL_W, CONTENT_H - y0);
        }
    }
}

void ui_list_refresh(list_page_t *p)
{
    if (!p) {
        return;
    }
    /* A page whose title is data re-reads it here (the picker names the key
     * it is assigning, #23; the Font role page names its role). A category
     * page's banner belongs to the category switch. */
    if (p->title_lbl && p->m->n_cats == 0 && p->m->title) {
        set_title_text(p->title_lbl, p->m->title);
    }
    rebuild_rows(p);
    ensure_visible(p);
}

ui_screen_id_t ui_list_selected_target(const list_page_t *p)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || m->n_items == 0 || m->sel >= m->n_items) {
        return UI_SCREEN_NONE;
    }
    return m->items[m->sel].target;
}

const char *ui_list_selected_stub_title(const list_page_t *p)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || m->n_items == 0 || m->sel >= m->n_items) {
        return NULL;
    }
    return m->items[m->sel].stub_title ? m->items[m->sel].stub_title : NULL;
}

uint8_t ui_list_sel(const list_page_t *p) { return p ? p->m->sel : 0; }
uint8_t ui_list_cat(const list_page_t *p) { return p ? p->m->cat_sel : 0; }
lv_obj_t *ui_list_root(const list_page_t *p) { return p ? p->root : NULL; }

void ui_list_set_gesture_cb(list_page_t *p, ui_list_gesture_cb cb)
{
    if (p) {
        p->gesture_cb = cb;
    }
}

void ui_list_set_cat_cb(list_page_t *p, ui_list_cat_cb cb)
{
    if (p) {
        p->cat_cb = cb;
    }
}

ui_list_gesture_cb ui_list_page_gesture_cb(const list_page_t *p)
{
    return p ? p->gesture_cb : NULL;
}

void ui_list_set_activate_cb(list_page_t *p, ui_list_activate_cb cb)
{
    if (p) {
        p->activate_cb = cb;
    }
}

/* Issue #29: reserve a band under the banner for a page-owned widget. The
 * band is clamped so at least one row always fits; the rows box keeps its
 * scroll position (its children are positioned relative to it, so moving the
 * box moves the whole list). */
void ui_list_set_head_h(list_page_t *p, int h)
{
    if (!p || !p->root) {
        return;
    }
    int max = CONTENT_H - header_h() - ROW_H;
    if (max < 0) {
        max = 0;
    }
    if (h < 0) {
        h = 0;
    }
    if (h > max) {
        h = max;
    }
    if (p->head_h == h) {
        return;
    }
    p->head_h = h;
    if (p->rows_box) {
        int y0 = rows_y(p);
        lv_obj_set_pos(p->rows_box, 0, y0);
        lv_obj_set_size(p->rows_box, PANEL_W, CONTENT_H - y0);
    }
    ensure_visible(p);
}

int ui_list_head_y(const list_page_t *p)
{
    (void)p;   /* the band starts where the banner slot ends, for every page */
    return header_h();
}

const char *ui_list_selected_label(const list_page_t *p)
{
    menu_t *m = p ? p->m : NULL;
    if (!m || m->n_items == 0 || m->sel >= m->n_items) {
        return NULL;
    }
    return m->items[m->sel].label;
}
