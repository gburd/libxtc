/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m8/test_scope.c -- A1 resource scope / bracket + A2 cancellation
 *	masking.  The unit-level proof that finalizers run LIFO on every
 *	exit path (normal close, xtc_exit_self, async kill, contained
 *	crash) and that a kill delivered inside a masked region is deferred
 *	until the mask lifts -- so a resource acquired in a masked acquire
 *	always registers its release.  The seed-replayable version of the
 *	same guarantee lives in test/sim/test_sim_scope.c.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_proc.h"
#include "xtc_alloc_audit.h"  /* /scope_loop_destroyed: nothing left */
#include "xtc_log.h"
#include "xtc_runtime.h"

/* ---------- shared observation state ---------- */

/* Finalizer order log: each finalizer appends its tag; the test asserts
 * the sequence is LIFO. */
#define LOG_MAX 16
static int   g_log[LOG_MAX];
static int   g_log_n;
static int   g_release_ran;
static int   g_use_ran;
static int   g_acquire_ran;

static void
log_reset(void)
{
	memset(g_log, 0, sizeof g_log);
	g_log_n = 0;
	g_release_ran = 0;
	g_use_ran = 0;
	g_acquire_ran = 0;
}

static void
fin_tag(void *arg)
{
	int tag = (int)(intptr_t)arg;
	if (g_log_n < LOG_MAX)
		g_log[g_log_n++] = tag;
}

/* ---------- 1. scope closes LIFO on the happy path ---------- */

static void
scope_normal_proc(void *arg)
{
	xtc_scope_t *s;
	(void)arg;
	s = xtc_scope_enter();
	if (s == NULL)
		return;
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)1);
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)2);
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)3);
	xtc_scope_leave(s);
}

static MunitResult
test_scope_normal_lifo(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	log_reset();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, scope_normal_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_log_n, ==, 3);
	munit_assert_int(g_log[0], ==, 3);   /* LIFO */
	munit_assert_int(g_log[1], ==, 2);
	munit_assert_int(g_log[2], ==, 1);
	return MUNIT_OK;
}

/* ---------- 2. scope finalizers run on xtc_exit_self ---------- */

static void
scope_exit_proc(void *arg)
{
	xtc_scope_t *s;
	(void)arg;
	s = xtc_scope_enter();
	if (s == NULL)
		return;
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)10);
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)20);
	/* Leave the scope OPEN and exit: the recovery-registry unwind must
	 * still run its finalizers LIFO. */
	(void)xtc_exit_self(0);
	/* NOTREACHED */
}

static MunitResult
test_scope_exit_self(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	log_reset();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, scope_exit_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_log_n, ==, 2);
	munit_assert_int(g_log[0], ==, 20);
	munit_assert_int(g_log[1], ==, 10);
	return MUNIT_OK;
}

/* ---------- 3. scope finalizers run on a contained crash ---------- */

static void
scope_crash_watcher(void *arg)
{
	xtc_pid_t *target = arg;
	uint64_t ref;
	void *m = NULL; size_t n = 0;
	if (xtc_monitor(*target, &ref) != XTC_OK)
		return;
	(void)xtc_recv(&m, &n, 2LL * 1000 * 1000 * 1000);
	if (m)
		xtc_free(m);
}

static void
scope_crash_proc(void *arg)
{
	xtc_scope_t *s;
	(void)arg;
	xtc_proc_recovery_arm_clean();   /* default: cleanup + exit on fault */
	s = xtc_scope_enter();
	if (s == NULL)
		return;
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)100);
	(void)xtc_scope_defer(s, fin_tag, (void *)(intptr_t)200);
	{
		volatile uintptr_t addr = 0x10;
		*(volatile int *)addr = 1;   /* boom -- contained fault */
	}
	xtc_scope_leave(s);              /* NOTREACHED */
}

static MunitResult
test_scope_contained_crash(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t faulter, watcher;
	(void)p; (void)d;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;   /* sanitizer owns SIGSEGV / flags recovery alloc */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif
	log_reset();
	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, scope_crash_proc, NULL, NULL,
	    &faulter), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, scope_crash_watcher, &faulter,
	    NULL, &watcher), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* The contained crash still ran both finalizers, LIFO. */
	munit_assert_int(g_log_n, ==, 2);
	munit_assert_int(g_log[0], ==, 200);
	munit_assert_int(g_log[1], ==, 100);
	return MUNIT_OK;
}

