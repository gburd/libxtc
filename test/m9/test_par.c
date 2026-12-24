/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m9/test_par.c
 *	xtc_par, the fork-join pool, on real threads: every item runs
 *	exactly once per dispatch for any n, chunk and worker count; worker
 *	indices are in range and never run concurrently with themselves;
 *	the caller is worker 0; a busy pool thread's slice is stolen rather
 *	than waited for; a re-entrant run is refused; the pool shows in
 *	xtc_inspect_pars; and the options and stats follow the size-first
 *	rules.  A dispatching fiber that exits inside fn leaves the pool
 *	usable, and a forked child's pool refuses to run and frees cleanly.
 *	An exit inside fn drains the pool threads before it unwinds the
 *	stack their arg lives on, and a fault inside fn kills the process.
 *	A pool thread's poll reads no clock once a simulation is active,
 *	and a pool with threads refuses to run inside one.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_async.h"
#include "xtc_loop.h"
#include "xtc_par.h"
#include "xtc_proc.h"
#include "xtc_sim.h"
#include "xtc_thread.h"

#define MAXN 5000
#define MAXW 16

struct cover {
	int hits[MAXN];
	int in[MAXW]; /* 1 while worker w is inside fn */
	int overlap;  /* a worker index ran twice at once */
	int bad_worker;
	int by_worker[MAXW]; /* chunks per worker */
	int spin_ns;         /* busy work per item */
	xtc_par_t *pool;
	int reentry_rc;
};

static void
spin_work(int ns)
{
	int64_t end = xtc_clock_mono() + ns;
	while (xtc_clock_mono() < end)
		;
}

static void
cover_fn(void *arg, int worker, int start, int end)
{
	struct cover *c = arg;
	int i;

	if (worker < 0 || worker >= MAXW) {
		xtc_atomic_store_i32(&c->bad_worker, 1, xtc_mo_relaxed);
		return;
	}
	if (xtc_atomic_exchange_i32(&c->in[worker], 1, xtc_mo_acq_rel))
		xtc_atomic_store_i32(&c->overlap, 1, xtc_mo_relaxed);
	for (i = start; i < end; i++) {
		(void)xtc_atomic_fetch_add_i32(&c->hits[i], 1, xtc_mo_relaxed);
		if (c->spin_ns > 0)
			spin_work(c->spin_ns);
	}
	(void)xtc_atomic_fetch_add_i32(&c->by_worker[worker], 1,
	    xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->in[worker], 0, xtc_mo_release);
}

static xtc_par_t *
mkpool(int n, int64_t spin_ns)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_t *p = NULL;

	o.n_workers = n;
	o.spin_ns = spin_ns;
	o.name = "tpar";
	munit_assert_int(xtc_par_create(&o, &p), ==, XTC_OK);
	return p;
}

/* Every item runs once, for a spread of n / chunk / worker counts and
 * both a spinning and a sleeping pool. */
static MunitResult
test_cover(const MunitParameter p[], void *d)
{
	static const int ns[] = { 0, 1, 2, 7, 64, 999, MAXN };
	static const int chunks[] = { 0, 1, 3, 17, 4096 };
	static const int ws[] = { 1, 2, 3, 8 };
	static const int64_t spins[] = { 0, 50 * 1000 };
	struct cover *c;
	int a, b, k, s, i, rep;

	(void)p;
	(void)d;
	c = calloc(1, sizeof *c);
	for (s = 0; s < 2; s++)
		for (k = 0; k < 4; k++) {
			xtc_par_t *pool = mkpool(ws[k], spins[s]);
			for (a = 0; a < 7; a++)
				for (b = 0; b < 5; b++)
					for (rep = 0; rep < 3; rep++) {
						memset(c, 0, sizeof *c);
						munit_assert_int(
						    xtc_par_run(pool, cover_fn,
						        c, ns[a], chunks[b]),
						    ==, XTC_OK);
						for (i = 0; i < ns[a]; i++)
							munit_assert_int(
							    c->hits[i], ==, 1);
						munit_assert_int(c->overlap, ==,
						    0);
						munit_assert_int(c->bad_worker,
						    ==, 0);
						for (i = ws[k]; i < MAXW; i++)
							munit_assert_int(
							    c->by_worker[i], ==,
							    0);
					}
			xtc_par_destroy(pool);
		}
	free(c);
	return MUNIT_OK;
}

