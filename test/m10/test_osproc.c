/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m10/test_osproc.c -- xtc_osproc_spawn (R3) verification.
 */

#include "munit.h"

#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_osproc.h"
#include "xtc_io.h"
#include "xtc_log.h"
#include "xtc_sync.h"
#include "xtc_thread.h"
#include "xtc_tls.h"

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <winsock2.h>    /* must precede windows.h */
#include <ws2tcpip.h>
#include <windows.h>
#ifndef SIGKILL
#define SIGKILL 9        /* not in the MSVC CRT's <signal.h>; the number
                          * xtc_osproc_signal maps to TerminateProcess */
#endif
#ifndef SIGUSR1
#define SIGUSR1 10       /* nor is this one, the signal it must refuse */
#endif
#else
#include <pthread.h>
#include <unistd.h>
#include <sys/wait.h>
#endif

#if !defined(_WIN32)
#include "loop_int.h" /* loop->io: a file read in flight on it */

/* ---- bad opts ---- */
static MunitResult
test_bad_opts(const MunitParameter p[], void *d)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	char *const argv[] = { "/bin/true", NULL };
	(void)p; (void)d;

	munit_assert_int(xtc_osproc_spawn(NULL, &h), ==, XTC_E_INVAL);
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	/* neither argv nor fn */
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_INVAL);
	/* both argv and fn */
	o.argv = argv;
	o.fn   = (int (*)(int, void *))1;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* ---- exec a program; reap with try_wait (off-loop) ---- */
