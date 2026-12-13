/* test_kernel.c — dp_app/dp_kernel contract, page cache + stream (F3),
 * scheduler/lifecycle (S2/S3a) and kernel integration tests. Split from
 * test_host.c by subsystem (local track); shared declarations live in
 * test_host_internal.h. Pure code-move. */
#include "test_host_internal.h"

/* ---------------------------------------------------------------------- */
/* F4 — the app/kernel contract (kernel/dp_app.h + dp_kernel.c +          */
/* dp_workers.c). One test per roadmap gate bullet; the UI-integration    */
/* half runs only where the full shell is up (no ASan: it drives real     */
/* LVGL timers and the screen stack).                                     */
/* ---------------------------------------------------------------------- */

/* dp_app_test_excl.c's test seams (defined in kernel/, not a header). */
uint32_t dp_app_test_excl_frames(void);
uint32_t dp_app_test_excl_keys(void);
int      dp_app_test_excl_io_done(void);
void     dp_app_test_excl_set_refuse_open(bool refuse);

/* Wait (bounded) for the worker to produce a completion. PEEKS only — the
 * entry must still be waiting for the kernel's tick when this returns. */
static void kt_await_completion(void)
{
    for (int i = 0; i < 4000 && !dp_io_done_ready(); i++) {
        usleep(500);
    }
}

void test_kernel_quotas_and_lifecycle(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "kernel: init");

    /* 1. Arena quota (K5): Messaging's manifest is 256 KB; a 300 KB request
     *    fails, and the failure NAMES the app. */
    CHECK(dp_kernel_launch(DP_APP_MESSAGING) == 0, "kernel: Messaging launches");
    CHECK(dp_app_arena_used(DP_APP_MESSAGING) == 0,
          "kernel: fresh launch draws 0 of its quota");
    CHECK(dp_app_arena_alloc(DP_APP_MESSAGING, 300 * 1024, 8) == NULL,
          "kernel: 300KB arena alloc refused against the 256KB quota");
    CHECK(strstr(dp_kernel_last_error(), "Messaging") != NULL,
          "kernel: arena refusal names \"Messaging\"");

    /* 2. A legal allocation succeeds and is accounted. */
    CHECK(dp_app_arena_alloc(DP_APP_MESSAGING, 64 * 1024, 8) != NULL,
          "kernel: 64KB arena alloc inside quota");
    CHECK(dp_app_arena_used(DP_APP_MESSAGING) == 64 * 1024,
          "kernel: arena usage accounted");

    /* 3. The SRAM quota overruns fail the same loud way. */
    CHECK(dp_app_sram_alloc(DP_APP_MESSAGING, 16 * 1024 + 1, 4) == NULL,
          "kernel: 16KB+1 SRAM alloc refused against the 16KB quota");
    CHECK(strstr(dp_kernel_last_error(), "Messaging") != NULL,
          "kernel: SRAM refusal names \"Messaging\"");
    CHECK(dp_app_sram_alloc(DP_APP_MESSAGING, 4 * 1024, 4) != NULL,
          "kernel: 4KB SRAM alloc inside quota");
    CHECK(dp_app_sram_used(DP_APP_MESSAGING) == 4 * 1024,
          "kernel: SRAM usage accounted");

    /* 4. free_all() returns BOTH regions at once (O(1) cursor restore). */
    dp_app_free_all(DP_APP_MESSAGING);
    CHECK(dp_app_arena_used(DP_APP_MESSAGING) == 0 &&
          dp_app_sram_used(DP_APP_MESSAGING) == 0,
          "kernel: free_all returns arena + SRAM");

    /* 5. Roadmap gate: 50 launch/close cycles. After every close the used
     *    counters are zero, and a SECOND app takes the returned region. */
    for (int i = 0; i < 50; i++) {
        CHECK(dp_kernel_launch(DP_APP_MESSAGING) == 0, "kernel: cycle launch A");
        CHECK(dp_app_arena_alloc(DP_APP_MESSAGING, 1024, 8) != NULL,
              "kernel: cycle alloc A");
        dp_kernel_close(DP_APP_MESSAGING);
        CHECK(dp_app_arena_used(DP_APP_MESSAGING) == 0,
              "kernel: cycle A close returns the region");
        CHECK(dp_kernel_launch(DP_APP_CALLS) == 0, "kernel: cycle launch B");
        CHECK(dp_app_arena_alloc(DP_APP_CALLS, 1024, 8) != NULL,
              "kernel: cycle B takes the returned region");
        dp_kernel_close(DP_APP_CALLS);
        CHECK(dp_app_arena_used(DP_APP_CALLS) == 0,
              "kernel: cycle B close returns the region");
    }

    /* 6. Generation tagging: a completion posted by a CLOSED generation is
     *    dropped at delivery — never crashes, never delivered, counted. */
    uint32_t drops0 = dp_kernel_io_drops();
    uint32_t del0 = dp_kernel_io_delivered();
    CHECK(dp_kernel_launch(DP_APP_MESSAGING) == 0, "kernel: gen-test launch");
    dp_io_req_t req = {0};
    req.app = DP_APP_MESSAGING;
    req.generation = (uint16_t)dp_app_generation(DP_APP_MESSAGING);
    req.op = DP_IO_OP_NOP;
    CHECK(dp_io_post(&req), "kernel: io request posts");
    dp_kernel_close(DP_APP_MESSAGING);   /* generation++ -> the post is zombie */
    kt_await_completion();
    CHECK(dp_io_done_ready(), "kernel: worker completed the zombie request");
    dp_kernel_tick();
    CHECK(dp_kernel_io_drops() == drops0 + 1,
          "kernel: closed generation's completion dropped");
    CHECK(dp_kernel_io_delivered() == del0,
          "kernel: dropped completion never delivered");

    /* 7. Positive path: a LIVE app receives its completion (on_io_done). */
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "kernel: test app launches");
    req.app = DP_APP_TEST_EXCL;
    req.generation = (uint16_t)dp_app_generation(DP_APP_TEST_EXCL);
    CHECK(dp_io_post(&req), "kernel: live request posts");
    kt_await_completion();
    CHECK(dp_io_done_ready(), "kernel: worker completed the live request");
    uint32_t del1 = dp_kernel_io_delivered();
    dp_kernel_tick();
    CHECK(dp_kernel_io_delivered() == del1 + 1,
          "kernel: live completion delivered");
    CHECK(dp_app_test_excl_io_done() == 1,
          "kernel: on_io_done reached the app");

    /* 8. Exclusive mode: the app frames, non-END keys route to on_key, and
     *    END is trapped by the KERNEL — the app never sees it, the exit
     *    completes inside one tick (the roadmap's <= 32 ms bound). */
    CHECK(dp_kernel_exclusive_active() != 0, "kernel: test app holds the panel");
    uint32_t f0 = dp_app_test_excl_frames();
    dp_kernel_tick();
    CHECK(dp_app_test_excl_frames() == f0 + 1,
          "kernel: on_frame ran in exclusive mode");
    hal_input_inject_key(HAL_KEY_OK, true);
    dp_kernel_tick();
    CHECK(dp_app_test_excl_keys() == 1, "kernel: non-END key routed to on_key");
    hal_input_inject_key(HAL_KEY_END, true);
    dp_kernel_tick();
    CHECK(dp_kernel_exclusive_active() == 0,
          "kernel: END exited exclusive mode");
    CHECK(dp_app_test_excl_keys() == 1, "kernel: END never reached on_key");
    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) == 0,
          "kernel: exclusive close returned the arena");
    CHECK(dp_kernel_foreground() == -1, "kernel: close leaves no foreground");

    /* 9. Shutdown releases the regions and re-init brings the kernel back. */
    dp_kernel_shutdown();
    CHECK(dp_kernel_init() == 0, "kernel: re-init after shutdown");
}

/* ---------------------------------------------------------------------- */
/* F3 — the page cache + the streaming API (model/dp_page_cache.c,        */
/* model/dp_stream.c, hal_storage_read_at/write_at). One test per roadmap  */
/* gate bullet. The cache-semantics tests drive the UI-thread API and      */
/* install pages deterministically (fp_fill simulates the worker's fill,   */
/* so LRU order is exactly the call order); the real worker thread is      */
/* exercised end-to-end by the read-ahead, thrash and write-back tests.    */
/* ---------------------------------------------------------------------- */

#define FP_PAGE_BYTES 4096

/* Page-encoded content: every byte of page k is (uint8_t)(k ^ 0x5A). */
static void fp_page_byte(uint8_t buf[FP_PAGE_BYTES], uint32_t page_no)
{
    memset(buf, (uint8_t)(page_no ^ 0x5A), FP_PAGE_BYTES);
}

/* Write a file of `pages` pages through the HAL — the same path the
 * worker uses — page k encoded with fp_page_byte. */
static int fp_make_file(uint8_t tier, const char *name, uint32_t pages)
{
    hal_storage_part_t part = hal_storage_part_of_tier(tier);
    uint8_t buf[FP_PAGE_BYTES];
    for (uint32_t k = 0; k < pages; k++) {
        fp_page_byte(buf, k);
        if (hal_storage_write_at(part, name, (uint64_t)k * FP_PAGE_BYTES,
                                 buf, FP_PAGE_BYTES) != 0) return -1;
    }
    return 0;
}

static int fp_read_page(uint8_t tier, const char *name, uint32_t page_no,
                        uint8_t buf[FP_PAGE_BYTES])
{
    size_t got = 0;
    if (hal_storage_read_at(hal_storage_part_of_tier(tier), name,
                            (uint64_t)page_no * FP_PAGE_BYTES, buf,
                            FP_PAGE_BYTES, &got) != 0) return -1;
    return got == FP_PAGE_BYTES ? 0 : -2;
}

/* Drain completions while waiting: the done queue is 32 deep and the
 * worker yields into a full one — a wait that never ticks would wedge
 * itself (and the worker) on the thrash test's 100 fetches. */
static bool fp_wait_idle(int max_ms)
{
    for (int i = 0; i < max_ms * 2; i++) {
        if (dp_io_done_ready()) dp_kernel_tick();
        if (dp_io_idle()) return true;
        usleep(500);
    }
    return false;
}

/* Wait (bounded) for one page to become resident (VALID or DIRTY). */
static bool fp_wait_resident(uint32_t sid, uint32_t page_no, int max_ms)
{
    for (int i = 0; i < max_ms * 2; i++) {
        if (dp_io_done_ready()) dp_kernel_tick();
        uint32_t slot;
        if (dp_page_cache_find(sid, page_no, &slot)) {
            const dp_page_meta_t *m = dp_page_cache_meta(slot);
            if (m && (m->state == DP_PAGE_STATE_VALID ||
                      m->state == DP_PAGE_STATE_DIRTY)) return true;
        }
        usleep(500);
    }
    return false;
}

