/*
 * hal_storage_littlefs.c — the S3 storage backends (hal/hal_storage.h).
 *
 * This file replaces hal_storage_nvs.c (issue #17's stopgap) for the two
 * tiers the page cache and the store speak (Phase 4, F3):
 *
 *   HAL_STORAGE_USER -> littlefs, mounted at /flash on the partition table's
 *       5.31 MB `littlefs` area (0xAB0000, partitions.csv). The DP_TIER_FLASH
 *       tier: settings, the chat directory, the WAL, the message hot tail —
 *       and model/store.c's journal, which issue #17/#41 B7 kept off NVS
 *       because a key-value store cannot hold or replace it. A real
 *       filesystem can: append is one write, rename is atomic, and
 *       hal_storage_capacity() now reports (free / 2) from what is actually
 *       on the partition, so the journal starts instead of refusing.
 *
 *   HAL_STORAGE_SD   -> the microSD card, fatfs at /sdcard, served by
 *       hal_storage_sdmmc.c (1-bit SDMMC, board-bringup §2.5). The DP_TIER_SD
 *       bulk tier. Positional I/O delegates there so the page-granular DMA
 *       bounce buffer lives in exactly one place.
 *
 *   HAL_STORAGE_SYSTEM stays on NVS: the settings blob is under 768 bytes,
 *       power-fail safe without a filesystem, and IDF manages it. The old
 *       "user" NVS namespace is orphaned by this move — no shipped device
 *       carries it (the board arrives 9–18 December), so there is nothing to
 *       migrate; dev boards reflash.
 *
 * The USER and SD tiers are both VFS filesystems, so their whole-file API is
 * plain stdio — no key mapping, no 15-character names, no truncation
 * collisions (the NVS backend's mapping rules died with hal_storage_nvs.c).
 *
 * SD mounting is DEFERRED to a low-priority task two seconds after boot:
 * a sick or absent card must not delay app_main, and the QEMU boot gate does
 * not model the SDMMC peripheral, so probing it during boot would spend the
 * gate's timeout on a card that is not there. Until the mount completes,
 * hal_storage_present(HAL_STORAGE_SD) is false and Rule D4 answers absence.
 *
 * The host build keeps its own backends (host/src/hal_stubs.c over
 * data/{system,user,sd}/); nothing in model/ knows which one it is talking
 * to.
 */

#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_littlefs.h"   /* joltwallet/littlefs: esp_vfs_littlefs_register */

#include "dp_delay.h"         /* B3: tick-safe vTaskDelay wrapper */
#include "hal/hal_posixio.h"   /* S1: the one positional-I/O implementation */
#include "hal/hal_storage.h"
#include "hal/esp32s3/hal_storage_sdmmc.h"
#include "model/dp_mem_budget.h"   /* dp_psram_alloc: NVS read-at temp buffers */

static const char *TAG = "dp-storage";

#define USER_ROOT   "/flash"
#define SD_ROOT     "/sdcard"
#define PATH_MAX_FP 192

static bool s_nvs_up;
static bool s_lfs_up;
static int  s_init_rc = 2;   /* 2 = not yet initialized (0/-1 are results) */

/* ------------------------------------------------------------------ */
/* tier/part mapping and presence                                      */
/* ------------------------------------------------------------------ */

hal_storage_part_t hal_storage_part_of_tier(dp_tier_t tier)
{
    return tier == DP_TIER_SD ? HAL_STORAGE_SD : HAL_STORAGE_USER;
}

bool hal_storage_present(hal_storage_part_t part)
{
    switch (part) {
    case HAL_STORAGE_SD:
        return dp_sdcard_present();
    case HAL_STORAGE_USER:
        return s_lfs_up;
    default:
        return s_nvs_up;
    }
}

/* ------------------------------------------------------------------ */
/* deferred SD mount                                                   */
/* ------------------------------------------------------------------ */

#define SD_MOUNT_DELAY_MS 2000
#define SD_MOUNT_TASK_STACK 4096

