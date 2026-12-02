/*
 * ui_wallpaper_select.c — the wallpaper selector page (stage 3, ui-qol).
 *
 * WHAT THIS IS
 *   Settings > Display's Wallpaper row used to cycle in place. It opens this
 *   page instead: the whole HOME screen, live, with the design's name across
 *   the top and an arrow chip on each side. LEFT/RIGHT (and a tap on either
 *   arrow) step through the ring NONE -> ARABIAN NIGHTS -> ... -> BATTLESTATION
 *   -> NONE; OK persists what is on screen, BACK returns without writing.
 *
 * HOW THE PREVIEW STAYS HONEST
 *   There is no second copy of HOME's drawing code here. The overlay below is
 *   parented to ui_home_root(), and every step calls ui_home_restyle() — HOME's
 *   own appearance pass — with the candidate pinned by
 *   ui_wallpaper_set_preview(). So the preview paints the wallpaper canvas,
 *   hides/shows the motif, wears the current palette and faces, and keeps the
 *   DATE/UNREAD/BATTERY cards and the key-hint line exactly as HOME has them;
 *   the status bar and the softkey strip are the shell's furniture and stay up.
 *   The tick loop only runs while HOME is the top screen, so the preview is a
 *   still (the deterministic date-seeded frame) — named in the commit.
 *
 *   The candidate never touches the model: ui_wallpaper_set() is called once,
 *   by apply(). BACK therefore cannot persist anything, even by accident, and
 *   the NVS is not written on every arrow press.
 *
 * Owns: the overlay objects (inside HOME's root), the candidate/original ids,
 * this page's keymap. Must not touch: HOME's widgets, the navigation stack,
 * the stored setting (only apply() writes it).
 */

#include <stdint.h>

#include "lvgl.h"
#include "ui_input.h"

#include "model/settings.h"   /* model_settings()->wallpaper (read only here) */

#include "ui_home.h"
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_theme.h"
#include "ui_wallpaper.h"
#include "ui_wallpaper_select.h"
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include "ui_shell.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_GROUND   ui_color(UI_ROLE_GROUND)
#define C_BORDER   ui_color(UI_ROLE_BORDER)
#define C_TEXT     ui_color(UI_ROLE_TEXT)

static lv_obj_t *g_overlay;    /* transparent sheet inside HOME's root      */
static lv_obj_t *g_name;       /* the design's name, top centre             */
static lv_obj_t *g_arrow[2];   /* [0] LEFT · [1] RIGHT chips                */
static lv_obj_t *g_arrow_lbl[2]; /* [0] LEFT · [1] RIGHT glyphs              */

static int g_candidate = UI_WP_NONE;   /* previewed, not yet stored        */
static int g_original = UI_WP_NONE;    /* stored when the page opened      */

/* The selector's contextual keymap: the shoulder/OK trio it shares with every
 * settings page, END home as everywhere, and the d-pad's two arrows — the
 * ring's step actions go through the registry's `cycle` callback, the same
 * seam the category strips use. */
static const keymap_t km_wallpaper_select = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_APPLY,      /* OK commits; the cap reads APPLY */
    .call       = ACT_NOOP,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_NOOP,
    .down       = ACT_NOOP,
    .left       = ACT_CYCLE_CAT_PREV,
    .right      = ACT_CYCLE_CAT_NEXT,
};

/* ------------------------------------------------------------------ */
/* The overlay: name plate + two arrow chips, over HOME's own render   */
/* ------------------------------------------------------------------ */

/* One square chip with its glyph centred. The ground fill and the border make
 * it legible on every design (a bare glyph over BATTLESTATION disappears —
 * the same lesson as the HOME hint line). */
