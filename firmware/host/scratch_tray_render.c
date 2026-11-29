/* scratch_tray_render.c — TEMP #27: offscreen render of the four tray icon
 * labels through the exact font chain ui_shell.c builds, to find why the
 * phone glyph (0xF095) renders no ink. Delete after use. */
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
            if (p != 0x141B) /* not ground-ish black */ n++;
        }
    return n;
}

int main(void)
{
    lv_init();
    lv_display_t *d = lv_display_create(320, 480);
    lv_display_set_buffers(d, g_buf, NULL, sizeof g_buf, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(d, flush_cb);
    memset(g_buf, 0x14, sizeof g_buf);

    /* Exact chain as ui_shell.c: FA-Solid 22 + hebrew fallback + emoji. */
    lv_font_t *icon = lv_tiny_ttf_create_file("A:assets/fonts/FA-Solid.ttf", 22);
    lv_font_t *he   = lv_tiny_ttf_create_file("A:assets/fonts/DroidSansHebrew-Regular.ttf", 22);
    lv_font_t *em   = lv_tiny_ttf_create_file("A:assets/fonts/NotoEmoji-Subset.ttf", 22);
    printf("faces: icon=%p he=%p em=%p\n", (void *)icon, (void *)he, (void *)em);
    if (he && em) he->fallback = em;
    lv_font_t *outer = he ? he : em;
    if (icon && outer) icon->fallback = outer;

    /* Glyph dsc through the chained font. */
    struct { const char *name; const char *g; } gs[] = {
        { "comment", I_COMMENT }, { "phone", I_PHONE },
        { "map-pin", I_MAP_PIN }, { "gear", I_GEAR },
    };
    for (int i = 0; i < 4; i++) {
        uint32_t cp = ((uint32_t)(unsigned char)gs[i].g[0] & 0x0F) << 12 |
                      ((uint32_t)(unsigned char)gs[i].g[1] & 0x3F) << 6 |
                      ((uint32_t)(unsigned char)gs[i].g[2] & 0x3F);
        lv_font_glyph_dsc_t g;
        bool ok = lv_font_get_glyph_dsc(icon, &g, cp, 0);
        printf("%-8s chained dsc=%d adv=%d box=[%dx%d] ofs=(%d,%d)\n",
               gs[i].name, ok, g.adv_w, g.box_w, g.box_h, g.ofs_x, g.ofs_y);
    }

    /* Four labels side by side, exactly as place_cell() non-selected branch. */
    lv_obj_t *labels[4];
    for (int i = 0; i < 4; i++) {
        int cx = 80 * i + 40;
        lv_obj_t *box = lv_obj_create(lv_screen_active());
        lv_obj_set_size(box, 28, 26);
        lv_obj_set_pos(box, cx - 14, 2);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(box, lv_color_hex(0x141B17), 0);
        lv_obj_t *ic = lv_label_create(box);
        labels[i] = ic;
        lv_label_set_text(ic, gs[i].g);
        lv_obj_set_style_text_font(ic, icon, 0);
        int ih = (int)lv_font_get_line_height(icon);
        lv_obj_set_width(ic, 28);
        lv_obj_set_pos(ic, 0, ih > 26 ? 0 : (26 - ih) / 2);
        lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(ic, lv_color_hex(0x8FA391), 0);
    }

    lv_refr_now(d);
    for (int i = 0; i < 4; i++) {
        int cx = 80 * i + 40;
        printf("%-8s ink_px=%d\n", gs[i].name,
               ink_count(g_buf, cx - 13, 3, cx + 13, 27));
    }
    return 0;
}
