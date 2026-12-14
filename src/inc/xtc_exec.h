/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_exec.h
 *	The L2 multi-loop executor.  Owns N xtc_loop instances, each
 *	running on its own OS thread.  Tasks may be spawned on any loop
 *	from any thread; cross-thread wakers go through a per-loop MPSC
 *	inbox + xtc_io_wakeup pingback.  See xtc_exec(3).
 */

#ifndef XTC_EXEC_H
#define XTC_EXEC_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_loop.h"
#include "xtc_async.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_exec xtc_exec_t;

/*
 * L1 proportional-share (weighted-fair) scheduler handle.  INSPIRED BY
 * Glommio (Glauber Costa / ScyllaDB): a scheduling CLASS carries SHARES
 * (1..1000) and an optional LATENCY bound, and a CFS-style vruntime
 * pick gives each class a weighted CPU fraction on its loop.  Opaque:
 * created by xtc_exec_class_create, placed on a proc via
 * xtc_proc_opts_t.sched_class or xtc_proc_set_class.  A NULL handle
 * (the default) means the implicit plain-FIFO class -- zero overhead
 * until at least one class exists on a loop.
 */
typedef struct xtc_run_class *xtc_exec_class_t;

/*
 * Creation options (size-first: set .size, or start from
 * XTC_EXEC_OPTS_INIT; a NULL opts means every default).
 */
typedef struct xtc_exec_opts {
	size_t  size;    /* sizeof(xtc_exec_opts_t): XTC_EXEC_OPTS_INIT */
	int     n_loops; /* loops (one OS thread each); <= 0: one per CPU */
	/* xtc_qos_class_t for the loop threads; 0 (XTC_QOS_DEFAULT) keeps
	 * the library's own choice (xtc_thread_set_qos, xtc_thread.h); 2.4.
	 * 64 bits so it lies past the 2.3 struct's tail padding: a caller
	 * built against 2.3 passes .size 16 with bytes 12 to 15 unset, and
	 * a field there would read them. */
	int64_t qos;
	/* Where the loop threads run (2.9).  cpus: n_loops CPU ids, loop i
	 * pinned to cpus[i] (n_loops must be > 0); NULL leaves the place
	 * to `place`.  place: an xtc_exec_place_t, used when cpus is NULL.
	 * NB: a field appended after place starts at offset 40, not 36:
	 * bytes 36 to 39 are tail padding a caller need not have zeroed. */
	const int *cpus;
	int        place;
} xtc_exec_opts_t;

#define XTC_EXEC_OPTS_INIT { .size = sizeof(xtc_exec_opts_t) }

/*
 * Loop placement policies for xtc_exec_opts_t.place (2.9).
 *
 *   XTC_EXEC_PLACE_DEFAULT  the loop threads are not pinned; the kernel
 *                           places them.
 *   XTC_EXEC_PLACE_CORES    one loop per physical core: loop i is pinned
 *                           to the first CPU, in xtc_topology's order, of
 *                           the i-th core that has a CPU this thread may
 *                           run on, so no two loops share a core's SMT
 *                           siblings.  n_loops <= 0 makes one loop per
 *                           such core; more loops than cores is
 *                           XTC_E_INVAL.
 */
typedef enum xtc_exec_place {
	XTC_EXEC_PLACE_DEFAULT = 0,
	XTC_EXEC_PLACE_CORES   = 1
} xtc_exec_place_t;

