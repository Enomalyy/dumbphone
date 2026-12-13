/*
 * settings.c — the one home for user-configurable state (spec §16.4).
 *
 * Seeded with the factory defaults — the exact state every golden frame was
 * shot with. Every mutator makes its change durable through hal_storage, so
 * a tweak on the device survives the next boot; model_settings_load() is what
 * main.c calls at startup (after hal_storage_init) to restore it.
 */
#include "model/settings.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal/hal_input.h"     /* hal_key_t: the shortcut key table */
#include "hal/hal_storage.h"
#include "model/contacts.h"     /* MODEL_CONTACTS_MAX: the contact bound */

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

/* The factory defaults — the exact state every golden frame was shot with.
 * Every process starts from this (no load call needed for sane state); */
/* model_settings_load() overlays saved values on top of it.             */
static const model_settings_t g_factory = {
    .menu_style = MODEL_MENU_CAROUSEL,
    .call_pref  = MODEL_CALL_PREF_WHATSAPP,
    .theme      = MODEL_THEME_DARK,
    .keyboard_lang = MODEL_KB_LATIN,
    .keyboard_mode = MODEL_KBM_T9,
    .brightness = 100,   /* full duty: the boot state, top of the ladder */
    .sound      = MODEL_SOUND_LOUD,
    .volume     = 70,
    .softkeys   = true,
    .msg_read_receipts = true,
    .msg_notify_preview = true,
    .msg_media_wifi = true,
    .msg_keep_media = true,
    .msg_sound     = true,
    .wallpaper  = MODEL_WALLPAPER_NONE,
    .wallpaper_animate = true,
    /* The shipped key-affordance line. Default case renders byte-identically
     * to the frames already committed: it is the same string the hint used
     * to be hard-coded with. */
    .flavour_text = "OK: MENU  ·  END: LOCK",
    /* The shipped font roles — Silkscreen 24 / VT323 24 / Pixelify 16,
     * ladder entry 0 in ui_theme.h (face ids follow ui_face_t order). */
    .fonts = {
        [0] = { 1, 24 },   /* HEADER  Silkscreen 24 */
        [1] = { 0, 24 },   /* TEXT    VT323 24      */
        [2] = { 2, 16 },   /* SUBTEXT Pixelify 16   */
    },
    .shortcut = {
        /* Issue #23: the factory keeps the old speed-dial feel — digit 1 is
         * Mom, digit 2 is Dad. The arrows start empty: an unassigned arrow
         * keeps navigating (the issue's proposed default). */
        [4] = { MODEL_SK_CONTACT, 0 },                       /* T9 key 1   */
        [5] = { MODEL_SK_CONTACT, 1 },                       /* T9 key 2   */
    },
};

static model_settings_t g_settings = g_factory;

static void seed_defaults(void)
{
    g_settings = g_factory;
}

const model_settings_t *model_settings(void)
{
    return &g_settings;
}

void model_settings_reset(void)
{
    seed_defaults();
}

/* ------------------------------------------------------------------ */
/* Mutators                                                            */
/* ------------------------------------------------------------------ */

static void save(void);   /* persistence, below */

/* Byte length of the UTF-8 sequence starting at s (2/3/4 bytes; an invalid
 * lead byte is treated as 1 so nothing is ever truncated mid-sequence). */
static int utf8_char_len(const unsigned char *s)
{
    unsigned char b = s[0];
    if (b < 0x80) {
        return 1;
    }
    if (b < 0xE0) {
        return 2;
    }
    if (b < 0xF0) {
        return 3;
    }
    return 4;
}

/* Clamp `in` to at most MODEL_SETTINGS_FLAVOUR_MAX bytes, one line (anything
 * past the first newline is dropped), never splitting a UTF-8 sequence.
 * Writes a NUL-terminated string to `out`; out must hold cap+1 bytes. */