/* ---------- 4. xtc_bracket runs release on normal + error ---------- */

static int
bk_acquire(void **res, void *ud)
{
	(void)ud;
	g_acquire_ran = 1;
	*res = (void *)(intptr_t)0xB00C;
	return XTC_OK;
}
static int
bk_use_ok(void *res, void *ud)
{
	(void)ud;
	munit_assert_ptr_equal(res, (void *)(intptr_t)0xB00C);
	g_use_ran = 1;
	return XTC_OK;
}
static int
bk_use_err(void *res, void *ud)
{
	(void)res; (void)ud;
	g_use_ran = 1;
	return XTC_E_INVAL;
}
static void
bk_release(void *res, void *ud)
{
	(void)ud;
	munit_assert_ptr_equal(res, (void *)(intptr_t)0xB00C);
	g_release_ran = 1;
}

static int g_bracket_rc;

static void
bracket_ok_proc(void *arg)
{
	(void)arg;
	g_bracket_rc = xtc_bracket(bk_acquire, bk_use_ok, bk_release, NULL);
}
static void
bracket_err_proc(void *arg)
{
	(void)arg;
	g_bracket_rc = xtc_bracket(bk_acquire, bk_use_err, bk_release, NULL);
}

static MunitResult
test_bracket_release_normal(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	log_reset();
	g_bracket_rc = 0x7fff;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, bracket_ok_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_acquire_ran, ==, 1);
	munit_assert_int(g_use_ran, ==, 1);
	munit_assert_int(g_release_ran, ==, 1);
	munit_assert_int(g_bracket_rc, ==, XTC_OK);
	return MUNIT_OK;
}

static MunitResult
test_bracket_release_on_error(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	log_reset();
	g_bracket_rc = 0x7fff;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, bracket_err_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_release_ran, ==, 1);         /* released anyway */
	munit_assert_int(g_bracket_rc, ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* ---------- 5. masking: kill deferred until unmask ---------- */

/* The masked body: while masked, spin a few yields.  Another proc (the
 * killer) sets kill_pending mid-way; the body must NOT be unwound until
 * xtc_uncancelable returns.  We record whether the body ran to
 * completion and whether the scope's finalizer ran. */
static int g_masked_completed;
static int g_masked_fin_ran;
static xtc_pid_t   g_mask_target;

static void
mask_fin(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_masked_fin_ran, 1, xtc_mo_seq_cst);
}

static int
masked_body(void *ud)
{
	xtc_scope_t *s = ud;
	int i;
	/* Acquire a resource (defer its finalizer) INSIDE the masked
	 * region, then yield so the killer can fire.  The kill must be
	 * deferred: this body must complete and register cleanly. */
	(void)xtc_scope_defer(s, mask_fin, NULL);
	for (i = 0; i < 8; i++)
		xtc_yield();
	xtc_atomic_store_i32(&g_masked_completed, 1, xtc_mo_seq_cst);
	return XTC_OK;
}

static void
mask_target_proc(void *arg)
{
	xtc_scope_t *s;
	(void)arg;
	s = xtc_scope_enter();
	if (s == NULL)
		return;
	(void)xtc_uncancelable(masked_body, s);
	/* On return from the masked region a deferred kill is honored at
	 * the next park; the scope's finalizer runs on the unwind. */
	xtc_scope_leave(s);   /* may not reach if killed after unmask */
}

static void
mask_killer_proc(void *arg)
{
	int i;
	(void)arg;
	/* Let the target enter its masked region, then kill it. */
	for (i = 0; i < 3; i++)
		xtc_yield();
	(void)xtc_exit_pid(g_mask_target, 9);
}

