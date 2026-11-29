/*
 * model/search.h — the one name matcher every search surface uses.
 *
 * First caller: the messaging search box (#29), which filters chats and
 * contacts as the user types. The dial screen (#22) is the second and must
 * reuse this, not grow its own: a name found on one surface has to be found
 * on the other.
 *
 * What it is: a folded substring test, not a fuzzy scorer. ASCII case is
 * folded, Hebrew final forms (kaf/mem/nun/pe/tsadi) fold to their regular
 * forms, and leading/trailing spaces in the query are ignored — so "shalom",
 * "Shalom" and "שלום" all find the same row, and an empty query matches
 * everything (the "no filter" state).
 *
 * No allocation, no UI, no LVGL: it is a string predicate and the callers
 * decide what a match means.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Does `text` contain `query`? An empty/NULL query matches everything; a
 * NULL text matches only an empty query. */
bool model_search_match(const char *text, const char *query);

#ifdef __cplusplus
}
#endif
