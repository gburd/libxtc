/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_sup.c -- verifies M10 supervisor.
 */

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_orc.h"
#include "xtc_inspect.h"
#include "xtc_reg.h"
#include "xtc_int.h"
#include "os_alloc.h" /* __os_alloc_set_hook: fail a respawn */

/* Shared counter that flapping children bump on each spawn. */
static int g_spawn_count;
static int g_target_spawns;

static void
flapper_proc(void *arg)
{
	void *msg; size_t sz;
	(void)arg;
	__os_atomic_fetch_add_i32(&g_spawn_count, 1);
	if (__os_atomic_load_i32(&g_spawn_count) < g_target_spawns) {
		/* Die abnormally so the supervisor restarts us. */
		xtc_exit_self(7);
	}
	/* Otherwise stay alive briefly using a yield-based wait so we
	 * don't block the loop thread. */
	(void)xtc_recv(&msg, &sz, 50 * 1000 * 1000);
	if (msg) __os_free(msg);
}

/* The supervisor restarts a flapping child until it reaches a target
 * spawn count, then the child stays alive.  The test uses a separate
 * watchdog proc that polls until the target spawn count is reached,
 * then asks the supervisor to stop so xtc_loop_run can return. */
static xtc_supervisor_t *g_sup_for_watch;

static void
watch_proc(void *arg)
{
	void *msg; size_t sz;
	(void)arg;
	while (__os_atomic_load_i32(&g_spawn_count) < g_target_spawns) {
		/* Yield-based polling so we don't block the loop thread. */
		(void)xtc_recv(&msg, &sz, 5 * 1000 * 1000);   /* 5ms */
		if (msg) __os_free(msg);
	}
	/* Brief settle to let the supervisor record the last restart. */
	(void)xtc_recv(&msg, &sz, 50 * 1000 * 1000);
	if (msg) __os_free(msg);
	(void)xtc_sup_stop(g_sup_for_watch);
}

