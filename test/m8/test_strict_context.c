/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m8/test_strict_context.c -- the XTC_STRICT_CONTEXT report
 * (src/inc/xtc_int.h, src/ptc/log.c).
 *
 * In a build with the option (configure --enable-strict-context, or
 * --enable-diagnostic), a call made where its @context tag does not
 * allow it logs one WARN line through the default logger, once per call
 * site, and still returns the 2.x code.  In a default build nothing is
 * logged.  Both runs use the same program: the build says which of the
 * two the test asserts.
 */

#include <stdint.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"
#include "xtc_log.h"
#include "xtc_loop.h"
#include "xtc_pdict.h"
#include "xtc_proc.h"
#include "xtc_sync.h"

static char g_buf[16384];
static size_t g_n;

/* The test's logger sink: append every drained line to g_buf. */
static int
sink(void *user, xtc_log_level_t lvl, const char *line, size_t len)
{
	(void)user;
	(void)lvl;
	if (g_n + len < sizeof g_buf) {
		memcpy(g_buf + g_n, line, len);
		g_n += len;
		g_buf[g_n] = '\0';
	}
	return 0;
}

/* Install a capturing default logger; the caller drains and destroys it. */
static xtc_log_t *
logger_on(void)
{
	xtc_log_opts_t o = XTC_LOG_OPTS_INIT;
	xtc_log_t *log = NULL;

	o.sink = sink;
	o.sink_fd = -1;
	o.floor = XTC_LOG_DEBUG;
	munit_assert_int(xtc_log_create(&o, &log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(log), ==, XTC_OK);
	g_n = 0;
	g_buf[0] = '\0';
	return log;
}

static void
logger_off(xtc_log_t *log)
{
	(void)xtc_log_drain(log);
	munit_assert_int(xtc_log_set_default(NULL), ==, XTC_OK);
	xtc_log_destroy(log);
}

/* How many times `needle` occurs in the captured lines. */
static int
count(const char *needle)
{
	const char *p = g_buf;
	int n = 0;

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += strlen(needle);
	}
	return n;
}

/* Three PROC calls off a proc: XTC_E_STATE, logged or not. */
static void
three_off_proc(void)
{
	void *v = NULL;

	munit_assert_int(xtc_proc_sleep(1000), ==, XTC_E_STATE);
	munit_assert_int(xtc_pdict_get("k", &v), ==, XTC_E_STATE);
	munit_assert_int(xtc_demonitor(1, 0), ==, XTC_E_STATE);
}

static void (*volatile g_three)(void) = three_off_proc;

/*
 * Each off-context call logs one line naming the call and its tag, a
 * second call from the same site logs nothing more, and a default build
 * logs nothing at all.
 */
static MunitResult
test_refusals(const MunitParameter p[], void *d)
{
	xtc_log_t *log;
	int i;

	(void)p;
	(void)d;
	log = logger_on();
	/* Through a volatile pointer, so the compiler cannot unroll the
	 * loop into two copies of each call: a site is a return address. */
	for (i = 0; i < 2; i++)
		g_three();
	(void)xtc_log_drain(log);
#if defined(XTC_STRICT_CONTEXT)
	munit_assert_int(count("xtc strict-context: "), ==, 3);
	munit_assert_int(count("xtc_proc_sleep refused a call outside "
	    "@context PROC"), ==, 1);
	munit_assert_int(count("xtc_pdict_get refused a call outside "
	    "@context PROC"), ==, 1);
	munit_assert_int(count("xtc_demonitor refused a call outside "
	    "@context PROC"), ==, 1);
	munit_assert_int(count("@context PROC (from "), ==, 3);
	munit_assert_int(count("): XTC_E_STATE"), ==, 3);
#else
	munit_assert_int(count("strict-context"), ==, 0);
	munit_assert_size(g_n, ==, 0);
#endif
	logger_off(log);
	return MUNIT_OK;
}

/* The step task below: a FIBER wait made on the loop thread, outside a
 * fiber.  A signalled notify returns at once, so only the timed wait on
 * an unsignalled one reaches the blocking path. */
static xtc_notify_t *g_notify;
static int g_rc = 1;

static int
step_waits(xtc_task_t *self, void *user)
{
	(void)self;
	(void)user;
	g_rc = xtc_notify_wait(g_notify, 1000000);
	return XTC_TASK_DONE;
}

/*
 * A FIBER call that blocks a loop thread outside any fiber logs that
 * it did; the same wait on a plain thread (the tag's fallback) logs
 * nothing.
 */
static MunitResult
test_blocks_loop(const MunitParameter p[], void *d)
{
	xtc_log_t *log;
	xtc_loop_t *loop = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(NULL, &g_notify), ==, XTC_OK);
	log = logger_on();
	munit_assert_int(xtc_notify_wait(g_notify, 1000000), ==, XTC_E_TIMEDOUT);
	(void)xtc_log_drain(log);
	munit_assert_int(count("strict-context"), ==, 0);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, step_waits, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_rc, ==, XTC_E_TIMEDOUT);
	(void)xtc_log_drain(log);
#if defined(XTC_STRICT_CONTEXT)
	munit_assert_int(count("xtc_notify_wait (@context FIBER) blocked a "
	    "loop thread outside a fiber"), ==, 1);
#else
	munit_assert_int(count("strict-context"), ==, 0);
#endif
	logger_off(log);
	xtc_loop_destroy(loop);
	xtc_notify_destroy(g_notify);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/refusals", test_refusals, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/blocks_loop", test_blocks_loop, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = { "/m8/strict_context", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
