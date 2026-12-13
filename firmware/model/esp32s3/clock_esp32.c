/*
 * clock_esp32.c — the device's SNTP leg (ESP_PLATFORM only; the sources.cmake
 * glob keeps model/esp32s3/ out of the desktop and web builds).
 *
 * One task owns the whole time network:
 *
 *   - wait for the Wi-Fi leg's link (hal_net_state() == CONNECTED — the
 *     autoconnect store brings the home network up at boot, so this is the
 *     "net comes up" event without touching the Wi-Fi files),
 *   - run IDF's lwIP SNTP against the server list below (ONE constant array,
 *     configurable in place: time.il.ac.il first because the device lives in
 *     Israel; the pools are the fallbacks),
 *   - the sync callback feeds model_clock_set_epoch() (which also sets the
 *     system clock and logs the result),
 *   - re-sync every MODEL_CLOCK_RESYNC_MS (6 h) and drive model_clock_tick()
 *     once a second for the debounced TZ writes + the 10-minute epoch persist.
 *
 * The task never blocks the UI: 1 s polls, and the SNTP itself runs on
 * lwIP's own threads.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "esp_sntp.h"   /* IDF's SNTP API (the lwip component's app header) */

#include "hal/hal_net.h"
#include "model/clock.h"

static const char *TAG = "dp-clock";

/* The configured server list — one array, in preference order. Add or reorder
 * here; nothing else names a server. The array size must stay <=
 * CONFIG_LWIP_SNTP_MAX_SERVERS (sdkconfig.defaults pins it to 5 — with the
 * Kconfig default of 1 a "fallback" is never configured).
 *
 * 2026-12-13 evidence from Eli's network: time.il.ac.il and he.pool.ntp.org
 * fail DNS resolution and pool.ntp.org never answers UDP/123 from here, while
 * the global pools all reply — so the global pools lead and the Israeli
 * services trail (kept: the device lives in Israel; if their resolver comes
 * back they get their turn). */
static const char *const k_sntp_servers[] = {
    "time.google.com",    /* verified answering from this network         */
    "time.cloudflare.com",/* verified answering from this network         */
    "he.pool.ntp.org",    /* the Hebrew pool — DNS-dead here, kept        */
    "time.il.ac.il",      /* Israeli standard time service — DNS-dead here */
};
#define SNTP_SERVER_N ((int)(sizeof k_sntp_servers / sizeof k_sntp_servers[0]))

/* The SNTP notification callback (lwIP thread): hand the instant to the
 * model, which sets the epoch + system clock and logs epoch + local time. */
static void sntp_synced_cb(struct timeval *tv)
{
    if (!tv) return;
    (void)model_clock_set_epoch((uint32_t)tv->tv_sec);
}

static void start_sntp(void)
{
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_set_time_sync_notification_cb(sntp_synced_cb);
    for (int i = 0; i < SNTP_SERVER_N && i < SNTP_MAX_SERVERS; i++) {
        esp_sntp_setservername(i, k_sntp_servers[i]);
    }
    ESP_LOGI(TAG, "sync start: %d server(s), first = %s", SNTP_SERVER_N,
             k_sntp_servers[0]);
    esp_sntp_init();
}

static void clock_task(void *arg)
{
    (void)arg;
    bool started = false;
    uint32_t next_resync_ms = 0;

    for (;;) {
        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        model_clock_tick(now_ms);

        if (hal_net_state() == HAL_NET_CONNECTED) {
            if (!started) {
                start_sntp();
                started = true;
                next_resync_ms = now_ms + MODEL_CLOCK_RESYNC_MS;
            } else if ((int32_t)(now_ms - next_resync_ms) >= 0) {
                /* Periodic re-sync: restart the SNTP session against the
                 * same server list. */
                if (!esp_sntp_restart()) {
                    esp_sntp_stop();
                    esp_sntp_init();
                }
                ESP_LOGI(TAG, "periodic re-sync");
                next_resync_ms = now_ms + MODEL_CLOCK_RESYNC_MS;
            }
        } else if (started) {
            esp_sntp_stop();
            started = false;
            ESP_LOGI(TAG, "link down: SNTP stopped");
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void model_clock_esp32_start(void)
{
    if (xTaskCreate(clock_task, "clock", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not create the clock task — no SNTP this boot");
    }
}