static MunitResult
test_supervisor_restarts(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[1];
	xtc_pid_t watcher_pid;
	(void)p; (void)d;

	__os_atomic_store_i32(&g_spawn_count, 0);
	g_target_spawns = 3;
	opts.max_restarts = 5;
	opts.period_ns    = 1000LL * 1000 * 1000;

	memset(&kids[0], 0, sizeof kids[0]);
	kids[0].size = sizeof kids[0];
	kids[0].name   = "flapper";
	kids[0].fn     = flapper_proc;
	kids[0].arg    = NULL;
	kids[0].policy = XTC_RESTART_TRANSIENT;   /* restart only on abnormal exit */

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &sup), ==, XTC_OK);
	g_sup_for_watch = sup;
	munit_assert_int(xtc_proc_spawn(loop, watch_proc, NULL, NULL,
	    &watcher_pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(__os_atomic_load_i32(&g_spawn_count), ==, g_target_spawns);
	munit_assert_int(xtc_sup_n_restarts(sup), >=, g_target_spawns - 1);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

/* one_for_all: when one child crashes, all siblings are killed and
 * restarted in order.  We track per-child spawn counts and verify
 * that crashing child A also restarts child B. */
static int g_ofa_a_spawns;
static int g_ofa_b_spawns;
static int g_ofa_target_a_crashes;

static void ofa_a(void *arg) {
	void *m; size_t s;
	(void)arg;
	__os_atomic_fetch_add_i32(&g_ofa_a_spawns, 1);
	if (__os_atomic_load_i32(&g_ofa_a_spawns) <= g_ofa_target_a_crashes) {
		(void)xtc_recv(&m, &s, 20 * 1000 * 1000);
		if (m) __os_free(m);
		xtc_exit_self(7);
	}
	(void)xtc_recv(&m, &s, 200 * 1000 * 1000);
	if (m) __os_free(m);
}
static void ofa_b(void *arg) {
	void *m; size_t s;
	(void)arg;
	__os_atomic_fetch_add_i32(&g_ofa_b_spawns, 1);
	for (;;) {
		(void)xtc_recv(&m, &s, 200 * 1000 * 1000);
		if (m) __os_free(m);
	}
}

static void ofa_watch(void *arg) {
	void *m; size_t s;
	xtc_supervisor_t *sup = arg;
	while (__os_atomic_load_i32(&g_ofa_b_spawns) < 2) {
		(void)xtc_recv(&m, &s, 5 * 1000 * 1000);
		if (m) __os_free(m);
	}
	(void)xtc_sup_stop(sup);
}

static MunitResult
test_one_for_all(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[2];
	xtc_pid_t wpid;
	(void)p; (void)d;

	__os_atomic_store_i32(&g_ofa_a_spawns, 0);
	__os_atomic_store_i32(&g_ofa_b_spawns, 0);
	g_ofa_target_a_crashes = 1;
	opts.strategy = XTC_SUP_ONE_FOR_ALL;
	opts.max_restarts = 5;
	opts.period_ns    = 1000LL * 1000 * 1000;

	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[1].size = sizeof kids[1];
	kids[0].name = "a"; kids[0].fn = ofa_a; kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "b"; kids[1].fn = ofa_b; kids[1].policy = XTC_RESTART_TRANSIENT;

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ofa_watch, sup, NULL, &wpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(__os_atomic_load_i32(&g_ofa_b_spawns), >=, 2);
	munit_assert_int(__os_atomic_load_i32(&g_ofa_a_spawns), >=, 2);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

/* rest_for_one: when child N crashes, children N..end restart;
 * children 0..N-1 are unaffected. */
static int g_rfo_a_spawns;
static int g_rfo_b_spawns;
static int g_rfo_c_spawns;
static int g_rfo_target_b_crashes;

static void rfo_long_running(int *counter) {
	void *m; size_t s;
	__os_atomic_fetch_add_i32(counter, 1);
	for (;;) {
		(void)xtc_recv(&m, &s, 200 * 1000 * 1000);
		if (m) __os_free(m);
	}
}
static void rfo_a(void *arg) { (void)arg; rfo_long_running(&g_rfo_a_spawns); }
static void rfo_c(void *arg) { (void)arg; rfo_long_running(&g_rfo_c_spawns); }
static void rfo_b(void *arg) {
	void *m; size_t s;
	(void)arg;
	__os_atomic_fetch_add_i32(&g_rfo_b_spawns, 1);
	if (__os_atomic_load_i32(&g_rfo_b_spawns) <= g_rfo_target_b_crashes) {
		(void)xtc_recv(&m, &s, 20 * 1000 * 1000);
		if (m) __os_free(m);
		xtc_exit_self(7);
	}
	for (;;) {
		(void)xtc_recv(&m, &s, 200 * 1000 * 1000);
		if (m) __os_free(m);
	}
}
static void rfo_watch(void *arg) {
	void *m; size_t s;
	xtc_supervisor_t *sup = arg;
	while (__os_atomic_load_i32(&g_rfo_c_spawns) < 2) {
		(void)xtc_recv(&m, &s, 5 * 1000 * 1000);
		if (m) __os_free(m);
	}
	(void)xtc_sup_stop(sup);
}

static MunitResult
test_rest_for_one(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[3];
	xtc_pid_t wpid;
	(void)p; (void)d;

	__os_atomic_store_i32(&g_rfo_a_spawns, 0);
	__os_atomic_store_i32(&g_rfo_b_spawns, 0);
	__os_atomic_store_i32(&g_rfo_c_spawns, 0);
	g_rfo_target_b_crashes = 1;
	opts.strategy = XTC_SUP_REST_FOR_ONE;
	opts.max_restarts = 5;
	opts.period_ns    = 1000LL * 1000 * 1000;

	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[1].size = sizeof kids[1];
	kids[2].size = sizeof kids[2];
	kids[0].name = "a"; kids[0].fn = rfo_a; kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "b"; kids[1].fn = rfo_b; kids[1].policy = XTC_RESTART_TRANSIENT;
	kids[2].name = "c"; kids[2].fn = rfo_c; kids[2].policy = XTC_RESTART_TRANSIENT;

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 3, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rfo_watch, sup, NULL, &wpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* a should NOT have been restarted (it's before the crashing b). */
	munit_assert_int(__os_atomic_load_i32(&g_rfo_a_spawns), ==, 1);
	/* b restarted (it crashed). */
	munit_assert_int(__os_atomic_load_i32(&g_rfo_b_spawns), >=, 2);
	/* c restarted (it's after b). */
	munit_assert_int(__os_atomic_load_i32(&g_rfo_c_spawns), >=, 2);

	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

/* Restart intensity exceeded: the supervisor itself exits. */
static int g_intensity_count;
static void
fast_flapper(void *arg)
{
	(void)arg;
	__os_atomic_fetch_add_i32(&g_intensity_count, 1);
	xtc_exit_self(1);   /* always die abnormally */
}

static MunitResult
test_intensity_exceeded(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[1];
	(void)p; (void)d;

	__os_atomic_store_i32(&g_intensity_count, 0);

	opts.max_restarts = 3;
	opts.period_ns    = 5LL * 1000 * 1000 * 1000;

	memset(&kids[0], 0, sizeof kids[0]);
	kids[0].size = sizeof kids[0];
	kids[0].name   = "fast";
	kids[0].fn     = fast_flapper;
	kids[0].policy = XTC_RESTART_PERMANENT;

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Supervisor died (alive=0); restarts at most max_restarts+1.
	 * The +1 is the initial spawn. */
	munit_assert_int(xtc_sup_alive(sup), ==, 0);
	munit_assert_int(__os_atomic_load_i32(&g_intensity_count), <=,
	    opts.max_restarts + 2);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

/* SIMPLE_ONE_FOR_ONE: a 0-child pool grows on demand via
 * xtc_sup_add_child; TEMPORARY children are reclaimed (not restarted)
 * when they exit -- the session-pool policy. */
static _Atomic int g_sofo_ran;
static void
sofo_session(void *arg)
{
	(void)arg;
	atomic_fetch_add(&g_sofo_ran, 1);   /* run once, then exit */
}
struct sofo_state { xtc_supervisor_t *sup; int added; };
static void
sofo_manager(void *arg)
{
	struct sofo_state *s = arg;
	xtc_child_spec_t spec;
	xtc_pid_t pid;
	void *m; size_t n;
	int i;
	for (i = 0; i < 3; i++) {
		memset(&spec, 0, sizeof spec);
		spec.size = sizeof spec;
		spec.name = "session";
		spec.fn = sofo_session;
		spec.policy = XTC_RESTART_TEMPORARY;
		if (xtc_sup_add_child(s->sup, &spec, &pid) == XTC_OK &&
		    !xtc_pid_is_none(pid))
			s->added++;
	}
	/* Yield so the spawned sessions run to completion. */
	(void)xtc_recv(&m, &n, 200LL * 1000 * 1000);
	(void)xtc_sup_stop(s->sup);
}

static MunitResult
test_simple_one_for_one(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_supervisor_t *sup = NULL;
	struct sofo_state st = { NULL, 0 };
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	xtc_pid_t mgr;
	(void)p; (void)d;

	atomic_store(&g_sofo_ran, 0);
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	/* Start with zero children -- the pool is filled dynamically. */
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==, XTC_OK);
	st.sup = sup;
	popts.name = "mgr";
	munit_assert_int(xtc_proc_spawn(loop, sofo_manager, &st, &popts, &mgr),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);

	munit_assert_int(st.added, ==, 3);            /* 3 spawned on demand */
	munit_assert_int(atomic_load(&g_sofo_ran), ==, 3);  /* all ran */
	return MUNIT_OK;
}

/* Bounded pool: max_children caps live dynamic children.  A manager
 * spawns long-lived (permanent, blocking) children up to the cap, then
 * one more, which must be rejected with XTC_E_RESOURCE. */
static _Atomic int g_pool_alive;
static void
pool_worker(void *arg)
{
	void *m; size_t n;
	(void)arg;
	atomic_fetch_add(&g_pool_alive, 1);
	(void)xtc_recv(&m, &n, 10LL * 1000 * 1000 * 1000);  /* block, stay alive */
	atomic_fetch_sub(&g_pool_alive, 1);
}
struct pool_state { xtc_supervisor_t *sup; int over_cap_rc; int live_at_cap; };
static void
pool_manager(void *arg)
{
	struct pool_state *s = arg;
	xtc_child_spec_t spec;
	xtc_pid_t pid;
	int i, rc;
	memset(&spec, 0, sizeof spec);
	spec.size = sizeof spec;
	spec.name = "pw";
	spec.fn = pool_worker;
	spec.policy = XTC_RESTART_PERMANENT;
	for (i = 0; i < 2; i++)
		(void)xtc_sup_add_child(s->sup, &spec, &pid);   /* fill the cap (2) */
	xtc_proc_sleep(20LL * 1000 * 1000);                 /* let them go alive */
	s->live_at_cap = xtc_sup_n_alive(s->sup);
	rc = xtc_sup_add_child(s->sup, &spec, &pid);        /* over the cap */
	s->over_cap_rc = rc;
	(void)xtc_sup_stop(s->sup);
}
static MunitResult
test_pool_max_children(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_supervisor_t *sup = NULL;
	struct pool_state st = { NULL, XTC_OK, 0 };
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	(void)p; (void)d;
	atomic_store(&g_pool_alive, 0);
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	opts.max_children = 2;
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==, XTC_OK);
	st.sup = sup;
	munit_assert_int(xtc_proc_spawn(loop, pool_manager, &st, &popts, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(st.live_at_cap, ==, 2);
	munit_assert_int(st.over_cap_rc, ==, XTC_E_RESOURCE);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	return MUNIT_OK;
}


/*
 * The child spawn must be ATOMIC with establishing the monitor.
 *
 * xtc_proc_spawn followed by xtc_monitor leaves a window in which the child is
 * runnable but unmonitored.  A child that finishes inside it is reaped before
 * the monitor lands, so the DOWN arrives as XTC_DOWN_NOPROC and the REAL reason
 * is gone -- a fault becomes indistinguishable from "raced an already-dead
 * target", and because NOPROC is nonzero it also made the TRANSIENT policy
 * restart children that had exited cleanly.
 *
 * A supervisor that cannot tell a crash from a benign race cannot implement
 * "a crashed child means state may be corrupt, so fail-stop", which is the
 * whole reason to have one.
 *
 * This asserts the observable consequence rather than the mechanism: a child
 * that exits IMMEDIATELY and CLEANLY must produce reason 0, never NOPROC.
 * Proven non-vacuous out of band -- reverting __spawn_child to
 * spawn-then-monitor and widening the window 5 ms turns this from reason=0 into
 * reason=-100000 in 40 of 40 runs on a SINGLE loop, so no OS-thread race is
 * needed to hit it.
 */
static _Atomic int g_atomic_mon_starts;

static void
atomic_mon_child(void *arg)
{
	(void)arg;
	(void)atomic_fetch_add(&g_atomic_mon_starts, 1);
	(void)xtc_exit_self(0);      /* clean, and as fast as possible */
}

static xtc_supervisor_t *g_atomic_mon_sup;

/* Let the child run and die, then ask the supervisor to stop.  Stopping from
 * a proc (not the test function) is the existing pattern in this file; the
 * FREE happens via xtc_sup_join below, which must be called from OUTSIDE the
 * loop thread. */
static void
atomic_mon_watch(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(300000000LL);
	(void)xtc_sup_stop(g_atomic_mon_sup);
}

static MunitResult
test_atomic_spawn_monitor(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t so;
	xtc_child_spec_t cs;
	(void)p; (void)d;

	atomic_store(&g_atomic_mon_starts, 0);
	memset(&so, 0, sizeof so);
	so.size = sizeof so;
	so.strategy = XTC_SUP_ONE_FOR_ONE;
	/*
	 * TRANSIENT plus a restart budget is the shape that shows the bug: if
	 * the clean exit is misreported as NOPROC (nonzero), __should_restart
	 * treats it as abnormal and restarts a child that finished normally.
	 */
	so.max_restarts = 5;
	so.period_ns = 2000000000LL;
	memset(&cs, 0, sizeof cs);
	cs.size = sizeof cs;
	cs.name = "atomic_mon";
	cs.fn = atomic_mon_child;
	cs.policy = XTC_RESTART_TRANSIENT;

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &cs, 1, &sup), ==, XTC_OK);
	g_atomic_mon_sup = sup;
	munit_assert_int(xtc_proc_spawn(loop, atomic_mon_watch, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/*
	 * Exactly ONE start.  A second means the clean exit was classified as
	 * abnormal and the child was restarted -- the OTP transient violation
	 * this guards.
	 */
	munit_assert_int(atomic_load(&g_atomic_mon_starts), ==, 1);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

/*
 * PLAN 19.27.4: a group restart must NOT run a replacement child while its
 * killed predecessor is still cleaning up.
 *
 * Each "holder" child takes a shared resource on entry and releases it
 * from an AT-EXIT hook that deliberately takes 30ms -- the window in which
 * the old code (fire-and-forget kill, mark dead, respawn immediately)
 * started the replacement beside the still-exiting predecessor.  held_max
 * is the highest number of holders ever alive at once; with two holders
 * the steady state is 2, and anything above it is an OLD+NEW overlap.
 *
 * Fails on the unfixed library (held_max == 4) and passes with the fix.
 */
static _Atomic int g_ov_held, g_ov_max, g_ov_starts, g_ov_crashes;

static void
ov_release(void *a)
{
	(void)a;
	/* Slow cleanup: the predecessor is still inside its exit hook, still
	 * holding the resource, for 30ms after it was told to exit. */
	(void)xtc_proc_sleep(30LL * 1000 * 1000);
	atomic_fetch_sub(&g_ov_held, 1);
}

static void
ov_holder(void *a)
{
	int cur, m;
	(void)a;
	atomic_fetch_add(&g_ov_starts, 1);
	cur = atomic_fetch_add(&g_ov_held, 1) + 1;
	do {
		m = atomic_load(&g_ov_max);
	} while (cur > m && !atomic_compare_exchange_weak(&g_ov_max, &m, cur));
	(void)xtc_proc_at_exit(ov_release, NULL);
	for (;;)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
}

static void
ov_crasher(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	if (atomic_fetch_add(&g_ov_crashes, 1) == 0)
		(void)xtc_exit_self(5);            /* crash exactly once */
	for (;;)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
}

static void
ov_stopper(void *a)
{
	(void)xtc_loop_stop((xtc_loop_t *)a);
}

static MunitResult
run_overlap_case(xtc_restart_strategy_t strategy)
{
	xtc_loop_t *loop = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t o = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t cs[3];
	int i;

	atomic_store(&g_ov_held, 0);
	atomic_store(&g_ov_max, 0);
	atomic_store(&g_ov_starts, 0);
	atomic_store(&g_ov_crashes, 0);

	o.strategy = strategy;
	o.max_restarts = 5;
	memset(cs, 0, sizeof cs);
	cs[0].size = sizeof cs[0];
	cs[0].fn = ov_crasher; cs[0].name = "crasher";
	for (i = 1; i < 3; i++) { cs[i].size = sizeof cs[i]; cs[i].fn = ov_holder; cs[i].name = "holder"; }

	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &o, cs, 3, &sup), ==, XTC_OK);
	munit_assert_int(xtc_timer_set(loop, 400LL * 1000 * 1000, ov_stopper,
	    loop, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* The restart must actually have HAPPENED -- otherwise "no overlap"
	 * would be vacuous.  Two holders started, then both were replaced. */
	munit_assert_int(atomic_load(&g_ov_crashes), >=, 1);
	munit_assert_int(atomic_load(&g_ov_starts), >=, 4);
	/* The property: never more holders alive than the steady state. */
	munit_assert_int(atomic_load(&g_ov_max), <=, 2);

	(void)xtc_sup_stop(sup);
	(void)xtc_timer_set(loop, 300LL * 1000 * 1000, ov_stopper, loop, NULL);
	(void)xtc_loop_run(loop);
	/* The sup exited during that drain; join frees it (poll, it is done). */
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	return MUNIT_OK;
}

static MunitResult
test_one_for_all_no_overlap(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_overlap_case(XTC_SUP_ONE_FOR_ALL);
}

static MunitResult
test_rest_for_one_no_overlap(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return run_overlap_case(XTC_SUP_REST_FOR_ONE);
}

/* ---- xtc_sup_join on a supervisor that is still running ----
 *
 * A join that times out must NOT free the supervisor.  The joiner runs on
 * a foreign thread while the loop runs the supervisor; it joins with a
 * 50ms timeout (the sup will not stop by itself), and must get
 * XTC_E_AGAIN with the supervisor still alive.  It then stops the sup and
 * a second join succeeds.  Before the fix the first join returned XTC_OK
 * and freed sup under the running supervisor proc (ASan: heap-use-after-
 * free in __sup_entry); without ASan the rc assertion bites.
 */
static xtc_supervisor_t *g_join_sup;
static int g_join_rc1 = 12345;
static int g_join_alive_after = -1;
static _Atomic int g_join_done;

/* Watchdog: on the unfixed library the first join returns XTC_OK (having
 * freed the sup), so nothing ever stops the PERMANENT worker and the loop
 * would run forever.  Stop the loop after 3s so that case FAILS on the rc
 * assertion instead of hanging; on the fixed path it exits as soon as the
 * joiner is done, adding no delay. */
static void
join_watchdog(void *a)
{
	int i;
	for (i = 0; i < 300 && !atomic_load(&g_join_done); i++)
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
	if (!atomic_load(&g_join_done))
		(void)xtc_loop_stop((xtc_loop_t *)a);
}

static void
join_worker(void *a)
{
	(void)a;
	for (;;)
		(void)xtc_proc_sleep(5LL * 1000 * 1000);
}

static void *
join_thread(void *a)
{
	struct timespec ts = { 0, 100 * 1000 * 1000 };
	(void)a;
	nanosleep(&ts, NULL);                        /* sup is running */
	g_join_rc1 = xtc_sup_join(g_join_sup, 50LL * 1000 * 1000);
	if (g_join_rc1 != XTC_OK) {
		g_join_alive_after = xtc_sup_alive(g_join_sup);
		(void)xtc_sup_stop(g_join_sup);          /* then the loop drains */
	}
	atomic_store(&g_join_done, 1);
	return NULL;
}

static MunitResult
test_join_timeout_keeps_sup(const MunitParameter p[], void *d)
{
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[1];
	xtc_loop_t *loop = NULL;
	pthread_t t;
	(void)p; (void)d;

	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[0].name = "w";
	kids[0].fn = join_worker;
	kids[0].policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &g_join_sup),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, join_watchdog, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, join_thread, NULL), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)pthread_join(t, NULL);

	munit_assert_int(g_join_rc1, ==, XTC_E_AGAIN);   /* not freed */
	munit_assert_int(g_join_alive_after, ==, 1);     /* still running */
	munit_assert_int(xtc_sup_join(g_join_sup, 1LL * 1000 * 1000 * 1000),
	    ==, XTC_OK);                                 /* now it is */
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	return MUNIT_OK;
}

#include <pthread.h>
#include <stdatomic.h>

/* PIDs are executor-relative: every standalone loop encodes loop_id 0, so
 * a proc on an UNRELATED standalone loop can carry a pid equal to ours.
 * seq_by is that bystander: it counts messages it receives and records
 * whether it exited normally (a kill aimed at the wrong proc stops it). */
static _Atomic int g_seq_stop, g_seq_by_msgs, g_seq_by_normal;
static void
seq_by(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	while (!atomic_load(&g_seq_stop)) {
		m = NULL;
		if (xtc_recv(&m, &s, 1000000) == XTC_OK) {
			atomic_fetch_add(&g_seq_by_msgs, 1);
			xtc_free(m);
		}
	}
	atomic_fetch_add(&g_seq_by_normal, 1);
}
static void *
seq_loop_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}
/* Spawn n bystanders on a fresh loop b (registered FIRST, so an off-loop
 * pid-only lookup also prefers it) and run it on its own thread. */
static void
seq_by_start(xtc_loop_t **b, xtc_pid_t *by, int n, pthread_t *th)
{
	int i;
	atomic_store(&g_seq_stop, 0);
	atomic_store(&g_seq_by_msgs, 0);
	atomic_store(&g_seq_by_normal, 0);
	munit_assert_int(xtc_loop_init(b), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(*b, seq_by, NULL, NULL, &by[i]),
		    ==, XTC_OK);
	munit_assert_int(pthread_create(th, NULL, seq_loop_thread, *b), ==, 0);
}
static int
seq_has_equal(const xtc_pid_t *by, int n, xtc_pid_t p)
{
	int i;
	for (i = 0; i < n; i++)
		if (xtc_pid_eq(by[i], p)) return 1;
	return 0;
}

static _Atomic int g_seq_a_spawns, g_seq_b_spawns;
static xtc_pid_t g_seq_a_pid0;
static void
seq_a(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	if (atomic_fetch_add(&g_seq_a_spawns, 1) == 0) {
		g_seq_a_pid0 = xtc_self();
		(void)xtc_proc_sleep(20LL * 1000 * 1000);
		xtc_exit_self(7);
	}
	for (;;) {
		m = NULL;
		(void)xtc_recv(&m, &s, 200LL * 1000 * 1000);
		if (m) xtc_free(m);
	}
}
static void
seq_b(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	atomic_fetch_add(&g_seq_b_spawns, 1);
	for (;;) {
		m = NULL;
		(void)xtc_recv(&m, &s, 200LL * 1000 * 1000);
		if (m) xtc_free(m);
	}
}
static void
seq_watch(void *arg)
{
	xtc_supervisor_t *sup = arg;
	int64_t t0 = xtc_clock_mono();
	while (atomic_load(&g_seq_b_spawns) < 2 && xtc_sup_alive(sup) &&
	    xtc_clock_mono() - t0 < 3LL * 1000 * 1000 * 1000)
		(void)xtc_proc_sleep(5LL * 1000 * 1000);
	(void)xtc_sup_stop(sup);
}
/* one_for_all waits for the old generation to LEAVE the proc table before
 * respawning.  A pid-only presence check saw the bystander on loop B with
 * the crashed child's pid as "still cleaning up", waited out the 5 s
 * cleanup bound and STOPPED the supervisor instead of restarting. */
static MunitResult
test_one_for_all_equal_pid_other_loop(const MunitParameter p[], void *d)
{
	xtc_loop_t *la = NULL, *lb = NULL;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[2];
	xtc_pid_t by[8], wpid;
	pthread_t th;
	(void)p; (void)d;

	atomic_store(&g_seq_a_spawns, 0);
	atomic_store(&g_seq_b_spawns, 0);
	seq_by_start(&lb, by, 8, &th);
	opts.strategy = XTC_SUP_ONE_FOR_ALL;
	opts.max_restarts = 5;
	opts.period_ns = 1000LL * 1000 * 1000;
	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[1].size = sizeof kids[1];
	kids[0].name = "a"; kids[0].fn = seq_a; kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "b"; kids[1].fn = seq_b; kids[1].policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_loop_init(&la), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(la, &opts, kids, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(la, seq_watch, sup, NULL, &wpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(la), ==, XTC_OK);
	atomic_store(&g_seq_stop, 1);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_true(seq_has_equal(by, 8, g_seq_a_pid0));   /* premise */
	munit_assert_int(atomic_load(&g_seq_b_spawns), >=, 2);   /* restarted */
	munit_assert_int(atomic_load(&g_seq_by_normal), ==, 8);  /* none killed */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(la), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(lb), ==, XTC_OK);
	return MUNIT_OK;
}

/* xtc_sup_add_child called from a proc on ANOTHER standalone loop.  The
 * request (to the supervisor) and the reply (to the caller) are pid sends;
 * resolved by pid alone, each lands on whichever loop the resolver picks
 * for loop_id 0.  The caller must get its child, and no bystander with an
 * equal pid may receive either message. */
struct xadd { xtc_supervisor_t *sup; int rc, added; };
static void
xadd_caller(void *arg)
{
	struct xadd *x = arg;
	xtc_child_spec_t spec;
	xtc_pid_t pid = XTC_PID_NONE;
	memset(&spec, 0, sizeof spec);
	spec.size = sizeof spec;
	spec.name = "xsession";
	spec.fn = sofo_session;
	spec.policy = XTC_RESTART_TEMPORARY;
	x->rc = xtc_sup_add_child(x->sup, &spec, &pid);
	x->added = x->rc == XTC_OK && !xtc_pid_is_none(pid);
	(void)xtc_sup_stop(x->sup);
}
static void *
xadd_sup_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}
static MunitResult
test_add_child_other_loop(const MunitParameter p[], void *d)
{
	xtc_loop_t *ls = NULL, *lc = NULL, *lb = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_supervisor_t *sup = NULL;
	struct xadd x = { NULL, -1, 0 };
	xtc_pid_t by[8], cpid;
	pthread_t thb, ths;
	(void)p; (void)d;

	atomic_store(&g_sofo_ran, 0);
	seq_by_start(&lb, by, 8, &thb);      /* bystanders, registered first */
	munit_assert_int(xtc_loop_init(&ls), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	munit_assert_int(xtc_sup_start(ls, &opts, NULL, 0, &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_init(&lc), ==, XTC_OK);
	x.sup = sup;
	munit_assert_int(xtc_proc_spawn(lc, xadd_caller, &x, NULL, &cpid),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&ths, NULL, xadd_sup_thread, ls), ==, 0);
	munit_assert_int(xtc_loop_run(lc), ==, XTC_OK);
	munit_assert_int(pthread_join(ths, NULL), ==, 0);
	atomic_store(&g_seq_stop, 1);
	munit_assert_int(pthread_join(thb, NULL), ==, 0);

	munit_assert_true(seq_has_equal(by, 8, cpid));            /* premise */
	munit_assert_int(x.rc, ==, XTC_OK);
	munit_assert_int(x.added, ==, 1);
	munit_assert_int(atomic_load(&g_sofo_ran), ==, 1);
	munit_assert_int(atomic_load(&g_seq_by_msgs), ==, 0);     /* no stray */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(lc), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(ls), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(lb), ==, XTC_OK);
	return MUNIT_OK;
}

/* E-m1: SIMPLE_OFO reclaims dynamic children that exit for good.
 * 2000 TEMPORARY children that return at once, plus 200 TRANSIENT ones
 * that exit normally.  Before 1.55.1 every one kept a slot: n_children
 * ended at 2200 with 0 alive (and add/DOWN cost grew with it). */
static void sofo_quick(void *a) { (void)a; }
struct reclaim_state {
	xtc_supervisor_t *sup;
	int fails;
	int n_children_end;
	int n_alive_end;
};
static void
reclaim_driver(void *arg)
{
	struct reclaim_state *s = arg;
	xtc_child_spec_t cs;
	int i, spins;
	memset(&cs, 0, sizeof cs);
	cs.size = sizeof cs;
	cs.name = "tmp";
	cs.fn = sofo_quick;
	for (i = 0; i < 2200; i++) {
		cs.policy = (i < 2000) ? XTC_RESTART_TEMPORARY
		                       : XTC_RESTART_TRANSIENT;
		if (xtc_sup_add_child(s->sup, &cs, NULL) != XTC_OK) s->fails++;
		if (i % 64 == 0) (void)xtc_proc_sleep(100 * 1000);
	}
	/* Let the last DOWNs drain. */
	for (spins = 0; spins < 200 && xtc_sup_n_children(s->sup) > 0; spins++)
		(void)xtc_proc_sleep(1000 * 1000);
	s->n_children_end = xtc_sup_n_children(s->sup);
	s->n_alive_end = xtc_sup_n_alive(s->sup);
	(void)xtc_sup_stop(s->sup);
}

static MunitResult
test_simple_ofo_reclaims_dead(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_DEFAULT;
	xtc_supervisor_t *sup = NULL;
	struct reclaim_state st;
	(void)p; (void)d;

	memset(&st, 0, sizeof st);
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	opts.max_restarts = 1000000;
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==, XTC_OK);
	st.sup = sup;
	munit_assert_int(xtc_proc_spawn(loop, reclaim_driver, &st, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 2LL * 1000 * 1000 * 1000), ==, XTC_OK);
	munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);

	munit_assert_int(st.fails, ==, 0);
	munit_assert_int(st.n_alive_end, ==, 0);
	munit_assert_int(st.n_children_end, ==, 0);
	return MUNIT_OK;
}

