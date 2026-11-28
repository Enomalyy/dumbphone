/*
 * web_hooks.c — WebAssembly test hooks (web build only).
 *
 * Compiled ONLY by web/build.sh — never by the desktop or S3 builds. Two
 * generations of exports live here:
 *
 *   - the ?test=1 self-test hooks: find a named bezel key's centre, hash
 *     the panel framebuffer to prove frames change, count pumped frames,
 *     inject a named key through the HAL queue. (web_key_center is absent
 *     from panel-only builds — there is no bezel in them.)
 *
 *   - the harness API (issue #19): the demo's case and its buttons are
 *     HTML; these are the deliberate seam the page talks to the firmware
 *     through. The device will implement the same seam later — on the chip
 *     brightness is a PWM register, here it is a multiplier; GPIO lines
 *     are stored and echoed back in web_state().
 */

#include <emscripten.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef DUMBPHONE_PANEL_ONLY
#include "bezel.h"
#endif
#include "hal/hal_display.h"
#include "hal_sdl_host.h"   /* hal_input_inject_key(), hal_input_inject_touch() */
#include "ui/ui_messaging.h"
#include "ui/ui_shell.h"

#ifndef DUMBPHONE_PANEL_ONLY
/* Centre of a named bezel key in logical window units (pre-scale).
 * Returns 0 on success, -1 if the id is unknown. */
EMSCRIPTEN_KEEPALIVE
int web_key_center(const char *id, int *cx, int *cy)
{
    for (size_t i = 0; i < bezel_button_count(); i++) {
        const bezel_button_t *b = bezel_button(i);
        if (strcmp(b->id, id) == 0) {
            *cx = b->x + b->w / 2;
            *cy = b->y + b->h / 2;
            return 0;
        }
    }
    return -1;
}
#endif

/* FNV-1a over a stride sample of the RGB565 panel (runtime size from
 * ui_geometry.c). Cheap, and any visible change in the UI moves the hash. */
EMSCRIPTEN_KEEPALIVE
unsigned int web_frame_hash(void)
{
    const uint16_t *fb = hal_display_framebuffer();
    if (!fb) {
        return 0;
    }
    hal_display_info_t info;
    hal_display_info(&info);
    unsigned int h = 2166136261u;
    for (int i = 0; i < info.width * info.height; i += 7) {
        h ^= fb[i];
        h *= 16777619u;
    }
    return h;
}

/* The composed window size in window pixels (the canvas's native size).
 * The page uses this to fit the canvas and map taps — it must not hardcode
 * a panel geometry (spec §15 / issue #1). */
EMSCRIPTEN_KEEPALIVE
int web_window_size(int *w, int *h)
{
    hal_display_window_size(w, h);
    return 0;
}

/* The PANEL size in device pixels — the canvas is this at an integer scale,
 * so the page maps pointer px -> panel px with these two numbers. */
EMSCRIPTEN_KEEPALIVE
int web_panel_size(int *w, int *h)
{
    hal_display_info_t info;
    hal_display_info(&info);
    *w = info.width;
    *h = info.height;
    return 0;
}

/* Framebook: main.c's rAF loop notes every pumped frame, so the harness can
 * prove the loop (and therefore hal_display_pump + ui_shell_run_iteration)
 * is actually running. */
static void apply_brightness(void);   /* defined below, used by the pump */

static int g_frames = 0;

EMSCRIPTEN_KEEPALIVE
void web_note_frame(void)
{
    g_frames++;
}

EMSCRIPTEN_KEEPALIVE
int web_frame_count(void)
{
    return g_frames;
}

/* One pump iteration: drain SDL's DOM events, then run the SAME
 * ui_shell_run_iteration() the desktop UI thread runs. Returns non-zero
 * while the app should keep running.
 *
 * Driven by the page's OWN requestAnimationFrame loop (web/index.html)
 * via ccall. Emscripten 7's built-in rAF wrappers
 * (emscripten_request_animation_frame_loop / emscripten_set_main_loop)
 * registered their C callback from main() but never fired it in our
 * verification environment, while a plain page-side rAF + ccall runs at a
 * steady 60fps — same effect, more explicit. */
EMSCRIPTEN_KEEPALIVE
int web_frame_pump(void)
{
    web_note_frame();
    hal_display_pump();
    ui_shell_run_iteration();
    apply_brightness();
    return !(ui_shell_quit_requested() || hal_display_quit_requested());
}

/* ------------------------------------------------------------------ */
/* Harness API (issue #19): the page's case is HTML; this is the seam.  */
/* ------------------------------------------------------------------ */

/* The key vocabulary the page's hit areas use — the bezel button-id space
 * plus the keyboard-only keys, so one table serves both backends. "clr"
 * is the VX8300's clear key: in our keymap that action is BACK. */
static const struct {
    const char *n;
    hal_key_t k;
} key_names[] = {
    { "up", HAL_KEY_UP },         { "down", HAL_KEY_DOWN },
    { "left", HAL_KEY_LEFT },     { "right", HAL_KEY_RIGHT },
    { "ok", HAL_KEY_OK },         { "call", HAL_KEY_CALL },
    { "end", HAL_KEY_END },       { "power", HAL_KEY_POWER },
    { "shoulder-l", HAL_KEY_SHOULDER_L },
    { "shoulder-r", HAL_KEY_SHOULDER_R },
    { "home", HAL_KEY_HOME },     { "back", HAL_KEY_BACK },
    { "clr", HAL_KEY_BACK },      { "menu", HAL_KEY_MENU },
    { "vol-up", HAL_KEY_VOLUME_UP },
    { "vol-down", HAL_KEY_VOLUME_DOWN },
    { "digit-0", HAL_KEY_DIGIT_0 }, { "digit-1", HAL_KEY_DIGIT_1 },
    { "digit-2", HAL_KEY_DIGIT_2 }, { "digit-3", HAL_KEY_DIGIT_3 },
    { "digit-4", HAL_KEY_DIGIT_4 }, { "digit-5", HAL_KEY_DIGIT_5 },
    { "digit-6", HAL_KEY_DIGIT_6 }, { "digit-7", HAL_KEY_DIGIT_7 },
    { "digit-8", HAL_KEY_DIGIT_8 }, { "digit-9", HAL_KEY_DIGIT_9 },
    { "star", HAL_KEY_STAR },     { "hash", HAL_KEY_HASH },
};

