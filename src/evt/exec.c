/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/evt/exec.c
 *	The L2 multi-loop executor.  Owns N xtc_loop instances and N
 *	worker threads (one per loop).  See M5_CLAIMS.md.
 */

#include "xtc_int.h"
#include "xtc_log.h"     /* worker step errors */
#include "xtc_tail.h"     /* SCHED: idle-poll liveness */
#include "tail_int.h"     /* __xtc_tail_emit / __xtc_tail_on */
#include "xtc_probes.h"
#include "loop_int.h"
#include "io_int.h"      /* __xtc_io_cq_overflows */
#include "xtc_exec.h"
#include "xtc_thread.h"   /* XTC_LAYER_OK: xtc_thread_set_qos for the worker threads */
#include "xtc_async.h"
#include "xtc_preempt.h"
#include "preempt_int.h"
#include "sim_int.h"

#include <stdio.h>

extern int __xtc_loop_step_once(xtc_loop_t *loop);

/* Earliest pending sim-I/O event time for a loop's backend.  Provided by
 * io_sim.c only in a sim build; a non-sim build has no deferred sim I/O,
 * so the sim scheduler (compiled but never run off a sim build) gets a
 * stub that reports "none".  This keeps exec.c linkable in every build
 * while letting the sim scheduler account for in-flight deferred AIO. */
#if defined(XTC_IO_BACKEND_SIM)
extern int64_t __xtc_io_sim_next_due(xtc_io_t *io);
extern int __xtc_io_sim_defer_cb(xtc_io_t *io, int64_t due_ns,
    void (*fn)(void *), void (*drop)(void *), void *arg);
#else
static inline int64_t __xtc_io_sim_next_due(xtc_io_t *io)
{ (void)io; return -1; }
#endif

struct xtc_exec {
	int           n_loops;
	int           qos;             /* xtc_qos_t for the worker
	                                * threads, applied by each worker to
	                                * itself at start-up */
	xtc_loop_t  **loops;
	int          *loop_node;       /* NUMA node per loop (M5.5).  Plain
	                                * int storage; accessed as _Atomic (see
	                                * the (_Atomic int *) casts below) purely
	                                * for tear-free DEFINED concurrent access
	                                * of this steal-placement HINT -- each
	                                * worker writes its own slot once at
	                                * startup, thieves read others on the
	                                * steal path; relaxed, no ordering needed.
	                                * (Plain storage avoids passing an
	                                * _Atomic-qualified pointer to the void*
	                                * allocator -- MSVC C4090.) */
	int          *loop_cpu;        /* CPU loop i's thread pins itself
	                                * to at start, or NULL: no plan */
	__os_thread_t *workers;
	int stop_flag;
	int           started;
	int service_mode;                  /* 1: run until xtc_exec_stop, never
	                                    * idle-auto-stop (a supervised app is
	                                    * a long-running service, not a finite
	                                    * work pool that drains and exits).
	                                    * _Atomic: xtc_exec_set_service_mode may
	                                    * be called from any thread while
	                                    * xtc_exec_run's idle check reads it. */
	int64_t       preempt_interval_ns; /* 0 = off (default); >0 arms a
	                                    * per-worker preemption timer at
	                                    * this CPU-time interval (Phase 1
	                                    * cooperative-assisted preemption:
	                                    * a tick makes xtc_yield_if_due
	                                    * callers yield). */
	int eager_rebalance;               /* 0 = off (default): steal only when
	                                    * fully idle.  1 = a run-queue-empty
	                                    * loop steals before blocking, and
	                                    * enqueuing migratable work nudges an
	                                    * idle peer.  See
	                                    * xtc_exec_set_eager_rebalance. */
	int n_mig_loops;                   /* loops whose n_mig_alive > 0,
	                                    * moved only on a loop's 0 <-> 1
	                                    * edges (so it is read-mostly); may
	                                    * be transiently off by one while
	                                    * two edges race.  <= 0: nothing in
	                                    * the executor can be stolen. */
	int n_idle;                        /* workers currently in their idle
	                                    * poll; lets a producer cheaply tell
	                                    * whether any peer is worth nudging
	                                    * (no thundering herd if all busy). */
	int steal_backoff;                 /* 0 = off (default): an idle worker
	                                    * re-scans/polls on a fixed 1ms tick.
	                                    * 1 = after a streak of idle turns a
	                                    * worker grows its idle-poll timeout
	                                    * exponentially (1ms..cap), so an
	                                    * idle-heavy executor stops burning
	                                    * CPU on repeated empty steal scans
	                                    * (the 8.71% try_steal cost PG saw on
	                                    * tiny read-only work at 89%% idle).
	                                    * Any real work resets it.  A real-
	                                    * thread idle policy only (no sim
	                                    * analog), like eager_rebalance. */
};

/*
 * Per-loop steal helper.  Walk the steal-order list which prefers
 * NUMA-near victims first (same node as the calling loop), then
 * cross-node loops.  Within each tier the start point is randomized
 * so we don't always pound on the same victim.
 */
void *
__xtc_exec_try_steal(xtc_loop_t *me)
{
	xtc_exec_t *exec = me->exec;
	int i, n, start;
	int my_node;
	if (exec == NULL) return NULL;
	n = exec->n_loops;
	if (n <= 1) return NULL;
	my_node = exec->loop_node ?
	    xtc_atomic_load_i32((int *)&exec->loop_node[me->exec_id],
	        xtc_mo_relaxed) :
	    0;

	{
		/* Steal-victim start point.  Under a deterministic sim the
		 * choice is drawn from the seeded STEAL stream so the steal
		 * pattern replays; in production it is the cheap rotating
		 * thread-local counter. */
		if (__xtc_sim_active()) {
			start = (int)__xtc_sim_rng_range(XTC_SIM_RNG_STEAL,
			    (uint64_t)n);
		} else {
			static _Thread_local unsigned int rot = 0x9E3779B9u;
			rot += 0x9E3779B9u;
			start = (int)((rot >> 8) % (unsigned)n);
		}
	}

	/*
	 * No unpinned task is alive, so every deque is empty: skip the scan,
	 * which reads two cache lines of every other loop.  After the draw
	 * above, so that what the seed draws next does not depend on it.  A
	 * task spawned just now is not missed: both callers go on to
	 * __xtc_exec_steal_recheck_ns before they block, and that publishes
	 * steal_sleep and reads the count again.
	 */
	if (xtc_atomic_load_i32(&exec->n_mig_loops, xtc_mo_relaxed) <= 0)
		return NULL;

	/* Pass 1: same NUMA node. */
	for (i = 0; i < n; i++) {
		int idx = (start + i) % n;
		xtc_loop_t *victim;
		void *t;
		if (idx == me->exec_id) continue;
		/* Pass 1 prefers a same-node victim; a node not yet recorded
		 * (-1, carrier not started) on either side matches anything,
		 * so a fresh executor steals exactly as before. */
		if (exec->loop_node && my_node >= 0) {
			int vn =
			    xtc_atomic_load_i32((int *)&exec->loop_node[idx],
			        xtc_mo_relaxed);
			if (vn >= 0 && vn != my_node) continue;
		}
		victim = exec->loops[idx];
		if (xtc_deque_len(&victim->deque) == 0) continue;
		/* Buggify: under DST, occasionally skip a NUMA-near victim that
		 * has stealable work.  A legal pessimal choice -- the work stays
		 * on the victim and this thief falls through to pass 2 or retries
		 * next scheduler turn -- that exercises the less-ideal steal
		 * placement deterministically. */
		if (XTC_SIM_BUGGIFY("sched.steal.skip_near") && xtc_sim_fault(200))
			continue;
		/* Critical section: the steal CAS races the victim's owner
		 * popping its own deque bottom.  A DST fault point here lets a
		 * seeded run perturb/observe the steal-vs-pop interleaving. */
		XTC_SIM_FAULT_POINT("sched.steal.pre_cas");
		t = xtc_deque_steal(&victim->deque);
		if (t != NULL) {
			XTC_PROBE_SCHED_STEAL((int)me->id, (int)victim->id,
			    (uintptr_t)t);
			return t;
		}
	}
	/* Pass 2: any node. */
	for (i = 0; i < n; i++) {
		int idx = (start + i) % n;
		xtc_loop_t *victim;
		void *t;
		if (idx == me->exec_id) continue;
		victim = exec->loops[idx];
		if (xtc_deque_len(&victim->deque) == 0) continue;
		t = xtc_deque_steal(&victim->deque);
		if (t != NULL) {
			XTC_PROBE_SCHED_STEAL((int)me->id, (int)victim->id,
			    (uintptr_t)t);
			return t;
		}
	}
	return NULL;
}

/* Worker entry function.  arg is the xtc_loop the worker owns. */
int64_t __xtc_exec_steal_recheck_ns(xtc_loop_t *);

