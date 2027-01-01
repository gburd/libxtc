/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m13/test_lockmgr.c -- verifies M13c lock manager.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_lockmgr.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_int.h"

/* Conflict matrix sanity check via the public API. */
static MunitResult
test_modes(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	const char *obj = "obj";
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);

	/* l1 takes S, l2 also takes S -- should both succeed. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_S, 0), ==, XTC_OK);

	/* l1 wants X -- should fail NOWAIT (l2 holds S). */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_X, 0), ==, XTC_E_AGAIN);

	munit_assert_int(xtc_lock_release_all(m, l1), >, 0);
	munit_assert_int(xtc_lock_release_all(m, l2), >, 0);

	/* Now l1 can take X. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_X, 0), ==, XTC_OK);
	/* l2 wants any S/IS/IX/X -- all should fail NOWAIT. */
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_S, 0), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_IS, 0), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_X, 0), ==, XTC_E_AGAIN);

	(void)xtc_lockmgr_id_free(m, l1);
	(void)xtc_lockmgr_id_free(m, l2);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* Two threads contending: one acquires X, the other waits, the
 * first releases, the second proceeds. */
static xtc_lockmgr_t *g_mgr;
static int g_thread_got_lock;

static void *
contender(void *arg)
{
	xtc_locker_t l = *(xtc_locker_t *)arg;
	int rc = xtc_lock_get(g_mgr, l, "k", 1, XTC_LOCK_X, 5LL * 1000 * 1000 * 1000);
	if (rc == XTC_OK)
		xtc_atomic_store_i32(&g_thread_got_lock, 1, xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_wait_grant(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	pthread_t th;
	struct timespec ts = { 0, 50 * 1000 * 1000 };  /* 50ms */
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &g_mgr), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_mgr, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_mgr, &l2), ==, XTC_OK);

	munit_assert_int(xtc_lock_get(g_mgr, l1, "k", 1, XTC_LOCK_X, 0), ==, XTC_OK);
	xtc_atomic_store_i32(&g_thread_got_lock, 0, xtc_mo_seq_cst);

	pthread_create(&th, NULL, contender, &l2);
	(void)nanosleep(&ts, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_thread_got_lock,
	                     xtc_mo_seq_cst),
	    ==, 0);

	(void)xtc_lock_release_all(g_mgr, l1);
	pthread_join(th, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_thread_got_lock,
	                     xtc_mo_seq_cst),
	    ==, 1);

	(void)xtc_lockmgr_id_free(g_mgr, l1);
	(void)xtc_lockmgr_id_free(g_mgr, l2);
	xtc_lockmgr_destroy(g_mgr);
	return MUNIT_OK;
}

/* Deadlock: l1 holds A, l2 holds B; l1 waits for B, l2 waits for A.
 * Detector should kill one of them. */
static xtc_lockmgr_t *g_dl_mgr;
static int g_t1_rc;
static int g_t2_rc;

static void *
dl_t1(void *arg)
{
	xtc_locker_t l = *(xtc_locker_t *)arg;
	(void)xtc_lock_get(g_dl_mgr, l, "A", 1, XTC_LOCK_X, 0);
	{ struct timespec ts = { 0, 100 * 1000 * 1000 }; nanosleep(&ts, NULL); }
	xtc_atomic_store_i32(&g_t1_rc,
	    xtc_lock_get(g_dl_mgr, l, "B", 1, XTC_LOCK_X,
	        5LL * 1000 * 1000 * 1000),
	    xtc_mo_seq_cst);
	return NULL;
}
static void *
dl_t2(void *arg)
{
	xtc_locker_t l = *(xtc_locker_t *)arg;
	(void)xtc_lock_get(g_dl_mgr, l, "B", 1, XTC_LOCK_X, 0);
	{ struct timespec ts = { 0, 100 * 1000 * 1000 }; nanosleep(&ts, NULL); }
	xtc_atomic_store_i32(&g_t2_rc,
	    xtc_lock_get(g_dl_mgr, l, "A", 1, XTC_LOCK_X,
	        5LL * 1000 * 1000 * 1000),
	    xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_deadlock(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	pthread_t th1, th2;
	int t1, t2;
	(void)p; (void)d;

	o.detect_mode = XTC_LOCK_DETECT_PERIODIC;
	o.detect_interval_ns = 50LL * 1000 * 1000;     /* 50ms */
	munit_assert_int(xtc_lockmgr_create(&o, &g_dl_mgr), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_dl_mgr, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_dl_mgr, &l2), ==, XTC_OK);

	xtc_atomic_store_i32(&g_t1_rc, XTC_OK, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_t2_rc, XTC_OK, xtc_mo_seq_cst);

	pthread_create(&th1, NULL, dl_t1, &l1);
	pthread_create(&th2, NULL, dl_t2, &l2);
	pthread_join(th1, NULL);
	pthread_join(th2, NULL);

	t1 = xtc_atomic_load_i32(&g_t1_rc, xtc_mo_seq_cst);
	t2 = xtc_atomic_load_i32(&g_t2_rc, xtc_mo_seq_cst);

	/* Exactly one of them should be killed by the detector. */
	munit_assert_true(t1 == XTC_E_DEADLK || t2 == XTC_E_DEADLK);
	/* The other got the lock or never tried. */
	munit_assert_true(t1 != XTC_E_AGAIN && t2 != XTC_E_AGAIN);

	(void)xtc_lockmgr_id_free(g_dl_mgr, l1);
	(void)xtc_lockmgr_id_free(g_dl_mgr, l2);
	xtc_lockmgr_destroy(g_dl_mgr);
	return MUNIT_OK;
}

/* M13c-parity: 9-mode matrix.  Verify each new mode at least once. */
static MunitResult
test_9_modes(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	const char *obj = "row";
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);

	/* IS + IS compatible. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_IS, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_IS, 0), ==, XTC_OK);
	(void)xtc_lock_release_all(m, l1);
	(void)xtc_lock_release_all(m, l2);

	/* IWR conflicts with S. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_S,   0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_IWR, 0), ==, XTC_E_AGAIN);
	(void)xtc_lock_release_all(m, l1);

	/* RU compatible with S. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_S,  0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, obj, 3, XTC_LOCK_RU, 0), ==, XTC_OK);
	(void)xtc_lock_release_all(m, l1);
	(void)xtc_lock_release_all(m, l2);

	/* WAIT mode is not get'able. */
	munit_assert_int(xtc_lock_get(m, l1, obj, 3, XTC_LOCK_WAIT, 0), ==, XTC_E_INVAL);

	(void)xtc_lockmgr_id_free(m, l1);
	(void)xtc_lockmgr_id_free(m, l2);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* Custom 3-mode matrix. */
static MunitResult
test_custom_matrix(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	static const uint8_t custom[3 * 3] = {
		0, 0, 0,
		0, 0, 1,
		0, 1, 1
	};
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	o.conflicts = custom;
	o.n_modes   = 3;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);

	munit_assert_int(xtc_lock_get(m, l1, "k", 1, 1, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, "k", 1, 1, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l1, "k", 1, 2, 0), ==, XTC_E_AGAIN);

	(void)xtc_lockmgr_id_free(m, l1);
	(void)xtc_lockmgr_id_free(m, l2);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

static MunitResult
test_upgrade_downgrade(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);

	munit_assert_int(xtc_lock_get(m, l1, "k", 1, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_upgrade(m, l1, "k", 1, XTC_LOCK_X), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, "k", 1, XTC_LOCK_S, 0), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_lock_downgrade(m, l1, "k", 1, XTC_LOCK_S), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, "k", 1, XTC_LOCK_S, 0), ==, XTC_OK);

	(void)xtc_lockmgr_id_free(m, l1);
	(void)xtc_lockmgr_id_free(m, l2);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

static MunitResult
test_lock_vec(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1;
	xtc_lock_req_t reqs[3];
	int executed = 0;
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);

	memset(reqs, 0, sizeof reqs);
	reqs[0].op = XTC_LOCK_OP_GET; reqs[0].mode = XTC_LOCK_S;
	reqs[0].obj = "a"; reqs[0].obj_size = 1;
	reqs[1].op = XTC_LOCK_OP_GET; reqs[1].mode = XTC_LOCK_S;
	reqs[1].obj = "b"; reqs[1].obj_size = 1;
	reqs[2].op = XTC_LOCK_OP_GET; reqs[2].mode = XTC_LOCK_X;
	reqs[2].obj = "c"; reqs[2].obj_size = 1;
	munit_assert_int(xtc_lock_vec(m, l1, reqs, 3, &executed), ==, XTC_OK);
	munit_assert_int(executed, ==, 3);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 3);

	memset(reqs, 0, sizeof reqs);
	reqs[0].op = XTC_LOCK_OP_PUT_ALL;
	munit_assert_int(xtc_lock_vec(m, l1, reqs, 1, &executed), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 0);

	(void)xtc_lockmgr_id_free(m, l1);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* PLAN 19.27.5: xtc_lock_vec rolls back on failure.  The probe: locker
 * b holds B; locker a vecs GET A, GET B with NOWAIT.  The second GET
 * would block, so the call must fail AND leave a holding nothing --
 * before the fix it returned AGAIN with executed=1 and A still held. */