/*
 * A2 (otp probe F): xtc_sup_n_alive from a proc on the supervisor's loop
 * while a one_for_all restart waits for a masked child's cleanup.  2.1.1
 * held sup->lock (a pthread mutex) across that wait, which sleeps; the
 * same-loop caller blocked the loop thread in pthread_mutex_lock and the
 * supervisor that would release it never ran again (probe: killed by
 * timeout(1) after 12 s).  The run is bounded by an alarm so the
 * regression fails rather than hanging make check.
 */
#define NA_MS (1000LL * 1000)
static _Atomic int g_na_n0, g_na_rc = -999;
static _Atomic int64_t g_na_ns = -1;
static xtc_supervisor_t *g_na_sup;

static void
na_k0(void *a)
{
	(void)a;
	if (atomic_fetch_add(&g_na_n0, 1) == 0) {
		(void)xtc_proc_sleep(20 * NA_MS);
		(void)xtc_exit_self(4); /* crash once: one_for_all restart */
	}
	(void)xtc_proc_sleep(500 * NA_MS);
}

static void
na_k1(void *a)
{
	(void)a;
	/* Masked: the restart's kill is deferred, so the supervisor sits in
	 * its cleanup wait for the whole 600 ms. */
	(void)xtc_mask_enter();
	(void)xtc_proc_sleep(600 * NA_MS);
	(void)xtc_mask_leave();
}

