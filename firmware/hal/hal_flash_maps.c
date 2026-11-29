/*
 * hal_flash_maps.c — the slot table behind hal_flash_maps.h. See that header
 * for why it exists (issue #41 B3).
 */
#include "hal/hal_flash_maps.h"

#include <string.h>

static struct {
    const char *label;   /* stable literal, or NULL when the slot is free */
    const void *ptr;
    size_t len;
} s_slots[HAL_FLASH_MAPS];

const void *hal_flash_maps_find(const char *label, size_t *out_len)
{
    if (!label) {
        return NULL;
    }
    for (int i = 0; i < HAL_FLASH_MAPS; i++) {
        if (s_slots[i].label && strcmp(s_slots[i].label, label) == 0) {
            if (out_len) {
                *out_len = s_slots[i].len;
            }
            return s_slots[i].ptr;
        }
    }
    return NULL;
}

int hal_flash_maps_free_slot(void)
{
    for (int i = 0; i < HAL_FLASH_MAPS; i++) {
        if (!s_slots[i].label) {
            return i;
        }
    }
    return -1;
}

int hal_flash_maps_set(int slot, const char *label, const void *ptr, size_t len)
{
    if (slot < 0 || slot >= HAL_FLASH_MAPS || !label || !ptr) {
        return -1;
    }
    s_slots[slot].label = label;
    s_slots[slot].ptr = ptr;
    s_slots[slot].len = len;
    return 0;
}

void hal_flash_maps_clear(void)
{
    for (int i = 0; i < HAL_FLASH_MAPS; i++) {
        s_slots[i].label = NULL;
        s_slots[i].ptr = NULL;
        s_slots[i].len = 0;
    }
}