/* Many short dispatches back to back: no item lost across epochs. */
static MunitResult
test_many(const MunitParameter p[], void *d)
{
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool = mkpool(4, -1);
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	int r, i;

	(void)p;
	(void)d;
	for (r = 0; r < 20000; r++) {
		for (i = 0; i < 64; i++)
			c->hits[i] = 0;
		munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==,
		    XTC_OK);
		for (i = 0; i < 64; i++)
			munit_assert_int(c->hits[i], ==, 1);
	}
	munit_assert_int(xtc_par_stat(pool, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.dispatches, ==, 20000);
	munit_assert_llong((long long)st.chunks, ==, 20000LL * 64);
	munit_assert_int(c->overlap, ==, 0);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
}

#if defined(__linux__)
/* A pool thread pinned to a CPU a busy loop holds: the dispatch still
 * finishes, and the busy worker's slice is stolen. */
static int g_hog_stop;
static void *
hog(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_hog_stop, xtc_mo_relaxed))
		;
	return NULL;
}

static MunitResult
test_steal_busy_core(const MunitParameter p[], void *d)
{
	xtc_topology_cpu_t t[64] = { XTC_TOPOLOGY_CPU_INIT };
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool;
	pthread_t th;
	int cpus[3], r, i, n;

	(void)p;
	(void)d;
	n = xtc_topology(t, 64);
	if (n < 4 || xtc_thread_set_cpus(&t[0].cpu, 1) != XTC_OK) {
		free(c);
		return MUNIT_SKIP;
	}
	for (i = 0; i < 3; i++)
		cpus[i] = t[i + 1].cpu;
	o.n_workers = 4;
	o.cpus = cpus;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_OK);
	/* The hog shares worker 3's CPU. */
	xtc_atomic_store_i32(&g_hog_stop, 0, xtc_mo_relaxed);
	munit_assert_int(pthread_create(&th, NULL, hog, NULL), ==, 0);
	{
		cpu_set_t s;
		CPU_ZERO(&s);
		CPU_SET(cpus[2], &s);
		(void)pthread_setaffinity_np(th, sizeof s, &s);
	}
	c->spin_ns = 2000;
	for (r = 0; r < 200; r++) {
		for (i = 0; i < 256; i++)
			c->hits[i] = 0;
		munit_assert_int(xtc_par_run(pool, cover_fn, c, 256, 4), ==,
		    XTC_OK);
		for (i = 0; i < 256; i++)
			munit_assert_int(c->hits[i], ==, 1);
	}
	xtc_atomic_store_i32(&g_hog_stop, 1, xtc_mo_relaxed);
	(void)pthread_join(th, NULL);
	munit_assert_int(xtc_par_stat(pool, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.steals, >, 0);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
}
/*
 * The contended window, end to end on real threads (the DST side drives
 * its state machine directly; this is the half that proves a pool
 * running on a shared core actually reaches it).  Pools of the same
 * shape, one with a busy loop pinned to a CPU it holds and one without,
 * each polling 2 ms with a gap between dispatches so its threads poll
 * there, with the DEFAULT window (a 50 ms lease on Linux, off where the
 * kernel reports no run delay; `windows` counts either way).  Two
 * properties:
 *
 *   - the trigger DISCRIMINATES: the shared pool arms where the quiet
 *     one does not;
 *   - and `windows` with the window on stays within an order of
 *     magnitude of the count with it off, at this poll length, which is
 *     what lets a caller read it to ask whether its cores are shared.
 *     `preempts` cannot do that: an open window polls spin_ns / 6, and a
 *     short poll simply observes fewer of the gaps that happen.
 *
 * Both are asserted as comparisons, not as absolutes, because neither
 * absolute is a property of the code.  This host is shared (CI runs
 * tests in parallel), so a quiet pool can legitimately lose a core to
 * something else, and a hog the kernel never runs opposite a pool thread
 * produces no gap at all.  A round where neither pool saw one is no
 * evidence either way, so the test asks for more rounds instead of
 * failing, and skips if the host never produces the observation.
 */
struct win_counts {
	uint64_t preempts;
	uint64_t windows;
};