/*
 * PUBLIC: int  xtc_exec_create __P((const xtc_exec_opts_t *, xtc_exec_t **));
 * PUBLIC: void xtc_exec_destroy __P((xtc_exec_t *));
 * PUBLIC: int  xtc_exec_run __P((xtc_exec_t *));
 * PUBLIC: void xtc_exec_set_service_mode __P((xtc_exec_t *, int));
 * PUBLIC: int  xtc_exec_get_service_mode __P((xtc_exec_t *));
 * PUBLIC: void xtc_exec_set_eager_rebalance __P((xtc_exec_t *, int));
 * PUBLIC: int  xtc_exec_get_eager_rebalance __P((xtc_exec_t *));
 * PUBLIC: void xtc_exec_set_steal_backoff __P((xtc_exec_t *, int));
 * PUBLIC: int  xtc_exec_get_steal_backoff __P((xtc_exec_t *));
 * PUBLIC: int  xtc_exec_stop __P((xtc_exec_t *));
 * PUBLIC: int  xtc_exec_n_loops __P((xtc_exec_t *));
 * PUBLIC: int  xtc_exec_loop_id __P((void));
 * PUBLIC: int  xtc_shard_id __P((void));
 * PUBLIC: int  xtc_shard_count __P((void));
 * PUBLIC: xtc_loop_t *xtc_exec_loop __P((xtc_exec_t *, int));
 *
 * PUBLIC: int  xtc_exec_spawn __P((xtc_exec_t *, xtc_task_fn, void *, xtc_task_t **));
 * PUBLIC: int  xtc_exec_spawn_on __P((xtc_exec_t *, int, xtc_task_fn, void *, xtc_task_t **));
 * PUBLIC: int  xtc_exec_async __P((xtc_exec_t *, xtc_coro_fn, void *, xtc_task_t **));
 * PUBLIC: int  xtc_exec_async_on __P((xtc_exec_t *, int, xtc_coro_fn, void *, xtc_task_t **));
 */

/*
 * Lifecycle.  xtc_exec_create makes an executor of opts->n_loops loops
 * (<= 0, or a NULL opts: one per USABLE CPU, xtc_ncpus, which honours
 * the cgroup quota and affinity mask, not the host's core count).  It
 * returns XTC_E_INVAL
 * for a NULL out or an opts whose .size is 0, XTC_E_VERSION for an opts
 * from a newer header that sets a field this library lacks.
 * Placement (opts->cpus or opts->place) is checked here against the
 * CPUs xtc_topology lists: a CPU this thread may not run on, cpus with
 * n_loops <= 0, cpus together with a place, or an unknown place is
 * XTC_E_INVAL, and a platform with no topology (macOS) is XTC_E_NOSYS.
 * Each loop thread pins itself when xtc_exec_run starts it.  Under the
 * simulator the plan is checked against the synthetic host and nothing
 * is pinned (xtc_sim_exec_run starts no threads).
 * xtc_exec_destroy joins nothing (call it after xtc_exec_run returns),
 * frees every loop, and is a no-op on NULL.
 *
 * `xtc_exec_run` blocks the calling thread until the executor stops:
 *   - all spawned tasks DONE and all timers fired/cancelled, or
 *   - xtc_exec_stop() called from any thread.
 *
 * On return all worker threads have been joined.
 *
 * @context THREAD
 * @context ANY xtc_exec_create
 */
XTC_API int  xtc_exec_create(const xtc_exec_opts_t *opts, xtc_exec_t **out);
XTC_API void xtc_exec_destroy(xtc_exec_t *exec);
XTC_API int  xtc_exec_run(xtc_exec_t *exec);

/*
 * POLICY CONVENTION for every per-xtc_exec_t scheduler knob below
 * (service mode, eager rebalance, and any future addition -- steal
 * policy, NUMA affinity mode, migration eagerness, ...):
 *
 *   - Named xtc_exec_set_<name> / xtc_exec_get_<name>, boolean knobs
 *     take/return a plain `int` (0/1).
 *   - Takes effect immediately; no xtc_exec_create/_destroy needed to
 *     change it, and it is safe to call from any thread at any time
 *     (each knob is a single atomic field on the exec).
 *   - The doc comment states not just the EFFECT but the COST: a
 *     policy that trades CPU/syscalls for responsiveness (like eager
 *     rebalance) says so, so a caller can judge whether to opt in.
 *   - Distinct from xtc_proc_opts_t.migratable, which is a per-PROC
 *     ELIGIBILITY bit decided once at spawn (can this proc's coro be
 *     moved at all), not an executor-wide policy (how hard the
 *     executor tries to move eligible work).  Keeping eligibility and
 *     policy as separate knobs means a consumer who wants some procs
 *     movable does not have to pay an executor-wide policy's runtime
 *     cost, and vice versa.
 *   - Distinct from xtc_runtime_set_preempt_involuntary, which is a
 *     PROCESS-WIDE toggle (no xtc_exec_t argument) governing the
 *     signal-context preemption redirect, not scoped to one executor.
 *
 * xtc_cfg (xtc_cfg.h) is a separate, PROCESS-GLOBAL named-tunable
 * registry (log levels, backpressure thresholds, ops-facing settings
 * meant to survive a config-file reload) with no per-instance scoping
 * yet, so it is not used to back a per-exec knob like these; the two
 * mechanisms serve different scopes on purpose.
 */

