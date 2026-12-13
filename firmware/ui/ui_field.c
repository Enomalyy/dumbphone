/*
 * ui_field.c — the shared T9 editor (#34 P1b). See ui_field.h for the
 * authoritative behaviour list and docs/t9-keyboard-design.md §5 for why.
 *
 * Shape: `text` is what has been committed; `word` is the one word still
 * being composed, and it is drawn straight after `text` with the caret at its
 * end. A T9 digit extends `digits`, the engine answers, and `word` mirrors
 * the highlighted candidate. A multi-tap digit (ABC123 mode, or a word the
 * user took over with HOLD #) edits `word` letter by letter instead, and the
 * ribbon goes away until the word is committed.
 *
 * This file is the STATE MACHINE: no widget is created or touched here, so
 * `just test-host` can drive every key path. ui_field_view.c draws the state
 * (text line, caret, the four candidate pills and their taps); ui_fieldlab.c
 * is the harness page. Nothing allocates after build, so typing never
 * fragments the heap.
 */

#include "ui_field_internal.h"

#include <stdint.h>
#include <string.h>

#include "ui_input.h"   /* UI_LONG_PRESS_MS */
#include "model/settings.h"  /* the phone's keyboard mode (#44) */
#include "ui_typing.h"  /* the phone's one engine/dictionary seam */

/* NOTHING here may call an LVGL function. The view lives in
 * ui_field_view.c; keeping this translation unit free of widget code is
 * what lets `just test-host` link the whole key surface. */

/* Smart punctuation, in `1`'s cycle order (§5.3). */
static const char PUNCT[] = ".,?!'-";
#define PUNCT_N ((int)sizeof PUNCT - 1)

/* ------------------------------------------------------------------ */
/* Small UTF-8 helpers (the buffer is a byte string, the caret a byte   */
/* offset — LVGL draws the whole string, we never split a sequence).    */
/* ------------------------------------------------------------------ */

static int utf8_prev(const char *s, int end)
{
    int i = end - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) {
        i--;
    }
    return i < 0 ? 0 : i;
}

static int utf8_len(const char *s)
{
    return (int)strlen(s);
}