static int
run_exec(char *const argv[], int *exitcode)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	int spins, st = 0, rc;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	if (xtc_osproc_spawn(&o, &h) != XTC_OK)
		return -1;
	munit_assert_int(xtc_osproc_pid(h), >, 0);
	for (spins = 0; spins < 5000; spins++) {
		rc = xtc_osproc_try_wait(h, &st);
		if (rc == XTC_OK) break;
		munit_assert_int(rc, ==, XTC_E_AGAIN);
		{ struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_true(WIFEXITED(st));
	*exitcode = WEXITSTATUS(st);
	xtc_osproc_destroy(h);
	return 0;
}

static MunitResult
test_exec_true_false(const MunitParameter p[], void *d)
{
	/* Launch a program that exits 0, and one that exits 1.  Prefer
	 * /usr/bin/env (PATH-resolves the command, so it does not depend
	 * on where true/false live -- /bin on Linux, /usr/bin on macOS);
	 * fall back to /bin/sh -c, which every POSIX host provides.  (On
	 * Windows xtc_osproc is XTC_E_NOSYS; a future Win32 port would
	 * launch via cmd.exe /c.) */
	char *const env_t[] = { "/usr/bin/env", "true",  NULL };
	char *const env_f[] = { "/usr/bin/env", "false", NULL };
	char *const sh_t[]  = { "/bin/sh", "-c", "exit 0", NULL };
	char *const sh_f[]  = { "/bin/sh", "-c", "exit 1", NULL };
	int have_env = (access("/usr/bin/env", X_OK) == 0);
	int code = -1;
	(void)p; (void)d;

	munit_assert_int(run_exec(have_env ? env_t : sh_t, &code), ==, 0);
	munit_assert_int(code, ==, 0);
	munit_assert_int(run_exec(have_env ? env_f : sh_f, &code), ==, 0);
	munit_assert_int(code, ==, 1);
	return MUNIT_OK;
}

/* ---- fd-leak: a non-CLOEXEC parent fd must NOT reach the exec'd child
 * (CWE-403).  Dup the write end of a pipe to a fixed, high fd number
 * (unlikely to be reused by the shell for its own bookkeeping), then
 * exec a shell that attempts to write a sentinel byte to that fd.  If
 * the fd leaked, the write succeeds and the parent reads the sentinel;
 * with the pre-exec sweep the fd is closed, the write fails, and no
 * sentinel arrives.  We assert nothing arrives. */
/* Single digit: dash / POSIX sh only accept single-digit fd numbers in a
 * >&N redirect (fd >= 10 is a bash extension).  fds 8-9 are not used by
 * the shell for its own bookkeeping, so fd 9 survives to the echo. */
#define XTC_LEAK_FD 9
static MunitResult
test_no_fd_leak(const MunitParameter p[], void *d)
{
	int pfd[2];
	char arg[96];
	char *argv[4];
	int code = -1;
	char rb[4];
	ssize_t got;
	(void)p; (void)d;

	if (pipe(pfd) != 0)
		return MUNIT_SKIP;
	/* Move the write end to the fixed probe fd; keep read end for the
	 * parent.  dup2 clears CLOEXEC on the target, so this fd is exactly
	 * the kind of plain, inheritable descriptor the sweep must close. */
	if (dup2(pfd[1], XTC_LEAK_FD) != XTC_LEAK_FD) {
		(void)close(pfd[0]); (void)close(pfd[1]);
		return MUNIT_SKIP;
	}
	(void)close(pfd[1]);

	(void)snprintf(arg, sizeof arg,
	    "echo -n LEAK >&%d 2>/dev/null; exit 0", XTC_LEAK_FD);
	argv[0] = "/bin/sh"; argv[1] = "-c"; argv[2] = arg; argv[3] = NULL;

	munit_assert_int(run_exec(argv, &code), ==, 0);
	munit_assert_int(code, ==, 0);

	/* Close our probe write-fd so the read end sees EOF rather than
	 * blocking; then a non-blocking read must return 0 (EOF) -- i.e.
	 * the child wrote nothing because its copy of the fd was closed. */
	(void)close(XTC_LEAK_FD);
	{
		int fl = fcntl(pfd[0], F_GETFL, 0);
		(void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
	}
	got = read(pfd[0], rb, sizeof rb);
	(void)close(pfd[0]);
	munit_assert_int((int)got, <=, 0);   /* 0 = EOF, no sentinel = no leak */
	return MUNIT_OK;
}

/*
 * A forked callback does not hold the parent's descriptors either.
 * Through 2026.12.31 it held all of them: the parent's sockets, and the
 * control channels of its other children, on which it could ask them
 * for work and read the answers.
 */
struct fn_fds {
	int kept;      /* in keep_fds */
	int others[2]; /* below and above it: not */
};

/* Exit status: bit 0, 1: others[i] is open; 2: kept is not; 3: the
 * control descriptor is not. */
static int
child_look(int ctrl_fd, void *arg)
{
	const struct fn_fds *f = arg;

	return (fcntl(f->others[0], F_GETFD) >= 0 ? 1 : 0) |
	    (fcntl(f->others[1], F_GETFD) >= 0 ? 2 : 0) |
	    (fcntl(f->kept, F_GETFD) < 0 ? 4 : 0) |
	    (fcntl(ctrl_fd, F_GETFD) < 0 ? 8 : 0);
}

/* Spawn child_look with a keep list; its exit status, or -rc. */
static int
look(struct fn_fds *f, const int *keep, int64_t n)
{
	xtc_osproc_opts_t o = XTC_OSPROC_OPTS_INIT;
	xtc_osproc_t *h = NULL;
	int rc, st = 0;

	o.fn = child_look;
	o.arg = f;
	o.ctrl_socket = 1;
	o.keep_fds = keep;
	o.n_keep_fds = n;
	if ((rc = xtc_osproc_spawn(&o, &h)) != XTC_OK)
		return rc;
	munit_assert_int(xtc_osproc_wait(h, &st, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	return WEXITSTATUS(st);
}

static MunitResult
test_fn_no_fd_leak(const MunitParameter p[], void *d)
{
	struct fn_fds f;
	int pfd[2], keep[3];

	(void)p;
	(void)d;
	munit_assert_int(pipe(pfd), ==, 0);
	f.others[0] = pfd[0];
	f.kept = fcntl(pfd[1], F_DUPFD, 60);
	f.others[1] = fcntl(pfd[1], F_DUPFD, 80);
	munit_assert_int(f.kept, >=, 60);
	munit_assert_int(f.others[1], >=, 80);

	munit_assert_int(look(&f, NULL, 0), ==, 4);
	/* Unsorted, with a duplicate and a standard one. */
	keep[0] = f.kept;
	keep[1] = 1;
	keep[2] = f.kept;
	munit_assert_int(look(&f, keep, 3), ==, 0);
	munit_assert_int(look(&f, NULL, XTC_OSPROC_KEEP_ALL), ==, 3);
	munit_assert_int(look(&f, NULL, 1), ==, XTC_E_INVAL);
	munit_assert_int(look(&f, keep, -2), ==, XTC_E_INVAL);
	keep[1] = -1;
	munit_assert_int(look(&f, keep, 3), ==, XTC_E_INVAL);

	(void)close(f.kept);
	(void)close(f.others[1]);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	return MUNIT_OK;
}

/*
 * The library remembers some descriptors by number, and the child reuses
 * the numbers it closed: the default logger must not write into the
 * child's new descriptor, nor that one be taken for a TLS session.
 */
int __xtc_tls_fd_bind(int fd, xtc_tls_t *tls);

/* Exit status: bit 0: the logger wrote into *arg, a new pipe here; bit
 * 1: *arg still names the parent's session. */
static int
child_reuse(int ctrl_fd, void *arg)
{
	int fd = *(const int *)arg, pfd[2], r;
	char c;

	(void)ctrl_fd;
	if (pipe(pfd) != 0 || dup2(pfd[1], fd) != fd ||
	    fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0)
		return 64;
	r = xtc_tls_by_fd(fd) != NULL ? 2 : 0;
	xtc_logf(XTC_LOG_WARN, "test_osproc: a forked child's log line");
	(void)xtc_log_drain(xtc_log_default());
	if (read(pfd[0], &c, 1) == 1)
		r |= 1;
	return r;
}

static MunitResult
test_fn_fd_reuse(const MunitParameter p[], void *d)
{
	xtc_log_opts_t lo = XTC_LOG_OPTS_INIT;
	xtc_log_t *log = NULL, *prev = NULL;
	xtc_osproc_t *h = NULL;
	int pfd[2], fd, st = 0;

	(void)p;
	(void)d;
	munit_assert_int(pipe(pfd), ==, 0);
	fd = fcntl(pfd[1], F_DUPFD, 60);
	munit_assert_int(fd, >=, 60);
	lo.sink_fd = fd;
	munit_assert_int(xtc_log_create(&lo, &log), ==, XTC_OK);
	munit_assert_int(xtc_log_swap_default(log, &prev), ==, XTC_OK);
	/* The table only compares the pointer. */
	munit_assert_int(__xtc_tls_fd_bind(fd, (xtc_tls_t *)(void *)&lo), ==,
	    XTC_OK);
	munit_assert_int(xtc_osproc_isolated_spawn("reuse", child_reuse, &fd,
	    &h), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(h, &st, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	/* The parent's are as they were. */
	munit_assert_not_null(xtc_tls_by_fd(fd));
	munit_assert_int(__xtc_tls_fd_bind(fd, NULL), ==, XTC_OK);
	munit_assert_int(xtc_log_swap_default(prev, &log), ==, XTC_OK);
	xtc_log_destroy(log);
	(void)close(fd);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	return MUNIT_OK;
}

/*
 * A forked callback may destroy a loop it inherited, before or after it
 * makes its own.  The copy remembers descriptors that the child has
 * closed, and destroying it closed their numbers, which the child's own
 * loops had.  The child makes N_NEW loops, whose descriptors are the
 * lowest free ones, so that they cover the numbers of the copy.
 */
#define N_NEW 16
static xtc_loop_t *g_old_loop;
static xtc_osproc_t *g_old_proc; /* and a sibling's handle, if set */
static int g_loop_ok;

/* A wait on a descriptor and a timer, which need the loop's own. */
static void
loop_user(void *arg)
{
	uint32_t ev = 0;
	int pfd[2];
	char c;

	(void)arg;
	(void)xtc_proc_sleep(1000LL * 1000);
	if (pipe(pfd) != 0)
		return;
	g_loop_ok = write(pfd[1], "x", 1) == 1 &&
	    xtc_proc_wait_fd(pfd[0], XTC_IO_READABLE, 1000LL * 1000 * 1000,
	        &ev) == XTC_OK &&
	    read(pfd[0], &c, 1) == 1;
	(void)close(pfd[0]);
	(void)close(pfd[1]);
}

static int
loop_works(xtc_loop_t *l)
{
	g_loop_ok = 0;
	return xtc_proc_spawn(l, loop_user, NULL, NULL, NULL) == XTC_OK &&
	    xtc_loop_run(l) == XTC_OK && g_loop_ok;
}

/* *arg: destroy the inherited loop first.  Exit status 42: all is well. */
static int
child_old_loop(int ctrl_fd, void *arg)
{
	xtc_loop_t *l[N_NEW];
	int i, first = *(const int *)arg;

	(void)ctrl_fd;
	(void)alarm(5); /* a loop without its descriptors may never return */
	if (first)
		xtc_loop_destroy(g_old_loop);
	for (i = 0; i < N_NEW; i++)
		if (xtc_loop_create(&l[i]) != XTC_OK)
			return 1;
	if (!first)
		xtc_loop_destroy(g_old_loop);
	xtc_osproc_destroy(g_old_proc);
	for (i = 0; i < N_NEW; i++) {
		if (!loop_works(l[i]))
			return 2;
		xtc_loop_destroy(l[i]);
	}
	return 42;
}

/* Lives until its parent closes the channel or ends it. */
static int
child_sibling(int ctrl_fd, void *arg)
{
	char c;

	(void)arg;
	return (int)read(ctrl_fd, &c, 1);
}

/*
 * xtc_thrd_wait keeps a descriptor for each thread.  The child's first
 * wait polled and read the parent's number, whatever the child had there.
 */
static int
thrd_wait_once(void)
{
	xtc_wait_item_t w;
	int rc;

	memset(&w, 0, sizeof w);
	w.kind = XTC_WAIT_NOTIFY;
	w.fd = -1;
	if (xtc_notify_create(NULL, &w.notify) != XTC_OK)
		return XTC_E_NOMEM;
	rc = xtc_thrd_wait(&w, 1, 10LL * 1000 * 1000, NULL);
	xtc_notify_destroy(w.notify);
	return rc;
}

/* Put a pipe that holds one byte on every free number, and wait. */
static int
child_thrd_wait(int ctrl_fd, void *arg)
{
	int pfd[2], i;
	char c;

	(void)ctrl_fd;
	(void)arg;
	if (pipe(pfd) != 0 || fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0 ||
	    write(pfd[1], "x", 1) != 1)
		return 1;
	for (i = 3; i < 64; i++)
		if (fcntl(i, F_GETFD) < 0 && dup2(pfd[0], i) != i)
			return 2;
	if (thrd_wait_once() != V3_RUNOUT)
		return 3;
	return read(pfd[0], &c, 1) == 1 ? 42 : 4;
}

static MunitResult
test_fn_thrd_wait(const MunitParameter p[], void *d)
{
	xtc_osproc_t *h = NULL;
	int fd, st = 0;

	(void)p;
	(void)d;
	munit_assert_int(fd = dup(0), >=, 0);
	(void)close(fd);
	munit_assert_int(fd, <, 60); /* the channel's number, or near it */
	munit_assert_int(thrd_wait_once(), ==, V3_RUNOUT);
	munit_assert_int(xtc_osproc_isolated_spawn("tw", child_thrd_wait, NULL,
	                     &h),
	    ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(h, &st, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 42);
	return MUNIT_OK;
}

/* child_old_loop in a callback child; its exit status. */
static int
old_loop_child(int first, int64_t n_keep)
{
	xtc_osproc_opts_t o = XTC_OSPROC_OPTS_INIT;
	xtc_osproc_t *h = NULL;
	int st = 0;

	o.fn = child_old_loop;
	o.arg = &first;
	o.n_keep_fds = n_keep;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(h, &st, 10000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_osproc_destroy(h);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

static MunitResult
test_fn_old_loop(const MunitParameter p[], void *d)
{
	int first, fd;

	(void)p;
	(void)d;
	/* The copy's first number, which the child's loops must reach: each
	 * takes one at least, from 3 on. */
	munit_assert_int(fd = dup(0), >=, 0);
	(void)close(fd);
	munit_assert_int(fd, <, 3 + N_NEW);
	munit_assert_int(xtc_loop_create(&g_old_loop), ==, XTC_OK);
	munit_assert_true(loop_works(g_old_loop));
	for (first = 0; first < 2; first++) {
		munit_assert_int(old_loop_child(first, 0), ==, 42);
		munit_assert_int(old_loop_child(first, XTC_OSPROC_KEEP_ALL), ==,
		    42);
	}
	munit_assert_int(xtc_osproc_isolated_spawn("sib", child_sibling, NULL,
	                     &g_old_proc),
	    ==, XTC_OK);
	munit_assert_int(old_loop_child(1, 0), ==, 42);
	munit_assert_int(xtc_osproc_signal(g_old_proc, SIGKILL), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(g_old_proc, NULL,
	                     10000LL * 1000 * 1000),
	    ==, XTC_OK);
	xtc_osproc_destroy(g_old_proc);
	g_old_proc = NULL;
	munit_assert_true(loop_works(g_old_loop));
	xtc_loop_destroy(g_old_loop);
	return MUNIT_OK;
}

/* The same while the inherited loop has a file read in the kernel: the
 * child, which waited for the read in vain, aborted.  The read still
 * ends in the parent. */
static MunitResult
test_fn_old_loop_aio(const MunitParameter p[], void *d)
{
	xtc_aio_t a;
	char b[8];
	int pfd[2];

	(void)p;
	(void)d;
	if (strcmp(xtc_io_backend_name(), "uring") != 0)
		return MUNIT_SKIP; /* no other backend reads a pipe like this */
	munit_assert_int(pipe(pfd), ==, 0);
	memset(&a, 0, sizeof a);
	a.size = sizeof a;
	a.fd = pfd[0];
	a.op = XTC_AIO_PREAD;
	a.buf = b;
	a.len = sizeof b;
	munit_assert_int(xtc_loop_create(&g_old_loop), ==, XTC_OK);
	munit_assert_int(xtc_io_aio_submit(g_old_loop->io, &a), ==, XTC_OK);
	munit_assert_int(old_loop_child(1, 0), ==, 42);
	munit_assert_int((int)write(pfd[1], "x", 1), ==, 1);
	xtc_loop_destroy(g_old_loop); /* waits for the read */
	munit_assert_int(a.res, ==, 1);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	return MUNIT_OK;
}

#if defined(__linux__)
/*
 * A forked callback does not share the parent's io_uring rings.  They
 * are shared mappings, which a fork does not copy: through 2026.12.31 a
 * child that wrote there forged the parent's completions, and one that
 * filled them with rubbish ended the parent with a SIGSEGV.
 */
static xtc_loop_t *g_ring_loop; /* created, never run */

/* How many io_uring areas this process has mapped, plus how many
 * descriptors with which it could map one; 100 or more: cannot tell. */
static int
rings_held(void)
{
	static char buf[1 << 19];
	char path[32], to[64];
	size_t n = 0;
	ssize_t r;
	char *l, *e;
	int fd, held = 0;

	if ((fd = open("/proc/self/maps", O_RDONLY)) < 0)
		return 100;
	while (n < sizeof buf - 1 &&
	    (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0)
		n += (size_t)r;
	(void)close(fd);
	if (n == sizeof buf - 1)
		return 101; /* not all of it */
	buf[n] = '\0';
	for (l = buf; (e = strchr(l, '\n')) != NULL; l = e + 1) {
		*e = '\0';
		held += strstr(l, " rw-s ") != NULL &&
		    strstr(l, "[io_uring]") != NULL;
	}
	for (fd = 0; fd < 256; fd++) {
		(void)snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
		if ((r = readlink(path, to, sizeof to - 1)) <= 0)
			continue;
		to[r] = '\0';
		held += strstr(to, "[io_uring]") != NULL;
	}
	return held;
}

static int
child_rings(int ctrl_fd, void *arg)
{
	(void)ctrl_fd;
	(void)arg;
	return rings_held();
}

static void
ring_sleeper(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(1000LL * 1000);
}

/* Free the loop that came with the fork, and run and free another. */
static int
child_reloops(int ctrl_fd, void *arg)
{
	xtc_loop_t *l = NULL;

	(void)ctrl_fd;
	(void)arg;
	xtc_loop_destroy(g_ring_loop);
	if (xtc_loop_create(&l) != XTC_OK ||
	    xtc_proc_spawn(l, ring_sleeper, NULL, NULL, NULL) != XTC_OK ||
	    xtc_loop_run(l) != XTC_OK)
		return 102;
	xtc_loop_destroy(l);
	return rings_held();
}

static int
ring_child(int (*fn)(int, void *), int64_t n_keep)
{
	xtc_osproc_opts_t o = XTC_OSPROC_OPTS_INIT;
	xtc_osproc_t *h = NULL;
	int st = 0;

	o.fn = fn;
	o.n_keep_fds = n_keep;
	if (xtc_osproc_spawn(&o, &h) != XTC_OK)
		return -1;
	if (xtc_osproc_wait(h, &st, 10000LL * 1000 * 1000) != XTC_OK ||
	    !WIFEXITED(st))
		st = -1;
	xtc_osproc_destroy(h);
	return st < 0 ? -1 : WEXITSTATUS(st);
}

struct ring_ctx {
	xtc_exec_t *e;
	int here;     /* rings_held in this process */
	int there[2]; /* and in each child */
	int after;    /* this process's loop still works: 1 */
};

static void
ring_proc(void *arg)
{
	struct ring_ctx *c = arg;

	c->here = rings_held();
	c->there[0] = ring_child(child_rings, 0);
	c->there[1] = ring_child(child_rings, XTC_OSPROC_KEEP_ALL);
	c->after = xtc_proc_sleep(5LL * 1000 * 1000) == XTC_OK;
	(void)xtc_exec_stop(c->e);
}

static int g_ring_stop;

static void *
ring_churn(void *arg)
{
	xtc_loop_t *l;

	(void)arg;
	while (!xtc_atomic_load_i32(&g_ring_stop, xtc_mo_acquire)) {
		l = NULL;
		if (xtc_loop_create(&l) == XTC_OK)
			xtc_loop_destroy(l);
	}
	return NULL;
}

static MunitResult
test_fn_no_ring_share(const MunitParameter p[], void *d)
{
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	struct ring_ctx c;
	pthread_t t[2];
	int i, n, st, held = 0;
	pid_t pid;

	(void)p;
	(void)d;
	munit_assert_int(xtc_loop_create(&g_ring_loop), ==, XTC_OK);
	n = rings_held();
	if (strcmp(xtc_io_backend_name(), "uring") != 0 || n == 0 || n >= 100) {
		xtc_loop_destroy(g_ring_loop);
		return MUNIT_SKIP; /* not io_uring, or /proc cannot tell */
	}
	munit_assert_int(ring_child(child_reloops, 0), ==, 0);

	/* A child of two running loops, each with its preemption ring, and
	 * the idle loop. */
	memset(&c, 0, sizeof c);
	eo.n_loops = 2;
	munit_assert_int(xtc_exec_create(&eo, &c.e), ==, XTC_OK);
	munit_assert_int(xtc_exec_set_preempt(c.e, 1000LL * 1000), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(c.e, 0), ring_proc, &c,
	                     NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_exec_run(c.e), ==, XTC_OK);
	xtc_exec_destroy(c.e);
	munit_assert_int(c.here, >, n);
	munit_assert_int(c.there[0], ==, 0);
	munit_assert_int(c.there[1], ==, 0);
	munit_assert_int(c.after, ==, 1);

	/* Children forked while other threads create and free rings. */
	xtc_atomic_store_i32(&g_ring_stop, 0, xtc_mo_release);
	for (i = 0; i < 2; i++)
		munit_assert_int(pthread_create(&t[i], NULL, ring_churn, NULL),
		    ==, 0);
	for (i = 0; i < 150; i++)
		held += ring_child(child_rings, 0) != 0;
	xtc_atomic_store_i32(&g_ring_stop, 1, xtc_mo_release);
	for (i = 0; i < 2; i++)
		munit_assert_int(pthread_join(t[i], NULL), ==, 0);
	munit_assert_int(held, ==, 0);

	/* A program's own fork is as it was: it has the rings, and may free
	 * the loop and make another. */
	munit_assert_int(pid = fork(), >=, 0);
	if (pid == 0)
		_exit(
		    rings_held() == n && child_reloops(-1, NULL) == 0 ? 42 : 1);
	munit_assert_int(waitpid(pid, &st, 0), ==, pid);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 42);
	xtc_loop_destroy(g_ring_loop);
	return MUNIT_OK;
}
#endif /* __linux__ */

/* ---- fork callback + control socket + cooperative wait (on a loop) ---- */
static int g_ok;

/* Child: send a known byte string on the control fd, then exit 7. */
static int
child_ping(int ctrl_fd, void *arg)
{
	const char *msg = "PING";
	(void)arg;
	if (ctrl_fd >= 0)
		{ ssize_t wr = write(ctrl_fd, msg, 4); (void)wr; }
	return 7;
}

static void
parent_proc(void *arg)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	int cfd, st = 0, rc;
	char buf[8];
	uint32_t rev = 0;
	size_t got = 0;
	(void)arg;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.fn = child_ping;
	o.ctrl_socket = 1;
	if (xtc_osproc_spawn(&o, &h) != XTC_OK) return;

	cfd = xtc_osproc_ctrl_fd(h);
	if (cfd < 0) { xtc_osproc_destroy(h); return; }

	/* Read the 4-byte PING from the (non-blocking) parent end, parking
	 * on readability via the loop. */
	while (got < 4) {
		ssize_t n = read(cfd, buf + got, sizeof buf - got);
		if (n > 0) { got += (size_t)n; continue; }
		if (n == 0) break;            /* child closed */
		if (xtc_proc_wait_fd(cfd, XTC_IO_READABLE,
		    2000LL * 1000 * 1000, &rev) != XTC_OK)
			break;
	}

	rc = xtc_osproc_wait(h, &st, 2000LL * 1000 * 1000);
	if (rc == XTC_OK && got == 4 && memcmp(buf, "PING", 4) == 0 &&
	    WIFEXITED(st) && WEXITSTATUS(st) == 7)
		xtc_atomic_store_i32(&g_ok, 1, xtc_mo_seq_cst);

	xtc_osproc_destroy(h);
}

static MunitResult
test_fn_ctrl_wait(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_ok, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, parent_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_ok, xtc_mo_seq_cst), ==, 1);
	return MUNIT_OK;
}

/* ---- signal a long-lived child ---- */
static int g_sig_ok;

static int
child_sleep(int ctrl_fd, void *arg)
{
	(void)ctrl_fd; (void)arg;
	for (;;) { struct timespec ts = { 1, 0 }; nanosleep(&ts, NULL); }
	return 0;
}

static void
signal_proc(void *arg)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	int st = 0;
	(void)arg;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.fn = child_sleep;
	if (xtc_osproc_spawn(&o, &h) != XTC_OK) return;

	munit_assert_int(xtc_osproc_signal(h, SIGTERM), ==, XTC_OK);
	if (xtc_osproc_wait(h, &st, 2000LL * 1000 * 1000) == XTC_OK &&
	    WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)
		xtc_atomic_store_i32(&g_sig_ok, 1, xtc_mo_seq_cst);
	xtc_osproc_destroy(h);
}

static MunitResult
test_signal(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_sig_ok, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, signal_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_sig_ok, xtc_mo_seq_cst), ==, 1);
	return MUNIT_OK;
}

/* ---- wait with mail queued ----
 * xtc_osproc_wait leaves the caller's mail alone, so a message queued
 * before the wait must not end its park on the pidfd.  Before 2.2 the
 * wait used a mail-sensitive xtc_proc_wait_fd and spun for the child's
 * whole life (a 300 ms child cost 300 ms of CPU).  Bound: 100 ms of
 * process CPU for a 300 ms child; the message is still there after. */
static int g_mw_ok;
static double g_mw_cpu;

static double
mw_cpu_secs(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
		return 0;
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void
mail_wait_proc(void *arg)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	char *const argv[] = { "/bin/sh", "-c", "sleep 0.3", NULL };
	int status = 0;
	double c0;
	(void)arg;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	(void)xtc_send(xtc_self(), "m", 1);
	if (xtc_osproc_spawn(&o, &h) != XTC_OK)
		return;
	c0 = mw_cpu_secs();
	if (xtc_osproc_wait(h, &status, 5000LL * 1000 * 1000) == XTC_OK &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
	    xtc_proc_mailbox_stats(xtc_self(), &st) == XTC_OK && st.depth == 1)
		xtc_atomic_store_i32(&g_mw_ok, 1, xtc_mo_seq_cst);
	g_mw_cpu = mw_cpu_secs() - c0;
	xtc_osproc_destroy(h);
}

static MunitResult
test_wait_with_mail(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	xtc_atomic_store_i32(&g_mw_ok, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mail_wait_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_mw_ok, xtc_mo_seq_cst), ==, 1);
	munit_assert_double(g_mw_cpu, <, 0.1);
	return MUNIT_OK;
}

/* Off a fiber, a plain thread waits for a child that does not exit by
 * itself: a 50 ms timed wait must take about 50 ms, and a 300 ms one
 * must sleep, not spin.  (A child that ran 300 ms raced the waits on a
 * loaded runner.)  Through 2.7 the pidfd wait refused a plain thread, its
 * fallback xtc_proc_sleep did too, and the loop spun: the timed wait
 * returned at once and the full wait burned a CPU for 300 ms. */
static MunitResult
test_wait_off_fiber(const MunitParameter p[], void *d)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	char *const argv[] = { "/bin/sh", "-c", "sleep 30", NULL };
	int status = 0;
	int64_t t0;
	double c0;
	(void)p;
	(void)d;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	t0 = xtc_clock_mono();
	munit_assert_int(xtc_osproc_wait(h, &status, 50LL * 1000 * 1000), ==,
	    V3_RUNOUT); /* 3.0: xtc_osproc_wait */
	munit_assert_int64(xtc_clock_mono() - t0, >=, 40LL * 1000 * 1000);
	/* A 300 ms wait on the still-running child must sleep, not spin;
	 * then stop it and reap it. */
	c0 = mw_cpu_secs();
	munit_assert_int(xtc_osproc_wait(h, &status, 300LL * 1000 * 1000), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_double(mw_cpu_secs() - c0, <, 0.1);
	munit_assert_int(xtc_osproc_signal(h, SIGKILL), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(h, &status, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	munit_assert_true(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
	xtc_osproc_destroy(h);
	return MUNIT_OK;
}

/* A pidfd the io backend cannot register: the wait must poll for the
 * exit instead of failing.  Every number below 1024 is taken before
 * the spawn, so the pidfd lands past FD_SETSIZE, which the select
 * backend refuses with XTC_E_RESOURCE (the other backends take it, and
 * the case passes there either way).  Through v2026.12.18 that code
 * ended the wait; the xtc_xproc relay that waits on a child this way
 * then reported a live child as NOCONNECTION. */
#define HI_FD_FLOOR 1024
static int g_hi_rc = 1;
static int g_hi_status = -1;
static int g_hi_pidfd_high;

static void
high_pidfd_proc(void *arg)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	char *const argv[] = { "/bin/sh", "-c", "sleep 0.1", NULL };
	int fill[HI_FD_FLOOR];
	int n = 0, fd, probe;
	(void)arg;

	while (n < HI_FD_FLOOR && (fd = open("/dev/null", O_RDONLY)) >= 0 &&
	    fd < HI_FD_FLOOR)
		fill[n++] = fd;
	if (fd >= HI_FD_FLOOR)
		(void)close(fd);
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	g_hi_rc = xtc_osproc_spawn(&o, &h);
	/* The next free number tells where the pidfd went: past the floor
	 * if nothing below it was free. */
	probe = open("/dev/null", O_RDONLY);
	g_hi_pidfd_high = probe >= HI_FD_FLOOR;
	if (probe >= 0)
		(void)close(probe);
	while (n > 0)
		(void)close(fill[--n]);
	if (g_hi_rc != XTC_OK)
		return;
	g_hi_rc = xtc_osproc_wait(h, &g_hi_status, 5000LL * 1000 * 1000);
	xtc_osproc_destroy(h);
}

static MunitResult
test_wait_high_pidfd(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p;
	(void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, high_pidfd_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_logf(MUNIT_LOG_INFO, "wait rc %d status 0x%x, pidfd past %d: %d",
	    g_hi_rc, (unsigned)g_hi_status, HI_FD_FLOOR, g_hi_pidfd_high);
	if (!g_hi_pidfd_high)
		return MUNIT_SKIP;   /* RLIMIT_NOFILE too low to get there */
	munit_assert_int(g_hi_rc, ==, XTC_OK);
	munit_assert_true(WIFEXITED(g_hi_status) &&
	    WEXITSTATUS(g_hi_status) == 0);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/bad_opts",     test_bad_opts,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exec",         test_exec_true_false, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/no_fd_leak",   test_no_fd_leak,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_no_fd_leak", test_fn_no_fd_leak,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_fd_reuse",  test_fn_fd_reuse,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_old_loop",  test_fn_old_loop,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_thrd_wait", test_fn_thrd_wait,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_old_loop_aio", test_fn_old_loop_aio, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#if defined(__linux__)
	{ "/fn_no_ring_share", test_fn_no_ring_share, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/fn_ctrl_wait", test_fn_ctrl_wait,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/signal",       test_signal,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_with_mail", test_wait_with_mail, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_off_fiber", test_wait_off_fiber, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_high_pidfd", test_wait_high_pidfd, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#else  /* _WIN32 */

/*
 * Windows (2.4): the exec path, the wait, the status encoding and the
 * terminating signal.  What is NOT here is what Windows does not have:
 * opts.fn, the control socket, and the pre-exec descriptor sweep
 * (whose Windows counterpart is the handle list, checked below by a
 * child that cannot see the parent's socket).  Each decline is
 * asserted, so a port that half-implements one is caught.
 *
 * The child is always cmd.exe, which every Windows host has, through
 * the COMSPEC the parent resolves; a test must not depend on a shell
 * from a developer tool being installed.
 */
#define WIN_CMD "cmd.exe"

/* waitpid's WIFEXITED / WEXITSTATUS / WIFSIGNALED / WTERMSIG, which
 * <sys/wait.h> would give: the Windows status carries the same
 * encoding (see xtc_osproc.h), so the reading of it is the same. */
#define WIFEXITED(st)    (((st) & 0x7f) == 0)
#define WEXITSTATUS(st)  (((st) >> 8) & 0xff)
#define WIFSIGNALED(st)  (((st) & 0x7f) != 0)
#define WTERMSIG(st)     ((st) & 0x7f)

/* ---- bad opts, and the two declines ---- */
static int
win_child_fn(int ctrl_fd, void *arg)
{
	(void)ctrl_fd; (void)arg;
	return 0;
}

static MunitResult
test_win_opts(const MunitParameter p[], void *d)
{
	char *const argv[] = { WIN_CMD, "/c", "exit 0", NULL };
	char *const nosuch[] = { "xtc-no-such-program-42.exe", NULL };
	char *const empty[] = { NULL };
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	(void)p; (void)d;

	munit_assert_int(xtc_osproc_spawn(NULL, &h), ==, XTC_E_INVAL);
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_INVAL);
	o.argv = argv;
	o.fn = win_child_fn;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_INVAL);

	/* The fork-a-callback child declines, and so does the control
	 * socket that exists to talk to one. */
	o.argv = NULL;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_NOSYS);
	o.fn = NULL;
	o.argv = argv;
	o.ctrl_socket = 1;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_NOSYS);
	munit_assert_int(xtc_osproc_isolated_spawn("w", win_child_fn, NULL, &h),
	    ==, XTC_E_NOSYS);

	/* An empty argv, and a program that is not there. */
	o.ctrl_socket = 0;
	o.argv = empty;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_INVAL);
	o.argv = nosuch;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_NOTFOUND);
	return MUNIT_OK;
}

/*
 * ---- a bare name is searched for in PATH, not in the current
 * directory ----
 * SearchPath's default order tries this program's directory and the
 * current directory before PATH, so a file dropped in the working
 * directory would run in place of the command the caller named.  Copy
 * cmd.exe to a name no PATH directory has, chdir to its directory, and
 * check the spawn does not find it.
 *
 * PATH is set to the system directory alone for the duration, for two
 * reasons.  An inherited PATH may already hold the bait's directory
 * (TEMP is on some hosts' PATH), which would make the search's
 * finding it correct rather than a defect.  It may also hold an EMPTY
 * element, which means the current directory in SearchPath and in
 * execvp alike -- the gate host's own PATH has one -- so honoring it is
 * the documented behaviour of both, and a test that forbade it would be
 * asserting something neither platform promises.  What the fix actually
 * buys is that the current directory is not searched when PATH does not
 * ask for it, which is what this checks.
 */
static MunitResult
test_win_no_cwd_search(const MunitParameter p[], void *d)
{
	char dir[512], bait[700], prev[512], sys[512], saved[32768];
	const char *cur;
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	char *argv[2];
	DWORD n;
	int rc, had_path;
	(void)p; (void)d;

	munit_assert_int(GetCurrentDirectoryA((DWORD)sizeof prev, prev), >, 0);
	munit_assert_int(GetSystemDirectoryA(sys, (UINT)sizeof sys), >, 0);
	munit_assert_int(GetTempPathA((DWORD)sizeof dir, dir), >, 0);
	(void)snprintf(bait, sizeof bait, "%sxtc-bait-%lu.exe", dir,
	    (unsigned long)GetCurrentProcessId());
	if (!CopyFileA("C:\\Windows\\System32\\cmd.exe", bait, FALSE))
		return MUNIT_SKIP;        /* no cmd.exe to copy, or no room */
	/* Saved whole, not through xtc_env_get, whose per-thread buffer is
	 * 1024 bytes: a developer prompt's PATH is longer, and restoring a
	 * truncated copy dropped System32 from it, so every later cmd.exe
	 * spawn in this process failed XTC_E_NOTFOUND.  getenv is the CRT's
	 * copy, the one the library reads and _putenv_s writes. */
	cur = getenv("PATH");
	had_path = cur != NULL;
	n = had_path ? (DWORD)strlen(cur) : 0;
	if (n >= sizeof saved) {
		(void)DeleteFileA(bait);
		return MUNIT_SKIP;        /* a PATH longer than we can keep */
	}
	if (had_path)
		memcpy(saved, cur, (size_t)n + 1);
	munit_assert_int(xtc_env_set("PATH", sys, 1), ==, XTC_OK);

	argv[0] = strrchr(bait, '\\') + 1;   /* the bare name, no separator */
	argv[1] = NULL;
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(SetCurrentDirectoryA(dir), !=, 0);
	rc = xtc_osproc_spawn(&o, &h);
	munit_assert_int(SetCurrentDirectoryA(prev), !=, 0);
	(void)_putenv_s("PATH", had_path ? saved : "");
	(void)DeleteFileA(bait);
	if (rc == XTC_OK) {
		(void)xtc_osproc_signal(h, SIGKILL);
		xtc_osproc_destroy(h);
	}
	munit_assert_int(rc, ==, XTC_E_NOTFOUND);

	/* The other half of the contract: a PATH that DOES name the
	 * directory finds it, so the refusal above is the current directory
	 * being ignored and not the search being broken. */
	if (!CopyFileA("C:\\Windows\\System32\\cmd.exe", bait, FALSE))
		return MUNIT_OK;
	munit_assert_int(xtc_env_set("PATH", dir, 1), ==, XTC_OK);
	rc = xtc_osproc_spawn(&o, &h);
	(void)_putenv_s("PATH", had_path ? saved : "");
	if (rc == XTC_OK) {
		(void)xtc_osproc_signal(h, SIGKILL);
		xtc_osproc_destroy(h);
	}
	(void)DeleteFileA(bait);
	munit_assert_int(rc, ==, XTC_OK);
	return MUNIT_OK;
}

/* Run cmd.exe /c `cmdline`, off a loop, and report its status. */
static int
win_run(const char *cmdline, int *status)
{
	char *const argv[] = { WIN_CMD, "/c", (char *)cmdline, NULL };
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	int spins, rc;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	if ((rc = xtc_osproc_spawn(&o, &h)) != XTC_OK)
		return rc;
	munit_assert_int(xtc_osproc_pid(h), >, 0);
	for (spins = 0; spins < 10000; spins++) {
		rc = xtc_osproc_try_wait(h, status);
		if (rc == XTC_OK)
			break;
		munit_assert_int(rc, ==, XTC_E_AGAIN);
		Sleep(1);
	}
	/* The status is remembered, so a second reap gives the same one. */
	if (rc == XTC_OK) {
		int again = -1;
		munit_assert_int(xtc_osproc_try_wait(h, &again), ==, XTC_OK);
		munit_assert_int(again, ==, *status);
		/* And a signal to a reaped child is refused, not sent. */
		munit_assert_int(xtc_osproc_signal(h, SIGKILL), ==, XTC_E_INVAL);
	}
	xtc_osproc_destroy(h);
	return rc;
}

/* ---- exec: the exit code reaches the status ---- */
static MunitResult
test_win_exec(const MunitParameter p[], void *d)
{
	char *const argv[] = { WIN_CMD, "/c", "exit 3", NULL };
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	HANDLE ph;
	int st = -1;
	(void)p; (void)d;

	munit_assert_int(win_run("exit 0", &st), ==, XTC_OK);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	munit_assert_int(win_run("exit 3", &st), ==, XTC_OK);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 3);

	/* A signal to a child that has already exited, but has not been
	 * reaped, must leave its own status alone.  TerminateProcess
	 * succeeds on an exited process without doing anything, so a signal
	 * that claimed the kill would relabel this clean exit 3 as killed.
	 * The exit is waited for on a SECOND handle to the same process, so
	 * nothing is reaped before the signal lands (the pid stays valid
	 * while the spawn's own handle is open, which is what lets this
	 * open it again). */
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	ph = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)xtc_osproc_pid(h));
	munit_assert_ptr_not_null(ph);
	munit_assert_uint32(WaitForSingleObject(ph, 10000), ==, WAIT_OBJECT_0);
	(void)CloseHandle(ph);
	munit_assert_int(xtc_osproc_signal(h, SIGTERM), ==, XTC_OK);
	munit_assert_int(xtc_osproc_try_wait(h, &st), ==, XTC_OK);
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 3);
	return MUNIT_OK;
}

