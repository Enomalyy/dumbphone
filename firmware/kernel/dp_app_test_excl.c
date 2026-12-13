/*
 * dp_app_test_excl.c — the built-in exclusive-panel test app (F4 item 5).
 *
 * DP_DISPLAY_EXCLUSIVE_PANEL: on launch the kernel pauses LVGL's timers,
 * drains the panel and routes keys here; every tick the kernel calls
 * on_frame(), which blits a deterministic RGB565 test pattern straight
 * through hal_display_blit_area() — no LVGL, no allocation (the strip buffer
 * comes out of the app's arena at on_open). HAL_KEY_END is trapped by the
 * KERNEL before this app ever sees it (dp_kernel.c), so on_key never counts
 * an END — the test asserts exactly that.
 *
 * The pattern is computed, never a palette literal: the colour gate
 * (check-colours) owns palettes, and a test pattern must not grow one.
 */
#include <stdint.h>
#include <stdio.h>
#include <inttypes.h>   /* PRIu32: xtensa uint32_t is unsigned long */

#include "hal/hal_display.h"
#include "kernel/dp_app.h"
#include "model/dp_stream.h"

#define TE_STRIP_ROWS   8
#define TE_ARENA_BYTES  (64u * 1024u)     /* strip + slack; manifest-capped */
#define TE_SRAM_BYTES   (4u * 1024u)
#define TE_DEFAULT_W    320               /* when no panel geometry is up   */
#define TE_DEFAULT_H    480

static uint16_t *g_strip;      /* arena-backed: W x TE_STRIP_ROWS RGB565   */
static uint16_t  g_w, g_h;
static uint32_t  g_frames;     /* on_frame calls (the test counts blits)   */
static uint32_t  g_keys;       /* on_key calls (END must never reach here) */
static int       g_io_done;    /* on_io_done calls (generation proof)      */
static bool      g_refuse_open; /* M27b: te_open refuses on demand        */
static uint32_t  g_refusals;     /* M27b: unique stream path per refusal  */

static int te_open(dp_app_t *app)
{
    (void)app;
    hal_display_info_t info = {0, 0, 0};
    hal_display_info(&info);
    g_w = info.width ? info.width : TE_DEFAULT_W;
    g_h = info.height ? info.height : TE_DEFAULT_H;
    size_t strip = (size_t)g_w * TE_STRIP_ROWS * sizeof(uint16_t);
    g_strip = (uint16_t *)dp_app_arena_alloc(DP_APP_TEST_EXCL, strip, 4);
    if (!g_strip) return -1;   /* kernel's last-error names the app + quota */
    if (g_refuse_open) {
        /* M27b: take an arena span AND open a stream, then refuse — the
         * kernel's rollback must return BOTH. Pre-fix it returned
         * neither: the strip leaked the arena cursor and the stream
         * leaked its table slot (16 refusals filled the 16-deep table). */
        dp_stream_desc_t desc = {0};
        uint32_t sid = 0;
        desc.tier = DP_TIER_FLASH;
        desc.owner_app = DP_APP_TEST_EXCL;
        desc.generation = 0;
        snprintf(desc.path, sizeof desc.path, "/m27b-refused-%" PRIu32,
                 ++g_refusals);
        (void)dp_stream_open(&desc, &sid);
        return -1;
    }
    g_frames = g_keys = 0;
    g_io_done = 0;
    return 0;
}

static void te_frame(dp_app_t *app)
{
    (void)app;
    if (!g_strip || g_h <= TE_STRIP_ROWS) return;
    /* Deterministic: same frame number -> same pixels, every run. */
    uint32_t y0 = (g_frames * TE_STRIP_ROWS) % (g_h - TE_STRIP_ROWS);
    for (uint16_t row = 0; row < TE_STRIP_ROWS; row++) {
        uint16_t y = (uint16_t)(y0 + row);
        uint16_t *line = g_strip + (size_t)row * g_w;
        for (uint16_t x = 0; x < g_w; x++) {
            uint16_t r = (uint16_t)((x * 7  + y * 3  + g_frames * 5)  & 31);
            uint16_t g = (uint16_t)((x * 3  + y * 11 + g_frames * 7)  & 63);
            uint16_t b = (uint16_t)((x * 13 + y * 5  + g_frames * 11) & 31);
            line[x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
    (void)hal_display_blit_area(g_strip, 0, (uint16_t)y0, g_w, TE_STRIP_ROWS);
    g_frames++;
}

static bool te_key(dp_app_t *app, hal_key_t key)
{
    (void)app;
    (void)key;   /* F4: every non-END key is consumed, nothing more to do */
    g_keys++;
    return true;
}

static void te_io_done(dp_app_t *app, const dp_io_done_t *done)
{
    (void)app;
    (void)done;
    g_io_done++;
}

const dp_app_manifest_t dp_app_test_excl_manifest = {
    .name              = "Test-Excl",
    .psram_arena_bytes = TE_ARENA_BYTES,
    .sram_quota_bytes  = TE_SRAM_BYTES,
    .max_cache_pages   = 0,
    .worker_policy     = DP_WORKER_NONE,
    .display_mode      = DP_DISPLAY_EXCLUSIVE_PANEL,
    .on_open           = te_open,
    .on_close          = NULL,   /* dp_app_free_all() returns the strip    */
    .on_suspend        = NULL,
    .on_resume         = NULL,
    .on_key            = te_key,
    .on_frame          = te_frame,
    .on_io_done        = te_io_done,
};

/* ---- test seams (test_host.c) -------------------------------------- */

uint32_t dp_app_test_excl_frames(void) { return g_frames; }
uint32_t dp_app_test_excl_keys(void)   { return g_keys; }
int      dp_app_test_excl_io_done(void) { return g_io_done; }
void     dp_app_test_excl_set_refuse_open(bool refuse) { g_refuse_open = refuse; }