static int key_from_name(const char *name, hal_key_t *out)
{
    for (size_t i = 0; i < sizeof key_names / sizeof key_names[0]; i++) {
        if (strcmp(name, key_names[i].n) == 0) {
            *out = key_names[i].k;
            return 0;
        }
    }
    return -1;
}

/* Real press AND release of a named key through the SAME HAL queue the DOM
 * path feeds — the harness owns the button, so held-press, long-press and
 * §14.8 repeat all work from a page-side hold. 0 on success, -1 unknown. */
EMSCRIPTEN_KEEPALIVE
int web_key(const char *key, int down)
{
    hal_key_t k;
    if (key_from_name(key, &k) != 0) {
        return -1;
    }
    hal_input_inject_key(k, down != 0);
    return 0;
}

/* Touch on the panel in panel pixels: phase 0 = down, 1 = move, 2 = up.
 * Drives drag-scrolling through the same HAL touch path as a finger. */
EMSCRIPTEN_KEEPALIVE
int web_touch(int x, int y, int phase)
{
    if (phase < 0 || phase > 2) {
        return -1;
    }
    hal_input_inject_touch((uint16_t)x, (uint16_t)y, phase != 2);
    return 0;
}

/* Backlight emulation: a multiplier over the panel's RGB565 channels,
 * applied in web_frame_pump() after the UI iteration (the device's version
 * is a PWM register). 100 = untouched. */
static int g_brightness = 100;

EMSCRIPTEN_KEEPALIVE
int web_set_brightness(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_brightness = pct;
    return 0;
}

static void apply_brightness(void)
{
    if (g_brightness >= 100) {
        return;
    }
    /* Our own canonical panel buffer — the const in the HAL contract is
     * for readers, the backlight multiplier writes it in place. */
    uint16_t *fb = (uint16_t *)(uintptr_t)hal_display_framebuffer();
    if (!fb) {
        return;
    }
    hal_display_info_t info;
    hal_display_info(&info);
    for (int i = 0; i < info.width * info.height; i++) {
        uint16_t p = fb[i];
        int r = (((p >> 11) & 0x1F) * g_brightness) / 100;
        int g = (((p >> 5) & 0x3F) * g_brightness) / 100;
        int b = ((p & 0x1F) * g_brightness) / 100;
        fb[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

/* Status-bar devices: one value, live in the bar (and HOME's widget row
 * for battery). The device implements the same seam later. */
EMSCRIPTEN_KEEPALIVE
int web_set_battery(int pct)
{
    ui_shell_set_battery_pct(pct);
    return 0;
}

EMSCRIPTEN_KEEPALIVE
int web_set_signal(int bars)
{
    ui_shell_set_signal(bars);
    return 0;
}

/* Time dilation: 0 = frozen at the seed, 1 = real time, N = run at N×. */
EMSCRIPTEN_KEEPALIVE
int web_set_clock_speed(int x)
{
    ui_shell_set_clock_speed(x);
    return 0;
}

/* The beginning of the bench: GPIO/event lines with no device wiring yet —
 * stored and echoed back in web_state() so the page can already drive and
 * read them. Four lines, each -1 (unset), 0 or 1. */
#define WEB_GPIO_LINES 4
static int g_gpio[WEB_GPIO_LINES] = { -1, -1, -1, -1 };

EMSCRIPTEN_KEEPALIVE
int web_gpio(int line, int level)
{
    if (line < 0 || line >= WEB_GPIO_LINES) {
        return -1;
    }
    g_gpio[line] = (level == 0) ? 0 : 1;
    return 0;
}

/* A small JSON snapshot the page polls: what the phone believes right now. */
static char g_state[192];

EMSCRIPTEN_KEEPALIVE
const char *web_state(void)
{
    snprintf(g_state, sizeof g_state,
             "{\"frames\":%d,\"battery\":%d,\"signal\":%d,"
             "\"brightness\":%d,\"clock_speed\":%d,\"unread\":%d,"
             "\"gpio\":[%d,%d,%d,%d]}",
             g_frames, ui_shell_battery_pct(), ui_shell_signal_bars(),
             g_brightness, ui_shell_clock_speed(), ui_messaging_unread_total(),
             g_gpio[0], g_gpio[1], g_gpio[2], g_gpio[3]);
    return g_state;
}

/* Inject a full press (down+up) of a named bezel key through the SAME HAL
 * queue the DOM path feeds — isolates C-side input handling from DOM event
 * delivery. Returns 0 on success, -1 for an unknown name. */
EMSCRIPTEN_KEEPALIVE
int web_press_key(const char *name)
{
    hal_key_t k;
    if (key_from_name(name, &k) != 0) {
        return -1;
    }
    hal_input_inject_key(k, true);
    hal_input_inject_key(k, false);
    return 0;
}
