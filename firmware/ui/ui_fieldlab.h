/*
 * ui_fieldlab.h — the harness surface for ui_field (#34 P1b).
 *
 * A real page so the golden gate can see the field: `--screen field` opens
 * it, key sequences and taps drive it, and screenshots/scenes.txt records
 * the states the design note's test plan asks for (collisions, dimmed
 * prefix pills, hold-# spelling, backspace re-hydration). It is not in any
 * menu — #25 (compose) and #29 (search) embed ui_field in the real pages and
 * inherit all of it.
 */
#pragma once

#include "lvgl.h"

#include "model/t9_dict.h"
#include "ui_field.h"
#include "ui_keymap.h"   /* keymap_t, hal_key_t */
#include "ui_pages.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The base dictionary the page should use. The host simulator reads the
 * sample blob through here before the UI is built (the device maps the flash
 * partition instead); NULL means "map the partition yourself". */
void ui_fieldlab_set_dict(const t9_dict_t *dict);

/* Page callbacks — the ui_pages[] row in ui_shell.c reads these. */
lv_obj_t        *ui_fieldlab_build(lv_obj_t *parent);
const keymap_t  *ui_fieldlab_keymap(void);
bool             ui_fieldlab_key(hal_key_t key, uint32_t held_ms,
                                 uint32_t now_ms);

/* The field this page owns (the shell's EDITOR-kind dispatch reads it). */
ui_field_t      *ui_fieldlab_field(void);
void             ui_fieldlab_restyle(void);
void             ui_fieldlab_relayout(void);

/* The field claims the typing strip for this screen (the shell clears the
 * strip on every screen switch, so the page re-claims it in on_show). */
void             ui_fieldlab_on_show(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_field;

#ifdef __cplusplus
}
#endif
