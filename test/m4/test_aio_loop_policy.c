/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m4/test_aio_loop_policy.c -- the per-loop file-I/O knobs (2.5):
 * xtc_loop_set_aio_offload and xtc_loop_set_iowq_workers, which davros
 * asked for (report 29.7) because the process-wide forms it had are
 * either a test switch (XTC_AIO_FORCE_OFFLOAD) or racy around a
 * concurrent xtc_loop_create (xtc_runtime_set_iowq_workers).
 *
 *   /offload_default_native  a loop starts on the native engine, so an
 *                            io_uring build counts file AIO on its ring
 *   /offload_takes_pool      the knob moves this loop's reads to the
 *                            blocking pool: the ring sees no file AIO at
 *                            all, and the bytes still round-trip
 *   /offload_is_per_loop     two loops of one executor, one switched and
 *                            one not: only the switched one stops using
 *                            its ring
 *   /offload_roundtrip       the setter and getter agree, and NULL is
 *                            rejected
 *   /offload_is_per_loop     (also) xtc_exec_loop_stats counts each
 *                            loop's ops on the path they took (2.9)
 *   /iowq_roundtrip          the cap reads back per loop, overrides the
 *                            process default for that loop only, and
 *                            leaves the default for an untouched loop
 *   /iowq_survives_rebind    a cap set before the run is still this
 *                            loop's cap after the ring is rebuilt (the
 *                            DEFER upgrade at the start of a run), which
 *                            is the bug a plain register-once would have
 *
 * The ring counters (__xtc_io_uring_info's sq_consumed, and the aio
 * submit count) exist only on the io_uring backend; elsewhere the
 * functional halves still run and the counter assertions are skipped,
 * as test_uring_batch.c does.
 */

#define _GNU_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_exec.h"
#include "xtc_fs.h"
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"
#include "loop_int.h"     /* loop->io */

int __xtc_io_uring_info(xtc_io_t *, unsigned *, unsigned *, unsigned *);
int __xtc_io_aio_submits(xtc_io_t *, unsigned long *);
int __xtc_io_iowq_kernel(xtc_io_t *, unsigned *, unsigned *);

#define POL_LEN 8192

/*
 * File AIOs this io has submitted natively, or -1 where the backend has
 * no native path.  This, not the ring's SQE count, is the observable:
 * the loop's own wakeup poll consumes SQEs too, so an SQE delta cannot
 * tell a native read from a pooled one.
 */
static long
aio_submits(xtc_io_t *io)
{
	unsigned long n = 0;

	if (__xtc_io_aio_submits(io, &n) != XTC_OK)
		return -1;
	return (long)n;
}

struct pol_ctx {
	int   fd;
	long  sub_before;
	long  sub_after;
	int   wrote;
	int   read;
	int   match;
};

/* Write POL_LEN bytes, read them back, and record the ring's SQE count
 * on either side of the READ -- the op whose engine is under test. */
static void
pol_proc(void *arg)
{
	struct pol_ctx *c = arg;
	unsigned char *out = malloc(POL_LEN);
	unsigned char *in = malloc(POL_LEN);
	size_t n = 0;
	int i, rc;

	if (out == NULL || in == NULL) {
		free(out);
		free(in);
		return;
	}
	for (i = 0; i < POL_LEN; i++)
		out[i] = (unsigned char)(i * 11 + 5);
	rc = xtc_aio_pwrite(c->fd, out, POL_LEN, 0, &n);
	c->wrote = rc == XTC_OK ? (int)n : rc;
	(void)xtc_aio_fsync(c->fd);
	memset(in, 0, POL_LEN);
	c->sub_before = aio_submits(__xtc_current_loop->io);
	rc = xtc_aio_pread(c->fd, in, POL_LEN, 0, &n);
	c->read = rc == XTC_OK ? (int)n : rc;
	c->sub_after = aio_submits(__xtc_current_loop->io);
	c->match = c->read == POL_LEN && memcmp(in, out, POL_LEN) == 0;
	free(out);
	free(in);
}

