/*
 * ui_field.h — the shared text editor and its T9 candidate ribbon (#34 P1b).
 *
 * ONE editor for every place the phone types: the compose row (#25), the
 * search box (#29) and the dial field (#22) embed this instead of growing
 * their own. It owns the buffer, the caret, the keyboard modes, the candidate
 * ribbon and the key/touch binding; it owns no page, no navigation and no
 * dictation. `ui_fieldlab.c` is its harness surface (the `--screen field`
 * scene); real pages embed it through ui_field_build().
 *
 * Authority: docs/t9-keyboard-design.md §5. The behaviours that must not
 * drift:
 *   - Slot 1 is the best EXACT-length match. The engine already sorts the
 *     exact group first (model/t9.c's cand_cmp), so no longer prefix
 *     completion can ever become Slot 1 while an exact match exists.
 *   - Trailing slots may be prefix completions of the typed digits; they are
 *     DRAWN DIMMED and commit the whole word plus a space in one tap.
 *   - `0` commits the active word (Slot 1 unless the user moved the
 *     highlight with `*`/arrows) and appends its space.
 *   - `1` cycles smart punctuation (. , ? ! ' -) in place, pulling a trailing
 *     auto-space back before the mark and re-adding it after.
 *   - `*` / D-pad L/R move the highlight; OK commits the highlighted pill.
 *   - `#` cycles the input mode T9 → ABC → 123 → T9 (tap). HOLD `#` toggles
 *     the keyboard language En ⇄ עברית (the field is display-free: the switch
 *     goes through `lang_cb`, wired by the caller) — with ONE exception:
 *     an unresolved word of raw digits (§5.2's unknown word) is spelled by
 *     the hold instead, because that is the one word with no other way in.
 *     The spell-then-commit path (§5.2) is unchanged: space commits it,
 *     learns it into the overlay and returns to T9.
 *   - Backspace re-opens the last word: after "good " it deletes the space
 *     and re-hydrates the T9 state (4663) with the ribbon back on screen.
 *
 * Pure enough to test: with no view built (root == NULL) every key path runs
 * and nothing touches LVGL. `just test-host` drives exactly that.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#include "hal/hal_input.h"
#include "model/t9.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_FIELD_TEXT_MAX  240   /* bytes of committed text (UTF-8)      */
/* #48: the box grows a line at a time and stops at this cap ("halfway up
 * the screen" at 320x480); the line-height step and the chars-per-line
 * heuristic live here so the state machine can size the box without LVGL. */
#define UI_FIELD_PUNCT_N    6   /* punctuation options in the picker (#48) */
#define UI_FIELD_MAX_ROWS   5
#define UI_FIELD_LINE_H     20   /* px per wrapped line                   */
#define UI_FIELD_CHARS_PER_LINE 26 /* coarse wrap estimate for the d-pad  */
#define UI_FIELD_PILLS       4   /* ribbon slots (design note §10 q2: 3
                                  * on a 320-px panel — 4 fits at 73 px,
                                  * all >= 42 px tall)                  */
#define UI_FIELD_CAND       32   /* candidates kept per query (ribbon +  */
                                 /* the exact-group count Slot 1 needs)  */
#define UI_FIELD_MT_TIMEOUT_MS 1000 /* multi-tap: a pause this long starts a
                                     * new letter on the same key (the only
                                     * way "ll" is typable)                */
#define UI_FIELD_NUM_MAX   24   /* digits a dial number may hold (#22) —
                                 * E.164 is 15; pauses/wait marks need slack */

typedef enum {
    UI_FIELD_MODE_T9 = 0,    /* one press per letter, candidates       */
    UI_FIELD_MODE_ABC,       /* multi-tap: the digit key cycles letters */
    UI_FIELD_MODE_NUM,       /* the dial field (#22): digits stay digits,
                              * no ribbon, no space, no candidates;  */
                             /* `*`/`#` are reserved and do nothing     */
    UI_FIELD_MODE_123,       /* the "123" text mode (#43): digits typed
                              * literally (0 is a digit), no ribbon, no
                              * auto space, # is live (tap cycles the
                              * mode, hold toggles the language)       */
} ui_field_mode_t;

struct ui_field;

/* Tap on the text line (#29): a page with more than one target focuses its
 * field here; a page that is nothing but a field ignores it. The callback
 * may rebuild nothing — it only sets state; the caller refreshes. */
typedef void (*ui_field_tap_cb)(struct ui_field *f, void *user);

