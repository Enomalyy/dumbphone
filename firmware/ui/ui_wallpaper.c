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


/* ---------------------------------------------------------------------- */
/* #54 shared integer grid helpers (Q1.15 sine table, grid hash)        */
/* ---------------------------------------------------------------------- */

static uint32_t wl_hash(uint32_t a, uint32_t b)
{
    /* Python _hash(): all uint32, wraps mod 2^32. */
    uint32_t x = (a * 0x9E3779B9u) ^ (b * 0x85EBCA6Bu) ^ 0x27D4EB2Fu;
    x = (x ^ (x >> 16)) * 0x7FEB352Du;
    return (x ^ (x >> 15)) * 0x846CA68Bu ^ (x >> 16);
}

#define WL_SIN_N 256
static uint16_t s_sin[WL_SIN_N];
static bool s_sin_ready = false;

static void wl_sin_init(void)
{
    if (s_sin_ready) return;
    for (int i = 0; i < WL_SIN_N; i++) {
        s_sin[i] = (uint16_t)(int)roundf(sinf(2.0f * M_PI * (double)i / WL_SIN_N) * 32768.0) & 0xFFFF;
    }
    s_sin_ready = true;
}

/* 256-entry Q1.15 sine table lookup (the Python's _sin, identical). */
static double wl_sin(double x)
{
    wl_sin_init();
    double w = fmod(x, 2.0 * M_PI);
    if (w < 0.0) w += 2.0 * M_PI;
    uint32_t idx = (uint32_t)(w * (WL_SIN_N / (2.0 * M_PI))) & 0xFF;
    return (double)s_sin[idx] / 32768.0;
}

static double wl_cos(double x) { return wl_sin(x + M_PI / 2.0); }

/* Python _ramp(): 4-level dither ramp (0..3). */
static int wl_ramp(double v, double b)
{
    if (v <= 0.0) return 0;
    if (v < 1.0) return (v > b) ? 1 : 0;
    if (v < 2.0) return (v - 1.0 > b) ? 2 : 1;
    return (v - 2.0 > b) ? 3 : 2;
}

static const int WL_BAYER[4][4] = {
    {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}
};

/* 32-bit row-major grid hash (Python grid_hash, identical). */
static uint32_t wl_grid_hash(const uint8_t *grid, int w, int h)
{
    uint32_t hash = 2166136261u;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            hash = (hash ^ grid[y * w + x]) * 16777619u;
        }
    }
    return hash;
}

/* ---------------------------------------------------------------------- */
/* ARABIAN NIGHTS — horizon_aurora.py port (#54)                        */
/* ---------------------------------------------------------------------- */

#define AUR_FAR 3
static const double AUR_FAR_P[AUR_FAR][4] = {
    {16.0, 56.0, 0.70, 0.56}, {47.0, 63.0, 0.62, 0.72}, {69.0, 54.0, 0.55, 0.80}
};
#define AUR_MID 3
static const double AUR_MID_P[AUR_MID][4] = {
    {7.0, 74.0, 0.68, 0.50}, {39.0, 66.0, 0.54, 0.60}, {73.0, 71.0, 0.56, 0.72}
};

/* returns (best y, best peak x0, best peak y0) for the best-matching layer. */
static void gen_city(uint8_t *grid, int W, int H, double t);
static void gen_ember(uint8_t *grid, int W, int H, double t);
static void gen_cinders(uint8_t *grid, int W, int H, double t);
static void gen_servershed(uint8_t *grid, int W, int H, double t);
static void gen_battlestation(uint8_t *grid, int W, int H, double t);
static void aur_ridge(double xx, const double peaks[][4], int n, double freq,
                      double (*fn)(double), double *out_y, double *out_x0, double *out_y0)
{
    double best = 999.0;
    double win_x0 = peaks[0][0], win_y0 = peaks[0][1];
    for (int i = 0; i < n; i++) {
        double hy = peaks[i][1] + fabs(xx - peaks[i][0]) * (xx < peaks[i][0] ? peaks[i][2] : peaks[i][3])
                    + fn(xx * freq + peaks[i][0]);
        if (hy < best) { best = hy; win_x0 = peaks[i][0]; win_y0 = peaks[i][1]; }
    }
    *out_y = best; *out_x0 = win_x0; *out_y0 = win_y0;
}

static void gen_aurora(uint8_t *grid, int W, int H, double t)
{
    double sx = (double)W / 80.0, sy = (double)H / 120.0;
    double xx_arr[160], hl[160], lake_y[160], m_y[160], m_x0[160], m_y0[160], f_y[160], f_x0[160], f_y0[160];
    if (W > 160) return;

    for (int x = 0; x < W; x++) {
        double xx = (double)x / sx;
        double tree = 1.6 * fabs(wl_sin(xx * 1.15));
        double hl_l = xx < 27.0 ? (90.0 + pow(xx / 25.0, 1.7) * 16.0 + tree) : 999.0;
        double hl_r = xx > 53.0 ? (89.0 + pow((80.0 - xx) / 24.0, 1.7) * 16.0 + tree) : 999.0;
        xx_arr[x] = xx;
        hl[x] = fmin(hl_l, hl_r);
        lake_y[x] = 100.0 + 0.8 * wl_sin(xx * 0.09);
        aur_ridge(xx, AUR_MID_P, AUR_MID, 0.21, wl_sin, &m_y[x], &m_x0[x], &m_y0[x]);
        aur_ridge(xx, AUR_FAR_P, AUR_FAR, 0.19, wl_cos, &f_y[x], &f_x0[x], &f_y0[x]);
    }

    for (int y = 0; y < H; y++) {
        double yy = (double)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0) {
            for (int x = 0; x < W; x++) row[x] = 0;
            continue;
        }
        const int *b_row = WL_BAYER[y & 3];
        for (int x = 0; x < W; x++) {
            double xx = xx_arr[x];
            double b = (b_row[x & 3] + 0.5) / 16.0;
            if (yy >= hl[x]) {
                row[x] = (yy - hl[x] < 1.1 && b < 0.6) ? 1 : 0;
                continue;
            }
            if (yy >= lake_y[x]) {
                double depth = (yy - lake_y[x]) / 20.0;
                double rip = wl_sin(yy * 1.5 - t * 0.78 + xx * 0.14);
                double v = (1.0 - depth * 0.82) * (0.55 + 0.60 * (0.55 + 0.45 * wl_sin(xx * 0.12 - t * 0.34)) + 0.38 * rip);
                if (fabs(xx - 63.2) < 3.0 && rip > 0.25 && depth < 0.55) v += 1.0;
                row[x] = (uint8_t)wl_ramp(fmin(2.45, fmax(0.0, v)), b);
                continue;
            }
            if (yy >= m_y[x]) {
                double dy = yy - m_y[x];
                double mist = fmax(0.0, (yy - 94.5) * 0.22);
                bool lit = xx >= m_x0[x] + 2.0 * wl_sin((yy - m_y0[x]) * 0.15 + m_x0[x]) + (yy - m_y0[x]) * 0.14;
                double v = lit ? (1.95 - dy * 0.05 - mist) : (0.42 - dy * 0.025);
                row[x] = (dy < 1.1) ? (lit ? 2 : 1) : (uint8_t)wl_ramp(fmax(lit ? 0.08 : 0.0, v), b);
                continue;
            }
            if (yy >= f_y[x]) {
                double dy = yy - f_y[x];
                double mist = fmax(0.0, (yy - (m_y[x] - 5.0)) * 0.24);
                bool lit = xx >= f_x0[x] - (yy - f_y0[x]) * 0.12 + 1.5 * wl_sin((yy - f_y0[x]) * 0.16);
                row[x] = (dy < 1.0) ? (lit ? 2 : 1)
                    : (uint8_t)wl_ramp(fmax(0.0, (lit ? (1.42 - dy * 0.04) : (0.62 - dy * 0.03)) - mist), b);
                continue;
            }
            double d_moon = (xx - 63.2) * (xx - 63.2) + (yy - 25.5) * (yy - 25.5);
            double d_cut = (xx - 65.1) * (xx - 65.1) + (yy - 24.8) * (yy - 24.8);
            if (d_moon <= 17.5 && d_cut > 15.2) {
                row[x] = (d_moon <= 11.5 && d_cut > 18.8) ? 3 : 2;
                continue;
            }
            double val = 0.0;
            double h1 = 15.5 + 5.5 * wl_sin(xx * 0.12 - t * 0.24);
            double dy1 = 49.0 + 5.0 * wl_sin(xx * 0.075 - t * 0.30) + 2.3 * wl_cos(xx * 0.16 + t * 0.20) - yy;
            if (-2.4 < dy1 && dy1 < h1) {
                double ray1 = 0.52 + 0.48 * wl_sin(xx * 0.48 - t * 0.52 + 1.5 * wl_sin(xx * 0.11 + t * 0.22));
                double prof1 = dy1 < 0.0 ? exp(-0.55 * dy1 * dy1) : pow(1.0 - dy1 / h1, 1.4);
                val = (prof1 * (0.48 + 0.52 * ray1) + 0.72 * exp(-pow((dy1 - 0.8) / 1.7, 2.0)) * ray1)
                      * (0.78 + 0.22 * wl_sin(xx * 0.09 - t * 0.36 + 1.0)) * 2.55;
            }
            if (xx < 50.0) {
                double dy2 = 36.5 + 3.5 * wl_sin(xx * 0.11 + t * 0.26 + 2.0) - yy;
                if (-2.0 < dy2 && dy2 < 11.5) {
                    double tap = fmin(1.0, (50.0 - xx) / 13.0) * fmin(1.0, fmax(0.0, (yy - 18.5) / 5.0));
                    double prof2 = dy2 < 0.0 ? exp(-0.7 * dy2 * dy2) : pow(1.0 - dy2 / 11.5, 1.55);
                    val = fmax(val, prof2 * (0.45 + 0.55 * (0.5 + 0.5 * wl_sin(xx * 0.58 + t * 0.42))) * tap * 2.15);
                }
            }
            if (yy < 22.0) val *= fmax(0.0, (yy - 18.0) / 4.0);
            if (d_moon < 38.0) val *= fmax(0.0, (d_moon - 20.0) / 18.0);
            if (val > 0.12) {
                row[x] = (uint8_t)wl_ramp(fmin(2.90, val), b);
                continue;
            }
            int gx_ = (int)xx / 11;
            int gy_ = (int)yy / 9;
            uint32_t sh = wl_hash((uint32_t)(gx_ + 3), (uint32_t)(gy_ + 7));
            if ((sh & 7) < 4 && d_moon > 34.0
                && (int)xx == gx_ * 11 + 2 + (int)((sh >> 4) % 7)
                && (int)yy == gy_ * 9 + 2 + (int)((sh >> 9) % 5)
                && yy >= 19.0) {
                double tw = wl_sin(t * (0.42 + ((sh >> 14) & 7) * 0.04) + (sh & 31));
                row[x] = tw > 0.70 ? 2 : (tw > -0.55 ? 1 : 0);
            } else {
                row[x] = 0;
            }
        }
    }
}

