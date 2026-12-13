/* test_pump.c — the WASM inline pump, host-tested (audit M27e).
 *
 * The pump lives in dp_io_done_poll() under DP_WORKERS_INLINE — the main
 * test-host binary never compiles it in (it runs the threaded worker).
 * This binary links dp_kernel_inline: the same kernel sources with
 * -DDP_WORKERS_INLINE, so the single-threaded pump IS the worker (same
 * queues, same drops, no yielding). Two locks:
 *
 *  1. Budget (M27e): the stream drain used to consume the CALLER's
 *     drain budget, so a poll with enough pending units reported 0
 *     completions — streaming apps never saw on_io_done. The pump now
 *     drains streams on its OWN DP_IO_STEP_* budgets.
 *  2. Chat-dir step (M27e): the inline pump never called
 *     chat_dir_worker_step(), so chats.idx never flushed at runtime on
 *     the web build. It now does.
 *
 * Not part of the golden/ASAN matrix — a standalone binary with its own
 * store path, run by `just test-pump`.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "hal/hal_storage.h"
#include "kernel/dp_app.h"
#include "kernel/dp_workers.h"
#include "model/chat_dir.h"
#include "model/dp_page_cache.h"
#include "model/dp_stream.h"
#include "model/store.h"
#include "../host/src/storage_device.h"

static int n_pass, n_fail;

#define CHECK(cond, name) do {                                          \
    if (cond) { n_pass++; }                                             \
    else {                                                              \
        n_fail++;                                                       \
        printf("FAIL %s (line %d)\n", name, __LINE__);                  \
    }                                                                   \
} while (0)

#define PUMP_STORE_PATH "store_pump.bin"

int main(void)
{
    storage_device_ensure_dirs();
    hal_storage_remove(HAL_STORAGE_USER, PUMP_STORE_PATH);
    store_set_path(PUMP_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx");
    hal_storage_remove(HAL_STORAGE_USER, "chats.idx.tmp");

    CHECK(dp_page_cache_init() == 0, "pump: page cache up");
    dp_page_cache_set_quota(DP_APP_CALLS, 16, "calls");
    CHECK(dp_page_cache_quota(DP_APP_CALLS) == 16, "pump: cache quota set");
    CHECK(dp_stream_init() == 0, "pump: streams up");
    CHECK(dp_workers_init() == 0, "pump: workers up (inline: no thread)");

    /* ---- 1. The completion budget (M27e) -------------------------- */
    dp_stream_desc_t desc = {0};
    desc.tier = DP_TIER_FLASH;
    desc.owner_app = DP_APP_CALLS;
    desc.generation = 0;
    snprintf(desc.path, sizeof desc.path, "pump-budget.bin");
    uint32_t sid = 0;
    CHECK(dp_stream_open(&desc, &sid) == 0, "pump: stream opens");

    /* Two uncached acquires: each claims a slot and queues a fetch
     * (op 0) on the pending list. The medium has no such file — the
     * completions come back as errors, which is fine: the pump reports
     * THEM, that is the point. */
    const void *data = NULL;
    uint32_t handle = 0;
    CHECK(dp_stream_acquire_page(sid, 1, 0, &data, &handle) == DP_PAGE_LOADING,
          "pump: the first acquire claims a fetch");
    CHECK(dp_stream_acquire_page(sid, 2, 0, &data, &handle) == DP_PAGE_LOADING,
          "pump: the second acquire claims a fetch");

    /* A 2-deep drain budget: pre-fix the stream drain ate the whole
     * budget, so the done-pop reported 0 completions and the two
     * fetches sat in the queue unnoticed. */
    dp_io_done_t out[8];
    int n = dp_io_done_poll(out, 2);
    CHECK(n == 2, "m27e: the pump reports both fetch completions");
    CHECK(dp_io_done_ready() == false,
          "m27e: the done queue is empty after the poll");

    /* ---- 2. The chat-dir step (M27e) ------------------------------ */
    chat_dir_set_flush_debounce_s(0);
    chat_dir_mark_dirty();
    int fc0 = chat_dir_flush_count();
    n = dp_io_done_poll(out, 8);
    (void)n;
    CHECK(chat_dir_flush_count() > fc0,
          "m27e: the pump flushes the chat directory");
    CHECK(!chat_dir_dirty(),
          "m27e: the chat dir is clean after the pump flush");

    /* ---- teardown -------------------------------------------------- */
    dp_stream_close(sid);
    dp_workers_deinit();
    dp_stream_deinit();

    printf("test-pump: %d passed, %d failed\n", n_pass, n_fail);
    return n_fail ? 1 : 0;
}