static void flavour_clamp(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (in) {
        const unsigned char *src = (const unsigned char *)in;
        size_t len = strlen(in);
        size_t i = 0;
        while (i < len && src[i] != '\n' && src[i] != '\r') {
            int l = utf8_char_len(src + i);
            if ((size_t)i + (size_t)l > len) {
                break;   /* a sequence cut off by the end of the string */
            }
            if ((size_t)(n + l) > cap) {
                break;   /* the whole sequence does not fit the cap */
            }
            memcpy(out + n, src + i, (size_t)l);
            n += (size_t)l;
            i += (size_t)l;
        }
    }
    out[n] = '\0';
}

static void flavour_commit(const char *text)
{
    char buf[MODEL_SETTINGS_FLAVOUR_MAX + 1];
    flavour_clamp(text, buf, MODEL_SETTINGS_FLAVOUR_MAX);
    if (strcmp(g_settings.flavour_text, buf) == 0) {
        return;
    }
    memcpy(g_settings.flavour_text, buf, sizeof buf);
    save();
}

void model_settings_set_menu_style(uint8_t style)
{
    if (style >= MODEL_MENU_COUNT) {
        return;
    }
    g_settings.menu_style = style;
    save();
}

void model_settings_set_call_pref(uint8_t pref)
{
    if (pref >= MODEL_CALL_PREF_COUNT) {
        return;
    }
    g_settings.call_pref = pref;
    save();
}

void model_settings_set_theme(uint8_t theme)
{
    if (theme >= MODEL_THEME_COUNT) {
        return;
    }
    g_settings.theme = theme;
    save();
}

void model_settings_set_keyboard_lang(uint8_t lang)
{
    if (lang >= MODEL_KB_COUNT) {
        return;
    }
    g_settings.keyboard_lang = lang;
    save();
}

void model_settings_set_keyboard_mode(uint8_t mode)
{
    if (mode >= MODEL_KBM_COUNT) {
        return;
    }
    if (g_settings.keyboard_mode == mode) {
        return;   /* unchanged: no flash write */
    }
    g_settings.keyboard_mode = mode;
    save();
}

void model_settings_set_wallpaper(uint8_t type)
{
    /* Retired ids 1..5 (leg 58) are invalid; NONE (0) and the six #54 designs (6..11) are valid. */
    if (type >= 1 && type < 6) return;
    if (type >= MODEL_WALLPAPER_COUNT) return;
    g_settings.wallpaper = type;
    save();
}

void model_settings_set_wallpaper_animate(bool on)
{
    g_settings.wallpaper_animate = on;
    save();
}

void model_settings_set_flavour_text(const char *text)
{
    flavour_commit(text);
}

/* The Display row's stroke: linear steps, clamped at both ends. RAM live,
 * disk debounced (veto 2026-12-13): a stroke only marks the model dirty;
 * model_settings_save() — however it is reached — clears the flag, so any
 * other write (quick-sheet close, another row's mutator) flushes it too. */
static bool g_bright_dirty;
static uint32_t g_bright_stamp;

void model_settings_brightness_inc(int dir, uint32_t now_ms)
{
    int pct = (int)g_settings.brightness + (dir < 0 ? -1 : 1) *
              MODEL_SETTINGS_BRIGHT_STEP;
    if (pct < 1) {
        pct = 1;
    }
    if (pct > 100) {
        pct = 100;
    }
    if ((int)g_settings.brightness == pct) {
        return;
    }
    g_settings.brightness = (uint8_t)pct;
    g_bright_dirty = true;
    g_bright_stamp = now_ms;
}

void model_settings_brightness_flush(void)
{
    if (!g_bright_dirty) {
        return;
    }
    save();
}

void model_settings_brightness_idle_flush(uint32_t now_ms)
{
    if (!g_bright_dirty) {
        return;
    }
    if ((uint32_t)(now_ms - g_bright_stamp) < MODEL_SETTINGS_BRIGHT_DEBOUNCE_MS) {
        return;
    }
    save();
}

