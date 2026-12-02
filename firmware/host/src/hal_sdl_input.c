/*
 * hal_sdl_input.c — Tier-1 (desktop) backend for hal/hal_input.h.
 *
 * Two sources, ONE output: named HAL events on a mutex ring.
 *   - clicks inside the panel recess -> touch (scaled to panel pixels)
 *   - clicks on the bezel keys       -> the same HAL_KEY_* a keyboard emits
 * so "what a press does" is decided only by the UI shell's key handler.
 *
 * Keyboard: H home, B/Backspace back, M menu, P/Esc power, +/- volume.
 * Mouse: left = touch or key cap, right = back, wheel = volume.
 */

#include <SDL2/SDL.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "bezel.h"
#include "hal/hal_input.h"
#include "hal_sdl_host.h"
#include "sdl_key_held.h"
#include "ui/ui_geometry.h"

#define RING_SIZE 64

static hal_input_event_t ring[RING_SIZE];
static volatile int ring_head;   /* producer (SDL thread) */
static volatile int ring_tail;   /* consumer (UI thread)  */
static SDL_mutex *ring_mutex;
static bool initialized = false;

/* Interaction state owned by the SDL (main) thread. */
static int held_key = -1;        /* bezel key index currently held, -1 none */
static bool touch_active = false;
static int s_last_touch_x = 0, s_last_touch_y = 0;

int hal_input_init(void)
{
    ring_mutex = SDL_CreateMutex();
    if (!ring_mutex) {
        return -1;
    }
    ring_head = ring_tail = 0;
    initialized = true;
    return 0;
}

static void push(const hal_input_event_t *ev)
{
    if (!initialized) {
        return;
    }
    SDL_LockMutex(ring_mutex);
    int next = (ring_head + 1) % RING_SIZE;
    if (next != ring_tail) {   /* drop on overflow: never block the pump */
        ring[ring_head] = *ev;
        ring_head = next;
    }
    SDL_UnlockMutex(ring_mutex);
}

bool hal_input_poll(hal_input_event_t *out)
{
    if (!initialized) {
        return false;
    }
    bool got = false;
    SDL_LockMutex(ring_mutex);
    if (ring_tail != ring_head) {
        *out = ring[ring_tail];
        ring_tail = (ring_tail + 1) % RING_SIZE;
        got = true;
    }
    SDL_UnlockMutex(ring_mutex);
    return got;
}

/* ---- event helpers ------------------------------------------------ */

static void push_key(bool down, hal_key_t key)
{
    hal_input_event_t ev = { .type = down ? HAL_INPUT_KEY_DOWN : HAL_INPUT_KEY_UP };
    ev.u.key = key;
    push(&ev);
}

static void push_touch(hal_input_type_t type, int wx, int wy)
{
    int px, py, pw, ph;
    bezel_panel_rect(&px, &py, &pw, &ph);
    float scale = bezel_scale();

    s_last_touch_x = wx;
    s_last_touch_y = wy;

    int x = (int)((float)(wx - px) / scale);
    int y = (int)((float)(wy - py) / scale);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > ui_geom_w() - 1) x = ui_geom_w() - 1;
    if (y > ui_geom_h() - 1) y = ui_geom_h() - 1;

    hal_input_event_t ev = { .type = type };
    ev.u.touch.x = (uint16_t)x;
    ev.u.touch.y = (uint16_t)y;
    push(&ev);
}

static bool in_panel(int wx, int wy)
{
    int px, py, pw, ph;
    bezel_panel_rect(&px, &py, &pw, &ph);
    return wx >= px && wx < px + pw && wy >= py && wy < py + ph;
}

static int bezel_at(int wx, int wy)
{
    float scale = bezel_scale();
    return bezel_hit((float)wx / scale, (float)wy / scale);
}

/* Named key injected from outside (browser viewport). Same queue as the
 * keyboard and the bezel, so the UI cannot tell the source apart. */
void hal_input_inject_key(hal_key_t key, bool down)
{
    push_key(down, key);
}

/* Touch injection state: the harness sends DOWN, MOVE*, UP — mirroring how
 * the mouse path tracks touch_active. */
static bool inject_touch_active = false;

/* Touch point injected from outside the UI (the shot harness's --swipe):
 * panel pixels straight in, no window scaling. First down=true is a
 * TOUCH_DOWN, further down=true while active are TOUCH_MOVEs, down=false
 * releases with TOUCH_UP. Same queue as the mouse, so the UI cannot tell
 * the source apart. */