/* Deterministic fill: claim via pin(), then install as the worker would.
 * Returns the handle. LRU order is exactly the call order. */
static uint32_t fp_fill(uint8_t app, uint32_t sid, uint8_t tier,
                        uint32_t page_no)
{
    const void *data = NULL;
    uint32_t handle = 0;
    bool claimed = false;
    dp_page_status_t st = dp_page_cache_pin(app, 0, sid, tier, page_no,
                                            &data, &handle, &claimed);
    CHECK(st == DP_PAGE_LOADING && claimed, "f3: fill claims a slot");
    dp_page_cache_install(dp_page_handle_slot(handle), app, sid, page_no, true);
    return handle;
}

static void fp_open(uint8_t tier, uint8_t app, const char *path,
                    uint16_t generation, uint32_t *sid)
{
    dp_stream_desc_t desc = {0};
    desc.tier = tier;
    desc.owner_app = app;
    desc.generation = generation;
    snprintf(desc.path, sizeof desc.path, "%s", path);
    CHECK(dp_stream_open(&desc, sid) == 0, "f3: stream opens");
}

/* 1. The hit/miss/loading transition, pin/unpin, dirty marking, and the
 *    failed fetch returning its claim. */
void test_f3_cache_transitions(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");

    /* Quotas are wired from the manifests at init (Rule K5). */
    CHECK(dp_page_cache_quota(DP_APP_MESSAGING) == 128,
          "f3: Messaging quota is its manifest's 128");
    CHECK(dp_page_cache_quota(DP_APP_CALLS) == 16,
          "f3: Calls quota is its manifest's 16");
    CHECK(dp_page_cache_quota(DP_APP_TRANSIT) == 64,
          "f3: Transit quota is its manifest's 64");
    CHECK(dp_page_cache_quota(DP_APP_SYSTEM) == 0,
          "f3: System holds no pages");

    dp_page_cache_app_reset(DP_APP_MESSAGING);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_transitions.bin", 0, &sid);

    const void *data = NULL;
    uint32_t handle = 0;
    bool claimed = false;

    /* Miss: the claim IS the reservation — LOADING, claimed, no data. */
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 7,
                            &data, &handle, &claimed) == DP_PAGE_LOADING &&
          claimed && data == NULL && handle != 0,
          "f3: miss claims a slot and reports LOADING");
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 1,
          "f3: the claim reserves quota while in flight");

    /* A second pin while the fetch is in flight: LOADING again, but NOT
     * a new claim — the worker fetches the page exactly once. */
    uint32_t handle2 = 0;
    bool claimed2 = true;
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 7,
                            &data, &handle2, &claimed2) == DP_PAGE_LOADING &&
          !claimed2 && handle2 == handle,
          "f3: in-flight page is never double-claimed");

    /* The worker fills it: install -> VALID -> the next pin is a hit. */
    dp_page_cache_install(dp_page_handle_slot(handle), DP_APP_MESSAGING, sid, 7, true);
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 7,
                            &data, &handle, &claimed) == DP_PAGE_OK &&
          data != NULL,
          "f3: hit pins in O(1) and exposes the window");
    CHECK(dp_page_cache_meta(dp_page_handle_slot(handle))->pin_count == 1,
          "f3: hit pins once");
    dp_page_cache_release(handle);
    CHECK(dp_page_cache_meta(dp_page_handle_slot(handle))->pin_count == 0,
          "f3: release unpins");

    /* Dirty marking needs a live pin, and flips VALID -> DIRTY. The dirty
     * page queues on the cache's dirty list; drain it the way the worker
     * would (this test drives the cache API directly). */
    dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 7,
                      &data, &handle, &claimed);
    dp_page_cache_mark_dirty(handle);
    CHECK(dp_page_cache_meta(dp_page_handle_slot(handle))->state == DP_PAGE_STATE_DIRTY,
          "f3: mark_dirty flips the state");
    dp_page_cache_release(handle);

    /* A failed install returns the claim: quota with it. */
    uint32_t h3 = 0;
    bool c3 = false;
    dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 9,
                      &data, &h3, &c3);
    dp_page_cache_install(dp_page_handle_slot(h3), DP_APP_MESSAGING, sid, 9, false);
    CHECK(!dp_page_cache_has(sid, 9) &&
          dp_page_cache_app_used(DP_APP_MESSAGING) == 1,
          "f3: failed fetch frees the claim");

    /* app_reset: the dirty page queues for write-back BEFORE it frees
     * (never drop a dirty page silently); drain the queue as the worker
     * would, then the cache is clean. */
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 0,
          "f3: app_reset returns the quota");
    uint32_t dslot = 0;
    CHECK(dp_page_cache_take_dirty(&dslot),
          "f3: the dirty page queues for write-back");
    dp_page_cache_flush_done(dslot, true);   /* the write lands */
    CHECK(dp_page_cache_used() == 0,
          "f3: app_reset returns every page and the quota");
    CHECK(dp_stream_close(sid) == 0, "f3: stream closes");
    CHECK(dp_stream_acquire_page(sid, 0, 0, &data, &handle) ==
              DP_PAGE_ERR_NO_STREAM,
          "f3: a closed stream refuses");
}

/* 2. LRU eviction: the least-recently-used UNPINNED page goes; a touched
 *    page survives; a pinned page is never evicted. */
void test_f3_lru_eviction(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_lru.bin", 0, &sid);

    /* Fill to the cap: pages 1..128, install order = LRU order. */
    for (uint32_t p = 1; p <= 128; p++) {
        fp_fill(DP_APP_MESSAGING, sid, DP_TIER_FLASH, p);
    }
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 128,
          "f3: cache holds the app's cap");

    /* Pin page 3 and KEEP the pin: it must survive any eviction. */
    const void *d = NULL;
    uint32_t held = 0;
    bool c = false;
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 3,
                            &d, &held, &c) == DP_PAGE_OK,
          "f3: held page pins");

    /* Touch page 1 (pin+release): its LRU position jumps to newest. */
    uint32_t touched = 0;
    dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 1,
                      &d, &touched, &c);
    dp_page_cache_release(touched);

    /* Page 129 over the cap: the app's own LRU page makes room — page 2
     * (page 1 was touched, page 3 is pinned). */
    uint32_t h = 0;
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 129,
                            &d, &h, &c) == DP_PAGE_LOADING && c,
          "f3: over-cap miss claims by evicting");
    CHECK(!dp_page_cache_has(sid, 2), "f3: LRU page evicted");
    CHECK(dp_page_cache_has(sid, 1), "f3: touched page survives");
    CHECK(dp_page_cache_has(sid, 3), "f3: PINNED page never evicted");
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 128,
          "f3: the cap holds through eviction");

    dp_page_cache_release(held);
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_close(sid);
}

/* 3. Per-app quota and cross-app precedence: with the cache FULL, a
 *    below-cap requester evicts ANOTHER app's LRU page first — a third
 *    app's pages go before the requester's own. */
void test_f3_cross_app_eviction(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");

    /* Temporary wiring so three apps can fill the 256-page cache:
     * 128 + 100 + 28 = 256. Restored at the end of the test. */
    dp_page_cache_set_quota(DP_APP_CALLS, 100, "Calls");
    dp_page_cache_set_quota(DP_APP_TRANSIT, 112, "Transit");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_page_cache_app_reset(DP_APP_CALLS);
    dp_page_cache_app_reset(DP_APP_TRANSIT);

    uint32_t sid_m = 0, sid_c = 0, sid_t = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_xapp.bin", 0, &sid_m);
    fp_open(DP_TIER_FLASH, DP_APP_CALLS, "f3_xapp.bin", 0, &sid_c);
    fp_open(DP_TIER_FLASH, DP_APP_TRANSIT, "f3_xapp.bin", 0, &sid_t);

    for (uint32_t p = 1; p <= 128; p++)
        fp_fill(DP_APP_MESSAGING, sid_m, DP_TIER_FLASH, p);
    for (uint32_t p = 1; p <= 100; p++)
        fp_fill(DP_APP_CALLS, sid_c, DP_TIER_FLASH, p);
    for (uint32_t p = 1; p <= 28; p++)
        fp_fill(DP_APP_TRANSIT, sid_t, DP_TIER_FLASH, p);
    CHECK(dp_page_cache_used() == 256, "f3: cache filled to the brim");

    /* Transit is below its temporary cap and needs a slot with ZERO free
     * pages: the eviction scan prefers another app's LRU page. Messaging
     * filled first, so Messaging's page 1 is the global LRU. */
    const void *d = NULL;
    uint32_t h = 0;
    bool c = false;
    CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid_t, DP_TIER_FLASH, 29,
                            &d, &h, &c) == DP_PAGE_LOADING && c,
          "f3: below-cap miss claims with a full cache");
    CHECK(!dp_page_cache_has(sid_m, 1),
          "f3: another app's LRU page evicted first");
    CHECK(dp_page_cache_has(sid_t, 1) && dp_page_cache_has(sid_c, 1),
          "f3: the requester's and the middle app's pages untouched");

    /* Restore the manifest wiring and clean up. */
    dp_page_cache_set_quota(DP_APP_CALLS, 16, "Calls");
    dp_page_cache_set_quota(DP_APP_TRANSIT, 64, "Transit");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_page_cache_app_reset(DP_APP_CALLS);
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    dp_stream_close(sid_m);
    dp_stream_close(sid_c);
    dp_stream_close(sid_t);
}

/* 4. Read-ahead: a miss with a direction posts page_no + dir * 1..2 on the
 *    worker; the neighbours become resident; dir=0 posts nothing. */