static void sd_mount_task(void *arg)
{
    (void)arg;
    DP_TASK_DELAY_MS(SD_MOUNT_DELAY_MS);   /* B3: tick-safe */
    dp_sdcard_mount();
    vTaskDelete(NULL);
}

static void sd_mount_start(void)
{
    BaseType_t ok = xTaskCreate(sd_mount_task, "dp_sd_mount",
                                SD_MOUNT_TASK_STACK, NULL,
                                tskIDLE_PRIORITY + 1, NULL);
    if (ok != pdPASS) {
        /* No task: mount inline rather than lose the tier. */
        ESP_LOGW(TAG, "SD mount task refused; mounting inline");
        dp_sdcard_mount();
    }
}

/* ------------------------------------------------------------------ */
/* init                                                                */
/* ------------------------------------------------------------------ */

int hal_storage_init(void)
{
    /* Idempotent, and it must be: model/store.c calls this again at its own
     * startup ("the caller may have done it"), and a second VFS registration
     * of the same partition fails with ESP_ERR_INVALID_STATE — which would
     * mark a mounted tier absent. The first call's verdict is the verdict. */
    if (s_init_rc != 2) return s_init_rc;

    /* SYSTEM: NVS (settings, Wi-Fi credentials, the T9 user database). */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs needs erasing, doing it");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    s_nvs_up = (err == ESP_OK);
    if (!s_nvs_up) {
        ESP_LOGE(TAG, "nvs down (%s): the SYSTEM tier is absent",
                 esp_err_to_name(err));
    }

    /* USER: littlefs on the `littlefs` partition. A board flashed with a
     * smaller partition table has no such partition; the tier is then
     * absent and the model layer's absence handling (Rule D4; on the
     * device a failed store bring-up answers STORE_INIT_BACKEND) is what
     * answers — not a crash. */
    esp_vfs_littlefs_conf_t conf = {
        .base_path = USER_ROOT,
        .partition_label = "littlefs",
        .format_if_mount_failed = true,   /* a fresh partition is ours */
    };
    esp_err_t lerr = esp_vfs_littlefs_register(&conf);
    s_lfs_up = (lerr == ESP_OK);
    if (s_lfs_up) {
        ESP_LOGI(TAG, "littlefs mounted at " USER_ROOT " (DP_TIER_FLASH)");
    } else {
        ESP_LOGW(TAG, "littlefs at " USER_ROOT " unavailable (%s): "
                      "the USER tier is absent", esp_err_to_name(lerr));
    }

    sd_mount_start();

    s_init_rc = (s_nvs_up || s_lfs_up) ? 0 : -1;
    return s_init_rc;
}

/* ------------------------------------------------------------------ */
/* USER/SD: whole-file API over stdio (both are VFS filesystems)       */
/* ------------------------------------------------------------------ */

static int fs_path(hal_storage_part_t part, const char *path,
                   char *out, size_t out_len)
{
    const char *root = (part == HAL_STORAGE_SD) ? SD_ROOT : USER_ROOT;
    int n = snprintf(out, out_len, "%s/%s", root, path);
    return (n > 0 && (size_t)n < out_len) ? 0 : -1;
}

static int fs_read_file(hal_storage_part_t part, const char *path,
                        void *buf, size_t buf_len, size_t *out_len)
{
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;

    FILE *f = fopen(fp, "rb");
    if (!f) return -1;
    size_t n = buf_len ? fread(buf, 1, buf_len, f) : 0;
    int err = ferror(f);
    /* Refuse a buffer smaller than the file, as the NVS backend did: a
     * truncated read is corrupt data to model/settings.c. One byte past
     * the buffer says whether there was more. */
    int more = (fgetc(f) != EOF);
    fclose(f);
    if (err) return -1;
    if (more) return -1;
    if (out_len) *out_len = n;
    return 0;
}

/* The head of a file: at most buf_len bytes from the start, however large
 * the file is. stdio streams, so unlike the NVS backend this needs no
 * whole-file temp buffer. */
