/*
 * hal_gram.c — pixel arithmetic over a GRAM image (see hal_gram.h).
 *
 * No IDF, no LVGL, no allocation: this compiles into the desktop binary too,
 * which is the point — the host tests prove the rectangle arithmetic the S3
 * backend depends on, without a panel (issue #35 item 1).
 */

#include "hal/hal_gram.h"

#define DP_RGB565_BYTES 2

int dp_gram_put(uint8_t *dst, int dst_w, int dst_h, int x, int y,
                int w, int h, const uint8_t *src)
{
    if (!dst || !src) {
        return -1;
    }
    if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
        x + w > dst_w || y + h > dst_h) {
        return -1;
    }
    for (int row = 0; row < h; row++) {
        const uint8_t *s = src + (size_t)row * (size_t)w * DP_RGB565_BYTES;
        uint8_t *d = dst +
            ((size_t)(y + row) * (size_t)dst_w + (size_t)x) * DP_RGB565_BYTES;
        for (int col = 0; col < w; col++) {
            /* LVGL's buffer is native-endian RGB565; the controller is MSB
             * first. Swapping here keeps every consumer of the shadow (the
             * DMA and hal_display_framebuffer) in panel byte order. */
            d[col * 2]     = s[col * 2 + 1];
            d[col * 2 + 1] = s[col * 2];
        }
    }
    return 0;
}

bool dp_gram_is_contiguous(int dst_w, int w)
{
    return dst_w > 0 && w == dst_w;
}

size_t dp_gram_offset(int dst_w, int x, int y)
{
    return ((size_t)y * (size_t)dst_w + (size_t)x) * DP_RGB565_BYTES;
}
