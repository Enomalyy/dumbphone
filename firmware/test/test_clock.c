/*
 * test_clock.c — the clock model's host checks (model/clock.h).
 *
 * Covers: the region table's shape, the TZ row's wrap + the debounced
 * persistence contract (the same window the brightness row uses), epoch
 * seeding/clamping (an implausible epoch never becomes a date), the sentinel
 * formatting before the first sync, and the boot reload of a persisted epoch.
 *
 * The TZ STRINGS themselves are proven against the host tzdata by
 * tools/tz_verify.py — a C test comparing glibc against glibc would be
 * circular; this file tests the model's behaviour around the table.
 */
#include "test_host_internal.h"

#include "model/clock.h"

static void clock_remove_file(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "clock");
}

/* Read the persisted file into `buf`; returns its length or -1. */
static long clock_read(char *buf, size_t cap)
{
    size_t len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, "clock", buf, cap, &len) != 0) {
        return -1;
    }
    buf[len] = '\0';
    return (long)len;
}

static bool clock_file_has(const char *needle)
{
    char buf[256];
    if (clock_read(buf, sizeof buf) < 0) return false;
    return strstr(buf, needle) != NULL;
}

/* hal_storage_size reports -1 (with *out_len 0) for a missing file. */
static bool clock_file_exists(void)
{
    size_t sz = 0;
    return hal_storage_size(HAL_STORAGE_USER, "clock", &sz) == 0;
}

void test_clock_tz_table(void)
{
    CHECK(MODEL_CLOCK_TZ_COUNT == 5, "clock: five regions to start");
    CHECK(MODEL_CLOCK_TZ_DEFAULT == 0, "clock: the default index is 0");
    CHECK(strcmp(MODEL_CLOCK_TZ_REGIONS[0].name, "Jerusalem") == 0,
          "clock: the default region is Jerusalem (Asia/Jerusalem)");
    for (int i = 0; i < MODEL_CLOCK_TZ_COUNT; i++) {
        CHECK(MODEL_CLOCK_TZ_REGIONS[i].name && MODEL_CLOCK_TZ_REGIONS[i].name[0],
              "clock: region has a display name");
        CHECK(MODEL_CLOCK_TZ_REGIONS[i].posix && MODEL_CLOCK_TZ_REGIONS[i].posix[0],
              "clock: region has a POSIX TZ string");
    }
}

void test_clock_tz_cycle_wrap(void)
{
    model_clock_reset_for_test();
    clock_remove_file();

    CHECK(model_clock_tz_index() == 0, "clock: reset stands at the default");
    CHECK(strcmp(model_clock_tz_name(), "Jerusalem") == 0,
          "clock: the row's meta is the region's display name");

    /* Walk the ring forward: every index, then the wrap home. */
    for (int i = 1; i < MODEL_CLOCK_TZ_COUNT; i++) {
        model_clock_tz_inc(+1, 1000 + (uint32_t)i);
        CHECK(model_clock_tz_index() == i, "clock: forward stroke steps the ring");
    }
    model_clock_tz_inc(+1, 9000);
    CHECK(model_clock_tz_index() == 0, "clock: forward wraps to the default");

    /* And backward: 0 -> last region. */
    model_clock_tz_inc(-1, 9100);
    CHECK(model_clock_tz_index() == MODEL_CLOCK_TZ_COUNT - 1,
          "clock: backward wraps to the last region");

    /* Every applied stroke reaches the C library: TZ is the table's string. */
    CHECK(getenv("TZ") != NULL &&
          strcmp(getenv("TZ"), model_clock_tz_posix()) == 0,
          "clock: the stroke applied the POSIX string (tzset)");

    model_clock_reset_for_test();
    clock_remove_file();
}