/*
 * ---- an argument with a space survives the join ----
 * Windows takes one command line, not an argument vector, so the spawn
 * quotes each argument the way CommandLineToArgvW and the C run-time's
 * startup code parse it back.  The child is this test binary again,
 * which compares the argv its own run-time handed it against what the
 * parent passed and exits 0 or 1: that puts both halves of the
 * round-trip under test, with no shell's quoting rules in between.
 */
static const char *const g_quoting[] = {
	"plain",
	"one two three",
	"",
	"say \"hi\"",
	"C:\\dir\\file",
	"C:\\my dir\\",
	"tab\there",
	NULL
};

static MunitResult
test_win_argv_quoting(const MunitParameter p[], void *d)
{
	char self[MAX_PATH];
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	char *argv[16];
	int st = -1, i, spins;
	(void)p; (void)d;

	munit_assert_int(GetModuleFileNameA(NULL, self, MAX_PATH), >, 0);
	argv[0] = self;
	argv[1] = (char *)"--echo-argv";
	for (i = 0; g_quoting[i] != NULL; i++)
		argv[2 + i] = (char *)g_quoting[i];
	argv[2 + i] = NULL;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	for (spins = 0; spins < 10000; spins++) {
		if (xtc_osproc_try_wait(h, &st) == XTC_OK)
			break;
		Sleep(1);
	}
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	/* 0: every argument arrived byte for byte.  1: one did not, and
	 * the child named it on the inherited stderr. */
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	return MUNIT_OK;
}

