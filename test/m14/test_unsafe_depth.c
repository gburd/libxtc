/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/m14/test_unsafe_depth.c
 *	Phase 2a of the preemption plan: the
 *	async-signal-unsafe-region depth counter.  The preemption timer
 *	(Phase 2b) will consult it so a signal-context involuntary yield
 *	never fires inside malloc/free or a latch's internal lock.  This
 *	test proves the counter is 0 in ordinary code and > 0 across an
 *	allocator call, and nests correctly.
 */

#include <stdint.h>
#include <stdlib.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"       /* __os_malloc / __os_free */
#include "os_alloc.h"      /* __os_alloc_set_hook */
#include "xtc_preempt.h"
#include "preempt_int.h"    /* __xtc_unsafe_enter/leave/depth (internal) */
#include "os_sharp.h"       /* __os_env_get / __os_env_set (internal) */

/* Outside any allocator call, the unsafe depth is 0. */
static MunitResult
test_zero_at_rest(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	return MUNIT_OK;
}

/* enter/leave nests and balances. */
static MunitResult
test_nesting(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	__xtc_unsafe_enter();
	munit_assert_int(__xtc_unsafe_depth(), ==, 1);
	__xtc_unsafe_enter();
	munit_assert_int(__xtc_unsafe_depth(), ==, 2);
	__xtc_unsafe_leave();
	munit_assert_int(__xtc_unsafe_depth(), ==, 1);
	__xtc_unsafe_leave();
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	/* leave below zero is clamped, not negative. */
	__xtc_unsafe_leave();
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	return MUNIT_OK;
}

/* The allocator brackets the unsafe region: a hook that samples the
 * depth while it runs observes depth > 0 in each of the six calls, and the
 * depth is back to 0 after the call returns. */
static struct __os_alloc_hook g_real;
static int g_seen;      /* one bit per hook that ran with the depth raised */

static void
saw(int bit)
{
	if (__xtc_unsafe_depth() > 0)
		g_seen |= 1 << bit;
}

static void *
d_malloc(size_t n)
{
	saw(0);
	return g_real.malloc(n);
}

static void *
d_calloc(size_t n, size_t sz)
{
	saw(1);
	return g_real.calloc(n, sz);
}

static void *
d_realloc(void *p, size_t n)
{
	saw(2);
	return g_real.realloc(p, n);
}

static void
d_free(void *p)
{
	saw(3);
	g_real.free(p);
}

static void *
d_aligned(size_t align, size_t n)
{
	saw(4);
	return g_real.aligned(align, n);
}

static void
d_aligned_free(void *p)
{
	saw(5);
	g_real.aligned_free(p);
}

static MunitResult
test_alloc_hooks(const MunitParameter p[], void *d)
{
	const struct __os_alloc_hook h = { d_malloc, d_calloc, d_realloc,
		d_free, d_aligned, d_aligned_free };
	void *m = NULL;
	(void)p; (void)d;

	munit_assert_int(__os_alloc_get_hook(&g_real), ==, XTC_OK);
	munit_assert_int(__os_alloc_set_hook(&h), ==, XTC_OK);
	munit_assert_int(__os_malloc(64, &m), ==, XTC_OK);
	munit_assert_int(__os_realloc(m, 128, &m), ==, XTC_OK);
	__os_free(m);
	munit_assert_int(__os_calloc(4, 16, &m), ==, XTC_OK);
	__os_free(m);
	munit_assert_int(__os_aligned_alloc(64, 128, &m), ==, XTC_OK);
	__os_aligned_free(m);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	munit_assert_int(__os_alloc_set_hook(&g_real), ==, XTC_OK);
	munit_assert_int(g_seen, ==, 0x3f);
	return MUNIT_OK;
}

/* A balanced bracket: the handler is never left seeing a stuck depth. */
static MunitResult
test_alloc_balanced(const MunitParameter p[], void *d)
{
	void *m = NULL;
	int i;
	(void)p; (void)d;
	for (i = 0; i < 1000; i++) {
		munit_assert_int(__os_malloc(64, &m), ==, XTC_OK);
		munit_assert_int(__xtc_unsafe_depth(), ==, 0);  /* balanced after */
		__os_free(m);
		munit_assert_int(__xtc_unsafe_depth(), ==, 0);  /* balanced after */
	}
	return MUNIT_OK;
}

/* An __os_rwlock hold raises the depth, as an __os_mutex hold does: a
 * fiber preempted while holding one would deadlock a loop-mate that
 * blocks its OS thread on the same rwlock.  Read and write holds, and
 * the depth returns to 0 on release. */
static MunitResult
test_rwlock_hold(const MunitParameter p[], void *d)
{
	__os_rwlock_t rw;
	(void)p; (void)d;
	munit_assert_int(__os_rwlock_init(&rw), ==, XTC_OK);
	munit_assert_int(__os_rwlock_rdlock(&rw), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 1);
	munit_assert_int(__os_rwlock_rdunlock(&rw), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	munit_assert_int(__os_rwlock_wrlock(&rw), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 1);
	munit_assert_int(__os_rwlock_wrunlock(&rw), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	munit_assert_int(__os_rwlock_destroy(&rw), ==, XTC_OK);
	return MUNIT_OK;
}

/* The env lock brackets too (it is taken on fibers: xtc_fs_tmpdir, the
 * osproc PATH lookup); the hold itself is inside libc, so this checks
 * the bracket is balanced on every path (found, missing, set). */
static MunitResult
test_env_balanced(const MunitParameter p[], void *d)
{
	char buf[64];
	(void)p; (void)d;
	munit_assert_int(__os_env_set("XTC_UNSAFE_DEPTH_T", "1", 1), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	munit_assert_int(__os_env_get("XTC_UNSAFE_DEPTH_T", buf, sizeof buf),
	    ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	(void)__os_env_get("XTC_UNSAFE_DEPTH_NONE_T", buf, sizeof buf);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/zero_at_rest", test_zero_at_rest, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/rwlock_hold", test_rwlock_hold, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/env_balanced", test_env_balanced, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/nesting", test_nesting, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/alloc_hooks", test_alloc_hooks, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/alloc_balanced", test_alloc_balanced, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/m14/unsafe_depth", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
