/*
 * hal_storage_sdmmc.c — the S3 SD tier (Phase 4, F3; hal/hal_storage.h).
 *
 * The microSD slot of the Waveshare ESP32-S3-Touch-LCD-3.5 is 1-bit SDMMC
 * (docs/board-bringup.md §2.5): CLK = GPIO11, CMD = GPIO10, D0 = GPIO9, no
 * card-detect line. The card carries the DP_TIER_SD bulk tier — paged chat
 * history, side objects, media — mounted FAT at /sdcard.
 *
 * Two things this file owns that the rest of the firmware must not re-do:
 *
 *   - the DMA bounce buffer. The page cache's pages live in PSRAM
 *     (g_page_mem), and the SDMMC peripheral DMAes only from internal SRAM.
 *     Positional I/O therefore stages through a 4 KB DMA-capable internal
 *     buffer in page-sized chunks, so a caller may hand us a PSRAM page
 *     pointer and never think about DMA. 4 KB because that is the page
 *     size: one bounce covers exactly one page, no more internal SRAM is
 *     spent, and the copy cost is one memcpy per page against flash latency
 *     measured in milliseconds.
 *
 *   - the slot question. The vendor firmware's BSP never names its SDMMC
 *     slot (board-bringup.md §2.5), and the S3 has two (SOC_SDMMC_NUM_SLOTS
 *     == 2) with a GPIO matrix that routes either to pins 11/10/9. Mounting
 *     therefore tries slot 0 first and falls back to slot 1; whichever
 *     answers is the board's. When the real card arrives (9–18 December)
 *     the boot log names the slot that worked and this comment can be cut
 *     down to one.
 *
 * Mounting is DEFERRED (see hal_storage_littlefs.c): a card that is slow,
 * sick, or absent must not delay app_main — and the QEMU boot gate does not
 * model the SDMMC peripheral at all, so probing it during boot would spend
 * the gate's timeout on a card that is not there. Until the deferred mount
 * completes, hal_storage_present(HAL_STORAGE_SD) is false and the model
 * layer's Rule D4 (absence is a first-class state) is what answers.
 *
 * Host and WASM map DP_TIER_SD to data/sd/ through host/src/storage_device.c
 * instead; nothing in model/ knows which one it is talking to.
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "driver/gpio.h"
#include "driver/sdmmc_default_configs.h"
#include "driver/sdmmc_host.h"

#include "esp_vfs_fat.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "hal/hal_posixio.h"   /* S1: the one positional-I/O implementation */
#include "hal/hal_storage.h"

static const char *TAG = "dp-sd";

#define SD_MOUNT_PATH    "/sdcard"
#define SD_BOUNCE_BYTES  4096   /* one page: the page cache's currency */

static sdmmc_card_t *s_card;
static bool          s_mounted;
static uint8_t      *s_bounce;   /* 4 KB, internal SRAM, DMA-capable */
static int           s_slot = -1;

/* M21 (audit S1): s_bounce is a single 4 KB buffer shared by every SD
 * write. The page cache worker (Core 1) and the UI thread (Core 0) can
 * both reach dp_sd_write_at(), so the buffer needs a mutex — without it
 * two concurrent writes interleave their staged pages into one file.
 * The host backend serialises the same entry point with its own lock;
 * this is the device's equivalent. Created at mount, destroyed at
 * unmount; reads no longer touch s_bounce (they stage through a small
 * stack buffer inside hal_posixio), so only writes take it. */
static StaticSemaphore_t s_io_mutex_buf;
static SemaphoreHandle_t s_io_mutex;

/* B9 (audit S1): the SD tier mounts ~2 s after boot on a low-priority
 * task (a sick card must not delay app_main), so recovery — which dedupes
 * the WAL against the card — runs before the card is there. The model
 * layer registers this hook; dp_sdcard_mount() calls it the moment the
 * card is up, and the model reconciles staging against the card then.
 * See store_sd_reconcile() in model/store.c. */
static void (*s_up_hook)(void);

/* Board pins, board-bringup.md §2.5. 1-bit, no card detect. The internal
 * pull-ups are left off: the board routes external ones on the bus (the
 * flag's own documentation says they are for debug only). */
static void slot_config_of(int slot, sdmmc_slot_config_t *out)
{
    (void)slot;
    *out = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();
    out->clk   = GPIO_NUM_11;
    out->cmd   = GPIO_NUM_10;
    out->d0    = GPIO_NUM_9;
    out->width = 1;
    out->cd    = SDMMC_SLOT_NO_CD;
    out->wp    = SDMMC_SLOT_NO_WP;
}

static esp_err_t mount_slot(int slot)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = slot;

    sdmmc_slot_config_t slot_cfg;
    slot_config_of(slot, &slot_cfg);

    esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,  /* Stage 0: never silently wipe a user's microSD */
        .max_files = 8,
        .allocation_unit_size = 0,        /* let fatfs pick; pages are sector-aligned */
    };

    return esp_vfs_fat_sdmmc_mount(SD_MOUNT_PATH, &host, &slot_cfg,
                                   &mount_cfg, &s_card);
}

