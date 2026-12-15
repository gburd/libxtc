/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * bench/stray.c
 *	The interferers scripts/par-window-ab.sh runs beside
 *	bench_par_contended, to judge xtc_par's contended window on the
 *	inputs it must NOT pay for.  Two kinds.
 *
 *	A pinned burst train (the default): burn BURST_US microseconds on
 *	one of the pool's CPUs, COUNT times SPACE_MS apart, then sleep
 *	PERIOD_MS, and repeat.  One burst (COUNT 1) is an isolated stray.
 *	A pair 5 to 50 ms apart, or one burst longer than 5 ms, ARMS the
 *	window's trigger by construction while the core is not shared, so
 *	what it costs is the cost of a false opening.  The CPU is chosen
 *	exactly as bench_par_contended chooses its hog's (pick_cpus, then
 *	cpus[W - 1]), so the burst lands on a pool worker's core.
 *
 *	A busy host (`busy`): THREADS unpinned threads, each burning a
 *	random ON time in [0, 2 * ON_MS] and then sleeping a random OFF
 *	time in [0, 2 * OFF_MS], over and over, from a fixed seed per
 *	thread.  That is the shape of a shared build host (compilers and
 *	tests that run for milliseconds and stop), and it is what armed
 *	the window on a pool that did not share its cores in the run that
 *	kept the 2.6 window off: the stray RATE was a property of the host,
 *	not of the injector.  The kernel places these threads where it
 *	likes, so a pool CPU loses its core to one now and then, for a few
 *	milliseconds, and never for long.  It arms the trigger only once
 *	the average demand (THREADS * ON / (ON + OFF)) nears the CPUs the
 *	pool does not hold, and the threshold is steep: on a 32-vCPU host
 *	with an 8-thread pool, 40 threads at 10 ms on, 10 ms off armed a
 *	window-off pool in about a third of its runs, 32 threads in none,
 *	44 in nine of ten.
 *
 *	Usage: stray WORKERS BURST_US PERIOD_MS [COUNT [SPACE_MS]]
 *	       stray busy THREADS ON_MS OFF_MS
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
#include "xtc_thread.h"

static volatile uint64_t g_sink;

static void
burn_ns(int64_t ns)
{
	int64_t end = xtc_clock_mono() + ns;
	uint64_t x = 1;

	while (xtc_clock_mono() < end) {
		int i;
		for (i = 0; i < 256; i++)
			x = x * 6364136223846793005ull + 1;
		g_sink += x;
	}
}

/* bench_par_contended's pick_cpus, verbatim in behaviour. */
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

struct busy {
	uint64_t seed;
	int64_t on_ns, off_ns;
};

/* A uniform draw in [0, 2 * mean] from a per-thread LCG. */
static int64_t
draw(uint64_t *s, int64_t mean)
{
	*s = *s * 6364136223846793005ull + 1442695040888963407ull;
	return mean <= 0 ? 0 : (int64_t)((*s >> 33) % (uint64_t)(2 * mean + 1));
}

static void *
busy_thread(void *arg)
{
	struct busy *b = arg;

	for (;;) {
		burn_ns(draw(&b->seed, b->on_ns));
		(void)xtc_thrd_sleep_ns(draw(&b->seed, b->off_ns));
	}
	return NULL;
}

static int
busy_main(int argc, char **argv)
{
	int n = argc > 2 ? atoi(argv[2]) : 16, i;
	int64_t on = (argc > 3 ? atoll(argv[3]) : 5) * 1000 * 1000;
	int64_t off = (argc > 4 ? atoll(argv[4]) : 20) * 1000 * 1000;
	struct busy *b;
	pthread_t t;

	if (n < 1 || n > 1024 || (b = calloc((size_t)n, sizeof *b)) == NULL) {
		fprintf(stderr, "stray busy: bad thread count %d\n", n);
		return 2;
	}
	printf("stray: busy threads=%d on_ms=%lld off_ms=%lld\n", n,
	    (long long)(on / 1000000), (long long)(off / 1000000));
	fflush(stdout);
	for (i = 0; i < n; i++) {
		b[i].seed = 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1);
		b[i].on_ns = on;
		b[i].off_ns = off;
		if (pthread_create(&t, NULL, busy_thread, &b[i]) != 0) {
			fprintf(stderr, "stray busy: pthread_create failed\n");
			return 2;
		}
	}
	for (;;)
		(void)xtc_thrd_sleep_ns(INT64_C(1000000000));
	return 0;
}

int
main(int argc, char **argv)
{
	int W, count, k, cpus[64];
	int64_t burst, period, space;

	if (argc > 1 && strcmp(argv[1], "busy") == 0)
		return busy_main(argc, argv);
	W = argc > 1 ? atoi(argv[1]) : 8;
	burst = (argc > 2 ? atoll(argv[2]) : 500) * 1000;
	period = (argc > 3 ? atoll(argv[3]) : 1500) * 1000 * 1000;
	count = argc > 4 ? atoi(argv[4]) : 1;
	space = (argc > 5 ? atoll(argv[5]) : 0) * 1000 * 1000;
	if (W < 2 || W > 64 || pick_cpus(cpus, W) < W) {
		fprintf(stderr, "need %d distinct cores\n", W);
		return 2;
	}
	if (count < 1) {
		fprintf(stderr, "stray: COUNT must be at least 1\n");
		return 2;
	}
	if (xtc_thread_set_cpus(&cpus[W - 1], 1) != XTC_OK) {
		fprintf(stderr, "cannot pin to cpu %d\n", cpus[W - 1]);
		return 2;
	}
	printf("stray: cpu=%d burst_us=%lld period_ms=%lld count=%d "
	       "space_ms=%lld\n",
	    cpus[W - 1], (long long)(burst / 1000),
	    (long long)(period / 1000000), count,
	    (long long)(space / 1000000));
	fflush(stdout);
	for (;;) {
		for (k = 0; k < count; k++) {
			if (k > 0)
				(void)xtc_thrd_sleep_ns(space);
			burn_ns(burst);
		}
		(void)xtc_thrd_sleep_ns(period);
	}
	return 0;
}
