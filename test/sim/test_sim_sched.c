#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

/*
 * DST phase 3 driver: a multi-loop executor with cross-loop messaging
 * and work stealing, run under the deterministic scheduler.  Proves the
 * run completes to quiescence and replays identically from a seed.
 *
 * Each worker proc, spread across the loops, does some PRNG-seeded work
 * (recording an order trace) and a cross-loop ping to a peer; the run
 * is deterministic, so the trace + a final counter must be identical
 * across two runs with the same seed.
 *
 * Then BUSY, on one loop: a proc computes for a fixed virtual time per run
 * and yields, for ever, so its loop's run queue never drains, and another
 * sleeps.  Each sleep must end when the run it came due in ends, or, where
 * runs are shorter than the 1 ms after which a yield makes the loop poll,
 * within the 64 runs after which it polls anyway and the one already queued
 * ahead of what that poll wakes.  Planted bugs (xtc_dst_inject.h): 310
 * POLL_RUNS_ONLY, 311 POLL_AFTER_REQUEUE.
 *
 * Then SERVED, on one loop: 64 procs that each read a file, whose
 * completion is ready at the next poll, yield, and then compute for a fixed
 * virtual time, and no such long run ends in a yield.  A due timer must wait
 * for about one poll's worth of them (16), and a message and its reply for
 * hardly any.  Planted bug 313 POLL_UNYIELDED.
 */

#define N_LOOPS   4
#define N_WORKERS 16

static atomic_int g_done;
static atomic_long g_trace_hash;   /* order-sensitive fold of completion ids */

static void
worker(void *arg)
{
	long id = (long)(intptr_t)arg;
	/* Fold this worker's id into a running order-sensitive hash as it
	 * completes.  Because the schedule is deterministic, the ORDER in
	 * which workers reach here is a function of the seed -> the hash
	 * replays. */
	long h = atomic_load_explicit(&g_trace_hash, memory_order_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(id + 1));
	atomic_store_explicit(&g_trace_hash, h, memory_order_relaxed);
	/* A few cooperative yields so the scheduler interleaves us with
	 * peers (exercising the seeded interleaving + work stealing). */
	xtc_yield();
	xtc_yield();
	atomic_fetch_add_explicit(&g_done, 1, memory_order_relaxed);
}

/* Run once with `seed`; return the order-hash and set *out_done. */
static long
run_once(uint64_t seed, int *out_done, uint64_t *out_state_hash)
{
	xtc_exec_t *e = NULL;
	long w;
	atomic_store(&g_done, 0);
	atomic_store(&g_trace_hash, 0);

	if (xtc_exec_init(&e, N_LOOPS) != XTC_OK) { *out_done = -1; return -1; }
	for (w = 0; w < N_WORKERS; w++) {
		/* Spawn round-robin across loops; under sim the placement is
		 * itself seeded (XTC_SIM_RNG_PLACE), so spawn LOCATION also
		 * replays. */
		xtc_loop_t *l = xtc_exec_loop(e, (unsigned)(w % N_LOOPS));
		(void)xtc_proc_spawn(l, worker, (void *)(intptr_t)w, NULL, NULL);
	}
	(void)xtc_sim_exec_run(e, seed, 1000000);
	*out_done = atomic_load(&g_done);
	if (out_state_hash != NULL)
		*out_state_hash = xtc_sim_state_hash(e);
	(void)xtc_exec_fini(e);
	return atomic_load(&g_trace_hash);
}

#define BUSY_ROUNDS 8
#define MS (1000LL * 1000)
static struct {
	int64_t run_ns;
	int64_t late;      /* the worst of BUSY_ROUNDS */
	uint64_t seed;
	int done;
	long runs;
} g_b;

static void
busy_compute(void *arg)
{
	(void)arg;
	while (!g_b.done && g_b.runs < 100000) {
		xtc_sim_clock_advance(g_b.run_ns);
		g_b.runs++;
		xtc_yield();
	}
}

static void
busy_sleeper(void *arg)
{
	int64_t due, late, ns;
	int i;
	(void)arg;
	for (i = 0; i < BUSY_ROUNDS; i++) {
		g_b.seed = g_b.seed * 6364136223846793005ull + 1;
		ns = 1 + (int64_t)((g_b.seed >> 33) % (uint64_t)(30 * MS));
		due = xtc_clock_mono() + ns;
		(void)xtc_proc_sleep(ns);
		late = xtc_clock_mono() - due;
		if (late > g_b.late)
			g_b.late = late;
	}
	g_b.done = 1;
}