/* ------------------------------------------------------------------ */
/* The brightness dial's travel curve (Eliyahu, 2026-12-13).           */
/*                                                                     */
/* Generated by tools/gen_brightness_curve.py — do NOT hand-edit. The  */
/* script regenerates the table and proves the properties the UI and   */
/* the tests rely on: floor 1 % at t=0, 10 % at mid-track, 100 % at    */
/* full travel, monotonic, covering exactly 1..100, and a round-trip   */
/* t -> pct -> t inside half a low-band width. A committed literal (no */
/* libm pow) keeps host, xtensa and wasm stepping byte-identically.    */
/* ------------------------------------------------------------------ */

static const uint8_t g_bright_travel_pct[MODEL_BRIGHT_TRAVEL_MAX + 1] = {
      1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   1,   1,   1,   1,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,
      3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,
      3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   4,
      4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,
      4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,
      4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   5,   5,   5,   5,   5,
      5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,
      5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,
      5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,
      6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,
      6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,
      6,   6,   6,   6,   6,   6,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,
      7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,
      7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,
      7,   7,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,
      8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,
      8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   9,   9,   9,
      9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,
      9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,
      9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,  10,  10,  10,  10,  10,  10,  10,
     10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,
     10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  11,  11,  11,  11,  11,  11,  11,  11,  11,
     11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  12,  12,  12,  12,  12,  12,  12,  12,  12,
     12,  12,  12,  12,  12,  12,  12,  12,  12,  13,  13,  13,  13,  13,  13,  13,  13,  13,  13,  13,
     13,  13,  13,  13,  13,  13,  14,  14,  14,  14,  14,  14,  14,  14,  14,  14,  14,  14,  14,  14,
     14,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  15,  16,  16,  16,  16,
     16,  16,  16,  16,  16,  16,  16,  16,  16,  17,  17,  17,  17,  17,  17,  17,  17,  17,  17,  17,
     17,  17,  18,  18,  18,  18,  18,  18,  18,  18,  18,  18,  18,  18,  19,  19,  19,  19,  19,  19,
     19,  19,  19,  19,  19,  19,  20,  20,  20,  20,  20,  20,  20,  20,  20,  20,  21,  21,  21,  21,
     21,  21,  21,  21,  21,  21,  21,  22,  22,  22,  22,  22,  22,  22,  22,  22,  22,  23,  23,  23,
     23,  23,  23,  23,  23,  23,  24,  24,  24,  24,  24,  24,  24,  24,  24,  25,  25,  25,  25,  25,
     25,  25,  25,  25,  26,  26,  26,  26,  26,  26,  26,  26,  27,  27,  27,  27,  27,  27,  27,  27,
     28,  28,  28,  28,  28,  28,  28,  28,  29,  29,  29,  29,  29,  29,  29,  30,  30,  30,  30,  30,
     30,  30,  30,  31,  31,  31,  31,  31,  31,  31,  32,  32,  32,  32,  32,  32,  33,  33,  33,  33,
     33,  33,  33,  34,  34,  34,  34,  34,  34,  35,  35,  35,  35,  35,  35,  35,  36,  36,  36,  36,
     36,  36,  37,  37,  37,  37,  37,  37,  38,  38,  38,  38,  38,  39,  39,  39,  39,  39,  39,  40,
     40,  40,  40,  40,  41,  41,  41,  41,  41,  41,  42,  42,  42,  42,  42,  43,  43,  43,  43,  43,
     44,  44,  44,  44,  44,  45,  45,  45,  45,  45,  46,  46,  46,  46,  47,  47,  47,  47,  47,  48,
     48,  48,  48,  49,  49,  49,  49,  49,  50,  50,  50,  50,  51,  51,  51,  51,  52,  52,  52,  52,
     52,  53,  53,  53,  53,  54,  54,  54,  54,  55,  55,  55,  55,  56,  56,  56,  56,  57,  57,  57,
     58,  58,  58,  58,  59,  59,  59,  59,  60,  60,  60,  61,  61,  61,  61,  62,  62,  62,  63,  63,
     63,  63,  64,  64,  64,  65,  65,  65,  65,  66,  66,  66,  67,  67,  67,  68,  68,  68,  69,  69,
     69,  70,  70,  70,  70,  71,  71,  71,  72,  72,  72,  73,  73,  73,  74,  74,  74,  75,  75,  76,
     76,  76,  77,  77,  77,  78,  78,  78,  79,  79,  79,  80,  80,  81,  81,  81,  82,  82,  82,  83,
     83,  84,  84,  84,  85,  85,  86,  86,  86,  87,  87,  87,  88,  88,  89,  89,  90,  90,  90,  91,
     91,  92,  92,  92,  93,  93,  94,  94,  95,  95,  95,  96,  96,  97,  97,  98,  98,  99,  99, 100,
    100,
};

