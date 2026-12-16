/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m2/test_bdev.c -- portable block-device I/O (xtc_bdev_*):
 * opens a temp REGULAR FILE (no privileged device / root), verifies the
 * fallback geometry it reports, and does a sector-aligned pread/pwrite
 * round-trip plus a flush through xtc_aio inside a proc/loop.  A
 * misaligned request is rejected with XTC_E_INVAL.
 *
 * /dev_buffer_alignment covers the real-device path, which no other case
 * can reach: xtc_bdev_open reopens a device O_DIRECT, so the buffer
 * ADDRESS must meet the device's DMA alignment as well.  It needs a
 * device to run against and the privilege to open it, so it runs only
 * when XTC_BDEV_TEST_DEV names one and SKIPs otherwise.
 */

#define _GNU_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_fs.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_bdev.h"
#include "xtc_aio.h"

/* Fallback logical sector for a regular file; the round-trip uses one
 * logical sector so the offset and length are trivially aligned. */
#define SECT 512
#define BLKS 8
#define LEN  (SECT * BLKS)

static char g_tmpl[520] = "/tmp/xtc_bdev_XXXXXX";
static int  g_fd = -1;

struct ctx {
	int      opened;      /* xtc_bdev_open return */
	uint32_t logical;
	uint32_t physical;
	uint64_t capacity;
	ssize_t  wrote;
	ssize_t  rd;
	int      flushed;
	int      match;
	int      misaligned_off;   /* XTC_E_INVAL expected */
	int      misaligned_len;   /* XTC_E_INVAL expected */
	size_t   mem_align;        /* xtc_bdev_mem_align */
	int      fd_rc, fd;        /* xtc_bdev_get_fd */
	int      fd_rd, fd_match;  /* an xtc_aio_pread on that fd */
};

static void
bdev_proc(void *arg)
{
	struct ctx *c = arg;
	xtc_bdev_t *b = NULL;
	unsigned char *out = malloc(LEN);
	unsigned char *in = malloc(LEN);
	size_t n = 0;
	int i;

	if (out == NULL || in == NULL) { free(out); free(in); return; }
	for (i = 0; i < LEN; i++) out[i] = (unsigned char)(i * 11 + 5);

	c->opened = xtc_bdev_open(g_tmpl, XTC_BDEV_READ | XTC_BDEV_WRITE, &b);
	if (c->opened != XTC_OK || b == NULL) { free(out); free(in); return; }

	c->logical = xtc_bdev_logical_sector(b);
	c->physical = xtc_bdev_physical_sector(b);

	/* misalignment must be rejected before any I/O happens. */
	c->misaligned_off = (int)xtc_bdev_pwrite(b, out, SECT, 1);
	c->misaligned_len = (int)xtc_bdev_pwrite(b, out, SECT - 1, 0);

	c->wrote = xtc_bdev_pwrite(b, out, LEN, 0);
	c->flushed = xtc_bdev_flush(b);
	memset(in, 0, LEN);
	c->rd = xtc_bdev_pread(b, in, LEN, 0);
	c->match = (c->rd == LEN && memcmp(in, out, LEN) == 0);
	c->capacity = xtc_bdev_capacity(b);   /* open-time size snapshot */
	c->mem_align = xtc_bdev_mem_align(b);
	c->fd_rc = xtc_bdev_get_fd(b, &c->fd);
	c->fd_rd = c->fd_rc == XTC_OK ?
	    xtc_aio_pread(c->fd, in, SECT, 0, &n) : -1; /* borrowed: same file */
	c->fd_match = c->fd_rd == XTC_OK && n == SECT &&
	    memcmp(in, out, SECT) == 0;

	xtc_bdev_close(b);
	free(out);
	free(in);
}

