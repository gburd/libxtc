/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m4/test_aio.c -- async file I/O (xtc_aio_pread/pwrite/fsync):
 * a fiber writes, fsyncs, and reads back a file without blocking its
 * loop, via the native io_uring completion path (or the blocking-pool
 * fallback on a readiness-only backend).
 */

#define _GNU_SOURCE

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>     /* mkfifo */
#if !defined(_WIN32)
#include <sys/mman.h>     /* /aio/short_read: a 4 GiB reservation */
#if !defined(MAP_NORESERVE)
#define MAP_NORESERVE 0   /* FreeBSD dropped it; it only skips Linux's
                           * overcommit charge for the reservation */
#endif
#else
#include <windows.h>      /* /aio/offload_overlapped: CreateFile */
#include <io.h>           /* _open_osfhandle */
#endif
#if defined(__linux__)
#include <sys/syscall.h>  /* SYS_cachestat */
#include <time.h>         /* CLOCK_THREAD_CPUTIME_ID */
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_async.h"     /* xtc_yield_if_due */
#include "xtc_fs.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_aio.h"
#include "xtc_io.h"        /* xtc_io_backend_name */
#include "aio_int.h"        /* __xtc_aio_force_offload (internal test hook) */

#define AIO_LEN 8192

struct aio_ctx {
	int   fd;
	int   wrote;     /* bytes xtc_aio_pwrite moved, or its error */
	int   read;      /* bytes xtc_aio_pread moved, or its error */
	int   fsynced;   /* xtc_aio_fsync return */
	int   match;     /* read-back content matched */
	int   loop_ran;  /* a peer fiber ran while the I/O was outstanding */
};

static int g_peer_ran;

/* A peer fiber that simply records it got to run -- proof the loop kept
 * scheduling while the aio fiber's I/O was in flight. */
static void
peer_proc(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_peer_ran, 1, xtc_mo_seq_cst);
}

static void
aio_proc(void *arg)
{
	struct aio_ctx *c = arg;
	unsigned char *out = malloc(AIO_LEN);
	unsigned char *in = malloc(AIO_LEN);
	size_t n = 0;
	int i, rc;

	if (out == NULL || in == NULL) { free(out); free(in); return; }
	for (i = 0; i < AIO_LEN; i++) out[i] = (unsigned char)(i * 7 + 3);

	/* yield once so the peer proc is scheduled too. */
	xtc_yield();

	rc = xtc_aio_pwrite(c->fd, out, AIO_LEN, 0, &n);
	c->wrote   = rc == XTC_OK ? (int)n : rc;
	c->fsynced = xtc_aio_fsync(c->fd);
	memset(in, 0, AIO_LEN);
	rc = xtc_aio_pread(c->fd, in, AIO_LEN, 0, &n);
	c->read    = rc == XTC_OK ? (int)n : rc;
	c->match   = (c->read == AIO_LEN && memcmp(in, out, AIO_LEN) == 0);
	c->loop_ran = xtc_atomic_load_i32(&g_peer_ran, xtc_mo_seq_cst);
	free(out);
	free(in);
}

static MunitResult
run_roundtrip(int force_offload)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a, b;
	struct aio_ctx c;
	char tmpdir[512], tmpl[600];

	__xtc_aio_force_offload(force_offload);

	memset(&c, 0, sizeof c);
	xtc_atomic_store_i32(&g_peer_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio_XXXXXX", tmpdir);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, &b), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, aio_proc, &c, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	close(c.fd);
	unlink(tmpl);
	__xtc_aio_force_offload(0);   /* restore auto for later tests */

	munit_assert_int(c.wrote, ==, AIO_LEN);     /* all bytes written */
	munit_assert_int(c.fsynced, ==, 0);         /* fsync ok */
	munit_assert_int(c.read, ==, AIO_LEN);      /* all bytes read back */
	munit_assert_int(c.match, ==, 1);           /* content round-tripped */
	munit_assert_int(c.loop_ran, ==, 1);        /* peer ran during the I/O */
	return MUNIT_OK;
}

/*
 * The native path (io_uring / IOCP where present, inline elsewhere):
 * one async-looking API, best mechanism the host offers.
 */
static MunitResult
test_aio_roundtrip(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_roundtrip(0);
}

/*
 * The SAME round-trip with the blocking-pool offload FORCED, even on a
 * host with a native engine.  Proves the portable fallback presents the
 * identical async-looking behavior (parks the fiber, peer runs, bytes
 * round-trip, fsync ok) -- the "write once, runs as AIO everywhere"
 * guarantee, tested where the tests actually run rather than only
 * asserted for platforms CI never sees.
 */
static MunitResult
test_aio_roundtrip_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_roundtrip(1);
}

/* ---- vectored (scatter/gather) round-trip ---- */
/* preadv/pwritev + struct iovec are POSIX-only (see xtc_aio.h: Windows
 * lacks them, a WSABUF/OVERLAPPED-scatter port is future work), so the
 * vectored cases and their fixtures compile only off Windows.  The
 * scalar pread/pwrite AIO cases below run everywhere. */
#if !defined(_WIN32)
#include <sys/uio.h>

struct vec_ctx {
	int fd;
	int wrote;
	int rd;
	int match;
	int loop_ran;
};

/* Gather-write 3 segments, then scatter-read into 3 DIFFERENTLY sized
 * segments (so reassembly across iovec boundaries is exercised), and
 * verify the whole byte stream round-trips. */
static void
vec_proc(void *arg)
{
	struct vec_ctx *c = arg;
	static unsigned char w0[1000], w1[2000], w2[1096];  /* total 4096 */
	static unsigned char r0[2048], r1[1024], r2[1024];  /* total 4096 */
	struct iovec wv[3], rv[3];
	unsigned char flat_w[4096], flat_r[4096];
	size_t n = 0;
	int i, rc;

	for (i = 0; i < (int)sizeof w0; i++) w0[i] = (unsigned char)(i + 1);
	for (i = 0; i < (int)sizeof w1; i++) w1[i] = (unsigned char)(i * 3 + 5);
	for (i = 0; i < (int)sizeof w2; i++) w2[i] = (unsigned char)(i * 5 + 9);
	wv[0].iov_base = w0; wv[0].iov_len = sizeof w0;
	wv[1].iov_base = w1; wv[1].iov_len = sizeof w1;
	wv[2].iov_base = w2; wv[2].iov_len = sizeof w2;

	xtc_yield();   /* let the peer run while the I/O is outstanding */

	rc = xtc_aio_pwritev(c->fd, wv, 3, 0, &n);
	c->wrote = rc == XTC_OK ? (int)n : rc;
	(void)xtc_aio_fdatasync(c->fd);

	memset(r0, 0, sizeof r0); memset(r1, 0, sizeof r1);
	memset(r2, 0, sizeof r2);
	rv[0].iov_base = r0; rv[0].iov_len = sizeof r0;
	rv[1].iov_base = r1; rv[1].iov_len = sizeof r1;
	rv[2].iov_base = r2; rv[2].iov_len = sizeof r2;
	rc = xtc_aio_preadv(c->fd, rv, 3, 0, &n);
	c->rd = rc == XTC_OK ? (int)n : rc;

	/* Flatten both sides and compare the whole 4096-byte stream. */
	memcpy(flat_w, w0, sizeof w0);
	memcpy(flat_w + 1000, w1, sizeof w1);
	memcpy(flat_w + 3000, w2, sizeof w2);
	memcpy(flat_r, r0, sizeof r0);
	memcpy(flat_r + 2048, r1, sizeof r1);
	memcpy(flat_r + 3072, r2, sizeof r2);
	c->match = (c->wrote == 4096 && c->rd == 4096 &&
	    memcmp(flat_w, flat_r, 4096) == 0);
	c->loop_ran = xtc_atomic_load_i32(&g_peer_ran, xtc_mo_seq_cst);
}

static MunitResult
run_vec_roundtrip(int force_offload)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a, b;
	struct vec_ctx c;
	char tmpl[] = "/tmp/xtc_aiov_XXXXXX";

	__xtc_aio_force_offload(force_offload);
	memset(&c, 0, sizeof c);
	xtc_atomic_store_i32(&g_peer_ran, 0, xtc_mo_seq_cst);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, &b), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, vec_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(c.fd);
	unlink(tmpl);
	__xtc_aio_force_offload(0);

	munit_assert_int(c.wrote, ==, 4096);    /* all gathered bytes written */
	munit_assert_int(c.rd, ==, 4096);       /* all scattered bytes read */
	munit_assert_int(c.match, ==, 1);       /* stream round-tripped exactly */
	munit_assert_int(c.loop_ran, ==, 1);    /* peer ran during the I/O */
	return MUNIT_OK;
}

static MunitResult
test_aiov_roundtrip(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_vec_roundtrip(0);   /* native (io_uring where present) */
}

static MunitResult
test_aiov_roundtrip_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_vec_roundtrip(1);   /* forced blocking-pool preadv/pwritev */
}

/* Out-of-range iovcnt, a NULL iov and a NULL out_n are rejected
 * (bounded submission). */
static struct vec_ctx g_badv;
static void
badv_proc(void *arg)
{
	struct vec_ctx *c = arg;
	struct iovec v = { (void *)"x", 1 };
	size_t n = 0;
	c->wrote = xtc_aio_pwritev(c->fd, &v, 0, 0, &n);   /* iovcnt < 1 */
	c->rd = xtc_aio_pwritev(c->fd, NULL, 1, 0, &n);    /* NULL iov */
	c->match = xtc_aio_preadv(c->fd, &v, 1, 0, NULL);  /* NULL out_n */
}

static MunitResult
test_aiov_bounds(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	char tmpl[] = "/tmp/xtc_aiovb_XXXXXX";
	(void)p; (void)d;

	memset(&g_badv, 0, sizeof g_badv);
	g_badv.fd = mkstemp(tmpl);
	munit_assert_int(g_badv.fd, >=, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, badv_proc, &g_badv, &o, &a),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(g_badv.fd);
	unlink(tmpl);

	munit_assert_int(g_badv.wrote, ==, XTC_E_SYS(EINVAL)); /* iovcnt 0 */
	munit_assert_int(g_badv.rd, ==, XTC_E_SYS(EINVAL));    /* NULL iov */
	munit_assert_int(g_badv.match, ==, XTC_E_INVAL);       /* NULL out_n */
	return MUNIT_OK;
}
#endif /* !_WIN32 -- vectored AIO */

/*
 * A short read at EOF returns the partial count, not an error.  A len
 * past XTC_AIO_MAX_LEN is a short transfer too, not a length truncated
 * to 32 bits (1 << 32 would read nothing).  A NULL out_n is refused and
 * a failure leaves *out_n alone.
 */