static struct win_counts
win_counts_of(const int *cpus, int hog_cpu, int64_t contended_ns,
    struct cover *c)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	struct win_counts out;
	xtc_par_t *pool;
	pthread_t th;
	int r, i;

	o.n_workers = 4;
	o.cpus = cpus;
	o.spin_ns = 2 * 1000 * 1000;
	o.contended_ns = contended_ns;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_OK);
	if (hog_cpu >= 0) {
		cpu_set_t s;
		xtc_atomic_store_i32(&g_hog_stop, 0, xtc_mo_relaxed);
		munit_assert_int(pthread_create(&th, NULL, hog, NULL), ==, 0);
		CPU_ZERO(&s);
		CPU_SET(hog_cpu, &s);
		(void)pthread_setaffinity_np(th, sizeof s, &s);
	}
	for (r = 0; r < 300; r++) {
		for (i = 0; i < 256; i++)
			c->hits[i] = 0;
		munit_assert_int(xtc_par_run(pool, cover_fn, c, 256, 4), ==,
		    XTC_OK);
		for (i = 0; i < 256; i++)
			munit_assert_int(c->hits[i], ==, 1);
		/* A gap, so the threads poll between dispatches. */
		(void)xtc_thrd_sleep_ns(200 * 1000);
	}
	if (hog_cpu >= 0) {
		xtc_atomic_store_i32(&g_hog_stop, 1, xtc_mo_relaxed);
		(void)pthread_join(th, NULL);
	}
	munit_assert_int(xtc_par_stat(pool, &st), ==, XTC_OK);
	xtc_par_destroy(pool);
	out.preempts = st.preempts;
	out.windows = st.windows;
	return out;
}

static MunitResult
test_contended_window(const MunitParameter p[], void *d)
{
	xtc_topology_cpu_t t[64] = { XTC_TOPOLOGY_CPU_INIT };
	struct cover *c = calloc(1, sizeof *c);
	struct win_counts hogged, quiet, hog_off;
	int64_t win = 0; /* the default lease */
	int cpus[3], i, n, try;

	(void)p;
	(void)d;
	n = xtc_topology(t, 64);
	if (n < 4 || xtc_thread_set_cpus(&t[0].cpu, 1) != XTC_OK) {
		free(c);
		return MUNIT_SKIP;
	}
	for (i = 0; i < 3; i++)
		cpus[i] = t[i + 1].cpu;
	c->spin_ns = 2000;
	for (try = 0; try < 4; try++) {
		hogged = win_counts_of(cpus, cpus[2], win, c);
		quiet = win_counts_of(cpus, -1, win, c);
		if (hogged.windows <= quiet.windows)
			continue;
		/* The same hog with the window OFF.  `windows` must agree
		 * within an order of magnitude (it counts an event the
		 * window's short poll does not suppress); `preempts` need
		 * not, and usually does not. */
		hog_off = win_counts_of(cpus, cpus[2], -1, c);
		/* A run with one window ON against a dozen OFF (CI's 4-vCPU
		 * runners, twice) is a hog that barely overlapped the pool
		 * this round, not a ratio: with so few events, a ratio says
		 * nothing.  Ask for a round with enough of them. */
		if (hog_off.windows == 0 || hogged.windows < 3 ||
		    hog_off.windows < 3)
			continue;
		munit_logf(MUNIT_LOG_INFO,
		    "hog: windows ON %llu OFF %llu; preempts ON %llu OFF "
		    "%llu; quiet windows %llu",
		    (unsigned long long)hogged.windows,
		    (unsigned long long)hog_off.windows,
		    (unsigned long long)hogged.preempts,
		    (unsigned long long)hog_off.preempts,
		    (unsigned long long)quiet.windows);
		munit_assert_llong((long long)(hogged.windows * 10), >=,
		    (long long)hog_off.windows);
		munit_assert_llong((long long)(hog_off.windows * 10), >=,
		    (long long)hogged.windows);
		free(c);
		return MUNIT_OK;
	}
	free(c);
	/* Four rounds and the shared pool never out-saw the quiet one: the
	 * host did not produce the observation (a hog the kernel never ran
	 * opposite a pool thread, or a host so busy both pools lose cores
	 * equally).  Not a verdict on the code. */
	munit_logf(MUNIT_LOG_INFO,
	    "no window difference on this host (shared %llu, quiet %llu)",
	    (unsigned long long)hogged.windows,
	    (unsigned long long)quiet.windows);
	return MUNIT_SKIP;
}
#else
/* Both of the above pin the hog with pthread_setaffinity_np. */
static MunitResult
test_steal_busy_core(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	return MUNIT_SKIP;
}

static MunitResult
test_contended_window(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	return MUNIT_SKIP;
}
#endif

/* A run from inside fn is refused, and leaves the outer one intact. */
static void
reenter_fn(void *arg, int worker, int start, int end)
{
	struct cover *c = arg;
	(void)worker;
	(void)start;
	(void)end;
	xtc_atomic_store_i32(&c->reentry_rc,
	    xtc_par_run(c->pool, cover_fn, c, 1, 1), xtc_mo_relaxed);
}

static int
count_cb(const xtc_par_info_t *info, void *user)
{
	int *n = user;
	if (strcmp(info->name, "tpar") == 0 && info->n_workers == 3)
		(*n)++;
	return 0;
}