/* Copy up to `dst_len - 1` bytes of `src` without splitting a sequence. */
static void utf8_copy(char *dst, size_t dst_len, const char *src)
{
    size_t n = strlen(src);
    if (n >= dst_len) {
        n = dst_len - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Copy exactly ONE codepoint of `src` into `out`. */
static void utf8_one(char *out, size_t out_len, const char *src)
{
    size_t k = 1;
    while ((unsigned char)src[k] && ((unsigned char)src[k] & 0xC0) == 0x80) {
        k++;
    }
    if (k >= out_len) {
        out[0] = '\0';
        return;
    }
    memcpy(out, src, k);
    out[k] = '\0';
}

/* The last codepoint of `s` as a NUL-terminated string in `out` ("" when
 * empty). Returns its start offset. */
static int utf8_last(const char *s, char *out, size_t out_len)
{
    int n = utf8_len(s);
    if (n == 0) {
        if (out_len) {
            out[0] = '\0';
        }
        return 0;
    }
    int start = utf8_prev(s, n);
    utf8_copy(out, out_len, s + start);
    return start;
}

/* Does `set` (a UTF-8 letter group) contain the single codepoint `ch`? */
static bool utf8_has(const char *set, const char *ch)
{
    size_t n = strlen(ch);
    if (n == 0) {
        return false;
    }
    for (const char *p = set; *p;) {
        size_t k = 1;
        while ((unsigned char)p[k] && ((unsigned char)p[k] & 0xC0) == 0x80) {
            k++;
        }
        if (k == n && memcmp(p, ch, k) == 0) {
            return true;
        }
        p += k;
    }
    return false;
}

/* The letter that follows `ch` in `set`, or the first one (wrap). */
static void utf8_next_in(const char *set, const char *ch, char *out,
                         size_t out_len)
{
    const char *found = NULL;
    const char *first = set;
    for (const char *p = set; *p;) {
        size_t k = 1;
        while ((unsigned char)p[k] && ((unsigned char)p[k] & 0xC0) == 0x80) {
            k++;
        }
        if (found) {
            utf8_one(out, out_len, p);   /* exactly the next letter */
            return;
        }
        if (strlen(ch) == k && memcmp(p, ch, k) == 0) {
            found = p;
        }
        p += k;
    }
    if (found) {
        utf8_one(out, out_len, set);    /* last letter wraps to the first */
        return;
    }
    if (out_len) {
        out[0] = '\0';
    }
    if (*first) {
        utf8_one(out, out_len, first);
    }
}

/* ------------------------------------------------------------------ */
/* #48 — the caret and the grown box                                   */
/* ------------------------------------------------------------------ */

/* Coarse wrap estimate for the state machine: how many lines the buffer
 * takes. The view measures the box exactly; this only caps the height.
 * Public so the view can re-derive the count before measuring. */
void ui_field_update_rows(ui_field_t *f)
{
    int n = f->len + (int)strlen(f->word);
    if (n <= 0) {
        f->rows = 1;
        return;
    }
    int lines = (n + UI_FIELD_CHARS_PER_LINE - 1) / UI_FIELD_CHARS_PER_LINE;
    if (lines < 1) {
        lines = 1;
    }
    if (lines > UI_FIELD_MAX_ROWS) {
        lines = UI_FIELD_MAX_ROWS;
    }
    f->rows = lines;
}

/* Clamp the caret into the committed text. */
static void caret_clamp(ui_field_t *f)
{
    if (f->caret_idx < 0) {
        f->caret_idx = 0;
    }
    if (f->caret_idx > f->len) {
        f->caret_idx = f->len;
    }
    /* Caret must sit on a codepoint boundary. */
    if (f->caret_idx < f->len && ((unsigned char)f->text[f->caret_idx] & 0xC0) == 0x80) {
        f->caret_idx = utf8_prev(f->text, f->caret_idx);
    }
}

/* Insert `s` at the caret. Bounded by UI_FIELD_TEXT_MAX; never splits a
 * sequence. Advances the caret past the inserted text. */
static void splice_insert(ui_field_t *f, const char *s, int slen)
{
    caret_clamp(f);
    int after = f->len - f->caret_idx;     /* bytes of text to the right */
    int room = UI_FIELD_TEXT_MAX - f->caret_idx - after;
    if (room < 0) {
        room = 0;
    }
    if (slen > room) {
        slen = room;
        while (slen > 0 && ((unsigned char)s[slen] & 0xC0) == 0x80) {
            slen--;
        }
    }
    if (slen <= 0) {
        return;
    }
    int tail_len = f->len - f->caret_idx;
    char tail[UI_FIELD_TEXT_MAX + 1];
    if (tail_len > 0) {
        memcpy(tail, f->text + f->caret_idx, (size_t)tail_len);
    }
    int new_len = f->caret_idx + slen + tail_len;
    memcpy(f->text + f->caret_idx, s, (size_t)slen);
    if (tail_len > 0) {
        memcpy(f->text + f->caret_idx + slen, tail, (size_t)tail_len);
    }
    f->len = new_len;
    f->text[f->len] = '\0';
    f->caret_idx = f->caret_idx + slen;
    ui_field_update_rows(f);
}

/* Move the caret one codepoint (or one estimated line) left/right. */
static void caret_left(ui_field_t *f)
{
    caret_clamp(f);
    if (f->caret_idx > 0) {
        f->caret_idx = utf8_prev(f->text, f->caret_idx);
    }
}
static void caret_right(ui_field_t *f)
{
    caret_clamp(f);
    if (f->caret_idx >= f->len) {
        return;
    }
    int i = f->caret_idx + 1;
    while (i < f->len && ((unsigned char)f->text[i] & 0xC0) == 0x80) {
        i++;
    }
    f->caret_idx = i;
}
static void caret_line(ui_field_t *f, int step)
{
    caret_clamp(f);
    int total_cp = 0;
    int cur_cp = 0;
    for (int b = 0; b < f->len; ) {
        if (b == f->caret_idx) {
            cur_cp = total_cp;
        }
        b++;
        while (b < f->len && ((unsigned char)f->text[b] & 0xC0) == 0x80) {
            b++;
        }
        total_cp++;
    }
    if (f->caret_idx >= f->len) {
        cur_cp = total_cp;
    }
    int lines = (total_cp + UI_FIELD_CHARS_PER_LINE - 1) / UI_FIELD_CHARS_PER_LINE;
    if (lines < 1) {
        lines = 1;
    }
    int cur_line = cur_cp / UI_FIELD_CHARS_PER_LINE;
    int col = cur_cp % UI_FIELD_CHARS_PER_LINE;
    if (cur_line >= lines) {
        cur_line = lines - 1;
        col = UI_FIELD_CHARS_PER_LINE - 1;
    }
    int target_line = cur_line + step;
    int target_cp;
    if (target_line < 0) {
        target_cp = 0;
    } else if (target_line >= lines) {
        target_cp = total_cp;
    } else {
        target_cp = target_line * UI_FIELD_CHARS_PER_LINE + col;
        if (target_cp > total_cp) {
            target_cp = total_cp;
        }
    }
    int b = 0;
    for (int cp = 0; cp < target_cp && b < f->len; cp++) {
        b++;
        while (b < f->len && ((unsigned char)f->text[b] & 0xC0) == 0x80) {
            b++;
        }
    }
    f->caret_idx = b;
}

/* Insert a single space at the caret (no doubling). */
static void insert_space(ui_field_t *f)
{
    caret_clamp(f);
    if (f->caret_idx > 0 && f->text[f->caret_idx - 1] == ' ') {
        return;
    }
    splice_insert(f, " ", 1);
}

/* ------------------------------------------------------------------ */
/* Composing state                                                     */
/* ------------------------------------------------------------------ */

/* §5.2's raw-digits word: the only case where a letter cannot be typed
 * yet and the hold-# path must spell it. */
static bool word_unresolved(const ui_field_t *f)
{
    return f->ndigits > 0 && f->word[0] != '\0' &&
           strcmp(f->word, f->digits) == 0;
}

static void word_reset(ui_field_t *f)
{
    f->digits[0] = '\0';
    f->ndigits = 0;
    f->word[0] = '\0';
    f->spell = false;
    f->mt_key = HAL_KEY__COUNT;
    f->ncand = 0;
    f->total = 0;
    f->exact_n = 0;
    f->hi = 0;
    f->picker = false;
    f->picker_hi = 0;
    ui_field_update_rows(f);
}

/* ------------------------------------------------------------------ */
/* Auto-capitalisation (T9-1 / T9-2)                                   */
/* ------------------------------------------------------------------ */

/* The armed state is not a latch that could silently turn off mid-word: it
 * is a function of the COMMITTED text in front of the caret — field start
 * (or spaces only), or one of `.`, `!`, `?` or a newline, trailing auto-spaces
 * allowed. A composing word is not in the text yet, so the context stays
 * stable for the whole word: once a sentence-start word begins, its first
 * letter stays capitalised through every digit, cycle and in-place multi-tap
 * press that follows. `1`'s smart punctuation arms it the same way (the mark
 * + fresh space puts `.!?` in front of the caret); the design doc's "arms
 * auto-capitalisation" is this derivation, not a separate latch. */
static bool caps_armed_at(const ui_field_t *f, int caret)
{
    int i = caret;
    while (i > 0 && f->text[i - 1] == ' ') {
        i--;
    }
    if (i <= 0) {
        return true;   /* field start (or spaces only): the first word */
    }
    char c = f->text[i - 1];
    return c == '.' || c == '!' || c == '?' || c == '\n';
}

/* Fold the word's first character's case: ASCII a-z only, so Hebrew and
 * every other caseless script — and raw digit words — pass through
 * untouched (T9-1's Hebrew no-op). `upper` = false also folds a capitalised
 * word back, for the overlay, which stores lowercase truth. A multibyte
 * lead byte (>= 0x80) has no case and returns untouched. */
static void fold_first_case(char *w, bool upper)
{
    unsigned char *p = (unsigned char *)w;
    if (*p == '\0' || *p >= 0x80) {
        return;
    }
    if (upper) {
        if (*p >= 'a' && *p <= 'z') {
            *p = (char)(*p - 'a' + 'A');
        }
    } else if (*p >= 'A' && *p <= 'Z') {
        *p = (char)(*p + 'a' - 'A');
    }
}

/* Re-query the engine for the current digits and point `word` at the
 * highlighted candidate. No digits = no candidates, word stays as it is
 * (a spelled word) or empties (idle). */
static void query(ui_field_t *f)
{
    f->ncand = 0;
    f->exact_n = 0;
    if (f->ndigits <= 0) {
        if (!f->spell && f->word[0]) {
            f->word[0] = '\0';
        }
        return;
    }
    /* Re-resolve the dictionary on every query. The pages that type
     * through the shared engine (compose, search, dial, flavour, lab)
     * must see whatever ui_typing serves for the CURRENT language —
     * the cached f->dict at init goes stale the moment the language
     * toggles, and t9.c refuses a mismatched dictionary. Standalone
     * fields (tests) keep the dict their caller handed in. */
    const t9_dict_t *dict = f->dict;
    if (f->engine == ui_typing_engine()) {
        dict = ui_typing_dict();
    }
    int total = t9_candidates_page(f->engine, dict, f->digits, 0,
                                   f->cand, UI_FIELD_CAND);
    if (total < 0) {
        total = 0;
    }
    f->total = total;
    int n = total < UI_FIELD_CAND ? total : UI_FIELD_CAND;
    f->ncand = n;
    for (int i = 0; i < n; i++) {
        if (f->cand[i].flags & T9_CAND_EXACT) {
            f->exact_n++;
        }
    }
    /* T9-1: the ribbon reflects the caps state — while armed, every pill
     * shows its capitalised form. Committing any pill inserts the
     * capitalised word (commit_word folds at splice time), so the display
     * never lies about what the keys produce. A fresh query refills the
     * buffer from the engine, so a disarm needs no cleanup. */
    if (caps_armed_at(f, f->caret_idx)) {
        for (int i = 0; i < n; i++) {
            fold_first_case(f->cand[i].word, true);
        }
    }
    if (f->hi >= n) {
        f->hi = 0;
    }
    if (n > 0) {
        utf8_copy(f->word, sizeof f->word, f->cand[f->hi].word);
    } else {
        /* Unknown word (§5.2): show the raw digits until the user fixes it. */
        utf8_copy(f->word, sizeof f->word, f->digits);
    }
}

/* Commit the composing word and (optionally) one space. Clears the composing
 * state; learns a word the user spelled by multi-tap into the overlay, and
 * boosts a candidate the user picked. */
static void commit_word(ui_field_t *f, bool with_space)
{
    bool had = f->word[0] != '\0';
    caret_clamp(f);
    if (had) {
        /* T9-1: the sentence-start fold happens at splice time, so every
         * committing path (0, pill tap, picker, mode switch, take_text)
         * produces the capitalised word, not just the T9 query. */
        bool arm = caps_armed_at(f, f->caret_idx);
        if (arm) {
            fold_first_case(f->word, true);
        }
        splice_insert(f, f->word, (int)strlen(f->word));
        /* The overlay and the accept boost store lowercase truth: the
         * capital was a sentence-start fold, not part of the word. */
        char taught[sizeof f->word];
        const char *taught_p = f->word;
        if (arm) {
            utf8_copy(taught, sizeof taught, f->word);
            fold_first_case(taught, false);
            taught_p = taught;
        }
        if (f->spell || f->mode == UI_FIELD_MODE_ABC) {
            if (f->engine) {
                /* §5.2: a word the user spelled by hand is saved. */
                t9_learn(f->engine, taught_p);
            }
        } else if (f->engine && (f->digits[0] != '\0')) {
            /* A dictionary/overlay hit: remember the user chose it, but the
             * base dictionary is untouched (§2). A raw-digit word is not a
             * word — nothing to accept. */
            bool is_digits = true;
            for (const char *p = f->word; *p; p++) {
                if (*p < '0' || *p > '9') {
                    is_digits = false;
                    break;
                }
            }
            if (!is_digits) {
                t9_accept(f->engine, taught_p);
            }
        }
        if (with_space && f->caret_idx > 0 && f->text[f->caret_idx - 1] != ' ' &&
            f->len < UI_FIELD_TEXT_MAX) {
            splice_insert(f, " ", 1);   /* the word's trailing space */
        }
    }
    word_reset(f);
    f->punct_idx = -1;
    caret_clamp(f);
}



/* ------------------------------------------------------------------ */
/* The ribbon's contents (the view draws these)                        */
/* ------------------------------------------------------------------ */

/* Pills showing a candidate word — exact matches first (the engine's order),
 * then prefix completions. */
static bool pill_has_add(const ui_field_t *f);

int ui_field_cand_slots(const ui_field_t *f)
{
    int n = f->ncand < UI_FIELD_PILLS ? f->ncand : UI_FIELD_PILLS;
    if (pill_has_add(f)) {
        n = n >= UI_FIELD_PILLS ? UI_FIELD_PILLS - 1 : n;
    }
    return n;
}

/* A typed word with no exact match gets "+ ADD" (§5.2): the ribbon must
 * always leave a way out of a word the dictionary does not know. */
static bool pill_has_add(const ui_field_t *f)
{
    return f->ndigits > 0 && f->exact_n == 0 && !f->spell;
}

/* How many pills are drawn: the candidate slots plus "+ ADD" when unknown. */
int ui_field_pill_count(const ui_field_t *f)
{
    int n = ui_field_cand_slots(f) + (pill_has_add(f) ? 1 : 0);
    return n > UI_FIELD_PILLS ? UI_FIELD_PILLS : n;
}

bool ui_field_ribbon_shown(const ui_field_t *f)
{
    return f && f->focused &&
           (f->picker || ui_field_pill_count(f) > 0);
}

bool ui_field_pill_is_add(const ui_field_t *f, int i)
{
    return pill_has_add(f) && i == ui_field_cand_slots(f);
}

/* ------------------------------------------------------------------ */
/* Key semantics                                                       */
/* ------------------------------------------------------------------ */

/* The lab field's pre-#48 blind cycle: `1` always cycles the mark forward,
 * never showing any option. This is what the demo field (#34 P1b) keeps — the
 * compose row and search box use the #48 picker (ui_field_set_picker_enabled). */
static void punct_insert(ui_field_t *f)
{
    if (f->word[0]) {
        commit_word(f, false);
    }
    /* Pull a trailing auto-space back before the mark (§5.3). */
    int at = f->len;
    if (at > 0 && f->text[at - 1] == ' ') {
        at--;
    }
    int idx = 0;
    if (f->punct_idx >= 0 && at > 0 &&
        f->text[at - 1] == PUNCT[f->punct_idx % PUNCT_N]) {
        idx = (f->punct_idx + 1) % PUNCT_N;   /* repeated `1` cycles it */
        at--;                                  /* replace the old mark */
    }
    int newlen = at + 2;                      /* mark + fresh space */
    if (newlen > UI_FIELD_TEXT_MAX) {
        return;
    }
    f->text[at] = PUNCT[idx];
    f->text[at + 1] = ' ';
    f->text[newlen] = '\0';
    f->len = newlen;
    f->punct_idx = idx;
    f->caret_idx = f->len;
    ui_field_update_rows(f);
}

/* #48: insert one punctuation mark at the caret, with the same single
 * trailing space the old cycle produced. Commits a half-typed word first
 * (the picker can't open inside one). `exact` = the caller picked the mark
 * from the picker (no cycle-replace); the caller is responsible for
 * closing the picker. */
static void punct_insert_mark(ui_field_t *f, int idx)
{
    if (f->word[0]) {
        commit_word(f, false);   /* settle the word first */
    }
    caret_clamp(f);
    /* Pull a trailing auto-space back before the mark (§5.3). */
    if (f->caret_idx > 0 && f->text[f->caret_idx - 1] == ' ') {
        f->len = f->caret_idx - 1 + (f->len - f->caret_idx);   /* drop the space */
        /* shift the tail over the deleted space */
        int tail = f->len;   /* == len - 1 (one byte shorter) */
        memmove(f->text + f->caret_idx - 1, f->text + f->caret_idx,
                (size_t)(f->len - (f->caret_idx - 1)));
        f->len = tail;
        f->text[f->len] = '\0';
        f->caret_idx = f->caret_idx - 1;
    }
    splice_insert(f, &PUNCT[idx], 1);
    splice_insert(f, " ", 1);
    f->punct_idx = idx;
}

static void multitap_digit(ui_field_t *f, hal_key_t key, uint32_t now_ms)
{
    char digit = (char)('0' + (key - HAL_KEY_DIGIT_0));
    char letters[16];
    if (t9_digit_letters(t9_language(f->engine), digit, letters,
                         sizeof letters) <= 0) {
        return;
    }

    /* A pause longer than the multi-tap window starts a NEW letter on the
     * same key: that is the only way "ll" or "too" is typable. */
    if (f->mt_key == key && now_ms > f->mt_last_ms &&
        now_ms - f->mt_last_ms > UI_FIELD_MT_TIMEOUT_MS) {
        f->mt_key = HAL_KEY__COUNT;
    }
    f->mt_last_ms = now_ms;

    char last[8];
    utf8_last(f->word, last, sizeof last);
    /* A capitalised first letter (T9-1) must still cycle in place: compare
     * the folded letter against the key's letter set. */
    char last_fold[8];
    utf8_copy(last_fold, sizeof last_fold, last);
    fold_first_case(last_fold, false);
    if (key == f->mt_key && utf8_has(letters, last_fold)) {
        /* Same key pressed again: cycle the letter in place, so "444" is
         * h -> i -> g without ever leaving the word. */
        char next[8];
        utf8_next_in(letters, last_fold, next, sizeof next);
        int start = utf8_prev(f->word, utf8_len(f->word));
        if (start + (int)strlen(next) < (int)sizeof f->word) {
            strcpy(f->word + start, next);
        }
    } else {
        size_t have = strlen(f->word);
        size_t add = strlen(letters) ? 1 : 0;
        if (add) {
            size_t k = 1;
            while ((unsigned char)letters[k] &&
                   ((unsigned char)letters[k] & 0xC0) == 0x80) {
                k++;
            }
            if (have + k < sizeof f->word) {
                memcpy(f->word + have, letters, k);
                f->word[have + k] = '\0';
            }
        }
    }
    f->mt_key = key;
    if (f->mode != UI_FIELD_MODE_ABC) {
        f->spell = true;   /* hold-# : this word only, then back to T9 */
    }
    f->punct_idx = -1;
    /* T9-1/T9-2: the first letter of a sentence-start word takes the
     * capital and keeps it for the whole word — the fold runs on every
     * keystroke of the word, so no cycle, pause or in-place replace can
     * drop it mid-word. */
    if (caps_armed_at(f, f->caret_idx)) {
        fold_first_case(f->word, true);
    }
}

static void t9_digit(ui_field_t *f, hal_key_t key)
{
    if (f->ndigits >= T9_QUERY_MAX || f->ndigits + 1 >= (int)sizeof f->digits) {
        return;
    }
    f->digits[f->ndigits++] = (char)('0' + (key - HAL_KEY_DIGIT_0));
    f->digits[f->ndigits] = '\0';
    f->hi = 0;
    f->punct_idx = -1;
    query(f);
}

static void digit_key(ui_field_t *f, hal_key_t key, uint32_t now_ms)
{
    if (f->mode == UI_FIELD_MODE_ABC || f->spell) {
        multitap_digit(f, key, now_ms);
        f->digits[0] = '\0';
        f->ndigits = 0;
        f->ncand = 0;
        f->exact_n = 0;
        f->hi = 0;
        return;
    }
    t9_digit(f, key);
}

static void move_highlight(ui_field_t *f, int step)
{
    if (f->ncand <= 0) {
        return;
    }
    f->hi = (f->hi + step + f->ncand) % f->ncand;
    utf8_copy(f->word, sizeof f->word, f->cand[f->hi].word);
    f->punct_idx = -1;
}

/* BACK: never lose the string, and re-open the last word (§5.3). */
static bool backspace(ui_field_t *f)
{
    f->punct_idx = -1;
    caret_clamp(f);

    if (f->word[0]) {
        int n = utf8_len(f->word);
        int start = utf8_prev(f->word, n);
        f->word[start] = '\0';
        if (f->word[0] == '\0') {
            if (f->spell) {
                /* Still spelling: the user cleared the letters to type
                 * different ones; the space is what ends the session. */
                f->digits[0] = '\0';
                f->ndigits = 0;
                f->ncand = 0;
                f->exact_n = 0;
                f->hi = 0;
            } else {
                word_reset(f);      /* the word is gone: back to idle T9 */
            }
            return true;
        }
        if (!f->spell && f->ndigits > 0) {
            /* Still composing digits: dropping a letter drops its digit. */
            f->ndigits--;
            f->digits[f->ndigits] = '\0';
            f->hi = 0;
            if (f->ndigits > 0) {
                query(f);
            } else {
                word_reset(f);
            }
        }
        ui_field_update_rows(f);
        return true;
    }

    if (f->len == 0) {
        return false;               /* empty field: BACK goes back to the page */
    }
    if (f->caret_idx == 0) {
        /* #53: a non-empty field still consumes BACK — the caret simply
         * waits at the start and nothing is deleted. Only a truly empty
         * field hands BACK back to the page. */
        ui_field_update_rows(f);
        return true;
    }

    /* Mid-text caret: delete just the character before it. */
    if (f->caret_idx < f->len) {
        int start = utf8_prev(f->text, f->caret_idx);
        int new_len = f->len - (f->caret_idx - start);
        memmove(f->text + start, f->text + f->caret_idx,
                (size_t)(f->len - f->caret_idx));
        f->len = new_len;
        f->text[f->len] = '\0';
        f->caret_idx = start;
        ui_field_update_rows(f);
        return true;
    }

    /* Trailing auto-space + a T9-encodable word: re-hydrate it. */
    bool rehydrated = false;
    if (f->text[f->len - 1] == ' ') {
        int end = f->len - 1;                  /* the word ends here */
        int start = end;
        while (start > 0 && f->text[start - 1] != ' ') {
            start--;
        }
        if (end > start) {
            char token[T9_CAND_WORD];
            int n = end - start;
            if (n >= (int)sizeof token) {
                n = (int)sizeof token - 1;
            }
            memcpy(token, f->text + start, (size_t)n);
            token[n] = '\0';

            char key[T9_DICT_KEY_MAX + 1];
            if (f->engine &&
                t9_key_from_word(f->engine, token, key, sizeof key)) {
                f->len = start;
                f->text[start] = '\0';
                utf8_copy(f->digits, sizeof f->digits, key);
                f->ndigits = (int)strlen(key);
                f->spell = false;
                f->hi = 0;
                /* The caret lands on the re-opened word BEFORE the query:
                 * the caps fold (T9-1) reads the text in front of the
                 * caret, and a stale caret past the shortened text would
                 * read as "mid-sentence" and silently drop the capital of
                 * a word that started the field (T9-2). */
                f->caret_idx = start;
                query(f);
                /* Keep the user's spelling if it is one of the shown pills —
                 * compared folded, so a capitalised word re-hydrates even
                 * while the ribbon shows caps-folded pills, and keeps its
                 * case either way. */
                for (int i = 0; i < f->ncand && i < UI_FIELD_PILLS; i++) {
                    char cand_lo[T9_CAND_WORD];
                    char token_lo[T9_CAND_WORD];
                    utf8_copy(cand_lo, sizeof cand_lo, f->cand[i].word);
                    utf8_copy(token_lo, sizeof token_lo, token);
                    fold_first_case(cand_lo, false);
                    fold_first_case(token_lo, false);
                    if (strcmp(cand_lo, token_lo) == 0) {
                        f->hi = i;
                        utf8_copy(f->word, sizeof f->word, token);
                        break;
                    }
                }
                rehydrated = true;
            }
        }
        if (!rehydrated) {
            f->len = end;                       /* just drop the space */
            f->text[end] = '\0';
            f->caret_idx = end;
            ui_field_update_rows(f);
            return true;
        }
    }

    if (!rehydrated) {
        int start = utf8_prev(f->text, f->len);
        f->len = start;
        f->text[start] = '\0';
        f->caret_idx = start;
    }
    ui_field_update_rows(f);
    return true;
}

/* The dial field (#22): a digit goes into the number as itself — no T9
 * candidates, no auto-space, no learning. `*` and `#` are reserved for
 * #23/#24 and deliberately do nothing here (issue #22's own option); they
 * are still CONSUMED so a page's keymap never sees them as actions. */
static bool num_digit(ui_field_t *f, hal_key_t key)
{
    if (f->mode == UI_FIELD_MODE_NUM && f->len >= UI_FIELD_NUM_MAX) {
        return true;   /* a number cannot grow past UI_FIELD_NUM_MAX */
    }
    caret_clamp(f);
    char d = (char)('0' + (key - HAL_KEY_DIGIT_0));
    splice_insert(f, &d, 1);
    f->punct_idx = -1;
    return true;
}

static bool num_key(ui_field_t *f, hal_key_t key, uint32_t held_ms)
{
    if (key >= HAL_KEY_DIGIT_0 && key <= HAL_KEY_DIGIT_9) {
        return num_digit(f, key);
    }
    switch (key) {
    case HAL_KEY_STAR:
        return true;               /* reserved: consumed, no effect */
    case HAL_KEY_HASH:
        if (f->mode == UI_FIELD_MODE_123) {
            /* The "123" text mode (#43): # is live. Tap cycles the mode,
             * hold toggles the language. No unresolved-word spelling here —
             * the words typed in this mode are committed one digit at a
             * time, which is what 123 means. */
            if (held_ms >= UI_LONG_PRESS_MS) {
                if (f->lang_cb) {
                    f->lang_cb(f->lang_user);
                }
            } else {
                ui_field_cycle_mode(f);
            }
        }
        return true;               /* consumed either way */
    case HAL_KEY_BACK:
        caret_clamp(f);
        if (f->len == 0) {
            return false;          /* empty number: let the page leave */
        }
        if (f->caret_idx == 0) {
            /* #53: text present, caret at start: consume, delete nothing. */
            ui_field_update_rows(f);
            return true;
        }
        int start = utf8_prev(f->text, f->caret_idx);
        int new_len = f->len - (f->caret_idx - start);
        memmove(f->text + start, f->text + f->caret_idx,
                (size_t)(f->len - f->caret_idx));
        f->len = new_len;
        f->text[f->len] = '\0';
        f->caret_idx = start;
        ui_field_update_rows(f);
        return true;
    default:
        return false;              /* OK / arrows / END: the page's */
    }
}

void ui_field_cycle_mode(ui_field_t *f)
{
    if (!f) {
        return;
    }
    if (f->mode == UI_FIELD_MODE_NUM) {
        return;   /* the dial: # is reserved there */
    }
    if (f->word[0]) {
        commit_word(f, false);   /* keep what was typed, switch for next */
    }
    if (f->mode == UI_FIELD_MODE_T9) {
        f->mode = UI_FIELD_MODE_ABC;
    } else if (f->mode == UI_FIELD_MODE_ABC) {
        f->mode = UI_FIELD_MODE_123;
    } else {
        f->mode = UI_FIELD_MODE_T9;    /* 123 -> T9 */
    }
    word_reset(f);
}

const char *ui_field_mode_label(const ui_field_t *f)
{
    if (!f) {
        return "T9";
    }
    switch (f->mode) {
    case UI_FIELD_MODE_ABC: return "ABC";
    case UI_FIELD_MODE_123:
    case UI_FIELD_MODE_NUM: return "123";
    default:                return "T9";
    }
}

void ui_field_set_lang_cb(ui_field_t *f, ui_field_lang_cb cb, void *user)
{
    if (f) {
        f->lang_cb = cb;
        f->lang_user = user;
    }
}

void ui_field_set_mode(ui_field_t *f, ui_field_mode_t mode)
{
    if (!f || f->mode == mode) {
        return;
    }
    if (f->word[0]) {
        commit_word(f, false);   /* nothing typed is lost on the switch */
    }
    f->mode = mode;
    word_reset(f);
}

/* HOLD # (§5.2): this word, and only this word, becomes multi-tap. */
void ui_field_spell_current(ui_field_t *f)
{
    if (!f->word[0]) {
        return;   /* nothing to spell yet */
    }
    if (f->digits[0] && strcmp(f->word, f->digits) == 0) {
        f->word[0] = '\0';   /* unknown word: the digits are not letters */
    }
    f->spell = true;
    f->digits[0] = '\0';
    f->ndigits = 0;    /* the ribbon is the T9 affordance; it steps aside */
    f->mt_key = HAL_KEY__COUNT;
    f->ncand = 0;
    f->exact_n = 0;
    f->hi = 0;
    f->punct_idx = -1;
}

/* Punctuation table is the SOURCE OF TRUTH for the picker too (#48). */
const char UI_FIELD_PUNCT[7] = ".,?!'-";

int  ui_field_rows(const ui_field_t *f)     { return f ? f->rows : 1; }
int  ui_field_caret(const ui_field_t *f)    { return f ? f->caret_idx : 0; }

bool ui_field_caret_at_top(const ui_field_t *f)
{
    if (f == NULL) {
        return true;
    }
    int caret = f->caret_idx;
    if (caret < 0) {
        caret = 0;
    }
    /* Code points before the caret — the same coarse unit the caret
     * line-moves divide by UI_FIELD_CHARS_PER_LINE. */
    int cp = 0;
    for (int b = 0; b < caret && b < f->len; ) {
        b++;
        while (b < f->len && ((unsigned char)f->text[b] & 0xC0) == 0x80) {
            b++;
        }
        cp++;
    }
    return (cp / UI_FIELD_CHARS_PER_LINE) == 0;
}
bool ui_field_caret_on(const ui_field_t *f) { return f ? f->caret_on : false; }
void ui_field_set_caret_on(ui_field_t *f, bool on) { if (f) f->caret_on = on; }
void ui_field_set_picker_enabled(ui_field_t *f, bool on)
{
    if (!f) {
        return;
    }
    f->picker_enabled = on;
    if (!on) {
        f->picker = false;
        f->picker_hi = 0;
    }
}

void ui_field_picker_tap(ui_field_t *f, int idx)
{
    if (!f || idx < 0 || idx >= PUNCT_N) {
        return;
    }
    f->picker = false;
    punct_insert_mark(f, idx);
    f->picker_hi = 0;
}

bool ui_field_picker_open(const ui_field_t *f) { return f ? f->picker : false; }
int  ui_field_picker_hi(const ui_field_t *f) { return f ? f->picker_hi : 0; }
void ui_field_set_caret(ui_field_t *f, int caret)
{
    if (!f) {
        return;
    }
    f->caret_idx = caret;
    caret_clamp(f);
}

/* Touch-driven caret placement. The view maps the finger onto the display
 * line (committed text with the pending word spliced at its anchor) and
 * hands us the byte; the word is settled at its anchor FIRST so the commit
 * cannot land mid-text instead of where the word was composed. The raw
 * byte lands inside the same content after the commit, so the caret is
 * placed exactly where the finger asked. */
int ui_field_place_caret(ui_field_t *f, int byte)
{
    if (!f) {
        return 0;
    }
    if (f->word[0] != '\0') {
        commit_word(f, false);   /* anchor: the caret the word composed at */
    }
    f->caret_idx = byte;
    caret_clamp(f);
    return f->caret_idx;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void ui_field_init(ui_field_t *f, t9_t *engine, const t9_dict_t *dict)
{
    if (!f) {
        return;
    }
    memset(f, 0, sizeof *f);
    f->engine = engine;
    f->dict = dict;
    /* The keyboard mode is the phone's state, not the page's: every field
     * opens in the saved mode (#44). The dial page (#22) overrides with
     * UI_FIELD_MODE_NUM right here after init. */
    const model_settings_t *s = model_settings();
    uint8_t km = s ? s->keyboard_mode : MODEL_KBM_T9;
    f->mode = km == MODEL_KBM_ABC ? UI_FIELD_MODE_ABC
              : km == MODEL_KBM_123 ? UI_FIELD_MODE_123
              : UI_FIELD_MODE_T9;
    f->mt_key = HAL_KEY__COUNT;
    f->punct_idx = -1;
    f->focused = true;   /* a field that IS the page owns the keys */
    f->caret_idx = 0;
    f->caret_on = true;   /* #53: every fresh field starts with the caret shown */
    f->rows = 1;
    f->picker = false;
    f->picker_hi = 0;
    /* #48: the picker is the field's `1` behavior by default. The lab page
     * (#34 P1b demo) opts out to keep its blind cycle — see ui_fieldlab.c. */
    f->picker_enabled = true;
}

void ui_field_set_focus(ui_field_t *f, bool focused)
{
    if (f) {
        f->focused = focused;
    }
}

bool ui_field_focused(const ui_field_t *f)
{
    return f ? f->focused : false;
}

void ui_field_set_tap_cb(ui_field_t *f, ui_field_tap_cb cb, void *user)
{
    if (f) {
        f->tap_cb = cb;
        f->tap_user = user;
    }
}

void ui_field_set_change_cb(ui_field_t *f, ui_field_change_cb cb, void *user)
{
    if (f) {
        f->change_cb = cb;
        f->change_user = user;
    }
}

/* The in-flight composition is committed (without its trailing space) and the
 * composing state is reset — nothing typed is lost when the caller must make
 * the field change language, mode or focus. No-op when the field is idle. */
void ui_field_commit_pending(ui_field_t *f)
{
    if (!f || !f->word[0]) {
        return;
    }
    commit_word(f, false);
}

void ui_field_set_placeholder(ui_field_t *f, const char *text)
{
    if (f) {
        f->placeholder = text;
    }
}

void ui_field_clear(ui_field_t *f)
{
    if (!f) {
        return;
    }
    f->text[0] = '\0';
    f->len = 0;
    f->caret_idx = 0;
    f->rows = 1;
    f->punct_idx = -1;
    f->picker = false;
    f->picker_hi = 0;
    word_reset(f);
}

void ui_field_commit_at(ui_field_t *f, int idx, bool with_space)
{
    if (idx >= 0 && idx < f->ncand) {
        f->hi = idx;
        utf8_copy(f->word, sizeof f->word, f->cand[idx].word);
    }
    commit_word(f, with_space);
}

const char *ui_field_text(const ui_field_t *f)
{
    return f ? f->text : "";
}

void ui_field_take_text(ui_field_t *f, char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    out[0] = '\0';
    if (!f) {
        return;
    }
    /* A word still being composed IS part of what the user wrote (#25: the
     * send key must not drop the half-typed last word). Committed without a
     * trailing space, because a message ends where it ends. */
    if (f->word[0]) {
        commit_word(f, false);
    }
    int len = f->len;
    while (len > 0 && f->text[len - 1] == ' ') {
        len--;   /* no trailing spaces in a message */
    }
    if ((size_t)len >= n) {
        len = (int)n - 1;
        while (len > 0 && ((unsigned char)f->text[len] & 0xC0) == 0x80) {
            len--;   /* never split a UTF-8 sequence */
        }
    }
    memcpy(out, f->text, (size_t)len);
    out[len] = '\0';
}

void ui_field_insert(ui_field_t *f, const char *s)
{
    if (!f || !s || !s[0]) {
        return;
    }
    /* A transcript lands where the caret is: after the committed text, so a
     * word still being composed is committed first (dictation and the keypad
     * write one line, #25). */
    if (f->word[0]) {
        commit_word(f, false);
    }
    caret_clamp(f);
    if (f->caret_idx > 0 && f->text[f->caret_idx - 1] != ' ') {
        insert_space(f);   /* space before the new text */
    }
    splice_insert(f, s, (int)strlen(s));
}

ui_field_mode_t ui_field_mode(const ui_field_t *f)
{
    return f ? f->mode : UI_FIELD_MODE_T9;
}

bool ui_field_spelling(const ui_field_t *f)
{
    return f ? f->spell : false;
}

int ui_field_ndigits(const ui_field_t *f) { return f ? f->ndigits : 0; }
int ui_field_ncand(const ui_field_t *f)   { return f ? f->ncand : 0; }
int ui_field_total(const ui_field_t *f)   { return f ? f->total : 0; }
int ui_field_exact_count(const ui_field_t *f) { return f ? f->exact_n : 0; }
int ui_field_highlight(const ui_field_t *f)   { return f ? f->hi : 0; }
const char *ui_field_word(const ui_field_t *f) { return f ? f->word : ""; }

bool ui_field_caps_armed(const ui_field_t *f) { return f ? caps_armed_at(f, f->caret_idx) : false; }

const char *ui_field_cand_word(const ui_field_t *f, int i)
{
    if (!f || i < 0 || i >= f->ncand) {
        return NULL;
    }
    return f->cand[i].word;
}

bool ui_field_key(ui_field_t *f, hal_key_t key, uint32_t held_ms,
                  uint32_t now_ms)
{
    if (!f) {
        return false;
    }
    /* #53: any keystroke re-shows the caret. */
    f->caret_on = true;
    bool consumed = true;

    if (f->mode == UI_FIELD_MODE_NUM) {
        return num_key(f, key, held_ms);   /* the dial: no caret movement (#48) */
    }
    if (f->mode == UI_FIELD_MODE_123) {
        /* #48: caret keys work here too — 123 is a text mode, not a dial. */
        if (key == HAL_KEY_LEFT) {
            caret_left(f);
            return true;
        }
        if (key == HAL_KEY_RIGHT) {
            caret_right(f);
            return true;
        }
        if (key == HAL_KEY_UP) {
            caret_line(f, -1);
            return true;
        }
        if (key == HAL_KEY_DOWN) {
            caret_line(f, 1);
            return true;
        }
        return num_key(f, key, held_ms);
    }

    /* #48: the punctuation picker owns LEFT/RIGHT/OK while open. */
    if (f->picker) {
        if (key == HAL_KEY_LEFT) {
            f->picker_hi = (f->picker_hi + PUNCT_N - 1) % PUNCT_N;
            return consumed;
        }
        if (key == HAL_KEY_RIGHT) {
            f->picker_hi = (f->picker_hi + 1) % PUNCT_N;
            return consumed;
        }
        if (key == HAL_KEY_OK) {
            int idx = f->picker_hi;
            f->picker = false;
            punct_insert_mark(f, idx);
            return consumed;
        }
        if (key == HAL_KEY_BACK) {
            f->picker = false;
            f->picker_hi = 0;
            return consumed;
        }
        if (key != HAL_KEY_DIGIT_1) {
            f->picker = false;   /* any other key closes the picker */
        }
        /* A repeat `1` cycles the highlight — it never inserts twice. */
        if (key == HAL_KEY_DIGIT_1) {
            f->picker_hi = (f->picker_hi + 1) % PUNCT_N;
            return consumed;
        }
    }

    switch (key) {
    case HAL_KEY_DIGIT_2:
    case HAL_KEY_DIGIT_3:
    case HAL_KEY_DIGIT_4:
    case HAL_KEY_DIGIT_5:
    case HAL_KEY_DIGIT_6:
    case HAL_KEY_DIGIT_7:
    case HAL_KEY_DIGIT_8:
    case HAL_KEY_DIGIT_9:
        digit_key(f, key, now_ms);
        break;

    case HAL_KEY_DIGIT_0:               /* space commits (§5.1) */
        if (f->word[0] || f->spell) {
            commit_word(f, true);
        } else {
            insert_space(f);
        }
        break;

    case HAL_KEY_DIGIT_1:
        if (f->picker_enabled) {
            /* Open the punctuation picker (#48). */
            if (f->word[0]) {
                commit_word(f, false);
            }
            f->picker = true;
            f->picker_hi = 0;
        } else {
            punct_insert(f);   /* the lab field's blind cycle (pre-#48) */
        }
        break;

    case HAL_KEY_STAR:                  /* classic Next key (§6) */
        if (f->word[0]) {
            move_highlight(f, 1);
        }
        break;

    case HAL_KEY_HASH:
        if (held_ms >= UI_LONG_PRESS_MS) {
            /* #43: hold # toggles the language — unless the word being
             * composed is raw digits with no candidate (§5.2), where the
             * hold spells just that word instead. */
            if (word_unresolved(f)) {
                ui_field_spell_current(f);
            } else if (f->lang_cb) {
                f->lang_cb(f->lang_user);
            }
        } else {
            ui_field_cycle_mode(f);
        }
        break;

    case HAL_KEY_OK:
        if (f->picker) {
            int idx = f->picker_hi;
            f->picker = false;
            punct_insert_mark(f, idx);
            break;
        }
        if (f->word[0]) {
            commit_word(f, true);   /* the highlighted pill (§5.1) */
        }
        break;                      /* nothing composing: nothing to accept */

    case HAL_KEY_LEFT:
        if (f->word[0]) {
            /* #56: arrows never commit a word — LEFT/RIGHT only move the
             * highlight, wrapping around the candidate list. */
            move_highlight(f, -1);
        } else {
            caret_left(f);
        }
        break;
    case HAL_KEY_RIGHT:
        if (f->word[0]) {
            move_highlight(f, 1);
        } else {
            caret_right(f);
        }
        break;

    case HAL_KEY_UP:
        if (!f->word[0]) {
            caret_line(f, -1);
        }
        break;
    case HAL_KEY_DOWN:
        if (!f->word[0]) {
            caret_line(f, 1);
        }
        break;

    case HAL_KEY_BACK:
        consumed = backspace(f);
        break;

    default:
        consumed = false;   /* END, shoulders, HOME: the page's business */
        break;
    }

    return consumed;
}

