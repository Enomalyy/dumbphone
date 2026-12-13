/*
 * hal_notify.h — the notification seam (NOTIF-5, spec §4).
 *
 * A badging inbound message is the moment the phone should make itself
 * heard. This seam is the CONTRACT for that moment, not the hardware: no
 * audio or vibration driver exists yet (§14.2's open question), so the
 * request is fire-and-forget and every target answers honestly with what
 * it has —
 *
 *   - the simulator (host/src/hal_notify_stub.c) RECORDS the requests in a
 *     bounded log the tests assert on,
 *   - the device (hal/esp32s3/hal_notify_esp32.c) LOGS them,
 *   - a future audio/vibration backend replaces the body, never the call.
 *
 * The caller (model/sync.c) decides WHEN: a fresh incoming message that
 * raised a badge, in a chat that is not muted (NOTIF-6) and not the chat
 * the user is reading (NOTIF-3). The seam decides nothing.
 */
#pragma once

typedef enum {
    HAL_NOTIFY_SOUND = 0,   /* the ringer: a short incoming-message tone */
    HAL_NOTIFY_VIBRATE,     /* the vibration motor: one short buzz       */
    HAL_NOTIFY_BACKLIGHT,   /* reserved: screen-on for a notification —
                               nothing requests it yet (§14.2)           */
} hal_notify_kind_t;

/* Fire-and-forget. Never blocks, never fails: a target without the hardware
 * records or logs the request and returns. */
void hal_notify_request(hal_notify_kind_t kind);

/* ---- host/test seam (defined by host/src/hal_notify_stub.c only) -------
 * The simulator's record of what was requested, so the mute and badge
 * tests can assert on the exact sequence. Not part of the device contract:
 * the device backend does not define these. */
int  hal_notify_log_count(void);            /* requests recorded so far   */
hal_notify_kind_t hal_notify_log_at(int i); /* i-th request (0 = oldest)  */
void hal_notify_clear_log(void);            /* forget the recorded ones   */
