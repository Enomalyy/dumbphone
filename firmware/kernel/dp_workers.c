/*
 * dp_workers.c — the Core-0 I/O worker (Phase 4, commit F4).
 *
 * Three targets, one contract:
 *   ESP32-S3  — a FreeRTOS task pinned to Core 0 (the UI task owns Core 1),
 *               priority below the UI task: it may be starved, never ahead.
 *   Linux     — a pthread. The host has no cores to pin, so the queue is the
 *               only synchronisation and it is lock-free SPSC either way.
 *   WASM      — single-threaded by necessity (GitHub Pages cannot set
 *               COOP/COEP, so no -pthread): dp_io_done_poll() pumps the
 *               worker inline at end of tick. Same queues, same drops.
 *
 * The queues are single-producer/single-consumer rings of 32 slots with
 * monotonic 32-bit counters: the producer writes `head`, the consumer writes
 * `tail`, full when head - tail == 32. 32-bit atomic load/store on every
 * target is lock-free (xtensa included), so neither queue ever takes a lock
 * and the worker never blocks the UI.
 *
 * F4 ships the queue + generation contract with a STUB handler: every
 * request completes DP_IO_ERR_NO_BACKEND. The F3 leg (dp_page_cache /
 * dp_stream) replaces io_handle() and nothing else — the tagging, the drop
 * path and the tests stay as they are.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

#include "hal/dp_delay.h"
#include "kernel/dp_workers.h"
#include "model/chat_dir.h"
#include "model/dp_stream.h"
#include "model/msg_store.h"
#include "model/transport.h"   /* M26(c): tr_relay_worker_step */

/* The stream layer mirrors these constants (model cannot include kernel);
 * the mirror is checked here, at the seam, so the two can never drift. */
