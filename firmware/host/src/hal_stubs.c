/*
 * hal_stubs.c — desktop stubs for the HAL interfaces that have no Tier-1
 * backend yet (net, storage, audio). They exist so the whole phone OS links
 * and runs on the host; the real backends land with the ESP32-S3 port.
 *
 * Storage is the one stub with real behavior: it is backed by a plain host
 * directory (./data) so app-state code can be exercised natively.
 */

#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#if !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <sys/mman.h>
#endif

#include "hal/hal_audio.h"
#include "hal/hal_flash.h"
#include "hal/hal_net.h"
#include "hal/hal_storage.h"
#include "storage_device.h"
#include "dp_sim_clock.h"
#include "dp_constraints.h"   /* generated from docs/constraints.json */

/* ---- flash (partition mapper) --------------------------------------
 * A 2-slot read-only partition mapper mirroring the device side
 * (hal/esp32s3/hal_flash_esp32.c + hal/hal_flash_maps.c): the label-keyed
 * slot table, the free-slot rule and the third-distinct-partition refusal.
 * The slot count is the MMU cap from docs/constraints.json
 * (DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS); do not re-hardcode a second copy
 * here.
 *
 * On the host the backing is an mmap()'d file image (process-lifetime, like
 * the device — no unmap); under Emscripten the backing is a malloc'd buffer
 * read from the preloaded MEMFS path (the same blob the browser build
 * preloads, /t9_dict.base and /t9_dict_he.base). */

#if defined(__EMSCRIPTEN__)
#define T9_DICT_EN_PATH "/t9_dict.base"
#define T9_DICT_HE_PATH "/t9_dict_he.base"
#else
#ifndef T9_DICT_EN_PATH
#define T9_DICT_EN_PATH "build-host/t9_dict_en.base"
#endif
#ifndef T9_DICT_HE_PATH
#define T9_DICT_HE_PATH "build-host/t9_dict_he.base"
#endif
#endif

/* The backing path of a known partition. An env override exists for one
 * purpose: golden.sh pins the rendered fixture (t9_sample.base) so the
 * committed frames stay reproducible from a clean clone — the machine's
 * own real blob (or a missing one) must never leak into the gate.
 *
 * On the host (native build only), a missing real blob falls back to the
 * small sample blob the `t9-sample` recipe builds — per language, so a
 * language toggle never strands the field: the mapper serves the fixture
 * of the CURRENT language, not a boot-time binding. golden.sh's env pin
 * wins over this fallback. Under Emscripten the path is the preloaded
 * MEMFS path and stays absent-if-not-preloaded (web/build.sh fails loudly
 * instead of shipping that). */
static const char *partition_path(const char *label)
{
    if (strcmp(label, "t9_dict") == 0) {
        const char *v = getenv("DP_DICT_EN_PATH");
        if (v && *v) {
            return v;
        }
#if !defined(__EMSCRIPTEN__)
        if (access(T9_DICT_EN_PATH, F_OK) == 0) {
            return T9_DICT_EN_PATH;
        }
        return "build-host/t9_sample.base";
#endif
        return T9_DICT_EN_PATH;
    }
    if (strcmp(label, "t9_dict_he") == 0) {
        const char *v = getenv("DP_DICT_HE_PATH");
        if (v && *v) {
            return v;
        }
#if !defined(__EMSCRIPTEN__)
        if (access(T9_DICT_HE_PATH, F_OK) == 0) {
            return T9_DICT_HE_PATH;
        }
        return "build-host/t9_sample_he.base";
#endif
        return T9_DICT_HE_PATH;
    }
    return NULL;
}

/* On the host the backing is mmap()'d (zero-copy, the device's own shape);
 * under Emscripten mmap is unavailable, so read the MEMFS file into a buffer. */
#if defined(__EMSCRIPTEN__)
static const void *partition_load(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_len = (size_t)sz;
    return buf;
}
#else
static const void *partition_load(const char *path, size_t *out_len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    void *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        return NULL;
    }
    *out_len = len;
    return p;
}
#endif

static struct {
    const char *label;
    const void *ptr;
    size_t len;
} s_slots[DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS];