/* One BUSY run at run_ns a run.  0, or 1 after saying what failed. */
static int
busy_one(uint64_t seed, int64_t run_ns)
{
	int64_t bound = run_ns >= MS ? run_ns : 65 * run_ns, late[2];
	long runs[2];
	int i;

	for (i = 0; i < 2; i++) {
		xtc_exec_t *e = NULL;
		int rc;
		memset(&g_b, 0, sizeof g_b);
		g_b.run_ns = run_ns;
		g_b.seed = seed;
		if (xtc_exec_init(&e, 1) != XTC_OK)
			return 1;
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), busy_compute, NULL,
		    NULL, NULL);
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), busy_sleeper, NULL,
		    NULL, NULL);
		rc = xtc_sim_exec_run(e, seed, 2000000);
		(void)xtc_exec_fini(e);
		if (rc != XTC_OK || !g_b.done) {
			printf("FAIL: the BUSY run did not finish (rc=%d)\n", rc);
			return 1;
		}
		late[i] = g_b.late;
		runs[i] = g_b.runs;
	}
	if (late[0] > bound) {
		printf("FAIL: a compute fiber held a timer: %lld us a run, "
		    "%lld us late, bound %lld us\n", (long long)(run_ns / 1000),
		    (long long)(late[0] / 1000), (long long)(bound / 1000));
		return 1;
	}
	if (late[0] != late[1] || runs[0] != runs[1]) {
		printf("FAIL: the BUSY run did not replay\n");
		return 1;
	}
	return 0;
}

#define SERVED_CONNS 64
/* Requests that a timer may wait for (two polls' worth, and two), and a
 * message with its reply, which needs no poll. */
#define SERVED_WAIT  34
#define SERVED_MSG   8
static struct {
	int64_t run_ns;
	int64_t timer_late, msg_took;   /* the worst, the first left out */
	uint64_t seed;
	xtc_pid_t ping, pong;
	int fd, left;
	long runs;
} g_s;

static int64_t
served_rand(void)
{
	g_s.seed = g_s.seed * 6364136223846793005ull + 1;
	return 1 + (int64_t)((g_s.seed >> 33) % (uint64_t)(30 * MS));
}

static void
served_conn(void *arg)
{
	char c;
	(void)arg;
	while (g_s.left > 0 && g_s.runs < 100000) {
		if (xtc_aio_pread(g_s.fd, &c, 1, 0) != 1)
			return;
		/* A run that takes no time and yields, so that there are more
		 * runs than events: the poll after a long run waits for as
		 * many runs as the last poll returned events. */
		xtc_yield();
		xtc_sim_clock_advance(g_s.run_ns);
		g_s.runs++;
	}
}

static void
served_sleeper(void *arg)
{
	int64_t due, late, ns;
	int i;
	(void)arg;
	for (i = 0; i < BUSY_ROUNDS; i++) {
		ns = served_rand();
		due = xtc_clock_mono() + ns;
		(void)xtc_proc_sleep(ns);
		late = xtc_clock_mono() - due;
		if (i > 0 && late > g_s.timer_late)
			g_s.timer_late = late;
	}
	g_s.left--;
}

static void
served_pong(void *arg)
{
	void *m;
	size_t n;
	int i;
	(void)arg;
	for (i = 0; i < BUSY_ROUNDS; i++) {
		if (xtc_recv(&m, &n, -1) != XTC_OK)
			return;
		xtc_free(m);
		(void)xtc_send(g_s.ping, "x", 1);
	}
}

static void
served_ping(void *arg)
{
	void *m;
	size_t n;
	int64_t t0;
	int i;
	(void)arg;
	g_s.ping = xtc_self();
	for (i = 0; i < BUSY_ROUNDS; i++) {
		(void)xtc_proc_sleep(served_rand());
		t0 = xtc_clock_mono();
		(void)xtc_send(g_s.pong, "x", 1);
		if (xtc_recv(&m, &n, -1) != XTC_OK)
			return;
		xtc_free(m);
		if (i > 0 && xtc_clock_mono() - t0 > g_s.msg_took)
			g_s.msg_took = xtc_clock_mono() - t0;
	}
	g_s.left--;
}