/* Service mode: when set, xtc_exec_run does not idle-auto-stop and runs
 * until xtc_exec_stop is called.  Used by a supervised xtc_app, which is
 * a long-running service rather than a finite work pool.  Default 0.
 *
 * @context ANY
 */
XTC_API void xtc_exec_set_service_mode(xtc_exec_t *exec, int on);
XTC_API int  xtc_exec_get_service_mode(xtc_exec_t *exec);

/*
 * Eager work-stealing rebalance (OFF by default).
 *
 * Every executor loop whose run queue is empty steals a peer's
 * migratable (xtc_proc_opts_t.migratable) work before it blocks in the
 * poller, whether or not it owns parked fibers or pending timers, and
 * while its run queue stays empty it bounds each blocking poll to 1 ms
 * (32 ms with steal backoff) and looks again.  (Up to 1.55.0 a loop with
 * any pending timer never stole unless eager rebalance was on.)
 *
 * Eager rebalance adds one thing: enqueuing a migratable task nudges one
 * idle peer loop (via the poller wakeup) so it steals at once instead of
 * on its next tick.  This trades a cross-thread wakeup per enqueue (when
 * a peer is idle) and some extra migration (with its cache/NUMA cost)
 * for lower rebalance latency.  A server whose migratable backends park
 * on sockets opts in; a cache-locality-bound workload leaves it off.
 * Only migratable tasks are ever moved; pinned work (the default) is
 * unaffected either way.
 *
 * @context ANY
 */
XTC_API void xtc_exec_set_eager_rebalance(xtc_exec_t *exec, int on);
XTC_API int  xtc_exec_get_eager_rebalance(xtc_exec_t *exec);
XTC_API void xtc_exec_set_steal_backoff(xtc_exec_t *exec, int on);
XTC_API int  xtc_exec_get_steal_backoff(xtc_exec_t *exec);

/* @context ANY */
XTC_API int xtc_exec_set_preempt(xtc_exec_t *exec, int64_t interval_ns);
/* @context ANY */
XTC_API int  xtc_exec_stop(xtc_exec_t *exec);

/* @context ANY */
XTC_API int  xtc_exec_n_loops(xtc_exec_t *exec);

/*
 * From inside a task running on a loop, returns that loop's
 * 0-based index.  From any other thread returns -1.  Tests use this
 * to verify cross-loop spawn placement and steals.
 *
 * @context ANY
 */
XTC_API int  xtc_exec_loop_id(void);

/* Seastar-style per-shard API.  xtc_shard_id() is the 0-based index of
 * the loop the caller runs on (a standalone loop is shard 0 of 1; -1
 * off a loop); xtc_shard_count() is the number of shards (1 for a
 * standalone loop, 0 off a loop).  Index per-core state with these
 * for a shared-nothing design.
 *
 * @context ANY
 */
XTC_API int  xtc_shard_id(void);
XTC_API int  xtc_shard_count(void);

/* Borrow loop idx (0 .. n_loops - 1) of the executor, or NULL for a bad
 * index.  This is how a proc is placed on an executor:
 * xtc_proc_spawn(xtc_exec_loop(ex, i), ...).  The loop belongs to the
 * executor and lives until xtc_exec_destroy.
 *
 * @context ANY
 */
XTC_API xtc_loop_t *xtc_exec_loop(xtc_exec_t *exec, int idx);

