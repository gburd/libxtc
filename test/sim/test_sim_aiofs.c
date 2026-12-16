/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_aiofs.c
 *	DST of the xtc_aio namespace ops (open, stat, rename, unlink,
 *	directory read) on the sim backend, with the seeded I/O fault model
 *	(EIO, completion latency), killed fibers and the namespace crash
 *	model (xtc_sim_io_ns_enable / xtc_sim_io_ns_crash).
 *
 *	One run, for a seed: N_WRITERS writer procs across N_LOOPS loops
 *	each store checkpoints of their own in one shared directory, the way
 *	a KV store does: create "w<i>.tmp" (EXCL), write the sequence
 *	number, fsync it, rename it to "w<i>.<seq>", fsync the directory
 *	(xtc_aio_fsync of its fd for even writers, xtc_aio_sync_dir of its
 *	path for odd ones),
 *	and only then call the checkpoint acknowledged and unlink the one
 *	before.  Every namespace op may fail with a seeded EIO; a writer
 *	then cleans up and retries.  A killer kills writers at random
 *	points, and a reader lists and stats the directory meanwhile.
 *
 *	Odd seed indexes also arm xtc_sim_io_ns_eio_applied_enable: a
 *	third of the failed namespace ops take effect and then report EIO,
 *	so the writer must treat EIO as an unknown outcome.  Every run arms
 *	the write-back model too, so the crash truncates each checkpoint to
 *	what its fsync covered; an fsync that failed with a seeded EIO
 *	covered nothing.
 *
 *	Invariants (each a FAIL line naming the seed):
 *	  NOEFFECT  (EIO-before-effect seeds only; a check of the sim's own
 *	            fault model) an op that failed changed nothing: after a
 *	            failed rename the temporary file is still there and the
 *	            target is not; after a failed create there is no
 *	            temporary.
 *	  NOLEAK    the process has as many open fds after the run as
 *	            before it: a writer closes what it opened, and an open a
 *	            kill interrupted is closed by xtc_aio_open_fd itself.
 *	  DURABLE   after the crash (xtc_sim_io_ns_crash), each writer's
 *	            newest checkpoint is at least its last acknowledged one,
 *	            and every checkpoint file holds its own sequence number,
 *	            on every seed, whichever way EIO fell.
 *	  RENAMED   a rename that reported success left its target in place
 *	            and its source gone (checked at once: a later checkpoint
 *	            would otherwise hide a lost one from DURABLE).
 *	  APPLIED   over 8 or more applied-EIO seeds, at least one failed
 *	            op did take effect (the mode is exercised).
 *	  WATCH     a watcher parked in xtc_fs_watch_wait (the poll the sim
 *	            uses on every platform) wakes for the writers' changes
 *	            and is woken at least once.
 *	  REPLAY    the same seed gives the same fingerprint (the order of
 *	            the ops' results, the watcher's wakes, and the names
 *	            left after the crash).
 *	  WATCHGEN  a second run per seed rewrites one file in place, the
 *	            same size each time, with its modification time pinned
 *	            (what a kernel with coarse timestamps gives two writes
 *	            within one tick): the watcher must still wake for every
 *	            write, because under the simulator the watch hashes the
 *	            file's change generation, not real time.
 *
 *	usage: test_sim_aiofs [base [count]]
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_exec.h"
#include "xtc_fs.h"
#include "xtc_proc.h"
#include "xtc_sim.h"
#include "sim_int.h"

#define N_LOOPS   3
#define N_WRITERS 4
#define N_CKPT    12     /* checkpoints each writer tries to store */
#define N_KILLS   6
#define MAX_STEPS 4000000L
#define KILL_REASON 55

struct writer {
	xtc_pid_t pid;
	uint32_t acked;          /* last acknowledged checkpoint (0: none) */
};

static char g_dir[512];
static int g_dirfd = -1;
static struct writer g_w[N_WRITERS];
static uint64_t g_fp;        /* fingerprint (replay) */
static int g_noeffect;       /* NOEFFECT violations */
static char g_why[700];
static int g_done;
static int g_wakes;          /* the watcher's change wakes */
static int g_applied_mode;   /* this run arms the applied-EIO outcome */
static int g_applied_seen;   /* failed ops seen to have taken effect */
static int g_renamed_bad;    /* RENAMED violations */