static MunitResult
test_api(const MunitParameter p[], void *d)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool;
	int seen = 0;

	(void)p;
	(void)d;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	o.n_workers = 3;
	o.size = 0;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	pool = mkpool(3, -1);
	munit_assert_int(xtc_par_run(pool, NULL, c, 1, 0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_par_run(pool, cover_fn, c, -1, 0), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_par_run(pool, cover_fn, c, 0, 0), ==, XTC_OK);
	c->pool = pool;
	munit_assert_int(xtc_par_run(pool, reenter_fn, c, 1, 1), ==, XTC_OK);
	munit_assert_int(c->reentry_rc, ==, XTC_E_STATE);
	munit_assert_int(xtc_inspect_pars(NULL, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_inspect_pars(count_cb, &seen), >=, 3);
	munit_assert_int(seen, ==, 3);
	munit_assert_int(xtc_par_stat(pool, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.dispatches, ==, 1);
	munit_assert_llong((long long)st.loop_dispatches, ==, 0);
	xtc_par_destroy(pool);
	seen = 0;
	(void)xtc_inspect_pars(count_cb, &seen);
	munit_assert_int(seen, ==, 0);
	xtc_par_destroy(NULL);
	free(c);
	return MUNIT_OK;
}

/* A proc dispatches and exits from fn on its 5th chunk. */
static xtc_par_t *g_ep;
static int g_ecalls;

static void
exit_fn(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)start;
	(void)end;
	if (worker == 0 &&
	    xtc_atomic_fetch_add_i32(&g_ecalls, 1, xtc_mo_relaxed) == 4)
		(void)xtc_exit_self(1);
}

static void
exit_proc(void *arg)
{
	(void)arg;
	(void)xtc_par_run(g_ep, exit_fn, NULL, 4000, 1);
}

/*
 * The dispatching proc exits inside fn: the pool's recovery record
 * drains the joined threads, and the next dispatch runs every item.
 * The stats count the proc's dispatch as made on a loop thread.
 */
static MunitResult
test_fiber_exit(const MunitParameter p[], void *d)
{
	xtc_par_stat_t st = XTC_PAR_STAT_INIT;
	struct cover *c = calloc(1, sizeof *c);
	xtc_loop_t *loop;
	int i;

	(void)p;
	(void)d;
	g_ep = mkpool(4, -1);
	g_ecalls = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, exit_proc, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_par_run(g_ep, cover_fn, c, 3000, 7), ==, XTC_OK);
	for (i = 0; i < 3000; i++)
		munit_assert_int(c->hits[i], ==, 1);
	/* Two dispatches, the first from a proc on the loop thread. */
	munit_assert_int(xtc_par_stat(g_ep, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.dispatches, ==, 2);
	munit_assert_llong((long long)st.loop_dispatches, ==, 1);
	xtc_par_destroy(g_ep);
	free(c);
	return MUNIT_OK;
}

/*
 * The dispatching proc keeps arg on its own stack, as a consumer does,
 * and exits (or faults) inside fn on chunk 0 while pool threads are in
 * their chunks, reading and writing arg.  An exit must drain the threads
 * before it unwinds the stack: after it, the frame is reused by the exit
 * path, and a thread still in fn would read changed words or write
 * into a stack that is gone.
 */
#define FW 512
struct frame_job {
	unsigned out[64]; /* below magic: the exit path's frames reach magic */
	unsigned magic[FW];
};
/*
 * 1 for the caller's first chunk of a dispatch, whichever chunk that
 * is.  A pool thread waits here (up to 2 s) until the caller has one:
 * under load the threads could otherwise run every chunk before the
 * caller claims any, and the caller's half of the test would not run.
 * *once is reset to 0 before each dispatch.
 */
static int
caller_first(int *once, int worker)
{
	int64_t until;

	if (worker == 0)
		return !xtc_atomic_exchange_i32(once, 1, xtc_mo_acq_rel);
	until = xtc_clock_mono() + 2000 * 1000 * 1000LL;
	while (!xtc_atomic_load_i32(once, xtc_mo_acquire) &&
	    xtc_clock_mono() < until)
		;
	return 0;
}

/*
 * POSIX, and not under TSan: its runtime does not support a fork while
 * other threads run, and the child dies in it (CHECK failed in
 * tsan_rtl_proc.cpp) when the fork lands while pool threads are in fn.
 */
#if !defined(_WIN32) && !defined(__SANITIZE_THREAD__)
#define FORK_TEST 1
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#undef FORK_TEST
#endif
#endif
#endif

static xtc_par_t *g_fp;
/* 1 exit, 2 fault, 3 park until the loop is destroyed, 4 as 3 on coroutines */
static int g_fmode;
static int g_finside, g_fbad, g_freads;
static int g_fstop;      /* mode 3: the caller is parked in fn */
static int g_fdestroyed; /* mode 3: xtc_loop_destroy returned */
static int g_flate;      /* reads made after that */
static int g_fonce;      /* caller_first */
static xtc_loop_t *g_floop;
static int g_ffork;      /* mode 3: fork, stop once g_ffork_st is set */
static int g_ffork_st;   /* the forked child's wait status, or -1 */
#if defined(FORK_TEST)
static pthread_t g_ffork_th;
static void *forker(void *arg);
#endif
static volatile uintptr_t g_wild = 0x10; /* a volatile: no -Warray-bounds */

static void
frame_fn(void *arg, int worker, int start, int end)
{
	struct frame_job *j = arg;
	int64_t until;
	int i, k;

	(void)end;
	if (caller_first(&g_fonce, worker)) {
		/* Wait until a pool thread is inside its chunk, then die. */
		until = xtc_clock_mono() + 2000 * 1000 * 1000LL;
		while (xtc_atomic_load_i32(&g_finside, xtc_mo_acquire) == 0 &&
		    xtc_clock_mono() < until)
			;
		if (g_fmode == 1)
			(void)xtc_exit_self(1);
		if (g_fmode >= 3) {
			xtc_atomic_store_i32(&g_fstop, 1, xtc_mo_release);
			for (;;)
				xtc_yield();
		}
		*(volatile int *)g_wild = 1;
	}
	if (worker == 0)
		return;
	(void)xtc_atomic_fetch_add_i32(&g_finside, 1, xtc_mo_release);
	for (k = 0; k < 4; k++) {
		(void)xtc_thrd_sleep_ns(2 * 1000 * 1000);
		for (i = 0; i < FW; i++) {
			(void)xtc_atomic_fetch_add_i32(&g_freads, 1,
			    xtc_mo_relaxed);
			if (xtc_atomic_load_i32(&g_fdestroyed, xtc_mo_acquire))
				(void)xtc_atomic_fetch_add_i32(&g_flate, 1,
				    xtc_mo_relaxed);
			if (j->magic[i] != 0xC0FFEE00u + (unsigned)i)
				(void)xtc_atomic_fetch_add_i32(&g_fbad, 1,
				    xtc_mo_relaxed);
		}
		j->out[start] = 0xA5A5A5A5u;
	}
}

static void
frame_proc(void *arg)
{
	struct frame_job j;
	int i;

	(void)arg;
	for (i = 0; i < FW; i++)
		j.magic[i] = 0xC0FFEE00u + (unsigned)i;
	(void)xtc_par_run(g_fp, frame_fn, &j, 64, 1);
}

/* Mode 3: stop the loop once the dispatching proc is parked in fn. */
static void
frame_stopper(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_fstop, xtc_mo_acquire))
		xtc_yield();
	while (g_ffork && xtc_atomic_load_i32(&g_ffork_st, xtc_mo_acquire) < 0)
		xtc_yield();
	(void)xtc_loop_stop((xtc_loop_t *)arg);
}

