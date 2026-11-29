/* scratch_glyph_metrics.c — TEMP #27 measurement; delete after use.
 * Loads the two tray icon faces exactly as ui_shell.c does and prints
 * per-glyph metrics so the centring nudge can be computed from data,
 * not by reading LVGL internals. */
#include <stdio.h>
#include "lvgl.h"
#include "ui/ui_icons.h"

static uint32_t cp_of(const char *s)
{
    /* u8"\uXXXX": 3-byte UTF-8 sequence */
    return ((uint32_t)(unsigned char)s[0] & 0x0F) << 12 |
           ((uint32_t)(unsigned char)s[1] & 0x3F) << 6 |
           ((uint32_t)(unsigned char)s[2] & 0x3F);
}

int main(void)
{
    lv_init();
    struct { const char *name; const char *g; } glyphs[] = {
        { "inbox",   I_INBOX },
        { "heart",   I_HEART },
        { "grid",    I_TH },
        { "comment", I_COMMENT },
        { "phone",   I_PHONE },
        { "map-pin", I_MAP_PIN },
        { "gear",    I_GEAR },
    };
    int px[2] = { 22, 26 };
    for (int fi = 0; fi < 2; fi++) {
        lv_font_t *f = lv_tiny_ttf_create_file("A:assets/fonts/FA-Solid.ttf", px[fi]);
        if (!f) {
            printf("== FA-Solid %dpx: FAILED to load ==\n", px[fi]);
            continue;
        }
        printf("== FA-Solid %dpx (line_h=%d) ==\n", px[fi],
               (int)lv_font_get_line_height(f));
        for (size_t i = 0; i < sizeof glyphs / sizeof glyphs[0]; i++) {
            uint32_t cp = cp_of(glyphs[i].g);
            lv_font_glyph_dsc_t g;
            if (lv_font_get_glyph_dsc(f, &g, cp, 0)) {
                printf("%-8s cp=0x%04X adv=%d box=[%dx%d] ofs=(%d,%d) "
                       "ink_cx=%.2f adv_half=%.2f nudge=%.2f\n",
                       glyphs[i].name, cp, g.adv_w, g.box_w, g.box_h,
                       g.ofs_x, g.ofs_y,
                       (double)(g.ofs_x + g.box_w / 2.0),
                       (double)g.adv_w / 2.0,
                       (double)g.adv_w / 2.0 - (double)(g.ofs_x + g.box_w / 2.0));
            } else {
                printf("%-8s cp=0x%04X MISSING\n", glyphs[i].name, cp);
            }
        }
    }
    return 0;
}