static MunitResult
test_lock_vec_rollback(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t a, b;
	xtc_lock_req_t r[4];
	int ex = -1;
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &a), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &b), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, b, "B", 1, XTC_LOCK_X, 0), ==, XTC_OK);

	/* 1. GET-only vector: all-or-none. */
	memset(r, 0, sizeof r);
	r[0].op = XTC_LOCK_OP_GET; r[0].obj = "A"; r[0].obj_size = 1;
	r[0].mode = XTC_LOCK_X;
	r[1].op = XTC_LOCK_OP_GET; r[1].obj = "B"; r[1].obj_size = 1;
	r[1].mode = XTC_LOCK_X;
	munit_assert_int(xtc_lock_vec(m, a, r, 2, &ex), ==, XTC_E_AGAIN);
	munit_assert_int(ex, ==, 0);
	munit_assert_int(xtc_lock_put(m, a, "A", 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 1);          /* b's B only */
	/* A is free for anyone. */
	munit_assert_int(xtc_lock_get(m, b, "A", 1, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(m, b, "A", 1), ==, XTC_OK);

	/* 2. A GET that RAISES a mode a already held is lowered back, and a
	 *    lock a held BEFORE the call is kept. */
	munit_assert_int(xtc_lock_get(m, a, "C", 1, XTC_LOCK_S, 0), ==, XTC_OK);
	r[0].obj = "C"; r[0].mode = XTC_LOCK_X;     /* S -> X merge */
	munit_assert_int(xtc_lock_vec(m, a, r, 2, &ex), ==, XTC_E_AGAIN);
	munit_assert_int(ex, ==, 0);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 2);          /* B(b), C(a) */
	/* a is back to S on C: another S reader is compatible. */
	munit_assert_int(xtc_lock_get(m, b, "C", 1, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(m, b, "C", 1), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(m, a, "C", 1), ==, XTC_OK);

	/* 2b. The in-place MERGE path (a GET whose mode does not conflict
	 *     with the one already held raises it on the same entry):
	 *     RU -> WW, then rolled back to RU.  At WW another locker's S
	 *     would conflict; back at RU it does not. */
	munit_assert_int(xtc_lock_get(m, a, "E", 1, XTC_LOCK_RU, 0), ==, XTC_OK);
	r[0].obj = "E"; r[0].mode = XTC_LOCK_WW;
	munit_assert_int(xtc_lock_vec(m, a, r, 2, &ex), ==, XTC_E_AGAIN);
	munit_assert_int(ex, ==, 0);
	munit_assert_int(xtc_lock_get(m, b, "E", 1, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(m, b, "E", 1), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(m, a, "E", 1), ==, XTC_OK);

	/* 3. A PUT is a rollback barrier: GET A, PUT A, GET D, GET B(blocks).
	 *    GET D is undone; the PUT and what precedes it stay applied. */
	memset(r, 0, sizeof r);
	r[0].op = XTC_LOCK_OP_GET; r[0].obj = "A"; r[0].obj_size = 1;
	r[0].mode = XTC_LOCK_X;
	r[1].op = XTC_LOCK_OP_PUT; r[1].obj = "A"; r[1].obj_size = 1;
	r[2].op = XTC_LOCK_OP_GET; r[2].obj = "D"; r[2].obj_size = 1;
	r[2].mode = XTC_LOCK_X;
	r[3].op = XTC_LOCK_OP_GET; r[3].obj = "B"; r[3].obj_size = 1;
	r[3].mode = XTC_LOCK_X;
	munit_assert_int(xtc_lock_vec(m, a, r, 4, &ex), ==, XTC_E_AGAIN);
	munit_assert_int(ex, ==, 2);
	munit_assert_int(xtc_lock_put(m, a, "D", 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_lock_put(m, a, "A", 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 1);

	/* 4. Validation runs first: a bad op late in the vector executes
	 *    nothing. */
	memset(r, 0, sizeof r);
	r[0].op = XTC_LOCK_OP_GET; r[0].obj = "A"; r[0].obj_size = 1;
	r[0].mode = XTC_LOCK_X;
	r[1].op = (xtc_lock_op_t)77;
	ex = -1;
	munit_assert_int(xtc_lock_vec(m, a, r, 2, &ex), ==, XTC_E_INVAL);
	munit_assert_int(ex, ==, 0);
	munit_assert_int(xtc_lock_put(m, a, "A", 1), ==, XTC_E_INVAL);

	munit_assert_int(xtc_lock_put(m, b, "B", 1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 0);
	(void)xtc_lockmgr_id_free(m, a);
	(void)xtc_lockmgr_id_free(m, b);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

static MunitResult
test_stats_failchk(const MunitParameter p[], void *d)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_lockmgr_stat_t s = XTC_LOCKMGR_STAT_INIT;
	xtc_locker_t l1, l2;
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;

	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);

	munit_assert_int(xtc_lock_get(m, l1, "a", 1, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l1, "b", 1, XTC_LOCK_S, 0), ==, XTC_OK);

	munit_assert_int(xtc_lockmgr_stat(m, &s), ==, XTC_OK);
	munit_assert_int(s.n_held,    ==, 2);
	munit_assert_int(s.n_objects, ==, 2);
	munit_assert_int(s.n_lockers, ==, 2);
	munit_assert_uint64(s.n_acquires, ==, 2);

	munit_assert_int(xtc_lockmgr_failchk(m, l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_stat(m, &s), ==, XTC_OK);
	munit_assert_int(s.n_held, ==, 0);
	munit_assert_int(xtc_lock_get(m, l2, "a", 1, XTC_LOCK_X, 0), ==, XTC_OK);

	(void)xtc_lockmgr_id_free(m, l1);
	(void)xtc_lockmgr_id_free(m, l2);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* ---- victim choice in a three-locker cycle ----
 *
 * L1 holds a and waits for b, L2 holds b and waits for c, L3 holds c and
 * waits for a.  Five lockers are allocated first, so the cycle's locker
 * IDs (6, 7, 8) differ from the detector's node indices (0, 1, 2).  The
 * test wants L2 as the victim: the CUSTOM picker finds it by locker ID,
 * and under EXPIRE it is the one locker whose deadline has passed.  The
 * victim's wait returns XTC_E_DEADLK and the others are granted in turn.
 * Before 2.3.0 (and 2.1.6) the picker was handed node indices. */
static xtc_lockmgr_t *g_vc_m;
static xtc_locker_t   g_vc_l[3];
static int            g_vc_rc[3];
static uint64_t       g_vc_seen[8];
static int            g_vc_nseen;
static int            g_vc_calls;

static void *
vc_waiter(void *arg)
{
	static const char *want[3] = { "b", "c", "a" };
	int i = *(int *)arg;
	xtc_atomic_store_i32(&g_vc_rc[i],
	    xtc_lock_get(g_vc_m, g_vc_l[i], want[i], 1, XTC_LOCK_X, -1),
	    xtc_mo_seq_cst);
	return NULL;
}

/* Record the candidates and pick L2 by its locker ID. */
static int
vc_pick(const uint64_t *cand, int n, void *user)
{
	int i, pick = -1;
	(void)user;
	g_vc_calls++;
	g_vc_nseen = n;
	for (i = 0; i < n && i < 8; i++) {
		g_vc_seen[i] = cand[i];
		if (cand[i] == g_vc_l[1])
			pick = i;
	}
	return pick;
}

static MunitResult
test_victim_cycle(const MunitParameter p[], void *d)
{
	static const char *hold[3] = { "a", "b", "c" };
	static int idx[3] = { 0, 1, 2 };
	const char *policy = munit_parameters_get(p, "policy");
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_lockmgr_stat_t s = XTC_LOCKMGR_STAT_INIT;
	xtc_locker_t junk;
	pthread_t th[3];
	int i, j, found, n_aborted = 0;
	(void)d;

	o.detect_mode = XTC_LOCK_DETECT_NONE;
	if (strcmp(policy, "custom") == 0) {
		o.victim = XTC_LOCK_VICTIM_CUSTOM;
		o.victim_pick_fn = vc_pick;
	} else {
		o.victim = XTC_LOCK_VICTIM_EXPIRE;
	}
	munit_assert_int(xtc_lockmgr_create(&o, &g_vc_m), ==, XTC_OK);
	for (i = 0; i < 5; i++)
		munit_assert_int(xtc_lockmgr_id(g_vc_m, &junk), ==, XTC_OK);
	for (i = 0; i < 3; i++) {
		munit_assert_int(xtc_lockmgr_id(g_vc_m, &g_vc_l[i]), ==, XTC_OK);
		munit_assert_int(xtc_lock_get(g_vc_m, g_vc_l[i], hold[i], 1,
		    XTC_LOCK_X, 0), ==, XTC_OK);
		xtc_atomic_store_i32(&g_vc_rc[i], 1, xtc_mo_seq_cst);
	}
	munit_assert_uint64(g_vc_l[0], ==, 6);
	if (strcmp(policy, "expire") == 0)
		munit_assert_int(xtc_lockmgr_id_set_timeout(g_vc_m, g_vc_l[1],
		    0), ==, XTC_OK);
	g_vc_calls = 0;
	g_vc_nseen = 0;

	for (i = 0; i < 3; i++)
		pthread_create(&th[i], NULL, vc_waiter, &idx[i]);
	do {
		struct timespec ts = { 0, 1000 * 1000 };
		nanosleep(&ts, NULL);
		munit_assert_int(xtc_lockmgr_stat(g_vc_m, &s), ==, XTC_OK);
	} while (s.n_waiting < 3);

	munit_assert_int(xtc_lockmgr_check_deadlocks(g_vc_m, &n_aborted), ==,
	    XTC_OK);
	munit_assert_int(n_aborted, ==, 1);
	/* The picker ran inside the check; test what it saw before joining,
	 * since a wrong victim leaves the other two waiters deadlocked. */
	if (strcmp(policy, "custom") == 0) {
		munit_assert_int(g_vc_calls, ==, 1);
		munit_assert_int(g_vc_nseen, ==, 3);
		for (i = 0; i < 3; i++) {
			found = 0;
			for (j = 0; j < 3; j++)
				found += g_vc_seen[j] == g_vc_l[i];
			munit_assert_int(found, ==, 1);
		}
	}
	pthread_join(th[1], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_vc_rc[1], xtc_mo_seq_cst), ==,
	    XTC_E_DEADLK);

	/* L1 now holds a and b; releasing it lets L3 take a. */
	pthread_join(th[0], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_vc_rc[0], xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_lock_release_all(g_vc_m, g_vc_l[0]), ==, 2);
	pthread_join(th[2], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_vc_rc[2], xtc_mo_seq_cst), ==,
	    XTC_OK);

	xtc_lockmgr_destroy(g_vc_m);
	return MUNIT_OK;
}

static char *vc_policies[] = { (char *)"custom", (char *)"expire", NULL };
static MunitParameterEnum vc_params[] = {
	{ (char *)"policy", vc_policies },
	{ NULL, NULL }
};

static xtc_lockmgr_t *g_onblk_mgr;
static int g_onblk_t1_rc;
static int g_onblk_t2_rc;

static void *onblk_t1(void *arg) {
	xtc_locker_t l = *(xtc_locker_t *)arg;
	(void)xtc_lock_get(g_onblk_mgr, l, "A", 1, XTC_LOCK_X, 0);
	{ struct timespec ts = { 0, 50 * 1000 * 1000 }; nanosleep(&ts, NULL); }
	xtc_atomic_store_i32(&g_onblk_t1_rc,
	    xtc_lock_get(g_onblk_mgr, l, "B", 1, XTC_LOCK_X, -1),
	    xtc_mo_seq_cst);
	return NULL;
}
static void *onblk_t2(void *arg) {
	xtc_locker_t l = *(xtc_locker_t *)arg;
	(void)xtc_lock_get(g_onblk_mgr, l, "B", 1, XTC_LOCK_X, 0);
	{ struct timespec ts = { 0, 50 * 1000 * 1000 }; nanosleep(&ts, NULL); }
	xtc_atomic_store_i32(&g_onblk_t2_rc,
	    xtc_lock_get(g_onblk_mgr, l, "A", 1, XTC_LOCK_X, -1),
	    xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_detect_on_block(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_locker_t l1, l2;
	pthread_t th1, th2;
	int t1, t2;
	(void)p; (void)d;
	o.detect_mode = XTC_LOCK_DETECT_ON_BLOCK;
	o.victim      = XTC_LOCK_VICTIM_YOUNGEST;

	munit_assert_int(xtc_lockmgr_create(&o, &g_onblk_mgr), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_onblk_mgr, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_onblk_mgr, &l2), ==, XTC_OK);

	xtc_atomic_store_i32(&g_onblk_t1_rc, XTC_OK, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_onblk_t2_rc, XTC_OK, xtc_mo_seq_cst);
	pthread_create(&th1, NULL, onblk_t1, &l1);
	pthread_create(&th2, NULL, onblk_t2, &l2);
	pthread_join(th1, NULL);
	pthread_join(th2, NULL);
	t1 = xtc_atomic_load_i32(&g_onblk_t1_rc, xtc_mo_seq_cst);
	t2 = xtc_atomic_load_i32(&g_onblk_t2_rc, xtc_mo_seq_cst);
	munit_assert_true(t1 == XTC_E_DEADLK || t2 == XTC_E_DEADLK);

	(void)xtc_lockmgr_id_free(g_onblk_mgr, l1);
	(void)xtc_lockmgr_id_free(g_onblk_mgr, l2);
	xtc_lockmgr_destroy(g_onblk_mgr);
	return MUNIT_OK;
}

/* ---- same-locker re-requests, upgrades and downgrades respect OTHER
 * holders and the conflict MATRIX (not enum order).  Each case below was
 * reproduced on 1.49.5 (see the per-case comment); all used to fail. ---- */

static xtc_lockmgr_t *
rr_mgr(xtc_locker_t *a, xtc_locker_t *b)
{
	xtc_lockmgr_t *m = NULL;
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, a), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, b), ==, XTC_OK);
	return m;
}

/* A holds IS, B holds IX (compatible).  A re-requests S, which conflicts
 * with B's IX: must NOT be granted.  1.49.5: granted (merge path checked
 * only A's own mode). */
static MunitResult
test_reget_checks_other_holders(const MunitParameter p[], void *d)
{
	xtc_locker_t a, b;
	xtc_lockmgr_t *m = rr_mgr(&a, &b);
	(void)p; (void)d;
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_IS, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, b, "k", 1, XTC_LOCK_IX, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_S, 0), ==,
	    XTC_E_AGAIN);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* A holds S and re-requests the WEAKER IS: A must still exclude IX.
 * 1.49.5: A's lock was rewritten to IS (5 > 1 by enum), admitting B's IX. */
static MunitResult
test_reget_never_weakens(const MunitParameter p[], void *d)
{
	xtc_locker_t a, b;
	xtc_lockmgr_t *m = rr_mgr(&a, &b);
	(void)p; (void)d;
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_IS, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, b, "k", 1, XTC_LOCK_IX, 0), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_lockmgr_n_held(m), ==, 1);   /* no stacked entry */
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* Downgrade validity comes from the matrix.  IX -> IS IS a downgrade
 * (1.49.5 refused it: 5 > 4); IX -> S is NOT (S excludes IX, which IX
 * tolerates) and must be refused while B holds IX (1.49.5 allowed it,
 * leaving S and IX co-held). */
