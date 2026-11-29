/* scratch_tray_seq.c — TEMP #27: replicate the app's shot-mode sequence
 * (boot render -> delete old page -> create menu page -> settle) to
 * reproduce the half-rendered phone glyph. Delete after use. */
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "ui/ui_icons.h"

static uint8_t g_buf[320 * 480 * 2]; /* RGB565 */

static void flush_cb(lv_display_t *d, const lv_area_t *area, uint8_t *px)
{
    (void)area; (void)px;
    lv_display_flush_ready(d);
}

static int ink_count(const uint8_t *buf, int x0, int y0, int x1, int y1)
{
    int n = 0;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            uint16_t p = buf[y * 320 * 2 + x * 2] | buf[y * 320 * 2 + x * 2 + 1] << 8;
            if (p != 0x141B) n++;
        }
    return n;
}

int main(int argc, char **argv)
{
    int warm = argc > 1 && !strcmp(argv[1], "warm");
    lv_init();
    lv_display_t *d = lv_display_create(320, 480);
    lv_display_set_buffers(d, g_buf, NULL, sizeof g_buf, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(d, flush_cb);
    memset(g_buf, 0x14, sizeof g_buf);

    lv_font_t *icon = lv_tiny_ttf_create_file("A:assets/fonts/FA-Solid.ttf", 22);
    lv_font_t *he   = lv_tiny_ttf_create_file("A:assets/fonts/DroidSansHebrew-Regular.ttf", 22);
    lv_font_t *em   = lv_tiny_ttf_create_file("A:assets/fonts/NotoEmoji-Subset.ttf", 22);
    if (he && em) he->fallback = em;
    lv_font_t *outer = he ? he : em;
    if (icon && outer) icon->fallback = outer;

    /* Warm-up: render other glyphs first, like the app's boot does. */
    if (warm) {
        lv_obj_t *w = lv_label_create(lv_screen_active());
        lv_label_set_text(w, I_COMMENT);
        lv_obj_set_style_text_font(w, icon, 0);
        lv_obj_set_pos(w, 10, 400);
        lv_refr_now(d);
        lv_obj_delete(w);
    }

    /* Menu page: four cells + labels. */
    struct { const char *name; const char *g; } gs[] = {
        { "comment", I_COMMENT }, { "phone", I_PHONE },
        { "map-pin", I_MAP_PIN }, { "gear", I_GEAR },
    };
    for (int i = 0; i < 4; i++) {
        int cx = 80 * i + 40;
        lv_obj_t *box = lv_obj_create(lv_screen_active());
        lv_obj_set_size(box, 28, 26);
        lv_obj_set_pos(box, cx - 14, 28); /* app tray sits at y~28 */
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(box, lv_color_hex(0x141B17), 0);
        lv_obj_t *ic = lv_label_create(box);
        lv_label_set_text(ic, gs[i].g);
        lv_obj_set_style_text_font(ic, icon, 0);
        int ih = (int)lv_font_get_line_height(icon);
        lv_obj_set_width(ic, 28);
        lv_obj_set_pos(ic, 0, ih > 26 ? 0 : (26 - ih) / 2);
        lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(ic, lv_color_hex(0x8FA391), 0);
    }

    for (int f = 0; f < 10; f++) lv_refr_now(d);

    for (int i = 0; i < 4; i++) {
        int cx = 80 * i + 40;
        printf("%-8s ink_px=%d\n", gs[i].name,
               ink_count(g_buf, cx - 13, 29, cx + 13, 53));
    }
    return 0;
}
