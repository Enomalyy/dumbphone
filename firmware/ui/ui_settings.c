/*
 * ui_settings.c — the settings state and its Display/Font pages, as
 * canonical menu_t pages with working values.
 *
 * The settings list itself is the main menu's SETTINGS category (spec
 * §14.13 — there is no settings-tree page): its rows carry their real
 * targets, and Call Preference toggles in place through ui_settings_
 * activate(). This module owns the two pages that category reaches:
 *
 *   DISPLAY    Theme              -> the Theme submenu (named palettes)
 *              Font               -> HEADERS / TEXT / SUBTEXT
 *              Menu Style         CAROUSEL | GRID | MOVING
 *              Softkey bar        SHOWN | HIDDEN
 *              Brightness         100 | 75 | 50 | 25 % (issue #21)
 *
 *   THEME      one row per palette, its name; the active one shows ACTIVE
 *              in its value column — CENTER applies it (spec §14.11)
 *
 *   FONT       Headers · Text · Subtext — each row drawn in its own level;
 *              CENTER opens that role's page
 *
 *   FONT/role  Face | Size — two INDEPENDENT rings (issue #16): CENTER on
 *              Face advances the face and keeps the size, and vice versa
 *
 * Pages are data (spec §4): each page is one menu_t, and every row's value
 * lives in its `meta` field, which the generic renderer (ui_menu.c) draws
 * right-aligned. CENTER on a value row applies it and repoints `meta` at the
 * new string; the shell then
 *
 *   - refreshes the page (ui_list_refresh), and
 *   - runs the EFFECT the change asked for: a theme switch, a font reload +
 *     restyle, a re-layout for the softkey bar.
 *
 * That split is deliberate: this file owns SETTINGS STATE (what the user
 * picked), the shell owns the LVGL objects and the appearance passes. The
 * settings module therefore has no LVGL dependency at all.
 *
 * This module is a READER + WRITER for the settings state: every value lives
 * in the model layer (model/settings.c, spec §16.4), which persists it
 * through hal_storage.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdio.h>

#include "hal/hal_display.h"      /* the lamp: backlight set/read */
#include "hal/hal_input.h"        /* the stroke: HAL_KEY_LEFT/RIGHT */
#include "model/clock.h"
#include "model/settings.h"
#include "ui/ui_settings.h"
#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"
#include "ui/ui_theme.h"
#include "ui/ui_wallpaper.h"
#include "ui/ui_menu.h"
#include "ui/ui_pages.h"
#include "ui/ui_shell.h"
#include "ui/ui_options.h"
#include "ui/ui_mainmenu.h"   /* ui_mainmenu_sync_layout — the menu view */
#include "ui/ui_home.h"       /* ui_home_restyle — the wallpaper canvas */

/* Display strings. Row metas must fit the measured value column; the face
 * names are short on purpose (see ui_face_short) because "SILKSCREEN 24"
 * does not fit 104 px and truncating it would defeat the point. */
/* One cycling control (spec §14.3): Grid → Carousel → Moving carousel.
 * The ring is the same in any order; values follow the enum. */
static const char *const g_menu_style_vals[] = { "CAROUSEL", "GRID", "MOVING" };
static const char *const g_call_pref_vals[]  = { "WHATSAPP", "STANDARD" };

/* The live values live in the model layer (spec §16.4); this page reads
 * them through model_settings() and writes through its mutators. */

/* This page's contextual keymap: back with shoulder-R, home with END,
 * up/down moves the selection, CENTER toggles the selected setting.
 * LEFT/RIGHT are not keymap actions: on value rows they are row strokes,
 * consumed by the page's key hook (spec §14.14) before the keymap is
 * consulted. */
static const keymap_t km_settings = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

/* ------------------------------------------------------------------ */
/* Display page                                                        */
/* ------------------------------------------------------------------ */

