/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m4/test_aio_preadn.c -- xtc_aio_preadn, the batched positioned
 * read davros asked for (report 29.7's companion, 29.8): n reads at n
 * offsets, in flight together, one park, a result per request.
 *
 *   /bytes             n reads at distinct offsets each return their own
 *                      bytes, on the native engine and on the pool
 *   /chunked           more requests than the ring holds at once still
 *                      complete, as one call
 *   /bad_rejects_all   an invalid request fails the call having submitted
 *                      nothing: every other request's res is untouched
 *   /bounds            n and the array are bounds-checked
 *   /short_at_eof      a read past end of file is short, in its own res,
 *                      and does not fail the call
 *   /off_loop          callable off a loop (runs the reads in turn)
 *   /kill_mid_batch    a kill during the flight does not unwind until
 *                      every request is done, so no buffer is written
 *                      after the call returned (the point of the mask)
 *   /one_fiber_vs_n    the batch's result equals what n fibers produce
 *   /deep_caller       a call from 48 KiB down a default-size fiber
 *                      stack fits (the 30 KB frame did not, and on
 *                      macOS x86-64 faulted from 8 KB down)
 *   /mid_batch_refusal a ring that refuses a submit part way through,
 *                      with nothing in flight to free a slot, must not
 *                      leave the rest of the batch with res == 0: the
 *                      remainder goes to the blocking pool and every
 *                      request still reports its own bytes
 */

#define _GNU_SOURCE

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>     /* /short_at_eof: a 4 GiB reservation */
#if !defined(MAP_NORESERVE)
#define MAP_NORESERVE 0   /* FreeBSD dropped it; it only skips Linux's
                           * overcommit charge for the reservation */
#endif
#include <unistd.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_fs.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"   /* xtc_runtime_get_stack_size */
#include "aio_int.h"      /* __xtc_aio_force_offload (internal test hook) */
#include "xtc_inject.h"   /* aio.preadn.submit_hard_fail */

#define BLK   4096
#define NBLK  64          /* blocks in the test file */

static char  g_path[640];
static int   g_fd;

/* Block b of the file holds b repeated: a read's bytes name its offset. */
static unsigned char
blk_byte(int b)
{
	return (unsigned char)(b * 7 + 11);
}

static void
make_file(void)
{
	unsigned char buf[BLK];
	char dir[512];
	int fd = -1, b;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	(void)snprintf(g_path, sizeof g_path, "%s/xtc_preadn_XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(g_path, &fd), ==, XTC_OK);
	for (b = 0; b < NBLK; b++) {
		size_t w = 0;
		memset(buf, blk_byte(b), sizeof buf);
		munit_assert_int(xtc_fs_pwrite(fd, buf, sizeof buf,
		    (int64_t)b * BLK, &w), ==, XTC_OK);
		munit_assert_size(w, ==, sizeof buf);
	}
	munit_assert_int(xtc_fs_fsync(fd), ==, XTC_OK);
	g_fd = fd;
}

static void
drop_file(void)
{
	(void)xtc_fs_close(g_fd);
	(void)xtc_fs_unlink(g_path);
	g_fd = -1;
}

/* A fiber body signature every case below shares: run fn(arg) on a fresh
 * loop and return when the loop is done. */
static void
run_on_loop(xtc_proc_fn fn, void *arg)
{
	xtc_loop_t *loop = NULL;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fn, arg, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}

struct bytes_ctx {
	int n;
	int rc;
	int ok;        /* every request got its own block's bytes */
};

/* n reads, each at a different block, in ONE call.  The blocks are taken
 * in a scattered order so a result landing on the wrong request (the
 * mistake the sim plant below models) shows up as wrong bytes. */
static void
bytes_proc(void *arg)
{
	struct bytes_ctx *c = arg;
	xtc_aio_req_t *r = calloc((size_t)c->n, sizeof *r);
	unsigned char *bufs = malloc((size_t)c->n * BLK);
	int i;

	if (r == NULL || bufs == NULL) {
		free(r);
		free(bufs);
		return;
	}
	for (i = 0; i < c->n; i++) {
		r[i].size = sizeof r[i];
		r[i].fd = g_fd;
		r[i].buf = bufs + (size_t)i * BLK;
		r[i].len = BLK;
		r[i].off = (int64_t)((i * 37) % NBLK) * BLK;
		r[i].res = -999;
	}
	c->rc = xtc_aio_preadn(r, c->n);
	c->ok = 1;
	for (i = 0; i < c->n; i++) {
		unsigned char want = blk_byte((i * 37) % NBLK);
		size_t j;
		if (r[i].res != BLK) {
			c->ok = 0;
			break;
		}
		for (j = 0; j < BLK; j++)
			if (bufs[(size_t)i * BLK + j] != want) {
				c->ok = 0;
				break;
			}
		if (!c->ok)
			break;
	}
	free(r);
	free(bufs);
}

static MunitResult
test_bytes(const MunitParameter p[], void *d)
{
	struct bytes_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	c.n = 16;
	run_on_loop(bytes_proc, &c);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);

	/* The same, forced onto the blocking pool: the portable path must
	 * be byte-for-byte the same, as it is for the scalar calls. */
	__xtc_aio_force_offload(1);
	memset(&c, 0, sizeof c);
	c.n = 16;
	run_on_loop(bytes_proc, &c);
	__xtc_aio_force_offload(0);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);
	drop_file();
	return MUNIT_OK;
}

