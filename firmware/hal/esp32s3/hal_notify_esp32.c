/*
 * hal_notify_esp32.c — the device side of the notification seam (NOTIF-5).
 *
 * The board's ringer and vibration drivers are not wired yet (§14.2's open
 * question — the hardware decision is deliberately deferred). Until they
 * are, the honest device behaviour is to LOG the request: the seam's
 * contract is kept, the log is the evidence, and replacing the body with
 * the real driver call is a one-function change when the hardware lands.
 */
#include <stdio.h>

#include "esp_log.h"

#include "hal/hal_notify.h"

static const char *TAG = "notify";

static const char *kind_name(hal_notify_kind_t kind)
{
    switch (kind) {
    case HAL_NOTIFY_SOUND:     return "sound";
    case HAL_NOTIFY_VIBRATE:   return "vibrate";
    case HAL_NOTIFY_BACKLIGHT: return "backlight";
    }
    return "unknown";
}

void hal_notify_request(hal_notify_kind_t kind)
{
    /* Fire-and-forget by contract: one log line, no blocking, no state.
     * ESP_LOGI is the same level the rest of the bring-up logs use. */
    ESP_LOGI(TAG, "notify request: %s", kind_name(kind));
}