/*
 * Per-loop work statistics, for observability and load-balance
 * diagnosis (e.g. confirming work stealing is distributing under a
 * tail-latency-sensitive workload).
 *
 *   tasks_run     -- task steps executed on this loop
 *   steals        -- tasks this loop successfully stole from a peer
 *
 * Since 2.9, where the loop thread's time goes and what waits on it:
 *
 *   busy_ns       -- time the loop thread spent outside a blocking poll
 *                    while xtc_loop_run or an executor worker drove it
 *   poll_wait_ns  -- time it spent blocked in a poll for I/O, a timer or
 *                    a wake.  busy_ns / (busy_ns + poll_wait_ns) is the
 *                    loop's utilization; both are counters (they only
 *                    grow), so take the rate between two reads.  Both
 *                    stay 0 under the simulator and on a loop stepped by
 *                    hand.
 *   runq_len      -- tasks runnable on this loop now (a snapshot)
 *   aio_inflight  -- xtc_aio_* ops issued from this loop and not yet
 *                    complete (a snapshot)
 *   aio_native    -- xtc_aio_* ops the backend's completion engine took
 *   aio_offloaded -- xtc_aio_* ops that ran on the blocking pool instead
 *                    (no native engine, xtc_loop_set_aio_offload, or a
 *                    full submission queue)
 *   aio_sq_full   -- of those, the ones the native engine refused for
 *                    want of a submission slot
 *   cq_overflow   -- polls that found completions waiting on the
 *                    kernel's completion-queue overflow list (io_uring;
 *                    0 elsewhere).  Rising means the ring is too small
 *                    for the load.
 *
 * Reads are lock-free snapshots of relaxed atomics; exactness across
 * a concurrently running executor is not guaranteed.
 */
typedef struct xtc_loop_stats {
	size_t   size;     /* sizeof(xtc_loop_stats_t): XTC_LOOP_STATS_INIT */
	uint64_t tasks_run;
	uint64_t steals;
	int64_t  busy_ns;        /* 2.9 */
	int64_t  poll_wait_ns;   /* 2.9 */
	uint64_t runq_len;       /* 2.9 */
	uint64_t aio_inflight;   /* 2.9 */
	uint64_t aio_native;     /* 2.9 */
	uint64_t aio_offloaded;  /* 2.9 */
	uint64_t aio_sq_full;    /* 2.9 */
	uint64_t cq_overflow;    /* 2.9 */
} xtc_loop_stats_t;

#define XTC_LOOP_STATS_INIT { .size = sizeof(xtc_loop_stats_t) }

/*
 * PUBLIC: int  xtc_exec_loop_stats __P((xtc_exec_t *, int, xtc_loop_stats_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_exec_loop_stats(xtc_exec_t *exec, int idx, xtc_loop_stats_t *out);

/*
 * Spawns.  These are the multi-loop equivalents of xtc_task_spawn /
 * xtc_coro_spawn; they may be called from any thread.
 *
 * @context ANY
 */
XTC_API int  xtc_exec_spawn(xtc_exec_t *exec, xtc_task_fn fn, void *user,
                            xtc_task_t **out_task);
XTC_API int  xtc_exec_spawn_on(xtc_exec_t *exec, int loop_idx,
                               xtc_task_fn fn, void *user, xtc_task_t **out_task);
XTC_API int  xtc_exec_async(xtc_exec_t *exec, xtc_coro_fn fn, void *arg,
                            xtc_task_t **out_task);
XTC_API int  xtc_exec_async_on(xtc_exec_t *exec, int loop_idx,
                               xtc_coro_fn fn, void *arg, xtc_task_t **out_task);

/*
 * L1 -- OPT-IN PROPORTIONAL-SHARE (WEIGHTED-FAIR) SCHEDULER.
 *
 * INSPIRED BY Glommio (Glauber Costa / ScyllaDB): Glommio's executor
 * gives each task queue SHARES (1..1000) and a Latency class, and a
 * CFS-style min-vruntime scheduler (account_vruntime: delta *
 * reciprocal_shares >> 12, reciprocal_shares = (1<<22)/shares) hands
 * each queue a weighted CPU fraction while a Latency::Matters(d) class
 * shrinks the preempt interval so it is checked within d.  This is the
 * one capability Glommio had that libxtc lacked.
 *
 * OFF BY DEFAULT WITH ZERO OVERHEAD: a loop with no class created runs
 * the exact plain-FIFO + work-stealing-deque path, byte-for-byte.  The
 * vruntime pick activates only once a class exists on a loop.
 *
 * xtc_exec_class_create tags a scheduling class on `loop` with `shares`
 * (1..1000) and an optional `latency_ns` bound (0 = none; a non-zero
 * bound shrinks the loop's effective yield/preempt interval so the
 * class is serviced promptly).  Returns the handle in *out.  A proc is
 * placed in a class via xtc_proc_opts_t.sched_class at spawn, or via
 * xtc_proc_set_class from inside the proc.  Returns XTC_E_INVAL on bad
 * args, XTC_E_AGAIN if the per-loop class cap is reached.
 *
 * xtc_exec_class_shares / _latency read a handle's parameters back
 * (0 on a NULL handle).
 *
 * PUBLIC: int  xtc_exec_class_create __P((xtc_loop_t *, int, int64_t, xtc_exec_class_t *));
 * PUBLIC: int  xtc_exec_class_shares __P((xtc_exec_class_t));
 * PUBLIC: int64_t xtc_exec_class_latency __P((xtc_exec_class_t));
 * PUBLIC: uint64_t xtc_exec_class_runs __P((xtc_exec_class_t));
 * PUBLIC: uint64_t xtc_exec_class_vruntime __P((xtc_exec_class_t));
 *
 * @context ANY
 */
