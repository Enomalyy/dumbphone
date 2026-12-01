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

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_storage.h"
#include "model/chat_groups.h"
#include "model/settings.h"
#include "model/store.h"
#include "ui/ui_shell.h"

static const char *TAG = "dumbphone";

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

    /* The UI task is the only thing that touches LVGL. A source that runs
     * off-thread hands work to ui_post_work(); it does not touch the tree. */
    while (!ui_shell_quit_requested()) {
        ui_shell_run_iteration();
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    ESP_LOGI(TAG, "ui task leaving");
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "dumbphone boot (esp32s3 image)");
    /* Headroom checks live in ui_task(), after ui_shell_init() — a boot-time
     * measurement would count headroom that the UI stack immediately consumes. */

    if (hal_storage_init() != 0) ESP_LOGW(TAG, "storage backend failed");
    model_settings_load();
    model_groups_load();   /* the chat strip's groups (stage 4a) */

    /* Offline store (#38): replay the journal into the live model before the
     * UI task exists, so the first chat list drawn is the cached one. A
     * missing/empty journal is a fresh device, not a failure. */
    {
        int restored = store_init();
        if (restored > 0) {
            ESP_LOGI(TAG, "offline store: %d cached chat(s)", restored);
        } else if (restored == STORE_INIT_NO_ROOM) {
            /* #41 B7: this image's only storage backend is NVS (a key-value
             * store), which cannot hold or replace the journal. Running with
             * no cache beats a half-written one; the fix is the filesystem
             * backend on the `littlefs` partition, not a bigger NVS. */
            ESP_LOGW(TAG, "offline store off: the storage backend cannot hold "
                          "the journal (needs the flash filesystem backend)");
        }
    }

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

    /* 8 KB, pinned to core 1 (issue #35 item 5). The figure is now measured
     * rather than assumed: with -fstack-usage the deepest frame on this task's
     * path is ui_shell_run_iteration() at 672 B (host build; LVGL's worst is
     * ~1.1 KB in lv_log_add/draw_main), and build_chat_items() went from a
     * ~5 KB frame to 64 B when its snapshot and slice buffers became
     * file-static (ui_messaging.c). Core 1 keeps LVGL off the core the Wi-Fi
     * stack drives. */
    if (xTaskCreatePinnedToCore(ui_task, "ui", 8192, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "could not create the ui task");
        return;
    }
}