_Static_assert((int)DP_STREAM_IO_OK == (int)DP_IO_OK,               "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_BAD_OP == (int)DP_IO_ERR_BAD_OP,       "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_NO_BACKEND == (int)DP_IO_ERR_NO_BACKEND,   "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_MEDIA_ABSENT == (int)DP_IO_ERR_MEDIA_ABSENT, "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_NO_PAGE == (int)DP_IO_ERR_NO_PAGE,      "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_NO_SLOT == (int)DP_IO_ERR_NO_SLOT,      "IO status mirror");
_Static_assert((int)DP_STREAM_IO_ERR_IO == (int)DP_IO_ERR_IO,           "IO status mirror");
_Static_assert((int)DP_STREAM_OP_NOP == (int)DP_IO_OP_NOP,           "IO op mirror");
_Static_assert((int)DP_STREAM_OP_READ_PAGE == (int)DP_IO_OP_READ_PAGE,     "IO op mirror");
_Static_assert((int)DP_STREAM_OP_PREFETCH_PAGE == (int)DP_IO_OP_PREFETCH_PAGE, "IO op mirror");
_Static_assert((int)DP_STREAM_OP_FLUSH_PAGE == (int)DP_IO_OP_FLUSH_PAGE,    "IO op mirror");

/* The message store's stream/page ownership mirrors the kernel's app id
 * (model cannot include kernel — same seam pattern as the IO mirrors). */
_Static_assert(DP_MSG_STORE_APP == (int)DP_APP_MESSAGING,
               "msg_store app-id mirror");

#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#define DP_WORKER_CORE   0
#define DP_WORKER_STACK  6144
#define DP_WORKER_PRIO   4          /* below the UI task's 5 (main.c)      */
#elif defined(__EMSCRIPTEN__)
#define DP_WORKERS_INLINE 1
#else
#include <pthread.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* The two SPSC rings                                                  */
/* ------------------------------------------------------------------ */

#define DP_IO_MASK (DP_IO_QUEUE_DEPTH - 1)

typedef struct {
    _Atomic uint32_t head;   /* producer only */
    _Atomic uint32_t tail;   /* consumer only */
    _Atomic bool     stop;   /* teardown flag */
} dp_queue_meta_t;

static dp_queue_meta_t g_req_meta;
static dp_queue_meta_t g_done_meta;
static dp_io_req_t  g_req_slot[DP_IO_QUEUE_DEPTH];
static dp_io_done_t g_done_slot[DP_IO_QUEUE_DEPTH];

#if defined(ESP_PLATFORM)
/* M27a: worker_stop() cannot pthread_join the ESP worker task, so it
 * spins on this flag instead. The task sets it immediately before
 * vTaskDelete(NULL) — once it is visible, the task is gone, and the
 * regions dp_kernel_shutdown() frees afterwards cannot race a live
 * worker. worker_start() clears it before (re)creating the task. */
static _Atomic bool g_worker_exited;
#endif

static bool req_push(const dp_io_req_t *item)
{
    uint32_t h = atomic_load_explicit(&g_req_meta.head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_req_meta.tail, memory_order_acquire);
    if (h - t >= DP_IO_QUEUE_DEPTH) return false;          /* full        */
    g_req_slot[h & DP_IO_MASK] = *item;
    atomic_store_explicit(&g_req_meta.head, h + 1, memory_order_release);
    return true;
}

static bool req_pop(dp_io_req_t *out)
{
    uint32_t t = atomic_load_explicit(&g_req_meta.tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_req_meta.head, memory_order_acquire);
    if (t == h) return false;                              /* empty       */
    *out = g_req_slot[t & DP_IO_MASK];
    atomic_store_explicit(&g_req_meta.tail, t + 1, memory_order_release);
    return true;
}

static bool done_push(const dp_io_done_t *item)
{
    uint32_t h = atomic_load_explicit(&g_done_meta.head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_done_meta.tail, memory_order_acquire);
    if (h - t >= DP_IO_QUEUE_DEPTH) return false;
    g_done_slot[h & DP_IO_MASK] = *item;
    atomic_store_explicit(&g_done_meta.head, h + 1, memory_order_release);
    return true;
}

static bool done_pop(dp_io_done_t *out)
{
    uint32_t t = atomic_load_explicit(&g_done_meta.tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_done_meta.head, memory_order_acquire);
    if (t == h) return false;
    *out = g_done_slot[t & DP_IO_MASK];
    atomic_store_explicit(&g_done_meta.tail, t + 1, memory_order_release);
    return true;
}

/* ------------------------------------------------------------------ */
/* The handler — F3: the real storage backend (dp_stream over the page  */
/* cache). Tagging, filtering and generation drops stay in the kernel.  */
/* ------------------------------------------------------------------ */

static void io_handle(const dp_io_req_t *req, dp_io_done_t *done)
{
    done->app        = req->app;
    done->generation = req->generation;
    done->op         = (uint8_t)req->op;
    done->stream_id  = req->stream_id;
    done->page_no    = req->page_no;
    done->reserved   = 0;
    done->status     = dp_stream_run_io(req->op, req->app, req->generation,
                                        req->stream_id, req->page_no,
                                        req->prefetch_dir);
}

/* ------------------------------------------------------------------ */
/* The stream drain — the worker's other two inputs: the UI thread's    */
/* pending list (fetches and read-ahead) and the write-back ring.      */
/* Fetches post a completion (generation-tagged; the kernel's zombie    */
/* filter drops stale ones); read-ahead runs silently, and write-backs  */
/* post the FLUSH_PAGE completion F5's durability flow listens for.     */
/* Budgeted per pass so one burst never starves the request queue.      */
/* ------------------------------------------------------------------ */

#define DP_IO_STEP_PENDING 8
#define DP_IO_STEP_FLUSH   8

/* Units the worker has POPPED but not finished executing (a pending
 * read or a write-back). dp_io_idle() counts them: the queues alone
 * report idle in the window between pop and completion, and a caller
 * waiting on "the write-back lands" must not see that window as quiet.
 * Single producer (the worker) — relaxed add, release sub, acquire load.
 * Declared outside the threading guards: the inline (WASM) pump brackets
 * its run_flush the same way, and dp_io_idle() is common code. */
static _Atomic uint32_t g_worker_inflight;

#if !defined(DP_WORKERS_INLINE)
/* Push a completion, yielding while the done queue is full (never drop a
 * completion; the UI drains it every tick). */
static void done_push_yield(const dp_io_done_t *done)
{
    while (!done_push(done)) {
        if (atomic_load_explicit(&g_done_meta.stop,
                                 memory_order_relaxed)) {
            return;
        }
#if defined(ESP_PLATFORM)
        vTaskDelay(pdMS_TO_TICKS(1));
#else
        usleep(1000);
#endif
    }
}

/* Threaded variant: blocking yields are fine here (the worker owns the
 * only producer side of the done queue). */
static void stream_step(void)
{
    int budget = DP_IO_STEP_PENDING;
    while (budget-- > 0) {
        dp_stream_pending_t p;
        if (!dp_stream_take_pending(&p)) break;
        int status = DP_STREAM_IO_OK;
        atomic_fetch_add_explicit(&g_worker_inflight, 1,
                                  memory_order_relaxed);
        dp_stream_run_pending(&p, &status);
        atomic_fetch_sub_explicit(&g_worker_inflight, 1,
                                  memory_order_release);
        if (p.op == 0) {
            dp_io_done_t done = {
                .app        = p.app,
                .generation = p.generation,
                .op         = DP_IO_OP_READ_PAGE,
                .stream_id  = p.sid,
                .page_no    = p.page_no,
                .reserved   = 0,
                .status     = status,
            };
            done_push_yield(&done);
        }
    }
    budget = DP_IO_STEP_FLUSH;
    while (budget-- > 0) {
        dp_stream_flush_t f;
        if (!dp_stream_take_flush(&f)) break;
        atomic_fetch_add_explicit(&g_worker_inflight, 1,
                                  memory_order_relaxed);
        bool ok = dp_stream_run_flush(&f);
        atomic_fetch_sub_explicit(&g_worker_inflight, 1,
                                  memory_order_release);
        dp_io_done_t done = {
            .app        = f.app,
            .generation = f.generation,
            .op         = DP_IO_OP_FLUSH_PAGE,
            .stream_id  = f.sid,
            .page_no    = f.page_no,
            .reserved   = 0,
            .status     = ok ? DP_IO_OK : DP_IO_ERR_IO,
        };
        done_push_yield(&done);
    }
}

#endif /* !DP_WORKERS_INLINE */

#if defined(DP_WORKERS_INLINE)
/* WASM/inline variant: NO yielding is allowed (single thread — a full done
 * queue would deadlock), so room is PROVEN before each pop: a pending
 * unit whose completion cannot be queued stays queued for the next pump. */
static void stream_step_inline(int *p_budget, int *f_budget)
{
    while (*p_budget > 0) {
        uint32_t dh = atomic_load_explicit(&g_done_meta.head,
                                           memory_order_relaxed);
        uint32_t dt = atomic_load_explicit(&g_done_meta.tail,
                                           memory_order_relaxed);
        if (dh - dt >= DP_IO_QUEUE_DEPTH) return;   /* no room: stay queued */
        dp_stream_pending_t p;
        if (!dp_stream_take_pending(&p)) break;
        int status = DP_STREAM_IO_OK;
        dp_stream_run_pending(&p, &status);
        if (p.op == 0) {
            dp_io_done_t done = {
                .app        = p.app,
                .generation = p.generation,
                .op         = DP_IO_OP_READ_PAGE,
                .stream_id  = p.sid,
                .page_no    = p.page_no,
                .reserved   = 0,
                .status     = status,
            };
            done_push(&done);   /* room proven above */
        }
        (*p_budget)--;
    }
    while (*f_budget > 0) {
        uint32_t dh = atomic_load_explicit(&g_done_meta.head,
                                           memory_order_relaxed);
        uint32_t dt = atomic_load_explicit(&g_done_meta.tail,
                                           memory_order_relaxed);
        if (dh - dt >= DP_IO_QUEUE_DEPTH) return;
        dp_stream_flush_t f;
        if (!dp_stream_take_flush(&f)) break;
        atomic_fetch_add_explicit(&g_worker_inflight, 1,
                                  memory_order_relaxed);
        bool ok = dp_stream_run_flush(&f);
        atomic_fetch_sub_explicit(&g_worker_inflight, 1,
                                  memory_order_release);
        dp_io_done_t done = {
            .app        = f.app,
            .generation = f.generation,
            .op         = DP_IO_OP_FLUSH_PAGE,
            .stream_id  = f.sid,
            .page_no    = f.page_no,
            .reserved   = 0,
            .status     = ok ? DP_IO_OK : DP_IO_ERR_IO,
        };
        done_push(&done);   /* room proven above */
        (*f_budget)--;
    }
}

#endif /* DP_WORKERS_INLINE */

/* ------------------------------------------------------------------ */
/* The worker thread (S3 / host)                                       */
/* ------------------------------------------------------------------ */

static bool g_worker_up;   /* all targets: set by dp_workers_init() */

/* F5b: bus-idle measure for the message store's flush discipline, in real
 * milliseconds off a monotonic clock. Audit B3: this used to count loop
 * iterations — at CONFIG_FREERTOS_HZ=100 vTaskDelay(pdMS_TO_TICKS(1)) was
 * 0 ticks, the loop spun, and the counter ran ~1000x fast (the 500 ms
 * quiet gate opened in well under a second of real time). */
static uint32_t g_worker_idle_ms;
static uint32_t g_idle_start_ms;   /* monotonic ms when the streak began */
static bool     g_idle_running;    /* is the current pass idle?           */

/* Monotonic milliseconds. ESP: the 1 MHz system timer (independent of the
 * FreeRTOS tick, so it survives any tick-rate change). Host: CLOCK_MONOTONIC.
 * The threaded worker loop measures idle time with it; the INLINE pump uses
 * it only as the relay persistence throttle clock (M26(c)). */
#if defined(ESP_PLATFORM)
#include "esp_timer.h"
static uint32_t dp_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}
#else
#include <time.h>
static uint32_t dp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}
#endif