const uint8_t MODEL_BRIGHT_LEVELS[MODEL_BRIGHT_LEVELS_N] = {
      1,   2,   3,   4,   5,   6,   7,   8,   9,  10,
     13,  16,  20,  25,  32,  40,  50,  63,  79, 100,
};

int model_brightness_pct(int travel)
{
    if (travel < 0) {
        travel = 0;
    }
    if (travel > MODEL_BRIGHT_TRAVEL_MAX) {
        travel = MODEL_BRIGHT_TRAVEL_MAX;
    }
    return g_bright_travel_pct[travel];
}

int model_brightness_travel(int pct)
{
    if (pct < 1) {
        pct = 1;
    }
    if (pct > 100) {
        pct = 100;
    }
    /* The track's ends ARE the percent range's ends: 1 % sits at t=0 and
     * 100 % at full travel, so a restored full-duty setting paints the bar
     * edge-to-edge. Interior percents restore to their preimage's middle. */
    if (pct == 1) {
        return 0;
    }
    if (pct == 100) {
        return MODEL_BRIGHT_TRAVEL_MAX;
    }
    /* The curve is monotonic, so the preimage of `pct` is one contiguous
     * run; its midpoint is the natural place to restore the slider to. */
    int lo = -1, hi = -1;
    for (int t = 0; t <= MODEL_BRIGHT_TRAVEL_MAX; t++) {
        if (g_bright_travel_pct[t] == (uint8_t)pct) {
            if (lo < 0) {
                lo = t;
            }
            hi = t;
        }
    }
    if (lo < 0) {
        /* Unreachable while the generator's coverage proof holds; degrade
         * to the ends rather than return a nonsense travel. */
        return pct >= 100 ? MODEL_BRIGHT_TRAVEL_MAX : 0;
    }
    return (lo + hi) / 2;
}

void model_settings_set_brightness_level(uint8_t percent)
{
    /* The floor is 1 %: the leftmost position of the dial is "dimmest", not
     * "off" — a 0 persisted by the old quick panel must never come back. */
    if (percent < 1) {
        percent = 1;
    }
    if (percent > 100) {
        percent = 100;
    }
    if (g_settings.brightness == percent) {
        return;
    }
    g_settings.brightness = percent;
    save();
}

void model_settings_set_sound(uint8_t mode)
{
    if (mode >= MODEL_SOUND_COUNT || g_settings.sound == mode) {
        return;
    }
    g_settings.sound = mode;
    save();
}

void model_settings_cycle_sound(void)
{
    g_settings.sound = (uint8_t)((g_settings.sound + 1) % MODEL_SOUND_COUNT);
    save();
}

void model_settings_set_volume(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    if (g_settings.volume == percent) {
        return;
    }
    g_settings.volume = percent;
    save();
}

void model_settings_set_msg_read_receipts(bool on)
{
    g_settings.msg_read_receipts = on;
    save();
}

void model_settings_set_msg_notify_preview(bool on)
{
    g_settings.msg_notify_preview = on;
    save();
}

void model_settings_set_msg_media_wifi(bool on)
{
    g_settings.msg_media_wifi = on;
    save();
}

void model_settings_set_msg_keep_media(bool on)
{
    g_settings.msg_keep_media = on;
    save();
}

void model_settings_set_msg_sound(bool on)
{
    g_settings.msg_sound = on;
    save();
}

