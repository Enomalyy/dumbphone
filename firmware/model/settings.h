/*
 * settings.h — user-configurable phone state (spec §16.4).
 *
 * The ONE place settings live: menu style, call preference, theme, the
 * three font roles, the softkey bar and the thirteen shortcuts (issue #23:
 * one assignment per assignable key — the four arrows and T9 1..9). The UI
 * reads it and writes it; no page module owns a copy. Persistence through
 * hal_storage (USER partition) is declared here and implemented in
 * settings.c.
 *
 * Model values are plain C — no LVGL, no ui/ headers. Where a value maps to
 * a UI enum (theme id, menu style, font face), the numeric values are
 * intentionally identical and the UI casts at the boundary.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define MODEL_SETTINGS_SHORTCUT_N  13   /* L, R, UP, DOWN + T9 1..9 (#23) */
#define MODEL_SETTINGS_FONT_ROLES   3

typedef enum {
    MODEL_THEME_DARK = 0,
    MODEL_THEME_LIGHT,
    MODEL_THEME_AMBER,
    MODEL_THEME_SLATE,
    MODEL_THEME_MONO,
    MODEL_THEME_COUNT
} model_theme_t;

typedef enum {
    MODEL_MENU_CAROUSEL = 0,
    MODEL_MENU_GRID,
    MODEL_MENU_MOVING,
    MODEL_MENU_COUNT
} model_menu_style_t;

/* Which keypad layout and dictionary the T9 field uses (#34). The engine's
 * t9_lang_t is numerically identical; the UI casts at the boundary. */
typedef enum {
    MODEL_KB_LATIN = 0,
    MODEL_KB_HEBREW,
    MODEL_KB_COUNT
} model_keyboard_lang_t;

/* The keyboard input mode (#43's typing bar): the phone's own state, not
 * the page's. Mirrors ui_field's T9/ABC/123 states (ui_field_mode_t); NUM
 * (the dial) is reserved and is never persisted here. */
typedef enum {
    MODEL_KBM_T9 = 0,
    MODEL_KBM_ABC,
    MODEL_KBM_123,
    MODEL_KBM_COUNT
} model_keyboard_mode_t;

typedef enum {
    MODEL_CALL_PREF_WHATSAPP = 0,
    MODEL_CALL_PREF_STANDARD,
    MODEL_CALL_PREF_COUNT
} model_call_pref_t;

/** The ringer state (issue #24's sound tile), in the sketch's cycle order:
 * no sound -> vibration -> full sound -> no sound. The status bar draws the
 * glyph for whichever state is active. */
typedef enum {
    MODEL_SOUND_SILENT = 0,   /* no ringtone, no vibration           */
    MODEL_SOUND_VIBRATE,      /* vibrate only                        */
    MODEL_SOUND_LOUD,         /* full sound (the factory state)      */
    MODEL_SOUND_COUNT
} model_sound_mode_t;

/* A shortcut's assignment kind (issue #23). NONE = the key keeps its normal
 * behaviour; PAGE = open a page; CONTACT = call that contact (speed dial).
 * The UI maps each to what actually happens (ui_shortcuts.c). */
typedef enum {
    MODEL_SK_NONE = 0,
    MODEL_SK_PAGE,
    MODEL_SK_CONTACT,
    MODEL_SK_COUNT
} model_shortcut_kind_t;

/* The pages a shortcut may open (the page registry subset reachable from
 * the model layer; the UI maps each to a screen id or stub title). */
typedef enum {
    MODEL_SCP_NONE = 0,
    MODEL_SCP_NEW_MESSAGE,
    MODEL_SCP_NEW_CALL,
    MODEL_SCP_MAP_SEARCH,
    MODEL_SCP_CALL_HISTORY,
    MODEL_SCP_CONTACTS,
    MODEL_SCP_COUNT
} model_shortcut_page_t;

/* One assignable key's assignment. `value` is a model_shortcut_page_t when
 * kind is PAGE and a model contact index when kind is CONTACT; ignored
 * otherwise. */
typedef struct {
    uint8_t kind;
    uint8_t value;
} model_shortcut_t;

/* A font role's choice: face id + pixel size. Face ids follow the ui_face_t
 * order (ui/ui_theme.h); the UI casts at the boundary. */
typedef struct {
    uint8_t face;
    uint8_t px;
} model_font_pref_t;

/** The backlight ladder (issue #21): percent values the Display → Brightness
 * row cycles through, brightest first. The S3 drives LEDC on DP_PIN_BL; the
 * host stores the number so a readback sees it. Kept here, in the model, so
 * the setter can reject anything off the ladder and the UI and the tests
 * share one definition. */
#define MODEL_SETTINGS_BRIGHTNESS_N 4
extern const uint8_t MODEL_SETTINGS_BRIGHTNESS[MODEL_SETTINGS_BRIGHTNESS_N];

/* The HOME key-affordance line (the "flavour text"). It is drawn across the
 * content width with ui_font_chrome_s(), so the cap is the longest line that
 * still renders on one line at the shipped size — enforced on write, never
 * just at draw time. */
#define MODEL_SETTINGS_FLAVOUR_MAX 40

