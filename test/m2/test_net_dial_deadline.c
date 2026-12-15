/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m2/test_net_dial_deadline.c -- xtc_net_dial_deadline (report 25.9).
 *
 *	Four things to prove: a connect that completes returns a usable
 *	fd; a connect that cannot complete returns XTC_E_AGAIN at the
 *	caller's deadline, having closed the fd; a connect the kernel
 *	refuses returns the connect's own error, not the deadline's; and
 *	all of it holds both ON a fiber (where the call parks) and OFF one
 *	(where it blocks in poll).
 *
 *	The blackhole is 192.0.2.1, RFC 5737 TEST-NET-1, which must not be
 *	routed anywhere: a connect to it stays pending rather than failing
 *	fast, so the deadline is what ends the call.  Measured here first:
 *	connect gives EINPROGRESS and a 300 ms poll times out.  A host that
 *	somehow answers for TEST-NET-1 makes the deadline cases SKIP rather
 *	than fail, since then the premise, not the code, is wrong.
 *
 *	Each case carries its own time bound: the elapsed time must sit in
 *	a window around the deadline, so a call that ignored the deadline
 *	(returning at once, or hanging until the kernel's own multi-minute
 *	connect timeout) fails instead of passing slowly.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "munit.h"

#include "xtc.h"
#include "xtc_net.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
/* Winsock names the length type int, not socklen_t. */
#define socklen_t int
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

/* RFC 5737 TEST-NET-1: reserved for documentation, never routed. */
#define BLACKHOLE_HOST "192.0.2.1"
#define BLACKHOLE_PORT 9

#define DEADLINE_MS    250
/* The call must return after the deadline but not far after it.  The
 * lower bound is generous for a coarse timer, the upper for a loaded
 * CI box; both are far from "returned at once" and from the kernel's
 * connect timeout (tens of seconds). */
#define EARLY_MS        40
#define LATE_MS       5000

struct dial_result {
	int     rc;
	int     fd;
	int64_t elapsed_ms;
};

/* Dial the blackhole with a DEADLINE_MS deadline and time the call. */
static void
dial_blackhole(struct dial_result *r)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int64_t t0, t1;

	r->fd = -1;
	t0 = xtc_clock_mono();
	r->rc = xtc_net_dial_deadline(XTC_NET_INET, BLACKHOLE_HOST,
	    BLACKHOLE_PORT, &opts, t0 + (int64_t)DEADLINE_MS * 1000000,
	    &r->fd);
	t1 = xtc_clock_mono();
	r->elapsed_ms = (t1 - t0) / 1000000;
}

/* The shared assertions on a blackhole dial, wherever it ran. */
static MunitResult
check_blackhole(const struct dial_result *r)
{
	if (r->rc == XTC_OK) {
		/* Something answered for TEST-NET-1: the premise is void. */
		if (r->fd >= 0)
			xtc_net_close(r->fd);
		return MUNIT_SKIP;
	}
	munit_assert_int(r->rc, ==, V3_RUNOUT); /* 3.0: xtc_net_dial_deadline */
	/* The fd is closed on failure, and the caller's variable says so. */
	munit_assert_int(r->fd, ==, -1);
	munit_assert_int64(r->elapsed_ms, >=, EARLY_MS);
	munit_assert_int64(r->elapsed_ms, <=, LATE_MS);
	return MUNIT_OK;
}

/* ---- off a fiber: the thread blocks in poll ---- */

static MunitResult
test_deadline_off_fiber(const MunitParameter p[], void *d)
{
	struct dial_result r;
	(void)p; (void)d;

	munit_assert_true(xtc_pid_is_none(xtc_self()));
	dial_blackhole(&r);
	return check_blackhole(&r);
}

/* ---- on a fiber: the call parks ---- */

struct fiber_state {
	struct dial_result r;
	int                ran;
};

static void
dial_proc(void *arg)
{
	struct fiber_state *s = arg;

	dial_blackhole(&s->r);
	s->ran = 1;
}

