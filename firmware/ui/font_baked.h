/*
 * font_baked.h — pre-rendered LVGL bitmap fonts for the shipped default UI.
 *
 * Pixel fonts (Silkscreen 13/16/24, VT323 24, Pixelify 16) are baked at 1bpp
 * for razor-sharp pixel-perfect rendering; Hebrew fallback (DroidSansHebrew
 * 13/16/24) and Font Awesome icons (FA-Solid 13/22/26) are baked at 4bpp for
 * smooth edges. All 11 tables live in flash rodata (~57 KB total) so default
 * boot, Home, Menu, Chats, and Chat View render with zero runtime tiny_ttf
 * rasterization.
 */
#pragma once

#include <stdbool.h>
#include <string.h>
#include "lvgl.h"
#include "font_pixelify.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_font_t font_silkscreen_13;
extern const lv_font_t font_silkscreen_16;
extern const lv_font_t font_silkscreen_24;
extern const lv_font_t font_vt323_24;
extern const lv_font_t font_hebrew_13;
extern const lv_font_t font_hebrew_16;
extern const lv_font_t font_hebrew_24;
extern const lv_font_t font_fa_13;
extern const lv_font_t font_fa_22;
extern const lv_font_t font_fa_26;

/* Look up a pre-rendered bitmap font by TTF asset name and pixel size.
 * Returns NULL when no baked table exists for (name, px) so the caller falls
 * back to runtime tiny_ttf (e.g. non-default faces/sizes in Display > Font). */
static inline const lv_font_t *ui_baked_font_find(const char *name, int px)
{
    if (!name) return NULL;
    if (strcmp(name, "Silkscreen-Regular.ttf") == 0) {
        if (px == 13) return &font_silkscreen_13;
        if (px == 16) return &font_silkscreen_16;
        if (px == 24) return &font_silkscreen_24;
    } else if (strcmp(name, "VT323-Regular.ttf") == 0) {
        if (px == 24) return &font_vt323_24;
    } else if (strcmp(name, "PixelifySans-Regular.ttf") == 0) {
        if (px == 16) return &lv_font_pixelify_m;
    } else if (strcmp(name, "DroidSansHebrew-Regular.ttf") == 0) {
        if (px == 13) return &font_hebrew_13;
        if (px == 16) return &font_hebrew_16;
        if (px == 24) return &font_hebrew_24;
    } else if (strcmp(name, "FA-Solid.ttf") == 0) {
        if (px == 13) return &font_fa_13;
        if (px == 22) return &font_fa_22;
        if (px == 26) return &font_fa_26;
    }
    return NULL;
}

#ifdef __cplusplus
}
#endif