static int fs_read_head(hal_storage_part_t part, const char *path,
                        void *buf, size_t buf_len, size_t *out_len)
{
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;

    FILE *f = fopen(fp, "rb");
    if (!f) return -1;
    size_t n = buf_len ? fread(buf, 1, buf_len, f) : 0;
    int err = ferror(f);
    fclose(f);
    if (err) return -1;
    if (out_len) *out_len = n;
    return 0;
}

/* The whole-file write over an already-rooted path. fopen cannot create
 * the PARENT directories (S7b/N7 part 1): a write into wa/ on a fresh
 * card fails ENOENT because wa/ does not exist — dp_posix_fopen_parented
 * creates the chain and retries once. */
static int fs_write_file_abs(char *fp, const void *buf, size_t len)
{
    if (!buf && len != 0) return -1;

    FILE *f = dp_posix_fopen_parented(fp, "wb");
    if (!f) return -1;
    size_t n = len ? fwrite(buf, 1, len, f) : 0;
    int err = ferror(f);
    int cerr = fclose(f);
    if (err || cerr != 0 || n != len) return -1;
    return 0;
}

static int fs_write_file(hal_storage_part_t part, const char *path,
                         const void *buf, size_t len)
{
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;
    return fs_write_file_abs(fp, buf, len);
}

/* The archive/chats.idx/WAL-repair pattern in ONE place (S7b/N7 part 2):
 * stage at "<path>.tmp", then replace. The tmp holds the COMPLETE new
 * content before the swap starts — that is what bounds the power-cut
 * cost (hal_storage.h). dp_posix_replace_path works on FatFs too, whose
 * f_rename refuses to overwrite (FR_EXIST -> EEXIST): archive.idx
 * updates used to fail on every write after the first. */
static int fs_write_file_atomic(hal_storage_part_t part, const char *path,
                                const void *buf, size_t len)
{
    char fp[PATH_MAX_FP];
    char tmp[PATH_MAX_FP + 8];   /* ".tmp" + NUL must fit past any fp */
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;
    int n = snprintf(tmp, sizeof tmp, "%s.tmp", fp);
    if (n <= 0 || (size_t)n >= sizeof tmp) return -1;

    if (fs_write_file_abs(tmp, buf, len) != 0) return -1;
    if (dp_posix_replace_path(tmp, fp) != 0) {
        remove(tmp);   /* best effort: do not leave litter behind */
        return -1;
    }
    return 0;
}

static int fs_remove(hal_storage_part_t part, const char *path)
{
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;
    return remove(fp) == 0 ? 0 : -1;
}

/* One call is one write: append is a single file write on both
 * filesystems, so a power cut may shorten the tail, never reorder it
 * (the contract model/store.c's framed records rely on). */
static int fs_append(hal_storage_part_t part, const char *path,
                     const void *buf, size_t len)
{
    if (!buf || len == 0) return -1;
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;

    FILE *f = dp_posix_fopen_parented(fp, "ab");
    if (!f) return -1;
    size_t n = fwrite(buf, 1, len, f);
    int err = ferror(f);
    int cerr = fclose(f);
    if (err || cerr != 0 || n != len) return -1;
    return 0;
}

/* Replace semantics on EVERY filesystem (S7b/N7 part 2). The old comment
 * here claimed "atomic on both (littlefs and fatfs)" — half wrong: littlefs
 * rename() replaces atomically, but FatFs f_rename() REFUSES to overwrite
 * (FR_EXIST -> EEXIST through the IDF VFS), so a tmp->final update failed
 * on every write after the first. dp_posix_replace_path keeps the atomic
 * replace where the filesystem has it and falls back to unlink+rename
 * (window documented in hal_storage.h) only where it does not. */
static int fs_rename(hal_storage_part_t part, const char *from,
                     const char *to)
{
    char fp_from[PATH_MAX_FP], fp_to[PATH_MAX_FP];
    if (fs_path(part, from, fp_from, sizeof fp_from) != 0) return -1;
    if (fs_path(part, to, fp_to, sizeof fp_to) != 0) return -1;
    return dp_posix_replace_path(fp_from, fp_to) == 0 ? 0 : -1;
}