static MunitResult
test_mask_defers_kill(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t killer;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_masked_completed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_masked_fin_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mask_target_proc, NULL, NULL,
	    &g_mask_target), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mask_killer_proc, NULL, NULL,
	    &killer), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* The masked body completed despite the mid-region kill... */
	munit_assert_int(xtc_atomic_load_i32(&g_masked_completed,
	                     xtc_mo_seq_cst),
	    ==, 1);
	/* ...and the resource's finalizer still ran (on close or unwind). */
	munit_assert_int(xtc_atomic_load_i32(&g_masked_fin_ran, xtc_mo_seq_cst),
	    ==, 1);
	return MUNIT_OK;
}

/* ---------- 6. off-proc calls are safe no-ops / direct-run ---------- */

static MunitResult
test_offproc_safe(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* Off a proc: scope_open returns NULL, bracket honors the contract
	 * directly, uncancelable just runs the body. */
	munit_assert_ptr_null(xtc_scope_enter());
	log_reset();
	munit_assert_int(xtc_bracket(bk_acquire, bk_use_ok, bk_release, NULL),
	    ==, XTC_OK);
	munit_assert_int(g_release_ran, ==, 1);
	munit_assert_int(xtc_cancel_requested(), ==, 0);
	return MUNIT_OK;
}

/* ---------- 7. A4: the recovery walk runs each record once ---------- */

/*
 * effects/probe5: scope A's finalizer parks, scope B's counts, the proc
 * faults, and a sibling kills it while A's finalizer is parked in the
 * fault branch's recovery walk.  2.1.1 walked unmasked and zeroed
 * n_recov only after the loop, so the kill unwound into the exit path,
 * whose walk ran B's marker again on the freed scope: "free(): double
 * free detected in tcache 2", abort.
 */
#define MS (1000LL * 1000)
static int g_b_runs, g_a_done, g_after;
static xtc_pid_t g_rw_target;

static void
rw_fin_a_park(void *x)
{
	(void)x;
	(void)xtc_proc_sleep(50 * MS);
	xtc_atomic_store_i32(&g_a_done, 1, xtc_mo_seq_cst);
}

static void
rw_fin_b(void *x)
{
	(void)x;
	xtc_atomic_fetch_add_i32(&g_b_runs, 1, xtc_mo_seq_cst);
}

static void
rw_killer(void *x)
{
	(void)x;
	(void)xtc_proc_sleep(15 * MS); /* lands while fin_a parks */
	(void)xtc_exit_pid(g_rw_target, 7);
}

static void
rw_fault_target(void *x)
{
	xtc_scope_t *a = xtc_scope_enter(), *b = xtc_scope_enter();
	volatile uintptr_t bad = 0x10;
	(void)x;
	if (a == NULL || b == NULL)
		return;
	(void)xtc_scope_defer(a, rw_fin_a_park, NULL); /* record 0: parks */
	(void)xtc_scope_defer(b, rw_fin_b, NULL);      /* record 1: first */
	(void)xtc_proc_sleep(5 * MS);
	*(volatile int *)bad = 1; /* contained fault -> default frame */
}

/* The same walk reached through xtc_proc_recovery_cleanup, no fault, so
 * it also runs under ASan (which owns SIGSEGV). */
static void
rw_cleanup_target(void *x)
{
	xtc_scope_t *a = xtc_scope_enter(), *b = xtc_scope_enter();
	(void)x;
	if (a == NULL || b == NULL)
		return;
	(void)xtc_scope_defer(a, rw_fin_a_park, NULL);
	(void)xtc_scope_defer(b, rw_fin_b, NULL);
	(void)xtc_proc_sleep(5 * MS);
	xtc_proc_recovery_cleanup();
	xtc_atomic_store_i32(&g_after, 1,
	    xtc_mo_seq_cst); /* the walk returned */
}

static void
rw_run(xtc_proc_fn target)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t k;
	xtc_atomic_store_i32(&g_b_runs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_a_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_after, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, target, NULL, NULL, &g_rw_target),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rw_killer, NULL, NULL, &k), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}

static MunitResult
test_recovery_fault_kill_once(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP; /* sanitizer owns SIGSEGV */
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#endif
#endif
	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	rw_run(rw_fault_target);
	munit_assert_int(xtc_atomic_load_i32(&g_b_runs, xtc_mo_seq_cst), ==, 1);
	/* The walk is masked: the kill did not cut A's finalizer short. */
	munit_assert_int(xtc_atomic_load_i32(&g_a_done, xtc_mo_seq_cst), ==, 1);
	return MUNIT_OK;
}

