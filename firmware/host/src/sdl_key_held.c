/* sdl_key_held.c — the pure held-key table behind the SDL backend. */
#include "sdl_key_held.h"

#include <stddef.h>   /* size_t */

static struct {
    int sym;
    hal_key_t key;
    bool used;
} s_held[SDL_KEY_HELD_MAX];

void sdl_key_held_reset(void)
{
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        s_held[i].used = false;
        s_held[i].key = HAL_KEY_HOME;
        s_held[i].sym = -1;
    }
}

void sdl_key_held_press(int sym, hal_key_t resolved)
{
    if (resolved == HAL_KEY__COUNT) {
        return;
    }
    /* Re-pressing the same sym re-records: latest resolution wins. */
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        if (s_held[i].used && s_held[i].sym == sym) {
            s_held[i].key = resolved;
            return;
        }
    }
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        if (!s_held[i].used) {
            s_held[i].used = true;
            s_held[i].sym = sym;
            s_held[i].key = resolved;
            return;
        }
    }
    /* Table full: drop the oldest entry (never block the input path). */
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        if (s_held[i].used) {
            s_held[i].used = false;
            s_held[i].sym = -1;
            s_held[i].key = HAL_KEY_HOME;
            break;
        }
    }
}

bool sdl_key_held_release(int sym, hal_key_t *out)
{
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        if (s_held[i].used && s_held[i].sym == sym) {
            *out = s_held[i].key;
            s_held[i].used = false;
            s_held[i].sym = -1;
            return true;
        }
    }
    return false;
}

uint8_t sdl_key_held_release_all(hal_key_t *out, uint8_t max)
{
    uint8_t n = 0;
    for (size_t i = 0; i < SDL_KEY_HELD_MAX; i++) {
        if (s_held[i].used && n < max) {
            out[n++] = s_held[i].key;
        }
        s_held[i].used = false;
        s_held[i].sym = -1;
        s_held[i].key = HAL_KEY_HOME;
    }
    return n;
}