#if !defined(DP_WORKERS_INLINE)

/* The loop body. The two wrappers below exist only because the task
 * signatures differ: FreeRTOS tasks return void, pthreads return void *. */
static void io_worker_body(void)
{
    for (;;) {
        /* The stream drain first: fetches the UI thread claimed and the
         * write-backs evictions queued are the latency the UI waits on. */
        stream_step();
        /* F5a: the chat directory's debounced chats.idx write. This is the
         * Core-0 worker — the UI thread never blocks on the flash write.
         * The step is a cheap clock+flag check unless the directory is
         * dirty and the debounce window has passed. */
        chat_dir_worker_step();
        /* F5b: the message store's flush discipline. The idle measure is
         * the queue-quiet proxy: a streak of passes with ALL FOUR queues
         * empty (and the stream's pending list + write-back ring quiet)
         * counts as bus idle in REAL milliseconds off a monotonic clock
         * (audit B3 — this used to count iterations, which at 0-tick
         * delays ran ~1000x fast); any activity resets it. The store
         * writes only at >= 500 ms of quiet (or a forced screen-lock
         * flush), and the periodic class is capped at one write per 10 s —
         * the pressure class (sealed/eviction page flushes) is exempt so
         * a sustained burst never turns into refused appends. */
        if (dp_io_idle()) {
            uint32_t now_ms = dp_now_ms();
            if (!g_idle_running) {
                g_idle_start_ms = now_ms;
                g_idle_running = true;
            }
            /* Modular subtraction: wrap-safe across the 49-day tick. */
            uint32_t streak = now_ms - g_idle_start_ms;
            g_worker_idle_ms = streak > 60000 ? 60000 : streak;
        } else {
            g_idle_running = false;
            g_worker_idle_ms = 0;
        }
        msg_store_worker_step(g_worker_idle_ms);
        /* M26(c): the relay transport's persistence — cursor + send-seq
         * high-water. The UI pump only marks these dirty; this worker pass
         * is where the flash writes happen (1 Hz throttle inside). */
        tr_relay_worker_step(dp_now_ms());
        dp_io_req_t req;
        if (req_pop(&req)) {
            dp_io_done_t done;
            io_handle(&req, &done);
            /* The done queue is 32-deep and the UI drains it every tick;
             * while it is full, yield — never drop a completion, never
             * block the UI (the queues are SPSC on both sides). */
            done_push_yield(&done);
            continue;
        }
        if (atomic_load_explicit(&g_req_meta.stop, memory_order_relaxed)) {
            return;
        }
#if defined(ESP_PLATFORM)
        DP_TASK_DELAY_MS(1);   /* B3: was 0 ticks at 100 Hz — a spin */
#else
        usleep(500);
#endif
    }
}

