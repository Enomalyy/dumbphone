/*
 * hal_stubs.c — desktop stubs for the HAL interfaces that have no Tier-1
 * backend yet (net, storage, audio). They exist so the whole phone OS links
 * and runs on the host; the real backends land with the ESP32-S3 port.
 *
 * Storage is the one stub with real behavior: it is backed by a plain host
 * directory (./data) so app-state code can be exercised natively.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "hal/hal_audio.h"
#include "hal/hal_flash.h"
#include "hal/hal_net.h"
#include "hal/hal_storage.h"
#ifndef __EMSCRIPTEN__
#include "storage_device.h"
#endif

/* ---- flash (stub) --------------------------------------------------
 * There is no partition table on the host: the T9 dictionary image is a file
 * (fixtures/t9_sample.base or a build artefact) opened by the caller. */

const void *hal_flash_map_ro(const char *partition_label, size_t *out_len)
{
    (void)partition_label;
    (void)out_len;
    return NULL;
}

/* ---- net (stub) --------------------------------------------------- */

int hal_net_init(void) { return 0; }

hal_net_state_t hal_net_state(void) { return HAL_NET_DISCONNECTED; }

int hal_net_tcp_connect(const char *host, uint16_t port)
{
    (void)host; (void)port;
    return -1;   /* not wired yet */
}

int hal_net_tcp_send(int fd, const void *buf, size_t len)
{
    (void)fd; (void)buf; (void)len;
    return -1;
}

int hal_net_tcp_recv(int fd, void *buf, size_t len)
{
    (void)fd; (void)buf; (void)len;
    return -1;
}

int hal_net_tcp_close(int fd) { (void)fd; return 0; }

/* ---- storage (host directory backend) ----------------------------- */

#define STORAGE_ROOT "data"

/* ---- fault injection (host tests only, issue #41 B7) ----------------
 *
 * Three knobs the store's crash-consistency tests drive. They exist because
 * the properties under test are about a backend that fails *during* a write
 * and about backends whose read/replace semantics differ from a directory:
 *
 *  - cut_writes(n): the next n write_file/append calls behave like a brownout
 *    in the middle of the write — the file is opened (truncated, as a real
 *    in-place rewrite would be), half the bytes land, the call fails. That is
 *    the exact moment B7 says can turn the journal into a 0-byte file.
 *  - strict_read(on): read_file() returns -1 when the file is longer than the
 *    buffer, which is what the NVS backend does (nvs_get_blob needs the exact
 *    length). The plain host backend silently truncates instead, and that
 *    difference is what hid the "oversize journal is deleted" path.
 *  - capacity(bytes): what hal_storage_capacity() reports; 0 = no limit. */
static int    s_cut_writes;
static int    s_strict_read;
static size_t s_capacity;

void hal_storage_test_cut_writes(int n) { s_cut_writes = n; }
void hal_storage_test_strict_read(int on) { s_strict_read = on ? 1 : 0; }
void hal_storage_test_set_capacity(size_t bytes) { s_capacity = bytes; }

static int cut_take(void)
{
    if (s_cut_writes <= 0) {
        return 0;
    }
    s_cut_writes--;
    return 1;
}

/* The store's root directory. `DP_DATA_DIR` overrides it so several renders can
 * run at once (the golden gate's worker pool): each process gets a private,
 * empty store, exactly the state `rm -rf data/user` used to give a scene, and
 * no two scenes share a directory. Unset — the normal run — it is ./data. */
static const char *storage_root(void)
{
    const char *env = getenv("DP_DATA_DIR");
#ifndef __EMSCRIPTEN__
    const char *configured = storage_device_root();
    /* DP_DATA_DIR overrides the configured root (the golden gate gives
     * each process its own directory via this env var). */
    return (env && *env) ? env : (configured && *configured ? configured : STORAGE_ROOT);
#else
    return (env && *env) ? env : STORAGE_ROOT;
#endif
}

static const char *part_dir(hal_storage_part_t part)
{
    static char path[512];
    snprintf(path, sizeof path, "%s/%s", storage_root(),
             part == HAL_STORAGE_SYSTEM ? "system" : "user");
    return path;
}

int hal_storage_init(void)
{
#ifndef __EMSCRIPTEN__
    storage_device_ensure_dirs();
#endif
    char path[512];
    const char *root = storage_root();
    snprintf(path, sizeof path, "%s/system", root);
    mkdir(root, 0755);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/user", root);
    mkdir(path, 0755);
    return 0;
}

static void full_path(hal_storage_part_t part, const char *path, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", part_dir(part), path);
}