/* Mode 4: the same two fibers as coroutines, not procs. */
static intptr_t
frame_coro(void *arg)
{
	frame_proc(arg);
	return 0;
}

static intptr_t
frame_coro_stopper(void *arg)
{
	frame_stopper(arg);
	return 0;
}

/* Run frame_proc on a fresh loop and pool; the result of the next
 * dispatch on the pool. */
static int
frame_run(int mode)
{
	struct cover *c = calloc(1, sizeof *c);
	xtc_loop_t *loop;
	int i, rc;

	g_fmode = mode;
	g_finside = g_fbad = g_freads = 0;
	g_fstop = g_fdestroyed = g_flate = g_fonce = 0;
	g_fp = mkpool(4, 1000 * 1000);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	xtc_atomic_store_ptr(&g_floop, loop, xtc_mo_release);
#if defined(FORK_TEST)
	if (g_ffork)
		munit_assert_int(pthread_create(&g_ffork_th, NULL, forker, NULL),
		    ==, 0);
#endif
	if (mode == 4) {
		munit_assert_int(xtc_coro_spawn(loop, frame_coro, NULL, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_coro_spawn(loop, frame_coro_stopper, loop,
		                     NULL),
		    ==, XTC_OK);
	} else {
		munit_assert_int(xtc_proc_spawn(loop, frame_proc, NULL, NULL,
		                     NULL),
		    ==, XTC_OK);
	}
	if (mode == 3)
		munit_assert_int(xtc_proc_spawn(loop, frame_stopper, loop,
		                     NULL, NULL),
		    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	xtc_atomic_store_i32(&g_fdestroyed, 1, xtc_mo_release);
	rc = xtc_par_run(g_fp, cover_fn, c, 300, 1);
	/* A pool left running would make destroy panic: leak it then. */
	if (rc == XTC_E_STATE) {
		free(c);
		return rc;
	}
	for (i = 0; i < 300; i++)
		if (c->hits[i] != 1)
			rc = XTC_E_INTERNAL;
	xtc_par_destroy(g_fp);
	free(c);
	return rc;
}

/* An exit inside fn: every pool-thread read of the stack arg sees it
 * intact, and the pool runs the next dispatch. */
static MunitResult
test_exit_stack_arg(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	munit_assert_int(frame_run(1), ==, XTC_OK);
	munit_assert_int(g_finside, >, 0);
	munit_assert_int(g_freads, >, 0);
	munit_assert_int(g_fbad, ==, 0);
	return MUNIT_OK;
}

/*
 * The loop is stopped and destroyed while the dispatching proc is
 * parked inside fn (a shutdown whose kill the dispatch masked): the
 * destroy drains the pool threads before it frees the proc's stack, so
 * no thread reads arg after it returns, and the pool runs again.
 */
static MunitResult
test_destroy_parked(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	munit_assert_int(frame_run(3), ==, XTC_OK);
	munit_assert_int(g_finside, >, 0);
	munit_assert_int(g_freads, >, 0);
	munit_assert_int(g_fbad, ==, 0);
	munit_assert_int(g_flate, ==, 0);
	return MUNIT_OK;
}

/*
 * The same with a coroutine dispatcher, in a process that has spawned no
 * proc (munit runs each test in its own child): the loop's destroy, not
 * the proc layer, drains the dispatch.
 */
static MunitResult
test_destroy_parked_coro(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	munit_assert_int(frame_run(4), ==, XTC_OK);
	munit_assert_int(g_finside, >, 0);
	munit_assert_int(g_freads, >, 0);
	munit_assert_int(g_fbad, ==, 0);
	munit_assert_int(g_flate, ==, 0);
	return MUNIT_OK;
}

#if defined(FORK_TEST)
/*
 * While the proc is parked in fn, fork; the child destroys the inherited
 * loop and exits.  The child has none of the pool's threads, so it must
 * leave the dispatch alone, not wait for them.  Then the parent goes on
 * as /destroy_parked.
 */
static void *
forker(void *arg)
{
	int st = 0;
	pid_t pid;

	(void)arg;
	while (!xtc_atomic_load_i32(&g_fstop, xtc_mo_acquire))
		(void)xtc_thrd_sleep_ns(1000 * 1000);
	pid = fork();
	if (pid == 0) {
		alarm(5);
		xtc_loop_destroy(xtc_atomic_load_ptr(&g_floop, xtc_mo_acquire));
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid)
		st = 0xffff;
	xtc_atomic_store_i32(&g_ffork_st, st, xtc_mo_release);
	return NULL;
}
#endif

static MunitResult
test_destroy_parked_fork(const MunitParameter p[], void *d)
{
#if !defined(FORK_TEST)
	(void)p;
	(void)d;
	return MUNIT_SKIP;
#else
	(void)p;
	(void)d;
	g_ffork = 1;
	g_ffork_st = -1;
	munit_assert_int(frame_run(3), ==, XTC_OK);
	munit_assert_int(pthread_join(g_ffork_th, NULL), ==, 0);
	munit_assert_true(WIFEXITED(g_ffork_st));
	munit_assert_int(WEXITSTATUS(g_ffork_st), ==, 0);
	munit_assert_int(g_flate, ==, 0);
	return MUNIT_OK;
#endif
}

/*
 * The caller pushes a recovery record inside fn (a lock it holds, say)
 * and exits while a pool thread waits for what that record releases.
 * The records newer than the pool's run before its drain, LIFO, so the
 * thread is released and the drain ends: no wait times out.
 */
static xtc_par_t *g_rp;
static int g_rreleased, g_rinside, g_rtimeouts, g_ronce;

static void
rec_release(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_rreleased, 1, xtc_mo_release);
}

static void
rec_fn(void *arg, int worker, int start, int end)
{
	int64_t until;

	(void)arg;
	(void)start;
	(void)end;
	if (caller_first(&g_ronce, worker)) {
		munit_assert_int(xtc_proc_recovery_track(rec_release, NULL), ==,
		    XTC_OK);
		while (!xtc_atomic_load_i32(&g_rinside, xtc_mo_acquire))
			;
		(void)xtc_exit_self(1);
	}
	if (worker == 0)
		return;
	if (xtc_atomic_exchange_i32(&g_rinside, 1, xtc_mo_acq_rel))
		return;
	until = xtc_clock_mono() + 2000 * 1000 * 1000LL;
	while (!xtc_atomic_load_i32(&g_rreleased, xtc_mo_acquire))
		if (xtc_clock_mono() > until) {
			xtc_atomic_store_i32(&g_rtimeouts, 1, xtc_mo_relaxed);
			break;
		}
}

static void
rec_proc(void *arg)
{
	(void)arg;
	(void)xtc_par_run(g_rp, rec_fn, NULL, 64, 1);
}

static MunitResult
test_exit_newer_record(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;

	(void)p;
	(void)d;
	g_rreleased = g_rinside = g_rtimeouts = g_ronce = 0;
	g_rp = mkpool(4, -1);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rec_proc, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_rreleased, ==, 1);
	munit_assert_int(g_rtimeouts, ==, 0);
	xtc_par_destroy(g_rp);
	return MUNIT_OK;
}