#if defined(ESP_PLATFORM)
static void io_worker_task(void *arg)
{
    (void)arg;
    io_worker_body();
    atomic_store_explicit(&g_worker_exited, true, memory_order_release);
    vTaskDelete(NULL);
}
#else
static void *io_worker_loop(void *arg)
{
    (void)arg;
    io_worker_body();
    return NULL;
}
#endif

#if defined(ESP_PLATFORM)
static TaskHandle_t g_worker_task;
#else
static pthread_t g_worker_thread;
#endif

static int worker_start(void)
{
#if defined(ESP_PLATFORM)
    atomic_store_explicit(&g_worker_exited, false, memory_order_relaxed);
    if (xTaskCreatePinnedToCore(io_worker_task, "io_worker", DP_WORKER_STACK,
                                NULL, DP_WORKER_PRIO, &g_worker_task,
                                DP_WORKER_CORE) != pdPASS) {
        return -1;
    }
#else
    if (pthread_create(&g_worker_thread, NULL, io_worker_loop, NULL) != 0) {
        return -1;
    }
#endif
    g_worker_up = true;
    return 0;
}

static void worker_stop(void)
{
    if (!g_worker_up) return;
    atomic_store_explicit(&g_req_meta.stop, true, memory_order_relaxed);
    atomic_store_explicit(&g_done_meta.stop, true, memory_order_relaxed);
#if defined(ESP_PLATFORM)
    /* M27a: join the worker task — a bounded spin on the exited flag
     * (500 ticks; the task's worst-case iteration is one hal operation,
     * tens of ms). On timeout we log and proceed: shutdown must never
     * hang, and the regions freed afterwards are ones the task stops
     * referencing once it observes the stop flag (done_push_yield bails
     * on it too). Without the join, dp_kernel_shutdown() freed the arena
     * and SRAM pool under a live worker. */
    for (int waited = 0;
         waited < 500 &&
         !atomic_load_explicit(&g_worker_exited, memory_order_acquire);
         waited++) {
        DP_TASK_DELAY_MS(1);
    }
    if (!atomic_load_explicit(&g_worker_exited, memory_order_acquire)) {
        ESP_LOGW("dp-workers",
                 "io_worker task still alive after the stop join (500 ticks)");
    }
#else
    pthread_join(g_worker_thread, NULL);
#endif
    g_worker_up = false;
}

