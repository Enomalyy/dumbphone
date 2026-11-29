/*
 * ui_capture.h — hold / release / double-press capture gestures (issue #25).
 *
 * The two capture controls of the conversation screen — the voice note (OK,
 * or the on-screen mic) and Whisper STT (right shoulder, or the on-screen STT
 * button) — share one gesture contract, and issue #25 records it from Eli's
 * key-map comments (28/11 23:07–23:09):
 *
 *     hold a key            start; release        stops and keeps the note
 *     double-press the key  LOCKS: capture keeps running after release
 *     single press, locked  stops it
 *     touch: hold the button starts, lifting stops; swipe up while held
 *            locks; a tap on the button while locked stops it
 *
 * This module is that state machine, and nothing else: no widgets, no LVGL,
 * no audio, no transcript. The caller feeds presses in and gets a boolean
 * back when the capture ENDED — what a finished capture becomes (a bubble, an
 * inserted transcript) is the page's business. Keeping it pure means
 * `just test-host` drives every gesture, including the ones a golden frame
 * cannot freeze (a double-press).
 *
 * Timing: the double-press is recognised inside UI_CAP_DOUBLE_MS of a
 * release. A capture that simply ended on release is therefore only DELIVERED
 * after that window closes (ui_capture_tick), which is what makes "release,
 * then press again quickly" a lock instead of a second capture.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The double-press window. Android's double-tap timeout is ~300 ms; 350 ms
 * survives a deliberate double press without making a plain release feel
 * laggy. */
#define UI_CAP_DOUBLE_MS 350

typedef enum {
    UI_CAP_IDLE = 0,
    UI_CAP_RECORDING,   /* a key/finger is down; capture running         */
    UI_CAP_AWAITING,    /* released; the double-press window is open     */
    UI_CAP_LOCKED,      /* capture runs with nothing held                */
} ui_cap_state_t;

typedef struct {
    ui_cap_state_t state;
    uint32_t start_ms;    /* when the capture began                       */
    uint32_t end_ms;      /* when it stopped (valid after a delivery)     */
    uint32_t until_ms;    /* AWAITING: when the release becomes final     */
    bool     swallow_up;  /* the press that locked is still down          */
} ui_capture_t;

void ui_capture_reset(ui_capture_t *c);

/* A press. Returns true when the press ENDED a locked capture (the caller
 * delivers: the end position is in c->end_ms). Starting a capture always
 * returns false — the result only exists once the capture stops. */
bool ui_capture_down(ui_capture_t *c, uint32_t now_ms);

/* A release. Returns true when the capture ENDED here (deliver now); false
 * when it stopped provisionally (AWAITING: the tick may still turn it into a
 * lock) or when the release belongs to a lock gesture. */
bool ui_capture_up(ui_capture_t *c, uint32_t now_ms);

/* Lock the running capture from outside the state machine: the touch panel's
 * swipe-up-while-holding gesture lands here. No-op unless a capture is
 * running; the finger's eventual release is swallowed. */
void ui_capture_lock(ui_capture_t *c);

/* A finger lifting: a touch capture stops AT ONCE — touch locks by swiping up
 * during the hold, not by a double tap, so there is no window to keep open
 * (ui_capture_up is the KEY contract). Returns true when the capture ended
 * here (deliver now). */
bool ui_capture_lift(ui_capture_t *c, uint32_t now_ms);

/* Poll after the input drain: true when a provisional stop became final and
 * the caller must deliver it. */
bool ui_capture_tick(ui_capture_t *c, uint32_t now_ms);

bool ui_capture_running(const ui_capture_t *c);   /* RECORDING or LOCKED     */
bool ui_capture_locked(const ui_capture_t *c);
/* Seconds captured so far (or the finished length after a delivery). */
unsigned ui_capture_secs(const ui_capture_t *c, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
