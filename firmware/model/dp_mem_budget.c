/*
 * dp_mem_budget.c — the region-tagged allocator and budget tracker.
 *
 * One heap call per tracked request; the region is chosen by the same rule
 * the device enforces (ALWAYSINTERNAL=256), so the desktop number is a
 * faithful model of the chip. On the chip the region is also where the memory
 * actually lives: every request is allocated through heap_caps_malloc with
 * the matching MALLOC_CAP_* capability, so a tracked byte really is served
 * from the region it is booked to. This file also defines the five LVGL core
 * functions the custom-allocator path needs (LV_STDLIB_CUSTOM), so the model
 * boundary is the only thing that knows both the hardware rule and the LVGL
 * seam.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(ESP_PLATFORM) && !defined(__EMSCRIPTEN__)
#include <execinfo.h>   /* backtrace: the host-only [app-alloc] trace */
#endif

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"   /* heap_caps_malloc: the region is real on chip */
#include "freertos/portmacro.h"
#else
#include <pthread.h>
#endif

#include "lvgl.h"   /* lv_mem_monitor_t for lv_mem_monitor_core() */

#include "model/dp_mem_budget.h"

/* 32-byte header on every target: 4 x uint32_t + size_t + padding. A 32-B
 * header keeps the payload at offset 32 (a multiple of 16) on every arch,
 * so payloads are 16-byte aligned in practice (host malloc) instead of the
 * 4-byte alignment the 20-B S3 header / 24-B host header used to hand out. */
typedef struct {
    uint32_t magic;
    uint32_t region;
    uint32_t subsys;
    uint32_t pad;
    size_t size;
    uint8_t payload_pad[32 - (4 * sizeof(uint32_t) + sizeof(size_t))];
} rec_hdr_t;
_Static_assert(sizeof(rec_hdr_t) == 32, "rec_hdr_t must be 32 bytes");

#define REC_MAGIC 0xD904BEEFUL

/* Counters are protected by a critical section / mutex so dual-core FreeRTOS
 * and the multi-threaded host cannot race the accounting. The allocator runs
 * OUTSIDE the lock: locking across heap_caps_malloc nests the spinlock on the
 * chip, which portENTER_CRITICAL does not sanction. */
#if defined(ESP_PLATFORM)
static portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
#define COUNTERS_LOCK()   portENTER_CRITICAL(&g_lock)
#define COUNTERS_UNLOCK() portEXIT_CRITICAL(&g_lock)
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define COUNTERS_LOCK()   pthread_mutex_lock(&g_lock)
#define COUNTERS_UNLOCK() pthread_mutex_unlock(&g_lock)
#endif

static uint32_t live_bytes[DP_MEM_REGION_COUNT];
static uint32_t peak_bytes[DP_MEM_REGION_COUNT];
static uint32_t live_subsys[DP_MEM_SUBSYS_COUNT];
static uint32_t peak_subsys[DP_MEM_SUBSYS_COUNT];
static uint32_t total_live;      /* bytes, both regions, headers excluded */
static uint32_t total_peak;      /* true simultaneous peak, not sum of peaks */
static uint32_t frame_allocs;
static uint32_t total_frame_allocs;
static uint32_t frame_allocs_app;
static uint32_t frame_allocs_render;
static uint32_t blocks_live;

/* >0 while a call is inside the LVGL render window (the display refresh
 * bracketed in ui/ui_shell.c). Set on the same thread that allocates;
 * _Thread_local so a worker thread cannot inherit the render flag. */
static _Thread_local int g_render_depth;
/* ALWAYSINTERNAL=256: untagged <= 256 B is internal SRAM, larger is PSRAM. */
#define UNTAGGED_INTERNAL_SRAM_THRESHOLD 256u

/* Opt-in diagnostic: with DP_APP_ALLOC_TRACE=1 every app-side (non-render)
 * allocation prints its subsys tag, payload size and the two callers above
 * this module, so a scene that trips the app_allocs==0 gate names the code
 * that allocated. Off by default — the gate output stays one line. */
