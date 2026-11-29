/*
 * t9.h — the T9 engine: candidates, ranking, the user overlay (issue #34 P1a).
 *
 * Pure C, no LVGL and no UI. It answers one question — "given the digits the
 * user has pressed, what are the best words?" — and owns the two pieces of
 * state that make T9 feel personal: the user's own words and a recency boost
 * cache. The base dictionary is never modified; it is a read-only blob read
 * through model/t9_dict.h (mmap'd flash on the device, a file image on the
 * host). See docs/t9-keyboard-design.md §2 and §4.
 *
 * Ranking, as the design note requires:
 *   - exact-length matches always sort before prefix completions (Slot 1 is
 *     locked to the best exact match, so a longer word can never steal it);
 *   - within a group, lower score wins: base rank, minus boosts for words the
 *     user has actually accepted, with user-added words above stock words.
 *
 * Hebrew is agglutinative, so when a query has no exact match the engine
 * peels a leading function letter (ו ב ל כ מ ש ה) or a common suffix (ים ות
 * נו ך י) and retries the remainder. The rebuilt word is marked
 * T9_CAND_PEELED and scored a little behind a real surface form, so a
 * dictionary hit always wins over a reconstruction (#34's Hebrew comment).
 *
 * The overlay is deliberately small and fixed-size (it must fit in SRAM next
 * to Wi-Fi and audio buffers). Persistence is the caller's job: t9_export()
 * writes a text form that setting/LittleFS storage can keep; t9_import()
 * restores it. Language selection is per engine instance.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "model/t9_dict.h"

#ifdef __cplusplus
extern "C" {
#endif

#define T9_CAND_WORD   40          /* display buffer; Hebrew is 2 bytes/letter */
#define T9_USER_CAP    512         /* design note §4: 500-1000 custom words */
#define T9_BOOST_CAP   256         /* design note §4: 256-512 boost entries */
#define T9_QUERY_MAX   T9_DICT_KEY_MAX

typedef enum {
    T9_LANG_LATIN = 0,
    T9_LANG_HEBREW = 1,
} t9_lang_t;

typedef enum {
    T9_CAND_EXACT = 1u << 0,   /* same length as the digits typed */
    T9_CAND_USER  = 1u << 1,   /* in the user overlay */
    T9_CAND_BOOST = 1u << 2,   /* the user has accepted it before */
    T9_CAND_PEELED = 1u << 3,  /* rebuilt from a prefix/suffix peel (§ below) */
} t9_cand_flag_t;

typedef struct {
    char     word[T9_CAND_WORD];
    uint8_t  keylen;           /* letters in the word (digits pressed) */
    uint8_t  flags;            /* t9_cand_flag_t */
    int16_t  score;            /* lower is better; only the order matters */
    int32_t  entry;            /* dictionary entry index, or -1 for overlay-only */
} t9_cand_t;

typedef struct {
    char     word[T9_CAND_WORD];
    char     key[T9_DICT_KEY_MAX + 1];
    uint8_t  keylen;
    uint16_t uses;
    uint32_t seq;              /* for eviction: oldest first */
} t9_user_word_t;

typedef struct {
    char     word[T9_CAND_WORD];
    uint16_t boosts;
    uint32_t seq;
} t9_boost_t;

typedef struct {
    t9_lang_t lang;
    t9_user_word_t user[T9_USER_CAP];
    int      user_n;
    t9_boost_t boost[T9_BOOST_CAP];
    int      boost_n;
    uint32_t seq;
} t9_t;

/* Factory-empty state (no user words, no boosts) and language selection.
 * Latin is the default. */
void      t9_reset(t9_t *t9);
void      t9_set_language(t9_t *t9, t9_lang_t lang);
t9_lang_t t9_language(const t9_t *t9);

/* Encode a word to its T9 key in the engine's language (apostrophes skipped,
 * finals folded for Hebrew). Returns false — and writes nothing usable — when
 * the word is empty, too long, or contains a character the keypad cannot
 * produce. `out` must hold T9_DICT_KEY_MAX + 1 bytes. */
bool t9_key_from_word(const t9_t *t9, const char *word, char *out, size_t out_len);

/* The inverse direction, for multi-tap: the letters one digit key cycles
 * through in `lang`, as a UTF-8 string — "abc" for '2', "pqrs" for '7';
 * Hebrew uses the key table's groups with finals folded onto their base
 * letter (2 -> alef bet gimel). Returns the bytes written (0 for '0', '1',
 * '*', '#' and unknown digits); `out` is always NUL-terminated when
 * out_len > 0. */
int t9_digit_letters(t9_lang_t lang, char digit, char *out, size_t out_len);

/* Candidates for a digit string ('2'..'9', 1..T9_QUERY_MAX digits). Returns
 * the number written to `out` (0..max), best first. Invalid input returns 0.
 *
 * `dict` may be NULL (overlay-only). A dictionary whose blob was rejected by
 * t9_dict_open() is ignored rather than read. */
int t9_candidates(t9_t *t9, const t9_dict_t *dict, const char *digits,
                  t9_cand_t *out, int max);

/* Paginated variant of the above (#45): the same ranking, but the caller can
 * ask for one page of `max` candidates starting at `offset`. Returns the
 * TOTAL number of candidates (best first), not the number written; write up
 * to `max` entries into `out`. Short queries (1-3 digits) now use the
 * bucket for the whole match set as well, so paging reaches past the six
 * prefix-table slots. A result set larger than the internal cap (4096) is
 * truncated best-first; the returned count is the truncated total. */
int t9_candidates_page(t9_t *t9, const t9_dict_t *dict, const char *digits,
                       int offset, t9_cand_t *out, int max);

/* Overlay maintenance.
 *   t9_learn  — add (or refresh) a user word: this is what "Add" and a
 *               committed unknown word do; it outranks stock words next time.
 *   t9_forget — remove a user word (no-op for a dictionary word; boosts for
 *               it are cleared too).
 *   t9_accept — the user picked a candidate; bump its boost so it moves up
 *               within its group next time. The base blob is untouched. */
int t9_learn(t9_t *t9, const char *word);
int t9_forget(t9_t *t9, const char *word);
int t9_accept(t9_t *t9, const char *word);
int t9_user_count(const t9_t *t9);
int t9_boost_count(const t9_t *t9);

/* Overlay persistence as text (the caller stores it wherever it likes):
 *
 *   t9u <word> <uses>
 *   t9b <word> <boosts>
 *
 * t9_export writes at most buf_len bytes (NUL-terminated) and returns the
 * length, or -1 when the buffer is too small. t9_import replaces the overlay
 * and skips malformed lines; it returns the number of lines accepted. */
int t9_export(const t9_t *t9, char *buf, size_t buf_len);
int t9_import(t9_t *t9, const char *buf);

#ifdef __cplusplus
}
#endif
