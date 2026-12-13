/*
 * hal_display.h — display panel interface (Waveshare ESP32-S3-Touch-LCD-3.5:
 * 320x480 ST7796S + FT6336U, see ../../docs/board-bringup.md). Declarations
 * only; backends come in a later phase:
 *   - s3 backend: esp_lcd + esp_lcd_qemu_rgb (QEMU virtual framebuffer)
 *   - host backend: LVGL SDL2 window (Tier 1 native)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t width;   /* pixels */
    uint16_t height;  /* pixels */
    uint8_t  bpp;     /* bits per pixel (16 for RGB565) */
} hal_display_info_t;

/* Bring the panel up (bus, reset, init sequence, backlight off). */
int  hal_display_init(void);

/* Geometry of the active panel. */
void hal_display_info(hal_display_info_t *out);

/* Push a w×h rectangle of packed RGB565 pixels (each row w*2 bytes, no
 * stride) to the panel at (x, y). The rectangle must lie inside the panel;
 * out-of-range rectangles are rejected. The host backend copies it into its
 * shadow panel buffer and presents just that region; the S3 port DMAs only
 * this window to the ST7796S, which is what makes partial updates cheap on
 * real hardware. */
int  hal_display_blit_area(const void *pixels, uint16_t x, uint16_t y,
                           uint16_t w, uint16_t h);

/* Push a full frame of packed RGB565 pixels — hal_display_blit_area() over
 * the whole panel. Kept for callers that have no area to report. */
int  hal_display_blit(const void *pixels, size_t len_bytes);

/* Backlight / panel power. The percentage is stored by the backend (the
 * S3 drives LEDC on DP_PIN_BL, the host keeps the number) so the readback
 * and the demo's dim overlay see the same duty the pin was given. Values
 * above 100 are clamped; the call fails only when the backend is not up. */
int  hal_display_set_backlight(uint8_t percent);

/* The duty last asked for, 0..100. 100 before anything is set, because
 * hal_display_init() brings the lamp up at full (issue #35 item 2). */
uint8_t hal_display_get_backlight(void);

/* Pointer to the current full-frame buffer (width*height*2 bytes, packed
 * RGB565). Valid until the next blit; lets a frame-grab/screenshot backend
 * read the panel without touching the UI. */
const void *hal_display_framebuffer(void);

/* Drain: wait until no panel transfer is in flight (the kernel calls this
 * before pausing LVGL or handing the panel to an exclusive-mode app, so a
 * late DMA cannot race the app's raw frames). The S3 backend's blit is
 * already synchronous per strip, so this waits out whatever the last flush
 * left queued; the host backends have no async DMA and return 0 at once.
 * 0 on success, <0 when a transfer did not finish in the backend's timeout. */
int  hal_display_flush_wait(void);

#ifdef __cplusplus
}
#endif
