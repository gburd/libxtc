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
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_par.h"
#include "xtc_proc.h"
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
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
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
	munit_assert_int(xtc_par_stats(pool, &st), ==, XTC_OK);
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
	xtc_topo_cpu_t t[64] = { XTC_TOPO_CPU_INIT };
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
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
	munit_assert_int(xtc_par_stats(pool, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.steals, >, 0);
	xtc_par_destroy(pool);
	free(c);
	return MUNIT_OK;
}
#else
static MunitResult
test_steal_busy_core(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	return MUNIT_SKIP; /* pins the hog with pthread_setaffinity_np */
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
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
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
	munit_assert_int(xtc_par_stats(pool, &st), ==, XTC_OK);
	munit_assert_llong((long long)st.dispatches, ==, 1);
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
 */
static MunitResult
test_fiber_exit(const MunitParameter p[], void *d)
{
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
	xtc_par_destroy(g_ep);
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

static MunitTest tests[] = { { "/cover", test_cover, NULL, NULL,
	                         MUNIT_TEST_OPTION_NONE, NULL },
	{ "/many", test_many, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/steal_busy_core", test_steal_busy_core, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/api", test_api, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_exit", test_fiber_exit, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/fork", test_fork, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL } };
static const MunitSuite suite = { "/m9/par", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
