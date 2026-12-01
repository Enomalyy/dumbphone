/*
 * ui_typing.h — the phone's ONE T9 engine and base dictionary.
 *
 * Every surface that types embeds a ui_field (#34 P1b); they must not each
 * own an engine, because the engine carries the learned-word overlay — the
 * words the user accepted are the user's, wherever they were typed. So the
 * buffer, the language choice and the base dictionary live here once:
 * the lab page (ui_fieldlab.c, #34) and the messaging search box (#29),
 * and later the compose row (#25) and the dial field (#22), all call it.
 *
 * No LVGL here: the engine is data. The dictionary is the target's job —
 * the simulator binds the sample blob before the UI is built, the device
 * maps the flash partition on first use.
 */
#pragma once

#include <stdbool.h>

#include "model/t9.h"
#include "model/t9_dict.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The engine, language already applied from the settings. Never NULL.
 * UI thread only (the overlay is not locked). */
t9_t *ui_typing_engine(void);

/* The base dictionary in use, or NULL while none is bound and none could be
 * opened (the field then shows raw digits and the "+ ADD" path). */
const t9_dict_t *ui_typing_dict(void);

/* Bind the base dictionary (host: the sample blob read by main.c; device:
 * NULL lets the first use map the flash partition). Takes effect for the
 * next ui_typing_engine()/ui_typing_dict() call. */
void ui_typing_set_dict(const t9_dict_t *dict);

/* Re-read the keyboard-language preference (settings changed). Keeps the
 * overlay: the learned words are language-independent entries. */
void ui_typing_apply_language(void);

/* The partition label ui_typing_dict() should map on a target with flash:
 * "t9_dict" when the preference is Latin, "t9_dict_he" when Hebrew.
 * Exposed for the tests. */
const char *ui_typing_partition_label(void);

#ifdef __cplusplus
}
#endif
