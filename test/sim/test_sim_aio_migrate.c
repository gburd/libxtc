/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_aio_migrate.c
 *	DST proof that a MIGRATABLE fiber's async-file completion is always
 *	reaped and the fiber always resumed, even when the fiber is
 *	work-stolen to a different loop between submitting the op and its
 *	completion arriving.
 *
 *	This is the deterministic model of the consumer's lost-wake hang
 *	(2026-09): a fiber homed on one loop submits an fdatasync while
 *	running (possibly transiently) on another loop, so the completion
 *	lands on the RUNNING loop's ring -- and that loop must reap it even
 *	though the fiber is not homed there and may have migrated away
 *	again.  Real io_uring ties the completion to the submitting ring;
 *	the sim io backend models that faithfully (io->sim event store,
 *	drained by that io's own poll), and the SAME __xtc_loop_step_once /
 *	__xtc_loop_step scheduling decision that runs in production runs here
 *	under one deterministic thread.
 *
 *	The invariant is strong and simple: every worker completes every
 *	commit and the run terminates within budget.  A lost completion is a
 *	HANG, which the bounded xtc_sim_exec_run turns into a deterministic
 *	failure (done < N_WORKERS) with a replayable seed -- the
 *	bug-detection-latency yardstick.  The pinned (migratable=0) control
 *	must also pass, so a migratable-only failure localizes the defect to
 *	the migration path rather than to aio.
 *
 *	KILL ARM (the reaper's use of a dead frame, 2.1.2).  A killer
 *	xtc_exit_pid()s random workers while their fdatasync is in flight,
 *	with the io.aio.wake_after_done buggify on: the sim reaper then
 *	publishes done and sends the wake a few microseconds LATER, which is
 *	a native reaper preempted between its two stores.  The kill's wake
 *	lets the fiber see done, leave aio_do and die, so a reaper that
 *	reads a->tag after the done store reads a dead frame.  The sim io
 *	backend is told when each wait ends (__xtc_io_sim_aio_release) and
 *	reports such a read ("aio reaper read a released xtc_aio_t"), which
 *	fails the run.  Planted bug 29 (AIO_TAG_AFTER_DONE) restores the old
 *	order and must be caught here.  Every worker must end: done, or a
 *	DOWN with the kill reason.
 *
 *	Usage: test_sim_aio_migrate [base count]   (kill arm seeds only; no
 *	args runs every arm with the built-in seeds).
 *
 *	Sim tests are plain main()/return-0-or-1, not munit (they link the
 *	sim library, which does not pull in the munit runner).
 */

#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_aio.h"
#include "xtc_inject.h"
#include "sim_int.h"

#define N_LOOPS    8
#define N_WORKERS  24     /* > N_LOOPS, all spawned on loop 0 => heavy steal */
#define N_COMMITS  16     /* write+fdatasync pairs per worker */

static int g_done;
static long g_commits;
static int          g_fd;

#define KILL_REASON 77
static xtc_pid_t g_wpid[N_WORKERS];
static int g_kills, g_downs, g_bad_downs;

static void
commit_worker(void *arg)
{
	int i;
	int64_t off_base = (int64_t)(intptr_t)arg * 512 * (N_COMMITS + 1);
	char buf[512];
	size_t n = 0;

	memset(buf, 'c', sizeof buf);
	for (i = 0; i < N_COMMITS; i++) {
		if (xtc_aio_pwrite(g_fd, buf, sizeof buf,
		    off_base + (int64_t)i * 512, &n) != XTC_OK)
			return;
		if (xtc_aio_fdatasync(g_fd) != XTC_OK)
			return;
		xtc_atomic_fetch_add_long(&g_commits, 1, xtc_mo_relaxed);
		/* A park point between commits so the stealer can migrate the
		 * fiber -- successive commits then tend to run, and complete,
		 * on different loops. */
		(void)xtc_proc_sleep(1000);
	}
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_relaxed);
}

static void
inj_nop(const char *name, void *user)
{
	(void)name;
	(void)user;
}

/* Monitors every worker, kills a seeded subset while their commits are
 * in flight, then collects one DOWN per worker. */
static void
killer(void *arg)
{
	uint64_t ref;
	int i, k, n_mon = 0;
	(void)arg;
	for (i = 0; i < N_WORKERS; i++)
		if (xtc_monitor(g_wpid[i], &ref) == XTC_OK)
			n_mon++;
	for (k = 0; k < N_WORKERS / 2; k++) {
		i = (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, N_WORKERS);
		(void)xtc_proc_sleep(10 * 1000 +
		    (int64_t)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 400 * 1000));
		if (xtc_exit_pid(g_wpid[i], KILL_REASON) == XTC_OK)
			g_kills++;
	}
	while (g_downs < n_mon) {
		void *m = NULL;
		size_t n = 0;
		int reason = 0;
		if (xtc_recv(&m, &n, -1) != XTC_OK)
			break;
		if (xtc_down_decode(m, n, NULL, &reason) == XTC_OK) {
			g_downs++;
			if (reason != 0 && reason != KILL_REASON)
				g_bad_downs++;
		}
		xtc_free(m);
	}
}

/* Kill arm: returns 0 if every worker ended (done or killed), the run
 * quiesced and no reaper touched a dead frame. */
