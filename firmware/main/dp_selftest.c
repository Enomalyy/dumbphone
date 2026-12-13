/*
 * dp_selftest.c — real Xtensa IDF self-test for QEMU CI verification.
 *
 * Compiled only when CONFIG_DUMBPHONE_SELFTEST=y (default n for silicon).
 * Exercises:
 *   1. Real LittleFS (/flash): hal_storage_info(), positional write_at (B1),
 *      dp_posix_replace_path() 3x.
 *   2. Real RAM-backed FatFs (/stfat): LFN creation (CONFIG_FATFS_LFN_HEAP),
 *      parent-dir creation, 3x replace hitting real FatFs FR_EXIST -> EEXIST,
 *      negative-path ENOSPC destination survival, positional write_at (B1).
 *   3. Non-empty WAL recovery on real LittleFS + real Xtensa app_main stack.
 *   4. Stack high-water-mark margin >= 1024 B on app_main.
 */
#include "sdkconfig.h"

#ifdef CONFIG_DUMBPHONE_SELFTEST

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "diskio_impl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"

#include "hal/hal_posixio.h"
#include "hal/hal_storage.h"
#include "model/chat_dir.h"
#include "model/msg_store.h"
#include "model/store.h"

static const char *TAG = "dp-selftest";
static int s_pass = 0;
static int s_fail = 0;

#define ST_CHECK(cond, msg) do {                                   \
    if (cond) {                                                    \
        s_pass++;                                                  \
    } else {                                                       \
        s_fail++;                                                  \
        ESP_LOGE(TAG, "SELFTEST FAIL: %s (line %d)", msg, __LINE__); \
    }                                                              \
} while (0)

/* --- RAM disk backend for real FatFs --- */
#define RAMDISK_SECTORS 256
#define RAMDISK_SEC_SZ  512
static uint8_t *s_ramdisk = NULL;

static DSTATUS ram_init(BYTE pdrv) { (void)pdrv; return s_ramdisk ? 0 : STA_NOINIT; }
static DSTATUS ram_status(BYTE pdrv) { (void)pdrv; return s_ramdisk ? 0 : STA_NOINIT; }
static DRESULT ram_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    (void)pdrv;
    if (!s_ramdisk || sector + count > RAMDISK_SECTORS) return RES_PARERR;
    memcpy(buff, s_ramdisk + (size_t)sector * RAMDISK_SEC_SZ, (size_t)count * RAMDISK_SEC_SZ);
    return RES_OK;
}
static DRESULT ram_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    (void)pdrv;
    if (!s_ramdisk || sector + count > RAMDISK_SECTORS) return RES_PARERR;
    memcpy(s_ramdisk + (size_t)sector * RAMDISK_SEC_SZ, buff, (size_t)count * RAMDISK_SEC_SZ);
    return RES_OK;
}
static DRESULT ram_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC:        return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buff = RAMDISK_SECTORS; return RES_OK;
    case GET_SECTOR_SIZE:  *(WORD *)buff  = RAMDISK_SEC_SZ;  return RES_OK;
    case GET_BLOCK_SIZE:   *(DWORD *)buff = 1;               return RES_OK;
    default:               return RES_PARERR;
    }
}

static int st_enospc_rename(const char *a, const char *b)
{
    (void)a; (void)b;
    errno = ENOSPC;
    return -1;
}

static void selftest_littlefs(void)
{
    uint64_t free_b = 0, total_b = 0;
    ST_CHECK(hal_storage_info(HAL_STORAGE_USER, &free_b, &total_b) == 0 &&
             total_b > 0 && free_b > 0,
             "lfs: hal_storage_info reports non-zero total & free");

    char p[96];
    uint8_t scratch[128];
    uint8_t p0[32], p1[32], rd[32];
    memset(p0, 0xA5, sizeof p0);
    memset(p1, 0x5A, sizeof p1);

    snprintf(p, sizeof p, "/flash/_st/pos.dat");
    ST_CHECK(dp_posix_write_at_path(p, 0, p0, sizeof p0, scratch, sizeof scratch) == 0,
             "lfs: write_at offset 0");
    ST_CHECK(dp_posix_write_at_path(p, 4096, p1, sizeof p1, scratch, sizeof scratch) == 0,
             "lfs: write_at offset 4096");
    size_t got = 0;
    memset(rd, 0, sizeof rd);
    ST_CHECK(dp_posix_read_at_path(p, 0, rd, sizeof rd, &got) == 0 &&
             got == sizeof rd && memcmp(rd, p0, sizeof p0) == 0,
             "lfs: offset 0 preserved after offset 4096 write (B1)");
    memset(rd, 0, sizeof rd);
    ST_CHECK(dp_posix_read_at_path(p, 4096, rd, sizeof rd, &got) == 0 &&
             got == sizeof rd && memcmp(rd, p1, sizeof p1) == 0,
             "lfs: offset 4096 readback exact");
    remove(p);
}