static void
fold(uint64_t v)
{
	g_fp = (g_fp ^ (v + 0x9E3779B97F4A7C15ull)) * 0x100000001B3ull;
}

static int
exists(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}

/* A failed op changed the file system: a NOEFFECT violation, or with
 * the applied-EIO outcome armed, the outcome the writer must survive. */
static void
noeffect(const char *what, const char *path)
{
	if (g_applied_mode) {
		g_applied_seen++;
		return;
	}
	if (g_noeffect++ == 0)
		(void)snprintf(g_why, sizeof g_why, "%s: %s", what, path);
}

/* One checkpoint: 0 when acknowledged, -1 when an op failed (the
 * writer cleans up and tries the same sequence number again). */
static int
store_one(struct writer *w, int id, uint32_t seq)
{
	char tmp[600], fin[600], old[600];
	size_t n = 0;
	int fd, rc, had_tmp, had_fin, had_old;

	(void)snprintf(tmp, sizeof tmp, "%s/w%d.tmp", g_dir, id);
	(void)snprintf(fin, sizeof fin, "%s/w%d.%u", g_dir, id, seq);
	(void)snprintf(old, sizeof old, "%s/w%d.%u", g_dir, id, w->acked);
	/* What was there before each op, so a failed op that changed it is
	 * told from a leftover of an earlier failed attempt. */
	had_tmp = exists(tmp);
	rc = xtc_aio_open_fd(tmp, XTC_FS_WRITE | XTC_FS_CREATE | XTC_FS_EXCL,
	    &fd);
	fd = rc == XTC_OK ? fd : rc;
	fold((uint64_t)(fd < 0 ? fd : 0));
	if (fd == XTC_E_SYS(EIO) && !had_tmp && exists(tmp))
		noeffect("a failed create left the file", tmp);
	if (fd == XTC_E_SYS(EEXIST)) {
		/* Left by a write that failed after the create: drop it. */
		(void)xtc_aio_unlink(tmp);
		return -1;
	}
	if (fd < 0)
		return -1;
	/* A kill between here and the close must not leak the fd: the
	 * proc's recovery registry closes it on that unwind. */
	(void)xtc_proc_recovery_track_fd(fd);
	rc = xtc_aio_pwrite(fd, &seq, sizeof seq, 0, &n) == XTC_OK &&
	    n == sizeof seq && xtc_aio_fsync(fd) == 0 ? 0 : -1;
	(void)xtc_proc_recovery_untrack_fd(fd);
	(void)xtc_fs_close(fd);
	if (rc != 0) {
		(void)xtc_aio_unlink(tmp);
		return -1;
	}
	had_fin = exists(fin);
	rc = xtc_aio_rename(tmp, fin);
	fold((uint64_t)rc);
	if (rc == XTC_E_SYS(EIO) && (!exists(tmp) || (!had_fin && exists(fin))))
		noeffect("a failed rename moved the file", tmp);
	if (rc != 0) {
		(void)xtc_aio_unlink(tmp);
		return -1;
	}
	if (!exists(fin) || exists(tmp)) {
		if (g_renamed_bad++ == 0)
			(void)snprintf(g_why, sizeof g_why, "%s", fin);
		return -1;
	}
	/* Even writers fsync the directory's fd, odd ones name its path. */
	if ((id % 2 == 0 ? xtc_aio_fsync(g_dirfd) :
	    xtc_aio_sync_dir(g_dir)) != 0)
		return -1;   /* not acknowledged; the next try reuses seq */
	if (w->acked != 0) {
		had_old = exists(old);
		rc = xtc_aio_unlink(old);
		fold((uint64_t)rc);
		if (rc == XTC_E_SYS(EIO) && had_old && !exists(old))
			noeffect("a failed unlink removed the file", old);
	}
	w->acked = seq;
	return 0;
}

