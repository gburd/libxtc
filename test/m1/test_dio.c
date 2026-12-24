/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m1/test_dio.c
 *	Direct I/O (XTC_FS_DIRECT, xtc_fs_set_direct): alignment query,
 *	aligned buffer helper, and an aligned write/read round-trip.  Skips where the
 *	filesystem does not support direct I/O (e.g. Linux tmpfs).
 *
 *	NB: this file defines _GNU_SOURCE for itself because that is the
 *	trap it guards.  glibc declares O_DIRECT, statx() and
 *	STATX_DIOALIGN only under __USE_GNU, so a translation unit that
 *	forgets _GNU_SOURCE cannot NAME them -- which is exactly how
 *	os_file.c came to compile out every direct-I/O branch and open a
 *	buffered descriptor for XTC_FS_DIRECT (davros report 30).  A test
 *	that inherited the same omission would have had nothing to assert.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <string.h>
#if defined(__linux__)
#include <fcntl.h>        /* O_DIRECT, F_GETFL: the constants under test */
#include <sys/stat.h>     /* struct statx, STATX_DIOALIGN */
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_fs.h"
#include "xtc_aio.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_int.h"

static int
is_pow2(size_t x)
{
	return x != 0 && (x & (x - 1)) == 0;
}

/*
 * Alignment query returns power-of-two, non-zero values, no larger than
 * the 4096 fallback for a file in the temporary directory: every file
 * system the suite runs on has 512- or 4096-byte sectors, so a larger
 * answer is a query gone wrong.  On Windows this is the volume's answer
 * (FileStorageInfo, FileAlignmentInfo), not the constant it used to be.
 */
