/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m4/test_uring_batch.c -- deferred io_uring submission.
 *
 * Producers (xtc_io_reg_fd / _mod_fd / _del_fd, xtc_io_aio_submit) leave
 * their SQEs queued; the loop's poll submits them in the enter that
 * waits, and the loop starts queued file AIO early when the device would
 * otherwise idle (see src/io/io_uring.c __submit_wait).
 * The counts come from __xtc_io_uring_enter_stats: io_uring_enter calls
 * that carried SQEs ("submits") and calls that only waited ("waits").
 *
 *   /aio_burst      N fibers on one loop, one write each: ~N/8 submitting
 *                   enters, not N (1.59: one per write); the first write
 *                   goes in at once (nothing else in flight)
 *   /fd_burst       N fibers each park on a ready pipe: their N POLL_ADDs
 *                   go in ~N/8 enters, not N
 *   /zero_poll      a zero-timeout poll with nothing queued does not enter
 *                   (1.59: every one waited in the kernel)
 *   /spin_on_peer   a fiber that spins on xtc_yield until a peer's write
 *                   completes must not wait on an unsubmitted SQE
 *   /sq_full_burst  more registrations than the SQ holds (256) with no
 *                   poll between: the full SQ is submitted, every fd is
 *                   reported; then 600 fibers write + read back a page
 *
 * On a DEFER_TASKRUN ring (Linux 6.1+, a running loop) the counts are
 * taken on that ring: the owner thread submits and waits in one enter.
 * Other backends have no ring: the counts are skipped, the functional
 * parts (every op completes, every byte round-trips) still run.
 */

#define _GNU_SOURCE

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "io_pipe_compat.h"
#include "munit.h"
#include "xtc_int.h"
#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_fs.h"
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "loop_int.h"     /* loop->io */

int __xtc_io_uring_enter_stats(xtc_io_t *, unsigned long *, unsigned long *,
    unsigned *);
int __xtc_io_uring_info(xtc_io_t *, unsigned *, unsigned *, unsigned *);

#define PAGE  4096
#define SETUP_DEFER_TASKRUN  (1u << 13)

static int
kernel_at_least(int maj, int min)
{
	struct utsname u;
	int a = 0, b = 0;

	if (uname(&u) != 0 || sscanf(u.release, "%d.%d", &a, &b) != 2)
		return 0;
	return a > maj || (a == maj && b >= min);
}

/* Submitting enters on io so far; -1 when the backend has no ring. */
static long
submits(xtc_io_t *io)
{
	unsigned long s = 0;

	if (__xtc_io_uring_enter_stats(io, &s, NULL, NULL) != XTC_OK)
		return -1;
	return (long)s;
}

/* The ring a running loop polls is DEFER_TASKRUN where the kernel has it. */
static void
assert_defer_if_kernel(xtc_io_t *io)
{
	unsigned fl = 0;

	munit_assert_int(__xtc_io_uring_info(io, &fl, NULL, NULL), ==, XTC_OK);
	if (kernel_at_least(6, 1))
		munit_assert_uint(fl & SETUP_DEFER_TASKRUN, !=, 0);
}