static MunitResult
test_roundtrip(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	struct ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, bdev_proc, &c, &o, &a), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(c.opened, ==, XTC_OK);
	munit_assert_uint32(c.logical, ==, SECT);        /* fallback logical */
	munit_assert_uint32(c.physical, ==, 4096);       /* fallback physical */
	munit_assert_true(c.misaligned_off < 0);         /* XTC_E_INVAL */
	munit_assert_true(c.misaligned_len < 0);         /* XTC_E_INVAL */
	munit_assert_int((int)c.wrote, ==, LEN);         /* all bytes written */
	munit_assert_int(c.flushed, ==, XTC_OK);         /* fsync ok */
	munit_assert_int((int)c.rd, ==, LEN);            /* all bytes read back */
	munit_assert_int(c.match, ==, 1);                /* content round-tripped */
	/* capacity is probed at open; the temp file was pre-sized to LEN in
	 * setup, so fstat's st_size fallback must report exactly that. */
	munit_assert_uint64(c.capacity, ==, (uint64_t)LEN);
	/* A plain file stays buffered: any buffer address will do. */
	munit_assert_size(c.mem_align, ==, 1);
	munit_assert_int(c.fd_rc, ==, XTC_OK);
	munit_assert_int(c.fd_match, ==, 1);
	return MUNIT_OK;
}

/* NULL / bad-arg rejection outside a loop (runs synchronously). */
static MunitResult
test_badargs(const MunitParameter p[], void *d)
{
	xtc_bdev_t *b = NULL;
	int fd;
	(void)p; (void)d;
	munit_assert_int(xtc_bdev_open(NULL, XTC_BDEV_READ, &b), ==, XTC_E_INVAL);
	munit_assert_int(xtc_bdev_open("x", XTC_BDEV_READ, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_bdev_open("x", 0, &b), ==, XTC_E_INVAL);
	munit_assert_true(xtc_bdev_pread(NULL, (void *)"z", SECT, 0) < 0);
	munit_assert_int(xtc_bdev_flush(NULL), ==, XTC_E_INVAL);
	munit_assert_size(xtc_bdev_mem_align(NULL), ==, 0);
	munit_assert_int(xtc_bdev_get_fd(NULL, &fd), ==, XTC_E_INVAL);
	xtc_bdev_close(NULL);   /* no-op, must not crash */
	return MUNIT_OK;
}

static void *
suite_setup(const MunitParameter p[], void *ud)
{
	unsigned char zero[LEN];
	char tmpdir[512];
	(void)p; (void)ud;
	munit_assert_int(xtc_fs_tmpdir(tmpdir, sizeof tmpdir), ==, XTC_OK);
	snprintf(g_tmpl, sizeof g_tmpl, "%.500s/xtc_bdev_XXXXXX", tmpdir);
	g_fd = mkstemp(g_tmpl);
	munit_assert_int(g_fd, >=, 0);
	/* Pre-size the file to LEN so the fstat capacity fallback has a
	 * non-zero, known value to report at open time. */
	memset(zero, 0, sizeof zero);
	munit_assert_int((int)write(g_fd, zero, LEN), ==, LEN);
	return NULL;
}

static void
suite_teardown(void *fixture)
{
	(void)fixture;
	if (g_fd >= 0) { close(g_fd); g_fd = -1; }
	(void)unlink(g_tmpl);
}

/* ---- the buffer-address rule (B1 of the p171 review) ---- */

struct bufctx {
	int      opened;
	uint32_t logical;
	size_t   dio_mem;
	ssize_t  odd;         /* a buffer off the device's alignment */
	ssize_t  odd_zero;    /* the same buffer, zero length */
	ssize_t  dio;         /* an xtc_fs_dio_alloc buffer */
	int      direct_rc;   /* the XTC_FS_DIRECT open of the device */
	int      dio_rc;
};

/*
 * Read one logical sector twice on the device XTC_BDEV_TEST_DEV names:
 * once through a malloc'd buffer deliberately pushed off the alignment,
 * once through an xtc_fs_dio_alloc buffer.  The alignment is a property
 * of a descriptor, so open the device once more, for direct I/O as
 * xtc_bdev_open does, to ask about it and to size the aligned
 * allocation.  An open that fails there says direct I/O is unavailable
 * on this device, so the handle is buffered and the rule does not apply:
 * dio_rc carries that to the case, which skips.
 */
static void
devbuf_proc(void *arg)
{
	struct bufctx *c = arg;
	const char *dev = getenv("XTC_BDEV_TEST_DEV");
	xtc_bdev_t *b = NULL;
	unsigned char *raw = NULL;
	void *dio = NULL;
	int fd = -1;

	c->opened = xtc_bdev_open(dev, XTC_BDEV_READ, &b);
	if (c->opened != XTC_OK || b == NULL)
		return;
	c->logical = xtc_bdev_logical_sector(b);

	c->direct_rc = xtc_fs_open(dev, XTC_FS_READ | XTC_FS_DIRECT, &fd);
	if (c->direct_rc != XTC_OK) { xtc_bdev_close(b); return; }
	(void)xtc_fs_dio_align(fd, &c->dio_mem, NULL, NULL);

	/* An address one past an aligned one misses every alignment above
	 * 1, which is what a real device asks for.  The zero-length call
	 * uses the same address: the screening happens before the
	 * zero-length shortcut, so that one answers XTC_E_INVAL without the
	 * kernel having an opinion at all. */
	raw = malloc((size_t)c->logical + c->dio_mem + 1);
	if (raw != NULL && c->dio_mem > 1) {
		unsigned char *p = raw +
		    (c->dio_mem - ((uintptr_t)raw % c->dio_mem)) + 1;
		c->odd = xtc_bdev_pread(b, p, c->logical, 0);
		c->odd_zero = xtc_bdev_pread(b, p, 0, 0);
	}

	c->dio_rc = xtc_fs_dio_alloc(fd, c->logical, &dio);
	if (c->dio_rc == XTC_OK) {
		c->dio = xtc_bdev_pread(b, dio, c->logical, 0);
		xtc_fs_dio_free(dio);
	}

	(void)xtc_fs_close(fd);
	free(raw);
	xtc_bdev_close(b);
}

static MunitResult
test_dev_buffer_alignment(const MunitParameter p[], void *d)
{
	const char *dev = getenv("XTC_BDEV_TEST_DEV");
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	struct bufctx c;
	(void)p; (void)d;

	if (dev == NULL || dev[0] == '\0')
		return MUNIT_SKIP;        /* no device named: nothing to open */

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, devbuf_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.opened != XTC_OK)
		return MUNIT_SKIP;        /* no privilege, or not a device */
	if (c.direct_rc != XTC_OK)
		return MUNIT_SKIP;        /* no direct I/O here: buffered handle */
	if (c.dio_mem <= 1)
		return MUNIT_SKIP;        /* every address is aligned here */

	/* The library screens the address, so a misaligned buffer is
	 * XTC_E_INVAL -- the code the offset and length rules already
	 * return -- whatever the kernel would have made of the transfer.
	 * The zero-length call is what makes this case discriminating on
	 * every host: a kernel that would refuse the real read anyway gives
	 * the same XTC_E_INVAL either way (Linux 6.12 refuses a misaligned
	 * direct read of any length on a loop device, 6.18 accepts 512 and
	 * refuses 4096), but no kernel sees a zero-length one, so only the
	 * library's own screening can reject it. */
	munit_assert_int((int)c.odd, ==, XTC_E_INVAL);
	munit_assert_int((int)c.odd_zero, ==, XTC_E_INVAL);
	munit_assert_int(c.dio_rc, ==, XTC_OK);
	munit_assert_int((int)c.dio, ==, (int)c.logical);
	return MUNIT_OK;
}

