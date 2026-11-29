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
    int total = t9_candidates_page(f->engine, f->dict, f->digits, 0,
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
    if (had) {
        int room = UI_FIELD_TEXT_MAX - f->len;
        int need = (int)strlen(f->word) + (with_space ? 1 : 0);
        if (need <= room) {
            strcpy(f->text + f->len, f->word);
            f->len += (int)strlen(f->word);
        }
        if (f->spell || f->mode == UI_FIELD_MODE_ABC) {
            if (f->engine) {
                /* §5.2: a word the user spelled by hand is saved. */
                t9_learn(f->engine, f->word);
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
                t9_accept(f->engine, f->word);
            }
        }
    }
    if (with_space && f->len > 0 && f->text[f->len - 1] != ' ' &&
        f->len < UI_FIELD_TEXT_MAX) {
        f->text[f->len++] = ' ';          /* the word's trailing space */
        f->text[f->len] = '\0';
    }
    word_reset(f);
    f->punct_idx = -1;
}

static void insert_space(ui_field_t *f)
{
    if (f->len == 0 || f->text[f->len - 1] != ' ') {
        if (f->len < UI_FIELD_TEXT_MAX) {
            f->text[f->len++] = ' ';
            f->text[f->len] = '\0';
        }
    }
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
    return f && f->focused && ui_field_pill_count(f) > 0;
}

bool ui_field_pill_is_add(const ui_field_t *f, int i)
{
    return pill_has_add(f) && i == ui_field_cand_slots(f);
}

/* ------------------------------------------------------------------ */
/* Key semantics                                                       */
/* ------------------------------------------------------------------ */

static void punct_insert(ui_field_t *f)
{
    if (f->word[0]) {
        commit_word(f, false);   /* "hello" + 1 = "hello? ": settle first */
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
    if (key == f->mt_key && utf8_has(letters, last)) {
        /* Same key pressed again: cycle the letter in place, so "444" is
         * h -> i -> g without ever leaving the word. */
        char next[8];
        utf8_next_in(letters, last, next, sizeof next);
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
        return true;
    }

    if (f->len == 0) {
        return false;               /* empty field: let the shell go back */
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
                query(f);
                /* Keep the user's spelling if it is one of the shown pills. */
                for (int i = 0; i < f->ncand && i < UI_FIELD_PILLS; i++) {
                    if (strcmp(f->cand[i].word, token) == 0) {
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
            return true;
        }
    }

    if (!rehydrated) {
        int start = utf8_prev(f->text, f->len);
        f->len = start;
        f->text[start] = '\0';
    }
    return true;
}

/* The dial field (#22): a digit goes into the number as itself — no T9
 * candidates, no auto-space, no learning. `*` and `#` are reserved for
 * #23/#24 and deliberately do nothing here (issue #22's own option); they
 * are still CONSUMED so a page's keymap never sees them as actions. */
static bool num_digit(ui_field_t *f, hal_key_t key)
{
    if (f->len >= UI_FIELD_NUM_MAX) {
        return true;   /* a number cannot grow past UI_FIELD_NUM_MAX */
    }
    f->text[f->len++] = (char)('0' + (key - HAL_KEY_DIGIT_0));
    f->text[f->len] = '\0';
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
        if (f->len == 0) {
            return false;          /* empty number: let the page leave */
        }
        f->text[--f->len] = '\0';  /* ASCII digits: one byte, one digit */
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
    f->mode = UI_FIELD_MODE_T9;
    f->mt_key = HAL_KEY__COUNT;
    f->punct_idx = -1;
    f->focused = true;   /* a field that IS the page owns the keys */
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
    f->punct_idx = -1;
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
    if (f->len > 0 && f->text[f->len - 1] != ' ') {
        insert_space(f);
    }
    int room = UI_FIELD_TEXT_MAX - f->len;
    if (room <= 0) {
        return;
    }
    size_t k = strlen(s);
    if ((int)k > room) {
        k = (size_t)room;
        while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) {
            k--;
        }
    }
    memcpy(f->text + f->len, s, k);
    f->len += (int)k;
    f->text[f->len] = '\0';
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

bool ui_field_key(ui_field_t *f, hal_key_t key, uint32_t held_ms,
                  uint32_t now_ms)
{
    if (!f) {
        return false;
    }
    bool consumed = true;

    if (f->mode == UI_FIELD_MODE_NUM || f->mode == UI_FIELD_MODE_123) {
        return num_key(f, key, held_ms);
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

    case HAL_KEY_DIGIT_1:               /* smart punctuation (§5.3) */
        punct_insert(f);
        break;

    case HAL_KEY_STAR:                  /* classic Next key (§6) */
        move_highlight(f, 1);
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
        if (f->word[0]) {
            commit_word(f, true);   /* the highlighted pill (§5.1) */
        }
        break;                      /* nothing composing: nothing to accept */

    case HAL_KEY_LEFT:
        move_highlight(f, -1);
        break;
    case HAL_KEY_RIGHT:
        move_highlight(f, 1);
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

