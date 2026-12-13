/*
 * hal_notify_stub.c — the simulator side of the notification seam (NOTIF-5).
 *
 * The desktop records what the model asked for instead of making noise: a
 * bounded log of the requests, newest kept (the oldest is dropped when the
 * log fills, so a long run never wraps into stale entries the tests could
 * misread). The tests clear the log before driving a scenario and assert on
 * the exact sequence — that is how NOTIF-5/NOTIF-6 are provable without an
 * audio device.
 *
 * Compiled into the desktop binary, the test-host and the web build; the
 * device gets hal/esp32s3/hal_notify_esp32.c instead.
 */
#include <string.h>

#include "hal/hal_notify.h"

#define HAL_NOTIFY_LOG_MAX 16

static hal_notify_kind_t g_log[HAL_NOTIFY_LOG_MAX];
static int g_log_n;

void hal_notify_request(hal_notify_kind_t kind)
{
    if (g_log_n < HAL_NOTIFY_LOG_MAX) {
        g_log[g_log_n++] = kind;
        return;
    }
    /* Full: drop the oldest and keep the newest HAL_NOTIFY_LOG_MAX. */
    memmove(&g_log[0], &g_log[1],
            sizeof g_log[0] * (HAL_NOTIFY_LOG_MAX - 1));
    g_log[HAL_NOTIFY_LOG_MAX - 1] = kind;
}

int hal_notify_log_count(void)
{
    return g_log_n;
}

hal_notify_kind_t hal_notify_log_at(int i)
{
    if (i < 0 || i >= g_log_n) {
        return HAL_NOTIFY_BACKLIGHT;   /* an out-of-range read is never sound */
    }
    return g_log[i];
}

void hal_notify_clear_log(void)
{
    g_log_n = 0;
}
