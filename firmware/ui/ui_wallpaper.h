/*
 * ui_wallpaper.h — procedural, theme-derived HOME backgrounds (#54).
 *
 * The six reference designs (ARABIAN NIGHTS, CITY, EMBER, CINDERS, SERVERSHED,
 * BATTLESTATION) are drawn as a coarse virtual grid at 4 device px per
 * virtual cell (320x480 -> 80x120), never scaled, never interpolated.
 *
 * Rules the generator honours:
 *   - Palette comes from UI_ROLE_* only (just check-colours fails the build
 *     on any RGB literal). Mapping (write-up §palette):
 *       bg -> GROUND · muted_line -> BORDER · secondary_fg -> TEXT_DIM
 *       · accent -> ACCENT. The wallpaper's own 2-4 colour ramp is art data.
 *   - Deterministic from a seed (date-derived default), so the S3, the desktop
 *     simulator and the WASM build agree — same seed, same frame.
 *   - wl_tick(now, rects, &n) reports the virtual rects that changed this
 *     tick; HOME invalidates only those (never the panel).
 *   - Static still: with animation off, each type draws the deterministic
 *     date-seeded still — the goldens use that (full-screen draw once).
 *
 * Owns: g_canvas (a lv_canvas child of HOME's root), the frame buffer, the
 * per-type generator state. Must not touch: HOME's widgets/keymap, the
 * navigation stack, the status bar.
 */
#pragma once

#include "lvgl.h"
#include <stdint.h>

typedef enum {
    UI_WP_NONE = 0,
    /* retired in leg 58: ids 1..5 (Horizon/Automata/Architecture/Oscilloscope/Pet) are invalid */
    UI_WP_ARABIAN_NIGHTS = 6,   /* #54: horizon_aurora.py port */
    UI_WP_CITY = 7,             /* #54: horizon_city.py port */
    UI_WP_EMBER = 8,             /* #54: automata_ember.py port */
    UI_WP_CINDERS = 9,           /* #54: ember2.py port */
    UI_WP_SERVERSHED = 10,      /* #54: crib3.py port */
    UI_WP_BATTLESTATION = 11,    /* #54: retro_lab.py port */
    UI_WP_COUNT   /* = 12 */
} ui_wp_type_t;

/* Human names for the picker ("NONE" ... "BATTLESTATION"). Retired ids report "NONE". */
const char *ui_wallpaper_name(int type);

/* The type the drawing path uses: the preview while one is active, else the
 * stored choice (0 = NONE). */
ui_wp_type_t ui_wallpaper_get(void);

/* Select a type (invalid values ignored). No-op until a canvas exists —
 * the HOME build attaches one. */
void ui_wallpaper_set(int type);

/* Is `type` a selectable id? (NONE or the six #54 designs; retired ids are rejected.) */
bool ui_wallpaper_valid(int type);

/* Next id in the cycling row (NONE -> ... -> BATTLESTATION -> NONE). */
int ui_wallpaper_next(int type);

/* Previous id in the same ring (NONE -> BATTLESTATION -> ... -> NONE); the
 * selector page's LEFT. An unknown (retired) id reads as NONE, like next(). */
int ui_wallpaper_prev(int type);

/* Preview seam (stage 3, ui_wallpaper_select.c): make the drawing path render
 * `type` while a selector is open, WITHOUT writing the stored choice. It
 * overrides what ui_wallpaper_get() reports — so HOME's own restyle/attach
 * path paints the candidate — and nothing is persisted. Clear it and HOME
 * wears the stored design again. */
void ui_wallpaper_set_preview(int type);
void ui_wallpaper_clear_preview(void);

/* Attach/reuse the wallpaper canvas as the first child of home_root (behind
 * the widgets). Returns the canvas, or NULL if parent is NULL. Safe to call
 * on every build; idempotent. */
lv_obj_t *ui_wallpaper_attach(lv_obj_t *home_root);

/* Delete the canvas and its frame buffer (the choice went back to NONE).
 * Idempotent; safe to call when no canvas was ever attached. */
void ui_wallpaper_detach(void);

/* Redraw the whole canvas (full still — the golden path, idempotent). */
void ui_wallpaper_redraw(void);

/* Advance animation up to `now_ms` and redraw only the changed rects.
 * `rects`/`n_out` may be NULL; when given, at most `max` virtual-cell rects
 * are returned (cell grid is 80x120 at 4x device px, or scaled 1:1 otherwise). */
void ui_wallpaper_tick(uint32_t now_ms, int max_rects, int rects[][4], int *n_out);

/* The seed used for the current draw (deterministic per-day, not from the
 * wall clock; see ui_wallpaper.c). Exposed for tests/diagnostics. */
uint32_t ui_wallpaper_seed(void);

/* Test/diagnostic hook: draw a #54 design into a caller-supplied `w * h`
 * virtual grid (palette indices 0..3) at `t` seconds, or return the 32-bit
 * grid hash of the canonical 80x120 render. Parity seam for the port. */
void ui_wallpaper_render_grid(int type, uint8_t *grid, int w, int h, double t);
uint32_t ui_wallpaper_grid_hash(double t, uint32_t seed);
uint32_t ui_wallpaper_grid_hash_type(int type, double t, uint32_t seed);

/* Pin the seed instead of the date-derived one (the golden scenes use this;
 * the device and the demo keep the date). 0 restores the date seed. */
void ui_wallpaper_set_seed(uint32_t seed);
