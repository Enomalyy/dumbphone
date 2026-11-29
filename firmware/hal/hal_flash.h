/*
 * hal_flash.h — read-only flash partitions that are mapped, not copied.
 *
 * The T9 base dictionary (#34 P1a) is the first and so far only user: ~500 KB
 * of read-only words that must cost no RAM. On the chip the partition is
 * mapped with esp_partition_mmap(ESP_PARTITION_MMAP_DATA) — byte-aligned,
 * hardware-cached, readable as ordinary memory. On the host and in the browser
 * there is no partition table, so the backend returns NULL and the caller
 * (the simulator, tests) opens a file image instead.
 *
 * The mapping is process-lifetime: the dictionary is opened once at boot and
 * never released, so there is no unmap call to get wrong.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Map the read-only data partition `partition_label` and return its first
 * byte, setting *out_len to the partition size. NULL when the partition does
 * not exist or cannot be mapped (always the case off-device). */
const void *hal_flash_map_ro(const char *partition_label, size_t *out_len);

#ifdef __cplusplus
}
#endif
