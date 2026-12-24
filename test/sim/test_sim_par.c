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
 *	  (i) xtc_exit_self in a worker's fn returns XTC_E_STATE, as on
 *	      a pool thread (which is no proc).
 *	  (j) a pool kept from one run to the next replays: seed S on a
 *	      pool that already ran another seed dispatches exactly as S on
 *	      a new pool, here and in a freshly exec'd copy of this test;
 *	      and when the kept pool's first call in S is its destroy, the
 *	      dispatches after it in S trace as after a new pool's destroy.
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
 *	  215 PAR_CONTENDED_STICKY a thread's lease never closes, so one
 *	                        lost core pins every later wait to the
 *	                        short poll.
 *	  216 PAR_CONTENDED_NOSET a poller that sees the arming pair counts
 *	                        it but never opens its lease.
 *	  217 PAR_CONTENDED_HAIRTRIGGER one gap opens a lease.
 *	  232 PAR_POOLWIDE      one thread's arming opens every thread's
 *	                        lease.
 *	  233 PAR_LEASE_STICKY  a lease is renewed with no run delay behind it.
 *	  234 PAR_LEASE_NORENEW a lease is never renewed.
 *	  285 PAR_SIM_CARRY     a pool used under a later activation keeps
 *	                        the old run's worker state.
 *	  288 PAR_UNPINNED_ONE  an unpinned pool that asked for the
 *	                        pool-wide window opens only the arming
 *	                        thread's lease.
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
 *	argv: [base [count]] -- seeds base+1 .. base+count (default 0 24);
 *	or "carry <seed>", the child side of (j)'s fresh-process check.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_par.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define N_LOOPS 2

int __xtc_par_sim_violations(void); /* par.c, test-only */
uint64_t __xtc_par_sim_straddles(void);
int64_t __xtc_par_sim_window(xtc_par_t *p, int w, int64_t now, int64_t rd,
    int preempt);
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
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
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
			(void)xtc_par_stat(p, &st);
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
	    xtc_exit_self(1) != XTC_E_STATE)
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
 * The contended window, seed-driven.  par_spin reads the POOL clock and
 * the thread's run delay, both the host's by design, so the window
 * cannot be reached by running a sim dispatch; the test drives one
 * worker's state machine through __xtc_par_sim_window with times and
 * run delays drawn from the seed instead.  W(w, t, rd, gap) is: the run
 * delay a sample would read is rd, a gap at t on worker w when gap,
 * then the poll budget of w's wait starting at t.  The properties, each
 * one plant's target:
 *
 *   (1) a quiet worker polls spin_ns;
 *   (2) ONE gap opens nothing (217), nor two too far apart or too close
 *       together (one burst observed twice);
 *   (3) a pair inside the band opens THAT worker's lease (216) and no
 *       other worker's (232), unless the pool is unpinned and asked for
 *       the pool-wide window (contended_pool): then it opens every
 *       worker's (288), and each still renews only its own; a pinned
 *       pool that asked keeps the lease per thread (232);
 *   (4) a lease whose thread kept waiting for its CPU (run delay grew
 *       by at least 30% of the half lease) is renewed (234), and one
 *       whose thread did not wait is not (233), so it CLOSES one lease
 *       after its last renewal (215 makes it stick).
 *
 * Returns 0, or -1 after printing which property failed.
 */
#define WIN_CHECK(cond, ...)                                     \
	do {                                                     \
		if (!(cond)) {                                   \
			printf("  window: FAIL (" __VA_ARGS__);  \
			printf(")\n");                           \
			rc = -1;                                 \
		}                                                \
	} while (0)

static int
window_seed(uint64_t seed)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_t *p = NULL;
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	int cpus[7] = { 1, 2, 3, 4, 5, 6, 7 };
	int64_t spin = 300 * 1000, lease = 50 * 1000 * 1000;
	int64_t arm = 50 * 1000 * 1000;      /* PAR_CONTENDED_ARM_NS */
	int64_t armin = 5 * 1000 * 1000;     /* PAR_CONTENDED_ARM_MIN_NS */
	int64_t shrt = spin / 6, half = lease / 2, t1, t2, b, gap, rd;
	int rc = 0, n, w, v;

	xtc_sim_activate(seed);
	n = 2 + (int)xtc_sim_rand(7);
	w = (int)xtc_sim_rand((uint64_t)n);   /* the worker that loses its core */
	v = (w + 1 + (int)xtc_sim_rand((uint64_t)n - 1)) % n; /* another one */
	t1 = (int64_t)xtc_sim_rand(1000000) * 1000 + 1;
	gap = armin + 1 + (int64_t)xtc_sim_rand((uint64_t)(arm - armin - 1));
	rd = (int64_t)xtc_sim_rand(1000000) * 1000;
	xtc_sim_deactivate();
	o.n_workers = n;
	o.spin_ns = spin;
	/* The DEFAULT lease (contended_ns 0, as XTC_PAR_OPTS_INIT leaves
	 * it) is 50 ms on Linux; elsewhere it is off, and the explicit
	 * value exercises the same machine. */