static int
run_kill(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	xtc_proc_opts_t o;
	char path[512];
	const char *td = getenv("TMPDIR");
	int i, rc, done;

	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_commits, 0, xtc_mo_seq_cst);
	g_kills = g_downs = g_bad_downs = 0;
	(void)snprintf(path, sizeof path, "%s/sim_aio_kill_XXXXXX",
	    td != NULL && *td != '\0' ? td : "/tmp");
	g_fd = mkstemp(path);
	if (g_fd < 0)
		return -1;
	(void)unlink(path);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) {
		close(g_fd);
		return -1;
	}
	xtc_exec_set_eager_rebalance(e, 1);
	xtc_sim_io_faults_enable(50 * 1000LL, 500 * 1000LL, 0);
	xtc_sim_buggify_enable(1000);
	(void)xtc_inject_attach("sim.aio.wake_after_done", inj_nop, NULL);

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.migratable = 1;
	for (i = 0; i < N_WORKERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), commit_worker,
		    (void *)(intptr_t)i, &o, &g_wpid[i]);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), killer, NULL, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 200000000);
	done = xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst);

	(void)xtc_inject_detach("sim.aio.wake_after_done");
	xtc_sim_buggify_disable();
	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);
	close(g_fd);
	if (rc != XTC_OK || g_downs != N_WORKERS || g_bad_downs != 0) {
		printf("  seed 0x%016llx: FAIL kill arm (rc=%d done=%d "
		       "downs=%d/%d bad=%d kills=%d)\n",
		    (unsigned long long)seed, rc, done, g_downs, N_WORKERS,
		    g_bad_downs, g_kills);
		return 1;
	}
	return 0;
}

static int
run_once(uint64_t seed, int migratable, long *out_commits, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_proc_opts_t o;
	char path[] = "/tmp/sim_aio_migrate_XXXXXX";
	int i, done;

	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_commits, 0, xtc_mo_seq_cst);

	g_fd = mkstemp(path);
	if (g_fd < 0)
		return -1;
	(void)unlink(path);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) { close(g_fd); return -1; }
	xtc_exec_set_eager_rebalance(e, 1);
	xtc_sim_io_faults_enable(50 * 1000LL, 500 * 1000LL, 0);

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.migratable = migratable;
	for (i = 0; i < N_WORKERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), commit_worker,
		    (void *)(intptr_t)i, &o, NULL);

	(void)xtc_sim_exec_run(e, seed, 200000000);

	done = xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst);
	if (out_commits)
		*out_commits = xtc_atomic_load_long(&g_commits, xtc_mo_seq_cst);
	if (out_state)   *out_state = xtc_sim_state_hash(e);

	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);
	close(g_fd);
	return done;
}

int
main(int argc, char **argv)
{
	uint64_t seed, h1 = 0, h2 = 0;
	int fails = 0;

	/* Kill arm, first: also the planted-bug-29 catcher, so a seed walk
	 * ("base count") runs only this arm. */
	if (argc >= 3) {
		uint64_t base = strtoull(argv[1], NULL, 0);
		uint64_t cnt = strtoull(argv[2], NULL, 0);
		for (seed = base; seed < base + cnt; seed++)
			fails += run_kill(seed) != 0;
		printf("%s: kill arm, %llu seed(s) from %llu\n",
		    fails ? "FAIL" : "OK", (unsigned long long)cnt,
		    (unsigned long long)base);
		return fails ? 1 : 0;
	}
	for (seed = 1; seed <= 16; seed++)
		fails += run_kill(seed) != 0;

	/* Migratable arm: every worker must finish, every commit reaped. */
	for (seed = 1; seed <= 24; seed++) {
		long commits = 0;
		int done = run_once(seed, 1, &commits, NULL);
		if (done != N_WORKERS ||
		    commits != (long)N_WORKERS * (long)N_COMMITS) {
			printf("  seed 0x%016llx: FAIL migratable "
			    "(done=%d/%d commits=%ld/%d)\n",
			    (unsigned long long)seed, done, N_WORKERS,
			    commits, N_WORKERS * N_COMMITS);
			fails++;
		}
	}

	/* Pinned control: must also pass. */
	for (seed = 1; seed <= 8; seed++) {
		int done = run_once(seed, 0, NULL, NULL);
		if (done != N_WORKERS) {
			printf("  seed 0x%016llx: FAIL pinned (done=%d/%d)\n",
			    (unsigned long long)seed, done, N_WORKERS);
			fails++;
		}
	}

	/* Replay: same seed, byte-identical state hash. */
	if (run_once(7, 1, NULL, &h1) != N_WORKERS ||
	    run_once(7, 1, NULL, &h2) != N_WORKERS || h1 != h2) {
		printf("  replay FAIL (h1=0x%016llx h2=0x%016llx)\n",
		    (unsigned long long)h1, (unsigned long long)h2);
		fails++;
	}

	if (fails == 0) {
		printf(
		    "OK: migratable-fiber AIO completion DST -- 24 seeds, "
		    "%d workers x %d commits each, all reaped and resumed even "
		    "when work-stolen across loops mid-flight; pinned control "
		    "and replay clean; kill arm (16 seeds, late wakes) clean\n",
		    N_WORKERS, N_COMMITS);
		return 0;
	}
	printf("FAIL: %d migratable-AIO case(s) failed\n", fails);
	return 1;
}