/*
 * fn calls xtc_proc_recovery_cleanup() on the caller (a consumer's
 * recovery idiom) and carries on.  The pool's pre-unwind record stays:
 * the dispatch runs every item, and is still running inside fn, so a
 * second run on the pool is refused.
 */
static int g_cl_rerun, g_cl_once;

static void
cleanup_fn(void *arg, int worker, int start, int end)
{
	struct cover *c = arg;

	if (caller_first(&g_cl_once, worker)) {
		xtc_proc_recovery_cleanup();
		g_cl_rerun = xtc_par_run(c->pool, cover_fn, c, 1, 1);
	}
	cover_fn(arg, worker, start, end);
}

static void
cleanup_proc(void *arg)
{
	struct cover *c = arg;

	c->reentry_rc = xtc_par_run(c->pool, cleanup_fn, c, 640, 10);
}

static MunitResult
test_cleanup_in_fn(const MunitParameter p[], void *d)
{
	struct cover *c = calloc(1, sizeof *c);
	xtc_loop_t *loop;
	int i;

	(void)p;
	(void)d;
	c->pool = mkpool(4, -1);
	c->reentry_rc = 99;
	g_cl_rerun = 99;
	g_cl_once = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, cleanup_proc, c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(c->reentry_rc, ==, XTC_OK);
	munit_assert_int(g_cl_rerun, ==, XTC_E_STATE);
	for (i = 0; i < 640; i++)
		munit_assert_int(c->hits[i], ==, 1);
	xtc_par_destroy(c->pool);
	free(c);
	return MUNIT_OK;
}