int hal_storage_read_file(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    FILE *f = fopen(fp, "rb");
    if (!f) {
        return -1;
    }
    if (s_strict_read) {
        struct stat st;
        if (stat(fp, &st) == 0 && (size_t)st.st_size > buf_len) {
            fclose(f);
            return -1;       /* the NVS backend's answer for a short buffer */
        }
    }
    size_t n = fread(buf, 1, buf_len, f);
    fclose(f);
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

int hal_storage_read_head(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    FILE *f = fopen(fp, "rb");
    if (!f) {
        return -1;
    }
    size_t n = fread(buf, 1, buf_len, f);
    fclose(f);
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

int hal_storage_capacity(hal_storage_part_t part, size_t *max_file_bytes)
{
#ifndef __EMSCRIPTEN__
    (void)part;
    uint64_t device_cap = storage_device_total(false);   /* flash; the SD device is not reachable via hal_storage */
#endif
    /* The test seam wins when set; otherwise the device model's cap — so a
     * capped volume reports what it can hold, and the store refuses cleanly
     * instead of discovering the ENOSPC at write time. */
    if (max_file_bytes) {
        *max_file_bytes = s_capacity ? s_capacity
#ifndef __EMSCRIPTEN__
                         : device_cap / 2;   /* replaceable: a same-size temp must fit beside the live file */
#else
                         : 0;
#endif
    }
    return 0;
}

int hal_storage_write_file(hal_storage_part_t part, const char *path,
                           const void *buf, size_t len)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
#ifndef __EMSCRIPTEN__
    /* An in-place rewrite replaces the file's own bytes: they must not be
     * counted against the write (a same-size replace always fits). */
    size_t existing = 0;
    struct stat st;
    if (stat(fp, &st) == 0) {
        existing = (size_t)st.st_size;
    }
    storage_device_tick_write(false, len);
    uint64_t used = storage_device_flash_used();
    if (used > existing) {
        used -= existing;
    }
    if (storage_device_check_write(false, used, len) != 0) {
        return -1;   /* ENOSPC on the (capped) flash device */
    }
#endif
    FILE *f = fopen(fp, "wb");
    if (!f) {
        return -1;
    }
    if (cut_take()) {
        fwrite(buf, 1, len / 2, f);   /* the brownout: truncate, write half */
        fclose(f);
        return -1;
    }
    size_t n = fwrite(buf, 1, len, f);
    fclose(f);
    return n == len ? 0 : -1;
}

int hal_storage_remove(hal_storage_part_t part, const char *path)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    return remove(fp) == 0 ? 0 : -1;
}

int hal_storage_append(hal_storage_part_t part, const char *path,
                       const void *buf, size_t len)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
#ifndef __EMSCRIPTEN__
    storage_device_tick_write(false, len);
    if (storage_device_check_write(false, storage_device_flash_used(), len) != 0) {
        return -1;   /* ENOSPC */
    }
#endif
    FILE *f = fopen(fp, "ab");
    if (!f) {
        return -1;
    }
    if (cut_take()) {
        fwrite(buf, 1, len / 2, f);   /* torn tail: the reader drops it */
        fclose(f);
        return -1;
    }
    size_t n = fwrite(buf, 1, len, f);
    int cerr = fclose(f);   /* one close only: a failed close must not be closed twice */
    return (n == len && cerr == 0) ? 0 : -1;
}

int hal_storage_rename(hal_storage_part_t part, const char *from,
                       const char *to)
{
    char a[512], b[512];
    full_path(part, from, a, sizeof a);
    full_path(part, to, b, sizeof b);
    return rename(a, b) == 0 ? 0 : -1;
}

int hal_storage_size(hal_storage_part_t part, const char *path, size_t *out_len)
{
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    struct stat st;
    if (stat(fp, &st) != 0) {
        if (out_len) *out_len = 0;
        return -1;
    }
    if (out_len) *out_len = (size_t)st.st_size;
    return 0;
}

int hal_storage_info(hal_storage_part_t part, size_t *free_bytes, size_t *total_bytes)
{
    (void)part;
#ifndef __EMSCRIPTEN__
    if (free_bytes)  *free_bytes = (size_t)storage_device_free(0);
    if (total_bytes) *total_bytes = (size_t)storage_device_total(0);
    return 0;
#else
    if (free_bytes)  *free_bytes = 0;
    if (total_bytes) *total_bytes = 0;
    return -1;   /* unknown on the wasm backend */
#endif
}

/* ---- audio (silent stub) ------------------------------------------ */

int hal_audio_init(void) { return 0; }

int hal_audio_write(const void *pcm, size_t len_bytes)
{
    (void)pcm;
    return (int)len_bytes;   /* swallow silently: ringer is a no-op here */
}

int hal_audio_set_volume(uint8_t percent) { (void)percent; return 0; }

int hal_audio_capture_start(hal_audio_cfg_t cfg) { (void)cfg; return -1; }

int hal_audio_capture_stop(void) { return 0; }
