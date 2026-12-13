/*
 * ui_quick.c — the quick-actions sheet (issue #24).
 *
 * One full-panel overlay above the stable frame: a header, a brightness
 * slider, a volume slider, and a 4 x 2 tile grid whose fourth tile is the
 * real control (the ringer cycle). The other seven are the sketch's
 * placeholders — they are navigable and inert, and they say so.
 *
 * Every control has both affordances the issue asks for: the keys (d-pad
 * navigation, LEFT/RIGHT on a slider, OK on a tile, the §14.8 repeat engine
 * for the smooth speed-up) and touch (a tap or a drag on a track sets that
 * value, a tap on a tile selects and picks it).
 *
 * Colours come from the theme's ROLES only; geometry from the UI_QUICK_*
 * tokens in ui_theme.h.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "ui_input.h"

#include "hal/hal_display.h"
#include "model/settings.h"
#include "ui/ui_icons.h"
#include "ui/ui_theme.h"
#include "ui/ui_quick.h"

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

/* The two sliders, in row order. Row 0/1 are sliders; 2/3 are the tile rows. */
#define Q_SL        2
#define Q_TILES     8
#define Q_ROWS      4

/* The tile grid's content. The ringer tile (index 3) is the live one: its
 * icon and label follow the model, and OK/tap cycles it. */
typedef struct {
    const char *icon;    /* I_* glyph                             */
    const char *label;   /* one caption line, chrome_s            */
    bool        live;    /* false = a placeholder for a later leg */
} q_tile_def;
static const q_tile_def q_tile_defs[Q_TILES] = {
    { I_PLANE,   "FLIGHT",  false },
    { I_SIGNAL,  "DATA",    false },
    { I_BELL_OFF, "DND",    false },
    { NULL,      NULL,      true  },   /* SOUND — the ringer cycle */
    { I_LOCK,    "LOCK",    false },
    { I_WIFI,    "WIFI",    false },
    { I_TORCH,   "TORCH",   false },
    { I_MOON,    "SLEEP",   false },
};

static lv_obj_t *q_root;
static lv_obj_t *q_title;
static lv_obj_t *q_rule;
static lv_obj_t *q_hint;

/* Sliders: box, icon, track base, track fill, value label. */
static lv_obj_t *q_row_box[Q_SL];
static lv_obj_t *q_row_icon[Q_SL];
static lv_obj_t *q_track[Q_SL];
static lv_obj_t *q_fill[Q_SL];
static lv_obj_t *q_val[Q_SL];

/* Tiles: box, icon, caption. */
static lv_obj_t *q_tile[Q_TILES];
static lv_obj_t *q_tile_icon[Q_TILES];
static lv_obj_t *q_tile_lbl[Q_TILES];

static int  q_pct[Q_SL];        /* live slider values (0..100)   */
static int  q_trav;             /* row 0's travel (0..TRAVEL_MAX) — the bar's
                                 * edge IS the finger; the LABEL is the curve's
                                 * percent, the BAR is the travel           */
static char q_val_txt[Q_SL][8]; /* their printed form ("55%")   */
static bool q_dirty[Q_SL];      /* changed since the model's copy */
static int  q_row;              /* selected row, 0..Q_ROWS-1      */
static int  q_col;              /* selected column inside a row   */
static bool q_open;

/* ------------------------------------------------------------------ */
/* Painting                                                            */
/* ------------------------------------------------------------------ */

/* Defined below this block; forward-declared so the painting helpers can use it. */
static void set_label_if_changed(lv_obj_t *label, const char *txt);

static void paint_slider(int i)
{
    if (!q_fill[i]) {
        return;
    }
    /* The brightness bar follows the FINGER (travel), the volume bar the
     * percent: on the track the bar's edge and the finger are the same
     * point, while the label prints the curve's (logarithmic) percent. */
    lv_coord_t w = (lv_coord_t)((int)UI_QUICK_TRACK_W *
                                (i == 0 ? q_trav : q_pct[i]) /
                                (i == 0 ? MODEL_BRIGHT_TRAVEL_MAX : 100));
    lv_obj_set_width(q_fill[i], w);
    snprintf(q_val_txt[i], sizeof q_val_txt[i], "%d%%", q_pct[i]);
    set_label_if_changed(q_val[i], q_val_txt[i]);
}