int dp_sdcard_mount(void)
{
    if (s_mounted) return 0;

    /* The bounce buffer first: a board with no DMA-capable internal SRAM
     * cannot serve the tier at all, and is better known at mount time than
     * at the first page fetch. */
    if (!s_bounce) {
        s_bounce = (uint8_t *)heap_caps_malloc(SD_BOUNCE_BYTES,
                                               MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_bounce) {
            ESP_LOGE(TAG, "no DMA-capable internal SRAM for the SD bounce buffer");
            return -1;
        }
    }

    if (!s_io_mutex) {
        s_io_mutex = xSemaphoreCreateMutexStatic(&s_io_mutex_buf);
        if (!s_io_mutex) {
            ESP_LOGE(TAG, "no SD I/O mutex");
            heap_caps_free(s_bounce);
            s_bounce = NULL;
            return -1;
        }
    }

    esp_err_t err = mount_slot(SDMMC_HOST_SLOT_0);
    int used_slot = SDMMC_HOST_SLOT_0;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "slot 0: %s — trying slot 1", esp_err_to_name(err));
        /* A failed esp_vfs_fat_sdmmc_mount() cleans up after itself; only
         * the host driver state needs tearing down before the next slot. */
        sdmmc_host_deinit();
        err = mount_slot(SDMMC_HOST_SLOT_1);
        used_slot = SDMMC_HOST_SLOT_1;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no SD card mounted (%s): the SD tier is absent "
                      "(Rule D4 answers absence)", esp_err_to_name(err));
        heap_caps_free(s_bounce);
        s_bounce = NULL;
        s_slot = -1;
        return -1;
    }

    s_mounted = true;
    s_slot = used_slot;
    ESP_LOGI(TAG, "SD card mounted at " SD_MOUNT_PATH " (slot %d, bounce %d B)",
             used_slot, SD_BOUNCE_BYTES);

    /* B9: tell the model the card is up so it can reconcile staging
     * (WAL records that are already durable on the card) and reload the
     * archive index. Runs on the mount task; the hook must be quick and
     * must not block. */
    if (s_up_hook) s_up_hook();
    return 0;
}

void dp_sdcard_set_up_hook(void (*cb)(void))
{
    s_up_hook = cb;
}

bool dp_sdcard_present(void)
{
    return s_mounted && s_bounce != NULL;
}

void dp_sdcard_unmount(void)
{
    if (!s_mounted) return;
    /* Serialize unmount against in-flight dp_sd_write_at() using s_bounce. */
    if (s_io_mutex) xSemaphoreTake(s_io_mutex, portMAX_DELAY);
    if (s_mounted) {
        s_mounted = false;
        esp_vfs_fat_sdcard_unmount(SD_MOUNT_PATH, s_card);
        sdmmc_host_deinit();
        s_card = NULL;
        if (s_bounce) {
            heap_caps_free(s_bounce);
            s_bounce = NULL;
        }
        s_slot = -1;
    }
    if (s_io_mutex) xSemaphoreGive(s_io_mutex);
}

int dp_sdcard_slot(void)
{
    return s_slot;
}

uint64_t dp_sdcard_total_bytes(void)
{
    if (!dp_sdcard_present() || !s_card) return 0;
    /* The decoded CSD carries the total sector count and the sector size;
     * IDF has no statvfs, so this is the card's honest capacity. */
    return (uint64_t)s_card->csd.capacity * (uint64_t)s_card->csd.sector_size;
}

/* ---- positional I/O — ONE shared implementation (hal/hal_posixio.c) ----
 *
 * Both follow hal_storage.h's contract: short read at EOF is success, hard
 * failure is -1, an absent medium refuses. The gap zero-fill for writes is
 * stated there; fatfs does not zero-fill holes, so write_at() materialises
 * the gap itself (the same rule the USER tier follows on littlefs).
 *
 * Audit S1 / B1: this backend used to carry its own copy of the
 * open-seek-fill-write logic and measured a file's end with ftello()
 * right after fopen("r+b") — which sits at 0 — so a write at page N
 * zero-filled pages 0..N-1. The host never ran this code, which is how
 * the defect survived the suite. Writes stage through the DMA bounce
 * buffer under s_io_mutex (M21); reads stage through a small stack buffer
 * inside hal_posixio and need no lock. */

static int sd_full_path(const char *path, char *out, size_t out_len)
{
    int n = snprintf(out, out_len, "%s/%s", SD_MOUNT_PATH, path);
    return (n > 0 && (size_t)n < out_len) ? 0 : -1;
}

int dp_sd_read_at(const char *path, uint64_t offset, void *buf, size_t len,
                  size_t *out_len)
{
    if (!dp_sdcard_present()) return -1;
    if (!buf && len != 0) return -1;

    char fp[128];
    if (sd_full_path(path, fp, sizeof fp) != 0) return -1;

    return dp_posix_read_at_path(fp, offset, buf, len, out_len);
}

int dp_sd_write_at(const char *path, uint64_t offset, const void *buf,
                   size_t len)
{
    if (!dp_sdcard_present()) return -1;
    if (!buf && len != 0) return -1;

    char fp[128];
    if (sd_full_path(path, fp, sizeof fp) != 0) return -1;

    /* M21: the bounce buffer is shared; one write at a time, and re-check
     * mount state under s_io_mutex so unmount cannot free s_bounce underneath. */
    if (s_io_mutex) xSemaphoreTake(s_io_mutex, portMAX_DELAY);
    int rc = -1;
    if (s_mounted && s_bounce) {
        rc = dp_posix_write_at_path(fp, offset, buf, len, s_bounce,
                                    SD_BOUNCE_BYTES);
    }
    if (s_io_mutex) xSemaphoreGive(s_io_mutex);
    return rc;
}