/* The field's VIEW height changed (a ribbon appeared or collapsed, the
 * box grew or shrank): the embedding page is told so it can re-anchor
 * itself (composed row, header band, page layout). The callback fires
 * from the view's sync pass, after the height lands. NULL = nobody
 * re-anchors (the lab/demo page, which has no owner). Optional — the
 * view always syncs itself. */
typedef void (*ui_field_change_cb)(struct ui_field *f, void *user);

/* Keyboard-language toggle (#43). A field never touches settings itself
 * (it is display-free and the caller owns the UI): the caller wires this
 * once and applies the switch. No arguments beyond the user pointer. */
typedef void (*ui_field_lang_cb)(void *user);

typedef struct ui_field {
    /* Committed text: what the user already accepted. */
    char text[UI_FIELD_TEXT_MAX + 1];
    int  len;

    ui_field_mode_t mode;    /* how NEW words are typed                */

    /* Caller-owned engine and base dictionary. Either may be NULL.
     * When f->engine IS the phone's shared engine (ui_typing_engine()),
     * the dictionary is NOT read from here: every query re-resolves it
     * through ui_typing_dict() so a language toggle reaches the field on
     * the very next query (audit M1-R2). f->dict is then advisory only —
     * it is used verbatim for standalone fields handed their own engine. */
    t9_t            *engine;
    const t9_dict_t *dict;

    /* The word being composed (never in `text` until committed). */
    char      digits[T9_QUERY_MAX + 1];  /* T9 digits pressed          */
    int       ndigits;
    char      word[T9_CAND_WORD];        /* letters shown for it       */
    bool      spell;         /* this word is spelled by multi-tap      */
    hal_key_t mt_key;        /* last multi-tap key (in-place cycling)  */
    uint32_t  mt_last_ms;    /* when that key last fired (timeout)     */

    t9_cand_t cand[UI_FIELD_CAND];
    int       ncand;
    int       total;        /* candidates the engine reports (best first) */
    int       exact_n;       /* candidates with the typed length       */
    int       hi;            /* highlighted candidate (Slot 1 default) */

    int  punct_idx;          /* '1' cycle position, -1 = not cycling   */

    /* #48: the caret — a byte index into committed text. Everything inserts
     * here; the caret defaults to the end of the committed text. */
    int  caret_idx;
    /* #53: the caret blink phase. True = the caret is drawn; every keystroke
     * resets it to true, and the view toggles it on a 500 ms shell tick.
     * Only meaningful with a live (non-frozen) clock. */
    bool caret_on;
    /* #48: line count for the grown box (estimated from the buffer, capped
     * at UI_FIELD_MAX_ROWS; the view measures the boxes exactly). */
    int  rows;
    /* #48: the punctuation picker (`1`) — open, and the highlighted cap. */
    bool picker;
    int  picker_hi;
    /* #48: is the picker the field's `1` behavior? The compose row (and the
     * search box) opt in; the lab/demo field keeps the blind cycle. */
    bool picker_enabled;

    /* Focus (#29): a page with more than one target draws the caret only
     * while the field holds the keys, and reserves only the height the
     * ribbon actually takes. Defaults keep the lab page's look. */
    bool           focused;
    ui_field_tap_cb tap_cb;      /* tap on the line (#29 focus)          */
    void           *tap_user;
    ui_field_change_cb change_cb;   /* height changed — re-anchor hook    */
    void           *change_user;
    const char     *placeholder; /* dim hint while empty (#29 "Search",
                                  * #25 "Type a message"); NULL = none */

    ui_field_lang_cb lang_cb;    /* language toggle (#43, hold #)        */
    void           *lang_user;

    /* The view (all NULL until ui_field_build()). */
    lv_obj_t *root;
    lv_obj_t *box;
    lv_obj_t *line;
    lv_obj_t *hint;      /* the placeholder label (#29)                */
    lv_obj_t *caret;
    lv_obj_t *ribbon;
    lv_obj_t *pill[UI_FIELD_PILLS];
    lv_obj_t *pill_lbl[UI_FIELD_PILLS];
    lv_obj_t *ind;   /* the n/N indicator strip (#44) */


    /* #48: the punctuation picker caps (six, built hidden). */
    lv_obj_t *cap[UI_FIELD_PUNCT_N];
    lv_obj_t *cap_lbl[UI_FIELD_PUNCT_N];

    /* #53: the blink timer (view-only). */
    lv_timer_t *blink_timer;
} ui_field_t;