static const char *sound_label(uint8_t mode)
{
    switch (mode) {
    case MODEL_SOUND_SILENT:  return "SILENT";
    case MODEL_SOUND_VIBRATE: return "VIBRATE";
    default:                  return "SOUND";
    }
}

const char *ui_quick_ringer_icon(void)
{
    switch (model_settings()->sound) {
    case MODEL_SOUND_SILENT:  return I_VOLUME_OFF;
    case MODEL_SOUND_VIBRATE: return I_PHONE_VIBR;
    default:                  return I_VOLUME;
    }
}

/* lv_label_set_text always re-copies into a fresh buffer, so painting an
 * unchanged caption would allocate on every repaint — a steady-state
 * allocation the frame-alloc gate counts as app churn. */
static void set_label_if_changed(lv_obj_t *label, const char *txt)
{
    const char *cur = lv_label_get_text(label);
    if (cur && strcmp(cur, txt) == 0) {
        return;
    }
    lv_label_set_text(label, txt);
}

/* The ringer tile's icon and caption (the only live tile). */
static void paint_ringer_tile(void)
{
    for (int t = 0; t < Q_TILES; t++) {
        if (!q_tile_defs[t].live) {
            continue;
        }
        set_label_if_changed(q_tile_icon[t], ui_quick_ringer_icon());
        set_label_if_changed(q_tile_lbl[t], sound_label(model_settings()->sound));
    }
}

/* Selection: a slider row wears the accent edge; a tile takes the highlight
 * fill like every other selected row in the UI. In SILENT the volume row is
 * drawn dim and its value says "--" (the sketch: no sound also grays the
 * volume out — there is nothing to turn up). */
static void paint_selection(void)
{
    bool slider_sel = (q_row < Q_SL);
    bool muted = (model_settings()->sound == MODEL_SOUND_SILENT);
    for (int i = 0; i < Q_SL; i++) {
        bool sel = slider_sel && q_row == i;
        bool inert = muted && i == 1;
        lv_obj_set_style_border_color(q_row_box[i],
                                      sel ? C_ACCENT_ALT : C_BORDER, 0);
        lv_obj_set_style_border_width(q_row_box[i], sel ? 2 : 1, 0);
        lv_obj_set_style_text_color(q_row_icon[i],
                                    inert ? C_TEXT_DIM :
                                    sel ? C_ACCENT : C_TEXT_DIM, 0);
        lv_obj_set_style_text_color(q_val[i],
                                    inert ? C_TEXT_DIM :
                                    sel ? C_TEXT : C_TEXT_DIM, 0);
        lv_obj_set_style_bg_color(q_fill[i], inert ? C_BORDER : C_ACCENT, 0);
        set_label_if_changed(q_val[i], inert ? "--" : q_val_txt[i]);
    }
    for (int t = 0; t < Q_TILES; t++) {
        int row = 2 + t / UI_QUICK_COLS;
        int col = t % UI_QUICK_COLS;
        bool sel = (q_row == row && q_col == col);
        lv_obj_set_style_bg_color(q_tile[t], sel ? C_HIGHLIGHT : C_SURFACE, 0);
        lv_obj_set_style_border_color(q_tile[t],
                                      sel ? C_ACCENT_ALT : C_BORDER, 0);
        lv_obj_set_style_border_width(q_tile[t], sel ? 2 : 1, 0);
        lv_obj_set_style_text_color(q_tile_icon[t],
                                    sel ? C_ON_HL : C_ACCENT, 0);
        lv_obj_set_style_text_color(q_tile_lbl[t],
                                    sel ? C_ON_HL : C_TEXT_DIM, 0);
    }
}

static void paint_all(void)
{
    for (int i = 0; i < Q_SL; i++) {
        paint_slider(i);
    }
    paint_ringer_tile();
    paint_selection();
}

/* ------------------------------------------------------------------ */
/* Value changes                                                       */
/* ------------------------------------------------------------------ */

/* Slider values land on a 5% grid: keys step one notch, a touch snaps.
 * (The BRIGHTNESS row left this grid for the travel curve — see set_bright;
 * the volume row keeps the 5 % feel.) */
static int snap5(int pct)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    return ((pct + 2) / 5) * 5;
}

