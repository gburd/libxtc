/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_par.h
 *	A data-parallel fork-join pool for compute: N-1 OS worker threads
 *	plus the calling thread, which works as worker 0.  xtc_par_run
 *	splits [0, n) into chunks, hands each worker a slice, lets an idle
 *	worker steal from a busy one, and returns when every chunk is done.
 *	See xtc_par(3).
 *
 *	It is built for dispatches of a few microseconds each (a matmul's
 *	rows, a set of attention heads), where the dispatch-to-start and
 *	last-chunk-to-return latency are the whole budget:
 *
 *	  - between dispatches a worker polls for spin_ns, then sleeps on a
 *	    futex (WaitOnAddress on Windows, _umtx_op on FreeBSD);
 *	  - the join waits only for the workers that took part: a worker
 *	    that has not woken yet when the work runs out is not waited
 *	    for, and its slice is stolen by the others, so a worker whose
 *	    core is busy with another process costs its share, not the step;
 *	  - workers can be pinned (cpus), are named, register as plain
 *	    threads (xtc_thread_register), and show in xtc_inspect_pars and
 *	    xtc_dump.
 *
 *	Under the simulator (a sim build, or any run while xtc_sim_is_active)
 *	there are no threads: xtc_par_run steps the caller and N-1 virtual
 *	workers through the same join, claim, steal and leave code on the
 *	calling thread, in an order drawn from the run's seed, and some
 *	virtual workers wake late or not at all.  So a DST test of the
 *	consumer covers its partitioning (every worker index, every chunk
 *	boundary) and replays from the seed.  The virtual workers keep
 *	their state between the dispatches of one activation and start
 *	afresh under the next (xtc_sim_activate, or xtc_sim_exec_run), so a
 *	pool kept from run to run replays each seed as a new pool would.
 *	A pool made with threads, off the simulator, refuses to run while it
 *	is active (XTC_E_STATE): its threads would run fn outside the seed.
 */

#ifndef XTC_PAR_H
#define XTC_PAR_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_par xtc_par_t;

/* Run items [start, end) as worker `worker` (0 is xtc_par_run's caller;
 * 1..n_workers-1 the pool's threads).  Two calls with the same worker
 * index never overlap, so per-worker scratch indexed by it is safe. */
typedef void (*xtc_par_fn)(void *arg, int worker, int start, int end);