static int fs_size(hal_storage_part_t part, const char *path,
                   size_t *out_len)
{
    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) {
        if (out_len) *out_len = 0;
        return -1;
    }
    struct stat st;
    if (stat(fp, &st) != 0) {
        if (out_len) *out_len = 0;
        return -1;
    }
    if (out_len) *out_len = (size_t)st.st_size;
    return 0;
}

/* Bytes held by regular files directly under `root`. IDF's newlib has no
 * statvfs, so free space is derived: total (partition size / card CSD) minus
 * what the directory walk says is used, minus a margin for the filesystem's
 * own overhead (littlefs block pairs and metadata trees; fatfs tables and
 * cluster rounding). Subdirectories are NOT walked — F3's writers are flat
 * (the store's journal, the settings blob, the page cache's stream files);
 * the margin is what keeps the estimate honest about anything else. */
/* N20: recursive directory walk (bounded depth <= 3) so subdirectories
 * like /sdcard/wa/ are counted accurately in hal_storage_info(). */
static uint64_t dir_used_bytes_depth(const char *root, int depth)
{
    if (depth > 3) return 0;
    uint64_t used = 0;
    DIR *d = opendir(root);
    if (!d) return 0;
    struct dirent *de;
    char p[PATH_MAX_FP];
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        int n = snprintf(p, sizeof p, "%s/%s", root, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof p) continue;
        struct stat st;
        if (stat(p, &st) == 0) {
            if (S_ISREG(st.st_mode)) {
                used += (uint64_t)st.st_size;
            } else if (S_ISDIR(st.st_mode)) {
                used += dir_used_bytes_depth(p, depth + 1);
            }
        }
    }
    closedir(d);
    return used;
}

static int fs_info(hal_storage_part_t part, uint64_t *free_bytes,
                   uint64_t *total_bytes)
{
    if (!hal_storage_present(part)) return -1;   /* absent: nothing to report */

    if (part == HAL_STORAGE_USER) {
        size_t total_sz = 0, used_sz = 0;
        if (esp_littlefs_info("littlefs", &total_sz, &used_sz) == ESP_OK &&
            total_sz > 0) {
            if (total_bytes) *total_bytes = (uint64_t)total_sz;
            if (free_bytes)  *free_bytes  = (total_sz > used_sz)
                                            ? (uint64_t)(total_sz - used_sz) : 0;
            return 0;
        }
        /* fallback if littlefs info fails */
        const esp_partition_t *p = esp_partition_find_first(
            ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "littlefs");
        if (!p) return -1;
        uint64_t total = p->size;
        uint64_t used = dir_used_bytes_depth(USER_ROOT, 0);
        uint64_t margin = total / 10;
        if (total_bytes) *total_bytes = total;
        if (free_bytes)  *free_bytes  = (total > used + margin) ? total - used - margin : 0;
        return 0;
    }

    uint64_t total = dp_sdcard_total_bytes();
    if (total == 0) return -1;   /* mounted but no CSD figure: refuse */
    uint64_t used = dir_used_bytes_depth(SD_ROOT, 0);
    uint64_t margin = total / 10;          /* filesystem overhead, conservative */
    uint64_t free_b = (total > used + margin) ? total - used - margin : 0;

    if (total_bytes) *total_bytes = total;
    if (free_bytes)  *free_bytes  = free_b;
    return 0;
}

/* The replacement bound, per hal_storage.h's contract: (capacity - used)/2
 * is the free half, and a writer must fit the new copy beside whatever is
 * already on the medium. */
static int fs_capacity(hal_storage_part_t part, uint64_t *max_file_bytes)
{
    uint64_t free_b = 0, total_b = 0;
    if (fs_info(part, &free_b, &total_b) != 0) return -1;
    if (max_file_bytes) *max_file_bytes = free_b / 2;
    return 0;
}

/* ------------------------------------------------------------------ */
/* USER/SD: positional I/O                                             */
/* ------------------------------------------------------------------ */