static void
na_observer(void *a)
{
	int64_t t0;
	(void)a;
	(void)xtc_proc_sleep(100 * NA_MS); /* inside the restart wait */
	t0 = xtc_clock_mono();
	atomic_store(&g_na_rc, xtc_sup_n_alive(g_na_sup));
	atomic_store(&g_na_ns, xtc_clock_mono() - t0);
	(void)xtc_sup_stop(g_na_sup);
}

#if !defined(_WIN32)
static void
na_alarm(int sig)
{
	(void)sig;
	_exit(9); /* the loop thread is wedged in pthread_mutex_lock */
}
#endif

static MunitResult
test_n_alive_during_group_restart(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t ch[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	atomic_store(&g_na_n0, 0);
	ch[0].fn = na_k0;
	ch[0].policy = XTC_RESTART_PERMANENT;
	ch[1].fn = na_k1;
	ch[1].policy = XTC_RESTART_TEMPORARY;
	so.strategy = XTC_SUP_ONE_FOR_ALL;
#if !defined(_WIN32)
	/* A wedged loop thread hangs here: fail in 10 s, not at the CI
	 * job timeout.  (No SIGALRM on Windows: the job's timeout bounds it.) */
	(void)signal(SIGALRM, na_alarm);
	(void)alarm(10);
#endif
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, ch, 2, &g_na_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, na_observer, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
#if !defined(_WIN32)
	(void)alarm(0);
#endif
	/* It returned, at once: no park, no lock. */
	munit_assert_int(atomic_load(&g_na_rc), >=, 0);
	munit_assert_int64(atomic_load(&g_na_ns), <, 100 * NA_MS);
	munit_assert_int(xtc_sup_join(g_na_sup, 0), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	return MUNIT_OK;
}

/*
 * A1 (otp probe D): kill the supervisor proc itself.  2.1.1 ran the
 * shutdown inline after the receive loop, so the kill longjmp'd past
 * it: the PERMANENT child kept running unsupervised, xtc_sup_alive
 * stayed 1, and xtc_sup_join returned XTC_E_AGAIN forever.  Now the
 * shutdown is an at-exit hook: the child is killed and waited for, and
 * join frees the handle.
 */
static _Atomic int g_kd_started, g_kd_running, g_kd_stop;
static xtc_supervisor_t *g_kd_sup;
static _Atomic int g_kd_alive_after = -1, g_kd_child_after = -1;

static void
kd_dec(void *a)
{
	(void)a;
	atomic_fetch_sub(&g_kd_running, 1);
}

/* The child counts itself running until its exit hook runs. */
static void
kd_worker(void *a)
{
	(void)a;
	(void)xtc_proc_at_exit(kd_dec, NULL);
	atomic_fetch_add(&g_kd_started, 1);
	atomic_fetch_add(&g_kd_running, 1);
	while (!atomic_load(&g_kd_stop))
		(void)xtc_proc_sleep(10 * NA_MS);
}

struct kd_info {
	xtc_pid_t self;
	xtc_pid_t sup;
};

static int
kd_find_sup(const xtc_proc_info_t *i, void *u)
{
	struct kd_info *k = u;
	/* The supervisor is the first proc of this loop: lowest local_id. */
	if (!xtc_pid_eq(i->pid, k->self) &&
	    (xtc_pid_is_none(k->sup) || i->pid.local_id < k->sup.local_id))
		k->sup = i->pid;
	return 0;
}

static void
kd_killer(void *a)
{
	struct kd_info k;
	(void)a;
	(void)xtc_proc_sleep(50 * NA_MS);
	k.self = xtc_self();
	k.sup = XTC_PID_NONE;
	(void)xtc_inspect_procs(kd_find_sup, &k);
	munit_assert_false(xtc_pid_is_none(k.sup));
	munit_assert_int(xtc_exit_pid(k.sup, 9), ==, XTC_OK);
	(void)xtc_proc_sleep(300 * NA_MS);
	atomic_store(&g_kd_alive_after, xtc_sup_alive(g_kd_sup));
	atomic_store(&g_kd_child_after, atomic_load(&g_kd_running));
	atomic_store(&g_kd_stop, 1); /* release a 2.1.1 orphan */
}

static MunitResult
test_killed_sup_stops_children(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t ch = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	atomic_store(&g_kd_started, 0);
	atomic_store(&g_kd_running, 0);
	atomic_store(&g_kd_stop, 0);
	ch.fn = kd_worker;
	ch.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &ch, 1, &g_kd_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, kd_killer, NULL, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_kd_started), ==, 1);
	munit_assert_int(atomic_load(&g_kd_alive_after), ==, 0);
	munit_assert_int(atomic_load(&g_kd_child_after), ==, 0);
	munit_assert_int(xtc_sup_join(g_kd_sup, 0), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	return MUNIT_OK;
}

/*
 * A user message shaped like a DOWN is not a DOWN.  Its byte layout
 * is public, so an xtc_send of {'D', ref, pid, reason, exit_kind} naming
 * a live child reached the supervisor's main loop as that child's death:
 * the supervisor started a second copy (starts 2, one restart) while the
 * first ran on.  The same message to the registry reaper dropped a live
 * proc's name.  Both now act only on the DOWN the library sends.
 */
XTC_PACK_PUSH
struct fd_down {
	uint8_t kind;
	uint64_t ref;
	xtc_pid_t pid;
	int reason;
	uint8_t exit_kind;
} XTC_PACKED;
XTC_PACK_POP

static xtc_supervisor_t *g_fd_sup;
static xtc_reg_t *g_fd_reg;
static xtc_pid_t g_fd_child, g_fd_named, g_fd_reaper, g_fd_self;
static int g_fd_starts, g_fd_restarts = -1, g_fd_name_kept = -1;
static _Atomic int g_fd_stop;

static void
fd_child(void *a)
{
	(void)a;
	g_fd_starts++;
	g_fd_child = xtc_self();
	while (!atomic_load(&g_fd_stop))
		(void)xtc_proc_sleep(5 * NA_MS);
}

static void
fd_named(void *a)
{
	(void)a;
	(void)xtc_reg_register_mon(g_fd_reg, "svc", xtc_self());
	while (!atomic_load(&g_fd_stop))
		(void)xtc_proc_sleep(5 * NA_MS);
}

/* The supervisor: the proc that is none of the test's own. */
static int
fd_find_sup(const xtc_proc_info_t *i, void *u)
{
	xtc_pid_t *sup = u;
	if (!xtc_pid_eq(i->pid, g_fd_child) &&
	    !xtc_pid_eq(i->pid, g_fd_named) &&
	    !xtc_pid_eq(i->pid, g_fd_reaper) && !xtc_pid_eq(i->pid, g_fd_self))
		*sup = i->pid;
	return 0;
}

static void
fd_forge(xtc_pid_t to, xtc_pid_t subject)
{
	struct fd_down f;
	memset(&f, 0, sizeof f);
	f.kind = 'D';
	f.pid = subject;
	f.reason = 1;
	f.exit_kind = 1;
	munit_assert_int(xtc_send(to, &f, sizeof f), ==, XTC_OK);
}

static void
fd_rogue(void *a)
{
	xtc_pid_t sup = XTC_PID_NONE, p;
	(void)a;
	g_fd_self = xtc_self();
	(void)xtc_proc_sleep(20 * NA_MS);
	(void)xtc_inspect_procs(fd_find_sup, &sup);
	munit_assert_false(xtc_pid_is_none(sup));
	fd_forge(sup, g_fd_child);
	fd_forge(g_fd_reaper, g_fd_named);
	(void)xtc_proc_sleep(50 * NA_MS);
	g_fd_restarts = xtc_sup_n_restarts(g_fd_sup);
	g_fd_name_kept = xtc_reg_whereis(g_fd_reg, "svc", &p) == XTC_OK &&
	    xtc_pid_eq(p, g_fd_named);
	atomic_store(&g_fd_stop, 1);
	(void)xtc_sup_stop(g_fd_sup);
	(void)xtc_exit_pid(g_fd_reaper, 1);
}

static MunitResult
test_forged_down_ignored(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t ch = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	(void)p;
	(void)d;
	ch.fn = fd_child;
	ch.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&g_fd_reg), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, xtc_reg_reaper, g_fd_reg, NULL,
	                     &g_fd_reaper),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fd_named, NULL, NULL,
	                     &g_fd_named),
	    ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &ch, 1, &g_fd_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fd_rogue, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(g_fd_sup, 0), ==, XTC_OK);
	xtc_reg_destroy(g_fd_reg);
	(void)xtc_loop_fini(loop);
	munit_assert_int(g_fd_starts, ==, 1);
	munit_assert_int(g_fd_restarts, ==, 0);
	munit_assert_int(g_fd_name_kept, ==, 1);
	return MUNIT_OK;
}

