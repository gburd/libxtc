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
 *	Planted bug (src/inc/xtc_dst_inject.h) this test must catch:
 *	  100 PAR_LEAVE_EARLY  a worker leaves the join gate when it claims
 *	                       the last chunk of its slice, before running
 *	                       it, so a dispatch can return early.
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
		}
	}
	g_r.done = 1;
	(void)xtc_exec_stop(g_r.exec);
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
	uint64_t s, seed, t1, t2, h1, h2, late = 0, steals = 0;
	int fails = 0;

	for (s = base; s < base + count; s++) {
		seed = 0x9E3779B97F4A7C15ull * (s + 1);
		if (run_seed(seed, &t1, &h1) != 0) {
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
	if (fails == 0 && (late == 0 || steals == 0)) {
		printf("FAIL: the seeds never exercised a late join (%llu) or "
		       "a steal (%llu)\n",
		    (unsigned long long)late, (unsigned long long)steals);
		fails++;
	}
	if (fails) {
		printf("FAIL: %d seed(s)\n", fails);
		return 1;
	}
	printf("OK: xtc_par under DST -- %llu seeds x %d dispatches, every "
	       "item ran once, %llu late joins, %llu steals, every seed "
	       "replays\n",
	    (unsigned long long)count, ROUNDS, (unsigned long long)late,
	    (unsigned long long)steals);
	return 0;
}
