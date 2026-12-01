/*
 * hal_input_stub.c — test-host only: an in-process HAL input backend.
 *
 * The desktop binary links hal_sdl_input.c instead (a real SDL keyboard),
 * so this stub lives here, never in the shared hal_stubs.c. It mirrors the
 * desktop's injection contract exactly: first down=true is TOUCH_DOWN,
 * further down=true while active is TOUCH_MOVE, down=false releases with
 * TOUCH_UP; a key down/up maps straight onto KEY_DOWN/KEY_UP. Events are
 * queued on a small ring drained by hal_input_poll() (the same call the UI
 * thread makes), and the injected points are also recorded so the
 * routing tests can assert them.
 */
#include <stdbool.h>

#include "frame_route.h"     /* the seam prototypes */
#include "hal/hal_input.h"

#define RING_SIZE 64
#define HISTORY_CAP 64

static hal_input_event_t s_ring[RING_SIZE];
static volatile int      s_head;   /* producer (injection thread) */
static volatile int      s_tail;   /* consumer (ui_input_poll)    */

static bool s_touch_active = false;

/* Injection history: a small fixed log of injected touches/keys, for the
 * routing assertions. Drops on overflow with a visible counter. */
static struct { uint16_t x, y; bool down; } s_touch_log[HISTORY_CAP];
static int s_touch_log_len = 0;
static struct { hal_key_t key; bool down; } s_key_log[HISTORY_CAP];
static int s_key_log_len = 0;
static int s_overflows = 0;

static void push_event(const hal_input_event_t *ev)
{
    int next = (s_head + 1) % RING_SIZE;
    if (next != s_tail) {
        s_ring[s_head] = *ev;
        s_head = next;
    }
}

bool hal_input_poll(hal_input_event_t *out)
{
    bool got = false;
    if (s_tail != s_head) {
        *out = s_ring[s_tail];
        s_tail = (s_tail + 1) % RING_SIZE;
        got = true;
    }
    return got;
}

/* ---- injection seam (identical semantics to hal_sdl_input.c) ---- */

void hal_input_inject_touch(uint16_t x, uint16_t y, bool down)
{
    hal_input_type_t t;
    if (!down) {
        t = HAL_INPUT_TOUCH_UP;
        s_touch_active = false;
    } else if (s_touch_active) {
        t = HAL_INPUT_TOUCH_MOVE;
    } else {
        t = HAL_INPUT_TOUCH_DOWN;
        s_touch_active = true;
    }
    hal_input_event_t ev = { .type = t };
    ev.u.touch.x = x;
    ev.u.touch.y = y;
    push_event(&ev);
    if (s_touch_log_len < HISTORY_CAP) {
        s_touch_log[s_touch_log_len].x = x;
        s_touch_log[s_touch_log_len].y = y;
        s_touch_log[s_touch_log_len].down = down;
        s_touch_log_len++;
    } else {
        s_overflows++;
    }
}

void hal_input_inject_key(hal_key_t key, bool down)
{
    hal_input_event_t ev = { .type = down ? HAL_INPUT_KEY_DOWN : HAL_INPUT_KEY_UP };
    ev.u.key = key;
    push_event(&ev);
    if (s_key_log_len < HISTORY_CAP) {
        s_key_log[s_key_log_len].key = key;
        s_key_log[s_key_log_len].down = down;
        s_key_log_len++;
    } else {
        s_overflows++;
    }
}

/* ---- test-only accessors (declared in test_host.c) ---- */

void hal_stub_reset(void)
{
    s_head = s_tail = 0;
    s_touch_active = false;
    s_touch_log_len = 0;
    s_key_log_len = 0;
    s_overflows = 0;
}

int hal_stub_touch_count(void)
{
    return s_touch_log_len;
}

bool hal_stub_touch_at(int i, uint16_t *x, uint16_t *y, bool *down)
{
    if (i < 0 || i >= s_touch_log_len) {
        return false;
    }
    *x = s_touch_log[i].x;
    *y = s_touch_log[i].y;
    *down = s_touch_log[i].down;
    return true;
}

int hal_stub_key_count(void)
{
    return s_key_log_len;
}

bool hal_stub_key_at(int i, hal_key_t *key, bool *down)
{
    if (i < 0 || i >= s_key_log_len) {
        return false;
    }
    *key = s_key_log[i].key;
    *down = s_key_log[i].down;
    return true;
}

int hal_stub_overflow_count(void)
{
    return s_overflows;
}