static MunitResult
test_downgrade_by_matrix(const MunitParameter p[], void *d)
{
	xtc_locker_t a, b;
	xtc_lockmgr_t *m = rr_mgr(&a, &b);
	(void)p; (void)d;
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_IX, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_downgrade(m, a, "k", 1, XTC_LOCK_IS), ==,
	    XTC_OK);
	(void)xtc_lock_release_all(m, a);
	munit_assert_int(xtc_lock_get(m, a, "k", 1, XTC_LOCK_IX, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, b, "k", 1, XTC_LOCK_IX, 0), ==, XTC_OK);
	munit_assert_int(xtc_lock_downgrade(m, a, "k", 1, XTC_LOCK_S), ==,
	    XTC_E_INVAL);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* A holds S; W waits for X (blocked by A's S).  A, still the SOLE holder,
 * re-requests X: it must be granted at once, not queued behind W (who is
 * waiting for A) -- an undetectable deadlock.  1.49.5: A timed out. */
static xtc_lockmgr_t *g_rr_m;
static xtc_locker_t   g_rr_w;
static void *
rr_waiter(void *x)
{
	(void)x;
	(void)xtc_lock_get(g_rr_m, g_rr_w, "k", 1, XTC_LOCK_X,
	    3LL * 1000 * 1000 * 1000);
	return NULL;
}

static MunitResult
test_conversion_not_behind_waiter(const MunitParameter p[], void *d)
{
	xtc_locker_t a;
	pthread_t t;
	struct timespec ts = { 0, 100 * 1000 * 1000 };
	(void)p; (void)d;
	g_rr_m = rr_mgr(&a, &g_rr_w);
	munit_assert_int(xtc_lock_get(g_rr_m, a, "k", 1, XTC_LOCK_S, 0), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, rr_waiter, NULL), ==, 0);
	nanosleep(&ts, NULL);                        /* W is queued */
	munit_assert_int(xtc_lock_get(g_rr_m, a, "k", 1, XTC_LOCK_X,
	    500LL * 1000 * 1000), ==, XTC_OK);
	(void)xtc_lock_release_all(g_rr_m, a);       /* W now proceeds */
	(void)pthread_join(t, NULL);
	xtc_lockmgr_destroy(g_rr_m);
	return MUNIT_OK;
}