void test_f3_readahead(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "f3_pf.bin", 20) == 0,
          "f3: read-ahead file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_reset_stats();
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_pf.bin", 0, &sid);

    const void *d = NULL;
    uint32_t h = 0;

    /* Miss first: the fetch claims and completes (no read-ahead on a
     * miss — the miss IS the page the caller waits for). */
    CHECK(dp_stream_acquire_page(sid, 5, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: miss on the read-ahead stream");
    CHECK(fp_wait_resident(sid, 5, 4000), "f3: the fetch completes");
    CHECK(fp_wait_idle(8000), "f3: the worker goes idle");
    dp_stream_release_page(h);

    /* The HIT with dir=+1: O(1) pin, then read-ahead of 6 and 7. */
    CHECK(dp_stream_acquire_page(sid, 5, +1, &d, &h) == DP_PAGE_OK,
          "f3: the hit pins in O(1)");
    uint8_t expect[FP_PAGE_BYTES];
    fp_page_byte(expect, 5);
    CHECK(d && memcmp(d, expect, FP_PAGE_BYTES) == 0,
          "f3: page content intact through the worker");
    dp_stream_release_page(h);
    CHECK(fp_wait_idle(8000), "f3: the worker goes idle after the hit");
    dp_stream_stats_t st;
    dp_stream_stats(&st);
    CHECK(st.prefetch_posted >= 2, "f3: read-ahead units posted");
    CHECK(st.prefetch_done >= 2, "f3: read-ahead units fetched");
    CHECK(fp_wait_resident(sid, 6, 2000) && fp_wait_resident(sid, 7, 2000),
          "f3: forward neighbours resident");

    /* A hit with dir=0 posts nothing new. */
    uint32_t posted0 = st.prefetch_posted;
    CHECK(dp_stream_acquire_page(sid, 5, 0, &d, &h) == DP_PAGE_OK,
          "f3: the page is a hit again");
    dp_stream_release_page(h);
    CHECK(dp_stream_acquire_page(sid, 8, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: page 8 miss");
    CHECK(fp_wait_idle(4000), "f3: idle after the dir=0 acquire");
    dp_stream_stats(&st);
    CHECK(st.prefetch_posted == posted0,
          "f3: dir=0 posts no read-ahead");
    dp_stream_release_page(h);

    /* Backward direction: page 12 loads, then a backward hit reads ahead
     * 11 and 10. */
    CHECK(dp_stream_acquire_page(sid, 12, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: page 12 miss");
    CHECK(fp_wait_resident(sid, 12, 4000), "f3: page 12 loads");
    dp_stream_release_page(h);
    CHECK(dp_stream_acquire_page(sid, 12, -1, &d, &h) == DP_PAGE_OK,
          "f3: page 12 hit, backward");
    dp_stream_release_page(h);
    CHECK(fp_wait_idle(8000), "f3: idle after the backward read-ahead");
    CHECK(fp_wait_resident(sid, 11, 2000) && fp_wait_resident(sid, 10, 2000),
          "f3: backward neighbours resident");

    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_close(sid);
}

/* 5. Rule D4: an ejected card is absence, not empty. Cached pages keep
 *    answering from RAM; an uncached SD page refuses with
 *    DP_PAGE_ERR_MEDIA_ABSENT without posting anything; re-insertion
 *    loads normally. */
void test_f3_sd_eject(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    storage_device_sd_insert();   /* a known state, whatever ran before */
    CHECK(fp_make_file(DP_TIER_SD, "f3_sd.bin", 8) == 0,
          "f3: sd file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_reset_stats();
    uint32_t sid = 0;
    fp_open(DP_TIER_SD, DP_APP_MESSAGING, "f3_sd.bin", 0, &sid);

    const void *d = NULL;
    uint32_t h = 0;
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: sd miss");
    CHECK(fp_wait_resident(sid, 0, 4000), "f3: sd page loads");
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_OK && d,
          "f3: sd hit");
    uint8_t expect[FP_PAGE_BYTES];
    fp_page_byte(expect, 0);
    CHECK(memcmp(d, expect, FP_PAGE_BYTES) == 0,
          "f3: sd page content intact");
    dp_stream_release_page(h);

    /* Eject: the cached page is RAM — it keeps answering. */
    storage_device_sd_eject();
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_OK,
          "f3: cached page survives the eject (Rule D4)");
    dp_stream_release_page(h);

    /* The uncached page: absence, immediately, and nothing posted. */
    dp_stream_reset_stats();
    CHECK(dp_stream_acquire_page(sid, 3, 0, &d, &h) ==
              DP_PAGE_ERR_MEDIA_ABSENT,
          "f3: uncached sd page reports absence");
    dp_stream_stats_t st;
    dp_stream_stats(&st);
    CHECK(st.media_absent == 1, "f3: the absence is counted");
    CHECK(dp_io_idle(), "f3: absence posts no work");

    /* Re-insert: the same page loads now. */
    storage_device_sd_insert();
    CHECK(dp_stream_acquire_page(sid, 3, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: re-inserted card loads");
    CHECK(fp_wait_resident(sid, 3, 4000), "f3: re-inserted page resident");
    dp_stream_release_page(h);

    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_close(sid);
}

/* 6. The no-thrash walk: 100 sequential pages (all miss, all LOADING —
 *    nothing blocks), then a 4-page working set walked 25 times. With the
 *    working set fully resident the hit-rate floor is 90% (stated; the
 *    measured rate is ~100%), and the whole walk answers without I/O on
 *    the calling thread. */
void test_f3_thrash_walk(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "f3_walk.bin", 100) == 0,
          "f3: walk file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_reset_stats();
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_walk.bin", 0, &sid);

    const void *d = NULL;
    uint32_t h = 0;

    /* Phase 1: the sequential walk. Messaging's quota (128) holds all 100
     * pages, so every page misses exactly once and nothing evicts. */
    int misses = 0, hits = 0;
#if !__has_feature(address_sanitizer)
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
#endif
    for (uint32_t p = 0; p < 100; p++) {
        dp_page_status_t st = dp_stream_acquire_page(sid, p, 0, &d, &h);
        if (st == DP_PAGE_OK) hits++;
        else if (st == DP_PAGE_LOADING) misses++;
        else CHECK(false, "f3: walk answered OK or LOADING");
        if (st == DP_PAGE_OK) dp_stream_release_page(h);
    }
#if !__has_feature(address_sanitizer)
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long us = (long)((t1.tv_sec - t0.tv_sec) * 1000000L +
                     (t1.tv_nsec - t0.tv_nsec) / 1000);
    CHECK(us < 100000,
          "f3: 100 misses answered without blocking the UI thread");
#endif
    CHECK(misses == 100 && hits == 0,
          "f3: the sequential walk misses exactly once per page");
    CHECK(fp_wait_idle(20000), "f3: the worker catches up");

    /* Phase 2: the 4-page working set, 25 rounds = 100 acquires. Every
     * page is resident, so the floor is 90% hits. */
    int round_hits = 0, round_misses = 0;
#if !__has_feature(address_sanitizer)
    clock_gettime(CLOCK_MONOTONIC, &t0);
#endif
    for (int round = 0; round < 25; round++) {
        for (uint32_t p = 0; p < 4; p++) {
            dp_page_status_t st = dp_stream_acquire_page(sid, p, 0, &d, &h);
            if (st == DP_PAGE_OK) { round_hits++; dp_stream_release_page(h); }
            else if (st == DP_PAGE_LOADING) round_misses++;
            else CHECK(false, "f3: round answered OK or LOADING");
        }
    }
#if !__has_feature(address_sanitizer)
    clock_gettime(CLOCK_MONOTONIC, &t1);
    us = (long)((t1.tv_sec - t0.tv_sec) * 1000000L +
                (t1.tv_nsec - t0.tv_nsec) / 1000);
    CHECK(us < 100000,
          "f3: 100 working-set acquires answer without blocking");
#endif
    double rate = (double)round_hits / 100.0;
    CHECK(rate >= 0.90, "f3: working-set hit rate >= 90% (no thrash)");
    CHECK(round_misses == 0,
          "f3: no working-set page thrashed out");

    dp_page_cache_app_reset(DP_APP_MESSAGING);
    dp_stream_close(sid);
}

/* 7. App teardown: dp_app_free_all() returns the cache to clean — the
 *    dirty page's write-back reaches the medium, streams close, quota
 *    with them. */
void test_f3_app_reset_clean(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "f3_reset.bin", 8) == 0,
          "f3: reset file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    CHECK(dp_kernel_launch(DP_APP_MESSAGING) == 0, "f3: Messaging launches");

    uint16_t gen = (uint16_t)dp_app_generation(DP_APP_MESSAGING);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "f3_reset.bin", gen, &sid);

    const void *d = NULL;
    uint32_t h = 0;
    /* Load page 1, dirty it, change its window. */
    CHECK(dp_stream_acquire_page(sid, 1, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: reset miss");
    CHECK(fp_wait_resident(sid, 1, 4000), "f3: reset page loads");
    CHECK(dp_stream_acquire_page(sid, 1, 0, &d, &h) == DP_PAGE_OK,
          "f3: reset hit");
    uint8_t *w = (uint8_t *)(uintptr_t)d;
    fp_page_byte(w, 1);
    w[0] = 0xA5;   /* a change the write-back must carry */
    dp_stream_dirty_page(h);
    dp_stream_release_page(h);
    /* Page 2 loads clean. */
    CHECK(dp_stream_acquire_page(sid, 2, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: second page miss");
    CHECK(fp_wait_resident(sid, 2, 4000), "f3: second page loads");
    dp_stream_release_page(h);

    /* free_all: the app's pages return; the dirty one queues its
     * write-back on the worker BEFORE anything is freed. */
    dp_app_free_all(DP_APP_MESSAGING);
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 0,
          "f3: free_all releases the quota");
    CHECK(fp_wait_idle(8000), "f3: the write-back completes");
    CHECK(dp_page_cache_used() == 0,
          "f3: the cache is clean after free_all");
    CHECK(!dp_page_cache_has(sid, 1) && !dp_page_cache_has(sid, 2),
          "f3: no page of the app survives");

    /* The dirty page reached the medium — the change is on disk. */
    uint8_t buf[FP_PAGE_BYTES];
    CHECK(fp_read_page(DP_TIER_FLASH, "f3_reset.bin", 1, buf) == 0,
          "f3: page readable after write-back");
    CHECK(buf[0] == 0xA5, "f3: the dirty page was written back");

    /* The app's streams closed with it. */
    CHECK(dp_stream_acquire_page(sid, 1, 0, &d, &h) ==
              DP_PAGE_ERR_NO_STREAM,
          "f3: the app's streams closed with free_all");
    dp_kernel_close(DP_APP_MESSAGING);
}

/* 8. Dirty eviction writes back: with every other page pinned, the only
 *    evictable page is the dirty one — it queues on the write-back ring
 *    and the worker's write reaches the medium. */
void test_f3_dirty_eviction_writeback(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "f3_dirty.bin", 40) == 0,
          "f3: dirty file written");
    dp_page_cache_app_reset(DP_APP_CALLS);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_CALLS, "f3_dirty.bin", 0, &sid);

    /* Fill Calls to its cap (16): pages 1..16. */
    for (uint32_t p = 1; p <= 16; p++) {
        fp_fill(DP_APP_CALLS, sid, DP_TIER_FLASH, p);
    }
    /* Dirty page 1: pin, change, mark, release. */
    const void *d = NULL;
    uint32_t h1 = 0;
    bool c = false;
    CHECK(dp_page_cache_pin(DP_APP_CALLS, 0, sid, DP_TIER_FLASH, 1,
                            &d, &h1, &c) == DP_PAGE_OK,
          "f3: dirty page pins");
    uint8_t *w = (uint8_t *)(uintptr_t)d;
    fp_page_byte(w, 1);
    w[0] = 0x3C;
    dp_page_cache_mark_dirty(h1);
    dp_page_cache_release(h1);
    /* Touch pages 2..16 so page 1 is the LRU. */
    for (uint32_t p = 2; p <= 16; p++) {
        uint32_t t = 0;
        dp_page_cache_pin(DP_APP_CALLS, 0, sid, DP_TIER_FLASH, p,
                          &d, &t, &c);
        dp_page_cache_release(t);
    }

    /* Evict pages 2..16 (the clean LRU runs) with requests 17..31, then
     * pin every resident page so the ONLY evictable page left is the
     * dirty one. */
    uint32_t held[32];
    int n_held = 0;
    for (uint32_t p = 17; p <= 31; p++) {
        uint32_t h = 0;
        CHECK(dp_page_cache_pin(DP_APP_CALLS, 0, sid, DP_TIER_FLASH, p,
                                &d, &h, &c) == DP_PAGE_LOADING && c,
              "f3: eviction chain claims");
        /* The worker fills them (deterministically): they become the
         * cache's VALID pages. */
        dp_page_cache_install(dp_page_handle_slot(h), DP_APP_CALLS, sid, p, true);
    }
    for (uint32_t p = 17; p <= 31; p++) {
        uint32_t h = 0;
        CHECK(dp_page_cache_pin(DP_APP_CALLS, 0, sid, DP_TIER_FLASH, p,
                                &d, &h, &c) == DP_PAGE_OK,
              "f3: resident pages pin");
        held[n_held++] = h;
    }

    /* Request page 32 through the STREAM api: at cap, no unpinned VALID
     * page exists — the dirty page 1 is the only candidate. It queues on
     * the cache's dirty list, and acquire's drain moves it to the
     * write-back ring while the stream still resolves its path. */
    uint32_t h = 0;
    CHECK(dp_stream_acquire_page(sid, 32, 0, &d, &h) == DP_PAGE_LOADING,
          "f3: dirty eviction queues the write-back");

    /* The worker drains the ring: page 1's change reaches the medium. */
    CHECK(fp_wait_idle(8000), "f3: the write-back completes");
    uint8_t buf[FP_PAGE_BYTES];
    CHECK(fp_read_page(DP_TIER_FLASH, "f3_dirty.bin", 1, buf) == 0,
          "f3: page readable after dirty eviction");
    CHECK(buf[0] == 0x3C, "f3: the evicted dirty page was written back");

    for (int i = 0; i < n_held; i++) dp_page_cache_release(held[i]);
    dp_page_cache_app_reset(DP_APP_CALLS);
    CHECK(dp_page_cache_used() == 0, "f3: cache clean after the test");
    dp_stream_close(sid);
}

/* 9. K5: a zero-quota app is refused, and the refusal NAMES the app. */
void test_f3_quota_names_app(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    dp_page_cache_app_reset(DP_APP_SYSTEM);
    dp_stream_reset_stats();
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_SYSTEM, "f3_quota.bin", 0, &sid);
    const void *d = NULL;
    uint32_t h = 0;
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_ERR_QUOTA,
          "f3: the zero-quota app is refused");
    CHECK(strstr(dp_page_cache_last_error(), "System") != NULL,
          "f3: the refusal names the app (K5)");
    dp_stream_stats_t st;
    dp_stream_stats(&st);
    CHECK(st.quota_errors >= 1, "f3: the quota error is counted");
    dp_stream_close(sid);
}

/* 10. The stream table: 16 open streams, the 17th refused; closing one
 *     frees a slot. */
void test_f3_stream_table(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "f3: kernel up");
    uint32_t sids[DP_STREAM_MAX];
    int opened = 0;
    for (int i = 0; i < DP_STREAM_MAX; i++) {
        dp_stream_desc_t desc = {0};
        desc.tier = DP_TIER_FLASH;
        desc.owner_app = DP_APP_MESSAGING;
        desc.generation = 0;
        snprintf(desc.path, sizeof desc.path, "f3_table_%d.bin", i);
        uint32_t sid = 0;
        if (dp_stream_open(&desc, &sid) == 0) {
            sids[opened++] = sid;
        }
    }
    CHECK(opened == DP_STREAM_MAX, "f3: the table holds 16 streams");
    dp_stream_desc_t desc = {0};
    desc.tier = DP_TIER_FLASH;
    desc.owner_app = DP_APP_MESSAGING;
    snprintf(desc.path, sizeof desc.path, "f3_table_x.bin");
    uint32_t sid = 0;
    CHECK(dp_stream_open(&desc, &sid) == -1,
          "f3: the 17th stream is refused");
    CHECK(dp_stream_close(sids[0]) == 0, "f3: a stream closes");
    CHECK(dp_stream_open(&desc, &sid) == 0,
          "f3: the freed slot reopens");
    dp_stream_close(sid);
    for (int i = 1; i < opened; i++) dp_stream_close(sids[i]);
}

