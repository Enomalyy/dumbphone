/*
 * dp_sim_clock.c — virtual I/O latency clock. See dp_sim_clock.h.
 *
 * No blocking (no usleep): every I/O is charged a deterministic virtual
 * latency and counted. The caller is responsible for the frame boundary.
 */
#include "dp_sim_clock.h"

/* UI-thread attribution. _Thread_local: a background pthread can never be
 * booked as the UI (the pre-existing global was shared across threads, so a
 * worker's I/O landed in the UI accumulator). Nesting-safe: every
 * dp_sim_clock_set_ui_thread(true) pushes the current value onto a small
 * per-thread stack; a matching set_ui_thread(false) pops it back. A nested
 * pair therefore restores the outer value instead of clobbering it. */
#define DP_SIM_UI_STACK_DEPTH 16
static _Thread_local bool s_ui_stack[DP_SIM_UI_STACK_DEPTH];
static _Thread_local int s_ui_depth = 0;
static _Thread_local bool s_ui_thread_active = false;

static uint64_t s_ui_stall_us = 0;
static uint64_t s_worker_us = 0;
static uint64_t s_peak_ui_stall_us = 0;
static uint64_t s_peak_worker_us = 0;
static uint64_t s_ui_stall_violations = 0;
static uint64_t s_frame_count = 0;
/* Flash erase-spike cadence: 16th 4 KB PAGE written (not 16th call).
 * Pages carry across calls; the spike is charged when the running total
 * crosses a multiple of 16. */
static uint64_t s_flash_pages_total = 0;
static uint64_t s_flash_spikes_charged = 0;
static uint64_t s_sd_writes = 0;

/* Integer ceiling division — no libm needed. */
static uint64_t ceil_div(size_t n, size_t d)
{
    return (uint64_t)(((uint64_t)n + (uint64_t)d - 1ULL) / (uint64_t)d);
}

void dp_sim_clock_set_ui_thread(bool on)
{
    if (on) {
        if (s_ui_depth < DP_SIM_UI_STACK_DEPTH) {
            s_ui_stack[s_ui_depth++] = s_ui_thread_active;
        }
        s_ui_thread_active = true;
        return;
    }
    if (s_ui_depth > 0) {
        s_ui_depth--;
        s_ui_thread_active = s_ui_stack[s_ui_depth];
        return;
    }
    s_ui_thread_active = false;
}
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
            uint64_t pages = ceil_div(bytes, 4096ULL);
            s_flash_pages_total += pages;
            us = 2200ULL * pages;
            uint64_t spikes = s_flash_pages_total / 16ULL;
            if (spikes > s_flash_spikes_charged) {
                us += (spikes - s_flash_spikes_charged) * 40000ULL;
                s_flash_spikes_charged = spikes;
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

void dp_sim_clock_reset_for_test(void)
{
    s_ui_stall_us = 0;
    s_worker_us = 0;
    s_peak_ui_stall_us = 0;
    s_peak_worker_us = 0;
    s_ui_stall_violations = 0;
    s_frame_count = 0;
    s_flash_pages_total = 0;
    s_flash_spikes_charged = 0;
    s_sd_writes = 0;
    s_ui_depth = 0;
    s_ui_thread_active = false;
}