/* xtc_lock_upgrade must honor the locker's deadline
 * (xtc_lockmgr_id_set_timeout): with B never releasing its S, A's S -> X
 * upgrade returns XTC_E_AGAIN instead of waiting forever.  1.49.5: blocked
 * forever (it passed -1).  B releases after 3 s so the test cannot hang. */
static int g_up_rc = 12345; /* read while up_thread writes it */
static xtc_locker_t g_up_a;
static void *
up_thread(void *x)
{
	(void)x;
	xtc_atomic_store_i32(&g_up_rc,
	    xtc_lock_upgrade(g_rr_m, g_up_a, "k", 1, XTC_LOCK_X),
	    xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_upgrade_honors_deadline(const MunitParameter p[], void *d)
{
	xtc_locker_t b;
	pthread_t t;
	int i;
	struct timespec ts = { 0, 10 * 1000 * 1000 };
	(void)p; (void)d;
	g_rr_m = rr_mgr(&g_up_a, &b);
	xtc_atomic_store_i32(&g_up_rc, 12345, xtc_mo_seq_cst);
	munit_assert_int(xtc_lock_get(g_rr_m, g_up_a, "k", 1, XTC_LOCK_S, 0),
	    ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_rr_m, b, "k", 1, XTC_LOCK_S, 0), ==,
	    XTC_OK);
	munit_assert_int(xtc_lockmgr_id_set_timeout(g_rr_m, g_up_a,
	    100LL * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, up_thread, NULL), ==, 0);
	for (i = 0;
	     i < 300 && xtc_atomic_load_i32(&g_up_rc, xtc_mo_seq_cst) == 12345;
	     i++)
		nanosleep(&ts, NULL);
	if (xtc_atomic_load_i32(&g_up_rc, xtc_mo_seq_cst) ==
	    12345) /* never let it hang */
		(void)xtc_lock_put(g_rr_m, b, "k", 1);
	(void)pthread_join(t, NULL);
	munit_assert_int(i, <, 300);                 /* returned in time */
	munit_assert_int(xtc_atomic_load_i32(&g_up_rc, xtc_mo_seq_cst), ==,
	    XTC_E_TIMEDOUT);
	/* A still holds its S, unchanged: B's S is still compatible. */
	munit_assert_int(xtc_lockmgr_n_held(g_rr_m), ==, 2);
	xtc_lockmgr_destroy(g_rr_m);
	return MUNIT_OK;
}

/* A blocking upgrade changes the lock the caller holds; it does not add
 * a second one.  After it is granted, ONE xtc_lock_put must release it.
 * 1.49.5: the old S entry remained, so after the put A still held S and
 * B's X was refused. */
static MunitResult
test_upgrade_folds_entry(const MunitParameter p[], void *d)
{
	xtc_locker_t b;
	pthread_t t;
	struct timespec ts = { 0, 100 * 1000 * 1000 };
	(void)p; (void)d;
	g_rr_m = rr_mgr(&g_up_a, &b);
	xtc_atomic_store_i32(&g_up_rc, 12345, xtc_mo_seq_cst);
	munit_assert_int(xtc_lock_get(g_rr_m, g_up_a, "k", 1, XTC_LOCK_S, 0),
	    ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_rr_m, b, "k", 1, XTC_LOCK_S, 0), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, up_thread, NULL), ==, 0);
	nanosleep(&ts, NULL);                        /* A waits for B */
	munit_assert_int(xtc_lock_put(g_rr_m, b, "k", 1), ==, XTC_OK);
	(void)pthread_join(t, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_up_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(g_rr_m), ==, 1);
	munit_assert_int(xtc_lock_put(g_rr_m, g_up_a, "k", 1), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_rr_m, b, "k", 1, XTC_LOCK_X, 0), ==,
	    XTC_OK);
	xtc_lockmgr_destroy(g_rr_m);
	return MUNIT_OK;
}

/* ---- kill a parked fiber waiter, then release -----------------------
 *
 * A fiber parked in xtc_lock_get is killed and the holder then releases,
 * which GRANTS the lock to the killed waiter's entry.  In 1.55.0 the
 * resume hook unwound the waiter inside xtc_yield, so the grant was
 * kept by a dead fiber forever (a third locker timed out) and the
 * entry's waker pointed into a dead stack.  The grant must be released
 * and another locker must get the lock.  The timed variant is resumed
 * by its own timer first.
 */
static xtc_lockmgr_t *g_km;
static xtc_locker_t   g_km_l1, g_km_l2, g_km_l3;
static xtc_loop_t    *g_km_loop;
static int64_t        g_km_tmo;
static int g_km_returned;
static int            g_km_down;
static int            g_km_after;

static void
km_victim(void *arg)
{
	(void)arg;
	(void)xtc_lock_get(g_km, g_km_l2, "k", 1, XTC_LOCK_X, g_km_tmo);
	xtc_atomic_store_i32(&g_km_returned, 1,
	    xtc_mo_seq_cst); /* must not be reached */
}

static void
km_driver(void *arg)
{
	xtc_pid_t victim;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;
	int i;
	(void)arg;
	munit_assert_int(xtc_lock_get(g_km, g_km_l1, "k", 1, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn_monitor(g_km_loop, km_victim, NULL,
	    NULL, &victim, &ref), ==, XTC_OK);
	for (i = 0; i < 10; i++) xtc_yield();     /* victim parks */
	munit_assert_int(xtc_exit_pid(victim, 9), ==, XTC_OK);
	(void)xtc_proc_sleep(100LL * 1000 * 1000);  /* past a 50 ms timer */
	munit_assert_int(xtc_lock_put(g_km, g_km_l1, "k", 1), ==, XTC_OK);
	g_km_down = xtc_recv(&m, &n, 2000LL * 1000 * 1000) == XTC_OK;
	if (m != NULL) xtc_free(m);
	g_km_after = xtc_lock_get(g_km, g_km_l3, "k", 1, XTC_LOCK_X,
	    500LL * 1000 * 1000);
	if (g_km_after == XTC_OK) (void)xtc_lock_put(g_km, g_km_l3, "k", 1);
}

static MunitResult
test_kill_then_release(const MunitParameter p[], void *d)
{
	const char *wt = munit_parameters_get(p, "wait");
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_loop_t *loop = NULL;
	(void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	g_km_tmo = (wt != NULL && strcmp(wt, "timed") == 0) ?
	    50LL * 1000 * 1000 : -1;
	xtc_atomic_store_i32(&g_km_returned, 0, xtc_mo_seq_cst);
	g_km_down = 0;
	g_km_after = -999;
	munit_assert_int(xtc_lockmgr_create(&o, &g_km), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_km, &g_km_l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_km, &g_km_l2), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_km, &g_km_l3), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	g_km_loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, km_driver, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_logf(MUNIT_LOG_INFO, "down=%d after=%d held=%d waiting=%d",
	    g_km_down, g_km_after, xtc_lockmgr_n_held(g_km),
	    xtc_lockmgr_n_waiting(g_km));
	munit_assert_int(xtc_atomic_load_i32(&g_km_returned, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(g_km_down, ==, 1);
	munit_assert_int(g_km_after, ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(g_km), ==, 0);
	munit_assert_int(xtc_lockmgr_n_waiting(g_km), ==, 0);
	xtc_lockmgr_destroy(g_km);
	return MUNIT_OK;
}

/*
 * A waiter that is aborted (xtc_lockmgr_failchk here; a deadlock victim
 * the same way) stays queued until its fiber runs.  A release that runs
 * first must not grant the lock to it: the grant was counted nowhere,
 * the victim then unlinked the entry from the waiting list it was no
 * longer on, and the lock stayed held by nobody, so the next locker got
 * XTC_E_AGAIN and n_held went negative after the victim's release_all.
 * Nor may the aborted entry hold a new request back: a no-wait get of
 * the free lock, made before the victim runs, must be granted.
 */
static xtc_lockmgr_t *g_ab;
static xtc_locker_t g_ab_holder, g_ab_victim, g_ab_next;
static int g_ab_rc, g_ab_free_rc;
static const int g_ab_obj = 7;

static void
ab_victim(void *arg)
{
	(void)arg;
	g_ab_rc = xtc_lock_get(g_ab, g_ab_victim, &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_X, -1);
	(void)xtc_lock_release_all(g_ab, g_ab_victim);
}

static void
ab_boss(void *arg)
{
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_ab) < 1)
		(void)xtc_proc_sleep(100000);
	/* Abort the victim's wait, then release before the victim runs. */
	munit_assert_int(xtc_lockmgr_failchk(g_ab, g_ab_victim), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(g_ab, g_ab_holder, &g_ab_obj,
	    sizeof g_ab_obj), ==, XTC_OK);
	g_ab_free_rc = xtc_lock_get(g_ab, g_ab_next, &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0);
	(void)xtc_lock_release_all(g_ab, g_ab_next);
}

static MunitResult
test_aborted_waiter_not_granted(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;

	o.detect_mode = XTC_LOCK_DETECT_NONE;
	g_ab_rc = 0;
	g_ab_free_rc = 1;
	munit_assert_int(xtc_lockmgr_create(&o, &g_ab), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_holder), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_victim), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_next), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_ab, g_ab_holder, &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ab_victim, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ab_boss, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_ab_rc, ==, XTC_E_DEADLK);
	munit_assert_int(g_ab_free_rc, ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(g_ab), ==, 0);
	munit_assert_int(xtc_lockmgr_n_waiting(g_ab), ==, 0);
	munit_assert_int(xtc_lock_get(g_ab, g_ab_next, &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_n_held(g_ab), ==, 1);
	xtc_lockmgr_destroy(g_ab);
	return MUNIT_OK;
}

