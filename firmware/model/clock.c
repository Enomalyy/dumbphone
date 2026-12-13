/*
 * clock.c — the phone's time: UTC epoch, timezone choice, local formatting.
 * See clock.h for the contract; theTZ strings live in one table below and
 * are proven by tools/tz_verify.py.
 *
 * Persistence is the settings file pattern (model/settings.c): one small
 * versioned key=value text file ("clock") in the user partition through
 * hal_storage. The timezone index and the last-known epoch share it.
 */
#include "model/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "hal/hal_storage.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
/* Two threads reach persist(): the UI task (the TZ row's debounced flush) and
 * the clock task (the periodic epoch persist). One mutex serialises the file
 * write; the read path takes no lock (see clock.h's threading note). Created
 * in model_clock_init(), before any task exists. */
static SemaphoreHandle_t g_persist_lock;
#define CLOCK_LOCK()   do { if (g_persist_lock) xSemaphoreTake(g_persist_lock, portMAX_DELAY); } while (0)
#define CLOCK_UNLOCK() do { if (g_persist_lock) xSemaphoreGive(g_persist_lock); } while (0)
#else
#define CLOCK_LOCK()   ((void)0)
#define CLOCK_UNLOCK() ((void)0)
#endif

#ifdef ESP_PLATFORM
#include "esp_log.h"
#define CLOCK_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define CLOCK_LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
static const char *TAG = "dp-clock";
#else
#define CLOCK_LOGI(...) ((void)0)
#define CLOCK_LOGW(...) ((void)0)
#endif

/* ------------------------------------------------------------------ */
/* The region table — verified by tools/tz_verify.py against the host  */
/* tzdata (2026-2027 hourly + transition boundaries). Append only.     */
/* ------------------------------------------------------------------ */

const model_clock_tz_t MODEL_CLOCK_TZ_REGIONS[MODEL_CLOCK_TZ_COUNT] = {
    /* name           POSIX TZ (verified) */
    { "Jerusalem", "IST-2IDT,M3.5.5,M10.5.0/2" },   /* Asia/Jerusalem — default */
    { "London",    "GMT0BST,M3.5.0/1,M10.5.0" },    /* Europe/London   */
    { "Berlin",    "CET-1CEST,M3.5.0,M10.5.0/3" },  /* Europe/Berlin   */
    { "New York",  "EST5EDT,M3.2.0,M11.1.0" },      /* America/New_York */
    { "UTC",       "UTC0" },                        /* UTC             */
};

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

#define CLOCK_FILE "clock"
#define CLOCK_VER  "1"

static uint32_t g_epoch;
static bool     g_synced;        /* a network sync set it (vs a boot seed)   */
static bool     g_has_epoch;     /* any epoch at all (synced or seeded)      */

static int      g_tz = MODEL_CLOCK_TZ_DEFAULT;
static bool     g_tz_dirty;
static uint32_t g_tz_last_ms;    /* last stroke's tick (debounce window)     */

static bool     g_epoch_dirty;   /* a newer epoch awaits its persist         */
static uint32_t g_epoch_persist_ms; /* last epoch persist's tick             */

/* Apply the table entry's POSIX string to the C library: every localtime
 * below (and the shell's strftime path) follows this call. */
static void apply_tz(void)
{
    setenv("TZ", MODEL_CLOCK_TZ_REGIONS[g_tz].posix, 1);
    tzset();
}

/* ------------------------------------------------------------------ */
/* Persistence                                                         */
/* ------------------------------------------------------------------ */

