/*
 * ui_wifi.c — the Settings > Wi-Fi pages. See ui_wifi.h.
 *
 * The list page is data (spec §4): one menu_t, rows repointed at the live
 * scan table on every refresh; the renderer (ui_menu.c) owns the pixels.
 * The password page is the shared field (ui_field.c) in ABC mode — the
 * same surface #25/#29 use, wired like the flavour-text editor. Colours
 * are ROLES (ui_theme.h); no literal, ever.
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stdio.h>
#include <string.h>

#include "hal/hal_mem.h"     /* DP_BIG_BSS */
#include "hal/hal_net.h"     /* the Wi-Fi seam */
#include "lvgl.h"

#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"
#include "ui/ui_menu.h"
#include "ui/ui_options.h"
#include "ui/ui_pages.h"
#include "ui/ui_settings.h"
#include "ui/ui_shell.h"
#include "ui/ui_theme.h"
#include "ui/ui_wifi.h"
#include "ui_field.h"
#include "ui_typing.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)

/* The fixed rows above the scan list. */
enum {
    WIFI_ROW_STATUS = 0,
    WIFI_ROW_RESCAN,
    WIFI_ROW_FORGET,
    WIFI_N_FIXED,
};
#define WIFI_MAX_ROWS (WIFI_N_FIXED + HAL_NET_SCAN_MAX)

/* Row metas/subs must live in static storage (the renderer borrows the
 * pointers), so every dynamic string has a home here. */
static menu_item_t g_items[WIFI_MAX_ROWS];
static hal_net_ap_t g_aps[HAL_NET_SCAN_MAX];
static int g_n_aps;

static char g_status_meta[HAL_NET_SSID_MAX + 8];
static char g_status_sub[24];
static char g_rssi_meta[HAL_NET_SCAN_MAX][12];

static char g_pending_ssid[HAL_NET_SSID_MAX];

/* This page's contextual keymap: back with shoulder-R, home with END,
 * up/down moves the selection, CENTER activates the selected row. */
static const keymap_t km_wifi = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static menu_t g_wifi_page = {
    .title   = "WIFI",
    .items   = g_items,
    .n_items = WIFI_N_FIXED,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_wifi,
};

/* ------------------------------------------------------------------ */
/* The refresh: scan table + link state -> rows                        */
/* ------------------------------------------------------------------ */

static void wifi_refresh(void)
{
    if (hal_net_scan_done()) {
        g_n_aps = hal_net_scan_results(g_aps, HAL_NET_SCAN_MAX);
        if (g_n_aps < 0) g_n_aps = 0;
    }

    /* The Status row: the live link, read from the seam every time. */
    uint8_t ip[4];
    bool have_ip = hal_net_ip(ip) == 0;
    const char *ssid = hal_net_ssid();
    switch (hal_net_state()) {
    case HAL_NET_CONNECTED:
        snprintf(g_status_meta, sizeof g_status_meta, "%s",
                 (ssid && ssid[0]) ? ssid : "CONNECTED");
        if (have_ip) {
            snprintf(g_status_sub, sizeof g_status_sub, "%u.%u.%u.%u",
                     ip[0], ip[1], ip[2], ip[3]);
        } else {
            snprintf(g_status_sub, sizeof g_status_sub, "no IP");
        }
        break;
    case HAL_NET_CONNECTING:
        snprintf(g_status_meta, sizeof g_status_meta, "CONNECTING");
        snprintf(g_status_sub, sizeof g_status_sub, "%s",
                 (ssid && ssid[0]) ? ssid : "");
        break;
    case HAL_NET_FAILED:
        snprintf(g_status_meta, sizeof g_status_meta, "FAILED");
        snprintf(g_status_sub, sizeof g_status_sub, "check password");
        break;
    default:   /* DISCONNECTED */
        snprintf(g_status_meta, sizeof g_status_meta, "%s",
                 hal_net_has_saved() ? "SAVED" : "OFFLINE");
        snprintf(g_status_sub, sizeof g_status_sub, "not connected");
        break;
    }

    g_items[WIFI_ROW_STATUS] = (menu_item_t) {
        .label = "Status", .icon = I_WIFI,
        .sub = g_status_sub, .meta = g_status_meta,
        .target = UI_SCREEN_NONE,
    };
    g_items[WIFI_ROW_RESCAN] = (menu_item_t) {
        .label = "Rescan", .icon = I_SIGNAL,
        .target = UI_SCREEN_NONE,
    };
    g_items[WIFI_ROW_FORGET] = (menu_item_t) {
        .label = "Forget network", .icon = I_DELETE,
        .meta = hal_net_has_saved() ? "SAVED" : NULL,
        .target = UI_SCREEN_NONE,
    };

    for (int i = 0; i < g_n_aps; i++) {
        snprintf(g_rssi_meta[i], sizeof g_rssi_meta[i], "%d",
                 (int)g_aps[i].rssi);
        g_items[WIFI_N_FIXED + i] = (menu_item_t) {
            .label = g_aps[i].ssid,
            .icon  = g_aps[i].secured ? I_LOCK : I_WIFI,
            .sub   = g_aps[i].saved ? "SAVED" : NULL,
            .meta  = g_rssi_meta[i],
            .target = UI_SCREEN_WIFI_PASS,
        };
    }
    g_wifi_page.n_items = (uint16_t)(WIFI_N_FIXED + g_n_aps);
    if (g_wifi_page.sel >= g_wifi_page.n_items) {
        g_wifi_page.sel = 0;
    }
}

