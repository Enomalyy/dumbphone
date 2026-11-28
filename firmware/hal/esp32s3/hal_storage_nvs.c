/*
 * hal_storage_nvs.c — the S3 settings store (hal/hal_storage.h).
 *
 * Decision (issue #17): NVS, not a filesystem partition. The model layer's
 * persistence is a handful of small files, the settings blob being under 768
 * bytes, and NVS is the store IDF already manages: power-fail safe, no partition
 * work, no FAT. A file API over a key-value store is a mapping, so the mapping
 * rules are written down here:
 *
 *   - partition  -> namespace: HAL_STORAGE_SYSTEM -> "system", HAL_STORAGE_USER -> "user";
 *   - path       -> key: NVS only accepts [A-Za-z0-9_] up to 15 characters, so
 *                   anything else becomes '_' and the path is truncated. Two
 *                   paths that collapse to the same key are the same file here —
 *                   the model layer's names ("settings.json", "chats.json") do
 *                   not collide;
 *   - one file = one blob. A read into a buffer smaller than the stored blob
 *     returns -1 rather than truncating, because model/settings.c treats a
 *     short read as corrupt data;
 *   - NVS reports no free-bytes figure, so hal_storage_info reports the
 *     partition size as total and 0 as free: callers must not gate a write on
 *     it. The real limit is NVS's 4000-byte blob, well above any file here.
 *
 * The host build keeps its own backend (host/src/hal_storage_file.c); nothing
 * in model/ knows which one it is talking to.
 */

#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "hal/hal_storage.h"

static const char *TAG = "dp-storage";

#define NVS_NAME_MAX 15

static const char *namespace_of(hal_storage_part_t part)
{
    return part == HAL_STORAGE_USER ? "user" : "system";
}

/* path -> NVS key, in place. NVS keys are [A-Za-z0-9_], max 15 chars. */
static void key_of(const char *path, char *out)
{
    size_t i = 0;
    for (; path[i] && i < NVS_NAME_MAX; i++) {
        char c = path[i];
        out[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_') ? c : '_';
    }
    out[i] = '\0';
}

int hal_storage_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs needs erasing, doing it");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err == ESP_OK ? 0 : -1;
}

int hal_storage_read_file(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return -1;          /* no such file */
    if (err != ESP_OK) return -1;

    size_t size = 0;
    err = nvs_get_blob(h, key, NULL, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) { nvs_close(h); return -1; }
    if (err != ESP_OK) { nvs_close(h); return -1; }

    if (size > buf_len) {           /* would truncate -> report failure, as the host backend does */
        nvs_close(h);
        return -1;
    }
    err = nvs_get_blob(h, key, buf, &size);
    nvs_close(h);
    if (err != ESP_OK) return -1;

    if (out_len) *out_len = size;
    return 0;
}

int hal_storage_write_file(hal_storage_part_t part, const char *path,
                           const void *buf, size_t len)
{
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    err = nvs_set_blob(h, key, buf, len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

int hal_storage_remove(hal_storage_part_t part, const char *path)
{
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) { nvs_close(h); return -1; }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

int hal_storage_info(hal_storage_part_t part, size_t *free_bytes, size_t *total_bytes)
{
    const esp_partition_t *part_nvs =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (!part_nvs) return -1;

    if (total_bytes) *total_bytes = part_nvs->size;
    if (free_bytes) *free_bytes = 0;   /* NVS has no free-bytes figure (see the header note) */
    (void)part;
    return 0;
}
