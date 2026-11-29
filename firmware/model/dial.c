/*
 * model/dial.c — the dial screen's ranked contact matcher. See dial.h.
 *
 * Two passes over the (small, capped) contact list: first the prefix ranks in
 * order, then the substring ranks. Nothing is allocated and nothing is
 * sorted, so the result is deterministic — the golden frames depend on it.
 */

#include "model/dial.h"

#include <string.h>

#include "model/contacts.h"

enum {
    RANK_EXACT = 0,   /* the typed digits are this contact's number */
    RANK_NUM_PREFIX,
    RANK_NAME_PREFIX,
    RANK_NUM_SUB,
    RANK_NAME_SUB,
    RANK_NONE,
};

/* Which rank a contact falls in for query `q` (non-empty). */
static int rank_of(const t9_t *t9, const char *q, size_t qn,
                   const char *name, const char *num)
{
    size_t nn = strlen(num);
    if (nn == qn && memcmp(num, q, qn) == 0) {
        return RANK_EXACT;
    }
    if (nn > qn && memcmp(num, q, qn) == 0) {
        return RANK_NUM_PREFIX;
    }
    char key[T9_DICT_KEY_MAX + 1];
    bool have_key = t9 && t9_key_from_word(t9, name, key, sizeof key);
    if (have_key && strlen(key) >= qn && memcmp(key, q, qn) == 0) {
        return RANK_NAME_PREFIX;   /* includes the whole name: 666 = Mom */
    }
    if (strstr(num, q)) {
        return RANK_NUM_SUB;
    }
    if (have_key && strstr(key, q)) {
        return RANK_NAME_SUB;
    }
    return RANK_NONE;
}

int model_dial_matches(const t9_t *t9, const char *digits, int *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int total = model_contacts_count();

    if (!digits || !digits[0]) {
        if (total > max) {
            total = max;
        }
        for (int i = 0; i < total; i++) {
            out[i] = i;
        }
        return total;
    }

    size_t qn = strlen(digits);
    int n = 0;
    for (int rank = 0; rank < RANK_NONE; rank++) {
        for (int i = 0; i < total && n < max; i++) {
            if (rank_of(t9, digits, qn, model_contact_name(i),
                        model_contact_number(i)) == rank) {
                out[n++] = i;
            }
        }
    }
    return n;
}