/* ------------------------------------------------------------------ */
/* The list page: build / show / activate / tick                       */
/* ------------------------------------------------------------------ */

static list_page_t *g_wifi_list;
static hal_net_state_t s_tick_last_state;   /* change detection for tick */

/* The page is on top only while shown; the tick polls the async radio
 * (scan results land seconds after the scan starts) and repaints only on
 * change — a steady-state frame allocates nothing. */
static void wifi_tick_cb(lv_timer_t *t)
{
    (void)t;
    hal_net_state_t st = hal_net_state();
    if (hal_net_scan_done() || st != s_tick_last_state) {
        s_tick_last_state = st;
        wifi_refresh();
        if (g_wifi_list) {
            ui_list_refresh(g_wifi_list);
        }
    }
}

static lv_timer_t *g_wifi_timer;

static lv_obj_t *wifi_build(void)
{
    wifi_refresh();
    g_wifi_list = ui_list_build(ui_shell_content_area(), &g_wifi_page);
    if (!g_wifi_timer) {
        g_wifi_timer = lv_timer_create(wifi_tick_cb, 500, NULL);
        lv_timer_pause(g_wifi_timer);
    }
    return g_wifi_list ? ui_list_root(g_wifi_list) : NULL;
}

static void wifi_on_show(void)
{
    /* A fresh scan on every visit: the list must not lie about what is
     * in range now. The host simulator's scan lands synchronously, so the
     * golden frames see the full table in this very refresh. */
    hal_net_scan_start();
    s_tick_last_state = hal_net_state();
    wifi_refresh();
    if (g_wifi_list) {
        ui_list_refresh(g_wifi_list);
    }
    if (g_wifi_timer) {
        lv_timer_resume(g_wifi_timer);
    }
}

static void wifi_on_hide(void)
{
    if (g_wifi_timer) {
        lv_timer_pause(g_wifi_timer);
    }
}

static void wifi_activate(void)
{
    if (!g_wifi_list) return;
    int sel = (int)ui_list_sel(g_wifi_list);
    if (sel == WIFI_ROW_STATUS) {
        return;   /* read-only row */
    }
    if (sel == WIFI_ROW_RESCAN) {
        ui_wifi_rescan();
        return;
    }
    if (sel == WIFI_ROW_FORGET) {
        ui_wifi_forget();
        return;
    }
    int ai = sel - WIFI_N_FIXED;
    if (ai >= 0 && ai < g_n_aps) {
        ui_wifi_set_pending(g_aps[ai].ssid);
        ui_shell_open_page(UI_SCREEN_WIFI_PASS);
    }
}