/*
 * The buffered path must not become stricter: on a regular file nothing
 * was reopened O_DIRECT, so a malloc'd buffer at any address works.
 * This is the case B1's screening could have broken.
 */
static void
filebuf_proc(void *arg)
{
	struct bufctx *c = arg;
	xtc_bdev_t *b = NULL;
	unsigned char *raw = malloc(SECT * 2 + 1);

	if (raw == NULL)
		return;
	c->opened = xtc_bdev_open(g_tmpl, XTC_BDEV_READ | XTC_BDEV_WRITE, &b);
	if (c->opened != XTC_OK || b == NULL) { free(raw); return; }
	c->logical = xtc_bdev_logical_sector(b);
	/* raw + 1 cannot be 512-aligned: malloc returns at least 2-byte
	 * alignment, so an odd address misses the sector alignment. */
	c->odd = xtc_bdev_pread(b, raw + 1, SECT, 0);
	xtc_bdev_close(b);
	free(raw);
}

static MunitResult
test_file_buffer_any_address(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	struct bufctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, filebuf_proc, &c, &o, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(c.opened, ==, XTC_OK);
	munit_assert_int((int)c.odd, ==, SECT);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/roundtrip", test_roundtrip, suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/badargs",   test_badargs,   NULL,        NULL,           MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dev_buffer_alignment", test_dev_buffer_alignment, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/file_buffer_any_address", test_file_buffer_any_address,
	    suite_setup, suite_teardown, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m2/bdev", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