typedef struct xtc_par_opts {
	size_t      size;              /* sizeof(xtc_par_opts_t): XTC_PAR_OPTS_INIT */
	int         n_workers;         /* required, >= 1: threads + the caller */
	const int  *cpus;              /* n_workers - 1 CPUs, one per pool thread
	                                * (workers 1..n-1), or NULL: not pinned;
	                                * an entry < 0 leaves that thread unpinned */
	int64_t     spin_ns;           /* poll before sleeping; < 0: 100 us; 0: none */
	int         chunks_per_worker; /* chunk count per worker when xtc_par_run's
	                                * chunk is 0; default 8 */
	const char *name;              /* thread names, xtc_inspect; default "par" */
	int         qos;               /* xtc_qos_t for the pool threads;
	                                * 0 (XTC_QOS_DEFAULT) leaves them as the
	                                * system decides.  See xtc_thread_set_qos
	                                * (xtc_thread.h). */
	/*
	 * The contended window (2.6; ON by default on Linux since 2.7).  A
	 * thread that polls for spin_ns on a core another process wants
	 * competes with it for that core and loses the scheduler's wake
	 * credit, so on a shared core a SHORT poll is faster, while on a
	 * quiet one a long poll is what catches the next dispatch without a
	 * futex round trip.  The window lets each pool thread tell the two
	 * apart for itself: when a poller sees a gap between two clock reads
	 * that means it lost its core, and a SECOND such gap lands 5 to 50 ms
	 * after it, that thread (not the pool, unless contended_pool below
	 * says so) opens a lease of contended_ns and polls spin_contended_ns
	 * instead of spin_ns.  While the lease is open the thread reads its
	 * own run delay (the kernel's count of the time it was runnable and
	 * not running) at most once per half lease, and renews the lease
	 * only while that grew by 30% of the elapsed time, so a lease
	 * outlives the contention by at most one lease.
	 *
	 * Measured on a 32-vCPU x86-64 Linux host, 8 pinned workers polling
	 * 300 us, 50 runs per arm: +47% throughput at 100 us of work per
	 * dispatch and +62% at 200 us with a busy loop on one pool CPU, +15%
	 * at 20 us; and no run below the window-off band on an idle host, on
	 * a host busy with unpinned bursty load, or under bursts made to arm
	 * the trigger.  The 2.6 window (pool-wide, a fixed 1 s) measured
	 * +23% / +40% / -15% and lost up to 29% on a false opening, which is
	 * why it shipped off.  xtc_par(3) has the tables.
	 *
	 *   contended_ns         0: the default: a 50 ms lease where the kernel
	 *                        reports a thread's run delay (Linux, with
	 *                        /proc/thread-self/schedstat readable), the
	 *                        window off elsewhere.  < 0: off, every poll
	 *                        spin_ns, the same poll budget as 2.5.  > 0:
	 *                        the lease's length.  Note that < 0 means
	 *                        OFF here where it means "the default" for
	 *                        spin_ns and spin_contended_ns, because 2.6
	 *                        documented < 0 as off and a caller that
	 *                        wrote -1 for that keeps it.
	 *   spin_contended_ns    < 0: spin_ns / 6; 0: sleep at once while
	 *                        contended.
	 * Either over an hour is XTC_E_INVAL: both become deadlines on the
	 * pool clock.  A pool with spin_ns <= 0 does not poll at all, so its
	 * window is off whatever contended_ns says, and at the default
	 * spin_ns (100 us) the window almost never opens: a 100 us poll
	 * rarely contains a 200 us gap.  Each pool thread holds one
	 * descriptor for its run delay while the window is on.
	 * xtc_par_stat_t.windows and .preempts report it, and both count
	 * with the window off too.
	 *
	 * The lease is tuned, and measured, for a PINNED pool (cpus set):
	 * there the thread that shares a core with another process is
	 * always the same one, and its run delay keeps its lease alive.  In
	 * an unpinned pool the scheduler moves the threads among the CPUs,
	 * so the thread beside the other process keeps changing, and one
	 * that lands there with its lease closed polls the full spin_ns
	 * against it until two gaps of its own arm it.  contended_pool
	 * (below) is the remedy for such a pool when it shares a core with
	 * one steady competitor.
	 */
	int64_t     contended_ns;
	int64_t     spin_contended_ns;
	/* xtc_thread_sched_t for the pool threads (2.9), each applying it to
	 * itself as it starts; 0 (XTC_THREAD_SCHED_NORMAL) changes nothing.
	 * XTC_THREAD_SCHED_IDLE makes the pool yield its cores to every other
	 * thread, which is how a batch pool shares cores with loops; a
	 * platform without the policy is XTC_E_NOSYS at create
	 * (xtc_thread_set_sched, xtc_thread.h).  The caller, worker 0,
	 * keeps its own policy.  NB: contended_pool, appended after sched,
	 * is 64 bits so it starts at offset 80, not 76 (tail padding a
	 * caller built before it need not have zeroed). */
	int         sched;
	/*
	 * The contended window's scope in an UNPINNED pool (3.0).  0, the
	 * default: every pool's lease is per thread, as above.  1: in a pool
	 * with no pinned thread (cpus NULL, or no entry >= 0), one thread's
	 * arming opens EVERY thread's lease, so the thread the scheduler
	 * moves onto the busy core next polls short at once; each thread
	 * still renews its own lease by its own run delay.  A pinned pool
	 * ignores it and keeps the per-thread lease, because there the
	 * shared core is always the same thread's, and a pool-wide opening
	 * measured half the per-thread gain and lost 15% below 50 us of
	 * work per dispatch; so one opts struct can serve a caller's pinned
	 * and unpinned pools alike.  Any other value is XTC_E_INVAL.  A
	 * caller built before the field (an 80-byte opts) reads as 0.
	 *
	 * Measured with davros report 43's decode (8 unpinned threads on 8
	 * CPUs, a busy loop on one, a 1 s lease) on a 48-core x86-64 Linux
	 * host: 1 decoded 3.8% faster than 0, and about 1% slower than 2.6,
	 * whose window was pool-wide; at the 50 ms default lease it gained
	 * 0.4%.  Its cost is 2.6's: a false opening opens every lease.  On a
	 * host busy with bursty load on the pool's own CPUs, an unpinned
	 * bench pool at a 1 s lease lost a median 19.9% against the window
	 * off, where the per-thread lease lost 10.1%.  So set it for an
	 * unpinned pool that shares a core with a steady competitor and
	 * uses a long contended_ns; xtc_par(3) has the tables.  NB: a field
	 * appended after this one starts at offset 88.
	 */
	int64_t     contended_pool;
} xtc_par_opts_t;

