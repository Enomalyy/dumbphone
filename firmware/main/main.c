/*
 * main.c — the device entry point.
 *
 * The app IS the UI: bring up the three backends the seam talks to (storage,
 * display, input), then run the one task that owns LVGL (spec §16.2). Everything
 * else — the tick, the flush, the fonts — is behind ui_port.h, so there is
 * nothing here but the order of operations.
 *
 * Order matters: hal_display_init() before ui_shell_init(), because ui_shell_init
 * calls ui_port_init() and the port asks the display backend for its geometry
 * before it creates the draw buffer.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "hal/dp_delay.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_net.h"
#include "hal/hal_storage.h"
#include "hal/esp32s3/hal_storage_sdmmc.h"   /* B9: the SD up-hook */
#include "model/chat_dir.h"
#include "model/chat_groups.h"
#include "model/clock.h"
#include "model/settings.h"
#include "model/store.h"
#include "model/transport.h"
#include "ui/ui_shell.h"

static const char *TAG = "dumbphone";

/* Relay transport (Phase 3, issue #51): the device ops from
 * model/transport_relay.c (the ESP_PLATFORM paths). Selecting it is all
 * main.c does — the transport is actually driven from the UI task's
 * per-iteration tr_poll() drain, exactly like the desktop.
 *
 * The relay URL is a compile-time default here (main/Kconfig.projbuild does
 * not exist in this tree). An EMPTY value is the honest default: with no
 * URL there is no socket to open, so tr_start leaves the relay in the
 * "misconfigured" state and the UI runs on the store. Point this at the
 * bridge once Wi-Fi bring-up (the hal_wifi/hal_net work) exists. */
#ifdef CONFIG_DUMBPHONE_RELAY_URL
#define DUMBPHONE_RELAY_URL CONFIG_DUMBPHONE_RELAY_URL
#else
#define DUMBPHONE_RELAY_URL ""
#endif
#ifdef CONFIG_DUMBPHONE_RELAY_TOKEN
#define DUMBPHONE_RELAY_TOKEN CONFIG_DUMBPHONE_RELAY_TOKEN
#else
#define DUMBPHONE_RELAY_TOKEN ""
#endif

extern const tr_ops_t tr_relay_esp_ops;
extern void dp_selftest_run(void);

