/*
 * storage_device.h — virtual flash + SD device model (issue #50).
 *
 * Behind the same hal_storage.h calls the S3 backend implements. The model
 * lives in host/src/storage_device.c; the UI/model never opens the files.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void storage_device_set_config(uint64_t flash_bytes, uint64_t sd_bytes,
                               int sd_present, uint32_t write_latency_ms,
                               const char *dir);
void storage_device_init(void);
const char *storage_device_root(void);
void storage_device_ensure_dirs(void);

uint64_t storage_device_flash_used(void);
uint64_t storage_device_sd_used(void);
uint64_t storage_device_free(int is_sd);
uint64_t storage_device_total(int is_sd);
bool storage_device_sd_present(void);
void storage_device_sd_eject(void);
void storage_device_sd_insert(void);

uint64_t storage_device_wear_writes(void);
uint64_t storage_device_over_cap_events(void);

void storage_device_tick_write(bool is_sd, size_t len);
int storage_device_check_write(bool is_sd, uint64_t used, size_t len);
void storage_device_reset_stats(void);