static MunitResult
test_recovery_cleanup_kill_once(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	rw_run(rw_cleanup_target);
	munit_assert_int(xtc_atomic_load_i32(&g_b_runs, xtc_mo_seq_cst), ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_a_done, xtc_mo_seq_cst), ==, 1);
	/* The kill was latched and fires at the next delivery point, after
	 * cleanup returned. */
	munit_assert_int(xtc_atomic_load_i32(&g_after, xtc_mo_seq_cst), ==, 1);
	return MUNIT_OK;
}

/* A record that exits: the exit path's walk must start BELOW it (the
 * record was popped before it ran), not run it, and the ones above it,
 * again.  The masking above cannot cover this: an exit is explicit. */
static int g_exit_cb_runs, g_low_cb_runs;

static void
rw_exit_cb(void *x)
{
	(void)x;
	if (xtc_atomic_fetch_add_i32(&g_exit_cb_runs, 1, xtc_mo_seq_cst) == 0)
		(void)xtc_exit_self(3);
}

static void
rw_low_cb(void *x)
{
	(void)x;
	xtc_atomic_fetch_add_i32(&g_low_cb_runs, 1, xtc_mo_seq_cst);
}

static void
rw_exit_target(void *x)
{
	(void)x;
	(void)xtc_proc_recovery_track(rw_low_cb, NULL);  /* record 0 */
	(void)xtc_proc_recovery_track(rw_exit_cb, NULL); /* record 1 */
	xtc_proc_recovery_cleanup();
}

static MunitResult
test_recovery_record_exits_once(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	xtc_atomic_store_i32(&g_exit_cb_runs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_low_cb_runs, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rw_exit_target, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_atomic_load_i32(&g_exit_cb_runs, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_low_cb_runs, xtc_mo_seq_cst),
	    ==, 1);
	return MUNIT_OK;
}

/* ---------- 8. A6: xtc_scope_leave runs its finalizers masked ---------- */

/*
 * effects case 1: a scope with an older finalizer and a parking one is
 * closed, and a sibling kills the proc while the parking one sleeps.
 * 2.1.1 detached the scope's recovery marker first and ran the
 * finalizers unmasked: the kill unwound out of the close, the older
 * finalizer never ran (old_fin=0) and the scope leaked.
 */
static int g_old_fin, g_park_fin_done, g_after_close;
static xtc_pid_t g_close_target;

static void
cl_fin_old(void *a)
{
	(void)a;
	xtc_atomic_fetch_add_i32(&g_old_fin, 1, xtc_mo_seq_cst);
}

static void
cl_fin_park(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(50 * MS);
	xtc_atomic_store_i32(&g_park_fin_done, 1, xtc_mo_seq_cst);
}

static void
cl_fin_exit(void *a)
{
	(void)a;
	(void)xtc_exit_self(0);
}

static void
cl_kill_target(void *a)
{
	xtc_scope_t *s = xtc_scope_enter();
	(void)a;
	if (s == NULL)
		return;
	(void)xtc_scope_defer(s, cl_fin_old, NULL);
	(void)xtc_scope_defer(s, cl_fin_park, NULL);
	xtc_scope_leave(s);
	xtc_atomic_store_i32(&g_after_close, 1,
	    xtc_mo_seq_cst); /* the latched kill fires first */
}

static void
cl_exit_target(void *a)
{
	xtc_scope_t *s = xtc_scope_enter();
	(void)a;
	if (s == NULL)
		return;
	(void)xtc_scope_defer(s, cl_fin_old, NULL);
	(void)xtc_scope_defer(s, cl_fin_exit, NULL);
	xtc_scope_leave(s);
	xtc_atomic_store_i32(&g_after_close, 1,
	    xtc_mo_seq_cst); /* NOTREACHED: cl_fin_exit exits */
}

static void
cl_killer(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(10 * MS);
	(void)xtc_exit_pid(g_close_target, 7);
}