static int
tmpfile_open(char *path, size_t n)
{
	char dir[512];
	int fd = -1;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	snprintf(path, n, "%s/xtc_uring_batch_XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(path, &fd), ==, XTC_OK);
	return fd;
}

/* ---- /aio_burst, /sq_full_burst ------------------------------------- */

struct burst {
	int        fd;
	int        verify;   /* read back and compare too */
	int next;            /* the fiber's index */
	int ok;
	int bad;
};

static void
burst_fiber(void *arg)
{
	struct burst *b = arg;
	unsigned char out[PAGE], in[PAGE];
	size_t n = 0;
	int i = xtc_atomic_fetch_add_i32(&b->next, 1, xtc_mo_seq_cst), r;

	memset(out, 0x30 + (i % 64), sizeof out);
	out[0] = (unsigned char)i;
	out[1] = (unsigned char)(i >> 8);
	if ((r = xtc_aio_pwrite(b->fd, out, PAGE, (int64_t)i * PAGE, &n)) !=
	    XTC_OK || n != PAGE) {
		munit_logf(MUNIT_LOG_WARNING, "write %d: %d", i, r);
		xtc_atomic_fetch_add_i32(&b->bad, 1, xtc_mo_seq_cst);
		return;
	}
	if (b->verify) {
		memset(in, 0, sizeof in);
		if ((r = xtc_aio_pread(b->fd, in, PAGE, (int64_t)i * PAGE,
		    &n)) != XTC_OK || n != PAGE || memcmp(in, out, PAGE) != 0) {
			munit_logf(MUNIT_LOG_WARNING, "read %d: %d", i, r);
			xtc_atomic_fetch_add_i32(&b->bad, 1, xtc_mo_seq_cst);
			return;
		}
	}
	xtc_atomic_fetch_add_i32(&b->ok, 1, xtc_mo_seq_cst);
}

/* N fibers on one loop, one write (+ read) each; returns submitting
 * enters during the run (-1 off io_uring). */
static long
run_burst(int n, int verify)
{
	xtc_loop_t *loop = NULL;
	struct burst b;
	char path[600];
	long s0, s1;
	unsigned queued = 0;
	int i;

	memset(&b, 0, sizeof b);
	b.fd = tmpfile_open(path, sizeof path);
	b.verify = verify;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(loop, burst_fiber, &b, NULL,
		    NULL), ==, XTC_OK);
	s0 = submits(loop->io);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	s1 = submits(loop->io);
	munit_assert_int(xtc_atomic_load_i32(&b.bad, xtc_mo_seq_cst), ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&b.ok, xtc_mo_seq_cst), ==, n);
	if (s1 >= 0) {
		assert_defer_if_kernel(loop->io);
		/* Nothing is left behind unsubmitted. */
		munit_assert_int(__xtc_io_uring_enter_stats(loop->io, NULL,
		    NULL, &queued), ==, XTC_OK);
		munit_assert_uint(queued, ==, 0);
	}
	xtc_loop_destroy(loop);
	(void)xtc_fs_close(b.fd);
	(void)unlink(path);
	return s1 < 0 ? -1 : s1 - s0;
}

static MunitResult
test_aio_burst(const MunitParameter p[], void *d)
{
	enum { N = 64 };
	long s;
	(void)p; (void)d;

	s = run_burst(N, 0);
	if (s < 0)
		return MUNIT_OK;   /* no ring: the writes completing is the test */
	munit_logf(MUNIT_LOG_INFO, "%d writes, %ld submitting enters", N, s);
	/* One submit per write was 1.59 (>= N).  Now: the first write alone
	 * (nothing in flight), then batches of up to 8 runs. */
	munit_assert_long(s, <=, N / 4);
	return MUNIT_OK;
}

/* ---- /submitn ------------------------------------------------------- */

/*
 * One xtc_aio_submitn of 32 writes, and one of 16 [write LINK, fdatasync]
 * chains, is one submitting enter each, where 32 xtc_aio_pwrite calls
 * from one fiber are 32 (each parks with nothing else queued).
 */
struct sn_ctx {
	int fd;
	xtc_io_t *io;
	long batch, chain;  /* submitting enters for each call */
	int bad;
};

static void
sn_fiber(void *arg)
{
	enum { N = 32 };
	struct sn_ctx *c = arg;
	static unsigned char pages[N][PAGE];
	xtc_aio_req_t r[N];
	long s0;
	int i;

	for (i = 0; i < N; i++) {
		memset(&r[i], 0, sizeof r[i]);
		r[i].size = sizeof r[i];
		r[i].op = XTC_AIO_OP_WRITE;
		r[i].fd = c->fd;
		r[i].buf = pages[i];
		r[i].len = PAGE;
		r[i].off = (int64_t)i * PAGE;
	}
	/* Warm up: the loop's first park registers what it polls. */
	(void)xtc_aio_fdatasync(c->fd);
	if ((s0 = submits(c->io)) < 0)
		c->batch = c->chain = -1;   /* no ring */
	if (xtc_aio_submitn(r, N, 0) != XTC_OK)
		c->bad++;
	if (s0 >= 0)
		c->batch = submits(c->io) - s0;
	for (i = 0; i < N; i++)
		if (r[i].res != PAGE)
			c->bad++;
	for (i = 0; i < N; i += 2) {
		r[i].flags = XTC_AIO_LINK;
		memset(&r[i + 1], 0, sizeof r[i + 1]);
		r[i + 1].size = sizeof r[i + 1];
		r[i + 1].op = XTC_AIO_OP_FDATASYNC;
		r[i + 1].fd = c->fd;
	}
	s0 = submits(c->io);
	if (xtc_aio_submitn(r, N, 0) != XTC_OK)
		c->bad++;
	if (s0 >= 0)
		c->chain = submits(c->io) - s0;
	for (i = 0; i < N; i += 2)
		if (r[i].res != PAGE || r[i + 1].res != 0)
			c->bad++;
}