static menu_item_t g_disp_items[N_DISPLAY_SETTINGS] = {
    /* Icons say what the row is, or there is none: theme = dark/light
     * contrast, font = a face, menu style = the grid view, and the bar is
     * its own shape — no glyph pretends to summarise it. */
    { .label = "Theme",       .icon = I_ADJUST,  .target = UI_SCREEN_THEME },
    { .label = "Font",        .icon = I_FONT,    .target = UI_SCREEN_FONT },
    { .label = "Menu Style",  .icon = I_TH,      .target = UI_SCREEN_NONE },
    { .label = "Softkey bar", .icon = "",        .target = UI_SCREEN_NONE },
    /* Brightness drives the lamp, not the pixels (issue #21), so its value
     * column is the duty the HAL reports. No glyph yet: the icon set has none
     * that reads as a lamp and #40 re-cuts the font anyway. */
    { .label = "Brightness",  .icon = "",        .target = UI_SCREEN_NONE },
    /* Timezone: the region ring (model/clock.h). Same stroked-row conventions
     * as Brightness (§14.14): LEFT/RIGHT cycle the region list, each stroke
     * applies the TZ immediately and the write is debounced; OK/tap is a
     * no-op. The value column carries the region's display name — the live
     * local time is already on every page in the status bar's clock. */
    { .label = "Timezone",    .icon = "",        .target = UI_SCREEN_NONE },
    /* Wallpaper opens the selector page (stage 3 of the ui-qol relay): the
     * whole HOME screen with that design on it, the name and two arrows over
     * it. OK there persists; BACK returns unchanged. The value column still
     * shows the STORED design — the meta re-reads on every show. */
    { .label = "Wallpaper",   .icon = "",        .target = UI_SCREEN_WALLPAPER },
    /* Animation toggles on/off (#31): off = the deterministic date-seeded
     * still, no tick loop at all. */
    { .label = "Animation",   .icon = "",        .target = UI_SCREEN_NONE },
    /* The flavour text: the HOME key-affordance line. Navigates to the
     * flavour editor (ui_flavourtext.c) — it does not cycle on a row, like
     * Theme/Font. The value column shows the current line. */
    { .label = "Flavour text", .icon = "",       .target = UI_SCREEN_FLAVOUR_TEXT },
};

static menu_t g_display_page = {
    .title   = "DISPLAY",
    .items   = g_disp_items,
    .n_items = N_DISPLAY_SETTINGS,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_settings,
};

static const char *const g_softkey_vals[] = { "SHOWN", "HIDDEN" };

/* "100 %", the Brightness row's value text. One buffer: the renderer keeps
 * the pointer, so the string must outlive the call. */
static char g_brightness_meta[8];

/* ------------------------------------------------------------------ */
/* Theme page — one row per named palette (spec §14.11)                */
/* ------------------------------------------------------------------ */

/* The rows ARE the palettes: label = the theme's name, value column =
 * ACTIVE on the current one. CENTER applies the row's theme immediately
 * (no confirm — §14.11); ui_theme_set() runs the shell's apply pass, so
 * the whole UI repaints before the rows refresh with the marker moved. */
static menu_item_t g_theme_items[UI_THEME_COUNT];

static menu_t g_theme_page = {
    .title   = "THEME",
    .items   = g_theme_items,
    .n_items = UI_THEME_COUNT,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_settings,
};