XTC_HOT
static void *
__xtc_exec_worker(void *arg)
{
	xtc_loop_t *loop = arg;
	xtc_exec_t *exec = loop->exec;
	int idle_streak = 0;   /* consecutive no-work turns (steal-backoff) */
	long step_errs = 0;    /* failed steps (logged, never fatal) */
	int pin_rc;

	__xtc_loop_thread_init();
	__xtc_current_loop = loop;
	/*
	 * This worker thread is the sole owner of `loop->io`.  Record it
	 * NOW, before running any fiber, so a work-stolen fiber's
	 * xtc_proc_wait_fd cleanup on THIS io from a peer thread always
	 * defers (never dels inline) -- see __xtc_io_set_owner.
	 */
	{
		extern void __xtc_io_set_owner(xtc_io_t *);
		__xtc_io_set_owner(loop->io);
	}
#if defined(XTC_DIAGNOSTIC)
	/* This worker thread owns `loop` for the executor's lifetime.  Record
	 * it so XTC_ASSERT_LOOP_OWNER catches any cross-loop mutation of an
	 * owner-only structure (deque / FIFO / timer heap / task slab) by a
	 * work-stolen fiber resuming on the wrong thread. */
	loop->owner_tid = pthread_self();
	loop->owner_set = 1;
#endif
	xtc_atomic_store_i32(&loop->running, 1, xtc_mo_release);
	__xtc_loop_time_mark(loop, LOOP_ST_BEGIN);
	/*
	 * Class this reactor thread.  The default biases onto the
	 * performance (P) cores on asymmetric hardware (Apple Silicon) and
	 * is a no-op elsewhere; an explicit xtc_exec_opts_t.qos overrides
	 * it, which is how a caller keeps these threads off Windows's
	 * EcoQoS (see xtc_thread_set_qos).  Applied by the worker to
	 * ITSELF, since both platform calls act on the calling thread.
	 */
	if (exec != NULL && exec->qos != XTC_QOS_DEFAULT)
		(void)xtc_thread_set_qos(exec->qos);
	else
		__os_thread_apply_default_qos();
	/* Pin first, so the node recorded below is the pinned one.  The
	 * plan was checked at create; a pin that fails now (the process's
	 * mask changed since) leaves the loop unpinned and says so. */
	if (exec->loop_cpu != NULL &&
	    (pin_rc = xtc_thread_set_cpus(&exec->loop_cpu[loop->exec_id],
	         1)) != XTC_OK)
		XTC_LOG_ERROR_F("xtc_exec: loop %d could not pin to CPU %d "
		    "(rc %d); it runs unpinned", loop->exec_id,
		    exec->loop_cpu[loop->exec_id], pin_rc);
	/* Record NUMA placement so the steal pass-1 can prefer same-node,
	 * and let a later xtc_thread_set_cpus on this thread record it
	 * again: a node read once goes stale when the loop is moved. */
	if (exec->loop_node != NULL) {
		xtc_atomic_store_i32((int *)&exec->loop_node[loop->exec_id],
		    __os_numa_current_node(), xtc_mo_relaxed);
		__os_thread_set_node_slot(&exec->loop_node[loop->exec_id]);
	}

	/* Preemption Phase 1: if enabled, arm a per-worker time slice.  A
	 * tick makes xtc_yield_if_due callers on this worker yield (see
	 * xtc_yield_check).  Off by default (preempt_interval_ns == 0).
	 *
	 * L2 (INSPIRED BY Glommio's need_preempt): on the io_uring backend,
	 * arm the ring-pointer preempt -- a rearmed TIMEOUT SQE on a
	 * dedicated ring, read as two relaxed loads with NO signal, NO
	 * wrong-thread-delivery bug -- as the cheap, signal-free source for
	 * the cooperative (Phase 1) yield-check.  The SIGVTALRM/kqueue
	 * CPU-time timer (the portable path) is still armed when EITHER the
	 * ring is unavailable (non-uring backend, or the ring could not
	 * init) OR signal-context involuntary yield (Phase 2) is enabled --
	 * Phase 2 redirects a fiber that never reaches a yield-check, which
	 * the ring cannot do; only the signal handler can.  So the common
	 * cooperative case on uring runs signal-free, and Phase 2 keeps its
	 * required signal. */
	if (exec->preempt_interval_ns > 0) {
		int ring_ok = (__xtc_io_uring_preempt_arm(loop->io,
		    exec->preempt_interval_ns) == XTC_OK);
		if (!ring_ok || __xtc_preempt_involuntary_enabled())
			(void)xtc_preempt_arm(exec->preempt_interval_ns);
	}

	/* Idle-poll backoff state: when steal_backoff is on, consecutive
	 * idle turns grow the poll timeout from 1ms up to a 32ms cap, so an
	 * idle-heavy worker stops re-scanning peers every millisecond. */
	{
	int64_t idle_poll_ns;
	for (;;) {
		int rc;
		if (xtc_atomic_load_i32(&exec->stop_flag, xtc_mo_relaxed))
			break;
		rc = __xtc_loop_step_once(loop);
		if (rc < 0) {
			/*
			 * A step error must NOT end the worker.  It used to
			 * `break` here, silently: the thread returned, and every
			 * fiber on this loop was stranded forever while
			 * xtc_exec_run kept waiting (n_alive > 0) -- the select-
			 * backend Blk6 hang, where a stale fd made select() fail
			 * with EBADF.  Report it, back off 1 ms so a persistent
			 * error does not spin, and keep serving the loop; only a
			 * stop request ends a worker.
			 */
			if (++step_errs <= 3 || (step_errs & 1023) == 0)
				XTC_LOG_ERROR_F("xtc_exec: loop %d step failed "
				    "(rc %d, %ld so far); worker continues",
				    loop->exec_id, rc, step_errs);
			(void)__os_sleep_ns(1000 * 1000LL);
			continue;
		}
		if (rc == 0) {
			/*
			 * No local work.  Step blocks on io_poll inside
			 * step_once when there are timers/fds; otherwise
			 * we have nothing to do -- the loop is done.
			 *
			 * But other loops might still be producing wakers
			 * for our parked tasks (cross-thread sends).  We
			 * sit on io_poll with a small timeout to remain
			 * responsive to inbox arrivals.
			 */
			xtc_io_event_t evs[8];
			int n_out, di;
			/* .fd = -1 before the poll; see the note in loop.c. */
			for (di = 0; di < (int)(sizeof evs / sizeof evs[0]);
			    di++)
				evs[di].fd = -1;
			/* Backoff: default 1ms; if enabled, grow toward 32ms
			 * across an idle streak (idle_streak counts turns that
			 * produced no work).  Any real work resets the streak. */
			if (xtc_atomic_load_i32(&exec->steal_backoff,
				xtc_mo_relaxed) &&
			    idle_streak > 4) {
				int shift = idle_streak - 4;
				if (shift > 5) shift = 5;   /* cap the growth */
				idle_poll_ns = (1LL << shift) * 1000 * 1000LL;
				if (idle_poll_ns > 32 * 1000 * 1000LL)
					idle_poll_ns = 32 * 1000 * 1000LL;
			} else {
				idle_poll_ns = 1 * 1000 * 1000LL;   /* 1ms */
			}
			if (idle_streak < (1 << 30))
				idle_streak++;
			/* Nothing stealable anywhere: block until a wake (the
			 * inbox, an fd/CQE, stop, or the mig_alive up-edge),
			 * not a 1ms tick -- the tick cost an idle 32-loop
			 * server ~2,000 io_uring_enter/s per loop. */
			if (__xtc_exec_steal_recheck_ns(loop) == 0)
				idle_poll_ns = -1;
			/* Mark this worker idle across the poll so a peer
			 * producing migratable work can nudge us (eager
			 * rebalance); cleared the instant we wake. */
			xtc_atomic_fetch_add_i32(&exec->n_idle, 1,
			    xtc_mo_relaxed);
			/* Producers nudge only a sleeping loop: publish it and
			 * re-check the inbox, or a wake pushed since the step's
			 * idle check would wait out the whole poll. */
			n_out = 0;
			if (!__xtc_inbox_sleep_begin(loop)) {
				__xtc_loop_time_mark(loop, LOOP_ST_WAIT);
				(void)xtc_io_poll(loop->io, evs, 8,
				    idle_poll_ns, &n_out);
				__xtc_loop_time_mark(loop, LOOP_ST_BUSY);
				__xtc_inbox_sleep_end(loop);
			}
			xtc_atomic_fetch_sub_i32(&exec->n_idle, 1,
			    xtc_mo_relaxed);
			XTC_PROBE_LOOP_POLL((int)loop->id, idle_poll_ns, n_out);
			/*
			 * Dispatch the events this poll reaped.  This poll is
			 * NOT just a sleep interrupted by the wakeup fd: a real
			 * I/O completion for a task parked on THIS loop (an
			 * aio/fsync CQE, or the blocking-pool completion pipe
			 * written by a pool worker -- a foreign thread w.r.t.
			 * this loop) can be the very event that wakes it.  If
			 * we drop those events on the floor and only drain the
			 * inbox, the parked fiber is never marked runnable: a
			 * one-shot fsync CQE reaped here is gone for good (the
			 * intermittent native wedge), and even a multishot/pipe
			 * readiness is only recovered on a later step -- so a
			 * fiber that parked on its own completion (e.g. holding
			 * an LWLock across xtc_aio_fdatasync) is stranded and
			 * everything waiting behind it wedges.  Dispatch here,
			 * exactly as __xtc_loop_step does after its poll.
			 */
			for (di = 0; di < n_out; di++)
				(void)__xtc_loop_dispatch_event(loop,
				    &evs[di]);
			/*
			 * xtc_tail SCHED liveness for the IDLE-poll path.
			 * A quiescent worker spends its time here, not in
			 * __xtc_loop_step's blocking poll, so instrumenting
			 * only that one left the most common "is this loop
			 * still turning?" case invisible -- and this is the
			 * path a loop takes while one of its fibers is parked
			 * on a completion.  Idle polls only (n_out == 0): a
			 * poll that dispatched work is already evidenced by
			 * the events it produced.
			 */
			if (n_out == 0 && __xtc_tail_on(XTC_TAIL_SCHED)) {
				xtc_pid_t lp;
				memset(&lp, 0, sizeof lp);
				lp.loop_id = loop->id;
				__xtc_tail_emit(XTC_TAIL_SCHED,
				    XTC_TAIL_LOOP_POLL, lp, 0);
			}
			(void)__xtc_inbox_drain(loop);
			/* Loop again; if exec stopped or no real work
			 * appeared, we'll exit on the next iteration. */
			if (xtc_atomic_load_i32(&exec->stop_flag,
				xtc_mo_relaxed))
				break;
		} else {
			idle_streak = 0;   /* real work: reset the backoff */
		}
	}
	}

	if (exec->preempt_interval_ns > 0) {
		__xtc_io_uring_preempt_disarm(loop->io);
		(void)xtc_preempt_disarm();
	}
	__xtc_loop_time_mark(loop, LOOP_ST_OFF);
	xtc_atomic_store_i32(&loop->running, 0, xtc_mo_release);
	/* Hand the io back: in-flight AIO on a SINGLE_ISSUER io_uring ring
	 * can only be reaped by this thread (see __xtc_io_owner_leave). */
	__xtc_io_owner_leave(loop->io);
	__os_thread_set_node_slot(NULL);
	__xtc_current_loop = NULL;
	return NULL;
}

