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
#include "xtc_exec.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_osproc.h"
#include "xtc_io.h"
#include "xtc_log.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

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

/* ---- fork callback + control socket + cooperative wait (on a loop) ---- */
static _Atomic int g_ok;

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
		atomic_store(&g_ok, 1);

	xtc_osproc_destroy(h);
}

static MunitResult
test_fn_ctrl_wait(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	atomic_store(&g_ok, 0);

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, parent_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_ok), ==, 1);
	return MUNIT_OK;
}

/* ---- signal a long-lived child ---- */
static _Atomic int g_sig_ok;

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
		atomic_store(&g_sig_ok, 1);
	xtc_osproc_destroy(h);
}

static MunitResult
test_signal(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	atomic_store(&g_sig_ok, 0);

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, signal_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_sig_ok), ==, 1);
	return MUNIT_OK;
}

/* ---- wait with mail queued ----
 * xtc_osproc_wait leaves the caller's mail alone, so a message queued
 * before the wait must not end its park on the pidfd.  Through 2.1.2 the
 * wait used a mail-sensitive xtc_proc_wait_fd and spun for the child's
 * whole life (a 300 ms child cost 300 ms of CPU).  Bound: 100 ms of
 * process CPU for a 300 ms child; the message is still there after. */
static _Atomic int g_mw_ok;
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
		atomic_store_explicit(&g_mw_ok, 1, memory_order_seq_cst);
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
	atomic_store_explicit(&g_mw_ok, 0, memory_order_seq_cst);
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mail_wait_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	munit_assert_int(atomic_load_explicit(&g_mw_ok, memory_order_seq_cst),
	    ==, 1);
	munit_assert_double(g_mw_cpu, <, 0.1);
	return MUNIT_OK;
}