uint32_t ui_wallpaper_grid_hash_type(int type, double t, uint32_t seed)
{
    (void)seed;   /* #54 designs are seed-invariant by design */
    static uint8_t grid[80 * 120];
    if (type == UI_WP_ARABIAN_NIGHTS) {
        gen_aurora(grid, 80, 120, t);
    } else if (type == UI_WP_CITY) {
        gen_city(grid, 80, 120, t);
    } else if (type == UI_WP_EMBER) {
        gen_ember(grid, 80, 120, t);
    } else if (type == UI_WP_CINDERS) {
        gen_cinders(grid, 80, 120, t);
    } else if (type == UI_WP_SERVERSHED) {
        gen_servershed(grid, 80, 120, t);
    } else if (type == UI_WP_BATTLESTATION) {
        gen_battlestation(grid, 80, 120, t);
    } else {
        return 0;
    }
    return wl_grid_hash(grid, 80, 120);
}

uint32_t ui_wallpaper_grid_hash(double t, uint32_t seed)
{
    return ui_wallpaper_grid_hash_type(UI_WP_ARABIAN_NIGHTS, t, seed);
}

/* ---------------------------------------------------------------------- */
/* Canvas plumbing                                                     */
/* ---------------------------------------------------------------------- */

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
    /* Full-grid generation per draw into one shared buffer (only one wallpaper
     * type is active at a time), then per-cell lookup. */
    static uint8_t full_grid[160 * 240];
    bool full_ok = (gx * gy <= 160 * 240);
    ui_wp_type_t wt = ui_wallpaper_get();
    bool full_city = (wt == UI_WP_CITY) && full_ok;
    bool full_ember = (wt == UI_WP_EMBER) && full_ok;
    bool full_cinders = (wt == UI_WP_CINDERS) && full_ok;
    bool full_servershed = (wt == UI_WP_SERVERSHED) && full_ok;
    bool full_battlestation = (wt == UI_WP_BATTLESTATION) && full_ok;
    bool full_aurora = (wt == UI_WP_ARABIAN_NIGHTS) && full_ok;
    if (full_city) {
        gen_city(full_grid, gx, gy, (double)now / 1000.0);
    } else if (full_ember) {
        gen_ember(full_grid, gx, gy, (double)now / 1000.0);
    } else if (full_cinders) {
        gen_cinders(full_grid, gx, gy, (double)now / 1000.0);
    } else if (full_servershed) {
        gen_servershed(full_grid, gx, gy, (double)now / 1000.0);
    } else if (full_battlestation) {
        gen_battlestation(full_grid, gx, gy, (double)now / 1000.0);
    } else if (full_aurora) {
        gen_aurora(full_grid, gx, gy, (double)now / 1000.0);
    }

    for (int y = 0; y < gy; y++) {
        for (int x = 0; x < gx; x++) {
            lv_color_t c;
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
            } else if (wt == UI_WP_CITY || wt == UI_WP_EMBER || wt == UI_WP_CINDERS || wt == UI_WP_SERVERSHED || wt == UI_WP_ARABIAN_NIGHTS || wt == UI_WP_BATTLESTATION) {
                if (full_ok) {
                    c = (full_grid[y * gx + x] == 3) ? ui_color(UI_ROLE_ACCENT)
                        : (full_grid[y * gx + x] == 2) ? ui_color(UI_ROLE_TEXT_DIM)
                        : (full_grid[y * gx + x] == 1) ? ui_color(UI_ROLE_BORDER)
                        : ui_color(UI_ROLE_GROUND);
                } else {
                    c = ui_color(UI_ROLE_GROUND);
                }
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
    case UI_WP_CITY: return "CITY";
    case UI_WP_EMBER: return "EMBER";
    case UI_WP_CINDERS: return "CINDERS";
    case UI_WP_SERVERSHED: return "SERVERSHED";
    case UI_WP_BATTLESTATION: return "BATTLESTATION";
    case UI_WP_ARABIAN_NIGHTS: return "ARABIAN NIGHTS";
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
    if (wt2 == UI_WP_HORIZON || wt2 == UI_WP_ARCHITECTURE || wt2 == UI_WP_OSCILLOSCOPE || wt2 == UI_WP_PET || wt2 == UI_WP_ARABIAN_NIGHTS || wt2 == UI_WP_CITY || wt2 == UI_WP_EMBER || wt2 == UI_WP_SERVERSHED || wt2 == UI_WP_BATTLESTATION) {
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

/* ---------------------------------------------------------------------- */
/* EMBER — automata_ember.py port (#54)                                  */
/* ---------------------------------------------------------------------- */

static void gen_ember(uint8_t *grid, int W, int H, double t)
{
    double sx = (double)W / 80.0, sy = (double)H / 120.0;
    for (int y = 0; y < H; y++) {
        double yy = (double)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0) {
            for (int x = 0; x < W; x++) row[x] = 0;
            continue;
        }
        for (int x = 0; x < W; x++) {
            double xx = (double)x / sx;
            double b = (WL_BAYER[y & 3][x & 3] + 0.5) / 16.0;
            double wob = 4.0 * wl_sin(xx * 0.075 + t * 0.22)
                         + 2.2 * wl_cos(xx * 0.14 - t * 0.17);
            double g = (yy - 44.0 + 6.5 * exp(-pow((xx - 40.0) / 28.0, 2.0)) - wob) / 76.0;
            if (g <= 0.0) {
                row[x] = 0;
            } else {
                double coal = 0.32 * fmax(0.0, wl_sin(xx * 0.19 + t * 0.52))
                              * fmax(0.0, (yy - 108.0) / 12.0);
                row[x] = (uint8_t)wl_ramp(fmin(1.42, pow(g, 1.35) * 1.25 + coal), b);
            }
        }
    }
    for (int i = 0; i < 34; i++) {
        uint32_t h1 = wl_hash((uint32_t)i, 1u);
        uint32_t h2 = wl_hash((uint32_t)i, 2u);
        double per = 18.0 + (double)(h1 % 13u);
        double u = fmod(t + (double)(h2 % 240u) * 0.15, per) / per;
        double ey = 117.5 - u * (86.0 + (double)((h1 >> 8) % 11u));
        if (ey < 20.0) continue;
        double sway = (2.2 + (double)(i & 3) * 0.6)
                      * wl_sin(t * (0.40 + (double)(i % 5) * 0.06) + (double)(h1 & 31u));
        double ex = 12.0 + (double)((h1 >> 16) % 57u)
                    + ((double)((h2 >> 8) & 1u) * 2.0 - 1.0) * u * 7.5 + sway;
        double life = fmin(1.0, fmin(u / 0.12, (1.0 - u) / 0.26))
                      * fmin(1.0, (ey - 19.0) / 5.0);
        double amp, rad;
        if (i < 10) {
            double flick = pow(fmax(0.0, wl_sin(t * (0.65 + (double)i * 0.07) + (double)i * 2.1)), 1.3);
            amp = life * (0.45 + 1.05 * flick) * 2.85;
            rad = 4.2;
        } else {
            amp = life * (0.68 + 0.32 * wl_sin(t * (0.50 + (double)(i & 3) * 0.10) + (double)i * 1.7)) * 2.25;
            rad = 2.2;
        }
        if (amp < 0.2) continue;
        int x0 = fmax(0.0, (double)(int)((ex - rad) * sx));
        int x1 = fmin((double)(W - 1), (double)((int)((ex + rad) * sx) + 1));
        int y0 = fmax((int)(18.0 * sy), (int)((ey - rad) * sy));
        int y1 = fmin(H - 1, (int)((ey + rad + 1.4) * sy) + 1);
        for (int py = y0; py <= y1; py++) {
            double yy = (double)py / sy;
            double dy = (yy - ey) * (yy > ey ? 0.70 : 1.0);
            for (int pxi = x0; pxi <= x1; pxi++) {
                double xx = (double)pxi / sx;
                double d = 0.65 * hypot(xx - ex, dy) + 0.35 * (fabs(xx - ex) + fabs(dy));
                if (d < rad) {
                    double ev = amp * pow(1.0 - d / rad, 1.3);
                    double b = (WL_BAYER[py & 3][pxi & 3] + 0.5) / 16.0;
                    int c = (d < 1.15 && amp > 2.2)
                            ? 3
                            : wl_ramp(fmin(2.92, ev), b);
                    if (c > grid[py * W + pxi]) grid[py * W + pxi] = (uint8_t)c;
                }
            }
        }
    }
}


/* ---------------------------------------------------------------------- */
/* CINDERS — ember2.py port (#54)                                        */
/* ---------------------------------------------------------------------- */

/* Field of rising embers and sparks at dusk over a quiet ground line. */

static uint32_t cinders_hash(uint32_t a, uint32_t b)
{
    /* Python _hash(): all uint32, wraps mod 2^32. */
    uint32_t x = ((a * 0x9E3779B9u) ^ (b * 0x85EBCA6Bu) ^ 0x27D4EB2Fu);
    x = (x ^ (x >> 16)) * 0x7FEB352Du;
    return ((x ^ (x >> 15)) * 0x846CA68Bu ^ (x >> 16));
}

static double cinders_unit(uint32_t a, uint32_t b)
{
    return (double)(cinders_hash(a, b) & 16777215u) / 16777216.0;
}

typedef struct {
    int   i, stages, max_sz, shape2, peak_col;
    double vy_ps, per, phase, omega, phi;
} cinders_spec_t;

/* _GROUPS: (count, stages) pairs. */
#define CIN_GROUPS_N 5
#define CIN_HERO3_N 4
#define CIN_ACCENT_N 8

static const int CIN_HERO3[CIN_HERO3_N] = {0, 1, 2, 30};
static const int CIN_ACCENT[CIN_ACCENT_N] = {0, 46, 1, 31, 2, 47, 30, 3};
static const int CIN_HALO3[8][2] = {
    {-1,-1},{1,-1},{-1,1},{1,1},{-2,0},{2,0},{0,-2},{0,2}
};
static const int CIN_CORE3[5][2] = {
    {0,0},{-1,0},{1,0},{0,-1},{0,1}
};
static const int CIN_DOTS2[3][4][2] = {
    {{0,0},{1,0},{0,1},{1,1}},
    {{0,0},{0,-1}},
    {{0,0},{1,0}}
};
static const int CIN_DOTS2_N[3] = {4, 2, 2};

static const int CIN_GROUP_CNT[CIN_GROUPS_N]    = {30, 16, 22, 26, 14};
static const int CIN_GROUP_STAGE[CIN_GROUPS_N]   = {1, 2, 3, 5, 6};

static int cinders_hero_idx(int i)
{
    for (int k = 0; k < CIN_HERO3_N; k++) if (CIN_HERO3[k] == i) return k;
    return -1;
}

static int cinders_accent_idx(int i)
{
    for (int k = 0; k < CIN_ACCENT_N; k++) if (CIN_ACCENT[k] == i) return k;
    return -1;
}

/* static specs: 78 embers (30+16+22+26+14 = 108? no — 30+16+22+26+14 = 108) */
#define CIN_SPECS_N 108
static cinders_spec_t cinders_specs[CIN_SPECS_N];
static bool cinders_specs_ready = false;

static void cinders_specs_init(void)
{
    if (cinders_specs_ready) return;
    /* r1..r4 are _unit(i, 1..4) */
    int i = 0;
    for (int g_idx = 0; g_idx < CIN_GROUPS_N; g_idx++) {
        int cnt = CIN_GROUP_CNT[g_idx];
        int stages = CIN_GROUP_STAGE[g_idx];
        for (int k = 0; k < cnt; k++) {
            double r1 = cinders_unit((uint32_t)i, 1u);
            double r2 = cinders_unit((uint32_t)i, 2u);
            double r3 = cinders_unit((uint32_t)i, 3u);
            double r4 = cinders_unit((uint32_t)i, 4u);
            int max_sz, shape2, peak_col, st_off;
            double vy_pf, per;
            int hero_idx = cinders_hero_idx(i);
            if (hero_idx >= 0) {
                max_sz = 3; shape2 = 0;
                vy_pf = 0.25 + 0.10 * r1;
                per = 6.9 + 0.3 * r2;
            } else if ((g_idx == 0 && k < 18) || (g_idx == 1 && k < 8)
                       || (g_idx == 2 && k < 5) || (g_idx == 3 && k < 3)) {
                max_sz = 2;
                vy_pf = 0.36 + 0.28 * r1;
                per = (stages <= 2) ? (4.5 + 3.4 * r2) : (6.6 + 2.0 * r2);
                if (stages == 1) shape2 = (k % 2 == 0) ? 0 : 2;
                else shape2 = (i & 1) ? 1 : 2;
            } else {
                max_sz = 1; shape2 = 1;
                if (stages == 1) { vy_pf = 0.64 + 0.14 * r1; per = 4.4 + 1.8 * r2; }
                else if (stages == 2) { vy_pf = 0.68 + 0.20 * r1; per = 5.8 + 2.5 * r2; }
                else if (stages == 3) { vy_pf = 0.78 + 0.20 * r1; per = 6.8 + 2.0 * r2; }
                else if (stages == 5) { vy_pf = 0.88 + 0.18 * r1; per = 7.6 + 1.2 * r2; }
                else { vy_pf = 0.99 + 0.11 * r1; per = 8.1 + 0.9 * r2; }
            }
            int accent_idx = cinders_accent_idx(i);
            double sub;
            if (accent_idx >= 0) {
                sub = accent_idx / 8.0 + 0.03 * (r3 - 0.5); sub -= floor(sub);
                st_off = 0; peak_col = 3;
            } else {
                sub = (double)k / (double)cnt + 0.18 * (r3 - 0.5); sub -= floor(sub);
                st_off = k % stages;
                if (stages == 1) peak_col = (k % 2 == 1) ? 1 : 2;
                else if (stages >= 5) peak_col = (k % 3 == 0) ? 1 : 2;
                else peak_col = (k % 4 == 0) ? 1 : 2;
            }
            double phase = (st_off + sub) * per;
            double omega = 0.56 + 0.46 * r4;
            double phi = cinders_unit((uint32_t)i, 5u) * 6.283185307179586;
            cinders_specs[i] = (cinders_spec_t){i, stages, max_sz, shape2, peak_col,
                                              vy_pf * 2.0, per, phase, omega, phi};
            i++;
        }
    }
    cinders_specs_ready = true;
}

static void gen_cinders(uint8_t *grid, int W, int H, double t)
{
    cinders_specs_init();
    int gy = H - 6; if (gy < 0) gy = 0;
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= gy) ? 1 : 0;
        for (int x = 0; x < W; x++) grid[y * W + x] = fill;
    }
    if (W < 8 || H < 24) return;

    int top_y = H < 18 ? H : 18;
    double sx = (double)W / 80.0, sy = (double)H / 120.0;

    for (int i = 0; i < CIN_SPECS_N; i++) {
        const cinders_spec_t *sp = &cinders_specs[i];
        int stages = sp->stages, max_sz = sp->max_sz, shape2 = sp->shape2,
            peak_col = sp->peak_col;
        double vy_ps = sp->vy_ps, per = sp->per, phase = sp->phase,
               omega = sp->omega, phi = sp->phi;

        double tot = (t + phase) / per;
        double cyc_d = floor(tot);
        int cyc = (int)cyc_d;
        double u = tot - cyc_d;
        if (u < 0.04 || u > 0.96) continue;
        double env = wl_sin(((u - 0.04) / 0.92) * M_PI);

        int st = cyc % stages;
        int journey = cyc / stages;
        uint32_t j_seed = (uint32_t)((uint32_t)journey * 0x517CC1B7u);
        double rx = cinders_unit((uint32_t)(sp->i * 131 + 7), j_seed);

        int xj;
        if (max_sz == 3) {
            int lane = cinders_hero_idx(sp->i);
            int lw = (W - 12) / 4; if (lw < 1) lw = 1;
            xj = 6 + lane * lw + (int)(rx * lw);
        } else if (stages == 1) {
            int zone = (sp->i + journey * 2) % 5;
            double zw = (W - 6) / 5.0; if (zw < 1.0) zw = 1.0;
            xj = 3 + (int)(zone * zw + rx * zw);
        } else if (cinders_unit((uint32_t)(sp->i * 53 + 3), j_seed) < 0.38) {
            int x14 = (int)(14.0 * sx);
            xj = (int)(7.0 * sx)
               + (int)(rx * fmax(1.0, (double)(W - x14)));
        } else {
            int n = W - 4; if (n < 1) n = 1;
            xj = 2 + (int)(rx * n);
        }
        /* NOTE: Python used max(1, W - int(14*sx)) for the int case; kept as */
        /* the same; W-4 path kept equivalent. */

        int eddy = 0;
        for (int s_idx = 1; s_idx <= st; s_idx++) {
            eddy += (int)((cinders_unit((uint32_t)(sp->i * 97 + s_idx * 13), j_seed) - 0.5)
                          * 14.0 * sx);
        }
        int x0 = xj + eddy;
        if (x0 < 2) x0 = 2;
        if (x0 > W - 3) x0 = W - 3;

        double ry = cinders_unit((uint32_t)(sp->i * 71 + 11), j_seed);
        double y_base;
        if (stages == 1) {
            if (peak_col == 1) y_base = (double)gy + (1.5 - ry * 2.3) * sy;
            else               y_base = (double)gy + (3.2 - ry * 3.6) * sy;
        } else {
            y_base = (double)gy + (2.6 - ry * 3.0) * sy;
        }

        double y = y_base - (st * 0.94 + (u - 0.04)) * per * vy_ps * sy;
        int iy = (int)y;
        if (iy < top_y || iy >= H - 1) continue;

        double sw = wl_sin(t * omega + phi);
        int dx = (sw > 0.5) ? 1 : (sw < -0.5 ? -1 : 0);
        int ix = x0 + dx;
        if (ix < 1) ix = 1;
        if (ix > W - 2) ix = W - 2;

        double alt = (y / sy - 22.0) / 56.0;
        if (alt < 0.32) alt = 0.32;
        if (alt > 1.0) alt = 1.0;
        double val = env * alt;

        int col;
        if (peak_col == 3 && val > 0.50) col = 3;
        else if (peak_col >= 2 && val > 0.44) col = 2;
        else col = 1;

        if (iy >= gy && col == 1) continue;

        if (col == 3 && max_sz == 3 && val > 0.58 && iy <= H - 4) {
            for (int k = 0; k < 8; k++) {
                int xx = ix + CIN_HALO3[k][0], yy = iy + CIN_HALO3[k][1];
                if (0 <= xx && xx < W && top_y <= yy && yy < H && grid[yy * W + xx] < 1) {
                    grid[yy * W + xx] = 1;
                }
            }
            for (int k = 0; k < 5; k++) {
                int xx = ix + CIN_CORE3[k][0], yy = iy + CIN_CORE3[k][1];
                if (0 <= xx && xx < W && top_y <= yy && yy < H && grid[yy * W + xx] < 3) {
                    grid[yy * W + xx] = 3;
                }
            }
        } else if (max_sz >= 2 && val > 0.42) {
            int n = CIN_DOTS2_N[shape2];
            for (int k = 0; k < n; k++) {
                int xx = ix + CIN_DOTS2[shape2][k][0], yy = iy + CIN_DOTS2[shape2][k][1];
                if (0 <= xx && xx < W && top_y <= yy && yy < H && col > grid[yy * W + xx]) {
                    grid[yy * W + xx] = (uint8_t)col;
                }
            }
        } else if (col > grid[iy * W + ix]) {
            grid[iy * W + ix] = (uint8_t)col;
        }
    }
}