const void *hal_flash_map_ro(const char *partition_label, size_t *out_len)
{
    if (!partition_label) {
        return NULL;
    }
    /* Stable re-ask: the slot table never un-maps (commit-lifetime, like the device). */
    for (unsigned i = 0; i < DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS; i++) {
        if (s_slots[i].label && strcmp(s_slots[i].label, partition_label) == 0) {
            if (out_len) {
                *out_len = s_slots[i].len;
            }
            return s_slots[i].ptr;
        }
    }
    /* Find the path for the label; unknown labels are refused immediately. */
    const char *path = partition_path(partition_label);
    if (!path) {
        return NULL;
    }
    /* Free slot, or the third distinct partition is refused. */
    unsigned slot = DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS;
    for (unsigned i = 0; i < DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS; i++) {
        if (!s_slots[i].label) {
            slot = i;
            break;
        }
    }
    if (slot >= DP_CONSTRAINT_MMU_MAX_MAPPED_PARTITIONS) {
        return NULL;
    }
    size_t len = 0;
    const void *p = partition_load(path, &len);
    if (!p) {
        return NULL;
    }
    s_slots[slot].label = partition_label;
    s_slots[slot].ptr = p;
    s_slots[slot].len = len;
    if (out_len) {
        *out_len = len;
    }
    return p;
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
/* Fault injection: the mic capture fails (and stays failed) so the compose
 * view's voice note path shows its denied state. Drives the bezel HUD's
 * DENY MIC toggle; the UI never reads it back. */
static int    s_deny_mic;

void hal_storage_test_cut_writes(int n) { s_cut_writes = n; }
void hal_storage_test_strict_read(int on) { s_strict_read = on ? 1 : 0; }
void hal_storage_test_set_capacity(size_t bytes) { s_capacity = bytes; }
void hal_audio_test_deny_mic(int on) { s_deny_mic = on ? 1 : 0; }
int hal_audio_test_deny_mic_active(void) { return s_deny_mic; }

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
    const char *configured = storage_device_root();
    /* DP_DATA_DIR overrides the configured root (the golden gate gives
     * each process its own directory via this env var). */
    return (env && *env) ? env : (configured && *configured ? configured : STORAGE_ROOT);
}

static const char *part_dir(hal_storage_part_t part)
{
    static char path[512];
    snprintf(path, sizeof path, "%s/%s", storage_root(),
             part == HAL_STORAGE_SYSTEM  ? "system" :
             part == HAL_STORAGE_SD      ? "sd" : "user");
    return path;
}

