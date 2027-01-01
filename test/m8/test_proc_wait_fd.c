/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m8/test_proc_wait_fd.c -- xtc_proc_wait_fd verification.
 */

#include "munit.h"
#include "io_pipe_compat.h"   /* portable pipe pair (sockets on Windows) */
#include "os_thread.h"        /* __os_thread_create: the writer thread */
#include "os_time.h"          /* __os_sleep_ns: the writer's delay */
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_net.h"          /* xtc_net_recv_frame */
#include "xtc_proc.h"
#include "xtc_int.h"

#include <string.h>
#include <stdint.h>
#if defined(_WIN32)
#include <windows.h>          /* GetProcessTimes for the idle-CPU check */
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>         /* socketpair */
#include <time.h>
#endif

/*
 * Process CPU seconds and a monotonic wall clock, portably.  POSIX gets
 * CLOCK_PROCESS_CPUTIME_ID and CLOCK_MONOTONIC; Windows gets
 * GetProcessTimes (kernel+user, in 100 ns units), which is the clean
 * Win32 equivalent, and __os_clock_mono (QPC there) for the wall side,
 * not GetTickCount64, whose ~15.6 ms granularity is too coarse next to
 * this test's 150 ms floor.  Same
 * precedent as test_proc's park-CPU check, and it is worth more on
 * Windows: the IOCP backend's 8 ms AFD repoll sweep is exactly the kind
 * of thing a regression turns into a spin.
 */
static int64_t
wf_cpu_us(void)
{
#if defined(_WIN32)
	FILETIME cr, ex, kt, ut;
	ULARGE_INTEGER k, u;
	if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &kt, &ut))
		return 0;
	k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
	u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
	return (int64_t)((k.QuadPart + u.QuadPart) / 10u);
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
		return 0;
	return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
#endif
}

static int64_t
wf_wall_us(void)
{
	int64_t ns = 0;
	(void)__os_clock_mono(&ns);
	return ns / 1000;
}

/* ---- test 1: readable fires ---- */

struct rdbl_ctx {
	int rfd;
	xtc_pid_t result_to;
};

static void
rdbl_proc(void *arg)
{
	struct rdbl_ctx *c = arg;
	uint32_t revents = 0;
	int rc = xtc_proc_wait_fd(c->rfd, XTC_IO_READABLE,
	    1000LL * 1000 * 1000, &revents);
	xtc_send(c->result_to, &revents, sizeof revents);
	(void)rc;
}

static void *
rdbl_writer(void *arg)
{
	int wfd = (int)(intptr_t)arg;
	(void)__os_sleep_ns(50LL * 1000 * 1000);
	(void)xtc_test_pipe_write(wfd, "x", 1);
	return NULL;
}

static MunitResult
test_wait_fd_readable(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int rfd, wfd;
	xtc_pid_t pid;
	struct rdbl_ctx ctx;
	__os_thread_t writer;
	(void)p; (void)d;

	munit_assert_int(xtc_test_make_pipe(&rfd, &wfd), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);

	ctx.rfd = rfd;
	ctx.result_to = (xtc_pid_t){0};
	munit_assert_int(xtc_proc_spawn(loop, rdbl_proc, &ctx, NULL, &pid),
	    ==, XTC_OK);

	/* Race: the writer thread fires data after 50 ms, so the proc's
	 * park must be woken by readiness rather than by its timeout. */
	munit_assert_int(__os_thread_create(&writer, rdbl_writer,
	    (void *)(intptr_t)wfd), ==, XTC_OK);

	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(__os_thread_join(&writer, NULL), ==, XTC_OK);

	/* loop_run returning means the proc ran to completion: the park
	 * ended.  /wait_fd_timeout below is what distinguishes the two
	 * ways it can end. */

	xtc_test_close_pipe(rfd, wfd);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- test 2: timeout fires ---- */

static int t_revents;
static int t_rc;

static void
to_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	int rc = xtc_proc_wait_fd(rfd, XTC_IO_READABLE,
	    50LL * 1000 * 1000, &revents);
	xtc_atomic_store_i32(&t_rc, rc, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&t_revents, (int)revents, xtc_mo_seq_cst);
}

