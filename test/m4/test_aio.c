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

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#if !defined(_WIN32)
#include <pthread.h>      /* /busy_wide: the waking thread */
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
	int   wrote;     /* bytes xtc_aio_pwrite returned */
	int   read;      /* bytes xtc_aio_pread returned */
	int   fsynced;   /* xtc_aio_fsync return */
	int   match;     /* read-back content matched */
	int   loop_ran;  /* a peer fiber ran while the I/O was outstanding */
};

static atomic_int g_peer_ran;

/* A peer fiber that simply records it got to run -- proof the loop kept
 * scheduling while the aio fiber's I/O was in flight. */
static void
peer_proc(void *arg)
{
	(void)arg;
	atomic_store(&g_peer_ran, 1);
}

static void
aio_proc(void *arg)
{
	struct aio_ctx *c = arg;
	unsigned char *out = malloc(AIO_LEN);
	unsigned char *in = malloc(AIO_LEN);
	int i;

	if (out == NULL || in == NULL) { free(out); free(in); return; }
	for (i = 0; i < AIO_LEN; i++) out[i] = (unsigned char)(i * 7 + 3);

	/* yield once so the peer proc is scheduled too. */
	xtc_yield();

	c->wrote   = xtc_aio_pwrite(c->fd, out, AIO_LEN, 0);
	c->fsynced = xtc_aio_fsync(c->fd);
	memset(in, 0, AIO_LEN);
	c->read    = xtc_aio_pread(c->fd, in, AIO_LEN, 0);
	c->match   = (c->read == AIO_LEN && memcmp(in, out, AIO_LEN) == 0);
	c->loop_ran = atomic_load(&g_peer_ran);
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
	atomic_store(&g_peer_ran, 0);
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(tmpl, sizeof tmpl, "%s/xtc_aio_XXXXXX", tmpdir);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, &b), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, aio_proc, &c, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);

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
	int i;

	for (i = 0; i < (int)sizeof w0; i++) w0[i] = (unsigned char)(i + 1);
	for (i = 0; i < (int)sizeof w1; i++) w1[i] = (unsigned char)(i * 3 + 5);
	for (i = 0; i < (int)sizeof w2; i++) w2[i] = (unsigned char)(i * 5 + 9);
	wv[0].iov_base = w0; wv[0].iov_len = sizeof w0;
	wv[1].iov_base = w1; wv[1].iov_len = sizeof w1;
	wv[2].iov_base = w2; wv[2].iov_len = sizeof w2;

	xtc_yield();   /* let the peer run while the I/O is outstanding */

	c->wrote = xtc_aio_pwritev(c->fd, wv, 3, 0);
	(void)xtc_aio_fdatasync(c->fd);

	memset(r0, 0, sizeof r0); memset(r1, 0, sizeof r1);
	memset(r2, 0, sizeof r2);
	rv[0].iov_base = r0; rv[0].iov_len = sizeof r0;
	rv[1].iov_base = r1; rv[1].iov_len = sizeof r1;
	rv[2].iov_base = r2; rv[2].iov_len = sizeof r2;
	c->rd = xtc_aio_preadv(c->fd, rv, 3, 0);

	/* Flatten both sides and compare the whole 4096-byte stream. */
	memcpy(flat_w, w0, sizeof w0);
	memcpy(flat_w + 1000, w1, sizeof w1);
	memcpy(flat_w + 3000, w2, sizeof w2);
	memcpy(flat_r, r0, sizeof r0);
	memcpy(flat_r + 2048, r1, sizeof r1);
	memcpy(flat_r + 3072, r2, sizeof r2);
	c->match = (c->wrote == 4096 && c->rd == 4096 &&
	    memcmp(flat_w, flat_r, 4096) == 0);
	c->loop_ran = atomic_load(&g_peer_ran);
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
	atomic_store(&g_peer_ran, 0);
	c.fd = mkstemp(tmpl);
	munit_assert_int(c.fd, >=, 0);

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, NULL, &o, &b), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, vec_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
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