static void set_slider(int i, int pct)
{
    pct = snap5(pct);
    if (pct == q_pct[i]) {
        return;
    }
    q_pct[i] = pct;
    q_dirty[i] = true;
    paint_slider(i);
}

/* The brightness row lives in TRAVEL space (model/settings.h's curve):
 * a touch or a key step yields a travel value, the curve maps it to a
 * percent, and the percent is what the label, the lamp and the model see
 * while the BAR's edge tracks the travel (the finger). The floor is 1 % —
 * the leftmost position is "dimmest", never off. */
static void commit_bright(int pct, int travel)
{
    if (pct < 1) {
        pct = 1;
    }
    if (pct > 100) {
        pct = 100;
    }
    if (travel < 0) {
        travel = 0;
    }
    if (travel > MODEL_BRIGHT_TRAVEL_MAX) {
        travel = MODEL_BRIGHT_TRAVEL_MAX;
    }
    if (pct == q_pct[0] && travel == q_trav) {
        return;
    }
    q_pct[0] = pct;
    q_trav = travel;
    q_dirty[0] = true;
    /* The lamp follows the slider live; the model is written on close. */
    (void)hal_display_set_backlight((uint8_t)pct);
    paint_slider(0);
}

/* Touch path: the finger's position inside the track IS the travel. */
static void set_bright_travel(int travel)
{
    commit_bright(model_brightness_pct(travel), travel);
}

/* Key / open path: only a percent is known, so restore the travel from the
 * curve (the track's ends are the range's ends; interior percents restore to
 * their preimage's middle). */
static void set_bright_pct(int pct)
{
    commit_bright(pct, model_brightness_travel(pct));
}

/* One level in the brightness row's step table, in the key's direction:
 * the first level strictly above/below the current percent, clamped to the
 * ends. The table is the curve sampled evenly (fine 1 % steps through the
 * low band, coarser above), so a held RIGHT climbs the dial with the same
 * feel a drag has. */
static int bright_next(int pct, int dir)
{
    if (dir > 0) {
        for (int i = 0; i < MODEL_BRIGHT_LEVELS_N; i++) {
            if (MODEL_BRIGHT_LEVELS[i] > pct) {
                return MODEL_BRIGHT_LEVELS[i];
            }
        }
        return 100;
    }
    for (int i = MODEL_BRIGHT_LEVELS_N - 1; i >= 0; i--) {
        if (MODEL_BRIGHT_LEVELS[i] < pct) {
            return MODEL_BRIGHT_LEVELS[i];
        }
    }
    return 1;
}

static void adjust_slider(int dir)
{
    if (q_row == 0) {
        set_bright_pct(bright_next(q_pct[0], dir));
    } else {
        set_slider(q_row, q_pct[q_row] + dir * 5);
    }
}

/* ------------------------------------------------------------------ */
/* Touch                                                               */
/* ------------------------------------------------------------------ */

static int pointer_x(void)
{
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return 0;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    return p.x;
}

/* A tap or a drag anywhere on a track sets that slider: the position of the
 * finger inside the track IS the value (Android's behaviour). A press that
 * lands off the track — on the sun/speaker icon or the value label — only
 * SELECTS the row: the icon is not a "zero" button, and a thumb resting on
 * the speaker must not slam the lamp to 0 %. */
static void on_track_event(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_area_t a;
    lv_obj_get_coords(q_track[i], &a);
    int x = pointer_x();
    q_row = i;
    q_col = 0;
    if (x < a.x1 - UI_QUICK_TAP_SLOP || x > a.x2 + UI_QUICK_TAP_SLOP) {
        paint_selection();
        return;
    }
    int rel = x - a.x1;
    if (rel < 0) {
        rel = 0;
    }
    if (rel > UI_QUICK_TRACK_W) {
        rel = UI_QUICK_TRACK_W;
    }
    if (i == 0) {
        /* The touch x IS a travel value: the curve decides the percent, so
         * the bottom decade of the dial gets half the track's width and the
         * granular control where the lamp's effect is greatest. The bar's
         * edge stays under the finger. */
        set_bright_travel(rel * MODEL_BRIGHT_TRAVEL_MAX / UI_QUICK_TRACK_W);
    } else {
        set_slider(i, rel * 100 / UI_QUICK_TRACK_W);
    }
    paint_selection();
}

