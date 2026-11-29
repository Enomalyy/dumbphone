/*
 * model/dial.h — the dial screen's contact matcher (issue #22).
 *
 * The dial page types DIGITS, so it needs a different question answered than
 * the search box (#29): "which contacts do these digits point at?" A number
 * matches by its digits; a NAME matches by its T9 key (Mom = 666), which is
 * how a classic dialer shows "Mom" while you type a number.
 *
 * Ranking, as the issue asks — prefix matches first, then substring:
 *   1. the number exactly equals the digits    (you typed a known number)
 *   2. the number starts with the digits
 *   3. the name's T9 key starts with the digits
 *   4. the number contains the digits
 *   5. the name's T9 key contains the digits
 * Contact order inside a rank, so the list is stable while typing.
 *
 * No allocation, no LVGL: a predicate over the model's contact list, so the
 * host tests drive exactly what the page drives.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "model/t9.h"   /* t9_t: the language's letter -> digit table */

/*
 * Fill `out` with up to `max` contact indices matching `digits`, ranked as
 * above. An empty (or NULL) `digits` is the no-filter state: every contact,
 * in list order. `t9` supplies the letter-to-digit table for the name match
 * (the page passes ui_typing_engine(), so the dial follows the keyboard
 * language); NULL disables name matching and ranks by number alone.
 * Returns the number of indices written (0..max). `out` may not be NULL.
 */
int model_dial_matches(const t9_t *t9, const char *digits, int *out, int max);

#ifdef __cplusplus
}
#endif