/* ---------------------------------------------------------------------- */
/* SERVERSHED — crib3.py port (#54)                                    */
/* ---------------------------------------------------------------------- */

#define SSH_PLUSH_N 15
static const char SSH_PLUSH[SSH_PLUSH_N][16] = {
    "...11.....11...",
    "..12211111221..",
    ".1222222222221.",
    ".1222222222221.",
    "122222222222221",
    "122222222222221",
    "122222222222221",
    "122202222202221",
    "122202222202221",
    "122222222222221",
    "122222222222221",
    "122222222222221",
    ".1222222222221.",
    "..12222222221..",
    "...111111111...",
};

static uint32_t ssh_h(uint32_t n)
{
    /* Python _h(): all uint32, mod 2^32. */
    n = ((n ^ 61u) ^ (n >> 16)) * 9u & 0xFFFFFFFFu;
    n = (n ^ (n >> 4)) * 0x27D4EB2Du & 0xFFFFFFFFu;
    return n ^ (n >> 15);
}

/* Python floor division for possibly-negative numerator (divisor > 0). */
static int ssh_floordiv(int a, int b)
{
    int q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}


static void ssh_rect(uint8_t *grid, int W, int H, int x0, int y0, int x1, int y1,
                     uint8_t edge, uint8_t body)
{
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            if (x >= 0 && x < W && y >= 0 && y < H)
                grid[y * W + x] = (x == x0 || x == x1 || y == y0 || y == y1) ? edge : body;
        }
    }
}