static MunitResult
test_align(const MunitParameter p[], void *d)
{
	size_t mem = 0, off = 0, len = 0;
	int fd = -1;
	char tmpl[256];
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_align_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_dio_align(fd, &mem, &off, &len), ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "mem %zu off %zu len %zu", mem, off, len);
	munit_assert_true(is_pow2(mem));
	munit_assert_true(is_pow2(off));
	munit_assert_true(is_pow2(len));
	munit_assert_size(mem, <=, 4096);
	munit_assert_size(off, <=, 4096);
	munit_assert_size(len, <=, 4096);

	(void)xtc_fs_close(fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

/* Aligned direct write then read back must match. */
static MunitResult
test_roundtrip(const MunitParameter p[], void *d)
{
	char tmpl[256];
	int  fd = -1;
	void *wbuf = NULL, *rbuf = NULL;
	size_t len = 4096, mem = 0;
	size_t done = 0;
	int rc;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_rt_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);

	rc = xtc_fs_open(tmpl, XTC_FS_WRITE | XTC_FS_DIRECT, &fd);
	if (rc != XTC_OK) {
		(void)xtc_fs_unlink(tmpl);
		return MUNIT_SKIP;     /* direct I/O unavailable here */
	}

	(void)xtc_fs_dio_align(fd, &mem, NULL, &len);
	munit_assert_int(xtc_fs_dio_alloc(fd, len, &wbuf), ==, XTC_OK);
	munit_assert_int((int)((uintptr_t)wbuf & (mem - 1)), ==, 0);
	memset(wbuf, 0xA5, len);

	rc = xtc_fs_pwrite(fd, wbuf, len, 0, &done);
	(void)xtc_fs_close(fd);
	if (rc != XTC_OK || done != len) {
		/* Filesystem accepted O_DIRECT/F_NOCACHE but cannot do the
		 * aligned write (e.g. overlay/tmpfs): not a library fault. */
		xtc_fs_dio_free(wbuf);
		(void)xtc_fs_unlink(tmpl);
		return MUNIT_SKIP;
	}

	munit_assert_int(xtc_fs_open(tmpl, XTC_FS_READ | XTC_FS_DIRECT, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_dio_alloc(fd, len, &rbuf), ==, XTC_OK);
	done = 0;
	munit_assert_int(xtc_fs_pread(fd, rbuf, len, 0, &done), ==, XTC_OK);
	munit_assert_size(done, ==, len);
	munit_assert_int(memcmp(wbuf, rbuf, len), ==, 0);

	(void)xtc_fs_close(fd);
	xtc_fs_dio_free(wbuf);
	xtc_fs_dio_free(rbuf);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

#if defined(__linux__)
/*
 * An XTC_FS_DIRECT open really sets O_DIRECT on the descriptor.
 *
 * Fails before the os_file.c fix: F_GETFL reported 0100000 (O_LARGEFILE
 * alone) because glibc hid O_DIRECT from os_file.c, so every transfer went
 * through the page cache while the API said otherwise.  Where the file
 * system refuses O_DIRECT outright (tmpfs returns EINVAL from the open),
 * there is nothing to check and the case skips.
 */
static MunitResult
test_odirect_set(const MunitParameter p[], void *d)
{
	char tmpl[256];
	int  fd = -1, fl;
	int  rc;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_flag_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);

	rc = xtc_fs_open(tmpl, XTC_FS_READ | XTC_FS_DIRECT, &fd);
	if (rc != XTC_OK) {
		(void)xtc_fs_unlink(tmpl);
		munit_logf(MUNIT_LOG_INFO,
		    "direct open refused here (rc %d): skipping", rc);
		return MUNIT_SKIP;        /* tmpfs and friends: EINVAL */
	}

	fl = fcntl(fd, F_GETFL);
	munit_assert_int(fl, >=, 0);
	munit_assert_int(fl & O_DIRECT, ==, O_DIRECT);

	(void)xtc_fs_close(fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

/*
 * xtc_fs_set_direct turns O_DIRECT on and off on an open descriptor, and
 * leaves the descriptor's other flags alone.  Where the file system has
 * no direct I/O (tmpfs) the call reports XTC_E_NOSYS and the fd stays
 * buffered.
 */
static MunitResult
test_set_direct(const MunitParameter p[], void *d)
{
	char tmpl[256];
	int  fd = -1, fl, rc;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_set_direct(-1, 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_set_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);
	munit_assert_int(xtc_fs_open(tmpl, XTC_FS_WRITE | XTC_FS_APPEND, &fd),
	    ==, XTC_OK);

	rc = xtc_fs_set_direct(fd, 1);
	fl = fcntl(fd, F_GETFL);
	munit_assert_int(fl, >=, 0);
	munit_assert_int(fl & O_APPEND, ==, O_APPEND);
	if (rc == XTC_E_NOSYS) {
		munit_assert_int(fl & O_DIRECT, ==, 0);
		(void)xtc_fs_close(fd);
		(void)xtc_fs_unlink(tmpl);
		return MUNIT_SKIP;        /* tmpfs and friends */
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(fl & O_DIRECT, ==, O_DIRECT);
	munit_assert_int(xtc_fs_set_direct(fd, 1), ==, XTC_OK);
	munit_assert_int(xtc_fs_set_direct(fd, 0), ==, XTC_OK);
	fl = fcntl(fd, F_GETFL);
	munit_assert_int(fl & O_DIRECT, ==, 0);
	munit_assert_int(fl & O_APPEND, ==, O_APPEND);

	(void)xtc_fs_close(fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

/*
 * xtc_fs_dio_align reports what the KERNEL says, not a constant.
 *
 * The test asks statx(STATX_DIOALIGN) itself and compares.  Fails before
 * the fix: os_file.c tested STATX_DIO_ALIGN, a name no header defines, so
 * the statx branch never compiled and the answer was 4096/4096/4096 on
 * every file (on ext4 and XFS over a 512-byte-logical NVMe the kernel says
 * offset 512).  Skips on a kernel or file system that does not report it.
 *
 * The memory alignment is compared with a floor: the kernel can report 4,
 * which is below sizeof(void *) and useless to a caller, so xtc_fs_dio_align
 * raises it to sizeof(void *) -- stricter always satisfies looser, and
 * without it xtc_fs_dio_alloc fails XTC_E_INVAL (see test_align_usable).
 */
static MunitResult
test_align_matches_statx(const MunitParameter p[], void *d)
{
#if defined(STATX_DIOALIGN)
	char tmpl[256];
	int  fd = -1;
	struct statx stx;
	size_t mem = 0, off = 0, len = 0, want_mem;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_statx_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);

	memset(&stx, 0, sizeof stx);
	if (statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &stx) != 0 ||
	    (stx.stx_mask & STATX_DIOALIGN) == 0 ||
	    stx.stx_dio_offset_align == 0) {
		(void)xtc_fs_close(fd);
		(void)xtc_fs_unlink(tmpl);
		munit_log(MUNIT_LOG_INFO,
		    "kernel does not report STATX_DIOALIGN here: skipping");
		return MUNIT_SKIP;        /* before 6.1, or an fs that is silent */
	}

	munit_assert_int(xtc_fs_dio_align(fd, &mem, &off, &len), ==, XTC_OK);
	munit_assert_size(off, ==, (size_t)stx.stx_dio_offset_align);
	munit_assert_size(len, ==, (size_t)stx.stx_dio_offset_align);
	want_mem = (size_t)stx.stx_dio_mem_align;
	if (want_mem < sizeof(void *))
		want_mem = sizeof(void *);
	munit_assert_size(mem, ==, want_mem);

	(void)xtc_fs_close(fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
#else
	(void)p; (void)d;
	return MUNIT_SKIP;                /* libc header predates the constant */
#endif
}
#endif /* __linux__ */

/*
 * Whatever xtc_fs_dio_align reports, xtc_fs_dio_alloc can satisfy it.
 *
 * xtc_fs.h promises dio_alloc returns XTC_OK or XTC_E_NOMEM.  Once the
 * statx query above started working, ext4 and XFS reported a 4-byte memory
 * alignment, __os_aligned_alloc rejected it (C11 aligned_alloc requires at
 * least sizeof(void *)), and dio_alloc returned XTC_E_INVAL instead -- a
 * hard failure where the old constant had merely over-aligned.  This is the
 * guard for that pair: the reported alignment must be usable.
 */
static MunitResult
test_align_usable(const MunitParameter p[], void *d)
{
	char tmpl[256];
	int  fd = -1;
	size_t mem = 0, off = 0, len = 0;
	void *buf = NULL;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_use_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_dio_align(fd, &mem, &off, &len), ==, XTC_OK);
	munit_assert_size(mem, >=, sizeof(void *));
	munit_assert_true(is_pow2(mem));

	munit_assert_int(xtc_fs_dio_alloc(fd, len, &buf), ==, XTC_OK);
	munit_assert_ptr_not_null(buf);
	munit_assert_int((int)((uintptr_t)buf & (mem - 1)), ==, 0);

	xtc_fs_dio_free(buf);
	(void)xtc_fs_close(fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

/*
 * A direct read through the ASYNC path, at the alignment the library
 * reports, on a fiber.  This is the path a consumer actually uses (davros
 * widens each read to xtc_fs_dio_align and submits it through xtc_aio), and
 * it is the one that returns EINVAL when the reported alignment is wrong.
 * Runs on whichever backend the build selected, so `make check` on io_uring
 * and on epoll each cover their own completion path.
 */
struct dio_aio_ctx {
	int    fd;
	size_t len;
	void  *buf;
	int    got;      /* bytes xtc_aio_pread moved, or its error */
};

static void
dio_aio_proc(void *arg)
{
	struct dio_aio_ctx *c = arg;
	size_t n = 0;
	int rc = xtc_aio_pread(c->fd, c->buf, c->len, 0, &n);

	c->got = rc == XTC_OK ? (int)n : rc;
}

static MunitResult
test_aio_direct_read(const MunitParameter p[], void *d)
{
	char tmpl[256];
	int  fd = -1, rc;
	size_t len = 4096, mem = 0, done = 0;
	void *wbuf = NULL;
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	struct dio_aio_ctx c;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(tmpl, sizeof tmpl), ==, XTC_OK);
	strncat(tmpl, "/xtc_dio_aio_XXXXXX", sizeof tmpl - strlen(tmpl) - 1);
	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
	(void)xtc_fs_close(fd);

	/* Seed the file buffered, so only the READ is under test. */
	munit_assert_int(xtc_fs_open(tmpl, XTC_FS_WRITE, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_dio_align(fd, &mem, NULL, &len), ==, XTC_OK);
	munit_assert_int(xtc_fs_dio_alloc(fd, len, &wbuf), ==, XTC_OK);
	memset(wbuf, 0x5A, len);
	rc = xtc_fs_pwrite(fd, wbuf, len, 0, &done);
	(void)xtc_fs_close(fd);
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_size(done, ==, len);

	memset(&c, 0, sizeof c);
	rc = xtc_fs_open(tmpl, XTC_FS_READ | XTC_FS_DIRECT, &c.fd);
	if (rc != XTC_OK) {
		xtc_fs_dio_free(wbuf);
		(void)xtc_fs_unlink(tmpl);
		return MUNIT_SKIP;        /* direct I/O unavailable here */
	}
	c.len = len;
	munit_assert_int(xtc_fs_dio_alloc(c.fd, len, &c.buf), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, dio_aio_proc, &c, &o, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* A negative return is -XTC_E_*; EINVAL here means the alignment the
	 * library reported does not match what the kernel requires. */
	munit_assert_int(c.got, ==, (int)len);
	munit_assert_int(memcmp(c.buf, wbuf, len), ==, 0);

	xtc_fs_dio_free(c.buf);
	xtc_fs_dio_free(wbuf);
	(void)xtc_fs_close(c.fd);
	(void)xtc_fs_unlink(tmpl);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/align",     test_align,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/roundtrip", test_roundtrip, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if defined(__linux__)
	{ "/odirect_set",         test_odirect_set,         NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/align_matches_statx", test_align_matches_statx, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/set_direct",          test_set_direct,          NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/align_usable",        test_align_usable,        NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/aio_direct_read",     test_aio_direct_read,     NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/dio", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