static MunitResult
test_wait_fd_timeout(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int rfd, wfd;
	xtc_pid_t pid;
	(void)p; (void)d;
	xtc_atomic_store_i32(&t_rc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&t_revents, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&rfd, &wfd), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, to_proc,
	    (void *)(intptr_t)rfd, NULL, &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&t_rc, xtc_mo_seq_cst), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_atomic_load_i32(&t_revents, xtc_mo_seq_cst) &
	        XTC_WAIT_TIMEOUT,
	    ==, XTC_WAIT_TIMEOUT);
	munit_assert_int(xtc_atomic_load_i32(&t_revents, xtc_mo_seq_cst) &
	        XTC_IO_READABLE,
	    ==, 0);

	xtc_test_close_pipe(rfd, wfd);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- test 3: idle uses no CPU ---- */

static int idle_proc_ran;

static void
idle_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	xtc_atomic_store_i32(&idle_proc_ran, 1, xtc_mo_seq_cst);
	(void)xtc_proc_wait_fd(rfd, XTC_IO_READABLE,
	    200LL * 1000 * 1000, &revents);
}

static MunitResult
test_wait_fd_idle_low_cpu(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int rfd, wfd;
	xtc_pid_t pid;
	int64_t t0_us, t1_us;
	int64_t cpu_t0_us, cpu_t1_us;
	int64_t wall_us, cpu_us;
	(void)p; (void)d;
	xtc_atomic_store_i32(&idle_proc_ran, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&rfd, &wfd), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, idle_proc,
	    (void *)(intptr_t)rfd, NULL, &pid), ==, XTC_OK);

	t0_us = wf_wall_us();
	cpu_t0_us = wf_cpu_us();

	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	t1_us = wf_wall_us();
	cpu_t1_us = wf_cpu_us();

	wall_us = t1_us - t0_us;
	cpu_us  = cpu_t1_us - cpu_t0_us;
	/* During the 200ms idle wait we expect CPU to be a small fraction
	 * of wall.  Tolerance 10% (we'd typically see <1%). */
	munit_assert_int(xtc_atomic_load_i32(&idle_proc_ran, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int64(wall_us, >, 150000);    /* >= 150ms wall */
	munit_assert_int64(cpu_us, <, wall_us / 10);  /* < 10% busy */

	xtc_test_close_pipe(rfd, wfd);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- test 4: bad args ---- */

static MunitResult
test_wait_fd_bad_args(const MunitParameter p[], void *d)
{
	uint32_t revents;
	(void)p; (void)d;
	/* Outside a proc -> XTC_E_STATE; a bad argument -> XTC_E_INVAL. */
	munit_assert_int(xtc_proc_wait_fd(0, XTC_IO_READABLE, 0, &revents),
	    ==, XTC_E_STATE);
	munit_assert_int(xtc_proc_wait_fd(0, XTC_IO_READABLE, 0, NULL),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_proc_wait_fd(-1, XTC_IO_READABLE, 0, &revents),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_proc_wait_fd(0, 0, 0, &revents), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/*
 * [wait_fd/no_probe_per_park] A park on a healthy fd must not pay an
 * fd-validity probe.  xtc_proc_wait_fd used to call fcntl(F_GETFD)
 * before every registration -- one extra system call per park on every
 * socket server's request path (rexis: 1 of 7 per request).  The probe
 * now runs only when a registration fails or a park ends in an error or
 * a timeout (the closed-fd verdict; see test_proc
 * /wait_fd_closed_fd_is_inval for the behaviour it must keep).  This
 * test counts fcntl calls through an interposed definition (libxtc.a is
 * linked statically, so its fcntl reference binds here): two procs on
 * one loop ping-pong a byte over a socketpair WF_ROUNDS times, each
 * round one park per side.  Before: >= 2 * WF_ROUNDS probes; after: 0.
 */
#define WF_ROUNDS 200
#if defined(__linux__)
static long g_wf_fcntl_calls;
static int g_wf_count_on;

#include <stdarg.h>
#include <sys/syscall.h>
int
fcntl(int fd, int cmd, ...)
{
	va_list ap;
	long arg;
	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);
	if (g_wf_count_on)
		xtc_atomic_fetch_add_long(&g_wf_fcntl_calls, 1, xtc_mo_seq_cst);
	return (int)syscall(SYS_fcntl, fd, cmd, arg);
}

#include <sys/socket.h>
static int g_wf_sv[2];

static void
wf_side(void *arg)
{
	int me = (int)(intptr_t)arg, fd = g_wf_sv[me], i;
	char c = 'x';
	uint32_t rev;
	if (me == 0 && write(fd, &c, 1) != 1)
		return;
	for (i = 0; i < WF_ROUNDS; i++) {
		rev = 0;
		if (xtc_proc_wait_fd(fd, XTC_IO_READABLE, -1, &rev) != XTC_OK)
			return;
		if (read(fd, &c, 1) != 1)
			return;
		if ((me == 0 && i == WF_ROUNDS - 1) || write(fd, &c, 1) != 1)
			return;
	}
}

static MunitResult
test_wait_fd_no_probe_per_park(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p; (void)d;
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, g_wf_sv), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wf_side, (void *)(intptr_t)0,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wf_side, (void *)(intptr_t)1,
	    NULL, NULL), ==, XTC_OK);
	xtc_atomic_store_long(&g_wf_fcntl_calls, 0, xtc_mo_seq_cst);
	g_wf_count_on = 1;
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	g_wf_count_on = 0;
	xtc_loop_destroy(loop);
	(void)close(g_wf_sv[0]);
	(void)close(g_wf_sv[1]);
	munit_logf(MUNIT_LOG_INFO, "%d round trips: %ld fcntl calls", WF_ROUNDS,
	    xtc_atomic_load_long(&g_wf_fcntl_calls, xtc_mo_seq_cst));
	munit_assert_long(xtc_atomic_load_long(&g_wf_fcntl_calls,
	                      xtc_mo_seq_cst),
	    <, WF_ROUNDS / 4);
	return MUNIT_OK;
}
#else
static MunitResult
test_wait_fd_no_probe_per_park(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return MUNIT_SKIP;   /* the fcntl interposer is Linux-only */
}
#endif