/* The --echo-argv child: 0 if argv[2..] is g_quoting, else 1. */
static int
win_echo_argv_child(int argc, char **argv)
{
	int i;

	for (i = 0; g_quoting[i] != NULL; i++) {
		if (2 + i >= argc) {
			(void)fprintf(stderr, "argv[%d] missing, want [%s]\n",
			    2 + i, g_quoting[i]);
			return 1;
		}
		if (strcmp(argv[2 + i], g_quoting[i]) != 0) {
			(void)fprintf(stderr, "argv[%d] is [%s], want [%s]\n",
			    2 + i, argv[2 + i], g_quoting[i]);
			return 1;
		}
	}
	if (argc != 2 + i) {
		(void)fprintf(stderr, "argc %d, want %d\n", argc, 2 + i);
		return 1;
	}
	return 0;
}

/*
 * ---- no_window: a console child without a console window ----
 * The child is this test binary again, which exits 0 when it has no
 * console window and 1 when it has one (davros report 49).  Without the
 * flag the child shares this process's console, or gets a new one with
 * a window when this process has none, so it has a window either way;
 * the one exception is a parent whose own console has no window (a
 * parent started with CREATE_NO_WINDOW), where that half is skipped.
 */
static int
win_console_child(int no_window)
{
	char self[MAX_PATH];
	char *argv[3];
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	int st = -1, spins;

	munit_assert_int(GetModuleFileNameA(NULL, self, MAX_PATH), >, 0);
	argv[0] = self;
	argv[1] = (char *)"--console-window";
	argv[2] = NULL;
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	o.no_window = no_window;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	for (spins = 0; spins < 10000; spins++) {
		if (xtc_osproc_try_wait(h, &st) == XTC_OK)
			break;
		Sleep(1);
	}
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	return WEXITSTATUS(st);
}

