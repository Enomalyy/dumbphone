/*
 * hal_gram.h — the panel's memory, modelled in pixels (issue #35 item 1).
 *
 * The S3 backend keeps a full-panel shadow of what is on the glass: it is the
 * source of hal_display_framebuffer() and the source of every SPI transaction.
 * Three things about that are easy to get wrong, and all three were:
 *
 *   1. a rectangle of w x h pixels is NOT w*h*2 contiguous bytes in a
 *      row-strided image unless w is the full panel width;
 *   2. the controller wants RGB565 MSB-first while LVGL renders native-endian;
 *   3. the bytes handed to the DMA must stay untouched until it finishes.
 *
 * These helpers hold the pixel arithmetic, with no IDF and no LVGL in sight, so
 * the host tests can assert it exactly (test_host.c, "gram") — the host-side
 * GRAM mock that #37 asked for, in the smallest form that is still honest.
 *
 * GRAM here means "a buffer of w x h RGB565 pixels, one row after another":
 * the panel shadow is one (320 x 480), and so is the compact staging buffer a
 * narrow rectangle is copied into before it is sent.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Copy a w x h RGB565 rectangle from a packed source (rows of w*2 bytes)
 * into `dst`, a dst_w x dst_h pixel buffer, at pixel (x, y), converting to the
 * controller's byte order. Pixels outside the rectangle are untouched.
 * Returns 0, or -1 when the rectangle leaves `dst`.
 *
 * Copying into a dst_w == w, dst_h == h buffer at (0,0) is how a rectangle is
 * compacted into a single contiguous run for the DMA. */
int dp_gram_put(uint8_t *dst, int dst_w, int dst_h, int x, int y,
                int w, int h, const uint8_t *src);

/* True when a w x h rectangle is one contiguous byte run in a dst_w-pixel
 * buffer — i.e. when it spans the full width. This is the exact condition the
 * old blit got wrong: it assumed it held for every rectangle. */
bool dp_gram_is_contiguous(int dst_w, int w);

/* Byte offset of pixel (x, y) in a dst_w-pixel RGB565 buffer. */
size_t dp_gram_offset(int dst_w, int x, int y);

#ifdef __cplusplus
}
#endif
