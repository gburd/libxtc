/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_blocking.h
 *	Offload blocking work to a thread pool, parking the calling
 *	process instead of blocking the loop.
 *
 *	A loop thread must never block in a syscall: doing so stalls
 *	every other process sharing that loop.  But some work is
 *	unavoidably blocking -- file reads and fsync (regular files are
 *	not pollable), getaddrinfo, third-party libraries.  xtc_blocking
 *	runs such a call on a dedicated pool thread and parks the
 *	calling process until it finishes, so the loop keeps running
 *	other work meanwhile.
 *
 *	The pool thread wakes the parked process through its task waker.
 *	No file descriptor is used per call.
 *
 *	A FAULT INSIDE fn IS NEVER CONTAINED: it ends the process.
 *	Containment is a proc construct (xtc_fault_guard_install turns a
 *	fault on a proc's fiber into that proc's death), and fn runs on a
 *	pool thread that holds no proc even though the parked caller is
 *	one -- the guard has nothing to unwind there.  Since 2.6 the fault
 *	does reach xtc_crash_handler_install's handler: the pool threads
 *	open the synchronous fault signals, so the "xtc fatal signal" dump
 *	and its backtrace are written before the process dies.  Before 2.6
 *	the signal stayed blocked and the kernel's default action killed
 *	the process with no dump.
 */

#ifndef XTC_BLOCKING_H
#define XTC_BLOCKING_H

#include "xtc_export.h"

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Run fn(arg) on a blocking-pool thread and park the calling process
 * until it completes; fn's return value is stored in *out_result.
 *
 * Must be called from within a process / coroutine running on a loop.
 * Called outside that context it runs fn synchronously on the current
 * thread -- always correct, just not yielding.  Returns XTC_OK once fn
 * has run.  On a loop fn never runs on the loop thread: XTC_E_AGAIN
 * (offload queue full, 65536 waiting calls) or XTC_E_RESOURCE (no pool
 * thread could start) are returned WITHOUT running fn.
 *
 * Finalizing the loop (xtc_loop_destroy, and so xtc_exec_destroy and
 * xtc_app_destroy) while a process of it is parked here waits for fn to
 * return, since the pool writes the parked frame and wakes its task.
 *
 * PUBLIC: int  xtc_blocking_run __P((int (*)(void *), void *, int *));
 *
 * @context FIBER
 */
XTC_API int xtc_blocking_run(int (*fn)(void *), void *arg, int *out_result);

/*
 * Off-loop variant of xtc_blocking_run for a plain OS thread that is NOT
 * a libxtc fiber (neither a process nor a coroutine): offload fn(arg) to
 * the pool and block the CALLING thread until it completes, instead of
 * parking a fiber (which a bare thread cannot do).  fn runs on a pool
 * worker, not inline on the caller.
 *
 * It is still synchronous from the caller's view (it blocks the calling
 * thread until fn completes) and does NOT shorten any lock held across
 * the call -- it moves the syscall off the caller thread, it does not
 * let a non-fiber caller do other work meanwhile.  To keep serving
 * other multiplexed tasks during a blocking call, make those tasks
 * fibers on a loop and use xtc_blocking_run (which yields).  Returns
 * XTC_E_INVAL if fn is NULL, XTC_E_STATE if called from a fiber, a
 * process or a coroutine (use xtc_blocking_run there); XTC_E_AGAIN /
 * XTC_E_RESOURCE
 * as for xtc_blocking_run, without running fn.
 *
 * PUBLIC: int  xtc_blocking_run_off_loop __P((int (*)(void *), void *, int *));
 *
 * @context THREAD
 */
XTC_API int xtc_blocking_run_off_loop(int (*fn)(void *), void *arg,
    int *out_result);

/*
 * Fire-and-forget variant: hand fn(arg) to the offload pool and return
 * immediately, without waiting for or collecting the result.  Never
 * parks, so it is callable from any context (e.g. prefetch/read-ahead).
 * The caller owns arg's lifetime until fn runs (or has fn free it);
 * there is no completion signal.  XTC_E_AGAIN (queue full),
 * XTC_E_RESOURCE (no pool thread) or XTC_E_NOMEM: fn was not queued.
 *
 * PUBLIC: int  xtc_blocking_submit __P((int (*)(void *), void *));
 *
 * @context ANY
 */
XTC_API int xtc_blocking_submit(int (*fn)(void *), void *arg);

/*
 * The pool can be pinned to a fixed size (worker threads), overriding
 * the automatic default, with xtc_runtime_set_blocking_threads
 * (xtc_runtime.h), before the first xtc_blocking_run /
 * xtc_blocking_submit.
 *
 * By DEFAULT the pool auto-sizes: it starts with a CPU-scaled number of
 * workers (max(4, online CPUs), capped at 64) and grows on demand up to
 * 64 when work queues up faster than idle workers can take it, so the
 * offload path is not an artificial bottleneck on a large host nor
 * over-provisioned on a small one.  Setting an explicit size disables
 * the growth and fixes the pool at exactly that many threads.
 */

/*
 * The offload pool at a glance, for sizing it and for telling a slow
 * device from a starved pool.
 *
 *   threads        -- pool threads running now
 *   busy           -- of those, the ones running a job now
 *   queued         -- jobs waiting for a thread now
 *   started        -- jobs a thread has taken, ever
 *   queue_wait_ns  -- the time those jobs waited between enqueue and a
 *                     thread taking them, summed; queue_wait_ns / started
 *                     is the mean wait, and a rising one with busy ==
 *                     threads says the pool is the bottleneck
 *   refused        -- offloads the pool refused, ever (its queue full,
 *                     or no thread could start): what xtc_blocking_run
 *                     and xtc_blocking_submit returned XTC_E_AGAIN or
 *                     XTC_E_RESOURCE for
 *
 * threads, busy and queued are a snapshot; the others only grow, so take
 * the rate between two reads.  Under the simulator no job reaches the
 * pool (xtc_blocking_run runs fn on the caller), so all stay 0.
 */
typedef struct xtc_blocking_stat {
	size_t   size;           /* sizeof(xtc_blocking_stat_t): XTC_BLOCKING_STAT_INIT */
	uint64_t threads;
	uint64_t busy;
	uint64_t queued;
	uint64_t started;
	int64_t  queue_wait_ns;
	uint64_t refused;
} xtc_blocking_stat_t;

#define XTC_BLOCKING_STAT_INIT { .size = sizeof(xtc_blocking_stat_t) }

/*
 * Fill out with the pool's counters.  XTC_E_INVAL: out is NULL or its
 * size is not set.  A caller built against an older xtc_blocking_stat_t
 * gets the fields its size covers.
 *
 * PUBLIC: int  xtc_blocking_stat __P((xtc_blocking_stat_t *));
 *
 * @context ANY
 */
XTC_API int xtc_blocking_stat(xtc_blocking_stat_t *out);

/*
 * Stop the pool, joining its threads.  Idempotent; for orderly
 * shutdown and leak-checked test runs.  A new xtc_blocking_run after
 * shutdown restarts the pool.
 *
 * PUBLIC: void xtc_blocking_shutdown __P((void));
 *
 * @context THREAD
 */
XTC_API void xtc_blocking_shutdown(void);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 *
 * @context ANY
 */
XTC_DEPRECATED("use xtc_runtime_set_blocking_threads")
XTC_API int xtc_blocking_pool_size(int nthreads);

#ifdef __cplusplus
}
#endif

#endif /* XTC_BLOCKING_H */