typedef struct {
    uint8_t menu_style;              /* model_menu_style_t */
    uint8_t call_pref;               /* model_call_pref_t  */
    uint8_t theme;                   /* model_theme_t      */
    uint8_t keyboard_lang;           /* model_keyboard_lang_t */
    uint8_t keyboard_mode;           /* model_keyboard_mode_t */
    uint8_t brightness;              /* backlight percent, 0..100 */
    uint8_t sound;                   /* model_sound_mode_t */
    uint8_t volume;                  /* media/ringer volume percent, 0..100 */
    bool    softkeys;                /* action bar shown   */
    bool    msg_read_receipts;       /* #30: WhatsApp read receipts */
    bool    msg_notify_preview;      /* #30: notification popup previews */
    bool    msg_media_wifi;          /* #30: auto-download media on WiFi */
    bool    msg_keep_media;           /* #30: keep downloaded media in the cache */
    bool    msg_sound;               /* #30: notification sound */
    model_font_pref_t fonts[MODEL_SETTINGS_FONT_ROLES];
    model_shortcut_t shortcut[MODEL_SETTINGS_SHORTCUT_N];
    uint8_t wallpaper;                   /* model_wallpaper_t (0 = NONE) */
    bool    wallpaper_animate;           /* #31: the tick loop runs      */
    /* The HOME key-affordance line (the "flavour text"). One line, at most
     * MODEL_SETTINGS_FLAVOUR_MAX bytes of UTF-8; empty is legal (HOME shows
     * nothing). The default is the shipped hint text. */
    char    flavour_text[MODEL_SETTINGS_FLAVOUR_MAX + 1];
} model_settings_t;

/* The wallpaper choice (#31): the type id is numerically identical to
 * ui_wallpaper's UI_WP_* (the UI casts at the boundary, like theme). */
#define MODEL_WALLPAPER_NONE      0
/* retired in leg 58: ids 1..5 (Horizon/Automata/Architecture/Oscilloscope/Pet) — invalid */
#define MODEL_WALLPAPER_ARABIAN_NIGHTS 6
#define MODEL_WALLPAPER_CITY 7
#define MODEL_WALLPAPER_EMBER 8
#define MODEL_WALLPAPER_CINDERS 9
#define MODEL_WALLPAPER_SERVERSHED 10
#define MODEL_WALLPAPER_BATTLESTATION 11
#define MODEL_WALLPAPER_COUNT     12


/* The live settings — one home for every value the user can change. Seeded
 * with the factory defaults at process start (the state every golden frame
 * was shot with). */
const model_settings_t *model_settings(void);

/* Re-seed the factory defaults in memory (no save). */
void model_settings_reset(void);

/* Mutators — each makes the change durable through hal_storage, so a tweak
 * on the device survives the next boot. Out-of-range values are ignored. */
void model_settings_set_menu_style(uint8_t style);
void model_settings_set_call_pref(uint8_t pref);
void model_settings_set_theme(uint8_t theme);
void model_settings_set_keyboard_lang(uint8_t lang);
/* Keyboard input mode (0=T9, 1=ABC, 2=123). Out-of-range ignored;
 * no-ops when unchanged (a save-on-write is a flash write). */
void model_settings_set_keyboard_mode(uint8_t mode);
/* The selected wallpaper (0 = NONE ... MODEL_WALLPAPER_COUNT - 1). */
void model_settings_set_wallpaper(uint8_t type);
/* Animation on/off (#31): off = the deterministic date-seeded still, no
 * tick loop at all. */
void model_settings_set_wallpaper_animate(bool on);
/* The HOME key-affordance line (the "flavour text"). The setter clamps to
 * MODEL_SETTINGS_FLAVOUR_MAX bytes, never splits a UTF-8 sequence, and
 * drops anything past the first newline (the line is one line). Empty is
 * legal: HOME then shows no hint. */
void model_settings_set_flavour_text(const char *text);
/* The Display row's ladder (100/75/50/25): off-ladder values are refused so
 * a row press can never leave the lamp at an odd duty. */
void model_settings_set_brightness(uint8_t percent);
void model_settings_cycle_brightness(void);
/** The quick-actions slider (#24): any duty 0..100, because a slider is
 * continuous. Still stored in `brightness`, so the row shows the lamp the
 * slider left behind. */
void model_settings_set_brightness_level(uint8_t percent);

/* The ringer (#24). set_* rejects out-of-range values; cycle walks the
 * sketch's order. */
void model_settings_set_sound(uint8_t mode);
void model_settings_cycle_sound(void);
void model_settings_set_volume(uint8_t percent);
void model_settings_set_softkeys(bool shown);
/* #30: the Messaging settings page's toggle. Out-of-range impossible; saves. */
void model_settings_set_msg_read_receipts(bool on);
void model_settings_set_msg_notify_preview(bool on);
void model_settings_set_msg_media_wifi(bool on);
void model_settings_set_msg_keep_media(bool on);
void model_settings_set_msg_sound(bool on);
void model_settings_set_font(int role, uint8_t face, uint8_t px);

/** Assign a shortcut slot (issue #23). Out-of-range slots, kinds, page
 * codes and contact indices are ignored; MODEL_SK_NONE clears the slot. */
void model_settings_set_shortcut(int slot, uint8_t kind, uint8_t value);

/* Which shortcut slot a physical key owns: 0..12 (L, R, UP, DOWN, 1..9), or
 * -1 for a key with no assignment (the HAL key table lives here — it is
 * domain data, not UI). 0, *, # have other jobs and are not assignable. */
int model_settings_shortcut_slot(int hal_key);

/* Persistence (hal_storage, USER partition, file "settings"): load replaces
 * the live state with what is stored (factory defaults when the file is
 * absent or unreadable); save writes the live state. Both return 0 on
 * success. */
int model_settings_load(void);
int model_settings_save(void);
