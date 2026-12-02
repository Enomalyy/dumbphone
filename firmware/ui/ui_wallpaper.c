/*
 * ui_wallpaper.c — procedural HOME backgrounds (#54).
 *
 * Six reference designs (ARABIAN NIGHTS, CITY, EMBER, CINDERS, SERVERSHED,
 * BATTLESTATION), each a port of a Python generator, all drawing a coarse
 * virtual grid at 4 device px per cell (320x480 -> 80x120), colours from
 * UI_ROLE_* only, deterministic from a seed. The S3/host/WASM builds agree by
 * construction (no rand(), no reads of wall-clock beyond the seed; the anim
 * clock is an argument, so the still path is frozen).
 *
 * Honest simplification (recorded in the #54 issue comment): the picker is
 * a cycling row (NONE -> ARABIAN NIGHTS -> CITY -> EMBER -> CINDERS ->
 * SERVERSHED -> BATTLESTATION), not the sketch's 1:4 thumbnail grid;
 * ui_wallpaper_tick() enforces model_settings()->wallpaper_animate directly.
 */
#include "ui_wallpaper.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "hal/hal_mem.h"      /* DP_BIG_BSS (PSRAM on S3) */
#include "model/dp_mem_budget.h"   /* region-tagged canvas allocation (audit B1) */
#include "model/settings.h"   /* the one home for user-configurable state */
#include "ui/ui_geometry.h"   /* ui_geom_w/h (runtime panel size) */
#include "ui/ui_theme.h"      /* ui_color(UI_ROLE_*) */

/* ------------------------------------------------------------------ */
/* Grid + canvas                                                       */
/* ------------------------------------------------------------------ */

#define WL_CELL_PX   4                    /* device px per virtual cell */

static lv_obj_t *g_canvas;
static uint8_t  *g_buf;        /* w*h*2, owned here */
static int       g_buf_w, g_buf_h;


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
}

/* 4px per cell at 320x480 = 80x120; smaller panels get a smaller grid. */
static int cell_w(int w) { return w / WL_CELL_PX; }
static int cell_h(int h) { return h / WL_CELL_PX; }

/* ---------------------------------------------------------------------- */
/* #54 shared integer grid helpers (Q1.15f sine table, grid hash)        */
/* ---------------------------------------------------------------------- */

static uint32_t wl_hash(uint32_t a, uint32_t b)
{
    /* Python _hash(): all uint32, wraps mod 2^32. */
    uint32_t x = (a * 0x9E3779B9u) ^ (b * 0x85EBCA6Bu) ^ 0x27D4EB2Fu;
    x = (x ^ (x >> 16)) * 0x7FEB352Du;
    return (x ^ (x >> 15)) * 0x846CA68Bu ^ (x >> 16);
}

#define WL_SIN_N 256
static int16_t s_sin[WL_SIN_N];
static bool s_sin_ready = false;

static void wl_sin_init(void)
{
    if (s_sin_ready) return;
    for (int i = 0; i < WL_SIN_N; i++) {
        s_sin[i] = (int16_t)floorf(sinf(2.0f * 3.14159265358979323846f * (float)i / (float)WL_SIN_N) * 32767.0f + 0.5f);
    }
    s_sin_ready = true;
}

/* 256-entry signed Q1.15f sine table lookup (the Python's _sin, identical). */
static float wl_sin(float x)
{
    wl_sin_init();
    float w = fmodf(x, 6.28318530717958647692f);
    if (w < 0.0f) w += 6.28318530717958647692f;
    uint32_t idx = (uint32_t)(w * (WL_SIN_N / 6.28318530717958647692f)) & 0xFFu;
    return (float)s_sin[idx] / 32767.0f;
}

static float wl_cos(float x) { return wl_sin(x + 1.57079632679489661923f); }

/* Python _ramp(): 4-level dither ramp (0..3). */
static int wl_ramp(float v, float b)
{
    if (v <= 0.0f) return 0;
    if (v < 1.0f) return (v > b) ? 1 : 0;
    if (v < 2.0f) return (v - 1.0f > b) ? 2 : 1;
    return (v - 2.0f > b) ? 3 : 2;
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
static const float AUR_FAR_P[AUR_FAR][4] = {
    {16.0f, 56.0f, 0.70f, 0.56f}, {47.0f, 63.0f, 0.62f, 0.72f}, {69.0f, 54.0f, 0.55f, 0.80f}
};
#define AUR_MID 3
static const float AUR_MID_P[AUR_MID][4] = {
    {7.0f, 74.0f, 0.68f, 0.50f}, {39.0f, 66.0f, 0.54f, 0.60f}, {73.0f, 71.0f, 0.56f, 0.72f}
};

/* returns (best y, best peak x0, best peak y0) for the best-matching layer. */
static void gen_city(uint8_t *grid, int W, int H, float t);
static void gen_ember(uint8_t *grid, int W, int H, float t);
static void gen_cinders(uint8_t *grid, int W, int H, float t);
static void gen_servershed(uint8_t *grid, int W, int H, float t);
static void gen_battlestation(uint8_t *grid, int W, int H, float t);
static void aur_ridge(float xx, const float peaks[][4], int n, float freq,
                      float (*fn)(float), float *out_y, float *out_x0, float *out_y0)
{
    float best = 999.0f;
    float win_x0 = peaks[0][0], win_y0 = peaks[0][1];
    for (int i = 0; i < n; i++) {
        float hy = peaks[i][1] + fabsf(xx - peaks[i][0]) * (xx < peaks[i][0] ? peaks[i][2] : peaks[i][3])
                    + fn(xx * freq + peaks[i][0]);
        if (hy < best) { best = hy; win_x0 = peaks[i][0]; win_y0 = peaks[i][1]; }
    }
    *out_y = best; *out_x0 = win_x0; *out_y0 = win_y0;
}

/* Stack budget: ESP32-S3's ui_task runs on an 8,192 B FreeRTOS stack
 * (main/main.c). The 9 original double[160] column arrays alone were 11,520 B
 * (3.3 KB over the entire task stack); with hoisted per-column trig terms the
 * scratch is 16 * 160 * 4 = 10,240 B now (float, roadmap §4 item 6). Keeping
 * it in file-static DP_BIG_BSS puts it in PSRAM on S3 (0 B stack, 0 B internal
 * SRAM); wallpapers are only ever drawn from the single UI thread. */
#define AUR_MAX_W 160
static DP_BIG_BSS struct {
    float xx[AUR_MAX_W];
    float hl[AUR_MAX_W];
    float lake_y[AUR_MAX_W];
    float lake_mod[AUR_MAX_W];
    float m_y[AUR_MAX_W], m_x0[AUR_MAX_W], m_y0[AUR_MAX_W];
    float f_y[AUR_MAX_W], f_x0[AUR_MAX_W], f_y0[AUR_MAX_W];
    float h1[AUR_MAX_W], base_y1[AUR_MAX_W], ray1[AUR_MAX_W], mod1[AUR_MAX_W];
    float base_y2[AUR_MAX_W], ray2[AUR_MAX_W];
} s_aur;

static void gen_aurora(uint8_t *grid, int W, int H, float t)
{
    if (W <= 0 || H <= 0) return;
    if (W > AUR_MAX_W) {
        memset(grid, 0, (size_t)W * (size_t)H);
        return;
    }
    float sx = (float)W / 80.0f, sy = (float)H / 120.0f;

    for (int x = 0; x < W; x++) {
        float xx = (float)x / sx;
        float tree = 1.6f * fabsf(wl_sin(xx * 1.15f));
        float hl_l = xx < 27.0f ? (90.0f + powf(xx / 25.0f, 1.7f) * 16.0f + tree) : 999.0f;
        float hl_r = xx > 53.0f ? (89.0f + powf((80.0f - xx) / 24.0f, 1.7f) * 16.0f + tree) : 999.0f;
        s_aur.xx[x] = xx;
        s_aur.hl[x] = fminf(hl_l, hl_r);
        s_aur.lake_y[x] = 100.0f + 0.8f * wl_sin(xx * 0.09f);
        s_aur.lake_mod[x] = 0.55f + 0.60f * (0.55f + 0.45f * wl_sin(xx * 0.12f - t * 0.34f));
        aur_ridge(xx, AUR_MID_P, AUR_MID, 0.21f, wl_sin, &s_aur.m_y[x], &s_aur.m_x0[x], &s_aur.m_y0[x]);
        aur_ridge(xx, AUR_FAR_P, AUR_FAR, 0.19f, wl_cos, &s_aur.f_y[x], &s_aur.f_x0[x], &s_aur.f_y0[x]);
        s_aur.h1[x] = 15.5f + 5.5f * wl_sin(xx * 0.12f - t * 0.24f);
        s_aur.base_y1[x] = 49.0f + 5.0f * wl_sin(xx * 0.075f - t * 0.30f) + 2.3f * wl_cos(xx * 0.16f + t * 0.20f);
        s_aur.ray1[x] = 0.52f + 0.48f * wl_sin(xx * 0.48f - t * 0.52f + 1.5f * wl_sin(xx * 0.11f + t * 0.22f));
        s_aur.mod1[x] = 0.78f + 0.22f * wl_sin(xx * 0.09f - t * 0.36f + 1.0f);
        if (xx < 50.0f) {
            s_aur.base_y2[x] = 36.5f + 3.5f * wl_sin(xx * 0.11f + t * 0.26f + 2.0f);
            s_aur.ray2[x] = 0.45f + 0.55f * (0.5f + 0.5f * wl_sin(xx * 0.58f + t * 0.42f));
        }
    }

    for (int y = 0; y < H; y++) {
        float yy = (float)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0f) {
            memset(row, 0, (size_t)W);
            continue;
        }
        const int *b_row = WL_BAYER[y & 3];
        for (int x = 0; x < W; x++) {
            float xx = s_aur.xx[x];
            float b = (b_row[x & 3] + 0.5f) / 16.0f;
            if (yy >= s_aur.hl[x]) {
                row[x] = (yy - s_aur.hl[x] < 1.1f && b < 0.6f) ? 1 : 0;
                continue;
            }
            if (yy >= s_aur.lake_y[x]) {
                float depth = (yy - s_aur.lake_y[x]) / 20.0f;
                float rip = wl_sin(yy * 1.5f - t * 0.78f + xx * 0.14f);
                float v = (1.0f - depth * 0.82f) * (s_aur.lake_mod[x] + 0.38f * rip);
                if (fabsf(xx - 63.2f) < 3.0f && rip > 0.25f && depth < 0.55f) v += 1.0f;
                row[x] = (uint8_t)wl_ramp(fminf(2.45f, fmaxf(0.0f, v)), b);
                continue;
            }
            if (yy >= s_aur.m_y[x]) {
                float dy = yy - s_aur.m_y[x];
                float mist = fmaxf(0.0f, (yy - 94.5f) * 0.22f);
                bool lit = xx >= s_aur.m_x0[x] + 2.0f * wl_sin((yy - s_aur.m_y0[x]) * 0.15f + s_aur.m_x0[x]) + (yy - s_aur.m_y0[x]) * 0.14f;
                float v = lit ? (1.95f - dy * 0.05f - mist) : (0.42f - dy * 0.025f);
                row[x] = (dy < 1.1f) ? (lit ? 2 : 1) : (uint8_t)wl_ramp(fmaxf(lit ? 0.08f : 0.0f, v), b);
                continue;
            }
            if (yy >= s_aur.f_y[x]) {
                float dy = yy - s_aur.f_y[x];
                float mist = fmaxf(0.0f, (yy - (s_aur.m_y[x] - 5.0f)) * 0.24f);
                bool lit = xx >= s_aur.f_x0[x] - (yy - s_aur.f_y0[x]) * 0.12f + 1.5f * wl_sin((yy - s_aur.f_y0[x]) * 0.16f);
                row[x] = (dy < 1.0f) ? (lit ? 2 : 1)
                    : (uint8_t)wl_ramp(fmaxf(0.0f, (lit ? (1.42f - dy * 0.04f) : (0.62f - dy * 0.03f)) - mist), b);
                continue;
            }
            float d_moon = (xx - 63.2f) * (xx - 63.2f) + (yy - 25.5f) * (yy - 25.5f);
            float d_cut = (xx - 65.1f) * (xx - 65.1f) + (yy - 24.8f) * (yy - 24.8f);
            if (d_moon <= 17.5f && d_cut > 15.2f) {
                row[x] = (d_moon <= 11.5f && d_cut > 18.8f) ? 3 : 2;
                continue;
            }
            float val = 0.0f;
            float h1 = s_aur.h1[x];
            float dy1 = s_aur.base_y1[x] - yy;
            if (-2.4f < dy1 && dy1 < h1) {
                float ray1 = s_aur.ray1[x];
                float prof1 = dy1 < 0.0f ? expf(-0.55f * dy1 * dy1) : powf(1.0f - dy1 / h1, 1.4f);
                val = (prof1 * (0.48f + 0.52f * ray1) + 0.72f * expf(-powf((dy1 - 0.8f) / 1.7f, 2.0f)) * ray1)
                      * s_aur.mod1[x] * 2.55f;
            }
            if (xx < 50.0f) {
                float dy2 = s_aur.base_y2[x] - yy;
                if (-2.0f < dy2 && dy2 < 11.5f) {
                    float tap = fminf(1.0f, (50.0f - xx) / 13.0f) * fminf(1.0f, fmaxf(0.0f, (yy - 18.5f) / 5.0f));
                    float prof2 = dy2 < 0.0f ? expf(-0.7f * dy2 * dy2) : powf(1.0f - dy2 / 11.5f, 1.55f);
                    val = fmaxf(val, prof2 * s_aur.ray2[x] * tap * 2.15f);
                }
            }
            if (yy < 22.0f) val *= fmaxf(0.0f, (yy - 18.0f) / 4.0f);
            if (d_moon < 38.0f) val *= fmaxf(0.0f, (d_moon - 20.0f) / 18.0f);
            if (val > 0.12f) {
                row[x] = (uint8_t)wl_ramp(fminf(2.90f, val), b);
                continue;
            }
            int gx_ = (int)xx / 11;
            int gy_ = (int)yy / 9;
            uint32_t sh = wl_hash((uint32_t)(gx_ + 3), (uint32_t)(gy_ + 7));
            if ((sh & 7) < 4 && d_moon > 34.0f
                && (int)xx == gx_ * 11 + 2 + (int)((sh >> 4) % 7)
                && (int)yy == gy_ * 9 + 2 + (int)((sh >> 9) % 5)
                && yy >= 19.0f) {
                float tw = wl_sin(t * (0.42f + ((sh >> 14) & 7) * 0.04f) + (sh & 31));
                row[x] = tw > 0.70f ? 2 : (tw > -0.55f ? 1 : 0);
            } else {
                row[x] = 0;
            }
        }
    }
}