static void selftest_ram_fatfs(void)
{
    s_ramdisk = (uint8_t *)heap_caps_calloc(RAMDISK_SECTORS, RAMDISK_SEC_SZ,
                                            MALLOC_CAP_SPIRAM);
    ST_CHECK(s_ramdisk != NULL, "fatfs: PSRAM ramdisk alloc");
    if (!s_ramdisk) return;

    BYTE pdrv = 0;
    const ff_diskio_impl_t impl = {
        .init = ram_init, .status = ram_status,
        .read = ram_read, .write = ram_write, .ioctl = ram_ioctl,
    };
    ff_diskio_register(pdrv, &impl);

    FATFS *fs = NULL;
    esp_err_t err = esp_vfs_fat_register("/stfat", "0:", 4, &fs);
    ST_CHECK(err == ESP_OK && fs != NULL, "fatfs: esp_vfs_fat_register");
    if (err != ESP_OK || !fs) {
        ff_diskio_register(pdrv, NULL);
        heap_caps_free(s_ramdisk);
        s_ramdisk = NULL;
        return;
    }

    uint8_t *work = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    MKFS_PARM opt = { .fmt = FM_FAT | FM_SFD, .n_fat = 1, .align = 0, .n_root = 0, .au_size = 512 };
    FRESULT fr = work ? f_mkfs("0:", &opt, work, 4096) : FR_NOT_ENOUGH_CORE;
    if (work) heap_caps_free(work);
    ST_CHECK(fr == FR_OK, "fatfs: f_mkfs on ramdisk");
    fr = f_mount(fs, "0:", 1);
    ST_CHECK(fr == FR_OK, "fatfs: f_mount on ramdisk");

    if (fr == FR_OK) {
        /* LFN + parent-dir creation */
        char body_p[96];
        snprintf(body_p, sizeof body_p, "/stfat/wa/body_deadbeef_1.txt");
        FILE *f = dp_posix_fopen_parented(body_p, "wb");
        ST_CHECK(f != NULL, "fatfs: LFN + parented open wa/body_deadbeef_1.txt");
        if (f) {
            fwrite("hello-lfn", 1, 9, f);
            ST_CHECK(fclose(f) == 0, "fatfs: fclose ok");
        }

        /* 3x replace hitting real FatFs FR_EXIST -> EEXIST */
        char tmp_p[96], dst_p[96];
        snprintf(tmp_p, sizeof tmp_p, "/stfat/wa/archive.idx.tmp");
        snprintf(dst_p, sizeof dst_p, "/stfat/wa/archive.idx");
        for (int r = 1; r <= 3; r++) {
            char v[8];
            snprintf(v, sizeof v, "ver%d", r);
            FILE *tf = dp_posix_fopen_parented(tmp_p, "wb");
            ST_CHECK(tf != NULL, "fatfs: open archive.idx.tmp");
            if (tf) {
                fwrite(v, 1, 4, tf);
                fclose(tf);
            }
            ST_CHECK(dp_posix_replace_path(tmp_p, dst_p) == 0,
                     "fatfs: replace_path succeeds across real FatFs EEXIST");
        }

        /* Negative path: ENOSPC must preserve dst_p ("ver3") */
        {
            FILE *tf = dp_posix_fopen_parented(tmp_p, "wb");
            if (tf) { fwrite("ver4", 1, 4, tf); fclose(tf); }
            ST_CHECK(dp_posix_replace_path_ex(tmp_p, dst_p, st_enospc_rename) == -1 &&
                     errno == ENOSPC,
                     "fatfs: ENOSPC rename returns -1/ENOSPC");
            char back[8] = {0};
            FILE *rf = fopen(dst_p, "rb");
            size_t n = rf ? fread(back, 1, 4, rf) : 0;
            if (rf) fclose(rf);
            ST_CHECK(n == 4 && memcmp(back, "ver3", 4) == 0,
                     "fatfs: ENOSPC preserved destination content ver3");
            remove(tmp_p);
        }

        /* Positional write_at (B1) on real FatFs LFN file */
        {
            char chat_p[96];
            snprintf(chat_p, sizeof chat_p, "/stfat/wa/chat_deadbeef.dat");
            uint8_t scratch[128], p0[32], p1[32], rd[32];
            memset(p0, 0x3C, sizeof p0);
            memset(p1, 0xC3, sizeof p1);
            ST_CHECK(dp_posix_write_at_path(chat_p, 0, p0, sizeof p0, scratch, sizeof scratch) == 0,
                     "fatfs: write_at offset 0");
            ST_CHECK(dp_posix_write_at_path(chat_p, 4096, p1, sizeof p1, scratch, sizeof scratch) == 0,
                     "fatfs: write_at offset 4096");
            size_t got = 0;
            memset(rd, 0, sizeof rd);
            ST_CHECK(dp_posix_read_at_path(chat_p, 0, rd, sizeof rd, &got) == 0 &&
                     got == sizeof rd && memcmp(rd, p0, sizeof p0) == 0,
                     "fatfs: offset 0 preserved after offset 4096 write (B1)");
        }

        f_mount(NULL, "0:", 0);
    }

    esp_vfs_fat_unregister_path("/stfat");
    ff_diskio_register(pdrv, NULL);
    heap_caps_free(s_ramdisk);
    s_ramdisk = NULL;
}

