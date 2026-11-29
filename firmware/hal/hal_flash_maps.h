/*
 * hal_flash_maps.h — label-keyed read-only mapping slots, backend-neutral.
 *
 * The device HAL (hal/esp32s3/hal_flash_esp32.c) fills the slots from
 * esp_partition_mmap(); host tests fill them with plain buffers to check the
 * lookup logic that used to return the FIRST mapping for any label (issue
 * #41 B3): both dictionary partitions ("t9_dict", "t9_dict_he") must be
 * mappable at once, and a re-ask must return the same pointer.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAL_FLASH_MAPS 2

/* The slot holding `label`: its pointer and length, or NULL when no slot
 * holds it. */
const void *hal_flash_maps_find(const char *label, size_t *out_len);

/* Index of a free slot, or -1 when all slots are taken by other labels (a
 * request for a third partition is a programming error). */
int hal_flash_maps_free_slot(void);

/* Store `ptr` (`len` bytes) under `label` in slot `slot`. The label pointer
 * is stored as given — callers pass stable literals. Returns 0 on success,
 * -1 on a bad argument or when the slot does not belong to this table. */
int hal_flash_maps_set(int slot, const char *label, const void *ptr, size_t len);

/* Drop every mapping (tests only; the device never unmaps). */
void hal_flash_maps_clear(void);

#ifdef __cplusplus
}
#endif