static MunitResult
test_submitn(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct sn_ctx c;
	char path[600];
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	c.fd = tmpfile_open(path, sizeof path);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.io = loop->io;
	munit_assert_int(xtc_proc_spawn(loop, sn_fiber, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)xtc_fs_close(c.fd);
	(void)unlink(path);
	munit_assert_int(c.bad, ==, 0);
	if (c.batch < 0)
		return MUNIT_OK;   /* no ring: the results are the test */
	munit_logf(MUNIT_LOG_INFO, "32 writes: %ld enters; 16 chains: %ld",
	    c.batch, c.chain);
	munit_assert_long(c.batch, ==, 1);
	munit_assert_long(c.chain, ==, 1);
	return MUNIT_OK;
}

/* ---- /fd_burst ------------------------------------------------------ */

#define FD_MAX 300
struct fdb {
	int        rp[FD_MAX], wp[FD_MAX];
	int next;
	int ok;
};

static void
fd_fiber(void *arg)
{
	struct fdb *f = arg;
	int i = xtc_atomic_fetch_add_i32(&f->next, 1, xtc_mo_seq_cst);
	uint32_t rev = 0;

	if (xtc_proc_wait_fd(f->rp[i], XTC_IO_READABLE, 5000LL * 1000000,
	    &rev) == XTC_OK && (rev & XTC_IO_READABLE))
		xtc_atomic_fetch_add_i32(&f->ok, 1, xtc_mo_seq_cst);
}

/* n fibers each park on their own ready pipe; returns submitting enters
 * during the run (-1 off io_uring). */
static long
run_fd_burst(struct fdb *f, int n)
{
	xtc_loop_t *loop = NULL;
	long s0, s1;
	int i;

	memset(f, 0, sizeof *f);
	for (i = 0; i < n; i++) {
		munit_assert_int(xtc_test_make_pipe(&f->rp[i], &f->wp[i]), ==,
		    0);
		munit_assert_int(xtc_test_pipe_write(f->wp[i], "x", 1), ==, 1);
	}
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(loop, fd_fiber, f, NULL,
		    NULL), ==, XTC_OK);
	s0 = submits(loop->io);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	s1 = submits(loop->io);
	munit_assert_int(xtc_atomic_load_i32(&f->ok, xtc_mo_seq_cst), ==, n);
	if (s1 >= 0)
		assert_defer_if_kernel(loop->io);
	xtc_loop_destroy(loop);
	for (i = 0; i < n; i++)
		xtc_test_close_pipe(f->rp[i], f->wp[i]);
	return s1 < 0 ? -1 : s1 - s0;
}

static struct fdb g_fdb;

static MunitResult
test_fd_burst(const MunitParameter p[], void *d)
{
	enum { N = 64 };
	long s;
	(void)p; (void)d;

	s = run_fd_burst(&g_fdb, N);
	if (s < 0)
		return MUNIT_OK;
	munit_logf(MUNIT_LOG_INFO, "%d fd parks, %ld submitting enters", N, s);
	/* 1.59: one enter per POLL_ADD (>= N).  Now the parks' polls go in
	 * every 8 runs (the loop's submit quantum) or with the poll. */
	munit_assert_long(s, <=, N / 4);
	return MUNIT_OK;
}