/* Run `target`, and a killer when `kill`, to quiescence. */
static void
cl_run(xtc_proc_fn target, int kill)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t k;
	int rc;
	xtc_atomic_store_i32(&g_old_fin, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_park_fin_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_after_close, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	rc = xtc_proc_spawn(loop, target, NULL, NULL, &g_close_target);
	munit_assert_int(rc, ==, XTC_OK);
	if (kill) {
		rc = xtc_proc_spawn(loop, cl_killer, NULL, NULL, &k);
		munit_assert_int(rc, ==, XTC_OK);
	}
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}

static MunitResult
test_scope_close_kill_masked(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	cl_run(cl_kill_target, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_park_fin_done, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_old_fin, xtc_mo_seq_cst), ==,
	    1);
	/* The kill was latched, not lost: it fired at the end of the close. */
	munit_assert_int(xtc_atomic_load_i32(&g_after_close, xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

static MunitResult
test_scope_close_fin_exits(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	cl_run(cl_exit_target, 0);
	/* The finalizer that exited left the older one to the recovery
	 * walk, which ran it once (and freed the scope: ASan/LSan). */
	munit_assert_int(xtc_atomic_load_i32(&g_old_fin, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_after_close, xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

/* ---------- the tracked-unlock pattern (2.5, davros report 29.4) ----
 *
 * A contained fault releases nothing the proc held, so a plain mutex it
 * was holding stays locked and the next contender -- an OS thread, not
 * a fiber -- blocks for good.  davros wrapped every locked region in
 * xtc_proc_critical_enter instead, which turns any fault there into a
 * process abort: correct, but it throws away the containment libxtc
 * otherwise gives every request.
 *
 * With xtc_proc_recovery_untrack (2.5) the pattern needs no allocation
 * and no scope: track the unlock on acquire, untrack it on release.
 * These three cases are the whole contract.
 */
static pthread_mutex_t g_tu_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_tu_unlocks;      /* times the tracked unlock ran */

static void
tu_unlock(void *arg)
{
	(void)arg;
	g_tu_unlocks++;
	(void)pthread_mutex_unlock(&g_tu_lock);
}

/* 1 iff the mutex is free, and leaves it free. */
static int
tu_lock_is_free(void)
{
	if (pthread_mutex_trylock(&g_tu_lock) != 0)
		return 0;
	(void)pthread_mutex_unlock(&g_tu_lock);
	return 1;
}

/* Faults while holding the lock, WITH the pattern: the recovery
 * registry runs the tracked unlock, so the lock comes back. */
static void
tu_fault_tracked(void *arg)
{
	(void)arg;
	xtc_proc_recovery_arm_clean();
	(void)pthread_mutex_lock(&g_tu_lock);
	(void)xtc_proc_recovery_track(tu_unlock, NULL);
	{
		volatile uintptr_t addr = 0x10;
		/* boom, inside the locked region */
		*(volatile int *)addr = 1;
	}
	(void)xtc_proc_recovery_untrack(tu_unlock, NULL);   /* NOTREACHED */
	(void)pthread_mutex_unlock(&g_tu_lock);
}

/* The same fault WITHOUT the pattern: the fault is contained, and the
 * lock stays held -- the behaviour the report is about. */
static void
tu_fault_untracked(void *arg)
{
	(void)arg;
	xtc_proc_recovery_arm_clean();
	(void)pthread_mutex_lock(&g_tu_lock);
	{
		volatile uintptr_t addr = 0x10;
		*(volatile int *)addr = 1;
	}
	(void)pthread_mutex_unlock(&g_tu_lock);   /* NOTREACHED */
}

/* Takes and releases the lock normally, untracking as it goes, then
 * returns: the proc's exit must NOT unlock a second time. */
static void
tu_normal(void *arg)
{
	(void)arg;
	(void)pthread_mutex_lock(&g_tu_lock);
	(void)xtc_proc_recovery_track(tu_unlock, NULL);
	(void)xtc_proc_recovery_untrack(tu_unlock, NULL);
	(void)pthread_mutex_unlock(&g_tu_lock);
}

/* Nested regions: the untrack must drop the NEWEST matching record, so
 * two tracked unlocks of the same (fn, arg) unwind one at a time. */
static void
tu_nested(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_proc_recovery_track(tu_unlock, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_recovery_track(tu_unlock, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_recovery_untrack(tu_unlock, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_recovery_untrack(tu_unlock, NULL), ==,
	    XTC_OK);
	/* Both gone: a third must say so rather than removing something
	 * else. */
	munit_assert_int(xtc_proc_recovery_untrack(tu_unlock, NULL), ==,
	    XTC_E_NOTFOUND);
}

static int
tu_skip_sanitizer(void)
{
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return 1;   /* sanitizer owns SIGSEGV / flags recovery alloc */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return 1;
#  endif
	return 0;
#else
	return 0;
#endif
}

/* THE REGRESSION (29.4): with the pattern the fault leaves the mutex
 * free; without it the mutex stays locked.  The second half is the
 * fail-before -- it is what davros measured and worked around. */
static MunitResult
test_recovery_untrack_lock(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;
	if (tu_skip_sanitizer())
		return MUNIT_SKIP;

	g_tu_unlocks = 0;
	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(tu_lock_is_free(), ==, 1);

	/* With the pattern: the contained fault releases the lock. */
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, tu_fault_tracked, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_tu_unlocks, ==, 1);
	munit_assert_int(tu_lock_is_free(), ==, 1);

	/* Without it: the same contained fault leaves the lock held.  This
	 * is the state that wedges the next contender, so assert it rather
	 * than assume it. */
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, tu_fault_untracked, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(tu_lock_is_free(), ==, 0);
	/* Leave it free for whatever runs next. */
	(void)pthread_mutex_unlock(&g_tu_lock);
	munit_assert_int(tu_lock_is_free(), ==, 1);
	return MUNIT_OK;
}

/* A normal unlock untracks, so the proc's exit does not unlock again.
 * Without the untrack the record would run at exit and release a mutex
 * the proc no longer holds -- undefined for a normal pthread mutex, and
 * on a lock another thread had since taken, a release of someone
 * else's. */
static MunitResult
test_recovery_untrack_no_double(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;

	g_tu_unlocks = 0;
	munit_assert_int(tu_lock_is_free(), ==, 1);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, tu_normal, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* The tracked unlock never ran: the proc released the lock itself
	 * and withdrew the record first. */
	munit_assert_int(g_tu_unlocks, ==, 0);
	munit_assert_int(tu_lock_is_free(), ==, 1);
	return MUNIT_OK;
}

/* LIFO and the error cases. */
static MunitResult
test_recovery_untrack_nested(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, tu_nested, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* Off a proc it is XTC_E_STATE, as xtc_proc_recovery_untrack_fd
	 * reports there, whatever the arguments. */
	munit_assert_int(xtc_proc_recovery_untrack(tu_unlock, NULL), ==,
	    XTC_E_STATE);
	munit_assert_int(xtc_proc_recovery_untrack(NULL, NULL), ==,
	    XTC_E_STATE);
	return MUNIT_OK;
}

/* ---------- a proc freed with its loop does not unwind ----------
 *
 * A loop finalized with a proc still parked on it frees the proc without
 * running what it registered: no scope finalizer, no recovery record, no
 * at-exit hook (davros report 67).  They would run off their fiber, on
 * the destroying thread.  What the teardown does do: it frees the scope
 * itself (the allocation auditor sees nothing left; the finalizers here
 * own no memory), it says at debug level what did not run, and it leaves
 * alone a proc that did unwind (killed before the stop), whose finalizer
 * ran once and only once.
 */
#define LD_MS (1000LL * 1000)
static int g_ld_fin, g_ld_rec, g_ld_hook, g_ld_victim_fin;
static xtc_pid_t g_ld_victim;
static char g_ld_log[2048];
static size_t g_ld_log_n;

static void
ld_fin(void *arg)
{
	xtc_atomic_fetch_add_i32(arg, 1, xtc_mo_seq_cst);
}

static int
ld_sink(void *user, xtc_log_level_t lvl, const char *line, size_t len)
{
	(void)user;
	(void)lvl;
	if (g_ld_log_n + len < sizeof g_ld_log) {
		memcpy(g_ld_log + g_ld_log_n, line, len);
		g_ld_log_n += len;
		g_ld_log[g_ld_log_n] = '\0';
	}
	return 0;
}

/* One open scope, one recovery record, one at-exit hook; then parks for
 * good.  arg: the counter its scope's finalizer bumps. */
static void
ld_parked_proc(void *arg)
{
	xtc_scope_t *s = xtc_scope_enter();
	void *m;
	size_t n;

	if (s == NULL || xtc_scope_defer(s, ld_fin, arg) != XTC_OK)
		return;
	if (arg == &g_ld_fin &&
	    (xtc_proc_recovery_track(ld_fin, &g_ld_rec) != XTC_OK ||
	     xtc_proc_at_exit(ld_fin, &g_ld_hook) != XTC_OK))
		return;
	(void)xtc_recv(&m, &n, XTC_FOREVER);
}

static void
ld_stopper(void *arg)
{
	(void)xtc_proc_sleep(5 * LD_MS);  /* both parked */
	(void)xtc_exit_pid(g_ld_victim, 1);
	(void)xtc_proc_sleep(5 * LD_MS);  /* the victim has unwound */
	(void)xtc_loop_stop(arg);
}

static void
ld_run(void)
{
	xtc_loop_t *loop = NULL;

	xtc_atomic_store_i32(&g_ld_fin, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ld_rec, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ld_hook, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ld_victim_fin, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ld_parked_proc, &g_ld_fin, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ld_parked_proc, &g_ld_victim_fin,
	    NULL, &g_ld_victim), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ld_stopper, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}

static MunitResult
test_scope_loop_destroyed(const MunitParameter p[], void *d)
{
	xtc_log_opts_t lo = XTC_LOG_OPTS_INIT;
	xtc_log_t *log = NULL;
	size_t c0 = 0, c1 = 0;
	(void)p; (void)d;

	ld_run();   /* unaudited: the process-wide caches are made once */
	lo.sink = ld_sink;
	lo.sink_fd = -1;
	lo.floor = XTC_LOG_DEBUG;
	munit_assert_int(xtc_log_create(&lo, &log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(log), ==, XTC_OK);
	munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
	xtc_alloc_audit_stats(&c0, NULL);
	ld_run();
	xtc_alloc_audit_stats(&c1, NULL);
	(void)xtc_runtime_set_alloc_audit(0);
	(void)xtc_log_drain(log);
	munit_assert_int(xtc_log_set_default(NULL), ==, XTC_OK);
	xtc_log_destroy(log);

	/* Nothing the parked proc registered ran. */
	munit_assert_int(xtc_atomic_load_i32(&g_ld_fin, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_int(xtc_atomic_load_i32(&g_ld_rec, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_int(xtc_atomic_load_i32(&g_ld_hook, xtc_mo_seq_cst), ==,
	    0);
	/* The killed one unwound, once. */
	munit_assert_int(xtc_atomic_load_i32(&g_ld_victim_fin, xtc_mo_seq_cst),
	    ==, 1);
	/* The scope went with the loop. */
	munit_assert_size(c1, ==, c0);
	munit_assert_not_null(strstr(g_ld_log,
	    "freed 1 proc(s) that had not unwound; their 2 recovery "
	    "record(s) (1 open scope(s)) and 1 at-exit hook(s) did not run"));
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/scope_normal_lifo",     test_scope_normal_lifo,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/scope_exit_self",       test_scope_exit_self,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/scope_contained_crash", test_scope_contained_crash, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bracket_release_normal", test_bracket_release_normal, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bracket_release_on_error", test_bracket_release_on_error, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mask_defers_kill",      test_mask_defers_kill,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offproc_safe",          test_offproc_safe,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_fault_kill_once", test_recovery_fault_kill_once, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_cleanup_kill_once", test_recovery_cleanup_kill_once, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_record_exits_once", test_recovery_record_exits_once, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/scope_close_kill_masked", test_scope_close_kill_masked, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/scope_close_fin_exits", test_scope_close_fin_exits, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_untrack_lock", test_recovery_untrack_lock, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_untrack_no_double", test_recovery_untrack_no_double, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_untrack_nested", test_recovery_untrack_nested, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/scope_loop_destroyed", test_scope_loop_destroyed, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m8/scope", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
