/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * bench/bench_par.c
 *	xtc_par, the fork-join pool, at the dispatch sizes of an inference
 *	engine's forward pass (davros report 21.1: about 300 dispatches per
 *	token, 5-50 us each).  W workers (the caller and W-1 threads), one
 *	per physical core (xtc_topology), each pinned.
 *
 *	Per dispatch of `us` microseconds of wall work (W * us of busy work
 *	split into chunks_per_worker chunks per worker) it records:
 *	  start   dispatch to the first chunk start on a pool thread (the
 *	          wake), and to the LAST pool thread's first chunk (all awake)
 *	  tail    the last chunk's end to xtc_par_run's return (the join)
 *	  eff     ideal time (us) / wall time per dispatch
 *	and prints p50 / p99 over the dispatches.
 *
 *	Modes:
 *	  par      xtc_par
 *	  barrier  the fixed-slice shape (every worker its own 1/W of the
 *	           rows between two xtc_barrier_wait calls, spin_ns 100 us):
 *	           what davros ran before its gate pool
 *	  gate     an external pool with davros's threadpool_* API (its
 *	           src/threading/thread_pool.c), when built with -DWITH_GATE
 *	           and linked with it: the A/B reference
 *	With HOG=1 a busy loop runs on the CPU of the last pool thread, the
 *	"one busy loop on one pool core" case; the throughput ratio against
 *	the quiet run is the number davros quotes (81-90% for its pool).
 *
 *	Usage: bench_par MODE WORKERS US [DISPATCHES] [GAP_US]
 *	  GAP_US: idle time between dispatches (default 0; > spin budget
 *	          makes every wake a futex wake)
 *	Env: HOG=1, SPIN_NS (pool spin, default the library's 100 us),
 *	     PIN=0 (do not pin the pool threads; the gate pool never pins)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_par.h"
#include "xtc_sync.h"
#include "xtc_thread.h"

#if defined(WITH_GATE)
typedef void (*tn_task_fn)(void *, int, int, int);
void *threadpool_create(int n);
void threadpool_dispatch_chunked(void *tp, tn_task_fn fn, void *arg, int total,
    int chunk);
void threadpool_destroy(void *tp);
#endif

#define MAXW 64
#define CPW 8

static volatile uint64_t g_sink;

/* Busy work calibrated to ns (a dependent multiply chain). */
static double g_ops_per_ns;

static void
burn_ops(uint64_t ops)
{
	uint64_t x = 0x9E3779B97F4A7C15ull, i;
	for (i = 0; i < ops; i++)
		x = x * 6364136223846793005ull + 1442695040888963407ull;
	g_sink += x;
}

static void
calibrate(void)
{
	int64_t t0 = xtc_clock_mono(), t1;
	burn_ops(20 * 1000 * 1000);
	t1 = xtc_clock_mono();
	g_ops_per_ns = 20e6 / (double)(t1 - t0);
}

struct disp {
	int64_t t0;          /* dispatch */
	int64_t first[MAXW]; /* worker's first chunk start, 0 none */
	int64_t last_end;    /* the latest chunk end */
	uint64_t ops_per_item;
};

static struct disp g_d;

static void
item_fn(void *arg, int worker, int start, int end)
{
	struct disp *d = arg;
	int64_t t = xtc_clock_mono(), e, cur;

	if (d->first[worker] == 0)
		d->first[worker] = t;
	burn_ops(d->ops_per_item * (uint64_t)(end - start));
	e = xtc_clock_mono();
	cur = xtc_atomic_load_i64(&d->last_end, xtc_mo_relaxed);
	while (e > cur &&
	    !xtc_atomic_cas_weak_i64(&d->last_end, &cur, e, xtc_mo_relaxed,
	        xtc_mo_relaxed))
		;
}

/* ---- the fixed-slice barrier pool (the baseline) ---- */

static xtc_barrier_t *g_bstart, *g_bend;
static int g_bw, g_bn, g_bstop;

static void
bar_slice(int w)
{
	int lo = g_bn * w / g_bw, hi = g_bn * (w + 1) / g_bw;
	if (hi > lo)
		item_fn(&g_d, w, lo, hi);
}

static void *
bar_thread(void *arg)
{
	int w = (int)(intptr_t)arg;
	for (;;) {
		(void)xtc_barrier_wait(g_bstart);
		if (xtc_atomic_load_i32(&g_bstop, xtc_mo_acquire))
			return NULL;
		bar_slice(w);
		(void)xtc_barrier_wait(g_bend);
	}
}

static int g_hog_stop;
static void *
hog(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_hog_stop, xtc_mo_relaxed))
		g_sink++;
	return NULL;
}

