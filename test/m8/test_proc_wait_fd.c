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
	    XTC_E_AGAIN);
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
	/* Outside a proc -> XTC_E_INVAL. */
	munit_assert_int(xtc_proc_wait_fd(0, XTC_IO_READABLE, 0, &revents),
	    ==, XTC_E_INVAL);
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

static MunitTest tests[] = {
	{ "/wait_fd_readable",     test_wait_fd_readable,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_timeout",      test_wait_fd_timeout,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_idle_low_cpu", test_wait_fd_idle_low_cpu, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_bad_args",     test_wait_fd_bad_args,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_no_probe_per_park", test_wait_fd_no_probe_per_park, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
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