static MunitResult
test_deadline_on_fiber(const MunitParameter p[], void *d)
{
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct fiber_state s;
	xtc_loop_t *loop = NULL;
	xtc_pid_t a;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "dial";
	munit_assert_int(xtc_proc_spawn(loop, dial_proc, &s, &opts, &a), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(s.ran, ==, 1);
	return check_blackhole(&s.r);
}

/* ---- a connect that completes ---- */

static MunitResult
test_connects_within_deadline(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int lfd = -1, fd = -1;
	int64_t now;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	(void)p; (void)d;

	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen),
	    ==, 0);

	now = xtc_clock_mono();
	munit_assert_int(xtc_net_dial_deadline(XTC_NET_INET, "127.0.0.1",
	    ntohs(sa.sin_port), &opts, now + 5000000000LL, &fd), ==, XTC_OK);
	munit_assert_int(fd, >=, 0);

	/* A connected socket, not merely a non-failing one: it has a peer. */
	salen = sizeof sa;
	munit_assert_int(getpeername(fd, (struct sockaddr *)&sa, &salen),
	    ==, 0);

	xtc_net_close(fd);
	xtc_net_close(lfd);
	return MUNIT_OK;
}

/* ---- a refused connect reports the connect's error, not the deadline ---- */

static MunitResult
test_refused_is_not_timeout(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int lfd = -1, fd = -1, rc;
	int64_t now;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int port;
	(void)p; (void)d;

	/* A port that was listening and is now closed: the loopback
	 * connect is refused at once, with no waiting. */
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	port = ntohs(sa.sin_port);
	xtc_net_close(lfd);

	now = xtc_clock_mono();
	rc = xtc_net_dial_deadline(XTC_NET_INET, "127.0.0.1", port, &opts,
	    now + 5000000000LL, &fd);
	munit_assert_int(fd, ==, -1);
	/* ECONNREFUSED, in the system-error band -- NOT XTC_E_AGAIN, which
	 * is reserved for the caller's own deadline.  A kernel connect
	 * timeout would likewise arrive as XTC_E_SYS(ETIMEDOUT).
	 *
	 * The refusal reaches the caller by one of two routes, and the
	 * errno must survive BOTH: Linux defers it to the readiness wait,
	 * where SO_ERROR carries it, while illumos fails the connect(2)
	 * synchronously (measured: errno 146, not EINPROGRESS), where only
	 * the dial path can carry it.  Asserting the errno unconditionally
	 * is what makes a platform that takes the other route fail here
	 * rather than silently flatten the code to XTC_E_INTERNAL. */
	munit_assert_int(rc, !=, XTC_OK);
	munit_assert_int(rc, !=, XTC_E_AGAIN);
	munit_assert_int(rc, !=, XTC_E_INTERNAL);
	munit_assert_int(xtc_err_errno(rc), ==, ECONNREFUSED);
	return MUNIT_OK;
}

/* ---- argument checks ---- */

static MunitResult
test_bad_args(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int fd = -1;
	(void)p; (void)d;

	munit_assert_int(xtc_net_dial_deadline(XTC_NET_INET, "127.0.0.1", 80,
	    &opts, -1, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_dial_deadline(XTC_NET_INET, NULL, 80, &opts,
	    -1, &fd), ==, XTC_E_INVAL);
	munit_assert_int(fd, ==, -1);
	munit_assert_int(xtc_net_dial_deadline(XTC_NET_INET, "127.0.0.1", 0,
	    &opts, -1, &fd), ==, XTC_E_INVAL);
	munit_assert_int(fd, ==, -1);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/connects_within_deadline", test_connects_within_deadline, NULL,
	  NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadline_off_fiber", test_deadline_off_fiber, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadline_on_fiber", test_deadline_on_fiber, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/refused_is_not_timeout", test_refused_is_not_timeout, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bad_args", test_bad_args, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	  NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m2/net_dial_deadline", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