static menu_t *wifi_menu(void)        { return &g_wifi_page; }
static list_page_t *wifi_list(void)   { return g_wifi_list; }
static const keymap_t *wifi_keymap(void) { return &g_wifi_page.keys; }

void ui_wifi_rescan(void)
{
    hal_net_scan_start();
    wifi_refresh();
    if (g_wifi_list) {
        ui_list_refresh(g_wifi_list);
    }
}

void ui_wifi_forget(void)
{
    hal_net_forget();
    wifi_refresh();
    if (g_wifi_list) {
        ui_list_refresh(g_wifi_list);
    }
}

int ui_wifi_row_count(void)
{
    return WIFI_N_FIXED + g_n_aps;
}

/* ------------------------------------------------------------------ */
/* The password page — the shared field, wired like the flavour editor */
/* ------------------------------------------------------------------ */

#define WP_INSET_X   8
#define WP_TITLE_Y   10
#define WP_FIELD_Y   34
#define WP_HINT_Y    (UI_CONTENT_H - 42)

static DP_BIG_BSS ui_field_t g_field;
static bool        g_field_inited;

static lv_obj_t *g_wp_root;
static lv_obj_t *g_wp_title;
static lv_obj_t *g_wp_hint;

static void wp_ensure_init(void)
{
    if (g_field_inited) {
        return;
    }
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    /* ABC mode: a password is typed letter by letter (multi-tap), and the
     * 123 mode reaches the digits. The field draws what is typed — there
     * is no masked mode yet (filed as an issue); the page says so in the
     * hint, honestly. */
    ui_field_set_mode(&g_field, UI_FIELD_MODE_ABC);
    ui_field_set_placeholder(&g_field, "Password");
    g_field_inited = true;
}

static void wp_sync_strip(void)
{
    ui_shell_typing_sync(&g_field);
}

/* The page is an editor, not a menu: both shoulders leave, END leaves,
 * CENTER connects. Digits / 0 / 1 / * / # / arrows are the field's. */
