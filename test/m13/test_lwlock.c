/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m13/test_lwlock.c -- verifies M13b lightweight lock.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"
#include "xtc_lwlock.h"
#include "xtc_exec.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

/* ----- basic acquire/release exclusive ------------------- */

static MunitResult
test_basic_exclusive(const MunitParameter p[], void *d)
{
	xtc_lwlock_t lk;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&lk, 1), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_held_by_me(&lk), ==, 0);
	munit_assert_int(xtc_lwlock_acquire(&lk, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_held_by_me(&lk), ==, 1);
	munit_assert_int(xtc_lwlock_held_by_me_in_mode(&lk, XTC_LWLOCK_EXCLUSIVE),
	    ==, 1);
	munit_assert_int(xtc_lwlock_held_by_me_in_mode(&lk, XTC_LWLOCK_SHARED),
	    ==, 0);
	xtc_lwlock_release(&lk);
	munit_assert_int(xtc_lwlock_held_by_me(&lk), ==, 0);
	xtc_lwlock_destroy(&lk);
	return MUNIT_OK;
}

/* ----- basic shared ------------------------------------- */

static MunitResult
test_basic_shared(const MunitParameter p[], void *d)
{
	xtc_lwlock_t lk;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&lk, 2), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_acquire(&lk, XTC_LWLOCK_SHARED), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_held_by_me_in_mode(&lk, XTC_LWLOCK_SHARED),
	    ==, 1);
	/* A second shared acquire should succeed without blocking. */
	munit_assert_int(xtc_lwlock_acquire(&lk, XTC_LWLOCK_SHARED), ==, XTC_OK);
	xtc_lwlock_release(&lk);
	xtc_lwlock_release(&lk);
	xtc_lwlock_destroy(&lk);
	return MUNIT_OK;
}

/* ----- conditional acquire -------------------------------- */

static MunitResult
test_conditional(const MunitParameter p[], void *d)
{
	xtc_lwlock_t lk;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&lk, 3), ==, XTC_OK);
	/* Free -> conditional EXCLUSIVE succeeds. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_EXCLUSIVE),
	    ==, XTC_OK);
	/* Held EXCLUSIVE -> another EXCLUSIVE conditional fails. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_EXCLUSIVE),
	    ==, XTC_E_AGAIN);
	/* Held EXCLUSIVE -> SHARED conditional fails. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_SHARED),
	    ==, XTC_E_AGAIN);
	xtc_lwlock_release(&lk);
	/* Now SHARED can succeed conditionally. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_SHARED),
	    ==, XTC_OK);
	/* Another shared also succeeds. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_SHARED),
	    ==, XTC_OK);
	/* But EXCLUSIVE conditional fails while shared held. */
	munit_assert_int(xtc_lwlock_try_acquire(&lk, XTC_LWLOCK_EXCLUSIVE),
	    ==, XTC_E_AGAIN);
	xtc_lwlock_release(&lk);
	xtc_lwlock_release(&lk);
	xtc_lwlock_destroy(&lk);
	return MUNIT_OK;
}

/* ----- writer blocks and is woken ---------------------- */

static xtc_lwlock_t g_lk;
static int g_writer_acquired;
static int g_writer_started;

static void *
writer_thread(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_writer_started, 1, xtc_mo_seq_cst);
	(void)xtc_lwlock_acquire(&g_lk, XTC_LWLOCK_EXCLUSIVE);
	xtc_atomic_store_i32(&g_writer_acquired, 1, xtc_mo_seq_cst);
	xtc_lwlock_release(&g_lk);
	return NULL;
}