static struct aio_ctx g_eof;
static size_t g_eof_n[3];
static int g_eof_rc[3];
static void
eof_proc(void *arg)
{
	struct aio_ctx *c = arg;
	unsigned char buf[256];
#if SIZE_MAX > UINT32_MAX && !defined(_WIN32)
	size_t big = (size_t)1 << 32;   /* (uint32_t)big would be 0 */
	void *m;
#endif

	g_eof_rc[0] = xtc_aio_pread(c->fd, buf, sizeof buf, 0, &g_eof_n[0]);
#if SIZE_MAX > UINT32_MAX && !defined(_WIN32)
	/* Reserved and never touched past the 10 bytes read: a 4 GiB len
	 * must name memory the caller owns, or valgrind rightly objects. */
	m = mmap(NULL, big, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (m == MAP_FAILED) {
		g_eof_rc[1] = XTC_E_NOMEM;
	} else {
		g_eof_rc[1] = xtc_aio_pread(c->fd, m, big, 0, &g_eof_n[1]);
		(void)munmap(m, big);
	}
#else
	g_eof_rc[1] = xtc_aio_pread(c->fd, buf, sizeof buf, 0, &g_eof_n[1]);
#endif
	g_eof_n[2] = 99;
	g_eof_rc[2] = xtc_aio_pread(-1, buf, sizeof buf, 0, &g_eof_n[2]);
	c->fsynced = xtc_aio_pwrite(c->fd, buf, sizeof buf, 0, NULL);
}

static MunitResult
test_aio_short_read(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	char tmpdir[512], tmpl[600];
	(void)p; (void)d;

	memset(&g_eof, 0, sizeof g_eof);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio2_XXXXXX", tmpdir);
	g_eof.fd = mkstemp(tmpl);
	munit_assert_int(g_eof.fd, >=, 0);
	munit_assert_int((int)write(g_eof.fd, "0123456789", 10), ==, 10);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, eof_proc, &g_eof, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(g_eof.fd);
	unlink(tmpl);

	munit_assert_int(g_eof_rc[0], ==, XTC_OK);  /* partial count, no error */
	munit_assert_size(g_eof_n[0], ==, 10);
	munit_assert_int(g_eof_rc[1], ==, XTC_OK);
	munit_assert_size(g_eof_n[1], ==, 10);
	munit_assert_int(g_eof_rc[2], ==, XTC_E_SYS(EBADF));
	munit_assert_size(g_eof_n[2], ==, 99);
	munit_assert_int(g_eof.fsynced, ==, XTC_E_INVAL);   /* NULL out_n */
	return MUNIT_OK;
}

/*
 * A completion is reaped while fibers churn on short timers.  Two
 * spinners alternate: each spins SPIN_NS, then sleeps SLEEP_NS < SPIN_NS,
 * so whenever the run queue drains the OTHER one's deadline is already
 * due.  The loop used to poll its ring only when no timer was due or
 * (the fairness poll) when the run queue was non-empty after a run --
 * here neither ever holds, so the aio fiber's completed write sat in the
 * CQ unreaped (sqlxtc test_commit_visibility: 6 readers on 300 us sleeps
 * starved the WAL writer to ~1 commit/s).  Every fiber stops after
 * CHURN_BOUND_NS, so a starved run fails (few writes) instead of hanging.
 */
#define CHURN_WRITES   20
#define CHURN_SPIN_NS  (50LL * 1000)
#define CHURN_SLEEP_NS (20LL * 1000)
#define CHURN_BOUND_NS (3LL * 1000 * 1000 * 1000)
static int g_churn_done, g_churn_wrote;
static int64_t    g_churn_start;

static void
churn_spinner(void *arg)
{
	int64_t t0;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_churn_done, xtc_mo_seq_cst) &&
	    xtc_clock_mono() - g_churn_start < CHURN_BOUND_NS) {
		t0 = xtc_clock_mono();
		while (xtc_clock_mono() - t0 < CHURN_SPIN_NS)
			;
		(void)xtc_proc_sleep(CHURN_SLEEP_NS);
	}
}

static void
churn_writer(void *arg)
{
	int fd = *(int *)arg, i;
	unsigned char buf[4096];
	size_t n = 0;
	memset(buf, 0x5a, sizeof buf);
	for (i = 0; i < CHURN_WRITES &&
	    xtc_clock_mono() - g_churn_start < CHURN_BOUND_NS; i++)
		if (xtc_aio_pwrite(fd, buf, sizeof buf,
		    (int64_t)i * (int64_t)sizeof buf, &n) == XTC_OK &&
		    n == sizeof buf)
			xtc_atomic_fetch_add_i32(&g_churn_wrote, 1,
			    xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_churn_done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_aio_timer_churn(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	char tmpdir[512], tmpl[600];
	int fd;
	int64_t took;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio3_XXXXXX", tmpdir);
	fd = mkstemp(tmpl);
	munit_assert_int(fd, >=, 0);
	xtc_atomic_store_i32(&g_churn_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_churn_wrote, 0, xtc_mo_seq_cst);
	g_churn_start = xtc_clock_mono();

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_spinner, NULL, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_spinner, NULL, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_writer, &fd, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	took = xtc_clock_mono() - g_churn_start;
	close(fd);
	unlink(tmpl);

	munit_logf(MUNIT_LOG_INFO, "%d of %d writes in %lld ms",
	    xtc_atomic_load_i32(&g_churn_wrote, xtc_mo_seq_cst), CHURN_WRITES,
	    (long long)(took / 1000000));
	munit_assert_int(xtc_atomic_load_i32(&g_churn_wrote, xtc_mo_seq_cst),
	    ==, CHURN_WRITES);
	return MUNIT_OK;
}

/*
 * A loop whose fiber computes for BUSY_RUN_NS at a time still polls after
 * such a run, not after 64 of them: a fiber that writes a file and one that
 * sleeps 1 ms at a time both make a step every run or two.  Polled by count
 * alone each step took 64 runs, 0.64 s (from a report: a query that spilled
 * to disk beside one that computed wrote 12 kB/s and took over a minute to
 * cancel).
 *
 * The fiber makes BUSY_SHORT short runs first, so that the loop has stopped
 * looking at the clock after each run and has to notice that they turn
 * long, which takes it up to 8 runs.  On the second pass the loop has a
 * yield budget, which it notices by another way, and the fiber computes
 * until xtc_yield_if_due() yields for it, as the report's did.
 *
 * Progress is counted in runs, not in time, so a slow host does not matter.
 * A write may need the disk or a pool thread as well, so its bound is wide;
 * a sleep needs only the loop.
 */
#define BUSY_SHORT    2000
#define BUSY_RUN_NS   (10LL * 1000 * 1000)
#define BUSY_STEPS    10
#define BUSY_MAX_WR   80   /* runs for all the writes */
#define BUSY_MAX_SL   30   /* and for all the sleeps: 10 to 20 */
#define BUSY_BOUND_NS (30LL * 1000 * 1000 * 1000)
static int g_busy_left, g_busy_budget, g_busy_fd;
static int g_busy_runs, g_busy_wrote_at, g_busy_slept_at;

static void
busy_writer(void *arg)
{
	int i, ok = 1;
	unsigned char buf[8192];
	size_t n = 0;
	(void)arg;
	memset(buf, 0x5a, sizeof buf);
	for (i = 0; i < BUSY_STEPS && ok; i++)
		ok = xtc_aio_pwrite(g_busy_fd, buf, sizeof buf,
		    (int64_t)i * (int64_t)sizeof buf, &n) == XTC_OK &&
		    n == sizeof buf;
	g_busy_wrote_at = ok ? g_busy_runs : -1;
	g_busy_left--;
}

static void
busy_sleeper(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < BUSY_STEPS; i++)
		(void)xtc_proc_sleep(1000 * 1000);
	g_busy_slept_at = g_busy_runs;
	g_busy_left--;
}

static void
busy_compute(void *arg)
{
	xtc_loop_t *loop = arg;
	int64_t t0, start;
	int i;

	for (i = 0; i < BUSY_SHORT; i++)
		xtc_yield();
	munit_assert_int(xtc_proc_spawn(loop, busy_writer, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, busy_sleeper, NULL, NULL, NULL),
	    ==, XTC_OK);
	start = xtc_clock_mono();
	while (g_busy_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		if (g_busy_budget) {
			g_busy_runs += xtc_yield_if_due();
			continue;
		}
		t0 = xtc_clock_mono();
		while (xtc_clock_mono() - t0 < BUSY_RUN_NS)
			;
		g_busy_runs++;
		xtc_yield();
	}
}

static MunitResult
test_aio_busy_runs(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char tmpdir[512], tmpl[600];
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	for (g_busy_budget = 0; g_busy_budget < 2; g_busy_budget++) {
		snprintf(tmpl, sizeof tmpl, "%s/xtc_aio4_XXXXXX", tmpdir);
		g_busy_fd = mkstemp(tmpl);
		munit_assert_int(g_busy_fd, >=, 0);
		g_busy_left = 2;
		g_busy_runs = 0;
		g_busy_wrote_at = g_busy_slept_at = -1;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		if (g_busy_budget)
			xtc_loop_set_yield_budget(loop, BUSY_RUN_NS);
		munit_assert_int(xtc_proc_spawn(loop, busy_compute, loop, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		close(g_busy_fd);
		unlink(tmpl);
		munit_logf(MUNIT_LOG_INFO, "budget %d: %d writes in %d runs, "
		    "%d sleeps in %d runs", g_busy_budget, BUSY_STEPS,
		    g_busy_wrote_at, BUSY_STEPS, g_busy_slept_at);
		munit_assert_int(g_busy_left, ==, 0);
		munit_assert_int(g_busy_wrote_at, >=, 0);
		munit_assert_int(g_busy_wrote_at, <=, BUSY_MAX_WR);
		munit_assert_int(g_busy_slept_at, <=, BUSY_MAX_SL);
	}
	return MUNIT_OK;
}

/*
 * What one poll after a long run has to take in, all of it ready during
 * that run, and how many runs each takes to be served.  As in /busy_runs,
 * progress is counted in runs of 10 ms.
 *
 *   wake    a plain thread wakes a parked proc.  The wake waits in the
 *           loop's inbox; taken in only by the next step, it found the
 *           computing fiber queued ahead of it, two runs each.  (A run
 *           lasts until the thread has made its wake, so a host that
 *           gives the thread no CPU does not matter.)
 *   pipes   WIDE_PIPES fds become ready at once.  A poll returns up to 16
 *           events; one poll per long run served the last ones after 5.
 *   direct  WIDE_WRITERS direct writes are in flight at once (io_uring,
 *           which defers submission).  All but the first stayed queued
 *           during a long run and completed during the next, two runs
 *           each.  Direct, because a buffered write completes when it is
 *           submitted.  Left out on a disk that needs more than a quarter
 *           of a run for one.
 */
#if !defined(_WIN32)
#define WIDE_STEPS   10
#define WIDE_MAX     15   /* runs for WIDE_STEPS steps: 10 or 11 */
#define WIDE_PIPES   80
#define WIDE_WRITERS 4
static int g_wide_left, g_wide_runs, g_wide_stop, g_wide_at;
static int g_wide_pipe[WIDE_PIPES][2];
static xtc_atomic_pid_t g_wide_pid;
static int g_wide_parked, g_wide_bad;

static void
wide_compute(void *arg)
{
	int64_t t0, start = xtc_clock_mono();
	(void)arg;
	while (g_wide_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		t0 = xtc_clock_mono();
		while (xtc_clock_mono() - t0 < BUSY_RUN_NS ||
		    (xtc_atomic_load_i32(&g_wide_parked, xtc_mo_seq_cst) &&
		     xtc_clock_mono() - start < BUSY_BOUND_NS))
			;
		g_wide_runs++;
		xtc_yield();
	}
}

/* A proc of the case is done: remember the run the last one ended in. */
static void
wide_done(void)
{
	g_wide_at = g_wide_runs;
	g_wide_left--;
}

static void *
wide_waker(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_wide_stop, xtc_mo_seq_cst)) {
		if (xtc_atomic_load_i32(&g_wide_parked, xtc_mo_seq_cst)) {
			(void)xtc_proc_wake(xtc_atomic_pid_load(&g_wide_pid));
			xtc_atomic_store_i32(&g_wide_parked, 0,
			    xtc_mo_seq_cst);
		}
		(void)usleep(200);
	}
	return NULL;
}

static void
wide_sleeper(void *arg)
{
	uint32_t rev;
	int i;
	(void)arg;
	xtc_atomic_pid_store(&g_wide_pid, xtc_self());
	for (i = 0; i < WIDE_STEPS; i++) {
		xtc_atomic_store_i32(&g_wide_parked, 1, xtc_mo_seq_cst);
		rev = 0;
		if (xtc_proc_wait_fd(g_wide_pipe[0][0], XTC_IO_READABLE, -1,
		    &rev) != XTC_OK || rev != XTC_WAIT_WAKE)
			g_wide_bad++;
	}
	wide_done();
}

static void
wide_reader(void *arg)
{
	int fd = g_wide_pipe[(int)(intptr_t)arg][0];
	uint32_t rev;
	char c;
	if (xtc_proc_wait_fd(fd, XTC_IO_READABLE, -1, &rev) != XTC_OK ||
	    read(fd, &c, 1) != 1)
		g_wide_bad++;
	wide_done();
}

/* Makes every pipe ready at once, and counts runs from there. */
static void
wide_pipe_writer(void *arg)
{
	int i;
	(void)arg;
	(void)xtc_proc_sleep(5 * 1000 * 1000);   /* the readers have parked */
	for (i = 0; i < WIDE_PIPES; i++)
		if (write(g_wide_pipe[i][1], "x", 1) != 1)
			g_wide_bad++;
	g_wide_runs = 0;
	wide_done();
}

#if defined(__linux__)
static int g_wide_fd;

static void
wide_direct_writer(void *arg)
{
	int64_t off = (int64_t)(intptr_t)arg * 4096;
	void *b = NULL;
	size_t n;
	int i;
	if (posix_memalign(&b, 4096, 4096) != 0) {
		g_wide_bad++;
		wide_done();
		return;
	}
	memset(b, 0x5a, 4096);
	for (i = 0; i < WIDE_STEPS; i++)
		if (xtc_aio_pwrite(g_wide_fd, b, 4096, off, &n) != XTC_OK ||
		    n != 4096)
			g_wide_bad++;
	free(b);
	wide_done();
}

/* The slowest of ten lone direct writes to fd, or -1 without direct I/O. */
static int64_t
wide_direct_ns(int fd)
{
	int64_t t0, worst = 0;
	void *b = NULL;
	int i;
	if (fcntl(fd, F_SETFL, O_DIRECT) != 0 ||
	    posix_memalign(&b, 4096, 4096) != 0)
		return -1;
	memset(b, 0x5a, 4096);
	for (i = 0; i < 10 && worst >= 0; i++) {
		t0 = xtc_clock_mono();
		if (pwrite(fd, b, 4096, (off_t)(i % WIDE_WRITERS) * 4096) !=
		    4096)
			worst = -1;
		else if (xtc_clock_mono() - t0 > worst)
			worst = xtc_clock_mono() - t0;
	}
	free(b);
	return worst;
}
#endif

/* Run wide_compute beside n procs of fn and return the runs they took. */
static int
wide_run(xtc_proc_fn fn, int n, xtc_proc_fn extra)
{
	xtc_loop_t *loop = NULL;
	int i;
	g_wide_left = n + (extra != NULL);
	g_wide_runs = g_wide_bad = 0;
	g_wide_at = -1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wide_compute, NULL, NULL, NULL),
	    ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(loop, fn, (void *)(intptr_t)i,
		    NULL, NULL), ==, XTC_OK);
	if (extra != NULL)
		munit_assert_int(xtc_proc_spawn(loop, extra, NULL, NULL, NULL),
		    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_wide_left, ==, 0);
	munit_assert_int(g_wide_bad, ==, 0);
	return g_wide_at;
}