static lv_obj_t *arrow_chip(lv_obj_t *parent, bool is_right)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_size(box, UI_WPSEL_ARROW_W, UI_WPSEL_ARROW_H);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(box, C_GROUND, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, C_BORDER, 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_pos(box, is_right ? UI_PANEL_W - UI_WPSEL_INSET - UI_WPSEL_ARROW_W
                                 : UI_WPSEL_INSET,
                   UI_WPSEL_ARROW_Y);
    /* A tap on a chip is the LEFT/RIGHT key: one handler, one behaviour
     * (bound by the builder, which knows the chip's direction). */
    lv_obj_t *lbl = lv_label_create(box);
    lv_label_set_text(lbl, is_right ? I_CARET_R : I_CARET_L);
    lv_obj_set_style_text_font(lbl, ui_font_icon(), 0);
    lv_obj_set_style_text_color(lbl, C_TEXT, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(lbl);
    /* Remember the glyph: restyle re-binds it (chips are furniture, not
     * text-bearing content, but they wear faces like everything else). */
    g_arrow_lbl[is_right ? 1 : 0] = lbl;
    return box;
}

/* A tap on either chip cycles one design — the touch half of the affordance. */
static void arrow_tap_cb(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* a drag, not a tap (the same rule as every row) */
    }
    ui_wallpaper_select_cycle((int)(intptr_t)lv_event_get_user_data(e));
}

/* The name, in the HEADERS face on its own ground plate, across the top of
 * the wallpaper. It owns the full width between the panel edges (the chips
 * sit on the edges at mid-height), so the longest design name still fits;
 * the dot mode is the safety net for a very narrow panel. */
static lv_obj_t *name_plate(lv_obj_t *parent)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, ui_wallpaper_name(g_candidate));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, UI_PANEL_W - 2 * UI_WPSEL_INSET);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl, ui_font_title(), 0);
    lv_obj_set_style_text_color(lbl, C_TEXT, 0);
    lv_obj_set_style_bg_color(lbl, C_GROUND, 0);
    lv_obj_set_style_bg_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(lbl, C_BORDER, 0);
    lv_obj_set_style_border_width(lbl, 2, 0);
    lv_obj_set_style_radius(lbl, 0, 0);
    lv_obj_set_style_pad_hor(lbl, UI_WPSEL_NAME_PAD_X, 0);
    lv_obj_set_style_pad_ver(lbl, UI_WPSEL_NAME_PAD_Y, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, UI_WPSEL_OVERLAY_Y);
    return lbl;
}

/* Appearance pass: the overlay's name plate and arrow chips re-wear the
 * current palette and faces. The plate owns the only role-face binding on
 * this page (ui_font_title() on the name) — a missed re-bind is the
 * heap-use-after-free audit B1 caught: re-entering Wallpaper after a font
 * shuffle re-reads a freed face. */
static void wallpaper_restyle(void)
{
    if (!g_overlay) {
        return;
    }
    if (g_name) {
        lv_obj_set_style_text_font(g_name, ui_font_title(), 0);
        lv_obj_set_style_text_color(g_name, C_TEXT, 0);
        lv_obj_set_style_bg_color(g_name, C_GROUND, 0);
        lv_obj_set_style_border_color(g_name, C_BORDER, 0);
    }
    for (int i = 0; i < 2; i++) {
        if (!g_arrow[i]) {
            continue;
        }
        lv_obj_set_style_bg_color(g_arrow[i], C_GROUND, 0);
        lv_obj_set_style_border_color(g_arrow[i], C_BORDER, 0);
        if (g_arrow_lbl[i]) {
            lv_obj_set_style_text_font(g_arrow_lbl[i], ui_font_icon(), 0);
            lv_obj_set_style_text_color(g_arrow_lbl[i], C_TEXT, 0);
        }
    }
}

/* Re-wear the preview: pin the candidate, retitle the plate and let HOME's
 * own appearance pass paint it. No model write happens here. */
static void show_candidate(void)
{
    ui_wallpaper_set_preview(g_candidate);
    if (g_name) {
        lv_label_set_text(g_name, ui_wallpaper_name(g_candidate));
    }
    ui_home_restyle();
    /* ui_home_restyle() lifts the hint above the sheet for the preview pass;
     * while the preview owns the screen the sheet (g_overlay) must stay on
     * top — the hint is part of the HOME content it covers, not of the sheet. */
    if (g_overlay) {
        lv_obj_move_foreground(g_overlay);
    }
}

/* ------------------------------------------------------------------ */
/* Page API                                                            */
/* ------------------------------------------------------------------ */