#endif /* !DP_WORKERS_INLINE */

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int dp_workers_init(void)
{
    g_idle_running = false;
    g_idle_start_ms = 0;
    g_worker_idle_ms = 0;
    atomic_store_explicit(&g_req_meta.head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_req_meta.tail, 0, memory_order_relaxed);
    atomic_store_explicit(&g_done_meta.head, 0, memory_order_relaxed);
    atomic_store_explicit(&g_done_meta.tail, 0, memory_order_relaxed);
    atomic_store_explicit(&g_req_meta.stop, false, memory_order_relaxed);
    atomic_store_explicit(&g_done_meta.stop, false, memory_order_relaxed);
#if !defined(DP_WORKERS_INLINE)
    if (g_worker_up) return 0;
    return worker_start();
#else
    /* WASM: no thread — dp_io_done_poll() pumps inline. */
    g_worker_up = true;
    return 0;
#endif
}

void dp_workers_deinit(void)
{
#if !defined(DP_WORKERS_INLINE)
    worker_stop();
#endif
    /* Drain both queues so a later init starts clean. */
    dp_io_req_t  req;
    dp_io_done_t done;
    while (req_pop(&req)) { /* dropped with the worker */ }
    while (done_pop(&done)) { /* dropped with the worker */ }
}

bool dp_io_post(const dp_io_req_t *req)
{
    if (!req) return false;
    return req_push(req);
}

