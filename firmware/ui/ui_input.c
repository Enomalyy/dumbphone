/*
 * ui_input.c — HAL input plumbing: drain the event queue, recognise gestures.
 *
 * Owns: the hal_input_poll() drain loop, the touch/swipe state machine, and
 * the per-key press timestamps. Exposes: ui_input_set_cbs / ui_input_poll
 * (ui_input.h). Must not touch: keymaps, the screen stack, the lock state,
 * or any page — the shell's callbacks decide what each intent means.
 *
 * Static state only: nothing here allocates.
 */

#include <stdbool.h>
#include <stdlib.h>   /* abs() */

#include "lvgl.h"

#include "hal/hal_input.h"
#include "ui_input.h"

static ui_input_key_cb key_cb = NULL;
static ui_input_key_down_cb down_cb = NULL;
static ui_input_swipe_cb swipe_cb = NULL;
static ui_input_vswipe_cb vswipe_cb = NULL;

/* The HAL's touch state, as LVGL's pointer device sees it, plus a small static
 * ring buffer so fast swipes that deliver DOWN + MOVEs + UP within one frame
 * are replayed in order to LVGL via continue_reading instead of being
 * overwritten and dropped or misclassified as taps. */
static struct {
    int16_t x, y;
    bool pressed;
} touch_state = { 0, 0, false };

#define PT_Q_CAP 32
static struct {
    int16_t x, y;
    bool pressed;
} pt_q[PT_Q_CAP];
static int pt_q_head = 0, pt_q_tail = 0, pt_q_count = 0;

static void pt_q_push(int16_t x, int16_t y, bool pressed)
{
    if (pt_q_count >= PT_Q_CAP) {
        /* Drop oldest sample when saturated. */
        pt_q_head = (pt_q_head + 1) % PT_Q_CAP;
        pt_q_count--;
    }
    pt_q[pt_q_tail].x = x;
    pt_q[pt_q_tail].y = y;
    pt_q[pt_q_tail].pressed = pressed;
    pt_q_tail = (pt_q_tail + 1) % PT_Q_CAP;
    pt_q_count++;
}

/* A touch drag in progress: where it started and whether it already fired. */
static struct {
    bool   active;   /* a touch drag is in progress        */
    int16_t x0, y0;  /* down position, panel px            */
    bool   fired;    /* this drag already fired the swipe  */
} swipe_state = { false, 0, 0, false };

/* Accumulated finger travel during the current touch, in Manhattan panel px
 * (sum of per-move |dx|+|dy|), NOT LVGL's single-frame vector — a slow drag
 * stays below the press_moved bar while clearly scrolling. Reset on
 * TOUCH_DOWN and never on TOUCH_UP, so the RELEASE path still sees it. */
static int drag_accum_px = 0;
static int drag_last_x = 0, drag_last_y = 0;

static uint32_t key_down_ms[HAL_KEY__COUNT];
static bool     key_is_down[HAL_KEY__COUNT];

/* Repeat engine state per key (spec §14.8). */
static ui_input_can_repeat_cb can_repeat = NULL;
static ui_input_step_cb       step_cb    = NULL;
static struct {
    bool       active;      /* this press may repeat                */
    uint32_t   next_ms;     /* deadline of the next repeat tick     */
    uint32_t   interval_ms; /* current repeat interval              */
} key_rep[HAL_KEY__COUNT];

/* Set when a press fired its step on the down event (spec §14.8); read by
 * the release handler so it does not run the step twice, cleared only
 * after that handler has run. */