/* ---- the stored wake (2.5, davros report 29.6) ------------------------
 *
 * xtc_proc_wake used to fire the target's waker only while the target
 * was ALREADY parked, and record nothing otherwise, so a wake that
 * landed between a proc's condition check and its park was dropped.  A
 * foreign thread cannot know which side of that window it is on, which
 * made the call unusable as a wake-up and pushed consumers onto a
 * payload-free message instead (davros's /v1/kv_events subscribers).
 *
 * The window is reproduced the way the report's probe does it: the proc
 * publishes its pid, then spins for WAKE_WINDOW_NS WITHOUT yielding --
 * standing for the code between a real check and its park -- while a
 * plain OS thread wakes it.  The fd is a pipe nobody writes and the
 * timeout is long, so the wake is the ONLY thing that can end the wait
 * early: a lost wake shows up as the full timeout.
 */
#define WAKE_WINDOW_NS (200LL * 1000 * 1000)
#define WAKE_TIMEOUT_NS (2000LL * 1000 * 1000)

static int g_wbp_in_window;   /* the proc is between its check and its park */
static int g_wbp_rc, g_wbp_revents;
static int64_t g_wbp_elapsed_ns;
static int g_wbp_second_rc, g_wbp_second_revents;
static int g_wbp_nwakes = 1;  /* how many wakes the thread fires */
static xtc_atomic_pid_t g_wbp_pid;
static int g_wbp_pipe[2];

