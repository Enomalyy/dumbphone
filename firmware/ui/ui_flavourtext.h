/*
 * ui_flavourtext.h — the HOME key-affordance line editor.
 *
 * The "Flavour text" row on Settings → Display opens this page: the user
 * types the line with the shared #34 T9 field (ABC mode, punctuation
 * picker), OK commits it, and the model persists it. BACK while editing
 * cancels — nothing ever writes the model from a draft, so the previous
 * value stands. The hint itself lives in ui_home.c and re-wears on
 * ui_home_restyle(), which the commit path calls directly.
 *
 * The engine and the dictionary are the phone's one T9 engine
 * (ui_typing.c), so a word learned here is a candidate in every other
 * text surface; no file I/O happens here.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"   /* lv_obj_t */
#include "ui_field.h"   /* ui_field_t */
#include "ui_keymap.h"
#include "ui_pages.h"   /* keymap_t, hal_key_t */

#ifdef __cplusplus
extern "C" {
#endif

/* The page behind the Display → "Flavour text" row. */
lv_obj_t        *ui_flavourtext_build(lv_obj_t *parent);
lv_obj_t        *ui_flavourtext_root(void);
ui_field_t      *ui_flavourtext_field(void);
const keymap_t  *ui_flavourtext_keymap(void);

/* Claims the typing strip (re-seeded on every show, like the lab page). */
void             ui_flavourtext_on_show(void);
void             ui_flavourtext_restyle(void);

/* Raw-key hook: the field owns everything except OK — OK stays the page's
 * save action (the shell dispatches ACT_ACTIVATE). */
bool             ui_flavourtext_key(hal_key_t key, uint32_t held_ms,
                                    uint32_t now_ms);

/* Commit the current draft: persist it (if changed) and re-apply HOME
 * live. Returns true if the model changed. Safe before the page is built. */
bool             ui_flavourtext_commit(void);

/* The self-contained page struct (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_flavour;

#ifdef __cplusplus
}
#endif