/*
 * A3 (otp probe E): a proc with a monitor DOWN already queued calls
 * xtc_sup_add_child.  2.1.1 waited for the reply with a plain xtc_recv
 * and freed everything that was not it: add_child returned XTC_OK and
 * the DOWN was gone.
 */
static _Atomic int g_ac_rc = -999, g_ac_down = -1;
static xtc_supervisor_t *g_ac_sup;

static void
ac_quick(void *a)
{
	(void)a;
	(void)xtc_exit_self(3);
}

static void
ac_worker(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(20 * NA_MS);
}

static void
ac_caller(void *a)
{
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	xtc_pid_t x, w;
	uint64_t ref;
	void *m = NULL;
	size_t sz;
	(void)xtc_proc_spawn_monitor((xtc_loop_t *)a, ac_quick, NULL, NULL, &x,
	    &ref);
	(void)xtc_proc_sleep(20 * NA_MS); /* the DOWN is now queued */
	spec.fn = ac_worker;
	spec.policy = XTC_RESTART_TEMPORARY;
	atomic_store(&g_ac_rc, xtc_sup_add_child(g_ac_sup, &spec, &w));
	if (xtc_recv(&m, &sz, 50 * NA_MS) == XTC_OK &&
	    xtc_down_decode_ex(m, sz, &di) == XTC_OK && di.ref == ref &&
	    di.exit_code == 3)
		atomic_store(&g_ac_down, 1);
	else
		atomic_store(&g_ac_down, 0);
	if (m != NULL)
		xtc_free(m);
	(void)xtc_sup_stop(g_ac_sup);
}