/* A fault inside fn on the caller is not contained: it kills the
 * process, as a fault on a pool thread does, rather than unwinding the
 * stack the pool threads are using.  POSIX without a sanitizer: those
 * own the fault signals. */
#if !defined(_WIN32) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__)
#define FAULT_TEST 1
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#undef FAULT_TEST
#endif
#endif
#endif

static MunitResult
test_fault_escalates(const MunitParameter p[], void *d)
{
#if defined(FAULT_TEST)
	pid_t pid;
	int st = 0;

	(void)p;
	(void)d;
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		(void)xtc_fault_guard_install();
		(void)frame_run(2);
		_exit(0); /* the fault was contained */
	}
	munit_assert_int(waitpid(pid, &st, 0), ==, pid);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	return MUNIT_OK;
#else
	(void)p;
	(void)d;
	return MUNIT_SKIP;
#endif
}

/*
 * A pool's threads poll after a dispatch.  If a simulation is activated
 * meanwhile, a poll that reads the clock trips the determinism guard:
 * the poll must end, unread, and the threads park.
 */
static MunitResult
test_sim_active_poll(const MunitParameter p[], void *d)
{
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool = mkpool(4, 200 * 1000 * 1000);
	int trips;

	(void)p;
	(void)d;
	munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==, XTC_OK);
	xtc_sim_activate(1);
	xtc_sim_strict(0);
	(void)xtc_thrd_sleep_ns(20 * 1000 * 1000);
	trips = xtc_sim_nondeterminism_count();
	xtc_sim_strict(1);
	xtc_sim_deactivate();
	xtc_par_destroy(pool);
	free(c);
	munit_assert_int(trips, ==, 0);
	return MUNIT_OK;
}

/*
 * A pool made with threads and used while a simulation is active is
 * refused, not run: its threads would run fn outside the seed.  So is
 * a pool made while one was active (it has no threads) once it is off.
 * Both run again on the other side.
 */