#if !defined(__linux__)
	o.contended_ns = lease;
#endif
	t2 = t1 + arm + 1 + gap; /* the arming gap, after the pairs below */
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create)\n");
		return -1;
	}

	/* (1) quiet. */
	b = __xtc_par_sim_window(p, w, t1, rd, 0);
	WIN_CHECK(b == spin, "a quiet pool polls %lld, want %lld",
	    (long long)b, (long long)spin);
	/* (2) one gap, a pair too far apart, a pair too close. */
	b = __xtc_par_sim_window(p, w, t1, rd, 1);
	WIN_CHECK(b == spin, "one gap opened a window: the poll is %lld, "
	    "want %lld", (long long)b, (long long)spin);
	b = __xtc_par_sim_window(p, w, t1 + arm + 1, rd, 1);
	WIN_CHECK(b == spin, "two distant gaps opened a window: the poll "
	    "is %lld, want %lld", (long long)b, (long long)spin);
	b = __xtc_par_sim_window(p, w, t1 + arm + 1 + armin - 1, rd, 1);
	WIN_CHECK(b == spin, "one burst seen twice opened a window: the "
	    "poll is %lld, want %lld", (long long)b, (long long)spin);
	/* (3) the arming pair opens w's lease, and only w's. */
	b = __xtc_par_sim_window(p, w, t2, rd, 1);
	WIN_CHECK(b == shrt, "a preemption opened no contended window: the "
	    "poll is %lld, want %lld", (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, v, t2, rd, 0);
	WIN_CHECK(b == spin, "one thread's gaps opened another thread's "
	    "window: worker %d polls %lld, want %lld", v, (long long)b,
	    (long long)spin);
	/* (4) renewed while the thread waits for its CPU: at the half
	 * lease the run delay grew by 40% of it, over the 30% bar. */
	rd += half / 10 * 4;
	b = __xtc_par_sim_window(p, w, t2 + half, rd, 0);
	WIN_CHECK(b == shrt, "the lease closed at its half: the poll is "
	    "%lld, want %lld", (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, w, t2 + lease, rd, 0);
	WIN_CHECK(b == shrt, "a shared core's lease was not renewed: the "
	    "poll at the first lease's end is %lld, want %lld",
	    (long long)b, (long long)shrt);
	/* ... and not once the waiting stops: 10%, under the bar. */
	rd += half / 10;
	b = __xtc_par_sim_window(p, w, t2 + half + half, rd, 0);
	WIN_CHECK(b == shrt, "the renewed lease closed early: the poll is "
	    "%lld, want %lld", (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, w, t2 + half + lease, rd, 0);
	WIN_CHECK(b == spin, "a lease with no run delay was renewed: the "
	    "poll one lease after the last renewal is %lld, want %lld",
	    (long long)b, (long long)spin);
	/* ... and it STAYS closed. */
	b = __xtc_par_sim_window(p, w, t2 + 10 * lease, rd, 0);
	WIN_CHECK(b == spin, "the contended window never cleared: the poll "
	    "long after it is %lld, want %lld", (long long)b,
	    (long long)spin);
	/* Four gaps seen, of which one ARMED. */
	WIN_CHECK(xtc_par_stat(p, &st) == XTC_OK && st.preempts == 4 &&
	        st.windows == 1,
	    "preempts=%llu windows=%llu, want 4 and 1",
	    (unsigned long long)st.preempts, (unsigned long long)st.windows);
	xtc_par_destroy(p);

	/* (3) an unpinned pool that asked for the pool-wide window: the
	 * pair opens v's lease too, and w's renewal does not extend it. */
	o.contended_pool = 1;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create, pool-wide)\n");
		return -1;
	}
	(void)__xtc_par_sim_window(p, w, t2 - gap, rd, 1);
	(void)__xtc_par_sim_window(p, w, t2, rd, 1);
	b = __xtc_par_sim_window(p, v, t2, rd, 0);
	WIN_CHECK(b == shrt, "a pool-wide arming left another thread's "
	    "window closed: worker %d polls %lld, want %lld", v,
	    (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, w, t2 + half, rd + half / 10 * 4, 0);
	WIN_CHECK(b == shrt, "a pool-wide pool's arming thread lost its own "
	    "lease at its half: worker %d polls %lld, want %lld", w,
	    (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, w, t2 + lease, rd + half / 10 * 4, 0);
	WIN_CHECK(b == shrt, "a pool-wide pool's lease was not renewed: "
	    "worker %d polls %lld, want %lld", w, (long long)b,
	    (long long)shrt);
	b = __xtc_par_sim_window(p, v, t2 + lease, rd + half / 10 * 4, 0);
	WIN_CHECK(b == spin, "one thread's renewal kept another thread's "
	    "lease open: worker %d polls %lld, want %lld", v, (long long)b,
	    (long long)spin);
	xtc_par_destroy(p);

	/* ... which a pinned pool ignores. */
	o.cpus = cpus;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create, pinned)\n");
		return -1;
	}
	(void)__xtc_par_sim_window(p, w, t2 - gap, rd, 1);
	(void)__xtc_par_sim_window(p, w, t2, rd, 1);
	b = __xtc_par_sim_window(p, v, t2, rd, 0);
	WIN_CHECK(b == spin, "a pinned pool's arming opened another thread's "
	    "window: worker %d polls %lld, want %lld", v, (long long)b,
	    (long long)spin);
	xtc_par_destroy(p);
	o.cpus = NULL;
	o.contended_pool = 0;

	/* A kernel that reports no run delay (rd -1): a lease opens and
	 * simply expires. */
	o.contended_ns = lease;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create, no run delay)\n");
		return -1;
	}
	(void)__xtc_par_sim_window(p, w, t1, -1, 1);
	b = __xtc_par_sim_window(p, w, t1 + gap, -1, 1);
	WIN_CHECK(b == shrt, "a lease did not open without run delay: the "
	    "poll is %lld, want %lld", (long long)b, (long long)shrt);
	b = __xtc_par_sim_window(p, w, t1 + gap + lease, -1, 0);
	WIN_CHECK(b == spin, "a lease with no run delay was renewed: "
	    "without a run delay the poll after one lease is %lld, want "
	    "%lld", (long long)b, (long long)spin);
	xtc_par_destroy(p);

	/* A negative contended_ns is off, as 2.6 documented it: every poll
	 * is spin_ns, and both counters still count, which is what a caller
	 * measures with. */
	o.contended_ns = -1;
	if (xtc_par_create(&o, &p) != XTC_OK) {
		printf("  window: FAIL (xtc_par_create, window off)\n");
		return -1;
	}
	(void)__xtc_par_sim_window(p, w, t1, rd, 1);
	b = __xtc_par_sim_window(p, w, t1 + gap, rd, 1);
	WIN_CHECK(b == spin, "contended_ns -1 still shortened the poll to "
	    "%lld, want %lld", (long long)b, (long long)spin);
	WIN_CHECK(xtc_par_stat(p, &st) == XTC_OK && st.preempts == 2 &&
	        st.windows == 1,
	    "window off: preempts=%llu windows=%llu, want 2 and 1",
	    (unsigned long long)st.preempts, (unsigned long long)st.windows);
	xtc_par_destroy(p);
	return rc;
}

