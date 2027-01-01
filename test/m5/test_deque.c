/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m5/test_deque.c -- verifies M5_CLAIMS.md Dq1-Dq5.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "deque.h"

/* [Dq1] basic round-trip. */
static MunitResult
test_basic(const MunitParameter p[], void *d)
{
	xtc_deque_t q;
	int x = 42;
	(void)p; (void)d;
	xtc_deque_init(&q);
	munit_assert_int64(xtc_deque_len(&q), ==, 0);
	munit_assert_int(xtc_deque_push(&q, &x), ==, XTC_OK);
	munit_assert_int64(xtc_deque_len(&q), ==, 1);
	munit_assert_ptr(xtc_deque_pop(&q), ==, &x);
	munit_assert_int64(xtc_deque_len(&q), ==, 0);
	munit_assert_ptr(xtc_deque_pop(&q), ==, NULL);
	return MUNIT_OK;
}

/* [Dq2] LIFO order on owner side. */
static MunitResult
test_lifo(const MunitParameter p[], void *d)
{
	xtc_deque_t q;
	int items[8], i;
	(void)p; (void)d;
	xtc_deque_init(&q);
	for (i = 0; i < 8; i++) {
		items[i] = i;
		munit_assert_int(xtc_deque_push(&q, &items[i]), ==, XTC_OK);
	}
	for (i = 7; i >= 0; i--)
		munit_assert_ptr(xtc_deque_pop(&q), ==, &items[i]);
	return MUNIT_OK;
}

/* [Dq3] thief sees FIFO order. */
static MunitResult
test_thief_fifo(const MunitParameter p[], void *d)
{
	xtc_deque_t q;
	int items[8], i;
	(void)p; (void)d;
	xtc_deque_init(&q);
	for (i = 0; i < 8; i++) {
		items[i] = i;
		munit_assert_int(xtc_deque_push(&q, &items[i]), ==, XTC_OK);
	}
	for (i = 0; i < 8; i++)
		munit_assert_ptr(xtc_deque_steal(&q), ==, &items[i]);
	return MUNIT_OK;
}

/* [Dq5] capacity overflow returns AGAIN. */
static MunitResult
test_overflow(const MunitParameter p[], void *d)
{
	xtc_deque_t q;
	static int items[XTC_DEQUE_CAP + 4];
	int i, rc;
	(void)p; (void)d;
	xtc_deque_init(&q);
	for (i = 0; i < XTC_DEQUE_CAP; i++) {
		items[i] = i;
		munit_assert_int(xtc_deque_push(&q, &items[i]), ==, XTC_OK);
	}
	rc = xtc_deque_push(&q, &items[XTC_DEQUE_CAP]);
	munit_assert_int(rc, ==, XTC_E_AGAIN);
	return MUNIT_OK;
}

/* [Dq4] no double-take under owner-pop vs thief-steal. */
#define DQ4_ITEMS 200
#define DQ4_THIEVES 4
struct dq4 {
	xtc_deque_t *q;
	int *seen;
	int *counts;
	int idx;
};

static void *
dq4_thief(void *arg)
{
	struct dq4 *c = arg;
	for (;;) {
		void *p = xtc_deque_steal(c->q);
		if (p == NULL) {
			/* Try a few more spins before giving up -- owner may
			 * still be producing. */
			int i;
			for (i = 0; i < 100; i++) {
				p = xtc_deque_steal(c->q);
				if (p != NULL) break;
			}
			if (p == NULL) break;
		}
		{
			int idx = (int)(intptr_t)p - 1;
			int prev = xtc_atomic_fetch_add_i32(&c->seen[idx], 1,
			    xtc_mo_relaxed);
			(void)prev;
		}
		c->counts[c->idx]++;
	}
	return NULL;
}

