/*
 * clock.h — the phone's time: UTC epoch, timezone choice, local formatting.
 *
 * The ONE place time lives (spec §16.4's pattern, applied to the clock):
 *
 *   - The epoch is a plain uint32 seconds-since-1970. It is SET by the
 *     network leg (SNTP on the device — model/esp32s3/clock_esp32.c — or
 *     the host's own wall clock, which the simulator trusts) and SEEDED at
 *     boot from the persisted value, so the display is plausible immediately
 *     after a power cycle and the network corrects it once it is up.
 *   - Until the first-ever sync there is no epoch at all: every formatter
 *     returns the sentinel ("--:--"), never a bogus date.
 *   - The timezone is a curated region table (display name + POSIX TZ
 *     string), persisted as an INDEX through hal_storage — the same store
 *     pattern as model/settings.c. Default region: Asia/Jerusalem.
 *   - Local time is epoch + POSIX TZ via tzset()/localtime_r — IDF's newlib
 *     supports the full POSIX TZ grammar (M rules and the /time suffix).
 *
 * Every embedded POSIX string is PROVEN against the host tzdata by
 * tools/tz_verify.py (hourly samples across 2026-2027 plus minute-granular
 * transition-boundary scans, offsets AND DST switches). Do not add or edit a
 * string without re-running it.
 *
 * KNOWN CAVEAT (Asia/Jerusalem): the IANA rule since 2013 is "first Friday
 * on or after March 23" (tzdata.zi: `R Z ... Mar F>=23 2 1 D`), which POSIX
 * cannot express exactly — M3.5.5 ("last Friday of March") is that same day
 * in most years but is a week late in divergence years (2017, 2018, 2023,
 * 2028, 2029, 2034, 2035, 2040, 2045 within 2013-2045). The 2026-2027
 * window the device is verified against is exact. A correction table or a
 * tzdata subset is the open issue for a future leg.
 *
 * Threading: the epoch is written by the SNTP leg (a task/callback) and read
 * by the UI thread. A single aligned uint32 read/write is atomic on every
 * target here; no lock is taken on the read path. Persistence writes happen
 * on the caller's thread (the SNTP task's tick, or the settings page's idle
 * timer) — never from inside the UI draw.
 *
 * NO RTC-chip dependency: the PCF85063 work is a separate open item.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* The curated region table                                            */
/* ------------------------------------------------------------------ */

/* Five regions to start; the table is extensible — append an entry, bump
 * nothing else (the persisted value is an INDEX, so appending is safe only
 * while no index is reused or reordered: never reorder, only append). */
#define MODEL_CLOCK_TZ_COUNT 5

typedef struct {
    const char *name;     /* the row's value-column text (short!) */
    const char *posix;    /* POSIX TZ string — verified by tools/tz_verify.py */
} model_clock_tz_t;

extern const model_clock_tz_t MODEL_CLOCK_TZ_REGIONS[MODEL_CLOCK_TZ_COUNT];

/* Index 0 is the factory default: Asia/Jerusalem. */
#define MODEL_CLOCK_TZ_DEFAULT 0

/* ------------------------------------------------------------------ */
/* Timing constants                                                    */
/* ------------------------------------------------------------------ */

/* The timezone row's persistence is debounced exactly like the brightness
 * row (spec §14.14): at most one write per this much idle after the last
 * stroke, plus a forced write on row-leave / BACK. */
#define MODEL_CLOCK_TZ_DEBOUNCE_MS 500

/* SNTP re-sync period once the link is up. */
#define MODEL_CLOCK_RESYNC_MS (6u * 60u * 60u * 1000u)

/* The last-known epoch is persisted this often while synced, so a power
 * cycle re-seeds a clock that is at most this far behind. */
#define MODEL_CLOCK_PERSIST_MS (10u * 60u * 1000u)

/* Epochs below this are rejected as implausible (2000-01-01 UTC): a
 * persisted/garbage value older than the epoch is a sentinel, not a date. */
#define MODEL_CLOCK_MIN_EPOCH 946684800u

