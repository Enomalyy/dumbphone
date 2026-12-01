/*
 * ui_wallpaper_select.h — Settings > Display > Wallpaper: the selector page
 * (stage 3 of the ui-qol relay).
 *
 * It is a SELECTOR, not an editor: it shows the six #54 designs (plus NONE)
 * the way HOME will actually look, and nothing else. The preview is HOME's
 * own built screen — the same object tree, restyled through ui_home_restyle()
 * with the candidate pinned by ui_wallpaper_set_preview() — so the wallpaper,
 * the theme, the hint line, the status bar's neighbours and the unread badge
 * cannot drift from the real thing.
 *
 * The design's name and two arrow chips float over that render; the arrows are
 * tappable and LEFT/RIGHT cycle the same ring. OK applies and persists the
 * candidate; BACK (or END/lock) hands HOME back with the stored choice and
 * nothing written.
 *
 * Owns: the overlay (name label + two arrow chips) parented to HOME's root,
 * the candidate/original ids, this page's keymap. Must not touch: HOME's
 * widgets, the navigation stack, the stored setting (only apply() writes).
 */
#pragma once

#include <stdbool.h>

#include "lvgl.h"
#include "ui_keymap.h"
#include "ui_pages.h"

/* Build the page. The registry's root is an empty slot (the page has no
 * furniture of its own); the overlay is built INSIDE HOME's root so the
 * preview is HOME itself. `parent` is the shell's content area. */
lv_obj_t *ui_wallpaper_select_build(lv_obj_t *parent);

/* The contextual keymap: LEFT/RIGHT cycle, OK applies, BACK returns. */
const keymap_t *ui_wallpaper_select_keymap(void);

/* Show / hide. on_show starts the preview from the stored choice; on_hide
 * clears it and re-wears HOME with what is actually saved. */
void ui_wallpaper_select_on_show(void);
void ui_wallpaper_select_on_hide(void);

/* LEFT/RIGHT and either arrow's tap: move the candidate one design in the
 * ring and re-wear the preview. Nothing is persisted. */
void ui_wallpaper_select_cycle(int dir);

/* OK: persist the candidate through the settings path (the ONE write) and
 * end the preview. The shell then pops the page back. */
void ui_wallpaper_select_apply(void);

/* The candidate being previewed, and the stored choice the page opened on
 * (ui_wp_type_t values). */
int ui_wallpaper_select_candidate(void);
int ui_wallpaper_select_original(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_wallpaper;
