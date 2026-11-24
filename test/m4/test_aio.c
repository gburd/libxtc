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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>     /* mkfifo */

#include "munit.h"
#include "xtc.h"
#include "xtc_fs.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_aio.h"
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
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, badv_proc, &g_badv, &o, &a),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	close(g_badv.fd);
	unlink(tmpl);

	munit_assert_int(g_badv.wrote, ==, XTC_E_SYS(EINVAL)); /* iovcnt 0 */
	munit_assert_int(g_badv.rd, ==, XTC_E_SYS(EINVAL));    /* NULL iov */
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

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, eof_proc, &g_eof, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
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
	memset(buf, 0x5a, sizeof buf);
	for (i = 0; i < CHURN_WRITES &&
	    xtc_clock_mono() - g_churn_start < CHURN_BOUND_NS; i++)
		if (xtc_aio_pwrite(fd, buf, (uint32_t)sizeof buf,
		    (int64_t)i * (int64_t)sizeof buf) == (int)sizeof buf)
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
	g_badfd_rc[0] = xtc_aio_pread(fd, b, sizeof b, 0);
	g_badfd_rc[1] = xtc_aio_pwrite(fd, b, sizeof b, 0);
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

#if !defined(_WIN32)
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
	int dir_rc, n_names, names_ok, enoent, fifo_fd;
	xtc_fs_stat_t st, lst;
};

static void
ns_proc(void *arg)
{
	struct ns_ctx *c = arg;
	char tmp[700], fin[700], lnk[700], fifo[700];
	char *names = NULL;
	const char *n2;

	snprintf(tmp, sizeof tmp, "%s/ckpt.tmp", c->dir);
	snprintf(fin, sizeof fin, "%s/ckpt.0", c->dir);
	snprintf(lnk, sizeof lnk, "%s/ckpt.link", c->dir);
	snprintf(fifo, sizeof fifo, "%s/ckpt.fifo", c->dir);
	xtc_yield();
	c->open_fd = xtc_aio_open(tmp, XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_EXCL);
	if (c->open_fd < 0)
		return;
	c->wrote = xtc_aio_pwrite(c->open_fd, "hdr!", 4, 0);
	(void)xtc_aio_fsync(c->open_fd);
	(void)xtc_fs_close(c->open_fd);
	c->renamed = xtc_aio_rename(tmp, fin);
	c->st.size = sizeof c->st;
	c->stat_rc = xtc_aio_stat(fin, 0, &c->st);
	if (symlink(fin, lnk) != 0)
		return;
	c->lst.size = sizeof c->lst;
	c->lstat_rc = xtc_aio_stat(lnk, XTC_FS_NOFOLLOW, &c->lst);
	c->nofollow = xtc_aio_open(lnk, XTC_FS_READ | XTC_FS_NOFOLLOW);
	(void)mkfifo(fifo, 0600);
	c->fifo_fd = xtc_aio_open(fifo, XTC_FS_READ | XTC_FS_NONBLOCK);
	if (c->fifo_fd >= 0)
		(void)xtc_fs_close(c->fifo_fd);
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
	munit_assert_int(c.dir_rc, ==, XTC_OK);
	munit_assert_int(c.names_ok, ==, 1);
	munit_assert_int(c.unlinked, ==, 0);
	munit_assert_int(c.enoent, ==, XTC_E_SYS(ENOENT));
	munit_assert_int(xtc_atomic_load_i32(&g_peer_ran, xtc_mo_seq_cst), ==,
	    1);
	/* Off a loop: the same ops run inline. */
	munit_assert_int(xtc_aio_unlink(c.dir), ==, XTC_E_SYS(ENOENT));
	munit_assert_int(xtc_aio_open(NULL, 0), ==, XTC_E_SYS(EINVAL));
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
	fd = xtc_aio_open(a, XTC_FS_WRITE | XTC_FS_CREATE);
	if (fd >= 0)
		(void)xtc_fs_close(fd);
	(void)xtc_aio_rename(a, b);
	(void)xtc_proc_sleep(250 * 1000 * 1000);
	/* A burst: five changes before the waiter looks again. */
	for (i = 0; i < 5; i++) {
		snprintf(a, sizeof a, "%s/y.%d", c->dir, i);
		fd = xtc_aio_open(a, XTC_FS_WRITE | XTC_FS_CREATE);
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
	munit_assert_int(c.rc_quiet, ==, XTC_E_AGAIN);
	munit_assert_int(c.rc_burst, ==, XTC_OK);
	munit_assert_int(c.rc_after, ==, XTC_E_AGAIN);   /* coalesced */

	/* Off a proc it blocks the thread, with the same answers. */
	munit_assert_int(xtc_fs_watch_open(c.dir, &w), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_wait(w, 10 * 1000 * 1000), ==,
	    XTC_E_AGAIN);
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
	(void)xtc_fs_rmdir(c.dir);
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
	{ "/ns",                test_aio_ns,                NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ns_offload",        test_aio_ns_offload,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fs_watch",          test_fs_watch,              NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/short_read",        test_aio_short_read,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/timer_churn",       test_aio_timer_churn,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/badfd",             test_aio_badfd,             NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/badfd_offload",     test_aio_badfd_offload,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/aio", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