/*
 * (j): one pool kept across runs, as a harness that makes it once per
 * process does.  carry_run drives `rounds` seeded dispatches on pool p
 * in one xtc_sim_exec_run of seed and returns the (worker, start, end)
 * trace hash, or 0 if the run failed.  A non-NULL doomed pool is
 * destroyed inside the run, before the first dispatch.
 */
struct carry {
	xtc_par_t *p;
	xtc_par_t *doomed;
	int rounds;
	int bad;
	uint64_t trace;
};

static struct carry g_c;

static void
carry_fn(void *arg, int worker, int start, int end)
{
	struct carry *c = arg;

	c->trace = mix(c->trace,
	    ((uint64_t)worker << 40) | ((uint64_t)start << 20) | (uint64_t)end);
}

static void
carry_driver(void *arg)
{
	int k, n, chunk;

	(void)arg;
	if (g_c.doomed != NULL)
		xtc_par_destroy(g_c.doomed);
	for (k = 0; k < g_c.rounds; k++) {
		n = 1 + (int)xtc_sim_rand(64);
		chunk = 1 + (int)xtc_sim_rand(4);
		if (xtc_par_run(g_c.p, carry_fn, &g_c, n, chunk) != XTC_OK)
			g_c.bad++;
	}
}

static uint64_t
carry_run(xtc_par_t *p, xtc_par_t *doomed, uint64_t seed, int rounds)
{
	xtc_exec_t *e;
	int rc;

	g_c.p = p;
	g_c.doomed = doomed;
	g_c.rounds = rounds;
	g_c.bad = 0;
	g_c.trace = 1;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 1 },
	        &e) != XTC_OK)
		return 0;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), carry_driver, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(e, seed, 10000000);
	xtc_exec_destroy(e);
	return rc == XTC_OK && g_c.bad == 0 ? g_c.trace : 0;
}

