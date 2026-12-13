/*
 * dp_sim_clock.h — virtual I/O latency clock (Phase 2, work item 2).
 *
 * The desktop simulator's storage used to pretend a slow device with a flat
 * per-write `usleep`. This module replaces that with a costed model: every
 * flash/SD read or write that a Storage path performs is charged a virtual
 * latency, attributed to either the UI thread (which stalls the frame) or
 * a worker (which does not), accumulated per frame and surfaced through
 * accessors so the UI HUD and the test gate can see it.
 *
 * Charge rules (docs/roadmap-v1.md, Phase 2):
 *   DP_TIER_FLASH (internal LittleFS):
 *     read  = 120 + 35 * ceil(bytes/1024) µs
 *     write = 2200 * ceil(bytes/4096) µs, plus a 40,000 µs sector-erase
 *             spike every 16th 4 KB write
 *   DP_TIER_SD (1-bit SDMMC @ 20 MHz):
 *     read  = 500 + 1800 * ceil(bytes/4096) µs
 *     write = 900 + 3200 * ceil(bytes/4096) µs, plus a 25,000 µs
 *             controller-GC spike every 64th write
 *
 * The clock is driven by the storage paths themselves (hal_stubs.c reads,
 * storage_device_tick_write() writes) — never by decorative loops. A frame
 * boundary is dp_sim_clock_begin_frame(); accumulators reset there and the
 * previous frame's peak + violation count is recorded.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The tiers the simulator models are the shared storage tiers
 * (hal/hal_storage.h): DP_TIER_FLASH (the on-device LittleFS) and
 * DP_TIER_SD (the SDMMC card). dp_tier_t lives in the HAL contract so
 * the shared model layer (dp_stream / dp_page_cache) can name them. */
#include "hal/hal_storage.h"

/* UI budget: a frame may not stall the UI thread longer than this. */
#define DP_SIM_CLOCK_UI_BUDGET_US 1000ULL

/* Frame boundary: closes out the previous frame (records its peak + any
 * budget violation) and resets the per-frame accumulators. */
void dp_sim_clock_begin_frame(void);

/* Charge one I/O. is_write selects the write formula; on_ui_thread selects
 * which per-frame accumulator the charge lands in. */
void dp_sim_clock_charge_io(dp_tier_t tier, bool is_write, size_t bytes,
                           bool on_ui_thread);

/* Test seam: the UI thread flag that begin-frame-less charge paths read.
 * The desktop sets it true in ui_thread(); tests drive it directly. */
void dp_sim_clock_set_ui_thread(bool on);
bool dp_sim_clock_ui_thread_active(void);

/* Per-frame (current frame only): */
uint64_t dp_sim_clock_frame_ui_stall_us(void);
uint64_t dp_sim_clock_frame_worker_us(void);

/* Cumulative record: */
uint64_t dp_sim_clock_peak_ui_stall_us(void);
uint64_t dp_sim_clock_peak_worker_us(void);
uint64_t dp_sim_clock_ui_stall_violations(void);
uint64_t dp_sim_clock_frame_count(void);

/* Fail-fast gate: returns 0 when the current frame's ui stall is within the
 * 1000 µs budget, 1 otherwise. Never exits the process. */
int dp_sim_clock_assert_frame_budget(void);

/* Test seam: zero every global and the per-thread UI stack. Not for
 * production runs — the shot/golden paths never call it. */
void dp_sim_clock_reset_for_test(void);