#define XTC_PAR_OPTS_INIT \
	{ .size = sizeof(xtc_par_opts_t), .spin_ns = -1, \
	  .spin_contended_ns = -1 }

/*
 * PUBLIC: int  xtc_par_create __P((const xtc_par_opts_t *, xtc_par_t **));
 * PUBLIC: int  xtc_par_run __P((xtc_par_t *, xtc_par_fn, void *, int, int));
 * PUBLIC: void xtc_par_destroy __P((xtc_par_t *));
 */

/*
 * Start n_workers - 1 threads (pinned to cpus[i] when given) and return
 * the pool.  XTC_OK; XTC_E_INVAL for a bad option (n_workers < 1 or over
 * 1024, chunks_per_worker < 0, contended_ns or spin_contended_ns over an
 * hour, contended_pool other than 0 or 1); XTC_E_INVAL or XTC_E_NOSYS
 * from pinning (xtc_thread_set_cpus) when a CPU cannot be used;
 * XTC_E_NOMEM.
 *
 * @context ANY
 */
XTC_API int  xtc_par_create(const xtc_par_opts_t *opts, xtc_par_t **out);

/*
 * Run fn over [0, n) and return when every item has run.  chunk is the
 * number of items per call (the last call may get fewer); 0 picks
 * n / (n_workers * chunks_per_worker), at least 1.  The calling thread
 * works as worker 0 and BLOCKS until the dispatch is done: on a loop
 * thread that stalls every fiber of the loop.  One dispatch at a time:
 * a second xtc_par_run on the same pool while one runs (from another
 * thread, or from inside fn) returns XTC_E_STATE and runs nothing.
 * On a proc, kills are masked for the dispatch (a kill takes effect
 * once it has drained, and xtc_par_run does not return).  A proc that
 * exits inside fn drains the dispatch before its stack unwinds (the
 * unclaimed chunks do not run; no fn call outlives the frame), so arg
 * may be on its stack, and the pool stays usable.  So does destroying
 * the loop of a fiber (a proc or a coroutine) parked inside fn.
 *
 * A FAULT INSIDE fn (a bad pointer, a divide, an illegal instruction)
 * IS NEVER CONTAINED: it ends the process.  Containment is a proc
 * construct (xtc_fault_guard_install turns a fault on a proc's fiber
 * into that proc's death), and a pool thread runs no proc even when the
 * dispatching fiber is one -- the fault happens on a thread the guard
 * has nothing to unwind on.  What it DOES do, since 2.6, is reach
 * xtc_crash_handler_install's handler: the pool threads open the
 * synchronous fault signals, so a fault in fn prints the "xtc fatal
 * signal" dump and its backtrace before the process dies.  Before 2.6
 * the signal stayed blocked and the kernel's default action killed the
 * process with no dump at all.
 * NB: fn on a pool thread must not wait on anything the dispatching
 * fiber releases (a recovery record, a lock it holds, a message): the
 * drain of a destroy, which runs no record, waits for it forever.
 * In a forked child the pool refuses (XTC_E_STATE), and so does a pool
 * with threads while the simulator is active, or, in a native build, a
 * pool made under it once it is off.  XTC_OK; XTC_E_INVAL for a NULL
 * pool or fn, or n or chunk < 0; XTC_E_INTERNAL under the simulator for
 * a dispatch that would hang on threads.
 *
 * @context THREAD
 */
XTC_API int  xtc_par_run(xtc_par_t *p, xtc_par_fn fn, void *arg, int n,
             int chunk);

/* Stop and join the threads, then free the pool.  Not while a dispatch
 * runs (that aborts).  In a forked child it frees without joining.  A
 * no-op on NULL.
 *
 * @context THREAD
 */
XTC_API void xtc_par_destroy(xtc_par_t *p);

/*
 * Counters since xtc_par_create.  A dispatch "joins" a worker when the
 * worker takes part in it; a worker that wakes after the work ran out is
 * "late" and is not waited for.  The ns counters read the monotonic
 * clock off the simulator only (they are 0 under it).
 */
