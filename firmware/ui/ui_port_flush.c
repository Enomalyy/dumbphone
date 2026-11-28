/*
 * ui_port_flush.c — the region flush (ui_port.h), shared by both targets.
 *
 * This is the one part of the port that is pure contract: LVGL hands a dirty
 * rectangle, the port hands it to hal_display_blit_area(), and nothing else
 * happens. The host backend copies the region into its shadow panel and
 * presents just that region; the S3 backend DMAs just that window to the
 * panel. Neither is a full-frame blit, and that is the whole point of the
 * area contract (ui-architecture.md §3.1, §16.5).
 *
 * Presenting the whole display is the backend's business, not the UI's.
 */

#include <stdint.h>
#include <stdio.h>

#include "lvgl.h"

#include "hal/hal_display.h"
#include "ui/ui_port.h"

/* Optional flush instrumentation (build with -DUI_FLUSH_STATS=1): counts the
 * bytes pushed through hal_display_blit*, the flush count, and the largest
 * single area. Off by default — none of this compiles into a normal build.
 * The summary is printed by the target that can exit (the host port). */
#ifdef UI_FLUSH_STATS
uint64_t ui_port_flush_bytes;
uint32_t ui_port_flush_count;
uint16_t ui_port_flush_max_w, ui_port_flush_max_h;
#endif

void ui_port_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    hal_display_info_t info;
    hal_display_info(&info);

    int x = (int)area->x1;
    int y = (int)area->y1;
    int w = (int)(area->x2 - area->x1 + 1);
    int h = (int)(area->y2 - area->y1 + 1);

    /* LVGL never asks for an area outside the display, but a bad panel/driver
     * pairing must not become a wild write or a silent dropped frame. */
    if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
        x + w > (int)info.width || y + h > (int)info.height) {
        static bool area_warned;
        if (!area_warned) {
            area_warned = true;
            printf("ui_port: flush area (%d,%d %dx%d) outside the %dx%d panel "
                   "— skipped\n", x, y, w, h, info.width, info.height);
        }
        lv_display_flush_ready(disp);
        return;
    }

    /* Rows are handed over packed (w*2 bytes). LVGL's own buffer is packed
     * while LV_DRAW_BUF_STRIDE_ALIGN is 1 (the host lv_conf), but a device
     * lv_conf that pads rows for cache alignment would break that silently,
     * so read the real stride and fall back to row-by-row presentation. */
    lv_draw_buf_t *buf = lv_display_get_buf_active(disp);
    size_t stride = (buf && buf->header.stride) ? buf->header.stride
                                                : (size_t)w * 2;
    int rc;
    if (stride == (size_t)w * 2) {
        rc = hal_display_blit_area(px, (uint16_t)x, (uint16_t)y,
                                   (uint16_t)w, (uint16_t)h);
    } else {
        rc = 0;
        for (int ry = 0; ry < h; ry++) {
            rc |= hal_display_blit_area(px + (size_t)ry * stride,
                                        (uint16_t)x, (uint16_t)(y + ry),
                                        (uint16_t)w, 1);
        }
    }
    if (rc != 0) {
        static bool blit_warned;
        if (!blit_warned) {
            blit_warned = true;
            printf("ui_port: hal_display_blit_area rejected a %dx%d area at "
                   "(%d,%d)\n", w, h, x, y);
        }
    }
#ifdef UI_FLUSH_STATS
    {
        uint32_t area_px = (uint32_t)w * (uint32_t)h;
        ui_port_flush_bytes += (uint64_t)w * h * 2;
        ui_port_flush_count++;
        if (area_px > (uint32_t)ui_port_flush_max_w * ui_port_flush_max_h) {
            ui_port_flush_max_w = (uint16_t)w;
            ui_port_flush_max_h = (uint16_t)h;
        }
    }
#endif
    lv_display_flush_ready(disp);
}
