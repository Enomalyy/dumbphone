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
 *     short read as corrupt data; hal_storage_read_head() is the "give me what
 *     fits" call the journal needs (#41 B7);
 *   - NVS reports no free-bytes figure, so hal_storage_info reports the
 *     partition size as total and 0 as free: callers must not gate a write on
 *     it. The real per-value limit is nvs.h's: 508000 bytes or 97.6% of the
 *     partition minus 4000, whichever is lower — 60 KB on this table's 64 KB
 *     NVS. hal_storage_capacity() halves it (a replace needs two copies) and
 *     that is still a size the journal cannot live with: see below.
 *
 * This backend is a settings store, not a filesystem (#41 B7). model/store.c
 * keeps a 512 KB append-only journal and rewrites it wholesale on compaction,
 * so it asks hal_storage_capacity() first and refuses a backend that cannot
 * hold it — the S3 image therefore runs without an offline cache until the
 * 5.3 MB `littlefs` partition gets a real filesystem backend. Writing the
 * journal here instead cost O(N) per message (read-grow-rewrite, one page pair
 * per append) and failed with ESP_ERR_NVS_NOT_ENOUGH_SPACE once the blob and
 * its successor competed for the available pages — while the filesystem
 * partition sat unused.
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
#include "model/dp_mem_budget.h"   /* region-tagged storage blobs (audit B1) */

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

/* The head of a blob. NVS has no partial-blob read (nvs_get_blob wants the
 * exact length), so this reads the whole value and copies the prefix. Only
 * model/store.c calls it, and only for a journal that outgrew its cap — at
 * most one blob for the length of that recovery. */
int hal_storage_read_head(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READONLY, &h);
    if (err != ESP_OK) return -1;

    size_t size = 0;
    err = nvs_get_blob(h, key, NULL, &size);
    if (err != ESP_OK) { nvs_close(h); return -1; }

    if (size <= buf_len) {
        err = nvs_get_blob(h, key, buf, &size);
        nvs_close(h);
        if (err != ESP_OK) return -1;
        if (out_len) *out_len = size;
        return 0;
    }

    uint8_t *whole = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!whole) { nvs_close(h); return -1; }
    err = nvs_get_blob(h, key, whole, &size);
    nvs_close(h);
    if (err != ESP_OK) { dp_mem_free(whole); return -1; }
    memcpy(buf, whole, buf_len);
    dp_mem_free(whole);
    if (out_len) *out_len = buf_len;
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

/* Append: NVS has no append primitive, so this is read-grow-write. It is
 * correct but costly, and it is bounded by the nvs.h value limit — i.e. it is
 * a stopgap for a small settings blob, not the store's long-term home.
 * model/store.c's journal is the caller that needs a real filesystem (issue
 * #38 / #41 B7): its records are far past what one value can hold sanely, which
 * is why the partition table already carries a 5.3 MB `littlefs` area for the
 * real backend, and why the store refuses this backend in the meantime. */
int hal_storage_append(hal_storage_part_t part, const char *path,
                       const void *buf, size_t len)
{
    if (!buf || len == 0) return -1;
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READWRITE, &h);
    if (err != ESP_OK) return -1;

    size_t old = 0;
    err = nvs_get_blob(h, key, NULL, &old);
    if (err == ESP_ERR_NVS_NOT_FOUND) old = 0;
    else if (err != ESP_OK) { nvs_close(h); return -1; }

    size_t total = old + len;
    uint8_t *grown = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, total);
    if (!grown) { nvs_close(h); return -1; }
    if (old) {
        size_t got = old;
        if (nvs_get_blob(h, key, grown, &got) != ESP_OK || got != old) {
            dp_mem_free(grown);
            nvs_close(h);
            return -1;
        }
    }
    memcpy(grown + old, buf, len);
    err = nvs_set_blob(h, key, grown, total);
    dp_mem_free(grown);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

/* Rename: write the destination in full, then drop the source. A blob write
 * is atomic in NVS, so the destination is never torn even if power dies
 * between the two steps — the same guarantee model/store.c wants. */
int hal_storage_rename(hal_storage_part_t part, const char *from,
                       const char *to)
{
    size_t size = 0;
    if (hal_storage_size(part, from, &size) != 0 || size == 0) return -1;
    uint8_t *tmp = (uint8_t *)dp_psram_alloc(DP_MEM_SUBSYS_STORAGE, size);
    if (!tmp) return -1;
    if (hal_storage_read_file(part, from, tmp, size, &size) != 0) {
        dp_mem_free(tmp);
        return -1;
    }
    int rc = hal_storage_write_file(part, to, tmp, size);
    dp_mem_free(tmp);
    if (rc != 0) return -1;
    return hal_storage_remove(part, from);
}

int hal_storage_size(hal_storage_part_t part, const char *path, size_t *out_len)
{
    char key[NVS_NAME_MAX + 1];
    key_of(path, key);

    nvs_handle_t h;
    esp_err_t err = nvs_open(namespace_of(part), NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        if (out_len) *out_len = 0;
        return -1;
    }
    if (err != ESP_OK) { if (out_len) *out_len = 0; return -1; }

    size_t size = 0;
    err = nvs_get_blob(h, key, NULL, &size);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) { if (out_len) *out_len = 0; return -1; }
    if (err != ESP_OK) { if (out_len) *out_len = 0; return -1; }
    if (out_len) *out_len = size;
    return 0;
}

int hal_storage_info(hal_storage_part_t part, uint64_t *free_bytes, uint64_t *total_bytes)
{
    const esp_partition_t *part_nvs =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (!part_nvs) return -1;

    if (total_bytes) *total_bytes = part_nvs->size;
    if (free_bytes) *free_bytes = 0;   /* NVS has no free-bytes figure (see the header note) */
    (void)part;
    return 0;
}

/* Largest journal NVS can replace atomically, per nvs.h: a value is capped at
 * min(508000, 97.6% of the partition - 4000). A whole-file replace (the
 * journal's compaction) needs the old and the new value at once, and NVS keeps
 * erased pages as its working room, so the honest figure is half the value
 * cap. 64 KB partition -> ~30 KB, i.e. below model/store.c's minimum, which is
 * exactly the answer that keeps the journal off this backend. */
int hal_storage_capacity(hal_storage_part_t part, uint64_t *max_file_bytes)
{
    (void)part;
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (!p) return -1;

    size_t value_max = p->size / 1000 * 976;   /* 97.6%, rounded down */
    value_max = value_max > 4000 ? value_max - 4000 : 0;
    if (value_max > 508000) value_max = 508000;

    if (max_file_bytes) *max_file_bytes = value_max / 2;
    return 0;
}
