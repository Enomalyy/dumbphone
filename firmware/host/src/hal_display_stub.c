/*
 * hal_display_stub.c — the lamp for display-free test binaries.
 *
 * test-host links the UI modules but must never open a window, so it cannot
 * use host/src/hal_sdl_display.c (the real Tier-1 backend, SDL + bezel).
 * Until #21 no UI code touched the backlight, so no display symbol was
 * needed; now ui/ui_settings.c reads the duty to draw its row and writes it
 * when the row is pressed.
 *
 * The stub keeps the same contract as the backends: a number, clamped to
 * 0..100, remembering the last value. It is compiled into test-host only —
 * the simulator links the SDL backend instead, and two definitions of the
 * same symbol would not link.
 */

#include <stdint.h>
#include <string.h>

#include "hal/hal_display.h"
#include "model/dp_mem_budget.h"

#define STUB_PANEL_W          320
#define STUB_PANEL_H          480
#define STUB_BOUNCE_ROWS      24
#define STUB_DMA_BOUNCE_BYTES (STUB_PANEL_W * STUB_BOUNCE_ROWS * 2)

static uint8_t s_backlight = 100;   /* what hal_display_init leaves behind */
static uint8_t *s_dma_bounce;       /* 24-row internal-SRAM DMA bounce model */

int hal_display_init(void)
{
    if (!s_dma_bounce) {
        s_dma_bounce = (uint8_t *)dp_sram_alloc(DP_MEM_SUBSYS_UI,
                                                STUB_DMA_BOUNCE_BYTES);
        if (!s_dma_bounce) return -1;
    }
    s_backlight = 100;
    return 0;
}

int hal_display_set_backlight(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_backlight = percent;
    return 0;
}

uint8_t hal_display_get_backlight(void)
{
    return s_backlight;
}

/* The test binary has no panel: it reports the identity geometry and stages
 * each LVGL flush (ui_port_flush.c) through the 24-row internal-SRAM bounce
 * buffer, matching hal_display_esp32.c (Rule S1 + audit B1). */
void hal_display_info(hal_display_info_t *out)
{
    out->width = STUB_PANEL_W;
    out->height = STUB_PANEL_H;
    out->bpp = 16;
}

int hal_display_blit_area(const void *pixels, uint16_t x, uint16_t y,
                          uint16_t w, uint16_t h)
{
    if (!pixels || w == 0 || h == 0 ||
        (uint32_t)x + w > STUB_PANEL_W || (uint32_t)y + h > STUB_PANEL_H) {
        return -1;
    }
    if (s_dma_bounce) {
        const uint8_t *src = (const uint8_t *)pixels;
        size_t row_bytes = (size_t)w * 2;
        for (uint16_t strip_off = 0; strip_off < h; strip_off += STUB_BOUNCE_ROWS) {
            uint16_t strip_h = (uint16_t)(h - strip_off);
            if (strip_h > STUB_BOUNCE_ROWS) strip_h = STUB_BOUNCE_ROWS;
            memcpy(s_dma_bounce, src + (size_t)strip_off * row_bytes,
                   (size_t)strip_h * row_bytes);
        }
    }
    return 0;
}

int hal_display_flush_wait(void)
{
    /* The test backend stages every blit through the bounce buffer
     * synchronously — nothing is ever in flight (F4 drain contract). */
    return 0;
}