/* Out-of-range iovcnt / NULL iov are rejected (bounded submission). */
static struct vec_ctx g_badv;
static void
badv_proc(void *arg)
{
	struct vec_ctx *c = arg;
	struct iovec v = { (void *)"x", 1 };
	c->wrote = xtc_aio_pwritev(c->fd, &v, 0, 0);    /* iovcnt < 1 */
	c->rd = xtc_aio_pwritev(c->fd, NULL, 1, 0);     /* NULL iov */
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
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, badv_proc, &g_badv, &o, &a),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	close(g_badv.fd);
	unlink(tmpl);

	munit_assert_int(g_badv.wrote, <, 0);   /* iovcnt 0 rejected */
	munit_assert_int(g_badv.rd, <, 0);      /* NULL iov rejected */
	return MUNIT_OK;
}
#endif /* !_WIN32 -- vectored AIO */

/* A short read at EOF returns the partial count, not an error. */
static struct aio_ctx g_eof;
static void
eof_proc(void *arg)
{
	struct aio_ctx *c = arg;
	unsigned char buf[256];
	c->read = xtc_aio_pread(c->fd, buf, sizeof buf, 0);  /* file is 10 bytes */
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

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, eof_proc, &g_eof, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	close(g_eof.fd);
	unlink(tmpl);

	munit_assert_int(g_eof.read, ==, 10);       /* partial count, no error */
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
static atomic_int g_churn_done, g_churn_wrote;
static int64_t    g_churn_start;

static void
churn_spinner(void *arg)
{
	int64_t t0;
	(void)arg;
	while (!atomic_load(&g_churn_done) &&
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
	memset(buf, 0x5a, sizeof buf);
	for (i = 0; i < CHURN_WRITES &&
	    xtc_clock_mono() - g_churn_start < CHURN_BOUND_NS; i++)
		if (xtc_aio_pwrite(fd, buf, (uint32_t)sizeof buf,
		    (int64_t)i * (int64_t)sizeof buf) == (int)sizeof buf)
			atomic_fetch_add(&g_churn_wrote, 1);
	atomic_store(&g_churn_done, 1);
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
	atomic_store(&g_churn_done, 0);
	atomic_store(&g_churn_wrote, 0);
	g_churn_start = xtc_clock_mono();

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_spinner, NULL, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_spinner, NULL, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, churn_writer, &fd, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	took = xtc_clock_mono() - g_churn_start;
	close(fd);
	unlink(tmpl);

	munit_logf(MUNIT_LOG_INFO, "%d of %d writes in %lld ms",
	    atomic_load(&g_churn_wrote), CHURN_WRITES,
	    (long long)(took / 1000000));
	munit_assert_int(atomic_load(&g_churn_wrote), ==, CHURN_WRITES);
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

	c->bad += xtc_aio_pwrite(c->fd, "AAAA", 4, FAR_LOW) != 4;
	c->bad += xtc_aio_pwrite(c->fd, "BBBB", 4, FAR_HIGH) != 4;
	c->bad += xtc_aio_pread(c->fd, c->low[0], 4, FAR_LOW) != 4;
	c->bad += xtc_aio_pread(c->fd, c->high[0], 4, FAR_HIGH) != 4;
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
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, far_proc, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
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
 * long, which takes it up to 9 runs.  On the second pass the loop has a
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
	(void)arg;
	memset(buf, 0x5a, sizeof buf);
	for (i = 0; i < BUSY_STEPS && ok; i++)
		ok = xtc_aio_pwrite(g_busy_fd, buf, (uint32_t)sizeof buf,
		    (int64_t)i * (int64_t)sizeof buf) == (int)sizeof buf;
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
		munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
		if (g_busy_budget)
			xtc_yield_set_budget(loop, BUSY_RUN_NS);
		munit_assert_int(xtc_proc_spawn(loop, busy_compute, loop, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		(void)xtc_loop_fini(loop);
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
 *           computing fiber queued ahead of it, two runs each.  The
 *           computing fiber asks for the wake, so that the proc has
 *           parked by then (this line does not store a wake that comes
 *           before the park), and its run lasts until the wake is made.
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
static int g_wide_left, g_wide_runs, g_wide_at;
static int g_wide_pipe[WIDE_PIPES][2];
static xtc_pid_t g_wide_pid;
static int g_wide_bad, g_wide_waits;
static atomic_int g_wide_wake, g_wide_stop;

static void
wide_compute(void *arg)
{
	int64_t t0, start = xtc_clock_mono();
	(void)arg;
	while (g_wide_left > 0 && xtc_clock_mono() - start < BUSY_BOUND_NS) {
		t0 = xtc_clock_mono();
		if (g_wide_waits) {
			g_wide_waits = 0;
			atomic_store(&g_wide_wake, 1);
		}
		while (xtc_clock_mono() - t0 < BUSY_RUN_NS ||
		    (atomic_load(&g_wide_wake) &&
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
	while (!atomic_load(&g_wide_stop)) {
		if (atomic_load(&g_wide_wake)) {
			(void)xtc_proc_wake(g_wide_pid);
			atomic_store(&g_wide_wake, 0);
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
	g_wide_pid = xtc_self();
	for (i = 0; i < WIDE_STEPS; i++) {
		g_wide_waits = 1;
		rev = 0;
		if (xtc_proc_wait_fd(g_wide_pipe[0][0], XTC_IO_READABLE, -1,
		    &rev) != XTC_OK || rev != 0)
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
	int i;
	if (posix_memalign(&b, 4096, 4096) != 0) {
		g_wide_bad++;
		wide_done();
		return;
	}
	memset(b, 0x5a, 4096);
	for (i = 0; i < WIDE_STEPS; i++)
		if (xtc_aio_pwrite(g_wide_fd, b, 4096, off) != 4096)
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
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wide_compute, NULL, NULL, NULL),
	    ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(loop, fn, (void *)(intptr_t)i,
		    NULL, NULL), ==, XTC_OK);
	if (extra != NULL)
		munit_assert_int(xtc_proc_spawn(loop, extra, NULL, NULL, NULL),
		    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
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

	atomic_store(&g_wide_stop, 0);
	atomic_store(&g_wide_wake, 0);
	munit_assert_int(pthread_create(&waker, NULL, wide_waker, NULL), ==, 0);
	runs = wide_run(wide_sleeper, 1, NULL);
	atomic_store(&g_wide_stop, 1);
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
 * A loop that polls while events of its last poll are still queued adds
 * more than it has served, and they wait for all of them.
 *
 * Counted in requests that start while the sleeper's timer is due or the
 * message is under way, so a slow host does not matter.  With requests of
 * 1 ms each run is as long as one after which a yield makes the loop poll.
 *
 * In the last case of /busy_served_msg a plain thread also sends a third
 * proc a message every 2 ms.  The wakes of other threads must not change
 * when the loop polls: the message would wait for a batch of requests.
 *
 * In /busy_served_yield each request is two runs of 2 ms with a yield
 * between them.  The loop polls after a long run that yields, and a timer
 * must not wait for every ready connection then.  Messages have no bound
 * here, and their count is only printed: on a loop where each request
 * computes for that long and yields a message does wait for many of them (a
 * stated limit, docs/KNOWN_ISSUES.md), so that is not a property to hold.
 */
#define SERVED_CONNS  64
#define SERVED_STEPS  10
static int64_t g_sv_work, g_sv_due;
static int g_sv_left, g_sv_late, g_sv_bad, g_sv_kind;
static xtc_pid_t g_sv_ping, g_sv_pong;
enum { SERVED_PLAIN, SERVED_YIELD, SERVED_SENT };
static xtc_atomic_pid_t g_sv_third;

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

/* SERVED_SENT: the third proc, and the thread that sends to it. */
static void
served_third(void *arg)
{
	void *m;
	size_t n;
	(void)arg;
	xtc_atomic_pid_store(&g_sv_third, xtc_self());
	while (g_sv_left > 0)
		if (xtc_recv(&m, &n, 20 * 1000 * 1000) == XTC_OK)
			xtc_free(m);
}

static void *
served_sender(void *arg)
{
	xtc_pid_t pid;
	(void)arg;
	while (!atomic_load(&g_wide_stop)) {
		pid = xtc_atomic_pid_load(&g_sv_third);
		if (!xtc_pid_is_none(pid))
			(void)xtc_send(pid, "x", 1);
		(void)usleep(2000);
	}
	return NULL;
}

static void
served_sleeper(void *arg)
{
	int i;
	(void)arg;
	(void)xtc_proc_sleep(5 * 1000 * 1000);   /* all have run once */
	for (i = 0; i < SERVED_STEPS; i++) {
		g_sv_due = xtc_clock_mono() + 1000 * 1000;
		(void)xtc_proc_sleep(1000 * 1000);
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

/* Ten timers, or ten messages with a reply, beside requests of work_ns.
 * They may wait for max requests in all; -1: no bound. */
static void
served_case(int kind, int msg, int64_t work_ns, int max)
{
	xtc_loop_t *loop;
	pthread_t sender;
	int i;

	g_sv_kind = kind;
	g_sv_work = work_ns;
	g_sv_left = 1;
	g_sv_due = g_sv_late = g_sv_bad = 0;
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	for (i = 0; i < SERVED_CONNS; i++) {
		munit_assert_int(pipe(g_wide_pipe[i]), ==, 0);
		munit_assert_int((int)write(g_wide_pipe[i][1], "x", 1), ==, 1);
		munit_assert_int(xtc_proc_spawn(loop, served_conn,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	}
	if (kind == SERVED_SENT) {
		xtc_atomic_pid_store(&g_sv_third, XTC_PID_NONE);
		atomic_store(&g_wide_stop, 0);
		munit_assert_int(xtc_proc_spawn(loop, served_third, NULL, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(pthread_create(&sender, NULL, served_sender,
		    NULL), ==, 0);
	}
	if (msg)
		munit_assert_int(xtc_proc_spawn(loop, served_pong, NULL, NULL,
		    &g_sv_pong), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, msg ? served_ping :
	    served_sleeper, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (kind == SERVED_SENT) {
		atomic_store(&g_wide_stop, 1);
		munit_assert_int(pthread_join(sender, NULL), ==, 0);
	}
	(void)xtc_loop_fini(loop);
	for (i = 0; i < SERVED_CONNS; i++) {
		close(g_wide_pipe[i][0]);
		close(g_wide_pipe[i][1]);
	}
	munit_logf(MUNIT_LOG_INFO, "%d us: %d %s waited for %d requests",
	    (int)(g_sv_work / 1000), SERVED_STEPS,
	    msg ? "messages with a reply" : "timers", g_sv_late);
	munit_assert_int(g_sv_left, ==, 0);
	munit_assert_int(g_sv_bad, ==, 0);
	if (max >= 0)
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
	served_case(SERVED_SENT, 1, 1000 * 1000, 32);
	return MUNIT_OK;
}

static MunitResult
test_aio_busy_served_yield(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	served_case(SERVED_YIELD, 0, 2000 * 1000, 200);
	served_case(SERVED_YIELD, 1, 2000 * 1000, -1);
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
#endif
	{ "/short_read",        test_aio_short_read,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/timer_churn",       test_aio_timer_churn,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_runs",         test_aio_busy_runs,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/busy_wide",         test_aio_busy_wide,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_timer", test_aio_busy_served_timer, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_msg",   test_aio_busy_served_msg,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/busy_served_yield", test_aio_busy_served_yield, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/aio", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