void ui_wallpaper_render_grid(int type, uint8_t *grid, int w, int h, float t)
{
    if (!grid || w <= 0 || h <= 0) return;
    switch (type) {
    case UI_WP_ARABIAN_NIGHTS: gen_aurora(grid, w, h, t); break;
    case UI_WP_CITY:           gen_city(grid, w, h, t); break;
    case UI_WP_EMBER:          gen_ember(grid, w, h, t); break;
    case UI_WP_CINDERS:        gen_cinders(grid, w, h, t); break;
    case UI_WP_SERVERSHED:     gen_servershed(grid, w, h, t); break;
    case UI_WP_BATTLESTATION:  gen_battlestation(grid, w, h, t); break;
    default:                   memset(grid, 0, (size_t)w * (size_t)h); break;
    }
}

uint32_t ui_wallpaper_grid_hash_type(int type, float t, uint32_t seed)
{
    (void)seed;   /* #54 designs are seed-invariant by design */
    if (!ui_wallpaper_valid(type) || type == UI_WP_NONE) return 0;
    static DP_BIG_BSS uint8_t grid[80 * 120];
    ui_wallpaper_render_grid(type, grid, 80, 120, t);
    return wl_grid_hash(grid, 80, 120);
}

uint32_t ui_wallpaper_grid_hash(float t, uint32_t seed)
{
    return ui_wallpaper_grid_hash_type(UI_WP_ARABIAN_NIGHTS, t, seed);
}

/* ---------------------------------------------------------------------- */
/* Canvas plumbing                                                     */
/* ---------------------------------------------------------------------- */

static void ensure_canvas(lv_obj_t *home_root)
{
    if (!home_root) return;
    int w = ui_geom_w();
    int h = ui_content_h();   /* same box Home uses */
    if (h <= 0) h = ui_geom_h();
    if (w <= 0 || h <= 0) return;
    if (g_canvas && lv_obj_get_parent(g_canvas) == home_root && g_buf_w == w && g_buf_h == h) {
        return;
    }
    if (g_canvas) { lv_obj_del(g_canvas); g_canvas = NULL; }
    if (g_buf) {
        dp_mem_free(g_buf);
        g_buf = NULL;
    }
    uint32_t stride = lv_draw_buf_width_to_stride((uint32_t)w, LV_COLOR_FORMAT_RGB565);
    if (stride < (uint32_t)w * 2u) stride = (uint32_t)w * 2u;
    g_buf = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_UI, (size_t)h * (size_t)stride);
    if (!g_buf) return;
    memset(g_buf, 0, (size_t)h * (size_t)stride);
    g_buf_w = w; g_buf_h = h;
    g_canvas = lv_canvas_create(home_root);
    if (!g_canvas) { dp_mem_free(g_buf); g_buf = NULL; g_buf_w = 0; g_buf_h = 0; return; }
    lv_canvas_set_buffer(g_canvas, g_buf, w, h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(g_canvas, 0, 0);
    lv_obj_move_to_index(g_canvas, 0);   /* behind the widgets */
    lv_obj_remove_flag(g_canvas, LV_OBJ_FLAG_CLICKABLE);
}

lv_obj_t *ui_wallpaper_attach(lv_obj_t *home_root)
{
    if (!home_root) return NULL;
    ensure_canvas(home_root);
    /* The buffer is freshly created or was reused by a prior attach —
     * either way the caller re-draws the frame itself. */
    if (g_canvas) lv_obj_clear_flag(g_canvas, LV_OBJ_FLAG_HIDDEN);
    return g_canvas;
}

/* Hide the canvas — and RELEASE it (the m4-R3 decision: the 267 KB RGB565
 * buffer must not pin PSRAM while the design is NONE, the steady state of
 * most boots). The canvas and its buffer are re-created on the first design
 * preview, accepting the 2 app allocations (lv_canvas_create + dp_psram_alloc)
 * at that moment; per-scene ceilings record the real cost. Idempotent. */