static void refresh_theme_meta(void)
{
    ui_theme_id_t cur = ui_theme_get();
    for (int i = 0; i < UI_THEME_COUNT; i++) {
                g_theme_items[i].label = ui_theme_name((ui_theme_id_t)i);
        g_theme_items[i].meta  = ((int)i == (int)cur) ? "ACTIVE" : NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Font pages — the three roles (spec §14.12, issue #16)               */
/* ------------------------------------------------------------------ */

/* The FONT page lists the three roles. Each row's LABEL is drawn in the
 * level it names, at the level's current face and size — so the page is its
 * own preview: change Headers and the word "Headers" changes with every
 * title in the UI. CENTER on a row opens that role's page (Face · Size). */
static menu_item_t g_font_items[UI_FONT_ROLE_COUNT] = {
    { .label = "Headers", .icon = I_HEADING,   .target = UI_SCREEN_FONT_DETAIL,
      .font_role = MENU_FONT_HEADER },
    { .label = "Text",    .icon = I_FONT,      .target = UI_SCREEN_FONT_DETAIL,
      .font_role = MENU_FONT_TEXT },
    { .label = "Subtext", .icon = I_PARAGRAPH, .target = UI_SCREEN_FONT_DETAIL,
      .font_role = MENU_FONT_SUBTEXT },
};

static menu_t g_font_page = {
    .title   = "FONT",
    .items   = g_font_items,
    .n_items = UI_FONT_ROLE_COUNT,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_settings,
};

/* The ROLE page: two rows, Face and Size, independent (issue #16). It is one
 * page whose contents follow the role the Font page selected — the labels
 * are the two words, drawn in the role's own level, so even a 32 px header
 * face has room. */
static uint8_t g_font_role_sel;          /* ui_font_role_t, 0 until opened */

static menu_item_t g_font_role_items[2] = {
    { .label = "Face", .icon = I_FONT,    .target = UI_SCREEN_NONE },
    { .label = "Size", .icon = I_HEADING, .target = UI_SCREEN_NONE },
};

static menu_t g_font_role_page = {
    .title   = "FONT",
    .items   = g_font_role_items,
    .n_items = 2,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_settings,
};

static const char *const g_font_role_cap[UI_FONT_ROLE_COUNT] = {
    "HEADERS", "TEXT", "SUBTEXT",
};

/* "<FACE SHORT> <px>", the Font page's value text. One buffer per row: the
 * renderer keeps pointers, so the strings must outlive the call. */
static char g_font_meta[UI_FONT_ROLE_COUNT][16];
static char g_font_role_meta[2][16];

static void refresh_font_meta(void)
{
    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        ui_font_pref_t p = ui_font_pref((ui_font_role_t)r);
        snprintf(g_font_meta[r], sizeof g_font_meta[r], "%s %u",
                 ui_face_short((ui_face_t)p.face), (unsigned)p.px);
        g_font_items[r].meta = g_font_meta[r];
    }
}

/* The role page's own row values: the face's full name and the pixel size.
 * Both are short enough for the value column at every face and size. */
static void refresh_font_role_meta(void)
{
    ui_font_role_t role = (ui_font_role_t)g_font_role_sel;
    ui_font_pref_t p = ui_font_pref(role);
    snprintf(g_font_role_meta[0], sizeof g_font_role_meta[0], "%s",
             ui_face_name((ui_face_t)p.face));
    snprintf(g_font_role_meta[1], sizeof g_font_role_meta[1], "%u px",
             (unsigned)p.px);
    g_font_role_items[0].meta = g_font_role_meta[0];
    g_font_role_items[1].meta = g_font_role_meta[1];

    /* Rows drawn in the level they edit (MENU_FONT_* is UI_FONT_* + 1). */
    uint8_t fr = (uint8_t)(MENU_FONT_HEADER + role);
    g_font_role_items[0].font_role = fr;
    g_font_role_items[1].font_role = fr;
    g_font_role_page.title = g_font_role_cap[role];
}

/* ------------------------------------------------------------------ */
/* Value text                                                          */
/* ------------------------------------------------------------------ */

static void refresh_values(void)
{
    const model_settings_t *s = model_settings();

    /* The Theme row is a menu entry now (issue #11): its value column shows
     * the active theme's name, and CENTER opens the Theme submenu. */
    g_disp_items[DISPLAY_THEME].meta = ui_theme_name(ui_theme_get());

    g_disp_items[DISPLAY_MENU_STYLE].meta = g_menu_style_vals[s->menu_style];

    g_disp_items[DISPLAY_SOFTKEYS].meta =
        g_softkey_vals[ui_geom_softkeys() ? 0 : 1];

    /* The lamp is the HAL's state, not a copy: what the pin was given is what
     * the row shows, so a boot-time apply and a row press agree. */
    snprintf(g_brightness_meta, sizeof g_brightness_meta, "%u%%",
             (unsigned)hal_display_get_backlight());
    g_disp_items[DISPLAY_BRIGHTNESS].meta = g_brightness_meta;

    g_disp_items[DISPLAY_TIMEZONE].meta = model_clock_tz_name();

    g_disp_items[DISPLAY_WALLPAPER].meta = ui_wallpaper_name(model_settings()->wallpaper);
    g_disp_items[DISPLAY_ANIMATION].meta = model_settings()->wallpaper_animate ? "ON" : "OFF";
    g_disp_items[DISPLAY_FLAVOUR].meta = model_settings()->flavour_text;

    refresh_font_meta();
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

const char *ui_settings_call_pref_name(void)
{
    return g_call_pref_vals[model_settings()->call_pref];
}

menu_t *ui_settings_display_page(void)
{
    refresh_values();
    return &g_display_page;
}

menu_t *ui_settings_theme_page(void)
{
    refresh_theme_meta();
    return &g_theme_page;
}

menu_t *ui_settings_font_page(void)
{
    refresh_values();
    return &g_font_page;
}

void ui_settings_font_open(uint8_t role)
{
    if (role < UI_FONT_ROLE_COUNT) {
        g_font_role_sel = role;
    }
}

menu_t *ui_settings_font_role_page(void)
{
    if (g_font_role_sel >= UI_FONT_ROLE_COUNT) {
        g_font_role_sel = UI_FONT_HEADER;
    }
    refresh_font_role_meta();
    return &g_font_role_page;
}

ui_setting_effect_t ui_settings_activate(uint8_t sel)
{
    if (sel >= N_SETTINGS) {
        return UI_SETTING_EFFECT_NONE;
    }
    const model_settings_t *s = model_settings();
    switch (sel) {
    case SETTING_CALL_PREF:
        /* The main menu's Call Preference row toggles in place here (spec
         * §14.13); the menu repoints its meta and refreshes the row. */
        model_settings_set_call_pref(s->call_pref ^ 1);
        break;
    default:                return UI_SETTING_EFFECT_NONE;  /* navigable */
    }
    return UI_SETTING_EFFECT_NONE;
}

ui_setting_effect_t ui_settings_display_activate(uint8_t sel)
{
    if (sel >= N_DISPLAY_SETTINGS) {
        return UI_SETTING_EFFECT_NONE;
    }
    const model_settings_t *s = model_settings();
    ui_setting_effect_t effect = UI_SETTING_EFFECT_NONE;

    switch (sel) {
    case DISPLAY_THEME:
    case DISPLAY_FONT:
    case DISPLAY_WALLPAPER:
        return UI_SETTING_EFFECT_NONE;   /* navigable rows */
    case DISPLAY_MENU_STYLE:
        uint8_t next = (uint8_t)((s->menu_style + 1) % 3);
        model_settings_set_menu_style(next);
        ui_settings_set_menu_style(next);   /* main menu rebuilds itself */
        effect = UI_SETTING_EFFECT_MENU_STYLE;
        break;
    case DISPLAY_SOFTKEYS:
        ui_geometry_set_softkeys(!s->softkeys);
        effect = UI_SETTING_EFFECT_SOFTKEYS;
        break;
    case DISPLAY_BRIGHTNESS:
        /* A no-op (spec §14.14): the row is stroked with LEFT/RIGHT, and
         * the quick panel owns the touch path. OK press / tap / icon-click
         * deliberately do nothing here — an accidental press can no longer
         * jump the lamp. The pixels are untouched either way (#19). */
        break;
    case DISPLAY_TIMEZONE:
        /* A no-op on the same convention as Brightness: the region ring is
         * stroked with LEFT/RIGHT; an accidental OK can never jump the TZ. */
        break;
    case DISPLAY_ANIMATION:
        /* Toggle the tick loop: off = a static still, no loop at all. */
        model_settings_set_wallpaper_animate(!model_settings()->wallpaper_animate);
        refresh_values();
        effect = UI_SETTING_EFFECT_ANIMATION;
        return effect;
    case DISPLAY_FLAVOUR:
        /* Navigable row — the shell opens the editor page before any value
         * is applied here. Never reached; kept for exhaustiveness. */
        return UI_SETTING_EFFECT_NONE;
    default:
        return UI_SETTING_EFFECT_NONE;
    }

    refresh_values();
    return effect;
}

ui_setting_effect_t ui_settings_theme_activate(uint8_t sel)
{
    if (sel >= UI_THEME_COUNT) {
        return UI_SETTING_EFFECT_NONE;
    }
    /* Applies the row's palette immediately (no confirm — §14.11).
     * ui_theme_set() resolves it and runs the shell's apply pass, so the
     * whole UI repaints before the caller refreshes the rows. */
    ui_theme_set((ui_theme_id_t)sel);
    refresh_theme_meta();
    return UI_SETTING_EFFECT_THEME;
}

ui_setting_effect_t ui_settings_font_activate(uint8_t sel)
{
    (void)sel;
    /* The Font page's rows navigate to the role page; they cycle nothing
     * themselves (issue #16). Kept so a future caller has the slot. */
    return UI_SETTING_EFFECT_NONE;
}

ui_setting_effect_t ui_settings_font_role_activate(uint8_t sel)
{
    if (g_font_role_sel >= UI_FONT_ROLE_COUNT) {
        return UI_SETTING_EFFECT_NONE;
    }
    /* Row 0 cycles the FACE, row 1 the SIZE — each keeps the other half of
     * the pair (issue #16). The apply pass runs inside the ui_theme call, so
     * the panel shows the change on the next paint. */
    if (sel == 0) {
        ui_font_face_next((ui_font_role_t)g_font_role_sel);
    } else if (sel == 1) {
        ui_font_size_next((ui_font_role_t)g_font_role_sel);
    } else {
        return UI_SETTING_EFFECT_NONE;
    }
    refresh_font_role_meta();
    refresh_font_meta();
    return UI_SETTING_EFFECT_FONT;
}

uint8_t ui_settings_menu_style(void) { return model_settings()->menu_style; }

void ui_settings_set_menu_style(uint8_t style)
{
    if (style != MENU_STYLE_GRID && style != MENU_STYLE_MOVING) {
        style = MENU_STYLE_CAROUSEL;
    }
    model_settings_set_menu_style(style);
}

/* ----------------------------------------------------------------- */
/* The page structs — the four settings pages (ui_pages.h).           */
/* ----------------------------------------------------------------- */

static list_page_t *g_display_list;
static list_page_t *g_theme_list;
static list_page_t *g_font_list;
static list_page_t *g_font_detail_list;

static lv_obj_t *settings_display_build(void)
{
    g_display_list = ui_list_build(ui_shell_content_area(), ui_settings_display_page());
    return g_display_list ? ui_list_root(g_display_list) : NULL;
}

static lv_obj_t *settings_theme_build(void)
{
    g_theme_list = ui_list_build(ui_shell_content_area(), ui_settings_theme_page());
    return g_theme_list ? ui_list_root(g_theme_list) : NULL;
}

static lv_obj_t *settings_font_build(void)
{
    g_font_list = ui_list_build(ui_shell_content_area(), ui_settings_font_page());
    return g_font_list ? ui_list_root(g_font_list) : NULL;
}

static lv_obj_t *settings_font_detail_build(void)
{
    g_font_detail_list = ui_list_build(ui_shell_content_area(),
                                       ui_settings_font_role_page());
    return g_font_detail_list ? ui_list_root(g_font_detail_list) : NULL;
}

static const keymap_t *settings_display_keymap(void)
{
    return &ui_settings_display_page()->keys;
}

static const keymap_t *settings_theme_keymap(void)
{
    return &ui_settings_theme_page()->keys;
}

static const keymap_t *settings_font_keymap(void)
{
    return &ui_settings_font_page()->keys;
}

static const keymap_t *settings_font_detail_keymap(void)
{
    return &ui_settings_font_role_page()->keys;
}

static menu_t *settings_display_menu(void)
{
    return ui_settings_display_page();
}

static menu_t *settings_theme_menu(void)
{
    return ui_settings_theme_page();
}

static menu_t *settings_font_menu(void)
{
    return ui_settings_font_page();
}

static menu_t *settings_font_detail_menu(void)
{
    return ui_settings_font_role_page();
}

static list_page_t *settings_display_list(void)  { return g_display_list; }
static list_page_t *settings_theme_list(void)    { return g_theme_list; }
static list_page_t *settings_font_list(void)     { return g_font_list; }
static list_page_t *settings_font_detail_list(void) { return g_font_detail_list; }

/* The Display page: the rows re-read their values when shown and the
 * effects of each change are applied. The navigation push is the shell's. */
static void settings_bright_idle_timer_arm(void);   /* defined below */
static void settings_display_on_show(void)
{
    ui_settings_display_page();   /* refresh_values(): re-point meta at the live model */
    settings_bright_idle_timer_arm();
    if (g_display_list) {
        ui_list_refresh(g_display_list);
    }
}

/* LEFT/RIGHT on the focused Brightness or Timezone row are row strokes
 * (spec §14.14): Brightness steps the lamp LINEARLY by
 * MODEL_SETTINGS_BRIGHT_STEP percent per stroke, floor 1 %, the meta
 * label live as you stroke and the lamp with it; Timezone steps the region
 * ring (model/clock.h), wrapping, each stroke applying the TZ at once. Both
 * strokes' DISK writes are debounced in their models (veto 2026-12-13): the
 * page's tick calls the idle flushes so a held sweep coalesces into one
 * write per idle window, and any other key — a selection move off the row,
 * BACK, END, OPTIONS — forces the pending writes before the keymap acts.
 * The shell's repeat engine asks settings_display_repeatable(), so holding a
 * stroke keeps stepping. */
static bool settings_display_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    int dir;
    if (key == HAL_KEY_LEFT) {
        dir = -1;
    } else if (key == HAL_KEY_RIGHT) {
        dir = 1;
    } else {
        model_settings_brightness_flush();   /* row-leave / BACK: write now */
        model_clock_tz_flush();              /* the same contract, TZ index */
        return false;
    }
    if (!g_display_list) {
        return false;
    }
    int sel = ui_list_sel(g_display_list);
    if (sel == DISPLAY_TIMEZONE) {
        /* The region ring (model/clock.h): ±1 region, wrapping, applied at
         * once (tzset — the status bar's clock follows on the next tick) and
         * debounced to disk like the brightness stroke. */
        model_clock_tz_inc(dir, lv_tick_get());
        refresh_values();
        if (g_display_list) {
            ui_list_refresh(g_display_list);
        }
        return true;
    }
    if (sel != DISPLAY_BRIGHTNESS) {
        return false;   /* not on a value row: the keymap keeps the key */
    }
    model_settings_brightness_inc(dir, lv_tick_get());
    (void)hal_display_set_backlight(model_settings()->brightness);
    refresh_values();
    /* The stroke consumed the key, so the shell's post-action redraw never
     * runs: repaint the rows ourselves or the value column lags until some
     * other event refreshes the page (Eliyahu, on the board). */
    if (g_display_list) {
        ui_list_refresh(g_display_list);
    }
    return true;
}

/* The debounced idle write: a 250 ms poll over the 500 ms window — one write
 * per idle window, none mid-sweep. App-lifetime timer armed on the page's
 * first show; the check is a dirty flag and a subtraction. */
static void settings_bright_idle_tick(lv_timer_t *t)
{
    (void)t;
    model_settings_brightness_idle_flush(lv_tick_get());
    model_clock_tz_idle_flush(lv_tick_get());   /* same window, TZ index */
}

static void settings_bright_idle_timer_arm(void)
{
    static lv_timer_t *t;
    if (!t) {
        t = lv_timer_create(settings_bright_idle_tick, 250, NULL);
    }
}

static bool settings_display_repeatable(hal_key_t key)
{
    return key == HAL_KEY_LEFT || key == HAL_KEY_RIGHT;
}

static void settings_display_activate(void)
{
    ui_screen_id_t t = ui_list_selected_target(g_display_list);
    if (t == UI_SCREEN_NONE) {
        ui_setting_effect_t fx = ui_settings_display_activate(ui_list_sel(g_display_list));
        ui_list_refresh(g_display_list);
        if (fx == UI_SETTING_EFFECT_MENU_STYLE) {
            ui_mainmenu_sync_layout();   /* the menu view changed */
        } else if (fx == UI_SETTING_EFFECT_SOFTKEYS) {
            ui_shell_relayout();         /* content area changed  */
        } else if (fx == UI_SETTING_EFFECT_WALLPAPER) {
            ui_home_restyle();           /* the wallpaper canvas is re-drawn */
            ui_shell_wallpaper_timer_sync();
        } else if (fx == UI_SETTING_EFFECT_ANIMATION) {
            ui_shell_wallpaper_timer_sync();
            if (!model_settings()->wallpaper_animate) {
                ui_wallpaper_redraw();   /* off: static still holds the screen */
            }
        }
    } else {
        ui_shell_open_page(t);
    }
}

/* The theme page: the palette applies immediately; only the rows' ACTIVE
 * marker needs refreshing. */
static void settings_theme_activate(void)
{
    ui_settings_theme_activate(ui_list_sel(g_theme_list));
    ui_list_refresh(g_theme_list);
}

/* The Font page re-reads its values on show and navigates to the role page. */
static void settings_font_on_show(void)
{
    ui_settings_font_page();       /* refresh the meta strings */
    ui_list_refresh(g_font_list);
}

static void settings_font_activate(void)
{
    /* The rows NAVIGATE now: the selected role opens its Face/Size page
     * (issue #16 — nothing cycles on this page any more). */
    ui_settings_font_open(ui_list_sel(g_font_list));
    ui_shell_open_page(UI_SCREEN_FONT_DETAIL);
}

/* The role page re-reads its rows and title for the role just selected. */
static void settings_font_detail_on_show(void)
{
    ui_settings_font_role_page();  /* refresh rows + title */
    ui_list_refresh(g_font_detail_list);
}

static void settings_font_detail_activate(void)
{
    ui_settings_font_role_activate(ui_list_sel(g_font_detail_list));
    ui_list_refresh(g_font_detail_list);
}

const ui_page_t ui_page_display = {
    .name    = "display",
    .screen  = UI_SCREEN_DISPLAY,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = settings_display_build,
    .menu    = settings_display_menu,
    .list    = settings_display_list,
    .keymap  = settings_display_keymap,
    .activate = settings_display_activate,
    .key     = settings_display_key,
    .repeatable = settings_display_repeatable,
    .options = ui_opts_display,
    .on_show = settings_display_on_show,
};

const ui_page_t ui_page_theme = {
    .name    = "theme",
    .screen  = UI_SCREEN_THEME,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = settings_theme_build,
    .menu    = settings_theme_menu,
    .list    = settings_theme_list,
    .keymap  = settings_theme_keymap,
    .activate = settings_theme_activate,
    .options = ui_opts_theme,
};

const ui_page_t ui_page_font = {
    .name    = "font",
    .screen  = UI_SCREEN_FONT,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = settings_font_build,
    .menu    = settings_font_menu,
    .list    = settings_font_list,
    .keymap  = settings_font_keymap,
    .activate = settings_font_activate,
    .options = ui_opts_font,
    .on_show = settings_font_on_show,
};

const ui_page_t ui_page_fontdetail = {
    .name    = "fontdetail",
    .screen  = UI_SCREEN_FONT_DETAIL,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = settings_font_detail_build,
    .menu    = settings_font_detail_menu,
    .list    = settings_font_detail_list,
    .keymap  = settings_font_detail_keymap,
    .activate = settings_font_detail_activate,
    .options = ui_opts_font,
    .on_show = settings_font_detail_on_show,
};