/*
 * Turn the caller's placement options into one CPU per loop.  On XTC_OK
 * *out is NULL (no plan: the loops are not pinned) or an array the
 * caller frees, holding the loop count's CPUs and then their NUMA nodes
 * (entry n_loops + i is loop i's node), and *n_loops is the loop count
 * to use (PLACE_CORES with n_loops <= 0 makes it the core count).  Every
 * CPU is checked against xtc_topology, which lists exactly the CPUs this
 * thread may run on (the synthetic host under the simulator), so a plan
 * that passes here can be pinned.
 */
static int
exec_place_plan(const xtc_exec_opts_t *o, int *n_loops, int **out)
{
	xtc_topology_cpu_t *t;
	int *plan, n, i, j, k, rc, cap;

	*out = NULL;
	if (o->place != XTC_EXEC_PLACE_DEFAULT &&
	    o->place != XTC_EXEC_PLACE_CORES)
		return XTC_E_INVAL;
	if (o->cpus == NULL && o->place == XTC_EXEC_PLACE_DEFAULT)
		return XTC_OK;
	if (o->cpus != NULL &&
	    (o->place != XTC_EXEC_PLACE_DEFAULT || *n_loops <= 0))
		return XTC_E_INVAL;
	if ((n = xtc_topology(NULL, 0)) < 0)
		return n;
	if ((rc = __os_calloc((size_t)n + 1, sizeof *t, (void **)&t)) !=
	    XTC_OK)
		return rc;
	t[0].size = sizeof *t;
	if ((n = xtc_topology(t, n)) < 0) {
		__os_free(t);
		return n;
	}
	/* A CPU and a node per loop, or per listed CPU for PLACE_CORES. */
	cap = n > *n_loops ? n : *n_loops;
	if ((rc = __os_calloc(2 * (size_t)cap + 1, sizeof *plan,
	    (void **)&plan)) != XTC_OK) {
		__os_free(t);
		return rc;
	}
	k = 0;
	if (o->cpus != NULL) {
		/* Every requested CPU must be one the thread may run on. */
		for (i = 0; i < *n_loops && rc == XTC_OK; i++) {
			for (j = 0; j < n && t[j].cpu != o->cpus[i]; j++)
				;
			if (j == n)
				rc = XTC_E_INVAL;
			plan[i] = o->cpus[i];
		}
		k = *n_loops;
	} else {
		/* The first listed CPU of each core; a CPU whose core the
		 * platform does not report (-1) counts as a core of its own. */
		for (i = 0; i < n; i++) {
			for (j = 0; j < i && (t[i].core < 0 ||
			    t[j].core != t[i].core); j++)
				;
			if (j == i)
				plan[k++] = t[i].cpu;
		}
		if (*n_loops > k)
			rc = XTC_E_INVAL;
		else if (*n_loops > 0)
			k = *n_loops;
	}
	/* Each loop's node, from the topology, after its CPU list. */
	for (i = 0; i < k && rc == XTC_OK; i++) {
		for (j = 0; j < n && t[j].cpu != plan[i]; j++)
			;
		plan[k + i] = j < n ? t[j].node : -1;
	}
	__os_free(t);
	if (rc != XTC_OK) {
		__os_free(plan);
		return rc;
	}
	*n_loops = k;
	*out = plan;
	return XTC_OK;
}

/* PUBLIC: int xtc_exec_create __P((const xtc_exec_opts_t *, xtc_exec_t **)); */
int
xtc_exec_create(const xtc_exec_opts_t *opts, xtc_exec_t **out)
{
	xtc_exec_opts_t o;
	xtc_exec_t *e;
	int *plan;
	int rc, i, n_loops;

	if (out == NULL) return XTC_E_INVAL;
	/* Read the caller's opts only up to its .size: unset fields default. */
	memset(&o, 0, sizeof o);
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, NULL, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	n_loops = o.n_loops;
	if (o.qos != XTC_QOS_DEFAULT && o.qos != XTC_QOS_EFFICIENT &&
	    o.qos != XTC_QOS_PERFORMANCE)
		return XTC_E_INVAL;
	if ((rc = exec_place_plan(&o, &n_loops, &plan)) != XTC_OK)
		return rc;

	if (n_loops <= 0) {
		n_loops = __os_ncpus();
		if (n_loops <= 0) n_loops = 4;
	}

	if ((rc = __os_calloc(1, sizeof *e, (void **)&e)) != XTC_OK) {
		__os_free(plan);
		return rc;
	}
	e->loop_cpu = plan;
	if ((rc = __os_calloc((size_t)n_loops, sizeof *e->loops,
	    (void **)&e->loops)) != XTC_OK) {
		__os_free(plan); __os_free(e); return rc;
	}
	if ((rc = __os_calloc((size_t)n_loops, sizeof *e->workers,
	    (void **)&e->workers)) != XTC_OK) {
		__os_free(plan); __os_free(e->loops); __os_free(e); return rc;
	}
	if ((rc = __os_calloc((size_t)n_loops, sizeof *e->loop_node,
	    (void **)&e->loop_node)) != XTC_OK) {
		__os_free(plan); __os_free(e->workers); __os_free(e->loops);
		__os_free(e); return rc;
	}
	/* A loop's NUMA node is unknown (-1) until its carrier thread starts
	 * and records it, unless the plan already says where the loop will
	 * run.  calloc's 0 would read as "node 0" and falsely match a node-0
	 * device in xtc_batch_loop_for_device. */
	for (i = 0; i < n_loops; i++)
		xtc_atomic_store_i32((int *)&e->loop_node[i],
		    plan != NULL ? plan[n_loops + i] : -1, xtc_mo_relaxed);
	xtc_atomic_store_i32(&e->stop_flag, 0, xtc_mo_relaxed);
	e->n_loops = n_loops;
	e->qos = (int)o.qos;   /* one of the three, checked above */
	e->started = 0;

	for (i = 0; i < n_loops; i++) {
		if ((rc = xtc_loop_create(&e->loops[i])) != XTC_OK) {
			while (--i >= 0) xtc_loop_destroy(e->loops[i]);
			/* loop_node is allocated above and must be released here
			 * too -- omitting it leaked the array on every
			 * partially-constructed executor (ASan-caught by the
			 * allocation-failure sweep in
			 * test/coverage/test_fault_inject.c). */
			__os_free(e->loop_node);
			__os_free(e->loop_cpu);
			__os_free(e->workers);
			__os_free(e->loops);
			__os_free(e);
			return rc;
		}
		e->loops[i]->exec_id = i;
		e->loops[i]->exec = e;
	}

	*out = e;
	return XTC_OK;
}

/* PUBLIC: void xtc_exec_destroy __P((xtc_exec_t *)); */
void
xtc_exec_destroy(xtc_exec_t *e)
{
	int i;
	if (e == NULL)
		return;
	/* A proc parked on one loop can be linked on, or woken through,
	 * another: unlink them all while every loop still exists. */
	for (i = 0; i < e->n_loops; i++)
		if (e->loops[i] != NULL && __xtc_loop_unwait_hook != NULL)
			__xtc_loop_unwait_hook(e->loops[i]);
	for (i = 0; i < e->n_loops; i++)
		if (e->loops[i] != NULL)
			xtc_loop_destroy(e->loops[i]);
	__os_free(e->loops);
	__os_free(e->workers);
	__os_free(e->loop_node);
	__os_free(e->loop_cpu);
	__os_free(e);
}

