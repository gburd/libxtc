/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m13/test_accel.c -- xtc_accel attached-compute (GPU/NPU) bridge.
 *
 *	The module has no GPU/NPU dependency to TEST: the fence-fd wait
 *	is exercised with an eventfd standing in for a real accelerator
 *	completion fence (both are pollable fds that become readable when
 *	signalled -- to poll(2) and thus to the loop, a dma-fence
 *	sync_file and an eventfd are indistinguishable, which is exactly
 *	the property the design leans on).  So this runs identically on a
 *	CI box with no accelerator and on the dev laptop that has one.
 *
 *	Coverage:
 *	  - probe: always XTC_OK; any reported device has sane fields;
 *	    on this build we just print what was found (0 is fine).
 *	  - wait_fence: a fiber parks on an unsignalled eventfd, a peer
 *	    signals it, the fiber wakes with XTC_OK -- the real
 *	    park-on-completion path, no OS thread held.
 *	  - wait_fence timeout: parking on a never-signalled fd returns
 *	    XTC_E_TIMEDOUT (or XTC_E_NOSYS if built without accel).
 *	  - wait_fence bad-fd: XTC_E_INVAL (or NOSYS).
 *	  - run_blocking: runs the consumer closure, returns its result.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "munit.h"

#include "xtc.h"
#include "xtc_accel.h"
#include "xtc_async.h"
#include "xtc_log.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

/*
 * The fence-fd wait tests stand a real accelerator completion fence in
 * with an eventfd -- both are pollable fds that become readable when
 * signalled.  eventfd exists on Linux, FreeBSD (13+) and illumos, the
 * three platforms that build accel support; elsewhere those tests SKIP
 * and we exercise probe + run_blocking + the NOSYS contract only.
 * /wait_fence_pipe runs the same park on a pipe, the other fence a
 * runtime may bridge to.  Guarding the include AND use keeps the file
 * compiling everywhere. */
#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun)
#include <sys/eventfd.h>
#define HAVE_EVENTFD 1
#else
#define HAVE_EVENTFD 0
#endif

/* True iff this build has accelerator (fence-wait) support. */
#if defined(XTC_HAVE_ACCEL)
# define ACCEL_BUILT 1
#else
# define ACCEL_BUILT 0
#endif

