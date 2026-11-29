/*
 * hal_flash_esp32.c — the device side of hal_flash.h (issue #34 P1a).
 *
 * The T9 dictionary partition (~500 KB per language) is mapped, not read
 * through a buffer: esp_partition_mmap() gives a hardware-cached pointer at a
 * 64 KB-aligned offset, so a candidate lookup is a few contiguous byte reads
 * and no RAM is spent on the words. ESP_PARTITION_MMAP_DATA allows byte-
 * aligned access — the blob's 8-byte entries are not 4-byte aligned by
 * contract, and the engine must not have to care.
 *
 * The mapping is process-lifetime; the handle is kept so the map is never
 * released while the engine holds the pointer.
 */
#include "hal/hal_flash.h"

#include "esp_partition.h"

static esp_partition_mmap_handle_t s_handle;
static const void *s_ptr;
static size_t s_len;

const void *hal_flash_map_ro(const char *partition_label, size_t *out_len)
{
    if (!partition_label) {
        return NULL;
    }
    if (s_ptr) {
        /* One mapped region is all this HAL offers today; a second request for
         * a different partition is a programming error, not a silent remap. */
        if (out_len) {
            *out_len = s_len;
        }
        return s_ptr;
    }
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
    if (!p) {
        return NULL;
    }
    const void *ptr = NULL;
    if (esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA,
                           &ptr, &s_handle) != ESP_OK) {
        return NULL;
    }
    s_ptr = ptr;
    s_len = p->size;
    if (out_len) {
        *out_len = s_len;
    }
    return s_ptr;
}