/* Bind the engine/dictionary and clear the buffer. Call before build. */
void ui_field_init(ui_field_t *f, t9_t *engine, const t9_dict_t *dict);

/* Clear text and composing state (the mode and the bindings stay). */
void ui_field_clear(ui_field_t *f);

/* Choose the keyboard mode. A word still being composed is committed first
 * (nothing typed is lost), then the composing state is reset. Call before
 * build; the dial page (#22) sets UI_FIELD_MODE_NUM here. */
void ui_field_set_mode(ui_field_t *f, ui_field_mode_t mode);

/* Tap # (or a tap on the typing bar's left label, #43): T9 → ABC → 123 →
 * T9. Starting from the default, one tap is still the historical T9 ⇄ ABC
 * step; 123 is the third state (#43 asks for three). NUM (the dial) is left
 * as reserved — # does nothing there. A word still being composed is
 * committed first, then the mode flips. */
void ui_field_cycle_mode(ui_field_t *f);

/* What the typing bar's left label shows for the field's current mode
 * ("ABC" / "T9" / "123"; NUM returns "123" — it is a numeric line). A pure
 * string for lv_label_set_text_static; never NULL. */
const char *ui_field_mode_label(const ui_field_t *f);

/* The language toggle (#43): the field is display-free and never touches
 * settings itself, so the caller wires this once and applies the switch.
 * The hold-# path fires it after any unresolved-word spelling check. */
void ui_field_set_lang_cb(ui_field_t *f, ui_field_lang_cb cb, void *user);

/* Build the view under `parent` at (x, y), `w` pixels wide. Idempotent for a
 * second call only in the sense that it does nothing if already built. */
void ui_field_build(ui_field_t *f, lv_obj_t *parent, int x, int y, int w);

/* One physical key. `held_ms` is the measured press duration (hold-# is
 * multi-tap) and `now_ms` the monotonic clock at release (multi-tap's
 * same-key timeout; pass 0 in tests that do not model time). Returns true
 * when the field consumed the key; false lets the shell do what it normally
 * does (BACK on an empty field leaves the page, END goes home, shoulders
 * stay the page's). */
bool ui_field_key(ui_field_t *f, hal_key_t key, uint32_t held_ms,
                  uint32_t now_ms);

/* The editable text (committed + composing), for the caller's send/save. */
const char *ui_field_text(const ui_field_t *f);

/* Copy out the message-ready text (#25): any word still composing is
 * committed first (without its trailing space), trailing spaces are trimmed,
 * and the copy never splits a UTF-8 sequence. The field itself is unchanged —
 * the caller clears it once the send was accepted. */
void ui_field_take_text(ui_field_t *f, char *out, size_t n);

/* Insert a string at the caret (#25's STT): a composing word is committed
 * first and the insert is space-separated from the text before it. Bounded
 * by UI_FIELD_TEXT_MAX. */
void ui_field_insert(ui_field_t *f, const char *s);

/* Accessors for the harness page and the host tests. */
ui_field_mode_t ui_field_mode(const ui_field_t *f);
bool            ui_field_spelling(const ui_field_t *f);
void ui_field_set_picker_enabled(ui_field_t *f, bool on);

int             ui_field_ndigits(const ui_field_t *f);
int             ui_field_ncand(const ui_field_t *f);
int             ui_field_exact_count(const ui_field_t *f);
int             ui_field_total(const ui_field_t *f);
int             ui_field_highlight(const ui_field_t *f);
const char     *ui_field_word(const ui_field_t *f);
/* Pills actually drawn (candidates + a trailing "+ ADD" when unknown). */
int             ui_field_pill_count(const ui_field_t *f);

/* T9-1/T9-2 — auto-capitalisation. Armed at a sentence start: field start
 * (or spaces only), or after `.`, `!`, `?` or a newline, trailing auto-spaces
 * allowed. The state is derived from the committed text in front of the
 * caret, never latched — so it cannot silently turn off mid-word: a
 * composing word is not in the text yet and the context stays stable for the
 * whole word. When armed, the composing word and every ribbon pill show the
 * capitalised form (the ribbon reflects it), and committing folds the first
 * ASCII letter at splice time; the overlay still stores lowercase truth.
 * Hebrew and other caseless scripts are a no-op (ASCII a-z only). */
bool            ui_field_caps_armed(const ui_field_t *f);
/* The pill word the view draws for candidate slot i (test seam: proves the
 * ribbon reflects the caps state without touching LVGL). */