static void gen_servershed(uint8_t *grid, int W, int H, double t)
{
    int tick = (int)(t * 2.0);
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= 102) ? 1 : 0;
        for (int x = 0; x < W; x++) grid[y * W + x] = fill;
    }
    if (W < 80 || H < 120) return;

    /* Room frame: ceiling header (18..21), wall seams (30..99), baseboard (99), 2px shadow (100..101). */
    for (int x = 0; x < W; x++) {
        grid[18 * W + x] = grid[21 * W + x] = grid[99 * W + x] = 1;
    }
    for (int k = 0; k < 5; k++) {
        int sx = (k == 0) ? 0 : (k == 1) ? 20 : (k == 2) ? 40 : (k == 3) ? 60 : 79;
        grid[19 * W + sx] = grid[20 * W + sx] = 1;
    }
    for (int y = 22; y < 99; y++) {
        grid[y * W + 0] = grid[y * W + 79] = 1;
    }
    for (int k = 0; k < 2; k++) {
        int sx = k == 0 ? 46 : 52;
        for (int y = 30; y < 99; y++) grid[y * W + sx] = 1;
    }

    /* 1. BRICK WALL on the right third (x 52..78), from y=60 to y=98. */
    for (int y = 60; y < 99; y++) {
        int dy = y - 60;
        int course = dy / 3;
        if (dy % 3 == 0) {
            for (int x = 52; x < 79; x++) grid[y * W + x] = 1;
        } else {
            int stagger = (course & 1) * 3;
            for (int x = 52; x < 79; x++) {
                if ((x - 52 + stagger) % 6 == 0) grid[y * W + x] = 1;
            }
        }
    }

    /* 7. PIPES: horizontal pipe behind the racks at y=36 + one bracket + 1 px sensor. */
    for (int x = 1; x < 47; x++) grid[36 * W + x] = 1;
    grid[35 * W + 8] = 1;
    int brk_on = ((tick + (ssh_h(719u) % 16u)) % 16) == 0;
    grid[35 * W + 38] = brk_on ? 2 : 1;

    /* 2. THREE RACK UNITS on the left. */
    int seq = (tick * 2) % 12;
    int racks_x0[3] = {1, 15, 32};
    int racks_y0[3] = {44, 32, 42};
    int racks_x1[3] = {14, 28, 45};
    int led_a[3] = {0, 2, 0};
    int led_b[3] = {1, 3, 2};
    for (int ri = 0; ri < 3; ri++) {
        int x0 = racks_x0[ri], y0 = racks_y0[ri], x1 = racks_x1[ri];
        int la = led_a[ri], lb = led_b[ri];
        ssh_rect(grid, W, H, x0, y0, x1, 100, 1, 0);
        ssh_rect(grid, W, H, x0 + 1, y0 + 2, x1 - 1, 98, 1, 0);
        int mid_y = (y0 + 100) / 2;
        for (int x = x0 + 1; x < x1; x++) grid[mid_y * W + x] = 1;
        for (int vi = 0; vi < 9; vi++) {
            int vy = y0 + 5 + vi * 5;
            if (vy == mid_y) vy += 1;
            if (vy < 97) {
                uint8_t vc = (vi == 1 || vi == 5) ? 2 : 1;
                for (int x = x0 + 3; x < x1 - 4; x++) grid[vy * W + x] = vc;
            }
        }
        int ca = (seq == 2 + la * 2 || seq == 3 + la * 2) ? 1 : 3;
        int cb = (seq == 2 + lb * 2 || seq == 3 + lb * 2) ? 1 : 3;
        int ly_a = y0 + 8;
        int ly_b = mid_y + 6;
        grid[ly_a * W + (x1 - 3)] = grid[ly_a * W + (x1 - 2)] = (uint8_t)ca;
        grid[ly_b * W + (x1 - 3)] = grid[ly_b * W + (x1 - 2)] = (uint8_t)cb;
    }

    /* 3. LADDER between the middle and right rack. */
    int lad_phase = ((tick / 2) + (ssh_h(727u) % 10u)) % 10;
    int glint_y0 = 58 + lad_phase * 3;
    for (int y = 56; y < 100; y++) {
        grid[y * W + 29] = 1;
        grid[y * W + 31] = (glint_y0 <= y && y < glint_y0 + 5) ? 2 : 1;
    }
    int rungs[4] = {62, 70, 78, 86};
    for (int ri = 0; ri < 4; ri++) grid[rungs[ri] * W + 30] = 1;

    /* 4. CEILING cables. */
    for (int x = 2; x < 16; x++) {
        int cy1 = 22 + ssh_floordiv(4 * (49 - (x - 9) * (x - 9)) + 24, 49);
        grid[cy1 * W + x] = 1;
    }
    for (int x = 6; x < 22; x++) {
        int cy2 = 22 + ssh_floordiv(6 * (64 - (x - 14) * (x - 14)) + 32, 64);
        grid[cy2 * W + x] = 1;
    }
    for (int y = 22; y < 29; y++) grid[y * W + 4] = 1;
    grid[29 * W + 4] = 2;

    /* 5. THE GARLAND. */
    grid[22 * W + 4] = grid[23 * W + 4] = grid[22 * W + 76] = grid[23 * W + 76] = 1;
    static const int WP_X[9] = {4, 13, 22, 31, 40, 49, 58, 67, 76};
    static const int WP_Y[9] = {24, 28, 25, 29, 26, 29, 25, 28, 24};
    static int wire_y[80];
    for (int i = 0; i < 8; i++) {
        int wx0 = WP_X[i], wy0 = WP_Y[i], wx1 = WP_X[i + 1], wy1 = WP_Y[i + 1];
        int span = wx1 - wx0;
        for (int x = wx0; x <= wx1; x++) {
            int wy = wy0 + ssh_floordiv((wy1 - wy0) * (x - wx0) + span / 2, span);
            grid[wy * W + x] = 1;
            wire_y[x] = wy;
        }
    }
    static const int BULBS[7] = {13, 22, 31, 40, 49, 58, 67};
    static int off[80];  /* -1 = not off */
    for (int i = 0; i < 80; i++) off[i] = -1;
    int want_n = 0;
    int want_u[7]; int want_i2[7];
    for (int i = 0; i < 7; i++) {
        int per = 4 + (int)(ssh_h((uint32_t)(i + 11)) % 5u);
        int u = (tick + (int)(ssh_h((uint32_t)(i + 37)) % (uint32_t)per)) % per;
        if (u < 3) { want_u[want_n] = u; want_i2[want_n] = i; want_n++; }
    }
    /* sort by (u, i) ascending — insertion sort, stable */
    for (int i = 1; i < want_n; i++) {
        int pu = want_u[i], pi = want_i2[i];
        int j = i - 1;
        while (j >= 0 && (want_u[j] > pu || (want_u[j] == pu && want_i2[j] > pi))) {
            want_u[j + 1] = want_u[j]; want_i2[j + 1] = want_i2[j]; j--;
        }
        want_u[j + 1] = pu; want_i2[j + 1] = pi;
    }
    int n_off = want_n < 4 ? want_n : 4;
    for (int k = 0; k < n_off; k++) off[want_i2[k]] = 1;
    for (int i = 0; i < 7; i++) {
        int bx = BULBS[i];
        int wy = wire_y[bx];
        uint8_t v = (off[i] == 1) ? 1 : 3;
        grid[(wy + 1) * W + bx] = v;
        grid[(wy + 2) * W + bx] = v;
    }

    /* 6. SHELF & ITEMS. */
    ssh_rect(grid, W, H, 46, 58, 77, 60, 1, 2);
    grid[61 * W + 49] = grid[62 * W + 49] = 1;
    grid[61 * W + 74] = grid[62 * W + 74] = 1;
    grid[61 * W + 50] = grid[61 * W + 73] = 1;
    /* Plant */
    ssh_rect(grid, W, H, 48, 53, 52, 58, 1, 0);
    grid[53 * W + 47] = grid[53 * W + 53] = 1;
    static const int LEAVES[21][2] = {
        {50,46},{50,47},{47,48},{50,48},{53,48},{47,49},{48,49},{50,49},{52,49},{53,49},
        {48,50},{50,50},{52,50},{48,51},{49,51},{50,51},{51,51},{52,51},{49,52},{50,52},{51,52}
    };
    for (int i = 0; i < 21; i++) grid[LEAVES[i][1] * W + LEAVES[i][0]] = 2;
    /* Bowl */
    for (int x = 55; x < 61; x++) grid[55 * W + x] = 2;
    grid[56 * W + 55] = grid[56 * W + 60] = 2;
    for (int x = 56; x < 60; x++) { grid[56 * W + x] = 0; grid[57 * W + x] = 2; }
    if ((tick + (ssh_h(701u) % 14u)) % 14 == 0) grid[55 * W + 56] = 3;
    /* Box & mug */
    ssh_rect(grid, W, H, 62, 50, 71, 58, 1, 0);
    for (int x = 62; x < 72; x++) grid[52 * W + x] = 1;
    for (int x = 63; x < 71; x++) grid[51 * W + x] = 2;
    for (int x = 65; x < 68; x++) grid[54 * W + x] = 2;
    ssh_rect(grid, W, H, 73, 52, 75, 58, 1, 2);
    grid[53 * W + 76] = grid[56 * W + 76] = grid[54 * W + 77] = grid[55 * W + 77] = 1;

    /* Round rug (x 47..62, y 96..101). */
    for (int x = 50; x < 60; x++) { grid[96 * W + x] = 2; grid[101 * W + x] = 2; }
    for (int k = 0; k < 2; k++) {
        int y = k == 0 ? 97 : 100;
        grid[y * W + 48] = grid[y * W + 49] = grid[y * W + 60] = grid[y * W + 61] = 2;
        for (int x = 50; x < 60; x++) grid[y * W + x] = 0;
    }
    for (int k = 0; k < 2; k++) {
        int y = k == 0 ? 98 : 99;
        grid[y * W + 47] = grid[y * W + 62] = 2;
        for (int x = 48; x < 62; x++) grid[y * W + x] = 0;
    }
    int rug_breath = (((tick / 3) + (ssh_h(709u) % 4u)) % 4) == 0 || (((tick / 3) + (ssh_h(709u) % 4u)) % 4) == 1;
    for (int k = 0; k < 4; k++) {
        int x = k == 0 ? 48 : (k == 1 ? 49 : (k == 2 ? 60 : 61));
        grid[101 * W + x] = rug_breath ? 1 : 0;
    }

    /* Floor grate. */
    ssh_rect(grid, W, H, 67, 95, 75, 100, 1, 2);
    for (int k = 0; k < 3; k++) {
        int gx = k == 0 ? 69 : (k == 1 ? 71 : 73);
        for (int gy = 96; gy < 100; gy++) grid[gy * W + gx] = 0;
    }

    /* Plush (x 30..44, y 88..102). */
    int bob = (tick / 3) % 2 != 0 ? 1 : 0;
    int blink = (tick % 9) == 4;
    int twitch = ((tick % 11) == 0 || (tick % 11) == 1);
    for (int dy = 0; dy < SSH_PLUSH_N; dy++) {
        for (int dx = 0; dx < 15; dx++) {
            char ch = SSH_PLUSH[dy][dx];
            if (ch == '.') continue;
            int v = (int)(ch - '0');
            if (blink && (dy == 7 || dy == 8) && (dx == 4 || dx == 10)) v = 2;
            if (twitch && (dy == 0 || dy == 1) && (dx == 3 || dx == 11)) v = (dy == 0) ? 1 : 2;
            int y = 88 + dy - bob;
            if (y >= 0 && y < H) grid[y * W + (30 + dx)] = (uint8_t)v;
        }
    }
    if (!bob) {
        for (int x = 33; x < 42; x++) grid[102 * W + x] = 0;
    }

    /* 6 dust motes. */
    int s3 = tick / 3;
    static const int MOTES[6][4] = {
        {46, 36, 15, 18}, {46, 63, 14, 18}, {54, 66, 20, 22},
        {46, 44, 15, 12}, {44, 28, 20, 10}, {47, 84, 14, 10},
    };
    for (int i = 0; i < 6; i++) {
        int x0 = MOTES[i][0], y0 = MOTES[i][1], mw = MOTES[i][2], mh = MOTES[i][3];
        int mx = x0 + (int)(ssh_h((uint32_t)(i * 13 + 5)) % (uint32_t)mw);
        int _r = (int)(ssh_h((uint32_t)(i * 19 + 9)) % (uint32_t)mh);
        _r -= (int)(s3 % mh);
        if (_r < 0) _r += mh;
        int my = y0 + _r;
        if (my >= 0 && my < H && mx >= 0 && mx < W && grid[my * W + mx] == 0) {
            grid[my * W + mx] = 2;
        }
    }
}