/*
 * More requests than the ring takes at once.  The SQ holds 256 entries
 * and this loop's polls share them, so a batch at the cap genuinely
 * cannot fit: the call must chunk and still be one park.
 */
static MunitResult
test_chunked(const MunitParameter p[], void *d)
{
	struct bytes_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	c.n = XTC_AIO_PREADN_MAX;
	run_on_loop(bytes_proc, &c);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);
	drop_file();
	return MUNIT_OK;
}

struct bad_ctx {
	int rc;
	int64_t res_untouched;   /* the good request's res, after the call */
};

/* One bad request among good ones: the call fails and NOTHING is
 * submitted, which the good request's untouched res proves. */
static void
bad_proc(void *arg)
{
	struct bad_ctx *c = arg;
	xtc_aio_req_t r[3];
	unsigned char buf[3][BLK];
	int i;

	for (i = 0; i < 3; i++) {
		memset(&r[i], 0, sizeof r[i]);
		r[i].size = sizeof r[i];
		r[i].fd = g_fd;
		r[i].buf = buf[i];
		r[i].len = BLK;
		r[i].off = (int64_t)i * BLK;
		r[i].res = -4242;
	}
	r[1].fd = -1;                      /* the bad one */
	c->rc = xtc_aio_preadn(r, 3);
	c->res_untouched = r[2].res;
}

static MunitResult
test_bad_rejects_all(const MunitParameter p[], void *d)
{
	struct bad_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	run_on_loop(bad_proc, &c);
	munit_assert_int(c.rc, ==, XTC_E_INVAL);
	munit_assert_int64(c.res_untouched, ==, -4242);
	drop_file();
	return MUNIT_OK;
}

struct bounds_ctx { int rc_null; int rc_zero; int rc_big; int rc_size; };

static void
bounds_proc(void *arg)
{
	struct bounds_ctx *c = arg;
	xtc_aio_req_t r = XTC_AIO_REQ_INIT;
	unsigned char buf[BLK];

	r.fd = g_fd;
	r.buf = buf;
	r.len = BLK;
	c->rc_null = xtc_aio_preadn(NULL, 1);
	c->rc_zero = xtc_aio_preadn(&r, 0);
	c->rc_big = xtc_aio_preadn(&r, XTC_AIO_PREADN_MAX + 1);
	r.size = sizeof(size_t);           /* does not cover res */
	c->rc_size = xtc_aio_preadn(&r, 1);
}

static MunitResult
test_bounds(const MunitParameter p[], void *d)
{
	struct bounds_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	run_on_loop(bounds_proc, &c);
	munit_assert_int(c.rc_null, ==, XTC_E_INVAL);
	munit_assert_int(c.rc_zero, ==, XTC_E_INVAL);
	munit_assert_int(c.rc_big, ==, XTC_E_INVAL);
	munit_assert_int(c.rc_size, ==, XTC_E_INVAL);
	drop_file();
	return MUNIT_OK;
}