/* USER/SD positional I/O — ONE shared implementation (hal/hal_posixio.c).
 *
 * Audit S1 / B1: this backend used to carry its own copy of the
 * open-seek-fill-write logic, and that copy measured a file's end with
 * ftello() right after fopen("r+b") — which sits at offset 0 — so every
 * write at offset > 0 zero-filled everything before it, destroying the
 * earlier pages of every chat_<uid8>.dat and the header of chats.idx.tmp.
 * The host backend never ran this code (its sparse files read back as
 * zeros), which is how the defect survived the whole host suite. The host
 * now links the same file the device links, so the defect class is closed
 * on both sides. The gap fill and payload move stage through a caller-
 * provided scratch buffer, so no frame here carries a page-sized local. */

static int fs_read_at(hal_storage_part_t part, const char *path,
                      uint64_t offset, void *buf, size_t len,
                      size_t *out_len)
{
    if (!hal_storage_present(part)) return -1;   /* absent medium refuses */
    if (!buf && len != 0) return -1;

    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;

    return dp_posix_read_at_path(fp, offset, buf, len, out_len);
}

static int fs_write_at(hal_storage_part_t part, const char *path,
                       uint64_t offset, const void *buf, size_t len)
{
    if (!hal_storage_present(part)) return -1;
    if (!buf && len != 0) return -1;

    char fp[PATH_MAX_FP];
    if (fs_path(part, path, fp, sizeof fp) != 0) return -1;

    /* The gap fill and payload move stage. Small on purpose: the frame
     * budget (< 2048 B) is why this is not a page-sized local. */
    uint8_t scratch[256];
    return dp_posix_write_at_path(fp, offset, buf, len, scratch,
                                  sizeof scratch);
}

/* ------------------------------------------------------------------ */
/* SYSTEM: NVS (the old backend, minus the USER namespace)             */
/* ------------------------------------------------------------------ */

#define NVS_NS "system"

static int nvs_read_file(const char *path, void *buf, size_t buf_len,
                         size_t *out_len)
{
    /* NVS keys are [A-Za-z0-9_] up to 15 chars; the SYSTEM namespace holds
     * the settings blob and a handful of small files whose names already
     * fit (the mapping rules died with hal_storage_nvs.c — system paths
     * are used verbatim and must fit). */
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return -1;

    size_t size = 0;
    err = nvs_get_blob(h, path, NULL, &size);
    if (err != ESP_OK) { nvs_close(h); return -1; }
    if (size > buf_len) { nvs_close(h); return -1; }   /* would truncate */

    err = nvs_get_blob(h, path, buf, &size);
    nvs_close(h);
    if (err != ESP_OK) return -1;
    if (out_len) *out_len = size;
    return 0;
}

static int nvs_read_head(const char *path, void *buf, size_t buf_len,
                         size_t *out_len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return -1;

    size_t size = 0;
    err = nvs_get_blob(h, path, NULL, &size);
    if (err != ESP_OK) { nvs_close(h); return -1; }

    if (size <= buf_len) {
        err = nvs_get_blob(h, path, buf, &size);
        nvs_close(h);
        if (err != ESP_OK) return -1;
        if (out_len) *out_len = size;
        return 0;
    }

    /* The file outgrew the buffer: read the whole blob to a temp buffer
     * and copy the prefix (the journal-recovery path, at most one blob). */
    uint8_t *whole = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!whole) { nvs_close(h); return -1; }
    err = nvs_get_blob(h, path, whole, &size);
    nvs_close(h);
    if (err != ESP_OK) { dp_mem_free(whole); return -1; }
    memcpy(buf, whole, buf_len);
    dp_mem_free(whole);
    if (out_len) *out_len = buf_len;
    return 0;
}