static MunitResult
test_add_child_keeps_mail(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	so.strategy = XTC_SUP_SIMPLE_OFO;
	munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, NULL, 0, &g_ac_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ac_caller, loop, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_ac_rc), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_ac_down), ==, 1);
	munit_assert_int(xtc_sup_join(g_ac_sup, 0), ==, XTC_OK);
	(void)xtc_loop_fini(loop);
	return MUNIT_OK;
}

/*
 * A respawn that fails for want of memory: the child was forgotten, the
 * supervisor alive with nothing running.  It is another death of the
 * child, so it counts as one and is tried again.
 */
static size_t g_rf_proc; /* the size of a spawn's first allocation */
static int g_rf_fail, g_rf_starts, g_rf_alive, g_rf_restarts;
static xtc_supervisor_t *g_rf_sup;

static void *
rf_calloc(size_t n, size_t sz)
{
	/* Only a spawn's: the supervisor's park timer and the stack pool
	 * allocate between the death and the respawn too. */
	if (g_rf_proc == 0)
		g_rf_proc = n * sz;
	if (n * sz == g_rf_proc && g_rf_fail > 0) {
		g_rf_fail--;
		return NULL;
	}
	return calloc(n, sz);
}

static void
rf_child(void *a)
{
	(void)a;
	if (++g_rf_starts == 1) {
		(void)xtc_proc_sleep(20 * NA_MS);
		g_rf_fail = 1;
		(void)xtc_exit_self(7);
	}
	for (;;)
		(void)xtc_proc_sleep(1000 * NA_MS);
}

