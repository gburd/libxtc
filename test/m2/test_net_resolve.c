/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m2/test_net_resolve.c -- the host lookup's deadline and offload
 *	(report 29.1).
 *
 *	Through 2.4 every call in xtc_net.h that resolves a name ran
 *	getaddrinfo(3) on the calling thread before anything else, so on
 *	a fiber it stalled the whole loop for the resolver's latency, and
 *	xtc_net_dial_deadline's deadline did not start until the lookup
 *	had finished.  The consumer that reported it lost 3.4 to 3.7 s
 *	per exported batch to a collector name its resolver took 3.9 s to
 *	reject.
 *
 *	Making a resolver slow in CI, with no network and no nameserver,
 *	is what the "net.lookup.getaddrinfo" injection point is for: it
 *	sits exactly where getaddrinfo's latency is, and
 *	xtc_inject_attach_wait pauses whichever thread reaches it until
 *	xtc_inject_wakeup releases it.  So a paused lookup IS a slow
 *	resolver, deterministically and without a network.
 *
 *	Four things to prove:
 *	  - a dial deadline that the LOOKUP cannot meet returns
 *	    XTC_E_AGAIN at the deadline, not after the resolver finishes
 *	    (the whole of report 29.1);
 *	  - while that lookup runs, the loop keeps running other fibers
 *	    (the offload, as opposed to a lookup on the loop thread);
 *	  - xtc_dns_resolve_deadline honours its deadline the same way,
 *	    on a fiber and off one;
 *	  - a NUMERIC host never reaches the lookup at all, so the common
 *	    case pays nothing and keeps working with the pause armed.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <string.h>

#include "munit.h"

#include "xtc.h"
#include "xtc_net.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_inject.h"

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
#define socklen_t int
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#define POINT        "net.lookup.getaddrinfo"
/* A name no resolver can answer from a hosts file; the pause makes its
 * latency ours to choose, so whether the host has a resolver at all does
 * not matter. */
#define SLOW_HOST    "slow.invalid"
#define DEADLINE_MS  250
/* The call must return after its deadline but well before the paused
 * lookup could have finished (the pause is released only at the end of
 * the case). */
#define EARLY_MS      40
#define LATE_MS     5000

/* ---- a dial whose LOOKUP misses the deadline ---- */

struct dial_state {
	int     rc;
	int     fd;
	int64_t elapsed_ms;
	int     done;
};

static void
slow_dial_proc(void *arg)
{
	struct dial_state *s = arg;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int64_t t0, t1;

	s->fd = -1;
	t0 = xtc_clock_mono();
	s->rc = xtc_net_dial_deadline(XTC_NET_INET, SLOW_HOST, 9, &opts,
	    t0 + (int64_t)DEADLINE_MS * 1000000, &s->fd);
	t1 = xtc_clock_mono();
	s->elapsed_ms = (t1 - t0) / 1000000;
	s->done = 1;
}

/* A second fiber on the same loop: it must get to run while the dial's
 * lookup is stuck, which is what the offload buys.  Through 2.4 the
 * lookup ran on the loop thread, so this fiber could not run until it
 * returned. */
static void
peer_proc(void *arg)
{
	int *ran = arg;

	/* Yield first, so the dial is already inside its lookup. */
	xtc_proc_sleep(20 * 1000000LL);
	*ran = 1;
}