static int nvs_write_file(const char *path, const void *buf, size_t len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    err = nvs_set_blob(h, path, buf, len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static int nvs_remove(const char *path)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    err = nvs_erase_key(h, path);
    if (err == ESP_ERR_NVS_NOT_FOUND) { nvs_close(h); return -1; }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static int nvs_append(const char *path, const void *buf, size_t len)
{
    if (!buf || len == 0) return -1;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    size_t old = 0;
    err = nvs_get_blob(h, path, NULL, &old);
    if (err == ESP_ERR_NVS_NOT_FOUND) old = 0;
    else if (err != ESP_OK) { nvs_close(h); return -1; }

    size_t total = old + len;
    uint8_t *grown = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, total);
    if (!grown) { nvs_close(h); return -1; }
    if (old) {
        size_t got = old;
        if (nvs_get_blob(h, path, grown, &got) != ESP_OK || got != old) {
            dp_mem_free(grown);
            nvs_close(h);
            return -1;
        }
    }
    memcpy(grown + old, buf, len);
    err = nvs_set_blob(h, path, grown, total);
    dp_mem_free(grown);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static int nvs_rename(const char *from, const char *to)
{
    /* Size the blob first (nvs_read_file refuses a buffer smaller than the
     * value, so it cannot be used to learn the size). */
    size_t size = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return -1;
    if (nvs_get_blob(h, from, NULL, &size) != ESP_OK || size == 0) {
        nvs_close(h);
        return -1;
    }
    nvs_close(h);

    uint8_t *tmp = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!tmp) return -1;
    if (nvs_read_file(from, tmp, size, &size) != 0) {
        dp_mem_free(tmp);
        return -1;
    }
    int rc = nvs_write_file(to, tmp, size);
    dp_mem_free(tmp);
    if (rc != 0) return -1;
    return nvs_remove(from);
}

static int nvs_size(const char *path, size_t *out_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        if (out_len) *out_len = 0;
        return -1;
    }
    size_t size = 0;
    esp_err_t err = nvs_get_blob(h, path, NULL, &size);
    nvs_close(h);
    if (err != ESP_OK) {
        if (out_len) *out_len = 0;
        return -1;
    }
    if (out_len) *out_len = size;
    return 0;
}

/* Positional I/O over a blob store: read-modify-write through a temp
 * buffer. The page cache never touches the SYSTEM tier (its tiers are
 * FLASH and SD); this exists so the hal_storage contract holds for every
 * part, bounded by NVS's value limit. */
static int nvs_read_at(const char *path, uint64_t offset, void *buf,
                       size_t len, size_t *out_len)
{
    if (!s_nvs_up) return -1;
    if (!buf && len != 0) return -1;

    size_t size = 0;
    if (nvs_size(path, &size) != 0) return -1;
    if (offset >= size) {
        if (out_len) *out_len = 0;   /* past EOF: short read is success */
        return 0;
    }
    uint64_t avail = size - offset;
    if (avail > len) avail = len;

    uint8_t *tmp = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!tmp) return -1;
    size_t got = size;
    nvs_handle_t h;
    int rc = -1;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, path, tmp, &got) == ESP_OK && got == size) {
            memcpy(buf, tmp + offset, (size_t)avail);
            rc = 0;
        }
        nvs_close(h);
    }
    dp_mem_free(tmp);
    if (rc != 0) return -1;
    if (out_len) *out_len = (size_t)avail;
    return 0;
}

static int nvs_write_at(const char *path, uint64_t offset, const void *buf,
                        size_t len)
{
    if (!s_nvs_up) return -1;
    if (!buf && len != 0) return -1;

    size_t size = 0;
    (void)nvs_size(path, &size);   /* 0 when the file is absent */
    uint64_t needed = offset + (uint64_t)len;
    if (needed > size) size = (size_t)needed;
    if (size == 0) return -1;

    uint8_t *tmp = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!tmp) return -1;
    memset(tmp, 0, size);          /* the gap zero-fill, in one pass */

    int rc = -1;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        size_t have = size;
        esp_err_t g = nvs_get_blob(h, path, tmp, &have);
        if (g == ESP_OK || g == ESP_ERR_NVS_NOT_FOUND) {
            /* The old blob (if any) now sits in tmp's first `have` bytes;
             * the rest is the zero gap. Splice the window in and replace. */
            memcpy(tmp + offset, buf, len);
            esp_err_t e = nvs_set_blob(h, path, tmp, size);
            if (e == ESP_OK) e = nvs_commit(h);
            rc = (e == ESP_OK) ? 0 : -1;
        }
        nvs_close(h);
    }
    dp_mem_free(tmp);
    return rc;
}