/* ---------------------------------------------------------------------- */
/* BATTLESTATION — retro_lab.py port (#54)                              */
/* ---------------------------------------------------------------------- */

static const char BT_DOG[13][17] = {
    "...11111111....",
    "..1122222211...",
    ".121222222121..",
    ".121202220121..",
    ".121202220121..",
    ".111222122111..",
    "...12222221....",
    "..1222222221...",
    "..1222222221...",
    "..12222222211..",
    "..1221222121...",
    "..1221222121...",
    "...11111111....",
};
static const char BT_QMARK[5][4] = {
    "333",
    "..3",
    ".33",
    "...",
    ".3.",
};
static const char BT_HEART[4][6] = {
    "33.33",
    "33333",
    ".333.",
    "..3..",
};

static uint32_t bt_h(uint32_t n)
{
    /* Python _h(): all uint32, mod 2^32. */
    n = ((n ^ 61u) ^ (n >> 16)) * 9u & 0xFFFFFFFFu;
    n = (n ^ (n >> 4)) * 0x27D4EB2Du & 0xFFFFFFFFu;
    return n ^ (n >> 15);
}

static int bt_floordiv(int a, int b)
{
    int q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

static void bt_rect(uint8_t *grid, int W, int H, int x0, int y0, int x1, int y1,
                    uint8_t edge, uint8_t body)
{
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            if (x >= 0 && x < W && y >= 0 && y < H)
                grid[y * W + x] = (x == x0 || x == x1 || y == y0 || y == y1) ? edge : body;
        }
    }
}

