/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_isolated.c
 *	Memory-isolation tier (a): an isolated worker is a separate OS
 *	process (real MMU isolation) reached by a framed request/reply
 *	over its control socket.  Spawns an upper-casing worker and
 *	round-trips a request through xtc_osproc_call / xtc_osproc_serve.
 */

#include "munit.h"

#include "xtc.h"

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

#if defined(_WIN32)
static MunitResult
test_isolated(const MunitParameter p[], void *d)
{ (void)p; (void)d; return MUNIT_SKIP; }
#else

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_osproc.h"
#include "xtc_int.h"
#include "proc_int.h" /* __xtc_proc_self_loop */

/* Child side: upper-case each request frame. */
static int
upcase_handler(const void *req, size_t rl, void **reply, size_t *reply_len,
               void *arg)
{
	char *r;
	size_t i;
	(void)arg;
	r = malloc(rl ? rl : 1);
	if (r == NULL) return XTC_E_NOMEM;
	for (i = 0; i < rl; i++) {
		char c = ((const char *)req)[i];
		r[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
	}
	*reply = r;
	*reply_len = rl;
	/* "slow" is answered after the caller has stopped waiting. */
	if (rl == 4 && memcmp(req, "slow", 4) == 0)
		(void)xtc_thrd_sleep_ns(300LL * 1000 * 1000);
	return XTC_OK;
}

static int
worker_main(int ctrl_fd, void *arg)
{
	(void)arg;
	return xtc_osproc_serve(ctrl_fd, upcase_handler, NULL) == XTC_OK ? 0 : 1;
}

static int g_result;   /* 1 = ok, negative = failure code */

static void
driver(void *arg)
{
	xtc_osproc_t *p = NULL;
	void  *reply = NULL;
	size_t reply_len = 0;
	int    rc;
	(void)arg;

	if (xtc_osproc_isolated_spawn("upcase", worker_main, NULL, &p) != XTC_OK) {
		g_result = -1;
		return;
	}
	rc = xtc_osproc_call(p, "hello", 5, &reply, &reply_len, 4096,
	    2000LL * 1000 * 1000);
	if (rc == XTC_OK && reply_len == 5 && reply != NULL &&
	    memcmp(reply, "HELLO", 5) == 0)
		g_result = 1;
	else
		g_result = -2;
	if (reply != NULL) __os_free(reply);
	reply = NULL;
	if (g_result == 1 && xtc_osproc_call(p, "slow", 4, &reply, &reply_len,
	    4096, 20LL * 1000 * 1000) != V3_RUNOUT) /* 3.0: xtc_osproc_call */
		g_result = -3;
	if (reply != NULL) __os_free(reply);

	(void)xtc_osproc_signal(p, SIGTERM);
	(void)xtc_osproc_wait(p, NULL, 1000LL * 1000 * 1000);
	xtc_osproc_destroy(p);
}

/*
 * A call that stopped waiting ends the handle's use for calls.  Through
 * 2026.12.31 the call after a timeout sent its request and then took the
 * next frame, which was the earlier request's reply: XTC_OK with someone
 * else's answer.  The same for a caller killed in its wait, and for a
 * reply over max_reply, whose bytes stay in the socket.  A failed call
 * clears both outputs, so its caller may free the reply whatever it held
 * before.
 */
struct after {
	xtc_osproc_t *p;
	int rc[3];        /* the slow call, the next, and one after that */
	int dirty;        /* failed calls that left an output as it was */
	int killed_rc;    /* the call after one whose caller was killed */
	int range_rc[2];  /* a call whose reply is too long, and the next */
};

static int
after_call(struct after *a, const char *req, size_t max_reply, int64_t wait_ns)
{
	char was;
	void *reply = &was;
	size_t n = 99;
	int rc;

	rc = xtc_osproc_call(a->p, req, 4, &reply, &n, max_reply, wait_ns);
	if (rc == XTC_OK)
		__os_free(reply);
	else
		a->dirty += reply != NULL || n != 0;
	return rc;
}

static void
after_victim(void *arg)
{
	void *reply = NULL;
	size_t n = 0;

	(void)xtc_osproc_call(((struct after *)arg)->p, "slow", 4, &reply, &n,
	    4096, XTC_FOREVER);
	__os_free(reply);
}

static void
after_end(struct after *a)
{
	(void)xtc_osproc_signal(a->p, SIGKILL);
	(void)xtc_osproc_wait(a->p, NULL, 1000LL * 1000 * 1000);
	xtc_osproc_destroy(a->p);
}

static void
after_driver(void *arg)
{
	struct after *a = arg;
	xtc_pid_t v;
	int i;

	a->rc[0] = after_call(a, "slow", 4096, 20LL * 1000 * 1000);
	(void)xtc_proc_sleep(500LL * 1000 * 1000); /* its reply arrives */
	a->rc[1] = after_call(a, "next", 4096, 2000LL * 1000 * 1000);
	a->rc[2] = after_call(a, "next", 4096, 2000LL * 1000 * 1000);
	after_end(a);

	if (xtc_osproc_isolated_spawn("upcase", worker_main, NULL, &a->p) !=
	    XTC_OK)
		return;
	for (i = 0; i < 2; i++)
		a->range_rc[i] = after_call(a, "next", i == 0 ? 2 : 4096,
		    2000LL * 1000 * 1000);
	after_end(a);

	if (xtc_osproc_isolated_spawn("upcase", worker_main, NULL, &a->p) !=
	    XTC_OK)
		return;
	(void)xtc_proc_spawn(__xtc_proc_self_loop(NULL), after_victim, a, NULL,
	    &v);
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	(void)xtc_exit_pid(v, 1);
	(void)xtc_proc_sleep(500LL * 1000 * 1000);
	a->killed_rc = after_call(a, "next", 4096, 2000LL * 1000 * 1000);
	after_end(a);
}

static MunitResult
test_call_after_timeout(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct after a;

	(void)p;
	(void)d;
	memset(&a, 0, sizeof a);
	a.killed_rc = 1;
	munit_assert_int(xtc_osproc_isolated_spawn("upcase", worker_main, NULL,
	    &a.p), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, after_driver, &a, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(a.rc[0], ==, V3_RUNOUT);
	munit_assert_int(a.rc[1], ==, XTC_E_STATE);
	munit_assert_int(a.rc[2], ==, XTC_E_STATE);
	munit_assert_int(a.killed_rc, ==, XTC_E_STATE);
	munit_assert_int(a.range_rc[0], ==, XTC_E_RANGE);
	munit_assert_int(a.range_rc[1], ==, XTC_E_STATE);
	munit_assert_int(a.dirty, ==, 0);
	return MUNIT_OK;
}

/*
 * The timeout bounds the send too: a request larger than the socket's
 * buffer to a worker that does not read.  Through 2026.12.31 the call
 * waited until the worker died, which here the worker does after 5 s.
 */
static int
deaf_main(int ctrl_fd, void *arg)
{
	(void)ctrl_fd;
	(void)arg;
	(void)xtc_thrd_sleep_ns(5LL * 1000 * 1000 * 1000);
	return 0;
}

static int g_deaf_rc;
static int64_t g_deaf_ns;

static void
deaf_driver(void *arg)
{
	static char big[1 << 20];
	xtc_osproc_t *p = NULL;
	void *reply = NULL;
	size_t n = 0;

	(void)arg;
	if ((g_deaf_rc = xtc_osproc_isolated_spawn("deaf", deaf_main, NULL,
	         &p)) != XTC_OK)
		return;
	g_deaf_ns = xtc_clock_mono();
	g_deaf_rc = xtc_osproc_call(p, big, sizeof big, &reply, &n, 4096,
	    100LL * 1000 * 1000);
	g_deaf_ns = xtc_clock_mono() - g_deaf_ns;
	__os_free(reply);
	(void)xtc_osproc_signal(p, SIGKILL);
	(void)xtc_osproc_wait(p, NULL, 1000LL * 1000 * 1000);
	xtc_osproc_destroy(p);
}

static MunitResult
test_call_timeout_covers_send(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, deaf_driver, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_deaf_rc, ==, V3_RUNOUT);
	munit_assert_int64(g_deaf_ns, <, 3000LL * 1000 * 1000);
	/* The same off a fiber, where the wait is poll(2). */
	deaf_driver(NULL);
	munit_assert_int(g_deaf_rc, ==, V3_RUNOUT);
	munit_assert_int64(g_deaf_ns, <, 3000LL * 1000 * 1000);
	return MUNIT_OK;
}

static MunitResult
test_isolated(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;
	g_result = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, driver, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_result, ==, 1);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}
#endif

static MunitTest tests[] = {
	{ "/request_reply", test_isolated, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/call_after_timeout", test_call_after_timeout, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/call_timeout_covers_send", test_call_timeout_covers_send, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10/isolated", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