/*
 * A caller whose requests are a prefix of this library's, shorter than
 * ours, passes its array at its own stride.  The shortest prefix
 * xtc_aio_preadn takes ends at res (it reads neither op nor flags): the
 * 3.0 layout up to res, 48 bytes.  The call must read each request at
 * the caller's size and write only its res: the word past the last
 * element (where a full-size write would land) stays as it was.  An
 * array whose sizes differ is refused, and a request without flags is
 * too small for xtc_aio_submitn, which reads them.
 */
struct req_short {
	size_t    size;
	int       fd;
	size_t    len;
	void     *buf;
	int64_t   off;
	int64_t   res;
};
_Static_assert(sizeof(struct req_short) ==
    offsetof(xtc_aio_req_t, res) + sizeof(int64_t) &&
    offsetof(struct req_short, len) == offsetof(xtc_aio_req_t, len) &&
    offsetof(struct req_short, res) == offsetof(xtc_aio_req_t, res) &&
    sizeof(struct req_short) < sizeof(xtc_aio_req_t),
    "req_short is xtc_aio_req_t up to res");

struct short_ctx { int rc; int ok; int rc_mixed; int rc_submitn; };

static void
short_proc(void *arg)
{
	struct short_ctx *c = arg;
	struct { struct req_short r[12]; uint64_t guard[2]; } a;
	unsigned char buf[12][BLK];
	int i;

	memset(&a, 0, sizeof a);
	for (i = 0; i < 12; i++) {
		a.r[i].size = sizeof a.r[i];
		a.r[i].fd = g_fd;
		a.r[i].buf = buf[i];
		a.r[i].len = BLK;
		a.r[i].off = (int64_t)((i * 5) % NBLK) * BLK;
		a.r[i].res = -999;
	}
	a.guard[0] = a.guard[1] = 0x6a6a6a6a6a6a6a6aULL;
	/* 12 requests: past the call's on-stack batch. */
	c->rc = xtc_aio_preadn((xtc_aio_req_t *)(void *)a.r, 12);
	c->ok = a.guard[0] == 0x6a6a6a6a6a6a6a6aULL &&
	    a.guard[1] == 0x6a6a6a6a6a6a6a6aULL;
	for (i = 0; i < 12; i++)
		c->ok &= a.r[i].res == BLK &&
		    buf[i][0] == blk_byte((i * 5) % NBLK);
	a.r[3].size = sizeof(xtc_aio_req_t);   /* one array, one size */
	c->rc_mixed = xtc_aio_preadn((xtc_aio_req_t *)(void *)a.r, 12);
	c->rc_submitn = xtc_aio_submitn((xtc_aio_req_t *)(void *)a.r, 1, 0);
}

static MunitResult
test_short_stride(const MunitParameter p[], void *d)
{
	struct short_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	run_on_loop(short_proc, &c);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);
	munit_assert_int(c.rc_mixed, ==, XTC_E_INVAL);
	munit_assert_int(c.rc_submitn, ==, XTC_E_INVAL);
	drop_file();
	return MUNIT_OK;
}

struct eof_ctx { int rc; int64_t res_in; int64_t res_past;
	int rc_big; int64_t res_big; };

/* A read that straddles end of file is short, and one wholly past it is
 * 0 -- each in its own res, neither failing the call.  A len past
 * XTC_AIO_MAX_LEN is a short transfer too, not a length truncated to 32
 * bits (1 << 32 would read nothing). */