static MunitResult
test_no_double_take(const MunitParameter p[], void *d)
{
	xtc_deque_t q;
	pthread_t thieves[DQ4_THIEVES];
	struct dq4 ctxs[DQ4_THIEVES];
	int counts[DQ4_THIEVES] = {0};
	int *seen;
	int i, total_taken = 0, owner_took = 0;
	(void)p; (void)d;

	seen = calloc(DQ4_ITEMS, sizeof *seen);
	munit_assert_not_null(seen);
	xtc_deque_init(&q);

	/* Push first to give thieves something to chase.
	 * The deque convention is "non-NULL pointers only"; item 0 would
	 * push NULL and break the steal-on-empty contract.  Use 1-based
	 * indices, then subtract 1 on the receive side. */
	for (i = 0; i < DQ4_ITEMS; i++)
		munit_assert_int(xtc_deque_push(&q, (void *)(intptr_t)(i + 1)),
		    ==, XTC_OK);

	/* Start thieves. */
	for (i = 0; i < DQ4_THIEVES; i++) {
		ctxs[i].q = &q; ctxs[i].seen = seen;
		ctxs[i].counts = counts; ctxs[i].idx = i;
		munit_assert_int(pthread_create(&thieves[i], NULL, dq4_thief, &ctxs[i]),
		    ==, 0);
	}

	/* Owner pops what thieves haven't stolen. */
	for (;;) {
		void *p = xtc_deque_pop(&q);
		if (p == NULL) break;
		{
			int idx = (int)(intptr_t)p - 1;
			(void)xtc_atomic_fetch_add_i32(&seen[idx], 1,
			    xtc_mo_relaxed);
			owner_took++;
		}
	}
	for (i = 0; i < DQ4_THIEVES; i++)
		pthread_join(thieves[i], NULL);

	for (i = 0; i < DQ4_THIEVES; i++) total_taken += counts[i];
	total_taken += owner_took;

	/* Every item taken exactly once. */
	munit_assert_int(total_taken, ==, DQ4_ITEMS);
	for (i = 0; i < DQ4_ITEMS; i++)
		munit_assert_int((int)xtc_atomic_load_i32(&seen[i],
		                     xtc_mo_relaxed),
		    ==, 1);
	free((void *)seen);
	return MUNIT_OK;
}

/*
 * [Dq6] the fence in xtc_deque_pop.  Without it the owner's store to
 * bottom can pass its load of top, and the owner and a thief both take
 * one item; neither ThreadSanitizer nor CBMC models that.  The owner
 * pushes two and pops two: a lone item is settled by the CAS on top, so
 * it cannot show the fault.  It needs a second CPU to run a thief on.
 * NB: only the owner calls pop, and the run queue calls xtc_deque_take
 * instead, which this does not test.
 */
#define DQ6_ITEMS   1000000
#define DQ6_THIEVES 3
static xtc_deque_t g_dq6;
static int g_dq6_taken[DQ6_ITEMS + 1];
static int g_dq6_stop;

static void
dq6_took(void *v)
{
	(void)xtc_atomic_fetch_add_i32(&g_dq6_taken[(intptr_t)v], 1,
	    xtc_mo_relaxed);
}

static void *
dq6_thief(void *arg)
{
	void *v;

	(void)arg;
	while (!xtc_atomic_load_i32(&g_dq6_stop, xtc_mo_relaxed))
		if ((v = xtc_deque_steal(&g_dq6)) != NULL)
			dq6_took(v);
	return NULL;
}

static MunitResult
test_pop_vs_steal(const MunitParameter p[], void *d)
{
	pthread_t th[DQ6_THIEVES];
	int i, k, twice = 0, lost = 0;
	void *v;

	(void)p; (void)d;
	xtc_deque_init(&g_dq6);
	for (k = 0; k < DQ6_THIEVES; k++)
		munit_assert_int(pthread_create(&th[k], NULL, dq6_thief, NULL),
		    ==, 0);
	for (i = 1; i < DQ6_ITEMS; i += 2) {
		munit_assert_int(xtc_deque_push(&g_dq6, (void *)(intptr_t)i),
		    ==, XTC_OK);
		munit_assert_int(xtc_deque_push(&g_dq6,
		    (void *)(intptr_t)(i + 1)), ==, XTC_OK);
		for (k = 0; k < 2; k++)
			if ((v = xtc_deque_pop(&g_dq6)) != NULL)
				dq6_took(v);
	}
	xtc_atomic_store_i32(&g_dq6_stop, 1, xtc_mo_relaxed);
	for (k = 0; k < DQ6_THIEVES; k++)
		pthread_join(th[k], NULL);
	while ((v = xtc_deque_pop(&g_dq6)) != NULL)
		dq6_took(v);
	for (i = 1; i <= DQ6_ITEMS; i++) {
		twice += g_dq6_taken[i] > 1;
		lost += g_dq6_taken[i] == 0;
	}
	munit_logf(MUNIT_LOG_INFO, "%d items: %d taken twice, %d lost",
	    DQ6_ITEMS, twice, lost);
	munit_assert_int(twice, ==, 0);
	munit_assert_int(lost, ==, 0);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/Dq1_basic",        test_basic,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Dq2_lifo",         test_lifo,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Dq3_thief_fifo",   test_thief_fifo,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Dq4_no_double_take",test_no_double_take,NULL,NULL,MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Dq5_overflow",     test_overflow,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Dq6_pop_vs_steal", test_pop_vs_steal,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m5/deque", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