static int nvs_info(uint64_t *free_bytes, uint64_t *total_bytes)
{
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (!p) return -1;
    if (total_bytes) *total_bytes = p->size;
    if (free_bytes) *free_bytes = 0;   /* NVS has no free-bytes figure */
    return 0;
}

/* Largest blob NVS can replace atomically, per nvs.h: a value is capped at
 * min(508000, 97.6% of the partition - 4000), and a whole-file replace needs
 * the old and the new value at once — the honest figure is half the value
 * cap (the old backend's arithmetic, kept for the settings store). */
static int nvs_capacity(uint64_t *max_file_bytes)
{
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (!p) return -1;

    size_t value_max = p->size / 1000 * 976;   /* 97.6%, rounded down */
    value_max = value_max > 4000 ? value_max - 4000 : 0;
    if (value_max > 508000) value_max = 508000;

    if (max_file_bytes) *max_file_bytes = value_max / 2;
    return 0;
}

/* ------------------------------------------------------------------ */
/* the hal_storage_* surface: dispatch by part                         */
/* ------------------------------------------------------------------ */

int hal_storage_read_file(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_read_file(path, buf, buf_len, out_len);
    return fs_read_file(part, path, buf, buf_len, out_len);
}

int hal_storage_read_head(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_read_head(path, buf, buf_len, out_len);
    return fs_read_head(part, path, buf, buf_len, out_len);
}

int hal_storage_write_file(hal_storage_part_t part, const char *path,
                           const void *buf, size_t len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_write_file(path, buf, len);
    return fs_write_file(part, path, buf, len);
}

int hal_storage_write_file_atomic(hal_storage_part_t part, const char *path,
                                  const void *buf, size_t len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_write_file(path, buf, len);   /* NVS commits per blob */
    return fs_write_file_atomic(part, path, buf, len);
}

int hal_storage_remove(hal_storage_part_t part, const char *path)
{
    if (part == HAL_STORAGE_SYSTEM) return nvs_remove(path);
    return fs_remove(part, path);
}

int hal_storage_append(hal_storage_part_t part, const char *path,
                       const void *buf, size_t len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_append(path, buf, len);
    return fs_append(part, path, buf, len);
}

int hal_storage_rename(hal_storage_part_t part, const char *from,
                       const char *to)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_rename(from, to);
    return fs_rename(part, from, to);
}

int hal_storage_size(hal_storage_part_t part, const char *path,
                     size_t *out_len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_size(path, out_len);
    return fs_size(part, path, out_len);
}

int hal_storage_info(hal_storage_part_t part, uint64_t *free_bytes,
                     uint64_t *total_bytes)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_info(free_bytes, total_bytes);
    return fs_info(part, free_bytes, total_bytes);
}

int hal_storage_capacity(hal_storage_part_t part, uint64_t *max_file_bytes)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_capacity(max_file_bytes);
    return fs_capacity(part, max_file_bytes);
}

int hal_storage_read_at(hal_storage_part_t part, const char *path,
                        uint64_t offset, void *buf, size_t len,
                        size_t *out_len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_read_at(path, offset, buf, len, out_len);
    if (part == HAL_STORAGE_SD)
        return dp_sd_read_at(path, offset, buf, len, out_len);
    return fs_read_at(part, path, offset, buf, len, out_len);
}

int hal_storage_write_at(hal_storage_part_t part, const char *path,
                         uint64_t offset, const void *buf, size_t len)
{
    if (part == HAL_STORAGE_SYSTEM)
        return nvs_write_at(path, offset, buf, len);
    if (part == HAL_STORAGE_SD)
        return dp_sd_write_at(path, offset, buf, len);
    return fs_write_at(part, path, offset, buf, len);
}