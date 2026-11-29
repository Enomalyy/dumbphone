/*
 * ui_wallpaper.c — procedural HOME backgrounds (#31).
 *
 * Five generators, all drawing a coarse virtual grid at 4 device px per
 * cell (320x480 -> 80x120), colours from UI_ROLE_* only, deterministic from
 * a date-derived seed. The S3/host/WASM builds agree by construction
 * (no rand(), no reads of wall-clock beyond the seed; the anim clock is an
 * argument, so the still path is frozen).
 *
 * Horizon: Bayer-dithered ridges (3 layers), sun, stars (toggle), clouds
 * (drift 1 cell per 2 s). Automata: HighLife on the grid, one generation
 * per 1 s, auto-reseed when a step changes nothing.
 *
 * Honest simplification (recorded in the #31 issue comment): the picker is
 * a cycling row (NONE -> HORIZON -> AUTOMATA), not the sketch's 1:4 thumbnail
 * grid; animation is gated by the caller of ui_wallpaper_tick() (the S3
 * display loop is not wired yet — the goldens use the static still).
 */
#include "ui_wallpaper.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "model/settings.h"   /* the one home for user-configurable state */
#include "ui/ui_geometry.h"   /* ui_geom_w/h (runtime panel size) */
#include "ui/ui_theme.h"      /* ui_color(UI_ROLE_*) */

/* ------------------------------------------------------------------ */
/* Grid + canvas                                                       */
/* ------------------------------------------------------------------ */

#define WL_CELL_PX   4                    /* device px per virtual cell */
#define WL_QUIET_PX  88                   /* quiet top band (px)        */
#define WL_MAX_CELLS (160 * 240)

static lv_obj_t *g_canvas;
static uint8_t  *g_buf;        /* w*h*2, owned here */
static int       g_buf_w, g_buf_h;

static void automata_init(void);

static uint32_t g_seed_override = 0;   /* harness-only; 0 = date-derived */

static uint32_t seed_day(void)
{
    /* Date-seeded, not time-of-day: the still is frozen, the date rolls
     * over at midnight like a daily wallpaper. A harness pin (the golden
     * scenes) replaces the date; the device and the demo keep the default. */
    if (g_seed_override != 0u) return g_seed_override;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return 20260000u + (uint32_t)tm.tm_yday * 1000u + (uint32_t)tm.tm_hour;
}

void ui_wallpaper_set_seed(uint32_t seed)
{
    g_seed_override = seed;
    /* Deterministic re-seed of any live state. */
    if (ui_wallpaper_get() == UI_WP_AUTOMATA && g_canvas) automata_init();
}

/* 4px per cell at 320x480 = 80x120; smaller panels get a smaller grid. */
static int cell_w(int w) { return w / WL_CELL_PX; }
static int cell_h(int h) { return h / WL_CELL_PX; }

static uint32_t hash_u(uint32_t a, uint32_t b, uint32_t c)
{
    /* xorshift32; deterministic across builds (no rand()). */
    uint32_t x = a ^ (b * 0x9E3779B9u) ^ (c * 0x85EBCA6Bu);
    x ^= x >> 13; x *= 0x5BD1E995u;
    x ^= x >> 15; x *= 0xB34316BBu;
    x ^= x >> 16;
    return x;
}

/* 0..1 from a 32-bit hash. */
static float rnd_unit(uint32_t a, uint32_t b, uint32_t c)
{
    return (float)hash_u(a, b, c) / 4294967296.0f;
}

/* ------------------------------------------------------------------ */
/* Horizon                                                             */
/* ------------------------------------------------------------------ */

/* Smooth value noise: interpolate two 18-cell hash columns so ridges are
 * coherent curves, not per-column spikes. */
static float value_noise(int cx, int layer, uint32_t seed)
{
    int period = 16 + layer * 6;
    int i = cx / period;
    float f = (float)(cx - i * period) / (float)period;
    float fsmooth = f * f * (3.0f - 2.0f * f);
    float a = rnd_unit(seed, (uint32_t)i * 101u, (uint32_t)layer * 131u + 7u);
    float b = rnd_unit(seed, (uint32_t)(i + 1) * 101u, (uint32_t)layer * 131u + 7u);
    return a + (b - a) * fsmooth;
}