static void gen_battlestation(uint8_t *grid, int W, int H, double t)
{
    int ms = (int)(t * 1000.0);
    if (t < 0.0) ms--;
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= 101) ? 1 : 0;
        for (int x = 0; x < W; x++) grid[y * W + x] = fill;
    }
    if (W < 80 || H < 120) return;

    /* Room frame: quiet top band (0..17), ceiling header (18..20), wall (18..98) with seams,
     * 2 px index-0 shadow (99..100), flat index-1 floor (101..119) with a 1 px floor seam. */
    for (int x = 0; x < W; x++) {
        grid[18 * W + x] = grid[20 * W + x] = grid[98 * W + x] = 1;
    }
    for (int k = 0; k < 5; k++) {
        int sx = (k == 0) ? 0 : (k == 1) ? 20 : (k == 2) ? 40 : (k == 3) ? 60 : 79;
        grid[19 * W + sx] = 1;
    }
    for (int y = 21; y < 98; y++) {
        grid[y * W + 0] = grid[y * W + 79] = 1;
    }
    for (int k = 0; k < 2; k++) {
        int sx = k == 0 ? 24 : 45;
        for (int y = 24; y < 98; y++) grid[y * W + sx] = 1;
    }
    for (int x = 1; x < 79; x++) grid[108 * W + x] = 0;

    /* 1. CEILING: horizontal pipe along the wall, left duct block, 3 sagging cable runs, hanging lamp. */
    for (int x = 1; x < 79; x++) {
        grid[21 * W + x] = grid[23 * W + x] = 1;
        grid[22 * W + x] = 2;
    }
    for (int k = 0; k < 4; k++) {
        int jx = (k == 0) ? 16 : (k == 1) ? 32 : (k == 2) ? 48 : 64;
        grid[21 * W + jx] = grid[22 * W + jx] = grid[23 * W + jx] = 1;
    }
    bt_rect(grid, W, H, 2, 19, 13, 26, 1, 2);
    bt_rect(grid, W, H, 4, 21, 9, 24, 1, 0);

    for (int x = 13; x < 43; x++) {
        int cy = 24 + bt_floordiv(4 * (225 - (x - 28) * (x - 28)) + 112, 225);
        grid[cy * W + x] = 1;
    }
    for (int x = 26; x < 67; x++) {
        int cy = 24 + bt_floordiv(5 * (400 - (x - 46) * (x - 46)) + 200, 400);
        grid[cy * W + x] = 1;
    }
    for (int x = 52; x < 77; x++) {
        int cy = 24 + bt_floordiv(3 * (144 - (x - 64) * (x - 64)) + 72, 144);
        grid[cy * W + x] = 1;
    }

    /* Hanging lamp (x 37..43, y 24..31): index-2 cone + flickering index-3 bulb. */
    grid[24 * W + 40] = grid[25 * W + 40] = 1;
    grid[26 * W + 39] = grid[26 * W + 41] = 1;
    grid[26 * W + 40] = 2;
    grid[27 * W + 38] = grid[27 * W + 42] = 1;
    grid[27 * W + 39] = grid[27 * W + 40] = grid[27 * W + 41] = 2;
    grid[28 * W + 37] = grid[28 * W + 43] = 1;
    grid[28 * W + 38] = grid[28 * W + 39] = grid[28 * W + 40] = grid[28 * W + 41] = grid[28 * W + 42] = 2;
    for (int x = 37; x < 44; x++) grid[29 * W + x] = 1;
    int l_per = 2900 + (int)(bt_h(801u) % 2101u);
    int l_dim = ((ms + (int)(bt_h(802u) % (uint32_t)l_per)) % l_per) < 150;
    if (l_dim) {
        grid[30 * W + 39] = 2; grid[30 * W + 40] = 3; grid[30 * W + 41] = 2;
    } else {
        grid[30 * W + 39] = grid[30 * W + 40] = grid[30 * W + 41] = 3;
    }
    grid[31 * W + 40] = l_dim ? 2 : 3;

    /* 2. WIRES to the desk. */
    for (int y = 24; y < 39; y++) grid[y * W + 28] = 1;
    for (int y = 39; y < 58; y++) grid[y * W + 29] = 1;
    for (int y = 24; y < 46; y++) grid[y * W + 33] = 1;
    for (int y = 46; y < 58; y++) grid[y * W + 32] = 1;
    bt_rect(grid, W, H, 28, 41, 30, 43, 1, 2);
    grid[49 * W + 32] = 2;

    /* Left shelf (x 6..18, y 40..42) with 3 small boxes of different heights lit by CRT glow. */
    bt_rect(grid, W, H, 6, 40, 18, 42, 1, 2);
    grid[43 * W + 8] = grid[44 * W + 8] = grid[43 * W + 16] = grid[44 * W + 16] = 1;
    static const int BT_BOXES[3][4] = {
        {7, 34, 10, 40}, {11, 36, 14, 40}, {15, 32, 17, 40}
    };
    for (int i = 0; i < 3; i++) {
        int bx0 = BT_BOXES[i][0], by0 = BT_BOXES[i][1], bx1 = BT_BOXES[i][2], by1 = BT_BOXES[i][3];
        int b_per = 3600 + (int)(bt_h((uint32_t)(501 + i * 11)) % 3601u);
        int b_u = (ms + (int)(bt_h((uint32_t)(521 + i * 17)) % (uint32_t)b_per)) % b_per;
        int shade = (b_u < b_per / 2) ? 2 : 1;
        bt_rect(grid, W, H, bx0, by0, bx1, by1, 1, (uint8_t)shade);
    }

    /* 3. LEFT SIDE: staircase (5 steps). */
    static const int BT_STEPS[5][2] = {
        {19, 82}, {17, 79}, {15, 76}, {13, 73}, {11, 70}
    };
    for (int s = 0; s < 5; s++) {
        int sx1 = BT_STEPS[s][0], sy0 = BT_STEPS[s][1];
        bt_rect(grid, W, H, 1, sy0, sx1, sy0 + 3, 1, 0);
    }

    /* Floating "?" and small heart at x 62..70 / y 34..44, index 3. */
    for (int dy = 0; dy < 5; dy++) {
        for (int dx = 0; dx < 3; dx++) {
            if (BT_QMARK[dy][dx] != '.') grid[(34 + dy) * W + (62 + dx)] = 3;
        }
    }
    for (int dy = 0; dy < 4; dy++) {
        for (int dx = 0; dx < 5; dx++) {
            if (BT_HEART[dy][dx] != '.') grid[(41 + dy) * W + (66 + dx)] = 3;
        }
    }

    /* 4. RIGHT SIDE: wall board/poster, wall shelf with amp/microwave box + terrarium plant. */
    bt_rect(grid, W, H, 47, 31, 59, 41, 1, 2);
    for (int x = 49; x < 55; x++) grid[34 * W + x] = 1;
    for (int x = 49; x < 57; x++) grid[38 * W + x] = 1;
    static const int BT_KNOBS[3][2] = {
        {50, 36}, {54, 35}, {57, 36}
    };
    for (int k = 0; k < 3; k++) {
        int mx = BT_KNOBS[k][0], my = BT_KNOBS[k][1];
        int m_per = 2300 + (int)(bt_h((uint32_t)(831 + k * 19)) % 2701u);
        int m_on = ((ms + (int)(bt_h((uint32_t)(851 + k * 23)) % (uint32_t)m_per)) % m_per) < (m_per * 3 / 4);
        grid[my * W + mx] = m_on ? 3 : 1;
    }

    bt_rect(grid, W, H, 50, 58, 77, 60, 1, 2);
    grid[61 * W + 53] = grid[62 * W + 53] = grid[61 * W + 74] = grid[62 * W + 74] = 1;

    /* Small amp/microwave box with two knobs (x 51..61, y 50..58). */
    bt_rect(grid, W, H, 51, 50, 61, 58, 1, 2);
    bt_rect(grid, W, H, 53, 52, 57, 56, 1, 0);
    grid[52 * W + 59] = 3;
    grid[55 * W + 59] = 1;

    /* Legible plant in a terrarium box (x 64..76, y 51..58) with swaying leaves above the box rim. */
    bt_rect(grid, W, H, 64, 51, 76, 58, 1, 0);
    for (int x = 65; x < 76; x++) grid[57 * W + x] = 2;
    for (int x = 65; x < 76; x++) grid[56 * W + x] = 1;
    int sway_per = 4400 + (int)(bt_h(881u) % 3201u);
    int sway = ((ms + (int)(bt_h(882u) % (uint32_t)sway_per)) % sway_per) >= (sway_per / 2) ? 1 : 0;
    static const int BT_LEAVES_BOD[13][2] = {
        {67,55},{67,54},{68,53},{70,55},{70,54},{70,53},{70,52},{73,55},{73,54},{72,53}
    };
    for (int i = 0; i < 10; i++) grid[BT_LEAVES_BOD[i][1] * W + BT_LEAVES_BOD[i][0]] = 2;
    for (int k = 0; k < 3; k++) {
        int lx = (k == 0) ? 68 : (k == 1) ? 70 : 72;
        grid[51 * W + lx] = 2;
    }
    for (int k = 0; k < 7; k++) {
        int lx = (k == 0) ? 66 : (k == 1) ? 67 : (k == 2) ? 68 : (k == 3) ? 70 : (k == 4) ? 72 : (k == 5) ? 73 : 74;
        grid[50 * W + lx] = 2;
    }
    for (int k = 0; k < 6; k++) {
        int lx = (k == 0) ? 65 + sway : (k == 1) ? 66 + sway : (k == 2) ? 67 : (k == 3) ? 70 : (k == 4) ? 73 : 74 + sway;
        grid[49 * W + lx] = 2;
    }
    for (int k = 0; k < 5; k++) {
        int lx = (k == 0) ? 67 + sway : (k == 1) ? 69 + sway : (k == 2) ? 70 + sway : (k == 3) ? 71 + sway : 73 + sway;
        grid[48 * W + lx] = 2;
    }
    for (int k = 0; k < 3; k++) {
        int lx = (k == 0) ? 69 + sway : (k == 1) ? 70 + sway : 71 + sway;
        grid[47 * W + lx] = 2;
    }
    grid[46 * W + (70 + sway)] = 2;
    grid[48 * W + (66 + sway)] = grid[49 * W + 70] = grid[48 * W + (74 + sway)] = 1;

    /* Desk: surface x 6..74, y 86..88, with two legs at x 10..12 and x 68..70 down to 100. */
    bt_rect(grid, W, H, 10, 88, 12, 100, 1, 2);
    bt_rect(grid, W, H, 68, 88, 70, 100, 1, 2);
    bt_rect(grid, W, H, 6, 86, 74, 88, 1, 2);

    /* Stacked terminal (box with a small screen) at the foot of the staircase (x 14..24, y 89..100). */
    bt_rect(grid, W, H, 14, 96, 24, 100, 1, 2);
    for (int x = 16; x < 21; x++) grid[98 * W + x] = 1;
    grid[98 * W + 22] = 3;
    bt_rect(grid, W, H, 15, 89, 23, 96, 1, 2);
    bt_rect(grid, W, H, 17, 91, 21, 94, 1, 0);
    grid[92 * W + 18] = 2;

    /* CRT monitor: x 20..44, y 58..84, screen inset x 23..41 / y 61..79, 3 px base neck, 2 index-3 knobs. */
    bt_rect(grid, W, H, 28, 82, 36, 85, 1, 2);
    for (int x = 26; x < 39; x++) grid[85 * W + x] = 1;
    bt_rect(grid, W, H, 20, 58, 44, 82, 1, 2);
    bt_rect(grid, W, H, 22, 60, 42, 80, 1, 0);
    grid[81 * W + 38] = grid[81 * W + 41] = 3;

    /* CRT flicker: 4 scanline bands at index 1 shifting down 1 px on 0.7..1.3 s periods + 1 glint every ~2 s. */
    int crt_shift = 0;
    for (int i = 0; i < 4; i++) {
        int base_y = (i == 0) ? 63 : (i == 1) ? 67 : (i == 2) ? 71 : 75;
        int s_per = 700 + (int)(bt_h((uint32_t)(101 + i * 13)) % 601u);
        int dy = ((ms + (int)(bt_h((uint32_t)(151 + i * 19)) % (uint32_t)s_per)) % s_per) >= (s_per / 2) ? 1 : 0;
        if (i == 0) crt_shift = dy;
        int sy = base_y + dy;
        for (int x = 24; x < 41; x++) grid[sy * W + x] = 1;
    }
    int g_per = 1850 + (int)(bt_h(301u) % 301u);
    int g_step = (ms + (int)(bt_h(302u) % (uint32_t)g_per)) / g_per;
    int gx = 24 + (int)(bt_h((uint32_t)(g_step * 17 + 303)) % 17u);
    int gy = 62 + (int)(bt_h((uint32_t)(g_step * 31 + 304)) % 17u);
    grid[gy * W + gx] = 3;

    /* Tower PC: x 50..64, y 66..88 — front face, 1 px vent grille (3 short lines), pulsing index-3 power dot. */
    bt_rect(grid, W, H, 50, 66, 64, 86, 1, 2);
    bt_rect(grid, W, H, 52, 68, 62, 72, 1, 0);
    for (int x = 54; x < 61; x++) grid[70 * W + x] = 1;
    for (int k = 0; k < 3; k++) {
        int vy = (k == 0) ? 79 : (k == 1) ? 81 : 83;
        for (int vx = 53; vx < 60; vx++) grid[vy * W + vx] = 1;
    }
    int p_per = 3000 + (int)(bt_h(401u) % 3001u);
    int p_on = ((ms + (int)(bt_h(402u) % (uint32_t)p_per)) % p_per) < (p_per * 2 / 3);
    grid[75 * W + 61] = p_on ? 3 : 1;

    /* 5. FLOOR: small mat/rug (index-2 outline, index-0 fill) under the dog with CRT-shifted edge shadow. */
    bt_rect(grid, W, H, 40, 102, 62, 106, 2, 0);
    grid[103 * W + 39] = grid[105 * W + 39] = grid[103 * W + 63] = grid[105 * W + 63] = 2;
    for (int sx = 41 + crt_shift; sx < 46 + crt_shift; sx++) grid[105 * W + sx] = 1;
    for (int sx = 57 + crt_shift; sx < 61 + crt_shift; sx++) grid[105 * W + sx] = 1;

    /* 6. Dog: x 44..58, y 92..104 — rounded body, 2 ear flaps, 2 dot eyes, 1 px tail. */
    int blink_per = 4000 + (int)(bt_h(601u) % 5001u);
    int blink = ((ms + (int)(bt_h(602u) % (uint32_t)blink_per)) % blink_per) < 250;
    int ear_per = 7000 + (int)(bt_h(603u) % 6001u);
    int twitch = ((ms + (int)(bt_h(604u) % (uint32_t)ear_per)) % ear_per) < 350;
    int wag_up = ((ms + (int)(bt_h(605u) % 1500u)) % 1500) < 750;

    for (int dy = 0; dy < 13; dy++) {
        for (int dx = 0; dx < 15; dx++) {
            char ch = BT_DOG[dy][dx];
            if (ch == '.') continue;
            int v = (int)(ch - '0');
            if (blink && (dy == 3 || dy == 4) && (dx == 5 || dx == 9)) v = 2;
            grid[(92 + dy) * W + (44 + dx)] = (uint8_t)v;
        }
    }
    if (twitch) {
        grid[93 * W + 45] = grid[93 * W + 46] = 1;
        grid[94 * W + 45] = 2;
        grid[97 * W + 45] = 0;
    }
    grid[(wag_up ? 99 : 100) * W + 57] = 1;

    /* 5 dust motes drifting inside the room, each with its own hash-derived speed and wrap. */
    static const int BT_MOTES[5][4] = {
        {18, 30, 9, 22},
        {35, 34, 10, 20},
        {4, 46, 14, 20},
        {46, 43, 12, 12},
        {66, 63, 10, 20},
    };
    for (int i = 0; i < 5; i++) {
        int x0 = BT_MOTES[i][0], y0 = BT_MOTES[i][1], w = BT_MOTES[i][2], h = BT_MOTES[i][3];
        int m_per = 900 + (int)(bt_h((uint32_t)(701 + i * 23)) % 1101u);
        int m_step = (ms + (int)(bt_h((uint32_t)(731 + i * 29)) % (uint32_t)m_per)) / m_per;
        int mx = x0 + (int)((bt_h((uint32_t)(i * 13 + 5)) + (uint32_t)(m_step / 3)) % (uint32_t)w);
        /* Python: ((_h(i*19+9) - m_step) % h) — signed remainder normalised to [0, h) */
        int64_t rem64 = (int64_t)bt_h((uint32_t)(i * 19 + 9)) - (int64_t)m_step;
        rem64 = ((rem64 % (int64_t)h) + (int64_t)h) % (int64_t)h;
        int my = y0 + (int)rem64;
        if (mx >= 0 && mx < W && my >= 0 && my < H && grid[my * W + mx] == 0) {
            grid[my * W + mx] = 2;
        }
    }
}