/* ---------------------------------------------------------------------- */
/* S2 — B4: dp_page_cache_claim() handed back a 0-based victim index while
 * 0 is also its "no slot" sentinel. A claim landing on slot 0 — the first
 * FREE slot of a fresh cache — was therefore indistinguishable from
 * failure: the caller skipped the read, slot 0 wedged in LOADING forever
 * (a permanent quota leak), and any later acquire of that page deadlocked
 * in DP_PAGE_LOADING. Fix: 1-based slot handle, the convention pin()
 * already speaks (handle 0 = none). These tests drive both claim call
 * sites (run_io's READ_PAGE and run_pending's prefetch) with slot 0 as
 * the first free slot, then acquire the page. */
/* ---------------------------------------------------------------------- */
void test_b4_slot0_claim(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "b4: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "b4_slot0.bin", 4) == 0,
          "b4: file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "b4_slot0.bin", 0, &sid);

    /* Face 1 — the READ_PAGE claim. A fresh cache's first FREE slot IS
     * slot 0: pre-fix the claim returned 0 (the sentinel), so the read
     * reported NO_SLOT and slot 0 wedged in LOADING. */
    CHECK(dp_stream_run_io(DP_STREAM_OP_READ_PAGE, DP_APP_MESSAGING, 0,
                           sid, 0, 0) == DP_STREAM_IO_OK,
          "b4: READ_PAGE of a fresh-cache slot 0 succeeds");
    CHECK(fp_wait_resident(sid, 0, 4000),
          "b4: the slot-0 page becomes resident");

    /* Face 2 — acquiring that same page must answer, never deadlock in
     * DP_PAGE_LOADING (a LOADING slot with no fetch in flight). */
    const void *d = NULL;
    uint32_t h = 0;
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_OK,
          "b4: the slot-0 page answers a later acquire");
    uint8_t expect[FP_PAGE_BYTES];
    fp_page_byte(expect, 0);
    CHECK(d && memcmp(d, expect, FP_PAGE_BYTES) == 0,
          "b4: slot-0 page content intact");
    dp_stream_release_page(h);

    /* Face 3 — the prefetch claim (the worker-side path). Reset first so
     * slot 0 is the first FREE slot again: pre-fix the prefetch counted
     * as skipped and slot 0 leaked into LOADING. */
    dp_stream_close(sid);
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "b4_slot0.bin", 0, &sid);
    CHECK(dp_stream_run_io(DP_STREAM_OP_PREFETCH_PAGE, DP_APP_MESSAGING, 0,
                           sid, 1, 0) == DP_STREAM_IO_OK,
          "b4: prefetch of slot 0 reports OK, not a skip");
    CHECK(fp_wait_resident(sid, 1, 4000),
          "b4: the prefetched slot-0 page becomes resident");
    CHECK(dp_stream_acquire_page(sid, 1, 0, &d, &h) == DP_PAGE_OK,
          "b4: the prefetched page answers an acquire");
    dp_stream_release_page(h);

    /* No quota leak: after the resets the app holds nothing. */
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 0,
          "b4: no quota leaked");
    dp_stream_close(sid);
}

/* ---------------------------------------------------------------------- */
/* S2 — B6: drain_dirty_list() corrupted the flush ring when it was full:
 * it popped an unrelated dirty slot, decremented g_flush_head (an SPSC
 * producer must never move head backwards), and called flush_done() on
 * the wrong slot — write-backs were lost and slots wedged
 * DIRTY+flush_pending forever. Repro: fill Transit's 64-page quota with
 * marker content, dirty every page, queue all 64 on the cache's dirty
 * list, freeze the worker so nothing consumes the ring, then drain once:
 * the 32-deep ring overflows. Post-fix the drain stops at the ring's
 * room; the rest re-drains later and every dirty page still reaches the
 * medium with its content intact.
 * ---------------------------------------------------------------------- */