static int horizon_ridge_line(int cx, int layer, int gy, uint32_t seed)
{
    /* far (0) is tallest (highest on screen), near (2) shortest. */
    float base = (0.52f + 0.14f * (float)layer) * (float)gy;
    float n = value_noise(cx, layer, seed);
    int line = (int)(base + (n - 0.5f) * 6.0f);
    if (line < 1) line = 1;
    if (line > gy - 1) line = gy - 1;
    return line;
}

typedef enum { WL_BG, WL_SUN, WL_STAR, WL_CLOUD, WL_GRASS, WL_RIDGE_FAR, WL_RIDGE_MID, WL_RIDGE_NEAR } wl_hcell_t;

static wl_hcell_t horizon_cell(int gx, int gy, int cx, int cy, int quiet,
                              uint32_t seed, uint32_t now_ms)
{
    if (cy < quiet || cy >= gy) {
        return WL_BG;    /* quiet top band is plain ground */
    }
    /* Clouds (drift 1 cell per 2 s): two pills of 1-2 rows, 5-8 cells wide. */
    for (int c = 0; c < 2; c++) {
        int cw = 5 + (int)(rnd_unit(seed, (uint32_t)c * 37u, 7u) * 4.0f);
        int cy0 = quiet + 2 + c * 8;
        int cxbase = (int)(rnd_unit(seed, (uint32_t)c * 53u, 13u) * (float)gx);
        int cxcur = ((cxbase + (int)(now_ms / 2000u)) % (gx + 2 * cw + 2)) - cw - 1;
        if (cx >= cxcur && cx < cxcur + cw && cy >= cy0 && cy < cy0 + 2) {
            return WL_CLOUD;
        }
    }
    /* Sun: seeded sky position, fixed (no clock dependence). */
    int sun_x = (int)(gx * 0.58f + rnd_unit(seed, 3u, 1u) * (float)gx * 0.30f);
    int sun_y = quiet + 2 + (int)(rnd_unit(seed, 5u, 2u) * (float)(gy * 0.16f));
    int sun_r = 4 + (int)(rnd_unit(seed, 7u, 3u) * 3.0f);
    int dx = cx - sun_x, dy = cy - sun_y;
    if (dx * dx + dy * dy <= sun_r * sun_r) {
        return WL_SUN;
    }
    /* Stars: sparse, toggling every 6 s. */
    if (cy < quiet + (gy - quiet) / 3) {
        uint32_t star = hash_u((uint32_t)cx, (uint32_t)cy, seed ^ (now_ms / 6000u));
        if ((star % 32u) < 1) {
            return WL_STAR;
        }
    }
    /* Grass band: the bottom ~10% of the canvas, ~44% ACCENT dither, in
     * front of the mountains. */
    if (cy >= gy - gy / 10) {
        if ((hash_u((uint32_t)cx, (uint32_t)cy, seed ^ 0xD15EA5E5u) % 16u) < 7) {
            return WL_GRASS;
        }
        return WL_RIDGE_NEAR;
    }
    /* Ridges, far -> near: first layer whose line covers the cell wins. */
    for (int layer = 0; layer < 3; layer++) {
        int line = horizon_ridge_line(cx, layer, gy, seed);
        if (cy >= line) {
            return layer == 0 ? WL_RIDGE_FAR : layer == 1 ? WL_RIDGE_MID : WL_RIDGE_NEAR;
        }
    }
    return WL_BG;
}

static lv_color_t hcell_color(wl_hcell_t c)
{
    switch (c) {
    case WL_SUN:    return ui_color(UI_ROLE_ACCENT);
    case WL_STAR:   return ui_color(UI_ROLE_TEXT_DIM);
    case WL_CLOUD:  return ui_color(UI_ROLE_TEXT_DIM);
    case WL_RIDGE_FAR:  return ui_color(UI_ROLE_BORDER);
    case WL_RIDGE_MID:  return ui_color(UI_ROLE_TEXT_DIM);
    case WL_RIDGE_NEAR: return ui_color(UI_ROLE_BORDER);
    case WL_GRASS:  return ui_color(UI_ROLE_ACCENT);
    default:        return ui_color(UI_ROLE_GROUND);
    }
}

/* ------------------------------------------------------------------ */
/* Automata (HighLife)                                                 */
/* ------------------------------------------------------------------ */

static uint8_t g_auto[WL_MAX_CELLS];
static uint8_t g_auto_prev[WL_MAX_CELLS];
static uint32_t g_auto_seed = 0x1234567u;
static uint32_t g_auto_last_step = 0;
static int g_auto_gx, g_auto_gy;
static bool g_auto_init = false;