static void
writer(void *arg)
{
	int id = (int)(intptr_t)arg;
	struct writer *w = &g_w[id];
	uint32_t seq;
	int tries;

	for (seq = w->acked + 1; seq <= N_CKPT; seq++)
		for (tries = 0; tries < 8 && store_one(w, id, seq) != 0;
		    tries++)
			(void)xtc_proc_sleep(5000);
	g_done++;
}

/* Lists and stats the directory while the writers run. */
static void
reader(void *arg)
{
	char *names = NULL, path[600];
	const char *nm;
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int i, n, k;

	(void)arg;
	for (k = 0; k < 20; k++) {
		if (xtc_aio_dir_read(g_dir, &names, &n) == XTC_OK) {
			fold((uint64_t)n);
			for (i = 0, nm = names; i < n; i++, nm += strlen(nm) + 1) {
				(void)snprintf(path, sizeof path, "%s/%s", g_dir,
				    nm);
				fold((uint64_t)xtc_aio_stat(path,
				    XTC_FS_NOFOLLOW, &st));
			}
			xtc_free(names);
		}
		(void)xtc_proc_sleep(40 * 1000);
	}
}

/* Waits for changes in the directory for a bounded number of waits
 * (a killed writer never says it is done). */
static void
watcher(void *arg)
{
	xtc_fs_watch_t *w = NULL;
	int rc, k;

	(void)arg;
	if (xtc_fs_watch_open(g_dir, &w) != XTC_OK)
		return;
	for (k = 0; k < 40 && g_done < N_WRITERS; k++) {
		rc = xtc_fs_watch_wait(w, 500 * 1000);
		if (rc == XTC_OK)
			g_wakes++;
		fold((uint64_t)rc);
	}
	xtc_fs_watch_close(w);
}

static void
killer(void *arg)
{
	int k, i;

	(void)arg;
	for (k = 0; k < N_KILLS; k++) {
		(void)xtc_proc_sleep(20 * 1000 + (int64_t)__xtc_sim_rng_range(
		    XTC_SIM_RNG_APP, 300 * 1000));
		i = (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, N_WRITERS);
		if (xtc_exit_pid(g_w[i].pid, KILL_REASON) == XTC_OK)
			fold((uint64_t)i);
	}
}

/* After the crash: every writer's newest checkpoint is >= its last
 * acknowledged one, and each checkpoint holds its own number. */
static int
check_durable(uint64_t seed)
{
	char path[600];
	uint32_t newest[N_WRITERS], seq, v;
	const char *td = g_dir;
	char *names = NULL;
	const char *nm;
	int i, n, id, fd, bad = 0;

	memset(newest, 0, sizeof newest);
	if (xtc_aio_dir_read(td, &names, &n) != XTC_OK)
		return 1;
	for (i = 0, nm = names; i < n; i++, nm += strlen(nm) + 1) {
		fold((uint64_t)strlen(nm) * 131 + (uint64_t)(unsigned char)nm[1]);
		if (sscanf(nm, "w%d.%u", &id, &seq) != 2 || id < 0 ||
		    id >= N_WRITERS)
			continue;
		(void)snprintf(path, sizeof path, "%s/%s", g_dir, nm);
		v = 0;
		if ((fd = open(path, O_RDONLY)) >= 0) {
			if (read(fd, &v, sizeof v) != (ssize_t)sizeof v)
				v = 0;
			(void)close(fd);
		}
		if (v != seq) {
			printf("  seed 0x%016llx: FAIL DURABLE: %s holds %u\n",
			    (unsigned long long)seed, nm, v);
			bad = 1;
		}
		if (seq > newest[id])
			newest[id] = seq;
	}
	xtc_free(names);
	for (id = 0; id < N_WRITERS; id++)
		if (newest[id] < g_w[id].acked) {
			printf("  seed 0x%016llx: FAIL DURABLE: writer %d acked "
			    "%u, newest after the crash %u\n",
			    (unsigned long long)seed, id, g_w[id].acked,
			    newest[id]);
			bad = 1;
		}
	return bad;
}