const char     *ui_field_cand_word(const ui_field_t *f, int i);

/* Redraw after the caller changed state through ui_field_key() (the key
 * handler is display-free; the view is synced here). No-op before build. */
void ui_field_refresh(ui_field_t *f);

/* Focus (#29). While unfocused the caret is not drawn (a page with a list
 * under the box must show which target owns the keys) and no ribbon is
 * shown. The state itself is display-free; call ui_field_refresh() after a
 * change to apply it. Default: focused (a field that IS the page). */
void ui_field_set_focus(ui_field_t *f, bool focused);
bool ui_field_focused(const ui_field_t *f);

/* Does the ribbon occupy space right now (focused and pills to show)? The
 * embedding page sizes its header band from ui_field_height(). */
bool ui_field_ribbon_shown(const ui_field_t *f);

/* The field's current footprint: the text line alone, or the line plus the
 * ribbon. The page reserves exactly this (see ui_list_set_head_h). */
int  ui_field_height(const ui_field_t *f);

/* Commit the in-flight composition (the word being typed) without its
 * trailing space; the composing state resets. Nothing is lost — call it
 * when the field is about to change language / mode / focus. No-op when
 * the field is idle. */
void ui_field_commit_pending(ui_field_t *f);

/* Move the view (a page re-laying out its header band). */
void ui_field_move(ui_field_t *f, int x, int y);

/* A tap on the text line (touch is the field's focus affordance, #29). */
void ui_field_set_tap_cb(ui_field_t *f, ui_field_tap_cb cb, void *user);

/* Hook for "the field's view height changed": set by the embedding page
 * once it exists (the callback must be safe to call at any time, including
 * from within ui_field_refresh during a built view). */
void ui_field_set_change_cb(ui_field_t *f, ui_field_change_cb cb, void *user);

/* A dim hint drawn inside the empty line ("Search", "Type a message"). The
 * caller owns the string (a literal); NULL clears it. */
void ui_field_set_placeholder(ui_field_t *f, const char *text);

/* #48: the field's current line count (capped at UI_FIELD_MAX_ROWS).
 * The view calls ui_field_update_rows() before reading it. */
int ui_field_rows(const ui_field_t *f);

/* #48: re-derive the line estimate from the buffer (call before reading
 * ui_field_rows()/ui_field_height() after any edit). */
void ui_field_update_rows(ui_field_t *f);
/* #48: the caret (a byte index into committed text) and its clamp. */
int  ui_field_caret(const ui_field_t *f);

/* Chat-nav batch #3 (Eli, 10/12): true when the caret sits on the field's
 * FIRST line — the d-pad UP has nowhere further up to go, and the
 * conversation page takes the key (leave TYPE, enter NAV). Coarse wrap
 * estimate, the same one the caret line-moves use. NULL-safe: a NULL
 * field is "at the top". */
bool ui_field_caret_at_top(const ui_field_t *f);
void ui_field_set_caret(ui_field_t *f, int caret);
/* Touch-driven caret placement ("touching elsewhere ends the composition"):
 * a pending word is committed at its anchor (the current caret) and
 * `byte` (a byte index into the same content — committed text with the
 * pending word spliced at its anchor) becomes the caret. Returns the
 * caret actually set. */
int  ui_field_place_caret(ui_field_t *f, int byte);
/* #53: the blink phase (true = caret drawn) and its reset. */
bool ui_field_caret_on(const ui_field_t *f);
void ui_field_set_caret_on(ui_field_t *f, bool on);
/* #49 harness escape hatch: force the caret off regardless of the phase.
 * Only the harness sets this; NULL/false restores normal behaviour. */
void ui_field_force_caret_off(bool on);
/* #48: the punctuation picker state. */
bool ui_field_picker_open(const ui_field_t *f);
int  ui_field_picker_hi(const ui_field_t *f);
/* Tap a picker cap (#48): closes the picker and inserts the mark in place. */
void ui_field_picker_tap(ui_field_t *f, int idx);
/* The punctuation table is the picker's source of truth; callers mirror it. */
extern const char UI_FIELD_PUNCT[];
/* Theme / font / geometry changes: restyle in place, or re-lay out after the
 * content area moved (spec §14.9). Both are no-ops before build. */
void ui_field_restyle(ui_field_t *f);
void ui_field_relayout(ui_field_t *f);

#ifdef __cplusplus
}
#endif