void test_b6_flush_ring_overflow(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "b6: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "b6_ring.bin", 96) == 0,
          "b6: file written");
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_TRANSIT, "b6_ring.bin", 0, &sid);

    /* Fill Transit to its 64-page cap. Every page carries marker content
     * distinct from the file's fp_page_byte pattern, so a page that
     * never reaches the medium is detectable. mark_dirty() needs a held
     * page (pin_count > 0), so each page is pinned, written, dirtied,
     * released — LRU order stays the fill order. */
    uint32_t handles[64];
    for (uint32_t p = 0; p < 64; p++) {
        fp_fill(DP_APP_TRANSIT, sid, DP_TIER_FLASH, p);
        const void *d = NULL;
        uint32_t h = 0;
        bool c = false;
        CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH, p,
                                &d, &h, &c) == DP_PAGE_OK,
              "b6: the filled page pins");
        uint8_t *w = (uint8_t *)(uintptr_t)d;
        memset(w, (uint8_t)(0xA5 ^ p), FP_PAGE_BYTES);
        dp_page_cache_mark_dirty(h);
        dp_page_cache_release(h);
        handles[p] = h;
    }

    /* Freeze the worker: nothing may consume the ring while we queue
     * and drain — otherwise the corruption is a race, not a state. */
    dp_workers_deinit();

    /* Queue all 64 dirty slots. Queueing happens only at cap, and each
     * queueing pin releases its claim (claimed--) — so after every
     * queue, re-claim with a fresh page to get back to cap. The fresh
     * pages stay LOADING (the frozen worker never fetches them); their
     * slots are skipped by both the FREE scan and the evict scans. */
    const void *d = NULL;
    uint32_t h = 0;
    bool claimed = false;
    uint32_t fresh = 64;
    for (int i = 0; i < 64; i++) {
        dp_page_status_t st = dp_page_cache_pin(DP_APP_TRANSIT, 0, sid,
                                                DP_TIER_FLASH, fresh++,
                                                &d, &h, &claimed);
        CHECK(st == DP_PAGE_LOADING && !claimed,
              "b6: the at-cap pin queues a dirty slot and declines");
        st = dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH,
                               fresh++, &d, &h, &claimed);
        CHECK(st == DP_PAGE_LOADING && claimed,
              "b6: the re-claim holds the cap");
    }

    /* The ring starts empty (the prior tests' write-backs completed). */
    uint32_t head0 = 0, tail0 = 0;
    dp_stream_flush_ring_state(&head0, &tail0);
    CHECK(head0 == tail0, "b6: the flush ring starts empty");

    /* Drain #1: 64 dirty slots against a 32-deep ring. The drain must
     * fill the ring exactly to its room and stop — never free a slot it
     * could not queue, never move head or tail backwards. */
    dp_stream_drain_dirty_now();
    uint32_t head1 = 0, tail1 = 0;
    dp_stream_flush_ring_state(&head1, &tail1);
    CHECK(head1 >= head0 && tail1 >= tail0,
          "b6: head/tail never move backwards across the drain");
    CHECK(head1 - tail1 == 32,
          "b6: the drain stopped exactly at the ring's room (depth 32)");

    /* The worker resumes and flushes the ring. */
    CHECK(dp_workers_init() == 0, "b6: the worker restarts");
    CHECK(fp_wait_idle(8000), "b6: the first 32 write-backs complete");

    /* Drain #2: the remaining 32 dirty slots now fit. */
    dp_stream_drain_dirty_now();
    CHECK(fp_wait_idle(8000), "b6: the remaining write-backs complete");

    /* Integrity: every dirty page reached the medium with its marker —
     * no lost write-back, no wedged slot. */
    uint8_t buf[FP_PAGE_BYTES];
    int mismatches = 0;
    for (uint32_t p = 0; p < 64; p++) {
        if (fp_read_page(DP_TIER_FLASH, "b6_ring.bin", p, buf) != 0) {
            mismatches++;
            continue;
        }
        uint8_t marker = (uint8_t)(0xA5 ^ p);
        for (int i = 0; i < FP_PAGE_BYTES; i++) {
            if (buf[i] != marker) { mismatches++; break; }
        }
    }
    CHECK(mismatches == 0, "b6: every dirty page flushed with its content");

    /* Cleanup: free whatever is still held (pre-fix this leaks wedged
     * DIRTY+flush_pending slots into the next test). */
    dp_stream_close(sid);
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    for (uint32_t p = 0; p < 64; p++) {
        uint32_t slot = handles[p] - 1;
        const dp_page_meta_t *m = dp_page_cache_meta(slot);
        if (m && m->state == DP_PAGE_STATE_DIRTY) {
            dp_page_cache_flush_done(slot, false);   /* wedged: free it */
        }
    }
    CHECK(dp_page_cache_used() == 0, "b6: cache clean after the test");
}

/* ---------------------------------------------------------------------- */
/* S2 — M34: dp_kernel_exclusive_active() was documented "the active app
 * id, or <0 when none" while the implementation is a predicate (0/1).
 * No caller ever wanted the id — dp_kernel_foreground() is the id
 * accessor — so the contract aligns to the predicate. The mismatch is
 * documentary (header vs code); this test locks the predicate semantics
 * so a later "fix" toward the id contract fails here.
 * ---------------------------------------------------------------------- */
void test_m34_exclusive_active_contract(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m34: kernel up");

    CHECK(dp_kernel_exclusive_active() == false,
          "m34: false when no app holds the panel");
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "m34: test app launches");
    CHECK(dp_kernel_exclusive_active() == true,
          "m34: true while the test app holds the panel");
    CHECK(dp_kernel_foreground() == (int)DP_APP_TEST_EXCL,
          "m34: the app id lives in foreground(), not here");

    hal_input_inject_key(HAL_KEY_END, true);
    dp_kernel_tick();
    CHECK(dp_kernel_exclusive_active() == false,
          "m34: false again after END exits exclusive mode");
    dp_kernel_shutdown();
    dp_kernel_init();   /* leave the kernel up for any later consumer */
}

/* ---------------------------------------------------------------------- */
/* S2 — M27: kernel/worker lifecycle gaps. (b) A refused on_open used to
 * leak everything on_open took: the rollback neither returned the
 * arena/SRAM spans nor reset the app's streams, so a refused launch
 * leaked its strip (arena cursor) and its stream slot — 16 refusals
 * filled the 16-deep stream table. */
/* ---------------------------------------------------------------------- */
void test_m27_launch_rollback(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m27: kernel up");
    uint32_t gen0 = dp_app_generation(DP_APP_TEST_EXCL);

    /* One refusal: on_open takes the strip + opens a stream, then
     * refuses. The rollback must return BOTH. */
    dp_app_test_excl_set_refuse_open(true);
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == -1,
          "m27b: a refused on_open fails the launch");
    CHECK(dp_kernel_last_error() != NULL &&
          strstr(dp_kernel_last_error(), "refused") != NULL,
          "m27b: the refusal is named in the last error");
    dp_app_test_excl_set_refuse_open(false);

    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) == 0,
          "m27b: the refused launch left no arena usage");
    CHECK(dp_app_sram_used(DP_APP_TEST_EXCL) == 0,
          "m27b: the refused launch left no SRAM usage");
    CHECK(dp_kernel_foreground() == -1,
          "m27b: the refused launch left no foreground");
    CHECK(dp_kernel_exclusive_active() == false,
          "m27b: the refused launch left no exclusive panel");
    CHECK(dp_app_generation(DP_APP_TEST_EXCL) != gen0,
          "m27b: the refused launch bumped the generation");

    /* Pre-fix each refusal leaked a stream slot: 16 refusals filled the
     * 16-deep table and every later open failed. */
    for (int i = 0; i < 16; i++) {
        dp_app_test_excl_set_refuse_open(true);
        CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == -1,
              "m27b: the refused launch keeps refusing");
    }
    dp_app_test_excl_set_refuse_open(false);
    uint32_t sid = 0;
    dp_stream_desc_t desc = {0};
    desc.tier = DP_TIER_FLASH;
    desc.owner_app = DP_APP_CALLS;
    desc.generation = 0;
    snprintf(desc.path, sizeof desc.path, "m27b-after.bin");
    CHECK(dp_stream_open(&desc, &sid) == 0,
          "m27b: the stream table survives 17 refused launches");
    if (sid) dp_stream_close(sid);

    /* The app launches clean once it stops refusing. */
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0,
          "m27b: the app launches once it stops refusing");
    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) > 0,
          "m27b: the retry's on_open took its strip");
    hal_input_inject_key(HAL_KEY_END, true);
    dp_kernel_tick();
    CHECK(dp_kernel_exclusive_active() == false,
          "m27b: END exited the retry");
    dp_kernel_shutdown();
    dp_kernel_init();   /* leave the kernel up for any later consumer */
}

/* ---------------------------------------------------------------------- */
/* S2 — M27c: dp_app_free_all() freed the app's regions and streams but
 * left the generation alone, so a DIRECT free_all caller (not just
 * dp_kernel_close) left in-flight completions from the old session
 * deliverable to the next one. The zombie contract belongs to free_all. */
/* ---------------------------------------------------------------------- */
void test_m27_free_all_generation(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m27: kernel up");
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "m27: launch");
    uint32_t gen0 = dp_app_generation(DP_APP_TEST_EXCL);

    dp_app_free_all(DP_APP_TEST_EXCL);   /* direct — no close */
    CHECK(dp_app_generation(DP_APP_TEST_EXCL) != gen0,
          "m27c: a direct free_all retires the old generation");
    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) == 0,
          "m27c: free_all returned the arena");
    CHECK(dp_app_sram_used(DP_APP_TEST_EXCL) == 0,
          "m27c: free_all returned the SRAM");

    /* Idempotent contract: a second free_all never moves the generation
     * backwards. */
    uint32_t gen1 = dp_app_generation(DP_APP_TEST_EXCL);
    dp_app_free_all(DP_APP_TEST_EXCL);
    CHECK(dp_app_generation(DP_APP_TEST_EXCL) >= gen1,
          "m27c: a second free_all never moves the generation back");

    /* Close still works on top: launch, close, generation moved once
     * per close (free_all's bump), regions returned. */
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "m27: relaunch");
    uint32_t gen2 = dp_app_generation(DP_APP_TEST_EXCL);
    dp_kernel_close(DP_APP_TEST_EXCL);
    CHECK(dp_app_generation(DP_APP_TEST_EXCL) != gen2,
          "m27c: close still retires the generation");
    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) == 0,
          "m27c: close returned the regions");
    dp_kernel_shutdown();
    dp_kernel_init();   /* leave the kernel up for any later consumer */
}

/* ---------------------------------------------------------------------- */
/* S2 — M27d: the arena/SRAM quotas charged the REQUEST but not the
 * alignment padding the pool actually lost, so an app could overrun its
 * manifest quota by the padding of every aligned allocation. Both
 * allocators now charge what the pool loses: request + padding. */
/* ---------------------------------------------------------------------- */
void test_m27_align_charges_quota(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m27: kernel up");
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "m27: launch");

    /* SRAM: the cursor starts at 0 (init reset; te_open takes arena
     * only). p1 takes 3 B; p2 pads to the 512 boundary, then takes
     * 100 — the pool loses 612 B, so the quota must charge 612, not
     * 103 (the pre-fix charge). */
    uint32_t u0 = dp_app_sram_used(DP_APP_TEST_EXCL);
    void *p1 = dp_app_sram_alloc(DP_APP_TEST_EXCL, 3, 1);
    void *p2 = dp_app_sram_alloc(DP_APP_TEST_EXCL, 100, 512);
    CHECK(p1 && p2, "m27d: the SRAM probe allocations succeed");
    CHECK(dp_app_sram_used(DP_APP_TEST_EXCL) - u0 == 612,
          "m27d: SRAM alignment padding is charged to the quota");

    /* Arena: same rule. te_open's strip left the cursor at strip_end;
     * the 3-byte request charges itself, the 512-aligned request adds
     * its padding on top. The strip is even, so strip_end+3 is odd and
     * can never land on a 512 boundary — the padding is >= 1 B and the
     * charge is strictly more than the pre-fix 103. */
    uint32_t a0 = dp_app_arena_used(DP_APP_TEST_EXCL);
    void *a1 = dp_app_arena_alloc(DP_APP_TEST_EXCL, 3, 1);
    void *a2 = dp_app_arena_alloc(DP_APP_TEST_EXCL, 100, 512);
    CHECK(a1 && a2, "m27d: the arena probe allocations succeed");
    CHECK(dp_app_arena_used(DP_APP_TEST_EXCL) > a0 + 103,
          "m27d: arena alignment padding is charged to the quota");

    hal_input_inject_key(HAL_KEY_END, true);
    dp_kernel_tick();
    dp_kernel_shutdown();
    dp_kernel_init();   /* leave the kernel up for any later consumer */
}