void model_settings_set_softkeys(bool shown)
{
    if (g_settings.softkeys == shown) {
        return;
    }
    g_settings.softkeys = shown;
    save();
}

void model_settings_set_font(int role, uint8_t face, uint8_t px)
{
    if (role < 0 || role >= MODEL_SETTINGS_FONT_ROLES) {
        return;
    }
    g_settings.fonts[role].face = face;
    g_settings.fonts[role].px = px;
    save();
}

void model_settings_set_shortcut(int slot, uint8_t kind, uint8_t value)
{
    if (slot < 0 || slot >= MODEL_SETTINGS_SHORTCUT_N || kind >= MODEL_SK_COUNT) {
        return;
    }
    if (kind == MODEL_SK_PAGE && value >= MODEL_SCP_COUNT) {
        return;
    }
    if (kind == MODEL_SK_CONTACT && value >= MODEL_CONTACTS_MAX) {
        return;
    }
    g_settings.shortcut[slot].kind  = kind;
    g_settings.shortcut[slot].value = kind == MODEL_SK_NONE ? 0 : value;
    save();
}

/* The assignable keys, in slot order (the config page's row order): the
 * four d-pad arrows, then T9 1..9. 0, * and # have other jobs (quick
 * actions, T9 modifiers) and the shoulders keep options/back — the issue's
 * own key map leaves exactly the arrows and 1..9. */
static const int g_sc_keys[MODEL_SETTINGS_SHORTCUT_N] = {
    HAL_KEY_LEFT, HAL_KEY_RIGHT, HAL_KEY_UP, HAL_KEY_DOWN,
    HAL_KEY_DIGIT_1, HAL_KEY_DIGIT_2, HAL_KEY_DIGIT_3,
    HAL_KEY_DIGIT_4, HAL_KEY_DIGIT_5, HAL_KEY_DIGIT_6,
    HAL_KEY_DIGIT_7, HAL_KEY_DIGIT_8, HAL_KEY_DIGIT_9,
};