static void
rf_observer(void *a)
{
	int i;
	(void)a;
	for (i = 0; i < 200 && g_rf_starts < 2; i++)
		(void)xtc_proc_sleep(10 * NA_MS);
	g_rf_alive = xtc_sup_n_alive(g_rf_sup);
	g_rf_restarts = xtc_sup_n_restarts(g_rf_sup);
	(void)xtc_sup_stop(g_rf_sup);
}

static MunitResult
test_respawn_fails(const MunitParameter p[], void *d)
{
	static const xtc_restart_strategy_t strat[] = { XTC_SUP_ONE_FOR_ONE,
		XTC_SUP_SIMPLE_OFO };
	struct __os_alloc_hook saved, hook;
	size_t i;
	(void)p;
	(void)d;
	munit_assert_int(__os_alloc_get_hook(&saved), ==, XTC_OK);
	hook = saved;
	hook.calloc = rf_calloc;
	for (i = 0; i < sizeof strat / sizeof strat[0]; i++) {
		xtc_child_spec_t k;
		xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
		xtc_loop_t *loop = NULL;
		xtc_pid_t pid;

		g_rf_starts = g_rf_alive = g_rf_restarts = 0;
		memset(&k, 0, sizeof k);
		k.size = sizeof k;
		k.name = "rf";
		k.fn = rf_child;
		k.policy = XTC_RESTART_PERMANENT;
		so.strategy = strat[i];
		munit_assert_int(xtc_loop_init(&loop), ==, XTC_OK);
		munit_assert_int(xtc_sup_start(loop, &so, &k, 1, &g_rf_sup),
		    ==, XTC_OK);
		g_rf_proc = 0; /* learned from the spawn below */
		munit_assert_int(__os_alloc_set_hook(&hook), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, rf_observer, NULL, NULL,
		                     &pid),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		munit_assert_int(__os_alloc_set_hook(&saved), ==, XTC_OK);
		munit_assert_int(g_rf_fail, ==, 0); /* it did fail */
		munit_assert_int(g_rf_starts, ==, 2);
		munit_assert_int(g_rf_alive, ==, 1);
		munit_assert_int(g_rf_restarts, ==, 2);
		munit_assert_int(xtc_sup_join(g_rf_sup, 0), ==, XTC_OK);
		munit_assert_int(xtc_loop_fini(loop), ==, XTC_OK);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/add_child_other_loop", test_add_child_other_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/supervisor_restarts",   test_supervisor_restarts, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/one_for_all",           test_one_for_all,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/rest_for_one",          test_rest_for_one,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/one_for_all_no_overlap",  test_one_for_all_no_overlap,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/join_timeout_keeps_sup",  test_join_timeout_keeps_sup,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/rest_for_one_no_overlap", test_rest_for_one_no_overlap, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/intensity_exceeded",    test_intensity_exceeded,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/simple_one_for_one",    test_simple_one_for_one,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/simple_ofo_reclaims_dead", test_simple_ofo_reclaims_dead, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pool_max_children",     test_pool_max_children,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/atomic_spawn_monitor",  test_atomic_spawn_monitor, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/one_for_all_equal_pid_other_loop", test_one_for_all_equal_pid_other_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/n_alive_during_group_restart", test_n_alive_during_group_restart,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/forged_down_ignored", test_forged_down_ignored, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/killed_sup_stops_children", test_killed_sup_stops_children, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/add_child_keeps_mail", test_add_child_keeps_mail, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/respawn_fails", test_respawn_fails, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10/sup", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