static MunitResult
test_writer_blocks_on_reader(const MunitParameter p[], void *d)
{
	pthread_t th;
	int spins;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&g_lk, 4), ==, XTC_OK);
	xtc_atomic_store_i32(&g_writer_started, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_writer_acquired, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_lwlock_acquire(&g_lk, XTC_LWLOCK_SHARED), ==, XTC_OK);
	pthread_create(&th, NULL, writer_thread, NULL);

	/* Wait for writer to start contesting; then verify it cannot
	 * progress while we hold shared. */
	for (spins = 0; spins < 1000 &&
	     !xtc_atomic_load_i32(&g_writer_started, xtc_mo_seq_cst);
	     spins++) {
		struct timespec ts = { 0, 1 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	{ struct timespec ts = { 0, 50 * 1000 * 1000 }; nanosleep(&ts, NULL); }
	munit_assert_int(xtc_atomic_load_i32(&g_writer_acquired,
	                     xtc_mo_seq_cst),
	    ==, 0);

	xtc_lwlock_release(&g_lk);
	pthread_join(th, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_writer_acquired,
	                     xtc_mo_seq_cst),
	    ==, 1);
	xtc_lwlock_destroy(&g_lk);
	return MUNIT_OK;
}

/* ----- many shared readers concurrent --------------------- */

#define N_SHARED_THREADS 8
#define N_OPS_PER       1000

static xtc_lwlock_t g_lk2;
static int g_shared_max_concurrent;
static int g_shared_in_section;

static void
__record_max(int n)
{
	int cur_max;
	do {
		cur_max = xtc_atomic_load_i32(&g_shared_max_concurrent,
		    xtc_mo_seq_cst);
		if (n <= cur_max) return;
	} while (!xtc_atomic_cas_weak_i32(&g_shared_max_concurrent, &cur_max, n,
	    xtc_mo_seq_cst, xtc_mo_seq_cst));
}

static void *
shared_thread(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < N_OPS_PER; i++) {
		(void)xtc_lwlock_acquire(&g_lk2, XTC_LWLOCK_SHARED);
		{
			int n = xtc_atomic_fetch_add_i32(&g_shared_in_section,
			            1, xtc_mo_seq_cst) +
			    1;
			__record_max(n);
			/*
			 * Make concurrent holders provably overlap rather
			 * than relying on a fixed spin to coincide with the
			 * scheduler: until we have actually seen two threads
			 * in the section at once, wait (bounded) for a peer
			 * to join.  The bound prevents a hang if the shared
			 * path were wrongly serialising, and we only pay it
			 * during a brief warm-up (skipped once concurrency is
			 * confirmed).
			 */
			if (i < 64 &&
			    xtc_atomic_load_i32(&g_shared_max_concurrent,
			        xtc_mo_seq_cst) < 2) {
				long spin = 0;
				while (xtc_atomic_load_i32(&g_shared_in_section,
				           xtc_mo_seq_cst) < 2 &&
				    spin < 2000000L)
					spin++;
				__record_max(
				    xtc_atomic_load_i32(&g_shared_in_section,
				        xtc_mo_seq_cst));
			}
		}
		xtc_atomic_fetch_sub_i32(&g_shared_in_section, 1,
		    xtc_mo_seq_cst);
		xtc_lwlock_release(&g_lk2);
	}
	return NULL;
}

static MunitResult
test_concurrent_shared(const MunitParameter p[], void *d)
{
	pthread_t th[N_SHARED_THREADS];
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&g_lk2, 5), ==, XTC_OK);
	xtc_atomic_store_i32(&g_shared_in_section, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_shared_max_concurrent, 0, xtc_mo_seq_cst);
	for (i = 0; i < N_SHARED_THREADS; i++)
		pthread_create(&th[i], NULL, shared_thread, NULL);
	for (i = 0; i < N_SHARED_THREADS; i++) pthread_join(th[i], NULL);
	/* We should observe at least 2 concurrent shared holders during
	 * the run; failing that, our shared path is serialising
	 * unnecessarily.  On a fast CPU we typically see 4-8. */
	munit_assert_int(xtc_atomic_load_i32(&g_shared_max_concurrent,
	                     xtc_mo_seq_cst),
	    >=, 2);
	xtc_lwlock_destroy(&g_lk2);
	return MUNIT_OK;
}

/* ----- writer + readers race condition ------------------ */

static xtc_lwlock_t g_lk3;
static int          g_protected_value;
static int g_failures;
static int g_stop;