/*
 * The other order: the release comes first and grants the lock to the
 * waiter, and then, before the waiter runs, somebody else ends its
 * locker's locks.  The entry used to be freed under the waiter, which
 * read it, returned XTC_OK, and was one of two holders of an exclusive
 * lock.  The wait must end with XTC_E_DEADLK and the lock be free at
 * once.  Only the locker's owner can put a lock, so a put for it by
 * somebody else finds none, and the wait is granted; so does a downgrade.
 * A kill of the waiter on top of a release_all changes nothing else: the
 * entry is unlinked from the queue, not from the granted list.
 */
static const char *g_ug_how;
static int g_ug_end_rc, g_ug_held, g_ug_waiting;
static xtc_pid_t g_ug_pid;

static void
ug_boss(void *arg)
{
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_ab) < 1)
		(void)xtc_proc_sleep(100000);
	munit_assert_int(xtc_lock_put(g_ab, g_ab_holder, &g_ab_obj,
	    sizeof g_ab_obj), ==, XTC_OK);
	if (strcmp(g_ug_how, "release_all") == 0)
		g_ug_end_rc = xtc_lock_release_all(g_ab, g_ab_victim);
	else if (strcmp(g_ug_how, "failchk") == 0)
		g_ug_end_rc = xtc_lockmgr_failchk(g_ab, g_ab_victim);
	else if (strcmp(g_ug_how, "kill") == 0) {
		g_ug_end_rc = xtc_lock_release_all(g_ab, g_ab_victim);
		munit_assert_int(xtc_exit_pid(g_ug_pid, 9), ==, XTC_OK);
	} else if (strcmp(g_ug_how, "downgrade") == 0)
		g_ug_end_rc = xtc_lock_downgrade(g_ab, g_ab_victim, &g_ab_obj,
		    sizeof g_ab_obj, XTC_LOCK_S);
	else
		g_ug_end_rc = xtc_lock_put(g_ab, g_ab_victim, &g_ab_obj,
		    sizeof g_ab_obj);
	g_ug_held = xtc_lockmgr_n_held(g_ab);
	g_ug_waiting = xtc_lockmgr_n_waiting(g_ab);
	g_ab_free_rc = xtc_lock_get(g_ab, g_ab_next, &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0);
	(void)xtc_lock_release_all(g_ab, g_ab_next);
}

static MunitResult
test_grant_not_seen(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_lockmgr_stat_t st = XTC_LOCKMGR_STAT_INIT;
	xtc_loop_t *loop = NULL;
	int put, killed;
	(void)d;

	g_ug_how = munit_parameters_get(p, "how");
	killed = strcmp(g_ug_how, "kill") == 0;
	put = strcmp(g_ug_how, "put") == 0 ||
	    strcmp(g_ug_how, "downgrade") == 0;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	g_ab_rc = g_ab_free_rc = g_ug_end_rc = 1;
	munit_assert_int(xtc_lockmgr_create(&o, &g_ab), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_holder), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_victim), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(g_ab, &g_ab_next), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_ab, g_ab_holder, &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ab_victim, NULL, NULL,
	    &g_ug_pid), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ug_boss, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_ab_rc, ==, put ? XTC_OK : killed ? 1 : XTC_E_DEADLK);
	munit_assert_int(g_ab_free_rc, ==, put ? XTC_E_AGAIN : XTC_OK);
	munit_assert_int(g_ug_end_rc, ==, put ? XTC_E_INVAL : XTC_OK);
	munit_assert_int(g_ug_held, ==, 0);
	munit_assert_int(g_ug_waiting, ==, 1);
	munit_assert_int(xtc_lockmgr_n_held(g_ab), ==, 0);
	munit_assert_int(xtc_lockmgr_n_waiting(g_ab), ==, 0);
	(void)xtc_lockmgr_stat(g_ab, &st);
	munit_assert_int((int)st.n_objects, ==, 0);
	xtc_lockmgr_destroy(g_ab);
	return MUNIT_OK;
}

/* ---- which deadlocks are found, and who pays ----
 *
 * Every waiter is a proc on one loop, started in order, so the queues and
 * the detector's view of them are the same on every run.  dl_driver runs
 * one detector pass once they all wait, records it, and ends every wait.
 */
#define DL_MAX 1600
struct dl_wait {
	xtc_locker_t    l;
	char            key[16];
	xtc_lock_mode_t mode;
	int             rc;      /* 1 while it waits */
};
static xtc_lockmgr_t *g_dl;
static struct dl_wait g_dl_w[DL_MAX];
static int g_dl_n;           /* waits filed by dl_want */
static int g_dl_aborted;     /* what the pass reported */
static int g_dl_rc[DL_MAX];  /* each wait's rc right after the pass */
static xtc_locker_t g_dl_end; /* not 0: release_all it just before the pass */

static void
dl_open(xtc_lock_victim_policy_t victim, xtc_lock_victim_pick_fn fn)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;

	o.detect_mode = XTC_LOCK_DETECT_NONE;
	o.n_partitions = 1;    /* the newest object is looked at first */
	o.victim = victim;
	o.victim_pick_fn = fn;
	munit_assert_int(xtc_lockmgr_create(&o, &g_dl), ==, XTC_OK);
	g_dl_n = 0;
	g_dl_end = 0;
}

static xtc_locker_t
dl_locker(void)
{
	xtc_locker_t l;
	munit_assert_int(xtc_lockmgr_id(g_dl, &l), ==, XTC_OK);
	return l;
}

static void
dl_hold(xtc_locker_t l, const char *key, xtc_lock_mode_t mode)
{
	munit_assert_int(xtc_lock_get(g_dl, l, key, strlen(key), mode, 0), ==,
	    XTC_OK);
}

/* l will wait for key; the index of its wait. */
static int
dl_want(xtc_locker_t l, const char *key, xtc_lock_mode_t mode)
{
	struct dl_wait *w = &g_dl_w[g_dl_n];

	munit_assert_int(g_dl_n, <, DL_MAX);
	w->l = l;
	w->mode = mode;
	w->rc = 1;
	(void)snprintf(w->key, sizeof w->key, "%s", key);
	return g_dl_n++;
}

static void
dl_waiter(void *arg)
{
	struct dl_wait *w = arg;
	w->rc = xtc_lock_get(g_dl, w->l, w->key, strlen(w->key), w->mode, -1);
}

static void
dl_driver(void *arg)
{
	int i, busy;
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_dl) < g_dl_n)
		(void)xtc_proc_sleep(100000);
	g_dl_aborted = -1;
	if (g_dl_end != 0)
		(void)xtc_lock_release_all(g_dl, g_dl_end);
	munit_assert_int(xtc_lockmgr_check_deadlocks(g_dl, &g_dl_aborted), ==,
	    XTC_OK);
	(void)xtc_proc_sleep(1000000);       /* the victims run */
	for (i = 0; i < g_dl_n; i++)
		g_dl_rc[i] = g_dl_w[i].rc;
	do {
		for (i = busy = 0; i < g_dl_n; i++) {
			(void)xtc_lock_release_all(g_dl, g_dl_w[i].l);
			busy += g_dl_w[i].rc == 1;
		}
		(void)xtc_proc_sleep(100000);
	} while (busy);
}

static void
dl_run(void)
{
	xtc_loop_t *loop = NULL;
	int i;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < g_dl_n; i++)
		munit_assert_int(xtc_proc_spawn(loop, dl_waiter, &g_dl_w[i],
		    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, dl_driver, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	xtc_lockmgr_destroy(g_dl);
}

/*
 * T1 shares k1, T2 waits for it exclusively, T3 holds k2 and waits behind
 * T2 to share k1, and T1 waits for k2.  No holder keeps T3 out, so a
 * detector that looks at holders only sees no cycle, and none of the
 * three ever ends.  T4, shared and queued between T2 and T3, could be
 * granted as soon as T2 goes: it is on no cycle, and aborting it, which
 * as the youngest it would be first for, would not help.
 */
static MunitResult
test_deadlock_through_queue(const MunitParameter p[], void *d)
{
	xtc_locker_t t1, t2, t3, t4;
	int w1, w2, w3, w4;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_YOUNGEST, NULL);
	t1 = dl_locker(); t2 = dl_locker(); t3 = dl_locker();
	(void)xtc_thrd_sleep_ns(1000000);
	t4 = dl_locker();
	dl_hold(t1, "k1", XTC_LOCK_S);
	dl_hold(t3, "k2", XTC_LOCK_X);
	w2 = dl_want(t2, "k1", XTC_LOCK_X);
	w4 = dl_want(t4, "k1", XTC_LOCK_S);
	w3 = dl_want(t3, "k1", XTC_LOCK_S);
	w1 = dl_want(t1, "k2", XTC_LOCK_X);
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 1);
	munit_assert_int(g_dl_rc[w4], !=, XTC_E_DEADLK);
	munit_assert_int((g_dl_rc[w1] == XTC_E_DEADLK) +
	    (g_dl_rc[w2] == XTC_E_DEADLK) + (g_dl_rc[w3] == XTC_E_DEADLK), ==,
	    1);
	return MUNIT_OK;
}