/*
 * Aggregate "is the executor still doing useful work?"  Sums:
 *   - n_alive across all loops (tasks not yet DONE)
 *   - deque lengths (queued runnable tasks)
 *   - inbox head pointers (pending cross-thread messages)
 *   - per-loop pending timers (raw count; cancelled entries count)
 * Returns 1 if any of these is non-zero; 0 if globally idle.
 *
 * IMPORTANT: this runs on the supervisor thread (main), concurrently
 * with workers that own each loop.  Every read here must be
 * side-effect-free and atomic.  We deliberately do NOT call
 * __xtc_timer_heap_next_deadline() because that function mutates the
 * heap by popping cancelled entries, racing with the owning worker,
 * and we do not read the owner-only n_timers (a data race TSan
 * reported): the worker publishes its timer count in n_timers_pub
 * after every task run and timer drain.  The supervisor double-checks
 * after a short sleep before stopping, which absorbs a stale read.
 */
static int
__exec_has_work(xtc_exec_t *e)
{
	int i;
	for (i = 0; i < e->n_loops; i++) {
		xtc_loop_t *l = e->loops[i];
		if (xtc_atomic_load_i32(&l->n_alive, xtc_mo_relaxed) > 0)
			return 1;
		if (xtc_deque_len(&l->deque) > 0) return 1;
		if (xtc_atomic_load_i32(&l->n_timers_pub, xtc_mo_relaxed) > 0)
			return 1;
		if (__xtc_inbox_nonempty(&l->inbox)) return 1;
	}
	return 0;
}

/* PUBLIC: void xtc_exec_set_service_mode __P((xtc_exec_t *, int)); */
void
xtc_exec_set_service_mode(xtc_exec_t *e, int on)
{
	if (e != NULL)
		xtc_atomic_store_i32(&e->service_mode, on ? 1 : 0,
		    xtc_mo_relaxed);
}

/* PUBLIC: int  xtc_exec_get_service_mode __P((xtc_exec_t *)); */
int
xtc_exec_get_service_mode(xtc_exec_t *e)
{
	return (e != NULL) &&
	    xtc_atomic_load_i32(&e->service_mode, xtc_mo_relaxed);
}

/* PUBLIC: void xtc_exec_set_eager_rebalance __P((xtc_exec_t *, int)); */
void
xtc_exec_set_eager_rebalance(xtc_exec_t *e, int on)
{
	if (e != NULL)
		xtc_atomic_store_i32(&e->eager_rebalance, on ? 1 : 0,
		    xtc_mo_relaxed);
}

/* PUBLIC: int  xtc_exec_get_eager_rebalance __P((xtc_exec_t *)); */
int
xtc_exec_get_eager_rebalance(xtc_exec_t *e)
{
	return (e != NULL) &&
	    xtc_atomic_load_i32(&e->eager_rebalance, xtc_mo_relaxed);
}

/* PUBLIC: void xtc_exec_set_steal_backoff __P((xtc_exec_t *, int)); */
void
xtc_exec_set_steal_backoff(xtc_exec_t *e, int on)
{
	if (e != NULL)
		xtc_atomic_store_i32(&e->steal_backoff, on ? 1 : 0,
		    xtc_mo_relaxed);
}

/* PUBLIC: int  xtc_exec_get_steal_backoff __P((xtc_exec_t *)); */
int
xtc_exec_get_steal_backoff(xtc_exec_t *e)
{
	return (e != NULL) &&
	    xtc_atomic_load_i32(&e->steal_backoff, xtc_mo_relaxed);
}

/*
 * Internal helpers for the eager-rebalance path (called from loop.c,
 * which sees struct xtc_exec only as an opaque forward decl).
 */

/*
 * How long a run-queue-empty executor loop may block in its poller
 * before it looks for stealable peer work again, or 0 for no bound
 * (standalone loop, or a single-loop executor: nobody to steal from).
 * It matches the worker's idle-poll tick (1 ms, or the 32 ms backoff
 * cap when steal backoff is on), so a loop that owns parked fibers and
 * timers rebalances as often as a fully idle one.
 */
int64_t
__xtc_exec_steal_recheck_ns(xtc_loop_t *me)
{
	xtc_exec_t *e = me->exec;
	if (e == NULL || e->n_loops <= 1)
		return 0;
	/*
	 * Only unpinned tasks can be stolen.  If there is none anywhere, a
	 * re-check would find nothing, so block until this loop's own
	 * deadline (1.55 behaviour for a loop holding parked pinned fibers).
	 * Dekker with __xtc_exec_mig_alive: publish steal_sleep, then look
	 * again; an up-edge that raises n_mig_loops after our read sees the
	 * flag and wakes us (the wake byte persists until our poll).  A
	 * stale flag costs at most one spurious wake.
	 */
	if (xtc_atomic_load_i32(&e->n_mig_loops, xtc_mo_relaxed) <= 0) {
		xtc_atomic_store_i32(&me->steal_sleep, 1, xtc_mo_seq_cst);
		if (xtc_atomic_load_i32(&e->n_mig_loops, xtc_mo_seq_cst) <= 0)
			return 0;
	}
	if (xtc_atomic_load_i32(&e->steal_backoff, xtc_mo_relaxed))
		return 32 * 1000 * 1000LL;
	return 1000 * 1000LL;
}

/*
 * Count a live unpinned task homed on l (delta 1 at spawn, -1 at DONE).
 * On l's 0 -> 1 edge, wake every loop that blocked past the steal
 * re-check because nothing was stealable (see above).
 */
void
__xtc_exec_mig_alive(xtc_loop_t *l, int delta)
{
	xtc_exec_t *e = l->exec;
	int i, old;
	if (e == NULL)
		return;
	old = xtc_atomic_fetch_add_i32(&l->n_mig_alive, delta, xtc_mo_relaxed);
	if (delta < 0) {
		if (old == 1)                     /* 1 -> 0: down-edge */
			xtc_atomic_fetch_sub_i32(&e->n_mig_loops, 1,
			    xtc_mo_seq_cst);
		return;
	}
	if (old != 0)
		return;
	xtc_atomic_fetch_add_i32(&e->n_mig_loops, 1,
	    xtc_mo_seq_cst); /* 0 -> 1: up-edge */
	for (i = 0; i < e->n_loops; i++) {
		xtc_loop_t *p = e->loops[i];
		if (p != l &&
		    xtc_atomic_load_i32(&p->steal_sleep, xtc_mo_seq_cst) != 0 &&
		    xtc_atomic_exchange_i32(&p->steal_sleep, 0,
		        xtc_mo_seq_cst) != 0)
			(void)xtc_io_wakeup(p->io);
	}
}

/*
 * A migratable task was just pushed to `producer`'s stealable deque.
 * Under eager rebalance, nudge ONE idle peer loop (via its poller
 * wakeup) so it re-checks and steals promptly instead of waiting for a
 * poll edge.  Bounded to a single wake and only when a peer is actually
 * idle (n_idle > 0), so there is no thundering herd and no cost when
 * every loop is busy.  No-op off an executor or when eager is off.
 */
void
__xtc_exec_nudge_idle_peer(xtc_loop_t *producer)
{
	xtc_exec_t *e = producer->exec;
	int i, n, start;

	if (e == NULL ||
	    !xtc_atomic_load_i32(&e->eager_rebalance, xtc_mo_relaxed))
		return;
	if (xtc_atomic_load_i32(&e->n_idle, xtc_mo_relaxed) <= 0)
		return;   /* no idle peer worth waking */

	n = e->n_loops;
	/* Start the scan just past the producer so we don't always nudge
	 * loop 0; wake the first peer other than ourselves. */
	start = producer->exec_id + 1;
	for (i = 0; i < n; i++) {
		int idx = (start + i) % n;
		if (idx == producer->exec_id) continue;
		(void)xtc_io_wakeup(e->loops[idx]->io);
		return;   /* one wake is enough; the woken loop steals */
	}
}

/* PUBLIC: int xtc_exec_set_preempt __P((xtc_exec_t *, int64_t)); */
/*
 * Enable cooperative-assisted preemption (M_PREEMPTION Phase 1): each
 * worker arms a per-worker CPU-time timer at `interval_ns`; a tick makes
 * this worker's xtc_yield_if_due() callers yield, so a long compute
 * fiber that touches a yield-check periodically is time-sliced without
 * a manual budget.  interval_ns == 0 disables (the default).  Must be
 * set BEFORE xtc_exec_run (workers read it at start).  Returns
 * XTC_E_NOSYS if the platform lacks per-thread CPU-time timers (the
 * setting is stored but arming will no-op), XTC_E_INVAL on a NULL exec.
 * NOTE: this does NOT preempt a fiber that never reaches a yield-check;
 * that is Phase 2 (signal-context involuntary yield).
 */
