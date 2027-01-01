/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_sup.c -- verifies M10 supervisor.
 */

#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "munit.h"

#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_orc.h"
#include "xtc_reg.h"
#include "xtc_inspect.h"
#include "xtc_svr.h"
#include "xtc_app.h"
#include "os_alloc.h" /* __os_alloc_set_hook: fail a respawn */
#include "proc_int.h" /* __xtc_proc_self_loop */
#include "xtc_int.h"
#include "loop_int.h" /* task->pinned: a spec's migratable */
#include "coro_int.h" /* __xtc_current_task */

/* The code a timed wait returns when it runs out: XTC_E_AGAIN through
 * 2.x, XTC_E_TIMEDOUT from 3.0 (docs/upgrading-3.0.md). */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
#else
# define V3_RUNOUT XTC_E_AGAIN
#endif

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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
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

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &sup), ==, XTC_OK);
	g_sup_for_watch = sup;
	munit_assert_int(xtc_proc_spawn(loop, watch_proc, NULL, NULL,
	    &watcher_pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(__os_atomic_load_i32(&g_spawn_count), ==, g_target_spawns);
	munit_assert_int(xtc_sup_n_restarts(sup), >=, g_target_spawns - 1);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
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

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ofa_watch, sup, NULL, &wpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(__os_atomic_load_i32(&g_ofa_b_spawns), >=, 2);
	munit_assert_int(__os_atomic_load_i32(&g_ofa_a_spawns), >=, 2);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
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

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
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
	xtc_loop_destroy(loop);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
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

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Supervisor died (alive=0); restarts at most max_restarts+1.
	 * The +1 is the initial spawn. */
	munit_assert_int(xtc_sup_alive(sup), ==, 0);
	munit_assert_int(__os_atomic_load_i32(&g_intensity_count), <=,
	    opts.max_restarts + 2);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* SIMPLE_ONE_FOR_ONE: a 0-child pool grows on demand via
 * xtc_sup_add_child; TEMPORARY children are reclaimed (not restarted)
 * when they exit -- the session-pool policy. */
static int g_sofo_ran;
static void
sofo_session(void *arg)
{
	(void)arg;
	xtc_atomic_fetch_add_i32(&g_sofo_ran, 1,
	    xtc_mo_seq_cst); /* run once, then exit */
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	struct sofo_state st = { NULL, 0 };
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	xtc_pid_t mgr;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_sofo_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	/* Start with zero children -- the pool is filled dynamically. */
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==, XTC_OK);
	st.sup = sup;
	popts.name = "mgr";
	munit_assert_int(xtc_proc_spawn(loop, sofo_manager, &st, &popts, &mgr),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(st.added, ==, 3);            /* 3 spawned on demand */
	munit_assert_int(xtc_atomic_load_i32(&g_sofo_ran, xtc_mo_seq_cst), ==,
	    3); /* all ran */
	return MUNIT_OK;
}

/* Bounded pool: max_children caps live dynamic children.  A manager
 * spawns long-lived (permanent, blocking) children up to the cap, then
 * one more, which must be rejected with XTC_E_RESOURCE. */
static int g_pool_alive;
static void
pool_worker(void *arg)
{
	void *m; size_t n;
	(void)arg;
	xtc_atomic_fetch_add_i32(&g_pool_alive, 1, xtc_mo_seq_cst);
	(void)xtc_recv(&m, &n, 10LL * 1000 * 1000 * 1000);  /* block, stay alive */
	xtc_atomic_fetch_sub_i32(&g_pool_alive, 1, xtc_mo_seq_cst);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	struct pool_state st = { NULL, XTC_OK, 0 };
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_pool_alive, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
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
	xtc_loop_destroy(loop);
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
static int g_atomic_mon_starts;

static void
spawnmon_child(void *arg)
{
	(void)arg;
	(void)xtc_atomic_fetch_add_i32(&g_atomic_mon_starts, 1, xtc_mo_seq_cst);
	(void)xtc_exit_self(0);      /* clean, and as fast as possible */
}

static xtc_supervisor_t *g_atomic_mon_sup;

/* Let the child run and die, then ask the supervisor to stop.  Stopping from
 * a proc (not the test function) is the existing pattern in this file; the
 * FREE happens via xtc_sup_join below, which must be called from OUTSIDE the
 * loop thread. */
static void
spawnmon_watch(void *arg)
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

	xtc_atomic_store_i32(&g_atomic_mon_starts, 0, xtc_mo_seq_cst);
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
	cs.fn = spawnmon_child;
	cs.policy = XTC_RESTART_TRANSIENT;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &cs, 1, &sup), ==, XTC_OK);
	g_atomic_mon_sup = sup;
	munit_assert_int(xtc_proc_spawn(loop, spawnmon_watch, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/*
	 * Exactly ONE start.  A second means the clean exit was classified as
	 * abnormal and the child was restarted -- the OTP transient violation
	 * this guards.
	 */
	munit_assert_int(xtc_atomic_load_i32(&g_atomic_mon_starts,
	                     xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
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
static int g_ov_held, g_ov_max, g_ov_starts, g_ov_crashes;

static void
ov_release(void *a)
{
	(void)a;
	/* Slow cleanup: the predecessor is still inside its exit hook, still
	 * holding the resource, for 30ms after it was told to exit. */
	(void)xtc_proc_sleep(30LL * 1000 * 1000);
	xtc_atomic_fetch_sub_i32(&g_ov_held, 1, xtc_mo_seq_cst);
}

static void
ov_holder(void *a)
{
	int cur, m;
	(void)a;
	xtc_atomic_fetch_add_i32(&g_ov_starts, 1, xtc_mo_seq_cst);
	cur = xtc_atomic_fetch_add_i32(&g_ov_held, 1, xtc_mo_seq_cst) + 1;
	do {
		m = xtc_atomic_load_i32(&g_ov_max, xtc_mo_seq_cst);
	} while (cur > m &&
	    !xtc_atomic_cas_weak_i32(&g_ov_max, &m, cur, xtc_mo_seq_cst,
	        xtc_mo_seq_cst));
	(void)xtc_proc_at_exit(ov_release, NULL);
	for (;;)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
}

static void
ov_crasher(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	if (xtc_atomic_fetch_add_i32(&g_ov_crashes, 1, xtc_mo_seq_cst) == 0)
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
	xtc_sup_opts_t o = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t cs[3];
	int i;

	xtc_atomic_store_i32(&g_ov_held, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ov_max, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ov_starts, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ov_crashes, 0, xtc_mo_seq_cst);

	o.strategy = strategy;
	o.max_restarts = 5;
	memset(cs, 0, sizeof cs);
	cs[0].size = sizeof cs[0];
	cs[0].fn = ov_crasher; cs[0].name = "crasher";
	for (i = 1; i < 3; i++) { cs[i].size = sizeof cs[i]; cs[i].fn = ov_holder; cs[i].name = "holder"; }

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &o, cs, 3, &sup), ==, XTC_OK);
	munit_assert_int(xtc_timer_set(loop, 400LL * 1000 * 1000, ov_stopper,
	    loop, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* The restart must actually have HAPPENED -- otherwise "no overlap"
	 * would be vacuous.  Two holders started, then both were replaced. */
	munit_assert_int(xtc_atomic_load_i32(&g_ov_crashes, xtc_mo_seq_cst), >=,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_ov_starts, xtc_mo_seq_cst), >=,
	    4);
	/* The property: never more holders alive than the steady state. */
	munit_assert_int(xtc_atomic_load_i32(&g_ov_max, xtc_mo_seq_cst), <=, 2);

	(void)xtc_sup_stop(sup);
	(void)xtc_timer_set(loop, 300LL * 1000 * 1000, ov_stopper, loop, NULL);
	(void)xtc_loop_run(loop);
	/* The sup exited during that drain; join frees it (poll, it is done). */
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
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
static int g_join_done;

/* Watchdog: on the unfixed library the first join returns XTC_OK (having
 * freed the sup), so nothing ever stops the PERMANENT worker and the loop
 * would run forever.  Stop the loop after 3s so that case FAILS on the rc
 * assertion instead of hanging; on the fixed path it exits as soon as the
 * joiner is done, adding no delay. */
static void
join_watchdog(void *a)
{
	int i;
	for (i = 0;
	     i < 300 && !xtc_atomic_load_i32(&g_join_done, xtc_mo_seq_cst); i++)
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
	if (!xtc_atomic_load_i32(&g_join_done, xtc_mo_seq_cst))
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
	xtc_atomic_store_i32(&g_join_done, 1, xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_join_timeout_keeps_sup(const MunitParameter p[], void *d)
{
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kids[1];
	xtc_loop_t *loop = NULL;
	pthread_t t;
	(void)p; (void)d;

	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[0].name = "w";
	kids[0].fn = join_worker;
	kids[0].policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, kids, 1, &g_join_sup),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, join_watchdog, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&t, NULL, join_thread, NULL), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)pthread_join(t, NULL);

	munit_assert_int(g_join_rc1, ==, V3_RUNOUT); /* 3.0: xtc_sup_join */
	munit_assert_int(g_join_alive_after, ==, 1);     /* still running */
	munit_assert_int(xtc_sup_join(g_join_sup, 1LL * 1000 * 1000 * 1000),
	    ==, XTC_OK);                                 /* now it is */
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

#include <pthread.h>

/* Through 2.1 PIDs were executor-relative: every standalone loop encoded
 * loop_id 0, so a proc on an UNRELATED standalone loop could carry a pid
 * equal to ours.  Since 2.2 the loop ids differ, but the bystander still
 * holds our (local_id, gen) -- the part a 2.1 pid could not tell apart.
 * seq_by is that bystander: it counts messages it receives and records
 * whether it exited normally (a kill aimed at the wrong proc stops it). */
static int g_seq_stop, g_seq_by_msgs, g_seq_by_normal;
static void
seq_by(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_seq_stop, xtc_mo_seq_cst)) {
		m = NULL;
		if (xtc_recv(&m, &s, 1000000) == XTC_OK) {
			xtc_atomic_fetch_add_i32(&g_seq_by_msgs, 1,
			    xtc_mo_seq_cst);
			xtc_free(m);
		}
	}
	xtc_atomic_fetch_add_i32(&g_seq_by_normal, 1, xtc_mo_seq_cst);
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
	xtc_atomic_store_i32(&g_seq_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_seq_by_msgs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_seq_by_normal, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(b), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(*b, seq_by, NULL, NULL, &by[i]),
		    ==, XTC_OK);
	munit_assert_int(pthread_create(th, NULL, seq_loop_thread, *b), ==, 0);
}
/* A bystander in p's slot (local_id, gen) on another loop. */
static int
seq_has_equal(const xtc_pid_t *by, int n, xtc_pid_t p)
{
	int i;
	for (i = 0; i < n; i++)
		if (by[i].local_id == p.local_id && by[i].gen == p.gen &&
		    by[i].loop_id != p.loop_id)
			return 1;
	return 0;
}

static int g_seq_a_spawns, g_seq_b_spawns;
static xtc_pid_t g_seq_a_pid0;
static void
seq_a(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	if (xtc_atomic_fetch_add_i32(&g_seq_a_spawns, 1, xtc_mo_seq_cst) == 0) {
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
	xtc_atomic_fetch_add_i32(&g_seq_b_spawns, 1, xtc_mo_seq_cst);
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
	while (xtc_atomic_load_i32(&g_seq_b_spawns, xtc_mo_seq_cst) < 2 &&
	    xtc_sup_alive(sup) &&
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kids[2];
	xtc_pid_t by[8], wpid;
	pthread_t th;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_seq_a_spawns, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_seq_b_spawns, 0, xtc_mo_seq_cst);
	seq_by_start(&lb, by, 8, &th);
	opts.strategy = XTC_SUP_ONE_FOR_ALL;
	opts.max_restarts = 5;
	opts.period_ns = 1000LL * 1000 * 1000;
	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[1].size = sizeof kids[1];
	kids[0].name = "a"; kids[0].fn = seq_a; kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "b"; kids[1].fn = seq_b; kids[1].policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_loop_create(&la), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(la, &opts, kids, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(la, seq_watch, sup, NULL, &wpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(la), ==, XTC_OK);
	xtc_atomic_store_i32(&g_seq_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_true(seq_has_equal(by, 8, g_seq_a_pid0));   /* premise */
	munit_assert_int(xtc_atomic_load_i32(&g_seq_b_spawns, xtc_mo_seq_cst),
	    >=, 2); /* restarted */
	munit_assert_int(xtc_atomic_load_i32(&g_seq_by_normal, xtc_mo_seq_cst),
	    ==, 8); /* none killed */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(la);
	xtc_loop_destroy(lb);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	struct xadd x = { NULL, -1, 0 };
	xtc_pid_t by[8], cpid;
	pthread_t thb, ths;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_sofo_ran, 0, xtc_mo_seq_cst);
	seq_by_start(&lb, by, 8, &thb);      /* bystanders, registered first */
	munit_assert_int(xtc_loop_create(&ls), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	munit_assert_int(xtc_sup_start(ls, &opts, NULL, 0, &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&lc), ==, XTC_OK);
	x.sup = sup;
	munit_assert_int(xtc_proc_spawn(lc, xadd_caller, &x, NULL, &cpid),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&ths, NULL, xadd_sup_thread, ls), ==, 0);
	munit_assert_int(xtc_loop_run(lc), ==, XTC_OK);
	munit_assert_int(pthread_join(ths, NULL), ==, 0);
	xtc_atomic_store_i32(&g_seq_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(thb, NULL), ==, 0);

	munit_assert_true(seq_has_equal(by, 8, cpid));            /* premise */
	munit_assert_int(x.rc, ==, XTC_OK);
	munit_assert_int(x.added, ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_sofo_ran, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_seq_by_msgs, xtc_mo_seq_cst),
	    ==, 0); /* no stray */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(lc);
	xtc_loop_destroy(ls);
	xtc_loop_destroy(lb);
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
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	struct reclaim_state st;
	(void)p; (void)d;

	memset(&st, 0, sizeof st);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.strategy = XTC_SUP_SIMPLE_OFO;
	opts.max_restarts = 1000000;
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==, XTC_OK);
	st.sup = sup;
	munit_assert_int(xtc_proc_spawn(loop, reclaim_driver, &st, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 2LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);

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
static int g_na_n0, g_na_rc = -999;
static int64_t g_na_ns = -1;
static xtc_supervisor_t *g_na_sup;

static void
na_k0(void *a)
{
	(void)a;
	if (xtc_atomic_fetch_add_i32(&g_na_n0, 1, xtc_mo_seq_cst) == 0) {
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
	xtc_atomic_store_i32(&g_na_rc, xtc_sup_n_alive(g_na_sup),
	    xtc_mo_seq_cst);
	xtc_atomic_store_i64(&g_na_ns, xtc_clock_mono() - t0, xtc_mo_seq_cst);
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
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	xtc_atomic_store_i32(&g_na_n0, 0, xtc_mo_seq_cst);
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
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, ch, 2, &g_na_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, na_observer, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
#if !defined(_WIN32)
	(void)alarm(0);
#endif
	/* It returned, at once: no park, no lock. */
	munit_assert_int(xtc_atomic_load_i32(&g_na_rc, xtc_mo_seq_cst), >=, 0);
	munit_assert_int64(xtc_atomic_load_i64(&g_na_ns, xtc_mo_seq_cst), <,
	    100 * NA_MS);
	munit_assert_int(xtc_sup_join(g_na_sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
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
static int g_kd_started, g_kd_running, g_kd_stop;
static xtc_supervisor_t *g_kd_sup;
static int g_kd_alive_after = -1, g_kd_child_after = -1;

static void
kd_dec(void *a)
{
	(void)a;
	xtc_atomic_fetch_sub_i32(&g_kd_running, 1, xtc_mo_seq_cst);
}

/* The child counts itself running until its exit hook runs. */
static void
kd_worker(void *a)
{
	(void)a;
	(void)xtc_proc_at_exit(kd_dec, NULL);
	xtc_atomic_fetch_add_i32(&g_kd_started, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_kd_running, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_kd_stop, xtc_mo_seq_cst))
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
	xtc_atomic_store_i32(&g_kd_alive_after, xtc_sup_alive(g_kd_sup),
	    xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_kd_child_after,
	    xtc_atomic_load_i32(&g_kd_running, xtc_mo_seq_cst), xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_kd_stop, 1,
	    xtc_mo_seq_cst); /* release a 2.1.1 orphan */
}

static MunitResult
test_killed_sup_stops_children(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t ch = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	xtc_atomic_store_i32(&g_kd_started, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_kd_running, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_kd_stop, 0, xtc_mo_seq_cst);
	ch.fn = kd_worker;
	ch.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &ch, 1, &g_kd_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, kd_killer, NULL, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_kd_started, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_kd_alive_after, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_kd_child_after, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_sup_join(g_kd_sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.3: a user message shaped like a DOWN is not a DOWN.  Its byte layout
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
static int g_fd_stop;

static void
fd_child(void *a)
{
	(void)a;
	g_fd_starts++;
	g_fd_child = xtc_self();
	while (!xtc_atomic_load_i32(&g_fd_stop, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(5 * NA_MS);
}

static void
fd_named(void *a)
{
	(void)a;
	(void)xtc_reg_put(g_fd_reg, "svc", xtc_self(), NULL, XTC_REG_MONITOR);
	while (!xtc_atomic_load_i32(&g_fd_stop, xtc_mo_seq_cst))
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
	g_fd_name_kept = xtc_reg_get(g_fd_reg, "svc", &p) == XTC_OK &&
	    xtc_pid_eq(p, g_fd_named);
	xtc_atomic_store_i32(&g_fd_stop, 1, xtc_mo_seq_cst);
	(void)xtc_sup_stop(g_fd_sup);
	(void)xtc_exit_pid(g_fd_reaper, 1);
}

static MunitResult
test_forged_down_ignored(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t ch = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	(void)p;
	(void)d;
	ch.fn = fd_child;
	ch.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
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
	xtc_loop_destroy(loop);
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
static int g_ac_rc = -999, g_ac_down = -1;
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
	xtc_atomic_store_i32(&g_ac_rc, xtc_sup_add_child(g_ac_sup, &spec, &w),
	    xtc_mo_seq_cst);
	if (xtc_recv(&m, &sz, 50 * NA_MS) == XTC_OK &&
	    xtc_down_info(m, sz, &di) == XTC_OK && di.ref == ref &&
	    di.exit_code == 3)
		xtc_atomic_store_i32(&g_ac_down, 1, xtc_mo_seq_cst);
	else
		xtc_atomic_store_i32(&g_ac_down, 0, xtc_mo_seq_cst);
	if (m != NULL)
		xtc_free(m);
	(void)xtc_sup_stop(g_ac_sup);
}

static MunitResult
test_add_child_keeps_mail(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	so.strategy = XTC_SUP_SIMPLE_OFO;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, NULL, 0, &g_ac_sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ac_caller, loop, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_ac_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_ac_down, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_sup_join(g_ac_sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * on_child_down (2.2).  The embedder's hook sees every child DOWN, fully
 * classified, before the supervisor decides the restart, keyed by the
 * spec (a per-child identity the pid is not).  The PostgreSQL embedder's
 * use: TEMPORARY children whose crash must escalate to a fail-stop.
 */
#define HK_MAX 64
struct hk_rec {
	const char     *name;
	xtc_down_kind_t kind;
	int             signal;
	int             exit_code;
	int             restarts_at_call;   /* n_restarts when the hook ran */
	int             addchild_rc;        /* xtc_sup_add_child from the hook */
};
static struct hk_rec g_hk[HK_MAX];
static int g_hk_n;
static int g_hk_try_add;

static void
hk_fn(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
      const xtc_down_info_t *info, void *user)
{
	struct hk_rec *r;
	(void)user;
	if (g_hk_n >= HK_MAX)
		return;
	r = &g_hk[g_hk_n++];
	r->name = spec->name;
	r->kind = info->kind;
	r->signal = info->signal;
	r->exit_code = info->exit_code;
	r->restarts_at_call = xtc_sup_n_restarts(sup);
	r->addchild_rc = 1;
	if (g_hk_try_add) {
		xtc_child_spec_t c = XTC_CHILD_SPEC_INIT;
		c.name = "never";
		c.fn = ac_quick;
		c.policy = XTC_RESTART_TEMPORARY;
		r->addchild_rc = xtc_sup_add_child(sup, &c, NULL);
	}
}

static const struct hk_rec *
hk_find(const char *name, int nth)
{
	int i;
	for (i = 0; i < g_hk_n; i++)
		if (strcmp(g_hk[i].name, name) == 0 && nth-- == 0)
			return &g_hk[i];
	return NULL;
}

static void
hk_clean(void *a)
{
	(void)a;
}

static void
hk_exit7(void *a)
{
	(void)a;
	(void)xtc_exit_self(7);
}

/* A fault at a low non-NULL address, as test_proc's fault tests use:
 * UBSan traps a NULL store before it faults, and this is not one. */
static void
hk_fault(void)
{
	volatile uintptr_t addr = 0x10;
	*(volatile int *)addr = 1;
}

static void
hk_crash(void *a)
{
	(void)a;
	hk_fault();   /* contained under the default recovery frame */
}

static void
hk_park(void *a)
{
	(void)a;
	for (;;)
		(void)xtc_proc_sleep(1000 * NA_MS);
}

static void
hk_stopper(void *a)
{
	(void)xtc_proc_sleep(50 * NA_MS);
	(void)xtc_sup_stop((xtc_supervisor_t *)a);
}

/* Four TEMPORARY children -- clean, exit 7, a crash, and one parked until
 * the supervisor stops -- report CLEAN, EXIT 7, SIGNAL 11 and the stop's
 * kill, each once, by name; nothing is restarted. */
static MunitResult
test_down_hook_kinds(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t ch[4] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT,
	    XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_supervisor_t *sup = NULL;
	const struct hk_rec *r;
	xtc_pid_t pid;
	(void)p; (void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;   /* the sanitizer owns SIGSEGV (as test_proc's
	                      * fault-containment tests) */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	g_hk_n = 0;
	g_hk_try_add = 1;
	ch[0].name = "clean";  ch[0].fn = hk_clean;
	ch[1].name = "exit7";  ch[1].fn = hk_exit7;
	ch[2].name = "crash";  ch[2].fn = hk_crash;
	ch[3].name = "parked"; ch[3].fn = hk_park;
	for (int i = 0; i < 4; i++)
		ch[i].policy = XTC_RESTART_TEMPORARY;
	so.on_child_down = hk_fn;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, ch, 4, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, hk_stopper, sup, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(g_hk_n, ==, 4);
	munit_assert_not_null(r = hk_find("clean", 0));
	munit_assert_int(r->kind, ==, XTC_DOWN_KIND_CLEAN);
	munit_assert_not_null(r = hk_find("exit7", 0));
	munit_assert_int(r->kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(r->exit_code, ==, 7);
	munit_assert_not_null(r = hk_find("crash", 0));
	munit_assert_int(r->kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(r->signal, ==, SIGSEGV);
	/* The stop's kill: reported before the stop completed. */
	munit_assert_not_null(r = hk_find("parked", 0));
	munit_assert_int(r->kind, !=, XTC_DOWN_KIND_CLEAN);
	munit_assert_int(r->kind, !=, XTC_DOWN_KIND_SIGNAL);
	/* Calling into its own supervisor from the hook fails at once
	 * instead of waiting 5 s on a reply only the hook's fiber sends. */
	munit_assert_int(g_hk[0].addchild_rc, ==, XTC_E_STATE);
	g_hk_try_add = 0;
	return MUNIT_OK;
}

/* A caller built against 2.1 passes the old, shorter xtc_sup_opts_t: the
 * library reads only its declared size, so the hook fields beyond it are
 * NULL and nothing is called.  Garbage past the old size must be ignored. */
static MunitResult
test_down_hook_old_opts(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	union { xtc_sup_opts_t o; unsigned char b[sizeof(xtc_sup_opts_t)]; } u;
	xtc_child_spec_t ch = XTC_CHILD_SPEC_INIT;
	xtc_supervisor_t *sup = NULL;
	xtc_pid_t pid;
	(void)p; (void)d;

	memset(u.b, 0xA5, sizeof u.b);      /* the 2.2 fields hold junk */
	u.o.size = offsetof(xtc_sup_opts_t, on_child_down);   /* 2.1 size */
	u.o.strategy = XTC_SUP_ONE_FOR_ONE;
	u.o.max_restarts = 3;
	u.o.period_ns = 5LL * 1000 * 1000 * 1000;
	u.o.exec = NULL;
	u.o.max_children = 0;
	g_hk_n = 0;
	ch.name = "clean";
	ch.fn = hk_clean;
	ch.policy = XTC_RESTART_TEMPORARY;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &u.o, &ch, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, hk_stopper, sup, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_hk_n, ==, 0);
	return MUNIT_OK;
}

/* PERMANENT one_for_all: a crash reports SIGNAL before the restart it
 * causes (the restart count is still 0 in the hook), and the sibling the
 * restart kills is reported too, once, before the replacements run -- the
 * DOWNs 2.1 dropped. */
static int g_hk_gen;

/* Stop once the restart's replacement has run (g_hk_gen 2).  hk_stopper's
 * fixed 50 ms lost to a loaded host, where the 10 ms sleep, the fault and
 * the restart outlast it (one CPU at nice 19 beside 2 busy loops: 17 of
 * 30 runs ended at g_hk_gen 1).  Bounded at 10 s, so a restart that never
 * comes fails the g_hk_gen check instead of hanging. */
static void
hk_stop_after2(void *a)
{
	int i;
	for (i = 0;
	     i < 10000 && xtc_atomic_load_i32(&g_hk_gen, xtc_mo_relaxed) < 2;
	     i++)
		(void)xtc_proc_sleep(NA_MS);
	(void)xtc_sup_stop((xtc_supervisor_t *)a);
}

static void
hk_crash_once(void *a)
{
	(void)a;
	if (xtc_atomic_fetch_add_i32(&g_hk_gen, 1, xtc_mo_relaxed) == 0) {
		(void)xtc_proc_sleep(10 * NA_MS);
		hk_fault();
	}
	for (;;)
		(void)xtc_proc_sleep(1000 * NA_MS);
}

static MunitResult
test_down_hook_group_restart(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t ch[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_supervisor_t *sup = NULL;
	const struct hk_rec *r;
	xtc_pid_t pid;
	(void)p; (void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;   /* the sanitizer owns SIGSEGV (as test_proc's
	                      * fault-containment tests) */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	g_hk_n = 0;
	g_hk_try_add = 0;
	xtc_atomic_store_i32(&g_hk_gen, 0, xtc_mo_relaxed);
	ch[0].name = "crasher"; ch[0].fn = hk_crash_once;
	ch[1].name = "sibling"; ch[1].fn = hk_park;
	ch[0].policy = ch[1].policy = XTC_RESTART_PERMANENT;
	so.strategy = XTC_SUP_ONE_FOR_ALL;
	so.on_child_down = hk_fn;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, ch, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, hk_stop_after2, sup, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(xtc_atomic_load_i32(&g_hk_gen, xtc_mo_relaxed), ==, 2);
	munit_assert_not_null(r = hk_find("crasher", 0));
	munit_assert_int(r->kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(r->restarts_at_call, ==, 0);   /* before the restart */
	munit_assert_not_null(r = hk_find("sibling", 0));
	munit_assert_int(r->kind, !=, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(r->restarts_at_call, ==, 1);   /* in the restart */
	/* Then the stop kills both replacements: 4 reports in all. */
	munit_assert_int(g_hk_n, ==, 4);
	munit_assert_not_null(hk_find("crasher", 1));
	munit_assert_not_null(hk_find("sibling", 1));
	return MUNIT_OK;
}

/* The same group-restart reporting without a fault (the sibling killed
 * by a one_for_all restart, then the stop), so the sanitizer builds,
 * which skip the fault tests, still run the hook path. */
static void
hk_exit5_once(void *a)
{
	(void)a;
	if (xtc_atomic_fetch_add_i32(&g_hk_gen, 1, xtc_mo_relaxed) == 0) {
		(void)xtc_proc_sleep(10 * NA_MS);
		(void)xtc_exit_self(5);
	}
	for (;;)
		(void)xtc_proc_sleep(1000 * NA_MS);
}

static MunitResult
test_down_hook_group_nofault(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t ch[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_supervisor_t *sup = NULL;
	const struct hk_rec *r;
	xtc_pid_t pid;
	(void)p; (void)d;

	g_hk_n = 0;
	g_hk_try_add = 0;
	xtc_atomic_store_i32(&g_hk_gen, 0, xtc_mo_relaxed);
	ch[0].name = "exiter";  ch[0].fn = hk_exit5_once;
	ch[1].name = "sibling"; ch[1].fn = hk_park;
	ch[0].policy = ch[1].policy = XTC_RESTART_PERMANENT;
	so.strategy = XTC_SUP_ONE_FOR_ALL;
	so.on_child_down = hk_fn;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, ch, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, hk_stop_after2, sup, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(xtc_atomic_load_i32(&g_hk_gen, xtc_mo_relaxed), ==, 2);
	munit_assert_not_null(r = hk_find("exiter", 0));
	munit_assert_int(r->kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(r->exit_code, ==, 5);
	munit_assert_int(r->restarts_at_call, ==, 0);
	munit_assert_not_null(r = hk_find("sibling", 0));
	munit_assert_int(r->restarts_at_call, ==, 1);
	munit_assert_int(g_hk_n, ==, 4);
	return MUNIT_OK;
}

/*
 * 2.2: a child spec carries the xtc_proc_opts_t knobs (mailbox watermark,
 * scheduling class, migratable, stack size), applied to EVERY incarnation; and
 * xtc_sup_child_restarts counts per static child.  The child sends two
 * messages to itself (cap 4, watermark 50%: the second crosses), checks
 * its task is stealable, parks once (its resume runs in its class), and
 * exits 1 the first time (TRANSIENT restart), 0 the second.  Davros report 05.
 */
static int g_ks_wm, g_ks_runs, g_ks_pinned, g_ks_wm_bad;
static xtc_pid_t g_ks_pid[2];

/* A spec stack well above the default (256 KiB). */
#define KS_STACK (1024u * 1024u)
static int g_ks_big;
static xtc_proc_info_t g_ks_info = XTC_PROC_INFO_INIT;

static void
ks_wm(xtc_pid_t self, size_t depth, size_t cap, void *user)
{
	int n = xtc_atomic_load_i32(&g_ks_runs, xtc_mo_seq_cst);
	if (user != (void *)&g_ks_wm || depth != 2 || cap != 4 || n < 1 ||
	    n > 2 || !xtc_pid_eq(self, g_ks_pid[n - 1]))
		xtc_atomic_fetch_add_i32(&g_ks_wm_bad, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_ks_wm, 1, xtc_mo_seq_cst);
}

static void
ks_kid(void *arg)
{
	int n;
	(void)arg;
	n = xtc_atomic_load_i32(&g_ks_runs, xtc_mo_seq_cst);
	if (n < 2)
		g_ks_pid[n] = xtc_self();
	if (xtc_proc_info(xtc_self(), &g_ks_info) == XTC_OK &&
	    g_ks_info.stack_size >= KS_STACK)
		xtc_atomic_fetch_add_i32(&g_ks_big, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_ks_runs, 1, xtc_mo_seq_cst);
	if (__xtc_current_task()->pinned)
		xtc_atomic_fetch_add_i32(&g_ks_pinned, 1, xtc_mo_seq_cst);
	(void)xtc_send(xtc_self(), "a", 1);
	(void)xtc_send(xtc_self(), "b", 1);
	/* A park: the resume is scheduled through the child's class. */
	(void)xtc_proc_sleep(1000 * 1000);
	if (n == 0)
		(void)xtc_exit_self(1);
}

static void
ks_steady(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	for (;;)
		if (xtc_recv(&m, &sz, -1) == XTC_OK)
			__os_free(m);
}

static void
ks_driver(void *arg)
{
	xtc_supervisor_t *sup = arg;
	int i;
	for (i = 0; i < 2000 &&
	     (xtc_atomic_load_i32(&g_ks_runs, xtc_mo_seq_cst) < 2 ||
	         xtc_sup_n_alive(sup) > 1);
	     i++)
		(void)xtc_proc_sleep(1000 * 1000);
	(void)xtc_sup_stop(sup);
}

static MunitResult
test_spec_proc_opts(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_child_spec_t kids[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_exec_class_t cls;
	int n = -1;
	(void)p;
	(void)d;

	g_ks_wm = g_ks_runs = g_ks_pinned = g_ks_wm_bad = g_ks_big = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_exec_class_create(loop, 10, 0, &cls), ==, XTC_OK);
	kids[0].name = "ks";
	kids[0].fn = ks_kid;
	kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[0].mailbox_cap = 4;
	kids[0].mailbox_watermark_pct = 50;
	kids[0].mailbox_watermark_fn = ks_wm;
	kids[0].mailbox_watermark_user = &g_ks_wm;
	kids[0].sched_class = cls;
	kids[0].migratable = 1;
	kids[0].stack_size = KS_STACK;
	kids[1].name = "steady";
	kids[1].fn = ks_steady;
	kids[1].policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_sup_start(loop, NULL, kids, 2, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ks_driver, sup, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&g_ks_runs, xtc_mo_seq_cst), ==,
	    2);
	munit_assert_int(xtc_atomic_load_i32(&g_ks_wm, xtc_mo_seq_cst), ==, 2);
	munit_assert_int(xtc_atomic_load_i32(&g_ks_wm_bad, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_int(xtc_atomic_load_i32(&g_ks_pinned, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_uint64(xtc_exec_class_runs(cls), >=, 2);
	/* Both incarnations ran on the spec's stack size. */
	munit_assert_int(xtc_atomic_load_i32(&g_ks_big, xtc_mo_seq_cst), ==, 2);
	munit_assert_int(xtc_sup_child_restarts(sup, 0, &n), ==, XTC_OK);
	munit_assert_int(n, ==, 1);
	munit_assert_int(xtc_sup_child_restarts(sup, 1, &n), ==, XTC_OK);
	munit_assert_int(n, ==, 0);
	munit_assert_int(xtc_sup_n_restarts(sup), ==, 1);
	munit_assert_int(xtc_sup_child_restarts(sup, 2, &n), ==,
	    XTC_E_NOTFOUND);
	munit_assert_int(xtc_sup_child_restarts(sup, -1, &n), ==,
	    XTC_E_NOTFOUND);
	munit_assert_int(xtc_sup_child_restarts(sup, 0, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_sup_child_restarts(NULL, 0, &n), ==, XTC_E_INVAL);
	munit_assert_int(xtc_sup_join(sup, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.2: a child spec's reg_name.  The supervisor registers each
 * incarnation in opts.registry, replacing the last one's entry, and
 * drops the name when the child dies.  A client blocked in
 * xtc_reg_whereis_wait (not_pid = the dead incarnation) gets the next one
 * as soon as it is registered.  Reports 08 item 1 and 12 item 2: through
 * 2.2 the embedder registered the name itself and could find the
 * predecessor's entry still there.
 */
#define NM_MS (1000LL * 1000)
static xtc_reg_t *g_nm_reg;
static int g_nm_runs;
static xtc_pid_t g_nm_first, g_nm_second, g_nm_seen;
static int g_nm_wait_rc, g_nm_stale, g_nm_gone_rc;
static int64_t g_nm_wait_ns;

static void
nm_engine(void *arg)
{
	void *m;
	size_t sz;
	int n = xtc_atomic_fetch_add_i32(&g_nm_runs, 1, xtc_mo_seq_cst);
	(void)arg;
	if (n == 0) {
		g_nm_first = xtc_self();
		(void)xtc_proc_sleep(10 * NM_MS);
		(void)xtc_exit_self(1); /* crash: TRANSIENT restart */
	}
	g_nm_second = xtc_self();
	for (;;)
		if (xtc_recv(&m, &sz, -1) == XTC_OK)
			xtc_free(m);
}

static void
nm_client(void *arg)
{
	xtc_supervisor_t *sup = arg;
	xtc_pid_t p = XTC_PID_NONE;
	int64_t t0;
	/* The first incarnation, by name. */
	(void)xtc_reg_whereis_wait(g_nm_reg, "engine", XTC_PID_NONE,
	    1000 * NM_MS, &p);
	/* Its death is followed by the next incarnation's registration. */
	t0 = xtc_clock_mono();
	g_nm_wait_rc = xtc_reg_whereis_wait(g_nm_reg, "engine", p, 5000 * NM_MS,
	    &g_nm_seen);
	g_nm_wait_ns = xtc_clock_mono() - t0;
	if (xtc_pid_eq(g_nm_seen, p))
		g_nm_stale = 1;
	(void)xtc_sup_stop(sup);
	(void)xtc_proc_sleep(20 * NM_MS);
	/* The stop unnamed the last incarnation. */
	g_nm_gone_rc = xtc_reg_get(g_nm_reg, "engine", &p);
}

static MunitResult
test_spec_reg_name(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	(void)p;
	(void)d;
	g_nm_runs = 0;
	g_nm_wait_rc = g_nm_stale = g_nm_gone_rc = -99;
	g_nm_stale = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&g_nm_reg), ==, XTC_OK);
	so.registry = g_nm_reg;
	k.name = "engine";
	k.reg_name = "engine";
	k.fn = nm_engine;
	k.policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_sup_start(loop, &so, &k, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, nm_client, sup, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 1000 * NM_MS), ==, XTC_OK);
	munit_assert_int(g_nm_runs, ==, 2);
	munit_assert_int(g_nm_wait_rc, ==, XTC_OK);
	munit_assert_int(g_nm_stale, ==, 0);
	munit_assert_true(xtc_pid_eq(g_nm_seen, g_nm_second));
	munit_assert_false(xtc_pid_eq(g_nm_seen, g_nm_first));
	munit_assert_int64(g_nm_wait_ns, <, 1000 * NM_MS);
	munit_assert_int(g_nm_gone_rc, !=, XTC_OK);
	munit_assert_int(xtc_reg_count(g_nm_reg), ==, 0);
	xtc_reg_destroy(g_nm_reg);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * xtc_reg_send_wait (2.2): a plain thread reports 30 results to a
 * supervised, named engine with a cap-2 mailbox that crashes after every
 * 10 messages it takes (once its mailbox is empty, so no accepted report
 * dies with it).  Each report reaches a live incarnation (the counts sum
 * to 30 across the incarnations) and no send fails.  A name that never
 * arrives ends the wait at its timeout, from a thread and from a proc.
 * Every wait in the test is bounded.  Report 08 item 2.
 */
static xtc_reg_t *g_rs_reg;
static int g_rs_got, g_rs_runs, g_rs_fail, g_rs_done;

static void
rs_engine(void *arg)
{
	void *m;
	size_t sz;
	int n = 0;
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	(void)arg;
	xtc_atomic_fetch_add_i32(&g_rs_runs, 1, xtc_mo_seq_cst);
	for (;;) {
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			continue;
		xtc_free(m);
		xtc_atomic_fetch_add_i32(&g_rs_got, 1, xtc_mo_seq_cst);
		(void)xtc_proc_sleep(500LL * 1000);    /* slower than the thread */
		if (++n >= 10 && xtc_proc_mailbox_stats(xtc_self(), &st) ==
		        XTC_OK && st.depth == 0)
			(void)xtc_exit_self(1);
	}
}

static int64_t g_rs_never_thread_ns, g_rs_never_proc_ns;
static int g_rs_never_thread_rc, g_rs_never_proc_rc;

static void *
rs_thread(void *arg)
{
	int i;
	int64_t t0;
	(void)arg;
	for (i = 0; i < 30; i++)
		if (xtc_reg_send_wait(g_rs_reg, "engine", &i, sizeof i,
		        5000 * NM_MS) != XTC_OK)
			g_rs_fail++;
	/* A name that never arrives: the bound ends the wait. */
	t0 = xtc_clock_mono();
	g_rs_never_thread_rc = xtc_reg_send_wait(g_rs_reg, "never", "a", 1,
	    50 * NM_MS);
	g_rs_never_thread_ns = xtc_clock_mono() - t0;
	xtc_atomic_store_i32(&g_rs_done, 1, xtc_mo_seq_cst);
	return NULL;
}

/* Stops the supervisor once the thread is done and every report landed,
 * or after 10 s, so the test cannot hang. */
static void
rs_stopper(void *arg)
{
	xtc_supervisor_t *sup = arg;
	int64_t t0 = xtc_clock_mono();
	g_rs_never_proc_rc = xtc_reg_send_wait(g_rs_reg, "never", "a", 1,
	    50 * NM_MS);
	g_rs_never_proc_ns = xtc_clock_mono() - t0;
	while ((!xtc_atomic_load_i32(&g_rs_done, xtc_mo_seq_cst) ||
	           xtc_atomic_load_i32(&g_rs_got, xtc_mo_seq_cst) < 30) &&
	    xtc_clock_mono() - t0 < 10000 * NM_MS)
		(void)xtc_proc_sleep(1 * NM_MS);
	(void)xtc_sup_stop(sup);
}

static MunitResult
test_reg_send_wait(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	pthread_t th;
	(void)p;
	(void)d;
	g_rs_got = g_rs_runs = g_rs_fail = g_rs_done = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&g_rs_reg), ==, XTC_OK);
	so.registry = g_rs_reg;
	so.max_restarts = 10;
	k.name = "engine";
	k.reg_name = "engine";
	k.fn = rs_engine;
	k.mailbox_cap = 2;
	k.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_sup_start(loop, &so, &k, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rs_stopper, sup, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, rs_thread, NULL), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(xtc_sup_join(sup, 1000 * NM_MS), ==, XTC_OK);
	munit_assert_int(g_rs_fail, ==, 0);
	munit_assert_int(g_rs_got, ==, 30);
	munit_assert_int(g_rs_runs, >=, 2);   /* at least one restart */
	munit_assert_int(g_rs_never_thread_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_rs_never_proc_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int64(g_rs_never_thread_ns, >=, 50 * NM_MS);
	munit_assert_int64(g_rs_never_thread_ns, <, 1000 * NM_MS);
	munit_assert_int64(g_rs_never_proc_ns, >=, 50 * NM_MS);
	munit_assert_int64(g_rs_never_proc_ns, <, 1000 * NM_MS);
	munit_assert_int(xtc_reg_send_wait(NULL, "x", "a", 1, 0), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_reg_send_wait(g_rs_reg, "none", "a", 1, 0), ==,
	    XTC_E_AGAIN);
	xtc_reg_destroy(g_rs_reg);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.2 (B10): xtc_sup_opts_t.wait_children.  Children are a server child
 * whose init records the order it ran in, then a plain child that
 * records when it first runs.  From a proc, the start returns only after
 * the server's init ran and the plain child runs after it.  A second
 * supervisor whose server child's init fails returns that code
 * (XTC_E_NOMEM) with *out untouched, and the plain child after it never
 * runs.  From a thread with the loop not running: XTC_E_STATE.  From a
 * thread while another thread runs the loop: the start waits, XTC_OK.
 */
static int g_wc_seq, g_wc_svr_at, g_wc_kid_at, g_wc_kid_runs;
static int g_wc_fail_init;

static int
wc_init(void *st)
{
	(void)st;
	(void)xtc_proc_sleep(2LL * 1000 * 1000); /* a slow init */
	g_wc_svr_at = ++g_wc_seq;
	return g_wc_fail_init ? XTC_E_NOMEM : XTC_OK;
}

static void
wc_kid(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	g_wc_kid_runs++;
	if (g_wc_kid_at == 0)
		g_wc_kid_at = ++g_wc_seq;
	while (xtc_recv(&m, &sz, -1) == XTC_OK)
		xtc_free(m);
}

static xtc_svr_callbacks_t g_wc_cb = { .size = sizeof(xtc_svr_callbacks_t),
	.init = wc_init };
static xtc_svr_child_t g_wc_svr = { .size = sizeof(xtc_svr_child_t),
	.cb = &g_wc_cb };

static void
wc_specs(xtc_child_spec_t kids[2])
{
	kids[0] = (xtc_child_spec_t)XTC_CHILD_SPEC_INIT;
	kids[0].name = "svr";
	kids[0].fn = xtc_svr_child_main;
	kids[0].arg = &g_wc_svr;
	kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1] = (xtc_child_spec_t)XTC_CHILD_SPEC_INIT;
	kids[1].name = "kid";
	kids[1].fn = wc_kid;
	kids[1].policy = XTC_RESTART_PERMANENT;
}

struct wc_drive {
	xtc_loop_t *loop;
	int ok_rc, fail_rc, svr_at, kid_at, at_return, kid_runs_after_fail;
	xtc_supervisor_t *ok, *fail;
};

static void
wc_driver(void *arg)
{
	struct wc_drive *w = arg;
	xtc_child_spec_t kids[2];
	xtc_sup_opts_t o = XTC_SUP_OPTS_INIT;
	o.wait_children = 1;
	wc_specs(kids);
	w->ok_rc = xtc_sup_start(w->loop, &o, kids, 2, &w->ok);
	w->at_return = g_wc_seq;
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	w->svr_at = g_wc_svr_at;
	w->kid_at = g_wc_kid_at;
	if (w->ok_rc == XTC_OK)
		(void)xtc_sup_stop(w->ok);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	g_wc_fail_init = 1;
	g_wc_kid_runs = 0;
	w->fail_rc = xtc_sup_start(w->loop, &o, kids, 2, &w->fail);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	w->kid_runs_after_fail = g_wc_kid_runs;
}

struct wc_thread {
	xtc_loop_t *loop;
	int rc;
	int running; /* the loop runs: the keepalive proc is on it */
	xtc_supervisor_t *sup;
};

static void *
wc_thread_start(void *arg)
{
	struct wc_thread *t = arg;
	xtc_child_spec_t kids[2];
	xtc_sup_opts_t o = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	o.wait_children = 1;
	wc_specs(kids);
	/* Before the loop runs the start would be XTC_E_STATE. */
	while (!xtc_atomic_load_i32(&t->running, xtc_mo_seq_cst))
		(void)xtc_thrd_sleep_ns(1000 * 1000);
	t->rc = xtc_sup_start(t->loop, &o, kids, 2, &sup);
	if (t->rc == XTC_OK) {
		(void)xtc_sup_stop(sup);
		xtc_atomic_store_ptr(&t->sup, sup, xtc_mo_seq_cst);
	}
	return NULL;
}

static void
wc_keepalive(void *arg)
{
	struct wc_thread *t = arg;
	int i;
	xtc_atomic_store_i32(&t->running, 1, xtc_mo_seq_cst);
	/* Keep the loop running until the thread's start has returned and
	 * its supervisor has exited. */
	for (i = 0; i < 2000 &&
	     (xtc_atomic_load_ptr(&t->sup, xtc_mo_seq_cst) == NULL ||
	         xtc_sup_alive(xtc_atomic_load_ptr(&t->sup, xtc_mo_seq_cst)));
	     i++)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
}

static MunitResult
test_sup_wait_children(const MunitParameter p[], void *d)
{
	struct wc_drive w;
	struct wc_thread t;
	xtc_child_spec_t kids[2];
	xtc_sup_opts_t o = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	pthread_t th;
	(void)p;
	(void)d;
	memset(&w, 0, sizeof w);
	g_wc_seq = g_wc_svr_at = g_wc_kid_at = g_wc_fail_init = 0;
	munit_assert_int(xtc_loop_create(&w.loop), ==, XTC_OK);
	o.wait_children = 1;
	wc_specs(kids);
	munit_assert_int(xtc_sup_start(w.loop, &o, kids, 2, &sup), ==,
	    XTC_E_STATE);
	munit_assert_ptr_null(sup);
	munit_assert_int(xtc_proc_spawn(w.loop, wc_driver, &w, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(w.loop), ==, XTC_OK);
	munit_assert_int(w.ok_rc, ==, XTC_OK);
	munit_assert_int(w.at_return, >=, 1); /* init ran before return */
	munit_assert_int(w.svr_at, ==, 1);
	munit_assert_int(w.kid_at, ==, 2); /* the kid ran after init */
	munit_assert_int(w.fail_rc, ==, XTC_E_NOMEM);
	munit_assert_ptr_null(w.fail);
	munit_assert_int(w.kid_runs_after_fail, ==, 0);
	munit_assert_int(xtc_sup_join(w.ok, 1000LL * 1000 * 1000), ==, XTC_OK);

	/* A thread while another thread runs the loop. */
	memset(&t, 0, sizeof t);
	g_wc_fail_init = 0;
	t.loop = w.loop;
	munit_assert_int(xtc_proc_spawn(w.loop, wc_keepalive, &t, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, wc_thread_start, &t), ==, 0);
	munit_assert_int(xtc_loop_run(w.loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(t.rc, ==, XTC_OK);
	munit_assert_int(xtc_sup_join(t.sup, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(w.loop);
	return MUNIT_OK;
}

/*
 * 2.2 (report 15): xtc_sup_child_main, a nested supervisor as a child.
 * The root has a nested supervisor (budget: 2 restarts) over one worker
 * that crashes on every start, and a steady sibling.  The worker's
 * crashes stay inside the nested supervisor until its budget is spent;
 * then it exits with XTC_E_RESOURCE, and the root (TRANSIENT spec)
 * restarts the whole subtree once before it is stopped: the sibling is
 * never restarted.  A drain (XTC_APP_SHUTDOWN_MSG to the nested
 * supervisor) is forwarded to its children and the nested supervisor
 * returns once they are gone.
 */
static int g_ns_crashes, g_ns_drained, g_ns_steady_runs, g_ns_crash_mode;
static xtc_down_info_t g_ns_down;
static int g_ns_downs;

#define NS_FULL_CAP 4
static int g_ns_full; /* the worker fills its mailbox, then sleeps */

static void
ns_worker(void *arg)
{
	void *m;
	size_t sz;
	char b = 'x';
	int i;
	(void)arg;
	if (g_ns_crash_mode) {
		g_ns_crashes++;
		(void)xtc_exit_self(9);
	}
	if (g_ns_full) {
		for (i = 0; i < NS_FULL_CAP; i++)
			if (xtc_send(xtc_self(), &b, 1) != XTC_OK)
				return;
		(void)xtc_proc_sleep(20LL * 1000 * 1000);
	}
	while (xtc_recv(&m, &sz, -1) == XTC_OK) {
		int drain = xtc_app_is_shutdown_msg(m, sz);
		xtc_free(m);
		if (drain) {
			g_ns_drained++;
			return;
		}
	}
}

static void
ns_steady(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	g_ns_steady_runs++;
	while (xtc_recv(&m, &sz, -1) == XTC_OK)
		xtc_free(m);
}

static void
ns_root_down(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	(void)sup;
	(void)user;
	if (spec->fn == xtc_sup_child_main) {
		g_ns_down = *info;
		g_ns_downs++;
	}
}

static xtc_sup_opts_t g_ns_opts = { .size = sizeof(xtc_sup_opts_t),
	.strategy = XTC_SUP_ONE_FOR_ONE,
	.max_restarts = 2,
	.period_ns = 5LL * 1000 * 1000 * 1000 };
static xtc_child_spec_t g_ns_kids[1] = { { .size = sizeof(xtc_child_spec_t),
    .name = "worker",
    .fn = ns_worker,
    .policy = XTC_RESTART_PERMANENT } };
static xtc_sup_child_t g_ns_child = { .size = sizeof(xtc_sup_child_t),
	.opts = &g_ns_opts,
	.children = g_ns_kids,
	.n_children = 1 };

struct ns_drive {
	xtc_supervisor_t *root;
	xtc_pid_t nested;
	int nested_gone;
};

static void
ns_driver(void *arg)
{
	struct ns_drive *dr = arg;
	int i;
	/* Crash mode: wait for the subtree's two give-ups. */
	for (i = 0; i < 2000 && g_ns_downs < 2; i++)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
	(void)xtc_sup_stop(dr->root);
}

static MunitResult
test_sup_nested_child(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_child_spec_t kids[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_sup_opts_t ro = XTC_SUP_OPTS_INIT;
	struct ns_drive dr;
	(void)p;
	(void)d;
	memset(&dr, 0, sizeof dr);
	g_ns_crashes = g_ns_drained = g_ns_steady_runs = g_ns_downs = 0;
	g_ns_crash_mode = 1;
	kids[0].name = "nested";
	kids[0].fn = xtc_sup_child_main;
	kids[0].arg = &g_ns_child;
	kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "steady";
	kids[1].fn = ns_steady;
	kids[1].policy = XTC_RESTART_PERMANENT;
	ro.max_restarts = 1;
	ro.on_child_down = ns_root_down;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &ro, kids, 2, &dr.root), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ns_driver, &dr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	/* Each nested run: the first start and 2 restarts, the third
	 * crash spends the budget.  Two nested runs (root restarted the
	 * subtree once). */
	munit_assert_int(g_ns_crashes, ==, 6);
	munit_assert_int(g_ns_downs, >=, 2);
	munit_assert_int(g_ns_down.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(g_ns_down.exit_code, ==, XTC_E_RESOURCE);
	munit_assert_int(g_ns_steady_runs, ==, 1);
	munit_assert_int(xtc_sup_join(dr.root, 1000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* The drain half: a nested supervisor forwards XTC_APP_SHUTDOWN_MSG to
 * its children and returns once they have ended (CLEAN DOWN). */
static void
ns_drainer(void *arg)
{
	xtc_pid_t pid;
	uint64_t ref;
	void *m;
	size_t sz;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	int *out = arg;
	if (xtc_proc_spawn_monitor(__xtc_proc_self_loop(NULL),
	        xtc_sup_child_main, &g_ns_child, NULL, &pid, &ref) != XTC_OK)
		return;
	(void)xtc_proc_sleep(2LL * 1000 * 1000);
	(void)xtc_send(pid, XTC_APP_SHUTDOWN_MSG, sizeof XTC_APP_SHUTDOWN_MSG);
	if (xtc_recv(&m, &sz, 1000LL * 1000 * 1000) != XTC_OK) {
		/* Not drained: end the subtree so the test fails, not hangs. */
		(void)xtc_exit_pid(pid, 1);
		return;
	}
	if (xtc_down_info(m, sz, &di) == XTC_OK)
		*out = di.kind == XTC_DOWN_KIND_CLEAN ? 1 : -1;
	xtc_free(m);
}

static MunitResult
test_sup_nested_drain(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	int clean = 0, full;
	(void)p;
	(void)d;
	g_ns_crash_mode = 0;
	/* Then with the worker at its mailbox_cap when the drain is passed
	 * on: through 2.7 the nested supervisor's request obeyed the cap,
	 * the worker was never asked, and the drain waited for nothing. */
	for (full = 0; full <= 1; full++) {
		g_ns_drained = 0;
		clean = 0;
		g_ns_full = full;
		g_ns_kids[0].mailbox_cap = full ? NS_FULL_CAP : 0;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, ns_drainer, &clean, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		munit_assert_int(g_ns_drained, ==, 1);
		munit_assert_int(clean, ==, 1);
		xtc_loop_destroy(loop);
	}
	g_ns_full = 0;
	g_ns_kids[0].mailbox_cap = 0;
	return MUNIT_OK;
}

/*
 * 2.4: restart backoff on the real clock.  A child that exits at once,
 * delay 20 ms doubling to 40 ms, budget 2: the supervisor restarts it
 * after 20 ms and then 40 ms, and gives up on the third death.  A
 * negative delay is XTC_E_INVAL.  (test_sim_sup_backoff covers the
 * reset, the group strategies and a stop during a delay under DST.)
 */
static int64_t g_bo_at[4];
static int g_bo_n;

static void
bo_kid(void *arg)
{
	(void)arg;
	if (g_bo_n < 4)
		g_bo_at[g_bo_n] = xtc_clock_mono();
	g_bo_n++;
	(void)xtc_exit_self(1);
}

static MunitResult
test_restart_backoff(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	int64_t ms = 1000LL * 1000;
	(void)p;
	(void)d;

	g_bo_n = 0;
	opts.max_restarts = 2;
	k.name = "bo";
	k.fn = bo_kid;
	k.policy = XTC_RESTART_PERMANENT;
	k.restart_delay_ns = -1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, &k, 1, &sup), ==,
	    XTC_E_INVAL);
	k.restart_delay_ns = 20 * ms;
	k.restart_delay_max_ns = 40 * ms;
	munit_assert_int(xtc_sup_start(loop, &opts, &k, 1, &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_bo_n, ==, 3);
	munit_assert_int64(g_bo_at[1] - g_bo_at[0], >=, 20 * ms);
	munit_assert_int64(g_bo_at[2] - g_bo_at[1], >=, 40 * ms);
	munit_assert_int(xtc_sup_n_restarts(sup), ==, 2);
	munit_assert_int(xtc_sup_join(sup, 1000 * ms), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A give-up with opts.give_up_drain_ns (davros report 68).  A supervisor
 * whose restart budget runs out asks its live children to finish with
 * XTC_APP_SHUTDOWN_MSG and waits up to the bound before it stops them.
 * One child spends the budget (2 deaths, budget 1); the other, the
 * listener, is alive at the give-up.  Without the option, and for a
 * caller whose xtc_sup_opts_t ends before the field, the listener is
 * killed unasked, as before.
 */
enum {
	GD_DRAIN,   /* the listener finishes when asked */
	GD_DEAF,    /* it ignores the request: the bound ends the drain */
	GD_STOP,    /* it ignores it, and xtc_sup_stop ends the drain */
	GD_OFF,     /* give_up_drain_ns 0 */
	GD_OLDSIZE, /* an xtc_sup_opts_t that ends before the field */
	GD_NESTED   /* GD_DRAIN in a nested supervisor */
};
#define GD_MS (1000LL * 1000)
static int g_gd_how, g_gd_told, g_gd_kind, g_gd_add_rc, g_gd_deaths;
static int g_gd_sub_code;
static int64_t g_gd_gave_up_at, g_gd_down_at, g_gd_sub_down_at;
static xtc_supervisor_t *g_gd_sup;
static xtc_sup_child_t g_gd_sub = XTC_SUP_CHILD_INIT;

static void
gd_flapper(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(2 * GD_MS);
	(void)xtc_exit_self(7);
}

static void
gd_idle(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(1000 * GD_MS);
}

static void
gd_listener(void *arg)
{
	void *m;
	size_t sz;
	int drain;
	(void)arg;
	for (;;) {
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			continue;
		drain = xtc_app_is_shutdown_msg(m, sz);
		xtc_free(m);
		if (!drain)
			continue;
		g_gd_told++;
		if (g_gd_how != GD_DRAIN)
			continue;
		/* What it owns takes a while to end. */
		(void)xtc_proc_sleep(20 * GD_MS);
		return;
	}
}

/* The flapper's second death is the give-up; the listener's DOWN says
 * how it ended. */
static void
gd_hook(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	(void)sup;
	(void)user;
	if (spec->fn == gd_flapper) {
		if (++g_gd_deaths == 2)
			g_gd_gave_up_at = xtc_clock_mono();
		return;
	}
	g_gd_kind = (int)info->kind;
	g_gd_down_at = xtc_clock_mono();
}

/* GD_NESTED: the parent's hook; the nested supervisor's exit ends the
 * case. */
static void
gd_parent_hook(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	(void)spec;
	(void)user;
	g_gd_sub_code = info->kind == XTC_DOWN_KIND_EXIT ? info->exit_code : 0;
	g_gd_sub_down_at = xtc_clock_mono();
	(void)xtc_sup_stop(sup);
}

/* GD_STOP: once the supervisor is draining, it takes no new child, and
 * a stop ends the drain. */
static void
gd_stopper(void *arg)
{
	xtc_child_spec_t s = XTC_CHILD_SPEC_INIT;
	(void)arg;
	while (g_gd_told == 0)
		(void)xtc_proc_sleep(1 * GD_MS);
	s.name = "late";
	s.fn = gd_idle;
	s.policy = XTC_RESTART_TEMPORARY;
	g_gd_add_rc = xtc_sup_add_child(g_gd_sup, &s, NULL);
	(void)xtc_sup_stop(g_gd_sup);
}

/* One case; returns the time from the give-up to the listener's DOWN. */
static int64_t
gd_run(int how)
{
	union {
		xtc_sup_opts_t o;
		unsigned char b[sizeof(xtc_sup_opts_t)];
	} u;
	xtc_sup_opts_t init = XTC_SUP_OPTS_INIT, po = init;
	xtc_child_spec_t kids[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_child_spec_t sub = XTC_CHILD_SPEC_INIT;
	xtc_loop_t *loop;
	int rc;

	g_gd_how = how == GD_NESTED ? GD_DRAIN : how;
	g_gd_told = g_gd_add_rc = g_gd_deaths = g_gd_sub_code = 0;
	g_gd_kind = -1;
	g_gd_gave_up_at = g_gd_down_at = g_gd_sub_down_at = 0;
	u.o = init;
	u.o.max_restarts = 1;
	u.o.period_ns = 60LL * 1000 * GD_MS;
	u.o.on_child_down = gd_hook;
	u.o.give_up_drain_ns = 10LL * 1000 * GD_MS;
	if (how == GD_DEAF)
		u.o.give_up_drain_ns = 50 * GD_MS;
	if (how == GD_OFF)
		u.o.give_up_drain_ns = 0;
	if (how == GD_OLDSIZE)
		u.o.size = offsetof(xtc_sup_opts_t, give_up_drain_ns);
	kids[0].name = "flapper";
	kids[0].fn = gd_flapper;
	kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "listener";
	kids[1].fn = gd_listener;
	kids[1].policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	if (how == GD_NESTED) {
		g_gd_sub.opts = &u.o;
		g_gd_sub.children = kids;
		g_gd_sub.n_children = 2;
		sub.name = "sub";
		sub.fn = xtc_sup_child_main;
		sub.arg = &g_gd_sub;
		sub.policy = XTC_RESTART_TEMPORARY;
		po.on_child_down = gd_parent_hook;
		munit_assert_int(xtc_sup_start(loop, &po, &sub, 1, &g_gd_sup),
		    ==, XTC_OK);
	} else {
		munit_assert_int(xtc_sup_start(loop, &u.o, kids, 2, &g_gd_sup),
		    ==, XTC_OK);
	}
	if (how == GD_STOP) {
		rc = xtc_proc_spawn(loop, gd_stopper, NULL, NULL, NULL);
		munit_assert_int(rc, ==, XTC_OK);
	}
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_alive(g_gd_sup), ==, 0);
	munit_assert_int(xtc_sup_n_restarts(g_gd_sup), ==,
	    how == GD_NESTED ? 0 : 1);
	munit_assert_int(xtc_sup_join(g_gd_sup, 0), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int64(g_gd_gave_up_at, !=, 0);
	return g_gd_down_at - g_gd_gave_up_at;
}

static MunitResult
test_give_up_drain(const MunitParameter p[], void *d)
{
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_supervisor_t *sup = NULL;
	xtc_loop_t *loop;
	int64_t took;
	(void)p;
	(void)d;

	/* Asked, and waited for: it ends by itself, long before the 10 s. */
	took = gd_run(GD_DRAIN);
	munit_assert_int(g_gd_told, ==, 1);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_CLEAN);
	munit_assert_int64(took, >=, 20 * GD_MS);
	munit_assert_int64(took, <, 5000 * GD_MS);

	/* Asked, deaf: killed when the 50 ms have passed, not before. */
	took = gd_run(GD_DEAF);
	munit_assert_int(g_gd_told, ==, 1);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_KILLED);
	munit_assert_int64(took, >=, 50 * GD_MS);
	munit_assert_int64(took, <, 5000 * GD_MS);

	/* A stop ends the drain; a child added meanwhile is refused. */
	took = gd_run(GD_STOP);
	munit_assert_int(g_gd_told, ==, 1);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_KILLED);
	munit_assert_int(g_gd_add_rc, ==, XTC_E_STATE);
	munit_assert_int64(took, <, 5000 * GD_MS);

	/* Off, and a caller built before the field: killed unasked. */
	(void)gd_run(GD_OFF);
	munit_assert_int(g_gd_told, ==, 0);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_KILLED);
	(void)gd_run(GD_OLDSIZE);
	munit_assert_int(g_gd_told, ==, 0);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_KILLED);

	/* A nested supervisor drains its own children, and only then
	 * fails to its parent. */
	(void)gd_run(GD_NESTED);
	munit_assert_int(g_gd_told, ==, 1);
	munit_assert_int(g_gd_kind, ==, XTC_DOWN_KIND_CLEAN);
	munit_assert_int(g_gd_sub_code, ==, XTC_E_RESOURCE);
	munit_assert_int64(g_gd_sub_down_at, >=, g_gd_down_at);

	opts.give_up_drain_ns = -1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, NULL, 0, &sup), ==,
	    XTC_E_INVAL);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A respawn that fails for want of memory: the child was forgotten (the
 * supervisor alive with nothing running) and the restart counted all the
 * same.  It is tried again, and counts when it succeeds.
 */
static size_t g_rf_proc; /* the size of a spawn's first allocation */
static int g_rf_fail, g_rf_starts, g_rf_alive, g_rf_restarts, g_rf_child;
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
	(void)xtc_sup_child_restarts(g_rf_sup, 0, &g_rf_child);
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
		xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
		xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
		xtc_loop_t *loop = NULL;
		xtc_pid_t pid;

		g_rf_starts = g_rf_alive = g_rf_restarts = g_rf_child = 0;
		k.fn = rf_child;
		k.policy = XTC_RESTART_PERMANENT;
		so.strategy = strat[i];
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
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
		munit_assert_int(g_rf_restarts, ==, 1);
		munit_assert_int(g_rf_child, ==, 1);
		munit_assert_int(xtc_sup_join(g_rf_sup, 0), ==, XTC_OK);
		xtc_loop_destroy(loop);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/respawn_fails", test_respawn_fails, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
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
	{ "/killed_sup_stops_children", test_killed_sup_stops_children, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/add_child_keeps_mail", test_add_child_keeps_mail, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_hook_kinds", test_down_hook_kinds, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_hook_group_restart", test_down_hook_group_restart, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_hook_old_opts", test_down_hook_old_opts, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_hook_group_nofault", test_down_hook_group_nofault, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/restart_backoff", test_restart_backoff, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/spec_proc_opts", test_spec_proc_opts, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/spec_reg_name", test_spec_reg_name, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_send_wait", test_reg_send_wait, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_children", test_sup_wait_children, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/nested_child", test_sup_nested_child, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/forged_down_ignored", test_forged_down_ignored, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/nested_drain", test_sup_nested_drain, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/give_up_drain", test_give_up_drain, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10/sup", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
