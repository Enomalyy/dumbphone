/*
 * probe_storage.c — host/WASM parity probe for the storage path.
 *
 * Boots the SAME storage stack the desktop (Tier 1) and the browser build
 * use — ui_storage.c's page branch included — against a fresh directory
 * and prints every number the two builds must render identically. The
 * native (cc) and Emscripten (emcc, MEMFS) builds print the same lines
 * under tools/probe_storage.sh, which diffs them.
 *
 * The fixture is deliberately small and self-contained: one 10 KB foreign
 * file in the flash volume, one 1 KB file on the SD card, a full
 * eject / re-insert lifecycle. Nothing here touches the golden gate.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "host/src/storage_device.h"
#include "hal/hal_storage.h"
#include "ui/ui_storage.h"

static void wipe_fixture(void)
{
    /* A fresh fixture every run: the probe's own artifacts go away. */
    const char *root = getenv("DP_DATA_DIR");
    if (!root) return;
    char p[512];
    snprintf(p, sizeof p, "%s/user/junk", root);
    remove(p);
    snprintf(p, sizeof p, "%s/sd/probe.bin", root);
    remove(p);
}

int main(void)
{
    setenv("DP_DATA_DIR", "/tmp/probe-storage-data", 1);
    storage_device_set_config(0, 0, 1, 0, NULL);
    hal_storage_init();
    wipe_fixture();

    /* One foreign file in the flash volume: sibling accounting must show
     * it in every capacity/free figure. */
    static uint8_t junk[10 * 1024];
    memset(junk, 0xA5, sizeof junk);
    int junk_rc = hal_storage_write_file(HAL_STORAGE_USER, "junk", junk, sizeof junk);
    printf("junk_write=%d\n", junk_rc);

    /* The Settings > Storage page, exactly as the UI renders it. */
    menu_t *page = ui_storage_page();
    printf("title=%s\n", page->title);
    printf("n_items=%d\n", page->n_items);
    for (int i = 0; i < page->n_items; i++) {
        printf("item[%d]=%s|%s\n", i,
               page->items[i].label ? page->items[i].label : "(null)",
               page->items[i].meta ? page->items[i].meta : "(null)");
    }

    /* Flash capacity — the same call store_init() makes. */
    uint64_t cap_flash = 0;
    int cap_rc = hal_storage_capacity(HAL_STORAGE_USER, &cap_flash);
    uint64_t flash_free = 0, flash_total = 0;
    int info_rc = hal_storage_info(HAL_STORAGE_USER, &flash_free, &flash_total);
    printf("flash_capacity_rc=%d flash_capacity=%llu flash_free=%llu flash_total=%llu info_rc=%d\n",
           cap_rc, (unsigned long long)cap_flash, (unsigned long long)flash_free,
           (unsigned long long)flash_total, info_rc);

    /* SD tier — write, then a full eject / re-insert lifecycle. */
    static uint8_t blob[1000];
    memset(blob, 0x5A, sizeof blob);
    int w = hal_storage_write_file(HAL_STORAGE_SD, "probe.bin", blob, sizeof blob);
    size_t sd_used = 0;
    hal_storage_size(HAL_STORAGE_SD, "probe.bin", &sd_used);
    printf("sd_write=%d sd_used=%llu sd_present=%d\n", w,
           (unsigned long long)sd_used, (int)storage_device_sd_present());

    uint64_t sd_free = 0, sd_total = 0;
    int sd_info_rc = hal_storage_info(HAL_STORAGE_SD, &sd_free, &sd_total);
    printf("sd_info=%d free=%llu total=%llu\n", sd_info_rc,
           (unsigned long long)sd_free, (unsigned long long)sd_total);

    /* Eject through the same call the UI action makes. */
    ui_storage_activate(5);   /* row 5 = EJECT/INSERT */
    printf("sd_present_after_eject=%d\n", (int)storage_device_sd_present());
    printf("sd_write_after_eject=%d\n",
           hal_storage_write_file(HAL_STORAGE_SD, "probe.bin", blob, sizeof blob));
    size_t out = 0;
    printf("sd_read_after_eject=%d\n",
           hal_storage_read_file(HAL_STORAGE_SD, "probe.bin", blob, sizeof blob, &out));
    printf("sd_size_after_eject=%d\n",
           hal_storage_size(HAL_STORAGE_SD, "probe.bin", &out));
    printf("sd_rename_after_eject=%d\n",
           hal_storage_rename(HAL_STORAGE_SD, "probe.bin", "probe2.bin"));
    printf("sd_remove_after_eject=%d\n",
           hal_storage_remove(HAL_STORAGE_SD, "probe.bin"));
    uint64_t cap_sd = 0;
    printf("sd_capacity_after_eject=%d\n",
           hal_storage_capacity(HAL_STORAGE_SD, &cap_sd));

    /* The page after ejection: SD row ABSENT, EJECT label flipped. */
    menu_t *p2 = ui_storage_page();
    printf("ejected_page:");
    for (int i = 0; i < p2->n_items; i++) {
        printf(" %s=%s", p2->items[i].label,
               p2->items[i].meta ? p2->items[i].meta : "(null)");
    }
    printf("\n");

    /* Re-insert. */
    ui_storage_activate(5);
    printf("sd_present_after_insert=%d\n", (int)storage_device_sd_present());
    printf("sd_write_after_insert=%d\n",
           hal_storage_write_file(HAL_STORAGE_SD, "probe.bin", blob, sizeof blob));
    size_t after_write = 0;
    hal_storage_size(HAL_STORAGE_SD, "probe.bin", &after_write);
    int sd_info_rc2 = hal_storage_info(HAL_STORAGE_SD, &sd_free, &sd_total);
    printf("sd_used_after_insert=%llu sd_info_after_insert=%d free=%llu total=%llu\n",
           (unsigned long long)after_write, sd_info_rc2,
           (unsigned long long)sd_free, (unsigned long long)sd_total);

    return 0;
}
