/*
 * ui_status_bar.c — table-driven, flex-laid-out top status bar.
 *
 * To reorder indicators, move their row in k_sb_slots[] below.
 * To remove an indicator, delete or comment out its row in k_sb_slots[].
 * To add a new indicator (Bluetooth, Alarm, Charging, Airplane, ...):
 *   1. Add an SB_ITEM_* entry in ui_status_bar.h
 *   2. Add one row in k_sb_slots[] (left or right cluster, icon/text/dot)
 *   3. Update it on change inside ui_status_bar_poll().
 */
#include "ui_status_bar.h"

#include <stdio.h>
#include <string.h>

#include "hal/hal_net.h"
#include "hal/hal_storage.h"
#include "model/chat_model.h"
#include "model/settings.h"
#include "ui_icons.h"
#include "ui_quick.h"
#include "ui_shell.h"
#include "ui_theme.h"

#define C_TEXT      ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM  ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT    ui_color(UI_ROLE_ACCENT)

#define SB_PAD_X    6   /* outer left/right margin                        */
#define SB_GAP      5   /* uniform spacing between visible cluster items  */
#define SB_DOT_S    8   /* unread indicator dot diameter                  */

typedef enum {
    SB_SIDE_LEFT = 0,
    SB_SIDE_RIGHT,
} sb_side_t;

typedef enum {
    SB_KIND_ICON = 0,   /* uniform 14 px icon font (ui_font_icon_s)       */
    SB_KIND_TEXT,       /* uniform 14 px chrome font (ui_font_chrome)     */
    SB_KIND_DOT,        /* circular accent dot                            */
} sb_kind_t;

typedef struct {
    sb_item_id_t id;
    sb_side_t    side;
    sb_kind_t    kind;
    ui_role_t    role;
    const char  *init_text;
    bool         start_hidden;
} sb_slot_def_t;

/* ------------------------------------------------------------------ */
/* Master layout table — edit order/membership right here.             */
/* ------------------------------------------------------------------ */
static const sb_slot_def_t k_sb_slots[] = {
    /* Left cluster (left -> right) */
    { SB_ITEM_SIGNAL,     SB_SIDE_LEFT,  SB_KIND_ICON, UI_ROLE_TEXT,   I_SIGNAL,  false },
    { SB_ITEM_NETWORK,    SB_SIDE_LEFT,  SB_KIND_TEXT, UI_ROLE_TEXT,   "4G",      false },
    { SB_ITEM_SD_BADGE,   SB_SIDE_LEFT,  SB_KIND_TEXT, UI_ROLE_ACCENT, "[!SD]",   true  },
    { SB_ITEM_WIFI,       SB_SIDE_LEFT,  SB_KIND_ICON, UI_ROLE_TEXT,   I_WIFI,    true  },
    { SB_ITEM_TRANSPORT,  SB_SIDE_LEFT,  SB_KIND_TEXT, UI_ROLE_TEXT,   "",        true  },
    { SB_ITEM_MODE,       SB_SIDE_LEFT,  SB_KIND_TEXT, UI_ROLE_TEXT,   "",        false },
    { SB_ITEM_UNREAD_DOT, SB_SIDE_LEFT,  SB_KIND_DOT,  UI_ROLE_ACCENT, NULL,      true  },

    /* Right cluster (left -> right, flush against the right edge) */
    { SB_ITEM_RINGER,     SB_SIDE_RIGHT, SB_KIND_ICON, UI_ROLE_TEXT,   "",        false },
    { SB_ITEM_BATT_ICON,  SB_SIDE_RIGHT, SB_KIND_ICON, UI_ROLE_TEXT,   I_BATTERY, false },
    { SB_ITEM_BATT_PCT,   SB_SIDE_RIGHT, SB_KIND_TEXT, UI_ROLE_TEXT,   "",        false },
    { SB_ITEM_CLOCK,      SB_SIDE_RIGHT, SB_KIND_TEXT, UI_ROLE_TEXT,   "",        false },
};

#define SB_SLOT_COUNT (sizeof k_sb_slots / sizeof k_sb_slots[0])

static lv_obj_t *g_bar;
static lv_obj_t *g_left;
static lv_obj_t *g_right;
static lv_obj_t *g_items[SB_ITEM__COUNT];

/* Static backing buffers (lv_label_set_text_static -> zero steady allocs). */
static char g_transport_buf[12] = "";
static char g_mode_buf[24];
static char g_batt_buf[8];
static char g_clock_buf[8];

/* Cached last-painted states for change-only polling. */
static uint8_t       g_last_sound   = 0xFF;
static bool          g_last_unread  = false;
static bool          g_last_sd_gone = false;
static int           g_last_batt    = -1;
static hal_net_state_t g_last_wifi  = (hal_net_state_t)-1;