/*
 * B and C deadlock over b and c, A only waits for b, and A is the oldest,
 * which the policy prefers.  A is on no cycle and must keep its lock and
 * its wait, whether the search meets A or the cycle first.
 */
static MunitResult
test_deadlock_bystander(const MunitParameter p[], void *d)
{
	static const char *keys[2][3] = { { "a", "b", "c" }, { "c", "b", "a" } };
	xtc_locker_t a, b, c;
	int i, wa, wb, wc;
	(void)p; (void)d;

	for (i = 0; i < 4; i++) {
		const char **k = keys[i % 2];
		dl_open(XTC_LOCK_VICTIM_OLDEST, NULL);
		if (i / 2)
			(void)dl_locker();       /* shift the locker IDs */
		a = dl_locker();
		(void)xtc_thrd_sleep_ns(1000000);
		b = dl_locker(); c = dl_locker();
		dl_hold(i % 2 ? c : b, i % 2 ? k[2] : k[1], XTC_LOCK_X);
		dl_hold(i % 2 ? b : c, i % 2 ? k[1] : k[2], XTC_LOCK_X);
		dl_hold(a, k[0], XTC_LOCK_X);
		wa = dl_want(a, k[1], XTC_LOCK_X);
		wb = dl_want(b, k[2], XTC_LOCK_X);
		wc = dl_want(c, k[1], XTC_LOCK_X);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, 1);
		munit_assert_int(g_dl_rc[wa], !=, XTC_E_DEADLK);
		munit_assert_int((g_dl_rc[wb] == XTC_E_DEADLK) +
		    (g_dl_rc[wc] == XTC_E_DEADLK), ==, 1);
	}
	return MUNIT_OK;
}

/*
 * 200 shared holders and 200 exclusive waiters on one lock make 40,000
 * wait-for edges.  The detector kept 32,768 and dropped the rest without
 * a word, here those of two lockers that deadlock over two other locks.
 */
static MunitResult
test_deadlock_beside_crowd(const MunitParameter p[], void *d)
{
	xtc_locker_t a, b;
	int i, wa, wb;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_DEFAULT, NULL);
	a = dl_locker(); b = dl_locker();
	dl_hold(a, "a", XTC_LOCK_X);
	dl_hold(b, "b", XTC_LOCK_X);
	wa = dl_want(a, "b", XTC_LOCK_X);
	wb = dl_want(b, "a", XTC_LOCK_X);
	for (i = 0; i < 200; i++)
		dl_hold(dl_locker(), "hot", XTC_LOCK_S);
	for (i = 0; i < 200; i++)
		(void)dl_want(dl_locker(), "hot", XTC_LOCK_X);
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 1);
	munit_assert_int((g_dl_rc[wa] == XTC_E_DEADLK) +
	    (g_dl_rc[wb] == XTC_E_DEADLK), ==, 1);
	return MUNIT_OK;
}

/*
 * A cycle of 1,500 lockers, searched from a proc.  The detector recursed
 * once per locker and ran off a fiber's stack at about 800, and a custom
 * picker was shown no more than 64 of the candidates.
 */
#define DL_RING 1500
static int g_dl_nseen;

static int
dl_pick_last(const uint64_t *cand, int n, void *user)
{
	(void)cand; (void)user;
	g_dl_nseen = n;
	return n - 1;
}

static MunitResult
test_deadlock_long_cycle(const MunitParameter p[], void *d)
{
	xtc_locker_t l;
	char key[16];
	int i, n_dead = 0;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_CUSTOM, dl_pick_last);
	g_dl_nseen = 0;
	for (i = 0; i < DL_RING; i++) {
		l = dl_locker();
		(void)snprintf(key, sizeof key, "o%d", i);
		dl_hold(l, key, XTC_LOCK_X);
		(void)snprintf(key, sizeof key, "o%d", (i + 1) % DL_RING);
		(void)dl_want(l, key, XTC_LOCK_X);
	}
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 1);
	munit_assert_int(g_dl_nseen, ==, DL_RING);
	for (i = 0; i < DL_RING; i++)
		n_dead += g_dl_rc[i] == XTC_E_DEADLK;
	munit_assert_int(n_dead, ==, 1);
	return MUNIT_OK;
}

/*
 * Under XTC_LOCK_VICTIM_EXPIRE.  First two deadlocks, of which only one has
 * a locker past its deadline: that one is broken and the other left alone,
 * in whichever order they are found.  Then two that share a locker, A with
 * B and A with C: whichever of B and C has expired is the victim, and A and
 * the other stay deadlocked.  And D, expired, only waits for A and is not
 * aborted.  Last the deadlock of test_deadlock_through_queue, which closes
 * through a queue, with T3 expired.
 */
static MunitResult
test_deadlock_expired_only(const MunitParameter p[], void *d)
{
	static const char *k[4] = { "a", "b", "c", "e" };
	xtc_locker_t l[4];
	int i, which, w[4];
	(void)p; (void)d;

	for (which = 0; which < 4; which++) {
		dl_open(XTC_LOCK_VICTIM_EXPIRE, NULL);
		for (i = 0; i < 4; i++) {
			l[i] = dl_locker();
			dl_hold(l[i], k[i], XTC_LOCK_X);
		}
		for (i = 0; i < 4; i++)
			(void)dl_want(l[i], k[i ^ 1], XTC_LOCK_X);
		munit_assert_int(xtc_lockmgr_id_set_timeout(g_dl, l[which], 0),
		    ==, XTC_OK);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, 1);
		for (i = 0; i < 4; i++)
			munit_assert_int(g_dl_rc[i], ==, i == which ?
			    XTC_E_DEADLK : i == (which ^ 1) ? XTC_OK : 1);
	}
	for (which = 1; which < 4; which++) {
		dl_open(XTC_LOCK_VICTIM_EXPIRE, NULL);
		for (i = 0; i < 4; i++)
			l[i] = dl_locker();
		dl_hold(l[0], "a", XTC_LOCK_X);
		dl_hold(l[1], "b", XTC_LOCK_S);
		dl_hold(l[2], "b", XTC_LOCK_S);
		for (i = 0; i < 4; i++)
			w[i] = dl_want(l[i], i == 0 ? "b" : "a", XTC_LOCK_X);
		munit_assert_int(xtc_lockmgr_id_set_timeout(g_dl, l[which], 0),
		    ==, XTC_OK);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, which < 3);
		for (i = 0; i < 4; i++)
			munit_assert_int(g_dl_rc[w[i]], ==,
			    i == which && which < 3 ? XTC_E_DEADLK : 1);
	}
	dl_open(XTC_LOCK_VICTIM_EXPIRE, NULL);
	for (i = 0; i < 3; i++)
		l[i] = dl_locker();
	dl_hold(l[0], "k1", XTC_LOCK_S);
	dl_hold(l[2], "k2", XTC_LOCK_X);
	(void)dl_want(l[1], "k1", XTC_LOCK_X);
	w[2] = dl_want(l[2], "k1", XTC_LOCK_S);
	(void)dl_want(l[0], "k2", XTC_LOCK_X);
	munit_assert_int(xtc_lockmgr_id_set_timeout(g_dl, l[2], 0), ==, XTC_OK);
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 1);
	munit_assert_int(g_dl_rc[w[2]], ==, XTC_E_DEADLK);
	return MUNIT_OK;
}

/*
 * A and B deadlock and have not expired.  X and Y have, and only wait for
 * them: X for A and for Y, which waits for one of the two.  So X meets the
 * deadlock twice, the second time through Y, when the detector is done
 * with it.  X and Y are on no cycle, and nobody may be aborted.
 */