static void *
race_writer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_stop, xtc_mo_seq_cst)) {
		(void)xtc_lwlock_acquire(&g_lk3, XTC_LWLOCK_EXCLUSIVE);
		g_protected_value = 0xdead;
		g_protected_value = 0xbeef;
		xtc_lwlock_release(&g_lk3);
	}
	return NULL;
}

static void *
race_reader(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_stop, xtc_mo_seq_cst)) {
		int v;
		(void)xtc_lwlock_acquire(&g_lk3, XTC_LWLOCK_SHARED);
		v = g_protected_value;
		if (v != 0 && v != 0xbeef)
			xtc_atomic_fetch_add_i32(&g_failures, 1,
			    xtc_mo_seq_cst);
		xtc_lwlock_release(&g_lk3);
	}
	return NULL;
}

static MunitResult
test_writer_reader_race(const MunitParameter p[], void *d)
{
	pthread_t writers[2], readers[4];
	struct timespec ts;
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&g_lk3, 6), ==, XTC_OK);
	g_protected_value = 0;
	xtc_atomic_store_i32(&g_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_failures, 0, xtc_mo_seq_cst);
	for (i = 0; i < 2; i++) pthread_create(&writers[i], NULL, race_writer, NULL);
	for (i = 0; i < 4; i++) pthread_create(&readers[i], NULL, race_reader, NULL);
	ts.tv_sec = 0; ts.tv_nsec = 200 * 1000 * 1000;
	nanosleep(&ts, NULL);
	xtc_atomic_store_i32(&g_stop, 1, xtc_mo_seq_cst);
	for (i = 0; i < 2; i++) pthread_join(writers[i], NULL);
	for (i = 0; i < 4; i++) pthread_join(readers[i], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_failures, xtc_mo_seq_cst), ==,
	    0);
	xtc_lwlock_destroy(&g_lk3);
	return MUNIT_OK;
}