/* A temporary file, opened read/write; unlinked by the caller. */
static int
pol_open(char *path, size_t n)
{
	char dir[512];
	int fd = -1;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	(void)snprintf(path, n, "%s/xtc_pol_XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(path, &fd), ==, XTC_OK);
	return fd;
}

/* Run one pol_proc on a fresh loop, with offload set to `on`. */
static void
pol_run(int on, struct pol_ctx *c)
{
	xtc_loop_t *loop = NULL;
	char path[640];
	int got = -1;

	memset(c, 0, sizeof *c);
	c->fd = pol_open(path, sizeof path);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_set_aio_offload(loop, on), ==, XTC_OK);
	munit_assert_int(xtc_loop_get_aio_offload(loop, &got), ==, XTC_OK);
	munit_assert_int(got, ==, on);
	munit_assert_int(xtc_proc_spawn(loop, pol_proc, c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)xtc_fs_close(c->fd);
	(void)xtc_fs_unlink(path);
	munit_assert_int(c->wrote, ==, POL_LEN);
	munit_assert_int(c->match, ==, 1);
}

static MunitResult
test_offload_default_native(const MunitParameter p[], void *d)
{
	struct pol_ctx c;
	(void)p;
	(void)d;

	pol_run(0, &c);
	/* No native path: nothing to assert beyond the round-trip above. */
	if (c.sub_before < 0)
		return MUNIT_OK;
	munit_assert_long(c.sub_after, ==, c.sub_before + 1);
	return MUNIT_OK;
}

static MunitResult
test_offload_takes_pool(const MunitParameter p[], void *d)
{
	struct pol_ctx c;
	(void)p;
	(void)d;

	pol_run(1, &c);
	if (c.sub_before < 0)
		return MUNIT_OK;
	/* The read ran on a pool thread, so the ring got no file AIO for
	 * it.  This is the assertion that fails before 2.5: without the
	 * knob the read was submitted natively. */
	munit_assert_long(c.sub_after, ==, c.sub_before);
	return MUNIT_OK;
}

static MunitResult
test_offload_roundtrip(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	int got = -1;
	(void)p;
	(void)d;

	munit_assert_int(xtc_loop_set_aio_offload(NULL, 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_loop_get_aio_offload(NULL, &got), ==, XTC_E_INVAL);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_get_aio_offload(loop, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_loop_get_aio_offload(loop, &got), ==, XTC_OK);
	munit_assert_int(got, ==, 0);        /* native by default */
	munit_assert_int(xtc_loop_set_aio_offload(loop, 7), ==, XTC_OK);
	munit_assert_int(xtc_loop_get_aio_offload(loop, &got), ==, XTC_OK);
	munit_assert_int(got, ==, 1);        /* any non-zero means on */
	munit_assert_int(xtc_loop_set_aio_offload(loop, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_get_aio_offload(loop, &got), ==, XTC_OK);
	munit_assert_int(got, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Two loops of one executor: loop 0 offloads, loop 1 does not.  Each
 * runs its own pol_proc, so the per-loop claim is tested where it
 * matters -- a process whose loops disagree. */
static struct pol_ctx g_pc[2];

static MunitResult
test_offload_is_per_loop(const MunitParameter p[], void *d)
{
	xtc_exec_t *e = NULL;
	xtc_exec_opts_t o = XTC_EXEC_OPTS_INIT;
	char path[2][640];
	int i;
	(void)p;
	(void)d;

	o.n_loops = 2;
	munit_assert_int(xtc_exec_create(&o, &e), ==, XTC_OK);
	for (i = 0; i < 2; i++) {
		memset(&g_pc[i], 0, sizeof g_pc[i]);
		g_pc[i].fd = pol_open(path[i], sizeof path[i]);
		munit_assert_int(xtc_loop_set_aio_offload(xtc_exec_loop(e, i),
		    i == 0), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, i), pol_proc,
		    &g_pc[i], NULL, NULL), ==, XTC_OK);
	}
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	/* pwrite, fsync and pread: loop 0 sent all three to the pool, loop
	 * 1 to its native engine where there is one, and none is left in
	 * flight. */
	for (i = 0; i < 2; i++) {
		xtc_loop_stats_t st = XTC_LOOP_STATS_INIT;
		munit_assert_int(xtc_exec_loop_stats(e, i, &st), ==, XTC_OK);
		munit_assert_uint64(st.aio_inflight, ==, 0);
		munit_assert_uint64(st.aio_native + st.aio_offloaded, ==, 3);
		munit_assert_uint64(st.aio_sq_full, ==, 0);
		/* Loop 1's read went native exactly when its ring counted it
		 * (not with no native engine, nor under XTC_AIO_FORCE_OFFLOAD).
		 * A backend with native file AIO but no submit counter
		 * (kqueue's EVFILT_AIO on FreeBSD: sub_before is -1) cannot
		 * say which engine loop 1 used; the sum above checks it. */
		if (i == 0)
			munit_assert_uint64(st.aio_offloaded, ==, 3);
		else if (g_pc[1].sub_before < 0)
			continue;
		else if (g_pc[1].sub_after <= g_pc[1].sub_before)
			munit_assert_uint64(st.aio_offloaded, ==, 3);
		else
			munit_assert_uint64(st.aio_native, ==, 3);
	}
	xtc_exec_destroy(e);
	for (i = 0; i < 2; i++) {
		(void)xtc_fs_close(g_pc[i].fd);
		(void)xtc_fs_unlink(path[i]);
		munit_assert_int(g_pc[i].match, ==, 1);
	}
	if (g_pc[0].sub_before < 0)
		return MUNIT_OK;
	munit_assert_long(g_pc[0].sub_after, ==, g_pc[0].sub_before);
	munit_assert_long(g_pc[1].sub_after, ==, g_pc[1].sub_before + 1);
	return MUNIT_OK;
}

static MunitResult
test_iowq_roundtrip(const MunitParameter p[], void *d)
{
	xtc_loop_t *a = NULL, *b = NULL;
	unsigned bound = 0, unbound = 0, dflt_b = 0, dflt_u = 0;
	int rc;
	(void)p;
	(void)d;

	xtc_runtime_get_iowq_workers(&dflt_b, &dflt_u);
	munit_assert_int(xtc_loop_set_iowq_workers(NULL, 8, 0), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_loop_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&b), ==, XTC_OK);
	munit_assert_int(xtc_loop_get_iowq_workers(a, NULL, NULL), ==,
	    XTC_E_INVAL);

	/* Untouched: the process default, which is what its ring got. */
	munit_assert_int(xtc_loop_get_iowq_workers(a, &bound, &unbound), ==,
	    XTC_OK);
	munit_assert_uint(bound, ==, dflt_b);
	munit_assert_uint(unbound, ==, dflt_u);

	/* Set on a only.  XTC_E_NOSYS where there is no io-wq (every
	 * backend but io_uring, and a kernel before 5.15); either way the
	 * value is recorded. */
	rc = xtc_loop_set_iowq_workers(a, 17, 3);
	munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
	munit_assert_int(xtc_loop_get_iowq_workers(a, &bound, &unbound), ==,
	    XTC_OK);
	munit_assert_uint(bound, ==, 17);
	munit_assert_uint(unbound, ==, 3);

	/* b is untouched: still the process default.  This is the half that
	 * davros's workaround could not have -- the process-wide setter
	 * would have changed b too. */
	munit_assert_int(xtc_loop_get_iowq_workers(b, &bound, &unbound), ==,
	    XTC_OK);
	munit_assert_uint(bound, ==, dflt_b);
	munit_assert_uint(unbound, ==, dflt_u);

	/* 0 is a value ("leave the kernel default"), not "unset": it must
	 * read back as 0, not fall through to the process default. */
	(void)xtc_loop_set_iowq_workers(a, 0, 0);
	munit_assert_int(xtc_loop_get_iowq_workers(a, &bound, &unbound), ==,
	    XTC_OK);
	munit_assert_uint(bound, ==, 0);
	munit_assert_uint(unbound, ==, 0);

	xtc_loop_destroy(b);
	xtc_loop_destroy(a);
	return MUNIT_OK;
}

static unsigned g_rebinds;
static unsigned g_kernel_cap;
static int      g_kernel_rc;

/* Read, from inside the running loop, what the KERNEL holds for this
 * ring -- not what the loop asked for.  The ring is this thread's while
 * the loop runs it, which is where the query is legal. */
static void
iowq_probe(void *arg)
{
	xtc_loop_t *loop = arg;

	(void)__xtc_io_uring_info(loop->io, NULL, NULL, &g_rebinds);
	g_kernel_rc = __xtc_io_iowq_kernel(loop->io, &g_kernel_cap, NULL);
}

/*
 * A cap set before the run must be the cap the KERNEL holds once the
 * loop is running: the start of a run rebuilds the ring to upgrade it to
 * DEFER_TASKRUN (__ring_rebind), and a rebuild that read only the
 * process default would silently drop the loop's cap -- which is why the
 * value lives on the io, where the rebuild sees it.
 */
static MunitResult
test_iowq_survives_rebind(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p;
	(void)d;

	g_rebinds = 0;
	g_kernel_cap = 0;
	g_kernel_rc = XTC_E_NOSYS;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	(void)xtc_loop_set_iowq_workers(loop, 23, 0);
	munit_assert_int(xtc_proc_spawn(loop, iowq_probe, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* No io-wq here (another backend, or a kernel before 5.15). */
	if (g_kernel_rc == XTC_E_NOSYS)
		return MUNIT_OK;
	munit_assert_int(g_kernel_rc, ==, XTC_OK);
	munit_assert_uint(g_kernel_cap, ==, 23);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/offload_default_native", test_offload_default_native, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offload_takes_pool", test_offload_takes_pool, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offload_roundtrip", test_offload_roundtrip, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offload_is_per_loop", test_offload_is_per_loop, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/iowq_roundtrip", test_iowq_roundtrip, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/iowq_survives_rebind", test_iowq_survives_rebind, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/aio_loop_policy", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char **argv)
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