static MunitResult
test_deadlock_expired_bystanders(const MunitParameter p[], void *d)
{
	xtc_locker_t x, y, a, b;
	int i, w;
	(void)p; (void)d;

	for (i = 0; i < 2; i++) {
		dl_open(XTC_LOCK_VICTIM_EXPIRE, NULL);
		x = dl_locker(); y = dl_locker();
		a = dl_locker(); b = dl_locker();
		dl_hold(a, "a", XTC_LOCK_X);
		dl_hold(b, "b", XTC_LOCK_X);
		dl_hold(y, "s", XTC_LOCK_S);
		dl_hold(a, "s", XTC_LOCK_S);
		(void)dl_want(a, "b", XTC_LOCK_X);
		(void)dl_want(b, "a", XTC_LOCK_X);
		(void)dl_want(x, "s", XTC_LOCK_X);
		(void)dl_want(y, i ? "a" : "b", XTC_LOCK_X);
		munit_assert_int(xtc_lockmgr_id_set_timeout(g_dl, x, 0), ==,
		    XTC_OK);
		munit_assert_int(xtc_lockmgr_id_set_timeout(g_dl, y, 0), ==,
		    XTC_OK);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, 0);
		for (w = 0; w < 4; w++)
			munit_assert_int(g_dl_rc[w], ==, 1);
	}
	return MUNIT_OK;
}

/*
 * Two procs of one locker.  One waits in an upgrade of the locker's
 * shared lock to exclusive, and the other does something with the same
 * lock before the first returns.  The upgrade must leave the locker with
 * the exclusive lock it reports, and with the right number of locks:
 *   second   the other takes a second shared lock once the upgrade is
 *            granted.  The upgrade used to drop its own exclusive lock;
 *   upgrade  the other waits in the same upgrade: one lock, upgraded;
 *   put      the other puts the shared lock while the upgrade waits;
 *   drop     as second, and then the other puts its shared lock, which
 *            must not be the one that was raised.
 */
static const char *g_ux_how;
static xtc_locker_t g_ux_l[3];       /* the holder, the two procs', another */
static int g_ux_rc[2], g_ux_other, g_ux_locks;

static void
ux_upgrade(void *arg)
{
	g_ux_rc[(intptr_t)arg] = xtc_lock_upgrade(g_ab, g_ux_l[1], &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X);
}

static void
ux_boss(void *arg)
{
	int drop = strcmp(g_ux_how, "drop") == 0;
	int second = strcmp(g_ux_how, "second") == 0 || drop;
	int n = strcmp(g_ux_how, "upgrade") == 0 ? 2 : 1;
	(void)arg;

	while (xtc_lockmgr_n_waiting(g_ab) < n)
		(void)xtc_proc_sleep(100000);
	if (strcmp(g_ux_how, "put") == 0)
		munit_assert_int(xtc_lock_put(g_ab, g_ux_l[1], &g_ab_obj,
		    sizeof g_ab_obj), ==, XTC_OK);
	munit_assert_int(xtc_lock_put(g_ab, g_ux_l[0], &g_ab_obj,
	    sizeof g_ab_obj), ==, XTC_OK);
	if (second)
		munit_assert_int(xtc_lock_get(g_ab, g_ux_l[1], &g_ab_obj,
		    sizeof g_ab_obj, XTC_LOCK_S, 0), ==, XTC_OK);
	while (xtc_lockmgr_n_waiting(g_ab) > 0)
		(void)xtc_proc_sleep(100000);
	if (drop)
		munit_assert_int(xtc_lock_put(g_ab, g_ux_l[1], &g_ab_obj,
		    sizeof g_ab_obj), ==, XTC_OK);
	g_ux_other = xtc_lock_get(g_ab, g_ux_l[2], &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_S, 0);
	g_ux_locks = xtc_lock_release_all(g_ab, g_ux_l[1]);
}

static MunitResult
test_upgrade_shared_locker(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_loop_t *loop = NULL;
	int i, n;
	(void)d;

	g_ux_how = munit_parameters_get(p, "how");
	n = strcmp(g_ux_how, "upgrade") == 0 ? 2 : 1;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	g_ux_rc[0] = g_ux_rc[1] = g_ux_other = 1;
	munit_assert_int(xtc_lockmgr_create(&o, &g_ab), ==, XTC_OK);
	for (i = 0; i < 3; i++)
		munit_assert_int(xtc_lockmgr_id(g_ab, &g_ux_l[i]), ==, XTC_OK);
	for (i = 0; i < 2; i++)
		munit_assert_int(xtc_lock_get(g_ab, g_ux_l[i], &g_ab_obj,
		    sizeof g_ab_obj, XTC_LOCK_S, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(loop, ux_upgrade,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ux_boss, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	for (i = 0; i < n; i++)
		munit_assert_int(g_ux_rc[i], ==, XTC_OK);
	munit_assert_int(g_ux_other, ==, XTC_E_AGAIN);
	munit_assert_int(g_ux_locks, ==,
	    strcmp(g_ux_how, "second") == 0 ? 2 : 1);
	munit_assert_int(xtc_lockmgr_n_held(g_ab), ==, 0);
	xtc_lockmgr_destroy(g_ab);
	return MUNIT_OK;
}

static char *ux_hows[] = { (char *)"second", (char *)"upgrade",
	(char *)"put", (char *)"drop", NULL };
static MunitParameterEnum ux_params[] = {
	{ (char *)"how", ux_hows },
	{ NULL, NULL }
};

/*
 * A release_all that takes back a grant its waiter V has not seen lets the
 * waiter behind it in at once, and not when V runs: W then shares the lock,
 * so nobody is waiting and Z can share it too.  And a request by a locker
 * whose other grant is not seen yet is a lock of its own, which ending that
 * grant releases.
 */
static xtc_locker_t g_gs_l[4];       /* H, V, W, Z */
static xtc_lock_mode_t g_gs_vmode;
static int g_gs_vrc, g_gs_wrc, g_gs_zrc, g_gs_own, g_gs_rel;

static void
gs_wait(void *arg)
{
	int i = (int)(intptr_t)arg;
	int rc = xtc_lock_get(g_ab, g_gs_l[i], &g_ab_obj, sizeof g_ab_obj,
	    i == 1 ? g_gs_vmode : XTC_LOCK_S, -1);

	*(i == 1 ? &g_gs_vrc : &g_gs_wrc) = rc;
	(void)xtc_lock_release_all(g_ab, g_gs_l[i]);
}

static void
gs_boss(void *arg)
{
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_ab) < (g_gs_vmode == XTC_LOCK_X ? 2 : 1))
		(void)xtc_proc_sleep(100000);
	munit_assert_int(xtc_lock_put(g_ab, g_gs_l[0], &g_ab_obj,
	    sizeof g_ab_obj), ==, XTC_OK);
	if (g_gs_vmode == XTC_LOCK_S) {
		munit_assert_int(xtc_lock_get(g_ab, g_gs_l[1], &g_ab_obj,
		    sizeof g_ab_obj, XTC_LOCK_S, 0), ==, XTC_OK);
		g_gs_own = xtc_lockmgr_n_held(g_ab);
	}
	g_gs_rel = xtc_lock_release_all(g_ab, g_gs_l[1]);
	g_gs_zrc = xtc_lock_get(g_ab, g_gs_l[3], &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_S, 0);
	(void)xtc_lock_release_all(g_ab, g_gs_l[3]);
}

static void
gs_run(xtc_lock_mode_t vmode, int n_wait)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_loop_t *loop = NULL;
	int i;

	o.detect_mode = XTC_LOCK_DETECT_NONE;
	g_gs_vmode = vmode;
	g_gs_vrc = g_gs_wrc = g_gs_zrc = g_gs_own = g_gs_rel = 1;
	munit_assert_int(xtc_lockmgr_create(&o, &g_ab), ==, XTC_OK);
	for (i = 0; i < 4; i++)
		munit_assert_int(xtc_lockmgr_id(g_ab, &g_gs_l[i]), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(g_ab, g_gs_l[0], &g_ab_obj,
	    sizeof g_ab_obj, XTC_LOCK_X, 0), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 1; i <= n_wait; i++)
		munit_assert_int(xtc_proc_spawn(loop, gs_wait,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, gs_boss, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_lockmgr_n_held(g_ab), ==, 0);
	munit_assert_int(xtc_lockmgr_n_waiting(g_ab), ==, 0);
	xtc_lockmgr_destroy(g_ab);
	munit_assert_int(g_gs_vrc, ==, XTC_E_DEADLK);
	munit_assert_int(g_gs_zrc, ==, XTC_OK);
}

static MunitResult
test_grant_taken_back(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	gs_run(XTC_LOCK_X, 2);
	munit_assert_int(g_gs_wrc, ==, XTC_OK);
	munit_assert_int(g_gs_rel, ==, 0);
	gs_run(XTC_LOCK_S, 1);
	munit_assert_int(g_gs_own, ==, 1);
	munit_assert_int(g_gs_rel, ==, 1);
	return MUNIT_OK;
}

/*
 * A and B deadlock.  A is older and holds four locks, one of them
 * exclusive; B holds two, both exclusive, one by an upgrade.  So each
 * policy that looks at the lockers has one right answer.
 */
static MunitResult
test_victim_policies(const MunitParameter p[], void *d)
{
	static const struct { xtc_lock_victim_policy_t pol; int a; } c[] = {
		{ XTC_LOCK_VICTIM_OLDEST, 1 }, { XTC_LOCK_VICTIM_YOUNGEST, 0 },
		{ XTC_LOCK_VICTIM_MIN_LOCKS, 0 }, { XTC_LOCK_VICTIM_MAX_LOCKS, 1 },
		{ XTC_LOCK_VICTIM_MIN_WRITE, 1 }, { XTC_LOCK_VICTIM_MAX_WRITE, 0 },
	};
	xtc_locker_t a, b;
	size_t i;
	int wa, wb;
	(void)p; (void)d;

	for (i = 0; i < sizeof c / sizeof c[0]; i++) {
		dl_open(c[i].pol, NULL);
		a = dl_locker();
		(void)xtc_thrd_sleep_ns(1000000);
		b = dl_locker();
		dl_hold(a, "a", XTC_LOCK_X);
		dl_hold(a, "s1", XTC_LOCK_S);
		dl_hold(a, "s2", XTC_LOCK_S);
		dl_hold(a, "s3", XTC_LOCK_S);
		dl_hold(b, "b", XTC_LOCK_X);
		dl_hold(b, "b2", XTC_LOCK_S);
		munit_assert_int(xtc_lock_upgrade(g_dl, b, "b2", 2, XTC_LOCK_X),
		    ==, XTC_OK);
		wa = dl_want(a, "b", XTC_LOCK_X);
		wb = dl_want(b, "a", XTC_LOCK_X);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, 1);
		munit_assert_int(g_dl_rc[wa], ==, c[i].a ? XTC_E_DEADLK : XTC_OK);
		munit_assert_int(g_dl_rc[wb], ==, c[i].a ? XTC_OK : XTC_E_DEADLK);
	}
	return MUNIT_OK;
}

