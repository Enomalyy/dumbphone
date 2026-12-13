/*
 * hal_storage_sdmmc.h — the SD-tier backend's private face (F3).
 *
 * hal_storage_sdmmc.c owns the microSD hardware (1-bit SDMMC, board-bringup
 * §2.5) and the DP_TIER_SD positional I/O; hal_storage_littlefs.c owns the
 * hal_storage_* dispatch and delegates the SD tier here. Nothing outside
 * hal/esp32s3/ includes this header.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Mount the card (fatfs at /sdcard) and allocate the 4 KB DMA bounce
 * buffer. Idempotent; returns 0 when the tier is servable, -1 when the card
 * is absent or the bounce buffer cannot be had. Called from the deferred
 * mount task, never from app_main. */
int  dp_sdcard_mount(void);

/* Is the SD tier servable right now? False before the deferred mount has
 * run, after a failed mount, and after dp_sdcard_unmount(). This is what
 * hal_storage_present(HAL_STORAGE_SD) reports. */
bool dp_sdcard_present(void);

/* Unmount and free the bounce buffer (power-management path; F3 has no
 * caller yet — the store's eject handling is Rule D4's job). */
void dp_sdcard_unmount(void);

/* The SDMMC slot that answered (SDMMC_HOST_SLOT_0/1, -1 when absent): the
 * board-bringup doc does not name the vendor's slot, so the mount tries 0
 * then 1; the boot log reports which one the board actually uses. */
int  dp_sdcard_slot(void);

/* The card's total bytes (CSD capacity × sector size), 0 when absent.
 * IDF has no statvfs, so this is the only capacity figure the SD tier has. */
uint64_t dp_sdcard_total_bytes(void);

/* Positional I/O on the SD tier. Same contract as hal_storage_read_at()/
 * write_at() in hal/hal_storage.h; both refuse (-1) when
 * dp_sdcard_present() is false. Writes stage through the DMA bounce buffer
 * under the tier's I/O mutex (M21); the caller may hand a PSRAM page
 * pointer either way. */
int  dp_sd_read_at(const char *path, uint64_t offset, void *buf, size_t len,
                   size_t *out_len);
int  dp_sd_write_at(const char *path, uint64_t offset, const void *buf,
                    size_t len);

/* B9 (audit S1): register a callback invoked the moment the deferred SD
 * mount succeeds (~2 s after boot, on the low-priority mount task). The
 * model layer uses it to reconcile staging against the card and reload the
 * archive index — recovery runs before the card is up, so it cannot see
 * the card's durable records. The callback must be quick and must not
 * block; pass NULL to clear. */
void dp_sdcard_set_up_hook(void (*cb)(void));