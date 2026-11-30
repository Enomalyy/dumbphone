/*
 * lv_conf.h — LVGL v9.4 configuration for the ESP32-S3 image.
 *
 * The device side of the one LVGL pin (vendor/lvgl, wrapped by this component).
 * Only what differs from the Tier-1 simulator is written down here; everything
 * else takes LVGL's default through lv_conf_internal.h. The differences are
 * the ones the port seam implies, not taste:
 *
 *   - no filesystem, so tiny_ttf reads faces from the copy embedded in the
 *     image (LV_TINY_TTF_FILE_SUPPORT 0, ui_port_font()'s device side);
 *   - the draw buffer lives in PSRAM and is handed to a DMA, so the row stride
 *     must stay packed — ui_port_flush.c reads buf->header.stride and falls
 *     back to row-by-row presentation if it is padded, but a stride of 1 is
 *     what keeps the region contract cheap;
 *   - one task owns LVGL (spec §16.2), so no OS layer is needed.
 *
 * Refresh period and memory figures are placeholders until the board is
 * measured — throughput and animation budgets are out of scope for issue #17.
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH              16          /* RGB565, same as the panel */

/* ---- memory ------------------------------------------------------ */
#define LV_USE_STDLIB_MALLOC        LV_STDLIB_CUSTOM
/* Only honoured by the BUILTIN allocator; with CUSTOM the tracked dp_mem_budget
 * allocator owns every byte. */
#define LV_MEM_SIZE                 (64 * 1024) /* informational; style/draw pools */

/* ---- draw buffer: packed rows, as the region flush assumes ------- */
#define LV_DRAW_BUF_STRIDE_ALIGN    1
#define LV_DRAW_BUF_ALIGN           4

/* ---- tick / refresh ---------------------------------------------- */
#define LV_DEF_REFR_PERIOD          16          /* placeholder until the panel is measured */
#define LV_DPI_DEF                  130

/* ---- threading: one UI task, serialized by ui_port.h ------------- */
#define LV_USE_OS                   LV_OS_NONE

/* ---- logging ------------------------------------------------------ */
#define LV_USE_LOG                  1
#define LV_LOG_LEVEL                LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF               1

/* ---- font engine: faces come from flash, not from a directory ---- */
#define LV_USE_TINY_TTF             1
#define LV_TINY_TTF_FILE_SUPPORT    0
#define LV_TINY_TTF_CACHE_GLYPH_CNT 128
/* No kerning cache: LVGL 9.4.0's kerning comparator truncates glyph-index
 * differences into an int8_t and corrupts its rb tree; 0 takes the direct
 * (uncached) path with identical widths. See firmware/host/lv_conf.h. */
#define LV_TINY_TTF_CACHE_KERNING_CNT 0

/* ---- bidirectional text (Hebrew chat data, spec §5) -------------- */
#define LV_USE_BIDI                 1
#define LV_USE_ARABIC_PERSIAN_CHARS 0

/* ---- built-in fallback faces ------------------------------------- */
#define LV_FONT_MONTSERRAT_12       1
#define LV_FONT_MONTSERRAT_14       1
#define LV_FONT_MONTSERRAT_16       1
#define LV_FONT_MONTSERRAT_18       1
#define LV_FONT_MONTSERRAT_20       1
#define LV_FONT_DEFAULT             &lv_font_montserrat_14

/* ---- themes off: the shell paints every object explicitly -------- */
#define LV_USE_THEME_DEFAULT        0

#define LV_USE_FLOAT                1
#define LV_USE_FS_STDIO             0           /* the image has no filesystem */
#define LV_USE_VECTOR_GRAPHIC       0

#endif /* LV_CONF_H */