void hal_input_inject_touch(uint16_t x, uint16_t y, bool down)
{
    hal_input_type_t t;
    if (!down) {
        t = HAL_INPUT_TOUCH_UP;
        inject_touch_active = false;
    } else if (inject_touch_active) {
        t = HAL_INPUT_TOUCH_MOVE;
    } else {
        t = HAL_INPUT_TOUCH_DOWN;
        inject_touch_active = true;
    }
    hal_input_event_t ev = { .type = t };
    ev.u.touch.x = x;
    ev.u.touch.y = y;
    push(&ev);
}

/* Presses a bezel key: same named event the keyboard produces. */
static void press_bezel_key(int idx)
{
    const bezel_button_t *b = bezel_button(idx);
    if (!b) {
        return;
    }
    held_key = idx;
    hal_display_set_key_pressed(idx, true);
    push_key(true, b->key);
}

static void release_bezel_key(void)
{
    if (held_key < 0) {
        return;
    }
    const bezel_button_t *b = bezel_button((size_t)held_key);
    if (b) {
        push_key(false, b->key);
    }
    hal_display_set_key_pressed(held_key, false);
    held_key = -1;
}

/* ---- SDL event translation --------------------------------------- */

/* Resolve a physical key (sym + shift) to the HAL key. Shift+8 -> STAR and
 * Shift+3 -> HASH on a US layout; the shifted resolution is recorded at
 * press time so an out-of-order release (Shift up before the number) still
 * replays the SAME key. All other digits are the plain keypad row. */
static hal_key_t resolve_key(SDL_Keycode sym, bool shift)
{
    if (shift && sym == SDLK_8) return HAL_KEY_STAR;
    if (shift && sym == SDLK_3) return HAL_KEY_HASH;

    /* Keypad digits: the enum keeps DIGIT_0..DIGIT_9 contiguous. */
    if (sym >= SDLK_0 && sym <= SDLK_9) {
        return (hal_key_t)(HAL_KEY_DIGIT_0 + (sym - SDLK_0));
    }

    switch (sym) {
    case SDLK_UP:        return HAL_KEY_UP;
    case SDLK_DOWN:      return HAL_KEY_DOWN;
    case SDLK_LEFT:      return HAL_KEY_LEFT;
    case SDLK_RIGHT:     return HAL_KEY_RIGHT;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE:     return HAL_KEY_OK;
    case SDLK_c:         return HAL_KEY_CALL;
    case SDLK_e:         return HAL_KEY_END;
    case SDLK_q:
    case SDLK_LEFTBRACKET:  return HAL_KEY_SHOULDER_L;
    case SDLK_w:
    case SDLK_RIGHTBRACKET: return HAL_KEY_SHOULDER_R;
    case SDLK_ASTERISK:
    case SDLK_KP_MULTIPLY:  return HAL_KEY_STAR;
    case SDLK_HASH:
    case SDLK_KP_DIVIDE:    return HAL_KEY_HASH;
    /* legacy desktop shortcuts */
    case SDLK_p:         return HAL_KEY_POWER;
    case SDLK_b:
    case SDLK_BACKSPACE: return HAL_KEY_BACK;
    case SDLK_h:
    case SDLK_HOME:      return HAL_KEY_HOME;
    case SDLK_m:         return HAL_KEY_MENU;
    case SDLK_PLUS:
    case SDLK_EQUALS:    return HAL_KEY_VOLUME_UP;
    case SDLK_MINUS:     return HAL_KEY_VOLUME_DOWN;
    default: return HAL_KEY__COUNT;
    }
}

/* Keyboard mirrors every physical key, so behaviour can be driven either way:
 *   arrows = d-pad, Enter/Space = OK, C = call, E = end,
 *   Q/[ = shoulder-L, W/] = shoulder-R, 0-9 = keypad, Shift+8 = *, Shift+3 = #.
 * Legacy: H home, B/Backspace back, M menu, P/Esc power, +/- volume.
 *
 * The resolution is recorded at press time in sdl_key_held (a Shift+8 that
 * releases Shift first must still release STAR, not DIGIT_8). A stray UP
 * with no matching DOWN is ignored, mirroring the shell's stray-UP guard. */
