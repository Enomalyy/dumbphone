/*
 * ui_home.c — HOME screen (spec §2): wallpaper + honest widgets.
 *
 * HOME is its own screen, reached from LOCK and returned to by END from
 * anywhere; CENTER opens the MAIN MENU from here. It is deliberately NOT a
 * menu_t page: a flat pixel-art background motif (one dim phone glyph — no
 * photos, no gradients), one row of working widgets fed only by data the
 * shell already has (date from the status-bar clock, unread total from the
 * chat source, battery from the shell's single value — the status bar's
 * clock is not duplicated here), and a key affordance line.
 *
 * Owns: the home root object + widgets, its keymap. Exposes:
 * ui_home_build / ui_home_root / ui_home_keymap / ui_home_set_date /
 * ui_home_set_unread (ui_home.h). Must not touch: the navigation stack, the
 * status/softkey bars, any other screen.
 */

#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_wallpaper.h"
#include "ui_messaging.h"  /* ui_messaging_unread_total() */
#include "ui_shell.h"      /* ui_shell_battery_pct()      */
#include "ui_dial.h"       /* ui_dial_open()             */
#include "ui_options.h"    /* ui_opts_home()              */
#include "ui_input.h"      /* UI_LONG_PRESS_MS            */
#include "ui_pages.h"      /* ui_page_t                   */
#include "ui_theme.h"
#include "model/settings.h"   /* the flavour text (the HOME hint line) */

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_GROUND      ui_color(UI_ROLE_GROUND)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT     ui_color(UI_ROLE_ACCENT)

static lv_obj_t *g_root;
static lv_obj_t *g_date_val;    /* widget value labels (updated at runtime) */
static lv_obj_t *g_unread_val;

/* Every painted piece of HOME, so the appearance pass can restyle it. */
#define HOME_CARDS 3
static lv_obj_t *g_card[HOME_CARDS];
static lv_obj_t *g_card_lbl[HOME_CARDS];
static lv_obj_t *g_card_val[HOME_CARDS];
static int       g_card_n;
static lv_obj_t *g_motif;
static lv_obj_t *g_hint;

/* HOME's contextual keymap (spec §2/§4): CENTER opens the MAIN MENU,
 * CALL goes straight to Calls. SHOULDER-R is the back key, and HOME is the
 * bottom of the stack, so there it opens the quick-actions sheet (#42, Eli
 * 10:09: "the back key on a screen that has nothing to go back to") — the
 * legend stays BACK because that is the key; go_back() supplies the action.
 * T9 digits and the arrows are handled by HOME's raw-key hook (ui_shell.c):
 * a digit tap opens the dial (#22, 1-9), `0` opens the sheet (#42), a digit
 * hold is a shortcut, and an ASSIGNED arrow fires its shortcut (#23). */
static const keymap_t km_home = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,   /* opens the MAIN MENU (shell) */
    .call       = ACT_CALL_APP,   /* straight to Call History    */
    .end        = ACT_NOOP,       /* already home; 2nd END locks (shell state machine) */
    .t9         = { ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP },
};

/* One widget card: a flat bordered box with a small label over a value.
 * The value label is returned so the caller can update it at runtime. */