static int persist(void)
{
    CLOCK_LOCK();
    char buf[128];
    size_t off = 0;
   #define app(...) do { off += (size_t)snprintf(buf + off, sizeof buf - off, __VA_ARGS__); } while (0)
    app("%s\n", CLOCK_VER);
    app("tz=%d\n", g_tz);
    if (g_has_epoch) {
        app("epoch=%u\n", (unsigned)g_epoch);
    }
    int rc = hal_storage_write_file(HAL_STORAGE_USER, CLOCK_FILE, buf, off);
    CLOCK_UNLOCK();
    #undef app
    if (rc == 0) {
        g_tz_dirty = false;
        g_epoch_dirty = false;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void model_clock_init(void)
{
#ifdef ESP_PLATFORM
    if (!g_persist_lock) {
        g_persist_lock = xSemaphoreCreateMutex();
    }
#endif
    g_synced = g_has_epoch = false;
    g_tz = MODEL_CLOCK_TZ_DEFAULT;
    g_tz_dirty = false;
    g_epoch_dirty = false;
    g_epoch = 0;

    char buf[128];
    size_t len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, CLOCK_FILE, buf, sizeof buf,
                              &len) == 0 && len < sizeof buf) {
        buf[len] = '\0';
        char *line = strtok(buf, "\n");
        int ver_ok = 0;
        while (line) {
            if (!ver_ok) {
                ver_ok = (strcmp(line, CLOCK_VER) == 0);
                line = strtok(NULL, "\n");
                continue;
            }
            char *eq = strchr(line, '=');
            if (!eq) { line = strtok(NULL, "\n"); continue; }
            *eq = '\0';
            if (strcmp(line, "tz") == 0) {
                int v = atoi(eq + 1);
                if (v >= 0 && v < MODEL_CLOCK_TZ_COUNT) {
                    g_tz = v;
                }
            } else if (strcmp(line, "epoch") == 0) {
                unsigned long v = strtoul(eq + 1, NULL, 10);
                if (v >= MODEL_CLOCK_MIN_EPOCH && v <= 0xFFFFFFFFul) {
                    g_epoch = (uint32_t)v;
                    g_has_epoch = true;   /* seeded, NOT synced */
                }
            }
            line = strtok(NULL, "\n");
        }
        if (!ver_ok) {
            /* A corrupt file voids the epoch too: the sentinel stands until
             * the first sync rather than a date nobody can vouch for. The
             * TZ falls back to the factory default. */
            g_epoch = 0;
            g_has_epoch = false;
            g_tz = MODEL_CLOCK_TZ_DEFAULT;
        }
    }

#ifndef ESP_PLATFORM
    /* The simulator trusts its own wall clock: no persisted epoch means the
     * host's time IS the time, marked synced. A persisted epoch still wins
     * (it is newer information than "the test run before this one"). */
    if (!g_has_epoch) {
        time_t now = time(NULL);
        if (now >= (time_t)MODEL_CLOCK_MIN_EPOCH) {
            g_epoch = (uint32_t)now;
            g_has_epoch = true;
            g_synced = true;
        }
    }
#endif

    apply_tz();

    if (g_has_epoch) {
        CLOCK_LOGI("init: TZ=%s (%s), epoch seeded from persist: %u %s",
                   MODEL_CLOCK_TZ_REGIONS[g_tz].name,
                   MODEL_CLOCK_TZ_REGIONS[g_tz].posix,
                   (unsigned)g_epoch, g_synced ? "(synced)" : "(unsynced)");
    } else {
        CLOCK_LOGI("init: TZ=%s (%s), no epoch — sentinel until first sync",
                   MODEL_CLOCK_TZ_REGIONS[g_tz].name,
                   MODEL_CLOCK_TZ_REGIONS[g_tz].posix);
    }
}

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

bool model_clock_synced(void)    { return g_synced; }
bool model_clock_has_epoch(void) { return g_has_epoch; }
uint32_t model_clock_epoch(void) { return g_epoch; }

bool model_clock_set_epoch(uint32_t epoch)
{
    if (epoch < MODEL_CLOCK_MIN_EPOCH) {
        CLOCK_LOGW("set_epoch: %u rejected (below %u)", (unsigned)epoch,
                   (unsigned)MODEL_CLOCK_MIN_EPOCH);
        return false;
    }
    g_epoch = epoch;
    g_has_epoch = true;
    g_synced = true;
    g_epoch_dirty = true;

    /* The rest of the image (message timestamps, the relay) reads the system
     * clock, so hand it the same instant. settimeofday takes UTC — and only
     * the device needs it: the simulator and the wasm build own their clock
     * (and a test that shifted the host's wall clock would poison every
     * later time(NULL) check). */
#ifdef ESP_PLATFORM
    struct timeval tv;
    tv.tv_sec = (time_t)epoch;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
#endif

    char local[16];
    model_clock_local_string(local, sizeof local);
    CLOCK_LOGI("epoch set: %u — local %s (%s)", (unsigned)epoch, local,
               MODEL_CLOCK_TZ_REGIONS[g_tz].name);
    return true;
}

