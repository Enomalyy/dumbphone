/*
 * dp_sim_clock.c — virtual I/O latency clock. See dp_sim_clock.h.
 *
 * No blocking (no usleep): every I/O is charged a deterministic virtual
 * latency and counted. The caller is responsible for the frame boundary.
 */
#include "dp_sim_clock.h"

static uint64_t s_ui_stall_us = 0;
static uint64_t s_worker_us = 0;
static uint64_t s_peak_ui_stall_us = 0;
static uint64_t s_peak_worker_us = 0;
static uint64_t s_ui_stall_violations = 0;
static uint64_t s_frame_count = 0;
static bool     s_ui_thread_active = false;
static uint64_t s_flash_writes = 0;
static uint64_t s_sd_writes = 0;

/* Integer ceiling division — no libm needed. */
static uint64_t ceil_div(size_t n, size_t d)
{
    return (uint64_t)(((uint64_t)n + (uint64_t)d - 1ULL) / (uint64_t)d);
}

void dp_sim_clock_set_ui_thread(bool on) { s_ui_thread_active = on; }
bool dp_sim_clock_ui_thread_active(void) { return s_ui_thread_active; }

void dp_sim_clock_begin_frame(void)
{
    /* Close out the previous frame: record the peak and any violation. */
    if (s_ui_stall_us > s_peak_ui_stall_us) {
        s_peak_ui_stall_us = s_ui_stall_us;
    }
    if (s_worker_us > s_peak_worker_us) {
        s_peak_worker_us = s_worker_us;
    }
    if (s_ui_stall_us > DP_SIM_CLOCK_UI_BUDGET_US) {
        s_ui_stall_violations++;
    }
    s_ui_stall_us = 0;
    s_worker_us = 0;
    s_frame_count++;
}

void dp_sim_clock_charge_io(dp_tier_t tier, bool is_write, size_t bytes,
                           bool on_ui_thread)
{
    uint64_t us;

    if (tier == DP_TIER_FLASH) {
        if (is_write) {
            s_flash_writes++;
            us = 2200ULL * ceil_div(bytes, 4096ULL);
            if (s_flash_writes % 16ULL == 0ULL) {
                us += 40000ULL;   /* sector-erase spike */
            }
        } else {
            us = 120ULL + 35ULL * ceil_div(bytes, 1024ULL);
        }
    } else {  /* DP_TIER_SD */
        if (is_write) {
            s_sd_writes++;
            us = 900ULL + 3200ULL * ceil_div(bytes, 4096ULL);
            if (s_sd_writes % 64ULL == 0ULL) {
                us += 25000ULL;   /* controller-GC spike */
            }
        } else {
            us = 500ULL + 1800ULL * ceil_div(bytes, 4096ULL);
        }
    }

    if (on_ui_thread) {
        s_ui_stall_us += us;
    } else {
        s_worker_us += us;
    }
}

uint64_t dp_sim_clock_frame_ui_stall_us(void) { return s_ui_stall_us; }
uint64_t dp_sim_clock_frame_worker_us(void) { return s_worker_us; }

uint64_t dp_sim_clock_peak_ui_stall_us(void) { return s_peak_ui_stall_us; }
uint64_t dp_sim_clock_peak_worker_us(void) { return s_peak_worker_us; }
uint64_t dp_sim_clock_ui_stall_violations(void) { return s_ui_stall_violations; }
uint64_t dp_sim_clock_frame_count(void) { return s_frame_count; }

int dp_sim_clock_assert_frame_budget(void)
{
    return s_ui_stall_us > DP_SIM_CLOCK_UI_BUDGET_US ? 1 : 0;
}
