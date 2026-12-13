/* dp_delay.h — the tick-safe delay arithmetic (audit B3).
 *
 * CONFIG_FREERTOS_HZ=100 made pdMS_TO_TICKS(1) and pdMS_TO_TICKS(5) round
 * to 0 ticks: vTaskDelay(0) yields and re-runs instead of blocking, so the
 * UI loop (main.c) and the IO worker loop spun at 100% on both cores and
 * starved IDLE0/IDLE1 — the task watchdog's prey (it checks both idle
 * tasks, 5 s timeout). Every device-side vTaskDelay goes through
 * DP_TASK_DELAY_MS(), which floors a sub-tick request to ONE tick; the
 * tick rate itself was raised to 1000 Hz in sdkconfig.defaults.
 *
 * dp_delay_ticks() mirrors the kernel's formula (FreeRTOS projdefs.h:
 * ms * configTICK_RATE_HZ / 1000, integer division) so the arithmetic is
 * pinned off-device by test_host at both tick rates, and the S3 build
 * carries the same guarantee as a _Static_assert: a tick-rate regression
 * fails the BUILD, not just a test.
 */
#pragma once

#include <stdint.h>

/* The guarded tick count for a millisecond delay at the given tick rate:
 * the kernel's pdMS_TO_TICKS arithmetic, floored to one tick when the
 * request rounds to zero. Never returns 0. */
static inline uint32_t dp_delay_ticks(uint32_t ms, uint32_t hz)
{
    uint64_t ticks = ((uint64_t)ms * hz) / 1000u;
    return ticks ? (uint32_t)ticks : 1u;
}

#if defined(ESP_PLATFORM)

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Audit B3 gate: the device tick rate must make a 5 ms delay at least one
 * tick. At 100 Hz pdMS_TO_TICKS(5) == 0 and vTaskDelay(5) became a
 * yield-and-rerun spin. This fails the build if the rate ever regresses. */
_Static_assert(pdMS_TO_TICKS(5) >= 1,
               "CONFIG_FREERTOS_HZ must be >= 1000: pdMS_TO_TICKS(5) == 0 "
               "makes vTaskDelay(5) a yield-and-rerun spin (audit B3)");

/* Every device-side vTaskDelay goes through this. */
#define DP_TASK_DELAY_MS(ms) \
    vTaskDelay(dp_delay_ticks((uint32_t)(ms), (uint32_t)configTICK_RATE_HZ))

#endif /* ESP_PLATFORM */