void model_clock_set_epoch_for_test(uint32_t epoch, bool synced)
{
    g_epoch = epoch;
    g_has_epoch = (epoch != 0);
    g_synced = synced;
    g_epoch_dirty = false;
    apply_tz();
}

void model_clock_reset_for_test(void)
{
    g_epoch = 0;
    g_synced = g_has_epoch = false;
    g_tz = MODEL_CLOCK_TZ_DEFAULT;
    g_tz_dirty = false;
    g_epoch_dirty = false;
    apply_tz();
}

/* ------------------------------------------------------------------ */
/* Formatting                                                          */
/* ------------------------------------------------------------------ */

void model_clock_local_string(char *out, size_t cap)
{
    if (!out || cap == 0) return;
    if (!g_has_epoch) {
        snprintf(out, cap, "%s", MODEL_CLOCK_TIME_SENTINEL);
        return;
    }
    time_t t = (time_t)g_epoch;
    struct tm tm_local;
    if (localtime_r(&t, &tm_local)) {
        snprintf(out, cap, "%02d:%02d", tm_local.tm_hour, tm_local.tm_min);
    } else {
        snprintf(out, cap, "%s", MODEL_CLOCK_TIME_SENTINEL);
    }
}

void model_clock_date_string(char *out, size_t cap)
{
    if (!out || cap == 0) return;
    if (!g_has_epoch) {
        snprintf(out, cap, "%s", MODEL_CLOCK_DATE_SENTINEL);
        return;
    }
    time_t t = (time_t)g_epoch;
    struct tm tm_local;
    if (localtime_r(&t, &tm_local)) {
        /* The repo's existing date format (the shell's "%a %d %b"). */
        strftime(out, cap, "%a %d %b", &tm_local);
    } else {
        snprintf(out, cap, "%s", MODEL_CLOCK_DATE_SENTINEL);
    }
}

/* ------------------------------------------------------------------ */
/* The timezone row                                                    */
/* ------------------------------------------------------------------ */

int model_clock_tz_index(void)   { return g_tz; }

const char *model_clock_tz_name(void)
{
    return MODEL_CLOCK_TZ_REGIONS[g_tz].name;
}

const char *model_clock_tz_posix(void)
{
    return MODEL_CLOCK_TZ_REGIONS[g_tz].posix;
}

void model_clock_tz_inc(int dir, uint32_t now_ms)
{
    int n = MODEL_CLOCK_TZ_COUNT;
    int idx = (g_tz + dir) % n;
    if (idx < 0) idx += n;               /* wrap both ways */
    g_tz = idx;
    apply_tz();                          /* every formatter follows at once */
    g_tz_dirty = true;
    g_tz_last_ms = now_ms;
}

void model_clock_tz_idle_flush(uint32_t now_ms)
{
    if (!g_tz_dirty) return;
    /* Subtraction wraps: a stroke within the window is still pending. */
    if ((uint32_t)(now_ms - g_tz_last_ms) < MODEL_CLOCK_TZ_DEBOUNCE_MS) return;
    (void)persist();
}

void model_clock_tz_flush(void)
{
    if (g_tz_dirty) {
        (void)persist();
    }
}

/* ------------------------------------------------------------------ */
/* The slow tick                                                       */
/* ------------------------------------------------------------------ */

void model_clock_tick(uint32_t now_ms)
{
    model_clock_tz_idle_flush(now_ms);

    if (g_epoch_dirty && g_synced &&
        (uint32_t)(now_ms - g_epoch_persist_ms) >= MODEL_CLOCK_PERSIST_MS) {
        g_epoch_persist_ms = now_ms;
        (void)persist();
    }
}