static void on_keyboard(const SDL_KeyboardEvent *k)
{
    if (k->repeat) {
        return;
    }
    bool down = (k->type == SDL_KEYDOWN);
    bool shift = (k->keysym.mod & KMOD_SHIFT) != 0;
    SDL_Keycode sym = k->keysym.sym;

    /* Desktop "close the simulator". The POWER key no longer quits (it is
     * the phone's key, reserved for sleep/power menu), so Esc and the
     * window's close button are the way out. */
    if (sym == SDLK_ESCAPE && down) {
        SDL_Event q;
        memset(&q, 0, sizeof q);
        q.type = SDL_QUIT;
        SDL_PushEvent(&q);
        return;
    }

    if (down) {
        hal_key_t resolved = resolve_key(sym, shift);
        if (resolved == HAL_KEY__COUNT) {
            return;
        }
        sdl_key_held_press((int)sym, resolved);
        push_key(true, resolved);
        return;
    }

    /* Release: replay the press-time resolution, not a fresh evaluation of
     * shift (which may already be gone). */
    hal_key_t recorded;
    if (sdl_key_held_release((int)sym, &recorded)) {
        push_key(false, recorded);
        return;
    }
    /* No recorded press: fall back to the raw resolution for stray events. */
    hal_key_t resolved = resolve_key(sym, shift);
    if (resolved != HAL_KEY__COUNT) {
        push_key(false, resolved);
    }
}

/* Release everything the main thread is holding: any recorded keyboard
 * press (replaying the press-time resolution), the held bezel key, and a
 * live touch. Called on SDL_WINDOWEVENT_FOCUS_LOST so a key cannot stick
 * when the window loses focus mid-press. */
static void release_all_held_keys(void)
{
    hal_key_t ks[SDL_KEY_HELD_MAX];
    uint8_t n = sdl_key_held_release_all(ks, SDL_KEY_HELD_MAX);
    for (uint8_t i = 0; i < n; i++) {
        push_key(false, ks[i]);
    }
    release_bezel_key();
    if (touch_active) {
        touch_active = false;
        push_touch(HAL_INPUT_TOUCH_UP, s_last_touch_x, s_last_touch_y);
    }
}

void hal_input_sdl_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_MOUSEBUTTONDOWN: {
        if (e->button.button == SDL_BUTTON_RIGHT) {
            push_key(true, HAL_KEY_BACK);     /* desktop: right-click = back */
            push_key(false, HAL_KEY_BACK);
            return;
        }
        if (e->button.button != SDL_BUTTON_LEFT) {
            return;
        }
        if (bezel_hud_enabled()) {
            float scale = bezel_scale();
            int ti = bezel_hud_toggle_hit((float)e->button.x / scale,
                                          (float)e->button.y / scale);
            if (ti >= 0) {
                bezel_hud_toggle_fire(ti);
                return;
            }
        }
        int key = bezel_at(e->button.x, e->button.y);
        if (key >= 0) {
            press_bezel_key(key);
        } else if (in_panel(e->button.x, e->button.y)) {
            touch_active = true;
            push_touch(HAL_INPUT_TOUCH_DOWN, e->button.x, e->button.y);
        }
        break;
    }

    case SDL_MOUSEBUTTONUP:
        if (e->button.button != SDL_BUTTON_LEFT) {
            return;
        }
        /* A held key always releases, even if the pointer drifted off it. */
        release_bezel_key();
        if (touch_active) {
            touch_active = false;
            push_touch(HAL_INPUT_TOUCH_UP, e->button.x, e->button.y);
        }
        break;

    case SDL_MOUSEMOTION:
        if (held_key >= 0 && !(e->motion.state & SDL_BUTTON_LMASK)) {
            release_bezel_key();              /* button lost, no release event */
        }
        if (touch_active && (e->motion.state & SDL_BUTTON_LMASK)) {
            push_touch(HAL_INPUT_TOUCH_MOVE, e->motion.x, e->motion.y);
        }
        break;

    case SDL_MOUSEWHEEL: {
        /* Volume keys are the wheel's named-event equivalent. */
        int n = e->wheel.y;
        hal_key_t k = n > 0 ? HAL_KEY_VOLUME_UP : HAL_KEY_VOLUME_DOWN;
        for (int i = 0; i < (n < 0 ? -n : n) && i < 5; i++) {
            push_key(true, k);
            push_key(false, k);
        }
        break;
    }

    case SDL_KEYDOWN:
    case SDL_KEYUP:
        on_keyboard(&e->key);
        break;

    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            release_all_held_keys();
        }
        break;

    default:
        break;
    }
}