/* Picking the ringer tile repaints both the tile and the volume row (silent
 * greys it out). */
static void after_sound_change(void)
{
    paint_ringer_tile();
    paint_selection();
}
/* A tile tap selects and picks it (the same rule as every list row: a drag
 * that started here is not a tap). */
static void on_tile_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    lv_obj_t *t = lv_event_get_target(e);
    for (int i = 0; i < Q_TILES; i++) {
        if (q_tile[i] != t) {
            continue;
        }
        q_row = 2 + i / UI_QUICK_COLS;
        q_col = i % UI_QUICK_COLS;
        break;
    }
    paint_selection();
    ui_quick_key(HAL_KEY_OK, 0, 0);   /* the pick is the same path as OK */
}

/* ------------------------------------------------------------------ */
/* Building                                                            */
/* ------------------------------------------------------------------ */

static lv_obj_t *q_label(lv_obj_t *parent, const char *text, lv_font_t *font,
                         int x, int y, int w)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(lbl, x, y);
    lv_obj_set_width(lbl, w);
    return lbl;
}

static void build_slider_row(int i, const char *icon, int y)
{
    lv_obj_t *box = lv_obj_create(q_root);
    q_row_box[i] = box;
    lv_obj_set_size(box, UI_PANEL_W - 2 * UI_QUICK_INSET, UI_QUICK_ROW_H);
    lv_obj_set_pos(box, UI_QUICK_INSET, y);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    /* The row box stays CLICKABLE: it is the touch target (see the track
     * below), so a tap anywhere on the row lands here. */
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);

    q_row_icon[i] = q_label(box, icon, ui_font_icon(), 4, 6,
                            UI_QUICK_ICON_W);
    lv_obj_set_style_text_align(q_row_icon[i], LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *track = lv_obj_create(box);
    q_track[i] = track;
    lv_obj_set_size(track, UI_QUICK_TRACK_W, UI_QUICK_TRACK_H);
    lv_obj_set_pos(track, UI_QUICK_TRACK_X - UI_QUICK_INSET, UI_QUICK_TRACK_DY);
    lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(track, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(track, 0, 0);
    lv_obj_set_style_pad_all(track, 0, 0);
    /* The whole ROW is the touch target (a finger lands on a 46 px strip, not
     * on an 8 px track); the position inside the track is the value. */
    lv_obj_add_event_cb(box, on_track_event, LV_EVENT_PRESSED,
                        (void *)(intptr_t)i);
    lv_obj_add_event_cb(box, on_track_event, LV_EVENT_PRESSING,
                        (void *)(intptr_t)i);

    lv_obj_t *fill = lv_obj_create(track);
    q_fill[i] = fill;
    lv_obj_set_size(fill, 0, UI_QUICK_TRACK_H);
    lv_obj_set_pos(fill, 0, 0);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(fill, 0, 0);
    lv_obj_set_style_border_width(fill, 0, 0);
    lv_obj_set_style_pad_all(fill, 0, 0);

    q_val[i] = q_label(box, "100%", ui_font_chrome_s(),
                       UI_QUICK_VAL_X - UI_QUICK_INSET, 14, UI_QUICK_VAL_W);
    lv_obj_set_style_text_align(q_val[i], LV_TEXT_ALIGN_RIGHT, 0);
}

static void build_tile(int t)
{
    int row = t / UI_QUICK_COLS;
    int col = t % UI_QUICK_COLS;
    int x = UI_QUICK_INSET + col * (UI_QUICK_CELL_W + UI_QUICK_CELL_GAP);
    int y = UI_QUICK_TILES_Y +
            row * (UI_QUICK_CELL_H + UI_QUICK_CELL_GAP);

    lv_obj_t *box = lv_obj_create(q_root);
    q_tile[t] = box;
    lv_obj_set_size(box, UI_QUICK_CELL_W, UI_QUICK_CELL_H);
    lv_obj_set_pos(box, x, y);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_add_event_cb(box, on_tile_tap, LV_EVENT_CLICKED, NULL);

    const char *icon = q_tile_defs[t].icon ? q_tile_defs[t].icon : I_VOLUME;
    q_tile_icon[t] = q_label(box, icon, ui_font_icon(), 0, UI_QUICK_ICON_DY,
                             UI_QUICK_CELL_W);
    lv_obj_set_style_text_align(q_tile_icon[t], LV_TEXT_ALIGN_CENTER, 0);

    const char *cap = q_tile_defs[t].label ? q_tile_defs[t].label : sound_label(0);
    q_tile_lbl[t] = q_label(box, cap, ui_font_chrome_s(), 0, UI_QUICK_LBL_DY,
                            UI_QUICK_CELL_W);
    lv_obj_set_style_text_align(q_tile_lbl[t], LV_TEXT_ALIGN_CENTER, 0);
}

void ui_quick_build(lv_obj_t *parent)
{
    q_root = lv_obj_create(parent);
    /* The whole panel: this sheet covers the status and soft-key bars too. */
    lv_obj_set_size(q_root, UI_PANEL_W, UI_PANEL_H);
    lv_obj_set_pos(q_root, 0, 0);
    lv_obj_remove_flag(q_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(q_root, 0, 0);
    lv_obj_set_style_pad_all(q_root, 0, 0);
    /* Opaque and clickable: a tap that misses a control lands here, not on
     * the screen underneath. */
    lv_obj_add_flag(q_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(q_root, LV_OBJ_FLAG_HIDDEN);

    q_title = q_label(q_root, "QUICK ACTIONS", ui_font_chrome(), 10,
                      UI_QUICK_HDR_Y, UI_PANEL_W - 20);

    q_rule = lv_obj_create(q_root);
    lv_obj_set_size(q_rule, UI_PANEL_W - 2 * UI_QUICK_INSET, UI_QUICK_RULE_H);
    lv_obj_set_pos(q_rule, UI_QUICK_INSET, UI_QUICK_RULE_Y);
    lv_obj_remove_flag(q_rule, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(q_rule, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(q_rule, 0, 0);
    lv_obj_set_style_radius(q_rule, 0, 0);
    lv_obj_set_style_pad_all(q_rule, 0, 0);

    for (int i = 0; i < Q_SL; i++) {
        build_slider_row(i, i == 0 ? I_SUN : I_VOLUME,
                         UI_QUICK_ROW_Y + i * (UI_QUICK_ROW_H + UI_QUICK_ROW_GAP));
    }
    for (int t = 0; t < Q_TILES; t++) {
        build_tile(t);
    }

    q_hint = q_label(q_root, "OK: PICK  ·  BACK: CLOSE", ui_font_chrome_s(),
                     0, UI_QUICK_HINT_Y, UI_PANEL_W);
    lv_obj_set_style_text_align(q_hint, LV_TEXT_ALIGN_CENTER, 0);

    q_row = 0;
    q_col = 0;
    ui_quick_restyle();
}

/* ------------------------------------------------------------------ */
/* Appearance                                                          */
/* ------------------------------------------------------------------ */

void ui_quick_restyle(void)
{
    if (!q_root) {
        return;
    }
    lv_obj_set_style_bg_color(q_root, C_GROUND, 0);
    lv_obj_set_style_bg_opa(q_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(q_root, 0, 0);

    lv_obj_set_style_text_color(q_title, C_TEXT, 0);
    lv_obj_set_style_text_font(q_title, ui_font_chrome(), 0);
    lv_obj_set_style_bg_color(q_rule, C_BORDER, 0);
    lv_obj_set_style_bg_opa(q_rule, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(q_hint, C_TEXT_DIM, 0);

    for (int i = 0; i < Q_SL; i++) {
        lv_obj_set_style_bg_color(q_row_box[i], C_GROUND, 0);
        lv_obj_set_style_bg_opa(q_row_box[i], LV_OPA_COVER, 0);
        lv_obj_set_style_text_font(q_row_icon[i], ui_font_icon(), 0);
        lv_obj_set_style_text_font(q_val[i], ui_font_chrome_s(), 0);
        lv_obj_set_style_bg_color(q_track[i], C_SURFACE, 0);
        lv_obj_set_style_bg_opa(q_track[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(q_fill[i], C_ACCENT, 0);
        lv_obj_set_style_bg_opa(q_fill[i], LV_OPA_COVER, 0);
    }
    for (int t = 0; t < Q_TILES; t++) {
        lv_obj_set_style_bg_opa(q_tile[t], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(q_tile[t], 0, 0);
        lv_obj_set_style_text_font(q_tile_icon[t], ui_font_icon(), 0);
        lv_obj_set_style_text_font(q_tile_lbl[t], ui_font_chrome_s(), 0);
    }
    paint_all();
}

/* ------------------------------------------------------------------ */
/* Open / close                                                        */
/* ------------------------------------------------------------------ */

bool ui_quick_is_open(void)
{
    return q_open;
}

void ui_quick_open(void)
{
    if (!q_root || q_open) {
        return;
    }
    const model_settings_t *s = model_settings();
    q_open = true;
    q_row = 0;
    q_col = 0;
    q_pct[0] = hal_display_get_backlight();
    q_pct[1] = s->volume;
    q_dirty[0] = false;
    q_dirty[1] = false;
    if (q_pct[0] < 1) {
        /* The floor: a legacy persisted 0 (the old quick panel allowed it)
         * comes up dimmest, never off. */
        q_pct[0] = 1;
    }
    if (q_pct[0] > 100) {
        q_pct[0] = 100;
    }
    q_trav = model_brightness_travel(q_pct[0]);
    if (q_pct[1] > 100) {
        q_pct[1] = 100;
    }
    lv_obj_remove_flag(q_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(q_root);
    paint_all();
}

void ui_quick_close(void)
{
    if (!q_root || !q_open) {
        return;
    }
    q_open = false;
    lv_obj_add_flag(q_root, LV_OBJ_FLAG_HIDDEN);
    /* The model is written once, here: a held arrow steps ~25 times a
     * second and every model write is a flash write. */
    if (q_dirty[0]) {
        model_settings_set_brightness_level((uint8_t)q_pct[0]);
        q_dirty[0] = false;
    }
    if (q_dirty[1]) {
        model_settings_set_volume((uint8_t)q_pct[1]);
        q_dirty[1] = false;
    }
}

/* ------------------------------------------------------------------ */
/* Keys                                                                */
/* ------------------------------------------------------------------ */

static void move_row(int dir)
{
    q_row = (q_row + dir + Q_ROWS) % Q_ROWS;
    if (q_row >= Q_SL) {
        /* Entering a tile row: land on the column the other row had, or on
         * the first column when coming from a slider. */
        q_col = (q_col < UI_QUICK_COLS) ? q_col : 0;
    } else {
        q_col = 0;
    }
    paint_selection();
}

static void move_col(int dir)
{
    q_col = (q_col + dir + UI_QUICK_COLS) % UI_QUICK_COLS;
    paint_selection();
}

/* Pick the selected tile: the ringer cycles, a placeholder does nothing —
 * it is a place for a later leg, and pretending otherwise would be a lie. */
static void pick_tile(void)
{
    int t = (q_row - 2) * UI_QUICK_COLS + q_col;
    if (t < 0 || t >= Q_TILES || !q_tile_defs[t].live) {
        return;
    }
    model_settings_cycle_sound();
    after_sound_change();
}

bool ui_quick_repeatable(hal_key_t key)
{
    if (!q_open || q_row >= Q_SL) {
        return false;
    }
    return key == HAL_KEY_LEFT || key == HAL_KEY_RIGHT;
}

bool ui_quick_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    (void)held_ms;
    (void)now_ms;
    if (!q_open) {
        return false;
    }
    switch (key) {
    case HAL_KEY_UP:         move_row(-1); break;
    case HAL_KEY_DOWN:       move_row(1);  break;
    case HAL_KEY_LEFT:
        if (q_row < Q_SL) adjust_slider(-1); else move_col(-1);
        break;
    case HAL_KEY_RIGHT:
        if (q_row < Q_SL) adjust_slider(1); else move_col(1);
        break;
    case HAL_KEY_OK:
        if (q_row >= Q_SL) pick_tile();
        break;
    case HAL_KEY_BACK:
    case HAL_KEY_END:
    case HAL_KEY_HOME:
    case HAL_KEY_DIGIT_0:
    case HAL_KEY_SHOULDER_L:
    case HAL_KEY_SHOULDER_R:
        ui_quick_close();
        break;
    default:
        break;   /* digits, CALL, power and the volume keys: not here */
    }
    return true;   /* modal: no key reaches the page underneath */
}
