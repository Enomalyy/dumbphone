/*
 * ui_capture.c — the capture gesture state machine (see ui_capture.h).
 *
 * No LVGL, no clock of its own: time is the caller's (lv_tick_get() on the
 * UI thread, a plain counter in the host tests). The whole contract fits in
 * one transition table, which is the point — issue #25's gestures are subtle
 * enough that "it felt right in the simulator" is not evidence.
 *
 *   IDLE      + down            -> RECORDING (start = now)
 *   RECORDING + up              -> AWAITING  (until = now + double window)
 *   RECORDING + lock            -> LOCKED    (swallow the finger's release)
 *   AWAITING  + down  (in time) -> LOCKED    (the double press: capture kept)
 *   AWAITING  + tick  (matured) -> IDLE      + deliver
 *   LOCKED    + up    (swallow) -> LOCKED    (the locking press let go)
 *   LOCKED    + up              -> IDLE      + deliver
 *   LOCKED    + down            -> IDLE      + deliver (single press stops)
 *   LOCKED    + lock            -> LOCKED    (already locked)
 */

#include "ui_capture.h"

void ui_capture_reset(ui_capture_t *c)
{
    if (!c) {
        return;
    }
    c->state = UI_CAP_IDLE;
    c->start_ms = 0;
    c->end_ms = 0;
    c->until_ms = 0;
    c->swallow_up = false;
}

static void finish(ui_capture_t *c, uint32_t now_ms)
{
    c->end_ms = now_ms;
    c->state = UI_CAP_IDLE;
    c->until_ms = 0;
    c->swallow_up = false;
}

bool ui_capture_down(ui_capture_t *c, uint32_t now_ms)
{
    if (!c) {
        return false;
    }
    switch (c->state) {
    case UI_CAP_IDLE:
        c->state = UI_CAP_RECORDING;
        c->start_ms = now_ms;
        c->end_ms = now_ms;
        c->swallow_up = false;
        return false;

    case UI_CAP_RECORDING:
        /* A second press while the first is still down: lock it. The
         * original press's release must not stop the capture. */
        c->state = UI_CAP_LOCKED;
        c->swallow_up = true;
        return false;

    case UI_CAP_AWAITING:
        /* Pressed again inside the double window: this is the lock gesture —
         * the capture is taken as never having stopped. */
        c->state = UI_CAP_LOCKED;
        c->until_ms = 0;
        c->swallow_up = true;
        return false;

    case UI_CAP_LOCKED:
    default:
        /* Locked and pressed again: the single press that stops it. */
        finish(c, now_ms);
        return true;
    }
}

bool ui_capture_up(ui_capture_t *c, uint32_t now_ms)
{
    if (!c) {
        return false;
    }
    switch (c->state) {
    case UI_CAP_RECORDING:
        /* Released: the capture stopped here, but a quick second press may
         * still turn this into a lock — so deliver on the tick, not now. */
        c->state = UI_CAP_AWAITING;
        c->end_ms = now_ms;
        c->until_ms = now_ms + UI_CAP_DOUBLE_MS;
        return false;

    case UI_CAP_LOCKED:
        if (c->swallow_up) {
            c->swallow_up = false;   /* the press that locked let go */
            return false;
        }
        finish(c, now_ms);
        return true;

    case UI_CAP_AWAITING:
    case UI_CAP_IDLE:
    default:
        return false;   /* stray release: the HAL can drop events */
    }
}

void ui_capture_lock(ui_capture_t *c)
{
    if (!c) {
        return;
    }
    if (c->state == UI_CAP_RECORDING || c->state == UI_CAP_AWAITING) {
        c->state = UI_CAP_LOCKED;
        c->until_ms = 0;
        c->swallow_up = true;   /* the finger/key that locked it lets go */
    }
}

bool ui_capture_lift(ui_capture_t *c, uint32_t now_ms)
{
    if (!c) {
        return false;
    }
    if (c->state == UI_CAP_RECORDING) {
        finish(c, now_ms);
        return true;
    }
    if (c->state == UI_CAP_LOCKED) {
        if (c->swallow_up) {
            c->swallow_up = false;   /* the finger that locked it lets go */
            return false;
        }
        finish(c, now_ms);
        return true;
    }
    return false;
}

bool ui_capture_tick(ui_capture_t *c, uint32_t now_ms)
{
    if (!c || c->state != UI_CAP_AWAITING) {
        return false;
    }
    /* Wrap-safe comparison: the UI clock wraps after ~49 days of uptime. */
    if ((int32_t)(now_ms - c->until_ms) < 0) {
        return false;
    }
    finish(c, c->end_ms);   /* the length is where the finger let go */
    return true;
}

bool ui_capture_running(const ui_capture_t *c)
{
    return c && (c->state == UI_CAP_RECORDING || c->state == UI_CAP_LOCKED);
}

bool ui_capture_locked(const ui_capture_t *c)
{
    return c && c->state == UI_CAP_LOCKED;
}

unsigned ui_capture_secs(const ui_capture_t *c, uint32_t now_ms)
{
    if (!c) {
        return 0;
    }
    uint32_t end = (c->state == UI_CAP_IDLE) ? c->end_ms : now_ms;
    if (end <= c->start_ms) {
        return 0;
    }
    return (end - c->start_ms) / 1000u;
}