/* Off a fiber, a plain thread waits for a child that does not exit by
 * itself: a 50 ms timed wait must take about 50 ms, and a 300 ms one
 * must sleep, not spin.  (A child that ran 300 ms raced the waits on a
 * loaded runner.)  Through 2.1.13 the pidfd wait refused a plain thread, its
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
	    XTC_E_AGAIN);
	munit_assert_int64(xtc_clock_mono() - t0, >=, 40LL * 1000 * 1000);
	/* A 300 ms wait on the still-running child must sleep, not spin;
	 * then stop it and reap it. */
	c0 = mw_cpu_secs();
	munit_assert_int(xtc_osproc_wait(h, &status, 300LL * 1000 * 1000), ==,
	    XTC_E_AGAIN);
	munit_assert_double(mw_cpu_secs() - c0, <, 0.1);
	munit_assert_int(xtc_osproc_signal(h, SIGKILL), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(h, &status, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	munit_assert_true(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
	xtc_osproc_destroy(h);
	return MUNIT_OK;
}

/*
 * A forked callback holds the parent's descriptors, its sockets and the
 * control channels of its other children included, unless the program
 * sets XTC_OSPROC_CLOSE_FDS to 1.
 */
struct fn_fds {
	int fd[2];
};

/* Exit status: bit 0, 1: fd[i] is open; 2: the control descriptor is
 * not. */
static int
child_look(int ctrl_fd, void *arg)
{
	const struct fn_fds *f = arg;

	return (fcntl(f->fd[0], F_GETFD) >= 0 ? 1 : 0) |
	    (fcntl(f->fd[1], F_GETFD) >= 0 ? 2 : 0) |
	    (fcntl(ctrl_fd, F_GETFD) < 0 ? 4 : 0);
}

/* Spawn child_look with XTC_OSPROC_CLOSE_FDS as given (NULL: unset); its
 * exit status. */
static int
look(struct fn_fds *f, const char *close_fds)
{
	xtc_osproc_t *h = NULL;
	int st = 0;

	if (close_fds != NULL)
		munit_assert_int(setenv("XTC_OSPROC_CLOSE_FDS", close_fds, 1),
		    ==, 0);
	else
		(void)unsetenv("XTC_OSPROC_CLOSE_FDS");
	munit_assert_int(xtc_osproc_isolated_spawn("look", child_look, f, &h),
	    ==, XTC_OK);
	(void)unsetenv("XTC_OSPROC_CLOSE_FDS");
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
	int pfd[2];

	(void)p;
	(void)d;
	munit_assert_int(pipe(pfd), ==, 0);
	f.fd[0] = pfd[0];
	f.fd[1] = fcntl(pfd[1], F_DUPFD, 80);
	munit_assert_int(f.fd[1], >=, 80);

	munit_assert_int(look(&f, "1"), ==, 0);
	/* The default, and anything else, is what 2.1.15 did. */
	munit_assert_int(look(&f, NULL), ==, 3);
	munit_assert_int(look(&f, "0"), ==, 3);

	(void)close(f.fd[1]);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	return MUNIT_OK;
}

/*
 * The library remembers its default logger's descriptor by number, and
 * the child reuses the numbers it closed: the logger must not write into
 * the child's new descriptor.
 */
/* Exit status: 1: the logger wrote into *arg, a new pipe here. */
static int
child_reuse(int ctrl_fd, void *arg)
{
	int fd = *(const int *)arg, pfd[2];
	char c;

	(void)ctrl_fd;
	if (pipe(pfd) != 0 || dup2(pfd[1], fd) != fd ||
	    fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0)
		return 64;
	xtc_log_write(xtc_log_default(), XTC_LOG_WARN,
	    "test_osproc: a forked child's log line");
	(void)xtc_log_drain(xtc_log_default());
	return read(pfd[0], &c, 1) == 1;
}

static MunitResult
test_fn_fd_reuse(const MunitParameter p[], void *d)
{
	xtc_log_opts_t lo = XTC_LOG_OPTS_DEFAULT;
	xtc_log_t *log = NULL, *prev = xtc_log_default();
	xtc_osproc_t *h = NULL;
	int pfd[2], fd, st = 0;

	(void)p;
	(void)d;
	munit_assert_int(pipe(pfd), ==, 0);
	fd = fcntl(pfd[1], F_DUPFD, 60);
	munit_assert_int(fd, >=, 60);
	lo.sink_fd = fd;
	munit_assert_int(xtc_log_create(&lo, &log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(log), ==, XTC_OK);
	munit_assert_int(setenv("XTC_OSPROC_CLOSE_FDS", "1", 1), ==, 0);
	munit_assert_int(xtc_osproc_isolated_spawn("reuse", child_reuse, &fd,
	    &h), ==, XTC_OK);
	(void)unsetenv("XTC_OSPROC_CLOSE_FDS");
	munit_assert_int(xtc_osproc_wait(h, &st, 5000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_osproc_destroy(h);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	munit_assert_int(xtc_log_set_default(prev), ==, XTC_OK);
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
		(void)xtc_loop_fini(g_old_loop);
	for (i = 0; i < N_NEW; i++)
		if (xtc_loop_init(&l[i]) != XTC_OK)
			return 1;
	if (!first)
		(void)xtc_loop_fini(g_old_loop);
	xtc_osproc_destroy(g_old_proc);
	for (i = 0; i < N_NEW; i++) {
		if (!loop_works(l[i]))
			return 2;
		(void)xtc_loop_fini(l[i]);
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

/* child_old_loop in a callback child that closes the parent's descriptors
 * or keeps them; its exit status. */
static int
old_loop_child(int first, int close_fds)
{
	xtc_osproc_t *h = NULL;
	int st = 0;

	if (close_fds)
		munit_assert_int(setenv("XTC_OSPROC_CLOSE_FDS", "1", 1), ==, 0);
	munit_assert_int(xtc_osproc_isolated_spawn("old", child_old_loop,
	                     &first, &h),
	    ==, XTC_OK);
	(void)unsetenv("XTC_OSPROC_CLOSE_FDS");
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
	munit_assert_int(xtc_loop_init(&g_old_loop), ==, XTC_OK);
	munit_assert_true(loop_works(g_old_loop));
	for (first = 0; first < 2; first++) {
		munit_assert_int(old_loop_child(first, 1), ==, 42);
		munit_assert_int(old_loop_child(first, 0), ==, 42);
	}
	munit_assert_int(xtc_osproc_isolated_spawn("sib", child_sibling, NULL,
	                     &g_old_proc),
	    ==, XTC_OK);
	munit_assert_int(old_loop_child(1, 1), ==, 42);
	munit_assert_int(xtc_osproc_signal(g_old_proc, SIGKILL), ==, XTC_OK);
	munit_assert_int(xtc_osproc_wait(g_old_proc, NULL,
	                     10000LL * 1000 * 1000),
	    ==, XTC_OK);
	xtc_osproc_destroy(g_old_proc);
	g_old_proc = NULL;
	munit_assert_true(loop_works(g_old_loop));
	(void)xtc_loop_fini(g_old_loop);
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
	munit_assert_int(xtc_loop_init(&g_old_loop), ==, XTC_OK);
	munit_assert_int(xtc_io_aio_submit(g_old_loop->io, &a), ==, XTC_OK);
	munit_assert_int(old_loop_child(1, 0), ==, 42);
	munit_assert_int((int)write(pfd[1], "x", 1), ==, 1);
	/* Waits for the read. */
	munit_assert_int(xtc_loop_fini(g_old_loop), ==, XTC_OK);
	munit_assert_int(a.res, ==, 1);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	return MUNIT_OK;
}

#if defined(__linux__)
/*
 * A forked callback does not share the parent's io_uring rings.  They
 * are shared mappings, which a fork does not copy: through 2.1.15 a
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
	if (xtc_loop_fini(g_ring_loop) != XTC_OK ||
	    xtc_loop_init(&l) != XTC_OK ||
	    xtc_proc_spawn(l, ring_sleeper, NULL, NULL, NULL) != XTC_OK ||
	    xtc_loop_run(l) != XTC_OK)
		return 102;
	if (xtc_loop_fini(l) != XTC_OK)
		return 103;
	return rings_held();
}

static int
ring_child(int (*fn)(int, void *))
{
	xtc_osproc_opts_t o = XTC_OSPROC_OPTS_INIT;
	xtc_osproc_t *h = NULL;
	int st = 0;

	o.fn = fn;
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
	c->there[0] = ring_child(child_rings);
	(void)setenv("XTC_OSPROC_CLOSE_FDS", "1", 1);
	c->there[1] = ring_child(child_rings);
	(void)unsetenv("XTC_OSPROC_CLOSE_FDS");
	c->after = xtc_proc_sleep(5LL * 1000 * 1000) == XTC_OK;
	(void)xtc_exec_stop(c->e);
}

static _Atomic int g_ring_stop;

static void *
ring_churn(void *arg)
{
	xtc_loop_t *l;

	(void)arg;
	while (!atomic_load(&g_ring_stop)) {
		l = NULL;
		if (xtc_loop_init(&l) == XTC_OK)
			(void)xtc_loop_fini(l);
	}
	return NULL;
}

static MunitResult
test_fn_no_ring_share(const MunitParameter p[], void *d)
{
	struct ring_ctx c;
	pthread_t t[2];
	int i, n, st, held = 0;
	pid_t pid;

	(void)p;
	(void)d;
	munit_assert_int(xtc_loop_init(&g_ring_loop), ==, XTC_OK);
	n = rings_held();
	if (strcmp(xtc_io_backend_name(), "uring") != 0 || n == 0 || n >= 100) {
		(void)xtc_loop_fini(g_ring_loop);
		return MUNIT_SKIP; /* not io_uring, or /proc cannot tell */
	}
	munit_assert_int(ring_child(child_reloops), ==, 0);

	/* A child of two running loops, each with its preemption ring, and
	 * the idle loop. */
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_exec_init(&c.e, 2), ==, XTC_OK);
	munit_assert_int(xtc_exec_set_preempt(c.e, 1000LL * 1000), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(c.e, 0), ring_proc, &c,
	                     NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_exec_run(c.e), ==, XTC_OK);
	munit_assert_int(xtc_exec_fini(c.e), ==, XTC_OK);
	munit_assert_int(c.here, >, n);
	munit_assert_int(c.there[0], ==, 0);
	munit_assert_int(c.there[1], ==, 0);
	munit_assert_int(c.after, ==, 1);

	/* Children forked while other threads create and free rings. */
	atomic_store(&g_ring_stop, 0);
	for (i = 0; i < 2; i++)
		munit_assert_int(pthread_create(&t[i], NULL, ring_churn, NULL),
		    ==, 0);
	for (i = 0; i < 150; i++)
		held += ring_child(child_rings) != 0;
	atomic_store(&g_ring_stop, 1);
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
	munit_assert_int(xtc_loop_fini(g_ring_loop), ==, XTC_OK);
	return MUNIT_OK;
}
#endif /* __linux__ */

static MunitTest tests[] = {
	{ "/bad_opts",     test_bad_opts,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exec",         test_exec_true_false, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/no_fd_leak",   test_no_fd_leak,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_no_fd_leak", test_fn_no_fd_leak,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_fd_reuse",  test_fn_fd_reuse,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fn_old_loop",  test_fn_old_loop,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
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
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#else  /* _WIN32: xtc_osproc is XTC_E_NOSYS; smoke that the stubs link */

static MunitResult
test_nosys(const MunitParameter p[], void *d)
{
	xtc_osproc_t *h = NULL;
	xtc_osproc_opts_t o;
	char *const argv[] = { "cmd", NULL };
	(void)p; (void)d;
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.argv = argv;
	munit_assert_int(xtc_osproc_spawn(&o, &h), ==, XTC_E_NOSYS);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/nosys", test_nosys, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#endif /* _WIN32 */

static const MunitSuite suite = {
	"/m10/osproc", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
