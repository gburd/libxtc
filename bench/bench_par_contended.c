/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * bench/bench_par_contended.c
 *	xtc_par under the dispatch pattern of an inference engine's decode
 *	step, on a quiet core set and on one a second process shares
 *	(davros report 33).  The report's A/B is davros itself, which does
 *	not build here, so this reproduces the SHAPE that makes the effect:
 *
 *	  - a burst of dispatches, each `us` microseconds of wall work split
 *	    into chunks_per_worker chunks per worker;
 *	  - between two dispatches a GAP during which the caller computes
 *	    serially (a step's non-parallel part) and the pool polls.  One
 *	    gap in `long_every` is LONG, uniform in [gap_lo, gap_hi]
 *	    microseconds (the report: "a third of a step's gaps between
 *	    dispatches last 32-256 us"); the others are short.  A long poll
 *	    pays on the short gaps, where it catches the next dispatch
 *	    without a futex round trip, and costs on a shared core, where
 *	    polling competes with the other process for the core instead of
 *	    sleeping and earning the scheduler's wake credit.
 *
 *	It reports dispatches per second over the whole run (the throughput
 *	analogue of the report's tok/s: the gaps are time the real workload
 *	also spends), the wall p50/p99 per dispatch, and the pool's own
 *	counters.  With HOG=1 a busy loop runs pinned to one of the pool's
 *	CPUs: the shared-core case.
 *
 *	Usage: bench_par_contended WORKERS US DISPATCHES
 *	Env: HOG=1 (a busy loop on the last pool CPU),
 *	     SPIN_NS (the pool's poll budget; default the library's),
 *	     CONTENDED_NS / SPIN_CONTENDED_NS (the contended window; only
 *	       with a library that has it, -DHAVE_CONTENDED; unset: 0, the
 *	       library's default),
 *	     GAP_LO_US / GAP_HI_US (the long gap's range; 32 / 256),
 *	     GAP_SHORT_US (the short gap; 4), LONG_EVERY (3),
 *	     PIN=0 (do not pin).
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
#include "xtc_thread.h"

#define MAXW 64
#define CPW 8

static volatile uint64_t g_sink;
static double g_ops_per_ns;

/* Busy work calibrated to ns (a dependent multiply chain). */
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

static uint64_t g_ops_per_item;

static void
item_fn(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)worker;
	burn_ops(g_ops_per_item * (uint64_t)(end - start));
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

static int64_t
env_i64(const char *name, int64_t dflt)
{
	const char *v = getenv(name);

	return v != NULL ? (int64_t)atoll(v) : dflt;
}

/* The gap before dispatch k, in nanoseconds: one in long_every is drawn
 * from [lo, hi], the others are short.  A fixed LCG, so every A/B arm
 * sees the same sequence. */
static int64_t
gap_ns(int k, int long_every, int64_t lo, int64_t hi, int64_t shrt)
{
	static uint64_t s = 0x243F6A8885A308D3ull;

	s = s * 6364136223846793005ull + 1442695040888963407ull;
	if (k % long_every != 0)
		return shrt;
	return lo + (int64_t)((s >> 33) % (uint64_t)(hi - lo + 1));
}

int
main(int argc, char **argv)
{
	int W = argc > 1 ? atoi(argv[1]) : 8;
	int us = argc > 2 ? atoi(argv[2]) : 20;
	int nd = argc > 3 ? atoi(argv[3]) : 20000;
	int hogon = env_i64("HOG", 0) != 0;
	int pin = env_i64("PIN", 1) != 0;
	int long_every = (int)env_i64("LONG_EVERY", 3);
	int64_t gap_lo = env_i64("GAP_LO_US", 32) * 1000;
	int64_t gap_hi = env_i64("GAP_HI_US", 256) * 1000;
	int64_t gap_short = env_i64("GAP_SHORT_US", 4) * 1000;
	int cpus[MAXW], n_items, k;
	int64_t *wall, t_begin, t_end, t0, t1, e;
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_stats_t st = XTC_PAR_STATS_INIT;
	xtc_par_t *p = NULL;
	pthread_t hogt;
	double secs;

	if (W < 2 || W > MAXW || pick_cpus(cpus, W) < W) {
		fprintf(stderr, "need %d distinct cores\n", W);
		return 2;
	}
	if (long_every < 1 || gap_hi < gap_lo) {
		fprintf(stderr, "bad gap settings\n");
		return 2;
	}
	calibrate();
	n_items = W * CPW * 4;
	g_ops_per_item =
	    (uint64_t)((double)us * 1000.0 * W / n_items * g_ops_per_ns);
	if ((wall = calloc((size_t)nd, sizeof *wall)) == NULL)
		return 1;

	o.n_workers = W;
	o.cpus = pin ? &cpus[1] : NULL;
	o.chunks_per_worker = CPW;
	o.spin_ns = env_i64("SPIN_NS", -1);
#if defined(HAVE_CONTENDED)
	o.contended_ns = env_i64("CONTENDED_NS", 0);
	o.spin_contended_ns = env_i64("SPIN_CONTENDED_NS", -1);
#endif
	if (xtc_par_create(&o, &p) != XTC_OK) {
		fprintf(stderr, "xtc_par_create failed\n");
		return 1;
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
		t0 = xtc_clock_mono();
		(void)xtc_par_run(p, item_fn, NULL, n_items, 4);
		t1 = xtc_clock_mono();
		wall[k] = t1 - t0;
		/* The step's serial part: the caller computes, the pool
		 * polls or parks. */
		e = t1 + gap_ns(k, long_every, gap_lo, gap_hi, gap_short);
		while (xtc_clock_mono() < e)
			burn_ops(64);
	}
	t_end = xtc_clock_mono();
	secs = (double)(t_end - t_begin) / 1e9;

	printf("workers=%d work_us=%d hog=%d dispatches=%d spin_ns=%lld "
	    "gap=%lld/%lld/%lld every=%d disp_per_s=%.1f wall_p50=%.2f "
	    "wall_p99=%.2f\n",
	    W, us, hogon, nd, (long long)o.spin_ns, (long long)gap_short,
	    (long long)gap_lo, (long long)gap_hi, long_every, nd / secs,
	    pct(wall, nd, .5), pct(wall, nd, .99));
	if (xtc_par_stats(p, &st) == XTC_OK)
		printf("  stats: joins=%llu late=%llu steals=%llu "
		    "spin_hits=%llu parks=%llu caller_parks=%llu"
#if defined(HAVE_CONTENDED)
		    " preempts=%llu windows=%llu"
#endif
		    "\n",
		    (unsigned long long)st.joins, (unsigned long long)st.late,
		    (unsigned long long)st.steals,
		    (unsigned long long)st.spin_hits,
		    (unsigned long long)st.parks,
#if defined(HAVE_CONTENDED)
		    (unsigned long long)st.caller_parks,
		    (unsigned long long)st.preempts,
		    (unsigned long long)st.windows);
#else
		    (unsigned long long)st.caller_parks);
#endif
	if (hogon) {
		xtc_atomic_store_i32(&g_hog_stop, 1, xtc_mo_relaxed);
		(void)pthread_join(hogt, NULL);
	}
	xtc_par_destroy(p);
	free(wall);
	return 0;
}