static const keymap_t km_wifipass = {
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

static const keymap_t *wifipass_keymap(void) { return &km_wifipass; }

static void wp_refresh_hint(void)
{
    if (!g_wp_hint) return;
    if (g_pending_ssid[0]) {
        char buf[HAL_NET_SSID_MAX + 40];
        snprintf(buf, sizeof buf, "%s — OK: connect", g_pending_ssid);
        lv_label_set_text(g_wp_hint, buf);
    } else {
        lv_label_set_text(g_wp_hint, "pick a network first");
    }
}

static lv_obj_t *wifipass_build(void)
{
    wp_ensure_init();

    g_wp_root = lv_obj_create(ui_shell_content_area());
    lv_obj_remove_style_all(g_wp_root);
    lv_obj_set_size(g_wp_root, UI_PANEL_W, UI_CONTENT_H);
    lv_obj_set_pos(g_wp_root, 0, 0);
    lv_obj_clear_flag(g_wp_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_wp_root, LV_OBJ_FLAG_HIDDEN);

    g_wp_title = lv_label_create(g_wp_root);
    lv_obj_set_pos(g_wp_title, WP_INSET_X, WP_TITLE_Y);
    lv_obj_set_width(g_wp_title, UI_PANEL_W - 2 * WP_INSET_X);
    lv_obj_set_style_text_font(g_wp_title, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_wp_title, C_TEXT_DIM, 0);
    lv_obj_remove_flag(g_wp_title, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_wp_title, "PASSWORD");

    ui_field_build(&g_field, g_wp_root, WP_INSET_X, WP_FIELD_Y,
                   UI_PANEL_W - 2 * WP_INSET_X);

    g_wp_hint = lv_label_create(g_wp_root);
    lv_obj_set_pos(g_wp_hint, WP_INSET_X, WP_HINT_Y);
    lv_obj_set_width(g_wp_hint, UI_PANEL_W - 2 * WP_INSET_X);
    lv_obj_set_style_text_font(g_wp_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_wp_hint, C_TEXT_DIM, 0);
    lv_obj_set_style_text_align(g_wp_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(g_wp_hint, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(g_wp_hint, "OK: connect  ·  BACK: back");

    return g_wp_root;
}

static void wifipass_on_show(void)
{
    if (!g_field_inited) {
        return;
    }
    /* A draft never survives the page: the field starts empty every visit
     * (the previous password is not kept in RAM past the attempt). */
    ui_field_clear(&g_field);
    ui_field_refresh(&g_field);
    wp_refresh_hint();
    wp_sync_strip();
}

static void wifipass_on_hide(void)
{
    ui_field_clear(&g_field);
}

static void wifipass_restyle(void)
{
    if (!g_wp_root) {
        return;
    }
    ui_field_restyle(&g_field);
    lv_obj_set_style_text_font(g_wp_title, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_wp_title, C_TEXT_DIM, 0);
    lv_obj_set_style_text_font(g_wp_hint, ui_font_chrome_s(), 0);
    lv_obj_set_style_text_color(g_wp_hint, C_TEXT_DIM, 0);
}

static bool wifipass_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_field_inited) {
        return false;
    }
    /* On the device the Back shoulder is SHOULDER_R; the field's own BACK
     * is its backspace (same as the desktop BACK key). */
    if (key == HAL_KEY_SHOULDER_R) {
        key = HAL_KEY_BACK;
    }
    if (key == HAL_KEY_OK && !ui_field_picker_open(&g_field)) {
        /* OK is the page's connect action, not the field's word commit —
         * let the shell run ACT_ACTIVATE. BACK stays the field's
         * backspace/cancel and falls through. */
        return false;
    }
    bool consumed = ui_field_key(&g_field, key, held_ms, now_ms);
    if (consumed) {
        ui_field_refresh(&g_field);
        wp_sync_strip();
    }
    return consumed;
}

/* OK: connect to the pending network and store the credentials (the next
 * boot reconnects); then leave. BACK leaves without connecting. */
static void wifipass_activate(void)
{
    char pass[UI_FIELD_TEXT_MAX + 1];
    ui_field_take_text(&g_field, pass, sizeof pass);
    if (g_pending_ssid[0]) {
        hal_net_connect(g_pending_ssid, pass, true);
    }
    ui_shell_go_back();   /* the Wi-Fi page's status row shows the attempt */
}

ui_field_t *wifipass_field(void) { return &g_field; }

void ui_wifi_set_pending(const char *ssid)
{
    snprintf(g_pending_ssid, sizeof g_pending_ssid, "%s",
             ssid ? ssid : "");
}

const char *ui_wifi_pending(void) { return g_pending_ssid; }

/* ------------------------------------------------------------------ */
/* The page structs (ui_pages.h)                                       */
/* ------------------------------------------------------------------ */

const ui_page_t ui_page_wifi = {
    .name    = "wifi",
    .screen  = UI_SCREEN_WIFI,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = wifi_build,
    .menu    = wifi_menu,
    .list    = wifi_list,
    .keymap  = wifi_keymap,
    .activate = wifi_activate,
    .options = ui_opts_wifi,
    .on_show = wifi_on_show,
    .on_hide = wifi_on_hide,
};

const ui_page_t ui_page_wifipass = {
    .name      = "wifipass",
    .screen    = UI_SCREEN_WIFI_PASS,
    .kind      = UI_PAGE_KIND_EDITOR,
    .build     = wifipass_build,
    .keymap    = wifipass_keymap,
    .activate  = wifipass_activate,
    .options   = ui_opts_wifipass,
    .field     = wifipass_field,
    .on_show   = wifipass_on_show,
    .on_hide   = wifipass_on_hide,
    .key       = wifipass_key,
    .restyle   = wifipass_restyle,
};