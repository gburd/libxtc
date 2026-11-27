/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m1/test_fs.c -- portable filesystem helpers (xtc_fs_*).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1       /* setenv/unsetenv */
#endif

#include "munit.h"
#include "xtc_int.h"
#include "xtc_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h> /* mkfifo */
#include <unistd.h>   /* symlink */
#endif

/* open -> pwrite -> pread round-trip, size, fsync, truncate. */
static MunitResult
test_file_io(const MunitParameter p[], void *d)
{
	char dir[512], tmpl[600];
	int fd = -1;
	int64_t sz = -1;
	size_t done = 0;
	char buf[64];
	static const char msg[] = "xtc_fs round-trip";
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	munit_assert_size(strlen(dir), >, 0);
	snprintf(tmpl, sizeof tmpl, "%s/xtcfs-io-XXXXXX", dir);

	munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
	munit_assert_int(fd, >=, 0);

	munit_assert_int(xtc_fs_pwrite(fd, msg, sizeof msg, 0, &done), ==, XTC_OK);
	munit_assert_size(done, ==, sizeof msg);
	munit_assert_int(xtc_fs_fsync(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_fsize(fd, &sz), ==, XTC_OK);
	munit_assert_int64(sz, ==, (int64_t)sizeof msg);

	memset(buf, 0, sizeof buf);
	done = 0;
	munit_assert_int(xtc_fs_pread(fd, buf, sizeof msg, 0, &done), ==, XTC_OK);
	munit_assert_size(done, ==, sizeof msg);
	munit_assert_string_equal(buf, msg);

	/* short read at EOF returns a partial count, not an error */
	done = 99;
	munit_assert_int(xtc_fs_pread(fd, buf, sizeof buf, (int64_t)sizeof msg,
	    &done), ==, XTC_OK);
	munit_assert_size(done, ==, 0);

	munit_assert_int(xtc_fs_ftruncate(fd, 4), ==, XTC_OK);
	munit_assert_int(xtc_fs_fsize(fd, &sz), ==, XTC_OK);
	munit_assert_int64(sz, ==, 4);

	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(tmpl), ==, XTC_OK);
	munit_assert_int(xtc_fs_exists(tmpl), ==, 0);
	return MUNIT_OK;
}