/* A new pool for (j), of 2..8 workers by seed. */
static xtc_par_t *
carry_pool(uint64_t seed)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_t *p = NULL;

	o.n_workers = 2 + (int)((seed >> 33) % 7);
	return xtc_par_create(&o, &p) == XTC_OK ? p : NULL;
}

/* Seed's trace on a new pool; 0 if it failed. */
static uint64_t
carry_fresh(uint64_t seed)
{
	xtc_par_t *p = carry_pool(seed);
	uint64_t t;

	if (p == NULL)
		return 0;
	t = carry_run(p, NULL, seed, 8);
	xtc_par_destroy(p);
	return t;
}

/*
 * Seed's trace on a new pool after the run's first act destroyed
 * another pool: one that ran the seed after it first when kept is set,
 * or an unused one.  0 if a run failed.
 */
static uint64_t
carry_doomed(uint64_t seed, int kept)
{
	xtc_par_t *d = carry_pool(seed), *p = carry_pool(seed);
	uint64_t t = 0;

	if (d != NULL && p != NULL &&
	    (!kept || carry_run(d, NULL, seed + 0x9E3779B97F4A7C15ull, 3) != 0))
		t = carry_run(p, d, seed, 8);
	else
		xtc_par_destroy(d);
	xtc_par_destroy(p);
	return t;
}

/*
 * The trace of seed on a new pool in a freshly exec'd copy of this
 * program ("carry" mode), so that no state of this process reaches it;
 * 0 if the child failed.
 */
static uint64_t
carry_child(const char *self, uint64_t seed)
{
	char sarg[32], line[128];
	uint64_t got = 0;
	int pfd[2], st;
	FILE *f;
	pid_t pid;

	(void)snprintf(sarg, sizeof sarg, "%" PRIu64, seed);
	fflush(stdout);
	if (pipe(pfd) != 0)
		return 0;
	pid = fork();
	if (pid == 0) {
		(void)dup2(pfd[1], 1);
		close(pfd[0]);
		close(pfd[1]);
		execl(self, self, "carry", sarg, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	if (pid < 0 || (f = fdopen(pfd[0], "r")) == NULL) {
		close(pfd[0]);
		return 0;
	}
	while (fgets(line, sizeof line, f) != NULL)
		(void)sscanf(line, "carry %" SCNx64, &got);
	fclose(f);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		return 0;
	return got;
}

/*
 * (j) for one seed: the pool first runs the seed after it, then this
 * one, which must trace as it does on a new pool.  The first seed of a
 * sweep is also run in a fresh process.  0, or -1 after a FAIL line.
 */
static int
carry_seed(const char *self, uint64_t seed, int first)
{
	uint64_t fresh = carry_fresh(seed), kept, child, doomed;
	xtc_par_t *p = carry_pool(seed);

	if (fresh == 0 || p == NULL) {
		printf("  carry: FAIL (a run failed)\n");
		return -1;
	}
	kept = carry_run(p, NULL, seed + 0x9E3779B97F4A7C15ull, 3) != 0 ?
	    carry_run(p, NULL, seed, 8) :
	    0;
	xtc_par_destroy(p);
	if (kept != fresh) {
		printf("  carry: FAIL (a pool kept from an earlier run "
		       "dispatched differently: trace %016llx, %016llx on a "
		       "new pool)\n",
		    (unsigned long long)kept, (unsigned long long)fresh);
		return -1;
	}
	doomed = carry_doomed(seed, 0);
	if (doomed == 0 || (kept = carry_doomed(seed, 1)) != doomed) {
		printf("  carry: FAIL (destroying a pool kept from an earlier "
		       "run moved the run's later dispatches: trace %016llx, "
		       "%016llx after a new pool's destroy)\n",
		    (unsigned long long)kept, (unsigned long long)doomed);
		return -1;
	}
	if (first && (child = carry_child(self, seed)) != fresh) {
		printf("  carry: FAIL (a new pool dispatched differently in a "
		       "fresh process: trace %016llx, %016llx here)\n",
		    (unsigned long long)child, (unsigned long long)fresh);
		return -1;
	}
	return 0;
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

	if (argc == 3 && strcmp(argv[1], "carry") == 0) {
		seed = strtoull(argv[2], NULL, 0);
		printf("carry %016llx\n",
		    (unsigned long long)carry_fresh(seed));
		return 0;
	}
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
	for (s = base; s < base + count; s++)
		if (carry_seed(argv[0], 0x9E3779B97F4A7C15ull * (s + 1),
		        s == base) != 0) {
			printf("  seed %llu: FAIL (a pool kept across runs)\n",
			    (unsigned long long)(s + 1));
			fails++;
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
	       "seed replays, on a kept pool and in a fresh process\n",
	    (unsigned long long)count, ROUNDS, (unsigned long long)late,
	    (unsigned long long)steals, (unsigned long long)strad0);
	return 0;
}
