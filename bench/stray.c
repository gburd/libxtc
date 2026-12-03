/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * stray.c (p172 a-api round 2 probe, not shipped)
 *	An interferer that produces ISOLATED gaps on one of a pool's CPUs:
 *	burn `burst_us` microseconds pinned there, then sleep `period_ms`.
 *	With period_ms longer than the contended window, no two gaps it
 *	causes can ever fall inside one window, so every gap it makes is a
 *	stray by construction -- which is precisely the input the window's
 *	trigger must NOT react to (review B2).
 *
 *	It exists because the host's own stray-gap rate is a property of
 *	the night: rv-api's session produced 16 in 100 runs, mine produced
 *	4 in 400, and a policy that is only safe on a quiet night is not
 *	safe.  This makes the rate an input instead of a hope.
 *
 *	The CPU is chosen exactly as bench_par_contended chooses the one it
 *	puts its hog on (pick_cpus, then cpus[W - 1]), so the interferer
 *	lands on a pool worker's core and nowhere else.
 *
 *	Usage: stray WORKERS BURST_US PERIOD_MS
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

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
	xtc_topo_cpu_t t[1024] = { XTC_TOPO_CPU_INIT };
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
	int W = argc > 1 ? atoi(argv[1]) : 8;
	int64_t burst = (argc > 2 ? atoll(argv[2]) : 500) * 1000;
	int64_t period = (argc > 3 ? atoll(argv[3]) : 1500) * 1000 * 1000;
	int cpus[64];

	if (W < 2 || W > 64 || pick_cpus(cpus, W) < W) {
		fprintf(stderr, "need %d distinct cores\n", W);
		return 2;
	}
	if (xtc_thread_set_cpus(&cpus[W - 1], 1) != XTC_OK) {
		fprintf(stderr, "cannot pin to cpu %d\n", cpus[W - 1]);
		return 2;
	}
	printf("stray: cpu=%d burst_us=%lld period_ms=%lld\n", cpus[W - 1],
	    (long long)(burst / 1000), (long long)(period / 1000000));
	fflush(stdout);
	for (;;) {
		burn_ns(burst);
		(void)xtc_thrd_sleep_ns(period);
	}
	return 0;
}