/* One SERVED run at run_ns a request.  0, or 1 after saying what failed. */
static int
served_one(uint64_t seed, int64_t run_ns, int fd)
{
	int64_t late[2], took[2];
	long runs[2];
	int i, k;

	for (i = 0; i < 2; i++) {
		xtc_exec_t *e = NULL;
		xtc_loop_t *l;
		int rc;
		memset(&g_s, 0, sizeof g_s);
		g_s.run_ns = run_ns;
		g_s.seed = seed;
		g_s.fd = fd;
		g_s.left = 2;
		if (xtc_exec_init(&e, 1) != XTC_OK)
			return 1;
		l = xtc_exec_loop(e, 0);
		for (k = 0; k < SERVED_CONNS; k++)
			(void)xtc_proc_spawn(l, served_conn, NULL, NULL, NULL);
		(void)xtc_proc_spawn(l, served_sleeper, NULL, NULL, NULL);
		(void)xtc_proc_spawn(l, served_pong, NULL, NULL, &g_s.pong);
		(void)xtc_proc_spawn(l, served_ping, NULL, NULL, NULL);
		/* A latency of 1 ns, no faults: a read completes in a poll and
		 * not at submit. */
		xtc_sim_io_faults_enable(1, 1, 0);
		rc = xtc_sim_exec_run(e, seed, 2000000);
		xtc_sim_io_faults_disable();
		(void)xtc_exec_fini(e);
		if (rc != XTC_OK || g_s.left != 0) {
			printf("FAIL: the SERVED run did not finish (rc=%d)\n",
			    rc);
			return 1;
		}
		late[i] = g_s.timer_late;
		took[i] = g_s.msg_took;
		runs[i] = g_s.runs;
	}
	if (late[0] > SERVED_WAIT * run_ns || took[0] > SERVED_MSG * run_ns) {
		printf("FAIL: a busy loop held a %s: %lld us a request, timer "
		    "%lld us late, message and reply %lld us\n",
		    late[0] > SERVED_WAIT * run_ns ? "timer" : "message",
		    (long long)(run_ns / 1000), (long long)(late[0] / 1000),
		    (long long)(took[0] / 1000));
		return 1;
	}
	if (late[0] != late[1] || took[0] != took[1] || runs[0] != runs[1]) {
		printf("FAIL: the SERVED run did not replay\n");
		return 1;
	}
	return 0;
}

int
main(void)
{
	int d1 = 0, d2 = 0, d3 = 0;
	long h1, h2, h3;
	uint64_t s1 = 0, s2 = 0, s3 = 0;

	/* Same seed -> identical completion count AND order hash (replay). */
	h1 = run_once(0xC0FFEE, &d1, &s1);
	h2 = run_once(0xC0FFEE, &d2, &s2);
	/* Different seed -> same completion count, (almost surely) different order. */
	h3 = run_once(0xBEEF, &d3, &s3);

	printf("run1: done=%d hash=%ld state=%016llx\n", d1, h1,
	    (unsigned long long)s1);
	printf("run2: done=%d hash=%ld state=%016llx\n", d2, h2,
	    (unsigned long long)s2);
	printf("run3: done=%d hash=%ld state=%016llx (different seed)\n", d3, h3,
	    (unsigned long long)s3);

	if (d1 != N_WORKERS || d2 != N_WORKERS || d3 != N_WORKERS) {
		printf("FAIL: not all workers completed (expected %d)\n", N_WORKERS);
		return 1;
	}
	if (h1 != h2) {
		printf("FAIL: same seed did not replay (hash %ld != %ld)\n", h1, h2);
		return 1;
	}
	if (s1 != s2) {
		printf("FAIL: state hash did not replay (%016llx != %016llx)\n",
		    (unsigned long long)s1, (unsigned long long)s2);
		return 1;
	}
	if (h1 == h3) {
		/* Not strictly a failure (seeds could collide), but with these
		 * seeds and 16 workers it would be astronomically unlikely. */
		printf("WARN: different seeds produced the same order hash\n");
	}
	printf("OK: multi-loop deterministic run replays from seed "
	       "(done=%d, hash=%ld, state=%016llx); different seed reorders\n",
	       d1, h1, (unsigned long long)s1);
	{
		static const int64_t us[] = { 20, 150, 900, 1000, 3000, 10000 };
		size_t i;
		for (i = 0; i < sizeof us / sizeof us[0]; i++)
			if (busy_one(0xC0FFEE + i, us[i] * 1000) != 0)
				return 1;
	}
	printf("OK: a compute fiber holds no timer past its own run\n");
	{
		static const int64_t us[] = { 50, 100, 400, 1000, 2000 };
		FILE *f = tmpfile();
		size_t i;
		if (f == NULL || fputc('x', f) == EOF || fflush(f) != 0) {
			printf("FAIL: no temporary file\n");
			return 1;
		}
		for (i = 0; i < sizeof us / sizeof us[0]; i++)
			if (served_one(0xC0FFEE + i, us[i] * 1000,
			    fileno(f)) != 0)
				return 1;
		(void)fclose(f);
	}
	printf("OK: a busy loop holds no timer or message for every proc\n");
	return 0;
}
