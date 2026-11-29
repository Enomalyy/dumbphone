/*
 * hal_flash_esp32.c — the device side of hal_flash.h (issue #34 P1a).
 *
 * The T9 dictionary partitions (~500 KB latin, ~925 KB hebrew) are mapped,
 * not read through a buffer: esp_partition_mmap() gives a hardware-cached
 * pointer at a 64 KB-aligned offset, so a candidate lookup is a few
 * contiguous byte reads and no RAM is spent on the words.
 * ESP_PARTITION_MMAP_DATA allows byte-aligned access — the blob's 8-byte
 * entries are not 4-byte aligned by contract, and the engine must not have
 * to care.
 *
 * Two partitions can be mapped at once (issue #41 B3): the label-keyed slot
 * table in hal_flash_maps.c keeps each partition's pointer distinct, so a
 * language switch remaps to the OTHER partition instead of silently getting
 * the first one back. A request for a third partition is a programming error
 * and returns NULL. The mappings are process-lifetime; the handles are kept
 * so a map is never released while the engine holds the pointer.
 */
#include "hal/hal_flash.h"

#include "esp_partition.h"
#include "hal/hal_flash_maps.h"

static esp_partition_mmap_handle_t s_handles[HAL_FLASH_MAPS];

const void *hal_flash_map_ro(const char *partition_label, size_t *out_len)
{
    if (!partition_label) {
        return NULL;
    }
    const void *hit = hal_flash_maps_find(partition_label, out_len);
    if (hit) {
        return hit;
    }
    int slot = hal_flash_maps_free_slot();
    if (slot < 0) {
        /* Both slots are mapped; a third partition is a programming error,
         * not a silent remap. */
        return NULL;
    }
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
    if (!p) {
        return NULL;
    }
    const void *ptr = NULL;
    if (esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA,
                           &ptr, &s_handles[slot]) != ESP_OK) {
        return NULL;
    }
    hal_flash_maps_set(slot, partition_label, ptr, p->size);
    if (out_len) {
        *out_len = p->size;
    }
    return ptr;
}