/* ---------------------------------------------------------------------- */
/* S2 — B3: the tick arithmetic behind the scheduler spin. The kernel's
 * pdMS_TO_TICKS is ms * configTICK_RATE_HZ / 1000 (integer division,
 * FreeRTOS projdefs.h). At the old 100 Hz rate a 5 ms (or 1 ms) delay
 * rounded to 0 ticks: vTaskDelay(0) yields and re-runs, so the UI loop
 * and the IO worker spun at 100% and starved the IDLE tasks the watchdog
 * checks. dp_delay_ticks() mirrors the formula and floors to ONE tick;
 * the S3 build pins the same guarantee with a _Static_assert in
 * hal/dp_delay.h. This test pins the arithmetic off-device. */
/* ---------------------------------------------------------------------- */
void test_b3_delay_arithmetic(void)
{
    /* (1) The defect, mirrored: at 100 Hz the kernel's formula rounds a
     *     5 ms and a 1 ms request to 0 ticks. */
    uint64_t raw_5_100 = (uint64_t)5 * 100 / 1000;
    uint64_t raw_1_100 = (uint64_t)1 * 100 / 1000;
    CHECK(raw_5_100 == 0, "b3: 100 Hz rounds a 5 ms delay to 0 ticks (the defect)");
    CHECK(raw_1_100 == 0, "b3: 100 Hz rounds a 1 ms delay to 0 ticks (the defect)");

    /* (2) The fix: at 1000 Hz the same requests are real delays. */
    CHECK(dp_delay_ticks(5, 1000) == 5, "b3: 1000 Hz delays 5 ms in 5 ticks");
    CHECK(dp_delay_ticks(1, 1000) == 1, "b3: 1000 Hz delays 1 ms in 1 tick");
    CHECK(dp_delay_ticks(100, 1000) == 100, "b3: 1000 Hz delays 100 ms in 100 ticks");

    /* (3) The guard: a request that rounds to zero floors to ONE tick —
     *     vTaskDelay never gets 0, whichever rate the kernel runs at. */
    CHECK(dp_delay_ticks(5, 100) == 1, "b3: the guard floors the 0-tick 5 ms request");
    CHECK(dp_delay_ticks(1, 100) == 1, "b3: the guard floors the 0-tick 1 ms request");
    CHECK(dp_delay_ticks(999, 1000) == 999, "b3: a real 999 ms delay is not floored");
    CHECK(dp_delay_ticks(0, 1000) == 1, "b3: a zero request floors to 1 tick");

    /* (4) The guard never returns 0 at any sane rate (sampled). */
    bool never_zero = true;
    static const uint32_t rates[] = {100, 1000, 10000};
    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        for (uint32_t ms = 0; ms <= 50; ms++) {
            if (dp_delay_ticks(ms, rates[r]) < 1) never_zero = false;
        }
    }
    CHECK(never_zero, "b3: the guard never returns 0 ticks at any rate");
}

/* ---------------------------------------------------------------------- */
/* S3a — M18: four page-cache defects (audit item 18).                     */
/*                                                                          */
/* (a) pin() pinned a DIRTY slot whose write-back was already queued        */
/*     (flush_pending), and flush_done() freed it while pin_count > 0 —     */
/*     a pinned page disappeared under its owner.                           */
/* (b) handle = slot + 1 carried no generation: a stale release (including  */
/*     one of a handle returned while the page was still LOADING) unpinned  */
/*     a DIFFERENT owner's page after the slot was re-claimed (ABA).        */
/* (c) take_dirty_for() + flush_done() never decremented g_claimed[app]:    */
/*     dp_stream_close() leaked the app's quota permanently.                */
/* (d) cache_lock() was a raw spinlock — fixed structurally (portMUX on     */
/*     the S3, pthread mutex on host); not host-reproducible, see report.   */
/* ---------------------------------------------------------------------- */

/* (a) Face 1: a DIRTY slot queued for write-back must not be pinnable.
 *     Face 2: flush_done() must not free a slot its owner still pins
 *     (dp_stream_close's take_dirty_for does not check pins). */
void test_m18a_dirty_flush_pin(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m18a: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "m18a.bin", 8) == 0,
          "m18a: file written");
    /* A private one-page quota so the at-cap path is one page deep.
     * Restored at the end: every other test reads the manifest quota. */
    dp_page_cache_set_quota(DP_APP_TRANSIT, 1, "Transit-test");
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_TRANSIT, "m18a.bin", 0, &sid);

    /* Page 0: claim, install, dirty, release — DIRTY and unpinned. */
    fp_fill(DP_APP_TRANSIT, sid, DP_TIER_FLASH, 0);
    const void *d = NULL;
    uint32_t hp = 0;
    bool c = false;
    CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH, 0,
                            &d, &hp, &c) == DP_PAGE_OK,
          "m18a: the dirty page pins for marking");
    memset((void *)d, 0xCD, 64);
    dp_page_cache_mark_dirty(hp);
    dp_page_cache_release(hp);
    CHECK(dp_page_cache_app_used(DP_APP_TRANSIT) == 1, "m18a: quota held");

    /* At cap: a miss evicts the DIRTY page — it queues for write-back
     * (flush_pending) and the miss answers DP_PAGE_LOADING. */
    const void *d1 = NULL;
    uint32_t h1 = 0;
    bool c1 = false;
    CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH, 1,
                            &d1, &h1, &c1) == DP_PAGE_LOADING,
          "m18a: the at-cap miss queues the dirty eviction");
    CHECK(!c1, "m18a: the queued-dirty retry claims nothing");

    /* THE DEFECT (face 1): the page just queued for write-back is
     * DIRTY + flush_pending. Pre-fix pin()'s hit path pinned it anyway
     * (pin_count++) and handed back a data window the worker is about
     * to write back — and flush_done() then freed the slot under the
     * owner's pin (face 2 below). */
    const void *d2 = NULL;
    uint32_t h2 = 0;
    bool c2 = false;
    dp_page_status_t st = dp_page_cache_pin(DP_APP_TRANSIT, 0, sid,
                                            DP_TIER_FLASH, 0,
                                            &d2, &h2, &c2);
    CHECK(st != DP_PAGE_OK,
          "m18a: a flush_pending page must not pin (retry on completion)");
    CHECK(!c2, "m18a: no claim on the refused pin");

    /* The queued slot has no owner now, so flush_done frees it. */
    uint32_t slot0;
    CHECK(dp_page_cache_find(sid, 0, &slot0), "m18a: page 0 still findable");
    dp_page_cache_flush_done(slot0, true);
    CHECK(dp_page_cache_meta(slot0)->state == DP_PAGE_STATE_FREE,
          "m18a: the unpinned queued slot frees on flush_done");

    /* Face 2 — the deferred free: a page the owner STILL PINS must
     * survive flush_done. dp_stream_close's force-flush (take_dirty_for)
     * does not check pins, so a pinned DIRTY page reaches the worker. */
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    const void *d3 = NULL;
    uint32_t h3 = 0;
    bool c3 = false;
    CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH, 0,
                            &d3, &h3, &c3) == DP_PAGE_LOADING,
          "m18a: fresh claim for the pinned-dirty page");
    dp_page_cache_install(dp_page_handle_slot(h3), DP_APP_TRANSIT, sid, 0, true);
    const void *d4 = NULL;
    uint32_t h4 = 0;
    bool c4 = false;
    CHECK(dp_page_cache_pin(DP_APP_TRANSIT, 0, sid, DP_TIER_FLASH, 0,
                            &d4, &h4, &c4) == DP_PAGE_OK,
          "m18a: the resident page pins");
    dp_page_cache_mark_dirty(h4);
    /* The owner keeps h4 while the stream closes: the write-back runs
     * and flush_done() must NOT free the slot under the pin. */
    dp_stream_close(sid);
    CHECK(fp_wait_idle(4000), "m18a: the worker drains the write-back");
    uint32_t slotA = 0;
    CHECK(dp_page_cache_find(sid, 0, &slotA),
          "m18a: the pinned dirty page survives flush_done");
    const dp_page_meta_t *mA = dp_page_cache_meta(slotA);
    CHECK(mA && mA->pin_count == 1,
          "m18a: the owner's pin is intact after the write-back");
    CHECK(mA && mA->state == DP_PAGE_STATE_DIRTY,
          "m18a: the page stays resident (DIRTY) for its owner");
    dp_page_cache_release(h4);
    dp_page_cache_app_reset(DP_APP_TRANSIT);
    dp_page_cache_set_quota(DP_APP_TRANSIT, 64, "Transit");
}

/* (b) The generation-less handle: Messaging claims slot S, dies (the
 *     slot frees), Calls re-claims the SAME slot and pins it. Messaging's
 *     stale handle — same slot number, different owner — must not unpin
 *     (or dirty) Calls' page. */