/* ---- probe: always succeeds; validate any device it reports ---- */
static MunitResult
test_probe(const MunitParameter p[], void *d)
{
	xtc_accel_dev_t devs[16];
	int n = -1, i;
	(void)p; (void)d;

	munit_assert_int(xtc_accel_probe(devs, 16, &n), ==, XTC_OK);
	munit_assert_int(n, >=, 0);
	printf("# xtc_accel_probe: %d device(s)%s\n", n,
	    ACCEL_BUILT ? "" : " (accel support not built in)");
	for (i = 0; i < n && i < 16; i++) {
		munit_assert_true(devs[i].kind == XTC_ACCEL_KIND_GPU ||
		    devs[i].kind == XTC_ACCEL_KIND_NPU);
		munit_assert_true(devs[i].node[0] != '\0');
		printf("#   [%d] kind=%s name=%s node=%s driver=%s\n", i,
		    devs[i].kind == XTC_ACCEL_KIND_GPU ? "GPU" : "NPU",
		    devs[i].name, devs[i].node,
		    devs[i].driver[0] ? devs[i].driver : "?");
	}
	/* NULL out_n is rejected; a zero-max probe with NULL buf is fine. */
	munit_assert_int(xtc_accel_probe(devs, 16, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_accel_probe(NULL, 0, &n), ==, XTC_OK);
	return MUNIT_OK;
}

/* ---- wait_fence: park a fiber on an eventfd "fence", signal it ---- */
#if HAVE_EVENTFD
static int g_wait_rc;

/* Waiter proc: park on the fence fd until it signals. */
static void
waiter_proc(void *arg)
{
	int fd = (int)(intptr_t)arg;
	int rc = xtc_accel_wait_fence(fd, 5LL * 1000 * 1000 * 1000); /* 5s */
	xtc_atomic_store_i32(&g_wait_rc, rc, xtc_mo_seq_cst);
}

/* Signaller proc: after a short yield-loop (so the waiter parks first),
 * write to the eventfd -- the "accelerator completed" signal. */
static void
signaller_proc(void *arg)
{
	int fd = (int)(intptr_t)arg;
	uint64_t one = 1;
	int i;
	for (i = 0; i < 50; i++)
		xtc_yield();          /* let the waiter reach its park */
	if (write(fd, &one, sizeof one) != (ssize_t)sizeof one)
		xtc_atomic_store_i32(&g_wait_rc, -99,
		    xtc_mo_seq_cst); /* signal write failed */
}
#endif /* HAVE_EVENTFD */

static MunitResult
test_wait_fence_signalled(const MunitParameter p[], void *d)
{
	(void)p; (void)d;

	if (!ACCEL_BUILT) {
		/* Contract on a non-accel build: NOSYS regardless of fd. */
		munit_assert_int(xtc_accel_wait_fence(0, 0), ==, XTC_E_NOSYS);
		return MUNIT_SKIP;
	}
#if HAVE_EVENTFD
	{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t w, s;
	int fd;

	fd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(fd, >=, 0);
	xtc_atomic_store_i32(&g_wait_rc, 12345, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "waiter";
	munit_assert_int(xtc_proc_spawn(loop, waiter_proc,
	    (void *)(intptr_t)fd, &opts, &w), ==, XTC_OK);
	opts.name = "signaller";
	munit_assert_int(xtc_proc_spawn(loop, signaller_proc,
	    (void *)(intptr_t)fd, &opts, &s), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* The waiter woke because the "fence" signalled -> XTC_OK. */
	munit_assert_int(xtc_atomic_load_i32(&g_wait_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	(void)close(fd);
	return MUNIT_OK;
	}
#else
	return MUNIT_SKIP;   /* no eventfd stand-in for the fence here */
#endif
}

/* ---- wait_fence: never-signalled fd times out ---- */
#if HAVE_EVENTFD
static int g_to_rc;

static void
timeout_proc(void *arg)
{
	int fd = (int)(intptr_t)arg;
	/* Short timeout on a fence that never fires. */
	int rc = xtc_accel_wait_fence(fd, 50 * 1000 * 1000); /* 50ms */
	xtc_atomic_store_i32(&g_to_rc, rc, xtc_mo_seq_cst);
}
#endif

static MunitResult
test_wait_fence_timeout(const MunitParameter p[], void *d)
{
	(void)p; (void)d;

	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD
	{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t t;
	int fd;

	fd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(fd, >=, 0);
	xtc_atomic_store_i32(&g_to_rc, 12345, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "timeout";
	munit_assert_int(xtc_proc_spawn(loop, timeout_proc,
	    (void *)(intptr_t)fd, &opts, &t), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(xtc_atomic_load_i32(&g_to_rc, xtc_mo_seq_cst), ==,
	    V3_RUNOUT); /* 3.0: xtc_accel_wait_fence */
	(void)close(fd);
	return MUNIT_OK;
	}
#else
	return MUNIT_SKIP;
#endif
}

/* ---- wait_fence from a coroutine ----
 * The header says the call parks the CALLING FIBER, and a coroutine is
 * a fiber.  Through 2.7 the wait went through xtc_proc_wait_fd, which
 * refuses anything but a proc, so a coroutine got XTC_E_INVAL at once
 * and a fence that signalled later was never seen.  A coroutine parks
 * on a never-signalled fence until its timeout (XTC_E_AGAIN), and sees
 * one that a sibling coroutine signals (XTC_OK). */
#if HAVE_EVENTFD
static int g_coro_to_rc, g_coro_sig_rc;
static int64_t g_coro_to_ns;

static intptr_t
coro_fence_timeout(void *arg)
{
	int fd = (int)(intptr_t)arg;
	int64_t t0 = xtc_clock_mono();

	g_coro_to_rc = xtc_accel_wait_fence(fd, 30LL * 1000 * 1000);
	g_coro_to_ns = xtc_clock_mono() - t0;
	return 0;
}

static intptr_t
coro_fence_waiter(void *arg)
{
	g_coro_sig_rc = xtc_accel_wait_fence((int)(intptr_t)arg,
	    5LL * 1000 * 1000 * 1000);
	return 0;
}

static intptr_t
coro_fence_signaller(void *arg)
{
	uint64_t one = 1;
	int i;

	for (i = 0; i < 50; i++)
		xtc_yield();
	if (write((int)(intptr_t)arg, &one, sizeof one) != (ssize_t)sizeof one)
		g_coro_sig_rc = -99;
	return 0;
}
#endif

static MunitResult
test_wait_fence_coroutine(const MunitParameter p[], void *d)
{
#if HAVE_EVENTFD
	xtc_loop_t *loop = NULL;
	int fd, fd2;
#endif
	(void)p; (void)d;

	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD
	fd = eventfd(0, EFD_NONBLOCK);
	fd2 = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(fd, >=, 0);
	munit_assert_int(fd2, >=, 0);
	g_coro_to_rc = g_coro_sig_rc = 12345;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, coro_fence_timeout,
	    (void *)(intptr_t)fd, NULL), ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, coro_fence_waiter,
	    (void *)(intptr_t)fd2, NULL), ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, coro_fence_signaller,
	    (void *)(intptr_t)fd2, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_coro_to_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int64(g_coro_to_ns, >=, 25LL * 1000 * 1000);
	munit_assert_int(g_coro_sig_rc, ==, XTC_OK);
	(void)close(fd);
	(void)close(fd2);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- wait_fence bad fd ---- */
static MunitResult
test_wait_fence_badfd(const MunitParameter p[], void *d)
{
	int rc;
	(void)p; (void)d;
	rc = xtc_accel_wait_fence(-1, 0);
	if (ACCEL_BUILT)
		munit_assert_int(rc, ==, XTC_E_INVAL);
	else
		munit_assert_int(rc, ==, XTC_E_NOSYS);
	return MUNIT_OK;
}

/* ---- wait_fence with an unread mailbox message (BLOCKER 2) ----
 * xtc_proc_wait_fd returns at once while the caller's mailbox is
 * non-empty, and wait_fence used to re-wait on that immediately: a 100%
 * CPU spin that never returned and starved every fiber on the loop.
 * A 10 ms heartbeat fiber shares the loop; a watchdog thread turns the
 * old hang into a failure. */
#if HAVE_EVENTFD
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

static int g_beats, g_mb_done;
static int g_mb_rc, g_mb_fd, g_mb_mode;
static double g_mb_elapsed;
static size_t g_mb_depth;
static xtc_pid_t g_mb_waiter;

static double
mb_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void
mb_heartbeat(void *a)
{
	(void)a;
	while (!xtc_atomic_load_i32(&g_mb_done, xtc_mo_seq_cst)) {
		xtc_atomic_fetch_add_i32(&g_beats, 1, xtc_mo_seq_cst);
		(void)xtc_proc_sleep(10 * 1000 * 1000);
	}
}

/* mode 0: pending mail, 300 ms timeout, fence never fires.
 * mode 1: pending mail, no timeout, a peer signals the fence at ~100 ms.
 * mode 2: no mail, 300 ms timeout, a stray xtc_proc_wake at ~20 ms. */
static void
mb_waiter(void *a)
{
	xtc_mailbox_stats_t st;
	double t0;
	(void)a;
	if (g_mb_mode != 2)
		(void)xtc_send(xtc_self(), "ctl", 3);
	t0 = mb_now();
	g_mb_rc = xtc_accel_wait_fence(g_mb_fd,
	    g_mb_mode == 1 ? -1 : 300LL * 1000 * 1000);
	g_mb_elapsed = mb_now() - t0;
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	(void)xtc_proc_mailbox_stats(xtc_self(), &st);
	g_mb_depth = st.depth;
	xtc_atomic_store_i32(&g_mb_done, 1, xtc_mo_seq_cst);
}

static void
mb_peer(void *a)
{
	uint64_t one = 1;
	(void)a;
	if (g_mb_mode == 1) {
		(void)xtc_proc_sleep(100LL * 1000 * 1000);
		if (write(g_mb_fd, &one, sizeof one) != (ssize_t)sizeof one)
			g_mb_rc = -99;
	} else if (g_mb_mode == 2) {
		(void)xtc_proc_sleep(20LL * 1000 * 1000);
		(void)xtc_proc_wake(g_mb_waiter);
	}
}

static void *
mb_watchdog(void *a)
{
	int i;
	(void)a;
	for (i = 0; i < 300 && !xtc_atomic_load_i32(&g_mb_done, xtc_mo_seq_cst);
	     i++)
		usleep(10000);
	if (!xtc_atomic_load_i32(&g_mb_done, xtc_mo_seq_cst)) {
		fprintf(stderr,
		    "wait_fence never returned (mode %d), "
		    "heartbeats=%d in 3 s\n",
		    g_mb_mode, xtc_atomic_load_i32(&g_beats, xtc_mo_seq_cst));
		_exit(3);
	}
	return NULL;
}

static void
mb_run(int mode)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	pthread_t wd;
	g_mb_mode = mode;
	xtc_atomic_store_i32(&g_beats, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mb_done, 0, xtc_mo_seq_cst);
	g_mb_rc = 12345;
	g_mb_fd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(g_mb_fd, >=, 0);
	munit_assert_int(pthread_create(&wd, NULL, mb_watchdog, NULL), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mb_heartbeat, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mb_waiter, NULL, NULL,
	    &g_mb_waiter), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mb_peer, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)pthread_join(wd, NULL);
	xtc_loop_destroy(loop);
	(void)close(g_mb_fd);
	printf("# mode %d: rc=%d after %.3f s, heartbeats=%d, mail left=%zu\n",
	    mode, g_mb_rc, g_mb_elapsed,
	    xtc_atomic_load_i32(&g_beats, xtc_mo_seq_cst), g_mb_depth);
}
#endif

static MunitResult
test_wait_fence_mailbox(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD
	/* Timeout honoured exactly, loop not starved, mail untouched. */
	mb_run(0);
	munit_assert_int(g_mb_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_double(g_mb_elapsed, >=, 0.299);
	munit_assert_double(g_mb_elapsed, <, 1.0);
	munit_assert_int(xtc_atomic_load_i32(&g_beats, xtc_mo_seq_cst), >=, 10);
	munit_assert_size(g_mb_depth, ==, 1);
	/* No timeout: a fence signalled by a fiber on the same loop is seen
	 * (that fiber could not run at all while the waiter spun). */
	mb_run(1);
	munit_assert_int(g_mb_rc, ==, XTC_OK);
	munit_assert_double(g_mb_elapsed, <, 1.0);
	munit_assert_int(xtc_atomic_load_i32(&g_beats, xtc_mo_seq_cst), >=, 5);
	munit_assert_size(g_mb_depth, ==, 1);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* A stray xtc_proc_wake (documented as legal) must not cut the timeout:
 * it used to set the remaining budget to 0, so a 300 ms wait ended as a
 * timeout at the 20 ms wake. */
static MunitResult
test_wait_fence_stray_wake(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD
	mb_run(2);
	munit_assert_int(g_mb_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_double(g_mb_elapsed, >=, 0.299);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- wait_fence on a pipe or eventfd "fence", signalled from a plain
 * thread ----
 * The device's completion arrives from outside the loop, as a real one
 * does.  The waiter records when it resumed; the signaller records when
 * its write returned; the difference is the signal-to-resume latency of
 * the loop's readiness backend (epoll / io_uring / kqueue / event
 * ports).  Printed as p50/p99 so a platform run can be quoted; the test
 * asserts only correctness (every wait returns XTC_OK, none early). */
#if HAVE_EVENTFD && defined(XTC_HAVE_ACCEL)
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#define LAT_ROUNDS 400
static int g_lat_fd[2]; /* [0] the fence (read end), [1] its write end */
static int g_lat_efd;   /* nonzero: g_lat_fd[0] is an eventfd */
static int g_lat_round; /* round the waiter is parked in */
static int g_lat_bad;   /* both threads count failures: atomic */
static int g_lat_early; /* waiter only */
static int64_t g_lat_sig[LAT_ROUNDS], g_lat_wake[LAT_ROUNDS];

static int64_t
lat_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void
lat_waiter(void *a)
{
	uint64_t v;
	int i, rc;
	(void)a;
	for (i = 0; i < LAT_ROUNDS; i++) {
		xtc_atomic_store_i32(&g_lat_round, i + 1, xtc_mo_seq_cst);
		rc =
		    xtc_accel_wait_fence(g_lat_fd[0], 5LL * 1000 * 1000 * 1000);
		g_lat_wake[i] = lat_now();
		if (rc != XTC_OK)
			xtc_atomic_fetch_add_i32(&g_lat_bad, 1, xtc_mo_relaxed);
		if (read(g_lat_fd[0], &v, g_lat_efd ? sizeof v : 1) <= 0)
			g_lat_early++; /* woke with nothing written */
	}
	xtc_atomic_store_i32(&g_lat_round, -1, xtc_mo_seq_cst);
}

/* Plain thread: wait until the waiter is in round i (and parked; 200 us
 * of slack covers the yield), sleep a little, signal, record the time. */
static void *
lat_signaller(void *a)
{
	struct timespec d;
	uint64_t one = 1;
	int i;
	(void)a;
	for (i = 0; i < LAT_ROUNDS; i++) {
		while (
		    xtc_atomic_load_i32(&g_lat_round, xtc_mo_seq_cst) != i + 1)
			usleep(50);
		d.tv_sec = 0;
		d.tv_nsec = 200000 + (i % 7) * 50000;
		nanosleep(&d, NULL);
		g_lat_sig[i] = lat_now();
		if (write(g_lat_fd[1], &one, g_lat_efd ? sizeof one : 1) <= 0)
			xtc_atomic_fetch_add_i32(&g_lat_bad, 1, xtc_mo_relaxed);
	}
	return NULL;
}

static int
lat_cmp(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : x > y;
}

/* One latency run on a pipe (efd 0) or an eventfd (efd 1). */
static MunitResult
wait_fence_lat_run(int efd)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t w;
	pthread_t t;
	int64_t lat[LAT_ROUNDS];
	int i;

	g_lat_efd = efd;
	if (efd) {
		g_lat_fd[0] = g_lat_fd[1] = eventfd(0, EFD_NONBLOCK);
		munit_assert_int(g_lat_fd[0], >=, 0);
	} else {
		munit_assert_int(pipe(g_lat_fd), ==, 0);
	}
	xtc_atomic_store_i32(&g_lat_bad, 0, xtc_mo_seq_cst);
	g_lat_early = 0;
	xtc_atomic_store_i32(&g_lat_round, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, lat_waiter, NULL, NULL, &w), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, lat_signaller, NULL), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(t, NULL), ==, 0);
	xtc_loop_destroy(loop);
	(void)close(g_lat_fd[0]);
	if (!efd)
		(void)close(g_lat_fd[1]);
	munit_assert_int(xtc_atomic_load_i32(&g_lat_bad, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_int(g_lat_early, ==, 0);
	for (i = 0; i < LAT_ROUNDS; i++) {
		munit_assert_int64(g_lat_wake[i], >=, g_lat_sig[i]);
		lat[i] = g_lat_wake[i] - g_lat_sig[i];
	}
	qsort(lat, LAT_ROUNDS, sizeof lat[0], lat_cmp);
	printf("# %s fence, %d rounds: signal->resume p50 %.1f us, "
	       "p99 %.1f us, max %.1f us\n",
	    efd ? "eventfd" : "pipe", LAT_ROUNDS,
	    (double)lat[LAT_ROUNDS / 2] / 1e3,
	    (double)lat[LAT_ROUNDS * 99 / 100] / 1e3,
	    (double)lat[LAT_ROUNDS - 1] / 1e3);
	return MUNIT_OK;
}
#endif

static MunitResult
test_wait_fence_pipe(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD && defined(XTC_HAVE_ACCEL)
	return wait_fence_lat_run(0);
#else
	return MUNIT_SKIP;
#endif
}

static MunitResult
test_wait_fence_eventfd_lat(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	if (!ACCEL_BUILT)
		return MUNIT_SKIP;
#if HAVE_EVENTFD && defined(XTC_HAVE_ACCEL)
	return wait_fence_lat_run(1);
#else
	return MUNIT_SKIP;
#endif
}

/* ---- wait_fence on a DRM-exported sync_file (illumos: refused) ----
 * The solnix DRM ports poll an exported sync_file ready before the GPU
 * finishes, so the wait must refuse one with XTC_E_NOSYS rather than
 * return XTC_OK early.  The test exports a real one: a signalled DRM
 * syncobj on the first openable render node, through
 * DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD with EXPORT_SYNC_FILE.  The solnix
 * ports take the Linux ioctl encoding, so the two commands are spelled
 * out here rather than taken from libdrm's headers, which illumos does
 * not install in the default include path.  SKIP without a GPU. */
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
#include <fcntl.h>
#include <sys/ioctl.h>

struct t_syncobj_create {
	uint32_t handle, flags;
};
struct t_syncobj_handle {
	uint32_t handle, flags;
	int32_t fd;
	uint32_t pad;
};
/* DRM_IOWR('d', nr, size): (READ|WRITE) << 30 | size << 16 | 'd' << 8 | nr */
#define T_DRM_IOWR(nr, sz)                                                     \
	((3u << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'d' << 8) | (nr))
#define T_SYNCOBJ_CREATE T_DRM_IOWR(0xBF, sizeof(struct t_syncobj_create))
#define T_SYNCOBJ_TO_FD T_DRM_IOWR(0xC1, sizeof(struct t_syncobj_handle))

static int g_drm_rc;

/* 10 ms: long enough that a wait which parks reports the fd's poll (the
 * bug returned XTC_OK here), short for the eventfd that never fires. */
static void
drm_waiter(void *arg)
{
	g_drm_rc = xtc_accel_wait_fence((int)(intptr_t)arg, 10 * 1000 * 1000);
}

/* A signalled syncobj's fence as a sync_file fd, or -1. */
static int
drm_sync_file(void)
{
	xtc_accel_dev_t devs[8];
	struct t_syncobj_create c;
	struct t_syncobj_handle h;
	int n = 0, i, dfd = -1;

	if (xtc_accel_probe(devs, 8, &n) != XTC_OK)
		return -1;
	for (i = 0; i < n && i < 8 && dfd < 0; i++)
		dfd = open(devs[i].node, O_RDWR);
	if (dfd < 0)
		return -1;
	memset(&c, 0, sizeof c);
	c.flags = 1; /* DRM_SYNCOBJ_CREATE_SIGNALED */
	memset(&h, 0, sizeof h);
	h.fd = -1;
	if (ioctl(dfd, T_SYNCOBJ_CREATE, &c) == 0) {
		h.handle = c.handle;
		h.flags = 1; /* EXPORT_SYNC_FILE */
		if (ioctl(dfd, T_SYNCOBJ_TO_FD, &h) != 0)
			h.fd = -1;
	}
	(void)close(dfd); /* the sync_file outlives it */
	return h.fd;
}

/* The /wait_fence_drm body: refuse the sync_file, accept an eventfd. */
static MunitResult
wait_fence_drm_run(int sfd)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t w;
	int efd;

	g_drm_rc = 12345;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, drm_waiter, (void *)(intptr_t)sfd,
	                     NULL, &w),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_drm_rc, ==, XTC_E_NOSYS);
	/* An eventfd is a character device too (of the eventfd driver): the
	 * refusal must not catch it.  Never signalled: it times out. */
	efd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(efd, >=, 0);
	munit_assert_int(xtc_proc_spawn(loop, drm_waiter, (void *)(intptr_t)efd,
	                     NULL, &w),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_drm_rc, ==, XTC_E_AGAIN);
	xtc_loop_destroy(loop);
	(void)close(efd);
	(void)close(sfd);
	return MUNIT_OK;
}

/* One xtc_accel_wait_fence(fd, 10 ms) from a fiber on loop. */
static int
wait_on(xtc_loop_t *loop, int fd)
{
	xtc_pid_t w;

	g_drm_rc = 12345;
	munit_assert_int(xtc_proc_spawn(loop, drm_waiter, (void *)(intptr_t)fd,
	                     NULL, &w),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	return g_drm_rc;
}

/* The same on a loop of its own. */
static int
illumos_wait(int fd)
{
	xtc_loop_t *loop = NULL;
	int rc;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	rc = wait_on(loop, fd);
	xtc_loop_destroy(loop);
	return rc;
}

/*
 * Interposers for the review's probes (REVIEW-accelbsd B1, B2, S1).  The
 * static libxtc.a binds its opendir(3C) and stat(2) calls to these, as
 * an LD_PRELOAD shim would.  g_dri_mode 1 hides /dev/dri (ENOENT, as in
 * a zone without it); 2 holds the caller in opendir("/dev/dri") or in
 * stat("/dev/eventfd") for 2 s and sets g_dri_entered.  The fence wait
 * calls only the stat; the opendir hooks guard against bringing back a
 * /dev/dri scan.  g_evfd_stat_fail makes stat("/dev/eventfd")
 * fail with EIO and counts the calls.  Everything else passes through.
 * Each test runs in its own process (munit forks), so the library's
 * per-process state starts empty in every one of them.
 */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int g_dri_mode;
static int g_dri_entered;
static int g_evfd_stat_fail;
static int g_evfd_stats;

/* dlsym's object pointer as a function pointer, without a cast that
 * -Wpedantic rejects. */
static void
next_sym(const char *name, void *fnp, size_t fnsz)
{
	void *sym = dlsym(RTLD_NEXT, name);

	munit_assert_not_null(sym);
	memcpy(fnp, &sym, fnsz);
}

DIR *
opendir(const char *path)
{
	DIR *(*real)(const char *);

	next_sym("opendir", &real, sizeof real);
	if (strcmp(path, "/dev/dri") == 0 && g_dri_mode == 1) {
		errno = ENOENT;
		return NULL;
	}
	if (strcmp(path, "/dev/dri") == 0 && g_dri_mode == 2) {
		xtc_atomic_store_i32(&g_dri_entered, 1, xtc_mo_seq_cst);
		(void)sleep(2);
	}
	return real(path);
}

int
stat(const char *restrict path, struct stat *restrict st)
{
	int (*real)(const char *restrict, struct stat *restrict);

	next_sym("stat", &real, sizeof real);
	if (strcmp(path, "/dev/eventfd") == 0) {
		g_evfd_stats++;
		if (g_dri_mode == 2) {
			xtc_atomic_store_i32(&g_dri_entered, 1, xtc_mo_seq_cst);
			(void)sleep(2);
		}
		if (g_evfd_stat_fail) {
			errno = EIO;
			return -1;
		}
	}
	return real(path, st);
}

/* fstat(2) of g_fstat_fail_fd fails with EOVERFLOW, as it does in a
 * 32-bit process for every solnix DRM export (its minor does not fit). */
static int g_fstat_fail_fd = -1;

int
fstat(int fd, struct stat *st)
{
	int (*real)(int, struct stat *);

	next_sym("fstat", &real, sizeof real);
	if (fd == g_fstat_fail_fd) {
		errno = EOVERFLOW;
		return -1;
	}
	return real(fd, st);
}
#endif

/* ---- illumos: which fd kinds park, which are refused ----
 * Only a non-character device (pipe, FIFO, socket, regular file) or an
 * eventfd parks; any other character device is refused, a DRM driver's
 * or not.  /dev/null stands in for "a character device nobody listed". */
static MunitResult
test_wait_fence_kinds(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	int efd, nfd, pfd[2], sfd[2];

	efd = eventfd(0, EFD_NONBLOCK);
	nfd = open("/dev/null", O_RDONLY);
	munit_assert_int(efd, >=, 0);
	munit_assert_int(nfd, >=, 0);
	munit_assert_int(pipe(pfd), ==, 0);
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, sfd), ==, 0);
	munit_assert_int(illumos_wait(efd), ==, XTC_E_AGAIN);
	munit_assert_int(illumos_wait(pfd[0]), ==, XTC_E_AGAIN);
	munit_assert_int(illumos_wait(sfd[0]), ==, XTC_E_AGAIN);
	munit_assert_int(illumos_wait(nfd), ==, XTC_E_NOSYS);
	(void)close(efd);
	(void)close(nfd);
	(void)close(pfd[0]);
	(void)close(pfd[1]);
	(void)close(sfd[0]);
	(void)close(sfd[1]);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- illumos B1: a DRM fence in a process that cannot see /dev/dri ----
 * The fence can come over a socket, or the process can run in a zone
 * without /dev/dri.  A refusal that learned the DRM majors from
 * /dev/dri let such a fence park and returned XTC_OK early.  The wait
 * does not read /dev/dri, so this guards against a /dev/dri scan coming
 * back. */
static MunitResult
test_wait_fence_hidden_dri(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	int sfd = drm_sync_file();

	if (sfd < 0)
		return MUNIT_SKIP;
	g_dri_mode = 1;
	munit_assert_int(illumos_wait(sfd), ==, XTC_E_NOSYS);
	g_dri_mode = 0;
	(void)close(sfd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- illumos B2: the first wait runs at the fd limit ----
 * A refusal that loaded its state once, with an fd, lost it for good
 * when that first load hit EMFILE: a later DRM fence returned XTC_OK. */
static MunitResult
test_wait_fence_fd_limit(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	struct rlimit rl, low;
	xtc_loop_t *loop = NULL;
	int fill[64], n = 0, efd, sfd = drm_sync_file();

	if (sfd < 0)
		return MUNIT_SKIP;
	efd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(efd, >=, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(getrlimit(RLIMIT_NOFILE, &rl), ==, 0);
	low = rl;
	low.rlim_cur = 64;
	munit_assert_int(setrlimit(RLIMIT_NOFILE, &low), ==, 0);
	while (n < 64 && (fill[n] = dup(efd)) >= 0)
		n++;
	munit_assert_int(errno, ==, EMFILE);
	munit_assert_int(wait_on(loop, efd), ==, XTC_E_AGAIN);
	while (n > 0)
		(void)close(fill[--n]);
	munit_assert_int(setrlimit(RLIMIT_NOFILE, &rl), ==, 0);
	munit_assert_int(wait_on(loop, sfd), ==, XTC_E_NOSYS);
	xtc_loop_destroy(loop);
	(void)close(efd);
	(void)close(sfd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- illumos: a failed stat("/dev/eventfd") refuses, and is retried ----
 * While the eventfd driver's major is unknown the wait cannot tell an
 * eventfd from a DRM fd, so it refuses; the next wait looks again. */
static MunitResult
test_wait_fence_stat_retry(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	int efd = eventfd(0, EFD_NONBLOCK);

	munit_assert_int(efd, >=, 0);
	if (g_evfd_stats != 0)
		return MUNIT_SKIP; /* --no-fork: an earlier test learned it */
	g_evfd_stat_fail = 1;
	munit_assert_int(illumos_wait(efd), ==, XTC_E_NOSYS);
	munit_assert_int(illumos_wait(efd), ==, XTC_E_NOSYS);
	munit_assert_int(g_evfd_stats, ==, 2);
	g_evfd_stat_fail = 0;
	munit_assert_int(illumos_wait(efd), ==, XTC_E_AGAIN);
	munit_assert_int(illumos_wait(efd), ==, XTC_E_AGAIN);
	munit_assert_int(g_evfd_stats, ==, 3); /* learned once, then kept */
	(void)close(efd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

#if defined(__sun) && defined(XTC_HAVE_ACCEL)
static int g_fork_efd;
static int g_fork_t_done;

/* Thread T: the process's first fence wait. */
static void *
fork_first_wait(void *a)
{
	(void)a;
	(void)illumos_wait(g_fork_efd);
	xtc_atomic_store_i32(&g_fork_t_done, 1, xtc_mo_seq_cst);
	return NULL;
}

/* The forked child's wait, without munit (whose asserts would unwind
 * into the parent's runner state): 0 iff the eventfd timed out. */
static int
fork_child_wait(void)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t w;

	g_drm_rc = 12345;
	if (xtc_loop_create(&loop) != XTC_OK ||
	    xtc_proc_spawn(loop, drm_waiter, (void *)(intptr_t)g_fork_efd,
	        NULL, &w) != XTC_OK ||
	    xtc_loop_run(loop) != XTC_OK)
		return 2;
	xtc_loop_destroy(loop);
	return g_drm_rc == XTC_E_AGAIN ? 0 : 1;
}
#endif

/* ---- illumos S1: fork(2) while another thread's first wait runs ----
 * A refusal that loaded its state under pthread_once hung the child
 * forever when the fork landed inside the once.  T's first wait holds
 * its lazy step, stat("/dev/eventfd"), for 2 s (and any opendir of
 * /dev/dri, so a scan coming back is caught too), and the fork waits
 * until T finished or entered it, so it lands inside the step: a lock
 * or once around it hangs the child.
 * The child's signals may be blocked inside libxtc, so the parent, not
 * an alarm(2), ends a hung child: SIGKILL after 4 s. */
static MunitResult
test_wait_fence_fork(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	pthread_t t;
	pid_t c, r = 0;
	int st = 0, i;

	g_fork_efd = eventfd(0, EFD_NONBLOCK);
	munit_assert_int(g_fork_efd, >=, 0);
	g_dri_mode = 2;
	munit_assert_int(pthread_create(&t, NULL, fork_first_wait, NULL), ==,
	    0);
	for (i = 0; i < 5000 &&
	     !xtc_atomic_load_i32(&g_fork_t_done, xtc_mo_seq_cst) &&
	     !xtc_atomic_load_i32(&g_dri_entered, xtc_mo_seq_cst);
	     i++)
		(void)usleep(1000);
	c = fork();
	munit_assert_int(c, >=, 0);
	if (c == 0)
		_exit(fork_child_wait());
	for (i = 0; i < 400 && (r = waitpid(c, &st, WNOHANG)) == 0; i++)
		(void)usleep(10000);
	if (r == 0) {
		(void)kill(c, SIGKILL);
		(void)waitpid(c, &st, 0);
	}
	munit_assert_int(pthread_join(t, NULL), ==, 0);
	g_dri_mode = 0;
	munit_assert_int(r, ==, c); /* 0: the child hung */
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	(void)close(g_fork_efd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

/* ---- illumos: an fd fstat(2) cannot describe is refused ----
 * The check cannot tell such an fd from a DRM export, so it must not
 * park on it: in a 32-bit process fstat fails with EOVERFLOW on every
 * solnix DRM export.  A closed fd (EBADF) still reports XTC_E_INVAL. */
static MunitResult
test_wait_fence_fstat_fail(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	int efd = eventfd(0, EFD_NONBLOCK);

	munit_assert_int(efd, >=, 0);
	g_fstat_fail_fd = efd;
	munit_assert_int(illumos_wait(efd), ==, XTC_E_NOSYS);
	g_fstat_fail_fd = -1;
	munit_assert_int(illumos_wait(efd), ==, XTC_E_AGAIN);
	munit_assert_int(illumos_wait(900), ==, XTC_E_INVAL);
	(void)close(efd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

#if defined(__sun) && defined(XTC_HAVE_ACCEL)
static int g_warns;

static int
count_warn(void *user, xtc_log_level_t lvl, const char *buf, size_t len)
{
	(void)user;
	(void)len;
	if (lvl == XTC_LOG_WARN && strstr(buf, "xtc_accel_wait_fence") != NULL)
		g_warns++;
	return 0;
}
#endif

/* ---- illumos: the refusal's one warning is not lost before a logger ----
 * A refusal while no default logger is set has nowhere to write; it must
 * not spend the once-per-process warning, so the first refusal after a
 * logger is set still logs it, and a later one does not. */
static MunitResult
test_wait_fence_warn_once(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	xtc_log_opts_t o = XTC_LOG_OPTS_INIT;
	xtc_log_t *log = NULL;
	int nfd = open("/dev/null", O_RDONLY);

	munit_assert_int(nfd, >=, 0);
	munit_assert_null(xtc_log_default());
	munit_assert_int(illumos_wait(nfd), ==, XTC_E_NOSYS);
	o.sink = count_warn;
	munit_assert_int(xtc_log_create(&o, &log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(log), ==, XTC_OK);
	munit_assert_int(illumos_wait(nfd), ==, XTC_E_NOSYS);
	munit_assert_int(illumos_wait(nfd), ==, XTC_E_NOSYS);
	(void)xtc_log_drain(log);
	munit_assert_int(g_warns, ==, 1);
	munit_assert_int(xtc_log_set_default(NULL), ==, XTC_OK);
	xtc_log_destroy(log);
	(void)close(nfd);
	return MUNIT_OK;
#else
	return MUNIT_SKIP;
#endif
}

static MunitResult
test_wait_fence_drm(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__sun) && defined(XTC_HAVE_ACCEL)
	int sfd = drm_sync_file();

	if (sfd < 0)
		return MUNIT_SKIP; /* no GPU, or no syncobj support */
	return wait_fence_drm_run(sfd);
#else
	return MUNIT_SKIP;
#endif
}

/* ---- run_blocking: runs the closure, returns its result ---- */
static int
compute_fn(void *arg)
{
	int x = (int)(intptr_t)arg;
	return x * 3;
}

static MunitResult
test_run_blocking(const MunitParameter p[], void *d)
{
	int out = -1;
	(void)p; (void)d;

	/* Works with no loop (synchronous fallback) regardless of build. */
	munit_assert_int(
	    xtc_accel_run_blocking(compute_fn, (void *)(intptr_t)7, &out),
	    ==, XTC_OK);
	munit_assert_int(out, ==, 21);
	/* NULL fn rejected. */
	munit_assert_int(xtc_accel_run_blocking(NULL, NULL, &out),
	    ==, XTC_E_INVAL);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/probe",              test_probe,                NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_signal",  test_wait_fence_signalled, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_timeout", test_wait_fence_timeout,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_badfd",   test_wait_fence_badfd,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_coroutine", test_wait_fence_coroutine, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_mailbox", test_wait_fence_mailbox,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_stray_wake", test_wait_fence_stray_wake, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_pipe",    test_wait_fence_pipe,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_eventfd_lat", test_wait_fence_eventfd_lat, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_drm",     test_wait_fence_drm,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_kinds",   test_wait_fence_kinds,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_hidden_dri", test_wait_fence_hidden_dri, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_fd_limit", test_wait_fence_fd_limit, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_stat_retry", test_wait_fence_stat_retry, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_fork",    test_wait_fence_fork,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_warn_once", test_wait_fence_warn_once, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fence_fstat_fail", test_wait_fence_fstat_fail, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/run_blocking",       test_run_blocking,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = {
	"/m13/accel", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