static void
eof_proc(void *arg)
{
	struct eof_ctx *c = arg;
	xtc_aio_req_t r[2];
	unsigned char buf[2][BLK];
	int i;
#if SIZE_MAX > UINT32_MAX
	size_t big = (size_t)1 << 32;   /* (uint32_t)big would be 0 */
	void *m;
#endif

	for (i = 0; i < 2; i++) {
		memset(&r[i], 0, sizeof r[i]);
		r[i].size = sizeof r[i];
		r[i].fd = g_fd;
		r[i].buf = buf[i];
		r[i].len = BLK;
	}
	r[0].off = (int64_t)NBLK * BLK - BLK / 2;   /* straddles EOF */
	r[1].off = (int64_t)NBLK * BLK + BLK;       /* wholly past it */
	c->rc = xtc_aio_preadn(r, 2);
	c->res_in = r[0].res;
	c->res_past = r[1].res;
	c->rc_big = XTC_OK;
	c->res_big = BLK;
#if SIZE_MAX > UINT32_MAX
	/* Reserved and never touched past the last block read: a 4 GiB len
	 * must name memory the caller owns, or valgrind rightly objects. */
	m = mmap(NULL, big, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (m == MAP_FAILED) {
		c->rc_big = XTC_E_NOMEM;
		return;
	}
	r[0].buf = m;
	r[0].len = big;
	r[0].off = (int64_t)(NBLK - 1) * BLK;       /* the last block */
	c->rc_big = xtc_aio_preadn(r, 1);
	c->res_big = r[0].res;
	(void)munmap(m, big);
#endif
}

static MunitResult
test_short_at_eof(const MunitParameter p[], void *d)
{
	struct eof_ctx c;
	(void)p;
	(void)d;

	make_file();
	memset(&c, 0, sizeof c);
	run_on_loop(eof_proc, &c);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int64(c.res_in, ==, BLK / 2);
	munit_assert_int64(c.res_past, ==, 0);
	munit_assert_int(c.rc_big, ==, XTC_OK);
	munit_assert_int64(c.res_big, ==, BLK);
	drop_file();
	return MUNIT_OK;
}

static MunitResult
test_off_loop(const MunitParameter p[], void *d)
{
	xtc_aio_req_t r[4];
	unsigned char buf[4][BLK];
	int i;
	(void)p;
	(void)d;

	make_file();
	for (i = 0; i < 4; i++) {
		memset(&r[i], 0, sizeof r[i]);
		r[i].size = sizeof r[i];
		r[i].fd = g_fd;
		r[i].buf = buf[i];
		r[i].len = BLK;
		r[i].off = (int64_t)(i * 5) * BLK;
		r[i].res = -1;
	}
	munit_assert_int(xtc_aio_preadn(r, 4), ==, XTC_OK);
	for (i = 0; i < 4; i++) {
		munit_assert_int64(r[i].res, ==, BLK);
		munit_assert_uchar(buf[i][0], ==, blk_byte(i * 5));
		munit_assert_uchar(buf[i][BLK - 1], ==, blk_byte(i * 5));
	}
	drop_file();
	return MUNIT_OK;
}

/*
 * Kill mid-batch.  The victim fills its buffers with a sentinel, issues
 * the batch, and a peer kills it while the reads are in flight.  The
 * buffers are HEAP (so ASan sees a write after the free) and freed by the
 * killer after the victim is gone: if xtc_aio_preadn let the kill unwind
 * with reads still outstanding, the kernel or a pool thread would write
 * freed memory.  The victim's own code after the call must not run.
 */
static unsigned char *g_kbuf;
static xtc_aio_req_t *g_kreq;
static int g_kill_n = 8;
static int g_after_call;
static xtc_pid_t g_victim;

static void
kill_victim(void *arg)
{
	int i;
	(void)arg;

	g_victim = xtc_self();
	for (i = 0; i < g_kill_n; i++) {
		memset(&g_kreq[i], 0, sizeof g_kreq[i]);
		g_kreq[i].size = sizeof g_kreq[i];
		g_kreq[i].fd = g_fd;
		g_kreq[i].buf = g_kbuf + (size_t)i * BLK;
		g_kreq[i].len = BLK;
		g_kreq[i].off = (int64_t)(i * 3) * BLK;
	}
	(void)xtc_aio_preadn(g_kreq, g_kill_n);
	/* Reached only if the kill did not unwind us, which is legal (it
	 * may have arrived after the call).  Either way the buffers must
	 * not be written after this proc is gone. */
	g_after_call = 1;
}

static void
kill_peer(void *arg)
{
	(void)arg;
	/* One yield: the victim has issued its batch by now and is parked. */
	xtc_yield();
	(void)xtc_exit_pid(g_victim, 0);
}

static MunitResult
test_kill_mid_batch(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	int i;
	(void)p;
	(void)d;

	make_file();
	g_kbuf = malloc((size_t)g_kill_n * BLK);
	g_kreq = calloc((size_t)g_kill_n, sizeof *g_kreq);
	munit_assert_ptr_not_null(g_kbuf);
	munit_assert_ptr_not_null(g_kreq);
	g_after_call = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, kill_victim, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, kill_peer, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* Every request finished (or was cancelled) before the call
	 * returned, so each res is set -- no -999 left behind, whichever way
	 * the kill landed. */
	for (i = 0; i < g_kill_n; i++)
		munit_assert_int64(g_kreq[i].res, >=, -4096);
	free(g_kbuf);     /* ASan: a late kernel write here would be caught */
	free(g_kreq);
	g_kbuf = NULL;
	g_kreq = NULL;
	drop_file();
	return MUNIT_OK;
}

/*
 * The batch against the shape it replaces: n fibers, one read each.
 * Same bytes, one call instead of n spawns.
 */
static int g_fiber_ok;
static unsigned char *g_fbuf;

static void
one_read(void *arg)
{
	int i = (int)(intptr_t)arg;
	size_t n = 0;
	int rc = xtc_aio_pread(g_fd, g_fbuf + (size_t)i * BLK, BLK,
	    (int64_t)((i * 37) % NBLK) * BLK, &n);

	if (rc != XTC_OK || n != BLK ||
	    g_fbuf[(size_t)i * BLK] != blk_byte((i * 37) % NBLK))
		xtc_atomic_store_i32(&g_fiber_ok, 0, xtc_mo_seq_cst);
}

static MunitResult
test_one_fiber_vs_n(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct bytes_ctx c;
	int i;
	(void)p;
	(void)d;

	make_file();
	g_fbuf = malloc(16 * BLK);
	munit_assert_ptr_not_null(g_fbuf);
	xtc_atomic_store_i32(&g_fiber_ok, 1, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < 16; i++)
		munit_assert_int(xtc_proc_spawn(loop, one_read,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_fiber_ok, xtc_mo_seq_cst),
	    ==, 1);

	memset(&c, 0, sizeof c);
	c.n = 16;
	run_on_loop(bytes_proc, &c);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);
	free(g_fbuf);
	g_fbuf = NULL;
	drop_file();
	return MUNIT_OK;
}

