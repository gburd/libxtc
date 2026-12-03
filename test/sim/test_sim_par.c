/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_par.c
 *	DST of xtc_par, the fork-join pool.  Under the simulator a pool has
 *	no threads: xtc_par_run steps the caller and the virtual workers
 *	through the pool's real join, claim, steal and leave code on the
 *	calling thread, in an order drawn from the run's seed, and some
 *	virtual workers wake late or never.
 *
 *	A fiber in a seeded run makes pools of 2..8 workers and dispatches
 *	consumer-shaped work: a row loop (every item writes its own slot, as
 *	a matmul's output rows do) at seeded n and chunk sizes, with fn
 *	yielding to the scheduler mid-chunk so other fibers run meanwhile.
 *	When xtc_par_run returns, the fiber checks the result.
 *
 *	Invariants (per seed):
 *	  (a) completeness: when xtc_par_run returns, every item of [0, n)
 *	      has run, exactly once;
 *	  (b) workers: every call's worker index is in [0, n_workers), and
 *	      calls of one index never overlap;
 *	  (c) progress: some dispatches have late or stolen work (so the
 *	      join and steal paths ran), and the run quiesces;
 *	  (d) REPLAY: the same seed gives the same (worker, start, end)
 *	      trace hash and sim state hash.
 *
 *	  (e) liveness: no dispatch and no destroy would hang on threads
 *	      (the stepper reports a state where the caller, or destroy,
 *	      waits and no worker can move: __xtc_par_sim_violations).
 *
 *	  (f) a dispatching fiber that exits or is killed inside fn leaves
 *	      the pool usable: the next dispatch runs every item once;
 *	  (g) and no chunk of its dispatch runs after it exited: arg is on
 *	      its stack, which the exit unwinds.
 *	  (h) a run stopped while a dispatching fiber is parked in fn,
 *	      and its exec destroyed, leaves the pool usable.
 *	  (i) xtc_exit_self in a worker's fn returns XTC_E_INVAL, as on
 *	      a pool thread (which is no proc).
 *
 *	The stepper drives the same worker and caller machines the pool
 *	threads run (par_worker_step, par_caller_step), and keeps each
 *	virtual worker's state across dispatches, so a worker that read an
 *	epoch and then slept acts during a later dispatch (a straddle).
 *
 *	Planted bugs (src/inc/xtc_dst_inject.h) this test must catch:
 *	  100 PAR_LEAVE_EARLY   a worker leaves the join gate when it claims
 *	                        the last chunk of its slice, before running
 *	                        it, so a dispatch can return early.
 *	  101 PAR_JOIN_CLOSED   a worker joins a closed gate.
 *	  102 PAR_STOP_WAKE_ONE a dispatch or destroy wakes one parked
 *	                        worker, not all.
 *	  103 PAR_STRADDLE      a worker that read epoch E runs E+1's chunks
 *	                        with E's shape.
 *	  104 PAR_EXIT_WEDGE    a dispatch holds no recovery record, so a
 *	                        fiber that exits in fn leaves the pool
 *	                        "running" for good.
 *	  105 PAR_ABANDON_LATE  the record runs after the exit's unwind, so
 *	                        workers run fn on the dead frame's arg.
 *	  128 PAR_LOOP_FINI     a loop's destroy does not end the dispatches
 *	                        of its procs parked in fn, so the pool stays
 *	                        "running" for good.
 *	  215 PAR_CONTENDED_STICKY a pool marked contended never leaves the
 *	                        window, so one lost core pins every later
 *	                        wait to the short poll.
 *	  216 PAR_CONTENDED_NOSET a poller that sees the gap counts it but
 *	                        never marks the pool, so the window never
 *	                        opens for the other threads.
 *
 *	Known blind spots (mutants that pass this test, and why that is
 *	acceptable).  A worker that parks without the Dekker re-check, or
 *	a dispatch that wakes one parked worker at par_open instead of all,
 *	costs latency only: the missed worker wakes on the next dispatch or
 *	at shutdown, and the caller runs its chunks meanwhile, so no item
 *	is lost and nothing hangs.  The thread driver's own lines
 *	(par_thread, par_wait_dispatch, par_run_threads' futex sleep) do
 *	not run here; native test_par covers them.
 *
 *	argv: [base [count]] -- seeds base+1 .. base+count (default 0 24).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_par.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define N_LOOPS 2

int __xtc_par_sim_violations(void); /* par.c, test-only */
uint64_t __xtc_par_sim_straddles(void);
int64_t __xtc_par_sim_window(xtc_par_t *p, int64_t now, int preempt);
#define ROUNDS 40
#define MAXN 600

struct run {
	int hits[MAXN];
	int in_fn[8];
	int n_workers;
	int bad;   /* a worker index out of range or overlapping */
	int early; /* a dispatch returned with items not run */
	int lost;  /* an item that ran twice */
	uint64_t trace;
	uint64_t late, steals;
	int hang;  /* the stepper found a would-be hang */
	int viol0; /* __xtc_par_sim_violations at the seed's start */
	int done;
	xtc_exec_t *exec;
};

static struct run g_r;

static uint64_t
mix(uint64_t h, uint64_t v)
{
	h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
	return h;
}

/* A row loop: each item writes its own slot.  A yield mid-chunk lets
 * the other fibers run between the chunk's claim and its last row. */
static void
rows(void *arg, int worker, int start, int end)
{
	struct run *r = arg;
	int i;

	if (worker < 0 || worker >= r->n_workers || r->in_fn[worker]) {
		r->bad++;
		return;
	}
	r->in_fn[worker] = 1;
	r->trace = mix(r->trace,
	    ((uint64_t)worker << 40) | ((uint64_t)start << 20) | (uint64_t)end);
	for (i = start; i < end; i++) {
		if (i == start + (end - start) / 2 && xtc_sim_rand(4) == 0)
			xtc_yield();
		r->hits[i]++;
	}
	r->in_fn[worker] = 0;
}

static void
driver(void *arg)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
	xtc_par_t *p;
	int round, i, n, chunk;

	(void)arg;
	p = NULL;
	for (round = 0; round < ROUNDS; round++) {
		if (round % 10 == 0) {
			o.n_workers = 2 + (int)xtc_sim_rand(7);
			if (xtc_par_create(&o, &p) != XTC_OK) {
				g_r.bad++;
				break;
			}
			g_r.n_workers = o.n_workers;
		}
		n = 1 + (int)xtc_sim_rand(MAXN);
		chunk =
		    (int)xtc_sim_rand(4) == 0 ? 0 : 1 + (int)xtc_sim_rand(32);
		memset(g_r.hits, 0, sizeof g_r.hits);
		if (xtc_par_run(p, rows, &g_r, n, chunk) != XTC_OK)
			g_r.bad++;
		if (g_r.bad || __xtc_par_sim_violations() != g_r.viol0)
			break;
		for (i = 0; i < n; i++) {
			if (g_r.hits[i] == 0)
				g_r.early++;
			else if (g_r.hits[i] > 1)
				g_r.lost++;
		}
		if (round % 10 == 9) {
			(void)xtc_par_stats(p, &st);
			g_r.late += st.late;
			g_r.steals += st.steals;
			xtc_par_destroy(p);
			p = NULL;
		}
	}
	if (p != NULL)
		xtc_par_destroy(p);
	g_r.hang = __xtc_par_sim_violations() - g_r.viol0;
	g_r.done = 1;
	(void)xtc_exec_stop(g_r.exec);
}

/*
 * A dispatching fiber that dies inside fn (S4).  `victim` makes a pool
 * and dispatches; its fn exits the fiber (xtc_exit_self) on a seeded
 * chunk, or `killer` kills it (xtc_exit_pid) while fn yields.  Either
 * way the pool must be usable afterwards: `after` runs a full dispatch
 * on it and checks it.  A killed fiber's kill waits for the drain, so
 * every item of the killed dispatch ran; an exiting one leaves the
 * unclaimed chunks.
 */
static xtc_par_t *g_kp;
static xtc_pid_t g_victim;
static int g_kill_at, g_kill_calls, g_after_rc, g_after_bad;
static int g_kill_hits[MAXN];
static int g_exited, g_returned, g_killed_short, g_dead_frame;
static int g_teardown; /* the killer stops the run instead (h) */
static int g_worker_exit; /* a worker's xtc_exit_self not refused (i) */

int __xtc_proc_alive(xtc_pid_t pid); /* proc.c, internal */

/* The victim's arg, on its stack as a consumer's is. */
#define KILL_MAGIC 0x5EEDC0DEu
struct kill_arg {
	unsigned magic;
};

/* arg NULL: the after-check's dispatch, from another proc. */
static void
kill_fn(void *arg, int worker, int start, int end)
{
	struct kill_arg *a = arg;
	int i;

	(void)worker;
	/* A chunk of the victim's dispatch runs while the victim lives:
	 * once it exited, its stack, and arg with it, is gone. */
	if (a != NULL &&
	    (!__xtc_proc_alive(g_victim) || a->magic != KILL_MAGIC))
		g_dead_frame++;
	for (i = start; i < end; i++)
		g_kill_hits[i]++;
	/* After the caller's exit, a pool worker's fn exits too (a stop
	 * flag): on a pool thread that is not a proc, so it is refused and
	 * fn goes on, and a virtual worker must behave the same. */
	if (a != NULL && g_exited && worker != 0 &&
	    xtc_exit_self(1) != XTC_E_INVAL)
		g_worker_exit++;
	if (++g_kill_calls == g_kill_at) {
		if (!g_teardown && xtc_sim_rand(2) == 0) {
			g_exited = 1;
			(void)xtc_exit_self(1);
		}
		xtc_yield(); /* the killer runs here */
	}
}

static void
victim(void *arg)
{
	struct kill_arg a;

	(void)arg;
	a.magic = KILL_MAGIC;
	(void)xtc_par_run(g_kp, kill_fn, &a, 256, 4);
	g_returned = 1; /* a kill must not let xtc_par_run return */
	(void)xtc_exit_self(0);
}

/* After the victim died: a kill waited for the drain, so the killed
 * dispatch ran every item once; an exit left some. */
static void
victim_check(void)
{
	int i;

	if (g_exited)
		return;
	for (i = 0; i < 256; i++)
		g_killed_short += g_kill_hits[i] != 1;
}

static void
killer(void *arg)
{
	(void)arg;
	while (g_kill_calls < g_kill_at)
		xtc_yield();
	if (g_teardown)
		(void)xtc_exec_stop(g_r.exec); /* the victim is parked in fn */
	else
		(void)xtc_exit_pid(g_victim, 2);
}

static void
after(void *arg)
{
	int i;

	(void)arg;
	(void)xtc_proc_sleep(1000 * 1000);
	victim_check();
	memset(g_kill_hits, 0, sizeof g_kill_hits);
	g_after_rc = xtc_par_run(g_kp, kill_fn, NULL, 256, 4);
	for (i = 0; i < 256; i++)
		g_after_bad += g_kill_hits[i] != 1;
	/* A wedged pool is still "running": destroying it aborts, so leak
	 * it and let the seed report the failure. */
	if (g_after_rc == XTC_OK)
		xtc_par_destroy(g_kp);
	g_after_bad += __xtc_par_sim_violations() != g_r.viol0;
	(void)xtc_exec_stop(g_r.exec);
}

/*
 * (h): the run stops while the victim is parked inside fn, and
 * xtc_exec_destroy frees its fiber.  The destroy must end the dispatch
 * first: afterwards the pool runs a full dispatch, and destroys.
 */
static int
teardown_check(void)
{
	int i, bad = 0;

	memset(g_kill_hits, 0, sizeof g_kill_hits);
	if (xtc_par_run(g_kp, kill_fn, NULL, 256, 4) != XTC_OK)
		return -1; /* still "running": leak the pool */
	for (i = 0; i < 256; i++)
		bad += g_kill_hits[i] != 1;
	xtc_par_destroy(g_kp);
	return bad == 0 && __xtc_par_sim_violations() == g_r.viol0 ? 0 : -1;
}

static int
run_kill_seed(uint64_t seed, int teardown)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	int rc;

	memset(&g_r, 0, sizeof g_r);
	g_r.viol0 = __xtc_par_sim_violations();
	g_kill_calls = g_after_bad = g_exited = g_returned = 0;
	g_killed_short = g_dead_frame = g_worker_exit = 0;
	g_teardown = teardown;
	memset(g_kill_hits, 0, sizeof g_kill_hits);
	g_after_rc = 99;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 1 },
	        &g_r.exec) != XTC_OK)
		return -1;
	xtc_sim_activate(seed);
	o.n_workers = 4;
	rc = xtc_par_create(&o, &g_kp);
	g_kill_at = 1 + (int)xtc_sim_rand(32);
	xtc_sim_deactivate();
	if (rc != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 0), victim, NULL, NULL,
	    &g_victim);
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 0), killer, NULL, NULL,
	    NULL);
	if (!teardown)
		(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 0), after, NULL,
		    NULL, NULL);
	rc = xtc_sim_exec_run(g_r.exec, seed, 10000000);
	xtc_exec_destroy(g_r.exec);
	if (g_dead_frame != 0)
		return -2;
	if (g_worker_exit != 0)
		return -3;
	if (teardown)
		return rc == XTC_OK && !g_returned ? teardown_check() : -1;
	return rc == XTC_OK && g_after_rc == XTC_OK && g_after_bad == 0 &&
	        !g_returned && g_killed_short == 0 ?
	    0 :
	    -1;
}