static MunitResult
test_win_no_window(const MunitParameter p[], void *d)
{
	(void)p; (void)d;

	munit_assert_int(win_console_child(1), ==, 0);
	if (GetConsoleCP() != 0 && GetConsoleWindow() == NULL)
		return MUNIT_OK;   /* our own console is windowless */
	munit_assert_int(win_console_child(0), ==, 1);
	return MUNIT_OK;
}

/*
 * ---- no handle leak into the child (25.1's other half) ----
 * A listening socket the parent holds must not reach the child: with
 * bInheritHandles TRUE and no handle list it would, and the child
 * would keep the port open after the parent closed it.  So: listen,
 * spawn a child that outlives the parent's close, close the listener,
 * and bind the same port again.  A leaked handle makes the second bind
 * fail.
 */
static MunitResult
test_win_no_handle_leak(const MunitParameter p[], void *d)
{
	struct sockaddr_in a;
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	char *const argv[] = { WIN_CMD, "/c", "ping -n 3 127.0.0.1 >NUL",
		NULL };
	SOCKET s, s2;
	WSADATA wsa;
	int len = sizeof a, st = 0, spins;
	(void)p; (void)d;

	(void)WSAStartup(MAKEWORD(2, 2), &wsa);
	s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	munit_assert_int(s == INVALID_SOCKET, ==, 0);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	munit_assert_int(bind(s, (struct sockaddr *)&a, sizeof a), ==, 0);
	munit_assert_int(getsockname(s, (struct sockaddr *)&a, &len), ==, 0);
	munit_assert_int(listen(s, 1), ==, 0);

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
	munit_assert_int(closesocket(s), ==, 0);

	/* The child is still running; the port must be free anyway. */
	munit_assert_int(xtc_osproc_try_wait(h, &st), ==, XTC_E_AGAIN);
	s2 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	munit_assert_int(s2 == INVALID_SOCKET, ==, 0);
	munit_assert_int(bind(s2, (struct sockaddr *)&a, sizeof a), ==, 0);
	(void)closesocket(s2);

	munit_assert_int(xtc_osproc_signal(h, SIGKILL), ==, XTC_OK);
	for (spins = 0; spins < 10000; spins++) {
		if (xtc_osproc_try_wait(h, &st) == XTC_OK)
			break;
		Sleep(1);
	}
	xtc_osproc_destroy(h);
	munit_assert_true(WIFSIGNALED(st));
	return MUNIT_OK;
}