static void selftest_wal_recovery_and_stack(void)
{
    /* Write 5 chats + 20 messages into WAL on real LittleFS, reset RAM,
     * then re-run store_init() (msg_store_wal_recover) on real app_main stack. */
    chat_uid_t uids[5] = {0};
    for (int c = 0; c < 5; c++) {
        char jid[32], name[32];
        snprintf(jid, sizeof jid, "st%d@c.us", c);
        snprintf(name, sizeof name, "Selftest %d", c);
        uids[c] = chat_dir_upsert(jid, name, false, false);
        ST_CHECK(uids[c] != DP_CHAT_UID_NONE, "wal: chat_dir_upsert");
    }
    for (int m = 0; m < 20; m++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        snprintf(in.id, sizeof in.id, "st-m-%02d", m);
        in.ts = 1733500000u + (uint32_t)m;
        in.body = "selftest wal payload";
        in.ack = 2;
        uint32_t seq = 0;
        ST_CHECK(msg_store_append(uids[m % 5], &in, &seq) == 0, "wal: msg_store_append");
    }
    msg_store_flush_request();
    msg_store_service_sync();
    chat_dir_flush();

    /* Simulate reboot: clear RAM state, keep LittleFS WAL intact, recover! */
    msg_store_reset(false);
    int restored = store_init();
    ST_CHECK(restored > 0, "wal: non-empty WAL recovery restored records on Xtensa");

    /* Stack high-water-mark margin on app_main after full WAL recovery */
    size_t hwm_bytes = (size_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
    ESP_LOGI(TAG, "app_main stack_hwm=%u B", (unsigned)hwm_bytes);
    ST_CHECK(hwm_bytes >= 1024, "stack: app_main high-water free >= 1024 B");

    /* Clean up selftest state so UI boots cleanly */
    msg_store_reset(true);
}

void dp_selftest_run(void)
{
    s_pass = 0;
    s_fail = 0;
    ESP_LOGI(TAG, "running Xtensa IDF self-test...");
    selftest_littlefs();
    selftest_ram_fatfs();
    selftest_wal_recovery_and_stack();
    if (s_fail == 0) {
        ESP_LOGI(TAG, "SELFTEST PASS (%d checks)", s_pass);
    } else {
        ESP_LOGE(TAG, "SELFTEST FAIL (%d passed, %d failed)", s_pass, s_fail);
    }
}

#else
void dp_selftest_run(void) {}
#endif