static lv_obj_t *widget_card(lv_obj_t *parent, int x, const char *label,
                             const char *value)
{
    int slot = g_card_n < HOME_CARDS ? g_card_n++ : 0;
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, UI_HOME_CARD_W, UI_HOME_WIDGET_H);
    lv_obj_set_pos(card, x, UI_HOME_WIDGET_Y);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(card, C_GROUND, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, C_BORDER, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_radius(card, 0, 0);
    g_card[slot] = card;

    lv_obj_t *lbl = lv_label_create(card);
    lv_label_set_text(lbl, label);
    lv_obj_set_style_text_font(lbl, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(lbl, C_TEXT_DIM, 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 6);
    g_card_lbl[slot] = lbl;

    lv_obj_t *val = lv_label_create(card);
    lv_label_set_text(val, value);
    lv_obj_set_style_text_font(val, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(val, C_TEXT, 0);
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(val, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(val, LV_ALIGN_TOP_MID, 0, 28);
    g_card_val[slot] = val;

    return val;
}

lv_obj_t *ui_home_build(lv_obj_t *parent)
{
    char buf[16];

    g_root = lv_obj_create(parent);
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    /* The wallpaper base is the flat panel bg — no gradient, no image.
     * When a wallpaper type is selected (#31), the canvas is attached here
     * (first child, behind the widgets) and the phone-glyph motif is hidden:
     * the motif IS the wallpaper slot. */
    lv_obj_set_style_bg_color(g_root, C_GROUND, 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    if (ui_wallpaper_get() != UI_WP_NONE) {
        ui_wallpaper_attach(g_root);
        ui_wallpaper_redraw();
    }

    /* Wallpaper motif: one dim phone glyph, centred between the widget row
     * and the hint line. A font glyph, not a picture — cheap to draw and
     * it reads as the pixel-art wallpaper of this concept. Hidden when a
     * real wallpaper is selected (#31): that canvas takes the slot. */
    bool hide_motif = (ui_wallpaper_get() != UI_WP_NONE);
    lv_obj_t *motif = lv_label_create(g_root);
    g_motif = motif;
    lv_label_set_text(motif, I_PHONE);
    lv_obj_set_style_text_font(motif, ui_font_icon(), 0);
    lv_obj_set_style_text_color(motif, C_TEXT_DIM, 0);
    lv_obj_remove_flag(motif, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(motif, LV_ALIGN_TOP_MID, 0, UI_HOME_MOTIF_Y);
    if (hide_motif) {
        lv_obj_add_flag(motif, LV_OBJ_FLAG_HIDDEN);
    }

    /* The widget row: three honest widgets. Values come from data the
     * shell already has — nothing invented, and the status bar's clock is
     * deliberately not duplicated (the date here is a DATE, not a time). */
    /* The DATE card is born with the model's answer (sentinel before the
     * first sync on a device; the frozen seed in harness runs) — the clock
     * tick keeps it live; no bogus date can flash first. */
    {
        char seed_t[16], seed_d[24];
        ui_shell_clock_seed(seed_t, sizeof seed_t, seed_d, sizeof seed_d);
        g_date_val = widget_card(g_root, UI_HOME_WIDGET_INSET, "DATE", seed_d);
    }

    snprintf(buf, sizeof buf, "%d", ui_messaging_unread_total());
    g_unread_val = widget_card(g_root,
                               UI_HOME_WIDGET_INSET + UI_HOME_CARD_W + UI_HOME_WIDGET_GAP,
                               "UNREAD", buf);

    snprintf(buf, sizeof buf, "%d%%", ui_shell_battery_pct());
    widget_card(g_root,
                UI_HOME_WIDGET_INSET + 2 * (UI_HOME_CARD_W + UI_HOME_WIDGET_GAP),
                "BATTERY", buf);

    /* Key affordance line: the user's flavour text (Settings → Display →
     * Flavour text). The default is the shipped text. */
    lv_obj_t *hint = lv_label_create(g_root);
    g_hint = hint;
    lv_label_set_text(hint, model_settings()->flavour_text);
    lv_obj_set_style_text_font(hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(hint, C_ACCENT, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(hint, LV_OBJ_FLAG_CLICKABLE);
    /* Pinned 46 px above the content area's bottom edge (identity at the
     * default panel), so hiding the softkey bar moves it down with it. */
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, UI_CONTENT_H - UI_HOME_HINT_BOTTOM);
    /* Stage 1: the hint must paint above the wallpaper canvas no matter
     * what any redraw does — keep it strictly above every sibling (the
     * canvas is pinned to index 0 in ui_wallpaper.c; the hint goes wherever
     * the bring-to-front lands, on top). */
    lv_obj_move_foreground(hint);

    return g_root;
}

/* Appearance apply pass: wallpaper, cards, labels and the value text. */
void ui_home_restyle(void)
{
    if (!g_root) {
        return;
    }
    lv_obj_set_style_bg_color(g_root, C_GROUND, 0);
    for (int i = 0; i < g_card_n; i++) {
        lv_obj_set_style_bg_color(g_card[i], C_GROUND, 0);
        lv_obj_set_style_border_color(g_card[i], C_BORDER, 0);
        lv_obj_set_style_text_color(g_card_lbl[i], C_TEXT_DIM, 0);
        lv_obj_set_style_text_color(g_card_val[i], C_TEXT, 0);
        lv_obj_set_style_text_font(g_card_val[i], ui_font_body_m(), 0);
    }
    if (g_motif) {
        lv_obj_set_style_text_color(g_motif, C_TEXT_DIM, 0);
        if (ui_wallpaper_get() != UI_WP_NONE) {
            lv_obj_add_flag(g_motif, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(g_motif, LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* The wallpaper: attach on demand, then re-draw. The build-time attach
     * only covered a choice that was already stored at boot, so selecting a
     * wallpaper in Settings (the restyle path) used to call redraw() on a
     * canvas that did not exist and the screen never changed. Going back to
     * NONE detaches, so the old frame is not left alive behind the motif. */
    if (ui_wallpaper_get() != UI_WP_NONE) {
        ui_wallpaper_attach(g_root);
        ui_wallpaper_redraw();
    } else {
        ui_wallpaper_hide();
    }
    if (g_hint) {
        lv_label_set_text(g_hint, model_settings()->flavour_text);
        lv_obj_set_style_text_color(g_hint, C_ACCENT, 0);
        lv_obj_move_foreground(g_hint);
    }
}

/* Re-layout after the softkey bar appears/disappears: the content area grew
 * or shrank by the bar's height, so the hint line follows its bottom edge. */
void ui_home_relayout(void)
{
    if (!g_root) {
        return;
    }
    lv_obj_set_size(g_root, UI_PANEL_W, UI_CONTENT_H);
    if (g_hint) {
        lv_obj_align(g_hint, LV_ALIGN_TOP_MID, 0,
                     UI_CONTENT_H - UI_HOME_HINT_BOTTOM);
    }
    /* The canvas follows the root's box (softkey bar toggles the height). */
    if (ui_wallpaper_get() != UI_WP_NONE && g_root) {
        ui_wallpaper_attach(g_root);
        ui_wallpaper_redraw();
    }
    if (g_hint) {
        lv_obj_move_foreground(g_hint);
    }
}

lv_obj_t *ui_home_root(void)
{
    return g_root;
}

lv_obj_t *ui_home_hint(void)
{
    return g_hint;
}

const keymap_t *ui_home_keymap(void)
{
    return &km_home;
}

void ui_home_set_date(const char *date)
{
    if (g_date_val && date) {
        const char * cur = lv_label_get_text(g_date_val);
        if (cur && strcmp(cur, date) == 0) {
            return;
        }
        lv_label_set_text(g_date_val, date);
    }
}

void ui_home_set_unread(int n)
{
    if (!g_unread_val) {
        return;
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n < 0 ? 0 : n);
    /* Leg 35: only re-set the label when the value actually changed —
     * lv_label_set_text reallocates its buffer every call. */
    const char * cur = lv_label_get_text(g_unread_val);
    if (cur && strcmp(cur, buf) == 0) {
        return;
    }
    lv_label_set_text(g_unread_val, buf);
}

/* ------------------------------------------------------------------ */
/* The self-contained page struct (ui_pages.h). Navigation stays the  */
/* shell's; HOME's own hooks live here.                               */
/* ------------------------------------------------------------------ */

static lv_obj_t *home_build(void)
{
    return ui_home_build(ui_shell_content_area());
}

static void home_activate(void)
{
    ui_shell_push_screen(UI_SCREEN_MENU);
}

/* HOME's key hook. Digits (#22): a TAP opens the dial screen with that
 * digit; a HOLD is the shortcut (#23), so a held digit is left to the shell
 * (which fires the assignment, if any). Arrows (#23): an ASSIGNED arrow
 * fires its shortcut on a plain press and no longer navigates — the issue's
 * settled rule; an unassigned arrow is untouched. */
static bool home_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    (void)now_ms;
    if (key >= HAL_KEY_UP && key <= HAL_KEY_RIGHT) {
        return ui_shell_fire_shortcut(key);   /* true only when one is assigned */
    }
    /* #46 (Eli, 13:11): on HOME `0` is a dial digit too — the sheet loses its
     * HOME `0` trigger. A held digit is still the shortcut (#23). */
    if (key < HAL_KEY_DIGIT_0 || key > HAL_KEY_DIGIT_9) {
        return false;
    }
    if (held_ms >= UI_LONG_PRESS_MS) {
        return false;   /* the hold belongs to the shortcut (#23) */
    }
    char d[2] = { (char)('0' + (key - HAL_KEY_DIGIT_0)), '\0' };
    ui_shell_push_screen(UI_SCREEN_DIAL);
    ui_dial_open(d);
    return true;
}

const ui_page_t ui_page_home = {
    .name    = "home",
    .screen  = UI_SCREEN_HOME,
    .kind    = UI_PAGE_KIND_APP_VIEW,
    .build   = home_build,
    .keymap  = ui_home_keymap,
    .activate = home_activate,
    .options = ui_opts_home,
    .restyle = ui_home_restyle,
    .relayout = ui_home_relayout,
    .key     = home_key,
};