void test_m18b_stale_handle_aba(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m18b: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "m18b.bin", 4) == 0,
          "m18b: file written");
    CHECK(fp_make_file(DP_TIER_FLASH, "m18b_c.bin", 4) == 0,
          "m18b: second file written");
    /* Empty the cache completely so the ABA precondition (both apps
     * land on the SAME slot — the first FREE one) is deterministic. */
    for (uint8_t a = 0; a < DP_APP__COUNT; a++) {
        dp_page_cache_app_reset(a);
    }
    uint32_t sid_m = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "m18b.bin", 0, &sid_m);

    /* Messaging claims a slot for its page 0 (miss -> LOADING handle). */
    const void *d = NULL;
    uint32_t h_m = 0;
    CHECK(dp_stream_acquire_page(sid_m, 0, 0, &d, &h_m) == DP_PAGE_LOADING,
          "m18b: the miss claims a slot");
    CHECK(h_m != 0, "m18b: the claim hands back a handle");
    CHECK(fp_wait_resident(sid_m, 0, 4000), "m18b: the fetch lands");

    /* Messaging goes away: stream closed, app reset — the slot goes
     * FREE but h_m lives on in dead hands. */
    dp_stream_close(sid_m);
    dp_page_cache_app_reset(DP_APP_MESSAGING);

    /* Calls re-claims the freed slot for its own page 0 and pins it. */
    uint32_t sid_c = 0;
    fp_open(DP_TIER_FLASH, DP_APP_CALLS, "m18b_c.bin", 0, &sid_c);
    const void *d2 = NULL;
    uint32_t h_c = 0;
    CHECK(dp_stream_acquire_page(sid_c, 0, 0, &d2, &h_c) == DP_PAGE_LOADING,
          "m18b: Calls claims the freed slot");
    CHECK(fp_wait_resident(sid_c, 0, 4000), "m18b: Calls' fetch lands");
    const void *d3 = NULL;
    uint32_t h_c2 = 0;
    CHECK(dp_stream_acquire_page(sid_c, 0, 0, &d3, &h_c2) == DP_PAGE_OK,
          "m18b: Calls pins its page");
    /* The ABA precondition: both handles name the SAME slot. */
    CHECK((h_m & 0xFFu) == (h_c & 0xFFu),
          "m18b: the stale handle and the live claim name one slot");

    /* THE DEFECT: the stale release. Pre-fix release() trusts slot+1
     * blindly and decrements Calls' pin_count — the new owner's page is
     * unpinned under it and evictable mid-read. */
    dp_stream_release_page(h_m);
    uint32_t slot;
    CHECK(dp_page_cache_find(sid_c, 0, &slot), "m18b: Calls' page findable");
    const dp_page_meta_t *m = dp_page_cache_meta(slot);
    CHECK(m && m->pin_count == 1,
          "m18b: the stale handle did not unpin the new owner");

    /* The same stale handle must not dirty the new owner's page either. */
    dp_page_cache_mark_dirty(h_m);
    const dp_page_meta_t *m2 = dp_page_cache_meta(slot);
    CHECK(m2 && m2->state == DP_PAGE_STATE_VALID,
          "m18b: the stale handle did not dirty the new owner");

    dp_stream_release_page(h_c2);
    dp_stream_close(sid_c);
    dp_page_cache_app_reset(DP_APP_CALLS);
    dp_page_cache_app_reset(DP_APP_MESSAGING);
}

/* ---------------------------------------------------------------------- */
/* S7c/N2 (BLOCKER): the handle packed slot+1 (range 1..256) into 8 bits,   */
/* so slot 255 encoded a low byte of 0x00: dp_page_handle_slot() returned   */
/* 0xFFFFFFFF and release()/mark_dirty() decoded slot 0 and returned        */
/* silently — the cache's last slot wedged in LOADING forever and its page  */
/* could never be unpinned or dirtied. Fix: a 9-bit slot field (slot+1 in   */
/* 1..256) and a 23-bit generation; the 0 sentinel stays unambiguous        */
/* because slot+1 >= 1 always.                                              */
/* ---------------------------------------------------------------------- */
void test_n2_handle_slot255_sweep(void)
{
    /* Every slot in the cache round-trips through the encoding. */
    for (uint32_t s = 0; s < DP_PAGE_CACHE_PAGES; s++) {
        uint32_t h = dp_page_handle_encode(0x1234u, s);
        CHECK(h != 0, "n2: every encoded handle is non-zero (sentinel safe)");
        CHECK(dp_page_handle_slot(h) == s,
              "n2: every slot round-trips through the handle");
        CHECK(dp_page_handle_matches(h, 0x1234u),
              "n2: the handle matches its own generation");
        CHECK(!dp_page_handle_matches(h, 0x1235u),
              "n2: a bumped generation does not match");
    }
    /* The last slot with a full-width generation: the slot field must
     * not collide with the generation bits. */
    uint32_t h = dp_page_handle_encode(0xFFFFFFFFu, DP_PAGE_CACHE_PAGES - 1);
    CHECK(h != 0 && dp_page_handle_slot(h) == DP_PAGE_CACHE_PAGES - 1,
          "n2: slot 255 survives a full-width generation");
    /* Generation-wrap arithmetic (documented in dp_page_cache.h): the
     * handle carries gen mod 2^23, so a stale handle can alias a new
     * occupant only after 2^23 = 8,388,608 re-claims of the same slot. */
    CHECK(dp_page_handle_matches(h, 0x7FFFFFu),
          "n2: the generation aliases mod 2^23 (the documented wrap)");
    CHECK(!dp_page_handle_matches(h, 0x000000u),
          "n2: a different generation mod 2^23 does not match");
}

void test_n2_page_cache_slot255(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "n2: kernel up");
    /* Widen Messaging's quota beyond the cache so 256 claims fit; the
     * manifest value (128) is restored at the end. */
    dp_page_cache_set_quota(DP_APP_MESSAGING, 256, "Messaging");
    for (uint8_t a = 0; a < DP_APP__COUNT; a++) {
        dp_page_cache_app_reset(a);
    }

    /* Fill slots 0..254 (the miss path scans for the first FREE slot),
     * then the 256th claim must land on slot 255 specifically. */
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES - 1; i++) {
        fp_fill(DP_APP_MESSAGING, 0x4E320000u + i, DP_TIER_FLASH, (uint8_t)i);
    }
    CHECK(dp_page_cache_used() == DP_PAGE_CACHE_PAGES - 1,
          "n2: 255 slots filled");
    uint32_t h255 = fp_fill(DP_APP_MESSAGING, 0x4E32FFu, DP_TIER_FLASH, 255);
    CHECK(dp_page_handle_slot(h255) == DP_PAGE_CACHE_PAGES - 1,
          "n2: the 256th claim decodes to slot 255");
    CHECK(dp_page_cache_state(DP_PAGE_CACHE_PAGES - 1) == DP_PAGE_STATE_VALID,
          "n2: slot 255 holds the 256th page");

    /* A hit pin hands out a working handle. */
    const void *d = NULL;
    uint32_t h = 0;
    bool claimed = true;
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, 0x4E32FFu, DP_TIER_FLASH, 255,
                            &d, &h, &claimed) == DP_PAGE_OK && !claimed,
          "n2: the slot-255 page pins on a hit");
    CHECK(dp_page_cache_meta(DP_PAGE_CACHE_PAGES - 1)->pin_count == 1,
          "n2: the hit pinned once");

    /* release() must decode slot 255. Pre-fix: low byte 0 -> silent
     * no-op, the pin wedged at 1 and the slot could never free. */
    dp_page_cache_release(h);
    CHECK(dp_page_cache_meta(DP_PAGE_CACHE_PAGES - 1)->pin_count == 0,
          "n2: release unpins the slot-255 page");

    /* mark_dirty() must decode slot 255 too. */
    dp_page_cache_pin(DP_APP_MESSAGING, 0, 0x4E32FFu, DP_TIER_FLASH, 255,
                      &d, &h, &claimed);
    dp_page_cache_mark_dirty(h);
    CHECK(dp_page_cache_meta(DP_PAGE_CACHE_PAGES - 1)->state == DP_PAGE_STATE_DIRTY,
          "n2: mark_dirty flips the slot-255 page");

    /* A handle from an earlier occupancy must not touch a re-claim of
     * the same slot — the 9-bit field keeps the generation check whole. */
    uint32_t stale = h;
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    uint32_t ds = 0;
    while (dp_page_cache_take_dirty(&ds)) {
        dp_page_cache_flush_done(ds, true);
    }
    CHECK(dp_page_cache_used() == 0, "n2: app_reset drains the cache");
    for (uint32_t i = 0; i < DP_PAGE_CACHE_PAGES - 1; i++) {
        fp_fill(DP_APP_MESSAGING, 0x4E330000u + i, DP_TIER_FLASH, (uint8_t)i);
    }
    uint32_t h255b = fp_fill(DP_APP_MESSAGING, 0x4E33FFu, DP_TIER_FLASH, 255);
    CHECK(dp_page_handle_slot(h255b) == DP_PAGE_CACHE_PAGES - 1 &&
          h255b != h255,
          "n2: slot 255 re-claims with a fresh handle");
    dp_page_cache_install(DP_PAGE_CACHE_PAGES - 1, DP_APP_MESSAGING,
                          0x4E33FFu, 255, true);
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, 0x4E33FFu, DP_TIER_FLASH, 255,
                            &d, &h, &claimed) == DP_PAGE_OK,
          "n2: the re-claimed slot-255 page pins");
    dp_page_cache_release(stale);   /* the earlier occupancy's handle */
    CHECK(dp_page_cache_meta(DP_PAGE_CACHE_PAGES - 1)->pin_count == 1,
          "n2: the stale handle did not unpin the new occupant");
    dp_page_cache_release(h);

    /* Teardown: drain, restore the manifest quota. */
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    while (dp_page_cache_take_dirty(&ds)) {
        dp_page_cache_flush_done(ds, true);
    }
    dp_page_cache_set_quota(DP_APP_MESSAGING, 128, "Messaging");
    CHECK(dp_page_cache_used() == 0, "n2: the cache is clean afterwards");
}

/* (c) dp_stream_close() force-flushes the stream's dirty pages through
 *     take_dirty_for() + the worker's flush. Pre-fix neither decremented
 *     g_claimed[app]: the slot freed but the quota charge was permanent —
 *     a long session slowly loses Messaging's 128 pages. */
void test_m18c_close_dirty_quota(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m18c: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "m18c.bin", 4) == 0,
          "m18c: file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "m18c.bin", 0, &sid);

    fp_fill(DP_APP_MESSAGING, sid, DP_TIER_FLASH, 0);
    const void *d = NULL;
    uint32_t hp = 0;
    bool c = false;
    CHECK(dp_page_cache_pin(DP_APP_MESSAGING, 0, sid, DP_TIER_FLASH, 0,
                            &d, &hp, &c) == DP_PAGE_OK, "m18c: pins");
    memset((void *)d, 0x5A, 64);
    dp_page_cache_mark_dirty(hp);
    dp_page_cache_release(hp);
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 1, "m18c: quota held");

    /* Close: take_dirty_for queues the write-back with a path snapshot;
     * the worker writes it and flush_done frees the slot. */
    dp_stream_close(sid);
    CHECK(fp_wait_idle(4000), "m18c: the worker drains the write-back");

    uint32_t slot;
    CHECK(!dp_page_cache_find(sid, 0, &slot),
          "m18c: the flushed slot frees");
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 0,
          "m18c: no quota leaked on stream close");
    /* The write-back really landed (marker content on the medium). */
    uint8_t buf[FP_PAGE_BYTES];
    CHECK(fp_read_page(DP_TIER_FLASH, "m18c.bin", 0, buf) == 0,
          "m18c: the page reads back");
    CHECK(buf[0] == 0x5A, "m18c: the write-back landed on the medium");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
}