lv_obj_t *ui_wallpaper_select_build(lv_obj_t *parent)
{
    /* The registry's root: a slot, not furniture. The preview is HOME. */
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, UI_PANEL_W, UI_CONTENT_H);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    /* Invisible furniture must not eat touch: a clickable transparent sheet
     * over the content area would be the first hit for every tap and the two
     * arrow chips would never see one. */
    lv_obj_remove_flag(root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);

    /* HOME is built before this row in the registry (it is the base of the
     * stack), so its root exists here. The overlay is its LAST child: the
     * chips and the name draw over the wallpaper and the widgets, and nothing
     * of HOME is hidden or re-parented to make the preview. */
    lv_obj_t *home = ui_home_root();
    if (home) {
        g_overlay = lv_obj_create(home);
        lv_obj_set_size(g_overlay, UI_PANEL_W, UI_CONTENT_H);
        lv_obj_set_pos(g_overlay, 0, 0);
        lv_obj_remove_flag(g_overlay, LV_OBJ_FLAG_SCROLLABLE);
        /* Not clickable itself: only the two chips are touch targets. */
        lv_obj_remove_flag(g_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(g_overlay, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(g_overlay, 0, 0);
        g_arrow[0] = arrow_chip(g_overlay, false);
        g_arrow[1] = arrow_chip(g_overlay, true);
        g_name = name_plate(g_overlay);
        for (int i = 0; i < 2; i++) {
            lv_obj_add_event_cb(g_arrow[i], arrow_tap_cb, LV_EVENT_RELEASED,
                                (void *)(intptr_t)(i == 0 ? -1 : 1));
        }
        /* No pre-built canvas: the first design preview creates it on demand
         * (and it is released again while the design is NONE). The one-time
         * attach used to run here — the m4-R3 decision dropped it, so the
         * canvas exists only while a design is previewed. */
        lv_obj_add_flag(g_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    return root;
}

const keymap_t *ui_wallpaper_select_keymap(void)
{
    return &km_wallpaper_select;
}

void ui_wallpaper_select_on_show(void)
{
    g_original = (int)model_settings()->wallpaper;
    if (!ui_wallpaper_valid(g_original)) {
        g_original = UI_WP_NONE;   /* a retired id from an old store */
    }
    g_candidate = g_original;

    if (g_overlay) {
        /* HOME's root is hidden by the shell's screen swap (the preview page
         * is not HOME's row): make it visible again — it IS the preview. */
        lv_obj_t *home = ui_home_root();
        if (home) {
            lv_obj_clear_flag(home, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_move_foreground(g_overlay);
        lv_obj_clear_flag(g_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    show_candidate();
}

void ui_wallpaper_select_on_hide(void)
{
    /* Whatever was previewed is gone: HOME wears the stored choice again
     * (the motif comes back when the choice is NONE), and no candidate frame
     * is left in the canvas for the next HOME visit to show. */
    ui_wallpaper_clear_preview();
    if (g_overlay) {
        lv_obj_add_flag(g_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    g_candidate = g_original;
    ui_home_restyle();
}

void ui_wallpaper_select_cycle(int dir)
{
    g_candidate = dir < 0 ? ui_wallpaper_prev(g_candidate)
                          : ui_wallpaper_next(g_candidate);
    show_candidate();
}

void ui_wallpaper_select_apply(void)
{
    ui_wallpaper_set(g_candidate);   /* the ONE persisted write (model + NVS) */
    ui_wallpaper_clear_preview();
    g_original = g_candidate;
}

int ui_wallpaper_select_candidate(void)
{
    return g_candidate;
}

int ui_wallpaper_select_original(void)
{
    return g_original;
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static lv_obj_t *wallpaper_build(void)
{
    return ui_wallpaper_select_build(ui_shell_content_area());
}

/* OK on the selector: persist the design on screen (the ONE write) and
 * return to Display. BACK never reaches here — it pops, and the page's
 * on_hide hands HOME its stored choice back. */
static void wallpaper_activate(void)
{
    ui_wallpaper_select_apply();
    ui_shell_go_back();
}

const ui_page_t ui_page_wallpaper = {
    .name      = "wallpaper",
    .screen    = UI_SCREEN_WALLPAPER,
    .kind      = UI_PAGE_KIND_PREVIEW,
    .backdrop  = UI_SCREEN_HOME,
    .build     = wallpaper_build,
    .keymap    = ui_wallpaper_select_keymap,
    .activate  = wallpaper_activate,
    .cycle     = ui_wallpaper_select_cycle,
    .options   = ui_opts_wallpaper,
    .on_show   = ui_wallpaper_select_on_show,
    .on_hide   = ui_wallpaper_select_on_hide,
    .restyle   = wallpaper_restyle,
};