static int app_trace_armed;
uint32_t dp_mem_trace_tick;
void dp_mem_app_trace_arm(int on)
{
    app_trace_armed = (on && getenv("DP_APP_ALLOC_TRACE")) ? 1 : 0;
}
static int app_trace_on(void)
{
    return app_trace_armed;
}

static void track_alloc(dp_mem_region_t region, dp_mem_subsys_t subsys, size_t size)
{
    COUNTERS_LOCK();
    live_bytes[region] += size;
    live_subsys[subsys] += size;
    total_live += size;
    if (live_bytes[region] > peak_bytes[region]) peak_bytes[region] = live_bytes[region];
    if (live_subsys[subsys] > peak_subsys[subsys]) peak_subsys[subsys] = live_subsys[subsys];
    if (total_live > total_peak) total_peak = total_live;
    frame_allocs++;
    total_frame_allocs++;
    if (g_render_depth > 0) frame_allocs_render++;
    else frame_allocs_app++;
    int trace = (g_render_depth == 0 && app_trace_on());
    COUNTERS_UNLOCK();
    if (trace) {
        fprintf(stderr, "[app-alloc] tick=%u subsys=%d size=%zu",
                (unsigned)dp_mem_trace_tick, (int)subsys, size);
#if !defined(ESP_PLATFORM) && !defined(__EMSCRIPTEN__)
        void *bt[12];
        int nbt = backtrace(bt, 12);
        for (int i = 2; i < nbt; i++) fprintf(stderr, " p%d=%p", i, bt[i]);
        fprintf(stderr, "\n");
#else
        fprintf(stderr, "\n");
#endif
    }
}

static void track_free(dp_mem_region_t region, dp_mem_subsys_t subsys, size_t size)
{
    COUNTERS_LOCK();
    if (live_bytes[region] >= size) live_bytes[region] -= size;
    if (live_subsys[subsys] >= size) live_subsys[subsys] -= size;
    if (total_live >= size) total_live -= size;
    COUNTERS_UNLOCK();
}

/* The actual bytes request: header + payload. On the chip the region pins
 * which heap the memory actually comes from (internal SRAM vs PSRAM); the
 * desktop has one allocator, so the region is modelled in the accounting
 * only. free() is the matching deallocator on both targets. */