static bool fired_on_down[HAL_KEY__COUNT];

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *d)
{
    (void)indev;
    if (pt_q_count > 0) {
        touch_state.x = pt_q[pt_q_head].x;
        touch_state.y = pt_q[pt_q_head].y;
        touch_state.pressed = pt_q[pt_q_head].pressed;
        pt_q_head = (pt_q_head + 1) % PT_Q_CAP;
        pt_q_count--;
        d->continue_reading = (pt_q_count > 0);
    } else {
        d->continue_reading = false;
    }
    d->point.x = touch_state.x;
    d->point.y = touch_state.y;
    d->state = touch_state.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void ui_input_attach_indev(void)
{
    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        return;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    /* One shared drag dead zone for every scroll target (spec §14.4): a
     * vertical drag must move UI_SCROLL_DEADZONE_PX before scrolling starts,
     * on every page. Set here — on the indev itself — so no widget can
     * drift from the contract. */
    lv_indev_set_scroll_limit(indev, UI_SCROLL_DEADZONE_PX);
#ifdef ESP_PLATFORM
    /* Smoother momentum glide on the 3.5" glass touchscreen (default 10%
     * per-frame decay stops quick flicks too abruptly). */
    lv_indev_set_scroll_throw(indev, 6);
#endif
    lv_indev_set_read_cb(indev, indev_read_cb);
    /* Read faster than lv_timer_handler runs so drags stay responsive. */
    lv_timer_set_period(lv_indev_get_read_timer(indev), 10);
}

void ui_input_set_cbs(ui_input_key_cb on_key, ui_input_swipe_cb on_swipe)
{
    key_cb = on_key;
    swipe_cb = on_swipe;
}

void ui_input_set_down_cb(ui_input_key_down_cb on_down)
{
    down_cb = on_down;
}

void ui_input_set_vswipe_cb(ui_input_vswipe_cb cb)
{
    vswipe_cb = cb;
}

void ui_input_poll(void)
{
    hal_input_event_t ev;
    while (hal_input_poll(&ev)) {
        /* A backend that reports a key id past HAL_KEY__COUNT would index
         * the press tables out of bounds; every real backend maps its
         * hardware onto the enum, so this only catches a porting mistake. */
        if ((ev.type == HAL_INPUT_KEY_DOWN || ev.type == HAL_INPUT_KEY_UP) &&
            (unsigned)ev.u.key >= (unsigned)HAL_KEY__COUNT) {
            continue;
        }
        switch (ev.type) {
        case HAL_INPUT_TOUCH_DOWN:
            pt_q_push(ev.u.touch.x, ev.u.touch.y, true);
            swipe_state.active = true;
            swipe_state.x0 = ev.u.touch.x;
            swipe_state.y0 = ev.u.touch.y;
            swipe_state.fired = false;
            drag_accum_px = 0;
            drag_last_x = ev.u.touch.x;
            drag_last_y = ev.u.touch.y;
            break;

        case HAL_INPUT_TOUCH_MOVE:
            pt_q_push(ev.u.touch.x, ev.u.touch.y, true);
            if (swipe_state.active) {
                drag_accum_px += abs(ev.u.touch.x - drag_last_x) +
                                 abs(ev.u.touch.y - drag_last_y);
                drag_last_x = ev.u.touch.x;
                drag_last_y = ev.u.touch.y;
            }
            if (swipe_state.active && !swipe_state.fired) {
                int dx = ev.u.touch.x - swipe_state.x0;
                int dy = ev.u.touch.y - swipe_state.y0;
                /* A sideways-dominant drag past the threshold is a swipe
                 * (spec §1); it fires once per drag. */
                if ((dx > UI_SWIPE_MIN_PX || dx < -UI_SWIPE_MIN_PX) &&
                    (dy > -abs(dx) && dy < abs(dx))) {
                    swipe_state.fired = true;
                    if (swipe_cb) {
                        swipe_cb(dx < 0 ? 1 : -1);   /* left=next, right=prev */
                    }
                } else if ((dy > UI_SWIPE_MIN_PX || dy < -UI_SWIPE_MIN_PX) &&
                           (dx > -abs(dy) && dx < abs(dy))) {
                    /* A vertically-dominant drag is its own intent (#24):
                     * the quick-actions sheet opens from the top edge and
                     * closes upward. Also once per drag. */
                    swipe_state.fired = true;
                    if (vswipe_cb) {
                        vswipe_cb(dy > 0 ? 1 : -1, swipe_state.y0);
                    }
                }
            }
            break;

        case HAL_INPUT_TOUCH_UP:
            pt_q_push(ev.u.touch.x, ev.u.touch.y, false);
            swipe_state.active = false;
            break;

        case HAL_INPUT_KEY_DOWN: {
            hal_key_t k = ev.u.key;
            uint32_t now = lv_tick_get();
            key_down_ms[k] = now;
            key_is_down[k] = true;
            key_rep[k].active = false;
            fired_on_down[k] = false;
            /* #25: a page whose control starts on the press sees it here,
             * before any repeat logic (a press is a press). */
            if (down_cb) {
                down_cb(k);
            }
            if (can_repeat && step_cb && can_repeat(k)) {
                /* §14.8: the first step fires on the press itself — input
                 * latency, not animation, is what makes a held key feel
                 * responsive. Repeats then start after the dwell. */
                key_rep[k].active = true;
                fired_on_down[k] = true;
                key_rep[k].interval_ms = UI_KEY_REPEAT_START_MS;
                key_rep[k].next_ms = now + UI_KEY_REPEAT_DWELL_MS +
                                            UI_KEY_REPEAT_START_MS;
                step_cb(k);
            }
            break;
        }

        case HAL_INPUT_KEY_UP: {
            /* lv_tick_get() is the shell's monotonic tick source (it installs
             * this very function via lv_tick_set_cb), so press durations are
             * measured on the UI's own clock. */
            hal_key_t k = ev.u.key;
            if (!key_is_down[k]) {
                break;   /* stray UP without a DOWN: ignore, never dispatch */
            }
            uint32_t dur = lv_tick_get() - key_down_ms[k];
            key_is_down[k] = false;
            /* §14.8: release stops the repeat motion instantly. */
            key_rep[k].active = false;
            if (key_cb) {
                key_cb(k, dur);
            }
            /* Cleared only after the release handler ran — it consults
             * ui_input_fired_on_down() while it is executing. */
            fired_on_down[k] = false;
            break;
        }

        case HAL_INPUT_NONE:
        default:
            break;
        }
    }

    /* Repeat engine (spec §14.8): a held key fires its step on every
     * deadline, the interval halving per tick down to the floor. Runs after
     * the drain so a KEY_UP queued in the same batch has already stopped it.
     */
    if (step_cb) {
        uint32_t now = lv_tick_get();
        for (int k = 0; k < HAL_KEY__COUNT; k++) {
            if (!key_is_down[k] || !key_rep[k].active) {
                continue;
            }
            /* Signed compare: the uint32 tick wraps at 49.7 days, and an
             * unsigned test would spin step_cb() millions of times on a
             * deadline that wrapped past `now`. */
            while ((int32_t)(now - key_rep[k].next_ms) >= 0) {
                step_cb(k);
                key_rep[k].interval_ms = ui_key_repeat_next_interval(
                                             key_rep[k].interval_ms);
                key_rep[k].next_ms += key_rep[k].interval_ms;
            }
        }
    }
}

void ui_input_set_repeat_cbs(ui_input_can_repeat_cb can_repeat_cb,
                             ui_input_step_cb on_step)
{
    can_repeat = can_repeat_cb;
    step_cb = on_step;
}

bool ui_input_fired_on_down(hal_key_t key)
{
    return (unsigned)key < (unsigned)HAL_KEY__COUNT && fired_on_down[key];
}

int ui_input_drag_moved_px(void)
{
    return drag_accum_px;
}

bool ui_input_drag_moved(void)
{
    return drag_accum_px > UI_TAP_MOVE_THRESHOLD_PX;
}