void test_clock_tz_debounce(void)
{
    model_clock_reset_for_test();
    clock_remove_file();

    /* Nothing pending: a flush is a no-op, no file appears. */
    model_clock_tz_flush();
    CHECK(!clock_file_exists(), "clock: no pending write, no file");

    /* A stroke keeps the value live but defers the disk write. */
    model_clock_tz_inc(+1, 10000);
    CHECK(model_clock_tz_index() == 1, "clock: the stroke is live in RAM");
    model_clock_tz_idle_flush(10000 + MODEL_CLOCK_TZ_DEBOUNCE_MS - 1);
    CHECK(!clock_file_exists(), "clock: inside the window, no write yet");

    /* Past the window: exactly one write, carrying the new index. */
    model_clock_tz_idle_flush(10000 + MODEL_CLOCK_TZ_DEBOUNCE_MS);
    CHECK(clock_file_has("tz=1"), "clock: the idle flush persisted the index");

    /* A second stroke inside a new window coalesces the same way; the forced
     * flush (row-leave / BACK) writes immediately. */
    model_clock_tz_inc(+1, 20000);
    model_clock_tz_idle_flush(20000 + MODEL_CLOCK_TZ_DEBOUNCE_MS - 10);
    CHECK(clock_file_has("tz=1") && !clock_file_has("tz=2"),
          "clock: the second stroke is still pending");
    model_clock_tz_flush();
    CHECK(clock_file_has("tz=2"), "clock: the forced flush wrote it");

    model_clock_reset_for_test();
    clock_remove_file();
}

void test_clock_epoch_sentinel(void)
{
    model_clock_reset_for_test();
    clock_remove_file();

    /* Before the first-ever sync: the sentinel, never a bogus date. */
    CHECK(!model_clock_has_epoch(), "clock: no epoch before the first sync");
    CHECK(!model_clock_synced(), "clock: unsynced before the first sync");
    char buf[32];
    model_clock_local_string(buf, sizeof buf);
    CHECK(strcmp(buf, MODEL_CLOCK_TIME_SENTINEL) == 0,
          "clock: the time sentinel before the first sync");
    model_clock_date_string(buf, sizeof buf);
    CHECK(strcmp(buf, MODEL_CLOCK_DATE_SENTINEL) == 0,
          "clock: the date sentinel before the first sync");

    /* An implausible epoch is rejected — it never becomes a date. */
    CHECK(!model_clock_set_epoch(MODEL_CLOCK_MIN_EPOCH - 1),
          "clock: an epoch below the floor is rejected");
    CHECK(!model_clock_has_epoch(), "clock: the rejection left no epoch");

    /* A plausible one lands, synced, and formats as HH:MM in the TZ. */
    uint32_t e = 1765000000u;   /* 2025-12-06T04:26:40Z */
    CHECK(model_clock_set_epoch(e), "clock: a plausible epoch is accepted");
    CHECK(model_clock_epoch() == e && model_clock_has_epoch() &&
          model_clock_synced(), "clock: the epoch is held and synced");
    model_clock_local_string(buf, sizeof buf);
    CHECK(strlen(buf) == 5 && buf[2] == ':' &&
          strcmp(buf, MODEL_CLOCK_TIME_SENTINEL) != 0,
          "clock: the local time formats as HH:MM");
    /* The same instant under the chosen TZ must equal localtime_r's answer. */
    time_t t = (time_t)e;
    struct tm tm_local;
    localtime_r(&t, &tm_local);
    char want[8];
    snprintf(want, sizeof want, "%02d:%02d", tm_local.tm_hour, tm_local.tm_min);
    CHECK(strcmp(buf, want) == 0, "clock: the formatted time matches localtime");

    model_clock_reset_for_test();
    clock_remove_file();
}

void test_clock_epoch_persist(void)
{
    model_clock_reset_for_test();
    clock_remove_file();

    uint32_t e = 1770000000u;
    CHECK(model_clock_set_epoch(e), "clock: seed epoch accepted");

    /* The persist is periodic: a tick inside the window writes nothing. */
    model_clock_tick(1000);
    CHECK(!clock_file_has("epoch="), "clock: no epoch write inside the window");

    /* Past the window (and synced), the tick persists it. */
    model_clock_tick(1000 + MODEL_CLOCK_PERSIST_MS);
    CHECK(clock_file_has("epoch=1770000000"),
          "clock: the tick persisted the epoch past the window");

    /* Boot reload: init() seeds from the persisted epoch — plausible
     * immediately, and marked UNSYNCED (the network still corrects it). */
    model_clock_init();
    CHECK(model_clock_has_epoch() && model_clock_epoch() == e,
          "clock: boot seeded the persisted epoch");
    CHECK(!model_clock_synced(), "clock: a seeded epoch is not a sync");
    char buf[32];
    model_clock_local_string(buf, sizeof buf);
    CHECK(strcmp(buf, MODEL_CLOCK_TIME_SENTINEL) != 0,
          "clock: a seeded epoch renders a real time");

    /* Restore the process's normal state: no file, wall clock seeded. */
    model_clock_reset_for_test();
    clock_remove_file();
    model_clock_init();
}