static void ui_task(void *arg)
{
    (void)arg;

    if (ui_shell_init() != 0) {
        ESP_LOGE(TAG, "ui_shell_init failed — the port or the draw buffer");
        vTaskDelete(NULL);
    }

    /* Phase 0 headroom lines (audit M1/M5): measured AFTER the full UI
     * stack comes up — draw buffer, LVGL, font cache — so the numbers are
     * the resident steady state, not the cold-boot free heap. The
     * test-qemu-boot gate greps for these two in the UART log. The
     * internals threshold is the roadmap gate's 64 KB reserve; the PSRAM
     * threshold is psram_total_used_max_bytes (5,085,593) off an 8 MB part,
     * i.e. >= 3,270,000 B free. */
    const size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (internal_free >= 65536) {
        ESP_LOGI(TAG, "internal_sram_free >= 65536 (%u)", (unsigned)internal_free);
    } else {
        ESP_LOGE(TAG, "internal_sram_free < 65536 (%u)", (unsigned)internal_free);
    }
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (psram_free >= 3270000) {
        ESP_LOGI(TAG, "psram_free >= 3270000 (%u)", (unsigned)psram_free);
    } else {
        ESP_LOGE(TAG, "psram_free < 3270000 (%u)", (unsigned)psram_free);
    }
    const size_t ui_hwm = (size_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
    ESP_LOGI(TAG, "ui_task stack_hwm=%u B", (unsigned)ui_hwm);

    /* The UI task is the only thing that touches LVGL. A source that runs
     * off-thread hands work to ui_post_work(); it does not touch the tree. */
    while (!ui_shell_quit_requested()) {
        ui_shell_run_iteration();
        DP_TASK_DELAY_MS(5);   /* B3: was 0 ticks at 100 Hz — a spin */
    }

    ESP_LOGI(TAG, "ui task leaving");
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "dumbphone boot (esp32s3 image)");
    /* Headroom checks live in ui_task(), after ui_shell_init() — a boot-time
     * measurement would count headroom that the UI stack immediately consumes. */

    /* B9: the SD mounts on a low-priority task two seconds after
     * hal_storage_init() so a sick card cannot delay boot — everything below
     * therefore runs with the card absent. Register the model's reconcile
     * hook BEFORE the mount task starts, so the instant the card comes up the
     * SD-backed state (the chat archive) is reloaded. */
    dp_sdcard_set_up_hook(store_sd_reconcile);

    if (hal_storage_init() != 0) ESP_LOGW(TAG, "storage backend failed");
    model_settings_load();
    /* The clock loads BEFORE the net comes up: the persisted timezone is
     * applied and the last-known epoch seeds the display, so the first render
     * is plausible; SNTP (model_clock_esp32_start below) corrects it once the
     * link is up. */
    model_clock_init();
    model_groups_load();   /* the chat strip's groups (stage 4a) */
    /* F5a: the chat directory loads before the journal replay — identity +
     * row state first, messages second. A torn/missing chats.idx degrades
     * to an empty directory; nothing else on the medium is touched. */
    if (chat_dir_load() != 0) {
        ESP_LOGW(TAG, "chat dir: no readable chats.idx — starting empty");
    }

    /* Offline store (#38): replay the journal into the live model before the
     * UI task exists, so the first chat list drawn is the cached one. A
     * missing/empty journal is a fresh device, not a failure. */
    {
        int restored = store_init();
        if (restored > 0) {
            ESP_LOGI(TAG, "offline store: %d cached chat(s)", restored);
        } else if (restored == STORE_INIT_BACKEND) {
            /* F5b: the WAL is circular and the SD pages hold the
             * history, so the old NO_ROOM state is gone — a failed
             * bring-up is the only refusal left. The store is a cache,
             * not a dependency: keep running without it. */
            ESP_LOGW(TAG, "offline store off: the WAL could not be brought up");
        }
    }

    /* Stage 0: compiled-out no-op unless CONFIG_DUMBPHONE_SELFTEST=y (QEMU CI). */
    dp_selftest_run();

    if (hal_display_init() != 0) {
        ESP_LOGE(TAG, "display backend failed — no UI without a panel");
        return;
    }
    /* The lamp comes up at the saved duty, not the init default (#21): the
     * settings are already loaded, so this is the user's choice from the last
     * session — dimmed, maybe, but never dark. */
    if (hal_display_set_backlight(model_settings()->brightness) != 0) {
        ESP_LOGW(TAG, "backlight stayed at the init default");
    }
    if (hal_input_init() != 0) ESP_LOGW(TAG, "input backend failed");

    /* Relay transport (Phase 3): select the ESP ops and bring the
     * transport up BEFORE the UI task starts pumping tr_poll(), the same
     * order the desktop main.c uses. With no URL configured this is a
     * no-op: r_start() sets the honest "misconfigured" state and nothing
     * is opened. The UI task's per-iteration tr_poll() drain does the
     * actual socket advance — nothing here blocks on the network. */
    if (hal_net_init() != 0) ESP_LOGW(TAG, "Wi-Fi net backend failed");

    /* The SNTP leg: waits for the link, syncs, re-syncs every 6 h, and drives
     * the clock model's persist tick. Non-blocking (its own task). */
    model_clock_esp32_start();

    tr_set_ops(&tr_relay_esp_ops);
    {
        tr_config_t tcfg;
        memset(&tcfg, 0, sizeof tcfg);
        tcfg.url = DUMBPHONE_RELAY_URL;
        tcfg.api_key = DUMBPHONE_RELAY_TOKEN[0] ? DUMBPHONE_RELAY_TOKEN : NULL;
        tr_start(&tcfg);
        ESP_LOGI(TAG, "transport: %s", tr_status());
    }

    /* 16 KB, pinned to core 1 (issue #35 item 5 + live silicon fix): opening a
     * chat inside LVGL's touch callback chains lv_timer_handler -> on_row_tap
     * -> ui_chatview_open -> msg_store_acquire_window + tiny_ttf + bidi, which
     * overflowed the old 8 KB stack on real WhatsApp chats. 16 KB uses only
     * +8 KB of our ~150 KB free internal SRAM. */
    if (xTaskCreatePinnedToCore(ui_task, "ui", 16384, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "could not create the ui task");
        return;
    }
}