/*
 * One pass breaks every deadlock there is: three pairs, three victims.
 */
static MunitResult
test_deadlock_several(const MunitParameter p[], void *d)
{
	static const char *k[6] = { "a", "b", "c", "e", "f", "g" };
	xtc_locker_t l[6];
	int i;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_OLDEST, NULL);
	for (i = 0; i < 6; i++) {
		l[i] = dl_locker();
		dl_hold(l[i], k[i], XTC_LOCK_X);
	}
	for (i = 0; i < 6; i++)
		(void)dl_want(l[i], k[i ^ 1], XTC_LOCK_X);
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 3);
	for (i = 0; i < 6; i += 2)
		munit_assert_int((g_dl_rc[i] == XTC_E_DEADLK) +
		    (g_dl_rc[i + 1] == XTC_E_DEADLK), ==, 1);
	return MUNIT_OK;
}

/*
 * A deadlock over held locks is broken before one that closes through a
 * queue.  A and D deadlock over a and k.  E holds k as well, and is queued
 * for a behind C, which closes a second cycle: A, E, C.  The youngest of
 * that one is C, and aborting C leaves A and D deadlocked.  The youngest of
 * the first is A, and then everybody else finishes.
 */
static MunitResult
test_deadlock_holders_first(const MunitParameter p[], void *d)
{
	xtc_locker_t a, c, dd, e;
	int wa, wc, wd, we;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_YOUNGEST, NULL);
	dd = dl_locker(); e = dl_locker();
	(void)xtc_thrd_sleep_ns(1000000);
	a = dl_locker();
	(void)xtc_thrd_sleep_ns(1000000);
	c = dl_locker();
	dl_hold(a, "a", XTC_LOCK_S);
	dl_hold(dd, "k", XTC_LOCK_S);
	dl_hold(e, "k", XTC_LOCK_S);
	wc = dl_want(c, "a", XTC_LOCK_X);
	we = dl_want(e, "a", XTC_LOCK_S);
	wd = dl_want(dd, "a", XTC_LOCK_X);
	wa = dl_want(a, "k", XTC_LOCK_X);
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 1);
	munit_assert_int(g_dl_rc[wa], ==, XTC_E_DEADLK);
	munit_assert_int(g_dl_rc[wc], !=, XTC_E_DEADLK);
	munit_assert_int(g_dl_rc[wd], !=, XTC_E_DEADLK);
	munit_assert_int(g_dl_rc[we], !=, XTC_E_DEADLK);
	return MUNIT_OK;
}

/*
 * A locker with two waits, as two procs of one transaction have: either
 * may be the one that closes the cycle, whichever the detector sees first.
 */
static MunitResult
test_deadlock_two_waits(const MunitParameter p[], void *d)
{
	xtc_locker_t l, m, n;
	int i;
	(void)p; (void)d;

	for (i = 0; i < 2; i++) {
		dl_open(XTC_LOCK_VICTIM_DEFAULT, NULL);
		l = dl_locker(); m = dl_locker(); n = dl_locker();
		dl_hold(l, "p", XTC_LOCK_X);
		dl_hold(i ? n : m, i ? "r" : "q", XTC_LOCK_X);
		dl_hold(i ? m : n, i ? "q" : "r", XTC_LOCK_X);
		(void)dl_want(m, "p", XTC_LOCK_X);
		(void)dl_want(l, "q", XTC_LOCK_X);
		(void)dl_want(l, "r", XTC_LOCK_X);
		dl_run();
		munit_assert_int(g_dl_aborted, ==, 1);
	}
	return MUNIT_OK;
}

/*
 * A wait that was aborted and has not run yet is still queued and in
 * nobody's way.  T2 of test_deadlock_through_queue is ended by somebody
 * just before the pass, which must then find no deadlock.
 */
static MunitResult
test_deadlock_aborted_waiter(const MunitParameter p[], void *d)
{
	xtc_locker_t t1, t2, t3;
	int w1, w2, w3;
	(void)p; (void)d;

	dl_open(XTC_LOCK_VICTIM_DEFAULT, NULL);
	t1 = dl_locker(); t2 = dl_locker(); t3 = dl_locker();
	dl_hold(t1, "k1", XTC_LOCK_S);
	dl_hold(t3, "k2", XTC_LOCK_X);
	w2 = dl_want(t2, "k1", XTC_LOCK_X);
	w3 = dl_want(t3, "k1", XTC_LOCK_S);
	w1 = dl_want(t1, "k2", XTC_LOCK_X);
	g_dl_end = t2;
	dl_run();
	munit_assert_int(g_dl_aborted, ==, 0);
	munit_assert_int(g_dl_rc[w2], ==, XTC_E_DEADLK);
	munit_assert_int(g_dl_rc[w3], ==, XTC_OK);
	munit_assert_int(g_dl_rc[w1], !=, XTC_E_DEADLK);
	return MUNIT_OK;
}

static char *ug_hows[] = { (char *)"release_all", (char *)"failchk",
	(char *)"put", (char *)"downgrade", (char *)"kill", NULL };
static MunitParameterEnum ug_params[] = {
	{ (char *)"how", ug_hows },
	{ NULL, NULL }
};

static char *km_waits[] = { (char *)"inf", (char *)"timed", NULL };
static MunitParameterEnum km_params[] = {
	{ (char *)"wait", km_waits },
	{ NULL, NULL }
};

static MunitTest tests[] = {
	{ "/modes",              test_modes,              NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_grant",         test_wait_grant,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock",           test_deadlock,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/9_modes",            test_9_modes,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/custom_matrix",      test_custom_matrix,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/upgrade_downgrade",  test_upgrade_downgrade,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lock_vec",           test_lock_vec,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lock_vec_rollback",  test_lock_vec_rollback,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/stats_failchk",      test_stats_failchk,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/detect_on_block",    test_detect_on_block,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/victim_cycle",       test_victim_cycle,       NULL, NULL, MUNIT_TEST_OPTION_NONE, vc_params },
	{ "/reget_checks_other_holders", test_reget_checks_other_holders, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reget_never_weakens",        test_reget_never_weakens,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/downgrade_by_matrix",        test_downgrade_by_matrix,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/conversion_not_behind_waiter", test_conversion_not_behind_waiter, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/upgrade_honors_deadline",    test_upgrade_honors_deadline,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/upgrade_folds_entry",        test_upgrade_folds_entry,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/kill_then_release",          test_kill_then_release,          NULL, NULL, MUNIT_TEST_OPTION_NONE, km_params },
	{ "/aborted_waiter_not_granted", test_aborted_waiter_not_granted, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/grant_not_seen",             test_grant_not_seen,             NULL, NULL, MUNIT_TEST_OPTION_NONE, ug_params },
	{ "/upgrade_shared_locker",      test_upgrade_shared_locker,      NULL, NULL, MUNIT_TEST_OPTION_NONE, ux_params },
	{ "/deadlock_through_queue",     test_deadlock_through_queue,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_bystander",         test_deadlock_bystander,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_beside_crowd",      test_deadlock_beside_crowd,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_long_cycle",        test_deadlock_long_cycle,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/grant_taken_back",           test_grant_taken_back,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/victim_policies",            test_victim_policies,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_several",           test_deadlock_several,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_holders_first",     test_deadlock_holders_first,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_two_waits",         test_deadlock_two_waits,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_aborted_waiter",    test_deadlock_aborted_waiter,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_expired_only",      test_deadlock_expired_only,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deadlock_expired_bystanders", test_deadlock_expired_bystanders, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m13/lockmgr", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
