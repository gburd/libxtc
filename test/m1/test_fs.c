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
#include <fcntl.h>    /* fcntl(F_GETFD): the close-on-exec check */
#include <pthread.h>  /* the forking thread of /mkstemp_fork_race */
#include <sys/stat.h> /* mkfifo */
#include <sys/wait.h> /* waitpid */
#include <unistd.h>   /* symlink */
#else
#include <io.h>       /* _get_osfhandle */
#include <windows.h>  /* GetHandleInformation */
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
	munit_assert_int(xtc_fs_mkdir_mode(NULL, 0700), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_sync_dir(NULL), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* A unique scratch directory of the temporary directory, named after
 * `tag` and this process, with nothing in it.  Written into dir (cap
 * bytes); the caller removes it. */
static void
scratch_dir(const char *tag, char *dir, size_t cap)
{
	char tmp[512];

	munit_assert_int(xtc_fs_tmpdir(tmp, sizeof tmp), ==, XTC_OK);
	snprintf(dir, cap, "%s/xtcfs-%s-%u", tmp, tag,
	    (unsigned)xtc_rand_u64());
	munit_assert_int(xtc_fs_mkdir(dir), ==, XTC_OK);
}

/*
 * A mode of 0700 makes the directory private, and a file created in it
 * is usable.  POSIX checks the bits the kernel kept; Windows has no
 * mode bits (the mode becomes a DACL), so there the check is that the
 * directory exists and holds a file.
 */
static MunitResult
test_mkdir_mode(const MunitParameter p[], void *d)
{
	char dir[600], sub[700], f[800];
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int fd = -1;
	(void)p; (void)d;

	scratch_dir("mode", dir, sizeof dir);
	snprintf(sub, sizeof sub, "%s/secrets", dir);
	munit_assert_int(xtc_fs_mkdir_mode(sub, 0700), ==, XTC_OK);
	munit_assert_int(xtc_fs_stat(sub, &st), ==, XTC_OK);
	munit_assert_int64(st.kind, ==, XTC_FS_KIND_DIR);
#if !defined(_WIN32)
	{
		struct stat ps;
		munit_assert_int(stat(sub, &ps), ==, 0);
		munit_assert_int(ps.st_mode & 0777, ==, 0700);
	}
#endif
	snprintf(f, sizeof f, "%s/k", sub);
	munit_assert_int(xtc_fs_open(f, XTC_FS_WRITE | XTC_FS_CREATE, &fd), ==,
	    XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	/* A second mkdir of the same name fails, whichever mode. */
	munit_assert_int(xtc_fs_mkdir_mode(sub, 0700), !=, XTC_OK);
	munit_assert_int(xtc_fs_unlink(f), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(sub), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

/* A directory sync after a rename reports success, and refuses a path
 * that is not a directory. */
static MunitResult
test_sync_dir(const MunitParameter p[], void *d)
{
	char dir[600], tmp[700], final[700];
	int fd = -1;
	(void)p; (void)d;

	scratch_dir("syncd", dir, sizeof dir);
	snprintf(tmp, sizeof tmp, "%s/cfg.tmp", dir);
	snprintf(final, sizeof final, "%s/cfg", dir);
	munit_assert_int(xtc_fs_open(tmp, XTC_FS_WRITE | XTC_FS_CREATE, &fd), ==,
	    XTC_OK);
	munit_assert_int(xtc_fs_pwrite(fd, "v2", 2, 0, NULL), ==, XTC_OK);
	munit_assert_int(xtc_fs_fsync(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_rename(tmp, final), ==, XTC_OK);
	munit_assert_int(xtc_fs_sync_dir(dir), ==, XTC_OK);

	munit_assert_int(xtc_fs_sync_dir(final), ==, XTC_E_INVAL);
	munit_assert_int(xtc_fs_sync_dir("/no/such/xtc/dir"), !=, XTC_OK);
	munit_assert_int(xtc_fs_unlink(final), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

/*
 * Every descriptor libxtc hands out is close-on-exec, so a child this
 * process spawns while files are open does not inherit them (report 32).
 * POSIX asks the descriptor for FD_CLOEXEC; Windows asks the underlying
 * handle whether it is inheritable, which is the same guarantee under a
 * different name (CreateProcess with bInheritHandles, or a CRT spawn).
 */
static void
assert_not_inherited(const char *what, int fd)
{
#if defined(_WIN32)
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	DWORD fl = 0;

	munit_assert_int(h != INVALID_HANDLE_VALUE, ==, 1);
	munit_assert_int(GetHandleInformation(h, &fl) != 0, ==, 1);
	if ((fl & HANDLE_FLAG_INHERIT) != 0)
		munit_errorf("%s: handle is inheritable", what);
#else
	int fl = fcntl(fd, F_GETFD);

	munit_assert_int(fl, !=, -1);
	if ((fl & FD_CLOEXEC) == 0)
		munit_errorf("%s: fd %d has no FD_CLOEXEC", what, fd);
#endif
}

static MunitResult
test_cloexec(const MunitParameter p[], void *d)
{
	char dir[600], f[700], tmpl[700];
	int fd = -1, t = -1;
	(void)p; (void)d;

	scratch_dir("cloex", dir, sizeof dir);
	snprintf(f, sizeof f, "%s/held", dir);
	snprintf(tmpl, sizeof tmpl, "%s/tmp-XXXXXX", dir);

	munit_assert_int(xtc_fs_open(f, XTC_FS_WRITE | XTC_FS_CREATE, &fd), ==,
	    XTC_OK);
	assert_not_inherited("xtc_fs_open", fd);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_open(f, XTC_FS_READ, &fd), ==, XTC_OK);
	assert_not_inherited("xtc_fs_open(READ)", fd);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	munit_assert_int(xtc_fs_mkstemp(tmpl, &t), ==, XTC_OK);
	assert_not_inherited("xtc_fs_mkstemp", t);
	munit_assert_int(xtc_fs_close(t), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(tmpl), ==, XTC_OK);

#if !defined(_WIN32)
	/* xtc_fs_dir_t is opaque and its descriptor comes from libc's
	 * opendir, so find it as the one descriptor xtc_fs_dir_open added:
	 * every libc this library runs on opens a directory stream
	 * close-on-exec, and this is where a libc that did not would show. */
	{
		/* One byte per descriptor below FD_SCAN, so the snapshot holds
		 * every descriptor the process already had, however many: a
		 * capped list made the 60th inherited fd look new. */
		enum { FD_SCAN = 1024 };
		static unsigned char before[FD_SCAN];
		xtc_fs_dir_t *it = NULL;
		int k, found = 0;

		for (k = 0; k < FD_SCAN; k++)
			before[k] = fcntl(k, F_GETFD) != -1;
		munit_assert_int(xtc_fs_dir_open(dir, &it), ==, XTC_OK);
		for (k = 0; k < FD_SCAN; k++) {
			if (before[k] || fcntl(k, F_GETFD) == -1)
				continue;
			assert_not_inherited("xtc_fs_dir_open", k);
			found++;
		}
		munit_assert_int(found, ==, 1);
		xtc_fs_dir_close(it);
	}
#endif

	munit_assert_int(xtc_fs_unlink(f), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

/* XTC_FS_DSYNC makes the descriptor O_DSYNC, and only when asked. */
static MunitResult
test_dsync(const MunitParameter p[], void *d)
{
	char dir[600], f[700];
	int fd = -1;
	size_t done = 0;
	(void)p; (void)d;

	scratch_dir("dsync", dir, sizeof dir);
	snprintf(f, sizeof f, "%s/log", dir);
	munit_assert_int(xtc_fs_open(f, XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_DSYNC, &fd), ==, XTC_OK);
#if !defined(_WIN32) && defined(O_DSYNC)
	munit_assert_int(fcntl(fd, F_GETFL) & O_DSYNC, ==, O_DSYNC);
#endif
	munit_assert_int(xtc_fs_pwrite(fd, "commit", 6, 0, &done), ==, XTC_OK);
	munit_assert_size(done, ==, 6);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
#if !defined(_WIN32) && defined(O_DSYNC)
	munit_assert_int(xtc_fs_open(f, XTC_FS_WRITE, &fd), ==, XTC_OK);
	munit_assert_int(fcntl(fd, F_GETFL) & O_DSYNC, ==, 0);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
#endif
	munit_assert_int(xtc_fs_unlink(f), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

#if !defined(_WIN32)
/*
 * xtc_fs_mkstemp's descriptor is close-on-exec from the moment it exists,
 * not one call later: a thread that forks and execs while another
 * creates temporary files must never hand one to its child.  Where the
 * headers have no mkostemp (macOS) the library used to call mkstemp and
 * then set FD_CLOEXEC, and a fork between the two inherited the file.
 *
 * A second thread forks in a loop while this one creates and closes
 * temporary files.  Each child looks, with async-signal-safe calls only,
 * for a descriptor that an exec would keep (no FD_CLOEXEC) and that was
 * not open when the case started, and reports it in its exit status.
 * Descriptors the runner holds (munit's stderr capture is an inheritable
 * tmpfile) are in the snapshot, so they do not count.
 */
enum { RACE_FDS = 256 };
struct mkstemp_race {
	int           stop;
	int           leaked;     /* children that held a new descriptor */
	int           forks;
	unsigned char before[RACE_FDS];   /* open when the case started */
};

static int
child_holds_new(const struct mkstemp_race *r)
{
	pid_t pid = fork();
	int fd, fl, rc = 0;

	if (pid == 0) {
		for (fd = 3; fd < RACE_FDS; fd++) {
			fl = fcntl(fd, F_GETFD);
			if (fl != -1 && (fl & FD_CLOEXEC) == 0 &&
			    !r->before[fd])
				_exit(1);
		}
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &rc, 0) != pid || !WIFEXITED(rc))
		return -1;
	return WEXITSTATUS(rc);
}

static void *
mkstemp_forker(void *arg)
{
	struct mkstemp_race *r = arg;

	while (!xtc_atomic_load_i32(&r->stop, xtc_mo_acquire)) {
		if (child_holds_new(r) == 1)
			xtc_atomic_fetch_add_i32(&r->leaked, 1, xtc_mo_relaxed);
		xtc_atomic_fetch_add_i32(&r->forks, 1, xtc_mo_relaxed);
	}
	return NULL;
}

static MunitResult
test_mkstemp_fork_race(const MunitParameter p[], void *d)
{
	char dir[600], tmpl[700];
	struct mkstemp_race r;
	pthread_t th;
	int fd = -1, made = 0, k;
	int64_t t0;
	(void)p; (void)d;

	scratch_dir("mkrace", dir, sizeof dir);
	memset(&r, 0, sizeof r);
	for (k = 0; k < RACE_FDS; k++)
		r.before[k] = fcntl(k, F_GETFD) != -1;
	munit_assert_int(child_holds_new(&r), ==, 0);
	munit_assert_int(pthread_create(&th, NULL, mkstemp_forker, &r), ==, 0);
	/* At least two seconds and 200 children (the old window is a few
	 * instructions wide, so it needs the volume), at most 20 s. */
	t0 = xtc_clock_mono();
	while (xtc_clock_mono() - t0 < 20000LL * 1000 * 1000 &&
	    (xtc_clock_mono() - t0 < 2000LL * 1000 * 1000 ||
	    xtc_atomic_load_i32(&r.forks, xtc_mo_relaxed) < 200)) {
		snprintf(tmpl, sizeof tmpl, "%s/r-XXXXXX", dir);
		munit_assert_int(xtc_fs_mkstemp(tmpl, &fd), ==, XTC_OK);
		munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
		munit_assert_int(xtc_fs_unlink(tmpl), ==, XTC_OK);
		made++;
	}
	xtc_atomic_store_i32(&r.stop, 1, xtc_mo_release);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_logf(MUNIT_LOG_INFO, "%d temporary files, %d children, %d held "
	    "one", made, xtc_atomic_load_i32(&r.forks, xtc_mo_relaxed),
	    xtc_atomic_load_i32(&r.leaked, xtc_mo_relaxed));
	munit_assert_int(xtc_atomic_load_i32(&r.leaked, xtc_mo_relaxed), ==,
	    0);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}
#endif

/*
 * A modification time is finer than a second, so a cache keyed on
 * (size, mtime) sees two writes one second apart as two.  The whole
 * second is a legal value of a sub-second clock, so the check is over a
 * run of files: every one landing exactly on a second means the
 * resolution IS a second (Windows before this release, where the CRT's
 * st_mtime was the only source).
 */
static MunitResult
test_mtime_resolution(const MunitParameter p[], void *d)
{
	char dir[600], f[700];
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int fd = -1, i, sub = 0;
	(void)p; (void)d;

	scratch_dir("mtime", dir, sizeof dir);
	for (i = 0; i < 16; i++) {
		snprintf(f, sizeof f, "%s/t%d", dir, i);
		munit_assert_int(xtc_fs_open(f, XTC_FS_WRITE | XTC_FS_CREATE,
		    &fd), ==, XTC_OK);
		munit_assert_int(xtc_fs_pwrite(fd, "x", 1, 0, NULL), ==, XTC_OK);
		/* fstat of the open descriptor and stat of the path must
		 * report the same time, to the same resolution. */
		munit_assert_int(xtc_fs_fstat(fd, &st), ==, XTC_OK);
		munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
		if (st.mtime_ns % 1000000000LL != 0)
			sub++;
		munit_assert_int(xtc_fs_stat(f, &st), ==, XTC_OK);
		if (st.mtime_ns % 1000000000LL != 0)
			sub++;
		munit_assert_int(xtc_fs_lstat(f, &st), ==, XTC_OK);
		if (st.mtime_ns % 1000000000LL != 0)
			sub++;
		munit_assert_int64(st.mtime_ns, >, 1700000000000000000LL);
		munit_assert_int(xtc_fs_unlink(f), ==, XTC_OK);
	}
	munit_assert_int(sub, >, 0);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

/*
 * An atomic config write: rename the new file over the live one while
 * another reader holds the live one open.  POSIX detaches the name from
 * the open file; Windows needed the POSIX-semantics rename to do the
 * same (MoveFileEx fails with a sharing violation against any CRT
 * reader).  The holder keeps reading what it opened.
 */
static MunitResult
test_rename_while_open(const MunitParameter p[], void *d)
{
	char dir[600], live[700], next[700], buf[8];
	int held = -1, fd = -1;
	size_t got = 0;
	(void)p; (void)d;

	scratch_dir("ropen", dir, sizeof dir);
	snprintf(live, sizeof live, "%s/cfg", dir);
	snprintf(next, sizeof next, "%s/cfg.new", dir);
	munit_assert_int(xtc_fs_open(live, XTC_FS_WRITE | XTC_FS_CREATE, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_pwrite(fd, "old", 3, 0, NULL), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_open(next, XTC_FS_WRITE | XTC_FS_CREATE, &fd),
	    ==, XTC_OK);
	munit_assert_int(xtc_fs_pwrite(fd, "new", 3, 0, NULL), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);

	/* A reader holds the destination open across the rename. */
	munit_assert_int(xtc_fs_open(live, XTC_FS_READ, &held), ==, XTC_OK);
	munit_assert_int(xtc_fs_rename(next, live), ==, XTC_OK);

	memset(buf, 0, sizeof buf);
	munit_assert_int(xtc_fs_pread(held, buf, 3, 0, &got), ==, XTC_OK);
	munit_assert_size(got, ==, 3);
	munit_assert_memory_equal(3, buf, "old");
	munit_assert_int(xtc_fs_close(held), ==, XTC_OK);

	/* The name now resolves to the new file, and the old name is gone. */
	memset(buf, 0, sizeof buf);
	munit_assert_int(xtc_fs_open(live, XTC_FS_READ, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_pread(fd, buf, 3, 0, &got), ==, XTC_OK);
	munit_assert_memory_equal(3, buf, "new");
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_exists(next), ==, 0);

	/* An unlink of a file somebody holds open succeeds too, and the
	 * holder keeps reading it. */
	munit_assert_int(xtc_fs_open(live, XTC_FS_READ, &held), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(live), ==, XTC_OK);
	memset(buf, 0, sizeof buf);
	munit_assert_int(xtc_fs_pread(held, buf, 3, 0, &got), ==, XTC_OK);
	munit_assert_memory_equal(3, buf, "new");
	munit_assert_int(xtc_fs_close(held), ==, XTC_OK);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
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
	{ "/mkdir_mode",  test_mkdir_mode,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sync_dir",    test_sync_dir,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cloexec",     test_cloexec,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dsync",       test_dsync,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/mkstemp_fork_race", test_mkstemp_fork_race, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/mtime_res",   test_mtime_resolution, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/rename_open", test_rename_while_open, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/kind_nofollow", test_kind_nofollow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#else
	{ "/win_nofollow", test_win_nofollow, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/fs", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