int
xtc_exec_set_preempt(xtc_exec_t *e, int64_t interval_ns)
{
	if (e == NULL)
		return XTC_E_INVAL;
	e->preempt_interval_ns = interval_ns < 0 ? 0 : interval_ns;
	if (interval_ns > 0 && !xtc_preempt_supported())
		return XTC_E_NOSYS;
	return XTC_OK;
}

/* PUBLIC: int xtc_exec_run __P((xtc_exec_t *)); */
int
xtc_exec_run(xtc_exec_t *e)
{
	int i, rc;
	if (e == NULL) return XTC_E_INVAL;
	if ((rc = __xtc_sim_require_run("xtc_exec_run")) != XTC_OK)
		return rc;
	xtc_atomic_store_i32(&e->stop_flag, 0, xtc_mo_relaxed);
	/* Seed the published timer counts (timers set before the run). */
	for (i = 0; i < e->n_loops; i++)
		xtc_atomic_store_i32(&e->loops[i]->n_timers_pub,
		    e->loops[i]->n_timers, xtc_mo_relaxed);

	/* Spawn worker threads. */
	for (i = 0; i < e->n_loops; i++) {
		if ((rc = __os_thread_create(&e->workers[i],
		    __xtc_exec_worker, e->loops[i])) != XTC_OK) {
			xtc_atomic_store_i32(&e->stop_flag, 1, xtc_mo_relaxed);
			while (--i >= 0) {
				(void)xtc_io_wakeup(e->loops[i]->io);
				(void)__os_thread_join(&e->workers[i], NULL);
			}
			return rc;
		}
	}
	e->started = 1;

	/*
	 * Supervise from the calling thread.  Periodically check whether
	 * every loop is idle; if so, signal stop and join.
	 * Caller may also call xtc_exec_stop from any thread.
	 *
	 * In service mode (a supervised xtc_app) the idle check is skipped
	 * entirely: the application is a long-running service that runs
	 * until xtc_exec_stop is called explicitly (by xtc_app_stop or the
	 * supervisor on a restart-intensity giveup).  Without this a
	 * transient all-idle window during startup -- after the first
	 * children exit but before the rest have been scheduled across
	 * loops -- would stop the whole application prematurely.
	 */
	for (;;) {
		if (xtc_atomic_load_i32(&e->stop_flag, xtc_mo_relaxed))
			break;
		if (!xtc_atomic_load_i32(&e->service_mode, xtc_mo_relaxed) &&
		    !__exec_has_work(e)) {
			/*
			 * Confirm with a small re-check window: a worker
			 * might be mid-step.  Sleep ~1 ms, then re-check.
			 * Two consecutive idle observations -> stop.
			 */
			(void)__os_sleep_ns(1 * 1000 * 1000LL);
			if (!__exec_has_work(e)) {
				xtc_atomic_store_i32(&e->stop_flag, 1,
				    xtc_mo_relaxed);
				for (i = 0; i < e->n_loops; i++)
					(void)xtc_io_wakeup(e->loops[i]->io);
				break;
			}
		}
		(void)__os_sleep_ns(2 * 1000 * 1000LL);    /* 2 ms */
	}

	for (i = 0; i < e->n_loops; i++)
		(void)__os_thread_join(&e->workers[i], NULL);
	e->started = 0;
	return XTC_OK;
}

/* ---- deterministic simulation scheduler (DST, phase 3) ---------- *
 *
 * Runs the executor's N loops as N cooperatively-scheduled entities on
 * the CALLING thread (no worker threads), under a seed-determined
 * interleaving, against the virtual clock.  The identical loop /
 * work-stealing / cross-loop / shared-latch CODE runs (via
 * __xtc_loop_step_once); only WHICH runnable loop advances next, and
 * when virtual time advances, are decided by the seed -- so the whole
 * run replays byte-for-byte from (seed, config).
 *
 * Requires a sim build (XTC_IO_BACKEND_SIM): the sim I/O backend's
 * xtc_io_poll never blocks, so __xtc_loop_step_once always returns
 * promptly and this scheduler -- not a kernel poller -- owns blocking
 * and advancing the clock.  The parking primitives (amutex/arwlock/
 * recv) already yield the fiber to the per-thread coro scheduler, so a
 * parked task simply is not re-run until its waker fires on a later
 * step of its loop.
 */

/*
 * A loop is RUNNABLE NOW if it has a task it can actually advance: a
 * ready task on the owner FIFO (q_head) or the stealable deque, a timer
 * already due at the current virtual time, or a pending cross-loop
 * inbox message.  Note: n_alive > 0 does NOT imply runnable -- an alive
 * proc may be PARKED (awaiting a timer, fd, or cross-loop waker), and
 * treating a parked-only loop as runnable would spin the scheduler
 * forever (it would keep being picked, make no progress, and the
 * virtual clock would never advance to fire its timer).  When no loop
 * is runnable the scheduler advances the clock to the earliest pending
 * deadline, which makes that timer due and the owning loop runnable on
 * the next iteration.
 *
 * `peer_stealable` is the total length of OTHER loops' stealable deques
 * (computed once per scheduler iteration): an otherwise-idle loop is
 * also runnable when a peer has stealable work, so the deterministic
 * scheduler can pick it and exercise the work-stealing path (its
 * step_once then steals).  This is bounded -- a step that steals shrinks
 * the global stealable count, and a step that fails to steal (a peer
 * raced it away) finds peer_stealable == 0 next iteration -- so it
 * cannot spin.
 */
static int
__sim_loop_runnable(xtc_loop_t *l, int64_t now_ns, int64_t peer_stealable)
{
	int64_t dl, iod;
	if (l->q_head != NULL)
		return 1;
	if (xtc_deque_len(&l->deque) > 0)
		return 1;
	/* L1 proportional-share: a loop with a ready task on ANY of its
	 * run classes is runnable (the class FIFOs are the class-tagged
	 * equivalent of q_head).  Without this the sim would mistake a loop
	 * whose only ready work is class-tagged for quiescent/deadlocked. */
	if (l->n_classes > 0) {
		int ci;
		for (ci = 0; ci < l->n_classes; ci++)
			if (l->classes[ci].in_use &&
			    l->classes[ci].q_head != NULL)
				return 1;
	}
	if (__xtc_inbox_nonempty(&l->inbox))
		return 1;   /* ANTI-LOST-WAKEUP INVARIANT: a loop with a pending
	             * cross-thread enqueue (spawn PUBLISH / mailbox WAKE) is
	             * ALWAYS runnable.  Unlike the real backends -- which
	             * rely on a wakeup-fd nudge whose re-arm ordering can race
	             * the park (the io_uring / event-port idle-loop wake miss,
	             * carrier report 2026-07-06) -- the sim decides runnability
	             * by DIRECTLY inspecting the inbox, so a foreign enqueue
	             * can never be lost here.  This makes DST a structural
	             * guard for the lost-wakeup class: a message enqueued onto
	             * a parked loop is deterministically scheduled, or the run
	             * fails quiescence.  See test_sim_wake_park. */
	dl = __xtc_timer_heap_next_deadline(l);
	if (dl >= 0 && dl <= now_ns)
		return 1;
	/* A sim-I/O event (readiness or a deferred AIO completion) due at
	 * the current virtual time makes the loop runnable -- step_once
	 * polls the sim backend and dispatches it, waking the parked op. */
	iod = (l->io != NULL) ? __xtc_io_sim_next_due(l->io) : -1;
	if (iod >= 0 && iod <= now_ns)
		return 1;
	/*
	 * Idle locally, but a peer has stealable work and this loop is part
	 * of an executor -> runnable: its step reaches the steal (an empty
	 * run queue steals before blocking whether or not the loop has a
	 * pending timer or I/O -- loop.c, step 2), and a successful steal
	 * shrinks the peers' stealable total, so this cannot spin.  This
	 * used to require no pending timer/io unless eager rebalance was on,
	 * mirroring the old real-executor rule that a loop with any pending
	 * timer never stole.
	 */
	if (peer_stealable > 0 && l->exec != NULL)
		return 1;
	return 0;
}

/* Total stealable (deque) work across all loops EXCEPT `except_id`. */
static int64_t
__sim_peer_stealable(xtc_exec_t *e, int except_id)
{
	int64_t total = 0;
	int i;
	for (i = 0; i < e->n_loops; i++) {
		if (i == except_id)
			continue;
		total += (int64_t)xtc_deque_len(&e->loops[i]->deque);
	}
	return total;
}

/* The earliest pending event (timer OR deferred sim-I/O) across all
 * loops, or -1 if none.  Used to advance the virtual clock when no loop
 * is runnable now -- so an in-flight deferred AIO completion is not
 * mistaken for a deadlock. */
static int64_t
__sim_earliest_deadline(xtc_exec_t *e)
{
	int64_t best = -1;
	int i;
	for (i = 0; i < e->n_loops; i++) {
		xtc_loop_t *l = e->loops[i];
		int64_t dl = __xtc_timer_heap_next_deadline(l);
		int64_t iod = (l->io != NULL) ? __xtc_io_sim_next_due(l->io) : -1;
		if (dl >= 0 && (best < 0 || dl < best))
			best = dl;
		if (iod >= 0 && (best < 0 || iod < best))
			best = iod;
	}
	return best;
}