int hal_storage_init(void)
{
    storage_device_ensure_dirs();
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

/* The device tier a partition belongs to. An ejected SD is absent: every
 * writer refuses and every reader reports a failure the device itself
 * returns, so a renderer can never show stale numbers as if the card were
 * still there. */
static bool tier_is_sd(hal_storage_part_t part)
{
    return part == HAL_STORAGE_SD;
}

int hal_storage_read_file(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    if (tier_is_sd(part) && !storage_device_sd_present()) {
        return -1;   /* ejected: reads report absence */
    }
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
    dp_sim_clock_charge_io(tier_is_sd(part) ? DP_TIER_SD : DP_TIER_FLASH, false, n, dp_sim_clock_ui_thread_active());
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

int hal_storage_read_head(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    if (tier_is_sd(part) && !storage_device_sd_present()) {
        return -1;   /* ejected: reads report absence */
    }
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    FILE *f = fopen(fp, "rb");
    if (!f) {
        return -1;
    }
    size_t n = fread(buf, 1, buf_len, f);
    fclose(f);
    dp_sim_clock_charge_io(tier_is_sd(part) ? DP_TIER_SD : DP_TIER_FLASH, false, n, dp_sim_clock_ui_thread_active());
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

int hal_storage_capacity(hal_storage_part_t part, uint64_t *max_file_bytes)
{
    bool is_sd = tier_is_sd(part);
    /* An ejected SD is absent, not empty: nothing can be held. */
    if (is_sd && !storage_device_sd_present()) {
        if (max_file_bytes) *max_file_bytes = 0;
        return -1;
    }
    /* The test seam wins when set; otherwise the device model's real half-budget:
     * half of what is free RIGHT NOW — sibling files included — because a
     * same-size replacement temp must be written beside the live file and
     * whatever is already there. half of the device cap (the old guess)
     * claimed room the volume did not have once real files were on it, so a
     * compaction past 50% ENOSPC'd and wedged the journal. */
    if (max_file_bytes) {
        if (s_capacity) {
            *max_file_bytes = s_capacity;
        } else {
            uint64_t free_bytes = storage_device_free(is_sd ? 1 : 0);
            *max_file_bytes = free_bytes / 2;
        }
    }
    return 0;
}

int hal_storage_write_file(hal_storage_part_t part, const char *path,
                           const void *buf, size_t len)
{
    bool is_sd = tier_is_sd(part);
    /* An ejected card refuses writes with the device's own answer. */
    if (is_sd && !storage_device_sd_present()) {
        return -1;
    }
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    /* An in-place rewrite replaces the file's own bytes: they must not be
     * counted against the write (a same-size replace always fits). */
    size_t existing = 0;
    struct stat st;
    if (stat(fp, &st) == 0) {
        existing = (size_t)st.st_size;
    }
    storage_device_tick_write(is_sd, len);
    uint64_t used = is_sd ? storage_device_sd_used()
                         : storage_device_flash_used();
    if (used > existing) {
        used -= existing;
    }
    if (storage_device_check_write(is_sd, used, len) != 0) {
        return -1;   /* ENOSPC on the (capped) device */
    }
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
    if (tier_is_sd(part) && !storage_device_sd_present()) {
        return -1;   /* ejected: reads/writes report absence */
    }
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    return remove(fp) == 0 ? 0 : -1;
}

int hal_storage_append(hal_storage_part_t part, const char *path,
                       const void *buf, size_t len)
{
    bool is_sd = tier_is_sd(part);
    /* An ejected card refuses appends with the device's own answer. */
    if (is_sd && !storage_device_sd_present()) {
        return -1;
    }
    char fp[512];
    full_path(part, path, fp, sizeof fp);
    storage_device_tick_write(is_sd, len);
    uint64_t used = is_sd ? storage_device_sd_used()
                         : storage_device_flash_used();
    if (storage_device_check_write(is_sd, used, len) != 0) {
        return -1;   /* ENOSPC */
    }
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
    if (tier_is_sd(part) && !storage_device_sd_present()) {
        return -1;   /* ejected: rename cannot land on a gone card */
    }
    char a[512], b[512];
    full_path(part, from, a, sizeof a);
    full_path(part, to, b, sizeof b);
    return rename(a, b) == 0 ? 0 : -1;
}

int hal_storage_size(hal_storage_part_t part, const char *path, size_t *out_len)
{
    if (tier_is_sd(part) && !storage_device_sd_present()) {
        if (out_len) *out_len = 0;
        return -1;   /* ejected: the card is absent, nothing to measure */
    }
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

int hal_storage_info(hal_storage_part_t part, uint64_t *free_bytes, uint64_t *total_bytes)
{
    bool is_sd = tier_is_sd(part);
    /* An ejected card is gone, not empty: zero figures and a failure. */
    if (is_sd && !storage_device_sd_present()) {
        if (free_bytes)  *free_bytes = 0;
        if (total_bytes) *total_bytes = 0;
        return -1;
    }
    if (free_bytes)  *free_bytes = storage_device_free(is_sd ? 1 : 0);
    if (total_bytes) *total_bytes = storage_device_total(is_sd ? 1 : 0);
    return 0;
}

/* ---- audio (silent stub) ------------------------------------------ */

int hal_audio_init(void) { return 0; }

int hal_audio_write(const void *pcm, size_t len_bytes)
{
    (void)pcm;
    return (int)len_bytes;   /* swallow silently: ringer is a no-op here */
}

int hal_audio_set_volume(uint8_t percent) { (void)percent; return 0; }

int hal_audio_capture_start(hal_audio_cfg_t cfg)
{
    (void)cfg;
    /* Host: no real mic exists — the backend always reports the failure.
     * The deny-mic seam marks the state the HUD toggle flips; a future
     * real backend reports the same -1 through this path. */
    (void)s_deny_mic;
    return -1;
}

int hal_audio_capture_stop(void) { return 0; }