/* Remove what a run left in g_dir, then g_dir. */
static void
clean_dir(void)
{
	char *names = NULL, path[600];
	const char *nm;
	int i, n;

	if (xtc_aio_dir_read(g_dir, &names, &n) == XTC_OK) {
		for (i = 0, nm = names; i < n; i++, nm += strlen(nm) + 1) {
			(void)snprintf(path, sizeof path, "%s/%s", g_dir, nm);
			(void)unlink(path);
		}
		xtc_free(names);
	}
	(void)rmdir(g_dir);
}

/* The number of open descriptors below 1024. */
static int
open_fds(void)
{
	int k, n = 0;
	for (k = 0; k < 1024; k++)
		if (fcntl(k, F_GETFD) != -1)
			n++;
	return n;
}

/* WATCHGEN: GEN_WRITES same-size rewrites of one file, each with its
 * mtime pinned, one per GEN_STEP virtual ns; the watcher waits for each. */
#define GEN_WRITES 8
#define GEN_STEP (250LL * 1000 * 1000)  /* > the 100 ms poll */
static int g_gen_fd = -1, g_gen_wakes, g_gen_done;

static void
gen_writer(void *arg)
{
	struct timespec pin[2] = { { 1000, 0 }, { 1000, 0 } };
	uint32_t v;
	size_t n = 0;
	int i;

	(void)arg;
	for (i = 0; i < GEN_WRITES; i++) {
		(void)xtc_proc_sleep(GEN_STEP);
		v = (uint32_t)i;
		(void)xtc_aio_pwrite(g_gen_fd, &v, sizeof v, 0, &n);
		(void)futimens(g_gen_fd, pin);
	}
	g_gen_done = 1;
}

static void
gen_watcher(void *arg)
{
	xtc_fs_watch_t *w = NULL;
	(void)arg;
	if (xtc_fs_watch_open(g_dir, &w) != XTC_OK)
		return;
	while (!g_gen_done || g_gen_wakes < GEN_WRITES)
		if (xtc_fs_watch_wait(w, 4 * GEN_STEP) == XTC_OK)
			g_gen_wakes++;
		else if (g_gen_done)
			break;
	xtc_fs_watch_close(w);
}

static int
run_gen(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	char path[600];
	uint32_t z = 0;
	int rc;

	(void)snprintf(path, sizeof path, "%s/gen", g_dir);
	if ((g_gen_fd = open(path, O_CREAT | O_RDWR, 0644)) < 0 ||
	    write(g_gen_fd, &z, sizeof z) != (ssize_t)sizeof z)
		return 1;
	g_gen_wakes = g_gen_done = 0;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	        .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e) != XTC_OK)
		return 1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), gen_writer, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), gen_watcher, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, MAX_STEPS);
	xtc_exec_destroy(e);
	(void)close(g_gen_fd);
	(void)unlink(path);
	fold((uint64_t)g_gen_wakes);
	if (rc != XTC_OK || g_gen_wakes != GEN_WRITES) {
		printf("  seed 0x%016llx: FAIL WATCHGEN: %d wakes for %d "
		    "same-size writes in one timestamp tick (rc=%d)\n",
		    (unsigned long long)seed, g_gen_wakes, GEN_WRITES, rc);
		return 1;
	}
	return 0;
}

