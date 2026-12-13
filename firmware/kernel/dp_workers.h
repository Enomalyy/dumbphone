/*
 * dp_workers.h — the Core-0 I/O worker (Phase 4, commit F4; Rule K3/D3).
 *
 * One worker, pinned to Core 0 on the S3 (FreeRTOS task), a pthread on the
 * Linux host, and — because GitHub Pages cannot set COOP/COEP and the web
 * build is single-threaded — an inline end-of-tick pump on WASM. Every
 * target shares the same two lock-free SPSC queues:
 *
 *   g_io_req_q   UI thread (producer) -> worker (consumer)
 *   g_io_done_q  worker (producer)    -> UI thread (consumer)
 *
 * Both carry (dp_app_id_t, uint16_t generation): a completion whose
 * generation no longer matches its app's current one belongs to a closed
 * generation and is dropped by the kernel's tick (dp_kernel_io_drops()).
 *
 * F4 ships the queue/generation contract with a stub handler; the F3
 * storage backends (dp_page_cache, dp_stream) replace the handler body and
 * nothing else.
 */
#pragma once

#include "kernel/dp_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Queue depth: the contract's "32-deep". Powers of two only. */
#define DP_IO_QUEUE_DEPTH 32

/* Bring the worker up (idempotent; dp_kernel_init calls it). WASM: no-op —
 * the pump runs inline via dp_io_done_poll(). */
int  dp_workers_init(void);

/* Stop the worker and drain both queues (kernel shutdown / test teardown). */
void dp_workers_deinit(void);

/* Post a request from the UI thread. false = queue full (the caller must
 * not block — Rule K3: the UI never waits on the worker). */
bool dp_io_post(const dp_io_req_t *req);

/* Pop up to `max` completions for the UI thread (0 = none). On WASM this
 * first pumps the inline worker: queued requests are processed right here,
 * so the browser build exercises the same queue contract. */
int  dp_io_done_poll(dp_io_done_t *out, int max);

/* True when at least one completion waits for the consumer (peek; the test
 * uses it to wait for the worker without consuming the entry the kernel is
 * supposed to drop). */
bool dp_io_done_ready(void);

/* True when both queues are empty (teardown / test sync). */
bool dp_io_idle(void);

#ifdef __cplusplus
}
#endif