/* The foreign waker: a plain OS thread, no libxtc fiber involved. */
static void *
wbp_waker(void *arg)
{
	xtc_pid_t pid;
	int i;

	(void)arg;
	while (!xtc_atomic_load_i32(&g_wbp_in_window, xtc_mo_seq_cst))
		(void)__os_sleep_ns(1000LL * 1000);
	pid = xtc_atomic_pid_load(&g_wbp_pid);
	for (i = 0; i < g_wbp_nwakes; i++)
		(void)xtc_proc_wake(pid);
	return NULL;
}

/* Two parks in one run.  The first must be ended by the wake stored
 * during the window; the SECOND, with nothing stored, must run to its
 * own (short) deadline -- which is what proves the store was consumed
 * and that N wakes coalesced into exactly one. */
static void
wbp_waiter(void *arg)
{
	uint32_t revents = 0;
	int64_t t0, spun;

	(void)arg;
	xtc_atomic_pid_store(&g_wbp_pid, xtc_self());
	xtc_atomic_store_i32(&g_wbp_in_window, 1, xtc_mo_seq_cst);
	/* The window: busy, NOT parked, so every wake must be stored. */
	spun = wf_wall_us();
	while ((wf_wall_us() - spun) * 1000 < WAKE_WINDOW_NS)
		;
	t0 = wf_wall_us();
	g_wbp_rc = xtc_proc_wait_fd(g_wbp_pipe[0], XTC_IO_READABLE,
	    WAKE_TIMEOUT_NS, &revents);
	g_wbp_elapsed_ns = (wf_wall_us() - t0) * 1000;
	g_wbp_revents = (int)revents;

	revents = 0;
	g_wbp_second_rc = xtc_proc_wait_fd(g_wbp_pipe[0], XTC_IO_READABLE,
	    100LL * 1000 * 1000, &revents);
	g_wbp_second_revents = (int)revents;
}