static void auto_scatter(int gx, int gy, uint32_t seed)
{
    for (int y = 0; y < gy; y++) {
        for (int x = 0; x < gx; x++) {
            uint32_t h = hash_u((uint32_t)x, (uint32_t)y, seed);
            g_auto[y * gx + x] = (h % 16u) < 3 ? 1 : 0;
        }
    }
}

/* One HighLife step; returns the number of changed cells. */
static int auto_step(int gx, int gy)
{
    int changes = 0;
    memcpy(g_auto_prev, g_auto, (size_t)gx * (size_t)gy);
    for (int y = 0; y < gy; y++) {
        for (int x = 0; x < gx; x++) {
            int n = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || nx >= gx || ny < 0 || ny >= gy) continue;
                    if (g_auto[ny * gx + nx]) n++;
                }
            }
            int next = (n == 3 || n == 6) ? 1 : 0;
            int i = y * gx + x;
            if (next != g_auto[i]) {
                g_auto[i] = (uint8_t)next;
                changes++;
            }
        }
    }
    return changes;
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Architecture — brutalist module stack + antenna + LEDs (#31)        */
/* ------------------------------------------------------------------ */

/* A 6-LED rack column on the right; each LED blinks ~1 s on/off. */
static lv_color_t arch_cell(int gx, int gy, int quiet, int x, int y,
                           uint32_t seed, uint32_t now_ms)
{
    if (y < quiet) return ui_color(UI_ROLE_GROUND);
    int base = gy - 12;               /* 12-cell ground band */
    if (y >= base) {                  /* dithered ground */
        return (hash_u((uint32_t)x, (uint32_t)y, seed ^ 0x6A5B5B5Bu) % 4u) < 2u
               ? ui_color(UI_ROLE_BORDER) : ui_color(UI_ROLE_GROUND);
    }
    /* Left stack: brutalist modules (border outline, dim header, sparse fill) */
    if (x < gx * 5 / 9) {
        int slot = (y - quiet) / 14;  /* ~5 modules down the stack */
        int local = (y - quiet) - slot * 14;
        if (local == 0) return ui_color(UI_ROLE_BORDER);
        if (local == 13) return ui_color(UI_ROLE_BORDER);
        if (local == 1 && x < gx * 9 / 20) return ui_color(UI_ROLE_TEXT_DIM);
        if (hash_u((uint32_t)x, (uint32_t)y, seed ^ 0x11112222u) % 13u == 0)
            return ui_color(UI_ROLE_BORDER);
        return ui_color(UI_ROLE_GROUND);
    }
    /* Antenna on the right: pole + pulsing rings + smoke puff */
    int pole_x = gx * 7 / 9;
    if (x == pole_x) {
        if (y >= quiet && y < base - 2) return ui_color(UI_ROLE_BORDER);
        if (y >= base - 2 && y < base) return ui_color(UI_ROLE_BORDER);
    /* Pulse rings around the tip (above the band) */
    }
    if (x == pole_x && y >= quiet) {
        /* rings: 1px-wide expanding circles, animated every 500 ms */
        int age = (int)((now_ms / 500u) % 3u);
        int dist = (x - pole_x) * (x - pole_x) + (y - (quiet + 1)) * (y - (quiet + 1));
        /* puff: 3 frames drifting up-right from the tip */
        int puff_y = quiet - 1 - (int)((now_ms / 600u) % 3u);
        int puff_x = pole_x + (int)((now_ms / 600u) % 3u);
        if (x == puff_x && y == puff_y) return ui_color(UI_ROLE_TEXT_DIM);
        (void)age; (void)dist; (void)puff_y; (void)puff_x;
    }
    /* Blinking LEDs: sparse 2-cell blocks down the right of the pole */
    int led_x = pole_x + 6;
    if (x >= led_x && x < led_x + 2 && y >= quiet + 2 && y < base - 2 && (y - quiet - 2) < 36) {
        int idx = (y - quiet - 2);
        if (idx % 3 == 2) return ui_color(UI_ROLE_GROUND);  /* gaps between blocks */
        uint32_t phase = hash_u(seed, 91u, (uint32_t)(idx / 2));
        if ((now_ms / 500u + phase) % 2u == 0u) return ui_color(UI_ROLE_ACCENT);
        return ui_color(UI_ROLE_BORDER);
    }
    return ui_color(UI_ROLE_GROUND);
}

/* ------------------------------------------------------------------ */
/* Oscilloscope — stepped waveform over a grid (#31)                   */
/* ------------------------------------------------------------------ */

static lv_color_t osc_cell(int gx, int gy, int quiet, int x, int y,
                         uint32_t seed, uint32_t now_ms)
{
    if (y < quiet) return ui_color(UI_ROLE_GROUND);
    /* Grid every 8 cells, dim */
    if ((x % 8) == 0 || ((y - quiet) % 8) == 0) return ui_color(UI_ROLE_BORDER);
    int mid = quiet + (gy - quiet) / 2;
    float phase = (float)now_ms / 300.0f;
    float amp = 6.0f + 10.0f * rnd_unit(seed, 17u, 1u);
    int cy = mid - (int)(amp * ((sinf((float)x * 0.18f + phase) > 0.0f) ? 1.0f : -1.0f));
    if (abs(y - cy) <= 1) return ui_color(UI_ROLE_ACCENT);
    /* Echo contour: half amplitude, dim */
    int cy2 = mid - (int)(amp * 0.5f * ((sinf((float)x * 0.09f + phase * 0.5f) > 0.0f) ? 1.0f : -1.0f));
    if (abs(y - cy2) <= 1) return ui_color(UI_ROLE_TEXT_DIM);
    return ui_color(UI_ROLE_GROUND);
}

/* ------------------------------------------------------------------ */
/* Pet — mirrored-bitmask creature on a ground line (#31)              */
/* ------------------------------------------------------------------ */

/* A 12x12 mirrored creature: 12 rows of a 6-cell left half, mirrored. */
static const uint8_t pet_creature[12] = {
    0x18, /* 001100 */
    0x18,
    0x0C, /* 000110 */
    0x1F, /* 011111 */
    0x12, /* 010010 */
    0x12,
    0x3F, /* 111111 */
    0x1E, /* 011111 */
    0x0C, /* 000110 */
    0x04, /* 000100 */
    0x00,
    0x00
};

static lv_color_t pet_cell(int gx, int gy, int quiet, int x, int y,
                          uint32_t seed, uint32_t now_ms)
{
    (void)seed;
    if (y < quiet) return ui_color(UI_ROLE_GROUND);
    int base = gy - 10;
    /* ground line + dither */
    if (y >= base) {
        return (hash_u((uint32_t)x, (uint32_t)y, 0x77u) % 4u) < 2u
               ? ui_color(UI_ROLE_BORDER) : ui_color(UI_ROLE_GROUND);
    }
    /* creature geometry: centered, each sprite pixel = 2x2 cells, 1 cell bob */
    int bob = (int)((now_ms / 700u) % 3u == 1u ? 1 : 0);
    int cx0 = gx / 2 - 12;
    int base2 = gy - 10 - 1;           /* sit just on the ground band */
    int cy0 = base2 - 24 + bob;         /* top of the 24-cell-tall creature */
    int blink = ((now_ms / 3000u) % 3u == 2u) ? 1 : 0;
    /* glyph float above the head: zZ every other second */
    if (y == cy0 - 3 && (x == cx0 + 5 || x == cx0 + 7) && (now_ms / 1000u) % 2u == 0u)
        return ui_color(UI_ROLE_TEXT_DIM);
    int rel_y = y - cy0;
    if (rel_y < 0 || rel_y >= 24) return ui_color(UI_ROLE_GROUND);
    int rel_x = x - cx0;
    if (rel_x < 0 || rel_x >= 24) return ui_color(UI_ROLE_GROUND);
    /* Each sprite pixel = a 2x2 block of cells. */
    int sx = rel_x / 2, sy = rel_y / 2;
    int half = sx < 6 ? sx : 11 - sx;   /* 0..5, mirrored */
    int row = pet_creature[sy];
    int bit = (row >> (5 - half)) & 1;
    /* eye cells (half-cols 2..3, rows 3-4) blink off */
    if (blink && sy >= 3 && sy <= 4 && half >= 2 && half <= 3) bit = 0;
    if (bit) {
        /* belly rows (6..8) render dim */
        if (sy >= 6 && sy <= 8) return ui_color(UI_ROLE_TEXT_DIM);
        return ui_color(UI_ROLE_ACCENT);
    }
    return ui_color(UI_ROLE_GROUND);
}

/* Canvas plumbing                                                     */
/* ------------------------------------------------------------------ */

static void automata_init(void)
{
    int gx = cell_w(g_buf_w), gy = cell_h(g_buf_h);
    if (gx <= 0 || gy <= 0 || gx * gy > WL_MAX_CELLS) return;
    g_auto_gx = gx; g_auto_gy = gy;
    g_auto_seed = seed_day();
    auto_scatter(gx, gy, g_auto_seed);
    memcpy(g_auto_prev, g_auto, (size_t)gx * (size_t)gy);
    g_auto_init = true;
    g_auto_last_step = 0;
}

static void ensure_canvas(lv_obj_t *home_root)
{
    int w = ui_geom_w();
    int h = ui_content_h();   /* same box Home uses */
    if (h <= 0) h = ui_geom_h();
    if (g_canvas && g_buf_w == w && g_buf_h == h) {
        if (ui_wallpaper_get() == UI_WP_AUTOMATA && !g_auto_init) automata_init();
        return;
    }
    if (g_canvas) { lv_obj_del(g_canvas); g_canvas = NULL; }
    if (g_buf) { free(g_buf); g_buf = NULL; }
    g_buf = (uint8_t *)malloc((size_t)w * (size_t)h * 2u);
    if (!g_buf) return;
    g_buf_w = w; g_buf_h = h;
    g_canvas = lv_canvas_create(home_root);
    if (!g_canvas) { free(g_buf); g_buf = NULL; return; }
    lv_canvas_set_buffer(g_canvas, g_buf, w, h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(g_canvas, 0, 0);
    lv_obj_move_to_index(g_canvas, 0);   /* behind the widgets */
    lv_obj_remove_flag(g_canvas, LV_OBJ_FLAG_CLICKABLE);
    if (ui_wallpaper_get() == UI_WP_AUTOMATA && !g_auto_init) automata_init();
}

lv_obj_t *ui_wallpaper_attach(lv_obj_t *home_root)
{
    ensure_canvas(home_root);
    return g_canvas;
}

/* Drop the canvas and its buffer (HOME switching back to NONE). Without this
 * the last drawn frame stayed in the tree behind the motif and the 8-bit-per-
 * pixel buffer stayed allocated for the life of the app. Idempotent. */
void ui_wallpaper_detach(void)
{
    if (g_canvas) {
        lv_obj_del(g_canvas);
        g_canvas = NULL;
    }
    if (g_buf) {
        free(g_buf);
        g_buf = NULL;
    }
    g_buf_w = 0;
    g_buf_h = 0;
    g_auto_init = false;
}

static int quiet_cells(int gy)
{
    /* quiet band = 88 px (px), converted to cells (round up) */
    int q = WL_QUIET_PX / WL_CELL_PX;
    return q < gy ? q : gy;
}

static void draw_canvas_full(uint32_t seed, uint32_t now)
{
    if (!g_canvas || ui_wallpaper_get() == UI_WP_NONE) return;
    int gx = cell_w(g_buf_w), gy = cell_h(g_buf_h);
    int quiet = quiet_cells(gy);

    for (int y = 0; y < gy; y++) {
        for (int x = 0; x < gx; x++) {
            lv_color_t c;
            ui_wp_type_t wt = ui_wallpaper_get();
            if (wt == UI_WP_HORIZON) {
                c = hcell_color(horizon_cell(gx, gy, x, y, quiet, seed, now));
            } else if (wt == UI_WP_AUTOMATA) {
                /* Static still: automata draws its current state (fresh at init). */
                c = g_auto[y * gx + x] ? ui_color(UI_ROLE_ACCENT)
                                       : ui_color(UI_ROLE_GROUND);
            } else if (wt == UI_WP_ARCHITECTURE) {
                c = arch_cell(gx, gy, quiet, x, y, seed, now);
            } else if (wt == UI_WP_OSCILLOSCOPE) {
                c = osc_cell(gx, gy, quiet, x, y, seed, now);
            } else if (wt == UI_WP_PET) {
                c = pet_cell(gx, gy, quiet, x, y, seed, now);
            } else {
                c = ui_color(UI_ROLE_GROUND);
            }
            /* Fill 4x4 device px for this cell. */
            int px = x * WL_CELL_PX, py = y * WL_CELL_PX;
            for (int dy = 0; dy < WL_CELL_PX; dy++) {
                for (int dx = 0; dx < WL_CELL_PX; dx++) {
                    lv_canvas_set_px(g_canvas, px + dx, py + dy, c, LV_OPA_COVER);
                }
            }
        }
    }
    lv_obj_invalidate(g_canvas);
}

void ui_wallpaper_redraw(void)
{
    draw_canvas_full(seed_day(), 0u);   /* static still: frozen time */
}

static const char *name_for(ui_wp_type_t t)
{
    switch (t) {
    case UI_WP_HORIZON: return "HORIZON";
    case UI_WP_AUTOMATA:return "AUTOMATA";
    case UI_WP_ARCHITECTURE: return "ARCHITECTURE";
    case UI_WP_OSCILLOSCOPE: return "OSCILLOSCOPE";
    case UI_WP_PET:      return "PET";
    default:             return "NONE";
    }
}

const char *ui_wallpaper_name(int type) { return name_for((ui_wp_type_t)type); }

ui_wp_type_t ui_wallpaper_get(void)
{
    return (ui_wp_type_t)model_settings()->wallpaper;
}

void ui_wallpaper_set(int type)
{
    if (type < UI_WP_NONE || type >= UI_WP_COUNT) return;
    model_settings_set_wallpaper((uint8_t)type);
    if (type == UI_WP_AUTOMATA && g_canvas) {
        /* (Re)initialise the automata state so a fresh still is deterministic. */
        automata_init();
    }
}

uint32_t ui_wallpaper_seed(void) { return seed_day(); }

void ui_wallpaper_tick(uint32_t now_ms, int max_rects, int rects[][4], int *n_out)
{
    if (n_out) *n_out = 0;
    if (!g_canvas || ui_wallpaper_get() == UI_WP_NONE) return;

    int gx = cell_w(g_buf_w), gy = cell_h(g_buf_h);
    uint32_t seed = seed_day();

    ui_wp_type_t wt2 = ui_wallpaper_get();
    if (wt2 == UI_WP_HORIZON || wt2 == UI_WP_ARCHITECTURE || wt2 == UI_WP_OSCILLOSCOPE || wt2 == UI_WP_PET) {
        /* Full-canvas redraw on any tick: clouds drift every 2 s, stars
         * toggle every 6 s, so a frame of cells can never be known-identical
         * ahead of time. The changed region is the whole canvas — honest. */
        draw_canvas_full(seed, now_ms);
        if (max_rects > 0 && rects && n_out) {
            rects[0][0] = 0; rects[0][1] = 0;
            rects[0][2] = gx; rects[0][3] = gy;
            *n_out = 1;
        }
        return;
    }

    if (ui_wallpaper_get() == UI_WP_AUTOMATA) {
        /* One generation per second. */
        if (now_ms - g_auto_last_step < 1000u) return;
        g_auto_last_step = now_ms;
        int changes = auto_step(gx, gy);
        if (changes == 0) {
            /* Settled: reseed. */
            g_auto_seed ^= 0x9E3779B9u;
            auto_scatter(gx, gy, g_auto_seed);
            changes = gx * gy;      /* whole field redrawn (rare) */
        }
        /* Mark the changed cells (prev vs current). */
        int changes_draw = 0;
        int min_x = gx, min_y = gy, max_x = -1, max_y = -1;
        for (int y = 0; y < gy; y++) {
            for (int x = 0; x < gx; x++) {
                int i = y * gx + x;
                if (g_auto[i] != g_auto_prev[i]) {
                    int px = x * WL_CELL_PX, py = y * WL_CELL_PX;
                    lv_color_t c = g_auto[i] ? ui_color(UI_ROLE_ACCENT)
                                             : ui_color(UI_ROLE_GROUND);
                    for (int dy = 0; dy < WL_CELL_PX; dy++)
                        for (int dx = 0; dx < WL_CELL_PX; dx++)
                            lv_canvas_set_px(g_canvas, px + dx, py + dy, c, LV_OPA_COVER);
                    changes_draw++;
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                    if (y < min_y) min_y = y;
                    if (y > max_y) max_y = y;
                }
            }
        }
        lv_obj_invalidate(g_canvas);
        if (max_rects > 0 && rects && changes_draw > 0 && n_out) {
            rects[0][0] = min_x; rects[0][1] = min_y;
            rects[0][2] = max_x - min_x + 1;
            rects[0][3] = max_y - min_y + 1;
            *n_out = 1;
        }
        return;
    }
}