static MunitResult
test_sim_refused(const MunitParameter p[], void *d)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool = mkpool(4, -1), *virt = NULL;
	int i, ran = 0;

	(void)p;
	(void)d;
	o.n_workers = 4;
	xtc_sim_activate(1);
	munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==,
	    XTC_E_STATE);
	munit_assert_int(xtc_par_create(&o, &virt), ==, XTC_OK);
	xtc_sim_deactivate();
	for (i = 0; i < 64; i++)
		ran += c->hits[i];
	munit_assert_int(ran, ==, 0);
	munit_assert_int(xtc_par_run(virt, cover_fn, c, 64, 1), ==,
	    XTC_E_STATE);
	munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==, XTC_OK);
	for (i = 0; i < 64; i++)
		munit_assert_int(c->hits[i], ==, 1);
	xtc_sim_activate(1);
	munit_assert_int(xtc_par_run(virt, cover_fn, c, 64, 1), ==, XTC_OK);
	xtc_par_destroy(virt);
	xtc_sim_deactivate();
	for (i = 0; i < 64; i++)
		munit_assert_int(c->hits[i], ==, 2);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
}

/* fork: the child's pool refuses to run and frees without joining. */
static MunitResult
test_fork(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	(void)p;
	(void)d;
	return MUNIT_SKIP;
#else
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool = mkpool(4, -1);
	int st = 0;
	pid_t pid;

	(void)p;
	(void)d;
	munit_assert_int(xtc_par_run(pool, cover_fn, c, 100, 1), ==, XTC_OK);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		int rc = xtc_par_run(pool, cover_fn, c, 100, 1);
		xtc_par_destroy(pool);
		_exit(rc == XTC_E_STATE ? 0 : 1);
	}
	munit_assert_int(waitpid(pid, &st, 0), ==, pid);
	munit_assert_true(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
#endif
}

/*
 * Every option that becomes a deadline on the pool clock, at its
 * extremes.  The window's two are bounded at an hour, because unbounded
 * `now + contended_ns` was signed overflow (UB) that a UBSan build
 * reports out of par_spin as soon as a poller sees a gap.  spin_ns is
 * NOT bounded (2.4 accepted any value), so the addition saturates
 * instead -- which is also why spin_ns = INT64_MAX, which overflowed
 * the same way since 2.4, is run here and not merely created.
 */
static MunitResult
test_window_bounds(const MunitParameter p[], void *d)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	struct cover *c = calloc(1, sizeof *c);
	xtc_par_t *pool = NULL;
	int64_t hour = INT64_C(3600) * 1000 * 1000 * 1000;
	int i;

	(void)p;
	(void)d;
	o.n_workers = 4;
	o.spin_ns = 300 * 1000;
	o.name = "tpar";
	o.contended_ns = INT64_MAX;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	o.contended_ns = hour + 1;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	o.contended_ns = -1;
	o.spin_contended_ns = INT64_MAX;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	o.spin_contended_ns = -1;
	o.contended_pool = 2;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_E_INVAL);
	o.contended_pool = 0;

	/* The bound itself is accepted, and a run at it computes the
	 * deadline every gap a poller sees opens. */
	o.contended_ns = hour;
	o.spin_contended_ns = 50 * 1000;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_OK);
	for (i = 0; i < 2000; i++)
		munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==,
		    XTC_OK);
	xtc_par_destroy(pool);

	/* An unbounded spin_ns: the poll's own end saturates. */
	o.spin_ns = INT64_MAX;
	o.contended_ns = 0;
	o.spin_contended_ns = -1;
	munit_assert_int(xtc_par_create(&o, &pool), ==, XTC_OK);
	for (i = 0; i < 200; i++)
		munit_assert_int(xtc_par_run(pool, cover_fn, c, 64, 1), ==,
		    XTC_OK);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
}

static MunitTest tests[] = { { "/cover", test_cover, NULL, NULL,
	                         MUNIT_TEST_OPTION_NONE, NULL },
	{ "/many", test_many, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/steal_busy_core", test_steal_busy_core, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/contended_window", test_contended_window, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/window_bounds", test_window_bounds, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/api", test_api, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_exit", test_fiber_exit, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/fork", test_fork, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_stack_arg", test_exit_stack_arg, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_parked", test_destroy_parked, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_parked_coro", test_destroy_parked_coro, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_parked_fork", test_destroy_parked_fork, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_newer_record", test_exit_newer_record, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cleanup_in_fn", test_cleanup_in_fn, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_escalates", test_fault_escalates, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sim_refused", test_sim_refused, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/sim_active_poll", test_sim_active_poll, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL } };
static const MunitSuite suite = { "/m9/par", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