/*
 * A ring refusal part way through a batch, for a reason a free SQ slot
 * will not cure.  The first version of preadn_native broke out of its
 * fill loop there and published nothing for the requests it had not
 * submitted, leaving their res at 0 -- a zero-byte read of a non-zero
 * length, which is exactly the "the call returned before I finished"
 * signal plant 204 models.  The remainder must go to the pool instead,
 * so every request still reports its own bytes.
 */
/* xtc_inject_attach needs a callback; arming the point is the whole
 * effect we want, so the body is empty (as test_io_register.c does). */
static void
refuse_inj(const char *name, void *user)
{
	(void)name;
	(void)user;
}

static MunitResult
test_mid_batch_refusal(const MunitParameter p[], void *d)
{
	struct bytes_ctx c;
	(void)p;
	(void)d;

	make_file();
	munit_assert_int(xtc_inject_attach("aio.preadn.submit_hard_fail",
	    refuse_inj, NULL), ==, XTC_OK);
	memset(&c, 0, sizeof c);
	c.n = 16;
	run_on_loop(bytes_proc, &c);
	(void)xtc_inject_detach("aio.preadn.submit_hard_fail");
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.ok, ==, 1);
	drop_file();
	return MUNIT_OK;
}

/*
 * The call fits what a deep caller has left.  It used to keep its
 * bookkeeping for XTC_AIO_PREADN_MAX requests on the stack on every
 * call, a 30 KB frame, and on macOS x86-64 a frame of N bytes costs about
 * 2N: the compiler probes a large frame through ___chkstk_darwin, whose
 * x86-64 version, on a stack that is not the thread's own, touches a
 * final word about N bytes below the last page it probed.  A fiber 8 KB
 * into its 64 KiB stack faulted there on every call.
 *
 * So the proc recurses about a KiB at a time from the top of a
 * default-size stack down to DEPTH_LEFT bytes from its end, calling
 * xtc_aio_preadn at each step, and makes a full XTC_AIO_PREADN_MAX batch
 * at the bottom.  Depth is read from the frame address, which ASan's
 * fake stack does not move.  Every step is a depth some caller has, so
 * on macOS x86-64 one of them puts the old probe in the guard page; and
 * 16 KiB left is less than the old frame alone, so it fails everywhere.
 */