int model_settings_shortcut_slot(int hal_key)
{
    for (int i = 0; i < MODEL_SETTINGS_SHORTCUT_N; i++) {
        if (g_sc_keys[i] == hal_key) {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Persistence (hal_storage, USER partition, file "settings")          */
/*                                                                     */
/* Format: plain text, one key=value per line, first line is the       */
/* format version. Parsing is lenient: unknown keys are ignored,       */
/* missing keys keep their factory default, a bad/missing version      */
/* re-seeds everything (the file is treated as absent).                */
/* ------------------------------------------------------------------ */

#define SETTINGS_FILE  "settings"
#define SETTINGS_VER   "1"

/* Append one formatted line, never moving `off` past the buffer: a full
 * buffer stops taking text instead of running the pointer off the end (the
 * old `off += snprintf()` pattern grew `off` past the array once the text
 * outgrew it, and the next `buf + off` was out of bounds). */
static void app(char *buf, size_t cap, int *off, const char *fmt, ...)
{
    if (*off < 0 || (size_t)*off + 1 >= cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - (size_t)*off, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *off += n;
        if ((size_t)*off >= cap) {
            *off = (int)cap - 1;   /* keep the terminator's byte */
        }
    }
}

int model_settings_save(void)
{
    char buf[768];
    int off = 0;
    const model_settings_t *s = &g_settings;

    app(buf, sizeof buf, &off, "%s\n", SETTINGS_VER);
    app(buf, sizeof buf, &off, "menu_style=%u\n", s->menu_style);
    app(buf, sizeof buf, &off, "call_pref=%u\n", s->call_pref);
    app(buf, sizeof buf, &off, "theme=%u\n", s->theme);
    app(buf, sizeof buf, &off, "keyboard_lang=%u\n", s->keyboard_lang);
    app(buf, sizeof buf, &off, "keyboard_mode=%u\n", s->keyboard_mode);
    app(buf, sizeof buf, &off, "brightness=%u\n", s->brightness);
    app(buf, sizeof buf, &off, "sound=%u\n", s->sound);
    app(buf, sizeof buf, &off, "volume=%u\n", s->volume);
    app(buf, sizeof buf, &off, "softkeys=%d\n", s->softkeys ? 1 : 0);
    app(buf, sizeof buf, &off, "msg_read_receipts=%d\n", s->msg_read_receipts ? 1 : 0);
    app(buf, sizeof buf, &off, "msg_notify_preview=%d\n", s->msg_notify_preview ? 1 : 0);
    app(buf, sizeof buf, &off, "msg_media_wifi=%d\n", s->msg_media_wifi ? 1 : 0);
    app(buf, sizeof buf, &off, "msg_keep_media=%d\n", s->msg_keep_media ? 1 : 0);
    app(buf, sizeof buf, &off, "msg_sound=%d\n", s->msg_sound ? 1 : 0);
    app(buf, sizeof buf, &off, "wallpaper=%u\n", s->wallpaper);
    app(buf, sizeof buf, &off, "wallpaper_animate=%d\n", s->wallpaper_animate ? 1 : 0);
    app(buf, sizeof buf, &off, "flavour=%s\n", s->flavour_text);
    for (int r = 0; r < MODEL_SETTINGS_FONT_ROLES; r++) {
        const char *k = r == 0 ? "font_header" : r == 1 ? "font_text"
                        : "font_subtext";
        app(buf, sizeof buf, &off, "%s=%u:%u\n", k, s->fonts[r].face,
            s->fonts[r].px);
    }
    for (int i = 0; i < MODEL_SETTINGS_SHORTCUT_N; i++) {
        app(buf, sizeof buf, &off, "shortcut_%d=%u:%u\n", i,
            s->shortcut[i].kind, s->shortcut[i].value);
    }
    int rc = hal_storage_write_file(HAL_STORAGE_USER, SETTINGS_FILE, buf,
                                    (size_t)off);
    if (rc == 0) {
        /* Whatever reached the disk flushed the pending strokes with it. */
        g_bright_dirty = false;
    }
    return rc;
}

int model_settings_load(void)
{
    seed_defaults();   /* missing keys keep their factory value */
    g_bright_dirty = false;   /* a reload makes the disk the truth again */

    char buf[1024];
    size_t len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, SETTINGS_FILE, buf,
                              sizeof buf, &len) != 0) {
        return 0;   /* no saved state: factory defaults stand */
    }
    if (len >= sizeof buf) {
        seed_defaults();   /* truncated read: treat the file as corrupt */
        return 0;
    }
    buf[len] = '\0';

    int version_ok = 0;
    char *line = strtok(buf, "\n");
    while (line) {
        if (!version_ok) {
            /* The first line must be the format version; anything else */
            /* voids the whole file (the defaults already stand).      */
            version_ok = (strcmp(line, SETTINGS_VER) == 0);
            line = strtok(NULL, "\n");
            continue;
        }
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            const char *key = line;
            const char *val = eq + 1;
            int v;
            if (strcmp(key, "menu_style") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_MENU_COUNT) g_settings.menu_style = (uint8_t)v;
            } else if (strcmp(key, "call_pref") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_CALL_PREF_COUNT) g_settings.call_pref = (uint8_t)v;
            } else if (strcmp(key, "theme") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_THEME_COUNT) g_settings.theme = (uint8_t)v;
            } else if (strcmp(key, "keyboard_lang") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_KB_COUNT) g_settings.keyboard_lang = (uint8_t)v;
            } else if (strcmp(key, "keyboard_mode") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_KBM_COUNT) g_settings.keyboard_mode = (uint8_t)v;
            } else if (strcmp(key, "brightness") == 0) {
                /* Any duty 1..100 is legal now that the quick-actions slider
                 * (#24) is continuous; the row's ladder cycle treats an
                 * off-ladder value as full and steps down from there. A file
                 * persisted with 0 by the OLD quick panel (which allowed it)
                 * comes up as 1: the dial's floor is "dimmest", never off. */
                v = atoi(val);
                if (v >= 0 && v <= 100) {
                    g_settings.brightness = (uint8_t)(v < 1 ? 1 : v);
                }
            } else if (strcmp(key, "sound") == 0) {
                v = atoi(val);
                if (v >= 0 && v < MODEL_SOUND_COUNT) {
                    g_settings.sound = (uint8_t)v;
                }
            } else if (strcmp(key, "volume") == 0) {
                v = atoi(val);
                if (v >= 0 && v <= 100) {
                    g_settings.volume = (uint8_t)v;
                }
            } else if (strcmp(key, "softkeys") == 0) {
                g_settings.softkeys = (atoi(val) != 0);
            } else if (strcmp(key, "msg_read_receipts") == 0) {
                g_settings.msg_read_receipts = (atoi(val) != 0);
            } else if (strcmp(key, "msg_notify_preview") == 0) {
                g_settings.msg_notify_preview = (atoi(val) != 0);
            } else if (strcmp(key, "msg_media_wifi") == 0) {
                g_settings.msg_media_wifi = (atoi(val) != 0);
            } else if (strcmp(key, "msg_keep_media") == 0) {
                g_settings.msg_keep_media = (atoi(val) != 0);
            } else if (strcmp(key, "msg_sound") == 0) {
                g_settings.msg_sound = (atoi(val) != 0);
            } else if (strcmp(key, "wallpaper") == 0) {
                v = atoi(val);
                if (v >= 1 && v < 6) {
                    /* Retired in leg 58 (Horizon/Automata/Architecture/Oscilloscope/Pet):
                     * fall back to NONE honestly. */
                    v = 0;
                }
                if (v >= 0 && v < MODEL_WALLPAPER_COUNT) {
                    g_settings.wallpaper = (uint8_t)v;
                }
            } else if (strcmp(key, "wallpaper_animate") == 0) {
                g_settings.wallpaper_animate = (atoi(val) != 0);
            } else if (strcmp(key, "flavour") == 0) {
                /* A corrupt file cannot install a wild string: clamp the
                 * same way the setter does (the whole value is one line). */
                char buf[MODEL_SETTINGS_FLAVOUR_MAX + 1];
                flavour_clamp(val, buf, MODEL_SETTINGS_FLAVOUR_MAX);
                memcpy(g_settings.flavour_text, buf, sizeof buf);
            } else if (strncmp(key, "font_", 5) == 0) {
                uint8_t face, px;
                int r = key[5] == 'h' ? 0 : key[5] == 't' ? 1 : 2;
                if (sscanf(val, "%hhu:%hhu", &face, &px) == 2 &&
                    r >= 0 && r < MODEL_SETTINGS_FONT_ROLES && px >= 8 && px <= 160) {
                    g_settings.fonts[r].face = face;
                    g_settings.fonts[r].px = px;
                }
            } else if (strncmp(key, "shortcut_", 9) == 0) {
                int i = atoi(key + 9);
                unsigned kind, value;
                if (i >= 0 && i < MODEL_SETTINGS_SHORTCUT_N &&
                    sscanf(val, "%u:%u", &kind, &value) == 2 &&
                    kind < MODEL_SK_COUNT && value < 255) {
                    /* Validate through the setter's rules, without saving:
                     * a corrupt file cannot install an out-of-range page or
                     * contact. */
                    if ((kind == MODEL_SK_PAGE && value >= MODEL_SCP_COUNT) ||
                        (kind == MODEL_SK_CONTACT && value >= MODEL_CONTACTS_MAX)) {
                        /* ignored */
                    } else {
                        g_settings.shortcut[i].kind = (uint8_t)kind;
                        g_settings.shortcut[i].value =
                            kind == MODEL_SK_NONE ? 0 : (uint8_t)value;
                    }
                }
            }
            /* unknown keys: ignored */
        }
        line = strtok(NULL, "\n");
    }
    return 0;
}

static void save(void)
{
    (void)model_settings_save();
}