/* ---------------------------------------------------------------------- */
/* CITY — horizon_city.py port (#54)                                   */
/* ---------------------------------------------------------------------- */

static const double CITY_BAYER[4][4] = {
    {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}
};
static const double CITY_BG[8][3] = {
    {0, 9, 65}, {10, 18, 58}, {20, 29, 61}, {31, 41, 52},
    {42, 48, 60}, {56, 64, 54}, {65, 73, 60}, {74, 80, 64}
};
static const double CITY_FG[10][3] = {
    {0, 7, 72}, {8, 15, 63}, {15, 22, 55}, {24, 31, 69}, {32, 39, 59},
    {40, 46, 67}, {47, 56, 46}, {57, 63, 64}, {64, 72, 57}, {73, 80, 70}
};
static const double CITY_POD[4][3] = {
    {0, 23, 87}, {24, 46, 85}, {47, 63, 88}, {64, 80, 86}
};
/* (cy, sp, off, hw) */
static const double CITY_WISPS[3][4] = {
    {35.0, 0.85, 18.0, 14.0}, {45.0, -0.65, 55.0, 16.0}, {53.5, 1.05, 84.0, 13.0}
};

/* Python _block(): FG hit (0..9), POD hit (20..23), else -1. */
static int city_block(int ix, int iy)
{
    for (int bi = 0; bi < 10; bi++) {
        if (CITY_FG[bi][0] <= ix && ix < CITY_FG[bi][1] && iy >= (int)CITY_FG[bi][2]) return bi;
    }
    for (int bi = 0; bi < 4; bi++) {
        if (CITY_POD[bi][0] <= ix && ix < CITY_POD[bi][1] && iy >= (int)CITY_POD[bi][2]) return 20 + bi;
    }
    return -1;
}