/* stat, exists, rename, unlink on a named file. */
static MunitResult
test_namespace(const MunitParameter p[], void *d)
{
	char dir[512], a[600], b[620];
	int fd = -1;
	size_t done = 0;
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	snprintf(a, sizeof a, "%s/xtcfs-ns-XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(a, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_pwrite(fd, "abcd", 4, 0, &done), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_exists(a), ==, 1);
	munit_assert_int(xtc_fs_stat(a, &st), ==, XTC_OK);
	munit_assert_int64(st.bytes, ==, 4);
	munit_assert_int(st.is_dir, ==, 0);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_REGULAR);
	munit_assert_int(xtc_fs_stat(dir, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_DIR);

	/* rename to a sibling, old name gone, new name present */
	snprintf(b, sizeof b, "%s.renamed", a);
	munit_assert_int(xtc_fs_rename(a, b), ==, XTC_OK);
	munit_assert_int(xtc_fs_exists(a), ==, 0);
	munit_assert_int(xtc_fs_exists(b), ==, 1);

	/* stat of an absent path is NOTFOUND */
	munit_assert_int(xtc_fs_stat(a, &st), ==, XTC_E_NOTFOUND);

	munit_assert_int(xtc_fs_unlink(b), ==, XTC_OK);
	return MUNIT_OK;
}

/* mkdir, directory iteration (sees created entries, skips . and ..), rmdir. */
static MunitResult
test_dir(const MunitParameter p[], void *d)
{
	char dir[512], sub[600], f1[700], f2[700];
	int fd = -1, seen1 = 0, seen2 = 0, n = 0;
	const char *name;
	xtc_fs_dir_t *it = NULL;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	/* a unique subdir via mkstemp-then-replace */
	snprintf(sub, sizeof sub, "%s/xtcfs-dir-XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(sub, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(sub), ==, XTC_OK);  /* free the name */
	munit_assert_int(xtc_fs_mkdir(sub), ==, XTC_OK);

	snprintf(f1, sizeof f1, "%s/one", sub);
	snprintf(f2, sizeof f2, "%s/two", sub);
	munit_assert_int(xtc_fs_open(f1, XTC_FS_WRITE | XTC_FS_CREATE, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_open(f2, XTC_FS_WRITE | XTC_FS_CREATE, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_dir_open(sub, &it), ==, XTC_OK);
	for (;;) {
		munit_assert_int(xtc_fs_dir_next(it, &name), ==, XTC_OK);
		if (name == NULL) break;
		munit_assert_string_not_equal(name, ".");
		munit_assert_string_not_equal(name, "..");
		if (strcmp(name, "one") == 0) seen1 = 1;
		if (strcmp(name, "two") == 0) seen2 = 1;
		n++;
	}
	xtc_fs_dir_close(it);
	munit_assert_int(seen1, ==, 1);
	munit_assert_int(seen2, ==, 1);
	munit_assert_int(n, ==, 2);

	munit_assert_int(xtc_fs_unlink(f1), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(f2), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(sub), ==, XTC_OK);
	return MUNIT_OK;
}

/* tmpdir honors $TMPDIR. */
static MunitResult
test_tmpdir_env(const MunitParameter p[], void *d)
{
	char dir[512];
	(void)p; (void)d;
#if !defined(_WIN32)
	setenv("TMPDIR", "/var/tmp/", 1);
	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	munit_assert_string_equal(dir, "/var/tmp");   /* trailing slash trimmed */
	unsetenv("TMPDIR");
#else
	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	munit_assert_size(strlen(dir), >, 0);
#endif
	munit_assert_int(xtc_fs_tmpdir(NULL, 10), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* argument validation. */
static MunitResult
test_einval(const MunitParameter p[], void *d)
{
	int fd = -1;
	(void)p; (void)d;
	munit_assert_int(xtc_fs_open(NULL, XTC_FS_READ, &fd), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_open("x", XTC_FS_READ, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_stat("/no/such/xtc/path", NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_exists("/no/such/xtc/path/zzz"), ==, 0);
	return MUNIT_OK;
}

#if !defined(_WIN32)
/*
 * A checkpoint scanner must refuse what is not a regular file before it
 * reads it: a FIFO opened without XTC_FS_NONBLOCK blocks the opener
 * until a writer comes (forever, if none does), and a symlink is
 * followed unless XTC_FS_NOFOLLOW is set.
 */
static MunitResult
test_kind_nofollow(const MunitParameter p[], void *d)
{
	char dir[512], sub[600], fifo[700], file[700], link[700];
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int fd = -1;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	snprintf(sub, sizeof sub, "%s/xtcfs-kind-XXXXXX", dir);
	munit_assert_int(xtc_fs_mkstemp(sub, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(sub), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(sub), ==, XTC_OK);
	snprintf(fifo, sizeof fifo, "%s/ckpt.fifo", sub);
	snprintf(file, sizeof file, "%s/ckpt.0", sub);
	snprintf(link, sizeof link, "%s/ckpt.link", sub);
	munit_assert_int(mkfifo(fifo, 0600), ==, 0);
	munit_assert_int(xtc_fs_open(file, XTC_FS_WRITE | XTC_FS_CREATE, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(symlink(file, link), ==, 0);

	/* The kinds, with and without following the link. */
	munit_assert_int(xtc_fs_stat(fifo, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_OTHER);
	munit_assert_int(xtc_fs_stat(link, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_REGULAR);
	munit_assert_int(xtc_fs_lstat(link, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_SYMLINK);
	munit_assert_int(st.is_dir, ==, 0);
	munit_assert_int(xtc_fs_lstat(file, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_REGULAR);

	/* NONBLOCK: the FIFO's open returns at once; fstat then names it. */
	munit_assert_int(xtc_fs_open(fifo, XTC_FS_READ | XTC_FS_NONBLOCK, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_OTHER);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	/* NOFOLLOW: a symlink is refused, a regular file opens. */
	munit_assert_int(xtc_fs_open(link, XTC_FS_READ | XTC_FS_NOFOLLOW, &fd),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_open(file, XTC_FS_READ | XTC_FS_NOFOLLOW, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_REGULAR);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_fstat(-1, &st), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_lstat(NULL, &st), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_unlink(link), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(file), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(fifo), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(sub), ==, XTC_OK);
	return MUNIT_OK;
}
#endif

#if defined(_WIN32)
#include <windows.h>
/*
 * Windows NOFOLLOW: the open takes the name itself and refuses a
 * reparse point it opened, and a plain file still opens (and is created
 * when asked).  Creating a symlink needs developer mode or the
 * privilege; without either the refusal half is skipped.
 */
static MunitResult
test_win_nofollow(const MunitParameter p[], void *d)
{
	char dir[512], file[700], link[700], made[700];
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int fd = -1, have_link;
	(void)p; (void)d;

	munit_assert_int(xtc_fs_tmpdir(dir, sizeof dir), ==, XTC_OK);
	snprintf(file, sizeof file, "%s\\xtcfs-nf-%lu.dat", dir,
	    (unsigned long)GetCurrentProcessId());
	snprintf(link, sizeof link, "%s.lnk", file);
	snprintf(made, sizeof made, "%s.new", file);
	munit_assert_int(xtc_fs_open(file, XTC_FS_WRITE | XTC_FS_CREATE, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_pwrite(fd, "abcd", 4, 0, NULL), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	have_link = CreateSymbolicLinkA(link, file,
	    0x2 /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */) != 0;
	if (have_link) {
		munit_assert_int(xtc_fs_open(link, XTC_FS_READ | XTC_FS_NOFOLLOW,
		    &fd), ==, XTC_E_INVAL);
		/* CREATE|TRUNC refuses the link too, and leaves the link and
		 * its target as they were. */
		munit_assert_int(xtc_fs_open(link, XTC_FS_WRITE | XTC_FS_CREATE |
		    XTC_FS_TRUNC | XTC_FS_NOFOLLOW, &fd), ==, XTC_E_INVAL);
		munit_assert_int(xtc_fs_lstat(link, &st), ==, XTC_OK);
		munit_assert_int64(st.kind, ==, XTC_FS_KIND_SYMLINK);
		munit_assert_int(xtc_fs_open(link, XTC_FS_READ, &fd), ==, XTC_OK);
		munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
		munit_assert_int64(st.bytes, ==, 4);
		munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
		(void)DeleteFileA(link);
	}
	munit_assert_int(xtc_fs_open(file, XTC_FS_READ | XTC_FS_NOFOLLOW, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
	munit_assert_int64(st.bytes, ==, 4);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_open(made, XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_EXCL | XTC_FS_NOFOLLOW, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_open(made, XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_EXCL | XTC_FS_NOFOLLOW, &fd), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_unlink(made), ==, XTC_OK);
	/* TRUNC on a regular file still truncates. */
	munit_assert_int(xtc_fs_open(file, XTC_FS_WRITE | XTC_FS_TRUNC |
	    XTC_FS_NOFOLLOW, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
	munit_assert_int64(st.bytes, ==, 0);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(file), ==, XTC_OK);
	return have_link ? MUNIT_OK : MUNIT_SKIP;
}
#endif

static MunitTest tests[] = {
	{ "/file_io",     test_file_io,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/namespace",   test_namespace,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dir",         test_dir,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tmpdir_env",  test_tmpdir_env,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/einval",      test_einval,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/kind_nofollow", test_kind_nofollow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#else
	{ "/win_nofollow", test_win_nofollow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/fs", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