void ui_wallpaper_hide(void)
{
    if (g_canvas) {
        if (lv_obj_is_valid(g_canvas)) {
            lv_obj_del(g_canvas);
        }
        g_canvas = NULL;
    }
    if (g_buf) {
        dp_mem_free(g_buf);
        g_buf = NULL;
    }
    g_buf_w = 0;
    g_buf_h = 0;
}

static void fill_u16_span(uint16_t *dst, int n, uint16_t val)
{
    for (int i = 0; i < n; i++) dst[i] = val;
}

static void draw_canvas_full(uint32_t seed, uint32_t now)
{
    (void)seed;
    ui_wp_type_t wt = ui_wallpaper_get();
    if (!g_canvas || wt == UI_WP_NONE) return;
    lv_draw_buf_t *db = lv_canvas_get_draw_buf(g_canvas);
    if (!db || !db->data) return;

    int gx = cell_w(g_buf_w), gy = cell_h(g_buf_h);
    /* Full-grid generation per draw into one shared PSRAM BSS buffer (only one
     * wallpaper type is active at a time), then direct RGB565 scanline blit. */
    static DP_BIG_BSS uint8_t full_grid[160 * 240];
    bool full_ok = (gx > 0 && gy > 0 && gx * gy <= (int)sizeof(full_grid)
                    && ui_wallpaper_valid((int)wt));
    if (full_ok) {
        ui_wallpaper_render_grid((int)wt, full_grid, gx, gy, (float)now / 1000.0f);
    }

    const uint16_t pal565[4] = {
        lv_color_to_u16(ui_color(UI_ROLE_GROUND)),
        lv_color_to_u16(ui_color(UI_ROLE_BORDER)),
        lv_color_to_u16(ui_color(UI_ROLE_TEXT_DIM)),
        lv_color_to_u16(ui_color(UI_ROLE_ACCENT)),
    };
    uint32_t stride = db->header.stride;
    uint8_t *base = db->data;
    size_t row_bytes = (size_t)g_buf_w * sizeof(uint16_t);

    if (full_ok) {
        int px_covered = gx * WL_CELL_PX;
        int px_rem = g_buf_w - px_covered;
        for (int y = 0; y < gy; y++) {
            const uint8_t *src = &full_grid[y * gx];
            uint16_t *row0 = (uint16_t *)(base + (size_t)(y * WL_CELL_PX) * stride);
            for (int x = 0; x < gx; x++) {
                uint16_t c = pal565[src[x] & 3u];
                uint16_t *p = &row0[x * WL_CELL_PX];
                p[0] = c; p[1] = c; p[2] = c; p[3] = c;
            }
            if (px_rem > 0) {
                fill_u16_span(&row0[px_covered], px_rem, pal565[0]);
            }
            for (int dy = 1; dy < WL_CELL_PX; dy++) {
                memcpy(base + (size_t)(y * WL_CELL_PX + dy) * stride, row0, row_bytes);
            }
        }
        /* Fill any trailing pixel rows (e.g. rows 416..417 of 418 px content). */
        for (int py = gy * WL_CELL_PX; py < g_buf_h; py++) {
            fill_u16_span((uint16_t *)(base + (size_t)py * stride), g_buf_w, pal565[0]);
        }
    } else {
        for (int py = 0; py < g_buf_h; py++) {
            fill_u16_span((uint16_t *)(base + (size_t)py * stride), g_buf_w, pal565[0]);
        }
    }

    lv_draw_buf_flush_cache(db, NULL);
    lv_obj_invalidate(g_canvas);
}

void ui_wallpaper_redraw(void)
{
    draw_canvas_full(seed_day(), 0u);   /* static still: frozen time */
}