static void mode_readout_format(char *buf, size_t n)
{
    const model_settings_t *s = model_settings();
    const char *lang = (s && s->keyboard_lang == MODEL_KB_HEBREW) ? "עב" : "En";
    const char *mode = (s && s->keyboard_mode == MODEL_KBM_ABC) ? "ABC"
                     : (s && s->keyboard_mode == MODEL_KBM_123) ? "123"
                                                                : "T9";
    snprintf(buf, n, "%s/%s", lang, mode);
}

static void set_visible(lv_obj_t *obj, bool show)
{
    if (!obj) return;
    if (show) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *make_cluster(lv_obj_t *parent, lv_flex_align_t main_align)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_pad_column(c, SB_GAP, 0);
    lv_obj_set_layout(c, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, main_align, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return c;
}

static void apply_wifi_visual(hal_net_state_t st)
{
    lv_obj_t *w = g_items[SB_ITEM_WIFI];
    if (!w) return;
    if (st == HAL_NET_CONNECTED) {
        lv_obj_set_style_text_color(w, C_TEXT, 0);
        set_visible(w, true);
    } else if (st == HAL_NET_CONNECTING) {
        lv_obj_set_style_text_color(w, C_TEXT_DIM, 0);
        set_visible(w, true);
    } else {
        set_visible(w, false);
    }
}

void ui_status_bar_set_transport(const char *name)
{
    snprintf(g_transport_buf, sizeof g_transport_buf, "%s", name ? name : "");
    lv_obj_t *lbl = g_items[SB_ITEM_TRANSPORT];
    if (lbl) {
        lv_label_set_text_static(lbl, g_transport_buf);
        set_visible(lbl, g_transport_buf[0] != '\0');
    }
}

void ui_status_bar_set_clock(const char *hhmm)
{
    if (!hhmm) return;
    if (strcmp(g_clock_buf, hhmm) == 0) return;
    snprintf(g_clock_buf, sizeof g_clock_buf, "%s", hhmm);
    if (g_items[SB_ITEM_CLOCK]) {
        lv_label_set_text_static(g_items[SB_ITEM_CLOCK], g_clock_buf);
    }
}

void ui_status_bar_build(lv_obj_t *parent, int panel_w, int bar_h,
                         const char *seed_clock)
{
    memset(g_items, 0, sizeof g_items);
    g_last_sound   = 0xFF;
    g_last_unread  = false;
    g_last_sd_gone = false;
    g_last_batt    = -1;
    g_last_wifi    = (hal_net_state_t)-1;

    g_bar = lv_obj_create(parent);
    lv_obj_remove_flag(g_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(g_bar, 0, 0);
    lv_obj_set_size(g_bar, panel_w, bar_h);
    lv_obj_set_style_bg_opa(g_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_bar, 0, 0);
    lv_obj_set_style_pad_top(g_bar, 0, 0);
    lv_obj_set_style_pad_bottom(g_bar, 0, 0);
    lv_obj_set_style_pad_left(g_bar, SB_PAD_X, 0);
    lv_obj_set_style_pad_right(g_bar, SB_PAD_X, 0);
    lv_obj_set_layout(g_bar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(g_bar, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    g_left  = make_cluster(g_bar, LV_FLEX_ALIGN_START);
    g_right = make_cluster(g_bar, LV_FLEX_ALIGN_START);

    mode_readout_format(g_mode_buf, sizeof g_mode_buf);
    g_last_batt = ui_shell_battery_pct();
    snprintf(g_batt_buf, sizeof g_batt_buf, "%d%%", g_last_batt);
    snprintf(g_clock_buf, sizeof g_clock_buf, "%s", seed_clock ? seed_clock : "00:00");

    for (size_t i = 0; i < SB_SLOT_COUNT; i++) {
        const sb_slot_def_t *d = &k_sb_slots[i];
        lv_obj_t *host = (d->side == SB_SIDE_LEFT) ? g_left : g_right;
        lv_obj_t *obj = NULL;

        if (d->kind == SB_KIND_DOT) {
            obj = lv_obj_create(host);
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(obj, SB_DOT_S, SB_DOT_S);
            lv_obj_set_style_bg_color(obj, ui_color(d->role), 0);
            lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(obj, SB_DOT_S / 2, 0);
            lv_obj_set_style_border_width(obj, 0, 0);
            lv_obj_set_style_shadow_width(obj, 0, 0);
        } else {
            obj = lv_label_create(host);
            lv_obj_set_size(obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_style_text_font(obj,
                (d->kind == SB_KIND_ICON) ? ui_font_icon_s() : ui_font_chrome(), 0);
            lv_obj_set_style_text_color(obj, ui_color(d->role), 0);
            lv_obj_set_style_pad_all(obj, 0, 0);

            const char *txt = d->init_text ? d->init_text : "";
            if (d->id == SB_ITEM_TRANSPORT) txt = g_transport_buf;
            else if (d->id == SB_ITEM_MODE) txt = g_mode_buf;
            else if (d->id == SB_ITEM_RINGER) {
                g_last_sound = model_settings()->sound;
                txt = ui_quick_ringer_icon();
            } else if (d->id == SB_ITEM_BATT_PCT) txt = g_batt_buf;
            else if (d->id == SB_ITEM_CLOCK) txt = g_clock_buf;

            lv_label_set_text_static(obj, txt);
        }

        bool hidden = d->start_hidden;
        if (d->id == SB_ITEM_TRANSPORT) hidden = (g_transport_buf[0] == '\0');
        set_visible(obj, !hidden);
        g_items[d->id] = obj;
    }

    /* Seed dynamic Wi-Fi state immediately at build time. */
    g_last_wifi = hal_net_state();
    apply_wifi_visual(g_last_wifi);
}

void ui_status_bar_restyle(void)
{
    for (size_t i = 0; i < SB_SLOT_COUNT; i++) {
        const sb_slot_def_t *d = &k_sb_slots[i];
        lv_obj_t *obj = g_items[d->id];
        if (!obj) continue;
        if (d->kind == SB_KIND_DOT) {
            lv_obj_set_style_bg_color(obj, ui_color(d->role), 0);
        } else {
            lv_obj_set_style_text_font(obj,
                (d->kind == SB_KIND_ICON) ? ui_font_icon_s() : ui_font_chrome(), 0);
            lv_obj_set_style_text_color(obj, ui_color(d->role), 0);
        }
    }
    /* Re-apply dynamic Wi-Fi colour (C_TEXT vs C_TEXT_DIM). */
    apply_wifi_visual(g_last_wifi);
}

void ui_status_bar_poll(void)
{
    if (!g_bar) return;

    /* 1. Keyboard language / mode readout (En/T9, עב/ABC, ...).
     *    Format into a SEPARATE buffer before comparing so we never compare
     *    g_mode_buf against itself! */
    if (g_items[SB_ITEM_MODE]) {
        char next[sizeof g_mode_buf];
        mode_readout_format(next, sizeof next);
        if (strcmp(g_mode_buf, next) != 0) {
            memcpy(g_mode_buf, next, sizeof g_mode_buf);
            lv_label_set_text_static(g_items[SB_ITEM_MODE], g_mode_buf);
        }
    }

    /* 2. Wi-Fi radio state from hal_net. */
    hal_net_state_t wifi = hal_net_state();
    if (wifi != g_last_wifi) {
        g_last_wifi = wifi;
        apply_wifi_visual(wifi);
    }

    /* 3. SD card presence ([!SD] badge swaps with "4G"). */
    if (g_items[SB_ITEM_SD_BADGE]) {
        bool sd_gone = !hal_storage_present(HAL_STORAGE_SD);
        if (sd_gone != g_last_sd_gone) {
            g_last_sd_gone = sd_gone;
            set_visible(g_items[SB_ITEM_SD_BADGE], sd_gone);
            set_visible(g_items[SB_ITEM_NETWORK], !sd_gone);
        }
    }

    /* 4. Unread dot (NOTIF-4). */
    if (g_items[SB_ITEM_UNREAD_DOT]) {
        bool want = model_chats_unread_total_live() > 0;
        if (want != g_last_unread) {
            g_last_unread = want;
            set_visible(g_items[SB_ITEM_UNREAD_DOT], want);
        }
    }

    /* 5. Ringer mode glyph (#24). */
    if (g_items[SB_ITEM_RINGER] && g_last_sound != model_settings()->sound) {
        g_last_sound = model_settings()->sound;
        lv_label_set_text_static(g_items[SB_ITEM_RINGER], ui_quick_ringer_icon());
    }

    /* 6. Battery percentage (live when AXP2101 or sim updates). */
    if (g_items[SB_ITEM_BATT_PCT]) {
        int pct = ui_shell_battery_pct();
        if (pct != g_last_batt) {
            g_last_batt = pct;
            snprintf(g_batt_buf, sizeof g_batt_buf, "%d%%", pct);
            lv_label_set_text_static(g_items[SB_ITEM_BATT_PCT], g_batt_buf);
        }
    }
}

const char *ui_status_bar_test_mode_readout(void)
{
    return g_items[SB_ITEM_MODE] ? lv_label_get_text(g_items[SB_ITEM_MODE]) : NULL;
}

bool ui_status_bar_test_sd_badge_shown(void)
{
    return g_last_sd_gone;
}

bool ui_status_bar_test_item_visible(sb_item_id_t id)
{
    if (id < 0 || id >= SB_ITEM__COUNT || !g_items[id]) return false;
    return !lv_obj_has_flag(g_items[id], LV_OBJ_FLAG_HIDDEN);
}