/*
 * ---- signal, and the wait on a loop ----
 * A terminating signal ends a long-lived child and its status names
 * that signal; a non-terminating one declines rather than pretending.
 * The wait runs on a loop fiber, so it parks on the process handle's
 * wait registration instead of spinning: the process CPU it costs is
 * the proof (as in the POSIX /wait_with_mail case).
 */
static int    g_win_sig_ok;
static double g_win_cpu;

static double
win_cpu_secs(void)
{
	FILETIME cr, ex, kt, ut;
	ULARGE_INTEGER k, u;

	if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &kt, &ut))
		return 0;
	k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
	u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
	return (double)(k.QuadPart + u.QuadPart) / 1e7;
}

static void
win_signal_proc(void *arg)
{
	char *const argv[] = { WIN_CMD, "/c", "ping -n 30 127.0.0.1 >NUL",
		NULL };
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	int st = 0;
	double c0;
	(void)arg;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	if (xtc_osproc_spawn(&o, &h) != XTC_OK)
		return;
	/* A signal Windows cannot deliver is refused, and the child lives. */
	if (xtc_osproc_signal(h, SIGUSR1) != XTC_E_NOSYS ||
	    xtc_osproc_try_wait(h, &st) != XTC_E_AGAIN) {
		xtc_osproc_destroy(h);
		return;
	}
	/* A wait that times out leaves the child running and reaps nothing. */
	c0 = win_cpu_secs();
	if (xtc_osproc_wait(h, &st, 300LL * 1000 * 1000) != V3_RUNOUT) {
		xtc_osproc_destroy(h);
		return;
	}
	g_win_cpu = win_cpu_secs() - c0;
	if (xtc_osproc_signal(h, SIGTERM) == XTC_OK &&
	    xtc_osproc_wait(h, &st, 5000LL * 1000 * 1000) == XTC_OK &&
	    WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)
		xtc_atomic_store_i32(&g_win_sig_ok, 1, xtc_mo_seq_cst);
	xtc_osproc_destroy(h);
}