/*
 * More SQEs queued than the 256-entry SQ holds: FD_MAX registrations on
 * one xtc_io_t with no poll in between.  The SQ fills and __get_sqe
 * submits it, so a submit happens before any poll; then polling must
 * report every fd.  Then 600 fibers on one loop each write and read back
 * a page.  Nothing may be lost or stuck.  Off io_uring the fd part runs
 * small (macOS's default fd limit) and checks only the delivery.
 */
static MunitResult
test_sq_full_burst(const MunitParameter p[], void *d)
{
	enum { N = 600 };
	xtc_io_t *io = NULL;
	xtc_io_event_t ev[64];
	static char seen[FD_MAX];
	unsigned long s0 = 0;
	long s;
	int nfd = strcmp(xtc_io_backend_name(), "uring") == 0 ? FD_MAX : 32;
	int i, k, n, got = 0, tries;
	(void)p; (void)d;

	memset(&g_fdb, 0, sizeof g_fdb);
	memset(seen, 0, sizeof seen);
	munit_assert_int(xtc_io_create(&io), ==, XTC_OK);
	for (i = 0; i < nfd; i++) {
		munit_assert_int(xtc_test_make_pipe(&g_fdb.rp[i], &g_fdb.wp[i]),
		    ==, 0);
		munit_assert_int(xtc_test_pipe_write(g_fdb.wp[i], "x", 1), ==,
		    1);
		munit_assert_int(xtc_io_reg_fd(io, g_fdb.rp[i], XTC_IO_READABLE,
		    (void *)(intptr_t)(i + 1)), ==, XTC_OK);
	}
	if (__xtc_io_uring_enter_stats(io, &s0, NULL, NULL) == XTC_OK) {
		munit_logf(MUNIT_LOG_INFO, "%d registrations, %lu submits "
		    "before the first poll", nfd, s0);
		munit_assert_ulong(s0, >=, 1);   /* the full SQ went in */
	}
	for (tries = 0; tries < 200 && got < nfd; tries++) {
		n = 0;
		munit_assert_int(xtc_io_poll(io, ev, 64, 100LL * 1000000, &n),
		    ==, XTC_OK);
		for (k = 0; k < n; k++) {
			intptr_t t = (intptr_t)ev[k].tag;
			if (t >= 1 && t <= nfd && !seen[t - 1] &&
			    (ev[k].flags & XTC_IO_READABLE)) {
				seen[t - 1] = 1;
				got++;
			}
		}
	}
	munit_assert_int(got, ==, nfd);
	for (i = 0; i < nfd; i++) {
		munit_assert_int(xtc_io_del_fd(io, g_fdb.rp[i]), ==, XTC_OK);
		xtc_test_close_pipe(g_fdb.rp[i], g_fdb.wp[i]);
	}
	xtc_io_destroy(io);

	s = run_burst(N, 1);
	if (s >= 0)
		munit_logf(MUNIT_LOG_INFO, "%d writes + reads, %ld submitting "
		    "enters", N, s);
	return MUNIT_OK;
}

/* ---- /zero_poll ----------------------------------------------------- */

static MunitResult
test_zero_poll(const MunitParameter p[], void *d)
{
	xtc_io_t *io = NULL;
	xtc_io_event_t ev[8];
	unsigned long s0 = 0, w0 = 0, s1 = 0, w1 = 0;
	int i, n;
	(void)p; (void)d;

	munit_assert_int(xtc_io_create(&io), ==, XTC_OK);
	if (__xtc_io_uring_enter_stats(io, &s0, &w0, NULL) != XTC_OK) {
		xtc_io_destroy(io);
		return MUNIT_SKIP;
	}
	/* The first poll arms the wakeup poll (one submit). */
	munit_assert_int(xtc_io_poll(io, ev, 8, 0, &n), ==, XTC_OK);
	munit_assert_int(__xtc_io_uring_enter_stats(io, &s0, &w0, NULL), ==,
	    XTC_OK);
	for (i = 0; i < 1000; i++) {
		munit_assert_int(xtc_io_poll(io, ev, 8, 0, &n), ==, XTC_OK);
		munit_assert_int(n, ==, 0);
	}
	munit_assert_int(__xtc_io_uring_enter_stats(io, &s1, &w1, NULL), ==,
	    XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "1000 zero-timeout polls: %lu submits, "
	    "%lu waits", s1 - s0, w1 - w0);
	munit_assert_ulong(s1 - s0, ==, 0);
	munit_assert_ulong(w1 - w0, ==, 0);
	/* Still live: a wakeup is seen. */
	munit_assert_int(xtc_io_wakeup(io), ==, XTC_OK);
	munit_assert_int(xtc_io_poll(io, ev, 8, 2000LL * 1000000, &n), ==,
	    XTC_OK);
	munit_assert_int(n, ==, 1);
	xtc_io_destroy(io);
	return MUNIT_OK;
}