static void gen_city(uint8_t *grid, int W, int H, double t)
{
    double sx = (double)W / 80.0, sy = (double)H / 120.0;
    for (int y = 0; y < H; y++) {
        double yy = (double)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0) {
            for (int x = 0; x < W; x++) row[x] = 0;
            continue;
        }
        const double *b_row = CITY_BAYER[y & 3];
        int iy = (int)yy;
        for (int x = 0; x < W; x++) {
            double xx = (double)x / sx;
            double b = (b_row[x & 3] + 0.5) / 16.0;
            int ix = (int)xx;
            if (iy == 100) {
                row[x] = (ix % 16 == 6) ? 2 : 1;
                continue;
            }
            if (yy > 100.0) {
                double depth = (yy - 100.0) / 19.0;
                double rip = wl_sin(yy * 1.55 - t * 0.78 + xx * 0.20);
                double cg = (47 <= ix && ix <= 56) || (15 <= ix && ix <= 22) || (64 <= ix && ix <= 72) ? 0.72 : 0.30;
                double v = (1.0 - depth * 0.85) * (cg + 0.40 * rip)
                           + (fabs(xx - 51.0) < 2.5 && rip > 0.35 && depth < 0.5 ? 0.95 : 0.0);
                row[x] = (uint8_t)wl_ramp(fmax(0.0, fmin(2.4, v)), b);
                continue;
            }
            if ((49 <= ix && ix <= 53 && 42 <= iy && iy < 46) || (ix == 51 && 36 <= iy && iy < 42)) {
                row[x] = iy <= 42 ? 1 : 0;
                continue;
            }
            if (fabs(xx - 51.0) <= 1.2 && fabs(yy - 35.0) <= 1.2) {
                double pulse = 0.5 + 0.5 * wl_sin(t * 1.05);
                if (ix == 51 && iy == 35) {
                    row[x] = pulse > 0.52 ? 3 : (pulse > 0.18 ? 2 : 1);
                    continue;
                }
                if (pulse > 0.68) {
                    row[x] = (uint8_t)wl_ramp(1.05 * pulse, b);
                    continue;
                }
            }
            int hit_fg = city_block(ix, iy);
            if (hit_fg >= 0) {
                double f_x0, f_x1, f_top;
                if (hit_fg < 20) {
                    f_x0 = CITY_FG[hit_fg][0]; f_x1 = CITY_FG[hit_fg][1]; f_top = CITY_FG[hit_fg][2];
                } else {
                    f_x0 = CITY_POD[hit_fg - 20][0]; f_x1 = CITY_POD[hit_fg - 20][1]; f_top = CITY_POD[hit_fg - 20][2];
                }
                int wx = ix - (int)f_x0 - 1, wy = iy - (int)f_top - 2;
                if (iy == (int)f_top || (ix == (int)f_x0 && iy < (int)f_top + 10)) {
                    row[x] = 1;
                } else if ((int)f_x0 + 1 <= ix && ix <= (int)f_x1 - 2 && (int)f_top + 2 <= iy && iy <= 96
                           && wx % 2 == 0 && wy % 3 == 0) {
                    uint32_t wh = wl_hash((uint32_t)(hit_fg * 37 + wx), (uint32_t)(wy * 23 + 11));
                    double per = 60.0 + (double)(wh % 120);
                    double duty = per * (0.42 + ((wh >> 8) & 3) * 0.09);
                    double ph = fmod(t + (double)((wh >> 10) % 180), per);
                    double fade = fmin(1.0, fmin(ph * 0.9, (duty - ph) * 0.9));
                    row[x] = ((wh & 15) < 4 && ph < duty)
                             ? ((fade > 0.55 ? ((wh >> 4 & 3) == 0 ? 3 : 2) : 1))
                             : 0;
                } else {
                    row[x] = 0;
                }
                continue;
            }
            bool bg_hit = false;
            for (int bi = 0; bi < 8; bi++) {
                if (CITY_BG[bi][0] <= ix && ix < CITY_BG[bi][1] && iy >= (int)CITY_BG[bi][2]) {
                    double v = iy == (int)CITY_BG[bi][2] ? 0.75 : (((ix + iy) & 1) == 0 ? 0.45 : 0.25);
                    row[x] = (uint8_t)wl_ramp(v + fmax(0.0, (yy - 74.0) * 0.045), b);
                    bg_hit = true;
                    break;
                }
            }
            if (bg_hit) continue;
            if ((xx - 20.2) * (xx - 20.2) + (yy - 26.5) * (yy - 26.5) <= 21.8
                && (xx - 21.7) * (xx - 21.7) + (yy - 26.1) * (yy - 26.1) > 19.6) {
                row[x] = 2;
                continue;
            }
            double haze = fmax(0.0, (yy - 28.0) / 38.0) * 1.55;
            for (int i = 0; i < 3; i++) {
                double cy0 = CITY_WISPS[i][0], sp = CITY_WISPS[i][1], off = CITY_WISPS[i][2], hw = CITY_WISPS[i][3];
                double dx_w = (xx - (fmod(off + t * sp, 108.0) - 14.0)) / hw;
                if (fabs(dx_w) < 1.0 && fabs(yy - cy0) < 3.0) {
                    haze += (1.0 - dx_w * dx_w) * exp(-pow((yy - cy0) / 1.8, 2.0)) * 0.72;
                }
            }
            row[x] = (uint8_t)wl_ramp(fmin(1.95, haze), b);
        }
    }
}