/*
 * The contended window (2.6), seed-driven.  par_spin reads the POOL
 * clock, which is the host's by design, so the window cannot be reached
 * by running a sim dispatch; the test drives its state machine through
 * __xtc_par_sim_window with times drawn from the seed instead.  Four
 * properties, each one plant's target:
 *
 *   (1) a pool with no preemption polls spin_ns;
 *   (2) ONE gap opens nothing -- the poll stays spin_ns (217 opens the
 *       window on the first gap, which is what cost an idle host 16% of
 *       throughput on one run in seven);
 *   (3) a SECOND gap within contended_ns of the first opens the window:
 *       a wait in [t2, t2 + contended_ns) polls spin_contended_ns (216
 *       never opens one at all), and a further gap inside the window
 *       extends it from the new time;
 *   (4) and the window CLOSES: a wait at or after the last gap's
 *       deadline polls spin_ns again (215 makes the mark stick).
 *
 * Returns 0, or -1 after printing which property failed.
 */
static int
window_seed(uint64_t seed)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_t *p = NULL;
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
	int64_t spin = 300 * 1000, win = 1000 * 1000 * 1000;
	int64_t arm = 50 * 1000 * 1000;      /* PAR_CONTENDED_ARM_NS */
	int64_t armin = 5 * 1000 * 1000;     /* PAR_CONTENDED_ARM_MIN_NS */
	int64_t shrt = spin / 6, t1, t2, t3, b, gap;
	int rc = 0;

	xtc_sim_activate(seed);
	o.n_workers = 2 + (int)xtc_sim_rand(7);
	o.spin_ns = spin;
	o.contended_ns = win;
	/* Draw the time the first gap lands at, and how long after it the
	 * arming second one does: inside the arming BAND, so the pair arms
	 * by construction. */
	t1 = (int64_t)xtc_sim_rand(1000000) * 1000 + 1;
	gap = armin + 1 + (int64_t)xtc_sim_rand((uint64_t)(arm - armin - 1));
	xtc_sim_deactivate();
	t2 = t1 + arm + 1 + gap; /* after the non-arming pair above */
	/* A third gap inside the window t2 opened, and inside the arming
	 * band behind t2 (the band is narrower than the window, so
	 * "inside the window" is not enough by itself). */
	t3 = t2 + (armin + arm) / 2;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create)\n");
		return -1;
	}

	/* (1) quiet: the full poll. */
	if ((b = __xtc_par_sim_window(p, t1, 0)) != spin) {
		printf("  window: FAIL (a quiet pool polls %lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	/* (2) one gap is a stray: it opens nothing. */
	if ((b = __xtc_par_sim_window(p, t1, 1)) != spin) {
		printf("  window: FAIL (one gap opened a window: the poll is "
		       "%lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	/* Nor do two gaps too far apart to be the same contention. */
	if ((b = __xtc_par_sim_window(p, t1 + arm + 1, 1)) != spin) {
		printf("  window: FAIL (two distant gaps opened a window: "
		       "the poll is %lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	/* Nor two so close together that they are one burst observed
	 * twice -- the shape an injected stray really takes. */
	if ((b = __xtc_par_sim_window(p, t1 + arm + 1 + armin - 1, 1)) !=
	    spin) {
		printf("  window: FAIL (one burst seen twice opened a "
		       "window: the poll is %lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	/* (3) the second gap, soon enough after it, opens the window for
	 * every thread. */
	if ((b = __xtc_par_sim_window(p, t2, 1)) != shrt) {
		printf("  window: FAIL (a preemption opened no contended "
		       "window: the poll is %lld, want %lld)\n",
		    (long long)b, (long long)shrt);
		rc = -1;
	}
	if ((b = __xtc_par_sim_window(p, t2 + win - 1, 0)) != shrt) {
		printf("  window: FAIL (the window closed early: the poll "
		       "1 ns before its end is %lld, want %lld)\n",
		    (long long)b, (long long)shrt);
		rc = -1;
	}
	/* A gap inside the window extends it from the new time. */
	(void)__xtc_par_sim_window(p, t3, 1);
	if ((b = __xtc_par_sim_window(p, t2 + win, 0)) != shrt) {
		printf("  window: FAIL (a preemption did not extend the "
		       "window: the poll is %lld, want %lld)\n",
		    (long long)b, (long long)shrt);
		rc = -1;
	}
	/* (4) and it closes, at the LAST gap's deadline. */
	if ((b = __xtc_par_sim_window(p, t3 + win, 0)) != spin) {
		printf("  window: FAIL (the contended window never cleared: "
		       "the poll at its end is %lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	/* Five gaps seen, of which two ARMED the window: of the first three
	 * no pair is inside the band, then t2 armed and t3 armed again
	 * (extending it).  `windows` counts armings, not openings from a
	 * closed state, so t3 counts too. */
	if (xtc_par_stats(p, &st) != XTC_OK || st.preempts != 5 ||
	    st.windows != 2) {
		printf("  window: FAIL (preempts=%llu windows=%llu, want 5 "
		       "and 2)\n",
		    (unsigned long long)st.preempts,
		    (unsigned long long)st.windows);
		rc = -1;
	}
	xtc_par_destroy(p);

	/* The DEFAULT is off, and so is an explicit 0: every poll is
	 * spin_ns, the same poll budget as 2.5, and both counters still
	 * count, which is what a caller measures to decide whether to turn
	 * the window on. */
	o.contended_ns = (seed & 1) ? 0 : -1;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create, window off)\n");
		return -1;
	}
	(void)__xtc_par_sim_window(p, t1, 1);
	(void)__xtc_par_sim_window(p, t1 + gap, 1);
	if ((b = __xtc_par_sim_window(p, t1 + gap, 0)) != spin) {
		printf("  window: FAIL (contended_ns 0 still shortened the "
		       "poll to %lld, want %lld)\n",
		    (long long)b, (long long)spin);
		rc = -1;
	}
	if (xtc_par_stats(p, &st) != XTC_OK || st.preempts != 2 ||
	    st.windows != 1) {
		printf("  window: FAIL (window off: preempts=%llu "
		       "windows=%llu, want 2 and 1)\n",
		    (unsigned long long)st.preempts,
		    (unsigned long long)st.windows);
		rc = -1;
	}
	xtc_par_destroy(p);
	return rc;
}

/* Noise fibers that run while a dispatch yields. */
static void
noise(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 200 && !g_r.done; i++)
		(void)xtc_proc_sleep(1000 * (int64_t)(1 + xtc_sim_rand(50)));
}

static int
run_seed(uint64_t seed, uint64_t *trace, uint64_t *state)
{
	int rc;

	memset(&g_r, 0, sizeof g_r);
	g_r.viol0 = __xtc_par_sim_violations();
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = N_LOOPS },
	        &g_r.exec) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 0), driver, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 1), noise, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(g_r.exec, 0), noise, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(g_r.exec, seed, 10000000);
	*state = xtc_sim_state_hash(g_r.exec);
	*trace = g_r.trace;
	xtc_exec_destroy(g_r.exec);
	return rc == XTC_OK && g_r.done ? 0 : -1;
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 0;
	uint64_t count = argc > 2 ? strtoull(argv[2], NULL, 0) : 24;
	uint64_t s, seed, t1, t2, h1, h2, late = 0, steals = 0, strad0;
	int fails = 0, rc;

	strad0 = __xtc_par_sim_straddles();
	for (s = base; s < base + count; s++) {
		seed = 0x9E3779B97F4A7C15ull * (s + 1);
		if (run_seed(seed, &t1, &h1) != 0 || g_r.hang) {
			if (g_r.hang) {
				printf(
				    "  seed %llu: FAIL (a dispatch or destroy "
				    "would hang on threads)\n",
				    (unsigned long long)(s + 1));
				fails++;
				continue;
			}
			printf(
			    "  seed %llu: FAIL (run did not quiesce: bad=%d)\n",
			    (unsigned long long)(s + 1), g_r.bad);
			fails++;
			continue;
		}
		if (g_r.early || g_r.lost || g_r.bad) {
			printf("  seed %llu: FAIL (a dispatch returned before "
			       "every item ran: %d missing, %d twice, %d bad "
			       "calls)\n",
			    (unsigned long long)(s + 1), g_r.early, g_r.lost,
			    g_r.bad);
			fails++;
			continue;
		}
		late += g_r.late;
		steals += g_r.steals;
		if (run_seed(seed, &t2, &h2) != 0 || t1 != t2 || h1 != h2) {
			printf(
			    "  seed %llu: FAIL (replay differs: trace %016llx "
			    "vs %016llx)\n",
			    (unsigned long long)(s + 1), (unsigned long long)t1,
			    (unsigned long long)t2);
			fails++;
		}
	}
	strad0 = __xtc_par_sim_straddles() - strad0;
	for (s = base; s < base + count; s++)
		if (window_seed(0x9E3779B97F4A7C15ull * (s + 1)) != 0) {
			printf("  seed %llu: FAIL (the contended window)\n",
			    (unsigned long long)(s + 1));
			fails++;
			break;
		}
	for (s = base; s < base + count; s++) {
		rc = run_kill_seed(0x9E3779B97F4A7C15ull * (s + 1), 1);
		if (rc != 0) {
			printf("  seed %llu: FAIL (a run stopped while its "
			       "dispatching fiber was parked in fn: the pool "
			       "did not run again after xtc_exec_destroy)\n",
			    (unsigned long long)(s + 1));
			fails++;
			continue;
		}
		rc = run_kill_seed(0x9E3779B97F4A7C15ull * (s + 1), 0);
		if (rc == -3) {
			printf("  seed %llu: FAIL (xtc_exit_self in a worker's "
			       "fn was not refused, as it is on a pool "
			       "thread)\n",
			    (unsigned long long)(s + 1));
			fails++;
		} else if (rc == -2) {
			printf("  seed %llu: FAIL (a worker ran fn on a dead "
			       "dispatch's arg: %d chunks after the victim "
			       "exited)\n",
			    (unsigned long long)(s + 1), g_dead_frame);
			fails++;
		} else if (rc != 0) {
			printf("  seed %llu: FAIL (a dispatching fiber that "
			       "died in fn: next dispatch rc %d with %d bad "
			       "items; killed dispatch %d items short, "
			       "returned %d)\n",
			    (unsigned long long)(s + 1), g_after_rc,
			    g_after_bad, g_killed_short, g_returned);
			fails++;
		}
	}
	if (fails == 0 && count >= 8 &&
	    (late == 0 || steals == 0 || strad0 == 0)) {
		printf("FAIL: the seeds never exercised a late join (%llu), "
		       "a steal (%llu) or a straddle (%llu)\n",
		    (unsigned long long)late, (unsigned long long)steals,
		    (unsigned long long)strad0);
		fails++;
	}
	if (fails) {
		printf("FAIL: %d seed(s)\n", fails);
		return 1;
	}
	printf("OK: xtc_par under DST -- %llu seeds x %d dispatches, every "
	       "item ran once, %llu late joins, %llu steals, %llu "
	       "straddles, the contended window opens and closes, every "
	       "seed replays\n",
	    (unsigned long long)count, ROUNDS, (unsigned long long)late,
	    (unsigned long long)steals, (unsigned long long)strad0);
	return 0;
}