static MunitResult
test_aio_busy_wide(const MunitParameter p[], void *d)
{
#if defined(__linux__)
	char tmpdir[512], tmpl[600];
	int64_t took;
#endif
	pthread_t waker;
	int i, runs;
	(void)p; (void)d;

	for (i = 0; i < WIDE_PIPES; i++)
		munit_assert_int(pipe(g_wide_pipe[i]), ==, 0);

	xtc_atomic_store_i32(&g_wide_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wide_parked, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&waker, NULL, wide_waker, NULL), ==, 0);
	runs = wide_run(wide_sleeper, 1, NULL);
	xtc_atomic_store_i32(&g_wide_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(waker, NULL), ==, 0);
	munit_logf(MUNIT_LOG_INFO, "%d wakes in %d runs", WIDE_STEPS, runs);
	munit_assert_int(runs, <=, WIDE_MAX);

	runs = wide_run(wide_reader, WIDE_PIPES, wide_pipe_writer);
	munit_logf(MUNIT_LOG_INFO, "%d pipes in %d runs", WIDE_PIPES, runs);
	munit_assert_int(runs, <=, 2);
	for (i = 0; i < WIDE_PIPES; i++) {
		close(g_wide_pipe[i][0]);
		close(g_wide_pipe[i][1]);
	}

#if defined(__linux__)
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio5_XXXXXX", tmpdir);
	g_wide_fd = mkstemp(tmpl);
	munit_assert_int(g_wide_fd, >=, 0);
	took = strcmp(xtc_io_backend_name(), "uring") != 0 ? -1 :
	    wide_direct_ns(g_wide_fd);
	if (took >= 0 && took < BUSY_RUN_NS / 4) {
		/* The disk can be slow once: the best of three. */
		for (i = 0, runs = WIDE_MAX + 1; i < 3 && runs > WIDE_MAX; i++)
			runs = wide_run(wide_direct_writer, WIDE_WRITERS, NULL);
		munit_logf(MUNIT_LOG_INFO, "%d x %d direct writes in %d runs",
		    WIDE_WRITERS, WIDE_STEPS, runs);
		munit_assert_int(runs, <=, WIDE_MAX);
	} else
		munit_logf(MUNIT_LOG_INFO, "direct writes left out (%lld ns)",
		    (long long)took);
	close(g_wide_fd);
	unlink(tmpl);
#endif
	return MUNIT_OK;
}

/*
 * A loop that is merely busy: SERVED_CONNS connections always have a
 * request waiting, each request computes for g_sv_work, and no fiber
 * yields.  A due timer, and a message and its reply, must wait for about
 * one poll's worth of requests (16) and not for every connection there is.
 * They waited for all of them while the loop polled whenever 1 ms had
 * passed, because each poll then queued more work than had been done since
 * the last one.
 *
 * Counted in requests that start while the sleeper's timer is due or the
 * message is under way, so a slow host does not matter.  With requests of
 * 1 ms each run alone is as long as the loop's time bound.
 *
 * In /busy_served_yield each request is two runs of 2 ms with a yield
 * between them.  The loop polls at once after a long run that yields, and
 * must not take every ready connection then.  In /busy_served_hog a fiber
 * that computes for 10 ms at a time runs beside the connections, and a
 * timer waits for about one batch of them, although the loop may take
 * several after each of that fiber's runs.
 */
#define SERVED_CONNS  64
#define SERVED_STEPS  10
static int64_t g_sv_work, g_sv_due;
static int g_sv_left, g_sv_late, g_sv_bad, g_sv_kind;
static xtc_pid_t g_sv_ping, g_sv_pong;
enum { SERVED_PLAIN, SERVED_YIELD, SERVED_HOG };

static void
served_conn(void *arg)
{
	int *fd = g_wide_pipe[(int)(intptr_t)arg];
	int64_t t0, start = xtc_clock_mono();
	uint32_t rev;
	char c;

	while (g_sv_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		if (xtc_proc_wait_fd(fd[0], XTC_IO_READABLE, -1, &rev) !=
		    XTC_OK || read(fd[0], &c, 1) != 1) {
			g_sv_bad++;
			return;
		}
		t0 = xtc_clock_mono();
		if (g_sv_due != 0 && t0 >= g_sv_due)
			g_sv_late++;
		while (xtc_clock_mono() - t0 < g_sv_work)
			;
		if (g_sv_kind == SERVED_YIELD) {
			xtc_yield();
			t0 = xtc_clock_mono();
			while (xtc_clock_mono() - t0 < g_sv_work)
				;
		}
		if (write(fd[1], "x", 1) != 1)
			g_sv_bad++;
	}
}

static void
served_hog(void *arg)
{
	int64_t t0, start = xtc_clock_mono();
	(void)arg;
	while (g_sv_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		t0 = xtc_clock_mono();
		while (xtc_clock_mono() - t0 < BUSY_RUN_NS)
			;
		xtc_yield();
	}
}

static void
served_sleeper(void *arg)
{
	int64_t ns = g_sv_kind == SERVED_HOG ? BUSY_RUN_NS : 1000 * 1000;
	int i;
	(void)arg;
	(void)xtc_proc_sleep(5 * 1000 * 1000);   /* all have run once */
	for (i = 0; i < SERVED_STEPS; i++) {
		g_sv_due = xtc_clock_mono() + ns;
		(void)xtc_proc_sleep(ns);
		g_sv_due = 0;
	}
	g_sv_left--;
}

static void
served_pong(void *arg)
{
	void *m;
	size_t n;
	int i;
	(void)arg;
	for (i = 0; i < SERVED_STEPS; i++) {
		if (xtc_recv(&m, &n, -1) != XTC_OK) {
			g_sv_bad++;
			break;
		}
		xtc_free(m);
		if (xtc_send(g_sv_ping, "x", 1) != XTC_OK)
			g_sv_bad++;
	}
}

static void
served_ping(void *arg)
{
	void *m;
	size_t n;
	int i;
	(void)arg;
	g_sv_ping = xtc_self();
	(void)xtc_proc_sleep(5 * 1000 * 1000);
	for (i = 0; i < SERVED_STEPS; i++) {
		g_sv_due = xtc_clock_mono();
		if (xtc_send(g_sv_pong, "x", 1) != XTC_OK ||
		    xtc_recv(&m, &n, -1) != XTC_OK) {
			g_sv_bad++;
			break;
		}
		g_sv_due = 0;
		xtc_free(m);
		(void)xtc_proc_sleep(1000 * 1000);
	}
	g_sv_left--;
}