static MunitResult
test_win_signal_wait(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_win_sig_ok, 0, xtc_mo_seq_cst);
	g_win_cpu = 1e9;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, win_signal_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_win_sig_ok, xtc_mo_seq_cst),
	    ==, 1);
	/* 300 ms parked must not cost 300 ms of CPU. */
	munit_assert_double(g_win_cpu, <, 0.1);
	return MUNIT_OK;
}

/* A handle destroyed while its child still runs leaves the child
 * alone, as on POSIX, and the destroy itself must not hang on the
 * wait registration its callback may be running. */
static MunitResult
test_win_destroy_running(const MunitParameter p[], void *d)
{
	char *const argv[] = { WIN_CMD, "/c", "exit 0", NULL };
	xtc_osproc_opts_t o;
	xtc_osproc_t *h = NULL;
	int i;
	(void)p; (void)d;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	/* Race the destroy against the child's exit, so some iterations
	 * destroy while the wait callback is in flight. */
	for (i = 0; i < 20; i++) {
		munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_OK);
		if (i % 2 == 0)
			Sleep(1);
		xtc_osproc_destroy(h);
	}
	xtc_osproc_destroy(NULL);
	munit_assert_long(xtc_osproc_pid(NULL), ==, -1);
	munit_assert_int(xtc_osproc_ctrl_fd(NULL), ==, -1);
	munit_assert_int(xtc_osproc_try_wait(NULL, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_osproc_wait(NULL, NULL, 0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_osproc_signal(NULL, SIGKILL), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/win_opts",    test_win_opts,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_no_cwd_search", test_win_no_cwd_search, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_exec",    test_win_exec,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_quoting", test_win_argv_quoting, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_no_window", test_win_no_window, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_no_handle_leak", test_win_no_handle_leak, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_signal_wait", test_win_signal_wait, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/win_destroy", test_win_destroy_running, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#endif /* _WIN32 */

static const MunitSuite suite = {
	"/m10/osproc", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
#if defined(_WIN32)
	/* The /win_quoting case re-execs this binary to check that the
	 * argv it passed arrives byte for byte; the child answers here,
	 * before munit sees an argument it does not know. */
	if (argc > 1 && strcmp(argv[1], "--echo-argv") == 0)
		return win_echo_argv_child(argc, argv);
	/* The /win_no_window child: 1 if it has a console window. */
	if (argc > 1 && strcmp(argv[1], "--console-window") == 0)
		return GetConsoleWindow() != NULL;
#endif
	return munit_suite_main(&suite, NULL, argc, argv);
}
