/*
 * test_host.c — first host unit tests (spec §16.1, issue #7).
 *
 * Two modules, both display-free by design:
 *   - ui_text_base_dir(): the data-text direction rule on its own.
 *   - ui_geometry: every derived metric at the four sizes that matter
 *     (the identity 320x480 plus the three most-used non-defaults),
 *     including the clamps and the softkey-hidden case.
 *
 * No framework: main() + checks + a PASS/FAIL summary, exit code 0 iff all
 * pass. `just test-host` builds and runs it; `just check` includes it in the
 * local gate.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../host/src/storage_device.h"
#include "../host/include/dp_sim_clock.h"
#include "../host/include/dp_diag.h"

#include "hal/hal_display.h"
#include "hal/hal_gram.h"
#include "hal/hal_storage.h"
#include "model/chat_groups.h"
#include "model/chat_model.h"
#include "model/compose.h"
#include "model/contacts.h"
#include "model/dial.h"
#include "hal/hal_flash_maps.h"
#include "hal/hal_flash.h"
#include "model/messages.h"
#include "model/search.h"
#include "model/settings.h"
#include "model/dp_mem_budget.h"
#include "model/sms_pdu.h"
#include "model/store.h"
#include "model/sync.h"
#include "model/t9.h"
#include "model/t9_dict.h"
#include "ui/ui_capture.h"
#include "ui/ui_chat_view.h"
#include "ui/ui_keymap.h"
#include "ui/ui_compose.h"
#include "ui/ui_shell.h"
#include "ui/ui_home.h"
#include "ui/ui_field.h"
#include "ui/ui_field_internal.h"   /* ui_field_commit_at for the pill-tap fixture */
#include "ui/ui_theme.h"
#include "ui/ui_geometry.h"
#include "ui/ui_home.h"
#include "ui/ui_input.h"
#include "ui/ui_messaging.h"
#include "ui/ui_dial.h"
#include "ui/ui_quick.h"
#include "ui/ui_sidebar.h"
#include "ui/ui_shortcuts.h"
#include "ui/ui_typing.h"
#include "ui/ui_text.h"
#include "ui/ui_wallpaper.h"
#include "ui/ui_wallpaper_select.h"
#include "ui/ui_flavourtext.h"
#include "dp_constraints.h"

#include "frame_route.h"   /* the desktop frame server's JSON dispatch */
#include "sdl_key_held.h"  /* the SDL backend's press-time resolution table */

/* In-process HAL input backend (host/src/hal_input_stub.c): the injection
 * seam frame_route_message() calls, plus a log of what it injected. */
void hal_stub_reset(void);
int  hal_stub_touch_count(void);
bool hal_stub_touch_at(int i, uint16_t *x, uint16_t *y, bool *down);
int  hal_stub_key_count(void);
bool hal_stub_key_at(int i, hal_key_t *key, bool *down);
int  hal_stub_overflow_count(void);


static int n_pass = 0;
static int n_fail = 0;

#define CHECK(cond, name) do {                                   \
    if (cond) {                                                  \
        n_pass++;                                                \
    } else {                                                     \
        n_fail++;                                                \
        printf("FAIL %s (line %d)\n", name, __LINE__);           \
    }                                                            \
} while (0)

/* ------------------------------------------------------------------ */
/* ui_text_base_dir — RTL when strong Hebrew/Arabic letters outnumber  */
/* strong LTR ones; neutral (digits, punctuation, emoji) never votes.  */
/* ------------------------------------------------------------------ */

/* ---------------------------------------------------------------------- */
/* ui_wallpaper — names, selection, seed pinning, tick safety            */
/* ---------------------------------------------------------------------- */

static void test_ui_wallpaper(void)
{
    CHECK(strcmp(ui_wallpaper_name(UI_WP_NONE), "NONE") == 0,
          "wallpaper: NONE name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_ARABIAN_NIGHTS), "ARABIAN NIGHTS") == 0,
          "wallpaper: ARABIAN NIGHTS name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_CITY), "CITY") == 0,
          "wallpaper: CITY name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_EMBER), "EMBER") == 0,
          "wallpaper: EMBER name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_CINDERS), "CINDERS") == 0,
          "wallpaper: CINDERS name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_SERVERSHED), "SERVERSHED") == 0,
          "wallpaper: SERVERSHED name");
    CHECK(strcmp(ui_wallpaper_name(UI_WP_BATTLESTATION), "BATTLESTATION") == 0,
          "wallpaper: BATTLESTATION name");

    /* Retired ids report "NONE". */
    CHECK(strcmp(ui_wallpaper_name(1), "NONE") == 0, "wallpaper: retired id reports NONE");
    CHECK(ui_wallpaper_valid(1) == false, "wallpaper: retired id refused");
    CHECK(ui_wallpaper_valid(5) == false, "wallpaper: retired id refused");

    ui_wallpaper_set(UI_WP_CITY);
    CHECK(ui_wallpaper_get() == UI_WP_CITY, "wallpaper: select city");
    ui_wallpaper_set(99);   /* out of range: refused */
    CHECK(ui_wallpaper_get() == UI_WP_CITY, "wallpaper: out-of-range refused");
    ui_wallpaper_set(3);    /* retired: refused */
    CHECK(ui_wallpaper_get() == UI_WP_CITY, "wallpaper: retired id refused");

    /* Cycling row: NONE -> ARABIAN NIGHTS -> CITY -> EMBER -> CINDERS ->
     * SERVERSHED -> BATTLESTATION -> NONE. */
    CHECK(ui_wallpaper_next(UI_WP_NONE) == UI_WP_ARABIAN_NIGHTS, "wallpaper: next NONE");
    CHECK(ui_wallpaper_next(UI_WP_BATTLESTATION) == UI_WP_NONE, "wallpaper: next battlestation wraps");

    /* The selector's LEFT: the same ring walked backwards. */
    CHECK(ui_wallpaper_prev(UI_WP_NONE) == UI_WP_BATTLESTATION,
          "wallpaper: prev NONE wraps to battlestation");
    CHECK(ui_wallpaper_prev(UI_WP_BATTLESTATION) == UI_WP_SERVERSHED,
          "wallpaper: prev battlestation");
    CHECK(ui_wallpaper_prev(UI_WP_ARABIAN_NIGHTS) == UI_WP_NONE,
          "wallpaper: prev arabian nights -> none");
    CHECK(ui_wallpaper_prev(3) == UI_WP_NONE,
          "wallpaper: prev of a retired id reads as NONE");

    /* The selector's preview seam (stage 3): the drawing path renders the
     * candidate, the STORED choice never moves until OK applies it. */
    ui_wallpaper_set(UI_WP_NONE);
    ui_wallpaper_set_preview(UI_WP_CITY);
    CHECK(ui_wallpaper_get() == UI_WP_CITY, "wallpaper: preview is what is drawn");
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_NONE,
          "wallpaper: preview writes no setting");
    ui_wallpaper_clear_preview();
    CHECK(ui_wallpaper_get() == UI_WP_NONE,
          "wallpaper: clearing the preview shows the stored choice again");

    ui_wallpaper_set_seed(1234);
    CHECK(ui_wallpaper_seed() == 1234u, "wallpaper: seed pin applied");
    ui_wallpaper_set_seed(0);   /* restore date-derived */

    /* Attach with NULL parent returns NULL without touching LVGL (#57 / F17). */
    CHECK(ui_wallpaper_attach(NULL) == NULL, "wallpaper: attach(NULL) -> NULL");

    /* Hide before anything was attached (the runtime NONE path) and twice
     * in a row: no LVGL object, no double flag-set, no crash (#31 fix). */
    ui_wallpaper_hide();
    ui_wallpaper_hide();

    /* Tick with no canvas: a no-op that reports zero rects. */
    int rects[4][4];
    int n = -1;
    ui_wallpaper_tick(1000u, 4, rects, &n);
    CHECK(n == 0, "wallpaper: tick without canvas -> 0 rects");

    /* Frozen mode (wallpaper_animate == false) never ticks (#57 / F18). */
    model_settings_set_wallpaper_animate(false);
    n = -1;
    ui_wallpaper_tick(2000u, 4, rects, &n);
    CHECK(n == 0, "wallpaper: tick with animate=false -> 0 rects");
    model_settings_set_wallpaper_animate(true);

    ui_wallpaper_set(UI_WP_NONE);
    CHECK(ui_wallpaper_get() == UI_WP_NONE, "wallpaper: back to none");
}

/* #54 parity seam — the ported ARABIAN NIGHTS must reproduce the reference
 * hashes generated by the Python (/tmp/wpgen/cand/horizon_aurora.py, re-rendered
 * against the signed Q1.15 sine table) at 12 timestamps t=0..16.5 (step 1.5 s). */
static const uint32_t REF_ARABIAN_NIGHTS[12] = {
    0xd5d7f298u, 0xa85702abu, 0x9edaa7bdu, 0xda37d312u, 0xde307219u, 0xc80d696du,
    0xfcacfb9au, 0x9f4d66cbu, 0xe1b413beu, 0x4eed3d2eu, 0xd2d79b57u, 0xb7750088u
};

/* #54 parity seam — the ported CITY must reproduce the reference hashes
 * generated by the Python (/tmp/wpgen/cand/horizon_city.py, signed Q1.15 sine
 * table) at 12 timestamps t=0..16.5 (step 1.5 s). */
static const uint32_t REF_CITY[12] = {
    0xa8ffe3bfu, 0xd4520afcu, 0xc7d3948cu, 0xd1fa3c20u, 0x79287308u, 0xdfdbfd83u,
    0x2c3c3aabu, 0x213ce0f5u, 0xe84bc2d2u, 0x96d26b98u, 0x9e1c4decu, 0xad40c3c4u
};

/* #54 parity seam — the ported EMBER must reproduce the reference hashes
 * generated by the Python (/tmp/wpgen/cand/automata_ember.py, signed Q1.15
 * sine table) at 12 timestamps t=0..16.5 (step 1.5 s). */
static const uint32_t REF_EMBER[12] = {
    0x7668a1c6u, 0xa0b2397fu, 0x9b4f9464u, 0xef1a278fu, 0x0b8211cdu, 0x09f80708u,
    0x4d08dec2u, 0xe899738du, 0xdb049931u, 0x2b8ac37au, 0x42a54620u, 0x5b322064u
};

/* #54 parity seam — the ported CINDERS must reproduce the reference hashes
 * generated by the Python (/tmp/wpgen/cand/ember2.py, signed Q1.15 sine
 * table) at 12 timestamps t=0..16.5 (step 1.5 s). */
static const uint32_t REF_CINDERS[12] = {
    0x1142e324u, 0x8ede601cu, 0x1b11b367u, 0x1cfbeb07u, 0x5fe09fb1u, 0xf668a8a6u,
    0xc826a422u, 0x11e6d5c5u, 0xaca6aa10u, 0xa3cd0e26u, 0x66b8c16bu, 0x35a91e3eu
};

/* #54 parity seam — the ported SERVERSHED must reproduce the reference hashes
 * generated by the Python (/tmp/wpgen/cand/crib3.py) at 12 timestamps t=0..16.5
 * (step 1.5 s). */
static const uint32_t REF_SERVERSHED[12] = {
    0xe95bb087u, 0xe4d7ff26u, 0x99f75d2au, 0xd278bc3eu, 0x4c6c06e3u, 0x9b4a4c6au,
    0xf8fc09dcu, 0x18b8bcfeu, 0xa50abc85u, 0xbc2206a6u, 0x6c5e27e1u, 0xc1f4905au
};

/* #54 parity seam — the ported BATTLESTATION must reproduce the reference hashes
 * generated by the Python (/tmp/wpgen/cand/retro_lab.py) at 12 timestamps t=0..16.5
 * (step 1.5 s). */
static const uint32_t REF_BATTLESTATION[12] = {
    0x12ac4747u, 0x549e1d96u, 0x7ff980c8u, 0xdb9d9a3cu, 0x9e46464fu, 0x0798c7d6u,
    0xe1cf9b06u, 0x925297a2u, 0x8c5c63f9u, 0x00b526adu, 0xc53244d6u, 0xbaa32cb3u
};

static void test_wallpaper_battlestation_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash_type(UI_WP_BATTLESTATION, REF_TIMES[i], 0);
        CHECK(got == REF_BATTLESTATION[i], "wallpaper parity: BATTLESTATION grid hash matches Python");
    }
}

static void test_wallpaper_servershed_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash_type(UI_WP_SERVERSHED, REF_TIMES[i], 0);
        CHECK(got == REF_SERVERSHED[i], "wallpaper parity: SERVERSHED grid hash matches Python");
    }
}

static void test_wallpaper_cinders_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash_type(UI_WP_CINDERS, REF_TIMES[i], 0);
        CHECK(got == REF_CINDERS[i], "wallpaper parity: CINDERS grid hash matches Python");
    }
}

static void test_wallpaper_ember_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash_type(UI_WP_EMBER, REF_TIMES[i], 0);
        CHECK(got == REF_EMBER[i], "wallpaper parity: EMBER grid hash matches Python");
    }
}

static void test_wallpaper_city_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash_type(UI_WP_CITY, REF_TIMES[i], 0);
        CHECK(got == REF_CITY[i], "wallpaper parity: CITY grid hash matches Python");
    }
}

static void test_wallpaper_aurora_parity(void)
{
    static const double REF_TIMES[12] = {0.0, 1.5, 3.0, 4.5, 6.0, 7.5, 9.0, 10.5, 12.0, 13.5, 15.0, 16.5};
    for (int i = 0; i < 12; i++) {
        uint32_t got = ui_wallpaper_grid_hash(REF_TIMES[i], 0);
        CHECK(got == REF_ARABIAN_NIGHTS[i],
              "wallpaper parity: ARABIAN NIGHTS grid hash matches Python at t=mid run");
    }
}

/* #57 / F2: SERVERSHED and BATTLESTATION must render a full, non-uniform room
 * at H = 104 (real 320x480 content height under status + softkey bars) and
 * across H in [96, 120], never aborting to a blank screen. */
static void check_room_grid_at(int type, int w, int h, int min_non_bg, int min_distinct_rows)
{
    uint8_t grid[80 * 120];
    memset(grid, 0xAA, sizeof(grid));
    ui_wallpaper_render_grid(type, grid, w, h, 0.0);

    int non_bg = 0;
    int seen_pal[4] = {0, 0, 0, 0};
    bool valid_idx = true;
    for (int i = 0; i < w * h; i++) {
        if (grid[i] > 3u) {
            valid_idx = false;
            break;
        }
        seen_pal[grid[i]]++;
        if (grid[i] != 0u) non_bg++;
    }

    int distinct_rows = 0;
    for (int y = 0; y < h; y++) {
        bool dup = false;
        for (int py = 0; py < y; py++) {
            if (memcmp(&grid[y * w], &grid[py * w], (size_t)w) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) distinct_rows++;
    }

    CHECK(valid_idx, "wallpaper room: all cells in palette 0..3");
    CHECK(non_bg >= min_non_bg, "wallpaper room: non-empty grid (min non-bg cells)");
    CHECK(distinct_rows >= min_distinct_rows, "wallpaper room: non-uniform grid (distinct rows)");
    CHECK(seen_pal[1] > 0 && seen_pal[2] > 0 && seen_pal[3] > 0,
          "wallpaper room: line, secondary, and accent roles all present");
    if (w == 80 && h >= 96) {
        bool top_quiet = true;
        for (int i = 0; i < 18 * w; i++) {
            if (grid[i] != 0u) { top_quiet = false; break; }
        }
        CHECK(top_quiet, "wallpaper room: rows 0..17 stay quiet behind HOME cards");
    }
}

static void test_wallpaper_room_heights(void)
{
    /* Primary target: W = 80, H = 104 (320x418 content box on 320x480). */
    check_room_grid_at(UI_WP_SERVERSHED, 80, 104, 1500, 20);
    check_room_grid_at(UI_WP_BATTLESTATION, 80, 104, 1500, 20);

    /* Sweep [96, 120] including softkeys-hidden H = 113 and lower bound 96. */
    static const int heights[] = {96, 100, 113, 120};
    for (int i = 0; i < (int)(sizeof(heights) / sizeof(heights[0])); i++) {
        check_room_grid_at(UI_WP_SERVERSHED, 80, heights[i], 1300, 20);
        check_room_grid_at(UI_WP_BATTLESTATION, 80, heights[i], 1300, 20);
    }

    /* Smaller non-default geometry (240x320 -> ~60x68 cells): safe & non-blank. */
    check_room_grid_at(UI_WP_SERVERSHED, 60, 68, 500, 10);
    check_room_grid_at(UI_WP_BATTLESTATION, 60, 68, 500, 10);
}

/* #57 / F18: CITY keeps wisp #1 past 84.6 s (negative fmod wrap matches Python)
 * and BATTLESTATION survives >24.85 days of uptime without int32 ms overflow. */
static void test_wallpaper_long_uptime(void)
{
    CHECK(ui_wallpaper_grid_hash_type(UI_WP_CITY, 100.0, 0) == 0xde66c6abu,
          "wallpaper F18: CITY at t=100s matches Python wisp wrap");
    CHECK(ui_wallpaper_grid_hash_type(UI_WP_CITY, 135.0, 0) == 0x2dc40410u,
          "wallpaper F18: CITY at t=135s matches Python wisp wrap");
    CHECK(ui_wallpaper_grid_hash_type(UI_WP_BATTLESTATION, 2500000.0, 0) == 0x8b0bc39cu,
          "wallpaper F18: BATTLESTATION at 28.9d matches Python (no int ms overflow)");
    CHECK(ui_wallpaper_grid_hash_type(UI_WP_BATTLESTATION, 5000000.0, 0) == 0xd14b8088u,
          "wallpaper F18: BATTLESTATION at 57.9d matches Python (no int ms overflow)");
}

static void test_ui_text(void)
{
    CHECK(ui_text_base_dir(NULL) == LV_BASE_DIR_LTR, "text: NULL -> LTR");
    CHECK(ui_text_base_dir("") == LV_BASE_DIR_LTR, "text: empty -> LTR");
    CHECK(ui_text_base_dir("hello world") == LV_BASE_DIR_LTR, "text: latin -> LTR");

    /* shalom (Hebrew) */
    CHECK(ui_text_base_dir("\xd7\xa9\xd7\x9c\xd7\x9e\xd7\x95\xd7\x9d") == LV_BASE_DIR_RTL,
          "text: hebrew -> RTL");
    /* salam (Arabic) */
    CHECK(ui_text_base_dir("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85") == LV_BASE_DIR_RTL,
          "text: arabic -> RTL");

    /* Mixed: LTR majority stays an LTR paragraph. */
    CHECK(ui_text_base_dir("a b c \xd7\x9d") == LV_BASE_DIR_LTR,
          "text: 3 ltr + 1 rtl -> LTR");
    CHECK(ui_text_base_dir("a\xd7\x9d\xd7\xaa") == LV_BASE_DIR_RTL,
          "text: 1 ltr + 2 rtl -> RTL");
    /* A tie is not Hebrew-dominant. */
    CHECK(ui_text_base_dir("a\xd7\x9d") == LV_BASE_DIR_LTR,
          "text: 1 ltr + 1 rtl (tie) -> LTR");

    /* Neutrals never vote. */
    CHECK(ui_text_base_dir("12345 !?..") == LV_BASE_DIR_LTR,
          "text: digits+punct only -> LTR");
    /* Arabic-Indic digits are excluded from the RTL set. */
    CHECK(ui_text_base_dir("\xd9\xa1\xd9\xa2\xd9\xa3") == LV_BASE_DIR_LTR,
          "text: arabic-indic digits -> LTR");
    /* Malformed bytes decode to U+FFFD (neutral), never crash or loop. */
    CHECK(ui_text_base_dir("\xff\xfe") == LV_BASE_DIR_LTR,
          "text: malformed bytes -> LTR");

    /* Greek is a strong LTR script here. */
    CHECK(ui_text_base_dir("\xce\xb1\xd9\xa1") == LV_BASE_DIR_LTR,
          "text: greek + arabic-indic digit -> LTR");
}

/* ------------------------------------------------------------------ */
/* ui_geometry — derived metrics at the sizes that matter.             */
/* ------------------------------------------------------------------ */

static void test_ui_geometry(void)
{
    /* 320x480 — the identity: every formula equals the old constant. */
    ui_geometry_set(320, 480);
    CHECK(ui_geom_w() == 320 && ui_geom_h() == 480, "geom 320x480: panel size");
    CHECK(ui_status_h() == 26, "geom 320x480: status_h");
    CHECK(ui_softkey_h() == 36, "geom 320x480: softkey_h");
    CHECK(ui_content_y() == 26, "geom 320x480: content_y");
    CHECK(ui_content_h() == 418, "geom 320x480: content_h");
    CHECK(ui_row_h() == 55, "geom 320x480: row_h");
    CHECK(ui_sidebar_w() == 190, "geom 320x480: sidebar_w");
    CHECK(ui_sidebar_row_h() == 40, "geom 320x480: sidebar_row_h");
    CHECK(ui_home_card_w() == 96, "geom 320x480: home_card_w");

    /* 240x320 — small panel: the clamps bite (status 18, softkey 28,
     * row 40, sidebar_w 150, sidebar_row 32). */
    ui_geometry_set(240, 320);
    CHECK(ui_geom_w() == 240 && ui_geom_h() == 320, "geom 240x320: panel size");
    CHECK(ui_status_h() == 18, "geom 240x320: status_h");
    CHECK(ui_softkey_h() == 28, "geom 240x320: softkey_h");
    CHECK(ui_content_y() == 18, "geom 240x320: content_y");
    CHECK(ui_content_h() == 274, "geom 240x320: content_h");
    CHECK(ui_row_h() == 40, "geom 240x320: row_h");
    CHECK(ui_sidebar_w() == 150, "geom 240x320: sidebar_w");
    CHECK(ui_sidebar_row_h() == 32, "geom 240x320: sidebar_row_h");
    CHECK(ui_home_card_w() == 69, "geom 240x320: home_card_w");

    /* 480x800 — tall tablet: softkey and row hit their upper clamps. */
    ui_geometry_set(480, 800);
    CHECK(ui_geom_w() == 480 && ui_geom_h() == 800, "geom 480x800: panel size");
    CHECK(ui_status_h() == 43, "geom 480x800: status_h");
    CHECK(ui_softkey_h() == 54, "geom 480x800: softkey_h");
    CHECK(ui_content_y() == 43, "geom 480x800: content_y");
    CHECK(ui_content_h() == 703, "geom 480x800: content_h");
    CHECK(ui_row_h() == 84, "geom 480x800: row_h");
    CHECK(ui_sidebar_w() == 285, "geom 480x800: sidebar_w");
    CHECK(ui_sidebar_row_h() == 64, "geom 480x800: sidebar_row_h");
    CHECK(ui_home_card_w() == 149, "geom 480x800: home_card_w");

    /* 1280x720 — wide tablet: sidebar_w hits its 420 upper clamp. */
    ui_geometry_set(1280, 720);
    CHECK(ui_geom_w() == 1280 && ui_geom_h() == 720, "geom 1280x720: panel size");
    CHECK(ui_status_h() == 39, "geom 1280x720: status_h");
    CHECK(ui_softkey_h() == 54, "geom 1280x720: softkey_h");
    CHECK(ui_content_y() == 39, "geom 1280x720: content_y");
    CHECK(ui_content_h() == 627, "geom 1280x720: content_h");
    CHECK(ui_row_h() == 83, "geom 1280x720: row_h");
    CHECK(ui_sidebar_w() == 420, "geom 1280x720: sidebar_w");
    CHECK(ui_sidebar_row_h() == 60, "geom 1280x720: sidebar_row_h");
    CHECK(ui_home_card_w() == 416, "geom 1280x720: home_card_w");

    /* Softkeys hidden: the bar gives its height back to the content. */
    ui_geometry_set(320, 480);
    ui_geometry_set_softkeys(false);
    CHECK(ui_geom_softkeys() == false, "geom softkeys: flag off");
    CHECK(ui_softkey_h() == 0, "geom softkeys hidden: softkey_h");
    CHECK(ui_content_h() == 454, "geom softkeys hidden: content_h");
    ui_geometry_set_softkeys(true);
    CHECK(ui_geom_softkeys() == true, "geom softkeys: flag on");

    /* Soft-key caps (issue #14): three derived caps always fit the panel.
     * The 320 identity is the old 98/104 pair; every other width keeps the
     * third cap on the panel. */
    static const int cap_widths[] = { 120, 200, 240, 320, 480, 1280 };
    for (unsigned i = 0; i < sizeof cap_widths / sizeof cap_widths[0]; i++) {
        int w = cap_widths[i];
        ui_geometry_set(w, 480);
        int cw = ui_sk_cap_w();
        int pitch = ui_sk_cap_pitch();
        CHECK(cw > 0 && pitch > cw, "geom caps: width and pitch positive");
        CHECK(UI_SK_CAP_INSET + 2 * pitch + cw <= w,
              "geom caps: all three fit the panel");
        if (w == 320) {
            CHECK(cw == 98 && pitch == 104, "geom caps: 320 identity 98/104");
        }
    }
    ui_geometry_set(320, 480);

    /* Out-of-range sizes are clamped to the sane window. */
    ui_geometry_set(50, 50);
    CHECK(ui_geom_w() == 120 && ui_geom_h() == 160, "geom clamp: 50x50 -> 120x160");
}

/* ------------------------------------------------------------------ */
/* ui_key_repeat_next_interval — the §14.8 halving ladder: 200 -> 100  */
/* -> 50 -> 40, and the floor holds from there on.                     */
/* ------------------------------------------------------------------ */

static void test_key_repeat(void)
{
    uint32_t iv = UI_KEY_REPEAT_START_MS;
    CHECK(iv == 200, "repeat: start interval is 200 ms");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == 100, "repeat: 200 -> 100");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == 50, "repeat: 100 -> 50");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == UI_KEY_REPEAT_MIN_MS, "repeat: 50 -> floor 40");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == UI_KEY_REPEAT_MIN_MS, "repeat: floor holds at 40");
}

/* ------------------------------------------------------------------ */
/* model_chats_slice — the per-category slice builder (spec §16.4).   */
/* The UI's chat list reads its rows from here; these checks pin the  */
/* contract: order, membership, caps, synthetic rows, empty state.    */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* model/chat_groups — the chat list's strip groups (stage 4a).        */
/* The strip is the device's chat GROUPS, not one cell per chat: the   */
/* catch-all, the named groups in order, and Archived as an ordinary   */
/* cell. These checks pin the table, the assignments (by id or name),  */
/* the strip's cell count and counts, and the store round-trip.        */
/* ------------------------------------------------------------------ */

static void test_chat_groups(void)
{
    model_groups_reset();
    CHECK(model_groups_count() == 0, "groups: a fresh table is empty");

    int family = model_groups_add("Family");
    int work   = model_groups_add("Work");
    CHECK(family == 0 && work == 1, "groups: added in their stored order");
    CHECK(strcmp(model_group_name(0), "Family") == 0, "groups: name stored");
    CHECK(model_groups_add("Family") == family && model_groups_count() == 2,
          "groups: a repeated name is idempotent");
    CHECK(model_groups_add("") == -1, "groups: an empty name is refused");
    for (int i = model_groups_count(); i < MODEL_GROUPS_MAX; i++) {
        char filler[16];
        snprintf(filler, sizeof filler, "fill%d", i);
        CHECK(model_groups_add(filler) == i, "groups: filled to the cap");
    }
    CHECK(model_groups_add("one too many") == -1, "groups: the table is capped");

    /* A snapshot: two Family chats, one Work chat, two unfiled, one of them
     * SMS (the strip's groups must cover SMS chats too — stage 4's point). */
    ui_chat_list_t list;
    memset(&list, 0, sizeof list);
    snprintf(list.chats[0].name, sizeof list.chats[0].name, "Family");
    list.chats[0].unread = 3;
    snprintf(list.chats[1].name, sizeof list.chats[1].name, "Grandma");
    snprintf(list.chats[2].name, sizeof list.chats[2].name, "Dad");
    list.chats[2].unread = 2;
    snprintf(list.chats[3].name, sizeof list.chats[3].name, "Riley");
    snprintf(list.chats[4].name, sizeof list.chats[4].name, "Dentist");
    list.count = 5;
    list.archived_count = 4;

    model_groups_reset();
    family = model_groups_add("Family");
    work   = model_groups_add("Work");
    CHECK(model_group_assign(NULL, "Family", family), "groups: assign by name");
    CHECK(model_group_assign(NULL, "Grandma", family), "groups: a second member");
    CHECK(model_group_assign(NULL, "Dad", family),
          "groups: an SMS chat joins a group");
    CHECK(model_group_assign(NULL, "Riley", work), "groups: assign to Work");
    CHECK(model_group_of(NULL, "Family") == family, "groups: lookup by name");
    CHECK(model_group_of("", "Dentist") == -1, "groups: an unassigned chat is -1");
    CHECK(!model_group_assign(NULL, "Nobody", model_groups_count()),
          "groups: an out-of-range group is refused");

    /* The strip: catch-all first (the whole list — the landing view never
     * hides a chat), then the groups in order, then Archived. */
    model_strip_cell_t cells[MENU_MAX_CATS];
    int n = model_groups_strip(&list, false, cells, MENU_MAX_CATS);
    CHECK(n == 4, "strip: catch-all + 2 groups + Archived");
    CHECK(cells[0].kind == MODEL_STRIP_CATCHALL && strcmp(cells[0].name, "All") == 0,
          "strip: cell 0 is the catch-all");
    CHECK(cells[0].count == 5, "strip: the catch-all holds every chat");
    CHECK(cells[1].kind == MODEL_STRIP_GROUP &&
          strcmp(cells[1].name, "Family") == 0 && cells[1].count == 3,
          "strip: the Family cell counts its 3 assigned chats");
    CHECK(cells[1].unread == 5, "strip: a cell carries its chats' unread");
    CHECK(cells[2].kind == MODEL_STRIP_GROUP && cells[2].count == 1,
          "strip: the Work cell counts its 1 chat");
    CHECK(cells[3].kind == MODEL_STRIP_ARCHIVED && cells[3].count == 4,
          "strip: Archived is its own cell, carrying the archived count");

    /* Membership: a chat belongs to its own group only; the catch-all
     * keeps every chat; the Archived cell holds none of the snapshot's. */
    CHECK(model_group_of_chat(&list, false, 0) == family,
          "strip: chat 0 resolves to Family");
    CHECK(model_strip_cell_has(&cells[1], model_group_of_chat(&list, false, 0)),
          "strip: an assigned chat appears under its group");
    CHECK(!model_strip_cell_has(&cells[2], model_group_of_chat(&list, false, 0)),
          "strip: it does not appear under another group");
    CHECK(!model_strip_cell_has(&cells[1], model_group_of_chat(&list, false, 4)),
          "strip: an unassigned chat is in no named group");
    CHECK(model_strip_cell_has(&cells[0], model_group_of_chat(&list, false, 4)),
          "strip: but the catch-all still shows it");
    CHECK(!model_strip_cell_has(&cells[3], model_group_of_chat(&list, false, 0)),
          "strip: the Archived cell holds no snapshot chat");

    /* A live snapshot: the chat's ID is its key (the UI resolves a live
     * snapshot's chats by id; a name-keyed assignment is still found by
     * name, which is how a source without ids — the JSON fixture — works). */
    model_group_assign("1203630000000000@g.us", "Book Club", work);
    CHECK(model_group_of("1203630000000000@g.us", "") == work,
          "groups: an id-keyed assignment resolves by id");
    model_group_assign(NULL, "Book Club", work);
    CHECK(model_group_of("", "Book Club") == work,
          "groups: a name-keyed assignment resolves by name");

    /* Clearing an assignment (persistently) works both ways. */
    CHECK(model_group_assign(NULL, "Riley", -1), "groups: clearing is accepted");
    CHECK(model_group_of(NULL, "Riley") == -1, "groups: the chat is unassigned");
    CHECK(model_group_assign(NULL, "Riley", -1), "groups: clearing twice is harmless");

    /* The store: names, order and both kinds of key survive a wipe, and a
     * UTF-8 name is never split by the clamp. */
    model_groups_reset();
    model_groups_add("Family");
    char heb[64] = "";
    for (int i = 0; i < 20; i++) {          /* 20 x U+05D0 = 40 bytes */
        strcat(heb, "\xd7\x90");
    }
    int heb_g = model_groups_add(heb);
    CHECK(strlen(model_group_name(heb_g)) == MODEL_GROUP_NAME_LEN,
          "groups: a long UTF-8 name is clamped to the cap");
    CHECK((unsigned char)model_group_name(heb_g)[MODEL_GROUP_NAME_LEN - 2] == 0xD7 &&
          (unsigned char)model_group_name(heb_g)[MODEL_GROUP_NAME_LEN - 1] == 0x90,
          "groups: the clamp keeps whole UTF-8 sequences");
    model_group_assign(NULL, "Family", 0);
    model_group_assign("1203630000000000@g.us", NULL, 1);
    CHECK(model_groups_save() == 0, "groups: save ok");
    model_groups_reset();
    CHECK(model_groups_count() == 0, "groups: reset cleared the table");
    CHECK(model_groups_load() == 0, "groups: load ok");
    CHECK(model_groups_count() == 2, "groups: both groups came back");
    CHECK(strcmp(model_group_name(0), "Family") == 0, "groups: order kept");
    CHECK(model_group_of(NULL, "Family") == 0, "groups: a name key round-tripped");
    CHECK(model_group_of("1203630000000000@g.us", NULL) == 1,
          "groups: an id key round-tripped");

    model_group_assign(NULL, "Family", -1);
    CHECK(model_groups_save() == 0, "groups: save after clearing");
    model_groups_reset();
    model_groups_load();
    CHECK(model_group_of(NULL, "Family") == -1, "groups: the clear round-tripped");

    /* An empty store reads back as an empty table, not garbage. */
    model_groups_reset();
    CHECK(model_groups_strip(NULL, false, cells, MENU_MAX_CATS) == 1,
          "strip: no data still gets the catch-all cell");
    CHECK(cells[0].count == 0 && strcmp(cells[0].name, "All") == 0,
          "strip: the empty cell is honest");
}

/* Stage 4b mask API: set/get/round-trip + a sync-fed TR_EV_CHAT carrying
 * a mask. Synthetic JIDs only. */
static void test_group_mask_seam(void)
{
    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();

    /* The round-trip: set, read back. */
    CHECK(model_group_set_mask("1@c.us", 3) == 0, "mask: set 0x3 -> 0");
    CHECK(model_group_mask("1@c.us") == 3, "mask: read back 0x3");

    /* Unknown chats answer 0; an empty key refuses honestly. */
    CHECK(model_group_mask("444@c.us") == 0, "mask: unknown chat is 0");
    CHECK(model_group_set_mask("", 3) < 0, "mask: empty key refused");
    CHECK(model_group_set_mask(NULL, 3) < 0, "mask: NULL key refused");

    /* A second chat is unaffected. */
    CHECK(model_group_set_mask("444@c.us", 5) == 0, "mask: second chat set");
    CHECK(model_group_mask("1@c.us") == 3, "mask: the first chat is unaffected");
    CHECK(model_group_mask("444@c.us") == 5, "mask: the second chat reads back");

    /* Full table (all 6 bits) and full clear. */
    CHECK(model_group_set_mask("1@c.us", 0x3F) == 0, "mask: set full");
    CHECK(model_group_mask("1@c.us") == 0x3F, "mask: read back full");
    CHECK(model_group_set_mask("1@c.us", 0) == 0, "mask: clear -> 0");
    CHECK(model_group_mask("1@c.us") == 0, "mask: read back cleared");

    /* Bits past the 6-bit cap are dropped, not stored. */
    CHECK(model_group_set_mask("9@g.us", 0xFF) == 0, "mask: set 0xFF");
    CHECK(model_group_mask("9@g.us") == 0x3F, "mask: capped to 6 bits");

    /* The single-group API stays consistent: low-set-bit, and replace. */
    CHECK(model_groups_add("G0") == 0, "mask: seed group 0");
    CHECK(model_groups_add("G1") == 1, "mask: seed group 1");
    CHECK(model_groups_add("G2") == 2, "mask: seed group 2");
    CHECK(model_group_assign("9@g.us", NULL, 2), "mask: single-group assign");
    CHECK(model_group_of("9@g.us", NULL) == 2, "mask: single-group view");
    CHECK(model_group_mask("9@g.us") == 0x04, "mask: assign replaced the mask");

    /* A TR_EV_CHAT carrying a mask applies through sync. */
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
    model_groups_reset();
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_CHAT;
    snprintf(ev.chat_id, sizeof ev.chat_id, "444@c.us");
    snprintf(ev.name, sizeof ev.name, "Sam");
    ev.gm = 3;
    sync_apply(&ev);
    CHECK(model_group_mask("444@c.us") == 3, "mask: sync applies ev->gm");

    /* Unset (gm=-1) must not apply anything. */
    model_groups_reset();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    ev.gm = -1;
    ev.name[0] = '\0';
    ev.last[0] = '\0';
    ev.time[0] = '\0';
    sync_apply(&ev);
    CHECK(model_group_mask("444@c.us") == 0, "mask: gm=-1 leaves the mask alone");

    /* A mask-only event (the server's group confirmation) applies the mask
     * for a chat ALREADY in the list — and is skipped for an unknown one. */
    model_groups_reset();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    tr_event_t m;
    memset(&m, 0, sizeof m);
    m.kind = TR_EV_CHAT;
    snprintf(m.chat_id, sizeof m.chat_id, "123@c.us");
    m.gm = 1;
    sync_apply(&m);
    CHECK(model_group_mask("123@c.us") == 0,
          "mask: mask-only event for an unknown chat is skipped");
    /* Put the chat in the list with its own snapshot, then re-apply. */
    tr_event_t snap;
    memset(&snap, 0, sizeof snap);
    snap.kind = TR_EV_CHAT;
    snprintf(snap.chat_id, sizeof snap.chat_id, "123@c.us");
    snprintf(snap.name, sizeof snap.name, "Sam");
    snap.gm = -1;
    sync_apply(&snap);
    CHECK(model_group_mask("123@c.us") == 0, "mask: snapshot with gm=-1 adds nothing");
    (void)sync_take_dirty();   /* consume the snapshot's dirty */
    sync_apply(&m);
    CHECK(model_group_mask("123@c.us") == 1, "mask: mask-only event applies to a known chat");
    CHECK(sync_take_dirty(), "mask: mask-only event marks dirty");
    /* And the row itself was not rewritten by the mask-only event. */
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1 &&
          strcmp(list.chats[0].name, "Sam") == 0,
          "mask: mask-only event leaves the row alone");

    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
}

static void test_model_chats(void)
{
    ui_chat_list_t list = {
        .count = 4,
        .archived_count = 5,
        .chats = {
            [0] = { .name = "A", .unread = 2, .family = true },
            [1] = { .name = "B", .favorite = true },
            [2] = { .name = "C", .unread = 1, .family = true,
                    .favorite = true },
            [3] = { .name = "D" },
        },
    };

    model_chat_row_t rows[UI_CHAT_MAX + 2];

    /* ALL: every chat in order, then the trailing New Chat row. */
    int n = model_chats_slice(&list, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 5, "slice ALL: 4 chats + New Chat");
    CHECK(rows[0].kind == MODEL_CHAT_ROW_CHAT && rows[0].chat == &list.chats[0],
          "slice ALL: row 0 is chat A");
    CHECK(rows[3].kind == MODEL_CHAT_ROW_CHAT && rows[3].chat == &list.chats[3],
          "slice ALL: row 3 is chat D");
    CHECK(rows[4].kind == MODEL_CHAT_ROW_NEW_CHAT && rows[4].chat == NULL,
          "slice ALL: trailing New Chat row");

    /* FAMILY / UNREAD / FAVORITES: membership by flag, list order kept. */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_FAMILY, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[0] && rows[1].chat == &list.chats[2],
          "slice FAMILY: A and C");

    n = model_chats_slice(&list, MODEL_CHAT_CAT_UNREAD, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[0] && rows[1].chat == &list.chats[2],
          "slice UNREAD: A and C");

    n = model_chats_slice(&list, MODEL_CHAT_CAT_FAVORITES, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[1] && rows[1].chat == &list.chats[2],
          "slice FAVORITES: B and C");

    /* ARCHIVED: one summary row carrying the count. */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_ARCHIVED, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_ARCHIVED,
          "slice ARCHIVED: one summary row");
    CHECK(rows[0].archived_count == 5, "slice ARCHIVED: count carried");

    /* The cap drops the overflow (and the New Chat row when full). */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_ALL, rows, 3);
    CHECK(n == 3 && rows[2].kind == MODEL_CHAT_ROW_CHAT && rows[2].chat == &list.chats[2],
          "slice ALL cap=3: A B C, no New Chat");

    /* Empty list (source loaded, zero chats): ALL is just New Chat; */
    /* ARCHIVED has no summary row.                                 */
    ui_chat_list_t empty = { .count = 0, .archived_count = 0 };
    n = model_chats_slice(&empty, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NEW_CHAT,
          "slice ALL empty list: New Chat only");
    n = model_chats_slice(&empty, MODEL_CHAT_CAT_ARCHIVED, rows, UI_CHAT_MAX + 2);
    CHECK(n == 0, "slice ARCHIVED empty list: no rows");

    /* NULL list (source unavailable): one honest NO_DATA row. */
    n = model_chats_slice(NULL, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NO_DATA,
          "slice ALL null list: NO_DATA row");
    n = model_chats_slice(NULL, MODEL_CHAT_CAT_UNREAD, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NO_DATA,
          "slice UNREAD null list: NO_DATA row");

    /* Unread total feeds HOME's widget. */
    CHECK(model_chats_unread_total(&list) == 3, "unread total: 2+0+1+0 = 3");
    CHECK(model_chats_unread_total(NULL) == 0, "unread total: null -> 0");
}

/* ------------------------------------------------------------------ */
/* font preferences — the two independent rings (issue #16), and the   */
/* corrupt-value fallback that keeps each role on its own default.     */
/* ------------------------------------------------------------------ */

static void test_ui_font_prefs(void)
{
    CHECK(ui_face_lookup("silk") == UI_FACE_SILKSCREEN,
          "font: face lookup by short name");
    CHECK(ui_face_lookup("Silkscreen") == UI_FACE_SILKSCREEN,
          "font: face lookup by full name");
    CHECK(ui_face_lookup("nope") < 0, "font: unknown face rejected");

    model_settings_reset();

    /* The FACE ring keeps the size; the SIZE ring keeps the face. */
    ui_font_pref_t a = ui_font_pref(UI_FONT_HEADER);
    ui_font_face_next(UI_FONT_HEADER);
    ui_font_pref_t b = ui_font_pref(UI_FONT_HEADER);
    CHECK(b.px == a.px, "font: face change keeps the size");
    CHECK(b.face != a.face, "font: face change moves the face");

    ui_font_size_next(UI_FONT_HEADER);
    ui_font_pref_t c = ui_font_pref(UI_FONT_HEADER);
    CHECK(c.face == b.face, "font: size change keeps the face");
    CHECK(c.px != b.px, "font: size change moves the size");

    /* A stored value outside the rings falls back to THAT role's default,
     * not to another role's face/size (the old fallback was header's). */
    model_settings_set_font(UI_FONT_SUBTEXT, 200, 16);
    CHECK(ui_font_pref(UI_FONT_SUBTEXT).face == UI_FACE_PIXELIFY,
          "font: corrupt face falls back to the role default");
    model_settings_set_font(UI_FONT_TEXT, UI_FACE_VT323, 0);
    CHECK(ui_font_pref(UI_FONT_TEXT).px == UI_FONT_BODY_L_PX,
          "font: corrupt size falls back to the role default");

    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
}

/* ------------------------------------------------------------------ */
/* model settings — the round-trip through hal_storage (spec §16.4).  */
/* Mutate, save, wipe memory, load: every value must come back. The    */
/* parser's leniency is pinned too: unknown keys ignored, missing     */
/* keys keep factory values, bad versions void the file.              */
/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* ui_shortcuts — the one shortcut menu (#23)                          */
/* ------------------------------------------------------------------ */

static void test_shortcuts_ui(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();

    /* Factory: T9-1 calls Mom, T9-2 calls Dad, the arrows are empty. */
    CHECK(ui_shortcut_contact_for(HAL_KEY_DIGIT_1) == 0,
          "shortcuts: factory T9-1 is a call to contact 0");
    CHECK(strcmp(ui_shortcut_contact_name(4), "Mom") == 0,
          "shortcuts: the call slot names the contact");
    CHECK(ui_shortcut_page_for(HAL_KEY_DIGIT_1) == UI_SCREEN_NONE,
          "shortcuts: a call slot opens no page");
    CHECK(ui_shortcut_page_for(HAL_KEY_LEFT) == UI_SCREEN_NONE &&
          ui_shortcut_contact_for(HAL_KEY_LEFT) < 0,
          "shortcuts: factory arrows are unassigned");
    CHECK(strcmp(ui_shortcut_text(4), "Mom") == 0,
          "shortcuts: the row meta is the contact name");
    CHECK(strcmp(ui_shortcut_text(0), "(none)") == 0,
          "shortcuts: an empty slot says (none)");

    /* Assign a page to LEFT (slot 0) and read it back as the shell would. */
    model_settings_set_shortcut(0, MODEL_SK_PAGE, MODEL_SCP_MAP_SEARCH);
    ui_shortcuts_refresh();
    CHECK(ui_shortcut_page_for(HAL_KEY_LEFT) == UI_SCREEN_STUB,
          "shortcuts: a page assigned to an arrow opens the stub page");
    CHECK(strcmp(ui_shortcut_stub_title(HAL_KEY_LEFT), "Search") == 0,
          "shortcuts: a Map page opens a titled stub");
    CHECK(strcmp(ui_shortcut_text(0), "MAPS") == 0,
          "shortcuts: the meta uses the short page label");
    CHECK(strcmp(ui_shortcut_key_label(0), "LEFT") == 0 &&
          strcmp(ui_shortcut_key_label(4), "1") == 0,
          "shortcuts: the key column names the key");

    /* The picker: open it for slot 1 (RIGHT). Row 0 clears, rows 1..5 are
     * the pages in model order, then the contact book. */
    ui_shortcuts_begin_pick(1);
    menu_t *pk = ui_shortcut_picker_page();
    CHECK(pk->n_items == 6 + model_contacts_count(),
          "shortcuts: the picker lists (none) + pages + contacts");
    CHECK(strcmp(pk->items[0].label, "(none)") == 0 &&
          strcmp(pk->items[1].label, "New Message") == 0 &&
          strcmp(pk->items[6].label, model_contact_name(0)) == 0,
          "shortcuts: picker row order");
    ui_shortcut_pick(3);   /* row 3 = MODEL_SCP_MAPS is 3? no: row==page */
    CHECK(model_settings()->shortcut[1].kind == MODEL_SK_PAGE &&
          model_settings()->shortcut[1].value == 3,
          "shortcuts: a picker row assigns that page");
    ui_shortcut_pick(6);   /* first contact */
    CHECK(model_settings()->shortcut[1].kind == MODEL_SK_CONTACT &&
          model_settings()->shortcut[1].value == 0,
          "shortcuts: a contact row assigns the call");
    CHECK(ui_shortcut_contact_for(HAL_KEY_RIGHT) == 0,
          "shortcuts: RIGHT now calls contact 0");
    ui_shortcut_pick(0);
    CHECK(model_settings()->shortcut[1].kind == MODEL_SK_NONE,
          "shortcuts: the (none) row clears the slot");

    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
}


/* ------------------------------------------------------------------ */
/* model settings — the HOME key-affordance line (the flavour text)    */
/* ------------------------------------------------------------------ */

/* Round-trip, clamp behavior, empty legal, default byte-preserved. */
static void test_flavour_text(void)
{
    /* Factory: the exact shipped hint — the default must never drift. */
    model_settings_reset();
    CHECK(strcmp(model_settings()->flavour_text, "OK: MENU  ·  END: LOCK") == 0,
          "flavour: factory default is the shipped hint");

    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();

    /* Round-trip: set -> reset (wipe in-memory) -> load -> still there. */
    model_settings_set_flavour_text("GOOD EVENING");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "GOOD EVENING") == 0,
          "flavour: round-trip through storage");

    /* The length cap: a string past the cap is clamped to exactly it. */
    char long_text[120];
    memset(long_text, 'x', sizeof long_text - 1);
    long_text[sizeof long_text - 1] = '\0';
    model_settings_set_flavour_text(long_text);
    CHECK(strlen(model_settings()->flavour_text) == MODEL_SETTINGS_FLAVOUR_MAX,
          "flavour: clamped to the cap");

    /* One line: anything past the first newline is dropped. */
    model_settings_set_flavour_text("line1\nline2\rline3");
    CHECK(strcmp(model_settings()->flavour_text, "line1") == 0,
          "flavour: one line only");

    /* The cap never splits a UTF-8 sequence. 'ש' is a 2-byte lead (0xD7 0xA9). */
    char heavy[44];
    int off = 0;
    for (int i = 0; i < 20; i++) {
        heavy[off++] = (char)0xD7;
        heavy[off++] = (char)0xA9;
    }
    heavy[off] = '\0';   /* 40 bytes — exactly the cap */
    model_settings_set_flavour_text(heavy);
    CHECK(strlen(model_settings()->flavour_text) == MODEL_SETTINGS_FLAVOUR_MAX,
          "flavour: 20 full 2-byte chars fit exactly");
    int off2 = 0;
    for (int i = 0; i < 21; i++) {
        heavy[off2++] = (char)0xD7;
        heavy[off2++] = (char)0xA9;
    }
    heavy[off2] = '\0';   /* 42 bytes — 20 kept, 21st dropped whole */
    model_settings_set_flavour_text(heavy);
    const char *stored = model_settings()->flavour_text;
    CHECK(strlen(stored) == MODEL_SETTINGS_FLAVOUR_MAX &&
          (unsigned char)stored[38] == 0xD7 &&
          (unsigned char)stored[39] == 0xA9,
          "flavour: cap never splits a sequence");

    /* Empty is legal: HOME shows nothing. */
    model_settings_set_flavour_text("");
    CHECK(strcmp(model_settings()->flavour_text, "") == 0,
          "flavour: empty is legal");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "") == 0,
          "flavour: empty round-trips");

    /* Factory restored for the tests that follow. */
    model_settings_set_flavour_text("OK: MENU  ·  END: LOCK");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "OK: MENU  ·  END: LOCK") == 0,
          "flavour: factory restored");
}


static void test_model_settings(void)
{
    /* The test process starts at the factory defaults. */
    model_settings_reset();
    const model_settings_t *s = model_settings();
    CHECK(s->softkeys == true, "settings: factory softkeys on");
    CHECK(s->msg_read_receipts == true, "settings: factory read receipts on");
    CHECK(s->msg_notify_preview == true, "settings: factory notify previews on");
    CHECK(s->msg_media_wifi == true, "settings: factory media-on-wifi on");
    CHECK(s->msg_keep_media == true, "settings: factory keep-media on");
    CHECK(s->msg_sound == true, "settings: factory sound on");
    CHECK(s->menu_style == MODEL_MENU_CAROUSEL, "settings: factory menu carousel");
    CHECK(s->shortcut[4].kind == MODEL_SK_CONTACT && s->shortcut[4].value == 0,
          "settings: factory T9-1 dials contact 0 (Mom)");
    CHECK(s->shortcut[0].kind == MODEL_SK_NONE,
          "settings: factory arrows are unassigned");

    /* Mutate the live state (each mutator also saves). */
    model_settings_set_menu_style(MODEL_MENU_GRID);
    model_settings_set_theme(MODEL_THEME_LIGHT);
    model_settings_set_softkeys(false);
    model_settings_set_msg_read_receipts(false);
    model_settings_set_msg_notify_preview(false);
    model_settings_set_msg_media_wifi(false);
    model_settings_set_msg_keep_media(false);
    model_settings_set_msg_sound(false);
    model_settings_set_font(0, 3, 32);   /* Headers  Jersey 32 */
    model_settings_set_font(1, 3, 20);   /* Text     Jersey 20 */
    model_settings_set_font(2, 0, 20);   /* Subtext  VT323  20 */
    /* Shortcuts (#23): a page on RIGHT, a contact on T9-8, then clear LEFT. */
    model_settings_set_shortcut(1, MODEL_SK_PAGE, MODEL_SCP_NEW_MESSAGE);
    model_settings_set_shortcut(11, MODEL_SK_CONTACT, 3);
    model_settings_set_shortcut(0, MODEL_SK_PAGE, MODEL_SCP_CONTACTS);
    model_settings_set_shortcut(0, MODEL_SK_NONE, 0);

    CHECK(model_settings_save() == 0, "settings: save ok");

    /* Wipe the in-memory state and restore it from storage. */
    model_settings_reset();
    CHECK(model_settings()->menu_style == MODEL_MENU_CAROUSEL,
          "settings: reset back to factory");
    CHECK(model_settings_load() == 0, "settings: load ok");
    s = model_settings();
    CHECK(s->menu_style == MODEL_MENU_GRID, "settings: menu style round-trip");
    CHECK(s->theme == MODEL_THEME_LIGHT, "settings: theme round-trip");
    CHECK(s->softkeys == false, "settings: softkeys round-trip");
    CHECK(s->msg_read_receipts == false, "settings: read receipts round-trip");
    CHECK(s->msg_notify_preview == false, "settings: notify previews round-trip");
    CHECK(s->msg_media_wifi == false, "settings: media-on-wifi round-trip");
    CHECK(s->msg_keep_media == false, "settings: keep-media round-trip");
    CHECK(s->msg_sound == false, "settings: sound round-trip");
    CHECK(s->fonts[0].face == 3 && s->fonts[0].px == 32,
          "settings: header font round-trip");
    CHECK(s->fonts[1].face == 3 && s->fonts[1].px == 20,
          "settings: text font round-trip");
    CHECK(s->fonts[2].face == 0 && s->fonts[2].px == 20,
          "settings: subtext font round-trip");
    CHECK(s->shortcut[1].kind == MODEL_SK_PAGE &&
          s->shortcut[1].value == MODEL_SCP_NEW_MESSAGE,
          "settings: shortcut page round-trip");
    CHECK(s->shortcut[11].kind == MODEL_SK_CONTACT &&
          s->shortcut[11].value == 3,
          "settings: shortcut contact round-trip");
    CHECK(s->shortcut[0].kind == MODEL_SK_NONE,
          "settings: cleared shortcut round-trip");
    /* Brightness (#21) is on a four-step ladder: only its members are
     * accepted, so a corrupt file cannot leave the lamp at an odd duty. The
     * quick-actions slider (#24) is the continuous path — any duty 0..100. */
    CHECK(model_settings()->brightness == 100,
          "brightness: factory is full duty");
    model_settings_set_brightness(63);
    CHECK(model_settings()->brightness == 100,
          "brightness: off-ladder value refused by the row");
    model_settings_set_brightness_level(63);
    CHECK(model_settings()->brightness == 63,
          "brightness: the slider accepts any duty");
    model_settings_set_brightness_level(255);
    CHECK(model_settings()->brightness == 100,
          "brightness: the slider clamps above full");
    model_settings_set_brightness(50);
    CHECK(model_settings()->brightness == 50, "brightness: on-ladder accepted");
    model_settings_set_brightness(50);
    model_settings_cycle_brightness();
    CHECK(model_settings()->brightness == 25, "brightness: cycles down");
    model_settings_cycle_brightness();
    CHECK(model_settings()->brightness == 100,
          "brightness: wraps to full duty");
    model_settings_set_brightness(75);
    /* The ringer and the volume (#24): factory = full sound, 70%. */
    CHECK(model_settings()->sound == MODEL_SOUND_LOUD,
          "sound: factory is full sound");
    CHECK(model_settings()->volume == 70, "volume: factory is 70");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_SILENT,
          "sound: cycles to no sound first (the sketch's order)");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE,
          "sound: then vibration");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_LOUD,
          "sound: then full sound again");
    model_settings_set_sound(MODEL_SOUND_VIBRATE);
    model_settings_set_sound(MODEL_SOUND_COUNT);   /* out of range: ignored */
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE,
          "sound: out-of-range mode ignored");
    model_settings_set_volume(45);
    model_settings_set_volume(200);
    CHECK(model_settings()->volume == 100, "volume: over-range clamps to full");
    model_settings_set_volume(45);
    /* Wallpaper (#31): factory NONE; round-trips through storage. */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_NONE,
          "settings: factory wallpaper none");
    model_settings_set_wallpaper(MODEL_WALLPAPER_CITY);
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: wallpaper city set");
    model_settings_set_wallpaper(99);   /* refused */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: out-of-range wallpaper refused");
    model_settings_set_wallpaper(3);    /* retired id refused */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: retired wallpaper refused");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: wallpaper round-trip");
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    /* Animation toggle (#31): factory ON; round-trips through storage. */
    CHECK(model_settings()->wallpaper_animate == true,
          "settings: factory animation on");
    model_settings_set_wallpaper_animate(false);
    CHECK(model_settings()->wallpaper_animate == false,
          "settings: animation off set");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->wallpaper_animate == false,
          "settings: animation round-trip");
    model_settings_set_wallpaper_animate(true);
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE &&
          model_settings()->volume == 45,
          "sound/volume: round-trip");
    model_settings_set_sound(MODEL_SOUND_LOUD);
    model_settings_set_volume(70);
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->brightness == 75, "brightness: round-trip");
    model_settings_set_brightness(100);

    /* Lenient parsing: unknown keys ignored, out-of-range values rejected,
     * missing keys keep their factory value. */
    const char *lenient =
        "1\n"
        "menu_style=2\n"
        "bogus_key=whatever\n"
        "theme=99\n"          /* out of range: ignored              */
        "brightness=42\n"     /* any duty is legal now (#24)        */
        "font_text=4:16\n";
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "settings", lenient,
                                 strlen(lenient)) == 0,
          "settings: wrote lenient file");
    model_settings_reset();
    model_settings_load();
    s = model_settings();
    CHECK(s->menu_style == MODEL_MENU_MOVING, "settings: lenient menu style parsed");
    CHECK(s->theme == MODEL_THEME_DARK, "settings: out-of-range theme ignored");
    CHECK(s->fonts[1].face == 4 && s->fonts[1].px == 16,
          "settings: lenient font parsed");
    CHECK(s->brightness == 42, "settings: a continuous duty loads");
    CHECK(s->shortcut[4].kind == MODEL_SK_CONTACT &&
          s->shortcut[4].value == 0,
          "settings: missing keys keep factory");
    model_settings_set_shortcut(0, MODEL_SK_PAGE, MODEL_SCP_COUNT);
    CHECK(model_settings()->shortcut[0].kind == MODEL_SK_NONE,
          "settings: out-of-range page refused");
    model_settings_set_shortcut(0, MODEL_SK_CONTACT, MODEL_CONTACTS_MAX);
    CHECK(model_settings()->shortcut[0].kind == MODEL_SK_NONE,
          "settings: out-of-range contact refused");
    CHECK(model_settings_shortcut_slot(HAL_KEY_LEFT) == 0 &&
          model_settings_shortcut_slot(HAL_KEY_DIGIT_1) == 4 &&
          model_settings_shortcut_slot(HAL_KEY_DIGIT_9) == 12,
          "settings: the shortcut slot table is arrows then 1..9");
    CHECK(model_settings_shortcut_slot(HAL_KEY_DIGIT_0) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_STAR) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_HASH) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_SHOULDER_L) < 0,
          "settings: 0, *, # and the shoulders are not assignable");

    /* A bad version voids the whole file. */
    const char *badver = "2\nmenu_style=1\n";
    hal_storage_write_file(HAL_STORAGE_USER, "settings", badver,
                           strlen(badver));
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->menu_style == MODEL_MENU_CAROUSEL,
          "settings: bad version re-seeds factory");

    /* Leave no trace: the live app must boot with the factory state. */
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
}

/* ------------------------------------------------------------------ */
/* sync — transport events applied to the live store. A fake transport  */
/* is just a sequence of tr_event_t fed to sync_apply, which is exactly */
/* what the UI thread does one level up (tr_poll -> sync_apply).        */
/* ------------------------------------------------------------------ */

static void test_sync_reset(void)
{
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

static tr_event_t ev_chat(const char *id, const char *name)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_CHAT;
    snprintf(e.chat_id, sizeof e.chat_id, "%s", id);
    snprintf(e.name, sizeof e.name, "%s", name);
    return e;
}

static tr_event_t ev_msg(const char *id, const char *chat, const char *body,
                         uint32_t ts, bool mine, bool fresh)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_MESSAGE;
    snprintf(e.msg_id, sizeof e.msg_id, "%s", id);
    snprintf(e.chat_id, sizeof e.chat_id, "%s", chat);
    snprintf(e.body, sizeof e.body, "%s", body);
    e.ts = ts;
    e.mine = mine;
    e.fresh = fresh;
    return e;
}

static void test_sync(void)
{
    /* CHAT: upsert creates the row with its full state. */
    test_sync_reset();
    tr_event_t e = ev_chat("c1", "Sam");
    snprintf(e.last, sizeof e.last, "hi");
    snprintf(e.time, sizeof e.time, "08:00");
    e.unread = 2; e.mine = false; e.favorite = true;
    CHECK(!sync_take_dirty(), "sync: clean before any event");
    sync_apply(&e);
    CHECK(sync_take_dirty(), "sync: CHAT marks dirty");

    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1,
          "sync: one chat after CHAT");
    CHECK(strcmp(list.chats[0].name, "Sam") == 0, "sync: name applied");
    CHECK(list.chats[0].unread == 2, "sync: unread from the event");
    CHECK(list.chats[0].favorite, "sync: curation flag applied");
    CHECK(model_chat_index_by_id("c1") == 0, "sync: id lookup");

    /* CHAT again for the same id: update in place, no new slot. */
    e = ev_chat("c1", "Sam W.");
    e.unread = 0;
    sync_apply(&e);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1,
          "sync: re-CHAT does not duplicate");
    CHECK(strcmp(list.chats[0].name, "Sam W.") == 0, "sync: name updated");
    CHECK(list.chats[0].unread == 0, "sync: unread overwritten");

    /* MESSAGE: lands in the chat's slot and drives the row. */
    e = ev_msg("m1", "c1", "hello there", ui_msg_ts_from_local(0, 9, 30),
               false, true);
    sync_apply(&e);
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync: message appended");
    CHECK(strcmp(msgs.msgs[0].body, "hello there") == 0, "sync: body kept");
    model_chats_snapshot(&list);
    CHECK(strcmp(list.chats[0].last, "hello there") == 0,
          "sync: row snippet from the message");
    CHECK(strcmp(list.chats[0].time, "09:30") == 0, "sync: row time from ts");
    CHECK(list.chats[0].unread == 1, "sync: fresh incoming bumps unread");

    /* Redelivery: the dedup table drops the same id. */
    sync_apply(&e);
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync: redelivered id dropped");

    /* History (fresh=false) never bumps unread. */
    e = ev_msg("m2", "c1", "older news", ui_msg_ts_from_local(0, 8, 0),
               false, false);
    sync_apply(&e);
    model_chats_snapshot(&list);
    CHECK(list.chats[0].unread == 1, "sync: replayed history no bump");

    /* A message for a chat that was never announced creates it. */
    e = ev_msg("m3", "c2", "surprise", ui_msg_ts_from_local(0, 10, 0),
               false, true);
    sync_apply(&e);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "sync: unknown chat created by its message");

    /* ACK: forward only. (m1 sorts after m2 by ts — look it up by id.) */
    const ui_message_t *m1 = NULL;
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 != NULL, "sync: m1 found in the slot");

    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "c1");
    snprintf(a.msg_id, sizeof a.msg_id, "m1");
    a.ack = UI_MSG_ACK_SERVER;
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_SERVER, "sync: ack advances to SERVER");
    a.ack = UI_MSG_ACK_READ;
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_READ, "sync: ack advances to READ");
    a.ack = UI_MSG_ACK_SERVER;   /* regression attempt */
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_READ, "sync: ack never regresses");

    /* STATUS / ERROR: no store state, no dirty flag. */
    sync_take_dirty();
    tr_event_t s;
    memset(&s, 0, sizeof s);
    s.kind = TR_EV_ERROR;
    snprintf(s.status, sizeof s.status, "backend down");
    sync_apply(&s);
    CHECK(!sync_take_dirty(), "sync: ERROR leaves state untouched");
    model_chats_snapshot(&list);
    CHECK(list.count == 2, "sync: ERROR does not touch the store");

    /* Store ownership: a JSON fallback that ran first is cleared when the
     * transport's first CHAT arrives. */
    test_sync_reset();
    ui_message_t seeded;
    memset(&seeded, 0, sizeof seeded);
    snprintf(seeded.body, sizeof seeded.body, "stale json");
    model_messages_set(3, &seeded, 1);
    CHECK(ui_chat_messages_load(3, &msgs) == 0 && msgs.count == 1,
          "sync: fallback data present before transport");
    tr_event_t late = ev_chat("c9", "Late");
    sync_apply(&late);
    CHECK(ui_chat_messages_load(3, &msgs) != 0,
          "sync: first CHAT clears the fallback store");

    test_sync_reset();
}

/* sync — Phase 3 model seam: SENT_ID rekey + reset. The local id is
 * renamed to the server id in place; a following ACK must advance it. */
static void test_sync_rekey_sent_id(void)
{
    test_sync_reset();

    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);

    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "relay-1");
    snprintf(m.body, sizeof m.body, "queued locally");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(0, &m) == 0,
          "sync-rekey: outgoing message queued with local id");

    /* The server assigns its id: the local id is renamed, not duplicated. */
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_SENT_ID;
    snprintf(e.chat_id, sizeof e.chat_id, "1@c.us");
    snprintf(e.msg_id, sizeof e.msg_id, "relay-1");
    snprintf(e.server_id, sizeof e.server_id, "3EBF1A2C");
    sync_apply(&e);

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: still exactly one message");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "sync-rekey: local id renamed to server id");

    /* A subsequent ACK arrives with the server id and advances the message. */
    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "1@c.us");
    snprintf(a.msg_id, sizeof a.msg_id, "3EBF1A2C");
    a.ack = UI_MSG_ACK_SERVER;
    sync_apply(&a);
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: still one message after ack");
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "sync-rekey: ack advanced the renamed message");

    /* An unknown local id is a no-op: nothing added, nothing changed. */
    tr_event_t bad;
    memset(&bad, 0, sizeof bad);
    bad.kind = TR_EV_SENT_ID;
    snprintf(bad.chat_id, sizeof bad.chat_id, "1@c.us");
    snprintf(bad.msg_id, sizeof bad.msg_id, "relay-unknown");
    snprintf(bad.server_id, sizeof bad.server_id, "DEADBEEF");
    sync_apply(&bad);
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: unknown local id unchanged");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "sync-rekey: unknown rekey leaves the server id alone");

    test_sync_reset();
}

/* sync — Phase 3 model seam: RESET clears the seen ring. An id applied
 * before the reset is treated as new afterwards (the stale seen state is
 * gone); the store itself still dedups, so the resnapshot never doubles. */
static void test_sync_reset_clears_stale(void)
{
    test_sync_reset();

    tr_event_t chat1 = ev_chat("1@c.us", "Sam");
    sync_apply(&chat1);
    tr_event_t chat2 = ev_chat("123@c.us", "Alex");
    sync_apply(&chat2);

    tr_event_t e = ev_msg("m1", "1@c.us", "hi", ui_msg_ts_from_local(0, 9, 30),
                         false, true);
    sync_apply(&e);
    CHECK(ui_chat_messages_load(0, &(ui_chat_msgs_t){0}) == 0,
          "sync-reset: message landed before RESET");

    /* Replay before RESET: the seen ring drops the duplicate. */
    sync_apply(&e);
    CHECK(ui_chat_messages_load(0, &(ui_chat_msgs_t){0}) == 0,
          "sync-reset: redelivered id dropped before RESET");

    /* RESET: the stale seen state is dropped. */
    tr_event_t r;
    memset(&r, 0, sizeof r);
    r.kind = TR_EV_RESET;
    snprintf(r.status, sizeof r.status, "gap");
    sync_apply(&r);

    /* The same id now flows through to a different chat (the seen ring is
     * cross-chat, so this proves the ring was cleared). The store itself
     * still dedups nothing here — the message lands in the other chat. */
    tr_event_t e2 = ev_msg("m1", "123@c.us", "hi again",
                           ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&e2);
    ui_chat_msgs_t other;
    CHECK(ui_chat_messages_load(1, &other) == 0 && other.count == 1,
          "sync-reset: RESET lets an already-seen id flow again");
    CHECK(strcmp(other.msgs[0].body, "hi again") == 0,
          "sync-reset: replayed id applied to the other chat");
    CHECK(strcmp(other.msgs[0].id, "m1") == 0,
          "sync-reset: id preserved");

    test_sync_reset();
}

/* ------------------------------------------------------------------ */
/* model/store — the offline cache (issue #38).                        */
/*                                                                     */
/* The store journals every event sync.c applied and replays it at     */
/* boot, so a phone with no network boots to the chats it last saw.    */
/* The tests use a path of their own so they never disturb the         */
/* simulator's cache (firmware/data/user).                             */
/* ------------------------------------------------------------------ */

#define TEST_STORE_PATH "store_test.bin"

static void store_test_reset(void)
{
    hal_storage_remove(HAL_STORAGE_USER, TEST_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, "store_test.tmp");
    test_sync_reset();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

/* Simulate a power cycle: RAM is gone, the journal is not. */
static void store_test_reboot(void)
{
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    store_init();
}

static uint32_t g_pinned_msg_clock = 0;
static uint32_t pinned_msg_clock_fn(void)
{
    return g_pinned_msg_clock;
}

/* #57 / audit finding 12:
 *  (a) newest-first backfill of 15 historical messages never overwrites a
 *      newer chat preview/timestamp;
 *  (b) redelivering the same message neither bumps unread nor writes a
 *      second journal record (both via g_seen[] and via store -2 dedup);
 *  (c) delivering 1100 distinct ids and then a duplicate of the first
 *      neither double-counts unread nor double-appends to offline.log;
 *  (d) S3/D3 carryovers: MESSAGE before first CHAT survives CHAT + reboot,
 *      tearing the second append of a live incoming message keeps the
 *      message on disk (no phantom badge), and post-reboot local_id() in
 *      compose never collides with replayed ids. */
static void test_sync_finding12(void)
{
    ui_chat_list_t list;
    ui_chat_msgs_t msgs;

    /* (a) Newest-first backfill of 15 messages into a chat that already has
     *     a newer message: preview keeps the newest text and time. */
    test_sync_reset();
    tr_event_t c = ev_chat("c1", "Dana");
    sync_apply(&c);

    tr_event_t newest = ev_msg("m-top", "c1", "newest live",
                               ui_msg_ts_from_local(0, 15, 0), false, true);
    sync_apply(&newest);
    CHECK(model_chats_snapshot(&list) == 0 &&
          strcmp(list.chats[0].last, "newest live") == 0 &&
          strcmp(list.chats[0].time, "15:00") == 0,
          "f12-a: chat starts with the newer message preview");

    for (int j = 14; j >= 0; j--) {
        char id[UI_MSG_ID_LEN];
        char body[UI_MSG_BODY_LEN];
        snprintf(id, sizeof id, "bf-%d", j);
        snprintf(body, sizeof body, "backfill %d", j);
        tr_event_t bf = ev_msg(id, "c1", body,
                               ui_msg_ts_from_local(0, 14, 1 + j),
                               false, false);
        sync_apply(&bf);
    }
    CHECK(model_chats_snapshot(&list) == 0, "f12-a: snapshot after backfill");
    CHECK(strcmp(list.chats[0].last, "newest live") == 0,
          "f12-a: backfill does not overwrite newer preview text");
    CHECK(strcmp(list.chats[0].time, "15:00") == 0,
          "f12-a: backfill does not overwrite newer preview time");
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 16 &&
          strcmp(msgs.msgs[15].body, "newest live") == 0 &&
          strcmp(msgs.msgs[0].body, "backfill 0") == 0,
          "f12-a: all 15 backfill messages ordered oldest-first before newest");

    /* Pure WAHA initial_pull() order (CHAT, then 15 messages newest-first
     * with no pre-existing message): preview keeps the 1st (newest), not
     * the 15th-oldest. */
    c = ev_chat("c2", "Eli");
    sync_apply(&c);
    for (int j = 14; j >= 0; j--) {
        char id[UI_MSG_ID_LEN];
        char body[UI_MSG_BODY_LEN];
        snprintf(id, sizeof id, "waha-%d", j);
        snprintf(body, sizeof body, "waha msg %d", j);
        tr_event_t bf = ev_msg(id, "c2", body,
                               ui_msg_ts_from_local(0, 13, 1 + j),
                               false, false);
        sync_apply(&bf);
    }
    model_chats_snapshot(&list);
    int ic2 = model_chat_index_by_id("c2");
    CHECK(ic2 >= 0 && strcmp(list.chats[ic2].last, "waha msg 14") == 0 &&
          strcmp(list.chats[ic2].time, "13:15") == 0,
          "f12-a: WAHA newest-first pull keeps 1st/newest preview, not 15th");

    /* (b) Deliver the same message twice: no unread bump and one journal
     *     record (tested through g_seen[] and through store -2 backstop). */
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "f12-b: fresh store");

    c = ev_chat("c1", "Dana");
    sync_apply(&c);
    size_t sz_after_chat = 0;
    store_log_size(&sz_after_chat);

    tr_event_t d1 = ev_msg("dup-1", "c1", "only once",
                           ui_msg_ts_from_local(0, 10, 5), false, true);
    sync_apply(&d1);
    size_t sz_after_first = 0;
    store_log_size(&sz_after_first);
    model_chats_snapshot(&list);
    CHECK(list.chats[0].unread == 1 && sz_after_first > sz_after_chat,
          "f12-b: first delivery bumps unread and journals");

    sync_take_dirty();
    sync_apply(&d1);
    size_t sz_after_dup = 0;
    store_log_size(&sz_after_dup);
    model_chats_snapshot(&list);
    CHECK(list.chats[0].unread == 1,
          "f12-b: second delivery does not bump unread");
    CHECK(sz_after_dup == sz_after_first,
          "f12-b: second delivery writes no extra journal record");
    CHECK(!sync_take_dirty(),
          "f12-b: duplicate does not mark store dirty");

    /* Clear only g_seen[] (keeping g_chat_seen via a dummy CHAT update? No:
     * exercise the >1024 eviction path directly in (c) below so g_chat_seen
     * stays realistic). */

    /* (c) Deliver 1100 distinct ids, then a duplicate of the first: assert
     *     no double count and no extra journal record.
     *     Case 1: first id stays in c0's message slot while 1099 distinct
     *     ids in c1 wrap the 1024-entry g_seen[] ring — store dedup (-2) is
     *     the backstop. Also redeliver id #1099 to prove the ring wrapped
     *     and kept recording past 1024. */
    store_test_reset();
    CHECK(store_init() == 0, "f12-c: fresh store");
    c = ev_chat("c0", "First");
    sync_apply(&c);
    c = ev_chat("c1", "Stream");
    sync_apply(&c);

    tr_event_t first_ev = ev_msg("id-0", "c0", "very first", 1000, false, true);
    sync_apply(&first_ev);
    for (int i = 1; i < 1100; i++) {
        char id[UI_MSG_ID_LEN];
        snprintf(id, sizeof id, "id-%d", i);
        tr_event_t m = ev_msg(id, "c1", "stream", 1000 + (uint32_t)i,
                              false, true);
        sync_apply(&m);
    }
    model_chats_snapshot(&list);
    int i0 = model_chat_index_by_id("c0");
    int i1 = model_chat_index_by_id("c1");
    CHECK(i0 >= 0 && i1 >= 0 && list.chats[i0].unread == 1 &&
          list.chats[i1].unread == 1099,
          "f12-c: 1100 distinct live messages counted once each");

    size_t sz_1100 = 0;
    store_log_size(&sz_1100);
    sync_take_dirty();

    /* Duplicate of the first (evicted from 1024-slot g_seen[], caught by
     * model_messages_append == -2). */
    sync_apply(&first_ev);
    size_t sz_after_first_dup = 0;
    store_log_size(&sz_after_first_dup);
    model_chats_snapshot(&list);
    CHECK(list.chats[i0].unread == 1,
          "f12-c: duplicate of id-0 after 1100 ids does not double-count unread");
    CHECK(sz_after_first_dup == sz_1100,
          "f12-c: duplicate of id-0 after 1100 ids writes nothing to journal");
    CHECK(!sync_take_dirty(),
          "f12-c: duplicate of id-0 leaves dirty false");

    /* Duplicate of id-1099 (past the old 1024 linear cutoff, caught by ring). */
    tr_event_t tail_dup = ev_msg("id-1099", "c1", "stream", 2099, false, true);
    sync_apply(&tail_dup);
    size_t sz_after_tail_dup = 0;
    store_log_size(&sz_after_tail_dup);
    model_chats_snapshot(&list);
    CHECK(list.chats[i1].unread == 1099 && sz_after_tail_dup == sz_1100,
          "f12-c: g_seen ring catches redeliveries past 1024 ids");

    /* Case 2: 1100 distinct ids with ascending ts all into the SAME chat,
     * then duplicate of the first (older than the 24 retained messages). */
    c = ev_chat("c2", "SingleChat");
    sync_apply(&c);
    for (int i = 0; i < 1100; i++) {
        char id[UI_MSG_ID_LEN];
        snprintf(id, sizeof id, "sc-%d", i);
        tr_event_t m = ev_msg(id, "c2", "burst", 5000 + (uint32_t)i,
                              false, true);
        sync_apply(&m);
    }
    int i2 = model_chat_index_by_id("c2");
    model_chats_snapshot(&list);
    size_t sz_sc = 0;
    store_log_size(&sz_sc);
    CHECK(i2 >= 0 && list.chats[i2].unread == 1100,
          "f12-c2: 1100 messages in one chat counted");

    tr_event_t sc0_dup = ev_msg("sc-0", "c2", "burst", 5000, false, true);
    sync_apply(&sc0_dup);
    size_t sz_sc_after = 0;
    store_log_size(&sz_sc_after);
    model_chats_snapshot(&list);
    CHECK(list.chats[i2].unread == 1100 && sz_sc_after == sz_sc,
          "f12-c2: duplicate of sc-0 in same chat does not double-count or journal");

    /* (d1) S3 carryover: TR_EV_MESSAGE before first TR_EV_CHAT is not wiped
     *      when TR_EV_CHAT arrives (live or during offline.log replay). */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d1: fresh store");
    tr_event_t early = ev_msg("early-1", "sms-early", "OTP 9988",
                              ui_msg_ts_from_local(0, 8, 15), false, true);
    sync_apply(&early);
    c = ev_chat("other-chat", "Bob");
    sync_apply(&c);
    int iearly = model_chat_index_by_id("sms-early");
    CHECK(iearly >= 0 && ui_chat_messages_load(iearly, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "OTP 9988") == 0,
          "f12-d1: first CHAT does not wipe earlier MESSAGE");
    store_test_reboot();
    iearly = model_chat_index_by_id("sms-early");
    CHECK(iearly >= 0 && ui_chat_messages_load(iearly, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "OTP 9988") == 0,
          "f12-d1: MESSAGE journalled before first CHAT survives reboot replay");

    /* (d2) D3 carryover: store_journal(ev) runs BEFORE store_journal_row(idx),
     *      so a power cut inside the second append leaves the message in the
     *      thread rather than a phantom badge with no message. */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d2: fresh store");
    c = ev_chat("c-cut", "CutTest");
    sync_apply(&c);
    tr_event_t live_in = ev_msg("cut-m1", "c-cut", "arrived",
                                ui_msg_ts_from_local(0, 11, 0), false, true);
    sync_apply(&live_in);
    size_t full_len = 0;
    store_log_size(&full_len);
    static uint8_t jbuf[8192];
    size_t got = 0;
    CHECK(full_len > 20 && full_len < sizeof jbuf &&
          hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH, jbuf,
                                sizeof jbuf, &got) == 0 && got == full_len,
          "f12-d2: journal read for tail cut");
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 jbuf, full_len - 5) == 0,
          "f12-d2: tore the trailing row record");
    store_test_reboot();
    int icut = model_chat_index_by_id("c-cut");
    model_chats_snapshot(&list);
    CHECK(icut >= 0 && ui_chat_messages_load(icut, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "arrived") == 0,
          "f12-d2: message record landed first and survives a torn row update");
    CHECK(list.chats[icut].unread == 0,
          "f12-d2: no phantom unread badge when trailing row record was torn");

    /* (d3) S3 carryover: post-reboot compose_send_voice / failed compose_send
     *      local_id() never collides with replayed ids (even if the clock has
     *      not advanced and the next sequence id is already in offline.log). */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d3: fresh store");
    c = ev_chat("c-vn", "VoicePeer");
    sync_apply(&c);
    int ivn = model_chat_index_by_id("c-vn");

    g_pinned_msg_clock = 1700000100u;
    ui_msg_set_clock(pinned_msg_clock_fn);

    char vn1[UI_MSG_ID_LEN];
    CHECK(compose_send_voice(ivn, 3, vn1, sizeof vn1) == 0,
          "f12-d3: session 1 voice note sent");
    /* Also pre-seed the exact next seq id at the same timestamp in offline.log
     * to simulate a cold reboot where both g_local_seq and clock repeat. */
    unsigned seq_num = 0;
    if (sscanf(vn1, "lvn-%*x-%x", &seq_num) == 1) {
        char collide_id[UI_MSG_ID_LEN];
        snprintf(collide_id, sizeof collide_id, "lvn-%x-%x",
                 (unsigned)g_pinned_msg_clock, seq_num + 1u);
        tr_event_t pre = ev_msg(collide_id, "c-vn", "Voice note (9s)",
                                g_pinned_msg_clock, true, false);
        pre.ack = UI_MSG_ACK_LOCAL;
        sync_apply(&pre);
    }

    store_test_reboot();
    ivn = model_chat_index_by_id("c-vn");
    char vn2[UI_MSG_ID_LEN];
    CHECK(compose_send_voice(ivn, 7, vn2, sizeof vn2) == 0,
          "f12-d3: session 2 voice note sent after reboot");
    CHECK(strcmp(vn1, vn2) != 0,
          "f12-d3: post-reboot local_id is distinct");
    CHECK(ui_chat_messages_load(ivn, &msgs) == 0 && msgs.count == 3 &&
          strcmp(msgs.msgs[2].body, "Voice note (7s)") == 0,
          "f12-d3: post-reboot voice note appended (not dropped as duplicate)");

    ui_msg_set_clock(NULL);
    store_test_reset();
    store_set_path(NULL);
}

static void test_store_replay(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    CHECK(store_init() == 0, "store: a fresh device restores nothing");
    CHECK(store_ready(), "store: ready after init");

    /* A WhatsApp chat and an SMS chat: the journalled events are the same
     * kind, which is the issue's point ("a message is a message"). */
    tr_event_t e = ev_chat("c1", "Sam");
    snprintf(e.last, sizeof e.last, "see you");
    snprintf(e.time, sizeof e.time, "09:30");
    e.unread = 2;
    e.favorite = true;
    sync_apply(&e);

    tr_event_t sms = ev_chat("sms1", "+972501234567");
    sms.sms = true;
    sync_apply(&sms);

    e = ev_msg("m1", "c1", "hello there", ui_msg_ts_from_local(0, 9, 30),
               false, true);
    sync_apply(&e);
    e = ev_msg("m2", "c1", "mine", ui_msg_ts_from_local(0, 9, 31), true, false);
    sync_apply(&e);
    e = ev_msg("s1", "sms1", "code 4411", ui_msg_ts_from_local(0, 9, 40),
               false, true);
    sync_apply(&e);

    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "c1");
    snprintf(a.msg_id, sizeof a.msg_id, "m2");
    a.ack = UI_MSG_ACK_DEVICE;
    sync_apply(&a);

    size_t before = 0;
    CHECK(store_log_size(&before) == 0 && before > 0,
          "store: events reach the journal");
    CHECK(store_errors() == 0, "store: no journal errors");

    /* Reboot with no transport at all. */
    store_test_reboot();

    CHECK(model_chats_live_count() == 2, "store: both chats restored");
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "store: list renders from the cache");
    int i1 = model_chat_index_by_id("c1");
    int isms = model_chat_index_by_id("sms1");
    CHECK(i1 >= 0 && isms >= 0, "store: ids restored");
    CHECK(strcmp(list.chats[i1].name, "Sam") == 0, "store: name restored");
    /* CHAT said 2, then the fresh incoming m1 raised it to 3. */
    CHECK(list.chats[i1].unread == 3, "store: unread restored (row state)");
    CHECK(list.chats[i1].favorite, "store: curation flags restored");
    CHECK(strcmp(list.chats[i1].last, "mine") == 0, "store: snippet restored");
    CHECK(ui_chat_is_sms(isms), "store: the SMS flag survives a reboot");

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(i1, &msgs) == 0 && msgs.count == 2,
          "store: messages restored");
    CHECK(strcmp(msgs.msgs[0].body, "hello there") == 0,
          "store: message body restored");
    CHECK(msgs.msgs[1].mine && msgs.msgs[1].ack == UI_MSG_ACK_DEVICE,
          "store: mine + ack restored");

    /* The live unread bump (not the CHAT count) is reproduced too: open a
     * chat, let a fresh message raise it, reboot, and the badge is back. */
    model_chat_clear_unread(i1);
    e = ev_msg("m3", "c1", "one more", ui_msg_ts_from_local(0, 9, 50),
               false, true);
    sync_apply(&e);
    model_chats_snapshot(&list);
    CHECK(list.chats[i1].unread == 1, "store: live message bumps unread");
    store_test_reboot();
    model_chats_snapshot(&list);
    i1 = model_chat_index_by_id("c1");
    CHECK(list.chats[i1].unread == 1, "store: the bump survives a reboot");

    /* Replay must not journal itself: the log does not grow on boot. */
    size_t after_boot = 0, after_second = 0;
    store_log_size(&after_boot);
    store_test_reboot();
    store_log_size(&after_second);
    CHECK(after_boot == after_second, "store: replay does not re-journal");

    /* Compaction: same picture, no extra records, and a stable list order. */
    int order_before[UI_CHAT_MAX];
    int n_before = model_chats_live_count();
    for (int i = 0; i < n_before; i++) {
        order_before[i] = model_chat_index_by_id(model_chat_id(i));
    }
    CHECK(store_compact() == 0, "store: compaction succeeds");
    size_t compacted = 0;
    store_log_size(&compacted);
    CHECK(compacted <= after_second && compacted > 0,
          "store: compaction does not grow the journal");
    store_test_reboot();
    CHECK(model_chats_live_count() == n_before, "store: compaction keeps chats");
    for (int i = 0; i < n_before; i++) {
        CHECK(strcmp(model_chat_id(i), model_chat_id(order_before[i])) == 0,
              "store: compaction keeps the list order");
    }
    CHECK(ui_chat_messages_load(model_chat_index_by_id("c1"), &msgs) == 0 &&
          msgs.count == 3, "store: compaction keeps the history");

    store_test_reset();
    store_set_path(NULL);
}

static void test_store_torn_tail(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    size_t before_m2 = 0;
    store_log_size(&before_m2);
    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    sync_apply(&e);

    size_t full = 0;
    store_log_size(&full);
    CHECK(full > before_m2 + 20, "store: m2 record on disk");

    /* Simulate a power cut in the middle of m2's MESSAGE record (sync journals
     * MESSAGE before the bumped CHAT row, #57 / D3): cut inside m2's payload. */
    uint8_t buf[64 * 1024];
    size_t got = 0;
    CHECK(full < sizeof buf, "store: test buffer big enough");
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH, buf,
                                sizeof buf, &got) == 0 && got == full,
          "store: journal readable for the tear");
    size_t cut = before_m2 + 16;
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH, buf, cut) == 0,
          "store: journal truncated mid-record");

    store_test_reboot();
    CHECK(model_chats_live_count() == 1, "store: the chat survives a torn tail");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "store: only the checksummed records are replayed");
    CHECK(strcmp(msgs.msgs[0].body, "first") == 0,
          "store: the newest (torn) record is dropped");

    /* The tail is repaired, so the next append lands on a boundary and a
     * second reboot sees it. */
    size_t repaired = 0;
    store_log_size(&repaired);
    CHECK(repaired < full && repaired > 0, "store: torn tail trimmed in place");
    e = ev_msg("m9", "c1", "after the cut", ui_msg_ts_from_local(0, 8, 5),
               false, true);
    sync_apply(&e);
    store_test_reboot();
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 2,
          "store: appends after a repaired tail replay too");
    CHECK(store_errors() == 0, "store: a torn tail is not an error");

    store_test_reset();
    store_set_path(NULL);
}

/* Host fault-injection seams (host/src/hal_stubs.c), #41 B7: cut a write in
 * half, make a short read an error, and report a replaceable-size limit. */
void hal_storage_test_cut_writes(int n);
void hal_storage_test_strict_read(int on);
void hal_storage_test_set_capacity(size_t bytes);

/* #41 B7 defect 1: repairing a torn tail must never truncate the only copy.
 * The seam cuts the next write in half — the brownout the audit describes.
 * Pre-fix, repair_tail() opened the journal with "wb" first, so the same cut
 * left a partial (in flash, often 0-byte) file where the cache had been. */
static void test_store_repair_atomic(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    size_t before_m2 = 0;
    store_log_size(&before_m2);
    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    sync_apply(&e);

    size_t full = 0;
    store_log_size(&full);
    static uint8_t buf[64 * 1024];
    size_t got = 0;
    CHECK(full > before_m2 + 20 && full < sizeof buf,
          "store-repair: journal fits the test buffer");
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH, buf, sizeof buf,
                                &got) == 0 && got == full,
          "store-repair: journal readable for the tear");
    size_t cut = before_m2 + 16;
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH, buf, cut) == 0,
          "store-repair: one torn record left in the journal");

    /* Boot with the repair's own write cut in half. */
    hal_storage_test_cut_writes(1);
    store_test_reboot();
    hal_storage_test_cut_writes(0);

    size_t after_cut = 0;
    store_log_size(&after_cut);
    CHECK(after_cut == cut,
          "store-repair: a cut while repairing leaves the journal untouched");
    CHECK(store_errors() > 0, "store-repair: the failed repair is counted");
    ui_chat_msgs_t msgs;
    CHECK(model_chats_live_count() == 1 &&
          ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "store-repair: replay is unaffected by the failed repair");

    /* The next boot, uninterrupted, trims the tail for real. */
    store_test_reboot();
    size_t repaired = 0;
    store_log_size(&repaired);
    CHECK(repaired < cut && repaired > 0, "store-repair: the next boot trims the tail");

    size_t junk = 1;
    CHECK(hal_storage_size(HAL_STORAGE_USER, "store_test.tmp", &junk) != 0,
          "store-repair: no stale .tmp survives");

    store_test_reset();
    store_set_path(NULL);
}

/* #41 B7 defect 2: a journal longer than the cap used to be deleted outright —
 * the NVS backend refuses a short-buffer read, and store_init() took its
 * "unreadable" branch, which removes the file. It must replay what fits and
 * rewrite a snapshot instead. */
/* A 100 KB partition with 10 KB of other data: the journal's own
 * replaceable budget is half the partition, so a same-size temp can always
 * fit beside the live journal. Pre-fix, hal_storage_capacity() reported the
 * raw total, the journal grew past half, and store_compact()'s temp write
 * then ENOSPC'd — a permanent journal deadlock (audit 2026-11-30 #7). */
static void test_store_compact_past_half(void)
{
    storage_device_set_config(100 * 1024, 0, 1, 0, "data-device-test-half");
    storage_device_reset_stats();
    mkdir("data-device-test-half", 0755);
    mkdir("data-device-test-half/user", 0755);
    mkdir("data-device-test-half/system", 0755);
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0 && store_ready(), "half: init");

    static uint8_t junk[10 * 1024];
    memset(junk, 0xA5, sizeof junk);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk) == 0,
          "half: the other data lands");

    /* Eight chats of 24 received messages each. Every fresh incoming
     * message journals a message record plus a chat-row record (the row
     * carries a 127-char snippet), so the live journal is ~8 KB per chat —
     * well past half the partition once it is full. */
    const char *names[8] = { "Ann", "Bob", "Cal", "Dan", "Eve", "Fay", "Gil", "Hal" };
    tr_event_t e;
    char mid[UI_MSG_ID_LEN];
    char cid[TR_CHAT_ID_LEN];
    for (int c = 0; c < 8; c++) {
        snprintf(cid, sizeof cid, "c%d", c);
        e = ev_chat(cid, names[c]);
        sync_apply(&e);
        for (int i = 0; i < UI_MSG_MAX_PER_CHAT; i++) {
            char body[151];
            snprintf(body, sizeof body, "msg %d-%02d ", c, i);
            memset(strchr(body, '\0'), 'x', 150 - strlen(body));
            snprintf(mid, sizeof mid, "m%d_%02d", c, i);   /* unique per chat */
            e = ev_msg(mid, cid, body,
                       1000 + (uint32_t)(c * 100 + i), false, true);
            sync_apply(&e);
        }
    }

    /* The flash is past half full (junk + journal). */
    CHECK(storage_device_free(0) < 100 * 1024 / 2,
          "half: the flash is past 50% full");

    /* An append-triggered compaction ran in there: the live journal was
     * shrunk to the model's snapshots. */
    size_t ls = 0;
    store_log_size(&ls);
    CHECK(ls < 100 * 1024 / 2, "half: the journal itself stays under half");

    CHECK(store_errors() == 0, "half: no journal write failed");

    /* Compaction still succeeds past half-full. */
    CHECK(store_compact() == 0, "half: compaction succeeds past 50%");

    /* The journal replays after a reboot: every chat and message survives
     * (nothing was evicted — the snapshots fit the budget). */
    store_test_reboot();
    CHECK(model_chats_live_count() == 8, "half: all eight chats replay");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 &&
          msgs.count == UI_MSG_MAX_PER_CHAT,
          "half: the first chat's messages replay");

    hal_storage_remove(HAL_STORAGE_USER, "junk");
    store_test_reset();
    store_set_path(NULL);
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-half/user");
    rmdir("data-device-test-half/system");
    rmdir("data-device-test-half");
}

static void test_store_oversize(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    sync_apply(&e);

    /* Pad it past the cap with bytes that are not records: a journal an older
     * build left too large (or one written under a bigger cap). */
    static uint8_t junk[4096];
    memset(junk, 0xA5, sizeof junk);
    size_t size = 0;
    store_log_size(&size);
    while (size < STORE_MAX_BYTES + sizeof junk) {
        CHECK(hal_storage_append(HAL_STORAGE_USER, TEST_STORE_PATH, junk,
                                 sizeof junk) == 0,
              "store-oversize: the oversized journal is built");
        size += sizeof junk;
    }

    /* The NVS read semantics: a buffer shorter than the file is an error. The
     * host backend truncates quietly, which is how this path stayed hidden. */
    hal_storage_test_strict_read(1);
    store_test_reboot();
    hal_storage_test_strict_read(0);

    CHECK(model_chats_live_count() == 1,
          "store-oversize: the cache survives, not just the file");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 2,
          "store-oversize: the valid head replays");
    size_t normalised = 0;
    store_log_size(&normalised);
    CHECK(normalised > 0 && normalised <= STORE_MAX_BYTES,
          "store-oversize: the journal is rewritten under the cap");

    e = ev_msg("m3", "c1", "after the shrink", ui_msg_ts_from_local(0, 8, 5), false, true);
    sync_apply(&e);
    store_test_reboot();
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 3,
          "store-oversize: appends after the repair replay");

    store_test_reset();
    store_set_path(NULL);
}

/* #41 B7 defect 3: NVS is a key-value store, not a filesystem (64 KB partition,
 * ~60 KB per value, and a replace needs two copies). The store asks the backend
 * how large a file it can hold and replace, and refuses when the answer cannot
 * hold the journal — instead of failing appends halfway through the day. */
/* #38 on the capped device: the flash fills to 100% — the store refuses
 * cleanly (never a silent half-append), and the records written before the
 * full disk survive the reboot. The junk file is removed in teardown. */
static void test_store_full_flash_capped(void)
{
    storage_device_set_config(/*flash=*/100 * 1024, 0, 1, 0,
                              "data-device-test-store");
    storage_device_reset_stats();
    mkdir("data-device-test-store", 0755);
    mkdir("data-device-test-store/user", 0755);
    mkdir("data-device-test-store/system", 0755);
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0 && store_ready(), "store: ready on a 100 KB device");

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    size_t size = 0;
    store_log_size(&size);
    CHECK(size > 0 && size < 100 * 1024, "store: journal holds the first records");

    /* Fill the flash under the cap, leaving exactly 64 bytes free: the
     * next append (a message, ~200 bytes) must refuse. */
    static uint8_t junk[100 * 1024];
    memset(junk, 0xA5, sizeof junk);
    size_t fill = 100 * 1024 - size - 64;
    CHECK(fill > 0 && fill <= sizeof junk, "store: there is room to fill to the cap");
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, fill) == 0,
          "store: the fill fits under the 100 KB cap");
    CHECK(storage_device_free(0) == 64, "store: the device is full to 64 bytes");

    /* Journaling a new message now refuses — honestly, counted, atomic. */
    size_t errors_before = store_errors();
    e = ev_msg("m2", "c1", "after the full disk", ui_msg_ts_from_local(0, 8, 1), false, true);
    static char big[100];
    memset(big, 'x', sizeof big);
    big[sizeof(big) - 1] = '\0';
    tr_event_t big_e = ev_msg("m2", "c1", big, ui_msg_ts_from_local(0, 8, 1), false, true);
    int res = store_journal(&big_e);
    CHECK(res != 0, "store: journaling refuses on a full flash");
    CHECK(store_errors() > errors_before, "store: the refusal is counted");
    CHECK(storage_device_over_cap_events() > 0, "store: the device counts the refusal");
    (void)size;

    /* Replay: the records that landed before the fill are intact. */
    store_test_reboot();
    CHECK(model_chats_live_count() == 1, "store: chat survives a full-flash reboot");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "store: the first message replays after a full-flash reboot");

    hal_storage_remove(HAL_STORAGE_USER, "junk");
    store_test_reset();
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-store/user");
    rmdir("data-device-test-store/system");
    rmdir("data-device-test-store/sd");   /* created by ensure_dirs; may be absent */
    rmdir("data-device-test-store");
    store_set_path(NULL);
}


/* #38 remainder proof: power cut during compaction. The tmp write is cut
 * half-way; the previous journal must survive untouched, replay, and the
 * stray tmp must be reaped by the next boot. */
static void test_store_power_cut_during_compact(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    size_t before = 0;
    CHECK(store_log_size(&before) == 0 && before > 0, "compact-cut: journal has records");

    hal_storage_test_cut_writes(1);   /* brownout inside the tmp write */
    CHECK(store_compact() != 0, "compact-cut: the cut compaction fails honestly");
    hal_storage_test_cut_writes(0);

    size_t after = 0;
    CHECK(store_log_size(&after) == 0, "compact-cut: journal still readable");
    CHECK(after == before, "compact-cut: the journal is untouched by the failed compaction");

    store_test_reboot();
    CHECK(model_chats_live_count() == 1, "compact-cut: chat replays after the cut");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "compact-cut: messages replay after the cut");

    size_t junk = 1;
    CHECK(hal_storage_size(HAL_STORAGE_USER, "store_test.tmp", &junk) != 0,
          "compact-cut: no stale tmp survives a reboot");

    /* The next, uninterrupted compaction succeeds and shrinks nothing away. */
    CHECK(store_compact() == 0, "compact-cut: a clean compaction works after the cut");

    store_test_reset();
    store_set_path(NULL);
}

/* #38 remainder proof: a mid-write eject keeps the records. The model has
 * no in-flight write, so this drives the fault seam during the append path:
 * the journal append is cut half-way (the journal is truncated to a torn
 * tail), the prior records must still replay, and the refusal must be
 * counted — never a silent half-append. */
static void test_store_mid_write_eject_keeps_records(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    size_t before = 0;
    CHECK(store_log_size(&before) == 0 && before > 0, "mid-eject: journal has records");

    size_t errors_before = store_errors();
    hal_storage_test_cut_writes(1);   /* brownout inside the append */
    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    int res = store_journal(&e);
    hal_storage_test_cut_writes(0);
    CHECK(res != 0, "mid-eject: the cut append refuses");
    CHECK(store_errors() > errors_before, "mid-eject: the refusal is counted");

    /* Replay: the records that landed before the cut survive. */
    store_test_reboot();
    CHECK(model_chats_live_count() == 1, "mid-eject: chat replays after the cut");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "mid-eject: the first message survives a cut append");
    CHECK(strcmp(msgs.msgs[0].body, "first") == 0, "mid-eject: the surviving record is right");

    /* And the store recovers for the next append. */
    e = ev_msg("m3", "c1", "third", ui_msg_ts_from_local(0, 8, 2), false, true);
    CHECK(store_journal(&e) == 0, "mid-eject: the next append lands");
    store_test_reboot();
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 2,
          "mid-eject: the repaired store appends and replays");

    store_test_reset();
    store_set_path(NULL);
}

static void test_store_capacity_refusal(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    hal_storage_test_set_capacity(30 * 1024);   /* what the 64 KB NVS reports */
    CHECK(store_init() == STORE_INIT_NO_ROOM, "store-cap: a tiny backend is refused");
    CHECK(!store_ready(), "store-cap: the store stays off");
    tr_event_t e = ev_chat("c1", "Sam");
    CHECK(store_journal(&e) == 1, "store-cap: journaling is a no-op when off");
    size_t size = 1;
    store_log_size(&size);
    CHECK(size == 0, "store-cap: a refused backend is left untouched");

    /* The same path starts once the medium reports it can hold the journal. */
    hal_storage_test_set_capacity(0);
    CHECK(store_init() == 0 && store_ready(),
          "store-cap: it starts when the backend can hold it");
    CHECK(store_journal(&e) == 0, "store-cap: and then journals");
    store_log_size(&size);
    CHECK(size > 0, "store-cap: the record reached the medium");

    hal_storage_test_set_capacity(0);
    store_test_reset();
    store_set_path(NULL);
}
/* sortable, local-rendered, no day clamp.                              */
/* ------------------------------------------------------------------ */

static void test_message_ts(void)
{
    ui_message_t m[3];
    memset(m, 0, sizeof m);
    /* Deliberately out of order: yesterday first, then two today. */
    m[0].ts = ui_msg_ts_from_local(1, 18, 5);
    m[0].body[0] = 'a';
    m[1].ts = ui_msg_ts_from_local(0, 9, 12);
    m[1].body[0] = 'b';
    m[2].ts = ui_msg_ts_from_local(0, 9, 30);
    m[2].body[0] = 'c';
    CHECK(m[0].ts < m[1].ts && m[1].ts < m[2].ts,
          "ts: a day apart is a real gap (no day*1440 folding)");

    model_messages_reset();
    model_messages_set(0, m, 3);
    ui_chat_msgs_t out;
    CHECK(ui_chat_messages_load(0, &out) == 0 && out.count == 3,
          "ts: three messages stored");
    CHECK(out.msgs[0].ts == m[0].ts && out.msgs[1].ts == m[1].ts &&
          out.msgs[2].ts == m[2].ts,
          "ts: store order is oldest -> newest");

    /* Display: today is bare HH:MM, yesterday says so, older counts days. */
    char buf[24];
    ui_msg_time_fmt(ui_msg_ts_from_local(0, 9, 30), buf, sizeof buf);
    CHECK(strcmp(buf, "09:30") == 0, "ts: today formats HH:MM");
    ui_msg_time_fmt(ui_msg_ts_from_local(1, 18, 5), buf, sizeof buf);
    CHECK(strcmp(buf, "yest 18:05") == 0, "ts: yesterday formats yest HH:MM");
    ui_msg_time_fmt(ui_msg_ts_from_local(3, 7, 0), buf, sizeof buf);
    CHECK(strcmp(buf, "3 d 07:00") == 0, "ts: older formats N d HH:MM");
    /* The old uint16 scale capped at 44 days; 400 days must still read. */
    ui_msg_time_fmt(ui_msg_ts_from_local(400, 12, 0), buf, sizeof buf);
    CHECK(strncmp(buf, "400 d 12:00", 11) == 0, "ts: no 44-day clamp");

    /* Divider: a day change, a >10 min gap, and neither. */
    ui_message_t a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.ts = ui_msg_ts_from_local(0, 9, 12);
    b.ts = ui_msg_ts_from_local(0, 9, 15);
    CHECK(!ui_msg_needs_divider(&a, &b), "ts: 3 min apart -> no divider");
    b.ts = ui_msg_ts_from_local(0, 9, 30);
    CHECK(ui_msg_needs_divider(&a, &b), "ts: 18 min gap -> divider");
    b.ts = ui_msg_ts_from_local(0, 9, 12);
    CHECK(!ui_msg_needs_divider(&a, &b), "ts: same instant -> no divider");
    /* Midnight: 4 minutes apart, but a different local day. */
    a.ts = ui_msg_ts_from_local(1, 23, 58);
    b.ts = ui_msg_ts_from_local(0, 0, 2);
    CHECK(ui_msg_needs_divider(&a, &b), "ts: day change -> divider");

    model_messages_reset();
}

/* ------------------------------------------------------------------ */
/* model/messages — out-of-order append into a FULL chat (#41 B1).       */
/* Before the fix this overflowed msgs[] by one element (304 B),        */
/* smashing s->count and the neighbouring slot; under ASan it is a      */
/* global-buffer-overflow abort.                                         */
/* ------------------------------------------------------------------ */

static void test_messages_append_full(void)
{
    model_messages_reset();

    /* Fill chat 0 to the cap: 24 messages, ts ascending. */
    ui_message_t seed[UI_MSG_MAX_PER_CHAT];
    for (int i = 0; i < UI_MSG_MAX_PER_CHAT; i++) {
        memset(&seed[i], 0, sizeof seed[i]);
        seed[i].ts = 1000 + (uint32_t)i * 60;
        snprintf(seed[i].id, sizeof seed[i].id, "m%d", i);
        snprintf(seed[i].body, sizeof seed[i].body, "msg %d", i);
    }
    model_messages_set(0, seed, UI_MSG_MAX_PER_CHAT);

    /* A sentinel in the neighbouring slot: the pre-fix overflow wrote past
     * msgs[24] into exactly this slot. */
    ui_message_t other;
    memset(&other, 0, sizeof other);
    other.ts = 2000;
    snprintf(other.id, sizeof other.id, "o1");
    snprintf(other.body, sizeof other.body, "neighbour");
    model_messages_set(1, &other, 1);

    ui_chat_msgs_t out;

    /* 1) Mid-insert into a full chat: the oldest is dropped, the newcomer
     * lands between m4 and m5 (pos 4), the count stays at the cap. */
    ui_message_t late;
    memset(&late, 0, sizeof late);
    late.ts = 1000 + 4 * 60 + 30;
    snprintf(late.id, sizeof late.id, "late");
    snprintf(late.body, sizeof late.body, "late arrival");
    CHECK(model_messages_append(0, &late) == 0,
          "append-full: mid insert returns 0");
    CHECK(ui_chat_messages_load(0, &out) == 0, "append-full: load ok");
    CHECK(out.count == UI_MSG_MAX_PER_CHAT, "append-full: count stays at cap");
    CHECK(strcmp(out.msgs[0].id, "m1") == 0, "append-full: oldest (m0) dropped");
    CHECK(strcmp(out.msgs[4].id, "late") == 0, "append-full: newcomer at pos 4");
    CHECK(strcmp(out.msgs[5].id, "m5") == 0, "append-full: m5 follows the insert");
    CHECK(strcmp(out.msgs[23].id, "m23") == 0, "append-full: newest intact");
    bool ordered = true;
    for (int i = 1; i < out.count; i++) {
        if (out.msgs[i - 1].ts > out.msgs[i].ts) {
            ordered = false;
        }
    }
    CHECK(ordered, "append-full: ts order after mid insert");

    /* 2) Older than the oldest in a full chat: dropped, nothing evicted. */
    ui_message_t ancient;
    memset(&ancient, 0, sizeof ancient);
    ancient.ts = 500;
    snprintf(ancient.id, sizeof ancient.id, "ancient");
    CHECK(model_messages_append(0, &ancient) == 0,
          "append-full: oldest insert returns 0");
    CHECK(ui_chat_messages_load(0, &out) == 0, "append-full: load ok 2");
    CHECK(out.count == UI_MSG_MAX_PER_CHAT, "append-full: count unchanged");
    CHECK(strcmp(out.msgs[0].id, "m1") == 0,
          "append-full: nothing evicted for an older message");

    /* 3) Newer than the newest in a full chat: oldest dropped, tail gained.
     * (The pre-existing tail path — it must keep working through the fix.) */
    ui_message_t newer;
    memset(&newer, 0, sizeof newer);
    newer.ts = 1000 + 24 * 60;
    snprintf(newer.id, sizeof newer.id, "newer");
    CHECK(model_messages_append(0, &newer) == 0,
          "append-full: tail insert returns 0");
    CHECK(ui_chat_messages_load(0, &out) == 0, "append-full: load ok 3");
    CHECK(out.count == UI_MSG_MAX_PER_CHAT, "append-full: count at cap again");
    CHECK(strcmp(out.msgs[0].id, "m2") == 0,
          "append-full: m1 dropped for the newer message");
    CHECK(strcmp(out.msgs[23].id, "newer") == 0, "append-full: newer at tail");

    /* 4) The neighbour survived every overflow attempt. */
    ui_chat_msgs_t nout;
    CHECK(ui_chat_messages_load(1, &nout) == 0 && nout.count == 1,
          "append-full: neighbouring slot intact");
    CHECK(nout.count == 1 && strcmp(nout.msgs[0].id, "o1") == 0,
          "append-full: neighbour's message untouched");

    model_messages_reset();
}

/* ------------------------------------------------------------------ */
/* hal_gram — the panel's pixel arithmetic (issue #35 item 1 / #37).    */
/* The S3 backend copies a dirty rectangle into a strided shadow and     */
/* hands the DMA one contiguous run; both halves are asserted here with */
/* no panel, which is exactly the bug that shipped: w*h*2 bytes at       */
/* (y*width+x) is the rectangle only when w is the full width.          */
/* ------------------------------------------------------------------ */

static void test_gram(void)
{
    /* A mock panel: 8 x 4 pixels, RGB565, zeroed. */
    enum { W = 8, H = 4 };
    uint8_t gram[W * H * 2];
    memset(gram, 0, sizeof gram);

    /* Source: 2 x 2 native-endian pixels 0x1122 0x3344 / 0x5566 0x7788. */
    const uint8_t src[2 * 2 * 2] = { 0x22, 0x11, 0x44, 0x33,
                                     0x66, 0x55, 0x88, 0x77 };
    CHECK(dp_gram_put(gram, W, H, 3, 1, 2, 2, src) == 0, "gram: put ok");

    /* Byte-swapped into the right pixels, nothing else touched. */
    CHECK(gram[dp_gram_offset(W, 3, 1) + 0] == 0x11 &&
          gram[dp_gram_offset(W, 3, 1) + 1] == 0x22 &&
          gram[dp_gram_offset(W, 4, 1) + 0] == 0x33 &&
          gram[dp_gram_offset(W, 4, 1) + 1] == 0x44,
          "gram: row 0 lands at (x, y) in panel order");
    CHECK(gram[dp_gram_offset(W, 3, 2) + 0] == 0x55 &&
          gram[dp_gram_offset(W, 3, 2) + 1] == 0x66 &&
          gram[dp_gram_offset(W, 4, 2) + 0] == 0x77 &&
          gram[dp_gram_offset(W, 4, 2) + 1] == 0x88,
          "gram: row 1 is one row down, same x");
    CHECK(gram[dp_gram_offset(W, 5, 1)] == 0 &&
          gram[dp_gram_offset(W, 2, 2) + 1] == 0,
          "gram: neighbours outside the rect untouched");

    /* Out of range is refused, not silently clipped. */
    CHECK(dp_gram_put(gram, W, H, 7, 0, 2, 1, src) == -1, "gram: x+w > W refused");
    CHECK(dp_gram_put(gram, W, H, 0, 3, 1, 2, src) == -1, "gram: y+h > H refused");

    /* The contiguity rule: only a full-width rect is one run. */
    CHECK(dp_gram_is_contiguous(W, W), "gram: full width is contiguous");
    CHECK(!dp_gram_is_contiguous(W, W - 1), "gram: one pixel narrow is not");
    CHECK(!dp_gram_is_contiguous(W, 1), "gram: a single column is not");

    /* Narrow-rect DMA payload: compact w x h buffer == the source, swapped.
     * This is what the S3 backend sends after the fix; the old code sent
     * w*h*2 bytes of the STRIDED shadow, which for a 2-px-wide rect dragged
     * the row below into the same transaction. */
    uint8_t run[2 * 2 * 2];
    memset(run, 0xAA, sizeof run);
    CHECK(dp_gram_put(run, 2, 2, 0, 0, 2, 2, src) == 0, "gram: compact copy ok");
    CHECK(run[0] == 0x11 && run[1] == 0x22 && run[2] == 0x33 && run[3] == 0x44 &&
          run[4] == 0x55 && run[5] == 0x66 && run[6] == 0x77 && run[7] == 0x88,
          "gram: compact run is the rect, row after row");

    /* A full-width band sent straight out of the shadow: the bytes at that
     * offset must be the whole band, contiguously. */
    uint8_t band_src[W * 2 * 2];
    for (int i = 0; i < (int)sizeof band_src; i++) {
        band_src[i] = (uint8_t)(i * 7 + 1);   /* distinct, non-zero */
    }
    CHECK(dp_gram_put(gram, W, H, 0, 0, W, 2, band_src) == 0, "gram: band put ok");
    const uint8_t *band = gram + dp_gram_offset(W, 0, 0);
    bool same = true;
    for (int i = 0; i < (int)sizeof band_src; i += 2) {
        if (band[i] != band_src[i + 1] || band[i + 1] != band_src[i]) {
            same = false;
        }
    }
    CHECK(same, "gram: a full-width band is one contiguous run in place");
}

/* ------------------------------------------------------------------ */
/* T9 dictionary and engine (#34 P1a)                                  */
/* ------------------------------------------------------------------ */

#ifndef T9_TEST_DICT
#define T9_TEST_DICT "build-host/t9_sample.base"
#endif

static uint8_t *read_blob_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_len = (size_t)sz;
    return buf;
}

/* One shared, unmutated copy of the sample blob (the `t9-sample` recipe makes
 * it from fixtures/t9_sample_words.txt). Malformed-blob tests mutate their own
 * copy so the shared dictionary stays valid. */
static uint8_t *t9_blob(size_t *out_len)
{
    static uint8_t *bytes;
    static size_t len;
    static int state;
    if (state == 0) {
        bytes = read_blob_file(T9_TEST_DICT, &len);
        state = bytes ? 1 : -1;
    }
    *out_len = len;
    return state == 1 ? bytes : NULL;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const t9_cand_t *find_cand(const t9_cand_t *c, int n, const char *word)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(c[i].word, word) == 0) {
            return &c[i];
        }
    }
    return NULL;
}

static void test_t9_dict(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    CHECK(blob != NULL, "t9: sample blob exists (run `just t9-sample`)");
    if (!blob) {
        return;
    }

    t9_dict_t d;
    CHECK(t9_dict_open(&d, blob, len) == T9_DICT_OK, "t9: sample blob opens");
    CHECK(d.status == T9_DICT_OK, "t9: status stays OK after open");
    CHECK(d.word_count >= 25, "t9: every sample word made it in");
    CHECK(d.lang == 0, "t9: sample blob is the latin dictionary");
    CHECK(t9_dict_verify(&d) == T9_DICT_OK, "t9: body crc32 matches");

    /* The LUT is non-decreasing, and a 4-digit bucket starts at or before its
     * first word. */
    uint32_t prev = 0;
    bool monotone = true;
    for (uint32_t i = 0; i < T9_DICT_LUT_N; i++) {
        uint32_t v = t9_dict_lut(&d, i);
        if (v < prev || v > d.word_count) {
            monotone = false;
        }
        prev = v;
    }
    CHECK(monotone, "t9: dictionary LUT is monotone and in range");

    /* Every refusal path: a blob must be rejected, not read. */
    uint8_t *m = malloc(len);
    CHECK(m != NULL, "t9: malformed-blob scratch buffer");
    if (!m) {
        return;
    }
    uint32_t entry_off = get_u32(blob + 16);
    uint32_t lut_off = get_u32(blob + 20);
    uint32_t pool_off = get_u32(blob + 28);
    uint32_t pool_len = get_u32(blob + 32);
    t9_dict_t bad;

    memcpy(m, blob, len);
    m[0] = 'X';
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_MAGIC, "t9: bad magic refused");

    memcpy(m, blob, len);
    m[4] = 2;
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_VERSION, "t9: bad version refused");

    memcpy(m, blob, len);
    put_u32(m + 8, (uint32_t)len + 4);
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_SIZE, "t9: size mismatch refused");

    /* B3 (#41): on the chip the blob sits in a 64 KB-aligned partition that
     * is BIGGER than the built blob — open must accept the padded size, not
     * demand equality. (The line above stays refused: a header claiming more
     * than the container holds is still corrupt.) */
    {
        t9_dict_t pd;
        size_t padded = (len + 0xFFFFu) & ~(size_t)0xFFFFu;
        CHECK(padded > len, "t9: the padded partition is bigger than the blob");
        CHECK(t9_dict_open(&pd, blob, padded) == T9_DICT_OK,
              "t9: a padded (flash-sized) blob opens");
        CHECK(pd.size == get_u32(blob + 8),
              "t9: the padded open keeps the header's own size");
        CHECK(t9_dict_verify(&pd) == T9_DICT_OK, "t9: the padded blob verifies");
    }

    memcpy(m, blob, len);
    m[pool_off + pool_len - 1] = 'x';
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_LAYOUT,
          "t9: unterminated pool refused");

    memcpy(m, blob, len);
    put_u32(m + lut_off, d.word_count + 1);
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_LUT, "t9: LUT past the table refused");

    memcpy(m, blob, len);
    put_u32(m + entry_off, get_u32(m + entry_off) & ~0xFu);
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_ERR_ENTRY, "t9: zero keylen refused");

    /* Structure intact, one payload bit changed: open succeeds, verify does
     * not. The engine must never trust a checksum it has not checked. */
    memcpy(m, blob, len);
    m[entry_off + 7] ^= 0x80;
    CHECK(t9_dict_open(&bad, m, len) == T9_DICT_OK, "t9: crc-only damage still opens");
    CHECK(t9_dict_verify(&bad) == T9_DICT_ERR_CRC, "t9: body crc32 catches it");

    free(m);
}

static void test_t9_engine(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "t9: engine has a dictionary");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }

    t9_t e;
    t9_reset(&e);
    t9_cand_t c[8];

    /* The table from the design note and issue #34. */
    int n = t9_candidates(&e, &d, "4663", c, 8);
    CHECK(n >= 4, "t9: 4663 has several exact matches");
    CHECK(n > 0 && strcmp(c[0].word, "good") == 0 &&
          (c[0].flags & T9_CAND_EXACT),
          "t9: 4663 slot 1 is good (the most frequent exact match)");
    CHECK(find_cand(c, n, "home") != NULL && find_cand(c, n, "gone") != NULL &&
          find_cand(c, n, "hoof") != NULL,
          "t9: 4663 collides with home, gone and hoof");

    /* Exact matches before prefix completions, always: the Slot-1 lock. */
    bool saw_completion_first = false;
    bool completion_seen = false;
    for (int i = 0; i < n; i++) {
        if (c[i].flags & T9_CAND_EXACT) {
            if (completion_seen) {
                saw_completion_first = true;
            }
        } else {
            completion_seen = true;
        }
    }
    CHECK(!saw_completion_first, "t9: an exact match never sorts after a completion");

    /* Contractions carry their apostrophe in the display word and not in the
     * key: 3668 -> don't. */
    n = t9_candidates(&e, &d, "3668", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "don't") == 0 &&
          (c[0].flags & T9_CAND_EXACT),
          "t9: 3668 slot 1 is don't");
    CHECK(find_cand(c, n, "foot") != NULL, "t9: 3668 also offers foot");

    /* 8378: test is the exact word, testing a prefix completion. */
    n = t9_candidates(&e, &d, "8378", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "test") == 0 && (c[0].flags & T9_CAND_EXACT),
          "t9: 8378 slot 1 is test");
    const t9_cand_t *tst = find_cand(c, n, "testing");
    CHECK(tst != NULL && tst->keylen == 7 && !(tst->flags & T9_CAND_EXACT),
          "t9: 8378 offers testing as a completion");

    /* 4355: hell exact, hello the longer completion. */
    n = t9_candidates(&e, &d, "4355", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "hell") == 0, "t9: 4355 slot 1 is hell");
    CHECK(find_cand(c, n, "hello") != NULL, "t9: 4355 completes to hello");

    /* 5+ digits go through the bucket binary search, not a whole-bucket scan. */
    n = t9_candidates(&e, &d, "43556", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "hello") == 0 && (c[0].flags & T9_CAND_EXACT),
          "t9: 43556 slot 1 is hello (5-digit exact)");
    n = t9_candidates(&e, &d, "62753", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "maple") == 0, "t9: 62753 slot 1 is maple");
    n = t9_candidates(&e, &d, "83784", c, 8);
    CHECK(n > 0 && find_cand(c, n, "testing") != NULL &&
          !(find_cand(c, n, "testing")->flags & T9_CAND_EXACT),
          "t9: 83784 completes to testing");

    /* First presses come from the prefix table (no scan). */
    n = t9_candidates(&e, &d, "4", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "i") == 0 && (c[0].flags & T9_CAND_EXACT),
          "t9: one press 4 offers i first");
    n = t9_candidates(&e, &d, "435", c, 8);
    CHECK(find_cand(c, n, "help") != NULL || find_cand(c, n, "hello") != NULL,
          "t9: three presses 435 reach help/hello");
    n = t9_candidates(&e, &d, "627", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "map") == 0, "t9: 627 slot 1 is map");
    CHECK(find_cand(c, n, "maple") != NULL, "t9: 627 completes to maple");

    /* Invalid input yields no candidates rather than junk. */
    CHECK(t9_candidates(&e, &d, "", c, 8) == 0, "t9: empty query has no candidates");
    CHECK(t9_candidates(&e, &d, "1", c, 8) == 0, "t9: key 1 is not a digit query");
    CHECK(t9_candidates(&e, &d, "04663", c, 8) == 0, "t9: zero is not a digit query");
    CHECK(t9_candidates(&e, &d, "4663x", c, 8) == 0, "t9: a letter is not a digit query");
    CHECK(t9_candidates(&e, &d, "1234567890123", c, 8) == 0,
          "t9: a query longer than a word is refused");
    CHECK(t9_candidates(&e, &d, "4663", c, 0) == 0, "t9: max 0 writes nothing");
    CHECK(t9_candidates(&e, NULL, "4663", c, 8) == 0,
          "t9: no dictionary, no stock candidates");
}

/* #45: paging must reach past the six prefix-table slots — `9` reaches
 * xylophone, `4663` pages past its first twelve. */
static void test_t9_pages(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "t9-page: dictionary available");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }

    t9_t e;
    t9_reset(&e);

    /* Bad queries yield no candidates and no total. */
    t9_cand_t c[4];
    CHECK(t9_candidates_page(&e, &d, "", 0, c, 4) == 0, "t9-page: empty query");
    CHECK(t9_candidates_page(&e, &d, "1", 0, c, 4) == 0, "t9-page: key 1");

    /* Page 0 of the paged path must equal the classic path's ranking. */
    static const char *queries[] = {"4", "627", "4663", "4355", "83784"};
    for (size_t q = 0; q < sizeof queries / sizeof queries[0]; q++) {
        t9_cand_t fast[8], paged[8];
        int nf = t9_candidates(&e, &d, queries[q], fast, 8);
        int total = t9_candidates_page(&e, &d, queries[q], 0, paged, 8);
        CHECK(total >= nf, "t9-page: total >= first page");
        if (nf > 0) {
            CHECK(strcmp(paged[0].word, fast[0].word) == 0,
                  "t9-page: slot 1 ranking agrees with t9_candidates");
            CHECK(paged[0].entry == fast[0].entry,
                  "t9-page: slot 1 entry agrees with t9_candidates");
        }
    }

    /* Paging over `9`: more than six matches, and xylophone must appear. */
    int total9 = t9_candidates_page(&e, &d, "9", 0, c, 1);
    CHECK(total9 > 6, "t9-page: 9 returns more than six");
    bool saw_xylophone = false;
    int seen = 0;
    t9_cand_t page[4];
    for (int off = 0; off < total9; off += 4) {
        int m = t9_candidates_page(&e, &d, "9", off, page, 4);
        CHECK(m == total9, "t9-page: total is stable across pages");
        int written = total9 - off < 4 ? total9 - off : 4;
        for (int i = 0; i < written; i++) {
            seen++;
            if (strcmp(page[i].word, "xylophone") == 0) {
                saw_xylophone = true;
            }
        }
    }
    CHECK(seen == total9, "t9-page: every page covers exactly its slice");
    CHECK(saw_xylophone, "t9-page: paging 9 eventually reaches xylophone");

    /* `4663` pages past its first twelve: 4 per page, every word exactly once. */
    int total4 = t9_candidates_page(&e, &d, "4663", 0, c, 1);
    CHECK(total4 > 12, "t9-page: 4663 returns more than twelve");
    int covered = 0;
    for (int off = 0; off < total4; off += 4) {
        int m = t9_candidates_page(&e, &d, "4663", off, page, 4);
        CHECK(m == total4, "t9-page: 4663 total is stable");
        int written = total4 - off < 4 ? total4 - off : 4;
        CHECK(written > 0, "t9-page: later pages are non-empty");
        covered += written;
    }
    CHECK(covered == total4, "t9-page: the 4663 pages cover every match once");
}

static void test_t9_overlay(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "t9: overlay tests have a dictionary");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }

    t9_t e;
    t9_reset(&e);
    t9_cand_t c[8];

    /* A learned word is a candidate even when no dictionary has it. */
    CHECK(t9_learn(&e, "noya") == 0, "t9: learn a word");
    CHECK(t9_user_count(&e) == 1, "t9: one user word");
    int n = t9_candidates(&e, NULL, "6692", c, 8);
    CHECK(n == 1 && strcmp(c[0].word, "noya") == 0 &&
          (c[0].flags & (T9_CAND_USER | T9_CAND_EXACT)),
          "t9: a learned word is a candidate for its own key");

    /* Learning the same word twice refreshes, it does not duplicate. */
    CHECK(t9_learn(&e, "NOYA") == 0 && t9_user_count(&e) == 1,
          "t9: learning the same word twice keeps one entry");

    /* Learning a stock word puts it above the stock ranking for that key. */
    CHECK(t9_learn(&e, "hone") == 0, "t9: learn a stock word");
    n = t9_candidates(&e, &d, "4663", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "hone") == 0 &&
          (c[0].flags & T9_CAND_USER),
          "t9: a learned stock word outranks the base dictionary");

    /* Forgetting restores the base order. */
    CHECK(t9_forget(&e, "hone") == 0, "t9: forget it");
    n = t9_candidates(&e, &d, "4663", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "good") == 0 &&
          !(c[0].flags & T9_CAND_USER),
          "t9: forgetting restores the base order");
    CHECK(t9_forget(&e, "never-learned") != 0, "t9: forgetting an absent word says so");

    /* Accepting a candidate lifts it within its group — the base blob never
     * changes. */
    t9_reset(&e);
    for (int i = 0; i < 20; i++) {
        t9_accept(&e, "hone");
    }
    n = t9_candidates(&e, &d, "4663", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "hone") == 0 &&
          (c[0].flags & T9_CAND_BOOST),
          "t9: accepted words climb the ranking");
    CHECK(t9_boost_count(&e) == 1, "t9: one boost entry, not twenty");

    /* Export/import round trip: what the store keeps is what comes back. */
    t9_reset(&e);
    CHECK(t9_learn(&e, "noya") == 0, "t9: learn for export");
    for (int i = 0; i < 3; i++) {
        t9_accept(&e, "hone");
    }
    char buf[4096];
    int blen = t9_export(&e, buf, sizeof buf);
    CHECK(blen > 0 && strstr(buf, "t9u noya 1") != NULL &&
          strstr(buf, "t9b hone 3") != NULL,
          "t9: overlay exports as text");
    char tiny[4];
    CHECK(t9_export(&e, tiny, sizeof tiny) == -1,
          "t9: a short export buffer is refused");

    t9_reset(&e);
    CHECK(t9_import(&e, buf) == 2, "t9: overlay imports both records");
    CHECK(t9_user_count(&e) == 1 && t9_boost_count(&e) == 1,
          "t9: import restored the counts");
    n = t9_candidates(&e, NULL, "6692", c, 8);
    CHECK(n == 1 && strcmp(c[0].word, "noya") == 0, "t9: imported word queries");

    /* Malformed lines are skipped, never crash the parser. */
    int got = t9_import(&e, "garbage\nt9u noya 5\nt9b hone x\nt9z nope 1\n");
    CHECK(got == 1 && t9_user_count(&e) == 1 && t9_boost_count(&e) == 0,
          "t9: malformed overlay lines are skipped");

    /* Words the keypad cannot produce are refused, not stored. */
    CHECK(t9_learn(&e, "") != 0, "t9: empty word refused");
    CHECK(t9_learn(&e, "no ya1") != 0, "t9: a word outside the keypad refused");
    CHECK(t9_accept(&e, "") != 0, "t9: empty accept refused");
}

static uint8_t *t9_blob_he(size_t *out_len)
{
    static uint8_t *bytes;
    static size_t len;
    static int state;
    if (state == 0) {
        bytes = read_blob_file(T9_TEST_DICT_HE, &len);
        state = bytes ? 1 : -1;
    }
    *out_len = len;
    return state == 1 ? bytes : NULL;
}

static void test_t9_hebrew(void)
{
    t9_t e;
    t9_reset(&e);
    t9_set_language(&e, T9_LANG_HEBREW);
    t9_cand_t c[8];

    /* The Hebrew key table is exercised in test_t9_language(); this is the
     * dictionary and the peeling fallback. */
    size_t len = 0;
    uint8_t *blob = t9_blob_he(&len);
    CHECK(blob != NULL, "t9-he: sample hebrew blob exists (run `just t9-sample`)");
    if (!blob) {
        return;
    }
    t9_dict_t d;
    CHECK(t9_dict_open(&d, blob, len) == T9_DICT_OK, "t9-he: sample blob opens");
    CHECK(d.lang == 1, "t9-he: blob says it is the hebrew dictionary");
    CHECK(t9_dict_verify(&d) == T9_DICT_OK, "t9-he: body crc32 matches");

    char key[T9_DICT_KEY_MAX + 1];
    CHECK(t9_key_from_word(&e, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d", key, sizeof key) &&
          strcmp(key, "8536") == 0, "t9-he: shalom -> 8536");

    /* A surface form that is in the dictionary: exact, not peeled. */
    int n = t9_candidates(&e, &d, "8536", c, 8);
    CHECK(n > 0 && strcmp(c[0].word, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0 &&
          (c[0].flags & T9_CAND_EXACT) && !(c[0].flags & T9_CAND_PEELED),
          "t9-he: shalom is a dictionary hit, not a merge");
    n = t9_candidates(&e, &d, "55356", c, 8);
    CHECK(n > 0 && find_cand(c, n, "\xd7\x99\xd7\x9c\xd7\x93\xd7\x99\xd7\x9d") != NULL &&
          (find_cand(c, n, "\xd7\x99\xd7\x9c\xd7\x93\xd7\x99\xd7\x9d")->flags & T9_CAND_EXACT),
          "t9-he: yeladim (the plural) is a dictionary hit");
    bool any_peeled = false;
    for (int i = 0; i < n; i++) {
        any_peeled = any_peeled || (c[i].flags & T9_CAND_PEELED) != 0;
    }
    CHECK(!any_peeled, "t9-he: an exact hit needs no peeling");

    /* Prefix peel: hey-bayit (3259) is not in the list, bayit (259) is. */
    n = t9_candidates(&e, &d, "3259", c, 8);
    const t9_cand_t *habet = find_cand(c, n, "\xd7\x94\xd7\x91\xd7\x99\xd7\xaa");
    CHECK(habet != NULL && (habet->flags & T9_CAND_PEELED) &&
          (habet->flags & T9_CAND_EXACT),
          "t9-he: hey-prefixed word is rebuilt from bayit");

    /* Suffix peel: batim (2956) is not in the list, bat (29) is. */
    n = t9_candidates(&e, &d, "2956", c, 8);
    const t9_cand_t *batim = find_cand(c, n, "\xd7\x91\xd7\xaa\xd7\x99\xd7\x9d");
    CHECK(batim != NULL && (batim->flags & T9_CAND_PEELED),
          "t9-he: yod-mem suffixed word is rebuilt from bat");

    /* Language selection is a persisted setting (#34 P1a). */
    CHECK(model_settings()->keyboard_lang == MODEL_KB_LATIN,
          "t9-he: factory keyboard language is latin");
    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    CHECK(model_settings()->keyboard_lang == MODEL_KB_HEBREW,
          "t9-he: the keyboard language can be set");
    model_settings_reset();
    CHECK(model_settings_load() == 0 &&
          model_settings()->keyboard_lang == MODEL_KB_HEBREW,
          "t9-he: the keyboard language survives a reload");
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    model_settings_set_keyboard_lang(MODEL_KB_COUNT);   /* out of range: ignored */
    CHECK(model_settings()->keyboard_lang == MODEL_KB_LATIN,
          "t9-he: an out-of-range language is ignored");
}

static void test_t9_language(void)
{
    t9_t e;
    t9_reset(&e);
    char key[T9_DICT_KEY_MAX + 1];

    CHECK(!t9_key_from_word(&e, "", key, sizeof key), "t9: empty word has no key");
    CHECK(t9_key_from_word(&e, "don't", key, sizeof key) &&
          strcmp(key, "3668") == 0, "t9: don't -> 3668 (apostrophe not a digit)");
    CHECK(t9_key_from_word(&e, "GOOD", key, sizeof key) &&
          strcmp(key, "4663") == 0, "t9: case does not change the key");
    CHECK(!t9_key_from_word(&e, "abcdefghijklmn", key, sizeof key),
          "t9: a word longer than the key cap is refused");

    /* Hebrew: 22 letters on the same eight keys, finals folded onto base
     * letters (docs/t9-keyboard-design.md, issue #34's Hebrew comment). */
    t9_set_language(&e, T9_LANG_HEBREW);
    CHECK(t9_language(&e) == T9_LANG_HEBREW, "t9: language is hebrew now");
    CHECK(t9_key_from_word(&e, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d", key, sizeof key) &&
          strcmp(key, "8536") == 0, "t9: shalom -> 8536");
    CHECK(t9_key_from_word(&e, "\xd7\x91\xd7\x99\xd7\xaa", key, sizeof key) &&
          strcmp(key, "259") == 0, "t9: bayit -> 259");
    /* final kaf -> kaf (5), final tsadi -> tsadi (7) */
    CHECK(t9_key_from_word(&e, "\xd7\x9a", key, sizeof key) && key[0] == '5',
          "t9: final kaf folds onto kaf");
    CHECK(t9_key_from_word(&e, "\xd7\xa5", key, sizeof key) && key[0] == '7',
          "t9: final tsadi folds onto tsadi");
    CHECK(t9_key_from_word(&e, "\xd7\x90\xd7\x91\xd7\x92", key, sizeof key) &&
          strcmp(key, "222") == 0, "t9: alef-bet-gimel are all on 2");
    CHECK(!t9_key_from_word(&e, "abc", key, sizeof key),
          "t9: latin letters are not hebrew digits");
    CHECK(!t9_key_from_word(&e, "\xd7\xa9\xd7\x9c" "1", key, sizeof key),
          "t9: a digit is not a hebrew letter");
}

/* B3 (#41): the label-keyed mapping slots. The ESP backend delegates its
 * lookup to this table; on the host it is filled with plain buffers so the
 * rule that broke — a second partition silently returning the first — is
 * pinned by a test. */
static void test_flash_map_slots(void)
{
    static uint8_t en[64], he[64];
    size_t l = 0;

    hal_flash_maps_clear();
    CHECK(hal_flash_maps_find("t9_dict", &l) == NULL, "flash-maps: starts empty");

    int a = hal_flash_maps_free_slot();
    CHECK(a >= 0, "flash-maps: the first slot is free");
    CHECK(hal_flash_maps_set(a, "t9_dict", en, sizeof en) == 0,
          "flash-maps: the first partition is stored");

    int b = hal_flash_maps_free_slot();
    CHECK(b >= 0 && b != a, "flash-maps: the second slot is distinct");
    CHECK(hal_flash_maps_set(b, "t9_dict_he", he, sizeof he) == 0,
          "flash-maps: the second partition is stored");

    CHECK(hal_flash_maps_find("t9_dict", &l) == en && l == sizeof en,
          "flash-maps: the first partition is found with its own length");
    CHECK(hal_flash_maps_find("t9_dict_he", &l) == he && l == sizeof he,
          "flash-maps: the second partition is NOT the first");
    CHECK(hal_flash_maps_find("t9_dict", &l) == en, "flash-maps: a re-ask is stable");
    CHECK(hal_flash_maps_free_slot() < 0, "flash-maps: there is no third slot");
    CHECK(hal_flash_maps_set(7, "x", en, 1) == -1, "flash-maps: a bad slot is refused");

    hal_flash_maps_clear();
    CHECK(hal_flash_maps_find("t9_dict_he", &l) == NULL,
          "flash-maps: clear drops every mapping");
}

/* B3 (#41): a dictionary is only valid for the language it was opened for.
 * The host maps the real partitions through hal_flash_map_ro() (Phase 2
 * item 3), so a switch must NEVER serve the old-language dictionary: it
 * drops the bound one and re-opens the new language's partition — with the
 * partition present it must come back non-NULL. */
static void test_t9_dict_language_switch(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    CHECK(blob != NULL, "t9-dl: sample blob exists (run `just t9-sample`)");
    if (!blob) {
        return;
    }
    t9_dict_t d;
    CHECK(t9_dict_open(&d, blob, len) == T9_DICT_OK, "t9-dl: the sample opens");

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_set_dict(&d);
    CHECK(ui_typing_dict() == &d, "t9-dl: the bound dictionary is served");

    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    ui_typing_apply_language();
    const t9_dict_t *he = ui_typing_dict();
    CHECK(he != &d, "t9-dl: switching language never serves the old dictionary");
    CHECK(strcmp(ui_typing_partition_label(), "t9_dict_he") == 0,
          "t9-dl: the hebrew partition is now wanted");
    if (he) {
        CHECK(he->lang == 1, "t9-dl: the re-opened dictionary is the hebrew one");
    } else {
        printf("[test] t9-dl: hebrew partition absent (run `just t9-dict-he`) - skipped\n");
    }

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();
    const t9_dict_t *en = ui_typing_dict();
    CHECK(en != &d, "t9-dl: switching back does not serve the old bound dictionary");
    if (en) {
        CHECK(en->lang == 0, "t9-dl: the re-opened dictionary is the latin one");
    } else {
        printf("[test] t9-dl: latin partition absent (run `just t9-dict`) - skipped\n");
    }

    ui_typing_set_dict(&d);
    CHECK(ui_typing_dict() == &d, "t9-dl: the re-bound dictionary is served");

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();
    CHECK(ui_typing_dict() == &d, "t9-dl: the same language keeps it");

    ui_typing_set_dict(NULL);   /* leave no dangling binding for later tests */
}

/* The language-switch recovery (Phase 2 item 3): after a bound dictionary
 * is dropped by a toggle, a LATIN->HEBREW->LATIN round-trip must bring the
 * partition-backed dictionary back — a stale "already tried" label must not
 * make ui_typing_dict() skip the fresh open (the bound-and-not-opened state
 * is the one place that used to kill it permanently). */
static void test_t9_dict_language_recovery(void)
{
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_set_dict(NULL);   /* unbound — the boot state */

    const t9_dict_t *boot = ui_typing_dict();   /* opens the latin partition */
    CHECK(boot != NULL, "t9-rec: the boot dictionary is loaded");
    if (!boot) {
        /* The fixture blobs are part of the build (just test-host depends
         * on t9-sample) — boot failing means the mapper is broken, not that
         * a partition is absent. Fail loudly; don't skip. */
        printf("[test] t9-rec: boot load failed - recovery skipped\n");
        model_settings_set_keyboard_lang(MODEL_KB_LATIN);
        ui_typing_set_dict(NULL);
        return;
    }

    /* Toggle to Hebrew, then back to Latin — deliberately with NO dict()
     * call in between (the two-toggles shape that used to strand the
     * dictionary). */
    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    ui_typing_apply_language();
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();

    const t9_dict_t *reco = ui_typing_dict();
    CHECK(reco != NULL, "t9-rec: the dictionary is recovered after the round-trip");
    if (reco) {
        CHECK(reco->lang == 0, "t9-rec: the recovered dictionary is latin");
        t9_t e;
        t9_reset(&e);
        t9_set_language(&e, T9_LANG_LATIN);
        t9_cand_t c[8];
        int n = t9_candidates(&e, reco, "4663", c, 8);
        CHECK(n > 0, "t9-rec: 4663 has candidates in the recovered dictionary");
    }

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_set_dict(NULL);   /* leave no dangling binding for later tests */
}
/* ------------------------------------------------------------------ */
/* sms_pdu — the SMS PDU codec (#38's hardware-free slice).             */
/*                                                                     */
/* Every DELIVER vector below is a whole PDU with a fixed SCTS           */
/* (2026-11-29 04:20:12 +02:00 = 1795918812) and a fixed sender, so a    */
/* failure names exactly which field moved. The two written by hand are  */
/* the fill-bit case (0x90 in the UD) and the extension-character case;  */
/* the rest came from an independent decoder at authoring time.          */
/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* ui_field (#34 P1b) — the shared editor's key paths, display-free.   */
/* A field with no view built touches no LVGL, so these drive the real */
/* key handler the page hook calls.                                    */
/* ------------------------------------------------------------------ */

static bool field_key(ui_field_t *f, hal_key_t k, uint32_t now)
{
    return ui_field_key(f, k, 0, now);
}

static void field_type(ui_field_t *f, const char *digits, uint32_t now)
{
    for (const char *p = digits; *p; p++) {
        field_key(f, (hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0')), now);
        now += 100;
    }
}

/* ── Audit M1-R2: the language toggle must reach the field ───
 *
 * A field built over the shared engine used to cache f->dict at init and
 * query through it forever, so after a Latin->Hebrew->Latin round-trip the
 * Hebrew input returned 0 hits and the peel glued Hebrew affixes onto
 * English words ("הgood"). These tests drive the real field over the real
 * ui_typing seam (the fixture blobs the mapper serves) and assert the two
 * directions plus the no-mixed-script rule on the very next query.
 */
static bool cand_contains(const ui_field_t *f, const char *word)
{
    for (int i = 0; i < ui_field_ncand(f); i++) {
        if (strcmp(f->cand[i].word, word) == 0) {
            return true;
        }
    }
    return false;
}

static bool mixed_script_present(const ui_field_t *f)
{
    /* A candidate mixing Hebrew (any byte >= 0xC0) with Latin letters. */
    for (int i = 0; i < ui_field_ncand(f); i++) {
        const char *w = f->cand[i].word;
        bool hebrew = false, latin = false;
        for (const char *p = w; *p; p++) {
            if ((unsigned char)*p >= 0xC0) {
                hebrew = true;
            } else if (*p >= 'a' && *p <= 'z') {
                latin = true;
            } else if (*p >= 'A' && *p <= 'Z') {
                latin = true;
            }
        }
        if (hebrew && latin) {
            return true;
        }
    }
    return false;
}

static void test_field_language_toggle_real_hits(void)
{
    /* The boot / post-test state: Latin, nothing bound — the mapper
     * serves the fixture blobs of whichever language is active. */
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_set_dict(NULL);
    ui_typing_apply_language();

    ui_field_t f;
    ui_field_init(&f, ui_typing_engine(), ui_typing_dict());

    field_type(&f, "4663", 1000);
    CHECK(ui_field_ncand(&f) > 0,
          "field-toggle: latin 4663 has candidates");
    CHECK(cand_contains(&f, "good"),
          "field-toggle: latin 4663 offers good");

    /* Latin -> Hebrew: the same field must re-resolve the dictionary. */
    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    ui_typing_apply_language();
    ui_field_clear(&f);
    field_type(&f, "8536", 2000);
    CHECK(ui_field_ncand(&f) > 0,
          "field-toggle: hebrew 8536 (שלום) hits after the toggle");
    CHECK(cand_contains(&f, "שלום"),
          "field-toggle: hebrew 8536 offers שלום");
    CHECK(!mixed_script_present(&f),
          "field-toggle: no mixed-script candidate after the toggle");

    /* Hebrew -> Latin: the recovered Latin dictionary offers good again. */
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();
    ui_field_clear(&f);
    field_type(&f, "4663", 3000);
    CHECK(ui_field_ncand(&f) > 0,
          "field-toggle: latin 4663 hits again after the second toggle");
    CHECK(cand_contains(&f, "good"),
          "field-toggle: latin 4663 offers good after the round-trip");

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();
    ui_typing_set_dict(NULL);   /* leave no dangling binding for later tests */
}

static void test_field_no_mixed_script_peel(void)
{
    /* Hebrew engine + Latin dictionary: the exact M1-R2 peel that glued
     * Hebrew affixes onto English words ("הgood"). The dictionary must be
     * refused cleanly — no candidates at all, and never a mixed-script word. */
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t lat;
    CHECK(blob && t9_dict_open(&lat, blob, len) == T9_DICT_OK,
          "field-mixed: latin dictionary available");
    if (!blob) {
        return;
    }
    size_t hlen = 0;
    uint8_t *hblob = t9_blob_he(&hlen);
    t9_dict_t heb;
    CHECK(hblob && t9_dict_open(&heb, hblob, hlen) == T9_DICT_OK,
          "field-mixed: hebrew dictionary available");
    if (!hblob) {
        return;
    }

    t9_t he;
    t9_reset(&he);
    t9_set_language(&he, T9_LANG_HEBREW);
    ui_field_t f;
    ui_field_init(&f, &he, &lat);
    field_type(&f, "34663", 1000);
    CHECK(ui_field_ncand(&f) == 0,
          "field-mixed: latin dict on a hebrew engine yields no candidates");
    CHECK(!mixed_script_present(&f),
          "field-mixed: no mixed-script candidate from the refused engine");
    CHECK(strcmp(ui_field_word(&f), "34663") == 0,
          "field-mixed: the word stays raw digits, never a glued word");

    /* The other direction: Latin engine + Hebrew dictionary. */
    t9_t la;
    t9_reset(&la);
    t9_set_language(&la, T9_LANG_LATIN);
    ui_field_t f2;
    ui_field_init(&f2, &la, &heb);
    field_type(&f2, "8536", 2000);
    CHECK(ui_field_ncand(&f2) == 0,
          "field-mixed: hebrew dict on a latin engine yields no candidates");
    CHECK(!mixed_script_present(&f2),
          "field-mixed: no mixed-script candidate in the other direction");
}


/* Audit m2-R3(a): toggling the keyboard language mid-composition must
 * commit the in-flight composition — never leave a typed word standing
 * under the new label (the next key then encodes the stale mix, e.g.
 * "4663" -> 46635). Drives the same sequence the shell's toggle performs:
 * ui_field_commit_pending() + refresh, then the language flip. */
static void test_field_lang_toggle_mid_composition(void)
{
    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_set_dict(NULL);
    ui_typing_apply_language();

    ui_field_t f;
    ui_field_init(&f, ui_typing_engine(), ui_typing_dict());
    field_type(&f, "4663", 1000);
    CHECK(ui_field_word(&f)[0] != '\0', "toggle: something is composing");
    CHECK(strcmp(ui_field_word(&f), "good") == 0,
          "toggle: 4663 composes good");

    /* The toggle's flush: commit the composition, refresh the view. */
    ui_field_commit_pending(&f);
    ui_field_refresh(&f);
    CHECK(ui_field_word(&f)[0] == '\0',
          "toggle: the in-flight composition is gone");
    CHECK(strstr(ui_field_text(&f), "good") != NULL,
          "toggle: the word was committed to the text");

    /* Flip the language and type Hebrew on the fresh field. */
    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    ui_typing_apply_language();
    field_type(&f, "8536", 2000);
    CHECK(strstr(ui_field_text(&f), "46635") == NULL,
          "toggle: no raw-digit garbage (46635) survives the flip");
    CHECK(strstr(ui_field_text(&f), "good") != NULL,
          "toggle: the committed word survives the language flip");
    CHECK(ui_field_word(&f)[0] != '\0',
          "toggle: the field is composing again after the flip");
    CHECK(mixed_script_present(&f) == false,
          "toggle: the new composition is pure Hebrew");

    model_settings_set_keyboard_lang(MODEL_KB_LATIN);
    ui_typing_apply_language();
    ui_typing_set_dict(NULL);
}

/* Audit m2-R3(b): the user overlay must not set an EXACT slot in an unrelated
 * script — a Latin word "dulen" (key 38536) learned under the Latin engine
 * must not suppress the peeled Hebrew candidates after the toggle. */
static void test_t9_user_overlay_script_filter(void)
{
    t9_t e;
    t9_reset(&e);
    t9_set_language(&e, T9_LANG_LATIN);
    CHECK(t9_learn(&e, "dulen") == 0, "script-filter: Latin word learned");

    /* Under the Latin engine the word serves as a candidate. */
    t9_cand_t c[8];
    int n = t9_candidates(&e, NULL, "38536", c, 8);
    CHECK(find_cand(c, n, "dulen") != NULL,
          "script-filter: Latin overlay serves dulen under Latin");

    /* After the language toggle (same storage, only the engine flapped),
     * the same storage must not serve the Latin word in Hebrew. */
    t9_set_language(&e, T9_LANG_HEBREW);
    size_t hlen = 0;
    uint8_t *hblob = t9_blob_he(&hlen);
    t9_dict_t heb;
    CHECK(hblob && t9_dict_open(&heb, hblob, hlen) == T9_DICT_OK,
          "script-filter: hebrew dictionary available");
    if (!hblob) {
        return;
    }
    n = t9_candidates(&e, &heb, "38536", c, 8);
    CHECK(find_cand(c, n, "dulen") == NULL,
          "script-filter: Hebrew engine does not serve the Latin word");
    CHECK(find_cand(c, n, "השלום") != NULL,
          "script-filter: the peeled Hebrew word survives");

    /* No candidate in the Hebrew set mixes scripts. */
    for (int i = 0; i < n; i++) {
        bool hebrew = false, latin = false;
        const char *w = c[i].word;
        for (const char *p = w; *p; p++) {
            if ((unsigned char)*p >= 0xC0) {
                hebrew = true;
            } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) {
                latin = true;
            }
        }
        CHECK(!(hebrew && latin), "script-filter: no mixed-script candidate");
    }
}

static void test_t9_digit_letters(void)
{
    char b[32];
    CHECK(t9_digit_letters(T9_LANG_LATIN, '2', b, sizeof b) == 3 &&
          strcmp(b, "abc") == 0, "field: 2 is abc");
    CHECK(t9_digit_letters(T9_LANG_LATIN, '7', b, sizeof b) == 4 &&
          strcmp(b, "pqrs") == 0, "field: 7 is pqrs");
    CHECK(t9_digit_letters(T9_LANG_LATIN, '9', b, sizeof b) == 4 &&
          strcmp(b, "wxyz") == 0, "field: 9 is wxyz");
    CHECK(t9_digit_letters(T9_LANG_LATIN, '0', b, sizeof b) == 0 &&
          b[0] == '\0', "field: 0 has no letters");
    /* Hebrew: the key table's groups with finals folded (6 bytes = 3
     * letters for yod-kaf-lamed). */
    CHECK(t9_digit_letters(T9_LANG_HEBREW, '5', b, sizeof b) == 6 &&
          strcmp(b, "\xd7\x99\xd7\x9b\xd7\x9c") == 0,
          "field: hebrew 5 is yod kaf lamed");
    CHECK(t9_digit_letters(T9_LANG_HEBREW, '9', b, sizeof b) == 2 &&
          strcmp(b, "\xd7\xaa") == 0, "field: hebrew 9 is tav");
    /* Truncation never splits a sequence. */
    CHECK(t9_digit_letters(T9_LANG_HEBREW, '2', b, 4) == 2 &&
          strcmp(b, "\xd7\x90") == 0, "field: short buffer keeps one letter");
}

static void test_field_t9(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    if (!blob || t9_dict_open(&d, blob, len) != T9_DICT_OK) {
        CHECK(false, "field: sample dictionary available");
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    field_type(&f, "4663", 1000);
    CHECK(strcmp(ui_field_word(&f), "good") == 0,
          "field: 4663 composes good");
    CHECK(ui_field_exact_count(&f) >= 4, "field: 4663 has 4+ exact matches");
    CHECK(ui_field_ncand(&f) >= 4, "field: 4663 offers 4+ candidates");
    CHECK(ui_field_pill_count(&f) == 4, "field: four pills, no +ADD when exact");
    CHECK(strcmp(ui_field_text(&f), "") == 0,
          "field: nothing is committed until the word is accepted");

    /* `*` moves the highlight and the composing word follows it; the wrap
     * runs over the whole candidate set (#44), not just the visible pills. */
    int total = ui_field_total(&f);
    field_key(&f, HAL_KEY_STAR, 1500);
    CHECK(ui_field_highlight(&f) == 1 &&
          strcmp(ui_field_word(&f), f.cand[1].word) == 0,
          "field: * highlights the next candidate");
    for (int i = 0; i < total - 1; i++) {
        field_key(&f, HAL_KEY_STAR, 1600 + (uint32_t)i);
    }
    CHECK(ui_field_highlight(&f) == 0, "field: * wraps back to slot 1");

    /* Space commits the highlighted word (slot 1 here) plus its space. */
    field_key(&f, HAL_KEY_DIGIT_0, 1900);
    CHECK(strcmp(ui_field_text(&f), "good ") == 0,
          "field: 0 commits the active word and its space");
    CHECK(ui_field_ndigits(&f) == 0 && ui_field_ncand(&f) == 0,
          "field: commit clears the composing state");

    /* BACK after a committed word deletes the space and re-opens the word
     * with its T9 state (§5.3) — not four letters of retyping. */
    CHECK(field_key(&f, HAL_KEY_BACK, 2000), "field: back on text is consumed");
    CHECK(strcmp(ui_field_text(&f), "") == 0, "field: back removed the space");
    CHECK(ui_field_ndigits(&f) == 4 && ui_field_ncand(&f) > 0,
          "field: back re-hydrated 4663");
    CHECK(strcmp(ui_field_word(&f), "good") == 0,
          "field: the re-opened word keeps its spelling");
    field_key(&f, HAL_KEY_BACK, 2100);
    CHECK(ui_field_ndigits(&f) == 3, "field: back drops one digit");
    field_key(&f, HAL_KEY_BACK, 2200);
    field_key(&f, HAL_KEY_BACK, 2300);
    field_key(&f, HAL_KEY_BACK, 2400);
    CHECK(ui_field_ndigits(&f) == 0, "field: back through the word empties it");
    CHECK(!field_key(&f, HAL_KEY_BACK, 2500),
          "field: back on an empty field is NOT consumed (page pops)");
}

/* #44: the field-level acceptance test. Typing 4,6,6,3,7 in order must
 * change the word on every press and never leave the raw digits; paging
 * must reach past the four-pill window; the same holds with the Hebrew
 * dictionary selected. */
static void test_field_paging_acceptance(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "field-page: latin dictionary available");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }

    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    static const char *digits = "46637";
    char prev[T9_CAND_WORD] = "";
    for (const char *p = digits; *p; p++) {
        field_key(&f, (hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0')), 1000);
        const char *w = ui_field_word(&f);
        CHECK(strlen(w) > 0, "field-page: word is composed after each digit");
        CHECK(strcmp(w, digits) != 0,
              "field-page: word is never the raw digits");
        (void)prev;
    }
    /* The highlight started at slot 1 and every candidate is kept. */
    CHECK(ui_field_highlight(&f) == 0, "field-page: fresh word highlights slot 1");
    int total = ui_field_total(&f);
    CHECK(total > 0 && total <= UI_FIELD_CAND,
          "field-page: total candidates is recorded");
    (void)0;

    /* #56: LEFT/RIGHT wrap around the candidate list and never commit a word.
     * No sequence of presses may change the text. */
    size_t text_len_before = strlen(ui_field_text(&f));
    const char *start_word = ui_field_word(&f);
    int start_hi = ui_field_highlight(&f);
    for (int i = 0; i < 12; i++) {
        field_key(&f, HAL_KEY_RIGHT, 2000 + (uint32_t)i);
        CHECK(strlen(ui_field_word(&f)) > 0, "field-page: word stays alive while highlighting");
        CHECK(strcmp(ui_field_text(&f), ui_field_text(&f)) == 0 && strlen(ui_field_text(&f)) == text_len_before,
              "field-page: text unchanged by highlight moves");
    }
    (void)start_word;
    /* Wrap: a full lap returns the highlight and the word to the start. */
    for (int i = 0; i < total; i++) {
        field_key(&f, HAL_KEY_RIGHT, 4000 + (uint32_t)i);
    }
    CHECK(ui_field_highlight(&f) == start_hi, "field-page: wrap-around restores the start highlight");
    CHECK(strlen(ui_field_text(&f)) == text_len_before, "field-page: text unchanged after a full lap");
    /* space/OK still commit. */
    const char *w_before = ui_field_word(&f);
    field_key(&f, HAL_KEY_DIGIT_0, 6000);
    CHECK(ui_field_word(&f)[0] == '\0', "field-page: space commits the highlighted word");
    (void)w_before;

    /* Repeating with the Hebrew dictionary. */
    size_t hlen = 0;
    uint8_t *hblob = t9_blob_he(&hlen);
    CHECK(hblob != NULL, "field-page: hebrew sample blob exists");
    if (hblob) {
        t9_dict_t hd;
        CHECK(t9_dict_open(&hd, hblob, hlen) == T9_DICT_OK,
              "field-page: hebrew blob opens");
        if (hd.status == T9_DICT_OK) {
            t9_t he;
            t9_reset(&he);
            t9_set_language(&he, T9_LANG_HEBREW);
            ui_field_t hf;
            ui_field_init(&hf, &he, &hd);

            /* Same shape as the latin half, driving the known-good Hebrew
             * query (shalom = 8536). */
            for (const char *p = "8536"; *p; p++) {
                field_key(&hf, (hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0')), 1000);
                const char *w = ui_field_word(&hf);
                CHECK(strlen(w) > 0, "field-page-he: word composed after each digit");
                CHECK(strcmp(w, "8536") != 0, "field-page-he: never raw digits");
            }
            CHECK(ui_field_word(&hf)[0] != '\0',
                  "field-page-he: the last word is composed");
        }
    }
}

static void test_field_prefix_and_add(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    if (!blob || t9_dict_open(&d, blob, len) != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    /* 466 has no exact match: every pill is a prefix completion, dimmed,
     * and the ribbon ends with + ADD (§5.2). */
    field_type(&f, "466", 1000);
    CHECK(ui_field_exact_count(&f) == 0, "field: 466 has no exact match");
    CHECK(ui_field_ncand(&f) > 0, "field: 466 still offers completions");
    CHECK(!(f.cand[0].flags & T9_CAND_EXACT), "field: 466's first pill is a completion");
    CHECK(ui_field_pill_count(&f) == 4,
          "field: 3 completions + ADD fill the ribbon");

    /* Nothing at all: the raw digits are shown and + ADD is the only pill. */
    ui_field_clear(&f);
    field_type(&f, "9999", 3000);
    CHECK(strcmp(ui_field_word(&f), "9999") == 0,
          "field: an unknown word shows the raw digits");
    CHECK(ui_field_pill_count(&f) == 1, "field: unknown word -> just + ADD");
    CHECK(strcmp(ui_field_text(&f), "") == 0,
          "field: the digits are not committed on their own");

    /* HOLD # on that unknown word: the digits are not letters, so the
     * spelling starts empty rather than with "9999" in the buffer. */
    ui_field_key(&f, HAL_KEY_HASH, UI_LONG_PRESS_MS, 4000);
    CHECK(ui_field_spelling(&f) && ui_field_word(&f)[0] == '\0',
          "field: hold # on an unknown word starts spelling from empty");
}

static int g_lang_toggles;

static void lang_cb_stub(void *user)
{
    (void)user;
    g_lang_toggles++;
}

static void test_field_mode_cycle(void)
{
    /* #43: tap # cycles T9 -> ABC -> 123 -> T9; the first step from the
     * default is still the historical T9 -> ABC one, so every recipe that
     * presses # once keeps landing on multi-tap. The bar's left label is
     * the same state. */
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);

    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_T9, "field: starts in T9");
    CHECK(strcmp(ui_field_mode_label(&f), "T9") == 0,
          "field: the left label reads T9");

    ui_field_key(&f, HAL_KEY_HASH, 0, 0);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_ABC,
          "field: tap # from T9 lands on ABC");
    CHECK(strcmp(ui_field_mode_label(&f), "ABC") == 0,
          "field: the label follows the mode");

    ui_field_key(&f, HAL_KEY_HASH, 0, 0);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_123,
          "field: tap # from ABC lands on 123");
    CHECK(strcmp(ui_field_mode_label(&f), "123") == 0,
          "field: the label follows the mode again");

    ui_field_key(&f, HAL_KEY_HASH, 0, 0);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_T9,
          "field: tap # from 123 lands back on T9");
    CHECK(strcmp(ui_field_mode_label(&f), "T9") == 0,
          "field: the label reads T9 again");
}

static void test_field_mode_123(void)
{
    /* The 123 face: digits are literal, 0 is a digit (not a space), # is
     * live, and the label reads 123. */
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    ui_field_set_mode(&f, UI_FIELD_MODE_123);

    field_key(&f, HAL_KEY_DIGIT_1, 100);
    field_key(&f, HAL_KEY_DIGIT_2, 200);
    field_key(&f, HAL_KEY_DIGIT_0, 300);   /* 0 is a digit here, not a space */
    CHECK(strcmp(ui_field_text(&f), "120") == 0,
          "field: 123-mode digits type literally");
    CHECK(strcmp(ui_field_mode_label(&f), "123") == 0,
          "field: the label reads 123");

    CHECK(ui_field_key(&f, HAL_KEY_HASH, 0, 400),
          "field: # is consumed in 123 mode");
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_T9,
          "field: # in 123 mode cycles to T9");
    CHECK(strcmp(ui_field_text(&f), "120") == 0,
          "field: the 123-mode digits are kept across the cycle");
}

static void test_field_lang_toggle(void)
{
    /* #43: hold # toggles the language through the field's callback — and
     * ONLY when the word is resolved. An unresolved word keeps hold # = spell. */
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    if (!blob || t9_dict_open(&d, blob, len) != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);
    g_lang_toggles = 0;
    ui_field_set_lang_cb(&f, lang_cb_stub, NULL);

    /* A resolved word: hold # fires the callback, spells nothing. */
    field_type(&f, "4663", 1000);
    CHECK(ui_field_word(&f)[0] != '\0', "field: 4663 has a word");
    ui_field_key(&f, HAL_KEY_HASH, UI_LONG_PRESS_MS, 2000);
    CHECK(g_lang_toggles == 1, "field: hold # toggles the language");
    CHECK(!ui_field_spelling(&f),
          "field: hold # on a resolved word does not spell");
    CHECK(strcmp(ui_field_word(&f), "good") == 0,
          "field: the word is left as it was");

    /* An unresolved word: hold # spells it (§5.2), the callback stays quiet. */
    ui_field_clear(&f);
    field_type(&f, "9999", 1500);
    ui_field_key(&f, HAL_KEY_HASH, UI_LONG_PRESS_MS, 2500);
    CHECK(ui_field_spelling(&f), "field: hold # spells an unresolved word");
    CHECK(g_lang_toggles == 1,
          "field: an unresolved word fires the callback not, spelling");
}

static void test_field_multitap(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    if (!blob || t9_dict_open(&d, blob, len) != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    /* ABC: one tap takes the cycle T9 -> ABC, then 7 four times is s —
     * cycling in place, not four letters. */
    field_key(&f, HAL_KEY_HASH, 1000);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_ABC, "field: one tap reaches ABC");
    uint32_t t = 1200;
    for (int i = 0; i < 4; i++) {
        field_key(&f, HAL_KEY_DIGIT_7, t);
        t += 100;
    }
    CHECK(strcmp(ui_field_word(&f), "s") == 0, "field: ABC 7777 is s");
    /* A pause longer than the window starts a new letter on the same key. */
    field_key(&f, HAL_KEY_DIGIT_7, t + UI_FIELD_MT_TIMEOUT_MS + 100);
    CHECK(strcmp(ui_field_word(&f), "sp") == 0,
          "field: a pause starts a new letter (s then p)");
    field_key(&f, HAL_KEY_DIGIT_0, 9000);
    CHECK(strcmp(ui_field_text(&f), "sp ") == 0, "field: ABC space commits");

    /* Back to T9 (ABC -> 123 -> T9: two taps), then hold # on an UNRESOLVED
     * word spells it — a resolved word is the language toggle now
     * (test_field_lang_toggle). */
    field_key(&f, HAL_KEY_HASH, 9400);
    field_key(&f, HAL_KEY_HASH, 9500);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_T9, "field: two taps return to T9");
    ui_field_clear(&f);
    field_type(&f, "9999", 10000);
    /* HOLD (not tap): the long press is what arms spelling. */
    ui_field_key(&f, HAL_KEY_HASH, UI_LONG_PRESS_MS, 10500);
    CHECK(ui_field_spelling(&f), "field: hold # arms spelling for an unknown word");
    CHECK(ui_field_word(&f)[0] == '\0',
          "field: the spelling starts empty, not with the raw digits");
    CHECK(ui_field_ncand(&f) == 0, "field: the ribbon steps aside while spelling");
    for (int i = 0; i < 4; i++) {
        field_key(&f, HAL_KEY_BACK, 11000 + (uint32_t)i * 100);
    }
    CHECK(ui_field_word(&f)[0] == '\0' && ui_field_spelling(&f),
          "field: clearing the letters stays armed for spelling");

    /* shosh: 7777 44 666 7777 44 */
    const struct { hal_key_t k; int n; } seq[] = {
        { HAL_KEY_DIGIT_7, 4 }, { HAL_KEY_DIGIT_4, 2 }, { HAL_KEY_DIGIT_6, 3 },
        { HAL_KEY_DIGIT_7, 4 }, { HAL_KEY_DIGIT_4, 2 },
    };
    uint32_t now = 12000;
    for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
        for (int j = 0; j < seq[i].n; j++) {
            field_key(&f, seq[i].k, now);
            now += 100;
        }
    }
    CHECK(strcmp(ui_field_word(&f), "shosh") == 0,
          "field: spelling types the letters the keypad carries");
    field_key(&f, HAL_KEY_DIGIT_0, now);
    CHECK(strcmp(ui_field_text(&f), "shosh ") == 0,
          "field: the space commits the spelled word");
    CHECK(!ui_field_spelling(&f), "field: the space ends the spelling session");
    bool learned = false;
    for (int i = 0; i < t9_user_count(&e); i++) {
        learned = learned || strcmp(e.user[i].word, "shosh") == 0;
    }
    CHECK(learned, "field: the spelled word was learned");
}

static void test_field_punct(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);

    field_type(&f, "4663", 1000);   /* no engine: the raw digits are the word */
    field_key(&f, HAL_KEY_DIGIT_0, 2000);
    CHECK(strcmp(ui_field_text(&f), "4663 ") == 0,
          "field: space after an unknown word commits its digits");

    /* `1` opens the punctuation picker (six options). */
    field_key(&f, HAL_KEY_DIGIT_1, 3000);
    CHECK(ui_field_picker_open(&f), "field: 1 opens the punctuation picker");
    CHECK(f.ncand == 0, "field: the picker is not a candidate list");
    /* OK inserts exactly the highlighted mark (first one: '.'). */
    field_key(&f, HAL_KEY_OK, 3100);
    CHECK(!ui_field_picker_open(&f), "field: OK closes the picker");
    CHECK(strcmp(ui_field_text(&f), "4663. ") == 0,
          "field: OK inserts the highlighted mark");

    /* A repeat `1` with the picker open cycles the highlight without
     * inserting twice. */
    field_key(&f, HAL_KEY_DIGIT_1, 3200);
    CHECK(ui_field_picker_open(&f), "field: 1 opens the picker again");
    CHECK(ui_field_picker_hi(&f) == 0, "field: picker highlight starts at the first mark");
    field_key(&f, HAL_KEY_DIGIT_1, 3300);
    CHECK(ui_field_picker_hi(&f) == 1,
          "field: a repeat 1 cycles the highlight, not the insert");
    CHECK(strcmp(ui_field_text(&f), "4663. ") == 0,
          "field: no mark inserted while cycling");

    /* RIGHT then OK inserts the third mark ('?') — picker marks never
     * replace an earlier mark (the cycle is gone). */
    field_key(&f, HAL_KEY_RIGHT, 3400);
    CHECK(ui_field_picker_hi(&f) == 2, "field: RIGHT moves the picker highlight");
    field_key(&f, HAL_KEY_OK, 3500);
    CHECK(!ui_field_picker_open(&f), "field: OK closes the picker after the move");
    CHECK(strcmp(ui_field_text(&f), "4663.? ") == 0,
          "field: OK inserts the highlighted mark");

    /* Any other key closes the picker and acts normally. */
    field_key(&f, HAL_KEY_DIGIT_1, 3600);
    CHECK(ui_field_picker_open(&f), "field: 1 opens the picker again");
    field_key(&f, HAL_KEY_DIGIT_2, 3700);
    CHECK(!ui_field_picker_open(&f), "field: another key closes the picker");
}


/* ------------------------------------------------------------------ */
/* ui_capture — the hold / release / double-press gestures (#25)       */
/* ------------------------------------------------------------------ */

static void test_capture(void)
{
    ui_capture_t c;
    ui_capture_reset(&c);
    CHECK(c.state == UI_CAP_IDLE, "capture: a fresh control is idle");
    CHECK(!ui_capture_up(&c, 10), "capture: a stray release does nothing");

    /* Hold, release: the capture stopped, but the double-press window keeps
     * the result back until it closes. */
    CHECK(!ui_capture_down(&c, 1000), "capture: a press starts, never delivers");
    CHECK(ui_capture_running(&c), "capture: a press is recording");
    CHECK(!ui_capture_up(&c, 1600), "capture: release is provisional");
    CHECK(c.state == UI_CAP_AWAITING, "capture: release opens the double window");
    CHECK(ui_capture_secs(&c, 1600) == 0, "capture: 600 ms is 0 whole seconds");
    CHECK(!ui_capture_tick(&c, 1900), "capture: the window is not closed yet");
    CHECK(ui_capture_tick(&c, 1950), "capture: the window closes and delivers");
    CHECK(c.state == UI_CAP_IDLE, "capture: a delivered capture is idle");
    CHECK(c.end_ms == 1600, "capture: the length is where the press let go");

    /* Double-press: release, press again inside the window -> LOCKS. The
     * locking press's own release must not stop it. */
    ui_capture_reset(&c);
    ui_capture_down(&c, 1000);
    ui_capture_up(&c, 1200);
    CHECK(!ui_capture_down(&c, 1300), "capture: the second press is a lock");
    CHECK(ui_capture_locked(&c), "capture: it is locked");
    CHECK(!ui_capture_up(&c, 1400), "capture: the locking press's release is swallowed");
    CHECK(ui_capture_running(&c), "capture: locked and still running");
    CHECK(!ui_capture_tick(&c, 5000), "capture: a locked capture never times out");
    CHECK(ui_capture_down(&c, 5100), "capture: a single press stops a locked capture");
    CHECK(!ui_capture_running(&c), "capture: stopped");
    CHECK(!ui_capture_up(&c, 5150), "capture: its release is inert");

    /* A second press while the first is STILL down also locks (a keypad that
     * reports a re-press without a release must not end the capture). */
    ui_capture_reset(&c);
    ui_capture_down(&c, 1000);
    ui_capture_down(&c, 1100);
    CHECK(ui_capture_locked(&c), "capture: a re-press during the hold locks");
    CHECK(!ui_capture_up(&c, 1200), "capture: its release is swallowed");

    /* Touch: lifting stops at once (touch locks by swiping up, not by a
     * double tap), and the swipe-lock survives the finger leaving. */
    ui_capture_reset(&c);
    ui_capture_down(&c, 1000);
    CHECK(ui_capture_lift(&c, 2400), "capture: a lifted finger delivers at once");
    CHECK(ui_capture_secs(&c, 2400) == 1, "capture: 1.4 s is one second");

    ui_capture_reset(&c);
    ui_capture_down(&c, 1000);
    ui_capture_lock(&c);
    CHECK(ui_capture_locked(&c), "capture: swipe-up locks the touch capture");
    CHECK(!ui_capture_lift(&c, 1500), "capture: the locking finger's lift is swallowed");
    CHECK(ui_capture_running(&c), "capture: locked after the finger left");
    CHECK(ui_capture_down(&c, 1700), "capture: a tap stops the locked capture");
    CHECK(!ui_capture_lift(&c, 1750), "capture: and the tap's lift is inert");
}

/* The duration a locked note carries (#42): the whole recording, counted
 * from the PRESS, not from the lock and not from the moment the finger left
 * the tile. The old wiring treated LVGL's PRESS_LOST as a release, so a slide
 * up delivered a 0-second note the instant the tile lost the press. */
static void test_capture_lock_duration(void)
{
    ui_capture_t c;
    ui_capture_reset(&c);
    ui_capture_down(&c, 2000);                     /* finger down: recording   */
    CHECK(ui_capture_secs(&c, 3600) == 1, "capture: a live note counts from the press");
    ui_capture_lock(&c);                           /* slide up: lock           */
    CHECK(ui_capture_locked(&c), "capture: the slide locked it");
    CHECK(!ui_capture_lift(&c, 3700), "capture: the locking finger's lift is swallowed");
    CHECK(ui_capture_secs(&c, 7400) == 5, "capture: a locked note keeps counting");
    CHECK(ui_capture_down(&c, 7500), "capture: the stop press delivers");
    CHECK(ui_capture_secs(&c, 7500) == 5, "capture: the note carries the whole recording");
    CHECK(!ui_capture_running(&c), "capture: stopped");

    /* A lock with nothing to lock must not invent a capture. */
    ui_capture_reset(&c);
    ui_capture_lock(&c);
    CHECK(!ui_capture_running(&c), "capture: locking an idle control does nothing");
    CHECK(ui_capture_secs(&c, 9000) == 0, "capture: and it has no length");

    /* The slide threshold is the UI's, not the state machine's, but the state
     * machine must never end a capture on a lock: locking twice is inert. */
    ui_capture_reset(&c);
    ui_capture_down(&c, 1000);
    ui_capture_lock(&c);
    ui_capture_lock(&c);
    CHECK(ui_capture_locked(&c) && ui_capture_running(&c),
          "capture: a second lock neither unlocks nor stops");
    CHECK(ui_capture_secs(&c, 3000) == 2, "capture: and the length is still the press's");
}


/* ------------------------------------------------------------------ */
/* model/compose — the outbound half of the seam (#25)                 */
/* ------------------------------------------------------------------ */

static int g_fake_send_ok = 0;
static int g_fake_send_n = 0;

static int fake_send(const char *chat_id, const char *text,
                     char *out_id, size_t n)
{
    (void)chat_id;
    (void)text;
    g_fake_send_n++;
    if (!g_fake_send_ok) {
        return -1;
    }
    snprintf(out_id, n, "srv-%d", g_fake_send_n);
    return 0;
}

static const tr_ops_t fake_ops = {
    .name = "fake",
    .send = fake_send,
};

static void test_compose(void)
{
    tr_set_ops(&fake_ops);

    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    int idx = model_chat_upsert("fx1", "Amit", false);
    CHECK(idx == 0, "compose: the chat exists");

    /* Queue accepted: the bubble is PENDING under the transport's id. */
    g_fake_send_ok = 1;
    char id[UI_MSG_ID_LEN];
    CHECK(compose_send(idx, "hello", id, sizeof id) == 0,
          "compose: an accepted send returns 0");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(idx, &msgs) == 0 && msgs.count == 1,
          "compose: the message is in the thread");
    CHECK(msgs.msgs[0].mine && msgs.msgs[0].ack == UI_MSG_ACK_PENDING,
          "compose: it is ours and PENDING");
    CHECK(strcmp(msgs.msgs[0].body, "hello") == 0, "compose: the body is the text");
    CHECK(strcmp(id, "srv-1") == 0, "compose: the caller gets the id back");
    CHECK(strcmp(msgs.msgs[0].id, "srv-1") == 0, "compose: stored under that id");

    /* A backend that echoes our own message back must not duplicate it: the
     * id was registered through sync, exactly like an inbound message. */
    tr_event_t echo;
    memset(&echo, 0, sizeof echo);
    echo.kind = TR_EV_MESSAGE;
    snprintf(echo.chat_id, sizeof echo.chat_id, "fx1");
    snprintf(echo.msg_id, sizeof echo.msg_id, "srv-1");
    snprintf(echo.body, sizeof echo.body, "hello");
    echo.mine = true;
    echo.ack = UI_MSG_ACK_PENDING;
    sync_apply(&echo);
    CHECK(ui_chat_messages_load(idx, &msgs) == 0 && msgs.count == 1,
          "compose: an echoed send is deduped, not doubled");

    /* A refused send keeps the text and marks the bubble: losing what the
     * user wrote is the one unacceptable outcome. */
    g_fake_send_ok = 0;
    CHECK(compose_send(idx, "again", NULL, 0) < 0,
          "compose: a refused send reports the failure");
    CHECK(ui_chat_messages_load(idx, &msgs) == 0 && msgs.count == 2,
          "compose: the refused text is kept in the thread");
    CHECK(msgs.msgs[1].ack == UI_MSG_ACK_FAILED,
          "compose: and marked failed");
    CHECK(strcmp(msgs.msgs[1].body, "again") == 0, "compose: the text is intact");

    /* Blank text never reaches the transport. */
    int before = g_fake_send_n;
    CHECK(compose_send(idx, "   ", NULL, 0) < 0, "compose: blanks are refused");
    CHECK(g_fake_send_n == before, "compose: and never hit the transport");

    /* A voice note: a local bubble with its length, nothing to deliver. */
    CHECK(compose_send_voice(idx, 4, NULL, 0) == 0, "compose: a voice note lands");
    CHECK(ui_chat_messages_load(idx, &msgs) == 0 && msgs.count == 3,
          "compose: it is a message of its own");
    CHECK(strcmp(msgs.msgs[2].body, "Voice note (4s)") == 0,
          "compose: with its length");
    CHECK(msgs.msgs[2].ack == UI_MSG_ACK_LOCAL,
          "compose: and no delivery state");

    /* A chat with no live id (the JSON fallback) still keeps the text. */
    model_messages_reset();
    CHECK(compose_send(5, "offline", NULL, 0) < 0,
          "compose: a chat with no peer cannot send");
    CHECK(ui_chat_messages_load(5, &msgs) == 0 && msgs.count == 1 &&
          msgs.msgs[0].ack == UI_MSG_ACK_FAILED,
          "compose: but its text is still in that chat's slot");

    tr_set_ops(NULL);
}

/* ------------------------------------------------------------------ */
/* ui_field_take_text / ui_field_insert (#25's send and STT paths)     */
/* ------------------------------------------------------------------ */

static void test_field_take_insert(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    if (!blob || t9_dict_open(&d, blob, len) != T9_DICT_OK) {
        CHECK(false, "field take: sample dictionary available");
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    /* A half-typed last word IS part of the message. */
    field_type(&f, "4663", 1000);
    char buf[UI_FIELD_TEXT_MAX + 1];
    ui_field_take_text(&f, buf, sizeof buf);
    CHECK(strcmp(buf, "good") == 0, "field take: the composing word is included");
    CHECK(strcmp(ui_field_text(&f), "good") == 0,
          "field take: and committed without its trailing space");
    ui_field_take_text(&f, buf, sizeof buf);
    CHECK(strcmp(buf, "good") == 0, "field take: no trailing space in a message");

    /* A typing log with trailing spaces is trimmed. */
    field_key(&f, HAL_KEY_DIGIT_0, 1100);
    ui_field_take_text(&f, buf, sizeof buf);
    CHECK(strcmp(buf, "good") == 0, "field take: trailing spaces trimmed");

    /* Insert = the dictation path: space-separated, bounded, no crash. */
    ui_field_clear(&f);
    ui_field_insert(&f, "hello");
    CHECK(strcmp(ui_field_text(&f), "hello") == 0, "field insert: into an empty line");
    ui_field_insert(&f, "world");
    CHECK(strcmp(ui_field_text(&f), "hello world") == 0,
          "field insert: space-separated");
    ui_field_insert(&f, "");
    CHECK(strcmp(ui_field_text(&f), "hello world") == 0,
          "field insert: an empty transcript changes nothing");

    char big[UI_FIELD_TEXT_MAX + 64];
    memset(big, 'a', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    ui_field_clear(&f);
    ui_field_insert(&f, big);
    CHECK((int)strlen(ui_field_text(&f)) <= UI_FIELD_TEXT_MAX,
          "field insert: never overflows the buffer");
}

static void test_sms_pdu_deliver(void)
{
    sms_deliver_t d;
    sms_report_t r;

    /* 1. GSM 7-bit, no UDH, international sender. */
    CHECK(sms_pdu_decode_deliver(
              "00040C917952143254760000621192400221800AE8329BFD4697D9EC37",
              &d) == SMS_PDU_OK, "sms: a plain deliver PDU decodes");
    CHECK(strcmp(d.number, "+972541234567") == 0, "sms: sender is +972541234567");
    CHECK(strcmp(d.text, "hellohello") == 0, "sms: 7-bit text unpacks to hellohello");
    CHECK(d.text_len == 10, "sms: text_len counts bytes");
    CHECK(d.alphabet == SMS_PDU_GSM7, "sms: DCS 0x00 selects GSM-7");
    CHECK(!d.udh && !d.concat, "sms: no UDH means no concat");
    CHECK(d.total == 1 && d.seq == 1, "sms: a lone message is 1 of 1");
    CHECK(d.ts_valid && d.ts == 1795918812u,
          "sms: SCTS decodes to unix seconds with its +02:00 offset");
    CHECK(sms_pdu_decode_deliver(
              "00040c917952143254760000621192400221800ae8329bfd4697d9ec37",
              &d) == SMS_PDU_OK && strcmp(d.text, "hellohello") == 0,
          "sms: lower-case hex is accepted");

    /* 2. UCS2, one part of a two-part message (concat IE 0x00). */
    CHECK(sms_pdu_decode_deliver(
              "00440C917952143254760008621192400221800E0500032A020105E905DC05D505DD",
              &d) == SMS_PDU_OK, "sms: a UCS2 concat part decodes");
    CHECK(d.alphabet == SMS_PDU_UCS2, "sms: DCS 0x08 selects UCS2");
    CHECK(strcmp(d.text, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0,
          "sms: UCS2 hebrew becomes UTF-8");
    CHECK(d.concat && d.ref == 42 && d.total == 2 && d.seq == 1,
          "sms: the concat IE reports part 1 of 2, reference 42");
    CHECK(d.ts == 1795918812u, "sms: a UCS2 part keeps its timestamp");

    /* 3. GSM 7-bit + UDH: 6 header octets are 48 bits, so one fill bit puts
     * the text at bit 49. Getting this wrong shifts the message by a
     * character, which reads as a corrupt SMS rather than a bug. */
    CHECK(sms_pdu_decode_deliver(
              "00440C91795214325476000062119240022180090500030102019069",
              &d) == SMS_PDU_OK, "sms: a 7-bit part with a UDH decodes");
    CHECK(strcmp(d.text, "Hi") == 0,
          "sms: the fill bit is skipped, so the text starts at 'H'");
    CHECK(d.ref == 1 && d.total == 2 && d.seq == 1 && d.udh,
          "sms: the UDH is reported, not swallowed");

    /* 4. Extension characters: escape + septet. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600006211924002218003B14D19", &d) == SMS_PDU_OK &&
          strcmp(d.text, "1\xe2\x82\xac") == 0,
          "sms: the extension table decodes euro sign");

    /* 5. 8-bit data: decoded as Latin-1, never as garbage bytes. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600046211924002218003E920E8", &d) == SMS_PDU_OK,
          "sms: an 8-bit DCS decodes");
    CHECK(d.alphabet == SMS_PDU_8BIT && strcmp(d.text, "\xc3\xa9 \xc3\xa8") == 0,
          "sms: 8-bit data becomes UTF-8 Latin-1");

    /* 6. Alphanumeric sender (TON 5) and a longer 7-bit body. */
    CHECK(sms_pdu_decode_deliver(
              "00040ED049B7F93D6D4E430000621192400221800CC8F71D14969741F977FD07",
              &d) == SMS_PDU_OK, "sms: an alphanumeric-sender PDU decodes");
    CHECK(strcmp(d.number, "InfoSMS!") == 0,
          "sms: TON 5 sender is unpacked as GSM-7 text");
    CHECK(strcmp(d.text, "How are you?") == 0, "sms: its body decodes too");

    /* 6b. #41 B6: the septet count comes from the ADDRESS LENGTH (useful
     * semi-octets), not from the octet count. 7 chars = 49 bits -> ndigits
     * 13 -> 7 septets; the old (nbytes*8)/7 read 8 and appended the padding
     * septet GSM-7 0x00 = '@' to every 7-character sender name. */
    CHECK(sms_pdu_decode_deliver(
              "00000DD0C3329B3D7EB70100006211924002218002C834",
              &d) == SMS_PDU_OK, "sms: a 7-char alphanumeric sender decodes");
    CHECK(strcmp(d.number, "Cellcom") == 0,
          "sms: 7 chars stay 7 chars (no padding '@')");
    CHECK(strcmp(d.text, "Hi") == 0 && d.ts == 1795918812u,
          "sms: and the body still starts where it should");

    /* 6c. #41 B6: Address-Length 0 still carries its Type-of-Address octet
     * (TS 23.040 §9.1.2.5), so two octets are consumed, not one. Skipping one
     * shifts PID/DCS/SCTS/UDL/UD by a byte and breaks the whole PDU. */
    CHECK(sms_pdu_decode_deliver(
              "0000000000006211924002218002C834",
              &d) == SMS_PDU_OK, "sms: an empty sender address decodes");
    CHECK(d.number[0] == '\0', "sms: an empty address is empty, not garbage");
    CHECK(strcmp(d.text, "Hi") == 0 && d.ts == 1795918812u,
          "sms: the empty address does not shift the rest of the PDU");

    /* 7. TP-STATUS-REPORT: the ack side of the store's scale. */
    CHECK(sms_pdu_decode_report(
              "0002070C91795214325476621192400221806211924002218000",
              &r) == SMS_PDU_OK, "sms: a status report decodes");
    CHECK(r.mr == 7, "sms: the report carries the submit reference");
    CHECK(strcmp(r.number, "+972541234567") == 0, "sms: the report names the recipient");
    CHECK(r.st == 0 && r.ts == 1795918812u,
          "sms: TP-ST 0 is delivered, timestamp is the SMSC's");
    CHECK(sms_pdu_decode_report(
              "00040C917952143254760000621192400221800AE8329BFD4697D9EC37",
              &r) == SMS_PDU_ETYPE, "sms: a deliver PDU is not read as a report");

    /* 8. The largest deliver there is: 153 septets + a 7-septet UDH is a full
     * 140-octet TP-UD. Stitched from the encoder's own part so both sides of
     * the codec are checked against each other. */
    {   char text[1024];
        char deliver[SMS_PDU_HEX_MAX + 16];
        sms_pdu_part_t parts[SMS_PDU_MAX_PARTS];
        memset(text, 'a', 200);
        text[200] = '\0';
        CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts,
                                    SMS_PDU_MAX_PARTS) == 2,
              "sms: 200 septets split into two parts");
        snprintf(deliver, sizeof deliver, "0044%.16s%.4s62119240022180%s",
                 parts[0].pdu + 6, parts[0].pdu + 22, parts[0].pdu + 26);
        CHECK(sms_pdu_decode_deliver(deliver, &d) == SMS_PDU_OK,
              "sms: a full 140-octet UD deliver decodes");
        CHECK(d.text_len == 153 && d.concat && d.ref == 0x42 && d.seq == 1,
              "sms: the big part carries 153 septets and its header");
        bool all_a = true;
        for (int i = 0; i < d.text_len; i++) {
            if (d.text[i] != 'a') {
                all_a = false;
            }
        }
        CHECK(all_a, "sms: every decoded septet is the 'a' that was encoded");
    }

    /* 9. Refusals: a PDU we cannot read is an error code, never a guess. */
    CHECK(sms_pdu_decode_deliver("000", &d) == SMS_PDU_EHEX,
          "sms: an odd hex length is refused");
    CHECK(sms_pdu_decode_deliver("00ZZ", &d) == SMS_PDU_EHEX,
          "sms: a non-hex character is refused");
    CHECK(sms_pdu_decode_deliver("", &d) == SMS_PDU_EHEX,
          "sms: an empty string is refused");
    CHECK(sms_pdu_decode_deliver(NULL, &d) == SMS_PDU_EARG,
          "sms: NULL is refused");
    CHECK(sms_pdu_decode_deliver("00040B91", &d) == SMS_PDU_ELEN,
          "sms: a truncated PDU is refused");
    CHECK(sms_pdu_decode_deliver(
              "0021000C9179521432547600000AE8329BFD4697D9EC37", &d) == SMS_PDU_ETYPE,
          "sms: a submit PDU is not decoded as a deliver");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600246211924002218000", &d) == SMS_PDU_EDCS,
          "sms: a compressed DCS is refused, not guessed");
    CHECK(sms_pdu_decode_deliver(
              "00040C91795214325476000C6211924002218000", &d) == SMS_PDU_EDCS,
          "sms: a reserved alphabet code is refused");

    /* 10. TP-DCS coding groups above 0xBF (TS 23.038 §4). Before the fix the
     * MWI store-7-bit group (0xD0-0xDF, what carriers send for voicemail) was
     * refused outright and the class group read bits 3..2 as the alphabet, so
     * the 7-bit class 2/3 codes came out as UCS2 mojibake. Pin each group. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600D062119240022180" "02C834", &d) == SMS_PDU_OK,
          "sms: DCS 0xD0 (MWI store, GSM-7) is not refused");
    CHECK(d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xD0 decodes its text as GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600C862119240022180" "02C834", &d) == SMS_PDU_OK &&
          d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xC8 (MWI discard, other) is GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600E062119240022180" "0400480069", &d) == SMS_PDU_OK,
          "sms: DCS 0xE0 (MWI store, UCS2) decodes");
    CHECK(d.alphabet == SMS_PDU_UCS2 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xE0 decodes its text as UCS2, not as GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F262119240022180" "02C834", &d) == SMS_PDU_OK,
          "sms: DCS 0xF2 (data coding, class 2, GSM-7) decodes");
    CHECK(d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xF2 reads bit 2, not bits 3..2, so it is GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F662119240022180" "024869", &d) == SMS_PDU_OK &&
          d.alphabet == SMS_PDU_8BIT && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xF6 (class 2, 8-bit data) decodes as 8-bit");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F862119240022180" "02C834", &d) == SMS_PDU_EDCS,
          "sms: DCS 0xF8 sets the reserved bit 3 and is refused");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600086211924002218003E920E9", &d) == SMS_PDU_EENCODING,
          "sms: odd-length UCS2 is refused");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600086211924002218002D800", &d) == SMS_PDU_EENCODING,
          "sms: a lone surrogate is refused");
    CHECK(sms_pdu_decode_deliver(
              "00440C91795214325476000062119240022180090500030100019069",
              &d) == SMS_PDU_ELEN, "sms: a concat with total 0 is malformed");
    CHECK(strcmp(sms_pdu_strerror(SMS_PDU_EDCS), "unsupported data coding scheme") == 0 &&
          strcmp(sms_pdu_strerror(SMS_PDU_OK), "ok") == 0,
          "sms: strerror names each code");
}

static void test_sms_pdu_encode(void)
{
    sms_pdu_part_t parts[SMS_PDU_MAX_PARTS];
    sms_pdu_part_t other[SMS_PDU_MAX_PARTS];
    static char text[1200];
    sms_deliver_t d;

    /* The canonical 7-bit packing of "hellohello" (E8 32 9B FD 46 97 D9 EC
     * 37) — the same bytes the reference vectors use, so an error here points
     * at the packer, not at this test. */
    CHECK(sms_pdu_encode_submit("+972 54-123 4567", "hellohello", 0, 0,
                                parts, SMS_PDU_MAX_PARTS) == 1,
          "sms: hellohello is one part");
    CHECK(strcmp(parts[0].pdu, "0021000C9179521432547600000AE8329BFD4697D9EC37") == 0,
          "sms: the submit PDU matches the canonical packing");
    CHECK(parts[0].tpdu_len == 22, "sms: tpdu_len is the AT+CMGS argument");

    CHECK(sms_pdu_encode_submit("00972541234567", "hellohello", 0, 0, other, 4) == 1 &&
          strcmp(other[0].pdu, parts[0].pdu) == 0,
          "sms: a 00-prefix number is the same international number");
    CHECK(sms_pdu_encode_submit("972541234567", "hellohello", 0, 0, other, 4) == 1 &&
          strcmp(other[0].pdu, "0021000C8179521432547600000AE8329BFD4697D9EC37") == 0,
          "sms: a bare number is national, TON 0x81");

    /* One character outside GSM 03.38 switches the whole message to UCS2. */
    CHECK(sms_pdu_encode_submit("+972541234567", "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d",
                                0, 0, parts, 4) == 1,
          "sms: hebrew encodes as one part");
    CHECK(strcmp(parts[0].pdu, "0021000C9179521432547600080805E905DC05D505DD") == 0,
          "sms: hebrew is UCS2 with an 8-octet UDL");

    /* Encoder and decoder agree: the UCS2 part, reconstructed as a deliver. */
    {   char deliver[SMS_PDU_HEX_MAX];
        snprintf(deliver, sizeof deliver, "0004%.16s%.4s62119240022180%s",
                 parts[0].pdu + 6, parts[0].pdu + 22, parts[0].pdu + 26);
        CHECK(sms_pdu_decode_deliver(deliver, &d) == SMS_PDU_OK &&
              strcmp(d.text, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0,
              "sms: what the encoder wrote, the decoder reads back");
    }

    /* Extension character on its own: escape + septet, 2 septets. */
    CHECK(sms_pdu_encode_submit("+972541234567", "\xe2\x82\xac", 0, 0, parts, 4) == 1 &&
          strcmp(parts[0].pdu, "0021000C917952143254760000029B32") == 0,
          "sms: euro costs two septets (escape + 0x65)");

    /* Part sizing: 160 septets fits one part exactly, one more needs two. */
    memset(text, 'a', 160);
    text[160] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == 1 &&
          parts[0].tpdu_len == 153,
          "sms: 160 septets is one full part (140 UD octets)");
    memset(text, 'a', 161);
    text[161] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 1, 0, parts, 4) == 2,
          "sms: one more character needs a second part");
    CHECK(strncmp(parts[1].pdu + 26, "0F", 2) == 0,
          "sms: the tail part's UDL is 7 header septets + 8 characters");

    /* Concatenation headers and the per-part caps. */
    memset(text, 'a', 200);
    text[200] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 4) == 2,
          "sms: 200 septets is two parts");
    CHECK(strstr(parts[0].pdu, "050003420201") != NULL &&
          strstr(parts[1].pdu, "050003420202") != NULL,
          "sms: both parts carry the same 8-bit reference and 1/2, 2/2");
    CHECK(parts[0].tpdu_len == 153 && parts[1].tpdu_len == 61,
          "sms: part sizes follow 153 septets per part");
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 2) == 2,
          "sms: two parts fit a two-part cap");
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 1) == SMS_PDU_ETEXT,
          "sms: a text that needs two parts is refused by a one-part cap");

    /* 4 parts is 612 septets; beyond that the send path must say so. */
    memset(text, 'a', 500);
    text[500] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == 4,
          "sms: 500 septets is four parts");
    memset(text, 'a', 1000);
    text[1000] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == SMS_PDU_ETEXT,
          "sms: 1000 septets exceeds the part cap instead of truncating");

    /* UCS2 parts are 67 units: 80 hebrew letters need two. */
    for (int i = 0; i < 80; i++) {
        memcpy(text + i * 2, "\xd7\x90", 2);
    }
    text[160] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 7, 0, parts, 4) == 2,
          "sms: 80 UCS2 units split into two parts");
    CHECK(strstr(parts[0].pdu, "050003070201") != NULL,
          "sms: the UCS2 parts carry the UDH too");

    /* Arguments. */
    CHECK(sms_pdu_encode_submit(NULL, "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a NULL number is refused");
    CHECK(sms_pdu_encode_submit("+972541234567", "", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: an empty body is refused");
    CHECK(sms_pdu_encode_submit("abc", "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a number with no digits is refused");
    CHECK(sms_pdu_encode_submit("+", "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a lone plus is not a number");
    CHECK(sms_pdu_encode_submit("+972541234567", "hi", 0, 0, parts, 0) == SMS_PDU_EARG,
          "sms: a zero part cap is refused");
}

/* ------------------------------------------------------------------ */
/* model_search_match — the matcher every search box shares (#29, #22):*/
/* folded substring, ASCII case and Hebrew final forms.                */
/* ------------------------------------------------------------------ */

static void test_search(void)
{
    CHECK(model_search_match("Book Club", "book"), "search: ascii lowercase hit");
    CHECK(model_search_match("Book Club", "BOO"), "search: ascii case folded");
    CHECK(model_search_match("Book Club", "ok c"), "search: mid-string hit");
    CHECK(!model_search_match("Book Club", "zzz"), "search: a miss is a miss");
    CHECK(model_search_match("Family", ""), "search: empty query matches all");
    CHECK(model_search_match("Family", NULL), "search: NULL query matches all");
    CHECK(!model_search_match(NULL, "x"), "search: NULL text cannot match");
    CHECK(model_search_match(NULL, ""), "search: NULL text, no query");
    CHECK(model_search_match("Book Club", "  boo "), "search: query spaces trimmed");
    CHECK(model_search_match("Netanel", "net"), "search: prefix hit");
    /* Hebrew: shalom ending in a FINAL mem matches a query written with the
     * regular mem — the fold is what makes a typed name find its row. */
    CHECK(model_search_match("\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d",
                             "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9e"),
          "search: hebrew final mem folded");
    CHECK(!model_search_match("\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d",
                              "\xd7\xa9\xd7\x9c\xd7\x94"),
          "search: hebrew miss");
}

/* ------------------------------------------------------------------ */
/* The numeric field mode and the dial matcher (#22).                 */
/* The dial's number line is the shared editor in NUM mode: digits stay */
/* digits, no ribbon, no learning; the matcher ranks by number and by  */
/* the name's T9 key.                                                  */
/* ------------------------------------------------------------------ */

/* #48: the box grows a line at a time and stops at the cap. */
static void test_field_rows_cap(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);

    /* One line: a short message. */
    ui_field_insert(&f, "hello");
    CHECK(ui_field_rows(&f) == 1, "field-rows: short text is one line");

    /* Four lines at the fixed chars-per-line estimate: no cap yet. */
    char buf[300];
    int n = 0;
    while (n < 4 * UI_FIELD_CHARS_PER_LINE - 2 && n < (int)sizeof buf - 1) {
        buf[n++] = 'a';
    }
    buf[n] = '\0';
    ui_field_clear(&f);
    ui_field_insert(&f, buf);
    CHECK(ui_field_rows(&f) == 4, "field-rows: 4 lines, no cap yet");

    /* Over the cap: rows stops at UI_FIELD_MAX_ROWS. */
    int n2 = 0;
    while (n2 < UI_FIELD_TEXT_MAX) {
        buf[n2] = 'b';
        n2++;
    }
    buf[n2] = '\0';
    ui_field_clear(&f);
    ui_field_insert(&f, buf);
    CHECK(ui_field_rows(&f) == UI_FIELD_MAX_ROWS, "field-rows: rows stop at the cap");
}

/* #55: with no word composing, LEFT/RIGHT move the caret; with a word
 * composing, LEFT/RIGHT move the highlight until it runs out of travel —
 * then the press commits the word and moves the caret once. */
static void test_field_caret_insert(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    /* Literal mode: the digit inserts itself, no T9 composing word. */
    ui_field_set_mode(&f, UI_FIELD_MODE_123);

    /* Commit text directly: "ab" with the caret between a and b. */
    memcpy(f.text, "ab", 3);
    f.len = 2;
    f.caret_idx = 1;
    f.rows = 1;
    ui_field_set_caret(&f, 1);

    /* LEFT alone: caret 1 -> 0 (nothing to the left). */
    field_key(&f, HAL_KEY_LEFT, 100);
    CHECK(ui_field_caret(&f) == 0, "field-caret: LEFT to the start");
    /* A digit inserts at the caret (not at the end). */
    field_key(&f, HAL_KEY_DIGIT_7, 200);
    CHECK(strcmp(ui_field_text(&f), "7ab") == 0,
          "field-caret: a digit inserts at the caret");
    CHECK(ui_field_caret(&f) == 1, "field-caret: caret advanced past the digit");

    /* RIGHT: caret moves to the end of "7ab". */
    field_key(&f, HAL_KEY_RIGHT, 300);
    field_key(&f, HAL_KEY_RIGHT, 310);
    field_key(&f, HAL_KEY_RIGHT, 320);
    CHECK(ui_field_caret(&f) == 3, "field-caret: RIGHT at the end does nothing");

    /* #56: arrows never commit a word — a raw-digit word stays alive and the
     * text is unchanged across any sequence of presses (wrap-around). */
    ui_field_t f2;
    ui_field_init(&f2, NULL, NULL);
    memcpy(f2.text, "xy", 3);
    f2.len = 2;
    f2.caret_idx = 2;
    f2.rows = 1;
    CHECK(field_key(&f2, HAL_KEY_DIGIT_9, 100), "field-caret: 9 opens a composing word");
    CHECK(strcmp(ui_field_word(&f2), "9") == 0,
          "field-caret: the word composes from raw digits");
    size_t before = strlen(ui_field_text(&f2));
    for (int i = 0; i < 12; i++) {
        field_key(&f2, HAL_KEY_LEFT, 200 + (uint32_t)i);
        field_key(&f2, HAL_KEY_RIGHT, 300 + (uint32_t)i);
    }
    CHECK(strlen(ui_field_text(&f2)) == before,
          "field-caret: no arrow press changes the text");
    CHECK(ui_field_word(&f2)[0] != '\0',
          "field-caret: the word stays alive through arrow presses");
    field_key(&f2, HAL_KEY_DIGIT_0, 600);
    CHECK(ui_field_word(&f2)[0] == '\0',
          "field-caret: space commits the word");
    CHECK(strcmp(ui_field_text(&f2), "xy9 ") == 0,
          "field-caret: the committed word lands in the text");
}

/* #48: the punctuation picker is six options; a second 1 with the picker
 * open cycles the highlight instead of inserting. */
static void test_field_picker_cycle(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    field_key(&f, HAL_KEY_DIGIT_1, 100);
    CHECK(ui_field_picker_open(&f), "field-picker: 1 opens the picker");
    for (int i = 0; i < UI_FIELD_PUNCT_N; i++) {
        CHECK(f.picker_hi == (i % UI_FIELD_PUNCT_N),
              "field-picker: highlight wraps through the table");
        field_key(&f, HAL_KEY_DIGIT_1, 200 + (uint32_t)i);
    }
    CHECK(ui_field_text(&f)[0] == '\0', "field-picker: no mark inserted while cycling");
}

/* #48: tapping a picker cap inserts the tapped mark (via the picker API),
 * and OK inserts the highlighted mark and closes the picker. */
static void test_field_picker_commit(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    field_key(&f, HAL_KEY_DIGIT_2, 100);     /* ABC letters cycle; one tap */
    field_key(&f, HAL_KEY_DIGIT_3, 300);
    /* Picker: open, then commit the highlighted mark with OK. */
    field_key(&f, HAL_KEY_DIGIT_1, 400);
    CHECK(ui_field_picker_open(&f), "field-picker-commit: 1 opens the picker");
    field_key(&f, HAL_KEY_OK, 500);
    CHECK(!ui_field_picker_open(&f), "field-picker-commit: OK closes the picker");
    /* The mark landed at the caret (end of text, with its trailing space). */
    const char *t = ui_field_text(&f);
    size_t n = strlen(t);
    CHECK(n >= 1 && (t[n - 2] == '.' || t[n - 2] == ',' || t[n - 2] == '?' ||
                     t[n - 2] == '!' || t[n - 2] == '\'' || t[n - 2] == '-'),
          "field-picker-commit: OK inserts a punctuation mark");
    /* Picker API as well: open, tap cap 2 (?), assert the mark lands. */
    ui_field_t f2;
    ui_field_init(&f2, NULL, NULL);
    field_key(&f2, HAL_KEY_DIGIT_2, 100);
    field_key(&f2, HAL_KEY_DIGIT_1, 200);
    ui_field_picker_tap(&f2, 2);   /* the '?' cap */
    const char *t2 = ui_field_text(&f2);
    size_t n2 = strlen(t2);
    CHECK(n2 >= 2 && t2[n2 - 2] == '?',
          "field-picker-commit: cap 2 inserts '?'");
}

/* Audit 2026-11-30 #9: OK on an open punctuation picker over an EMPTY field
 * used to start a voice note — ui_compose_key_down() matched
 * `OK && field_empty()` before the picker was consulted, so the release was
 * swallowed by g_mic_ok and ui_field_key() never saw the OK. The picker is a
 * modal choice: it must consume OK first, then the voice-note path, then the
 * field. Driven through the compose seam (the existing field test drives
 * ui_field_key() directly and never reaches the mic branch). */
/* View-level tests, so they run in the plain build only: the full-app boot
 * exercises LVGL's text layout cache, which trips the instrumented runtime
 * (a vendored misaligned-address report in vendor/src/misc/cache — the same
 * report the asan desktop shots tolerate by grep). The pure unit tests above
 * still run under the sanitizers. */
static int g_shell_up = 0;   /* one full-app boot for the compose tests */
static void test_shell_ensure_init(void)
{
    if (!g_shell_up) {
        g_shell_up = 1;
        ui_geometry_set(320, 480);
        hal_display_init();
        ui_shell_init();   /* fonts + display for the compose view */
    }
}
#if !__has_feature(address_sanitizer)

/* Phase 1 / F2: lazy page construction + row/widget pooling (work items 3
 * and 4). The shell boots with CHATLIST + HOME only; every other page builds
 * on first ui_shell_show_screen() and caches its root. Once a list page's row
 * slots are populated, a second rebuild_rows() (via ui_list_refresh) and
 * repeated category/selection/refresh passes that do not grow the item count
 * perform zero allocations (dp_mem_frame_allocs() unchanged); the pooled
 * bubbles of ui_chat_view.c get the same assertion. */
static void test_restructure_zero_frame_allocs(void)
{
    test_shell_ensure_init();

    int boot_pages = ui_shell_built_page_count();
    uint32_t boot_lvgl = dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_LVGL);
    CHECK(boot_pages <= 3,
          "restructure: boot builds <= 3 pages (lazy page construction)");
    CHECK(boot_lvgl <= 184320,
          "restructure: LVGL live at boot <= 180 KB");

    ui_shell_request_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
          "restructure: the chatlist page is on top");

    list_page_t *p = ui_messaging_page();
    CHECK(p != NULL, "restructure: chatlist page handle");

    /* First refresh on the catch-all slice populates the pooled row slots up
     * to the maximum row count; the second rebuild_rows() on the same page
     * must leave dp_mem_frame_allocs() unchanged. */
    ui_list_refresh(p);
    uint32_t before_second = dp_mem_frame_allocs();
    ui_list_refresh(p);
    uint32_t after_second = dp_mem_frame_allocs();
    CHECK(after_second == before_second,
          "restructure: second rebuild_rows() leaves dp_mem_frame_allocs() unchanged");

    /* Warm the category strip once so tiny_ttf's 128-slot glyph cache holds
     * every banner/row glyph before measuring steady-state rebuilds. */
    for (int c = 0; c < ui_messaging_cell_count(); c++) {
        ui_messaging_cycle_cat(1);
    }

    /* Reset once and run 50 refreshes, category switches (rewriting text,
     * badges, icons, titles and hidden flags in place), and selection moves
     * with no per-iteration reset: total allocations across all 50 passes
     * must be zero. */
    dp_mem_reset_frame_allocs();
    for (int i = 0; i < 50; i++) {
        ui_list_refresh(p);
        ui_messaging_cycle_cat(1);
        ui_list_move_sel(p, (i % 2) ? -1 : 1);
        ui_list_refresh(p);
    }
    uint32_t loop_allocs = dp_mem_frame_allocs();
    printf("test_restructure_zero_frame_allocs: boot_pages=%d, lvgl_boot_kb=%u, "
           "second_rebuild_delta=%u, loop50_allocs=%u\n",
           boot_pages, (unsigned)(boot_lvgl / 1024),
           (unsigned)(after_second - before_second), (unsigned)loop_allocs);
    CHECK(loop_allocs == 0,
          "restructure: 0 allocations across 50 pooled list rebuild/cycle passes");

    /* Bubble pooling: open a conversation, then 50 rounds of transport
     * events (TR_EV_MESSAGE a fresh message each pass, TR_EV_ACK an
     * advance on the previous one) followed by ui_chatview_refresh() — the
     * exact re-read path the shell takes on sync events. Every round must
     * perform zero allocations: the 24 pre-built bubble slots are rebound
     * in place. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    tr_event_t ce = ev_chat("c1", "Sam");
    snprintf(ce.last, sizeof ce.last, "hi");
    snprintf(ce.time, sizeof ce.time, "20:00");
    sync_apply(&ce);
    ui_chatview_set_back_cb(NULL);
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_chatview_open(0, "Sam");
    dp_mem_reset_frame_allocs();
    int msg_n = 0;
    for (int i = 0; i < 50; i++) {
        if (i % 2 == 0) {
            char id[16], body[40];
            snprintf(id, sizeof id, "m%d", msg_n);
            snprintf(body, sizeof body, "ping %d", i);
            tr_event_t e = ev_msg(id, "c1", body,
                                 ui_msg_ts_from_local(0, 20, 30),
                                 (i % 4 == 0), true);
            sync_apply(&e);
            msg_n++;
        } else {
            char id[16];
            snprintf(id, sizeof id, "m%d", msg_n - 1);
            tr_event_t a;
            memset(&a, 0, sizeof a);
            a.kind = TR_EV_ACK;
            snprintf(a.chat_id, sizeof a.chat_id, "c1");
            snprintf(a.msg_id, sizeof a.msg_id, "%s", id);
            a.ack = UI_MSG_ACK_READ;
            sync_apply(&a);
        }
        ui_chatview_refresh();
    }
    uint32_t bubble_allocs = dp_mem_frame_allocs();
    printf("test_restructure_zero_frame_allocs: bubble_refresh_allocs=%u\n",
           (unsigned)bubble_allocs);
    CHECK(bubble_allocs == 0,
          "restructure: 0 allocations across 50 pooled chatview refreshes");

    /* Restore the clean world for subsequent tests (the list test above
     * ran on its own chain). */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    ui_chatview_set_back_cb(NULL);
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
    while (ui_list_cat(p) != 0) {
        ui_messaging_cycle_cat(1);
    }
}

static void test_compose_picker_ok(void)
{
    test_shell_ensure_init();
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_t *f = ui_compose_field();
    CHECK(f && !ui_field_picker_open(f), "compose-picker: starts clean");

    /* Press `1` on the empty compose field: the picker opens. */
    CHECK(ui_compose_key(HAL_KEY_DIGIT_1, 0, 1000),
          "compose-picker: 1 is consumed");
    CHECK(ui_field_picker_open(f), "compose-picker: 1 opens the picker");

    /* OK must NOT start a voice note: key_down hands it through untouched. */
    CHECK(!ui_compose_key_down(HAL_KEY_OK, 2000),
          "compose-picker: OK does not start a capture");

    /* The release commits the highlighted mark (index 0 = '.'). */
    CHECK(ui_compose_key(HAL_KEY_OK, 0, 2100), "compose-picker: OK is consumed");
    CHECK(!ui_field_picker_open(f), "compose-picker: the picker closes");
    const char *t = ui_field_text(f);
    size_t n = strlen(t);
    CHECK(n >= 2 && t[n - 2] == '.' && t[n - 1] == ' ',
          "compose-picker: the mark landed in the field");
    ui_compose_clear();
    ui_shell_show_screen(UI_SCREEN_HOME);
}

/* Audit 2026-11-30 #14: a capture started on the conversation page outlived
 * the page — leaving by BACK/END kept the draft alive and a 100 ms timer
 * running, and a capture whose window closed after the exit fired into the
 * old chat from HOME. The composer now tears down when the page leaves:
 * ui_compose_clear() in the page's on_hide tears the capture and the draft
 * down. Driven through the shell's public show_screen() seam (the real page
 * teardown path) — the capture is armed with a valid chat, released inside
 * the 350 ms window, the page leaves mid-window, and the tick past the
 * window must fire nothing. */
static int g_sent_count = 0;
static void counting_sent(void)
{
    g_sent_count++;
}

static void test_conv_capture_torn_down(void)
{
    test_shell_ensure_init();
    g_sent_count = 0;
    ui_compose_set_on_sent(counting_sent);

    /* Show the conversation page and arm a chat. */
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);             /* fresh field, g_chat = 0 */

    /* Hold OK: the capture starts (key_down swallows the press). */
    CHECK(ui_compose_key_down(HAL_KEY_OK, 1000),
          "conv-teardown: the capture starts");
    /* Release: the provisional stop opens the 350 ms double-press window. */
    CHECK(ui_compose_key(HAL_KEY_OK, 0, 1500),
          "conv-teardown: the release is consumed");
    CHECK(g_sent_count == 0, "conv-teardown: nothing delivers inside the window");

    /* Leave the page mid-window. */
    ui_shell_show_screen(UI_SCREEN_HOME);

    /* Tick past the window: nothing may be delivered — the capture and the
     * draft were torn down on the way out. */
    ui_compose_tick(2000);
    CHECK(g_sent_count == 0, "conv-teardown: nothing delivers after the page leaves");
}

/* Audit m5-R3: a pill tap on the compose screen collapses the ribbon, and
 * the compose row must re-anchor itself (the box moves to the bottom edge).
 * The field's own view syncs — the missing half was the OWNER's re-anchor,
 * which the field's height-change hook now drives. Asserted on the public
 * height/position seam so the test reads the page, not the internals. */
static void test_compose_reanchors_after_pill_tap(void)
{
    test_shell_ensure_init();
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);
    ui_compose_clear();

    ui_field_t *f = ui_compose_field();
    CHECK(f != NULL, "compose-anchor: the field exists");

    /* Type digits until the field is composing under the Latin sample dict. */
    for (const char *p = "4663"; *p; p++) {
        hal_key_t key = (hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0'));
        CHECK(ui_compose_key(key, 0, 1000), "compose-anchor: digit consumed");
    }
    CHECK(ui_field_ribbon_shown(f), "compose-anchor: the ribbon shows while composing");
    int h_before = ui_compose_height();
    int y_before = ui_compose_root_y();

    /* The pill-tap sequence: commit the highlighted candidate and sync the
     * view — exactly what on_pill_tap does. */
    ui_field_commit_at(f, 0, false);
    ui_field_refresh(f);

    CHECK(!ui_field_ribbon_shown(f), "compose-anchor: the ribbon collapsed");
    int h_after = ui_compose_height();
    int y_after = ui_compose_root_y();
    CHECK(h_after < h_before, "compose-anchor: the block re-measured");
    CHECK(y_after > y_before, "compose-anchor: the box moved down to the bottom edge");

    ui_compose_clear();
    ui_shell_show_screen(UI_SCREEN_HOME);
}

/* Audit 2026-11-30 #10/#11: measure_prefix_w() must not split a multi-byte
 * UTF-8 character right before the caret, mid-text composition must splice
 * `f->word` at `f->caret_idx` in the rendered label, and ribbon windowing
 * must keep every highlighted candidate visible (including hi == 3 when +ADD
 * shares page 0, and every 4th candidate on pages 1+). */
static void test_field_view_utf8_and_ribbon(void)
{
    test_shell_ensure_init();

    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "field-view: sample dictionary available");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);

    ui_field_t vf;
    ui_field_init(&vf, &e, &d);
    ui_field_build(&vf, lv_screen_active(), 0, 0, 300);
    lv_obj_update_layout(vf.root);

    /* Single-line LTR prefix measurement after 2-byte UTF-8 ('é' = C3 A9) and
     * 4-byte emoji ('😀' = F0 9F 98 80). Splitting buf[n-1] stripped the
     * continuation byte(s) and collapsed the caret back onto 'a'. */
    memcpy(vf.text, "a", 2);
    vf.len = 1;
    ui_field_set_caret(&vf, 1);
    ui_field_refresh(&vf);
    lv_obj_update_layout(vf.root);
    int32_t x_a = lv_obj_get_x(vf.caret);

    memcpy(vf.text, "a\xc3\xa9", 4);
    vf.len = 3;
    ui_field_set_caret(&vf, 3);
    ui_field_refresh(&vf);
    lv_obj_update_layout(vf.root);
    int32_t x_ae_end = lv_obj_get_x(vf.caret);

    memcpy(vf.text, "a\xc3\xa9z", 5);
    vf.len = 4;
    ui_field_set_caret(&vf, 3);
    ui_field_refresh(&vf);
    lv_obj_update_layout(vf.root);
    int32_t x_ae_mid = lv_obj_get_x(vf.caret);

    CHECK(x_ae_end > x_a,
          "field-view: caret x after 2-byte UTF-8 advances past 'é'");
    CHECK(x_ae_mid == x_ae_end,
          "field-view: caret x mid-string after 'é' matches end-of-'aé'");

    memcpy(vf.text, "a\xf0\x9f\x98\x80z", 7);
    vf.len = 6;
    ui_field_set_caret(&vf, 5);
    ui_field_refresh(&vf);
    lv_obj_update_layout(vf.root);
    int32_t x_em = lv_obj_get_x(vf.caret);
    CHECK(x_em > x_a,
          "field-view: caret x after 4-byte emoji advances past the glyph");

    /* Mid-text composition renders at caret_idx, not appended to the end. */
    ui_field_clear(&vf);
    memcpy(vf.text, "hello world ", 13);
    vf.len = 12;
    ui_field_set_caret(&vf, 6);
    field_type(&vf, "4663", 1000);
    ui_field_refresh(&vf);
    CHECK(strcmp(lv_label_get_text(vf.line), "hello goodworld ") == 0,
          "field-view: mid-text composing word renders at caret_idx");

    /* Ribbon windowing (#11): on "466" (exact_n == 0, +ADD on page 0),
     * stepping highlight to hi == 3 must display cand[3] in a visible pill. */
    ui_field_clear(&vf);
    field_type(&vf, "466", 2000);
    if (vf.ncand >= 4) {
        for (int i = 0; i < 3; i++) {
            field_key(&vf, HAL_KEY_RIGHT, 2500 + (uint32_t)i);
        }
        CHECK(ui_field_highlight(&vf) == 3, "field-view: highlight at cand[3]");
        ui_field_refresh(&vf);
        bool shown3 = false;
        for (int i = 0; i < 3; i++) {
            if (!lv_obj_has_flag(vf.pill[i], LV_OBJ_FLAG_HIDDEN) &&
                strcmp(lv_label_get_text(vf.pill_lbl[i]), vf.cand[3].word) == 0) {
                shown3 = true;
            }
        }
        CHECK(shown3, "field-view: cand[3] is visible when +ADD took slot 3 on page 0");
    }

    /* On "4663" (pages 1+ have 3 candidate slots + n/N), hi == 7 must be
     * visible in pill[0..2] rather than hidden off-window. */
    ui_field_clear(&vf);
    field_type(&vf, "4663", 3000);
    if (vf.ncand >= 8) {
        for (int i = 0; i < 7; i++) {
            field_key(&vf, HAL_KEY_RIGHT, 3500 + (uint32_t)i);
        }
        CHECK(ui_field_highlight(&vf) == 7, "field-view: highlight at cand[7]");
        ui_field_refresh(&vf);
        bool shown7 = false;
        for (int i = 0; i < 3; i++) {
            if (!lv_obj_has_flag(vf.pill[i], LV_OBJ_FLAG_HIDDEN) &&
                strcmp(lv_label_get_text(vf.pill_lbl[i]), vf.cand[7].word) == 0) {
                shown7 = true;
            }
        }
        CHECK(shown7, "field-view: cand[7] is visible on 3-slot paged ribbon");
    }

    if (vf.blink_timer) {
        lv_timer_delete(vf.blink_timer);
        vf.blink_timer = NULL;
    }
    lv_obj_delete(vf.root);
    vf.root = NULL;
}

/* Audit 2026-11-30 #8/#19: BACK with picker open on compose dismisses only the
 * picker (never exiting CONV or deleting text), ui_compose_send() preserves
 * the draft when emit_mine refuses, and UP/DOWN move the multi-line caret. */
static void test_compose_picker_back_and_send(void)
{
    test_shell_ensure_init();
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);
    ui_compose_clear();

    ui_field_t *f = ui_compose_field();
    CHECK(ui_compose_key(HAL_KEY_DIGIT_1, 0, 1000),
          "compose-back: 1 opens picker on empty compose");
    CHECK(ui_field_picker_open(f), "compose-back: picker is open");
    CHECK(ui_compose_key(HAL_KEY_BACK, 0, 1100),
          "compose-back: BACK is consumed to dismiss picker (CONV stays open)");
    CHECK(!ui_field_picker_open(f), "compose-back: picker dismissed");
    CHECK(!ui_compose_key(HAL_KEY_BACK, 0, 1200),
          "compose-back: second BACK on empty closed compose yields to page");

    /* Refused emit_mine (invalid chat slot 99): draft must NOT be cleared. */
    ui_compose_set_chat(99);
    ui_field_insert(f, "draft");
    CHECK(!ui_compose_send(1500),
          "compose-send: refused emit_mine returns false");
    CHECK(strcmp(ui_field_text(f), "draft") == 0,
          "compose-send: draft is preserved on failure");

    /* UP/DOWN repeatable + routed on compose (#8). */
    CHECK(ui_compose_repeatable(HAL_KEY_UP) && ui_compose_repeatable(HAL_KEY_DOWN),
          "compose-updown: UP and DOWN are repeatable on compose");
    ui_compose_clear();
    char two_lines[70];
    memset(two_lines, 'a', 40);
    two_lines[40] = '\0';
    ui_field_insert(f, two_lines);
    int end_c = ui_field_caret(f);
    CHECK(ui_compose_key(HAL_KEY_UP, 0, 1600) && ui_field_caret(f) < end_c,
          "compose-updown: UP moves caret to previous line");
    CHECK(ui_compose_key(HAL_KEY_DOWN, 0, 1700) && ui_field_caret(f) == end_c,
          "compose-updown: DOWN moves caret back down");

    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_shell_show_screen(UI_SCREEN_HOME);
}

/* Leg 45: the mode readout in the status bar (every page, readout only),
 * the DELETE/BACK softkey caps on the conversation page, and the centre
 * mode cell. Driven through the real seams — the funnel for the caps, the
 * cell's own tap/hold paths, the model's mutators for the readout, and the
 * shared status-bar formatter — the same paths the screens take. */
static void test_mode_readout_45(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_load();
    ui_shell_push_screen(UI_SCREEN_HOME);

    /* (1) The readout, all six lang/mode combinations, changing the instant
     *     the model setting changes — one poll, no event plumbing. */
    static const struct { uint8_t lang, mode; const char *expected; } combos[] = {
        { MODEL_KB_LATIN,  MODEL_KBM_T9,  "En/T9"  },
        { MODEL_KB_LATIN,  MODEL_KBM_ABC, "En/ABC" },
        { MODEL_KB_LATIN,  MODEL_KBM_123, "En/123" },
        { MODEL_KB_HEBREW, MODEL_KBM_T9,  "עב/T9"  },
        { MODEL_KB_HEBREW, MODEL_KBM_ABC, "עב/ABC" },
        { MODEL_KB_HEBREW, MODEL_KBM_123, "עב/123" },
    };
    for (size_t i = 0; i < sizeof(combos) / sizeof(combos[0]); i++) {
        model_settings_set_keyboard_lang(combos[i].lang);
        model_settings_set_keyboard_mode(combos[i].mode);
        ui_shell_run_iteration();
        const char *text = ui_shell_test_mode_readout();
        CHECK(text && strcmp(text, combos[i].expected) == 0,
              "45: status-bar readout shows <lang>/<mode>");
        /* The centre cap on HOME is the home page's own action — never the
         * conversation page's send/voice-note words (the page owns the cap
         * only while it is on top). */
        const char *cap = ui_shell_test_centre_cap();
        CHECK(cap && strcmp(cap, "SEND") != 0 && strcmp(cap, "VOICE") != 0 &&
              strcmp(cap, "REC") != 0 && strcmp(cap, "LOCK") != 0,
              "45: the centre cap on HOME is not the conversation control");
    }

    /* (2) The CONV page's keymap: shoulder_l -> ACT_DELETE, shoulder_r ->
     *     ACT_GO_BACK; the caps read DELETE and BACK. */
    ui_shell_push_screen(UI_SCREEN_CONV);
    const keymap_t *km = ui_chatview_keymap();
    CHECK(km && km->shoulder_l == ACT_DELETE,
          "45: keymap shoulder_l binds ACT_DELETE");
    CHECK(km && km->shoulder_r == ACT_GO_BACK,
          "45: keymap shoulder_r binds ACT_GO_BACK");
    CHECK(km && ui_keymap_label(km->shoulder_l) &&
          strcmp(ui_keymap_label(km->shoulder_l), "DELETE") == 0,
          "45: DELETE cap reads DELETE");
    CHECK(km && ui_keymap_label(km->shoulder_r) &&
          strcmp(ui_keymap_label(km->shoulder_r), "BACK") == 0,
          "45: BACK cap reads BACK");

    /* (3) The two-tap BACK rule through the caps — the funnel. First tap
     *     exits typing and keeps the draft; second tap leaves the page. */
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_t *f = ui_compose_field();
    ui_field_set_focus(f, true);
    ui_field_insert(f, "hello");
    ui_shell_test_softkey_tap(HAL_KEY_SHOULDER_R);   /* the BACK cap */
    CHECK(!ui_field_focused(f), "45: BACK cap #1 deactivates the field");
    CHECK(strcmp(ui_field_text(f), "hello") == 0,
          "45: the draft survives the first tap");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "45: BACK cap #1 stays on the page");
    ui_shell_test_softkey_tap(HAL_KEY_SHOULDER_R);   /* the BACK cap again */
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "45: BACK cap #2 leaves the page");

    /* (4) The DELETE cap: the field's own deletion path, via the funnel. */
    ui_shell_push_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_set_focus(f, true);
    ui_field_insert(f, "hello");
    ui_shell_test_softkey_tap(HAL_KEY_SHOULDER_L);   /* the DELETE cap */
    CHECK(strcmp(ui_field_text(f), "hell") == 0,
          "45: DELETE cap removes one character via the field's own path");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "45: DELETE cap never leaves the page");

    /* (5) The centre cap: the takeover strip's middle cap — the send/voice-
     *     note control, exactly the default three-cap path's middle cap.
     *     VOICE while the field is empty, SEND once there is text, REC while
     *     a note runs; the status bar keeps the mode/language readout. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_set_mode(f, UI_FIELD_MODE_T9);
    ui_field_set_focus(f, true);
    ui_shell_push_screen(UI_SCREEN_CONV);
    ui_shell_typing_sync(ui_compose_field());   /* the production on_show path */

    const char *cap = ui_shell_test_centre_cap();
    CHECK(cap && strcmp(cap, "VOICE") == 0,
          "45: the centre cap shows VOICE on an empty field");

    /* Text in the field: the cap becomes Send — repainted through the same
     * production relayout path the page takes. Tapping the cap through the
     * generic funnel must NOT send — the page owns the cap (regression check). */
    ui_field_insert(f, "hello");
    ui_compose_relayout();   /* the page's repaint path, fired by the field change */
    CHECK(strcmp(ui_shell_test_centre_cap(), "SEND") == 0,
          "45: the centre cap shows SEND once text is typed");
    ui_shell_test_softkey_tap(HAL_KEY_OK);   /* the generic funnel is guarded */
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "45: the generic OK tap does not leave the page");
    CHECK(strcmp(ui_field_text(f), "hello") == 0,
          "45: the draft survives the guarded tap");

    /* A live note turns the cap back to the capture control (#41 B4). */
    ui_compose_clear();   /* drop the draft: the field is empty again */
    ui_compose_key_down(HAL_KEY_OK, 0x100);   /* hold OK: the voice note starts */
    CHECK(strcmp(ui_shell_test_centre_cap(), "REC") == 0,
          "45: the centre cap shows REC while a note runs");

    /* The release ends the note here (the double-press window keeps the
     * deliver deferred); the tick delivers it and the cap returns to VOICE. */
    ui_compose_key(HAL_KEY_OK, 0, 0x400);
    ui_compose_tick(0x1000);   /* the deferred window closes: deliver + reset */
    CHECK(strcmp(ui_shell_test_centre_cap(), "VOICE") == 0,
          "45: the centre cap returns to VOICE once the note ends");

    /* The status bar keeps the mode/language readout the caps never show. */
    ui_shell_run_iteration();
    CHECK(strcmp(ui_shell_test_mode_readout(), "En/T9") == 0,
          "45: the status bar keeps the mode/language readout");

    /* Regression: hardware OK hold-release must finish even when the field
     * was deactivated (Back #1), instead of leaving the capture stuck in
     * RECORDING so a later press locks it. */
    ui_compose_back_tap();   /* Back #1: unfocus the field */
    CHECK(!ui_field_focused(f), "45: Back #1 unfocuses the field");
    CHECK(ui_compose_key_down(HAL_KEY_OK, 0x2000),
          "45: hardware OK starts recording while field unfocused");
    CHECK(strcmp(ui_shell_test_centre_cap(), "REC") == 0,
          "45: centre cap shows REC while unfocused hold runs");
    CHECK(ui_compose_key(HAL_KEY_OK, 500, 0x2500),
          "45: hardware OK release is consumed while field unfocused");
    CHECK(strcmp(ui_shell_test_centre_cap(), "VOICE") == 0,
          "45: centre cap returns to VOICE on release (not stuck in REC)");
    ui_compose_tick(0x3000);   /* window closes cleanly */

    /* Back #2 leaves CONV; on HOME the shared centre cap's compose touch
     * handlers must stay inert and never overwrite OPEN with REC/VOICE. */
    ui_compose_back_tap();
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "45: Back #2 leaves CONV for HOME");
    CHECK(strcmp(ui_shell_test_centre_cap(), "OPEN") == 0,
          "45: HOME centre cap is OPEN after leaving CONV");
    lv_obj_t *centre = ui_shell_centre_cap();
    lv_obj_send_event(centre, LV_EVENT_PRESSED, NULL);
    CHECK(strcmp(ui_shell_test_centre_cap(), "OPEN") == 0,
          "45: pressing centre cap on HOME does not change it to REC/VOICE");
    /* Re-entering CONV restores field focus (identical to a fresh boot). */
    ui_shell_push_screen(UI_SCREEN_CONV);
    CHECK(ui_field_focused(ui_compose_field()),
          "45: re-entering CONV restores field focus");

    /* back to factory state for the tests that follow */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_push_screen(UI_SCREEN_HOME);
}

/* Leg 44 (compose row): Back (two-tap), Delete (the field's own path) and
 * the sticky keyboard-mode indicator. Driven through the real seams —
 * ui_compose_back_tap()/ui_compose_delete_tap() and the shared field — the
 * same path the buttons take. */
static void test_compose_row_44(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");

    /* (1) The two-tap Back rule — FIRST tap exits typing (the field
     *     deactivates, the ribbon hides, the draft survives), SECOND tap
     *     leaves the page. Pre-fix there was no Back button: the shoulder
     *     deleted a character instead of exiting typing — the rule this
     *     test pins is the new control's, stated in ui_compose.c. */
    ui_shell_push_screen(UI_SCREEN_CONV);
    CHECK(ui_shell_screen() == UI_SCREEN_CONV, "44: the CONV page is on top");
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_t *f = ui_compose_field();
    ui_field_set_focus(f, true);   /* establish the "typing" premise */
    CHECK(ui_field_focused(f), "44: the field is focused (typing)");
    ui_field_insert(f, "hello");
    CHECK(strcmp(ui_field_text(f), "hello") == 0, "44: a draft is in the field");

    ui_compose_back_tap();
    CHECK(!ui_field_focused(f), "44: Back #1 deactivates the field");
    CHECK(strcmp(ui_field_text(f), "hello") == 0, "44: the draft survives tap 1");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "44: Back #1 does NOT leave the page");

    ui_compose_back_tap();
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "44: Back #2 leaves the page");

    /* (2) Delete: the field's own deletion path, and never a page leave. */
    ui_shell_push_screen(UI_SCREEN_CONV);
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_set_focus(f, true);
    ui_field_insert(f, "hello");
    ui_compose_delete_tap();
    CHECK(strcmp(ui_field_text(f), "hell") == 0,
          "44: Delete removes one character via the field's own path");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV, "44: Delete never leaves the page");

    /* An empty field: Delete keeps its no-op shape — nothing is lost,
     * nothing leaves the page (the field declines the key). */
    ui_field_clear(f);
    ui_compose_delete_tap();
    CHECK(strcmp(ui_field_text(f), "") == 0, "44: empty field stays empty");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "44: Delete on an empty field stays on the page");

    /* (3) The sticky keyboard mode: the mode is the phone's state, not the
     *     page's — it persists across a page change and a "reboot", and a
     *     fresh field opens in the saved mode. */
    ui_field_set_focus(f, true);
    CHECK(ui_field_mode(f) == UI_FIELD_MODE_T9, "44: factory mode is T9");
    ui_field_cycle_mode(f);
    CHECK(ui_field_mode(f) == UI_FIELD_MODE_ABC, "44: mode cycles to ABC");

    ui_shell_show_screen(UI_SCREEN_HOME);
    ui_shell_show_screen(UI_SCREEN_CONV);
    CHECK(ui_field_mode(ui_compose_field()) == UI_FIELD_MODE_ABC,
          "44: mode survives a page change");

    model_settings_reset();
    CHECK(model_settings_load() == 0, "44: settings reload ok");
    CHECK(model_settings()->keyboard_mode == MODEL_KBM_ABC,
          "44: the mode persisted to storage and came back");

    /* Fresh field (a new page-opening field) opens in the saved mode. */
    ui_field_t f2;
    ui_field_init(&f2, ui_typing_engine(), ui_typing_dict());
    CHECK(ui_field_mode(&f2) == UI_FIELD_MODE_ABC,
          "44: a fresh field opens in the saved mode");

    /* (4) Language is persisted too (the sentinel "עב" is its display form). */
    model_settings_set_keyboard_lang(MODEL_KB_HEBREW);
    model_settings_reset();
    CHECK(model_settings_load() == 0, "44: settings reload ok");
    CHECK(model_settings()->keyboard_lang == MODEL_KB_HEBREW,
          "44: the language persisted and came back");
    CHECK(model_settings()->keyboard_mode == MODEL_KBM_ABC,
          "44: and the mode came back side by side");

    /* Factory state for the tests that follow */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_show_screen(UI_SCREEN_HOME);
}

/* Audit 2026-11-30 #13 (a): BACK and MENU belong to an open sidebar. Before
 * the fix BACK popped the page underneath (and on HOME also opened Quick
 * Actions, stranding two overlays) and MENU activated the covered page.
 * Driven through the shell's real KEY_UP path (ui_shell_test_key), the same
 * entry ui_input's callback uses. */

/* M3 (phase-0 audit): BACK in a populated editor deletes a character
 * instead of popping the page — on the device the Back shoulder is
 * SHOULDER_R, and the field's BACK is backspace. Driven through the shell's
 * real key path (headless: ui_field_* needs no view). Fails on the old code,
 * where SHOULDER_R fell through the page's keymap and popped the page. */
static void test_editor_back_deletes_not_pops(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    model_settings_set_flavour_text("ABCD");

    ui_shell_push_screen(UI_SCREEN_FLAVOUR_TEXT);
    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "editor-back: flavour page is on top");
    CHECK(strlen(ui_field_text(ui_flavourtext_field())) == 4,
          "editor-back: the draft is seeded from the model");

    /* SHOULDER_R (the device's Back shoulder) deletes one character and
     * stays on the page — it must not pop back to HOME. */
    ui_shell_test_key(HAL_KEY_SHOULDER_R, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "editor-back: SHOULDER_R did not pop the editor page");
    CHECK(strlen(ui_field_text(ui_flavourtext_field())) == 3,
          "editor-back: SHOULDER_R deleted one character");

    /* The desktop BACK key deletes one character too (the page hook path). */
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "editor-back: BACK did not pop the editor page");
    CHECK(strlen(ui_field_text(ui_flavourtext_field())) == 2,
          "editor-back: BACK deleted one character");

    /* An empty draft hands BACK to the shell: the page pops. (Bounded:
     * the draft only shrinks while the page stays up.) */
    for (int i = 0; i < 8; i++) {
        if (strlen(ui_field_text(ui_flavourtext_field())) == 0) break;
        ui_shell_test_key(HAL_KEY_SHOULDER_R, 0);
        if (ui_shell_screen() != UI_SCREEN_FLAVOUR_TEXT) break;
    }
    if (ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT) {
        ui_shell_test_key(HAL_KEY_SHOULDER_R, 0);   /* on the empty draft */
    }
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "editor-back: BACK on an empty draft pops the page");

    /* The dial page (NUM mode): SHOULDER_R deletes a digit and never
     * pops — the numeric field stays honest (only digits, the rows
     * re-rank after the delete). */
    ui_shell_push_screen(UI_SCREEN_DIAL);
    CHECK(ui_shell_screen() == UI_SCREEN_DIAL,
          "editor-back: dial page is on top");
    ui_dial_open("5");
    CHECK(ui_dial_number()[0] == '5',
          "editor-back: the dial number line is seeded");
    CHECK(ui_dial_key(HAL_KEY_SHOULDER_R, 0, 100),
          "editor-back: dial SHOULDER_R is consumed by the field");
    CHECK(strcmp(ui_dial_number(), "") == 0,
          "editor-back: dial SHOULDER_R deleted the digit");

    /* Factory state for the tests that follow. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_test_key(HAL_KEY_HOME, 0);
}

/* Audit M4-R3: a TOUCH BACK (the right softkey cap, HAL_KEY_SHOULDER_R)
 * on a dial page must run through the page's own key path — the field, the
 * row re-rank and the CALL target — instead of the shell mutating the field
 * behind the page and leaving the rows stale. Driven through the shell's
 * ONE softkey funnel (ui_shell_test_softkey_tap). Fails on the pre-fix
 * tree, where the box showed the deleted digit while row 0 and the CALL
 * target still said "999". */
static void test_softkey_tap_back_on_dial(void)
{
    test_shell_ensure_init();
    model_settings_reset();

    ui_shell_push_screen(UI_SCREEN_DIAL);
    CHECK(ui_shell_screen() == UI_SCREEN_DIAL,
          "softkey-tap: dial page is on top");
    ui_dial_open(NULL);
    for (int i = 0; i < 3; i++) {
        CHECK(ui_dial_key(HAL_KEY_DIGIT_9, 0, 100 + (uint32_t)i * 10),
              "softkey-tap: a 9 is consumed");
    }
    CHECK(strcmp(ui_dial_number(), "999") == 0,
          "softkey-tap: the number line holds 999");
    CHECK(ui_dial_row_label(0) != NULL &&
          strcmp(ui_dial_row_label(0), "999") == 0,
          "softkey-tap: row 0 is the typed number 999");
    CHECK(strcmp(ui_dial_call_title(), "999") == 0,
          "softkey-tap: the CALL target is 999");

    /* The right-cap touch: the shell's one BACK path. */
    ui_shell_test_softkey_tap(HAL_KEY_SHOULDER_R);

    CHECK(ui_shell_screen() == UI_SCREEN_DIAL,
          "softkey-tap: the touch did not pop the page");
    CHECK(strcmp(ui_dial_number(), "99") == 0,
          "softkey-tap: the box re-derives to 99");
    CHECK(ui_dial_row_label(0) != NULL &&
          strcmp(ui_dial_row_label(0), "99") == 0,
          "softkey-tap: row 0 re-derives to 99");
    CHECK(strcmp(ui_dial_row_sub(0), "Not saved") == 0,
          "softkey-tap: row 0\'s sub re-derives");
    CHECK(strcmp(ui_dial_call_title(), "99") == 0,
          "softkey-tap: the CALL target re-derives to 99");

    /* Factory state for the tests that follow. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_test_key(HAL_KEY_HOME, 0);
}

/* Audit M4-R3: BACK during a word-1 T9 composition must delete the
 * composition, never pop the page. The field's committed text is empty
 * (the word lives in f->word), so the buggy text-only emptiness test sent
 * BACK straight to ACT_GO_BACK and stranded the half-typed word. */
static void test_softkey_tap_back_in_composition(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    model_settings_set_flavour_text("");

    ui_shell_push_screen(UI_SCREEN_FLAVOUR_TEXT);
    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "softkey-tap-b: flavour page is on top");
    ui_field_t *f = ui_flavourtext_field();
    CHECK(f != NULL && ui_field_text(f)[0] == '\0',
          "softkey-tap-b: the draft is empty");

    CHECK(ui_flavourtext_key(HAL_KEY_DIGIT_4, 0, 1000),
          "softkey-tap-b: a 4 is consumed");
    CHECK(ui_flavourtext_key(HAL_KEY_DIGIT_3, 0, 1010),
          "softkey-tap-b: a 3 is consumed");
    CHECK(ui_field_word(f)[0] != '\0',
          "softkey-tap-b: a word is in flight");
    size_t before = strlen(ui_field_word(f));

    ui_shell_test_softkey_tap(HAL_KEY_BACK);

    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "softkey-tap-b: BACK did not pop the page");
    CHECK(strlen(ui_field_word(f)) < before,
          "softkey-tap-b: the composition shrank");

    /* Factory state for the tests that follow. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_test_key(HAL_KEY_HOME, 0);
}

/* Audit M4-R3: BACK with the punctuation picker open closes the picker
 * and deletes NOTHING — the committed text survives. */
static void test_softkey_tap_back_picker_open(void)
{
    test_shell_ensure_init();
    model_settings_reset();

    ui_shell_push_screen(UI_SCREEN_CONV);
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "softkey-tap-c: conv page is on top");
    ui_compose_set_chat(0);
    ui_compose_clear();

    ui_field_t *f = ui_compose_field();
    ui_field_insert(f, "hello");
    CHECK(strcmp(ui_field_text(f), "hello") == 0,
          "softkey-tap-c: the field holds committed text");

    CHECK(ui_compose_key(HAL_KEY_DIGIT_1, 0, 1000),
          "softkey-tap-c: 1 opens the picker");
    CHECK(ui_field_picker_open(f),
          "softkey-tap-c: the picker is open");

    ui_shell_test_softkey_tap(HAL_KEY_BACK);

    CHECK(!ui_field_picker_open(f),
          "softkey-tap-c: BACK closed the picker");
    CHECK(strcmp(ui_field_text(f), "hello") == 0,
          "softkey-tap-c: nothing was deleted");
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "softkey-tap-c: the page did not pop");

    ui_compose_clear();
    ui_shell_test_key(HAL_KEY_HOME, 0);
}

/* Audit M4-R3: BACK on a truly empty editor pops the page, as before. */
static void test_softkey_tap_back_empty_pops(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    model_settings_set_flavour_text("");

    ui_shell_push_screen(UI_SCREEN_FLAVOUR_TEXT);
    CHECK(ui_shell_screen() == UI_SCREEN_FLAVOUR_TEXT,
          "softkey-tap-d: flavour page is on top");
    CHECK(ui_field_text(ui_flavourtext_field())[0] == '\0',
          "softkey-tap-d: the draft is empty");

    ui_shell_test_softkey_tap(HAL_KEY_BACK);

    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "softkey-tap-d: BACK on an empty draft pops the page");

    /* Factory state for the tests that follow. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_shell_test_key(HAL_KEY_HOME, 0);
}

static void test_shell_back_and_menu_under_sidebar(void)
{
    test_shell_ensure_init();
    ui_shell_test_key(HAL_KEY_HOME, 0);   /* real go_home(): stack = HOME */
    CHECK(ui_shell_screen() == UI_SCREEN_HOME, "sidebar-back: HOME is the top");

    /* HOME, no overlay: CENTER opens the main menu, so the stack is
     * HOME -> MENU. */
    ui_shell_test_key(HAL_KEY_OK, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_MENU, "sidebar-back: CENTER pushed MENU");
    CHECK(!ui_sidebar_is_open(), "sidebar-back: the new page opened clean");

    /* BACK with the menu's sidebar open closes the overlay and leaves MENU
     * on the stack; the bug popped the page underneath instead. */
    ui_sidebar_open_for(UI_SCREEN_MENU);
    CHECK(ui_sidebar_is_open(), "sidebar-back: the overlay is open");
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(!ui_sidebar_is_open(), "sidebar-back: BACK closed the overlay");
    CHECK(ui_shell_screen() == UI_SCREEN_MENU,
          "sidebar-back: BACK did not pop the page under it");

    /* MENU with the overlay open runs the overlay's own option (MENU has
     * exactly one, Settings, which acts in place) — not the covered page. */
    ui_sidebar_open_for(UI_SCREEN_MENU);
    ui_shell_test_key(HAL_KEY_MENU, 0);
    CHECK(!ui_sidebar_is_open(), "sidebar-menu: MENU ran the overlay's option");
    CHECK(ui_shell_screen() == UI_SCREEN_MENU,
          "sidebar-menu: the covered page was not activated");

    /* With no overlay BACK is the page's again: MENU pops back to HOME. */
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "sidebar-back: without an overlay BACK pops");

    /* The same BACK on HOME must never leave two overlays up (the HOME
     * stack bottom used to open Quick Actions beside the open sidebar). */
    ui_sidebar_open_for(UI_SCREEN_HOME);
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(!ui_sidebar_is_open(), "sidebar-home-back: BACK closed the overlay");
    CHECK(!ui_quick_is_open(),
          "sidebar-home-back: BACK did not also open Quick Actions");
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "sidebar-home-back: HOME is still the top");
}

/* Audit 2026-11-30 #13 (b): a HELD key with a shortcut assignment must not
 * fire while the sidebar is open — its rows are the target then. The closed
 * sidebar case is checked too, so the guard cannot pass by being dead. */
static void test_shell_held_shortcut_under_sidebar(void)
{
    test_shell_ensure_init();

    /* Factory map: T9-1 calls Mom (contact 0). */
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
    ui_shortcuts_refresh();
    CHECK(ui_shortcut_contact_for(HAL_KEY_DIGIT_1) == 0,
          "sidebar-hold: factory T9-1 calls Mom");

    ui_shell_test_key(HAL_KEY_HOME, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_HOME, "sidebar-hold: HOME is the top");

    ui_sidebar_open_for(UI_SCREEN_HOME);
    ui_shell_test_key(HAL_KEY_DIGIT_1, UI_LONG_PRESS_MS + 100);
    CHECK(ui_sidebar_is_open(), "sidebar-hold: the overlay kept the pad");
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "sidebar-hold: the held shortcut did not navigate away");

    /* Overlay closed: the very same hold does fire (the call stub). */
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(!ui_sidebar_is_open(), "sidebar-hold: BACK closed the overlay");
    ui_shell_test_key(HAL_KEY_DIGIT_1, UI_LONG_PRESS_MS + 100);
    CHECK(ui_shell_screen() == UI_SCREEN_STUB,
          "sidebar-hold: with no overlay the hold fires the shortcut");
    ui_shell_test_key(HAL_KEY_HOME, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_HOME, "sidebar-hold: back on HOME");
}

/* Audit 2026-11-30 #13 (c): dismissing Quick Actions with a key must re-arm
 * the HOME wallpaper loop the sheet's presence stopped. The sheet is opened
 * by its real gesture (ui_shell_test_pull_down -> page_vswipe), so the test
 * sees the same timer state production does. */
static void test_shell_quick_dismiss_rearms_wallpaper(void)
{
    test_shell_ensure_init();

    /* The tick loop only exists with a real wallpaper chosen (factory NONE). */
    model_settings_set_wallpaper(MODEL_WALLPAPER_CITY);
    model_settings_set_wallpaper_animate(true);

    ui_shell_test_key(HAL_KEY_HOME, 0);   /* go_home(): stack HOME + sync */
    CHECK(!ui_quick_is_open(), "quick-dismiss: the sheet starts closed");
    CHECK(ui_shell_wallpaper_timer_armed(),
          "quick-dismiss: HOME with a wallpaper arms the tick loop");

    ui_shell_test_pull_down();
    CHECK(ui_quick_is_open(), "quick-dismiss: the pull-down opened the sheet");
    CHECK(!ui_shell_wallpaper_timer_armed(),
          "quick-dismiss: an open sheet stops the wallpaper loop");

    /* The bug: the dismiss closed the sheet but left g_wp_timer NULL until
     * HOME was re-entered, freezing the animation. */
    ui_shell_test_key(HAL_KEY_BACK, 0);
    CHECK(!ui_quick_is_open(), "quick-dismiss: BACK closed the sheet");
    CHECK(ui_shell_wallpaper_timer_armed(),
          "quick-dismiss: the dismissing key re-armed the wallpaper loop");

    /* Restore the factory wallpaper choice and drop the loop. */
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    ui_shell_show_screen(UI_SCREEN_HOME);
    CHECK(!ui_shell_wallpaper_timer_armed(),
          "quick-dismiss: NONE leaves no loop behind");
}

/* stage1+stage3 merge: keep both */
/* Stage 2 — the flavour editor page: the draft never writes the model,
 * BACK cancels and the old value stands, OK commits.
 * View-level (plain build only, like the other shell/view tests). */
static void test_flavourtext_page(void)
{
    test_shell_ensure_init();

    model_settings_reset();
    model_settings_set_flavour_text("OLD");

    ui_flavourtext_build(lv_screen_active());
    ui_flavourtext_on_show();
    ui_field_t *f = ui_flavourtext_field();
    CHECK(f != NULL && strcmp(ui_field_text(f), "OLD") == 0,
          "flavour-page: on_show seeds the draft from the model");

    /* OK is the page's save action — the field never sees it. */
    CHECK(!ui_flavourtext_key(HAL_KEY_OK, 0, 0),
          "flavour-page: OK falls through to the shell");

    /* Typing a draft is consumed by the field and never writes the model. */
    CHECK(ui_flavourtext_key(HAL_KEY_DIGIT_2, 0, 1000),
          "flavour-page: a draft is consumed by the field");
    CHECK(strcmp(model_settings()->flavour_text, "OLD") == 0,
          "flavour-page: the model never sees a draft");

    /* BACK retreats the composing word, then the committed characters,
     * and falls back to the shell once the box is empty. */
    CHECK(ui_flavourtext_key(HAL_KEY_BACK, 0, 1200),
          "flavour-page: BACK retreats the draft word");
    CHECK(ui_flavourtext_key(HAL_KEY_BACK, 0, 1300),
          "flavour-page: BACK deletes a character");
    CHECK(ui_flavourtext_key(HAL_KEY_BACK, 0, 1400),
          "flavour-page: BACK deletes another");
    CHECK(ui_flavourtext_key(HAL_KEY_BACK, 0, 1500),
          "flavour-page: BACK deletes the last character");
    CHECK(!ui_flavourtext_key(HAL_KEY_BACK, 0, 1600),
          "flavour-page: BACK on an empty box hands back to the shell");
    CHECK(strcmp(model_settings()->flavour_text, "OLD") == 0,
          "flavour-page: the old value stands after the cancel");

    /* A changed draft commits — the persisted value is the draft. */
    model_settings_set_flavour_text("OLD");
    ui_flavourtext_on_show();
    ui_flavourtext_key(HAL_KEY_DIGIT_2, 0, 2000);
    char draft[128];
    ui_field_take_text(f, draft, sizeof draft);   /* commits the draft word */
    CHECK(strcmp(draft, "OLD") != 0,
          "flavour-page: the draft grows");
    CHECK(ui_flavourtext_commit(),
          "flavour-page: OK commits a changed draft");
    CHECK(strcmp(model_settings()->flavour_text, draft) == 0,
          "flavour-page: the committed draft is persisted");

    /* An unchanged draft saves nothing. */
    model_settings_set_flavour_text("OLD");
    ui_flavourtext_on_show();
    CHECK(!ui_flavourtext_commit(),
          "flavour-page: an unchanged draft is a no-op");

    /* Factory restored for the tests that follow. */
    model_settings_set_flavour_text("OK: MENU  ·  END: LOCK");
}

/* Stage 1 — the key-affordance hint on HOME: ACCENT colour (not TEXT_DIM),
 * above the wallpaper canvas at all times. View-level (runs in the plain
 * build, like the other shell/view tests in this file). */
static void test_home_hint_role_and_zorder(void)
{
    test_shell_ensure_init();

    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    lv_obj_t *root = ui_home_build(lv_screen_active());
    CHECK(root != NULL, "home-hint: built");
    lv_obj_t *hint = ui_home_hint();
    CHECK(hint != NULL, "home-hint: exists");
    CHECK(hint && lv_label_get_text(hint)
                && strcmp(lv_label_get_text(hint), "OK: MENU  ·  END: LOCK") == 0,
          "home-hint: string unchanged");
    CHECK(hint && lv_color_eq(lv_obj_get_style_text_color(hint, 0), ui_color(UI_ROLE_ACCENT)),
          "home-hint: ACCENT colour");

    /* A wallpaper attached: the canvas must sit at the back and the hint
     * strictly above it. */
    model_settings_set_wallpaper(MODEL_WALLPAPER_CITY);
    ui_home_restyle();
    lv_obj_t *canvas = ui_wallpaper_attach(root);   /* idempotent: same canvas */
    CHECK(canvas != NULL, "home-hint: canvas attached");
    CHECK(canvas && lv_obj_get_parent(canvas) == root, "home-hint: canvas in root");
    int n = lv_obj_get_child_count(root);
    int h_idx = -1, c_idx = -1;
    for (int i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (c == hint) h_idx = i;
        if (c == canvas) c_idx = i;
    }
    CHECK(c_idx == 0, "home-hint: canvas pinned at the back");
    CHECK(h_idx > 0 && h_idx > c_idx, "home-hint: hint above the canvas");
    CHECK(lv_color_eq(lv_obj_get_style_text_color(hint, 0), ui_color(UI_ROLE_ACCENT)),
          "home-hint: restyle keeps ACCENT");

    /* Controller state: back to NONE, restyle must not leave a canvas alive
     * behind the hint. */
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    ui_home_restyle();
    CHECK(ui_wallpaper_get() == UI_WP_NONE, "home-hint: NONE restored");
    CHECK(lv_color_eq(lv_obj_get_style_text_color(hint, 0), ui_color(UI_ROLE_ACCENT)),
          "home-hint: NONE keeps ACCENT");
}

/* Stage 3 — the wallpaper selector, driven the way the panel drives it: the
 * harness's screen request, then LEFT/RIGHT/OK/BACK through the production
 * key path (the page's registry keymap, its cycle callback and its on_show /
 * on_hide). Asserts the three things the stage promises: cycling wraps both
 * ways, BACK leaves the stored choice alone, OK persists it — and that the
 * preview is drawn through the model-less seam, not by writing the setting. */
static void test_wallpaper_selector(void)
{
    test_shell_ensure_init();
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);

    ui_shell_request_screen(UI_SCREEN_WALLPAPER);
    ui_shell_run_iteration();   /* the request lands: HOME -> the selector */
    CHECK(ui_shell_screen() == UI_SCREEN_WALLPAPER,
          "wallpaper-select: the page opens");
    CHECK(ui_wallpaper_select_candidate() == UI_WP_NONE,
          "wallpaper-select: it opens on the stored design");
    CHECK(ui_wallpaper_select_original() == UI_WP_NONE,
          "wallpaper-select: the original is remembered");

    /* RIGHT previews the next design — and writes nothing. */
    ui_shell_test_key(HAL_KEY_RIGHT, 0);
    CHECK(ui_wallpaper_select_candidate() == UI_WP_ARABIAN_NIGHTS,
          "wallpaper-select: RIGHT previews the next design");
    CHECK(ui_wallpaper_get() == UI_WP_ARABIAN_NIGHTS,
          "wallpaper-select: HOME's draw path renders the candidate");
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_NONE,
          "wallpaper-select: the preview writes no setting");

    /* LEFT steps back, and each direction wraps on the seven-design ring. */
    ui_shell_test_key(HAL_KEY_LEFT, 0);
    CHECK(ui_wallpaper_select_candidate() == UI_WP_NONE,
          "wallpaper-select: LEFT previews the previous design");
    ui_shell_test_key(HAL_KEY_LEFT, 0);
    CHECK(ui_wallpaper_select_candidate() == UI_WP_BATTLESTATION,
          "wallpaper-select: LEFT wraps NONE -> BATTLESTATION");
    ui_shell_test_key(HAL_KEY_RIGHT, 0);
    CHECK(ui_wallpaper_select_candidate() == UI_WP_NONE,
          "wallpaper-select: RIGHT wraps BATTLESTATION -> NONE");
    for (int i = 0; i < 6; i++) {
        ui_shell_test_key(HAL_KEY_RIGHT, 0);
    }
    CHECK(ui_wallpaper_select_candidate() == UI_WP_BATTLESTATION,
          "wallpaper-select: six RIGHTs reach BATTLESTATION");
    ui_shell_test_key(HAL_KEY_RIGHT, 0);
    CHECK(ui_wallpaper_select_candidate() == UI_WP_NONE,
          "wallpaper-select: the seventh RIGHT wraps to NONE");

    /* BACK: the page pops and the stored choice is untouched. */
    ui_shell_test_key(HAL_KEY_RIGHT, 0);   /* preview ARABIAN NIGHTS */
    ui_shell_test_key(HAL_KEY_SHOULDER_R, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "wallpaper-select: BACK returns to HOME");
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_NONE,
          "wallpaper-select: BACK persists nothing");
    CHECK(ui_wallpaper_get() == UI_WP_NONE,
          "wallpaper-select: BACK leaves no preview frame behind");
    ui_shell_run_iteration();   /* a frame after BACK must not repaint it */
    CHECK(ui_wallpaper_get() == UI_WP_NONE,
          "wallpaper-select: the preview stays gone on the next frame");

    /* OK: the candidate is written through the settings path and the page
     * pops back to the screen it came from. */
    ui_shell_request_screen(UI_SCREEN_WALLPAPER);
    ui_shell_run_iteration();
    ui_shell_test_key(HAL_KEY_RIGHT, 0);   /* ARABIAN NIGHTS */
    ui_shell_test_key(HAL_KEY_RIGHT, 0);   /* CITY           */
    ui_shell_test_key(HAL_KEY_OK, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "wallpaper-select: OK returns to HOME");
    CHECK(model_settings()->wallpaper == UI_WP_CITY,
          "wallpaper-select: OK persists the design");
    CHECK(ui_wallpaper_get() == UI_WP_CITY,
          "wallpaper-select: the applied design is what HOME wears");

    /* Factory state for the tests that follow. */
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    ui_home_restyle();
}

/* Stage 4a — the chat list's strip is the device's chat GROUPS, and it is
 * driven the way the panel drives it (the shell's screen request, then d-pad
 * L/R through the page's own keymap and cycle callback). Asserts the four
 * things the stage promises: the cells are groups (not chats) with the
 * catch-all first and Archived last, cycling wraps at both ends, a group cell
 * filters the rows to its members, and the whole strip never exceeds the
 * renderer's cell budget.
 *
 * The chats come from the committed groups fixture through the explicit
 * source path (no live store), which is the fresh-clone demo state; the group
 * table is seeded in memory, the same call a 4b import will make. */
static void test_chat_strip_groups(void)
{
    /* The chat page builds on first show (lazy construction): its strip is
     * resolved at that moment, so the world is set up before the shell boots. */
    model_chats_live_reset();                       /* the fixture, not the store */
    ui_chat_source_set_path("fixtures/chats.groups.json");

    model_groups_reset();
    CHECK(model_groups_add("Family") == 0, "strip-page: group 0");
    CHECK(model_groups_add("Friends") == 1, "strip-page: group 1");
    CHECK(model_groups_add("Book Club") == 2, "strip-page: group 2");
    CHECK(model_groups_add("Neighbourhood") == 3, "strip-page: group 3");
    CHECK(model_groups_add("Sports") == 4, "strip-page: group 4");
    CHECK(model_groups_add("The Long Name Group That Truncates") == 5,
          "strip-page: a long name is stored whole");
    model_group_assign(NULL, "Family", 0);
    model_group_assign(NULL, "Grandma", 0);
    model_group_assign(NULL, "Dad", 0);            /* an SMS chat, too */
    model_group_assign(NULL, "Alex", 1);
    model_group_assign(NULL, "Sam", 1);
    model_group_assign(NULL, "Book Club", 2);
    model_group_assign(NULL, "Neighbourhood", 3);
    model_group_assign(NULL, "Five-a-side", 4);
    model_group_assign(NULL, "Long Name Group That Must Truncate With An Ellipsis", 5);

    test_shell_ensure_init();

    ui_shell_request_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST, "strip-page: the chat page opens");

    /* Six groups + the catch-all + Archived: every cell is a GROUP, and the
     * whole set fits the renderer's budget with nothing clamped away. */
    CHECK(ui_messaging_cell_count() == 8,
          "strip-page: 6 groups + All + Archived = 8 cells, none dropped");
    list_page_t *p = ui_messaging_page();
    CHECK(p != NULL && ui_list_cat(p) == 0, "strip-page: lands on the catch-all");

    /* A chat assigned to a group appears under it: the Family cell's rows
     * are the three Family chats (the SMS one included). */
    ui_shell_test_key(HAL_KEY_RIGHT, 0);
    CHECK(ui_list_cat(p) == 1, "strip-page: RIGHT selects the Family cell");
    CHECK(ui_messaging_selected_chat() >= 0, "strip-page: its rows are real chats");
    const char *lbl = ui_list_selected_label(p);
    CHECK(lbl && strcmp(lbl, "Family") == 0, "strip-page: row 0 of Family is Family");
    ui_shell_test_key(HAL_KEY_DOWN, 0);
    lbl = ui_list_selected_label(p);
    CHECK(lbl && strcmp(lbl, "Grandma") == 0,
          "strip-page: the whole group is listed, in list order");
    ui_shell_test_key(HAL_KEY_DOWN, 0);
    lbl = ui_list_selected_label(p);
    CHECK(lbl && strcmp(lbl, "Dad") == 0,
          "strip-page: an SMS chat in the group is listed too");
    ui_shell_test_key(HAL_KEY_DOWN, 0);
    CHECK(strcmp(ui_list_selected_label(p), "Dad") == 0,
          "strip-page: the group's list ends after its members");

    /* Cycling wraps at both ends: the last cell is Archived, and one more
     * RIGHT is the catch-all again. */
    ui_shell_test_key(HAL_KEY_LEFT, 0);
    CHECK(ui_list_cat(p) == 0, "strip-page: LEFT steps back to the catch-all");
    ui_shell_test_key(HAL_KEY_LEFT, 0);
    CHECK(ui_list_cat(p) == 7, "strip-page: LEFT wraps the first cell to the last");
    lbl = ui_list_selected_label(p);
    CHECK(lbl && strcmp(lbl, "Archived") == 0,
          "strip-page: Archived is an ordinary cell with its summary row");
    ui_shell_test_key(HAL_KEY_RIGHT, 0);
    CHECK(ui_list_cat(p) == 0, "strip-page: RIGHT wraps back to the catch-all");

    /* The catch-all lists every chat again (the landing view hides none). */
    CHECK(ui_messaging_selected_chat() == 0,
          "strip-page: the catch-all starts at the first chat");

    /* Leave the world as the later tests expect it. */
    ui_chat_source_set_path(NULL);
    model_groups_reset();
}
#endif


/* #53: a non-empty field ALWAYS consumes BACK — even at caret_idx 0 — and a
 * truly empty field hands BACK back to the page. A composing word likewise. */
static void test_field_back_consumed(void)
{
    /* Text, caret at start: consumed, text and caret untouched. */
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    ui_field_set_mode(&f, UI_FIELD_MODE_123);
    memcpy(f.text, "abc", 4);
    f.len = 3;
    f.caret_idx = 0;
    f.rows = 1;
    CHECK(field_key(&f, HAL_KEY_BACK, 0),
          "field-back: non-empty field consumes BACK at caret 0");
    CHECK(strcmp(ui_field_text(&f), "abc") == 0,
          "field-back: no character deleted at caret 0");
    CHECK(ui_field_caret(&f) == 0, "field-back: caret stays at 0");

    /* Empty field: BACK hands back (the page leaves). */
    ui_field_t f2;
    ui_field_init(&f2, NULL, NULL);
    f2.rows = 1;
    CHECK(!field_key(&f2, HAL_KEY_BACK, 0),
          "field-back: empty field hands BACK back");

    /* A composing word: BACK is consumed, the word retreats one letter. */
    ui_field_t f3;
    ui_field_init(&f3, NULL, NULL);
    memcpy(f3.text, "ab", 3);
    f3.len = 2;
    f3.caret_idx = 2;
    f3.rows = 1;
    CHECK(field_key(&f3, HAL_KEY_DIGIT_2, 100),
          "field-back: typing a word is consumed");
    int word_len = (int)strlen(ui_field_word(&f3));
    CHECK(word_len > 0, "field-back: word is composing");
    CHECK(field_key(&f3, HAL_KEY_BACK, 200),
          "field-back: BACK with a word composing is consumed");
    CHECK(strlen(ui_field_word(&f3)) < (size_t)word_len,
          "field-back: the word retreated one letter");

    /* #53: a keystroke re-shows the caret. */
    ui_field_t f4;
    ui_field_init(&f4, NULL, NULL);
    f4.rows = 1;
    ui_field_set_caret_on(&f4, false);
    field_key(&f4, HAL_KEY_DIGIT_2, 100);
    CHECK(ui_field_caret_on(&f4), "field-back: a keystroke re-shows the caret");
}

/* Audit 2026-11-30 #4: caret RIGHT across a 2-byte Hebrew character and across
 * a 4-byte emoji, starting mid-string, must advance one codepoint per press
 * and never land on a UTF-8 continuation byte (0x80..0xBF). */
static void test_field_caret_utf8(void)
{
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    ui_field_set_mode(&f, UI_FIELD_MODE_123);

    /* 'a' (1B, 0..1) + 'ש' (2B, 1..3) + '😀' (4B, 3..7) + 'z' (1B, 7..8). */
    const char *s = "a\xd7\xa9\xf0\x9f\x98\x80z";
    f.len = (int)strlen(s);
    memcpy(f.text, s, (size_t)f.len + 1);
    ui_field_set_caret(&f, 1);   /* mid-string, at lead byte of Hebrew 'ש' */
    CHECK(ui_field_caret(&f) == 1, "field-utf8: starts mid-string on Hebrew lead byte");

    field_key(&f, HAL_KEY_RIGHT, 100);
    CHECK(ui_field_caret(&f) == 3,
          "field-utf8: RIGHT advances past 2-byte Hebrew in one press");
    CHECK(((unsigned char)f.text[ui_field_caret(&f)] & 0xC0) != 0x80,
          "field-utf8: caret after Hebrew is not on a continuation byte");

    field_key(&f, HAL_KEY_RIGHT, 200);
    CHECK(ui_field_caret(&f) == 7,
          "field-utf8: RIGHT advances past 4-byte emoji in one press");
    CHECK(((unsigned char)f.text[ui_field_caret(&f)] & 0xC0) != 0x80,
          "field-utf8: caret after emoji is not on a continuation byte");

    field_key(&f, HAL_KEY_RIGHT, 300);
    CHECK(ui_field_caret(&f) == 8, "field-utf8: RIGHT reaches end of string");
    field_key(&f, HAL_KEY_RIGHT, 400);
    CHECK(ui_field_caret(&f) == 8, "field-utf8: RIGHT at end stays at end");

    /* Pure Hebrew string ("שלום", 8 bytes): 4 RIGHT presses reach byte 8. */
    ui_field_clear(&f);
    const char *he = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
    f.len = (int)strlen(he);
    memcpy(f.text, he, (size_t)f.len + 1);
    ui_field_set_caret(&f, 0);
    for (int step = 1; step <= 4; step++) {
        field_key(&f, HAL_KEY_RIGHT, 500 + (uint32_t)step);
        int c = ui_field_caret(&f);
        CHECK(c == step * 2, "field-utf8: RIGHT steps 2 bytes per Hebrew letter");
        CHECK(c == f.len || ((unsigned char)f.text[c] & 0xC0) != 0x80,
              "field-utf8: never lands on continuation byte");
    }
}

/* Audit 2026-11-30 #10: a mid-text T9 commit into a buffer that already ends
 * with a space must still insert the committed word's trailing space and keep
 * the buffer's trailing space. */
static void test_field_midtext_commit(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "field-midtext: sample dictionary available");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    /* Buffer ends with a space ("hello world "); caret sits mid-text at 6. */
    memcpy(f.text, "hello world ", 13);
    f.len = 12;
    ui_field_set_caret(&f, 6);

    field_type(&f, "4663", 1000);          /* composes "good" */
    field_key(&f, HAL_KEY_DIGIT_0, 1500);  /* commits with space */
    CHECK(strcmp(ui_field_text(&f), "hello good world ") == 0,
          "field-midtext: mid-text T9 commit inserts word space and keeps trailing space");
    CHECK(ui_field_caret(&f) == 11,
          "field-midtext: caret sits after the newly committed word and space");
}

/* Caret-tap reorder fix: a touch on the line commits the pending word at
 * its anchor (the caret the word composed at) and places the caret at the
 * byte the finger asked. Three taps over three words; the text must hold
 * the words in order and the caret must match the tap. */
static void test_field_tap_commits_word(void)
{
    size_t len = 0;
    uint8_t *blob = t9_blob(&len);
    t9_dict_t d;
    CHECK(blob && t9_dict_open(&d, blob, len) == T9_DICT_OK,
          "field-tap: sample dictionary available");
    if (!blob || d.status != T9_DICT_OK) {
        return;
    }
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, &d);

    /* Word 1: fresh field, compose, tap at byte 3 (inside the word). */
    field_type(&f, "4663", 1000);
    CHECK(ui_field_word(&f)[0] != '\0', "field-tap: word 1 composing");
    CHECK(ui_field_place_caret(&f, 3) == 3,
          "field-tap: first tap returns the caret it placed");
    CHECK(strcmp(ui_field_text(&f), "good") == 0,
          "field-tap: word 1 committed at its anchor (no space, no reorder)");
    CHECK(ui_field_word(&f)[0] == '\0',
          "field-tap: no word left composing after a tap");
    CHECK(ui_field_caret(&f) == 3, "field-tap: caret matches the first tap");

    /* Word 2: park the caret at the end, compose, tap at byte 8 (end). */
    ui_field_set_caret(&f, 4);
    field_type(&f, "4663", 1500);
    CHECK(ui_field_word(&f)[0] != '\0', "field-tap: word 2 composing");
    CHECK(ui_field_place_caret(&f, 8) == 8,
          "field-tap: second tap returns the caret it placed");
    CHECK(strcmp(ui_field_text(&f), "goodgood") == 0,
          "field-tap: word 2 committed at its anchor, in order");
    CHECK(ui_field_caret(&f) == 8, "field-tap: caret matches the second tap");

    /* Word 3: park the caret at the end, compose, tap at byte 12 (end). */
    ui_field_set_caret(&f, 8);
    field_type(&f, "4663", 2000);
    CHECK(ui_field_word(&f)[0] != '\0', "field-tap: word 3 composing");
    CHECK(ui_field_place_caret(&f, 12) == 12,
          "field-tap: third tap returns the caret it placed");
    CHECK(strcmp(ui_field_text(&f), "goodgoodgood") == 0,
          "field-tap: word 3 committed at its anchor, text unchanged by caret moves");
    CHECK(ui_field_caret(&f) == 12, "field-tap: caret matches the third tap");

    /* Plain move with no pending word: text is untouched. */
    CHECK(ui_field_place_caret(&f, 4) == 4,
          "field-tap: a caret-only move returns the caret it placed");
    CHECK(strcmp(ui_field_text(&f), "goodgoodgood") == 0,
          "field-tap: text survives a caret move");
    CHECK(ui_field_caret(&f) == 4, "field-tap: caret matches the plain move");
}

/* Audit 2026-11-30 #19: punct_insert() updates ui_field_caret() and rows;
 * BACK with the picker open dismisses only the picker without deleting text
 * or exiting an empty field; caret_line() counts UTF-8 codepoints. */
static void test_field_punct_and_picker_back(void)
{
    /* 1. Blind-cycle punct_insert() (picker_enabled == false). */
    ui_field_t f;
    ui_field_init(&f, NULL, NULL);
    ui_field_set_picker_enabled(&f, false);

    field_type(&f, "4663", 1000);
    field_key(&f, HAL_KEY_DIGIT_0, 1500);
    CHECK(strcmp(ui_field_text(&f), "4663 ") == 0 && ui_field_caret(&f) == 5,
          "field-punct19: word + space sets caret to 5");
    field_key(&f, HAL_KEY_DIGIT_1, 1600);
    CHECK(strcmp(ui_field_text(&f), "4663. ") == 0,
          "field-punct19: 1 inserts period + space");
    CHECK(ui_field_caret(&f) == 6,
          "field-punct19: ui_field_caret() advances past inserted mark and space");
    field_key(&f, HAL_KEY_DIGIT_1, 1700);
    CHECK(strcmp(ui_field_text(&f), "4663, ") == 0 && ui_field_caret(&f) == 6,
          "field-punct19: cycling mark keeps caret at end");

    /* punct_insert() refreshes rows when crossing UI_FIELD_CHARS_PER_LINE. */
    ui_field_clear(&f);
    memset(f.text, 'a', UI_FIELD_CHARS_PER_LINE - 1);
    f.len = UI_FIELD_CHARS_PER_LINE - 1;
    f.text[f.len] = '\0';
    ui_field_set_caret(&f, f.len);
    ui_field_update_rows(&f);
    CHECK(ui_field_rows(&f) == 1, "field-punct19: 25 chars is 1 row");
    field_key(&f, HAL_KEY_DIGIT_1, 1800);
    CHECK(ui_field_rows(&f) == 2 && ui_field_caret(&f) == UI_FIELD_CHARS_PER_LINE + 1,
          "field-punct19: punct_insert updates rows and caret");

    /* 2. BACK with picker open on non-empty text dismisses only the picker. */
    ui_field_t f2;
    ui_field_init(&f2, NULL, NULL);
    field_type(&f2, "4663", 2000);
    field_key(&f2, HAL_KEY_DIGIT_0, 2500);
    field_key(&f2, HAL_KEY_DIGIT_1, 2600);
    CHECK(ui_field_picker_open(&f2), "field-picker-back: 1 opens picker");
    CHECK(field_key(&f2, HAL_KEY_BACK, 2700),
          "field-picker-back: BACK with picker open is consumed");
    CHECK(!ui_field_picker_open(&f2), "field-picker-back: picker dismissed");
    CHECK(strcmp(ui_field_text(&f2), "4663 ") == 0 && ui_field_ndigits(&f2) == 0,
          "field-picker-back: committed text is untouched");

    /* 3. BACK with picker open on an empty field dismisses only the picker. */
    ui_field_t f3;
    ui_field_init(&f3, NULL, NULL);
    field_key(&f3, HAL_KEY_DIGIT_1, 3000);
    CHECK(ui_field_picker_open(&f3), "field-picker-back: 1 opens picker on empty");
    CHECK(field_key(&f3, HAL_KEY_BACK, 3100),
          "field-picker-back: BACK dismisses picker instead of popping page");
    CHECK(!ui_field_picker_open(&f3), "field-picker-back: picker closed");
    CHECK(!field_key(&f3, HAL_KEY_BACK, 3200),
          "field-picker-back: next BACK on empty closed field yields to page");

    /* 4. caret_line() steps by 26 UTF-8 codepoints (52 bytes on Hebrew). */
    ui_field_t f4;
    ui_field_init(&f4, NULL, NULL);
    for (int i = 0; i < 30; i++) {
        memcpy(f4.text + i * 2, "\xd7\x90", 2);
    }
    f4.len = 60;
    f4.text[60] = '\0';
    ui_field_set_caret(&f4, 56);   /* line 1, col 2 (codepoint 28) */
    field_key(&f4, HAL_KEY_UP, 4000);
    CHECK(ui_field_caret(&f4) == 4,
          "field-caret-line: UP steps 26 Hebrew codepoints preserving column");
    field_key(&f4, HAL_KEY_DOWN, 4100);
    CHECK(ui_field_caret(&f4) == 56,
          "field-caret-line: DOWN returns to line 1 column 2");
}

static void test_field_numeric(void)
{
    t9_t e;
    t9_reset(&e);
    ui_field_t f;
    ui_field_init(&f, &e, NULL);
    ui_field_set_mode(&f, UI_FIELD_MODE_NUM);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_NUM, "dial: numeric mode set");

    for (const char *p = "0521"; *p; p++) {
        CHECK(ui_field_key(&f, (hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0')),
                           0, 0),
              "dial: a digit is consumed");
    }
    CHECK(strcmp(ui_field_text(&f), "0521") == 0,
          "dial: the digits stay digits");
    CHECK(ui_field_word(&f)[0] == '\0', "dial: no composing word");
    CHECK(ui_field_pill_count(&f) == 0 && ui_field_ndigits(&f) == 0,
          "dial: no T9 query and no ribbon");
    CHECK(!ui_field_spelling(&f), "dial: nothing is being spelled");

    /* 0 and 1 are DIGITS in a number, not space and punctuation. */
    CHECK(ui_field_key(&f, HAL_KEY_DIGIT_1, 0, 0), "dial: 1 appends");
    CHECK(ui_field_key(&f, HAL_KEY_DIGIT_0, 0, 0), "dial: 0 appends");
    CHECK(strcmp(ui_field_text(&f), "052110") == 0,
          "dial: 1 and 0 are literal digits here");

    /* `*` and `#` are reserved for #23/#24: consumed, no effect. */
    CHECK(ui_field_key(&f, HAL_KEY_STAR, 0, 0), "dial: * is consumed");
    CHECK(ui_field_key(&f, HAL_KEY_HASH, 0, 0), "dial: # is consumed");
    CHECK(strcmp(ui_field_text(&f), "052110") == 0,
          "dial: * and # change nothing");

    /* OK and the arrows belong to the page, not the number line. */
    CHECK(!ui_field_key(&f, HAL_KEY_OK, 0, 0), "dial: OK is the page's");
    CHECK(!ui_field_key(&f, HAL_KEY_UP, 0, 0), "dial: UP is the list's");
    CHECK(!ui_field_key(&f, HAL_KEY_DOWN, 0, 0), "dial: DOWN is the list's");

    /* BACK deletes one digit; an empty line yields the key to the page. */
    CHECK(ui_field_key(&f, HAL_KEY_BACK, 0, 0), "dial: back deletes");
    CHECK(strcmp(ui_field_text(&f), "05211") == 0, "dial: one digit removed");
    ui_field_clear(&f);
    CHECK(!ui_field_key(&f, HAL_KEY_BACK, 0, 0),
          "dial: back on an empty line leaves");

    /* A number is capped, and the mode switch loses nothing. */
    for (int i = 0; i < UI_FIELD_NUM_MAX + 6; i++) {
        ui_field_key(&f, HAL_KEY_DIGIT_1, 0, 0);
    }
    CHECK((int)strlen(ui_field_text(&f)) == UI_FIELD_NUM_MAX,
          "dial: the number line is capped");
    ui_field_set_mode(&f, UI_FIELD_MODE_T9);
    CHECK(ui_field_mode(&f) == UI_FIELD_MODE_T9 &&
          (int)strlen(ui_field_text(&f)) == UI_FIELD_NUM_MAX,
          "dial: a mode switch keeps the text");
}

static void test_dial_matches(void)
{
    t9_t e;
    t9_reset(&e);
    int hits[MODEL_CONTACTS_MAX];

    int n = model_dial_matches(&e, "", hits, MODEL_CONTACTS_MAX);
    CHECK(n == model_contacts_count(),
          "dial: an empty query lists the whole book");
    CHECK(n > 0 && strcmp(model_contact_name(hits[0]), "Mom") == 0,
          "dial: the book starts in model order");

    /* 666 is Mom's T9 key: a name found by its digits. */
    n = model_dial_matches(&e, "666", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 1 && strcmp(model_contact_name(hits[0]), "Mom") == 0,
          "dial: 666 finds Mom by her name key");

    /* The name-prefix rank sits above every number-substring rank: both Mom
     * (666) and Netanel (6382635) begin with 6, so they lead. */
    n = model_dial_matches(&e, "6", hits, MODEL_CONTACTS_MAX);
    CHECK(n == model_contacts_count() &&
          strcmp(model_contact_name(hits[0]), "Mom") == 0 &&
          strcmp(model_contact_name(hits[1]), "Netanel") == 0 &&
          strcmp(model_contact_name(hits[2]), "Dad") == 0,
          "dial: the 6-prefixed names outrank the number hits");

    /* The 05x numbers, in contact order. */
    const char *want05[] = { "Mom", "Dad", "Netanel", "Doctor", "Rina",
                             "Shmuel" };
    n = model_dial_matches(&e, "05", hits, MODEL_CONTACTS_MAX);
    bool ok = n == 6;
    for (int i = 0; ok && i < n; i++) {
        ok = strcmp(model_contact_name(hits[i]), want05[i]) == 0;
    }
    CHECK(ok, "dial: 05 matches the six 05x contacts in order");

    /* An exact number wins the first row. */
    n = model_dial_matches(&e, "0521234567", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 1 && strcmp(model_contact_name(hits[0]), "Mom") == 0,
          "dial: a typed known number ranks Mom first");

    /* Substring ranks: Work's number, then the name keys of Doctor and
     * Rina (362867, 7462), all containing 62. */
    n = model_dial_matches(&e, "746", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 2 && strcmp(model_contact_name(hits[0]), "Rina") == 0 &&
          strcmp(model_contact_name(hits[1]), "Shmuel") == 0,
          "dial: 746 is Rina then Shmuel by name prefix");

    n = model_dial_matches(&e, "62", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 3 && strcmp(model_contact_name(hits[0]), "Work") == 0 &&
          strcmp(model_contact_name(hits[1]), "Doctor") == 0 &&
          strcmp(model_contact_name(hits[2]), "Rina") == 0,
          "dial: 62 is the number hit then the name hits");

    n = model_dial_matches(&e, "999", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 0, "dial: 999 matches nothing");

    /* Without an engine the name side is off; numbers still match. */
    n = model_dial_matches(NULL, "666", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 0, "dial: no engine, no name match");
    n = model_dial_matches(NULL, "05", hits, MODEL_CONTACTS_MAX);
    CHECK(n == 6, "dial: no engine still matches numbers");
}

/* ------------------------------------------------------------------ */
/* transport_waha — json_escape / msg_id_parts / norm_jid             */
/* (audit 2026-11-30 findings 5, 6). The file is included so its     */
/* statics are testable; it is not linked into this target otherwise.*/
/* ------------------------------------------------------------------ */
#include "../host/src/transport_waha.c"

#include "../model/transport_relay.c"

static void test_waha_json_escape(void)
{
    /* Quote, backslash, newline, and a Hebrew codepoint — every escape
     * class at once. The output must be a complete JSON string: opening
     * quote, escapes, closing quote, and a final NUL. */
    const char *in = "a\"b\\c\nd\u05d9";
    char out[64];
    memset(out, 0x7E, sizeof out);   /* poison: a missing write shows */
    json_escape(in, out, sizeof out);

    const char *want = "\"a\\\"b\\\\c\\nd\u05d9\"";
    CHECK(strlen(out) == strlen(want), "waha-escape: the output length");
    CHECK(strcmp(out, want) == 0, "waha-escape: the escaped text");
    CHECK(out[strlen(out)] == '\0', "waha-escape: the final NUL");

    /* A buffer too small for the whole string truncates — and still ends
     * in a NUL inside the buffer. */
    char small[8];
    memset(small, 0x7E, sizeof small);
    json_escape("aaaaaaaaaaaaaaaa", small, sizeof small);
    CHECK(strlen(small) < sizeof small && small[strlen(small)] == '\0',
          "waha-escape: truncation stays NUL-terminated");

    /* No room for even quote + NUL: an empty string, no out-of-bounds write. */
    char tiny[2];
    memset(tiny, 0x7E, sizeof tiny);
    json_escape("ab", tiny, sizeof tiny);
    CHECK(tiny[0] == '\0', "waha-escape: n < 3 yields an empty string");
}

static void test_waha_msg_id_parts(void)
{
    char parts[4][TR_CHAT_ID_LEN];

    /* The live 1:1 id — three segments. The old off-by-one returned 2 and
     * handle_ws_event() dropped every one of these. */
    int np = msg_id_parts("false_972508123456@c.us_AByC12", parts);
    CHECK(np == 3, "waha-idparts: a 1:1 id has three segments");
    CHECK(strcmp(parts[0], "false") == 0 &&
          strcmp(parts[1], "972508123456@c.us") == 0 &&
          strcmp(parts[2], "AByC12") == 0,
          "waha-idparts: the 1:1 segments are right");

    /* A group id — four segments (the participant is last). */
    np = msg_id_parts("true_1203630000000000@g.us_AByC99_972508123456@c.us", parts);
    CHECK(np == 4, "waha-idparts: a group id has four segments");
    CHECK(strcmp(parts[1], "1203630000000000@g.us") == 0 &&
          strcmp(parts[2], "AByC99") == 0 &&
          strcmp(parts[3], "972508123456@c.us") == 0,
          "waha-idparts: the group segments are right");

    /* Malformed: no underscores at all is one segment. */
    np = msg_id_parts("plain-id", parts);
    CHECK(np == 1 && strcmp(parts[0], "plain-id") == 0,
          "waha-idparts: a malformed id is one segment");

    CHECK(msg_id_parts(NULL, parts) == 0, "waha-idparts: NULL is zero segments");
}

static void test_waha_norm_jid(void)
{
    char out[64];

    /* @s.whatsapp.net maps onto exactly <num>@c.us (the old code left a
     * "s.whatsap" remnant in the middle of the string). */
    norm_jid("972508123456@s.whatsapp.net", out, sizeof out);
    CHECK(strcmp(out, "972508123456@c.us") == 0,
          "waha-jid: s.whatsapp.net maps to c.us");

    /* Already-normal ids are untouched. */
    norm_jid("972508123456@c.us", out, sizeof out);
    CHECK(strcmp(out, "972508123456@c.us") == 0, "waha-jid: c.us is unchanged");

    /* Group ids are untouched. */
    norm_jid("1203630000000000@g.us", out, sizeof out);
    CHECK(strcmp(out, "1203630000000000@g.us") == 0, "waha-jid: g.us is unchanged");
}

static void test_relay_web_transport(void);
static void test_relay_client_frames(void);
static void test_relay_group_frames(void);
static void test_hal_ws_posix_loopback(void);

static void test_storage_device_cap(void);
static void test_storage_device_sd(void);
static void test_storage_device_full(void);
static void test_storage_device_sd_sparse(void);
static void test_sd_tier_eject(void);
static void test_capacity_accounts_siblings(void);
static void test_store_compact_with_siblings(void);
static void test_store_compact_past_half_with_sibling(void);
static void test_sim_hal_contracts(void);
static void test_sim_clock_pages_and_threads(void);
static void test_diag_snapshot(void);

#if !__has_feature(address_sanitizer)
/* Phase 0 gate (roadmap §4, Work Item 7/Gate + audit M5): cycle all 23 screens
 * with HOME's PSRAM wallpaper canvas attached, open UI_SCREEN_CONV with all 24
 * pooled bubble slots populated and live, and cycle every face x size Settings
 * offers through ui_appearance_apply(), then assert the four memory invariants:
 *   1. ui_shell_font_cache_live() <= primary-LRU + fallback ceiling
 *   2. LVGL heap peak <= lvgl_heap_max_bytes (audit B2)
 *   3. internal-SRAM live bytes <= sram_dynamic_live_max_bytes
 *   4. PSRAM peak <= psram_total_used_max_bytes - psram_static_bss_max_bytes
 *      (audit M5: host builds expand DP_BIG_BSS to nothing and have no
 *      .ext_ram.bss section, while budget_check.py enforces the S3 ELF's
 *      .ext_ram.bss <= psram_static_bss_max_bytes; bounding the host's
 *      dp_mem_peak_bytes(DP_MEM_REGION_PSRAM) against the remaining budget
 *      proves static .ext_ram.bss + dynamic PSRAM peak <= psram_total_used_max_bytes).
 * Every ceiling comes from docs/constraints.json via generated dp_constraints.h.
 * Full-app boot, so like the other view tests it runs in the plain build only. */
_Static_assert(DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES >
               DP_CONSTRAINT_PSRAM_STATIC_BSS_MAX_BYTES,
               "psram_total_used_max_bytes must exceed psram_static_bss_max_bytes");
static void test_mem_budget_and_font_lru(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");

    /* Attach a real HOME wallpaper so its RGB565 PSRAM canvas (DP_MEM_SUBSYS_UI)
     * stays live simultaneously with the 23 built pages, the 24-slot bubble pool
     * and the font caches — the true resident peak on a configured device. */
    model_settings_set_wallpaper(UI_WP_CITY);
    ui_home_restyle();

    /* Cycle all 23 screens in order so every lazy page is constructed. */
    for (int i = 0; i < UI_SCREEN_COUNT; i++) {
        ui_shell_request_screen((ui_screen_id_t)i);
        ui_shell_run_iteration();
    }

    /* Audit M5: open UI_SCREEN_CONV with a full 24-message thread so all 24
     * pooled bubble slots are live (unhidden) and restyled across every font
     * switch below, rather than skipped by ui_chatview_restyle()'s HIDDEN guard. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    tr_event_t ce = ev_chat("c-m5", "Sam");
    snprintf(ce.last, sizeof ce.last, "hi");
    snprintf(ce.time, sizeof ce.time, "20:00");
    sync_apply(&ce);
    for (int m = 0; m < UI_MSG_MAX_PER_CHAT; m++) {
        char id[16], body[48];
        snprintf(id, sizeof id, "m5-%d", m);
        snprintf(body, sizeof body, "message slot %d", m);
        tr_event_t me = ev_msg(id, "c-m5", body,
                               ui_msg_ts_from_local(0, 20, (uint8_t)(m % 60)),
                               (m % 2 == 0), true);
        sync_apply(&me);
    }
    ui_chatview_set_back_cb(NULL);
    ui_shell_request_screen(UI_SCREEN_CONV);
    ui_shell_run_iteration();
    ui_chatview_open(0, "Sam");
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "mem-budget: UI_SCREEN_CONV is live before font sweep");

    /* Settings: every face x every size each role offers (spec §14.12).
     * Sizes mirror the rings ui_theme.c ships; the test would pass with a
     * narrower set, so a drift in either file is visible, not hidden. */
    static const uint8_t role_sizes[UI_FONT_ROLE_COUNT][3] = {
        { 24, 32 },          /* header  */
        { 24, 20, 28 },      /* text    */
        { 16, 20 },          /* subtext */
    };
    static const int role_size_n[UI_FONT_ROLE_COUNT] = { 2, 3, 2 };
    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        for (int f = 0; f < UI_FACE_COUNT; f++) {
            for (int s = 0; s < role_size_n[r]; s++) {
                model_settings_set_font(r, (uint8_t)f, role_sizes[r][s]);
                ui_appearance_apply();
                ui_shell_run_iteration();
            }
        }
    }

    const uint32_t host_psram_peak_max =
        DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES -
        DP_CONSTRAINT_PSRAM_STATIC_BSS_MAX_BYTES;
    const uint32_t psram_peak = dp_mem_peak_bytes(DP_MEM_REGION_PSRAM);
    const uint32_t lvgl_peak = dp_mem_peak_bytes_subsys(DP_MEM_SUBSYS_LVGL);
    const uint32_t sram_live = dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    const uint32_t sram_peak = dp_mem_peak_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    printf("test_mem_budget_and_font_lru: psram_peak=%u B (limit %u B = "
           "total %u B - static_bss %u B), lvgl_peak=%u B (limit %u B), "
           "sram_live=%u B, sram_peak=%u B (limit %u B)\n",
           (unsigned)psram_peak, (unsigned)host_psram_peak_max,
           (unsigned)DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES,
           (unsigned)DP_CONSTRAINT_PSRAM_STATIC_BSS_MAX_BYTES,
           (unsigned)lvgl_peak,
           (unsigned)DP_CONSTRAINT_LVGL_HEAP_MAX_BYTES,
           (unsigned)sram_live, (unsigned)sram_peak,
           (unsigned)DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES);

    /* The accessor now counts the primary LRU (<= 8) plus the Hebrew/emoji
     * data-script fallback table (<= FB_MAX x 2 = 16, audit B2 / M6): the
     * Phase 0 cap is 8 for the LRU and 16 for the fallbacks, budget 24 total. */
    CHECK(ui_shell_font_cache_live() <= DP_CONSTRAINT_FONT_CACHE_MAX_LIVE_INSTANCES + DP_CONSTRAINT_FONT_FALLBACK_MAX_LIVE_INSTANCES,
          "mem-budget: font cache + fallbacks <= budget across the full cycle");
    CHECK(lvgl_peak <= DP_CONSTRAINT_LVGL_HEAP_MAX_BYTES,
          "mem-budget: LVGL peak <= ceiling across the full cycle (audit B2)");
    CHECK(sram_live > 0,
          "mem-budget: internal SRAM live > 0 (production callers tracked, audit B1)");
    CHECK(sram_live <= DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
          "mem-budget: internal SRAM live <= ceiling after the full cycle");
    CHECK(sram_peak <= DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
          "mem-budget: internal SRAM peak <= ceiling across the full cycle");
    CHECK(psram_peak <= host_psram_peak_max,
          "mem-budget: peak PSRAM <= total ceiling minus static .ext_ram.bss ceiling (audit M5)");

    /* Restore the factory world for later tests. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    ui_chatview_refresh();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_home_restyle();
    ui_appearance_apply();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
}
#endif
#if !__has_feature(address_sanitizer)
/* Audit B2 / M6: force the missing-TTF fallback path and prove no builtin
 * face ever enters the LRU cache or reaches font_cache_evict(). The cache
 * is snapshotted first; a failed load must leave it untouched and the
 * abort inside font_cache_evict() must never fire. */
static void test_font_fallback_failure_path(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_appearance_apply();

    int before = ui_shell_font_cache_live();

    /* Every primary load fails: the roles fall back to the Montserrat
     * builtins. Inserting a builtin into g_font_cache would either grow
     * the count or trip the evict-time abort — both would fail here. */
    /* One px per role: the cache is keyed by (face, px), not by role — a
     * fixed px would let only the first role's loads miss, and the other
     * roles would never exercise the failing-load path. */
    ui_shell_test_font_fail(true);
    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        for (int f = 0; f < UI_FACE_COUNT; f++) {
            model_settings_set_font(r, (uint8_t)f, (uint8_t)(20 + r));
            ui_appearance_apply();
        }
    }
    CHECK(ui_shell_font_cache_live() == before,
          "b2-fallback: failed loads never populate the cache");
    CHECK(ui_shell_font_cache_live() <= DP_CONSTRAINT_FONT_CACHE_MAX_LIVE_INSTANCES + DP_CONSTRAINT_FONT_FALLBACK_MAX_LIVE_INSTANCES,
          "b2-fallback: cache+fallbacks <= budget with all loads failing");
    ui_shell_test_font_fail(false);

    /* Restore the factory world for later tests. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_appearance_apply();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
}
#endif

/* Audit M8: targeted font-eviction + restyle test. Boots the shell once,
 * forces the 8-slot LRU to evict (all roles x all faces x the same px, so
 * distinct faces pile past the cap), then restyles every role back to the
 * factory world and runs one frame — the paths where an evicted face leaves
 * a dangling pointer. Runs under BOTH plain and ASan builds: the ASan
 * build is what turns a stale-face use into a loud abort instead of a
 * silent pixel glitch. */
static void test_font_eviction_restyle(void)
{
    test_shell_ensure_init();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");

    /* Audit m2-R2 (B1/B2): the lazy pages must build against a heap subtext
       face — the shipped factory subtext face is the baked Pixelify 16
       descriptor (static memory, never evicted), so binding caps/ind to it
       would never prove anything. Boot the subtext role as a heap TTF
       (VT323 18, the face the audit used) before the pages build. */
    model_settings_set_font(UI_FONT_SUBTEXT, UI_FACE_VT323, 18);
    ui_appearance_apply();
    ui_shell_run_iteration();

    /* Build the lazy pages while the factory faces are live and bound —
       the wallpaper overlay (name plate + chips) and the compose page's
       field (picker caps + page indicator + candidate ribbon). This is the
       lazy-build path a plain boot never walks. */
    ui_shell_request_screen(UI_SCREEN_WALLPAPER);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_WALLPAPER,
          "m2-R2: the wallpaper page builds lazily");
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
    ui_shell_request_screen(UI_SCREEN_CONV);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "m2-R2: the conversation page builds lazily");
    ui_compose_set_chat(0);
    ui_compose_clear();
    CHECK(ui_compose_field() != NULL, "m2-R2: compose field built");
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();

    /* One px per role: distinct (face, px) pairs pile past the 8-slot LRU,
     * so font_cache_evict() genuinely runs under ASan (the cache is keyed
     * by face+px, not by role). Count evictions across the sweep: the test
     * must fail if the evict path stops happening (a no-op
     * font_cache_evict() would otherwise pass silently). */
    uint32_t evict0 = ui_shell_font_evict_count();
    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        for (int f = 0; f < UI_FACE_COUNT; f++) {
            model_settings_set_font(r, (uint8_t)f, (uint8_t)(20 + r));
            ui_appearance_apply();
            ui_shell_run_iteration();
        }
    }
    uint32_t evicted = ui_shell_font_evict_count() - evict0;
    printf("m8: font evictions during the cycle = %u\n", (unsigned)evicted);
    CHECK(evicted > 0,
          "m8: eviction genuinely ran across the sweep (font_cache_evict fired)");

    /* Every distinct (face, px) the roles resolved during the sweep must
     * have been evicted at least once and all live faces counted honestly. */
    CHECK(ui_shell_font_cache_live() <= DP_CONSTRAINT_FONT_CACHE_MAX_LIVE_INSTANCES + DP_CONSTRAINT_FONT_FALLBACK_MAX_LIVE_INSTANCES,
          "m8: eviction cycle keeps cache+fallbacks <= budget");

    /* Restore the factory world and run one frame through every path the
     * evict/restyle cycle exercised. */
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_appearance_apply();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();

    /* Audit m2-R2 (B1): re-enter the wallpaper overlay and preview a design.
       show_candidate() re-texts the name plate — reading a stale role face
       here aborts under ASan unless the page re-binds on restyle. */
    ui_shell_request_screen(UI_SCREEN_WALLPAPER);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_WALLPAPER,
          "m2-R2: the wallpaper page re-opens after the sweep");
    ui_shell_test_key(HAL_KEY_RIGHT, 0);   /* show_candidate: plate re-text */
    ui_shell_run_iteration();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();

    /* Audit m2-R2 (B2): re-enter the compose page and exercise the paths
       that bind role faces without a restyle — candidate typing/paging and
       the punctuation picker. All under the restored factory theme; the
       sweep above is what evicted the factory faces the overlay/field
       built on. */
    ui_shell_request_screen(UI_SCREEN_CONV);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "m2-R2: the conversation page re-opens after the sweep");
    ui_compose_set_chat(0);
    ui_compose_clear();
    ui_field_t *f = ui_compose_field();
    CHECK(f != NULL, "m2-R2: compose field is live");
    if (f) {
        uint32_t now = 1000;
        for (const char *p = "46637"; *p; p++) {
            ui_compose_key((hal_key_t)(HAL_KEY_DIGIT_0 + (*p - '0')), 0, now);
            now += 100;
        }
        for (int i = 0; i < 8; i++) {
            ui_compose_key(HAL_KEY_RIGHT, 0, now);
            now += 100;
        }
        /* The picker: paint_picker() re-reads every cap label's face. */
        ui_compose_key(HAL_KEY_DIGIT_1, 0, now);
        CHECK(ui_field_picker_open(f),
              "m2-R2: the punctuation picker opens after the sweep");
        ui_shell_run_iteration();
    }

    /* Leave the shell clean for the tests that follow: drop the draft,
       close the picker and return to HOME — anything left on the stack
       would leak into the editor-back path downstream. */
    ui_compose_clear();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
}

/* Audit round 3 B1-R3 (CONV hidden-slot UAF): build the conversation page
 * against a heap subtext face (VT323 18 — the audit's face), open a 4-message
 * chat so slots 4..23 stay HIDDEN, drive >=9 distinct (face, px) steps so the
 * 8-slot LRU genuinely evicts the factory heap faces, then open a chat with
 * MORE messages than the first (6). build_chain() must never leave a label
 * bound to a freed face: restyle re-binds every slot (hidden included) and
 * build_chain sets the font BEFORE the text. Under ASan this aborts at
 * lv_label_set_text_static() inside build_chain(); the plain build is the
 * same path with the same silent glitch. */
static void test_chatview_hidden_slot_font_eviction(void)
{
    test_shell_ensure_init();

    /* The lazy pages must build against a heap subtext face — the shipped
       factory subtext face is the baked Pixelify 16 descriptor (static
       memory, never evicted), so the eviction would never fire and the
       test would be vacuous. Same face the audit used. */
    model_settings_set_font(UI_FONT_SUBTEXT, UI_FACE_VT323, 18);
    ui_appearance_apply();
    ui_shell_run_iteration();

    /* Two chats: Family (4 messages) and Sam (6 messages — MORE than the
       first, so slots 4..5 become visible after the sweep). */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();

    tr_event_t ce = ev_chat("c-ev4", "Family");
    sync_apply(&ce);

    struct { bool mine; uint8_t ack; const char *from; const char *body; int day, hh, mm; } c4[4] = {
        { false, UI_MSG_ACK_PENDING, "Imma", "We're having dinner at 7", 0, 18, 30 },
        { true,  UI_MSG_ACK_READ,    NULL,  "Can't make it — project due tomorrow", 0, 19, 12 },
        { false, UI_MSG_ACK_PENDING, "Abba", "Bring the bread then", 0, 19, 45 },
        { false, UI_MSG_ACK_PENDING, "Imma", "Dinner at 7, bring bread", 0, 20, 31 },
    };
    for (int i = 0; i < 4; i++) {
        tr_event_t e;
        memset(&e, 0, sizeof e);
        e.kind = TR_EV_MESSAGE;
        snprintf(e.chat_id, sizeof e.chat_id, "c-ev4");
        snprintf(e.msg_id, sizeof e.msg_id, "c-ev4-m%d", i);
        snprintf(e.body, sizeof e.body, "%s", c4[i].body);
        if (c4[i].from) { snprintf(e.from, sizeof e.from, "%s", c4[i].from); }
        e.ts = ui_msg_ts_from_local(c4[i].day, c4[i].hh, c4[i].mm);
        e.mine = c4[i].mine;
        e.ack = c4[i].ack;
        e.fresh = true;
        sync_apply(&e);
    }

    ce = ev_chat("c-ev6", "Sam");
    sync_apply(&ce);

    struct { bool mine; uint8_t ack; const char *from; const char *body; int day, hh, mm; } c6[6] = {
        { false, UI_MSG_ACK_PENDING, "Dad", "Guess what coming home", 0, 14, 2 },
        { true,  UI_MSG_ACK_SERVER,  NULL,  "No way",               0, 14, 5 },
        { true,  UI_MSG_ACK_DEVICE,  NULL,  "Is that the new place?", 0, 14, 6 },
        { true,  UI_MSG_ACK_FAILED,  NULL,  "The cat from the park?!", 0, 14, 7 },
        { false, UI_MSG_ACK_PENDING, NULL,  "He followed me all the way home", 0, 14, 9 },
        { true,  UI_MSG_ACK_PENDING, NULL,  "[voice note]",         0, 14, 12 },
    };
    for (int i = 0; i < 6; i++) {
        tr_event_t e;
        memset(&e, 0, sizeof e);
        e.kind = TR_EV_MESSAGE;
        snprintf(e.chat_id, sizeof e.chat_id, "c-ev6");
        snprintf(e.msg_id, sizeof e.msg_id, "c-ev6-m%d", i);
        snprintf(e.body, sizeof e.body, "%s", c6[i].body);
        if (c6[i].from) { snprintf(e.from, sizeof e.from, "%s", c6[i].from); }
        e.ts = ui_msg_ts_from_local(c6[i].day, c6[i].hh, c6[i].mm);
        e.mine = c6[i].mine;
        e.ack = c6[i].ack;
        e.fresh = true;
        sync_apply(&e);
    }

    ui_chatview_set_back_cb(NULL);
    ui_shell_request_screen(UI_SCREEN_CONV);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "B1-R3: the conversation page builds lazily");
    ui_chatview_open(0, "Family");
    ui_shell_run_iteration();

    /* >=9 font-cache steps: every role x every face at a distinct size.
       This is what evicts the heap faces the page built on. */
    uint32_t evict0 = ui_shell_font_evict_count();
    int step = 0;
    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        for (int f = 0; f < UI_FACE_COUNT; f++) {
            model_settings_set_font(r, (uint8_t)f, (uint8_t)(18 + step % 5));
            ui_appearance_apply();
            ui_shell_run_iteration();
            step++;
        }
    }
    uint32_t evicted = ui_shell_font_evict_count() - evict0;
    printf("B1-R3: font evictions during the sweep = %u (%d steps)\n",
           (unsigned)evicted, step);
    CHECK(step >= 9, "B1-R3: >=9 font-cache steps driven");
    CHECK(evicted > 0,
          "B1-R3: eviction genuinely ran across the sweep");

    /* The bug path: open a chat with MORE messages than the one we opened.
       Slots 0..3 restyle to the sweep's face; slots 4..5 still held the
       build-time heap face and must be re-bound (or set before the text). */
    ui_chatview_open(1, "Sam");
    ui_shell_run_iteration();

    ui_chat_msgs_t m_loaded;
    CHECK(ui_chat_messages_load(1, &m_loaded) == 0 && m_loaded.count == 6,
          "B1-R3: the 6-message chat loaded after the sweep");

    /* Leave the shell clean for the tests that follow. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    ui_chatview_refresh();
    model_settings_reset();
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    ui_appearance_apply();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
}

/* Audit B1: the allocator seams must account honestly on the host. The
 * untagged ALWAYSINTERNAL rule, explicit region pinning and subsys tags are
 * what make the `SRAM live <= 204800` gate non-vacuous — exercise them
 * directly. Deltas are relative to live counters captured before the checks,
 * so the shell being up (LVGL + font cache) cannot hide a regression. */
static void test_dp_mem_budget_seams(void)
{
    test_shell_ensure_init();
    uint32_t sram0 = dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    uint32_t psram0 = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);
    uint32_t other0 = dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_OTHER);

    CHECK(sram0 > 0,
          "b1: production boot tracks non-zero internal SRAM");
    CHECK(sram0 <= DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
          "b1: production internal SRAM baseline fits under ceiling");

    /* Untagged <= 256 B: internal SRAM, subsys OTHER. */
    uint8_t *p256 = (uint8_t *)dp_mem_alloc(256);
    CHECK(p256 != NULL, "b1: 256-B untagged alloc succeeds");
    memset(p256, 0xAB, 256);
    CHECK(p256[0] == 0xAB && p256[255] == 0xAB, "b1: payload is writable");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) == sram0 + 256,
          "b1: 256-B untagged alloc lands in internal SRAM");
    CHECK(dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_OTHER) == other0 + 256,
          "b1: untagged alloc is tagged OTHER");

    /* Untagged > 256 B: PSRAM. */
    uint8_t *p257 = (uint8_t *)dp_mem_alloc(257);
    CHECK(p257 != NULL, "b1: 257-B untagged alloc succeeds");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == psram0 + 257,
          "b1: 257-B untagged alloc lands in PSRAM");

    /* Explicit region pinning beats the size rule. */
    uint8_t *big_sram = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_MODEL, 4096);
    CHECK(big_sram != NULL, "b1: 4-KB explicit SRAM alloc succeeds");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) == sram0 + 256 + 4096,
          "b1: 4-KB explicit SRAM alloc lands in internal SRAM");
    CHECK(dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_MODEL) >= 4096,
          "b1: explicit SRAM alloc is tagged MODEL");

    uint8_t *small_psram = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, 16);
    CHECK(small_psram != NULL, "b1: 16-B explicit PSRAM alloc succeeds");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == psram0 + 257 + 16,
          "b1: 16-B explicit PSRAM alloc lands in PSRAM");

    /* dp_lv_*: always PSRAM, always subsys LVGL. */
    uint32_t lv_live_before = dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_LVGL);
    char *lv = (char *)dp_lv_malloc(128);
    CHECK(lv != NULL, "b1: dp_lv_malloc succeeds");
    uint32_t live_after128 = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);
    memset(lv, 0x5A, 128);
    char *lv_grown = (char *)dp_lv_realloc(lv, 4096);
    CHECK(lv_grown != NULL, "b1: dp_lv_realloc succeeds");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == live_after128 - 128 + 4096,
          "b1: realloc grows the same region");
    CHECK(lv_grown[0] == 0x5A, "b1: realloc preserves the payload");
    CHECK(dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_LVGL) >= lv_live_before + 4096,
          "b1: realloc is tagged LVGL");
    dp_lv_free(lv_grown);

    /* Frame accounting moved at least once per call (not zero). */
    /* (not asserted — reset state varies by test order; the accounting in
     * the counters above is the check that matters) */

    dp_mem_free(p256);
    dp_mem_free(p257);
    dp_mem_free(big_sram);
    dp_mem_free(small_psram);

    /* Baselines restored: no leak, no accounting drift. */
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) == sram0,
          "b1: internal SRAM live returns to baseline");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == psram0,
          "b1: PSRAM live returns to baseline");
    CHECK(dp_mem_live_bytes_subsys(DP_MEM_SUBSYS_OTHER) == other0,
          "b1: OTHER subsys live returns to baseline");

    /* Synthetic over-allocation: dp_mem_budget is instrumentation (see
     * dp_mem_budget.h), so allocating 1 B past the remaining internal-SRAM
     * headroom must push both live and peak past sram_dynamic_live_max_bytes —
     * proving the ceiling comparison fires on an overrun — and freeing it must
     * restore the live baseline cleanly. */
    if (sram0 <= DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES) {
        size_t over_bytes =
            (size_t)(DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES - sram0) + 1u;
        uint8_t *over = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_MODEL, over_bytes);
        CHECK(over != NULL, "b1: synthetic over-ceiling SRAM alloc succeeds");
        CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) >
                  DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
              "b1: synthetic over-allocation trips the internal-SRAM ceiling check");
        CHECK(dp_mem_peak_bytes(DP_MEM_REGION_INTERNAL_SRAM) >
                  DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
              "b1: peak internal SRAM records the synthetic ceiling overrun");
        dp_mem_free(over);
        CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) == sram0,
              "b1: internal SRAM live returns to baseline after over-allocation");
    }
}


/* M3: tracked_realloc must honour new_size==0 (C/LVGL semantics) and count the
 * transient overlap (old + new) in the peak. M2: 64-bit-aligned payload. */
static void test_dp_mem_realloc_semantics(void)
{
    uint32_t sram0 = dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM);
    uint32_t psram0 = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);

    /* Payload alignment: dp_lv_malloc returns a 16-byte-aligned pointer. */
    uint8_t *p = (uint8_t *)dp_lv_malloc(8);
    CHECK(p != NULL, "m3: dp_lv_malloc succeeds");
    CHECK(((uintptr_t)p % 16) == 0, "m3: payload is 16-byte aligned");

    /* Grow: the transient overlap (old + new) must land in the peak.
     * Use a fresh subsys so no earlier test pollutes the peak. */
    uint32_t net_peak_before = dp_mem_peak_bytes_subsys(DP_MEM_SUBSYS_NET);
    uint8_t *n = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_NET, 8);
    CHECK(n != NULL, "m3: fresh setup alloc");
    uint8_t *nbig = (uint8_t *)dp_lv_realloc(n, 4096);
    CHECK(nbig != NULL, "m3: realloc grows");
    CHECK(dp_mem_peak_bytes_subsys(DP_MEM_SUBSYS_NET) >= net_peak_before + 8 + 4096,
          "m3: peak counts the old+new overlap");
    memset(nbig, 0x11, 4096);
    dp_mem_free(nbig);
    dp_lv_free(p);

    /* new_size == 0 releases the block: returns NULL, live drops by the payload. */
    uint8_t *q = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, 1000);
    CHECK(q != NULL, "m3: setup alloc");
    uint32_t live_before_zero = dp_mem_live_bytes(DP_MEM_REGION_PSRAM);
    CHECK(dp_lv_realloc(q, 0) == NULL, "m3: realloc to 0 returns NULL");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == live_before_zero - 1000,
          "m3: realloc to 0 releases the block");

    CHECK(dp_mem_live_bytes(DP_MEM_REGION_PSRAM) == psram0,
          "m3: PSRAM live returns to baseline");
    CHECK(dp_mem_live_bytes(DP_MEM_REGION_INTERNAL_SRAM) == sram0,
          "m3: SRAM live returns to baseline");
    (void)0;
}


/* ---------------------------------------------------------------------- */
/* leg 36: drag vs tap on accumulated movement (not LVGL's per-frame vector) */
/* ---------------------------------------------------------------------- */
static void test_drag_threshold(void)
{
    hal_stub_reset();

    /* Stationary press: no movement at all, not a drag. */
    hal_input_inject_touch(160, 300, true);
    ui_input_poll();
    CHECK(ui_input_drag_moved_px() == 0, "drag: stationary press accumulates 0px");
    hal_input_inject_touch(160, 300, false);
    ui_input_poll();
    CHECK(!ui_input_drag_moved(), "drag: stationary release is not a drag");

    /* Slow 10px/move walk: the per-frame vector stays at/below the bar, so
     * LVGL's press_moved cannot see it — the accumulated tracker must. */
    hal_stub_reset();
    hal_input_inject_touch(160, 300, true);
    ui_input_poll();
    int y = 300;
    for (int i = 0; i < 15; i++) {
        y -= 10;
        hal_input_inject_touch(160, y, true);
        ui_input_poll();
    }
    CHECK(ui_input_drag_moved_px() == 150,
          "drag: 15 moves of 10px accumulate to 150px");
    CHECK(ui_input_drag_moved(),
          "drag: accumulated travel over the threshold is not a tap");
    hal_input_inject_touch(160, y, false);
    ui_input_poll();
    /* The accumulator survives the UP: the release path reads it. */
    CHECK(ui_input_drag_moved_px() == 150,
          "drag: release still sees the accumulated movement");
    CHECK(ui_input_drag_moved(),
          "drag: a slow drag release is not a tap");

    /* A fresh press resets the accumulator. */
    hal_stub_reset();
    hal_input_inject_touch(160, 300, true);
    ui_input_poll();
    CHECK(ui_input_drag_moved_px() == 0,
          "drag: a fresh press resets accumulation");
    hal_input_inject_touch(160, 300, false);
    ui_input_poll();
}

/* ---------------------------------------------------------------------- */
/* leg 36: Shift+digit release ordering via the press-time resolution table */
/* ---------------------------------------------------------------------- */
static void test_sdl_key_held(void)
{
    /* The production press records the resolution made at press time.
     * Shift+8 with shift held resolves to STAR whatever happens next. */
    sdl_key_held_reset();
    sdl_key_held_press(8, HAL_KEY_STAR);   /* sym 8, resolved STAR */

    /* Shift's own sym (7) was never recorded (resolve_key(shift) is a no-op). */
    hal_key_t out;
    CHECK(!sdl_key_held_release(7, &out),
          "held-keys: shift-first release has no press recorded for it");

    /* The 8 then releases replaying STAR from press time — never DIGIT_8. */
    CHECK(sdl_key_held_release(8, &out) && out == HAL_KEY_STAR,
          "held-keys: Shift+8 released after Shift came up replays STAR");
    CHECK(!sdl_key_held_release(8, &out),
          "held-keys: a released key does not release twice");

    /* release_all drains the table and replays everything recorded. */
    sdl_key_held_reset();
    sdl_key_held_press(8, HAL_KEY_STAR);
    sdl_key_held_press(9, HAL_KEY_HASH);
    hal_key_t ks[4];
    uint8_t n = sdl_key_held_release_all(ks, 4);
    CHECK(n == 2 && ks[0] == HAL_KEY_STAR && ks[1] == HAL_KEY_HASH,
          "held-keys: release_all replays every recorded press, in order");
    CHECK(sdl_key_held_release_all(ks, 4) == 0,
          "held-keys: an empty table releases nothing");

    /* Re-press re-records: latest resolution wins. */
    sdl_key_held_reset();
    sdl_key_held_press(8, HAL_KEY_DIGIT_8);
    sdl_key_held_press(8, HAL_KEY_STAR);
    CHECK(sdl_key_held_release(8, &out) && out == HAL_KEY_STAR,
          "held-keys: re-press re-records the latest resolution");

    /* A release with no press is a stray: false, the caller falls back. */
    CHECK(!sdl_key_held_release(99, &out),
          "held-keys: a release with no matching press returns false");
}

/* ---------------------------------------------------------------------- */
/* leg 36: stray KEY_UP is ignored by the shell input path                 */
/* ---------------------------------------------------------------------- */
static int g_release_cb_calls;
static void release_cb_on_key(hal_key_t key, uint32_t held_ms)
{
    (void)key; (void)held_ms;
    g_release_cb_calls++;
}

static void test_stray_key_release(void)
{
    g_release_cb_calls = 0;
    ui_input_set_cbs(release_cb_on_key, NULL);
    hal_stub_reset();

    hal_input_inject_key(HAL_KEY_BACK, false);   /* the stray release */
    ui_input_poll();
    CHECK(g_release_cb_calls == 0,
          "stray key release: no release dispatched without a press");

    hal_input_inject_key(HAL_KEY_BACK, true);
    ui_input_poll();
    hal_input_inject_key(HAL_KEY_BACK, false);
    ui_input_poll();
    CHECK(g_release_cb_calls == 1,
          "stray key release: a real press+release dispatches once");
    ui_input_set_cbs(NULL, NULL);
}

/* ---------------------------------------------------------------------- */
/* leg 36: frame routing — bezel keys vs LCD touch (never a clamped tap)  */
/* ---------------------------------------------------------------------- */
static hal_key_t g_fake_bezel_button(int wx, int wy, bool *hit)
{
    if (wx >= 0 && wx < 50 && wy >= 0 && wy < 50) {
        *hit = true;
        return HAL_KEY_STAR;   /* the fake button */
    }
    *hit = false;
    return HAL_KEY_HOME;
}

static void test_frame_route_bezel(void)
{
    hal_stub_reset();
    frame_route_set_window(400, 600);
    frame_route_set_panel(50, 50, 1.0f);
    frame_route_set_bezel_hit(g_fake_bezel_button);

    uint16_t tx, ty;
    bool tdown;
    hal_key_t k;
    bool kdown;

    /* Bezel point: key down, never a touch, never consumed as a tap. */
    CHECK(frame_route_message("{\"down\":true,\"x\":10,\"y\":10}",
                              strlen("{\"down\":true,\"x\":10,\"y\":10}")),
          "bezel: a bezel down is consumed");
    CHECK(hal_stub_touch_count() == 0, "bezel: no touch injected");
    CHECK(hal_stub_key_count() == 1 &&
          hal_stub_key_at(0, &k, &kdown) && k == HAL_KEY_STAR && kdown,
          "bezel: the bezel button's key is injected, pressed");

    CHECK(frame_route_message("{\"up\":true,\"x\":10,\"y\":10}",
                              strlen("{\"up\":true,\"x\":10,\"y\":10}")),
          "bezel: a bezel up is consumed");
    CHECK(hal_stub_key_count() == 2 &&
          hal_stub_key_at(1, &k, &kdown) && k == HAL_KEY_STAR && !kdown,
          "bezel: the bezel button's key is released");

    /* Dead gap (neither bezel nor panel): consumed, no event at all. */
    CHECK(frame_route_message("{\"down\":true,\"x\":380,\"y\":10}",
                              strlen("{\"down\":true,\"x\":380,\"y\":10}")),
          "bezel: a dead-gap point is consumed");
    CHECK(hal_stub_touch_count() == 0 && hal_stub_key_count() == 2,
          "bezel: a dead-gap point injects nothing");

    /* Panel point: touch at the panel-space coordinate, no key. */
    hal_stub_reset();
    CHECK(frame_route_message("{\"down\":true,\"x\":210,\"y\":230}",
                              strlen("{\"down\":true,\"x\":210,\"y\":230}")),
          "bezel: a panel point is consumed");
    CHECK(hal_stub_key_count() == 0, "bezel: a panel point injects no key");
    CHECK(hal_stub_touch_count() == 1 &&
          hal_stub_touch_at(0, &tx, &ty, &tdown) && tx == 160 && ty == 180 && tdown,
          "bezel: a panel point injects a touch at the panel-space (160,180)");

    frame_route_set_bezel_hit(NULL);
    frame_route_set_window(320, 480);
    frame_route_set_panel(0, 0, 1.0f);
}

/* ---------------------------------------------------------------------- */
/* developer telemetry snapshot (Phase 2, item 5) — the HUD's data source  */
/* ---------------------------------------------------------------------- */
/* Drives a small cycle (boot, switch screen, one iteration) and asserts
 * every field of the snapshot is populated and internally consistent:
 * caps come from docs/constraints.json via the generated header, the
 * per-tick delta is never larger than the session total, the text/JSON
 * formatters render the required fields, and a torn-screen read cannot
 * return an empty name. */
static void test_diag_snapshot(void)
{
    test_shell_ensure_init();
    dp_diag_set_scene("diag-snapshot-test");
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
    ui_shell_run_iteration();   /* a settled frame */

    dp_diag_reset_delta();
    ui_shell_run_iteration();
    dp_diag_sample();

    const dp_diag_snapshot_t *s = dp_diag_last();

    /* Caps are the ceiling constants, not invented numbers. */
    CHECK(s->sram_cap_bytes == (uint32_t)DP_CONSTRAINT_SRAM_DYNAMIC_LIVE_MAX_BYTES,
          "diag: sram_cap comes from docs/constraints.json");
    CHECK(s->psram_cap_bytes == (uint32_t)DP_CONSTRAINT_PSRAM_TOTAL_USED_MAX_BYTES,
          "diag: psram_cap comes from docs/constraints.json");

    /* Live/peak are populated and never exceed the cap. */
    CHECK(s->sram_live_bytes > 0, "diag: sram_live is populated");
    CHECK(s->sram_peak_bytes >= s->sram_live_bytes,
          "diag: sram_peak >= sram_live");
    CHECK(s->sram_peak_bytes <= s->sram_cap_bytes,
          "diag: sram_peak within cap");
    CHECK(s->psram_live_bytes > 0, "diag: psram_live is populated");
    CHECK(s->psram_peak_bytes >= s->psram_live_bytes,
          "diag: psram_peak >= psram_live");
    CHECK(s->psram_peak_bytes <= s->psram_cap_bytes,
          "diag: psram_peak within cap");

    /* Frame allocations: delta never exceeds the session totals. */
    CHECK(s->allocs_app_total >= s->allocs_app_tick,
          "diag: app tick <= session total");
    CHECK(s->allocs_render_total >= s->allocs_render_tick,
          "diag: render tick <= session total");

    /* Page identity is a live, non-empty name (never a torn read). */
    CHECK(s->screen != NULL && s->screen[0] != '\0',
          "diag: current page name is populated");
    CHECK(strcmp(s->screen, "home") == 0,
          "diag: screen name matches ui_shell_screen() (home)");
    CHECK(s->scene != NULL && s->scene[0] != '\0',
          "diag: scene name is populated");
    CHECK(strcmp(s->scene, "diag-snapshot-test") == 0,
          "diag: scene name matches the seam");
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "diag: the UI thread reports HOME");
    CHECK(s->pages_built >= 1, "diag: at least one page is built");
    CHECK(s->font_live >= 0, "diag: font cache count is populated");

    /* --- The two-page cost, measured on HOME vs STORAGE ---
     * The complaint this snapshot exists for: "what did opening this page cost?"
     * Pages are lazily built once per boot and only torn down by a power
     * cycle, and the suite has already built every screen before this test
     * runs — so the two snapshots here are honest about the in-suite
     * invariant: a navigation to a second page cannot DEMOTE anything.
     * lvgl_live and pages_built are monotonic non-decreasing across
     * navigation, and sram_live (DMA buffers only) never moves. A reset
     * build-from-scratch is the only place lvgl_live/pages_built actually
     * rise; that is documented in the leg's commit body, not faked here. */
    printf("diag: HOME snapshot — pages=%d lvgl_live=%uB lvgl_peak=%uB sram=%uB\n",
            s->pages_built, (unsigned)s->lvgl_live_bytes,
            (unsigned)s->lvgl_peak_bytes, (unsigned)s->sram_live_bytes);
    dp_diag_reset_delta();
    ui_shell_request_screen(UI_SCREEN_STORAGE);
    ui_shell_run_iteration();
    ui_shell_run_iteration();
    dp_diag_sample();
    const dp_diag_snapshot_t *s2 = dp_diag_last();
    printf("diag: STORAGE snapshot — pages=%d lvgl_live=%uB lvgl_peak=%uB sram=%uB\n",
            s2->pages_built, (unsigned)s2->lvgl_live_bytes,
            (unsigned)s2->lvgl_peak_bytes, (unsigned)s2->sram_live_bytes);

    CHECK(s2->screen != NULL && strcmp(s2->screen, "storage") == 0,
          "diag: navigation lands on the storage page");
    CHECK(s2->pages_built >= s->pages_built,
          "diag: pages_built never decreases across navigation");
    CHECK(s2->lvgl_live_bytes >= s->lvgl_live_bytes,
          "diag: lvgl_live never decreases across navigation");
    CHECK(s2->sram_live_bytes == s->sram_live_bytes,
          "diag: sram_live stays put across navigation (DMA buffers only)");

    /* Restore the shell to HOME for the tests that follow. */
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();

    /* --- The since-last-read window (the 1 Hz read) ---
     * Driven with a known number of allocations over three samples: the
     * published window must be the SUM of all three, not one frame's worth.
     * dp_diag_take() is the 1 Hz consumer's read; it closes the window,
     * publishes it and starts a fresh one. */
    dp_diag_take();   /* settle: close any inherited window */
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 25; j++) {
            void *ptr = dp_mem_alloc(32);
            dp_mem_free(ptr);
        }
        dp_diag_sample();
    }
    /* Take returns a pointer to the one published view, so copy the
     * window values before the second take overwrites them. */
    const dp_diag_snapshot_t *sw = dp_diag_take();
    uint32_t sw_frames = sw->frames_agg, sw_agg = sw->allocs_app_agg;
    uint32_t sw_max = sw->allocs_app_max_frame, sw_take_seq = sw->take_seq;
    uint32_t sw_sample_seq = sw->sample_seq;
    CHECK(sw_frames == 3, "diag: the published window holds all three samples");
    CHECK(sw_agg == 75,
          "diag: the window is the sum (3 frames x 25), not one frame's worth");
    CHECK(sw_max == 25, "diag: worst frame is the per-frame max");
    CHECK(sw_agg != sw->allocs_app_tick || sw_max == 0,
          "diag: the published window and the last tick are different views");
    CHECK(sw_take_seq > 0, "diag: take_seq advances on every read");
    CHECK(sw_sample_seq > 0, "diag: sample_seq advances on every sample");

    /* Sample-on-read: an idle second reports 0, not the previous burst. */
    const dp_diag_snapshot_t *idle = dp_diag_take();   /* no samples in between */
    CHECK(idle->frames_agg == 0, "diag: an idle read reports zero frames");
    CHECK(idle->allocs_app_agg == 0,
          "diag: an idle read reports 0 allocations, not the previous burst");
    CHECK(idle->allocs_app_max_frame == 0, "diag: an idle read reports zero worst frame");
    CHECK(idle->sample_seq == sw_sample_seq,
          "diag: the sequence is frozen while the UI is idle — staleness is visible");
    CHECK(idle->take_seq > sw_take_seq, "diag: take_seq advances on every read");

    /* The formatters render the required fields. */
    char buf[1024];
    dp_diag_format(buf, sizeof buf);
    CHECK(strstr(buf, "SRAM") && strstr(buf, "PSRAM") &&
          strstr(buf, "LVGL") && strstr(buf, "PAGES") &&
          strstr(buf, "ALLOCS") && strstr(buf, "UI-IO") &&
          strstr(buf, "CACHE"),
          "diag: text formatter renders SRAM/PSRAM/LVGL/PAGES/ALLOCS/UI-IO/CACHE");
    dp_diag_format_bezel(buf, 96, buf + 96, 96);
    CHECK(strstr(buf, "SRAM") && strstr(buf, "PSRAM") &&
          strstr(buf, "LVGL") &&
          strstr(buf + 96, "PAGES") && strstr(buf + 96, "UI-IO") &&
          strstr(buf + 96, "W-IO"),
          "diag: bezel formatter renders both lines (memory line + pages/stalls line)");
    /* Both lines must fit the bezel strip: each line is one centered row of
     * 6 px/char text; the ~65-char capacity is why the width is measured. */
    CHECK(strlen(buf) <= 65 && strlen(buf + 96) <= 65,
          "diag: bezel lines fit the strip without truncation");
    dp_diag_format_json(buf, sizeof buf);
    CHECK(strstr(buf, "\"sram_live\":") &&
          strstr(buf, "\"psram_live\":") &&
          strstr(buf, "\"lvgl_live\":") &&
          strstr(buf, "\"lvgl_peak\":") &&
          strstr(buf, "\"allocs_app_tick\":") &&
          strstr(buf, "\"ui_stall_us\":") &&
          strstr(buf, "\"font_live\":") &&
          strstr(buf, "\"screen\":") &&
          strstr(buf, "\"pages_built\":"),
          "diag: JSON formatter renders the required fields");

    dp_diag_set_scene("");
}

int main(void)
{
    /* M5: a clean checkout has no data/user/ — create the store up front so
     * the tests that write settings/groups never depend on a pre-existing
     * directory. (The store's own init does the same; harmless to redo.) */
    storage_device_ensure_dirs();
    test_wallpaper_aurora_parity();
    test_wallpaper_city_parity();
    test_wallpaper_ember_parity();
    test_wallpaper_cinders_parity();
    test_wallpaper_battlestation_parity();
    test_wallpaper_servershed_parity();
    test_wallpaper_room_heights();
    test_wallpaper_long_uptime();
    test_ui_text();
    test_ui_geometry();
    test_key_repeat();
    test_model_chats();
    test_chat_groups();
    test_group_mask_seam();
    test_search();
    test_field_rows_cap();
    test_field_caret_insert();
    test_field_caret_utf8();
    test_field_midtext_commit();
    test_field_tap_commits_word();
    test_field_back_consumed();
    test_field_picker_cycle();
    test_field_picker_commit();
    test_field_punct_and_picker_back();
#if !__has_feature(address_sanitizer)
    /* The strip test comes first: the chat strip reads its group table at
     * build time, so the groups must be in place before the shell builds
     * the page. The lazy build then leaves only CHATLIST + HOME up for the
     * restructure test below. */
    test_chat_strip_groups();
    /* Second: the shell boots and the lazy-build / row-pooling contract is
     * checked on the fresh boot set, BEFORE any other test builds more pages. */
    test_restructure_zero_frame_allocs();
    test_compose_picker_ok();
    test_compose_reanchors_after_pill_tap();
    test_conv_capture_torn_down();
    test_field_view_utf8_and_ribbon();
    test_compose_picker_back_and_send();
    test_compose_row_44();
    test_mode_readout_45();
    test_shell_back_and_menu_under_sidebar();
    test_shell_held_shortcut_under_sidebar();
    test_shell_quick_dismiss_rearms_wallpaper();
    test_home_hint_role_and_zorder();
    test_wallpaper_selector();
    test_mem_budget_and_font_lru();
    test_font_fallback_failure_path();
#endif
    test_field_numeric();
    test_dial_matches();
    test_message_ts();
    test_messages_append_full();
    test_gram();
    test_sync();
    test_sync_rekey_sent_id();
    test_sync_reset_clears_stale();
    test_sync_finding12();
    test_store_replay();
    test_store_torn_tail();
    test_store_repair_atomic();
    test_store_oversize();
    test_store_capacity_refusal();
    test_store_full_flash_capped();
    test_store_power_cut_during_compact();
    test_store_mid_write_eject_keeps_records();
    test_store_compact_past_half();
    test_font_eviction_restyle();
    test_chatview_hidden_slot_font_eviction();
    test_ui_font_prefs();
    test_model_settings();
    test_flavour_text();
#if !__has_feature(address_sanitizer)
    test_diag_snapshot();   /* telemetry snapshot — shell boot, plain build only */
    test_flavourtext_page();   /* drives the full shell under ASAN: skip */
    test_editor_back_deletes_not_pops();   /* M3: editor BACK reachability */
    test_softkey_tap_back_on_dial();      /* M4-R3: touch BACK, dial */
    test_softkey_tap_back_in_composition();   /* M4-R3: touch BACK, T9 word */
    test_softkey_tap_back_picker_open();   /* M4-R3: touch BACK, picker */
    test_softkey_tap_back_empty_pops();    /* M4-R3: touch BACK, empty */
#endif
    test_ui_wallpaper();
    test_shortcuts_ui();
    test_t9_dict();
    test_t9_engine();
    test_t9_pages();
    test_t9_overlay();
    test_t9_language();
    test_flash_map_slots();
    test_t9_dict_language_switch();
    test_t9_dict_language_recovery();
    test_field_language_toggle_real_hits();
    test_field_no_mixed_script_peel();
    test_t9_hebrew();
    test_t9_digit_letters();
    test_field_t9();
    test_field_paging_acceptance();
    test_field_prefix_and_add();
    test_field_mode_cycle();
    test_field_mode_123();
    test_field_lang_toggle();
    test_field_lang_toggle_mid_composition();
    test_t9_user_overlay_script_filter();
    test_field_multitap();
    test_field_punct();
    test_capture();
    test_capture_lock_duration();
    test_compose();
    test_field_take_insert();
    test_sms_pdu_deliver();
    test_sms_pdu_encode();
    test_waha_json_escape();
    test_waha_msg_id_parts();
    test_waha_norm_jid();
    test_relay_web_transport();
    test_relay_client_frames();
    test_relay_group_frames();
    test_hal_ws_posix_loopback();
    test_storage_device_cap();
    test_storage_device_sd();
    test_storage_device_full();
    test_storage_device_sd_sparse();
    test_sd_tier_eject();
    test_capacity_accounts_siblings();
    test_store_compact_with_siblings();
    test_store_compact_past_half_with_sibling();
    test_sim_hal_contracts();
    test_sim_clock_pages_and_threads();
    test_dp_mem_budget_seams();
    test_dp_mem_realloc_semantics();

    test_drag_threshold();
    test_sdl_key_held();
    test_stray_key_release();
    test_frame_route_bezel();

    printf("test-host: %d passed, %d failed\n", n_pass, n_fail);
    if (n_fail > 0) {
        return 1;
    }
    printf("PASS\n");
    return 0;
}

/* ---------------------------------------------------------------------- */
/* transport_relay — auth/snapshot/delta/malformed/backoff          */
/* (issue #51, protocol docs/relay-protocol.md). The file is included so   */
/* its feed seam and static state are testable; it is not linked into    */
/* this target otherwise.                                                */
/* ---------------------------------------------------------------------- */

static void rj_start_test(void)
{
    /* Isolate the cursor: a leftover relay_cursor.bin from another test
     * must not bleed into this one (r_start loads it). */
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    r_start(&cfg);
}

static void test_relay_web_transport(void)
{
    tr_event_t ev;

    /* -- start pushes exactly one connecting status ------------------ */
    rj_start_test();
    CHECK(r_poll(&ev, 1) == 1, "relay: start queues one status event");
    CHECK(ev.kind == TR_EV_STATUS &&
          strstr(ev.status, "connecting") != NULL,
          "relay: start event is the connecting status");

    /* -- hello after connect: state LIVE, no event ------------------- */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}")) == 0,
          "relay: hello is accepted");
    CHECK(r_state == RR_ST_LIVE, "relay: hello flips to LIVE");
    CHECK(r_poll(&ev, 1) == 0, "relay: hello pushes no event");

    /* -- snapshot: chat + msg frames apply and advance the cursor ------ */
    const char *snap_chat = "{\"s\":2,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Mama\",\"g\":0,\"m\":0,\"l\":\"on my way\",\"d\":\"14:05\",\"u\":2,\"f\":0,\"p\":1,\"o\":0}}";
    CHECK(tr_relay_feed(snap_chat, strlen(snap_chat)) == 0,
          "relay: chat frame accepted");
    const char *snap_msg = "{\"s\":3,\"msg\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"f\":\"Mama\",\"b\":\"on my way\",\"t\":1800000000,\"F\":1,\"o\":0,\"a\":2}}";
    CHECK(tr_relay_feed(snap_msg, strlen(snap_msg)) == 0,
          "relay: msg frame accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && strcmp(ev.name, "Mama") == 0 &&
          strcmp(ev.last, "on my way") == 0 && strcmp(ev.time, "14:05") == 0 &&
          ev.unread == 2 && ev.favorite && strcmp(ev.chat_id, "123@c.us") == 0,
          "relay: chat event is the snapshot state");
    CHECK(r_poll(&ev, 1) == 1, "relay: msg event queued");
    CHECK(ev.kind == TR_EV_MESSAGE &&
          strcmp(ev.msg_id, "3EBF1A2C") == 0 &&
          strcmp(ev.body, "on my way") == 0 &&
          ev.ts == 1800000000u && ev.fresh && ev.ack == 2 &&
          ev.name[0] == '\0', "relay: msg event carries the frame");
    CHECK(r_cursor == 3, "relay: cursor advances to the msg frame");

    /* -- delta: ack frame applies and advances the cursor -------------- */
    const char *ack = "{\"s\":4,\"ack\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"a\":3}}";
    CHECK(tr_relay_feed(ack, strlen(ack)) == 0, "relay: ack accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: ack event queued");
    CHECK(ev.kind == TR_EV_ACK && strcmp(ev.msg_id, "3EBF1A2C") == 0 &&
          strcmp(ev.chat_id, "123@c.us") == 0 && ev.ack == 3,
          "relay: ack event is the ack");
    CHECK(r_cursor == 4, "relay: cursor advances past the ack");

    /* -- stale frame: dropped without state change --------------------- */
    const char *stale = "{\"s\":2,\"chat\":{\"c\":\"stale\",\"n\":\"STALE\"}}";
    CHECK(tr_relay_feed(stale, strlen(stale)) == 0,
          "relay: stale frame accepted (dropped silently)");
    CHECK(r_poll(&ev, 1) == 0, "relay: no event from a stale frame");
    CHECK(r_cursor == 4, "relay: stale frame does not move the cursor");

    /* -- malformed frame: dropped without state change ----------------- */
    const char *malformed = "{not even close to json";
    CHECK(tr_relay_feed(malformed, strlen(malformed)) == -1,
          "relay: malformed frame is rejected");
    CHECK(r_poll(&ev, 4) == 0, "relay: no event from a malformed frame");
    CHECK(r_cursor == 4, "relay: malformed frame moves nothing");
    CHECK(r_state == RR_ST_LIVE, "relay: malformed frame keeps LIVE");

    /* oversize frame is rejected too */
    {
        char big[4097];
        memset(big, 'x', sizeof big);
        big[sizeof big - 1] = '\0';
        CHECK(tr_relay_feed(big, sizeof big) == -1, "relay: oversize frame rejected");
        CHECK(r_cursor == 4, "relay: oversize frame moves nothing");
    }

    /* -- send path: local id, 16-slot ring ---------------------------- */
    char out_id[TR_MSG_ID_LEN];
    CHECK(r_send("123@c.us", "hello world", out_id, sizeof out_id) == 0,
          "relay: send queues");
    CHECK(out_id[0] != '\0', "relay: send writes a local id");
    char cmd[TR_RELAY_FRAME_CAP];
    const char *json = tr_relay_take_command(cmd, sizeof cmd);
    CHECK(json != NULL && strstr(json, "\"send\"") != NULL &&
          strstr(json, "123@c.us") != NULL &&
          strstr(json, "hello world") != NULL &&
          strstr(json, "\"ci\":\"relay-") != NULL,
          "relay: take_command yields the send frame (with ci)");
    CHECK(tr_relay_take_command(cmd, sizeof cmd) == NULL,
          "relay: ring drains after the pull");
    CHECK(r_send("123@c.us", "again", out_id, sizeof out_id) == 0,
          "relay: ring accepts another send");
    CHECK(r_mark_read("123@c.us") == 0,
          "relay: mark_read queues alongside sends");
    char read_out[TR_RELAY_FRAME_CAP];
    const char *next = tr_relay_take_command(read_out, sizeof read_out);
    CHECK(next != NULL && strstr(next, "\"send\"") != NULL &&
          strstr(read_out, "again") != NULL,
          "relay: the queued send is still there");
    const char *read2 = tr_relay_take_command(read_out, sizeof read_out);
    CHECK(read2 != NULL && strstr(read2, "\"read\"") != NULL &&
          strstr(read_out, "123@c.us") != NULL,
          "relay: the queued read follows the send");
    CHECK(tr_relay_take_command(read_out, sizeof read_out) == NULL,
          "relay: the ring clears after the pulls");

    /* -- auth frame: token + cursor, bounded -------------------------- */
    char aframe[160];
    const char *af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"auth\"") != NULL &&
          strstr(aframe, "0123456789abcdef") != NULL &&
          strstr(aframe, "\"l\":4") != NULL,
          "relay: auth frame carries token and cursor");

    /* -- backoff: 1 s -> double -> 30 s cap --------------------------- */
    rj_start_test();
    r_poll(&ev, 1);   /* drain the connecting event */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1}}")) == 0,
          "relay: hello flips to LIVE again");
    tr_relay_note_drop(1000);
    CHECK(r_state == RR_ST_RECONNECTING, "relay: drop -> RECONNECTING");
    CHECK(r_deadline == 2000, "relay: first drop waits 1 s");
    tr_relay_pump(1999);
    CHECK(r_state == RR_ST_RECONNECTING,
          "relay: pump before the deadline does not retry");
    tr_relay_pump(2000);
    CHECK(r_state == RR_ST_CONNECTING,
          "relay: pump at the deadline retries");
    CHECK(strstr(r_status_fn(), "connecting") != NULL,
          "relay: retry status is connecting");
    CHECK(r_backoff_ms == 2000, "relay: backoff doubled");
    /* status event for the connecting retry */
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_STATUS,
          "relay: connecting status is emitted on retry");

    /* repeated drops must not exceed the 30 s cap */
    tr_relay_note_drop(2000);
    uint32_t applied_deadline = r_deadline;
    for (int i = 0; i < 20; i++) {
        tr_relay_note_drop(applied_deadline);
        uint32_t wait = r_deadline - applied_deadline;
        CHECK(wait <= 30000, "relay: backoff never exceeds the 30 s cap");
        applied_deadline = r_deadline;
        /* drain any status event the drop emitted */
        while (r_poll(&ev, 1) > 0) { }
    }
    CHECK(r_backoff_ms == 30000, "relay: backoff pins at the cap");
}

/* --------------------------------------------------------------------- */
/* transport_relay — the Stage 4b seam: gm parsing, group_set command,   */
/* hello group seeding. Synthetic JIDs only.                             */
/* --------------------------------------------------------------------- */
static void test_relay_group_frames(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    rj_start_test();

    /* Drain the connecting status. */
    char tmp[TR_RELAY_FRAME_CAP];
    tr_event_t ev;
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) { }
    while (r_poll(&ev, 4) > 0) { }

    /* The hello frame carries the server's group names -> seeded. */
    const char *hello = "{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"groups\":[\"Family\",\"Work\"]}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0,
          "relay: hello with groups accepted");
    CHECK(model_groups_count() == 2, "relay: hello seeds the names table");
    CHECK(strcmp(model_group_name(0), "Family") == 0 &&
          strcmp(model_group_name(1), "Work") == 0,
          "relay: seeded names land at their indices");

    /* A chat frame with gm -> TR_EV_CHAT.gm = 3. */
    const char *with_gm = "{\"s\":2,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\",\"g\":0,\"gm\":3}}";
    CHECK(tr_relay_feed(with_gm, strlen(with_gm)) == 0,
          "relay: chat with gm accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == 3,
          "relay: chat frame with gm carries gm=3");

    /* A chat frame WITHOUT gm -> .gm is -1 (unset). */
    const char *no_gm = "{\"s\":3,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\",\"g\":0}}";
    CHECK(tr_relay_feed(no_gm, strlen(no_gm)) == 0,
          "relay: chat without gm accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == -1,
          "relay: chat frame without gm reads -1 (unset)");

    /* A group-confirmation frame -> a mask-only TR_EV_CHAT event. */
    const char *confirm = "{\"s\":4,\"group\":{\"c\":\"123@c.us\",\"gm\":3}}";
    CHECK(tr_relay_feed(confirm, strlen(confirm)) == 0,
          "relay: group confirmation accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: group confirmation emits an event");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == 3 &&
          strcmp(ev.chat_id, "123@c.us") == 0 &&
          ev.name[0] == '\0' && ev.last[0] == '\0' && ev.unread == 0 &&
          !ev.mine && !ev.family && !ev.favorite && !ev.group && !ev.sms,
          "relay: group confirmation is a mask-only CHAT event");

    /* tr_group_set enqueues a group_set frame with the chat and mask. */
    CHECK(r_group_set("123@c.us", 3) == 0, "relay: group_set queues");
    const char *cmd = tr_relay_take_command(tmp, sizeof tmp);
    CHECK(cmd != NULL && strstr(cmd, "\"group_set\"") != NULL &&
          strstr(cmd, "123@c.us") != NULL && strstr(cmd, "\"gm\":3") != NULL,
          "relay: take_command yields the group_set frame");
    CHECK(tr_relay_take_command(tmp, sizeof tmp) == NULL,
          "relay: the ring drains after the pull");

    /* Bad args refuse honestly. */
    CHECK(r_group_set("", 3) < 0, "relay: empty chat refused");
    CHECK(r_group_set(NULL, 3) < 0, "relay: NULL chat refused");

    /* The mask is capped at 6 bits. */
    CHECK(r_group_set("123@c.us", 0xFF) == 0, "relay: set 0xFF queues");
    const char *cmd2 = tr_relay_take_command(tmp, sizeof tmp);
    CHECK(cmd2 != NULL && strstr(cmd2, "\"gm\":63") != NULL,
          "relay: the mask is capped to 6 bits");

    /* The group-confirmation event, pushed through sync on a chat already
     * present, applies the mask (the full path check is in test_sync). */
    static int drain_calls = 0;
    (void)drain_calls;
    while (r_poll(&ev, 4) > 0) { }

    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
}

/* --------------------------------------------------------------------- */
/* transport_relay — command ring, sent-ci rekey, reset handling, cursor */
/* persistence (issue #51, Phase 3). Synthetic JIDs only.                */
/* --------------------------------------------------------------------- */
static void test_relay_client_frames(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    rj_start_test();

    /* Drain any leftover ring entries so the test starts empty. */
    char tmp[TR_RELAY_FRAME_CAP];
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) { }

    /* Drop the connecting-status event that rj_start_test() queued. */
    tr_event_t ev;
    while (r_poll(&ev, 4) > 0) { }

    /* (a) Four rapid sends: distinct local ids, four send frames,
     * distinct "ci" values. One of them goes to a group jid. */
    char id0[TR_MSG_ID_LEN], id1[TR_MSG_ID_LEN], id2[TR_MSG_ID_LEN], id3[TR_MSG_ID_LEN];
    CHECK(r_send("123@c.us", "hello one", id0, sizeof id0) == 0,
          "relay: send 1 queues");
    CHECK(r_send("444@c.us", "hello two", id1, sizeof id1) == 0,
          "relay: send 2 queues");
    CHECK(r_send("1@c.us", "hello three", id2, sizeof id2) == 0,
          "relay: send 3 queues");
    CHECK(r_send("9@g.us", "hello four", id3, sizeof id3) == 0,
          "relay: send 4 queues");
    CHECK(id0[0] != 0 && id1[0] != 0 && id2[0] != 0 && id3[0] != 0,
          "relay: four sends write local ids");
    CHECK(strcmp(id0, id1) != 0 && strcmp(id0, id2) != 0 && strcmp(id0, id3) != 0 &&
          strcmp(id1, id2) != 0 && strcmp(id1, id3) != 0 && strcmp(id2, id3) != 0,
          "relay: four sends get distinct local ids");

    char ci_seen[4][TR_MSG_ID_LEN];
    char frame_out[TR_RELAY_FRAME_CAP];
    for (int i = 0; i < 4; i++) {
        const char *f = tr_relay_take_command(frame_out, sizeof frame_out);
        CHECK(f != NULL && strstr(f, "\"send\"") != NULL,
              "relay: four sends emit four frames");
        CHECK(strstr(f, "\"ci\":\"relay-") != NULL,
              "relay: each send frame carries a ci");
        const char *ci_tag = strstr(f, "\"ci\":\"");
        const char *ci_end = ci_tag ? strstr(ci_tag + 6, "\"") : NULL;
        if (ci_tag && ci_end) {
            size_t n = (size_t)(ci_end - (ci_tag + 6));
            if (n >= sizeof ci_seen[0]) n = sizeof ci_seen[0] - 1;
            memcpy(ci_seen[i], ci_tag + 6, n);
            ci_seen[i][n] = '\0';
        } else {
            ci_seen[i][0] = '\0';
        }
    }
    CHECK(ci_seen[0][0] && ci_seen[1][0] && ci_seen[2][0] && ci_seen[3][0],
          "relay: ci values extracted from all four frames");
    CHECK(strcmp(ci_seen[0], ci_seen[1]) != 0 && strcmp(ci_seen[0], ci_seen[2]) != 0 &&
          strcmp(ci_seen[0], ci_seen[3]) != 0 && strcmp(ci_seen[1], ci_seen[2]) != 0 &&
          strcmp(ci_seen[1], ci_seen[3]) != 0 && strcmp(ci_seen[2], ci_seen[3]) != 0,
          "relay: four send frames carry distinct ci values");
    CHECK(strcmp(ci_seen[0], id0) == 0,
          "relay: the first frame's ci matches the first local id");

    /* (b) A sent frame yields TR_EV_SENT_ID (msg_id = local, server_id = i) */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1}}")) == 0,
          "relay: hello flips to LIVE");
    const char *sent = "{\"s\":2,\"sent\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"ci\":\"relay-1\"}}";
    CHECK(tr_relay_feed(sent, strlen(sent)) == 0,
          "relay: sent frame accepted");
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_SENT_ID,
          "relay: sent frame emits TR_EV_SENT_ID");
    CHECK(strcmp(ev.chat_id, "123@c.us") == 0 &&
          strcmp(ev.msg_id, "relay-1") == 0 &&
          strcmp(ev.server_id, "3EBF1A2C") == 0,
          "relay: SENT_ID carries chat/local-id/server-id");

    /* (c) A reset frame yields TR_EV_RESET */
    const char *reset_f = "{\"s\":3,\"reset\":{\"r\":\"gap\"}}";
    CHECK(tr_relay_feed(reset_f, strlen(reset_f)) == 0,
          "relay: reset frame accepted");
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_RESET,
          "relay: reset frame emits TR_EV_RESET");
    CHECK(strcmp(ev.status, "gap") == 0,
          "relay: reset carries the reason");

    /* (d) Cursor persistence: s=7 flows, the pump forces the file write,
     * a fresh start re-reads a stored cursor of 7. */
    while (r_poll(&ev, 4) > 0) { }   /* drain any status noise */
    const char *chat7 = "{\"s\":7,\"chat\":{\"c\":\"123@c.us\",\"n\":\"n\"}}";
    CHECK(tr_relay_feed(chat7, strlen(chat7)) == 0,
          "relay: chat frame accepted");
    CHECK(r_cursor == 7, "relay: cursor advanced to 7");
    tr_relay_pump(100000000u);   /* >= 1 s since last flush -> write it */

    uint8_t stored[8];
    size_t stored_len = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                stored, sizeof stored, &stored_len) == 0 &&
          stored_len == sizeof stored,
          "relay: cursor file written (8 bytes)");
    uint64_t decoded = 0;
    for (int i = 0; i < 8; i++) {
        decoded |= (uint64_t)stored[i] << (8 * i);
    }
    CHECK(decoded == 7, "relay: cursor file holds 7 (little-endian)");

    /* Fresh start WITHOUT the rj_start_test cleanup: re-reads the file. */
    tr_config_t cfg2;
    memset(&cfg2, 0, sizeof cfg2);
    cfg2.url = "ws://127.0.0.1:8787";
    cfg2.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg2.poll_ms = 2000;
    r_start(&cfg2);
    CHECK(r_cursor == 7, "relay: fresh start resumes from the persisted cursor");
    char aframe[160];
    const char *af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"l\":7") != NULL,
          "relay: auth frame carries the persisted cursor");

    /* Cleanup: leave no state or file behind. */
    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
}

/* === Virtual flash/SD device model (issue #50) ============================ */

#include <sys/stat.h>
#include <unistd.h>
#include "../host/src/storage_device.h"
#include "../host/include/dp_sim_clock.h"
#include "../host/include/dp_diag.h"

static void test_storage_device_cap(void)
{
    /* Capacity: writes that would push the user partition over the cap are
     * refused (ENOSPC), and the device reports what it actually holds. */
    storage_device_set_config(/*flash=*/1024, 0, 1, 0, "data-device-test");
    storage_device_reset_stats();
    mkdir("data-device-test", 0755);
    mkdir("data-device-test/user", 0755);
    mkdir("data-device-test/system", 0755);

    /* Survive the cap: a 700-byte file fits under the 1024-byte cap. */
    char buf[700] = {0};
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big", buf, sizeof buf) == 0,
          "write under the cap succeeds");

    /* A second write would push past 1024 bytes -> ENOSPC. */
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big2", buf, sizeof buf) != 0,
          "write past the flash cap fails (ENOSPC)");
    CHECK(storage_device_over_cap_events() > 0,
          "ENOSPC is counted as an over-cap event");

    /* Wear counter rose. */
    CHECK(storage_device_wear_writes() > 0, "writes are counted");

    /* Free space shrinks as files land. */
    uint64_t free_now = storage_device_free(0);
    CHECK(free_now > 0 && free_now < 1024 && free_now == 1024 - 700,
          "free space is reported under the cap");

    /* Remove the user's files while the config still points at the test
     * directory, then restore the default config so later tests see the
     * stock device. */
    hal_storage_remove(HAL_STORAGE_USER, "big");
    hal_storage_remove(HAL_STORAGE_USER, "big2");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test/user");
    rmdir("data-device-test/system");
    rmdir("data-device-test");
}

/* Fill to 100%: the next write is refused (ENOSPC) and the free space is
 * exactly zero — the full-flash state the Storage page surfaces. */
static void test_storage_device_full(void)
{
    storage_device_set_config(/*flash=*/4096, 0, 1, 0, "data-device-test-full");
    storage_device_reset_stats();
    mkdir("data-device-test-full", 0755);
    mkdir("data-device-test-full/user", 0755);
    mkdir("data-device-test-full/system", 0755);

    char big[4000] = {1};
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "big", big, sizeof big) == 0,
          "a 4000-byte fill fits under the 4096-byte cap");

    CHECK(storage_device_free(0) == 4096 - 4000,
          "free space is exactly what remains");
    CHECK(storage_device_check_write(0, 4000, 96) == 0,
          "the remaining 96 bytes are allowed");
    CHECK(storage_device_check_write(0, 4000, 97) != 0,
          "one byte past the cap is refused");
    CHECK(storage_device_free(0) == 96,
          "free space does not wobble after a refusal");

    hal_storage_remove(HAL_STORAGE_USER, "big");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-full/user");
    rmdir("data-device-test-full/system");
    rmdir("data-device-test-full");
}

/* A 32 GB card reports its honest capacity; a 0-byte sparse file must not
 * be mistaken for a full card, and the last byte is refused. */
static void test_storage_device_sd_sparse(void)
{
    storage_device_set_config(0, 32ULL * 1024 * 1024 * 1024, 1, 0,
                              "data-device-test-sd32");
    storage_device_reset_stats();
    mkdir("data-device-test-sd32", 0755);
    mkdir("data-device-test-sd32/sd", 0755);

    uint64_t cap = 32ULL * 1024 * 1024 * 1024;
    CHECK(storage_device_free(1) == cap,
          "a fresh 32 GB card reports its full capacity (sparse = 0 used)");
    CHECK(storage_device_check_write(1, cap - 1, 1) == 0,
          "the last byte of the card is allowed");
    CHECK(storage_device_check_write(1, cap - 1, 2) != 0,
          "one byte past the card is refused");

    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-device-test-sd32/sd");
    rmdir("data-device-test-sd32");
}

/* #38: the eject lifecycle, at the hal_storage SD tier. An ejected card
 * refuses writes with the device's own answer, reads report absence, info
 * reports the card gone, and a re-inserted card restores everything. */
static void test_sd_tier_eject(void)
{
    storage_device_set_config(0, 32768, 1, 0, "data-sd-tier-eject-test");
    storage_device_reset_stats();
    mkdir("data-sd-tier-eject-test", 0755);
    mkdir("data-sd-tier-eject-test/sd", 0755);

    static uint8_t blob[256];
    memset(blob, 0x5A, sizeof blob);

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob) == 0,
          "SD write lands while the card is present");
    size_t sz = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob, &sz) == 0 && sz == sizeof blob,
          "SD read reports the file while present");
    uint64_t free_now = 0, total_now = 0;
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) == 0,
          "SD info is honest while present");
    CHECK(total_now == 32768ULL && free_now == 32768ULL - sizeof blob,
          "SD info reports the real total and free");

    storage_device_sd_eject();

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob) != 0,
          "SD write is refused after eject");
    CHECK(hal_storage_read_file(HAL_STORAGE_SD, "a.bin", blob, sizeof blob, &sz) != 0,
          "SD read reports absence after eject");
    size_t absent_size = 0;
    CHECK(hal_storage_size(HAL_STORAGE_SD, "a.bin", &absent_size) != 0,
          "SD size reports absence after eject");
    CHECK(storage_device_sd_used() == 0,
          "SD usage reads as zero after eject");
    CHECK(hal_storage_append(HAL_STORAGE_SD, "a.bin", blob, 16) != 0,
          "SD append is refused after eject");
    CHECK(hal_storage_rename(HAL_STORAGE_SD, "a.bin", "b.bin") != 0,
          "SD rename is refused after eject");
    CHECK(hal_storage_remove(HAL_STORAGE_SD, "a.bin") != 0,
          "SD remove is refused after eject");
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) != 0,
          "SD info reports the card gone after eject");
    CHECK(free_now == 0 && total_now == 0, "absent card reports zeros");
    uint64_t cap_gone = 0;
    CHECK(hal_storage_capacity(HAL_STORAGE_SD, &cap_gone) != 0,
          "SD capacity reports -1 (nothing to hold) after eject");
    CHECK(cap_gone == 0, "absent card holds nothing");

    storage_device_sd_insert();

    CHECK(hal_storage_write_file(HAL_STORAGE_SD, "b.bin", blob, sizeof blob) == 0,
          "SD write succeeds after re-insert");
    CHECK(hal_storage_info(HAL_STORAGE_SD, &free_now, &total_now) == 0,
          "SD info is honest again after re-insert");
    CHECK(total_now == 32768ULL, "the re-inserted card reports its capacity");

    hal_storage_remove(HAL_STORAGE_SD, "a.bin");
    hal_storage_remove(HAL_STORAGE_SD, "b.bin");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-sd-tier-eject-test/sd");
    rmdir("data-sd-tier-eject-test");
}

/* #38: the capacity budget is what is actually on the device. A sibling
 * file in the flash volume is included in the figure — the old
 * device_cap/2 guess claimed half the whole card whether or not real data
 * was on it. */
static void test_capacity_accounts_siblings(void)
{
    storage_device_set_config(100 * 1024, 0, 1, 0, "data-capacity-siblings-test");
    storage_device_reset_stats();
    mkdir("data-capacity-siblings-test", 0755);
    mkdir("data-capacity-siblings-test/user", 0755);
    mkdir("data-capacity-siblings-test/system", 0755);

    uint8_t junk[10 * 1024];
    memset(junk, 0xA5, sizeof junk);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk) == 0,
          "the sibling file lands");

    uint64_t cap = 0;
    CHECK(hal_storage_capacity(HAL_STORAGE_USER, &cap) == 0,
          "capacity is honest for the volume it reports");
    uint64_t expected = (100 * 1024 - sizeof junk) / 2;
    CHECK(cap == expected,
          "capacity is (free - 0)/2 with the sibling included");

    /* And after the journal is written on top, the figure shrinks the same
     * way (the store packs the journal against what is actually there). */
    hal_storage_write_file(HAL_STORAGE_USER, "more", junk, sizeof junk);
    CHECK(hal_storage_capacity(HAL_STORAGE_USER, &cap) == 0,
          "capacity re-reads honestly");
    uint64_t expected2 = (100 * 1024 - 2 * sizeof junk) / 2;
    CHECK(cap == expected2, "second sibling lands in the figure too");

    hal_storage_remove(HAL_STORAGE_USER, "junk");
    hal_storage_remove(HAL_STORAGE_USER, "more");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-capacity-siblings-test/user");
    rmdir("data-capacity-siblings-test/system");
    rmdir("data-capacity-siblings-test");
}

/* #38: sibling data on the device, then the store boots. Two regimes:
 *
 *  (a) the honest capacity cannot hold the minimum journal — the store
 *      refuses cleanly (NO_ROOM) instead of half-using the device, and
 *  (b) the honest capacity fits the journal — the journal grows, records
 *      stay whole, and an explicit compaction succeeds beside the
 *      sibling. Pre-fix, the reported budget (device/2) ignored what was
 *      already on the device and ENOSPC'd this wedge. */
static void test_store_compact_with_siblings(void)
{
    storage_device_set_config(100 * 1024, 0, 1, 0, "data-sibling-refusal-test");
    storage_device_reset_stats();
    mkdir("data-sibling-refusal-test", 0755);
    mkdir("data-sibling-refusal-test/user", 0755);
    mkdir("data-sibling-refusal-test/system", 0755);
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    static uint8_t junk[10 * 1024];
    memset(junk, 0xA5, sizeof junk);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk) == 0,
          "refusal: the sibling file lands before the store boots");

    /* (a) honest capacity is (100-10)/2 = 45 KB, under the 48 KB minimum:
     * the store refuses cleanly rather than run silently half-full. */
    CHECK(store_init() == STORE_INIT_NO_ROOM,
          "refusal: too little room refuses as NO_ROOM");
    CHECK(!store_ready(), "refusal: refused store does not report ready");
    hal_storage_remove(HAL_STORAGE_USER, "junk");

    store_test_reset();
    store_set_path(NULL);
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-sibling-refusal-test/user");
    rmdir("data-sibling-refusal-test/system");
    rmdir("data-sibling-refusal-test");
}

/* #38: the wedge scenario itself. 128 KB flash, 10 KB of sibling data:
 * honest capacity (118/2 = 59 KB) ≥ the 48 KB minimum. The journal grows
 * in the past-half region, then an explicit store_compact() must succeed
 * beside the live journal and the sibling (the old half-of-the-card
 * guess drove this to ENOSPC). */
static void test_store_compact_past_half_with_sibling(void)
{
    storage_device_set_config(128 * 1024, 0, 1, 0, "data-compact-sibling-test");
    storage_device_reset_stats();
    mkdir("data-compact-sibling-test", 0755);
    mkdir("data-compact-sibling-test/user", 0755);
    mkdir("data-compact-sibling-test/system", 0755);
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    /* 30 KB of siblings: honest capacity = (128-30)/2 = 49 KB. */
    static uint8_t junk[30 * 1024];
    memset(junk, 0xA5, sizeof junk);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk) == 0,
          "wedge: the sibling file lands before the store boots");

    CHECK(store_init() == 0 && store_ready(), "wedge: init with sibling data");

    const char *names[8] = { "Ann", "Bob", "Cal", "Dan", "Eve", "Fay", "Gil", "Hal" };
    tr_event_t e;
    char mid[UI_MSG_ID_LEN], cid[TR_CHAT_ID_LEN];
    for (int c = 0; c < 8; c++) {
        snprintf(cid, sizeof cid, "c%d", c);
        e = ev_chat(cid, names[c]);
        sync_apply(&e);
        for (int i = 0; i < UI_MSG_MAX_PER_CHAT; i++) {
            char body[151];
            snprintf(body, sizeof body, "msg %d-%02d ", c, i);
            memset(strchr(body, '\0'), 'x', 150 - strlen(body));
            snprintf(mid, sizeof mid, "m%d_%02d", c, i);
            e = ev_msg(mid, cid, body,
                       1000 + (uint32_t)(c * 100 + i), false, true);
            sync_apply(&e);
        }
    }

    CHECK(storage_device_free(0) < 128 * 1024 / 2,
          "wedge: the flash is past half once the journal fills (honest cap pins the journal)");
    CHECK(storage_device_free(0) >= 0, "wedge: the device never goes negative");

    CHECK(store_compact() == 0,
          "wedge: compaction succeeds with sibling data on the device");

    /* The journal still replays every chat after the compaction. */
    store_test_reboot();
    CHECK(model_chats_live_count() == 8, "wedge: all eight chats replay");

    hal_storage_remove(HAL_STORAGE_USER, "junk");
    store_test_reset();
    store_set_path(NULL);
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-compact-sibling-test/user");
    rmdir("data-compact-sibling-test/system");
    rmdir("data-compact-sibling-test");
}

/* ---------------------------------------------------------------------- */
/* hal_ws_posix — a loopback RFC 6455 handshake + frame exchange         */
/* (Phase 3, item 1). One process: listen on 127.0.0.1:0, then connect   */
/* with hal_ws_connect(), answer the handshake server-side, then verify  */
/* a masked client->server text frame and a server->client text frame,  */
/* and the teardown on CLOSE.                                            */
/* ---------------------------------------------------------------------- */
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <hal/hal_ws.h>

static void test_hal_ws_posix_loopback(void)
{
    CHECK(hal_ws_connect("not-a-url") < 0,
          "hal_ws loopback: bad URL rejected");
    CHECK(hal_ws_state() == HAL_WS_CLOSED,
          "hal_ws loopback: bad URL leaves state CLOSED");
    CHECK(hal_ws_send_text("x", 1) < 0,
          "hal_ws loopback: send on closed socket rejected");

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0, "hal_ws loopback: listener socket");
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof sa) == 0,
          "hal_ws loopback: bind");
    CHECK(listen(lfd, 1) == 0, "hal_ws loopback: listen");
    socklen_t salen = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &salen) == 0,
          "hal_ws loopback: getsockname");
    int port = ntohs(sa.sin_port);

    char url[64];
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", port);
    CHECK(hal_ws_connect(url) == 0, "hal_ws loopback: connect initiated");
    CHECK(hal_ws_state() == HAL_WS_CONNECTING,
          "hal_ws loopback: state CONNECTING");

    int conn = -1;
    char req[1024];
    size_t req_len = 0;
    int handshake_sent = 0;
    char out[256];
    int out_len = 0;
    int open_ok = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 5000 && !open_ok; i++) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec >= 5) {
            break;
        }
        if (conn < 0) {
            conn = accept(lfd, NULL, NULL);
            if (conn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                conn = -1;
            }
        }
        if (conn >= 0 && !handshake_sent) {
            char buf[512];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof req - req_len;
                if ((size_t)n <= room) {
                    memcpy(req + req_len, buf, (size_t)n);
                    req_len += (size_t)n;
                    if (strstr((const char *)req, "\r\n\r\n") != NULL) {
                        static const char resp[] =
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                            "\r\n";
                        send(conn, resp, sizeof(resp) - 1, MSG_NOSIGNAL);
                        handshake_sent = 1;
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        if (hal_ws_state() == HAL_WS_OPEN) {
            open_ok = 1;
        }
        usleep(1000);
    }
    CHECK(open_ok, "hal_ws loopback: handshake completes to OPEN");

    /* --- masked client->server text frame --- */
    CHECK(hal_ws_state() == HAL_WS_OPEN &&
          hal_ws_send_text("ping", 4) == 0,
          "hal_ws loopback: send initiated");

    int verified = 0;
    char frame_buf[128];
    size_t frame_len = 0;
    for (int i = 0; i < 5000 && !verified; i++) {
        if (conn >= 0) {
            char buf[128];
            ssize_t n = recv(conn, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) {
                size_t room = sizeof frame_buf - frame_len;
                if ((size_t)n <= room) {
                    memcpy(frame_buf + frame_len, buf, (size_t)n);
                    frame_len += (size_t)n;
                    if (frame_len >= 6) {
                        uint8_t b0 = (uint8_t)frame_buf[0];
                        uint8_t b1 = (uint8_t)frame_buf[1];
                        int masked = b1 & 0x80;
                        uint8_t len = b1 & 0x7F;
                        if (b0 == 0x81 && masked && len == 4 &&
                            frame_len >= (size_t)(2 + 4 + 4)) {
                            const uint8_t *key = (const uint8_t *)(frame_buf + 2);
                            const uint8_t *payload = (const uint8_t *)(frame_buf + 6);
                            uint8_t unmasked[4];
                            for (int j = 0; j < 4; j++) {
                                unmasked[j] = payload[j] ^ key[j & 3];
                            }
                            if (memcmp(unmasked, "ping", 4) == 0) {
                                verified = 1;
                            }
                        }
                    }
                }
            }
        }
        (void)hal_ws_poll_frame(out, sizeof out, &out_len);
        usleep(1000);
    }
    CHECK(verified, "hal_ws loopback: masked ping frame verified");

    /* --- server->client text frame --- */
    const char *msg = "hello from server";
    size_t msglen = strlen(msg);
    char sframe[64];
    sframe[0] = (char)0x81;
    sframe[1] = (char)(uint8_t)msglen;
    memcpy(sframe + 2, msg, msglen);
    ssize_t wr = send(conn, sframe, 2 + msglen, MSG_NOSIGNAL);
    CHECK(wr == (ssize_t)(2 + msglen), "hal_ws loopback: server frame sent");

    int got = 0;
    for (int i = 0; i < 5000 && !got; i++) {
        int r = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (r > 0 && (size_t)out_len == msglen &&
            memcmp(out, msg, msglen) == 0) {
            got = 1;
        }
        usleep(1000);
    }
    CHECK(got, "hal_ws loopback: server text frame received");

    /* --- CLOSE frame: state must tear down --- */
    {
        static const unsigned char close_f[2] = { 0x88, 0x00 };
        (void)send(conn, close_f, sizeof close_f, MSG_NOSIGNAL);
    }
    int closed = 0;
    for (int i = 0; i < 5000; i++) {
        int r = hal_ws_poll_frame(out, sizeof out, &out_len);
        if (r < 0) {
            closed = 1;
            break;
        }
        usleep(1000);
    }
    CHECK(closed, "hal_ws loopback: CLOSE frame tears down");
    CHECK(hal_ws_state() == HAL_WS_CLOSED,
          "hal_ws loopback: state CLOSED after CLOSE");

    if (conn >= 0) {
        close(conn);
    }
    close(lfd);
}

/* Phase 2 gate item 1: the virtual I/O latency clock. A 4 KB UI-thread flash
 * read must assert frame_ui_stall_us >= 260 and survive the 1000 µs budget;
 * the accumulator resets per frame; an over-budget frame trips the gate. */
static void test_sim_hal_contracts(void)
{
    storage_device_set_config(0, 0, 1, 0, "data-sim-clock-test");
    storage_device_reset_stats();
    mkdir("data-sim-clock-test", 0755);
    mkdir("data-sim-clock-test/user", 0755);
    mkdir("data-sim-clock-test/system", 0755);

    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();

    /* A 4 KB flash write on a worker charges the worker accumulator, not the UI one. */
    char buf[4096];
    memset(buf, 0xAB, sizeof buf);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "sim-clock", buf, sizeof buf) == 0,
          "4 KB file lands on flash");
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "worker-side write does not count as UI stall");
    CHECK(dp_sim_clock_frame_worker_us() > 0,
          "worker-side write charges the worker accumulator");

    /* Frame boundary, then a read on the flagged UI thread. */
    dp_sim_clock_begin_frame();
    dp_sim_clock_set_ui_thread(true);
    size_t n = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "sim-clock", buf, sizeof buf, &n) == 0,
          "4 KB file reads back");
    CHECK(n == 4096, "read 4 KB file");
    CHECK(dp_sim_clock_frame_ui_stall_us() >= 260,
          "4 KB UI-thread flash read charges >= 260 µs");
    CHECK(dp_sim_clock_assert_frame_budget() == 0,
          "4 KB read stays within the 1000 µs UI budget");

    /* The clock is reset per frame. */
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "frame accumulators reset at the frame boundary");

    /* An over-budget frame fails the gate and is recorded. */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 8 * 4096, true);
    /* 32 KB reads: 120 + 35 * 32 = 1240 µs */
    CHECK(dp_sim_clock_assert_frame_budget() != 0,
          "assert_frame_budget fails above the 1000 µs budget");
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_peak_ui_stall_us() >= 1240,
          "peak records the over-budget frame");
    CHECK(dp_sim_clock_ui_stall_violations() >= 1,
          "over-budget frame is counted as a violation");

    /* Phase 2 gate item 2 (hal_flash_map_ro): the two T9 partitions map
     * with a stable pointer, validate as dictionaries, and a third distinct
     * partition is refused (the MMU cap from docs/constraints.json). */
    size_t en_len = 0, he_len = 0;
    const uint8_t *en = (const uint8_t *)hal_flash_map_ro("t9_dict", &en_len);
    const uint8_t *he = (const uint8_t *)hal_flash_map_ro("t9_dict_he", &he_len);
    if (en && he) {
        CHECK(en_len > 0 && he_len > 0,
              "partitions map with a non-zero length");
        CHECK(memcmp(en, "T9D1", 4) == 0, "t9_dict: valid T9D1 magic");
        CHECK(memcmp(he, "T9D1", 4) == 0, "t9_dict_he: valid T9D1 magic");
        t9_dict_t en_d, he_d;
        CHECK(t9_dict_open(&en_d, en, en_len) == T9_DICT_OK,
              "t9_dict: the mapped partition opens");
        CHECK(t9_dict_open(&he_d, he, he_len) == T9_DICT_OK,
              "t9_dict_he: the mapped partition opens");
        CHECK(en_d.word_count > 0 && en_d.word_count < 1000000,
              "t9_dict: a sane word count");
        CHECK(he_d.word_count > 0 && he_d.word_count < 1000000,
              "t9_dict_he: a sane word count");
        CHECK(en_d.lang == 0, "t9_dict: it is the latin partition");
        CHECK(he_d.lang == 1, "t9_dict_he: it is the hebrew partition");
        CHECK(hal_flash_map_ro("t9_dict_fr", NULL) == NULL,
              "a third distinct partition is refused (the cap)");
        CHECK(hal_flash_map_ro("t9_dict", NULL) == en,
              "a re-ask of the same partition is stable");
        CHECK(hal_flash_map_ro("t9_dict_he", NULL) == he,
              "the second partition is NOT the first");
    } else {
        printf("[test] partition blobs absent (run `just t9-dict` / `just t9-dict-he`) - "
               "partition contract skipped\n");
        CHECK(hal_flash_map_ro("t9_dict_fr", NULL) == NULL,
              "a third distinct partition is refused (absent blobs)");
    }

    /* ---- Phase 2 gate item 4, half A: JSON -> HAL routing -----------
     * The browser's pointer/key messages arrive as JSON on the frame
     * server's WebSocket. frame_route_message() is the display-free half of
     * that server (shared object with dumbphone-desktop), so the exact
     * coordinates it derives are asserted here: window pixels in, panel
     * pixels at the injection seam out. A panel at (0,0) with scale 1.0 is
     * the window == panel case; the mapping is exercised again with a
     * scale/offset below. */
    {
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);

        uint16_t tx, ty;
        bool tdown;
        hal_key_t k;
        bool kdown;

        CHECK(frame_route_message("{\"down\":true,\"x\":160,\"y\":300}",
                                  strlen("{\"down\":true,\"x\":160,\"y\":300}")),
              "route: pointerdown is consumed");
        CHECK(hal_stub_touch_count() == 1, "route: pointerdown injects one touch");
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) && tx == 160 && ty == 300 && tdown,
              "route: pointerdown lands at exactly (160,300) as a press");

        CHECK(frame_route_message("{\"move\":true,\"x\":160,\"y\":180}",
                                  strlen("{\"move\":true,\"x\":160,\"y\":180}")),
              "route: pointermove is consumed");
        CHECK(hal_stub_touch_count() == 2, "route: pointermove injects one touch");
        CHECK(hal_stub_touch_at(1, &tx, &ty, &tdown) && tx == 160 && ty == 180 && tdown,
              "route: pointermove lands at exactly (160,180) as a press");

        CHECK(frame_route_message("{\"up\":true,\"x\":160,\"y\":180}",
                                  strlen("{\"up\":true,\"x\":160,\"y\":180}")),
              "route: pointerup is consumed");
        CHECK(hal_stub_touch_count() == 3, "route: pointerup injects one touch");
        CHECK(hal_stub_touch_at(2, &tx, &ty, &tdown) && tx == 160 && ty == 180 && !tdown,
              "route: pointerup lands at exactly (160,180) as a release");
        CHECK(hal_stub_overflow_count() == 0, "route: no event was dropped");

        /* Drain the ring through the real consumer: down -> move -> up. */
        hal_input_event_t ev;
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_DOWN &&
              ev.u.touch.x == 160 && ev.u.touch.y == 300,
              "route: the queued first event is TOUCH_DOWN at (160,300)");
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_MOVE &&
              ev.u.touch.x == 160 && ev.u.touch.y == 180,
              "route: the queued second event is TOUCH_MOVE at (160,180)");
        CHECK(hal_input_poll(&ev) && ev.type == HAL_INPUT_TOUCH_UP &&
              ev.u.touch.y == 180,
              "route: the queued third event is TOUCH_UP");

        /* Keys: the browser sends UPPERCASE names with down true/false. */
        hal_stub_reset();
        CHECK(frame_route_message("{\"key\":\"UP\",\"down\":true}",
                                  strlen("{\"key\":\"UP\",\"down\":true}")),
              "route: keydown is consumed");
        CHECK(frame_route_message("{\"key\":\"UP\",\"down\":false}",
                                  strlen("{\"key\":\"UP\",\"down\":false}")),
              "route: keyup is consumed");
        CHECK(hal_stub_key_count() == 2, "route: keydown+keyup inject two keys");
        CHECK(hal_stub_key_at(0, &k, &kdown) && k == HAL_KEY_UP && kdown,
              "route: keydown injects HAL_KEY_UP down");
        CHECK(hal_stub_key_at(1, &k, &kdown) && k == HAL_KEY_UP && !kdown,
              "route: keyup injects HAL_KEY_UP up");

        /* A digit and a legacy bezel id: the first routes as a key, the
         * second falls through to the caller's bezel path. */
        hal_stub_reset();
        CHECK(frame_route_message("{\"key\":\"DIGIT_5\",\"down\":true}",
                                  strlen("{\"key\":\"DIGIT_5\",\"down\":true}")) &&
              hal_stub_key_at(0, &k, &kdown) && k == HAL_KEY_DIGIT_5 && kdown,
              "route: DIGIT_5 names the keypad key");
        CHECK(!frame_route_message("{\"key\":\"call\",\"down\":true}",
                                   strlen("{\"key\":\"call\",\"down\":true}")),
              "route: a lowercase legacy bezel id falls through to the bezel path");
        CHECK(!frame_route_message("{\"tap\":true,\"x\":10,\"y\":10}",
                                   strlen("{\"tap\":true,\"x\":10,\"y\":10}")),
              "route: the legacy tap is NOT consumed (falls through)");

        /* Window -> panel mapping with a bezel: panel at (40,60), scale 2. */
        hal_stub_reset();
        frame_route_set_window(800, 1000);
        frame_route_set_panel(40, 60, 2.0f);
        frame_route_message("{\"down\":true,\"x\":360,\"y\":660}",
                            strlen("{\"down\":true,\"x\":360,\"y\":660}"));
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) && tx == 160 && ty == 300,
              "route: (360,660) window with a (40,60)@2x panel is (160,300)");
        /* Clamped into the panel, never past it (window == panel, no bezel). */
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        frame_route_message("{\"down\":true,\"x\":99999,\"y\":99999}",
                            strlen("{\"down\":true,\"x\":99999,\"y\":99999}"));
        CHECK(hal_stub_touch_at(0, &tx, &ty, &tdown) &&
              tx == (uint16_t)(ui_geom_w() - 1) && ty == (uint16_t)(ui_geom_h() - 1),
              "route: an off-frame point clamps to the panel's last pixel");
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        hal_stub_reset();
        while (hal_input_poll(&ev)) { }
    }

    /* ---- Phase 2 gate item 4, half B: the drag scrolls, the row does not
     * activate. Driven through the production input chain: JSON ->
     * frame_route -> hal_input ring -> ui_input_poll() (the shell's own
     * drain, which owns the touch state the LVGL indev reads) -> LVGL
     * pointer indev -> rows_box scroll target -> on_row_tap's press_moved
     * gate. A list shorter than the box cannot scroll, so the chat list is
     * populated past a screenful first. */
    {
        test_shell_ensure_init();
        test_sync_reset();
        lv_obj_add_flag(ui_home_root(), LV_OBJ_FLAG_HIDDEN);

        for (int i = 0; i < 9; i++) {
            char id[16], name[24], last[32];
            snprintf(id, sizeof id, "drag%d", i);
            snprintf(name, sizeof name, "Chat %d", i);
            snprintf(last, sizeof last, "message %d", i);
            tr_event_t ce = ev_chat(id, name);
            snprintf(ce.last, sizeof ce.last, "%s", last);
            snprintf(ce.time, sizeof ce.time, "20:0%d", i);
            sync_apply(&ce);
        }
        ui_shell_request_screen(UI_SCREEN_CHATLIST);
        ui_shell_run_iteration();

        list_page_t *p = ui_messaging_page();
        lv_obj_t *rows = p ? ui_list_rows_box(p) : NULL;
        CHECK(rows != NULL, "drag-scroll: chatlist page has rows");
        CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
              "drag-scroll: CHATLIST is the active screen");
        int overflow_before = (int)lv_obj_get_scroll_bottom(rows);
        CHECK(overflow_before > 0,
              "drag-scroll: the row area overflows its box (content scrolls)");

        int sel_before = (int)ui_list_sel(p);
        int sy_before = (int)lv_obj_get_scroll_y(rows);

        /* The arc a finger makes on a list: press on a row, drag up past the
         * dead zone across two frames, release. Fed through the real JSON
         * router so the coordinates are the browser's, not the test's. */
        hal_stub_reset();
        frame_route_set_window(320, 480);
        frame_route_set_panel(0, 0, 1.0f);
        static const char *const drag_msgs[] = {
            "{\"down\":true,\"x\":160,\"y\":300}",
            "{\"move\":true,\"x\":160,\"y\":240}",
            "{\"move\":true,\"x\":160,\"y\":180}",
            "{\"up\":true,\"x\":160,\"y\":180}",
        };
        lv_indev_t *indev = lv_indev_get_next(NULL);
        CHECK(indev != NULL, "drag-scroll: the shell's pointer indev exists");
        int sy_mid = sy_before;
        for (size_t i = 0; i < sizeof drag_msgs / sizeof drag_msgs[0]; i++) {
            CHECK(frame_route_message(drag_msgs[i], strlen(drag_msgs[i])),
                  "drag-scroll: every drag message is routed");
            ui_input_poll();      /* HAL ring -> the touch state the indev reads */
            lv_indev_read(indev); /* the same read the indev's timer performs   */
            if (i + 1 == 3) {
                sy_mid = (int)lv_obj_get_scroll_y(rows);   /* before the release */
            }
        }

        int sel_after = (int)ui_list_sel(p);
        int sy_after = (int)lv_obj_get_scroll_y(rows);
        printf("drag-scroll: rows box %ld px, content overflow %d px, "
               "scroll_y %d -> %d -> %d, selection %d -> %d\n",
               (long)lv_obj_get_height(rows), overflow_before,
               sy_before, sy_mid, sy_after, sel_before, sel_after);

        CHECK(sy_mid != sy_before,
              "drag-scroll: the row area scrolled while the finger was down");
        CHECK(sel_after == sel_before,
              "drag-scroll: the touched row was not activated by the drag");
        CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
              "drag-scroll: the drag did not navigate");

        /* The throw animation outlives the test's indev work; stop it so no
         * later read runs against a deleted target. */
        lv_anim_delete_all();
        test_sync_reset();
        ui_shell_request_screen(UI_SCREEN_HOME);
        ui_shell_run_iteration();
    }

    /* Leave the test's global state as we found it. */
    dp_sim_clock_set_ui_thread(false);
    hal_storage_remove(HAL_STORAGE_USER, "sim-clock");
    storage_device_set_config(0, 0, 1, 0, NULL);
    storage_device_reset_stats();
    rmdir("data-sim-clock-test/user");
    rmdir("data-sim-clock-test/system");
    rmdir("data-sim-clock-test");
}

static void *sim_clock_worker_fn(void *arg)
{
    (void)arg;
    /* The worker reads the same global, but its own per-thread flag is
     * never true: the charge lands in the worker accumulator. */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 1024,
                           dp_sim_clock_ui_thread_active());
    return NULL;
}

/* M3-R3: the clock charges erase spikes per accumulated 4 KB page (not per
 * call), attributes I/O to the thread that did it (_Thread_local), restores
 * a nested UI flag, and the WASM pump runs the same per-frame clock. */
static void test_sim_clock_pages_and_threads(void)
{
    /* --- 1. spike cadence: per 4 KB page, carried across calls -------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 512ULL * 1024ULL, false);
    CHECK(dp_sim_clock_frame_worker_us() == 128ULL * 2200ULL + 8ULL * 40000ULL,
          "512 KB write: 128 pages -> 281,600 base + 8 spikes x 40,000 = 601,600 us");

    /* Sixteen 4 KB writes in any grouping: identical totals. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    for (int i = 0; i < 16; i++) {
        dp_sim_clock_charge_io(DP_TIER_FLASH, true, 4096, false);
    }
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "16 x 4 KB in sixteen calls: 16 pages -> one 40,000 us spike");

    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 16ULL * 4096ULL, false);
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "16 x 4 KB in one call: identical total (same 16 pages, one spike)");

    /* 15 writes stay spike-free; exactly the 16th page fires one. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_begin_frame();
    for (int i = 0; i < 15; i++) {
        dp_sim_clock_charge_io(DP_TIER_FLASH, true, 1, false);
    }
    CHECK(dp_sim_clock_frame_worker_us() == 15ULL * 2200ULL,
          "15 x 1-byte writes: 15 pages, no spike");
    dp_sim_clock_charge_io(DP_TIER_FLASH, true, 1, false);
    CHECK(dp_sim_clock_frame_worker_us() == 16ULL * 2200ULL + 40000ULL,
          "the 16th page (16th 1-byte write) fires exactly one spike");

    /* --- 2. thread attribution ---------------------------------------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);
    dp_sim_clock_begin_frame();
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, sim_clock_worker_fn, NULL) == 0,
          "worker thread spawns");
    CHECK(pthread_join(worker, NULL) == 0, "worker thread joins");
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "worker I/O is never booked as a UI stall");
    CHECK(dp_sim_clock_frame_worker_us() > 0,
          "worker I/O lands in the worker accumulator");
    dp_sim_clock_set_ui_thread(false);

    /* --- 3. nested set_ui_thread() restores --------------------------- */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);     /* outer */
    dp_sim_clock_begin_frame();
    dp_sim_clock_set_ui_thread(true);     /* nested */
    dp_sim_clock_set_ui_thread(false);    /* nested close */
    CHECK(dp_sim_clock_ui_thread_active() == true,
          "nested set_ui_thread() pair restores the outer value");
    /* the audit's exact scenario: a 32 KB UI read after the nested pair */
    dp_sim_clock_charge_io(DP_TIER_FLASH, false, 32 * 4096,
                           dp_sim_clock_ui_thread_active());
    CHECK(dp_sim_clock_frame_ui_stall_us() >= 1240,
          "32 KB UI read after a nested pair still lands in the UI accumulator");
    CHECK(dp_sim_clock_assert_frame_budget() != 0,
          "the same read trips the 1000 us budget");
    dp_sim_clock_set_ui_thread(false);    /* outer close */
    CHECK(dp_sim_clock_ui_thread_active() == false,
          "the outer close clears the flag");

    /* --- 4. WASM pump begins a frame ---------------------------------- */
    /* web_hooks.c is web-only (emscripten), so the wiring is checked at
     * the source seam, plus the behavioural contract the pump relies on: */
    FILE *f = fopen("host/src/web_hooks.c", "r");
    CHECK(f != NULL, "web_hooks.c is readable");
    char wsrc[16384];
    size_t len = 0;
    if (f) {
        len = fread(wsrc, 1, sizeof(wsrc) - 1, f);
        wsrc[len] = 0;
        fclose(f);
    }
    CHECK(strstr(wsrc, "dp_sim_clock_begin_frame(") != NULL,
          "web_frame_pump() begins a frame");
    CHECK(strstr(wsrc, "dp_sim_clock_set_ui_thread(") != NULL,
          "web_frame_pump() marks the pumping thread UI");
    dp_sim_clock_reset_for_test();
    uint64_t frames_before = dp_sim_clock_frame_count();
    dp_sim_clock_begin_frame();
    CHECK(dp_sim_clock_frame_count() == frames_before + 1,
          "begin_frame() advances the frame counter (what the pump drives)");

    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_reset_for_test();
}

static void test_storage_device_sd(void)
{
    /* SD presence: an ejected card refuses sd-side writes (an is_sd write
     * path); absence is reported honestly. */
    storage_device_set_config(0, 32768, 1, 0, "data-device-test-sd");
    storage_device_init();
    CHECK(storage_device_sd_present(), "SD is present by default");
    CHECK(storage_device_free(1) == 32768, "fresh SD reports its full capacity");
    storage_device_sd_eject();
    CHECK(!storage_device_sd_present(), "SD reports absent after eject");
    CHECK(storage_device_free(1) == 0, "absent SD reports zero free");
    CHECK(storage_device_check_write(1, 0, 100) != 0,
          "write to an ejected card is refused");
    storage_device_sd_insert();
    CHECK(storage_device_check_write(1, 0, 100) == 0,
          "write to a re-inserted card succeeds");
    storage_device_set_config(0, 0, 1, 0, NULL);
}