static int
cmp64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : x > y;
}

static double
pct(int64_t *v, int n, double p)
{
	qsort(v, (size_t)n, sizeof *v, cmp64);
	return (double)v[(int)(p * (n - 1))] / 1000.0;
}

/* One CPU per worker from the process's mask (taskset), a CPU per
 * physical core first (xtc_topology), then SMT siblings. */
static int
pick_cpus(int *cpus, int want)
{
	xtc_topology_cpu_t t[1024] = { XTC_TOPOLOGY_CPU_INIT };
	cpu_set_t allowed;
	int n = xtc_topology(t, 1024), k = 0, i, pass;

	if (sched_getaffinity(0, sizeof allowed, &allowed) != 0)
		return 0;
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < n && i < 1024 && k < want; i++) {
			int primary = t[i].core == t[i].cpu || t[i].core < 0;
			if (CPU_ISSET(t[i].cpu, &allowed) &&
			    primary == (pass == 0))
				cpus[k++] = t[i].cpu;
		}
	return k;
}

int
main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "par";
	int W = argc > 2 ? atoi(argv[2]) : 8;
	int us = argc > 3 ? atoi(argv[3]) : 20;
	int nd = argc > 4 ? atoi(argv[4]) : 20000;
	int gap = argc > 5 ? atoi(argv[5]) : 0;
	int hogon = getenv("HOG") != NULL && atoi(getenv("HOG")) != 0;
	int pin = getenv("PIN") == NULL || atoi(getenv("PIN")) != 0;
	int cpus[MAXW], n_items, i, k, is_par = strcmp(mode, "par") == 0;
	int is_gate = strcmp(mode, "gate") == 0;
	void *gate = NULL;
	int64_t *wake, *allup, *tail, *wall, t_begin, t_end, t1;
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
	xtc_par_t *p = NULL;
	pthread_t th[MAXW], hogt;
	double ideal_ns, secs;

	if (W < 2 || W > MAXW || pick_cpus(cpus, W) < W) {
		fprintf(stderr, "need %d distinct cores\n", W);
		return 2;
	}
	calibrate();
	n_items = W * CPW * 4;
	ideal_ns = (double)us * 1000.0;
	g_d.ops_per_item = (uint64_t)(ideal_ns * W / n_items * g_ops_per_ns);
	wake = calloc((size_t)nd, sizeof *wake);
	allup = calloc((size_t)nd, sizeof *allup);
	tail = calloc((size_t)nd, sizeof *tail);
	wall = calloc((size_t)nd, sizeof *wall);

	if (is_par) {
		o.n_workers = W;
		o.cpus = pin ? &cpus[1] : NULL;
		o.chunks_per_worker = CPW;
		if (getenv("SPIN_NS") != NULL)
			o.spin_ns = atoll(getenv("SPIN_NS"));
		if (xtc_par_create(&o, &p) != XTC_OK)
			return 1;
	} else if (is_gate) {
#if defined(WITH_GATE)
		gate = threadpool_create(W);
#endif
		if (gate == NULL) {
			fprintf(stderr, "gate: not built with -DWITH_GATE\n");
			return 2;
		}
	} else {
		xtc_barrier_opts_t bo = XTC_BARRIER_OPTS_INIT;
		bo.parties = (unsigned)W;
		bo.spin_ns = 100 * 1000;
		(void)xtc_barrier_create_opts(&bo, &g_bstart);
		(void)xtc_barrier_create_opts(&bo, &g_bend);
		g_bw = W;
		g_bn = n_items;
		for (i = 1; i < W; i++) {
			cpu_set_t s;
			(void)pthread_create(&th[i], NULL, bar_thread,
			    (void *)(intptr_t)i);
			CPU_ZERO(&s);
			CPU_SET(cpus[i], &s);
			if (pin)
				(void)pthread_setaffinity_np(th[i], sizeof s,
				    &s);
		}
	}
	/* Pin the caller only now: a thread inherits its creator's mask, and
	 * an unpinned pool's threads would all land on cpus[0]. */
	if (pin)
		(void)xtc_thread_set_cpus(&cpus[0], 1);
	if (hogon) {
		cpu_set_t s;
		(void)pthread_create(&hogt, NULL, hog, NULL);
		CPU_ZERO(&s);
		CPU_SET(cpus[W - 1], &s);
		(void)pthread_setaffinity_np(hogt, sizeof s, &s);
	}

	t_begin = xtc_clock_mono();
	for (k = 0; k < nd; k++) {
		int64_t a = INT64_MAX, z = 0;
		memset(g_d.first, 0, sizeof g_d.first);
		g_d.last_end = 0;
		g_d.t0 = xtc_clock_mono();
		if (is_par) {
			(void)xtc_par_run(p, item_fn, &g_d, n_items, 4);
		} else if (is_gate) {
#if defined(WITH_GATE)
			/* Its thread ids are 0..W-2 for the threads, W-1 for
			 * the caller; item_fn only indexes by them. */
			threadpool_dispatch_chunked(gate, item_fn, &g_d,
			    n_items, 4);
#endif
		} else {
			(void)xtc_barrier_wait(g_bstart);
			bar_slice(0);
			(void)xtc_barrier_wait(g_bend);
		}
		t1 = xtc_clock_mono();
		for (i = 0; i < W; i++) {
			if (g_d.first[i] == 0 || i == (is_gate ? W - 1 : 0))
				continue; /* did not take part, or the caller */
			if (g_d.first[i] < a)
				a = g_d.first[i];
			if (g_d.first[i] > z)
				z = g_d.first[i];
		}
		wake[k] = a == INT64_MAX ? t1 - g_d.t0 : a - g_d.t0;
		allup[k] = z == 0 ? t1 - g_d.t0 : z - g_d.t0;
		tail[k] = t1 - g_d.last_end;
		wall[k] = t1 - g_d.t0;
		if (gap > 0) {
			int64_t e = xtc_clock_mono() + (int64_t)gap * 1000;
			while (xtc_clock_mono() < e)
				;
		}
	}
	t_end = xtc_clock_mono();
	secs = (double)(t_end - t_begin) / 1e9;

	printf("mode=%s pin=%d workers=%d work_us=%d gap_us=%d hog=%d "
	       "dispatches=%d "
	       "disp_per_s=%.0f wake_p50=%.2f wake_p99=%.2f allup_p50=%.2f "
	       "allup_p99=%.2f tail_p50=%.2f tail_p99=%.2f wall_p50=%.2f "
	       "wall_p99=%.2f\n",
	    mode, pin, W, us, gap, hogon, nd, nd / secs, pct(wake, nd, .5),
	    pct(wake, nd, .99), pct(allup, nd, .5), pct(allup, nd, .99),
	    pct(tail, nd, .5), pct(tail, nd, .99), pct(wall, nd, .5),
	    pct(wall, nd, .99));
	if (is_par && xtc_par_stats(p, &st) == XTC_OK)
		printf(
		    "  stats: joins=%llu late=%llu steals=%llu spin_hits=%llu "
		    "parks=%llu caller_parks=%llu\n",
		    (unsigned long long)st.joins, (unsigned long long)st.late,
		    (unsigned long long)st.steals,
		    (unsigned long long)st.spin_hits,
		    (unsigned long long)st.parks,
		    (unsigned long long)st.caller_parks);
	if (hogon) {
		xtc_atomic_store_i32(&g_hog_stop, 1, xtc_mo_relaxed);
		(void)pthread_join(hogt, NULL);
	}
	if (is_par) {
		xtc_par_destroy(p);
	} else if (is_gate) {
#if defined(WITH_GATE)
		threadpool_destroy(gate);
#endif
	} else {
		xtc_atomic_store_i32(&g_bstop, 1, xtc_mo_release);
		(void)xtc_barrier_wait(g_bstart);
		for (i = 1; i < W; i++)
			(void)pthread_join(th[i], NULL);
	}
	free(wake);
	free(allup);
	free(tail);
	free(wall);
	return 0;
}
