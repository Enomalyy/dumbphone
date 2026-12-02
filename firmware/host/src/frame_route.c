/*
 * frame_route.c — the display-free half of frame_server.c.
 *
 * Parses the browser's JSON input messages, clamps window pixels to the
 * frame, converts window pixels to panel pixels through the panel rect +
 * scale, and hands the exact coordinates to the HAL injection seam.
 * Kept out of frame_server.c (and out of SDL) so test-host links the very
 * same code path the server runs.
 */

#include "frame_route.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/ui_geometry.h"

static int   s_win_w = 0, s_win_h = 0;
static int   s_panel_x = 0, s_panel_y = 0;
static float s_scale = 1.0f;
static frame_route_bezel_hit_fn s_bezel_hit = NULL;

void frame_route_set_window(int w, int h)
{
    s_win_w = w;
    s_win_h = h;
}

void frame_route_set_panel(int px, int py, float scale)
{
    s_panel_x = px;
    s_panel_y = py;
    s_scale = scale > 0.0f ? scale : 1.0f;
}

void frame_route_set_bezel_hit(frame_route_bezel_hit_fn fn)
{
    s_bezel_hit = fn;
}

/* A window point inside the panel rect (window coordinates). The panel is
 * ui_geom_w/h scaled by s_scale, offset by the panel rect. */
static bool in_panel(int wx, int wy)
{
    int pw = (int)((float)ui_geom_w() * s_scale);
    int ph = (int)((float)ui_geom_h() * s_scale);
    return wx >= s_panel_x && wx < s_panel_x + pw &&
           wy >= s_panel_y && wy < s_panel_y + ph;
}

/* ---- tiny JSON scan (shared logic: frame_server.c used this too) ---- */

static bool json_int(const char *s, const char *key, int *out)
{
    char pat[24];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p < '0' || *p > '9') {
        if (*p != '-') return false;
    }
    *out = (int)strtol(p, NULL, 10);
    return true;
}

static bool json_str(const char *s, const char *key, char *out, size_t out_len)
{
    char pat[24];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_len) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

/* Map a browser/JS key name to the HAL key it means. The browser JS sends
 * UPPERCASE names ("UP", "OK", "DIGIT_5", "STAR"...). Anything unrecognised
 * returns false so the caller can fall through to the legacy bezel path. */
static bool hal_key_from_name(const char *name, hal_key_t *out)
{
    static const struct { const char *name; hal_key_t key; } map[] = {
        {"UP", HAL_KEY_UP},     {"DOWN", HAL_KEY_DOWN},
        {"LEFT", HAL_KEY_LEFT}, {"RIGHT", HAL_KEY_RIGHT},
        {"OK", HAL_KEY_OK},     {"CALL", HAL_KEY_CALL},
        {"END", HAL_KEY_END},   {"HOME", HAL_KEY_HOME},
        {"BACK", HAL_KEY_BACK}, {"MENU", HAL_KEY_MENU},
        {"POWER", HAL_KEY_POWER},
        {"VOLUME_UP", HAL_KEY_VOLUME_UP},
        {"VOLUME_DOWN", HAL_KEY_VOLUME_DOWN},
        {"SHOULDER_L", HAL_KEY_SHOULDER_L},
        {"SHOULDER_R", HAL_KEY_SHOULDER_R},
        {"STAR", HAL_KEY_STAR},  {"HASH", HAL_KEY_HASH},
        {"DIGIT_0", HAL_KEY_DIGIT_0}, {"DIGIT_1", HAL_KEY_DIGIT_1},
        {"DIGIT_2", HAL_KEY_DIGIT_2}, {"DIGIT_3", HAL_KEY_DIGIT_3},
        {"DIGIT_4", HAL_KEY_DIGIT_4}, {"DIGIT_5", HAL_KEY_DIGIT_5},
        {"DIGIT_6", HAL_KEY_DIGIT_6}, {"DIGIT_7", HAL_KEY_DIGIT_7},
        {"DIGIT_8", HAL_KEY_DIGIT_8}, {"DIGIT_9", HAL_KEY_DIGIT_9},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (strcmp(name, map[i].name) == 0) {
            *out = map[i].key;
            return true;
        }
    }
    return false;
}

bool frame_route_key_from_name(const char *name, hal_key_t *out)
{
    return hal_key_from_name(name, out);
}

/* Convert a window-pixel point (the canvas space) to a panel-logical
 * touch and inject it. Same math the mouse path uses in push_touch(). */
static void inject_touch_window(int wx, int wy, bool down)
{
    int x = (int)((float)(wx - s_panel_x) / s_scale);
    int y = (int)((float)(wy - s_panel_y) / s_scale);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > ui_geom_w() - 1) x = ui_geom_w() - 1;
    if (y > ui_geom_h() - 1) y = ui_geom_h() - 1;
    hal_input_inject_touch((uint16_t)x, (uint16_t)y, down);
}

bool frame_route_message(const char *json, size_t len)
{
    char buf[512];
    if (len >= sizeof buf) {
        return false;
    }
    memcpy(buf, json, len);
    buf[len] = '\0';

    /* Touch events (down/move/up) and the legacy tap, all in canvas
     * (window) pixels, clamped to the frame, then mapped to panel space.
     * Pointer messages go through the bezel hit test first: a physical
     * button point injects that button's key and is never clamped onto
     * the LCD edge, and a point on neither the bezel nor the panel is
     * consumed and dropped. */
    int x, y;
    if (json_int(buf, "x", &x) && json_int(buf, "y", &y)) {
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (s_win_w > 0 && x >= s_win_w) x = s_win_w - 1;
        if (s_win_h > 0 && y >= s_win_h) y = s_win_h - 1;
        if (strstr(buf, "\"down\":true") ||
            strstr(buf, "\"move\":true") ||
            strstr(buf, "\"up\":true")) {
            /* Bezel first. A MOVE on a bezel key is not a key event (no
             * drag starts on a key) and is consumed silently. */
            if (s_bezel_hit) {
                bool hit = false;
                hal_key_t k = s_bezel_hit(x, y, &hit);
                if (hit) {
                    if (strstr(buf, "\"down\":true")) {
                        hal_input_inject_key(k, true);
                    } else if (strstr(buf, "\"up\":true")) {
                        hal_input_inject_key(k, false);
                    }
                    /* move: nothing */
                    return true;
                }
            }
            if (!in_panel(x, y)) {
                /* Dead bezel gap: consumed, no event. */
                return true;
            }
            if (strstr(buf, "\"down\":true")) {
                inject_touch_window(x, y, true);
                return true;
            }
            if (strstr(buf, "\"move\":true")) {
                /* While a press is active this is a MOVE (inject_touch keeps
                 * the state); the JS never sends a move without a preceding
                 * down, so the no-press case cannot arise here. */
                inject_touch_window(x, y, true);
                return true;
            }
            /* up */
            inject_touch_window(x, y, false);
            return true;
        }
        /* Legacy {"tap":...}: the caller's bezel/tap path owns it. */
        return false;
    }

    char key[32];
    if (json_str(buf, "key", key, sizeof key)) {
        /* An explicit down field means the browser is driving a key
         * directly: resolve the name and hand a true down/up to the HAL.
         * Anything else (a legacy bezel id, or a bare name) falls through. */
        if (strstr(buf, "\"down\":")) {
            hal_key_t hk;
            if (hal_key_from_name(key, &hk)) {
                hal_input_inject_key(hk, strstr(buf, "\"down\":false") == NULL);
                return true;
            }
        }
        return false;
    }
    return false;
}