/* The sentinel formatters emit before the first-ever sync. */
#define MODEL_CLOCK_TIME_SENTINEL   "--:--"
#define MODEL_CLOCK_DATE_SENTINEL   "---"

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* Load the persisted timezone + last-known epoch and apply the timezone
 * BEFORE the first render (main.c calls this right after
 * model_settings_load(), before the net comes up). Seeds the epoch from the
 * persisted value when one exists; on a build with no persisted epoch the
 * device stands unsynced (sentinel) until SNTP lands. The host simulator
 * trusts its own wall clock: no persisted epoch seeds from time(NULL),
 * marked synced. */
void model_clock_init(void);

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

/* True once a network sync has set the epoch (as opposed to a boot seed). */
bool model_clock_synced(void);
/* True once ANY epoch is held (synced or seeded from the persisted value):
 * the display shows a time, not the sentinel. */
bool model_clock_has_epoch(void);
/* The live epoch (0 when never set). */
uint32_t model_clock_epoch(void);

/* Set the epoch from the network leg. Rejects implausible values (<
 * MODEL_CLOCK_MIN_EPOCH). Also sets the system clock (settimeofday) so the
 * rest of the image — message timestamps — agrees, and marks the epoch for
 * the next periodic persist. Returns true when accepted. */
bool model_clock_set_epoch(uint32_t epoch);

/* Test injection: set epoch + synced flag directly, no persistence and no
 * settimeofday. Reset returns the module to the pre-init sentinel state
 * (factory TZ, no epoch, nothing dirty). */
void model_clock_set_epoch_for_test(uint32_t epoch, bool synced);
void model_clock_reset_for_test(void);

/* ------------------------------------------------------------------ */
/* Formatting (the UI's only way to read the time)                     */
/* ------------------------------------------------------------------ */

/* "HH:MM" 24 h in the chosen timezone, or the sentinel when no epoch.
 * `cap` is the buffer size; the output is always NUL-terminated. */
void model_clock_local_string(char *out, size_t cap);
/* The date line in the repo's existing format ("%a %d %b", e.g. "Fri 27
 * Mar"), or the sentinel when no epoch. */
void model_clock_date_string(char *out, size_t cap);

/* ------------------------------------------------------------------ */
/* The timezone row (spec §14.14 conventions, same debounce contract)  */
/* ------------------------------------------------------------------ */

int  model_clock_tz_index(void);
/* The current region's display name (the row's meta). */
const char *model_clock_tz_name(void);
/* The current region's POSIX TZ string. */
const char *model_clock_tz_posix(void);

/* ±1 region per call, WRAPPING. Applies immediately (tzset — every local
 * formatting below follows the same call) and marks the index dirty for the
 * debounced persist. `now_ms` is the caller's tick (lv_tick_get on the UI,
 * the SNTP task's ms elsewhere). */
void model_clock_tz_inc(int dir, uint32_t now_ms);
/* Debounced idle write: persists only when an index is pending and the
 * debounce window has passed. Driven by the page's tick / the clock task. */
void model_clock_tz_idle_flush(uint32_t now_ms);
/* Force a pending write regardless of the window (row-leave, BACK): no-op
 * when nothing is pending. */
void model_clock_tz_flush(void);

/* The model's slow tick: drives the timezone idle flush and the periodic
 * epoch persist (MODEL_CLOCK_PERSIST_MS while synced). Call it once a
 * second from whatever loop the build has (the device: the SNTP task; the
 * simulator: optionally the shell tick — the host wall clock needs no
 * persist). `now_ms` is the caller's monotonic ms. */
void model_clock_tick(uint32_t now_ms);

/* ------------------------------------------------------------------ */
/* Device-only: the SNTP leg (model/esp32s3/clock_esp32.c)             */
/* ------------------------------------------------------------------ */
#ifdef ESP_PLATFORM
/* Start the clock task: waits for the Wi-Fi leg's link, runs SNTP against
 * the configured server list (one constant array — time.il.ac.il /
 * he.pool.ntp.org / pool.ntp.org), re-syncs every MODEL_CLOCK_RESYNC_MS,
 * and drives model_clock_tick() for the periodic epoch persist. Non-blocking;
 * call once from app_main after hal_net_init(). */
void model_clock_esp32_start(void);
#endif

#ifdef __cplusplus
}
#endif