static int
run_one(uint64_t seed, uint64_t *out_fp)
{
	xtc_exec_t *e = NULL;
	const char *td = getenv("TMPDIR");
	int i, rc, leaked, bad = 0, crc, fds_before;

	memset(g_w, 0, sizeof g_w);
	g_fp = 0;
	g_noeffect = 0;
	g_renamed_bad = 0;
	g_why[0] = '\0';
	g_done = 0;
	g_wakes = 0;
	(void)snprintf(g_dir, sizeof g_dir, "%s/sim_aiofs_XXXXXX",
	    td != NULL && td[0] != '\0' ? td : "/tmp");
	if (mkdtemp(g_dir) == NULL)
		return 1;
	if ((g_dirfd = open(g_dir, O_RDONLY | O_DIRECTORY)) < 0)
		return 1;
	fds_before = open_fds();
	if (xtc_exec_create(&(xtc_exec_opts_t){
	        .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) !=
	    XTC_OK)
		return 1;
	xtc_sim_io_wb_enable(1);
	xtc_sim_io_ns_enable(1);
	xtc_sim_io_faults_enable(20 * 1000LL, 200 * 1000LL, 60);
	if (g_applied_mode)
		xtc_sim_io_ns_eio_applied_enable(333);
	for (i = 0; i < N_WRITERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, i % N_LOOPS), writer,
		    (void *)(intptr_t)i, NULL, &g_w[i].pid);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), killer, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), watcher, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, MAX_STEPS);
	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);

	if (rc != XTC_OK) {
		printf("  seed 0x%016llx: FAIL run rc=%d (done %d)\n",
		    (unsigned long long)seed, rc, g_done);
		bad = 1;
	}
	if (g_wakes == 0) {
		printf("  seed 0x%016llx: FAIL WATCH: the watcher never woke\n",
		    (unsigned long long)seed);
		bad = 1;
	}
	if (g_noeffect != 0) {
		printf("  seed 0x%016llx: FAIL NOEFFECT: a failed namespace op "
		    "changed the file system (%d; first: %s)\n",
		    (unsigned long long)seed, g_noeffect, g_why);
		bad = 1;
	}
	if (g_renamed_bad != 0) {
		printf("  seed 0x%016llx: FAIL RENAMED: a rename reported done "
		    "but its target is missing (%d; first: %s)\n",
		    (unsigned long long)seed, g_renamed_bad, g_why);
		bad = 1;
	}
	leaked = open_fds() - fds_before;
	if (leaked > 0) {
		printf("  seed 0x%016llx: FAIL NOLEAK: killed opens leaked fds "
		    "(%d)\n", (unsigned long long)seed, leaked);
		bad = 1;
	}
	crc = xtc_sim_io_ns_crash();
	if (crc != XTC_OK) {
		printf("  seed 0x%016llx: FAIL crash model rc=%d\n",
		    (unsigned long long)seed, crc);
		bad = 1;
	}
	xtc_sim_io_ns_enable(0);
	xtc_sim_io_wb_enable(0);
	if (check_durable(seed) != 0)
		bad = 1;
	if (run_gen(seed) != 0)
		bad = 1;
	(void)close(g_dirfd);
	g_dirfd = -1;
	clean_dir();
	*out_fp = g_fp;
	return bad;
}

int
main(int argc, char **argv)
{
	uint64_t base = 1, seed, fp1, fp2;
	int n = 24, i, fails = 0;

	if (argc > 1)
		base = strtoull(argv[1], NULL, 0);
	if (argc > 2)
		n = atoi(argv[2]);
	printf("== namespace-AIO DST: %d seeds from base %llu ==\n", n,
	    (unsigned long long)base);
	for (i = 0; i < n; i++) {
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)i + 1);
		g_applied_mode = (base + (uint64_t)i) % 2 == 1;
		if (run_one(seed, &fp1) != 0) {
			fails++;
			continue;
		}
		if (run_one(seed, &fp2) != 0 || fp1 != fp2) {
			printf("  seed 0x%016llx: FAIL REPLAY (%016llx vs "
			    "%016llx)\n", (unsigned long long)seed,
			    (unsigned long long)fp1, (unsigned long long)fp2);
			fails++;
		}
	}
	/* A short run may see none by chance: judged only over 8 or more
	 * applied-EIO seeds (24 seeds gave 6 outcomes). */
	if (n >= 16 && g_applied_seen == 0) {
		printf("  FAIL APPLIED: no failed namespace op took effect over "
		    "the applied-EIO seeds\n");
		fails++;
	}
	if (fails == 0) {
		printf("OK: namespace-AIO DST -- %d seeds: a failed op changes "
		    "nothing or (applied-EIO seeds) is survived, killed opens "
		    "leak no fd, acked checkpoints survive a crash that keeps "
		    "only fsynced data, the watch wakes, replay identical\n",
		    n);
		return 0;
	}
	printf("FAIL: %d/%d namespace-AIO seeds failed\n", fails, n);
	return 1;
}