bool dp_io_done_ready(void)
{
    uint32_t t = atomic_load_explicit(&g_done_meta.tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_done_meta.head, memory_order_acquire);
    return t != h;
}

bool dp_io_idle(void)
{
    uint32_t rh = atomic_load_explicit(&g_req_meta.head, memory_order_relaxed);
    uint32_t rt = atomic_load_explicit(&g_req_meta.tail, memory_order_relaxed);
    uint32_t dh = atomic_load_explicit(&g_done_meta.head, memory_order_relaxed);
    uint32_t dt = atomic_load_explicit(&g_done_meta.tail, memory_order_relaxed);
    /* Idle means ALL FOUR queues quiet: the stream layer's pending list
     * and write-back ring count as in-flight work. A unit the worker has
     * POPPED but not finished (mid read / mid write-back) counts too —
     * the queues alone report quiet in that window, and a caller waiting
     * on "the write-back lands" must not see it as done. */
    return rh == rt && dh == dt &&
           dp_stream_pending_empty() && dp_stream_flush_empty() &&
           atomic_load_explicit(&g_worker_inflight,
                                memory_order_acquire) == 0;
}

int dp_io_done_poll(dp_io_done_t *out, int max)
{
    if (!out || max <= 0) return 0;
#if defined(DP_WORKERS_INLINE)
    /* End-of-tick pump (WASM): process queued requests right here, bounded
     * by both the caller's drain budget and the done queue's depth — if the
     * queue fills, the requests stay queued for the next tick instead of
     * overflowing (the caller drains before the next post). */
    /* The stream drain runs first, on its OWN budgets mirroring the
     * threaded worker's stream_step() (same no-yield rule: room proven
     * before every pop). Audit M27e: this used to share the caller's
     * drain budget — a tick with enough pending units ate the whole
     * budget, so the final done-pop reported 0 completions and the
     * streaming app never saw on_io_done. */
    int pending_budget = DP_IO_STEP_PENDING;
    int flush_budget   = DP_IO_STEP_FLUSH;
    stream_step_inline(&pending_budget, &flush_budget);
    /* F5a: the chat directory's debounced chats.idx write — the inline
     * pump IS the WASM worker (audit M27e: this step was missing, so
     * chats.idx never flushed at runtime on the web build). Cheap
     * clock+flag check unless dirty and past the debounce window. */
    chat_dir_worker_step();
    /* F5b: the message store's flush step. WASM has no flash-stall
     * budget (the browser's storage is not the device's), so the pump
     * passes a quiet bus unconditionally. */
    msg_store_worker_step(1000);
    /* M26(c): the relay transport's persistence step — same contract as
     * the threaded worker: the UI pump only marks the cursor / send-seq
     * dirty, this pass pays the write (1 Hz throttle inside). */
    tr_relay_worker_step(dp_now_ms());
    while (max > 0) {
        uint32_t dh = atomic_load_explicit(&g_done_meta.head,
                                           memory_order_relaxed);
        uint32_t dt = atomic_load_explicit(&g_done_meta.tail,
                                           memory_order_relaxed);
        if (dh - dt >= DP_IO_QUEUE_DEPTH) break;   /* done queue full     */
        dp_io_req_t req;
        if (!req_pop(&req)) break;                 /* nothing queued      */
        dp_io_done_t done;
        io_handle(&req, &done);
        done_push(&done);                          /* room proven above   */
        max--;
    }
#endif
    int n = 0;
    while (n < max && done_pop(&out[n])) n++;
    return n;
}