/* ---- DST invariant checker + state hash (phase 4) ---- */

/*
 * PUBLIC: int xtc_sim_check __P((xtc_exec_t *));
 *
 * Cheap structural invariants over every loop, meant to run after each
 * sim step (the scheduler calls it when checking is enabled).  Returns
 * XTC_OK if all hold, XTC_E_INTERNAL on the first violation.  These
 * catch corruption the moment a step produces it, at the exact seeded
 * interleaving that triggered it.
 */
int
xtc_sim_check(xtc_exec_t *e)
{
	int i;
	if (e == NULL) return XTC_E_INVAL;
	for (i = 0; i < e->n_loops; i++) {
		xtc_loop_t *l = e->loops[i];
		int64_t len = (int64_t)xtc_deque_len(&l->deque);
		int nalive = xtc_atomic_load_i32(&l->n_alive, xtc_mo_relaxed);
		/* Deque length within [0, CAP]: a negative or oversized span
		 * means top/bottom corruption or a torn steal. */
		if (len < 0 || len > XTC_DEQUE_CAP)
			return XTC_E_INTERNAL;
		/* Alive count is never negative (underflow on a double-reap). */
		if (nalive < 0)
			return XTC_E_INTERNAL;
		/* Timer count is never negative, and never exceeds capacity
		 * (an oversized n_timers means a heap push overran its
		 * backing array). */
		if (l->n_timers < 0 || l->n_timers > l->cap_timers)
			return XTC_E_INTERNAL;
		/* The min-heap invariant at the root: the top timer's deadline
		 * is <= its children's, so the earliest deadline sits at index
		 * 0 (what the scheduler reads to advance the virtual clock).  A
		 * violated root means a broken sift, which would make the
		 * scheduler advance the clock to the wrong time.  The root
		 * slot's key must also still be its node's deadline (a node
		 * re-timed while queued would fire at the stale key). */
		if (l->n_timers >= 1 && l->timers != NULL &&
		    l->timers[0].deadline_ns != l->timers[0].t->deadline_ns)
			return XTC_E_INTERNAL;
		if (l->n_timers >= 2 && l->timers != NULL) {
			int64_t top = l->timers[0].deadline_ns;
			if (l->timers[1].deadline_ns < top)
				return XTC_E_INTERNAL;
			if (l->n_timers >= 3 &&
			    l->timers[2].deadline_ns < top)
				return XTC_E_INTERNAL;
		}
		/* Slow-path FIFO run-queue coherence: head NULL iff tail NULL
		 * (a half-cleared queue drops or duplicates a ready task). */
		if ((l->q_head == NULL) != (l->q_tail == NULL))
			return XTC_E_INTERNAL;
		/* Recycled-task free-list count is never negative. */
		if (l->task_free_n < 0)
			return XTC_E_INTERNAL;
	}
	return XTC_OK;
}

/*
 * PUBLIC: uint64_t xtc_sim_state_hash __P((xtc_exec_t *));
 *
 * A 64-bit digest of the observable per-loop state (tasks run, steals,
 * alive, timer count) folded in loop order.  Two runs with the same
 * (seed, config) must produce the same hash -- a stronger replay
 * assertion than a single application counter.  Folds only LOGICAL
 * state (counters), never pointers or timing.
 */
uint64_t
xtc_sim_state_hash(xtc_exec_t *e)
{
	uint64_t h = 0xCBF29CE484222325ull;   /* FNV-1a basis */
	int i;
	if (e == NULL) return 0;
	for (i = 0; i < e->n_loops; i++) {
		xtc_loop_t *l = e->loops[i];
		uint64_t v[4];
		int k;
		v[0] = xtc_atomic_load_u64(&l->n_tasks_run, xtc_mo_relaxed);
		v[1] = xtc_atomic_load_u64(&l->n_steals, xtc_mo_relaxed);
		v[2] = (uint64_t)(unsigned)xtc_atomic_load_i32(&l->n_alive,
		    xtc_mo_relaxed);
		v[3] = (uint64_t)(unsigned)l->n_timers;
		for (k = 0; k < 4; k++) {
			h ^= v[k];
			h *= 0x100000001B3ull;       /* FNV-1a prime */
		}
	}
	return h;
}

/*
 * PUBLIC: int xtc_sim_exec_run __P((xtc_exec_t *, uint64_t, long));
 *
 * Activate sim (seed) + the virtual clock, then drive the loops
 * deterministically until quiescence (no runnable loop and no pending
 * timer), the step budget is hit, or xtc_exec_stop is called.  max_steps
 * <= 0 means unbounded.  XTC_E_NOSYS off a sim build.  Returns XTC_OK on
 * clean quiescence, XTC_E_AGAIN
 * if the step budget was exhausted with work remaining (a possible
 * livelock -- inspect), XTC_E_DEADLK if the system stopped with procs
 * still alive but all parked (a deadlock: no waker can arrive), or a
 * negative code on a loop-step error / invariant violation.
 */
static int __sim_exec_run(xtc_exec_t *e, uint64_t seed, int64_t max_steps);

int
xtc_sim_exec_run(xtc_exec_t *e, uint64_t seed, int64_t max_steps)
{
#if defined(XTC_IO_BACKEND_SIM)
	return __sim_exec_run(e, seed, max_steps);
#else
	/* A native backend's poll blocks and its fds become ready on the
	 * kernel's schedule, not the seed's: such a run would be neither
	 * deterministic nor sure to return.  Refuse it instead of reporting
	 * a replay that never happened. */
	(void)e;
	(void)seed;
	(void)max_steps;
	(void)__sim_exec_run;
	return XTC_E_NOSYS;
#endif
}