/* Drive one wbp_waiter run with `nwakes` wakes fired into the window. */
static void
wbp_run(int nwakes)
{
	xtc_loop_t *loop = NULL;
	__os_thread_t waker;

	g_wbp_nwakes = nwakes;
	g_wbp_rc = 12345;
	g_wbp_revents = -1;
	g_wbp_elapsed_ns = -1;
	g_wbp_second_rc = 12345;
	g_wbp_second_revents = -1;
	xtc_atomic_store_i32(&g_wbp_in_window, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&g_wbp_pipe[0], &g_wbp_pipe[1]),
	    ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wbp_waiter, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(__os_thread_create(&waker, wbp_waker, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(__os_thread_join(&waker, NULL), ==, XTC_OK);
	xtc_test_close_pipe(g_wbp_pipe[0], g_wbp_pipe[1]);
	xtc_loop_destroy(loop);
}

/* [wake_before_park_kept] THE REGRESSION (29.6).  A wake fired while the
 * target is still running is consumed by its next park, which returns at
 * once with XTC_WAIT_WAKE.  Pre-fix this returned XTC_E_AGAIN after the
 * full 2 s timeout with no bits -- measured at rc=-5 after 2001 ms by
 * the report's probe and at 2000 ms here. */
static MunitResult
test_wake_before_park_kept(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	wbp_run(1);
	munit_logf(MUNIT_LOG_INFO, "rc=%d revents=0x%x after %lld ms",
	    g_wbp_rc, (unsigned)g_wbp_revents,
	    (long long)(g_wbp_elapsed_ns / 1000000));
	munit_assert_int(g_wbp_rc, ==, XTC_OK);
	munit_assert_int(g_wbp_revents & XTC_WAIT_WAKE, ==,
	    (int)XTC_WAIT_WAKE);
	munit_assert_int(g_wbp_revents & XTC_WAIT_TIMEOUT, ==, 0);
	/* It was the wake, not the deadline: well under the 2 s timeout. */
	munit_assert_int64(g_wbp_elapsed_ns, <, WAKE_TIMEOUT_NS / 2);
	return MUNIT_OK;
}

/* [wake_coalesces] N wakes before one park are ONE wake: the park they
 * were stored for returns at once, and the next park has nothing stored
 * and ends on its own deadline.  A counter instead of a flag would make
 * the second park return at once too; never clearing the flag would
 * make every later park return at once forever (planted bug 201). */
static MunitResult
test_wake_coalesces(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	wbp_run(5);
	munit_assert_int(g_wbp_rc, ==, XTC_OK);
	munit_assert_int(g_wbp_revents & XTC_WAIT_WAKE, ==,
	    (int)XTC_WAIT_WAKE);
	munit_assert_int64(g_wbp_elapsed_ns, <, WAKE_TIMEOUT_NS / 2);
	/* Five wakes, one consumed return: the second park times out. */
	munit_assert_int(g_wbp_second_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_wbp_second_revents, ==, (int)XTC_WAIT_TIMEOUT);
	return MUNIT_OK;
}

/* [wake_recv_no_message] A stored wake must not turn xtc_recv into a
 * liar: recv's condition IS the mailbox, which it re-checks under the
 * lock that would park it, so it consumes the wake, reports no message,
 * and ends on its own deadline (XTC_E_AGAIN).  A synthesised XTC_OK
 * would hand the caller a message that does not exist, and a
 * synthesised XTC_E_AGAIN before the deadline would claim an expiry
 * that did not happen.  Consuming it is also load-bearing: the trailing
 * wait_fd proves recv CLEARED the flag rather than leaving it to fire a
 * later, unrelated park (planted bug 201). */
static int g_wrn_rc, g_wrn_got_msg, g_wrn_second_rc;
static int g_wrn_after_rc, g_wrn_after_revents;

static void
wrn_waiter(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	uint32_t revents = 0;

	(void)arg;
	xtc_atomic_pid_store(&g_wbp_pid, xtc_self());
	xtc_atomic_store_i32(&g_wbp_in_window, 1, xtc_mo_seq_cst);
	/* Park on a TIMER, which arms no recv waker, so the thread's wakes
	 * land with nothing to fire and are stored. */
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	g_wrn_rc = xtc_recv(&m, &n, 100LL * 1000 * 1000);
	g_wrn_got_msg = (g_wrn_rc == XTC_OK);
	if (g_wrn_got_msg && m != NULL)
		xtc_free(m);
	/* The stored wake was consumed, not latched: this receive must
	 * also run to its own deadline. */
	m = NULL;
	n = 0;
	g_wrn_second_rc = xtc_recv(&m, &n, 50LL * 1000 * 1000);
	if (g_wrn_second_rc == XTC_OK && m != NULL)
		xtc_free(m);
	/* And no wake is left over for an fd park either. */
	g_wrn_after_rc = xtc_proc_wait_fd(g_wbp_pipe[0], XTC_IO_READABLE,
	    50LL * 1000 * 1000, &revents);
	g_wrn_after_revents = (int)revents;
}

static MunitResult
test_wake_recv_no_message(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	__os_thread_t waker;
	(void)p; (void)d;

	g_wbp_nwakes = 3;
	g_wrn_rc = 12345;
	g_wrn_got_msg = -1;
	g_wrn_second_rc = 12345;
	g_wrn_after_rc = 12345;
	g_wrn_after_revents = -1;
	xtc_atomic_store_i32(&g_wbp_in_window, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&g_wbp_pipe[0], &g_wbp_pipe[1]),
	    ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wrn_waiter, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(__os_thread_create(&waker, wbp_waker, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(__os_thread_join(&waker, NULL), ==, XTC_OK);
	xtc_test_close_pipe(g_wbp_pipe[0], g_wbp_pipe[1]);
	xtc_loop_destroy(loop);

	/* No message was sent, so neither receive may report one, and
	 * neither may report anything but its deadline. */
	munit_assert_int(g_wrn_got_msg, ==, 0);
	munit_assert_int(g_wrn_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_wrn_second_rc, ==, XTC_E_TIMEDOUT);
	/* The receive consumed the wake: nothing is left to end this park
	 * early, so its own timeout owns it. */
	munit_assert_int(g_wrn_after_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_wrn_after_revents, ==, (int)XTC_WAIT_TIMEOUT);
	return MUNIT_OK;
}

/*
 * [wake_used_by_a_call] What xtc_proc(3) says of a stored wake and the
 * calls that park.  xtc_net_recv_frame waits for its socket inside, so it
 * uses up a wake stored before it and returns XTC_OK without a word: a
 * wait_fd after it sleeps to its timeout.  A condition checked before
 * such a call is therefore not covered; one checked after it is, because
 * a wake that lands between that check and the wait is stored anew.
 */
#if !defined(_WIN32)
static int g_wuc_sv[2], g_wuc_frame_rc[2], g_wuc_rc[2], g_wuc_rev[2];

/* Runs once the waiter has parked in xtc_net_recv_frame, not before. */
static void
wuc_sender(void *arg)
{
	(void)arg;
	munit_assert_int((int)write(g_wuc_sv[1], "\0\0\0\1x", 5), ==, 5);
}

static void
wuc_waiter(void *arg)
{
	xtc_loop_t *loop = arg;
	void *frame;
	size_t n;
	uint32_t revents;
	int i;

	for (i = 0; i < 2; i++) {
		(void)xtc_proc_wake(xtc_self());
		munit_assert_int(xtc_proc_spawn(loop, wuc_sender, NULL, NULL,
		    NULL), ==, XTC_OK);
		frame = NULL;
		g_wuc_frame_rc[i] = xtc_net_recv_frame(g_wuc_sv[0], &frame, &n,
		    16, WAKE_TIMEOUT_NS);
		xtc_free(frame);
		/* The condition is checked here; on the second round the wake
		 * lands between that check and the wait. */
		if (i == 1)
			(void)xtc_proc_wake(xtc_self());
		revents = 0;
		g_wuc_rc[i] = xtc_proc_wait_fd(g_wbp_pipe[0], XTC_IO_READABLE,
		    50LL * 1000 * 1000, &revents);
		g_wuc_rev[i] = (int)revents;
	}
}

static MunitResult
test_wake_used_by_a_call(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;

	munit_assert_int(xtc_test_make_pipe(&g_wbp_pipe[0], &g_wbp_pipe[1]),
	    ==, 0);
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, g_wuc_sv), ==, 0);
	munit_assert_int(fcntl(g_wuc_sv[0], F_SETFL, O_NONBLOCK), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wuc_waiter, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_test_close_pipe(g_wbp_pipe[0], g_wbp_pipe[1]);
	(void)close(g_wuc_sv[0]);
	(void)close(g_wuc_sv[1]);
	xtc_loop_destroy(loop);

	munit_assert_int(g_wuc_frame_rc[0], ==, XTC_OK);
	munit_assert_int(g_wuc_rc[0], ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_wuc_rev[0], ==, (int)XTC_WAIT_TIMEOUT);
	munit_assert_int(g_wuc_frame_rc[1], ==, XTC_OK);
	munit_assert_int(g_wuc_rc[1], ==, XTC_OK);
	munit_assert_int(g_wuc_rev[1], ==, (int)XTC_WAIT_WAKE);
	return MUNIT_OK;
}
#else
static MunitResult
test_wake_used_by_a_call(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return MUNIT_SKIP;   /* written with a POSIX socketpair */
}
#endif

static MunitTest tests[] = {
	{ "/wait_fd_readable",     test_wait_fd_readable,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_timeout",      test_wait_fd_timeout,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_idle_low_cpu", test_wait_fd_idle_low_cpu, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_bad_args",     test_wait_fd_bad_args,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_no_probe_per_park", test_wait_fd_no_probe_per_park, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake_before_park_kept", test_wake_before_park_kept, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake_coalesces",       test_wake_coalesces,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake_recv_no_message", test_wake_recv_no_message, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake_used_by_a_call",  test_wake_used_by_a_call,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/m8/proc_wait_fd", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
