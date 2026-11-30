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

#include "hal/hal_display.h"

static uint8_t s_backlight = 100;   /* what hal_display_init leaves behind */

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

/* The test binary has no panel: it reports the identity geometry and the
 * LVGL flush (ui_port_flush.c) drains into a no-op blit. */
void hal_display_info(hal_display_info_t *out)
{
    out->width = 320;
    out->height = 480;
    out->bpp = 16;
}

int hal_display_blit_area(const void *pixels, uint16_t x, uint16_t y,
                          uint16_t w, uint16_t h)
{
    (void)pixels;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    return 0;
}