typedef struct xtc_par_stat {
	size_t   size;          /* sizeof(xtc_par_stat_t): XTC_PAR_STAT_INIT */
	uint64_t dispatches;    /* xtc_par_run calls that started work */
	uint64_t inline_runs;   /* of those, run on the caller alone (one chunk) */
	uint64_t chunks;        /* fn calls */
	uint64_t steals;        /* chunks run by a worker other than their slice's */
	uint64_t joins;         /* pool-thread joins */
	uint64_t late;          /* pool-thread wakes after the work ran out */
	uint64_t spin_hits;     /* dispatches a pool thread found while polling */
	uint64_t parks;         /* pool-thread sleeps between dispatches */
	uint64_t caller_parks;  /* sleeps of the caller waiting for the joined */
	int64_t  run_ns;        /* time inside xtc_par_run */
	int64_t  join_ns;       /* of that, from the caller's last chunk to return */
	int64_t  busy_ns;       /* pool threads' time inside dispatches */
	uint64_t loop_dispatches; /* of dispatches, made on a loop thread
	                           * (each stalled that loop's fibers) */
	/*
	 * The contended window (2.6), both counted whether or not the
	 * window is on.
	 *
	 * `windows` is the one that answers "are my cores shared": the
	 * number of times a pool thread's trigger ARMED, i.e. saw two gaps
	 * close enough together to mean a competitor rather than a stray.
	 * Nonzero means a thread lost its core repeatedly, and the rate
	 * (windows per second of run time) is how hard: on a 32-vCPU
	 * x86-64 host, with the window off, a pool sharing one core with a
	 * busy process armed 17 to 40 times a second (200 and 100 us of work
	 * per dispatch), against none on an idle one with a stray burst
	 * injected every 1.1 s.  Note that it counts armings and not leases
	 * opened from a closed state, which would saturate at one per
	 * lease.  An open lease shortens the polls that observe the gaps,
	 * so the same workload reports fewer armings with the window on
	 * than off, and a count taken with one setting does not compare
	 * with a count taken under another: to size the contention, read
	 * it with the window off (contended_ns < 0).
	 *
	 * `preempts` is the raw count of gaps a poller OBSERVED, which is
	 * the trigger's input and not a rate of lost cores: a poll measures
	 * only the gaps that land inside it, so a thread whose lease is open
	 * (polling spin_ns / 6) observes far fewer than one polling the
	 * full spin_ns.  Read it to see the trigger working, not to size
	 * the contention.
	 */
	uint64_t preempts;
	uint64_t windows;
} xtc_par_stat_t;

#define XTC_PAR_STAT_INIT { .size = sizeof(xtc_par_stat_t) }

/*
 * One worker, as xtc_inspect_pars reports it.
 */
typedef enum xtc_par_state {
	XTC_PAR_STATE_IDLE    = 0,   /* polling for the next dispatch */
	XTC_PAR_STATE_PARKED  = 1,   /* asleep until the next dispatch */
	XTC_PAR_STATE_RUNNING = 2    /* inside a dispatch */
} xtc_par_state_t;

#define XTC_PAR_NAME_MAX 16

typedef struct xtc_par_info {
	size_t   size;                  /* the LIBRARY's sizeof: XTC_FIELD_OK */
	char     name[XTC_PAR_NAME_MAX]; /* the pool's opts.name */
	uint64_t pool_id;               /* distinct per pool, never reused */
	int      worker;                /* 0 is the caller */
	int      n_workers;
	int      cpu;                   /* pinned CPU, -1 unpinned (worker 0: -1) */
	int      state;                 /* xtc_par_state_t (worker 0: RUNNING
	                                 * while a dispatch runs, else IDLE) */
	uint64_t chunks;                /* fn calls by this worker */
	uint64_t steals;
	uint64_t parks;
	int64_t  busy_ns;
} xtc_par_info_t;

typedef int (*xtc_inspect_par_fn)(const xtc_par_info_t *info, void *user);

/*
 * PUBLIC: int  xtc_par_stat __P((xtc_par_t *, xtc_par_stat_t *));
 * PUBLIC: int  xtc_inspect_pars __P((xtc_inspect_par_fn, void *));
 */

/* Fill *out (at most out->size bytes).  XTC_OK, or XTC_E_INVAL.
 *
 * @context ANY
 */
XTC_API int  xtc_par_stat(xtc_par_t *p, xtc_par_stat_t *out);

/*
 * Call cb once per worker of every live pool, pool by pool in creation
 * order, from a snapshot taken under the pool registry's lock (released
 * before cb runs; cb may call any xtc_par function except destroying a
 * pool it is being shown).  cb returns nonzero to stop.  Returns the
 * number of workers shown, or XTC_E_INVAL for a NULL cb.
 *
 * @context ANY
 */
XTC_API int  xtc_inspect_pars(xtc_inspect_par_fn cb, void *user);

#ifdef __cplusplus
}
#endif

#endif /* XTC_PAR_H */
