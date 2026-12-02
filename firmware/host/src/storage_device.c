/*
 * storage_device.c — virtual flash + SD device model (issue #50).
 *
 * The host simulator's storage is a plain directory tree today, which means
 * a full flash is untestable: no ENOSPC, no latency, no ejection, and no
 * wear counters. This module is the device model behind hal_storage_*:
 *
 *  - capacities per volume (flash = the user partition, 16 MB default from
 *    the #35 partition table; SD = 32 GB sparse file default, overridable),
 *  - a costed virtual I/O latency clock (dp_sim_clock) so flash/SD reads and
 *    writes are charged deterministically instead of hiding behind a flat
 *    per-write usleep,
 *  - SD presence, runtime-toggleable (eject/insert),
 *  - wear counts + free space, readable for the diagnostics page.
 *
 * Writes land in per-volume directories (user/, sd/) instead of real
 * partitions — the interface is what is modelled, not the on-disk format.
 */

#include "storage_device.h"
#include "dp_sim_clock.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>

static uint64_t s_flash_cap = 16ULL * 1024 * 1024;   /* 16 MB default */
static uint64_t s_sd_cap = 32ULL * 1024 * 1024 * 1024ULL;  /* 32 GB default */
static int      s_sd_present = 1;
static uint64_t s_total_writes = 0;
static uint64_t s_over_cap_writes = 0;
static char     s_dir[512] = "data";
static bool     s_inited = false;

void storage_device_set_config(uint64_t flash_bytes, uint64_t sd_bytes,
                               int sd_present, uint32_t write_latency_ms,
                               const char *dir)
{
    /* 0 means "default": the desktop leaves the defaults in place. */
    if (flash_bytes > 0) s_flash_cap = flash_bytes;
    else s_flash_cap = 16ULL * 1024 * 1024;
    if (sd_bytes > 0) s_sd_cap = sd_bytes;
    else s_sd_cap = 32ULL * 1024 * 1024 * 1024ULL;
    s_sd_present = sd_present ? 1 : 0;
    (void)write_latency_ms;   /* retired: dp_sim_clock replaces the usleep knob */
    /* A NULL/empty dir restores the default root (tests use it to undo their
     * own directory so later tests see the stock device). */
    if (dir && *dir) {
        snprintf(s_dir, sizeof s_dir, "%s", dir);
    } else {
        snprintf(s_dir, sizeof s_dir, "data");
    }
    s_inited = true;
}

void storage_device_init(void)
{
    /* flash + SD volumes live under the directory (data/); the golden gate
     * gives each process its own via DP_DATA_DIR. */
    if (!s_inited) {
        storage_device_set_config(0, 0, 1, 2, NULL);
    }
}

/* DP_DATA_DIR overrides the configured root so the golden gate gives each
 * render its own isolated directory (hal_stubs.c uses the same rule). */
static const char *effective_root(void)
{
    const char *env = getenv("DP_DATA_DIR");
    if (env && *env) {
        return env;
    }
    return s_dir;
}

const char *storage_device_root(void) { return effective_root(); }

static void volume_dir(const char *vol, char *out, size_t out_len)
{
    snprintf(out, out_len, "%s/%s", effective_root(), vol);
}

void storage_device_ensure_dirs(void)
{
    char p[512];
    snprintf(p, sizeof p, "%s", effective_root());
    mkdir(p, 0755);
    volume_dir("system", p, sizeof p);
    mkdir(p, 0755);
    volume_dir("user", p, sizeof p);
    mkdir(p, 0755);
    volume_dir("sd", p, sizeof p);
    mkdir(p, 0755);
}

static uint64_t dir_bytes_recursive(const char *dir)
{
    uint64_t total = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            total += dir_bytes_recursive(full);
        } else {
            total += (uint64_t)st.st_size;
        }
    }
    closedir(d);
    return total;
}

uint64_t storage_device_flash_used(void)
{
    char p[512];
    volume_dir("user", p, sizeof p);
    return dir_bytes_recursive(p);
}

uint64_t storage_device_sd_used(void)
{
    /* An ejected card reports nothing: reads must not pretend the volume
     * is still there. */
    if (!s_sd_present) return 0;
    char p[512];
    volume_dir("sd", p, sizeof p);
    return dir_bytes_recursive(p);
}

uint64_t storage_device_free(int is_sd)
{
    if (is_sd) {
        if (!s_sd_present) return 0;
        uint64_t used = storage_device_sd_used();
        return used >= s_sd_cap ? 0 : s_sd_cap - used;
    }
    uint64_t used = storage_device_flash_used();
    return used >= s_flash_cap ? 0 : s_flash_cap - used;
}

uint64_t storage_device_total(int is_sd)
{
    return is_sd ? s_sd_cap : s_flash_cap;
}

bool storage_device_sd_present(void) { return s_sd_present != 0; }
void storage_device_sd_eject(void) { s_sd_present = 0; }
void storage_device_sd_insert(void) { s_sd_present = 1; }

uint64_t storage_device_wear_writes(void) { return s_total_writes; }
uint64_t storage_device_over_cap_events(void) { return s_over_cap_writes; }

/* Latency + wear. Call BEFORE the actual write; a slow device must not be
 * hidden by a fast path. */
void storage_device_tick_write(bool is_sd, size_t len)
{
    /* Charge the virtual clock instead of sleeping: the frame stall is
     * modelled per tier, not hidden behind a flat usleep. */
    dp_sim_clock_charge_io(is_sd ? DP_TIER_SD : DP_TIER_FLASH, true, len,
                           dp_sim_clock_ui_thread_active());
    s_total_writes++;
    if (is_sd && !s_sd_present) {
        s_over_cap_writes++;   /* an ejected card is the worst write */
    }
}

/* ENOSPC gate. `used` is the current partition usage; `len` is the bytes the
 * write would add (or the file size it would replace for a rewrite). */
int storage_device_check_write(bool is_sd, uint64_t used, size_t len)
{
    if (is_sd && !s_sd_present) {
        s_over_cap_writes++;
        return -1;
    }
    uint64_t cap = is_sd ? s_sd_cap : s_flash_cap;
    if (used + (uint64_t)len > cap) {
        s_over_cap_writes++;
        return -1;
    }
    return 0;
}

void storage_device_reset_stats(void)
{
    s_total_writes = 0;
    s_over_cap_writes = 0;
}