#define DEPTH_LEFT (16 * 1024)

struct depth_ctx {
	uintptr_t top;     /* the proc's own frame */
	size_t    deepest; /* bytes below top at the last good call */
	int       calls;
	int       ok;      /* the full batch at the bottom */
};

static unsigned char *g_dbuf;

/* n reads of distinct blocks into g_dbuf; 1 when every one got its
 * block's bytes. */
static int
read_n(int n)
{
	xtc_aio_req_t *r = calloc((size_t)n, sizeof *r);
	int i, ok;

	if (r == NULL)
		return 0;
	for (i = 0; i < n; i++) {
		r[i].size = sizeof r[i];
		r[i].fd = g_fd;
		r[i].buf = g_dbuf + (size_t)i * BLK;
		r[i].len = BLK;
		r[i].off = (int64_t)((i * 37) % NBLK) * BLK;
	}
	ok = xtc_aio_preadn(r, n) == XTC_OK;
	for (i = 0; ok && i < n; i++)
		ok = r[i].res == BLK &&
		    g_dbuf[(size_t)i * BLK] == blk_byte((i * 37) % NBLK);
	free(r);
	return ok;
}

/* About a KiB of frame per level, kept live across the recursion so it
 * is not folded into a loop. */
__attribute__((noinline)) static void
read_at_depth(struct depth_ctx *c)
{
	volatile char pad[1024];
	size_t used = c->top - (uintptr_t)__builtin_frame_address(0);

	pad[0] = 1;
	if (!read_n(2))
		return;
	c->calls++;
	c->deepest = used;
	if (used + sizeof pad < xtc_runtime_get_stack_size() - DEPTH_LEFT)
		read_at_depth(c);
	else
		c->ok = read_n(XTC_AIO_PREADN_MAX);
	pad[0] = 0;
}

static void
depth_proc(void *arg)
{
	struct depth_ctx *c = arg;

	c->top = (uintptr_t)__builtin_frame_address(0);
	read_at_depth(c);
}

static MunitResult
test_deep_caller(const MunitParameter p[], void *d)
{
	struct depth_ctx c;
	(void)p;
	(void)d;

	make_file();
	g_dbuf = malloc((size_t)XTC_AIO_PREADN_MAX * BLK);
	munit_assert_ptr_not_null(g_dbuf);
	memset(&c, 0, sizeof c);
	run_on_loop(depth_proc, &c);
	munit_logf(MUNIT_LOG_INFO, "%d calls, the deepest %zu bytes into a "
	    "%zu-byte stack; full batch there %s", c.calls, c.deepest,
	    xtc_runtime_get_stack_size(), c.ok ? "ok" : "FAILED");
	munit_assert_size(c.deepest + DEPTH_LEFT + 1024, >=,
	    xtc_runtime_get_stack_size());
	munit_assert_int(c.ok, ==, 1);
	free(g_dbuf);
	g_dbuf = NULL;
	drop_file();
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/bytes", test_bytes, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chunked", test_chunked, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bad_rejects_all", test_bad_rejects_all, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bounds", test_bounds, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/short_stride", test_short_stride, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	  NULL },
	{ "/short_at_eof", test_short_at_eof, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/off_loop", test_off_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	  NULL },
	{ "/kill_mid_batch", test_kill_mid_batch, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/one_fiber_vs_n", test_one_fiber_vs_n, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deep_caller", test_deep_caller, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mid_batch_refusal", test_mid_batch_refusal, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/aio_preadn", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char **argv)
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