/* Ten timers, or ten messages with a reply, beside requests of work_ns. */
static void
served_case(int kind, int msg, int64_t work_ns, int max)
{
	xtc_loop_t *loop;
	int i;

	g_sv_kind = kind;
	g_sv_work = work_ns;
	g_sv_left = 1;
	g_sv_due = g_sv_late = g_sv_bad = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < SERVED_CONNS; i++) {
		munit_assert_int(pipe(g_wide_pipe[i]), ==, 0);
		munit_assert_int((int)write(g_wide_pipe[i][1], "x", 1), ==, 1);
		munit_assert_int(xtc_proc_spawn(loop, served_conn,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	}
	if (kind == SERVED_HOG)
		munit_assert_int(xtc_proc_spawn(loop, served_hog, NULL, NULL,
		    NULL), ==, XTC_OK);
	if (msg)
		munit_assert_int(xtc_proc_spawn(loop, served_pong, NULL, NULL,
		    &g_sv_pong), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, msg ? served_ping :
	    served_sleeper, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	for (i = 0; i < SERVED_CONNS; i++) {
		close(g_wide_pipe[i][0]);
		close(g_wide_pipe[i][1]);
	}
	munit_logf(MUNIT_LOG_INFO, "%d us: %d %s waited for %d requests",
	    (int)(g_sv_work / 1000), SERVED_STEPS,
	    msg ? "messages with a reply" : "timers", g_sv_late);
	munit_assert_int(g_sv_left, ==, 0);
	munit_assert_int(g_sv_bad, ==, 0);
	munit_assert_int(g_sv_late, <=, max);
}

static MunitResult
test_aio_busy_served_timer(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	served_case(SERVED_PLAIN, 0, 100 * 1000, SERVED_STEPS * 32);
	served_case(SERVED_PLAIN, 0, 1000 * 1000, SERVED_STEPS * 32);
	return MUNIT_OK;
}

static MunitResult
test_aio_busy_served_msg(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	served_case(SERVED_PLAIN, 1, 100 * 1000, 32);
	served_case(SERVED_PLAIN, 1, 1000 * 1000, 32);
	return MUNIT_OK;
}

static MunitResult
test_aio_busy_served_yield(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	served_case(SERVED_YIELD, 0, 2000 * 1000, 200);
	served_case(SERVED_YIELD, 1, 2000 * 1000, 280);
	return MUNIT_OK;
}

static MunitResult
test_aio_busy_served_hog(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	served_case(SERVED_HOG, 0, 100 * 1000, SERVED_STEPS * 32);
	return MUNIT_OK;
}

/*
 * Two cases that each depend on one part of the rule for a poll.  Counted
 * in runs of 10 ms.
 *
 *   sleep  two fibers sleep 100 us after each run and never yield, so
 *          timers refill the run queue each time it empties.  An fd that
 *          is ready must be served all the same.
 *   yield  four fibers compute and yield.  A byte that arrives in the
 *          middle of their turn is served within about that turn.
 */
static int g_echo_yield, g_echo_asked;

static void
echo_compute(void *arg)
{
	int64_t t0, start = xtc_clock_mono();
	(void)arg;
	while (g_wide_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		t0 = xtc_clock_mono();
		while (xtc_clock_mono() - t0 < BUSY_RUN_NS)
			;
		g_wide_runs++;
		/* The second run to end after the reader asked. */
		if (g_echo_asked > 0 && --g_echo_asked == 0 &&
		    write(g_wide_pipe[0][1], "x", 1) != 1)
			g_wide_bad++;
		if (g_echo_yield)
			xtc_yield();
		else
			(void)xtc_proc_sleep(100 * 1000);
	}
}

static void
echo_reader(void *arg)
{
	uint32_t rev;
	char c;
	int i;
	(void)arg;
	for (i = 0; i < WIDE_STEPS; i++) {
		g_echo_asked = 2;
		if (xtc_proc_wait_fd(g_wide_pipe[0][0], XTC_IO_READABLE, -1,
		        &rev) != XTC_OK ||
		    read(g_wide_pipe[0][0], &c, 1) != 1)
			g_wide_bad++;
	}
	wide_done();
}

static MunitResult
test_aio_busy_echo(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int i;
	(void)p; (void)d;

	for (g_echo_yield = 0; g_echo_yield < 2; g_echo_yield++) {
		g_wide_left = 1;
		g_wide_runs = g_wide_bad = g_echo_asked = 0;
		munit_assert_int(pipe(g_wide_pipe[0]), ==, 0);
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		for (i = 0; i < (g_echo_yield ? 4 : 2); i++)
			munit_assert_int(xtc_proc_spawn(loop, echo_compute,
			    NULL, NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, echo_reader, NULL, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		close(g_wide_pipe[0][0]);
		close(g_wide_pipe[0][1]);
		munit_logf(MUNIT_LOG_INFO, "%s: %d steps in %d runs",
		    g_echo_yield ? "yield" : "sleep", WIDE_STEPS, g_wide_at);
		munit_assert_int(g_wide_left, ==, 0);
		munit_assert_int(g_wide_bad, ==, 0);
		munit_assert_int(g_wide_at, <=, g_echo_yield ? 68 : 80);
	}
	return MUNIT_OK;
}
#endif

/*
 * xtc_aio_preadn on reads that finish at submit.  IOCP completes a read
 * inline, and posts nothing to the port, when ReadFile returns TRUE:
 * always for a handle opened without FILE_FLAG_OVERLAPPED (mkstemp's),
 * and for a read the file cache satisfies.  The batch parked on them
 * anyway and never woke (davros report 45).  A watchdog on the same loop
 * stops the loop after PREADN_BOUND_NS, so that fails the case rather
 * than hanging it.
 */
#define PREADN_N        3
#define PREADN_BLK      4096
#define PREADN_BOUND_NS (5LL * 1000 * 1000 * 1000)
static int g_pn_fd, g_pn_rc, g_pn_done, g_pn_timedout;
static int64_t g_pn_res[PREADN_N];
static unsigned char g_pn_buf[PREADN_N][PREADN_BLK];
static xtc_loop_t *g_pn_loop;

static void
preadn_reader(void *arg)
{
	xtc_aio_req_t r[PREADN_N];
	int i;
	(void)arg;

	for (i = 0; i < PREADN_N; i++) {
		memset(&r[i], 0, sizeof r[i]);
		r[i].size = sizeof r[i];
		r[i].fd = g_pn_fd;
		r[i].buf = g_pn_buf[i];
		r[i].len = PREADN_BLK;
		r[i].off = (int64_t)i * PREADN_BLK;
	}
	g_pn_rc = xtc_aio_preadn(r, PREADN_N);
	for (i = 0; i < PREADN_N; i++)
		g_pn_res[i] = r[i].res;
	xtc_atomic_store_i32(&g_pn_done, 1, xtc_mo_seq_cst);
}

static void
preadn_watchdog(void *arg)
{
	int64_t t0 = xtc_clock_mono();
	(void)arg;

	while (!xtc_atomic_load_i32(&g_pn_done, xtc_mo_seq_cst)) {
		if (xtc_clock_mono() - t0 > PREADN_BOUND_NS) {
			xtc_atomic_store_i32(&g_pn_timedout, 1, xtc_mo_seq_cst);
			(void)xtc_loop_stop(g_pn_loop);
			return;
		}
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
	}
}

static MunitResult
test_aio_preadn_inline(const MunitParameter p[], void *d)
{
	unsigned char blk[PREADN_BLK];
	char tmpdir[512], tmpl[600];
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio4_XXXXXX", tmpdir);
	g_pn_fd = mkstemp(tmpl);
	munit_assert_int(g_pn_fd, >=, 0);
	for (i = 0; i < PREADN_N; i++) {
		memset(blk, 'a' + i, sizeof blk);
		munit_assert_int((int)write(g_pn_fd, blk, sizeof blk), ==,
		    PREADN_BLK);
	}
	g_pn_rc = 1;
	xtc_atomic_store_i32(&g_pn_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pn_timedout, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&g_pn_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_pn_loop, preadn_reader, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_pn_loop, preadn_watchdog, NULL,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_pn_loop), ==, XTC_OK);
	/* A reader still parked would be freed under it: leak the loop. */
	munit_assert_int(xtc_atomic_load_i32(&g_pn_timedout, xtc_mo_seq_cst),
	    ==, 0);
	xtc_loop_destroy(g_pn_loop);
	close(g_pn_fd);
	unlink(tmpl);

	munit_assert_int(g_pn_rc, ==, XTC_OK);
	for (i = 0; i < PREADN_N; i++) {
		munit_assert_int64(g_pn_res[i], ==, PREADN_BLK);
		munit_assert_uchar(g_pn_buf[i][0], ==, 'a' + i);
		munit_assert_uchar(g_pn_buf[i][PREADN_BLK - 1], ==, 'a' + i);
	}
	return MUNIT_OK;
}

/*
 * Offloaded reads and writes of one descriptor, many at once: each must
 * move its own offset's bytes.  The pool ran a Windows pread as a seek
 * and then a _read of the CRT descriptor, whose one file pointer every
 * job shares, so a job read or wrote at another's offset and reported
 * the full count (davros report 60).  Each fiber writes then reads back
 * blocks of OFFS_BLK bytes, one batch of OFFS_N per fiber, with every
 * byte of block b equal to b, and the reads go through xtc_aio_preadn,
 * whose offload runs one pool job per request.
 */
#define OFFS_FIBERS 8
#define OFFS_N      8
#define OFFS_BLK    16384
#define OFFS_ROUNDS 8
static int g_offs_fd, g_offs_bad, g_offs_short;
static unsigned char g_offs_buf[OFFS_FIBERS][OFFS_N][OFFS_BLK];

static void
offs_fiber(void *arg)
{
	int f = (int)(intptr_t)arg, r, i, b;
	xtc_aio_req_t req[OFFS_N];
	size_t n;

	for (r = 0; r < OFFS_ROUNDS; r++) {
		/* Fiber f's blocks of this round, interleaved with the
		 * other fibers' so that neighbours run at once. */
		for (i = 0; i < OFFS_N; i++) {
			b = (r * OFFS_N + i) * OFFS_FIBERS + f;
			memset(g_offs_buf[f][i], b & 0xff, OFFS_BLK);
			n = 0;
			if (xtc_aio_pwrite(g_offs_fd, g_offs_buf[f][i], OFFS_BLK,
			    (int64_t)b * OFFS_BLK, &n) != XTC_OK || n != OFFS_BLK)
				xtc_atomic_fetch_add_i32(&g_offs_short, 1,
				    xtc_mo_seq_cst);
		}
		for (i = 0; i < OFFS_N; i++) {
			b = (r * OFFS_N + i) * OFFS_FIBERS + f;
			memset(&req[i], 0, sizeof req[i]);
			req[i].size = sizeof req[i];
			req[i].fd = g_offs_fd;
			req[i].buf = g_offs_buf[f][i];
			req[i].len = OFFS_BLK;
			req[i].off = (int64_t)b * OFFS_BLK;
			memset(g_offs_buf[f][i], 0xee, OFFS_BLK);
		}
		if (xtc_aio_preadn(req, OFFS_N) != XTC_OK) {
			xtc_atomic_fetch_add_i32(&g_offs_short, 1,
			    xtc_mo_seq_cst);
			continue;
		}
		for (i = 0; i < OFFS_N; i++) {
			b = (r * OFFS_N + i) * OFFS_FIBERS + f;
			if (req[i].res != OFFS_BLK)
				xtc_atomic_fetch_add_i32(&g_offs_short, 1,
				    xtc_mo_seq_cst);
			else if (g_offs_buf[f][i][0] != (b & 0xff) ||
			    g_offs_buf[f][i][OFFS_BLK - 1] != (b & 0xff))
				xtc_atomic_fetch_add_i32(&g_offs_bad, 1,
				    xtc_mo_seq_cst);
		}
	}
}

static MunitResult
test_aio_offload_offsets(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char tmpdir[512], path[600];
	int f;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(path, sizeof path, "%s/xtc_aio_offs_%d", tmpdir,
	    (int)getpid());
	munit_assert_int(xtc_fs_open(path, XTC_FS_READ | XTC_FS_WRITE |
	    XTC_FS_CREATE | XTC_FS_TRUNC, &g_offs_fd), ==, XTC_OK);
	xtc_atomic_store_i32(&g_offs_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_offs_short, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_set_aio_offload(loop, 1), ==, XTC_OK);
	for (f = 0; f < OFFS_FIBERS; f++)
		munit_assert_int(xtc_proc_spawn(loop, offs_fiber,
		    (void *)(intptr_t)f, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_fs_close(g_offs_fd), ==, XTC_OK);
	(void)xtc_fs_unlink(path);

	munit_logf(MUNIT_LOG_INFO, "%d short, %d wrong of %d blocks",
	    xtc_atomic_load_i32(&g_offs_short, xtc_mo_seq_cst),
	    xtc_atomic_load_i32(&g_offs_bad, xtc_mo_seq_cst),
	    OFFS_FIBERS * OFFS_ROUNDS * OFFS_N);
	munit_assert_int(xtc_atomic_load_i32(&g_offs_short, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_offs_bad, xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

#if !defined(_WIN32)
/*
 * An offset past 4 GiB reaches the system call whole.  Where off_t was 32
 * bits (a 32-bit Linux build without _FILE_OFFSET_BITS) the library cast
 * it, so the write landed on the low 32 bits of its offset and returned
 * XTC_OK.  The file is sparse.  Not on Windows: NTFS would write the 4 GiB
 * of zeros, and the offset there is not an off_t.
 */
#define FAR_LOW  ((int64_t)4096)
#define FAR_HIGH (((int64_t)4 << 30) + FAR_LOW)

struct far_ctx {
	int fd;
	int bad;            /* calls that failed or moved a short count */
	char low[2][4];     /* what FAR_LOW holds after each far write */
	char high[2][4];
};

static void
far_proc(void *arg)
{
	struct far_ctx *c = arg;
	size_t n = 0;

	c->bad += xtc_aio_pwrite(c->fd, "AAAA", 4, FAR_LOW, &n) != XTC_OK ||
	    n != 4;
	c->bad += xtc_aio_pwrite(c->fd, "BBBB", 4, FAR_HIGH, &n) != XTC_OK ||
	    n != 4;
	c->bad += xtc_aio_pread(c->fd, c->low[0], 4, FAR_LOW, &n) != XTC_OK ||
	    n != 4;
	c->bad += xtc_aio_pread(c->fd, c->high[0], 4, FAR_HIGH, &n) != XTC_OK ||
	    n != 4;
	/* The blocking calls make the same cast. */
	c->bad += xtc_fs_pwrite(c->fd, "CCCC", 4, FAR_HIGH, &n) != XTC_OK ||
	    n != 4;
	c->bad += xtc_fs_pread(c->fd, c->low[1], 4, FAR_LOW, &n) != XTC_OK ||
	    n != 4;
	c->bad += xtc_fs_pread(c->fd, c->high[1], 4, FAR_HIGH, &n) != XTC_OK ||
	    n != 4;
}

static MunitResult
run_far_offset(int force_offload)
{
	xtc_loop_t *loop = NULL;
	struct far_ctx c;
	char tmpdir[512], path[600];
	int64_t size = -1, cut = -1;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(path, sizeof path, "%s/xtc_aio_far_%d", tmpdir, (int)getpid());
	munit_assert_int(xtc_fs_open(path, XTC_FS_READ | XTC_FS_WRITE |
	    XTC_FS_CREATE | XTC_FS_TRUNC, &c.fd), ==, XTC_OK);

	__xtc_aio_force_offload(force_offload);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, far_proc, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	__xtc_aio_force_offload(0);

	(void)xtc_fs_fsize(c.fd, &size);
	(void)xtc_fs_ftruncate(c.fd, FAR_HIGH + 1);
	(void)xtc_fs_fsize(c.fd, &cut);
	munit_assert_int(xtc_fs_close(c.fd), ==, XTC_OK);
	(void)xtc_fs_unlink(path);

	munit_assert_int(c.bad, ==, 0);
	munit_assert_memory_equal(4, c.low[0], "AAAA");
	munit_assert_memory_equal(4, c.high[0], "BBBB");
	munit_assert_memory_equal(4, c.low[1], "AAAA");
	munit_assert_memory_equal(4, c.high[1], "CCCC");
	munit_assert_int64(size, ==, FAR_HIGH + 4);
	munit_assert_int64(cut, ==, FAR_HIGH + 1);
	return MUNIT_OK;
}

static MunitResult
test_aio_far_offset(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_far_offset(0);
}

static MunitResult
test_aio_far_offset_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_far_offset(1);
}
#endif

#if defined(_WIN32)
/*
 * The same blocks through a descriptor whose handle was opened with
 * FILE_FLAG_OVERLAPPED and has been associated with the loop's
 * completion port by one native read.  An offloaded ReadFile or
 * WriteFile on it may answer ERROR_IO_PENDING, and unless the pool
 * job's own event has its low bit set Windows also queues the
 * completion to the port, where the loop takes the job's stack
 * OVERLAPPED for one of its own and crashes.  xtc_fs_open never opens
 * a handle overlapped, so /aio/offload_offsets cannot reach this.
 */
#define OVL_BYTES ((int64_t)OFFS_FIBERS * OFFS_N * OFFS_ROUNDS * OFFS_BLK)
static xtc_loop_t *g_ovl_loop;
static int g_ovl_native;

static void
ovl_first(void *arg)
{
	size_t n = 0;
	int f;
	(void)arg;

	if (xtc_aio_pread(g_offs_fd, g_offs_buf[0][0], OFFS_BLK, 0, &n) ==
	    XTC_OK)
		g_ovl_native = (int)n;
	(void)xtc_loop_set_aio_offload(g_ovl_loop, 1);
	for (f = 0; f < OFFS_FIBERS; f++)
		(void)xtc_proc_spawn(g_ovl_loop, offs_fiber,
		    (void *)(intptr_t)f, NULL, NULL);
}

static MunitResult
test_aio_offload_overlapped(const MunitParameter p[], void *d)
{
	char tmpdir[512], path[600];
	LARGE_INTEGER sz;
	HANDLE h;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(path, sizeof path, "%s/xtc_aio_ovl_%d", tmpdir,
	    (int)getpid());
	h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	    CREATE_ALWAYS, FILE_FLAG_OVERLAPPED, NULL);
	munit_assert_true(h != INVALID_HANDLE_VALUE);
	/* Sized first, so the native read has bytes to read and no write
	 * extends the file (an extending write never pends). */
	sz.QuadPart = OVL_BYTES;
	munit_assert_true(SetFilePointerEx(h, sz, NULL, FILE_BEGIN));
	munit_assert_true(SetEndOfFile(h));
	g_offs_fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
	munit_assert_int(g_offs_fd, >=, 0);
	xtc_atomic_store_i32(&g_offs_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_offs_short, 0, xtc_mo_seq_cst);
	g_ovl_native = -1;

	munit_assert_int(xtc_loop_create(&g_ovl_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_ovl_loop, ovl_first, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_ovl_loop), ==, XTC_OK);
	xtc_loop_destroy(g_ovl_loop);
	munit_assert_int(xtc_fs_close(g_offs_fd), ==, XTC_OK);
	(void)xtc_fs_unlink(path);

	munit_logf(MUNIT_LOG_INFO, "native %d; %d short, %d wrong of %d",
	    g_ovl_native, xtc_atomic_load_i32(&g_offs_short, xtc_mo_seq_cst),
	    xtc_atomic_load_i32(&g_offs_bad, xtc_mo_seq_cst),
	    OFFS_FIBERS * OFFS_ROUNDS * OFFS_N);
	munit_assert_int(g_ovl_native, ==, OFFS_BLK);
	munit_assert_int(xtc_atomic_load_i32(&g_offs_short, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_offs_bad, xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}
#endif

/*
 * A failed op returns XTC_E_SYS(errno), native and offloaded alike.  An
 * op on fd -1 fails with EBADF; through 2.1 it returned -EBADF, which is
 * XTC_E_VERSION ("version mismatch").  NB: not a just-closed fd -- the
 * loop's ring and eventfd would reuse its number, and the read would
 * wait on the loop's own eventfd forever.
 */
static int g_badfd_rc[3];
static void
badfd_proc(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char b[16];
	size_t n = 0;
	g_badfd_rc[0] = xtc_aio_pread(fd, b, sizeof b, 0, &n);
	g_badfd_rc[1] = xtc_aio_pwrite(fd, b, sizeof b, 0, &n);
	g_badfd_rc[2] = xtc_aio_fdatasync(fd);
}

static MunitResult
run_badfd(int force_offload)
{
	xtc_loop_t *loop = NULL;
	int fd = -1, i;

	__xtc_aio_force_offload(force_offload);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, badfd_proc, (void *)(intptr_t)fd,
	                     NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	__xtc_aio_force_offload(0);
	for (i = 0; i < 3; i++) {
		munit_assert_int(g_badfd_rc[i], ==, XTC_E_SYS(EBADF));
		munit_assert_int(xtc_err_errno(g_badfd_rc[i]), ==, EBADF);
		munit_assert_not_null(strstr(xtc_strerror(g_badfd_rc[i]),
		    "system error: "));
	}
	/* Also off a loop (the inline path). */
	munit_assert_int(xtc_aio_fsync(fd), ==, XTC_E_SYS(EBADF));
	return MUNIT_OK;
}

static MunitResult
test_aio_badfd(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_badfd(0);
}

static MunitResult
test_aio_badfd_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_badfd(1);
}

#if defined(__linux__)
/*
 * xtc_aio_fallocate and xtc_aio_sync_range from a fiber (2.9): grow a
 * file by 1 MiB without writing it, allocate past the end without moving
 * the size, punch a hole in written bytes, then start and wait for a
 * range's write-back.  A peer fiber must run meanwhile.  A file system
 * without the mode (tmpfs has no hole on old kernels) answers
 * EOPNOTSUPP, which the test accepts for that step only.
 */
struct space_ctx {
	int fd;
	const char *dir, *file;              /* tmpdir and c.fd's path */
	int grow, keep, punch, range, wait;  /* the calls' results */
	int sdir, sdir_file, sdir_none, sdir_null;  /* xtc_aio_sync_dir */
	int bad[5];
	int64_t size_grow, size_keep;        /* fstat after each */
	int64_t blocks_keep;
	int zeros;                           /* the punched range reads 0 */
};

static void
space_proc(void *arg)
{
	struct space_ctx *c = arg;
	unsigned char buf[4096];
	struct stat st;
	size_t n = 0;
	int i;

	xtc_yield();
	c->grow = xtc_aio_fallocate(c->fd, 0, 1 << 20, 0);
	c->size_grow = fstat(c->fd, &st) == 0 ? (int64_t)st.st_size : -1;
	c->keep = xtc_aio_fallocate(c->fd, 1 << 20, 1 << 20,
	    XTC_AIO_FALLOC_KEEP_SIZE);
	c->size_keep = fstat(c->fd, &st) == 0 ? (int64_t)st.st_size : -1;
	c->blocks_keep = (int64_t)st.st_blocks * 512;
	memset(buf, 0xAB, sizeof buf);
	(void)xtc_aio_pwrite(c->fd, buf, sizeof buf, 8192, &n);
	c->punch = xtc_aio_fallocate(c->fd, 8192, 4096,
	    XTC_AIO_FALLOC_PUNCH_HOLE);
	memset(buf, 0x11, sizeof buf);
	c->zeros = xtc_aio_pread(c->fd, buf, sizeof buf, 8192, &n) == XTC_OK &&
	    n == sizeof buf;
	for (i = 0; i < (int)sizeof buf; i++)
		if (buf[i] != 0)
			c->zeros = 0;
	(void)xtc_aio_pwrite(c->fd, buf, sizeof buf, 0, &n);
	c->range = xtc_aio_sync_range(c->fd, 0, 4096, 0);
	c->wait = xtc_aio_sync_range(c->fd, 0, 0, XTC_AIO_RANGE_WAIT);
	c->bad[0] = xtc_aio_fallocate(-1, 0, 4096, 0);
	c->bad[1] = xtc_aio_fallocate(c->fd, 0, 0, 0);
	c->bad[2] = xtc_aio_fallocate(c->fd, -1, 4096, 0);
	c->bad[3] = xtc_aio_fallocate(c->fd, 0, 4096, 0x80);
	c->bad[4] = xtc_aio_sync_range(c->fd, 0, 4096, 0x80);
	c->sdir = xtc_aio_sync_dir(c->dir);
	c->sdir_file = xtc_aio_sync_dir(c->file);
	c->sdir_none = xtc_aio_sync_dir("/nonexistent-xtc-sync-dir");
	c->sdir_null = xtc_aio_sync_dir(NULL);
	c->wait = c->wait == 0 && xtc_atomic_load_i32(&g_peer_ran,
	    xtc_mo_seq_cst) ? 0 : -1;
}

static MunitResult
run_space(int force_offload)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a, b;
	struct space_ctx c;
	char tmpdir[512], tmpl[600];
	int i;

	__xtc_aio_force_offload(force_offload);
	memset(&c, 0, sizeof c);
	xtc_atomic_store_i32(&g_peer_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio_space_XXXXXX", tmpdir);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);
	c.dir = tmpdir;
	c.file = tmpl;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, &b), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, space_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(c.fd);
	unlink(tmpl);
	__xtc_aio_force_offload(0);

	munit_assert_int(c.grow, ==, 0);
	munit_assert_int(c.size_grow, ==, 1 << 20);
	munit_assert_int(c.keep, ==, 0);
	munit_assert_int(c.size_keep, ==, 1 << 20);
	munit_assert_int(c.blocks_keep, >=, 2 << 20);
	if (c.punch != XTC_E_SYS(EOPNOTSUPP)) {
		munit_assert_int(c.punch, ==, 0);
		munit_assert_int(c.zeros, ==, 1);
	}
	munit_assert_int(c.range, ==, 0);
	munit_assert_int(c.wait, ==, 0);
	munit_assert_int(c.sdir, ==, 0);
	munit_assert_int(c.sdir_file, ==, XTC_E_SYS(ENOTDIR));
	munit_assert_int(c.sdir_none, ==, XTC_E_SYS(ENOENT));
	munit_assert_int(c.sdir_null, ==, XTC_E_SYS(EINVAL));
	for (i = 0; i < 5; i++)
		munit_assert_int(c.bad[i], ==, XTC_E_SYS(EINVAL));
	return MUNIT_OK;
}

static MunitResult
test_aio_space(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_space(0);
}

static MunitResult
test_aio_space_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_space(1);
}

/*
 * xtc_aio_submitn (2.9): a group commit's [write LINK, fdatasync] and an
 * independent read in one call, then a chain whose write cannot complete
 * (a write to a read-only descriptor) so the sync linked behind it is
 * cancelled, and every bad argument (a linked read or write longer than
 * XTC_AIO_MAX_LEN among them: it could never move all its bytes).
 * Native on io_uring (one submit for the batch); the offload run takes
 * the pool path.
 */
struct submitn_ctx {
	int fd, rofd;
	int rc, rc2;
	int64_t res[3], res2[2];
	int bad[7];
	int match;
};

static void
submitn_proc(void *arg)
{
	struct submitn_ctx *c = arg;
	static unsigned char out[4096], in[4096];
	xtc_aio_req_t r[3] = { XTC_AIO_REQ_INIT, XTC_AIO_REQ_INIT,
	    XTC_AIO_REQ_INIT };
	xtc_aio_req_t q[2] = { XTC_AIO_REQ_INIT, XTC_AIO_REQ_INIT };
	xtc_aio_req_t old = XTC_AIO_REQ_INIT;
	size_t n = 0;
	int i;

	for (i = 0; i < (int)sizeof out; i++)
		out[i] = (unsigned char)(i * 13 + 1);
	(void)xtc_aio_pwrite(c->fd, out, sizeof out, 8192, &n);
	r[0].op = XTC_AIO_OP_WRITE;
	r[0].fd = c->fd;
	r[0].buf = out;
	r[0].len = sizeof out;
	r[0].off = 0;
	r[0].flags = XTC_AIO_LINK;
	r[1].op = XTC_AIO_OP_FDATASYNC;
	r[1].fd = c->fd;
	r[2].op = XTC_AIO_OP_READ;
	r[2].fd = c->fd;
	r[2].buf = in;
	r[2].len = sizeof in;
	r[2].off = 8192;
	c->rc = xtc_aio_submitn(r, 3, 0);
	for (i = 0; i < 3; i++)
		c->res[i] = r[i].res;
	c->match = memcmp(in, out, sizeof in) == 0;

	q[0] = r[0];
	q[0].fd = c->rofd;            /* EBADF: not open for writing */
	q[1] = r[1];
	c->rc2 = xtc_aio_submitn(q, 2, 0);
	c->res2[0] = q[0].res;
	c->res2[1] = q[1].res;

	c->bad[0] = xtc_aio_submitn(NULL, 1, 0);
	c->bad[1] = xtc_aio_submitn(r, 1, 1);           /* call flags */
	c->bad[2] = xtc_aio_submitn(r, 1, 0);           /* LINK on the last */
	q[0] = r[2];
	q[0].op = 9;
	c->bad[3] = xtc_aio_submitn(q, 1, 0);
	q[0] = r[2];
	q[0].flags = 0x80;
	c->bad[4] = xtc_aio_submitn(q, 1, 0);
	old.size = offsetof(xtc_aio_req_t, op);       /* ends at res */
	old.fd = c->fd;
	c->bad[5] = xtc_aio_submitn(&old, 1, 0);
	q[0] = r[0];                                  /* linked, too long */
	q[0].len = XTC_AIO_MAX_LEN + 1;
	q[1] = r[1];
	c->bad[6] = xtc_aio_submitn(q, 2, 0);
}

static MunitResult
run_submitn(int force_offload)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	struct submitn_ctx c;
	char tmpdir[512], tmpl[600];
	int i;

	__xtc_aio_force_offload(force_offload);
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio_submitn_XXXXXX", tmpdir);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);
	c.rofd = open(tmpl, O_RDONLY);
	munit_assert_int(c.rofd, >=, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, submitn_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(c.rofd);
	close(c.fd);
	unlink(tmpl);
	__xtc_aio_force_offload(0);

	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int((int)c.res[0], ==, 4096);
	munit_assert_int((int)c.res[1], ==, 0);
	munit_assert_int((int)c.res[2], ==, 4096);
	munit_assert_int(c.match, ==, 1);
	munit_assert_int(c.rc2, ==, XTC_OK);
	munit_assert_int((int)c.res2[0], ==, XTC_E_SYS(EBADF));
	munit_assert_int((int)c.res2[1], ==, XTC_E_SYS(ECANCELED));
	for (i = 0; i < 7; i++)
		munit_assert_int(c.bad[i], ==, XTC_E_INVAL);
	return MUNIT_OK;
}

static MunitResult
test_aio_submitn(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_submitn(0);
}

static MunitResult
test_aio_submitn_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_submitn(1);
}

/* xtc_fs_fadvise: each advice on a file, the bad arguments, and a pipe
 * (the kernel's ESPIPE comes back in the system-error band). */
static MunitResult
test_fs_fadvise(const MunitParameter p[], void *d)
{
	char tmpdir[512], tmpl[600];
	int fd, pfd[2], a;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_fadv_XXXXXX", tmpdir);
	fd = mkstemp(tmpl);
	munit_assert_int(fd, >=, 0);
	for (a = XTC_FS_ADVICE_NORMAL; a <= XTC_FS_ADVICE_DONTNEED; a++)
		munit_assert_int(xtc_fs_fadvise(fd, 0, 0, a), ==, XTC_OK);
	munit_assert_int(xtc_fs_fadvise(fd, 0, 0, 5), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_fadvise(fd, -1, 0, 0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_fadvise(-1, 0, 0, 0), ==, XTC_E_INVAL);
	munit_assert_int(pipe(pfd), ==, 0);
	munit_assert_int(xtc_fs_fadvise(pfd[0], 0, 0,
	    XTC_FS_ADVICE_SEQUENTIAL), ==, XTC_E_SYS(ESPIPE));
	close(pfd[0]);
	close(pfd[1]);
	close(fd);
	unlink(tmpl);
	return MUNIT_OK;
}
#endif

#if !defined(_WIN32)
/* xtc_aio_open_fd's descriptor, or its error: the shape the assertions
 * below compare, one int for both. */
static int
open_fd(const char *path, uint32_t flags)
{
	int fd = -1, rc = xtc_aio_open_fd(path, flags, &fd);

	return rc == XTC_OK ? fd : rc;
}

/*
 * The namespace ops (2.4): a checkpoint store's cycle -- create a
 * temporary file, write it, rename it into place, list the directory,
 * stat the result, unlink it -- from a fiber, with a peer fiber that
 * must run meanwhile.  Native on io_uring (OPENAT/STATX/RENAMEAT/
 * UNLINKAT), on the blocking pool elsewhere and when forced.
 */
struct ns_ctx {
	char dir[600];
	int open_fd, wrote, renamed, unlinked, stat_rc, lstat_rc, nofollow;
	int dir_rc, n_names, names_ok, enoent, fifo_fd, fifo_wr;
	int dang_fd, dang_made;
	xtc_fs_stat_t st, lst;
};

static void
ns_proc(void *arg)
{
	struct ns_ctx *c = arg;
	char tmp[700], fin[700], lnk[700], fifo[700], dang[700], dtgt[700];
	char *names = NULL;
	const char *n2;
	size_t n = 0;
	int rc;

	snprintf(tmp, sizeof tmp, "%s/ckpt.tmp", c->dir);
	snprintf(fin, sizeof fin, "%s/ckpt.0", c->dir);
	snprintf(lnk, sizeof lnk, "%s/ckpt.link", c->dir);
	snprintf(fifo, sizeof fifo, "%s/ckpt.fifo", c->dir);
	xtc_yield();
	c->open_fd = open_fd(tmp, XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_EXCL);
	if (c->open_fd < 0)
		return;
	rc = xtc_aio_pwrite(c->open_fd, "hdr!", 4, 0, &n);
	c->wrote = rc == XTC_OK ? (int)n : rc;
	(void)xtc_aio_fsync(c->open_fd);
	(void)xtc_fs_close(c->open_fd);
	c->renamed = xtc_aio_rename(tmp, fin);
	c->st.size = sizeof c->st;
	c->stat_rc = xtc_aio_stat(fin, 0, &c->st);
	if (symlink(fin, lnk) != 0)
		return;
	c->lst.size = sizeof c->lst;
	c->lstat_rc = xtc_aio_stat(lnk, XTC_FS_NOFOLLOW, &c->lst);
	c->nofollow = open_fd(lnk, XTC_FS_READ | XTC_FS_NOFOLLOW);
	/* A FIFO open never blocks, NONBLOCK or not, on io_uring and the
	 * pool alike: no writer reads as EOF, no reader is ENXIO. */
	(void)mkfifo(fifo, 0600);
	c->fifo_fd = open_fd(fifo, XTC_FS_READ);
	if (c->fifo_fd >= 0)
		(void)xtc_fs_close(c->fifo_fd);
	c->fifo_wr = open_fd(fifo, XTC_FS_WRITE);
	/* CREATE through a dangling symlink creates its target. */
	snprintf(dang, sizeof dang, "%s/ckpt.dang", c->dir);
	snprintf(dtgt, sizeof dtgt, "%s/ckpt.tgt", c->dir);
	if (symlink(dtgt, dang) != 0)
		return;
	c->dang_fd = open_fd(dang, XTC_FS_WRITE | XTC_FS_CREATE);
	if (c->dang_fd >= 0)
		(void)xtc_fs_close(c->dang_fd);
	c->dang_made = access(dtgt, F_OK) == 0;
	(void)unlink(dang);
	(void)unlink(dtgt);
	c->dir_rc = xtc_aio_dir_read(c->dir, &names, &c->n_names);
	/* Sorted bytewise: ckpt.0 < ckpt.fifo < ckpt.link. */
	n2 = names;
	c->names_ok = names != NULL && c->n_names == 3 &&
	    strcmp(n2, "ckpt.0") == 0 &&
	    strcmp(n2 += strlen(n2) + 1, "ckpt.fifo") == 0 &&
	    strcmp(n2 += strlen(n2) + 1, "ckpt.link") == 0;
	xtc_free(names);
	(void)xtc_aio_unlink(lnk);
	(void)xtc_aio_unlink(fifo);
	c->unlinked = xtc_aio_unlink(fin);
	c->enoent = xtc_aio_unlink(fin);
}

static MunitResult
run_ns(int force_offload)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	struct ns_ctx c;
	char tmpdir[512];
	int fd;

	__xtc_aio_force_offload(force_offload);
	memset(&c, 0, sizeof c);
	xtc_atomic_store_i32(&g_peer_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(c.dir, sizeof c.dir, "%s/xtc_aions_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(c.dir, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_unlink(c.dir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(c.dir), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ns_proc, &c, &o, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	__xtc_aio_force_offload(0);
	(void)xtc_fs_rmdir(c.dir);

	munit_assert_int(c.open_fd, >=, 0);
	munit_assert_int(c.wrote, ==, 4);
	munit_assert_int(c.renamed, ==, 0);
	munit_assert_int(c.stat_rc, ==, 0);
	munit_assert_int64(c.st.bytes, ==, 4);
	munit_assert_int64(c.st.kind, ==, XTC_FS_KIND_REGULAR);
	munit_assert_int(c.lstat_rc, ==, 0);
	munit_assert_int64(c.lst.kind, ==, XTC_FS_KIND_SYMLINK);
	munit_assert_int(c.nofollow, ==, XTC_E_SYS(ELOOP));
	munit_assert_int(c.fifo_fd, >=, 0);
	munit_assert_int(c.fifo_wr, ==, XTC_E_SYS(ENXIO));
	munit_assert_int(c.dang_fd, >=, 0);
	munit_assert_int(c.dang_made, ==, 1);
	munit_assert_int(c.dir_rc, ==, XTC_OK);
	munit_assert_int(c.names_ok, ==, 1);
	munit_assert_int(c.unlinked, ==, 0);
	munit_assert_int(c.enoent, ==, XTC_E_SYS(ENOENT));
	munit_assert_int(xtc_atomic_load_i32(&g_peer_ran, xtc_mo_seq_cst), ==,
	    1);
	/* Off a loop: the same ops run inline. */
	munit_assert_int(xtc_aio_unlink(c.dir), ==, XTC_E_SYS(ENOENT));
	fd = -7;
	munit_assert_int(xtc_aio_open_fd(NULL, 0, &fd), ==, XTC_E_SYS(EINVAL));
	munit_assert_int(xtc_aio_open_fd(c.dir, 0, NULL), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_aio_open_fd(c.dir, 0, &fd), ==,
	    XTC_E_SYS(ENOENT));
	munit_assert_int(fd, ==, -7);   /* written only on XTC_OK */
	return MUNIT_OK;
}

static MunitResult
test_aio_ns(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_ns(0);
}

static MunitResult
test_aio_ns_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_ns(1);
}

#if defined(__linux__)
#include <signal.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define LEASE_HOLD_MS 600

/*
 * An open of a file another process holds a read lease on (F_SETLEASE,
 * as Samba and knfsd take): a write open waits for the lease break.  The
 * non-blocking attempt fails EAGAIN; with the caller's NONBLOCK that is
 * the result, without it xtc_aio_open_fd waits on the pool, parked, and does
 * not spin a CPU.  The lease holder gives the lease up after
 * LEASE_HOLD_MS, well inside lease-break-time.
 */
static char g_lfile[700];
static int g_lnb, g_lfsnb, g_lfd = -2;
static int64_t g_lnb_ns, g_lwait_ns, g_lsys_us;

static int64_t
sys_us(void)
{
	struct rusage ru;
	(void)getrusage(RUSAGE_SELF, &ru);
	return (int64_t)ru.ru_stime.tv_sec * 1000000 + ru.ru_stime.tv_usec;
}

static void
lease_proc(void *arg)
{
	int64_t t0, s0;
	int fd = -1;

	(void)arg;
	t0 = xtc_clock_mono();
	g_lnb = open_fd(g_lfile, XTC_FS_WRITE | XTC_FS_NONBLOCK);
	g_lfsnb = xtc_fs_open(g_lfile, XTC_FS_WRITE | XTC_FS_NONBLOCK, &fd);
	g_lnb_ns = xtc_clock_mono() - t0;
	s0 = sys_us();
	g_lfd = open_fd(g_lfile, XTC_FS_WRITE);
	g_lwait_ns = xtc_clock_mono() - t0;
	g_lsys_us = sys_us() - s0;
	if (g_lfd >= 0)
		(void)xtc_fs_close(g_lfd);
}

static MunitResult
run_lease(int force_offload)
{
	struct timespec hold = { 0, LEASE_HOLD_MS * 1000000L };
	xtc_loop_t *loop = NULL;
	char tmpdir[512];
	int p[2], fd, r = -1;
	pid_t child;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(g_lfile, sizeof g_lfile, "%s/xtc_lease_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(g_lfile, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(pipe(p), ==, 0);
	child = fork();
	munit_assert_int(child, >=, 0);
	if (child == 0) {
		(void)signal(SIGIO, SIG_IGN);
		fd = open(g_lfile, O_RDONLY);
		r = fcntl(fd, F_SETLEASE, F_RDLCK);
		if (write(p[1], &r, sizeof r) != (ssize_t)sizeof r)
			_exit(1);
		(void)nanosleep(&hold, NULL);
		_exit(0);
	}
	(void)close(p[1]);
	munit_assert_int(read(p[0], &r, sizeof r), ==, (int)sizeof r);
	(void)close(p[0]);
	if (r != 0) {
		(void)waitpid(child, NULL, 0);
		(void)unlink(g_lfile);
		return MUNIT_SKIP;   /* this file system takes no leases */
	}
	__xtc_aio_force_offload(force_offload);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, lease_proc, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	__xtc_aio_force_offload(0);
	(void)waitpid(child, NULL, 0);
	(void)unlink(g_lfile);

	munit_assert_int(g_lnb, ==, XTC_E_SYS(EAGAIN));
	munit_assert_int(g_lfsnb, ==, XTC_E_AGAIN);
	munit_assert_int64(g_lnb_ns, <, 200 * 1000000LL);
	munit_assert_int(g_lfd, >=, 0);
	munit_assert_int64(g_lwait_ns, >=, (LEASE_HOLD_MS - 200) * 1000000LL);
	/* A spin would burn most of the hold in system time. */
	munit_assert_int64(g_lsys_us, <, 100 * 1000);
	return MUNIT_OK;
}

static MunitResult
test_aio_ns_lease(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_lease(0);
}

static MunitResult
test_aio_ns_lease_offload(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_lease(1);
}
#endif

/*
 * A kill against xtc_aio_open_fd and xtc_aio_dir_read.  Either the call
 * does not return (it closed the fd or freed the names it had), or it
 * returns them intact.  Two shapes break the naive "kill pending, so
 * release" test, and both are run here:
 *   /ns_kill_race   victims on loop 0 open and list in a loop while a
 *                   killer on loop 1 (another OS thread) kills them; a
 *                   kill that lands after the victim's last park is
 *                   pending but not latched, and the mask leave alone
 *                   would return.  Native and forced offload.
 *   /ns_kill_masked the kill is latched in an enclosing mask (a bare
 *                   xtc_mask_enter, and xtc_bracket's acquire): nothing
 *                   unwinds at the op's leave, so the op must return
 *                   its fd and names, and the outer region releases them.
 * Each case also checks that no fd leaks.
 */
#include "xtc_exec.h"

#define KILL_VICTIMS 32

static char g_kfile[700], g_kdir[600];
static xtc_pid_t g_kvic[KILL_VICTIMS];
static int g_kbad_fd, g_kbad_names, g_kops;

static int
open_fds(void)
{
	int fd, n = 0;
	for (fd = 0; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			n++;
	return n;
}

/* One open and one directory read; count a dead fd or a NULL block
 * with names as a failure. */
static void
kill_ops(void)
{
	char *names;
	int fd, n;

	fd = open_fd(g_kfile, XTC_FS_READ);
	if (fd >= 0) {
		if (fcntl(fd, F_GETFD) == -1)
			xtc_atomic_fetch_add_i32(&g_kbad_fd, 1, xtc_mo_relaxed);
		else
			(void)close(fd);
	}
	if (xtc_aio_dir_read(g_kdir, &names, &n) == XTC_OK) {
		if (names == NULL && n > 0)
			xtc_atomic_fetch_add_i32(&g_kbad_names, 1,
			    xtc_mo_relaxed);
		xtc_free(names);
	}
	xtc_atomic_fetch_add_i32(&g_kops, 1, xtc_mo_relaxed);
}

static void
kill_victim(void *arg)
{
	(void)arg;
	for (;;)
		kill_ops();
}

static void
kill_killer(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < KILL_VICTIMS; i++) {
		xtc_proc_sleep(100000 + (int64_t)(xtc_rand_u64() % 2000000));
		(void)xtc_exit_pid(g_kvic[i], 9);
	}
}

static void
kill_setup(void)
{
	char tmpdir[512];
	int fd;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(g_kdir, sizeof g_kdir, "%s/xtc_aiokill_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(g_kdir, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_unlink(g_kdir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(g_kdir), ==, XTC_OK);
	snprintf(g_kfile, sizeof g_kfile, "%s/f", g_kdir);
	munit_assert_int(xtc_fs_open(g_kfile, XTC_FS_WRITE | XTC_FS_CREATE,
	    &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	g_kbad_fd = g_kbad_names = g_kops = 0;
}

static void
kill_teardown(void)
{
	(void)xtc_fs_unlink(g_kfile);
	(void)xtc_fs_rmdir(g_kdir);
}

static MunitResult
test_aio_ns_kill_race(const MunitParameter p[], void *d)
{
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	xtc_exec_t *e;
	int round, i, before;
	(void)p; (void)d;

	kill_setup();
	before = open_fds();
	eo.n_loops = 2;
	for (round = 0; round < 8; round++) {
		__xtc_aio_force_offload(round & 1);
		munit_assert_int(xtc_exec_create(&eo, &e), ==, XTC_OK);
		for (i = 0; i < KILL_VICTIMS; i++)
			munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0),
			    kill_victim, NULL, NULL, &g_kvic[i]), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1),
		    kill_killer, NULL, NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
		xtc_exec_destroy(e);
	}
	__xtc_aio_force_offload(0);
	kill_teardown();
	munit_assert_int(g_kops, >, 0);
	munit_assert_int(g_kbad_fd, ==, 0);
	munit_assert_int(g_kbad_names, ==, 0);
	munit_assert_int(open_fds(), ==, before);
	return MUNIT_OK;
}

/* The kill has latched in the victim's own mask before the ops run. */
static int g_kmask_fd = -2, g_kmask_names, g_kbrk_fd = -2, g_kbrk_rel;

static void
kill_masked_victim(void *arg)
{
	char *names = NULL;
	int fd, n = 0;
	(void)arg;

	(void)xtc_mask_enter();
	while (!xtc_cancel_requested())
		xtc_proc_sleep(1000000);
	fd = open_fd(g_kfile, XTC_FS_READ);
	g_kmask_fd = fd >= 0 && fcntl(fd, F_GETFD) != -1 ? 1 : 0;
	if (fd >= 0)
		(void)xtc_fs_close(fd);
	g_kmask_names = xtc_aio_dir_read(g_kdir, &names, &n) == XTC_OK &&
	    names != NULL && n == 1;
	xtc_free(names);
	(void)xtc_mask_leave();     /* the kill lands here */
	g_kmask_fd = -3;            /* not reached */
}

static int
kill_brk_acquire(void **res, void *ud)
{
	int fd;
	(void)ud;
	while (!xtc_cancel_requested())
		xtc_proc_sleep(1000000);
	fd = open_fd(g_kfile, XTC_FS_READ);
	g_kbrk_fd = fd >= 0 && fcntl(fd, F_GETFD) != -1 ? 1 : 0;
	if (fd < 0)
		return fd;
	*res = (void *)(intptr_t)fd;
	return XTC_OK;
}

static int
kill_brk_use(void *res, void *ud)
{
	(void)res; (void)ud;
	return XTC_OK;
}

static void
kill_brk_release(void *res, void *ud)
{
	(void)ud;
	g_kbrk_rel = close((int)(intptr_t)res) == 0;
}

static void
kill_brk_victim(void *arg)
{
	(void)arg;
	(void)xtc_bracket(kill_brk_acquire, kill_brk_use, kill_brk_release,
	    NULL);
}

static void
kill_one(void *arg)
{
	xtc_pid_t *v = arg;
	xtc_proc_sleep(5000000);
	(void)xtc_exit_pid(*v, 9);
}

static MunitResult
test_aio_ns_kill_masked(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t v1, v2;
	int before, off;
	(void)p; (void)d;

	kill_setup();
	before = open_fds();
	for (off = 0; off < 2; off++) {
		__xtc_aio_force_offload(off);
		g_kmask_fd = g_kbrk_fd = -2;
		g_kmask_names = g_kbrk_rel = 0;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, kill_masked_victim, NULL,
		    NULL, &v1), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, kill_brk_victim, NULL,
		    NULL, &v2), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, kill_one, &v1, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, kill_one, &v2, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		munit_assert_int(g_kmask_fd, ==, 1);
		munit_assert_int(g_kmask_names, ==, 1);
		munit_assert_int(g_kbrk_fd, ==, 1);
		munit_assert_int(g_kbrk_rel, ==, 1);
	}
	__xtc_aio_force_offload(0);
	kill_teardown();
	munit_assert_int(open_fds(), ==, before);
	return MUNIT_OK;
}
#endif

#if !defined(_WIN32)
/*
 * Directory watch (2.4): a fiber parked in xtc_fs_watch_wait wakes when
 * a peer fiber renames a file into the directory, times out when
 * nothing changes, and wakes once for a burst of five changes made
 * before it looked (they coalesce).
 */
struct watch_ctx {
	char dir[600];
	int rc_change, rc_quiet, rc_burst, rc_after, writer_done;
};

static void
watch_writer(void *arg)
{
	struct watch_ctx *c = arg;
	char a[700], b[700];
	int fd, i;

	(void)xtc_proc_sleep(20 * 1000 * 1000);   /* the waiter is parked */
	snprintf(a, sizeof a, "%s/x.tmp", c->dir);
	snprintf(b, sizeof b, "%s/x.0", c->dir);
	fd = open_fd(a, XTC_FS_WRITE | XTC_FS_CREATE);
	if (fd >= 0)
		(void)xtc_fs_close(fd);
	(void)xtc_aio_rename(a, b);
	(void)xtc_proc_sleep(250 * 1000 * 1000);
	/* A burst: five changes before the waiter looks again. */
	for (i = 0; i < 5; i++) {
		snprintf(a, sizeof a, "%s/y.%d", c->dir, i);
		fd = open_fd(a, XTC_FS_WRITE | XTC_FS_CREATE);
		if (fd >= 0)
			(void)xtc_fs_close(fd);
	}
	c->writer_done = 1;
}

static void
watch_waiter(void *arg)
{
	struct watch_ctx *c = arg;
	xtc_fs_watch_t *w = NULL;

	if (xtc_fs_watch_open(c->dir, &w) != XTC_OK)
		return;
	c->rc_change = xtc_fs_watch_wait(w, 2LL * 1000 * 1000 * 1000);
	/* The create, close and rename may straddle that wake: let the
	 * writer finish them and take what is left as one. */
	(void)xtc_proc_sleep(50 * 1000 * 1000);
	(void)xtc_fs_watch_wait(w, 0);
	c->rc_quiet = xtc_fs_watch_wait(w, 50LL * 1000 * 1000);
	while (!c->writer_done)
		(void)xtc_proc_sleep(10 * 1000 * 1000);
	c->rc_burst = xtc_fs_watch_wait(w, 2LL * 1000 * 1000 * 1000);
	c->rc_after = xtc_fs_watch_wait(w, 50LL * 1000 * 1000);
	xtc_fs_watch_close(w);
}

static MunitResult
test_fs_watch(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct watch_ctx c;
	char tmpdir[512], path[700];
	xtc_fs_watch_t *w = NULL;
	int fd, i;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(c.dir, sizeof c.dir, "%s/xtc_watch_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(c.dir, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_unlink(c.dir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(c.dir), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, watch_waiter, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, watch_writer, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(c.rc_change, ==, XTC_OK);
	munit_assert_int(c.rc_quiet, ==, XTC_E_TIMEDOUT);
	munit_assert_int(c.rc_burst, ==, XTC_OK);
	munit_assert_int(c.rc_after, ==, XTC_E_TIMEDOUT);   /* coalesced */

	/* Off a proc it blocks the thread, with the same answers. */
	munit_assert_int(xtc_fs_watch_open(c.dir, &w), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_wait(w, 10 * 1000 * 1000), ==,
	    XTC_E_TIMEDOUT);
	snprintf(path, sizeof path, "%s/x.0", c.dir);
	munit_assert_int(xtc_fs_unlink(path), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_wait(w, 1000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_fs_watch_close(w);
	munit_assert_int(xtc_fs_watch_open(path, &w), ==, XTC_E_NOTFOUND);
	for (i = 0; i < 5; i++) {
		snprintf(path, sizeof path, "%s/y.%d", c.dir, i);
		(void)xtc_fs_unlink(path);
	}
	munit_assert_int(xtc_fs_watch_open(tmpdir, NULL), ==, XTC_E_INVAL);

	/* The directory goes away: NOTFOUND, on every later wait too. */
	munit_assert_int(xtc_fs_watch_open(c.dir, &w), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(c.dir), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_wait(w, 1000LL * 1000 * 1000), ==,
	    XTC_E_NOTFOUND);
	munit_assert_int(xtc_fs_watch_wait(w, 300LL * 1000 * 1000), ==,
	    XTC_E_NOTFOUND);
	xtc_fs_watch_close(w);
	return MUNIT_OK;
}

/*
 * Watchers killed while parked in xtc_fs_watch_wait leak no fd: the
 * opener's exit frees the watches it did not close.  One more is closed
 * from another proc while its opener is still alive.
 */
#define WATCH_KILLED 8
static char g_wkdir[600];
static xtc_pid_t g_wk[WATCH_KILLED];
static xtc_fs_watch_t *g_wk_other;
static int g_wk_open;

static void
watch_killed(void *arg)
{
	xtc_fs_watch_t *w;
	(void)arg;
	if (xtc_fs_watch_open(g_wkdir, &w) != XTC_OK)
		return;
	g_wk_open++;
	(void)xtc_fs_watch_wait(w, -1);
}

static void
watch_lender(void *arg)
{
	(void)arg;
	if (xtc_fs_watch_open(g_wkdir, &g_wk_other) == XTC_OK)
		g_wk_open++;
	xtc_proc_sleep(40LL * 1000 * 1000);
}

static void
watch_killer(void *arg)
{
	int i;
	(void)arg;
	xtc_proc_sleep(20LL * 1000 * 1000);
	for (i = 0; i < WATCH_KILLED; i++)
		(void)xtc_exit_pid(g_wk[i], 3);
	xtc_fs_watch_close(g_wk_other);
}

static MunitResult
test_fs_watch_kill(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char tmpdir[512];
	int fd, i, before;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(g_wkdir, sizeof g_wkdir, "%s/xtc_wkill_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(g_wkdir, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_unlink(g_wkdir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(g_wkdir), ==, XTC_OK);
	g_wk_open = 0;
	before = open_fds();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < WATCH_KILLED; i++)
		munit_assert_int(xtc_proc_spawn(loop, watch_killed, NULL, NULL,
		    &g_wk[i]), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, watch_lender, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, watch_killer, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)xtc_fs_rmdir(g_wkdir);
	munit_assert_int(g_wk_open, ==, WATCH_KILLED + 1);
	munit_assert_int(open_fds(), ==, before);
	return MUNIT_OK;
}
#endif

#if defined(__linux__) && defined(SYS_cachestat)
/*
 * Large cached reads do not run on the loop thread.  On io_uring a
 * buffered read of page-cached data completes inside the submitting
 * enter, so with many of them in flight the loop thread did every copy
 * in turn and ran nothing else meanwhile (32 readers of 1 MiB moved a
 * third of what the blocking pool moves).  The loop now hands such a
 * read to io-wq when other reads are in flight on its ring.
 *
 * The test calibrates itself.  The cost of the copies on this host is
 * the thread CPU time of plain pread(2)s of the same bytes.  One fiber
 * then reads them one at a time (a lone read stays inline by design): if
 * that does not cost the loop thread at least half the copies, this file
 * system does not complete reads inline and the test skips.  Last,
 * LCR_FIBERS fibers read them with all their reads in flight together,
 * and the loop thread must spend less than 1.25 times the copies' cost.
 * Measured on 4-vCPU CI runners (2026-12), where the io-wq workers share
 * the loop thread's CPUs: inline it spent 1.65 to 3.8 times the copies
 * (it does every copy, and more), handed to io-wq 0.51 to 0.86 times
 * them, so a bound of half failed 32 of 54 runs there, and 1 of 3 runs
 * on a 32-vCPU host.
 */
#define LCR_FIBERS 16
#define LCR_ROUNDS 16
#define LCR_LEN    (1 << 20)

static int g_lcr_fd, g_lcr_bad;

static void
lcr_reader(void *arg)
{
	int first = (int)(intptr_t)arg, n = first < 0 ? LCR_FIBERS : 1;
	char *buf = malloc(LCR_LEN);
	size_t got = 0;
	int r, i;

	if (first < 0)
		first = 0;
	if (buf == NULL) {
		g_lcr_bad++;
		return;
	}
	for (r = 0; r < LCR_ROUNDS; r++)
		for (i = first; i < first + n; i++)
			if (xtc_aio_pread(g_lcr_fd, buf, LCR_LEN,
			    (int64_t)i * LCR_LEN, &got) != XTC_OK ||
			    got != LCR_LEN ||
			    buf[LCR_LEN - 1] != (char)('a' + i))
				g_lcr_bad++;
	free(buf);
}

static int64_t
lcr_cpu_ns(void)
{
	struct timespec t;

	munit_assert_int(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t), ==, 0);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* The thread CPU time (ns) of plain preads of every region, every round. */
static int64_t
lcr_copies(void)
{
	char *buf = malloc(LCR_LEN);
	int64_t t;
	int r, i;

	munit_assert_not_null(buf);
	t = lcr_cpu_ns();
	for (r = 0; r < LCR_ROUNDS; r++)
		for (i = 0; i < LCR_FIBERS; i++)
			munit_assert_int(pread(g_lcr_fd, buf, LCR_LEN,
			    (off_t)i * LCR_LEN), ==, LCR_LEN);
	t = lcr_cpu_ns() - t;
	free(buf);
	return t;
}

/* The loop thread's CPU time (ns) to run `fibers` lcr_readers. */
static int64_t
lcr_phase(int fibers)
{
	xtc_loop_t *loop = NULL;
	int64_t t;
	int i;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < fibers; i++)
		munit_assert_int(xtc_proc_spawn(loop, lcr_reader,
		    (void *)(intptr_t)(fibers == 1 ? -1 : i), NULL, NULL),
		    ==, XTC_OK);
	t = lcr_cpu_ns();
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	t = lcr_cpu_ns() - t;
	xtc_loop_destroy(loop);
	return t;
}

static MunitResult
test_aio_large_cached_reads(const MunitParameter p[], void *d)
{
	struct { uint64_t off, len; } range = { 0, 0 };
	uint64_t cs[5];
	char tmpdir[512], tmpl[600], *chunk;
	int64_t copies, one, many;
	int i;
	(void)p; (void)d;

	if (strcmp(xtc_io_backend_name(), "uring") != 0)
		return MUNIT_SKIP;   /* the inline completion is io_uring's */
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aiolcr_XXXXXX", tmpdir);
	g_lcr_fd = mkstemp(tmpl);
	munit_assert_int(g_lcr_fd, >=, 0);
	unlink(tmpl);
	chunk = malloc(LCR_LEN);
	munit_assert_not_null(chunk);
	for (i = 0; i < LCR_FIBERS; i++) {
		memset(chunk, 'a' + i, LCR_LEN);
		munit_assert_int(pwrite(g_lcr_fd, chunk, LCR_LEN,
		    (off_t)i * LCR_LEN), ==, LCR_LEN);
	}
	free(chunk);
	/* The change needs cachestat(2); where the kernel has none, or a
	 * filter refuses it, reads stay inline and there is nothing to test. */
	if (syscall(SYS_cachestat, (unsigned)g_lcr_fd, &range, cs, 0u) != 0) {
		close(g_lcr_fd);
		return MUNIT_SKIP;
	}
	g_lcr_bad = 0;
	copies = lcr_copies();
	one = lcr_phase(1);
	many = lcr_phase(LCR_FIBERS);
	close(g_lcr_fd);
	munit_assert_int(g_lcr_bad, ==, 0);
	munit_logf(MUNIT_LOG_INFO, "CPU: pread %lld us; loop thread, one at "
	    "a time %lld us, %d in flight %lld us", (long long)(copies / 1000),
	    (long long)(one / 1000), LCR_FIBERS, (long long)(many / 1000));
	if (one < copies / 2)
		return MUNIT_SKIP;   /* this file system does not read inline */
	/* Under TSan the loop thread's instrumented scheduling alone costs
	 * 0.66 of the copies (0.17 uninstrumented), so the bound would
	 * measure TSan: the reads ran, for its race checks; the bound does
	 * not apply. */
#if defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif
	munit_assert_llong(many, <, copies + copies / 4);
	return MUNIT_OK;
}
#endif

#if !defined(_WIN32)
/*
 * A watch takes no recovery slot of its opener: one proc holds
 * WATCH_MANY (more than the 16 recovery slots) at once, then opens
 * WATCH_MANY more and hands each to a worker proc that closes it.
 * Afterwards the opener's recovery registry still takes a record, no fd
 * is left open, and (under ASan) nothing leaks.
 */
#define WATCH_MANY 20
static char g_wmdir[600];
static int g_wm_held, g_wm_handed, g_wm_track;
static xtc_loop_t *g_wm_loop;

static void
watch_closer(void *arg)
{
	xtc_fs_watch_close(arg);
	g_wm_handed++;
}

static void
watch_many(void *arg)
{
	xtc_fs_watch_t *w[WATCH_MANY], *h;
	int i;

	(void)arg;
	for (i = 0; i < WATCH_MANY; i++)
		if (xtc_fs_watch_open(g_wmdir, &w[i]) != XTC_OK)
			break;
	g_wm_held = i;
	while (i-- > 0)
		xtc_fs_watch_close(w[i]);
	for (i = 0; i < WATCH_MANY; i++) {
		if (xtc_fs_watch_open(g_wmdir, &h) != XTC_OK)
			return;
		if (xtc_proc_spawn(g_wm_loop, watch_closer, h, NULL,
		    NULL) != XTC_OK) {
			xtc_fs_watch_close(h);
			return;
		}
		(void)xtc_proc_sleep(1000 * 1000);
	}
	g_wm_track = xtc_proc_recovery_track_fd(0);
	if (g_wm_track == XTC_OK)
		(void)xtc_proc_recovery_untrack_fd(0);
}

static MunitResult
test_fs_watch_many(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	char tmpdir[512];
	int fd, before;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(g_wmdir, sizeof g_wmdir, "%s/xtc_wmany_XXXXXX", tmpdir);
	munit_assert_int(xtc_fs_mkstemp(g_wmdir, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_unlink(g_wmdir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(g_wmdir), ==, XTC_OK);
	g_wm_held = g_wm_handed = 0;
	g_wm_track = -1;
	before = open_fds();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	g_wm_loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, watch_many, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)xtc_fs_rmdir(g_wmdir);
	munit_assert_int(g_wm_held, ==, WATCH_MANY);
	munit_assert_int(g_wm_handed, ==, WATCH_MANY);
	munit_assert_int(g_wm_track, ==, XTC_OK);
	munit_assert_int(open_fds(), ==, before);
	return MUNIT_OK;
}
#endif

static MunitTest tests[] = {
	{ "/roundtrip",         test_aio_roundtrip,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/roundtrip_offload", test_aio_roundtrip_offload, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/vec_roundtrip",     test_aiov_roundtrip,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/vec_roundtrip_offload", test_aiov_roundtrip_offload, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/vec_bounds",        test_aiov_bounds,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/far_offset",        test_aio_far_offset,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/far_offset_offload", test_aio_far_offset_offload, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ns",                test_aio_ns,                NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ns_offload",        test_aio_ns_offload,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if defined(__linux__)
	{ "/ns_lease",          test_aio_ns_lease,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ns_lease_offload",  test_aio_ns_lease_offload,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/ns_kill_race",      test_aio_ns_kill_race,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ns_kill_masked",    test_aio_ns_kill_masked,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fs_watch",          test_fs_watch,              NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fs_watch_kill",     test_fs_watch_kill,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fs_watch_many",     test_fs_watch_many,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
#if defined(__linux__) && defined(SYS_cachestat)
	{ "/large_cached_reads", test_aio_large_cached_reads, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/short_read",        test_aio_short_read,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/timer_churn",       test_aio_timer_churn,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_runs",         test_aio_busy_runs,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/preadn_inline",     test_aio_preadn_inline,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offload_offsets",   test_aio_offload_offsets,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if defined(_WIN32)
	{ "/offload_overlapped", test_aio_offload_overlapped, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/badfd",             test_aio_badfd,             NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/badfd_offload",     test_aio_badfd_offload,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/busy_wide",         test_aio_busy_wide,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_timer", test_aio_busy_served_timer, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_msg",   test_aio_busy_served_msg,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_yield", test_aio_busy_served_yield, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_hog",   test_aio_busy_served_hog,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_echo",         test_aio_busy_echo,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
#if defined(__linux__)
	{ "/space",             test_aio_space,             NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/space_offload",     test_aio_space_offload,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fadvise",           test_fs_fadvise,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/submitn",           test_aio_submitn,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/submitn_offload",   test_aio_submitn_offload,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/aio", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