/* #9: optional lock-order (WITNESS) tracker detects an inversion. */
static int g_track_handler_hits;
static void
track_handler(uint16_t held, uint16_t acq, void *u)
{
	(void)held; (void)acq; (void)u;
	g_track_handler_hits++;
}
static MunitResult
test_lock_order_track(const MunitParameter p[], void *d)
{
	xtc_lwlock_t a, b;
	(void)p; (void)d;
	munit_assert_int(xtc_lwlock_init(&a, 100), ==, XTC_OK);   /* tranche 100 */
	munit_assert_int(xtc_lwlock_init(&b, 200), ==, XTC_OK);   /* tranche 200 */

	g_track_handler_hits = 0;
	xtc_lwlock_track_reset();
	xtc_lwlock_track_set_handler(track_handler, NULL);
	xtc_lwlock_track_enable(1);

	/* Establish order 100 -> 200. */
	munit_assert_int(xtc_lwlock_acquire(&a, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_acquire(&b, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	xtc_lwlock_release(&b);
	xtc_lwlock_release(&a);
	munit_assert_long(xtc_lwlock_track_violations(), ==, 0);

	/* Now the inverse order 200 -> 100: an inversion. */
	munit_assert_int(xtc_lwlock_acquire(&b, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_acquire(&a, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	xtc_lwlock_release(&a);
	xtc_lwlock_release(&b);
	munit_assert_long(xtc_lwlock_track_violations(), >=, 1);
	munit_assert_int(g_track_handler_hits, >=, 1);

	/* Disabled: no new violations even on a fresh inversion. */
	xtc_lwlock_track_enable(0);
	xtc_lwlock_track_reset();
	g_track_handler_hits = 0;
	munit_assert_int(xtc_lwlock_acquire(&b, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_acquire(&a, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	xtc_lwlock_release(&a);
	xtc_lwlock_release(&b);
	munit_assert_long(xtc_lwlock_track_violations(), ==, 0);

	xtc_lwlock_track_set_handler(NULL, NULL);
	xtc_lwlock_destroy(&a);
	xtc_lwlock_destroy(&b);
	return MUNIT_OK;
}

/* ---- kill a parked fiber waiter, then release -----------------------
 *
 * A fiber parked in xtc_lwlock_acquire is killed and the holder then
 * releases.  In 1.55.0 the resume hook unwound the killed waiter inside
 * xtc_yield with its stack waiter still linked and n_waiters still
 * counted, so the release woke a dead frame.  The victim must die and a
 * later acquire must succeed.
 */
static xtc_lwlock_t g_kl;
static xtc_loop_t  *g_kl_loop;
static int g_kl_returned;
static int          g_kl_down;
static int          g_kl_after;

static void
kl_victim(void *arg)
{
	(void)arg;
	(void)xtc_lwlock_acquire(&g_kl, XTC_LWLOCK_EXCLUSIVE);
	xtc_atomic_store_i32(&g_kl_returned, 1,
	    xtc_mo_seq_cst); /* must not be reached */
}

static void
kl_driver(void *arg)
{
	xtc_pid_t victim;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;
	int i;
	(void)arg;
	munit_assert_int(xtc_lwlock_acquire(&g_kl, XTC_LWLOCK_EXCLUSIVE), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn_monitor(g_kl_loop, kl_victim, NULL,
	    NULL, &victim, &ref), ==, XTC_OK);
	for (i = 0; i < 10; i++) xtc_yield();     /* victim parks */
	munit_assert_int(xtc_exit_pid(victim, 9), ==, XTC_OK);
	for (i = 0; i < 10; i++) xtc_yield();
	xtc_lwlock_release(&g_kl);                /* the later wake */
	g_kl_down = xtc_recv(&m, &n, 2000LL * 1000 * 1000) == XTC_OK;
	if (m != NULL) xtc_free(m);
	g_kl_after = xtc_lwlock_try_acquire(&g_kl, XTC_LWLOCK_EXCLUSIVE);
	if (g_kl_after == XTC_OK) xtc_lwlock_release(&g_kl);
}

static MunitResult
test_kill_then_release(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_kl_returned, 0, xtc_mo_seq_cst);
	g_kl_down = 0;
	g_kl_after = -999;
	munit_assert_int(xtc_lwlock_init(&g_kl, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	g_kl_loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, kl_driver, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_kl_returned, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(g_kl_down, ==, 1);
	munit_assert_int(g_kl_after, ==, XTC_OK);
	munit_assert_int(g_kl.n_waiters, ==, 0);
	munit_assert_ptr_null(g_kl.wq_head);
	xtc_lwlock_destroy(&g_kl);
	return MUNIT_OK;
}

/* ---- the held-list belongs to the fiber, not its thread -------------
 *
 * Three fibers on one loop share one thread.  A takes the lock
 * exclusive and holds it until C is done; B, which never took it, must
 * not see it as held, and its release must leave A's hold alone; C's
 * try must then fail.  With the held-list per thread, B saw A's hold and
 * its release dropped it, so C got the lock while A still held it.  The
 * fibers order themselves with flags and yields, not sleeps, so a slow
 * host (valgrind) cannot let A release before C tries.
 */
#define FH_SPINS 100000
static xtc_lwlock_t g_fh;
static int g_fh_step;        /* 1: A holds; 2: B done; 3: C done */
static int g_fh_b_held;      /* B: held_by_me while A held (want 0) */
static int g_fh_c_got;       /* C: try_acquire while A held (want 0) */
static int g_fh_a_held;      /* A after B and C: held in EXCLUSIVE (want 1) */
static int g_fh_after;       /* try_acquire after A released (want XTC_OK) */

/* Yield until g_fh_step reaches step; bounded, so a bug cannot hang. */
static void
fh_wait(int step)
{
	int i;
	for (i = 0; i < FH_SPINS && g_fh_step < step; i++)
		xtc_yield();
}

static void
fh_a(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_lwlock_acquire(&g_fh, XTC_LWLOCK_EXCLUSIVE), ==,
	    XTC_OK);
	g_fh_step = 1;
	fh_wait(3);
	g_fh_a_held = xtc_lwlock_held_by_me_in_mode(&g_fh,
	    XTC_LWLOCK_EXCLUSIVE);
	xtc_lwlock_release(&g_fh);
	g_fh_after = xtc_lwlock_try_acquire(&g_fh, XTC_LWLOCK_EXCLUSIVE);
	if (g_fh_after == XTC_OK) xtc_lwlock_release(&g_fh);
}

static void
fh_b(void *arg)
{
	(void)arg;
	fh_wait(1);
	g_fh_b_held = xtc_lwlock_held_by_me(&g_fh);
	xtc_lwlock_release(&g_fh);       /* not B's: must be a no-op */
	g_fh_step = 2;
}

static void
fh_c(void *arg)
{
	(void)arg;
	fh_wait(2);
	g_fh_c_got = xtc_lwlock_try_acquire(&g_fh, XTC_LWLOCK_EXCLUSIVE) ==
	    XTC_OK;
	if (g_fh_c_got) xtc_lwlock_release(&g_fh);
	g_fh_step = 3;
}

static MunitResult
test_fiber_holder(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;
	g_fh_step = 0;
	g_fh_b_held = -1;
	g_fh_c_got = -1;
	g_fh_a_held = -1;
	g_fh_after = -999;
	munit_assert_int(xtc_lwlock_init(&g_fh, 1), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fh_a, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fh_b, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fh_c, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_fh_step, ==, 3);
	munit_assert_int(g_fh_b_held, ==, 0);
	munit_assert_int(g_fh_c_got, ==, 0);
	munit_assert_int(g_fh_a_held, ==, 1);
	munit_assert_int(g_fh_after, ==, XTC_OK);
	/* Off a fiber the thread's own list still works. */
	munit_assert_int(xtc_lwlock_held_by_me(&g_fh), ==, 0);
	xtc_lwlock_destroy(&g_fh);
	return MUNIT_OK;
}

/* ---- the order tracker sees only the acquiring fiber's holds ---------
 *
 * No fiber takes tranche 1 then tranche 2.  C holds 1 until D has taken
 * 2, and E then takes 2 then 1.  With the held-list per thread, D's
 * acquire recorded "1 before 2" from C's hold, so E's order was reported
 * as an inversion.  Ordered with flags and yields, as above.
 */
static xtc_lwlock_t g_ft1, g_ft2;
static int g_ft_step;        /* 1: C holds 1; 2: D done; 3: C released */

static void
ft_wait(int step)
{
	int i;
	for (i = 0; i < FH_SPINS && g_ft_step < step; i++)
		xtc_yield();
}

static void
ft_c(void *arg)
{
	(void)arg;
	(void)xtc_lwlock_acquire(&g_ft1, XTC_LWLOCK_SHARED);
	g_ft_step = 1;
	ft_wait(2);
	xtc_lwlock_release(&g_ft1);
	g_ft_step = 3;
}

static void
ft_d(void *arg)
{
	(void)arg;
	ft_wait(1);
	(void)xtc_lwlock_acquire(&g_ft2, XTC_LWLOCK_SHARED);
	xtc_lwlock_release(&g_ft2);
	g_ft_step = 2;
}

static void
ft_e(void *arg)
{
	(void)arg;
	ft_wait(3);
	(void)xtc_lwlock_acquire(&g_ft2, XTC_LWLOCK_SHARED);
	(void)xtc_lwlock_acquire(&g_ft1, XTC_LWLOCK_SHARED);
	xtc_lwlock_release(&g_ft1);
	xtc_lwlock_release(&g_ft2);
}

static MunitResult
test_fiber_track(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	long viol;
	(void)p; (void)d;
	g_ft_step = 0;
	munit_assert_int(xtc_lwlock_init(&g_ft1, 1), ==, XTC_OK);
	munit_assert_int(xtc_lwlock_init(&g_ft2, 2), ==, XTC_OK);
	xtc_lwlock_track_reset();
	xtc_lwlock_track_enable(1);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ft_c, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ft_d, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ft_e, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	viol = xtc_lwlock_track_violations();
	xtc_lwlock_track_enable(0);
	xtc_lwlock_track_reset();
	munit_assert_int(g_ft_step, ==, 3);
	munit_assert_long(viol, ==, 0);
	xtc_lwlock_destroy(&g_ft1);
	xtc_lwlock_destroy(&g_ft2);
	return MUNIT_OK;
}

/* ---- a hold migrates with its fiber ----------------------------------
 *
 * A migratable fiber takes the lock, yields (a steal point), and
 * releases, until one round runs the release on a different loop than
 * the acquire.  The hold must move with the fiber: held_by_me on the
 * thief says 1, and the release there frees the lock.  With the
 * held-list per thread the thief's list lacked the entry, so the
 * release did nothing and the lock leaked.  try_acquire keeps a leak
 * from hanging the test; the rounds are bounded.
 */
#define FM_ROUNDS 400
static xtc_lwlock_t g_fm;
static int g_fm_moved;       /* a round migrated between acquire and release */
static int g_fm_held_there;  /* held_by_me on the thief (want 1) */
static int g_fm_leaked;      /* a later try_acquire failed (want 0) */
static int g_fm_done;

static void
fm_holder(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < FM_ROUNDS && !g_fm_moved; i++) {
		int id0, id1;
		if (xtc_lwlock_try_acquire(&g_fm, XTC_LWLOCK_EXCLUSIVE) !=
		    XTC_OK) {
			g_fm_leaked = 1;
			break;
		}
		id0 = xtc_exec_loop_id();
		xtc_yield();
		id1 = xtc_exec_loop_id();
		if (id0 != id1) {
			g_fm_moved = 1;
			g_fm_held_there = xtc_lwlock_held_by_me(&g_fm);
		}
		xtc_lwlock_release(&g_fm);
	}
	if (g_fm_moved && xtc_lwlock_try_acquire(&g_fm,
	    XTC_LWLOCK_EXCLUSIVE) != XTC_OK)
		g_fm_leaked = 1;
	else if (g_fm_moved)
		xtc_lwlock_release(&g_fm);
	xtc_atomic_store_i32(&g_fm_done, 1, xtc_mo_release);
}

/* Keeps loop 0 busy so the idle loop steals the holder. */
static void
fm_filler(void *arg)
{
	int i;
	volatile unsigned long spin = 0;
	(void)arg;
	for (i = 0; i < 4000 && !xtc_atomic_load_i32(&g_fm_done,
	    xtc_mo_acquire); i++) {
		unsigned long j;
		for (j = 0; j < 20000UL; j++) spin += j;
		xtc_yield();
	}
	(void)spin;
}

static MunitResult
test_fiber_migrate(const MunitParameter p[], void *d)
{
	xtc_exec_t *e = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	int i;
	(void)p; (void)d;
	g_fm_moved = 0;
	g_fm_held_there = -1;
	g_fm_leaked = 0;
	xtc_atomic_store_i32(&g_fm_done, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_lwlock_init(&g_fm, 1), ==, XTC_OK);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e), ==, XTC_OK);
	xtc_exec_set_eager_rebalance(e, 1);
	o.migratable = 1;
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), fm_holder, NULL,
	    &o, NULL), ==, XTC_OK);
	for (i = 0; i < 8; i++)
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), fm_filler,
		    NULL, &o, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	xtc_exec_destroy(e);
	xtc_lwlock_destroy(&g_fm);
	if (!g_fm_moved && !g_fm_leaked)
		return MUNIT_SKIP;           /* no steal this run: nothing shown */
	munit_assert_int(g_fm_leaked, ==, 0);
	munit_assert_int(g_fm_held_there, ==, 1);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/basic_exclusive",        test_basic_exclusive,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/basic_shared",           test_basic_shared,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/conditional",            test_conditional,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/writer_blocks_on_reader",test_writer_blocks_on_reader,NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/concurrent_shared",      test_concurrent_shared,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/writer_reader_race",     test_writer_reader_race,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lock_order_track",       test_lock_order_track,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/kill_then_release",      test_kill_then_release,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_holder",           test_fiber_holder,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_track",            test_fiber_track,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_migrate",          test_fiber_migrate,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m13/lwlock", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