static const char *name_for(ui_wp_type_t t)
{
    switch (t) {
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

/* The selector's candidate (#stage 3): rendered by every draw path while the
 * page is open, never written to the model. -1 = no preview. */
static int g_preview = -1;

void ui_wallpaper_set_preview(int type)
{
    if (!ui_wallpaper_valid(type)) return;
    g_preview = type;
}

void ui_wallpaper_clear_preview(void)
{
    g_preview = -1;
}

ui_wp_type_t ui_wallpaper_get(void)
{
    return (ui_wp_type_t)(g_preview >= 0 ? g_preview
                                         : (int)model_settings()->wallpaper);
}

bool ui_wallpaper_valid(int type)
{
    return type == UI_WP_NONE
        || (type >= UI_WP_ARABIAN_NIGHTS && type <= UI_WP_BATTLESTATION);
}

int ui_wallpaper_next(int type)
{
    /* Cycling row: NONE -> ARABIAN NIGHTS -> CITY -> EMBER -> CINDERS ->
     * SERVERSHED -> BATTLESTATION -> NONE. Old (retired) ids are never valid. */
    static const int order[] = {
        UI_WP_NONE, UI_WP_ARABIAN_NIGHTS, UI_WP_CITY, UI_WP_EMBER,
        UI_WP_CINDERS, UI_WP_SERVERSHED, UI_WP_BATTLESTATION
    };
    const int n = (int)(sizeof(order) / sizeof(order[0]));
    for (int i = 0; i < n; i++) {
        if (order[i] == type) {
            return order[(i + 1) % n];
        }
    }
    return UI_WP_NONE;
}

int ui_wallpaper_prev(int type)
{
    static const int order[] = {
        UI_WP_NONE, UI_WP_ARABIAN_NIGHTS, UI_WP_CITY, UI_WP_EMBER,
        UI_WP_CINDERS, UI_WP_SERVERSHED, UI_WP_BATTLESTATION
    };
    const int n = (int)(sizeof(order) / sizeof(order[0]));
    for (int i = 0; i < n; i++) {
        if (order[i] == type) {
            return order[(i + n - 1) % n];
        }
    }
    return UI_WP_NONE;
}

void ui_wallpaper_set(int type)
{
    if (!ui_wallpaper_valid(type)) return;
    model_settings_set_wallpaper((uint8_t)type);
}

uint32_t ui_wallpaper_seed(void) { return seed_day(); }

void ui_wallpaper_tick(uint32_t now_ms, int max_rects, int rects[][4], int *n_out)
{
    if (n_out) *n_out = 0;
    if (!model_settings()->wallpaper_animate) return;
    if (!g_canvas || ui_wallpaper_get() == UI_WP_NONE) return;

    int gx = cell_w(g_buf_w), gy = cell_h(g_buf_h);
    uint32_t seed = seed_day();

    ui_wp_type_t wt2 = ui_wallpaper_get();
    if (wt2 == UI_WP_ARABIAN_NIGHTS || wt2 == UI_WP_CITY || wt2 == UI_WP_EMBER || wt2 == UI_WP_CINDERS || wt2 == UI_WP_SERVERSHED || wt2 == UI_WP_BATTLESTATION) {
        /* Full-canvas redraw on any tick: the designs animate their own
         * state, so a frame of cells can never be known-identical ahead of
         * time. The changed region is the whole canvas — honest. */
        draw_canvas_full(seed, now_ms);
        if (max_rects > 0 && rects && n_out) {
            rects[0][0] = 0; rects[0][1] = 0;
            rects[0][2] = gx; rects[0][3] = gy;
            *n_out = 1;
        }
        return;
    }

}

/* ---------------------------------------------------------------------- */
/* EMBER — automata_ember.py port (#54)                                  */
/* ---------------------------------------------------------------------- */

static DP_BIG_BSS struct {
    float bump[AUR_MAX_W];
    float coal[AUR_MAX_W];
} s_ember;

static void gen_ember(uint8_t *grid, int W, int H, float t)
{
    if (W <= 0 || H <= 0) return;
    float sx = (float)W / 80.0f, sy = (float)H / 120.0f;
    bool col_ok = (W <= AUR_MAX_W);
    if (col_ok) {
        for (int x = 0; x < W; x++) {
            float xx = (float)x / sx;
            float wob = 4.0f * wl_sin(xx * 0.075f + t * 0.22f)
                         + 2.2f * wl_cos(xx * 0.14f - t * 0.17f);
            s_ember.bump[x] = 6.5f * expf(-powf((xx - 40.0f) / 28.0f, 2.0f)) - wob;
            s_ember.coal[x] = 0.32f * fmaxf(0.0f, wl_sin(xx * 0.19f + t * 0.52f));
        }
    }
    for (int y = 0; y < H; y++) {
        float yy = (float)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0f) {
            memset(row, 0, (size_t)W);
            continue;
        }
        const int *b_row = WL_BAYER[y & 3];
        float coal_y = fmaxf(0.0f, (yy - 108.0f) / 12.0f);
        for (int x = 0; x < W; x++) {
            float b = (b_row[x & 3] + 0.5f) / 16.0f;
            float bump_x, coal_x;
            if (col_ok) {
                bump_x = s_ember.bump[x];
                coal_x = s_ember.coal[x];
            } else {
                float xx = (float)x / sx;
                float wob = 4.0f * wl_sin(xx * 0.075f + t * 0.22f)
                             + 2.2f * wl_cos(xx * 0.14f - t * 0.17f);
                bump_x = 6.5f * expf(-powf((xx - 40.0f) / 28.0f, 2.0f)) - wob;
                coal_x = 0.32f * fmaxf(0.0f, wl_sin(xx * 0.19f + t * 0.52f));
            }
            float g = (yy - 44.0f + bump_x) / 76.0f;
            if (g <= 0.0f) {
                row[x] = 0;
            } else {
                float coal = coal_x * coal_y;
                row[x] = (uint8_t)wl_ramp(fminf(1.42f, powf(g, 1.35f) * 1.25f + coal), b);
            }
        }
    }
    for (int i = 0; i < 34; i++) {
        uint32_t h1 = wl_hash((uint32_t)i, 1u);
        uint32_t h2 = wl_hash((uint32_t)i, 2u);
        float per = 18.0f + (float)(h1 % 13u);
        float u = fmodf(t + (float)(h2 % 240u) * 0.15f, per) / per;
        float ey = 117.5f - u * (86.0f + (float)((h1 >> 8) % 11u));
        if (ey < 20.0f) continue;
        float sway = (2.2f + (float)(i & 3) * 0.6f)
                      * wl_sin(t * (0.40f + (float)(i % 5) * 0.06f) + (float)(h1 & 31u));
        float ex = 12.0f + (float)((h1 >> 16) % 57u)
                    + ((float)((h2 >> 8) & 1u) * 2.0f - 1.0f) * u * 7.5f + sway;
        float life = fminf(1.0f, fminf(u / 0.12f, (1.0f - u) / 0.26f))
                      * fminf(1.0f, (ey - 19.0f) / 5.0f);
        float amp, rad;
        if (i < 10) {
            float flick = powf(fmaxf(0.0f, wl_sin(t * (0.65f + (float)i * 0.07f) + (float)i * 2.1f)), 1.3f);
            amp = life * (0.45f + 1.05f * flick) * 2.85f;
            rad = 4.2f;
        } else {
            amp = life * (0.68f + 0.32f * wl_sin(t * (0.50f + (float)(i & 3) * 0.10f) + (float)i * 1.7f)) * 2.25f;
            rad = 2.2f;
        }
        if (amp < 0.2f) continue;
        int x0 = fmaxf(0.0f, (float)(int)((ex - rad) * sx));
        int x1 = fminf((float)(W - 1), (float)((int)((ex + rad) * sx) + 1));
        int y0 = fmaxf((int)(18.0f * sy), (int)((ey - rad) * sy));
        int y1 = fminf(H - 1, (int)((ey + rad + 1.4f) * sy) + 1);
        for (int py = y0; py <= y1; py++) {
            float yy = (float)py / sy;
            float dy = (yy - ey) * (yy > ey ? 0.70f : 1.0f);
            for (int pxi = x0; pxi <= x1; pxi++) {
                float xx = (float)pxi / sx;
                float d = 0.65f * hypotf(xx - ex, dy) + 0.35f * (fabsf(xx - ex) + fabsf(dy));
                if (d < rad) {
                    float ev = amp * powf(1.0f - d / rad, 1.3f);
                    float b = (WL_BAYER[py & 3][pxi & 3] + 0.5f) / 16.0f;
                    int c = (d < 1.15f && amp > 2.2f)
                            ? 3
                            : wl_ramp(fminf(2.92f, ev), b);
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

static float cinders_unit(uint32_t a, uint32_t b)
{
    return (float)(cinders_hash(a, b) & 16777215u) / 16777216.0f;
}

typedef struct {
    int   i, stages, max_sz, shape2, peak_col;
    float vy_ps, per, phase, omega, phi;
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

/* static specs: 108 embers (30+16+22+26+14 = 108) */
#define CIN_SPECS_N 108
static DP_BIG_BSS cinders_spec_t cinders_specs[CIN_SPECS_N];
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
            float r1 = cinders_unit((uint32_t)i, 1u);
            float r2 = cinders_unit((uint32_t)i, 2u);
            float r3 = cinders_unit((uint32_t)i, 3u);
            float r4 = cinders_unit((uint32_t)i, 4u);
            int max_sz, shape2, peak_col, st_off;
            float vy_pf, per;
            int hero_idx = cinders_hero_idx(i);
            if (hero_idx >= 0) {
                max_sz = 3; shape2 = 0;
                vy_pf = 0.25f + 0.10f * r1;
                per = 6.9f + 0.3f * r2;
            } else if ((g_idx == 0 && k < 18) || (g_idx == 1 && k < 8)
                       || (g_idx == 2 && k < 5) || (g_idx == 3 && k < 3)) {
                max_sz = 2;
                vy_pf = 0.36f + 0.28f * r1;
                per = (stages <= 2) ? (4.5f + 3.4f * r2) : (6.6f + 2.0f * r2);
                if (stages == 1) shape2 = (k % 2 == 0) ? 0 : 2;
                else shape2 = (i & 1) ? 1 : 2;
            } else {
                max_sz = 1; shape2 = 1;
                if (stages == 1) { vy_pf = 0.64f + 0.14f * r1; per = 4.4f + 1.8f * r2; }
                else if (stages == 2) { vy_pf = 0.68f + 0.20f * r1; per = 5.8f + 2.5f * r2; }
                else if (stages == 3) { vy_pf = 0.78f + 0.20f * r1; per = 6.8f + 2.0f * r2; }
                else if (stages == 5) { vy_pf = 0.88f + 0.18f * r1; per = 7.6f + 1.2f * r2; }
                else { vy_pf = 0.99f + 0.11f * r1; per = 8.1f + 0.9f * r2; }
            }
            int accent_idx = cinders_accent_idx(i);
            float sub;
            if (accent_idx >= 0) {
                sub = accent_idx / 8.0f + 0.03f * (r3 - 0.5f); sub -= floorf(sub);
                st_off = 0; peak_col = 3;
            } else {
                sub = (float)k / (float)cnt + 0.18f * (r3 - 0.5f); sub -= floorf(sub);
                st_off = k % stages;
                if (stages == 1) peak_col = (k % 2 == 1) ? 1 : 2;
                else if (stages >= 5) peak_col = (k % 3 == 0) ? 1 : 2;
                else peak_col = (k % 4 == 0) ? 1 : 2;
            }
            float phase = (st_off + sub) * per;
            float omega = 0.56f + 0.46f * r4;
            float phi = cinders_unit((uint32_t)i, 5u) * 6.283185307179586f;
            cinders_specs[i] = (cinders_spec_t){i, stages, max_sz, shape2, peak_col,
                                              vy_pf * 2.0f, per, phase, omega, phi};
            i++;
        }
    }
    cinders_specs_ready = true;
}

static void gen_cinders(uint8_t *grid, int W, int H, float t)
{
    cinders_specs_init();
    int gy = H - 6; if (gy < 0) gy = 0;
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= gy) ? 1 : 0;
        for (int x = 0; x < W; x++) grid[y * W + x] = fill;
    }
    if (W < 8 || H < 24) return;

    int top_y = H < 18 ? H : 18;
    float sx = (float)W / 80.0f, sy = (float)H / 120.0f;

    for (int i = 0; i < CIN_SPECS_N; i++) {
        const cinders_spec_t *sp = &cinders_specs[i];
        int stages = sp->stages, max_sz = sp->max_sz, shape2 = sp->shape2,
            peak_col = sp->peak_col;
        float vy_ps = sp->vy_ps, per = sp->per, phase = sp->phase,
               omega = sp->omega, phi = sp->phi;

        float tot = (t + phase) / per;
        float cyc_d = floorf(tot);
        int cyc = (int)cyc_d;
        float u = tot - cyc_d;
        if (u < 0.04f || u > 0.96f) continue;
        float env = wl_sin(((u - 0.04f) / 0.92f) * 3.14159265358979323846f);

        int st = cyc % stages;
        int journey = cyc / stages;
        uint32_t j_seed = (uint32_t)((uint32_t)journey * 0x517CC1B7u);
        float rx = cinders_unit((uint32_t)(sp->i * 131 + 7), j_seed);

        int xj;
        if (max_sz == 3) {
            int lane = cinders_hero_idx(sp->i);
            int lw = (W - 12) / 4; if (lw < 1) lw = 1;
            xj = 6 + lane * lw + (int)(rx * lw);
        } else if (stages == 1) {
            int zone = (sp->i + journey * 2) % 5;
            float zw = (W - 6) / 5.0f; if (zw < 1.0f) zw = 1.0f;
            xj = 3 + (int)(zone * zw + rx * zw);
        } else if (cinders_unit((uint32_t)(sp->i * 53 + 3), j_seed) < 0.38f) {
            int x14 = (int)(14.0f * sx);
            xj = (int)(7.0f * sx)
               + (int)(rx * fmaxf(1.0f, (float)(W - x14)));
        } else {
            int n = W - 4; if (n < 1) n = 1;
            xj = 2 + (int)(rx * n);
        }
        /* NOTE: Python used max(1, W - int(14*sx)) for the int case; kept as */
        /* the same; W-4 path kept equivalent. */

        int eddy = 0;
        for (int s_idx = 1; s_idx <= st; s_idx++) {
            eddy += (int)((cinders_unit((uint32_t)(sp->i * 97 + s_idx * 13), j_seed) - 0.5f)
                          * 14.0f * sx);
        }
        int x0 = xj + eddy;
        if (x0 < 2) x0 = 2;
        if (x0 > W - 3) x0 = W - 3;

        float ry = cinders_unit((uint32_t)(sp->i * 71 + 11), j_seed);
        float y_base;
        if (stages == 1) {
            if (peak_col == 1) y_base = (float)gy + (1.5f - ry * 2.3f) * sy;
            else               y_base = (float)gy + (3.2f - ry * 3.6f) * sy;
        } else {
            y_base = (float)gy + (2.6f - ry * 3.0f) * sy;
        }

        float y = y_base - (st * 0.94f + (u - 0.04f)) * per * vy_ps * sy;
        int iy = (int)y;
        if (iy < top_y || iy >= H - 1) continue;

        float sw = wl_sin(t * omega + phi);
        int dx = (sw > 0.5f) ? 1 : (sw < -0.5f ? -1 : 0);
        int ix = x0 + dx;
        if (ix < 1) ix = 1;
        if (ix > W - 2) ix = W - 2;

        float alt = (y / sy - 22.0f) / 56.0f;
        if (alt < 0.32f) alt = 0.32f;
        if (alt > 1.0f) alt = 1.0f;
        float val = env * alt;

        int col;
        if (peak_col == 3 && val > 0.50f) col = 3;
        else if (peak_col >= 2 && val > 0.44f) col = 2;
        else col = 1;

        if (iy >= gy && col == 1) continue;

        if (col == 3 && max_sz == 3 && val > 0.58f && iy <= H - 4) {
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
        } else if (max_sz >= 2 && val > 0.42f) {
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

/* Shared 80x120 room scratch for non-canonical panel widths or extreme heights
 * (<96 or >120), kept in PSRAM BSS off the 8,192 B UI task stack. */
static DP_BIG_BSS uint8_t s_room_scratch[80 * 120];

static void sample_room_grid(uint8_t *dst, int W, int H, const uint8_t *src, int sw, int sh)
{
    for (int y = 0; y < H; y++) {
        int sy = (y * sh) / H;
        for (int x = 0; x < W; x++) {
            int sx = (x * sw) / W;
            dst[y * W + x] = src[sy * sw + sx];
        }
    }
}

static void gen_servershed(uint8_t *grid, int W, int H, float t)
{
    if (W <= 0 || H <= 0) return;
    if (W != 80 || H < 96 || H > 120) {
        int rh = H < 96 ? 96 : (H > 120 ? 120 : H);
        gen_servershed(s_room_scratch, 80, rh, t);
        sample_room_grid(grid, W, H, s_room_scratch, 80, rh);
        return;
    }

    /* Vertical adaptation for H in [96, 120] (exact identity at H == 120):
     * trim up to 10 rows of solid floor first (rows 110..119), then tighten
     * vertical gaps by `up` (0 at H >= 110, 6 at H = 104, 14 at H = 96) while
     * keeping rows 0..17 clear for HOME's widget cards and keeping every
     * pixel-art sprite/border at crisp 1:1 scale. */
    int shrink = 120 - H;
    int trim = shrink < 10 ? shrink : 10;
    int up = shrink - trim;          /* 0..14 */
    int up_sh = (up * 2) / 3;        /* 0..9: shelf, items, brick top */
    int up_rk = up / 2;              /* 0..7: side rack tops */
    int pipe_y = 36 - (up / 4);      /* 36..33: stays clear below garland (31) and above side racks */

    int64_t tick = (int64_t)floorf(t * 2.0f);
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= 102 - up) ? 1 : 0;
        memset(&grid[y * W], fill, (size_t)W);
    }

    /* Room frame: ceiling header (18..21), wall seams (30..99-up), baseboard (99-up), 2px shadow (100-up..101-up). */
    for (int x = 0; x < W; x++) {
        grid[18 * W + x] = grid[21 * W + x] = grid[(99 - up) * W + x] = 1;
    }
    for (int k = 0; k < 5; k++) {
        int sx = (k == 0) ? 0 : (k == 1) ? 20 : (k == 2) ? 40 : (k == 3) ? 60 : 79;
        grid[19 * W + sx] = grid[20 * W + sx] = 1;
    }
    for (int y = 22; y < 99 - up; y++) {
        grid[y * W + 0] = grid[y * W + 79] = 1;
    }
    for (int k = 0; k < 2; k++) {
        int sx = k == 0 ? 46 : 52;
        for (int y = 30; y < 99 - up; y++) grid[y * W + sx] = 1;
    }

    /* 1. BRICK WALL on the right third (x 52..78), from y=60-up_sh to y=98-up. */
    for (int y = 60 - up_sh; y < 99 - up; y++) {
        int dy = y - (60 - up_sh);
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

    /* 7. PIPES: horizontal pipe behind the racks + one bracket + 1 px sensor. */
    for (int x = 1; x < 47; x++) grid[pipe_y * W + x] = 1;
    grid[(pipe_y - 1) * W + 8] = 1;
    int brk_on = (((tick % 16 + 16) % 16 + (int64_t)(ssh_h(719u) % 16u)) % 16) == 0;
    grid[(pipe_y - 1) * W + 38] = brk_on ? 2 : 1;

    /* 2. THREE RACK UNITS on the left. */
    int seq = (int)(((tick % 6 + 6) % 6 * 2) % 12);
    int racks_x0[3] = {1, 15, 32};
    int racks_y0[3] = {44 - up_rk, 32, 42 - up_rk};
    int racks_x1[3] = {14, 28, 45};
    int led_a[3] = {0, 2, 0};
    int led_b[3] = {1, 3, 2};
    int rack_bot = 100 - up;
    int rack_in_bot = 98 - up;
    for (int ri = 0; ri < 3; ri++) {
        int x0 = racks_x0[ri], y0 = racks_y0[ri], x1 = racks_x1[ri];
        int la = led_a[ri], lb = led_b[ri];
        ssh_rect(grid, W, H, x0, y0, x1, rack_bot, 1, 0);
        ssh_rect(grid, W, H, x0 + 1, y0 + 2, x1 - 1, rack_in_bot, 1, 0);
        int mid_y = (y0 + rack_bot) / 2;
        for (int x = x0 + 1; x < x1; x++) grid[mid_y * W + x] = 1;
        for (int vi = 0; vi < 9; vi++) {
            int vy = y0 + 5 + vi * 5;
            if (vy == mid_y) vy += 1;
            if (vy < 97 - up) {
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
    int64_t t_half = tick >= 0 ? (tick / 2) : ((tick - 1) / 2);
    int lad_phase = (int)(((t_half % 10 + 10) % 10 + (int64_t)(ssh_h(727u) % 10u)) % 10);
    int glint_y0 = (58 - up) + lad_phase * 3;
    for (int y = 56 - up; y < 100 - up; y++) {
        grid[y * W + 29] = 1;
        grid[y * W + 31] = (glint_y0 <= y && y < glint_y0 + 5) ? 2 : 1;
    }
    int rungs[4] = {62 - up, 70 - up, 78 - up, 86 - up};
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
        int u = (int)(((tick % per + per) % per + (int64_t)(ssh_h((uint32_t)(i + 37)) % (uint32_t)per)) % per);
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
    ssh_rect(grid, W, H, 46, 58 - up_sh, 77, 60 - up_sh, 1, 2);
    grid[(61 - up_sh) * W + 49] = grid[(62 - up_sh) * W + 49] = 1;
    grid[(61 - up_sh) * W + 74] = grid[(62 - up_sh) * W + 74] = 1;
    grid[(61 - up_sh) * W + 50] = grid[(61 - up_sh) * W + 73] = 1;
    /* Plant */
    ssh_rect(grid, W, H, 48, 53 - up_sh, 52, 58 - up_sh, 1, 0);
    grid[(53 - up_sh) * W + 47] = grid[(53 - up_sh) * W + 53] = 1;
    static const int LEAVES[21][2] = {
        {50,46},{50,47},{47,48},{50,48},{53,48},{47,49},{48,49},{50,49},{52,49},{53,49},
        {48,50},{50,50},{52,50},{48,51},{49,51},{50,51},{51,51},{52,51},{49,52},{50,52},{51,52}
    };
    for (int i = 0; i < 21; i++) grid[(LEAVES[i][1] - up_sh) * W + LEAVES[i][0]] = 2;
    /* Bowl */
    for (int x = 55; x < 61; x++) grid[(55 - up_sh) * W + x] = 2;
    grid[(56 - up_sh) * W + 55] = grid[(56 - up_sh) * W + 60] = 2;
    for (int x = 56; x < 60; x++) { grid[(56 - up_sh) * W + x] = 0; grid[(57 - up_sh) * W + x] = 2; }
    if (((tick % 14 + 14) % 14 + (int64_t)(ssh_h(701u) % 14u)) % 14 == 0) grid[(55 - up_sh) * W + 56] = 3;
    /* Box & mug */
    ssh_rect(grid, W, H, 62, 50 - up_sh, 71, 58 - up_sh, 1, 0);
    for (int x = 62; x < 72; x++) grid[(52 - up_sh) * W + x] = 1;
    for (int x = 63; x < 71; x++) grid[(51 - up_sh) * W + x] = 2;
    for (int x = 65; x < 68; x++) grid[(54 - up_sh) * W + x] = 2;
    ssh_rect(grid, W, H, 73, 52 - up_sh, 75, 58 - up_sh, 1, 2);
    grid[(53 - up_sh) * W + 76] = grid[(56 - up_sh) * W + 76] = grid[(54 - up_sh) * W + 77] = grid[(55 - up_sh) * W + 77] = 1;

    /* Round rug (x 47..62, y 96-up..101-up). */
    for (int x = 50; x < 60; x++) { grid[(96 - up) * W + x] = 2; grid[(101 - up) * W + x] = 2; }
    for (int k = 0; k < 2; k++) {
        int y = (k == 0 ? 97 : 100) - up;
        grid[y * W + 48] = grid[y * W + 49] = grid[y * W + 60] = grid[y * W + 61] = 2;
        for (int x = 50; x < 60; x++) grid[y * W + x] = 0;
    }
    for (int k = 0; k < 2; k++) {
        int y = (k == 0 ? 98 : 99) - up;
        grid[y * W + 47] = grid[y * W + 62] = 2;
        for (int x = 48; x < 62; x++) grid[y * W + x] = 0;
    }
    int64_t s3 = tick >= 0 ? (tick / 3) : ((tick - 2) / 3);
    int64_t rb_ph = ((s3 % 4 + 4) % 4 + (int64_t)(ssh_h(709u) % 4u)) % 4;
    int rug_breath = (rb_ph == 0 || rb_ph == 1);
    for (int k = 0; k < 4; k++) {
        int x = k == 0 ? 48 : (k == 1 ? 49 : (k == 2 ? 60 : 61));
        grid[(101 - up) * W + x] = rug_breath ? 1 : 0;
    }

    /* Floor grate. */
    ssh_rect(grid, W, H, 67, 95 - up, 75, 100 - up, 1, 2);
    for (int k = 0; k < 3; k++) {
        int gx = k == 0 ? 69 : (k == 1 ? 71 : 73);
        for (int gy = 96 - up; gy < 100 - up; gy++) grid[gy * W + gx] = 0;
    }

    /* Plush (x 30..44, y 88-up..102-up). */
    int bob = ((s3 % 2 + 2) % 2) != 0 ? 1 : 0;
    int blink = ((tick % 9 + 9) % 9) == 4;
    int64_t tw_m = (tick % 11 + 11) % 11;
    int twitch = (tw_m == 0 || tw_m == 1);
    for (int dy = 0; dy < SSH_PLUSH_N; dy++) {
        for (int dx = 0; dx < 15; dx++) {
            char ch = SSH_PLUSH[dy][dx];
            if (ch == '.') continue;
            int v = (int)(ch - '0');
            if (blink && (dy == 7 || dy == 8) && (dx == 4 || dx == 10)) v = 2;
            if (twitch && (dy == 0 || dy == 1) && (dx == 3 || dx == 11)) v = (dy == 0) ? 1 : 2;
            int y = 88 - up + dy - bob;
            if (y >= 0 && y < H) grid[y * W + (30 + dx)] = (uint8_t)v;
        }
    }
    if (!bob) {
        for (int x = 33; x < 42; x++) grid[(102 - up) * W + x] = 0;
    }

    /* 6 dust motes. */
    static const int MOTES[6][4] = {
        {46, 36, 15, 18}, {46, 63, 14, 18}, {54, 66, 20, 22},
        {46, 44, 15, 12}, {44, 28, 20, 10}, {47, 84, 14, 10},
    };
    for (int i = 0; i < 6; i++) {
        int x0 = MOTES[i][0], y0 = MOTES[i][1], mw = MOTES[i][2], mh = MOTES[i][3];
        if (y0 >= 60) y0 -= up;
        else if (y0 >= 36) y0 -= up_sh;
        int mx = x0 + (int)(ssh_h((uint32_t)(i * 13 + 5)) % (uint32_t)mw);
        int _r = (int)(ssh_h((uint32_t)(i * 19 + 9)) % (uint32_t)mh);
        _r -= (int)((s3 % mh + mh) % mh);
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

static int64_t bt_posmod64(int64_t a, int64_t m)
{
    int64_t r = a % m;
    return r < 0 ? r + m : r;
}

static int64_t bt_floordiv64(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

static void gen_battlestation(uint8_t *grid, int W, int H, float t)
{
    if (W <= 0 || H <= 0) return;
    if (W != 80 || H < 96 || H > 120) {
        int rh = H < 96 ? 96 : (H > 120 ? 120 : H);
        gen_battlestation(s_room_scratch, 80, rh, t);
        sample_room_grid(grid, W, H, s_room_scratch, 80, rh);
        return;
    }

    /* Vertical adaptation for H in [96, 120] (exact identity at H == 120):
     * trim up to 10 rows of solid floor first (rows 110..119, keeping the
     * floor seam at 108-up inside the panel), then shift lower furniture by
     * `up` (0 at H >= 110, 6 at H = 104, 14 at H = 96) while keeping rows
     * 0..17 clear for HOME's widget cards and keeping every sprite 1:1. */
    int shrink = 120 - H;
    int trim = shrink < 10 ? shrink : 10;
    int up = shrink - trim;          /* 0..14 */
    int up_lsh = up / 4;             /* 0..3: left shelf + boxes */
    int up_wb = (up > 0) ? 1 : 0;    /* 0..1: right wall board */
    int up_rsh = (up * 4) / 7;       /* 0..8: right shelf, amp, terrarium */
    int up_qm = up / 4;              /* 0..3: floating '?' */
    int up_tpc = (up > 10) ? 10 : up;/* 0..10: tower PC top (avoids shelf brackets at H=96) */
    int up_wire = up / 2;            /* 0..7: mid-wall wire bend + connector box */

    int64_t ms = (int64_t)floorf(t * 1000.0f);
    for (int y = 0; y < H; y++) {
        uint8_t fill = (y >= 101 - up) ? 1 : 0;
        memset(&grid[y * W], fill, (size_t)W);
    }

    /* Room frame: quiet top band (0..17), ceiling header (18..20), wall (18..98-up) with seams,
     * 2 px index-0 shadow (99-up..100-up), flat index-1 floorf(101-up..H-1) with a 1 px floor seam. */
    for (int x = 0; x < W; x++) {
        grid[18 * W + x] = grid[20 * W + x] = grid[(98 - up) * W + x] = 1;
    }
    for (int k = 0; k < 5; k++) {
        int sx = (k == 0) ? 0 : (k == 1) ? 20 : (k == 2) ? 40 : (k == 3) ? 60 : 79;
        grid[19 * W + sx] = 1;
    }
    for (int y = 21; y < 98 - up; y++) {
        grid[y * W + 0] = grid[y * W + 79] = 1;
    }
    for (int k = 0; k < 2; k++) {
        int sx = k == 0 ? 24 : 45;
        for (int y = 24; y < 98 - up; y++) grid[y * W + sx] = 1;
    }
    for (int x = 1; x < 79; x++) grid[(108 - up) * W + x] = 0;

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
    int64_t l_per = 2900 + (int64_t)(bt_h(801u) % 2101u);
    int l_dim = bt_posmod64(ms + (int64_t)(bt_h(802u) % (uint32_t)l_per), l_per) < 150;
    if (l_dim) {
        grid[30 * W + 39] = 2; grid[30 * W + 40] = 3; grid[30 * W + 41] = 2;
    } else {
        grid[30 * W + 39] = grid[30 * W + 40] = grid[30 * W + 41] = 3;
    }
    grid[31 * W + 40] = l_dim ? 2 : 3;

    /* 2. WIRES to the desk. */
    for (int y = 24; y < 39 - up_wire; y++) grid[y * W + 28] = 1;
    for (int y = 39 - up_wire; y < 58 - up; y++) grid[y * W + 29] = 1;
    for (int y = 24; y < 46 - up_wire; y++) grid[y * W + 33] = 1;
    for (int y = 46 - up_wire; y < 58 - up; y++) grid[y * W + 32] = 1;
    bt_rect(grid, W, H, 28, 41 - up_wire, 30, 43 - up_wire, 1, 2);
    grid[(49 - up_wire) * W + 32] = 2;

    /* Left shelf (x 6..18, y 40-up_lsh..42-up_lsh) with 3 small boxes lit by CRT glow. */
    bt_rect(grid, W, H, 6, 40 - up_lsh, 18, 42 - up_lsh, 1, 2);
    grid[(43 - up_lsh) * W + 8] = grid[(44 - up_lsh) * W + 8] = 1;
    grid[(43 - up_lsh) * W + 16] = grid[(44 - up_lsh) * W + 16] = 1;
    static const int BT_BOXES[3][4] = {
        {7, 34, 10, 40}, {11, 36, 14, 40}, {15, 32, 17, 40}
    };
    for (int i = 0; i < 3; i++) {
        int bx0 = BT_BOXES[i][0], by0 = BT_BOXES[i][1] - up_lsh;
        int bx1 = BT_BOXES[i][2], by1 = BT_BOXES[i][3] - up_lsh;
        int64_t b_per = 3600 + (int64_t)(bt_h((uint32_t)(501 + i * 11)) % 3601u);
        int64_t b_u = bt_posmod64(ms + (int64_t)(bt_h((uint32_t)(521 + i * 17)) % (uint32_t)b_per), b_per);
        int shade = (b_u < b_per / 2) ? 2 : 1;
        bt_rect(grid, W, H, bx0, by0, bx1, by1, 1, (uint8_t)shade);
    }

    /* 3. LEFT SIDE: staircase (5 steps). */
    static const int BT_STEPS[5][2] = {
        {19, 82}, {17, 79}, {15, 76}, {13, 73}, {11, 70}
    };
    for (int s = 0; s < 5; s++) {
        int sx1 = BT_STEPS[s][0], sy0 = BT_STEPS[s][1] - up;
        bt_rect(grid, W, H, 1, sy0, sx1, sy0 + 3, 1, 0);
    }

    /* Floating "?" and small heart at x 62..70, index 3. */
    for (int dy = 0; dy < 5; dy++) {
        for (int dx = 0; dx < 3; dx++) {
            if (BT_QMARK[dy][dx] != '.') grid[(34 - up_qm + dy) * W + (62 + dx)] = 3;
        }
    }
    for (int dy = 0; dy < 4; dy++) {
        for (int dx = 0; dx < 5; dx++) {
            if (BT_HEART[dy][dx] != '.') grid[(41 - up_rsh + dy) * W + (66 + dx)] = 3;
        }
    }

    /* 4. RIGHT SIDE: wall board/poster, wall shelf with amp/microwave box + terrarium plant. */
    bt_rect(grid, W, H, 47, 31 - up_wb, 59, 41 - up_wb, 1, 2);
    for (int x = 49; x < 55; x++) grid[(34 - up_wb) * W + x] = 1;
    for (int x = 49; x < 57; x++) grid[(38 - up_wb) * W + x] = 1;
    static const int BT_KNOBS[3][2] = {
        {50, 36}, {54, 35}, {57, 36}
    };
    for (int k = 0; k < 3; k++) {
        int mx = BT_KNOBS[k][0], my = BT_KNOBS[k][1] - up_wb;
        int64_t m_per = 2300 + (int64_t)(bt_h((uint32_t)(831 + k * 19)) % 2701u);
        int m_on = bt_posmod64(ms + (int64_t)(bt_h((uint32_t)(851 + k * 23)) % (uint32_t)m_per), m_per) < (m_per * 3 / 4);
        grid[my * W + mx] = m_on ? 3 : 1;
    }

    bt_rect(grid, W, H, 50, 58 - up_rsh, 77, 60 - up_rsh, 1, 2);
    grid[(61 - up_rsh) * W + 53] = grid[(62 - up_rsh) * W + 53] = 1;
    grid[(61 - up_rsh) * W + 74] = grid[(62 - up_rsh) * W + 74] = 1;

    /* Small amp/microwave box with two knobs (x 51..61, y 50-up_rsh..58-up_rsh). */
    bt_rect(grid, W, H, 51, 50 - up_rsh, 61, 58 - up_rsh, 1, 2);
    bt_rect(grid, W, H, 53, 52 - up_rsh, 57, 56 - up_rsh, 1, 0);
    grid[(52 - up_rsh) * W + 59] = 3;
    grid[(55 - up_rsh) * W + 59] = 1;

    /* Legible plant in a terrarium box (x 64..76, y 51-up_rsh..58-up_rsh) with swaying leaves above the box rim. */
    bt_rect(grid, W, H, 64, 51 - up_rsh, 76, 58 - up_rsh, 1, 0);
    for (int x = 65; x < 76; x++) grid[(57 - up_rsh) * W + x] = 2;
    for (int x = 65; x < 76; x++) grid[(56 - up_rsh) * W + x] = 1;
    int64_t sway_per = 4400 + (int64_t)(bt_h(881u) % 3201u);
    int sway = bt_posmod64(ms + (int64_t)(bt_h(882u) % (uint32_t)sway_per), sway_per) >= (sway_per / 2) ? 1 : 0;
    static const int BT_LEAVES_BOD[10][2] = {
        {67,55},{67,54},{68,53},{70,55},{70,54},{70,53},{70,52},{73,55},{73,54},{72,53}
    };
    for (int i = 0; i < 10; i++) grid[(BT_LEAVES_BOD[i][1] - up_rsh) * W + BT_LEAVES_BOD[i][0]] = 2;
    for (int k = 0; k < 3; k++) {
        int lx = (k == 0) ? 68 : (k == 1) ? 70 : 72;
        grid[(51 - up_rsh) * W + lx] = 2;
    }
    for (int k = 0; k < 7; k++) {
        int lx = (k == 0) ? 66 : (k == 1) ? 67 : (k == 2) ? 68 : (k == 3) ? 70 : (k == 4) ? 72 : (k == 5) ? 73 : 74;
        grid[(50 - up_rsh) * W + lx] = 2;
    }
    for (int k = 0; k < 6; k++) {
        int lx = (k == 0) ? 65 + sway : (k == 1) ? 66 + sway : (k == 2) ? 67 : (k == 3) ? 70 : (k == 4) ? 73 : 74 + sway;
        grid[(49 - up_rsh) * W + lx] = 2;
    }
    for (int k = 0; k < 5; k++) {
        int lx = (k == 0) ? 67 + sway : (k == 1) ? 69 + sway : (k == 2) ? 70 + sway : (k == 3) ? 71 + sway : 73 + sway;
        grid[(48 - up_rsh) * W + lx] = 2;
    }
    for (int k = 0; k < 3; k++) {
        int lx = (k == 0) ? 69 + sway : (k == 1) ? 70 + sway : 71 + sway;
        grid[(47 - up_rsh) * W + lx] = 2;
    }
    grid[(46 - up_rsh) * W + (70 + sway)] = 2;
    grid[(48 - up_rsh) * W + (66 + sway)] = grid[(49 - up_rsh) * W + 70] = grid[(48 - up_rsh) * W + (74 + sway)] = 1;

    /* Desk: surface x 6..74, y 86-up..88-up, with two legs at x 10..12 and x 68..70 down to 100-up. */
    bt_rect(grid, W, H, 10, 88 - up, 12, 100 - up, 1, 2);
    bt_rect(grid, W, H, 68, 88 - up, 70, 100 - up, 1, 2);
    bt_rect(grid, W, H, 6, 86 - up, 74, 88 - up, 1, 2);

    /* Stacked terminal (box with a small screen) at the foot of the staircase (x 14..24, y 89-up..100-up). */
    bt_rect(grid, W, H, 14, 96 - up, 24, 100 - up, 1, 2);
    for (int x = 16; x < 21; x++) grid[(98 - up) * W + x] = 1;
    grid[(98 - up) * W + 22] = 3;
    bt_rect(grid, W, H, 15, 89 - up, 23, 96 - up, 1, 2);
    bt_rect(grid, W, H, 17, 91 - up, 21, 94 - up, 1, 0);
    grid[(92 - up) * W + 18] = 2;

    /* CRT monitor: x 20..44, y 58-up..84-up, screen inset x 23..41 / y 61-up..79-up, 3 px base neck, 2 index-3 knobs. */
    bt_rect(grid, W, H, 28, 82 - up, 36, 85 - up, 1, 2);
    for (int x = 26; x < 39; x++) grid[(85 - up) * W + x] = 1;
    bt_rect(grid, W, H, 20, 58 - up, 44, 82 - up, 1, 2);
    bt_rect(grid, W, H, 22, 60 - up, 42, 80 - up, 1, 0);
    grid[(81 - up) * W + 38] = grid[(81 - up) * W + 41] = 3;

    /* CRT flicker: 4 scanline bands at index 1 shifting down 1 px on 0.7f..1.3f s periods + 1 glint every ~2 s. */
    int crt_shift = 0;
    for (int i = 0; i < 4; i++) {
        int base_y = ((i == 0) ? 63 : (i == 1) ? 67 : (i == 2) ? 71 : 75) - up;
        int64_t s_per = 700 + (int64_t)(bt_h((uint32_t)(101 + i * 13)) % 601u);
        int dy = bt_posmod64(ms + (int64_t)(bt_h((uint32_t)(151 + i * 19)) % (uint32_t)s_per), s_per) >= (s_per / 2) ? 1 : 0;
        if (i == 0) crt_shift = dy;
        int sy = base_y + dy;
        for (int x = 24; x < 41; x++) grid[sy * W + x] = 1;
    }
    int64_t g_per = 1850 + (int64_t)(bt_h(301u) % 301u);
    int64_t g_step = bt_floordiv64(ms + (int64_t)(bt_h(302u) % (uint32_t)g_per), g_per);
    int gx = 24 + (int)(bt_h((uint32_t)((uint64_t)g_step * 17u + 303u)) % 17u);
    int gy = 62 - up + (int)(bt_h((uint32_t)((uint64_t)g_step * 31u + 304u)) % 17u);
    grid[gy * W + gx] = 3;

    /* Tower PC: x 50..64, y 66-up_tpc..86-up — front face, 1 px vent grille (3 short lines), pulsing index-3 power dot. */
    int tpc_y0 = 66 - up_tpc;
    bt_rect(grid, W, H, 50, tpc_y0, 64, 86 - up, 1, 2);
    bt_rect(grid, W, H, 52, tpc_y0 + 2, 62, tpc_y0 + 6, 1, 0);
    for (int x = 54; x < 61; x++) grid[(tpc_y0 + 4) * W + x] = 1;
    for (int k = 0; k < 3; k++) {
        int vy = ((k == 0) ? 79 : (k == 1) ? 81 : 83) - up;
        for (int vx = 53; vx < 60; vx++) grid[vy * W + vx] = 1;
    }
    int64_t p_per = 3000 + (int64_t)(bt_h(401u) % 3001u);
    int p_on = bt_posmod64(ms + (int64_t)(bt_h(402u) % (uint32_t)p_per), p_per) < (p_per * 2 / 3);
    grid[(tpc_y0 + 9) * W + 61] = p_on ? 3 : 1;

    /* 5. FLOOR: small mat/rug (index-2 outline, index-0 fill) under the dog with CRT-shifted edge shadow. */
    bt_rect(grid, W, H, 40, 102 - up, 62, 106 - up, 2, 0);
    grid[(103 - up) * W + 39] = grid[(105 - up) * W + 39] = 2;
    grid[(103 - up) * W + 63] = grid[(105 - up) * W + 63] = 2;
    for (int sx = 41 + crt_shift; sx < 46 + crt_shift; sx++) grid[(105 - up) * W + sx] = 1;
    for (int sx = 57 + crt_shift; sx < 61 + crt_shift; sx++) grid[(105 - up) * W + sx] = 1;

    /* 6. Dog: x 44..58, y 92-up..104-up — rounded body, 2 ear flaps, 2 dot eyes, 1 px tail. */
    int64_t blink_per = 4000 + (int64_t)(bt_h(601u) % 5001u);
    int blink = bt_posmod64(ms + (int64_t)(bt_h(602u) % (uint32_t)blink_per), blink_per) < 250;
    int64_t ear_per = 7000 + (int64_t)(bt_h(603u) % 6001u);
    int twitch = bt_posmod64(ms + (int64_t)(bt_h(604u) % (uint32_t)ear_per), ear_per) < 350;
    int wag_up = bt_posmod64(ms + (int64_t)(bt_h(605u) % 1500u), 1500) < 750;

    for (int dy = 0; dy < 13; dy++) {
        for (int dx = 0; dx < 15; dx++) {
            char ch = BT_DOG[dy][dx];
            if (ch == '.') continue;
            int v = (int)(ch - '0');
            if (blink && (dy == 3 || dy == 4) && (dx == 5 || dx == 9)) v = 2;
            grid[(92 - up + dy) * W + (44 + dx)] = (uint8_t)v;
        }
    }
    if (twitch) {
        grid[(93 - up) * W + 45] = grid[(93 - up) * W + 46] = 1;
        grid[(94 - up) * W + 45] = 2;
        grid[(97 - up) * W + 45] = 0;
    }
    grid[((wag_up ? 99 : 100) - up) * W + 57] = 1;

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
        if (y0 >= 60) y0 -= up;
        else if (y0 >= 40) y0 -= up_rsh;
        int64_t m_per = 900 + (int64_t)(bt_h((uint32_t)(701 + i * 23)) % 1101u);
        int64_t m_step = bt_floordiv64(ms + (int64_t)(bt_h((uint32_t)(731 + i * 29)) % (uint32_t)m_per), m_per);
        int64_t m_step3 = bt_floordiv64(m_step, 3);
        int mx = x0 + (int)(((uint32_t)bt_h((uint32_t)(i * 13 + 5)) + (uint32_t)((uint64_t)m_step3 % (uint64_t)w)) % (uint32_t)w);
        /* Python: ((_h(i*19+9) - m_step) % h) — signed remainder normalised to [0, h) */
        int64_t rem64 = bt_posmod64((int64_t)bt_h((uint32_t)(i * 19 + 9)) - m_step, (int64_t)h);
        int my = y0 + (int)rem64;
        if (mx >= 0 && mx < W && my >= 0 && my < H && grid[my * W + mx] == 0) {
            grid[my * W + mx] = 2;
        }
    }
}


/* ---------------------------------------------------------------------- */
/* CITY — horizon_city.py port (#54)                                   */
/* ---------------------------------------------------------------------- */

static const float CITY_BAYER[4][4] = {
    {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}
};
static const float CITY_BG[8][3] = {
    {0, 9, 65}, {10, 18, 58}, {20, 29, 61}, {31, 41, 52},
    {42, 48, 60}, {56, 64, 54}, {65, 73, 60}, {74, 80, 64}
};
static const float CITY_FG[10][3] = {
    {0, 7, 72}, {8, 15, 63}, {15, 22, 55}, {24, 31, 69}, {32, 39, 59},
    {40, 46, 67}, {47, 56, 46}, {57, 63, 64}, {64, 72, 57}, {73, 80, 70}
};
static const float CITY_POD[4][3] = {
    {0, 23, 87}, {24, 46, 85}, {47, 63, 88}, {64, 80, 86}
};
/* (cy, sp, off, hw) */
static const float CITY_WISPS[3][4] = {
    {35.0f, 0.85f, 18.0f, 14.0f}, {45.0f, -0.65f, 55.0f, 16.0f}, {53.5f, 1.05f, 84.0f, 13.0f}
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

static void gen_city(uint8_t *grid, int W, int H, float t)
{
    if (W <= 0 || H <= 0) return;
    float sx = (float)W / 80.0f, sy = (float)H / 120.0f;
    float pulse = 0.5f + 0.5f * wl_sin(t * 1.05f);
    float wisp_cx[3];
    for (int i = 0; i < 3; i++) {
        float wx = fmodf(CITY_WISPS[i][2] + t * CITY_WISPS[i][1], 108.0f);
        if (wx < 0.0f) wx += 108.0f;
        wisp_cx[i] = wx - 14.0f;
    }

    for (int y = 0; y < H; y++) {
        float yy = (float)y / sy;
        uint8_t *row = &grid[y * W];
        if (yy < 18.0f) {
            memset(row, 0, (size_t)W);
            continue;
        }
        const float *b_row = CITY_BAYER[y & 3];
        int iy = (int)yy;
        float wisp_ey[3];
        bool wisp_in_y[3];
        for (int i = 0; i < 3; i++) {
            float cy0 = CITY_WISPS[i][0];
            wisp_in_y[i] = (fabsf(yy - cy0) < 3.0f);
            wisp_ey[i] = wisp_in_y[i] ? (expf(-powf((yy - cy0) / 1.8f, 2.0f)) * 0.72f) : 0.0f;
        }
        for (int x = 0; x < W; x++) {
            float xx = (float)x / sx;
            float b = (b_row[x & 3] + 0.5f) / 16.0f;
            int ix = (int)xx;
            if (iy == 100) {
                row[x] = (ix % 16 == 6) ? 2 : 1;
                continue;
            }
            if (yy > 100.0f) {
                float depth = (yy - 100.0f) / 19.0f;
                float rip = wl_sin(yy * 1.55f - t * 0.78f + xx * 0.20f);
                float cg = (47 <= ix && ix <= 56) || (15 <= ix && ix <= 22) || (64 <= ix && ix <= 72) ? 0.72f : 0.30f;
                float v = (1.0f - depth * 0.85f) * (cg + 0.40f * rip)
                           + (fabsf(xx - 51.0f) < 2.5f && rip > 0.35f && depth < 0.5f ? 0.95f : 0.0f);
                row[x] = (uint8_t)wl_ramp(fmaxf(0.0f, fminf(2.4f, v)), b);
                continue;
            }
            if ((49 <= ix && ix <= 53 && 42 <= iy && iy < 46) || (ix == 51 && 36 <= iy && iy < 42)) {
                row[x] = iy <= 42 ? 1 : 0;
                continue;
            }
            if (fabsf(xx - 51.0f) <= 1.2f && fabsf(yy - 35.0f) <= 1.2f) {
                if (ix == 51 && iy == 35) {
                    row[x] = pulse > 0.52f ? 3 : (pulse > 0.18f ? 2 : 1);
                    continue;
                }
                if (pulse > 0.68f) {
                    row[x] = (uint8_t)wl_ramp(1.05f * pulse, b);
                    continue;
                }
            }
            int hit_fg = city_block(ix, iy);
            if (hit_fg >= 0) {
                float f_x0, f_x1, f_top;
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
                    float per = 60.0f + (float)(wh % 120);
                    float duty = per * (0.42f + ((wh >> 8) & 3) * 0.09f);
                    float ph = fmodf(t + (float)((wh >> 10) % 180), per);
                    float fade = fminf(1.0f, fminf(ph * 0.9f, (duty - ph) * 0.9f));
                    row[x] = ((wh & 15) < 4 && ph < duty)
                             ? ((fade > 0.55f ? ((wh >> 4 & 3) == 0 ? 3 : 2) : 1))
                             : 0;
                } else {
                    row[x] = 0;
                }
                continue;
            }
            bool bg_hit = false;
            for (int bi = 0; bi < 8; bi++) {
                if (CITY_BG[bi][0] <= ix && ix < CITY_BG[bi][1] && iy >= (int)CITY_BG[bi][2]) {
                    float v = iy == (int)CITY_BG[bi][2] ? 0.75f : (((ix + iy) & 1) == 0 ? 0.45f : 0.25f);
                    row[x] = (uint8_t)wl_ramp(v + fmaxf(0.0f, (yy - 74.0f) * 0.045f), b);
                    bg_hit = true;
                    break;
                }
            }
            if (bg_hit) continue;
            if ((xx - 20.2f) * (xx - 20.2f) + (yy - 26.5f) * (yy - 26.5f) <= 21.8f
                && (xx - 21.7f) * (xx - 21.7f) + (yy - 26.1f) * (yy - 26.1f) > 19.6f) {
                row[x] = 2;
                continue;
            }
            float haze = fmaxf(0.0f, (yy - 28.0f) / 38.0f) * 1.55f;
            for (int i = 0; i < 3; i++) {
                if (!wisp_in_y[i]) continue;
                float dx_w = (xx - wisp_cx[i]) / CITY_WISPS[i][3];
                if (fabsf(dx_w) < 1.0f) {
                    haze += (1.0f - dx_w * dx_w) * wisp_ey[i];
                }
            }
            row[x] = (uint8_t)wl_ramp(fminf(1.95f, haze), b);
        }
    }
}