/* ---------------------------------------------------------------------- */
/* S3a — M19(b): a stream closed while a fetch sits in g_pend.             */
/* Pre-fix dp_stream_run_pending() returned early when resolve(sid) was    */
/* NULL — WITHOUT failing the claimed slot — so the page wedged in LOADING */
/* forever and the app's quota leaked with it. The worker is stopped for   */
/* the test (dp_workers_deinit) so the queued fetch provably runs after    */
/* the close: the test plays the worker by hand, the exact code path the   */
/* worker runs. M19(a) — the g_streams[] race itself — is fixed by the     */
/* pending snapshot + the registry lock; the stress harness hammers it.    */
/* ---------------------------------------------------------------------- */
void test_m19b_closed_stream_fetch_no_leak(void)
{
    hal_display_init();
    CHECK(dp_kernel_init() == 0, "m19b: kernel up");
    CHECK(fp_make_file(DP_TIER_FLASH, "m19b.bin", 4) == 0,
          "m19b: file written");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
    /* Stop the worker so the queued fetch cannot run before the close. */
    dp_workers_deinit();
    uint32_t sid = 0;
    fp_open(DP_TIER_FLASH, DP_APP_MESSAGING, "m19b.bin", 0, &sid);
    const void *d = NULL;
    uint32_t h = 0;
    CHECK(dp_stream_acquire_page(sid, 0, 0, &d, &h) == DP_PAGE_LOADING,
          "m19b: the miss claims a slot");
    CHECK(dp_page_cache_used() == 1, "m19b: the slot is LOADING");
    CHECK(!dp_stream_pending_empty(), "m19b: the fetch is queued");

    /* The stream closes BEFORE the worker runs the fetch. */
    dp_stream_close(sid);

    /* THE DEFECT: run_pending() returned early on the dead sid without
     * installing/failing the slot. Run the worker's step by hand. */
    dp_stream_pending_t p;
    int status = 0;
    CHECK(dp_stream_take_pending(&p), "m19b: the fetch is still queued");
    dp_stream_run_pending(&p, &status);

    CHECK(status != DP_STREAM_IO_OK,
          "m19b: the closed-stream fetch resolves as a failure");
    CHECK(dp_page_cache_used() == 0,
          "m19b: no LOADING slot leaked");
    CHECK(dp_page_cache_app_used(DP_APP_MESSAGING) == 0,
          "m19b: no quota leaked");

    /* Bring the worker back for the rest of the suite. */
    CHECK(dp_workers_init() == 0, "m19b: worker back up");
    dp_page_cache_app_reset(DP_APP_MESSAGING);
}

/* ---------------------------------------------------------------------- */
/* S3a — B8: msg_store flushes sealed/evicted pages straight to the medium */
/* (hal_storage_write_at), bypassing dp_page_cache with no invalidation:   */
/* a partially-cached page that is later re-sealed and flushed serves      */
/* STALE data (missing the new messages) until it is evicted by luck.      */
/*                                                                          */
/* Shape: evict a 5-message chat (page 0 -> SD) -> read the window so page */
/* 0 enters the cache -> append 7 more (staging re-derives page 0: 5+7) -> */
/* a 13th append seals the full page (12 records) -> service_sync writes   */
/* it to SD (the flush path) -> re-acquire the window. Pre-fix the cache   */
/* still holds the 5-record copy: the window shows 6 records (5 stale +    */
/* the one staging record). Post-fix the flush invalidated the cached      */
/* copy: all 13 records appear.                                             */
/* ---------------------------------------------------------------------- */

/* Wait (bounded) for the store's page-cache entry to become resident. */
static bool b8_wait_cached(int max_ms)
{
    for (int i = 0; i < max_ms * 2; i++) {
        if (dp_io_done_ready()) dp_kernel_tick();
        for (uint32_t s = 0; s < DP_PAGE_CACHE_PAGES; s++) {
            const dp_page_meta_t *m = dp_page_cache_meta(s);
            if (m && m->owner_app == DP_MSG_STORE_APP &&
                (m->state == DP_PAGE_STATE_VALID ||
                 m->state == DP_PAGE_STATE_DIRTY)) {
                return true;
            }
        }
        usleep(500);
    }
    return false;
}

static void b8_append(chat_uid_t cid, int i)
{
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    char id[DP_MSG_ID_LEN], body[32];
    snprintf(id, sizeof id, "b8-%04d", i);
    snprintf(body, sizeof body, "message %d", i);
    in.ts = 1730000000u + (uint32_t)i * 7u;
    snprintf(in.id, sizeof in.id, "%s", id);
    in.body = body;
    in.ack = UI_MSG_ACK_READ;
    uint32_t seq = 0;
    int rc = msg_store_append(cid, &in, &seq);
    if (rc != 0) {
        msg_store_service_sync();   /* the worker caught up */
        rc = msg_store_append(cid, &in, &seq);
    }
    CHECK(rc == 0, "b8: the append lands");
}

void test_b8_cache_stale_after_flush(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("b8", "B8 chat");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("b8");
    CHECK(cid != 0, "b8: the chat exists");

    /* 5 messages, then evict the chat under stage pressure so page 0
     * (5 records) reaches the SD card through the eviction ring. */
    for (int i = 0; i < 5; i++) b8_append(cid, i);
    for (int f = 0; f < 15; f++) {
        char id[16];
        snprintf(id, sizeof id, "b8f-%02d", f);
        tr_event_t fe = ev_chat(id, id);
        sync_apply(&fe);
        chat_uid_t fcid = model_chat_uid_by_id(id);
        CHECK(fcid != 0, "b8: the filler chat exists");
        b8_append(fcid, f);
    }
    /* The 17th chat evicts b8 (the staging LRU): its active page 0 is
     * detached into the eviction ring. */
    tr_event_t ge = ev_chat("b8fill", "B8 filler");
    sync_apply(&ge);
    chat_uid_t gcid = model_chat_uid_by_id("b8fill");
    CHECK(gcid != 0, "b8: the evicting chat exists");
    b8_append(gcid, 900);
    msg_store_service_sync();   /* the eviction ring writes page 0 to SD */

    /* Read the window: page 0 enters the cache (5 records). S6/M20a: the
     * window is non-blocking — the test's pump (test_acquire_window)
     * drives the fetch to completion. */
    static DP_BIG_BSS dp_msg_window_t w;
    dp_win_status_t ws = test_acquire_window(cid, 0, 24, &w);
    CHECK(ws == DP_WIN_OK && w.count == 5,
          "b8: the first window shows the 5 evicted messages");
    msg_store_release_window(&w);
    CHECK(b8_wait_cached(4000), "b8: page 0 becomes cache-resident");

    /* 7 more messages: staging re-derives page 0 FROM the SD card
     * (5 records) and appends 7 — 12 records in the active page. */
    for (int i = 5; i < 12; i++) b8_append(cid, i);
    /* A 13th append seals the full page 0 (12 records) and starts page 1;
     * service_sync then writes page 0 to SD — THE FLUSH PATH. Pre-fix it
     * never told the cache. */
    b8_append(cid, 12);
    msg_store_service_sync();

    /* Re-acquire: the newest window (seq <= 13) spans page 1 (staging:
     * record 13) and page 0. Pre-fix page 0 comes from the stale cache
     * (5 records): the window shows 6. Post-fix the flush invalidated
     * the cached copy and the page re-reads from the medium: 13. */
    ws = test_acquire_window(cid, 0, 24, &w);
    CHECK(ws == DP_WIN_OK, "b8: the re-acquired window is complete");
    CHECK(w.count == 13,
          "b8: all 13 messages appear after the flush (no stale cache)");
    CHECK(w.first_seq == 1 && w.last_seq == 13,
          "b8: the window spans seq 1..13");
    msg_store_release_window(&w);

    /* Cleanup: drop the store's streams and cache pages so the next test
     * starts clean. */
    dp_page_cache_app_reset(DP_MSG_STORE_APP);
}

#if !__has_feature(address_sanitizer)
static int g_kt_timer_fires;
static void kt_timer_cb(lv_timer_t *t) { (void)t; g_kt_timer_fires++; }

void test_kernel_exclusive_ui_integration(void)
{
    test_shell_ensure_init();

    /* A real LVGL timer: it fires normally, stops firing while the panel is
     * exclusive, and resumes after the exit. lv_timer_enable(false) pauses
     * the WHOLE dispatch — chrome timers, the wallpaper loop, animations —
     * while every widget tree stays exactly as it was (pause, never
     * destroy), so resume is exact. */
    g_kt_timer_fires = 0;
    lv_timer_t *t = lv_timer_create(kt_timer_cb, 5, NULL);
    CHECK(t != NULL, "ui: test timer created");
    for (int i = 0; i < 50 && g_kt_timer_fires == 0; i++) {
        usleep(2000);
        lv_timer_handler();
    }
    CHECK(g_kt_timer_fires > 0, "ui: timer fires when not paused");

    /* Case A (roadmap gate): from HOME, END resumes UI_SCREEN_HOME. */
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_HOME, "ui: at HOME before exclusive");
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "ui: test app launches");
    CHECK(dp_kernel_exclusive_active() != 0, "ui: exclusive mode active");

    g_kt_timer_fires = 0;
    for (int i = 0; i < 10; i++) {
        usleep(2000);
        lv_timer_handler();
    }
    CHECK(g_kt_timer_fires == 0, "ui: no LVGL timer fires in exclusive mode");

    /* END through the real iteration: the kernel traps it, exits in one
     * tick, and the shell is back on HOME — one 16.6 ms frame, inside the
     * roadmap's <= 32 ms bound. */
    hal_input_inject_key(HAL_KEY_END, true);
    ui_shell_run_iteration();
    CHECK(dp_kernel_exclusive_active() == 0, "ui: END exited exclusive mode");
    CHECK(ui_shell_screen() == UI_SCREEN_HOME,
          "ui: END resumed UI_SCREEN_HOME (roadmap gate)");

    g_kt_timer_fires = 0;
    for (int i = 0; i < 50 && g_kt_timer_fires == 0; i++) {
        usleep(2000);
        lv_timer_handler();
    }
    CHECK(g_kt_timer_fires > 0, "ui: timers resume after exclusive exit");

    /* Case B: the PREVIOUS screen comes back — not always HOME. */
    ui_shell_request_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST, "ui: at CHATLIST");
    CHECK(dp_kernel_launch(DP_APP_TEST_EXCL) == 0, "ui: test app launches (B)");
    hal_input_inject_key(HAL_KEY_END, true);
    ui_shell_run_iteration();
    CHECK(ui_shell_screen() == UI_SCREEN_CHATLIST,
          "ui: exclusive exit restored the previous screen");

    lv_timer_delete(t);
    dp_kernel_shutdown();
    dp_kernel_init();   /* leave the kernel up for any later consumer */
}
#endif