/* ---- /spin_on_peer -------------------------------------------------- */

/*
 * A fiber that busy-waits with xtc_yield for a peer's write keeps the
 * run queue from draining, so the loop's blocking poll -- where queued
 * SQEs are normally submitted -- does not come.  Preemption is off (the
 * default).  The write must still be started (it is the ring's only
 * AIO, so it goes in at once; a yield and every 8 runs flush too; the
 * 64-run fairness poll submits as well as reaps) and reaped (that same
 * fairness poll, as in 1.59: 67 spinner yields either way).  Several
 * spinners, so the queue is never empty.  A spinner that reaches the
 * deadline fails the test.
 */
#define SPIN_BOUND_NS (10LL * 1000 * 1000 * 1000)
static int g_spin_done, g_spin_wrote, g_spin_timed_out;
static long g_spin_yields;
static int64_t g_spin_t0;
static int g_spin_fd;

static void
spin_writer(void *arg)
{
	unsigned char b[PAGE];
	size_t n = 0;
	(void)arg;
	memset(b, 0x5a, sizeof b);
	if (xtc_aio_pwrite(g_spin_fd, b, PAGE, 0, &n) == XTC_OK && n == PAGE)
		xtc_atomic_store_i32(&g_spin_wrote, 1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_spin_done, 1, xtc_mo_seq_cst);
}

static void
spinner(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_spin_done, xtc_mo_seq_cst)) {
		if (xtc_clock_mono() - g_spin_t0 >= SPIN_BOUND_NS) {
			xtc_atomic_store_i32(&g_spin_timed_out, 1,
			    xtc_mo_seq_cst);
			return;
		}
		xtc_atomic_fetch_add_long(&g_spin_yields, 1, xtc_mo_seq_cst);
		xtc_yield();
	}
}

static MunitResult
test_spin_on_peer(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char path[600];
	int i;
	(void)p; (void)d;

	g_spin_fd = tmpfile_open(path, sizeof path);
	xtc_atomic_store_i32(&g_spin_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_spin_wrote, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_spin_yields, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_spin_timed_out, 0, xtc_mo_seq_cst);
	g_spin_t0 = xtc_clock_mono();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < 4; i++)
		munit_assert_int(xtc_proc_spawn(loop, spinner, NULL, NULL,
		    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, spin_writer, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)xtc_fs_close(g_spin_fd);
	(void)unlink(path);
	munit_logf(MUNIT_LOG_INFO,
	    "%ld spinner yields before the write "
	    "completed in %lld us",
	    xtc_atomic_load_long(&g_spin_yields, xtc_mo_seq_cst),
	    (long long)((xtc_clock_mono() - g_spin_t0) / 1000));
	munit_assert_int(xtc_atomic_load_i32(&g_spin_wrote, xtc_mo_seq_cst), ==,
	    1);
	/* The write finished while they spun, not after they gave up. */
	munit_assert_int(xtc_atomic_load_i32(&g_spin_timed_out, xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/aio_burst", test_aio_burst, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/submitn", test_submitn, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/fd_burst", test_fd_burst, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/zero_poll", test_zero_poll, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/spin_on_peer", test_spin_on_peer, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sq_full_burst", test_sq_full_burst, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/uring_batch", tests, NULL, 1,
    MUNIT_SUITE_OPTION_NONE };
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