static void *region_alloc(size_t total, dp_mem_region_t region)
{
#if defined(ESP_PLATFORM)
    if (region == DP_MEM_REGION_INTERNAL_SRAM) {
        /* Include MALLOC_CAP_DMA so explicit internal-SRAM buffers (SPI2 DMA
         * bounce, 48-line partial LVGL draw buffer) keep their DMA-capable
         * DIRAM/DRAM placement and alignment on ESP32-S3 without ever falling
         * into non-DMA RTCRAM. */
        return heap_caps_malloc(total, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    }
    /* PSRAM exhausted: fail cleanly rather than spill into MALLOC_CAP_8BIT
     * internal SRAM. Falling back to internal memory both mislabels the live
     * region counters (audit B1 residual) and raids the >= 64 KB internal DMA
     * reserve that SPI2/Wi-Fi/I2S depend on; every PSRAM caller handles NULL. */
    return heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    (void)region;
    return malloc(total);
#endif
}

static void *tracked_malloc(size_t size, dp_mem_region_t region, dp_mem_subsys_t subsys)
{
    if (size == 0) size = 1;
    size_t total = sizeof(rec_hdr_t) + size;
    void *raw = region_alloc(total, region);
    if (!raw) return NULL;
    rec_hdr_t *hdr = (rec_hdr_t *)raw;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = REC_MAGIC;
    hdr->region = (uint32_t)region;
    hdr->subsys = (uint32_t)subsys;
    hdr->size = size;
    track_alloc(region, subsys, size);
    COUNTERS_LOCK();
    blocks_live++;
    COUNTERS_UNLOCK();
    return (void *)((uint8_t *)raw + sizeof(rec_hdr_t));
}

static void tracked_free(void *ptr);

static void *tracked_realloc(void *ptr, size_t new_size, dp_mem_region_t region, dp_mem_subsys_t subsys)
{
    if (!ptr) return tracked_malloc(new_size, region, subsys);
    (void)region; (void)subsys;   /* the original record is the authority */
    rec_hdr_t *hdr = (rec_hdr_t *)((uint8_t *)ptr - sizeof(rec_hdr_t));
    if (hdr->magic != REC_MAGIC) {
        /* Corruption: fail loudly rather than free the wrong thing. */
        fprintf(stderr, "dp_mem_budget: realloc on a corrupt pointer\n");
        return NULL;
    }
    /* C/LVGL semantics: new_size == 0 means the block is released. */
    if (new_size == 0) {
        tracked_free(ptr);
        return NULL;
    }
    size_t old_size = hdr->size;
    /* Capture before the free, not after it. */
    dp_mem_region_t old_region = (dp_mem_region_t)hdr->region;
    dp_mem_subsys_t old_subsys = (dp_mem_subsys_t)hdr->subsys;
    /* Allocate fresh and copy to keep the tracked-record model honest. */
    void *raw = region_alloc(sizeof(rec_hdr_t) + new_size, old_region);
    if (!raw) return NULL;
    rec_hdr_t *nhdr = (rec_hdr_t *)raw;
    memset(nhdr, 0, sizeof(*nhdr));
    nhdr->magic = REC_MAGIC;
    nhdr->region = (uint32_t)old_region;
    nhdr->subsys = (uint32_t)old_subsys;
    nhdr->size = new_size;
    memcpy((uint8_t *)raw + sizeof(rec_hdr_t), ptr, old_size < new_size ? old_size : new_size);
    /* Account the new block BEFORE releasing the old one: the overlap is
     * the real transient peak and must show up in peak/total_peak. */
    track_alloc(old_region, old_subsys, new_size);
    free((uint8_t *)hdr);
    track_free(old_region, old_subsys, old_size);
    return (void *)((uint8_t *)raw + sizeof(rec_hdr_t));
}

static void tracked_free(void *ptr)
{
    if (!ptr) return;
    rec_hdr_t *hdr = (rec_hdr_t *)((uint8_t *)ptr - sizeof(rec_hdr_t));
    if (hdr->magic != REC_MAGIC) {
        fprintf(stderr, "dp_mem_budget: free on a corrupt pointer\n");
        return;
    }
    size_t size = hdr->size;
    dp_mem_region_t region = (dp_mem_region_t)hdr->region;
    dp_mem_subsys_t subsys = (dp_mem_subsys_t)hdr->subsys;
    free(hdr);
    track_free(region, subsys, size);
    COUNTERS_LOCK();
    if (blocks_live > 0) blocks_live--;
    COUNTERS_UNLOCK();
}

/* ---- public API -------------------------------------------------------- */

void *dp_mem_alloc(size_t bytes)
{
    if (bytes == 0) bytes = 1;
    dp_mem_region_t region = bytes <= UNTAGGED_INTERNAL_SRAM_THRESHOLD
                                ? DP_MEM_REGION_INTERNAL_SRAM
                                : DP_MEM_REGION_PSRAM;
    return tracked_malloc(bytes, region, DP_MEM_SUBSYS_OTHER);
}

void dp_mem_free(void *ptr)
{
    tracked_free(ptr);
}

void *dp_sram_alloc(dp_mem_subsys_t subsys, size_t bytes)
{
    return tracked_malloc(bytes, DP_MEM_REGION_INTERNAL_SRAM, subsys);
}

void *dp_psram_alloc(dp_mem_subsys_t subsys, size_t bytes)
{
    return tracked_malloc(bytes, DP_MEM_REGION_PSRAM, subsys);
}

void *dp_lv_malloc(size_t bytes)
{
    /* Roadmap §4 item 7: every LVGL allocation counts against PSRAM on the
     * model. The chip's ALWAYSINTERNAL=256 rule is applied to *untagged*
     * allocations (dp_mem_alloc) only; LVGL's heap is the PSRAM working set
     * the lvgl_heap_max_bytes ceiling measures. */
    return tracked_malloc(bytes, DP_MEM_REGION_PSRAM, DP_MEM_SUBSYS_LVGL);
}

void *dp_lv_realloc(void *ptr, size_t new_size)
{
    return tracked_realloc(ptr, new_size, DP_MEM_REGION_PSRAM, DP_MEM_SUBSYS_LVGL);
}

void dp_lv_free(void *ptr)
{
    tracked_free(ptr);
}

/* ---- telemetry --------------------------------------------------------- */

uint32_t dp_mem_live_bytes(dp_mem_region_t region)
{
    if (region < 0 || region >= DP_MEM_REGION_COUNT) return 0;
    COUNTERS_LOCK();
    uint32_t v = live_bytes[region];
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_peak_bytes(dp_mem_region_t region)
{
    if (region < 0 || region >= DP_MEM_REGION_COUNT) return 0;
    COUNTERS_LOCK();
    uint32_t v = peak_bytes[region];
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_live_bytes_subsys(dp_mem_subsys_t subsys)
{
    if (subsys < 0 || subsys >= DP_MEM_SUBSYS_COUNT) return 0;
    COUNTERS_LOCK();
    uint32_t v = live_subsys[subsys];
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_peak_bytes_subsys(dp_mem_subsys_t subsys)
{
    if (subsys < 0 || subsys >= DP_MEM_SUBSYS_COUNT) return 0;
    COUNTERS_LOCK();
    uint32_t v = peak_subsys[subsys];
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_total_live_bytes(void)
{
    COUNTERS_LOCK();
    uint32_t v = total_live;
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_total_peak_bytes(void)
{
    COUNTERS_LOCK();
    uint32_t v = total_peak;
    COUNTERS_UNLOCK();
    return v;
}

void dp_mem_reset_frame_allocs(void)
{
    COUNTERS_LOCK();
    frame_allocs = 0;
    frame_allocs_app = 0;
    frame_allocs_render = 0;
    COUNTERS_UNLOCK();
}

uint32_t dp_mem_frame_allocs(void)
{
    COUNTERS_LOCK();
    uint32_t v = frame_allocs;
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_frame_allocs_app(void)
{
    COUNTERS_LOCK();
    uint32_t v = frame_allocs_app;
    COUNTERS_UNLOCK();
    return v;
}

uint32_t dp_mem_frame_allocs_render(void)
{
    COUNTERS_LOCK();
    uint32_t v = frame_allocs_render;
    COUNTERS_UNLOCK();
    return v;
}

void dp_mem_enter_render(void)
{
    COUNTERS_LOCK();
    g_render_depth++;
    COUNTERS_UNLOCK();
}

void dp_mem_exit_render(void)
{
    COUNTERS_LOCK();
    if (g_render_depth > 0) g_render_depth--;
    COUNTERS_UNLOCK();
}

uint32_t dp_mem_total_frame_allocs(void)
{
    COUNTERS_LOCK();
    uint32_t v = total_frame_allocs;
    COUNTERS_UNLOCK();
    return v;
}

/* ---- LVGL custom allocator shim (LV_STDLIB_CUSTOM) -------------------------- */

/* LVGL v9 calls these two when LV_STDLIB_CUSTOM is configured; without them
 * the image does not link. They are no-ops by design — the trackers are static
 * and zero-initialized, and there is no real pool to drop. */
void lv_mem_init(void) {}
void lv_mem_deinit(void) {}

void *lv_malloc_core(size_t size)
{
    return dp_lv_malloc(size);
}

void *lv_realloc_core(void *ptr, size_t new_size)
{
    return dp_lv_realloc(ptr, new_size);
}

void lv_free_core(void *ptr)
{
    dp_lv_free(ptr);
}

void *lv_mem_add_pool(void *mem, size_t bytes)
{
    (void)mem; (void)bytes;   /* pooled memory is not used by this image */
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    (void)pool;
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    if (!mon_p) return;
    memset(mon_p, 0, sizeof(*mon_p));
    mon_p->total_size = dp_mem_total_peak_bytes();
    mon_p->max_used = dp_mem_total_peak_bytes();
    mon_p->free_size = 0;     /* not a real pool: report live, not free */
    COUNTERS_LOCK();
    mon_p->used_cnt = blocks_live;
    COUNTERS_UNLOCK();
    mon_p->free_cnt = 0;
    mon_p->used_pct = 0;
    mon_p->frag_pct = 0;
    mon_p->free_biggest_size = 0;
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}