XTC_API int  xtc_exec_class_create(xtc_loop_t *loop, int shares,
                                   int64_t latency_ns, xtc_exec_class_t *out);
XTC_API int  xtc_exec_class_shares(xtc_exec_class_t cls);
XTC_API int64_t xtc_exec_class_latency(xtc_exec_class_t cls);
XTC_API uint64_t xtc_exec_class_runs(xtc_exec_class_t cls);
XTC_API uint64_t xtc_exec_class_vruntime(xtc_exec_class_t cls);

/*
 * L3 -- OVER-BUDGET STALL WATCHDOG (opt-in, off by default).
 *
 * INSPIRED BY Glommio's stall detector (executor/stall.rs): when a
 * single task run exceeds a budget the runtime reports WHICH code
 * monopolized the core.  libxtc does it with a cheap in-loop
 * wall-clock check at the run-end boundary -- no watcher thread, no
 * signal -- so it is a single branch on a disabled flag when off.
 *
 * The report callback shape: `loop` and `task` name where it happened,
 * `ran_ns` is how long the run took, `budget_ns` the configured budget.
 * When no callback is set the runtime logs a WARN line and emits a
 * backtrace of the loop to stderr.
 *
 * xtc_loop_set_stall_budget arms the per-loop budget (0 = disable).
 * xtc_loop_set_stall_cb installs the report sink (NULL = log default).
 * xtc_exec_set_stall_budget is the convenience that arms every loop of
 * an executor at once.  xtc_loop_stall_count reads the over-budget
 * report count (telemetry).
 *
 * PUBLIC: void xtc_loop_set_stall_budget __P((xtc_loop_t *, int64_t));
 * PUBLIC: void xtc_loop_set_stall_cb __P((xtc_loop_t *, xtc_stall_fn, void *));
 * PUBLIC: void xtc_exec_set_stall_budget __P((xtc_exec_t *, int64_t));
 * PUBLIC: uint64_t xtc_loop_stall_count __P((const xtc_loop_t *));
 */
typedef void (*xtc_stall_fn)(xtc_loop_t *loop, xtc_task_t *task,
                             int64_t ran_ns, int64_t budget_ns, void *user);
/* @context ANY */
XTC_API void xtc_loop_set_stall_budget(xtc_loop_t *loop, int64_t budget_ns);
/* @context ANY */
XTC_API void xtc_loop_set_stall_cb(xtc_loop_t *loop, xtc_stall_fn cb,
                                   void *user);
/* @context ANY */
XTC_API void xtc_exec_set_stall_budget(xtc_exec_t *exec, int64_t budget_ns);
/* @context ANY */
XTC_API uint64_t xtc_loop_stall_count(const xtc_loop_t *loop);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 *
 * @context ANY
 * @context THREAD xtc_exec_fini
 */
XTC_DEPRECATED("use xtc_exec_create")
XTC_API int xtc_exec_init(xtc_exec_t **out, int n_loops);
XTC_DEPRECATED("use xtc_exec_destroy")
XTC_API int xtc_exec_fini(xtc_exec_t *exec);
XTC_DEPRECATED("use xtc_stall_fn") typedef xtc_stall_fn xtc_stall_cb;

#ifdef __cplusplus
}
#endif

#endif /* XTC_EXEC_H */