static int
__sim_exec_run(xtc_exec_t *e, uint64_t seed, int64_t max_steps)
{
	long steps = 0;
	xtc_loop_t *saved;
	int base_unsafe = __xtc_unsafe_depth();
	/* Per-run last-run-step per loop, for the pessimal (starve) pick.
	 * A fixed cap keeps it a stack local (no alloc); loops beyond the
	 * cap simply are not starve-tracked and fall back to uniform. */
#define XTC_SIM_MAX_TRACKED_LOOPS 256
	long last_run[XTC_SIM_MAX_TRACKED_LOOPS];
	int pinned = -1;   /* pessimal: the loop currently monopolizing */
	{
		int li;
		for (li = 0; li < XTC_SIM_MAX_TRACKED_LOOPS; li++)
			last_run[li] = 0;
	}
	if (e == NULL) return XTC_E_INVAL;

	/* Save the caller's current-loop binding.  __xtc_loop_step (called
	 * below via __xtc_loop_step_once) binds __xtc_current_loop to the
	 * loop it steps and does NOT restore it, so on return this thread's
	 * binding would dangle at the last-stepped loop.  Left dangling, a
	 * SECOND sim run in the same process would see a non-NULL binding on
	 * entry: if malloc happened to reuse a freed loop's address for the
	 * new run's loop, a spawn-from-caller (__xtc_current_loop == loop)
	 * would take the direct-enqueue path instead of the cross-loop inbox
	 * publish path the first run took -- a different initial deque
	 * distribution and thus a different (but still valid) steal schedule.
	 * That is the work-stealing completion-ORDER replay gap: not the
	 * steal path itself but leaked per-thread state across runs.  Restore
	 * on every exit so each run starts from the identical binding, like
	 * xtc_loop_run already does.  Sim-only: this function only runs under
	 * sim, so production current-loop handling is unchanged. */
	saved = __xtc_current_loop;
	__xtc_loop_thread_init();

	xtc_sim_activate(seed);
	xtc_sim_clock_enable(0);
	xtc_atomic_store_i32(&e->stop_flag, 0, xtc_mo_relaxed);
	e->started = 1;

	for (;;) {
		int64_t now, dl;
		int i, n_runnable = 0, pick, chosen = -1, rc;

		if (xtc_atomic_load_i32(&e->stop_flag, xtc_mo_relaxed))
			break;
		if (max_steps > 0 && steps >= max_steps) {
			e->started = 0;
			xtc_sim_clock_disable();
			xtc_sim_deactivate();
			__xtc_current_loop = saved;
			return XTC_E_AGAIN;   /* budget exhausted; work may remain */
		}

		(void)__xtc_sim_vclock(&now);

		/* Count loops runnable at the current virtual time.  A loop is
		 * also runnable-to-steal when a peer has stealable deque work. */
		for (i = 0; i < e->n_loops; i++)
			if (__sim_loop_runnable(e->loops[i], now,
			    __sim_peer_stealable(e, i)))
				n_runnable++;

		if (n_runnable == 0) {
			/* Nobody can progress now.  Advance the virtual clock
			 * to the earliest pending timer; if there is none, the
			 * system has stopped.  Distinguish clean quiescence
			 * (no proc alive anywhere) from a DEADLOCK (procs still
			 * alive but all parked with no timer and no inbox -- no
			 * waker can ever arrive on the single sim thread). */
			dl = __sim_earliest_deadline(e);
			if (dl < 0) {
				int alive = 0;
				for (i = 0; i < e->n_loops; i++)
					alive +=
					    xtc_atomic_load_i32(&e->loops[i]
					                             ->n_alive,
					        xtc_mo_relaxed);
				e->started = 0;
				xtc_sim_clock_disable();
				__xtc_current_loop = saved;
				if (alive > 0) {
					xtc_sim_deactivate();
					return XTC_E_DEADLK;
				}
				/* Clean quiescence: run the optional semantic
				 * consistency check while the sim is still active
				 * (so it may inspect sim-visible state), THEN
				 * deactivate. */
				{
					int crc = __xtc_sim_run_consistency_check();
					/* Determinism proof: if any nondeterministic
					 * primitive was hit on the executed path,
					 * this run cannot be trusted to replay --
					 * fail it.  (In strict mode the guard has
					 * already aborted; this covers count-only
					 * mode and makes the guarantee explicit.) */
					if (crc == XTC_OK &&
					    xtc_sim_nondeterminism_count() > 0)
						crc = XTC_E_INTERNAL;
					xtc_sim_deactivate();
					return crc;
				}
			}
			if (dl > now)
				xtc_sim_clock_set(dl);
			continue;
		}

		/* Seeded pick among the runnable loops.  Default: uniform over
		 * the SCHED stream.  Adversarial
		 * (xtc_sim_sched_pessimal_enable): on a seeded coin take the
		 * PESSIMAL pick -- keep running the pinned
		 * loop as long as it stays runnable, monopolizing the executor
		 * and STARVING every peer (the classic worst interleaving: a
		 * fiber that holds a resource a peer is blocked on never yields
		 * the scheduler).  Only when the pin cannot run do we pin a new
		 * runnable loop -- the least-recently-run one, so over a long run
		 * every loop eventually gets starved in turn rather than one
		 * fixed loop always winning.  last_run[]/pinned are per-run
		 * locals keyed by loop index (sim-only; no struct/ABI change). */
		pick = (int)__xtc_sim_rng_range(XTC_SIM_RNG_SCHED,
		    (uint64_t)n_runnable);
		{
			int pess = __xtc_sim_sched_pessimal_pct();
			if (pess > 0 &&
			    (int)__xtc_sim_rng_range(XTC_SIM_RNG_SCHED, 1000) <
			        pess) {
				/* Prefer the pinned loop if it is still runnable
				 * (monopolize/starve). */
				if (pinned >= 0 && pinned < e->n_loops &&
				    __sim_loop_runnable(e->loops[pinned], now,
				    __sim_peer_stealable(e, pinned))) {
					chosen = pinned;
				} else {
					/* Pin a new victim: least-recently-run
					 * runnable loop, so starvation rotates. */
					long oldest = -1;
					chosen = -1;
					for (i = 0; i < e->n_loops; i++) {
						if (!__sim_loop_runnable(
						    e->loops[i], now,
						    __sim_peer_stealable(e, i)))
							continue;
						if (oldest < 0 ||
						    last_run[i] < oldest) {
							oldest = last_run[i];
							chosen = i;
						}
					}
					pinned = chosen;
				}
			}
		}
		if (chosen < 0) {
			for (i = 0; i < e->n_loops; i++) {
				if (__sim_loop_runnable(e->loops[i], now,
				    __sim_peer_stealable(e, i))) {
					if (pick == 0) { chosen = i; break; }
					pick--;
				}
			}
		}
		if (chosen < 0)
			continue;   /* raced to empty (shouldn't, single thread) */
		if (chosen < XTC_SIM_MAX_TRACKED_LOOPS)
			last_run[chosen] = steps;

		rc = __xtc_loop_step_once(e->loops[chosen]);
		steps++;
		if (rc < 0) {
			e->started = 0;
			xtc_sim_clock_disable();
			xtc_sim_deactivate();
			__xtc_current_loop = saved;
			return rc;
		}
		/*
		 * No fiber may park, or yield at all, inside an internal-lock
		 * bracket (__xtc_mtx_lock, __os_mutex_lock, the allocator).  A
		 * step returns here only once its fiber has yielded, and the
		 * sim runs every loop on this one thread, so a depth above the
		 * one the run started at is held by a yielded fiber: a
		 * same-loop taker of that lock blocks the loop thread for good
		 * (2.1.1's supervisor slept in a group restart holding
		 * sup->lock, and a same-loop xtc_sup_n_alive hung the loop).
		 */
		if (__xtc_unsafe_depth() > base_unsafe) {
			fprintf(stderr,
			    "xtc DST: a fiber yielded holding an internal lock "
			    "(unsafe depth %d after a step of loop %d, step "
			    "%ld)\n",
			    __xtc_unsafe_depth(), chosen, steps);
			e->started = 0;
			xtc_sim_clock_disable();
			xtc_sim_deactivate();
			__xtc_current_loop = saved;
			return XTC_E_INTERNAL;
		}
		/* Structural invariants must hold after every step; a
		 * violation pinpoints the exact seeded interleaving that
		 * produced the corruption. */
		if (xtc_sim_check(e) != XTC_OK) {
			e->started = 0;
			xtc_sim_clock_disable();
			xtc_sim_deactivate();
			__xtc_current_loop = saved;
			return XTC_E_INTERNAL;
		}
	}

	/*
	 * The xtc_exec_stop exit path (a modelled crash / an early halt).
	 * Determinism proof: apply the SAME check the quiescence return
	 * makes -- if any nondeterministic primitive was hit on the
	 * executed path this run cannot be trusted to replay, so it must
	 * not report success.  Without this, count-only mode let a run
	 * record a violation, stop, and return XTC_OK.
	 */
	e->started = 0;
	xtc_sim_clock_disable();
	xtc_sim_deactivate();
	__xtc_current_loop = saved;
	if (xtc_sim_nondeterminism_count() > 0)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

/* PUBLIC: int __xtc_sim_ext_schedule __P((int64_t, void (*)(void *), void (*)(void *), void *)); */
/*
 * xtc_sim_external_begin's due event (sim.c), on the calling fiber's
 * loop: the loop that runs the delivery, so the sim scheduler advances
 * the clock to it.  drop runs instead of run when the loop is finalized
 * first.  XTC_E_STATE off a loop; XTC_E_NOSYS off a sim build (sim.c
 * never calls it there).
 */
int
__xtc_sim_ext_schedule(int64_t due_ns, void (*run)(void *),
    void (*drop)(void *), void *arg)
{
#if defined(XTC_IO_BACKEND_SIM)
	xtc_loop_t *l = __xtc_current_loop;
	if (l == NULL || l->io == NULL)
		return XTC_E_STATE;
	return __xtc_io_sim_defer_cb(l->io, due_ns, run, drop, arg);
#else
	(void)due_ns;
	(void)run;
	(void)drop;
	(void)arg;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_exec_stop __P((xtc_exec_t *)); */
int
xtc_exec_stop(xtc_exec_t *e)
{
	int i;
	if (e == NULL) return XTC_E_INVAL;
	xtc_atomic_store_i32(&e->stop_flag, 1, xtc_mo_relaxed);
	/* Wake every loop so they observe the flag. */
	for (i = 0; i < e->n_loops; i++)
		(void)xtc_io_wakeup(e->loops[i]->io);
	return XTC_OK;
}

/* PUBLIC: int xtc_exec_n_loops __P((xtc_exec_t *)); */
int
xtc_exec_n_loops(xtc_exec_t *e)
{
	return e == NULL ? 0 : e->n_loops;
}

/* PUBLIC: int xtc_exec_loop_id __P((void)); */
int
xtc_exec_loop_id(void)
{
	xtc_loop_t *l = __xtc_current_loop;
	return l == NULL ? -1 : l->exec_id;
}

/* PUBLIC: int xtc_shard_id __P((void)); */
int
xtc_shard_id(void)
{
	/* Seastar-style this_shard_id(): the 0-based index of the loop
	 * the caller runs on, so shared-nothing consumers can index
	 * per-core state with no synchronization.  A standalone loop is
	 * shard 0 of 1; -1 only when not on any loop. */
	xtc_loop_t *l = __xtc_current_loop;
	if (l == NULL) return -1;
	return l->exec_id < 0 ? 0 : l->exec_id;
}

/* PUBLIC: int xtc_shard_count __P((void)); */
int
xtc_shard_count(void)
{
	xtc_loop_t *l = __xtc_current_loop;
	if (l == NULL) return 0;
	if (l->exec != NULL) return l->exec->n_loops;
	return 1;                        /* standalone loop == 1 shard */
}

/* PUBLIC: xtc_loop_t *xtc_exec_loop __P((xtc_exec_t *, int)); */
xtc_loop_t *
xtc_exec_loop(xtc_exec_t *e, int idx)
{
	if (e == NULL || idx < 0 || idx >= e->n_loops) return NULL;
	return e->loops[idx];
}

/*
 * Internal (NOT public): the NUMA node loop `idx`'s carrier thread
 * runs on, as recorded by __xtc_exec_worker at startup (the same
 * steal-placement hint pass-1 uses), or the node the executor's
 * placement plan gave it at create.  Returns -1 for a bad index, or for
 * a loop of an unplaced executor whose carrier has not started.  Used
 * by the advisory xtc_batch_loop_for_device placement helper; it only
 * reads a static-after-startup topology hint, never a
 * sim-nondeterministic source.
 */
int
__xtc_exec_loop_node(xtc_exec_t *e, int idx)
{
	if (e == NULL || idx < 0 || idx >= e->n_loops
	    || e->loop_node == NULL)
		return -1;
	return xtc_atomic_load_i32((int *)&e->loop_node[idx], xtc_mo_relaxed);
}

/* Test-only (not PUBLIC): record `node` as loop idx's NUMA node, as a
 * placement plan or the loop's carrier would, so a test on a one-node
 * host can place a loop on another node. */
void __xtc_exec_loop_node_set(xtc_exec_t *e, int idx, int node);

void
__xtc_exec_loop_node_set(xtc_exec_t *e, int idx, int node)
{
	if (e != NULL && idx >= 0 && idx < e->n_loops && e->loop_node != NULL)
		xtc_atomic_store_i32((int *)&e->loop_node[idx], node,
		    xtc_mo_relaxed);
}

/* PUBLIC: int xtc_exec_loop_stats __P((xtc_exec_t *, int, xtc_loop_stats_t *)); */
int
xtc_exec_loop_stats(xtc_exec_t *e, int idx, xtc_loop_stats_t *out)
{
	xtc_loop_stats_t full = XTC_LOOP_STATS_INIT;
	if (e == NULL || !__XTC_SIZED_OUT_OK(out) || idx < 0 ||
	    idx >= e->n_loops)
		return XTC_E_INVAL;
	__xtc_loop_stats_fill(e->loops[idx], &full);
	return __xtc_sized_out(out, &full, sizeof full);
}

/*
 * One loop's counters, library-sized, for xtc_exec_loop_stats and the
 * runtime metrics.  Any thread; every read is a relaxed snapshot.
 */
void
__xtc_loop_stats_fill(xtc_loop_t *l, xtc_loop_stats_t *out)
{
	xtc_loop_stats_t full = XTC_LOOP_STATS_INIT;
	int64_t depth, inflight;

	full.size = sizeof full;
	full.tasks_run = xtc_atomic_load_u64(&l->n_tasks_run, xtc_mo_relaxed);
	full.steals = xtc_atomic_load_u64(&l->n_steals, xtc_mo_relaxed);
	__xtc_loop_time_read(l, &full.busy_ns, &full.poll_wait_ns);
	/* Two snapshots taken apart: a sum that can be off by a task that
	 * moved between them, never negative. */
	depth = xtc_deque_len(&l->deque);
	depth += xtc_atomic_load_i32(&l->runq_fifo, xtc_mo_relaxed);
	full.runq_len = depth > 0 ? (uint64_t)depth : 0;
	inflight = xtc_atomic_load_i64(&l->aio_inflight, xtc_mo_relaxed);
	full.aio_inflight = inflight > 0 ? (uint64_t)inflight : 0;
	full.aio_native = xtc_atomic_load_u64(&l->aio_native, xtc_mo_relaxed);
	full.aio_offloaded = xtc_atomic_load_u64(&l->aio_offloaded,
	    xtc_mo_relaxed);
	full.aio_sq_full = xtc_atomic_load_u64(&l->aio_sq_full,
	    xtc_mo_relaxed);
	(void)__xtc_io_cq_overflows(l->io, &full.cq_overflow);
	*out = full;
}

/* --- spawn/async helpers ------------------------------------------- */

static int
__pick_loop(xtc_exec_t *e)
{
	/* Round-robin counter for default placement.  Under sim the
	 * placement is drawn from the seeded PLACE stream so spawn
	 * locations replay; otherwise the rr counter. */
	if (__xtc_sim_active())
		return (int)__xtc_sim_rng_range(XTC_SIM_RNG_PLACE,
		    (uint64_t)e->n_loops);
	{
		static int rr;
		int n = xtc_atomic_fetch_add_i32(&rr, 1, xtc_mo_relaxed);
		return n % e->n_loops;
	}
}

/* PUBLIC: int xtc_exec_spawn __P((xtc_exec_t *, xtc_task_fn, void *, xtc_task_t **)); */
int
xtc_exec_spawn(xtc_exec_t *e, xtc_task_fn fn, void *user, xtc_task_t **out)
{
	if (e == NULL) return XTC_E_INVAL;
	return xtc_task_spawn(e->loops[__pick_loop(e)], fn, user, out);
}

/* PUBLIC: int xtc_exec_spawn_on __P((xtc_exec_t *, int, xtc_task_fn, void *, xtc_task_t **)); */
int
xtc_exec_spawn_on(xtc_exec_t *e, int idx, xtc_task_fn fn, void *user,
                  xtc_task_t **out)
{
	if (e == NULL) return XTC_E_INVAL;
	if (idx < 0 || idx >= e->n_loops) return XTC_E_INVAL;
	return __xtc_task_spawn_ex(e->loops[idx], fn, user, 1, out);
}

/* PUBLIC: int xtc_exec_async __P((xtc_exec_t *, xtc_coro_fn, void *, xtc_task_t **)); */
int
xtc_exec_async(xtc_exec_t *e, xtc_coro_fn fn, void *arg, xtc_task_t **out)
{
	if (e == NULL) return XTC_E_INVAL;
	return xtc_coro_spawn(e->loops[__pick_loop(e)], fn, arg, out);
}

/* PUBLIC: int xtc_exec_async_on __P((xtc_exec_t *, int, xtc_coro_fn, void *, xtc_task_t **)); */
int
xtc_exec_async_on(xtc_exec_t *e, int idx, xtc_coro_fn fn, void *arg,
                  xtc_task_t **out)
{
	if (e == NULL) return XTC_E_INVAL;
	if (idx < 0 || idx >= e->n_loops) return XTC_E_INVAL;
	return xtc_coro_spawn(e->loops[idx], fn, arg, out);
}

/* --- L1 proportional-share scheduling classes ---------------------- *
 *
 * INSPIRED BY Glommio (Glauber Costa / ScyllaDB): a scheduling class
 * carries SHARES and an optional LATENCY bound; a CFS-style vruntime
 * pick on the loop gives each class a weighted CPU fraction.  The
 * mechanism lives in the run queue (src/evt/loop.c __queue_pop +
 * __xtc_loop_class_create); these are the thin public wrappers.
 */

/* PUBLIC: int xtc_exec_class_create __P((xtc_loop_t *, int, int64_t, xtc_exec_class_t *)); */
int
xtc_exec_class_create(xtc_loop_t *loop, int shares, int64_t latency_ns,
    xtc_exec_class_t *out)
{
	int idx, rc;

	if (loop == NULL || out == NULL)
		return XTC_E_INVAL;
	rc = __xtc_loop_class_create(loop, shares, latency_ns, &idx);
	if (rc != XTC_OK)
		return rc;
	/* The handle is the address of the per-loop class slot; the run
	 * queue recovers its index as (handle - loop->classes).  A stable
	 * pointer -- classes[] is a fixed array on the loop, never realloc'd
	 * or reordered (create only ever appends). */
	*out = &loop->classes[idx];
	return XTC_OK;
}

/* PUBLIC: int xtc_exec_class_shares __P((xtc_exec_class_t)); */
int
xtc_exec_class_shares(xtc_exec_class_t cls)
{
	return cls == NULL ? 0 : cls->shares;
}

/* PUBLIC: int64_t xtc_exec_class_latency __P((xtc_exec_class_t)); */
int64_t
xtc_exec_class_latency(xtc_exec_class_t cls)
{
	return cls == NULL ? 0 : cls->latency_ns;
}

/* PUBLIC: uint64_t xtc_exec_class_runs __P((xtc_exec_class_t)); */
/* Number of times a task from this class was picked to run (telemetry;
 * the CPU-share observability signal -- with equal per-run cost the run
 * ratio between two classes equals their shares ratio).  0 on NULL. */
uint64_t
xtc_exec_class_runs(xtc_exec_class_t cls)
{
	return cls == NULL ? 0 : cls->runs;
}

/* PUBLIC: uint64_t xtc_exec_class_vruntime __P((xtc_exec_class_t)); */
/* Accumulated weighted virtual runtime of this class (telemetry).  0 on
 * NULL. */
uint64_t
xtc_exec_class_vruntime(xtc_exec_class_t cls)
{
	return cls == NULL ? 0 : cls->vruntime;
}

/* PUBLIC: void xtc_exec_set_stall_budget __P((xtc_exec_t *, int64_t)); */
/*
 * L3 convenience: arm the over-budget stall watchdog on EVERY loop of
 * the executor at once (the per-loop primitive is
 * xtc_loop_set_stall_budget in loop.c).  Set BEFORE xtc_exec_run.
 * INSPIRED BY Glommio's stall detector.
 */
void
xtc_exec_set_stall_budget(xtc_exec_t *e, int64_t budget_ns)
{
	int i;
	if (e == NULL)
		return;
	for (i = 0; i < e->n_loops; i++)
		xtc_loop_set_stall_budget(e->loops[i], budget_ns);
}