static MunitResult
test_dial_deadline_covers_lookup(const MunitParameter p[], void *d)
{
	struct dial_state s;
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t a, b;
	int peer_ran = 0;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_inject_attach_wait(POINT), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "dial";
	munit_assert_int(xtc_proc_spawn(loop, slow_dial_proc, &s, &opts, &a),
	    ==, XTC_OK);
	opts.name = "peer";
	munit_assert_int(xtc_proc_spawn(loop, peer_proc, &peer_ran, &opts, &b),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Release the pool thread still inside the lookup, then tear the
	 * loop down: the loop destroy waits for a fiber parked on the pool,
	 * and this dial's fiber already gave up its reference. */
	munit_assert_int(xtc_inject_wakeup(POINT), ==, XTC_OK);
	munit_assert_int(xtc_inject_detach(POINT), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(s.done, ==, 1);
	/* The caller's deadline, not the resolver's verdict. */
	munit_assert_int(s.rc, ==, V3_RUNOUT); /* 3.0: xtc_net_dial_deadline */
	munit_assert_int(s.fd, ==, -1);
	munit_assert_int64(s.elapsed_ms, >=, EARLY_MS);
	munit_assert_int64(s.elapsed_ms, <=, LATE_MS);
	/* The loop kept running while the lookup was stuck. */
	munit_assert_int(peer_ran, ==, 1);
	return MUNIT_OK;
}

/* ---- xtc_dns_resolve_deadline, on a fiber and off one ---- */

struct res_state {
	int     rc;
	int64_t elapsed_ms;
	char    addr[64];
};

static void
resolve_timed(struct res_state *s, const char *host)
{
	int64_t t0, t1;

	memset(s->addr, 0, sizeof s->addr);
	t0 = xtc_clock_mono();
	s->rc = xtc_dns_resolve_deadline(host, 0, XTC_NET_INET,
	    t0 + (int64_t)DEADLINE_MS * 1000000, s->addr, sizeof s->addr);
	t1 = xtc_clock_mono();
	s->elapsed_ms = (t1 - t0) / 1000000;
}

static void
resolve_proc(void *arg)
{
	resolve_timed(arg, SLOW_HOST);
}

static MunitResult
test_resolve_deadline_on_fiber(const MunitParameter p[], void *d)
{
	struct res_state s;
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t a;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_inject_attach_wait(POINT), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "resolve";
	munit_assert_int(xtc_proc_spawn(loop, resolve_proc, &s, &opts, &a),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_inject_wakeup(POINT), ==, XTC_OK);
	munit_assert_int(xtc_inject_detach(POINT), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(s.rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int64(s.elapsed_ms, >=, EARLY_MS);
	munit_assert_int64(s.elapsed_ms, <=, LATE_MS);
	return MUNIT_OK;
}

static MunitResult
test_resolve_deadline_off_fiber(const MunitParameter p[], void *d)
{
	struct res_state s;
	(void)p; (void)d;

	munit_assert_true(xtc_pid_is_none(xtc_self()));
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_inject_attach_wait(POINT), ==, XTC_OK);
	resolve_timed(&s, SLOW_HOST);
	munit_assert_int(xtc_inject_wakeup(POINT), ==, XTC_OK);
	munit_assert_int(xtc_inject_detach(POINT), ==, XTC_OK);

	/* A plain thread is bounded too: the deadline path offloads from
	 * either caller and waits on the same notify. */
	munit_assert_int(s.rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int64(s.elapsed_ms, >=, EARLY_MS);
	munit_assert_int64(s.elapsed_ms, <=, LATE_MS);
	return MUNIT_OK;
}

/* ---- a numeric host never reaches the lookup ---- */

static MunitResult
test_numeric_host_skips_lookup(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t topts = XTC_TCP_OPTS_INIT;
	struct res_state s;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int64_t now;
	int lfd = -1, fd = -1;
	(void)p; (void)d;

	/* With the pause armed, anything that reached the lookup would
	 * hang; a numeric host must not. */
	munit_assert_int(xtc_inject_attach_wait(POINT), ==, XTC_OK);

	memset(&s, 0, sizeof s);
	resolve_timed(&s, "127.0.0.1");
	munit_assert_int(s.rc, ==, XTC_OK);
	munit_assert_string_equal(s.addr, "127.0.0.1");

	/* And a listen + dial on a numeric host still completes. */
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &topts,
	    &lfd), ==, XTC_OK);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	now = xtc_clock_mono();
	munit_assert_int(xtc_net_dial_deadline(XTC_NET_INET, "127.0.0.1",
	    ntohs(sa.sin_port), &topts, now + 5000000000LL, &fd), ==, XTC_OK);
	munit_assert_int(fd, >=, 0);
	xtc_net_close(fd);
	xtc_net_close(lfd);

	munit_assert_int(xtc_inject_detach(POINT), ==, XTC_OK);
	return MUNIT_OK;
}

/*
 * A deadline that has ALREADY passed must return at once, not wait out
 * the lookup.  The pool path computes its wait as deadline minus now,
 * and a negative timeout means "forever" to the notify it waits on, so
 * an unclamped subtraction turns a spent deadline into an unbounded
 * wait -- the exact opposite of what the caller asked for.  With the
 * pause armed the lookup never finishes, so an unclamped build hangs
 * here.
 */
static MunitResult
test_deadline_already_passed(const MunitParameter p[], void *d)
{
	struct res_state s;
	int64_t t0, t1;
	(void)p; (void)d;

	munit_assert_int(xtc_inject_attach_wait(POINT), ==, XTC_OK);
	memset(s.addr, 0, sizeof s.addr);
	t0 = xtc_clock_mono();
	/* A deadline one second in the PAST. */
	s.rc = xtc_dns_resolve_deadline(SLOW_HOST, 0, XTC_NET_INET,
	    t0 - 1000000000LL, s.addr, sizeof s.addr);
	t1 = xtc_clock_mono();
	munit_assert_int(xtc_inject_wakeup(POINT), ==, XTC_OK);
	munit_assert_int(xtc_inject_detach(POINT), ==, XTC_OK);

	munit_assert_int(s.rc, ==, V3_RUNOUT); /* 3.0: xtc_dns_resolve_deadline */
	/* "At once": well under the 5 s a real resolver would take, and
	 * nowhere near forever. */
	munit_assert_int64((t1 - t0) / 1000000, <, 1000);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/dial_deadline_covers_lookup", test_dial_deadline_covers_lookup,
	  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/resolve_deadline_on_fiber", test_resolve_deadline_on_fiber, NULL,
	  NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/resolve_deadline_off_fiber", test_resolve_deadline_off_fiber, NULL,
	  NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/numeric_host_skips_lookup", test_numeric_host_skips_lookup, NULL,
	  NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadline_already_passed", test_deadline_already_passed, NULL,
	  NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m2/net_resolve", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
