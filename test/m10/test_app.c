/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_app.c -- verifies M10.5 xtc_app.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_alloc_audit.h"
#include "xtc_app.h"
#include "xtc_proc.h"
#include "xtc_int.h"
#include "xtc_osproc.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

static _Atomic int g_kid_ran;

static void
kid_proc(void *arg)
{
	void *m; size_t s;
	(void)arg;
	atomic_fetch_add_explicit(&g_kid_ran, 1, memory_order_relaxed);
	(void)xtc_recv(&m, &s, 50 * 1000 * 1000);
	if (m) __os_free(m);
}

/* A driver proc that stops the app once it sees the kid has run. */
static xtc_app_t *g_app;

static void
driver_proc(void *arg)
{
	void *m; size_t s;
	(void)arg;
	while (atomic_load_explicit(&g_kid_ran, memory_order_relaxed) < 1) {
		(void)xtc_recv(&m, &s, 5 * 1000 * 1000);
		if (m) __os_free(m);
	}
	(void)xtc_app_stop(g_app);
}

static MunitResult
test_app_basic(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_sup_opts_t sup_opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[1];
	xtc_pid_t dpid;
	(void)p; (void)d;

	atomic_store(&g_kid_ran, 0);
	opts.name = "test_app";
	sup_opts.max_restarts = 5;
	sup_opts.period_ns    = 1000LL * 1000 * 1000;
	opts.sup = &sup_opts;

	memset(kids, 0, sizeof kids);
	kids[0].size = sizeof kids[0];
	kids[0].name   = "kid";
	kids[0].fn     = kid_proc;
	kids[0].policy = XTC_RESTART_TRANSIENT;

	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	g_app = a;
	munit_assert_not_null(xtc_app_loop(a));
	munit_assert_not_null(xtc_app_registry(a));
	munit_assert_int(xtc_app_start(a, kids, 1), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(a), driver_proc, NULL,
	    NULL, &dpid), ==, XTC_OK);
	munit_assert_int(xtc_app_run(a), ==, XTC_OK);

	munit_assert_int(atomic_load(&g_kid_ran), >=, 1);
	munit_assert_null(xtc_app_exec(a));   /* single-loop: no executor */
	xtc_app_destroy(a);
	return MUNIT_OK;
}

/* ---- multi-loop supervised app: placement + cross-loop restart ---- */
#include "xtc_exec.h"

struct mlctx {
	_Atomic int seen[4];      /* loop id each placed worker observed */
	_Atomic int reported;     /* workers that recorded their loop */
	_Atomic int crash;        /* crasher entries */
	_Atomic int restarted;    /* crasher's post-restart run reached */
};
static struct mlctx g_ml;
static xtc_app_t   *g_ml_app;

static void
ml_worker(void *arg)
{
	int i = (int)(intptr_t)arg;
	if (i >= 0 && i < 4)
		atomic_store(&g_ml.seen[i], xtc_exec_loop_id());
	atomic_fetch_add(&g_ml.reported, 1);
	/* TEMPORARY child: just exit (no restart). */
}

static void
ml_crasher(void *arg)
{
	void *m; size_t s;
	(void)arg;
	if (atomic_fetch_add(&g_ml.crash, 1) == 0)
		xtc_exit_self(1);          /* abnormal -> PERMANENT restart */
	atomic_store(&g_ml.restarted, 1);
	(void)xtc_recv(&m, &s, 60LL * 1000 * 1000);
	if (m) __os_free(m);
}

static void
ml_driver(void *arg)
{
	void *m; size_t s;
	(void)arg;
	while (atomic_load(&g_ml.reported) < 4 ||
	       atomic_load(&g_ml.restarted) < 1) {
		(void)xtc_recv(&m, &s, 5LL * 1000 * 1000);
		if (m) __os_free(m);
	}
	(void)xtc_app_stop(g_ml_app);
}

static MunitResult
test_app_multiloop(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_sup_opts_t sup_opts = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[5];
	xtc_pid_t dpid;
	int i;
	(void)p; (void)d;

	memset(&g_ml, 0, sizeof g_ml);
	for (i = 0; i < 4; i++) atomic_store(&g_ml.seen[i], -1);

	opts.name = "test_ml";
	opts.n_loops = 4;
	sup_opts.max_restarts = 5;
	sup_opts.period_ns    = 2000LL * 1000 * 1000;
	opts.sup = &sup_opts;

	memset(kids, 0, sizeof kids);
	for (i = 0; i < 4; i++) {
		kids[i].size = sizeof kids[i];
		kids[i].name   = "ml_worker";
		kids[i].fn     = ml_worker;
		kids[i].arg    = (void *)(intptr_t)i;
		kids[i].loop   = i;                   /* place on loop i */
		kids[i].policy = XTC_RESTART_TEMPORARY;
	}
	kids[4].size   = sizeof kids[4];
	kids[4].name   = "ml_crasher";
	kids[4].fn     = ml_crasher;
	kids[4].loop   = 2;                       /* crash + restart on loop 2 */
	kids[4].policy = XTC_RESTART_PERMANENT;

	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	g_ml_app = a;
	munit_assert_not_null(xtc_app_exec(a));        /* multi-loop executor */
	munit_assert_int(xtc_exec_n_loops(xtc_app_exec(a)), ==, 4);
	munit_assert_int(xtc_app_start(a, kids, 5), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(a), ml_driver, NULL,
	    NULL, &dpid), ==, XTC_OK);
	munit_assert_int(xtc_app_run(a), ==, XTC_OK);

	/* Every placed worker ran and recorded a VALID executor loop id.
	 * We do not assert seen[i] == i: a child is placed (initially
	 * enqueued) on its requested loop, but procs are unpinned, so the
	 * executor may work-steal one onto an idle loop -- desirable load
	 * balancing.  A -1 here would mean a worker ran during teardown
	 * (__xtc_current_loop cleared), i.e. the app stopped early; the
	 * [0,3] bound still catches that. */
	for (i = 0; i < 4; i++) {
		int lid = atomic_load(&g_ml.seen[i]);
		munit_assert_int(lid, >=, 0);
		munit_assert_int(lid, <=, 3);
	}
	/* The crasher crashed once and was restarted (cross-loop). */
	munit_assert_int(atomic_load(&g_ml.crash), >=, 2);
	munit_assert_int(atomic_load(&g_ml.restarted), ==, 1);
	xtc_app_destroy(a);
	return MUNIT_OK;
}

/* ---- graceful drain: xtc_app_shutdown (PLAN.md 19.27.10) ---- */
#include <signal.h>
#if !defined(_WIN32)
#include <unistd.h>          /* getpid, kill: the POSIX SIGTERM test */
#endif
#include "xtc_inspect.h"

#define MS (1000LL * 1000)

static _Atomic int g_dr_hook_done;   /* at-exit hooks that COMPLETED */
static _Atomic int g_dr_started;     /* children that reached their body */

/* Wait for the drain request; return (the cooperative exit). */
static void
dr_polite(void *arg)
{
	void *m; size_t s;
	(void)arg;
	atomic_fetch_add(&g_dr_started, 1);
	for (;;) {
		if (xtc_recv(&m, &s, -1) != XTC_OK) continue;
		if (xtc_app_is_shutdown_msg(m, s)) { __os_free(m); return; }
		__os_free(m);
	}
}

/* The at-exit hook PARKS for 30 ms before it completes.  If shutdown
 * returned on `!alive` it would return with this hook still pending; the
 * cleanup-complete test (proc-table absence) must see it done. */
static void
dr_slow_hook(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(30 * MS);
	atomic_fetch_add(&g_dr_hook_done, 1);
}

/* Ignores the drain request (throws the message away). */
static void
dr_deaf(void *arg)
{
	void *m; size_t s;
	(void)arg;
	(void)xtc_proc_at_exit(dr_slow_hook, NULL);
	atomic_fetch_add(&g_dr_started, 1);
	for (;;)
		if (xtc_recv(&m, &s, -1) == XTC_OK) __os_free(m);
}

/* Masked forever: neither the request nor the force-cancel can land. */
static void
dr_masked(void *arg)
{
	(void)arg;
	(void)xtc_mask_enter();
	atomic_fetch_add(&g_dr_started, 1);
	for (;;)
		(void)xtc_proc_sleep(5 * MS);
}

static void
dr_spec(xtc_child_spec_t *k, xtc_proc_fn fn, xtc_restart_policy_t pol)
{
	memset(k, 0, sizeof *k);
	k->size = sizeof *k;
	k->name = "dr";
	k->fn = fn;
	k->policy = pol;
}

struct dr_run {
	xtc_app_t              *app;
	int64_t                 drain_ns, force_ns;
	int                     n_kids;
	int                     rc;
	xtc_app_drain_report_t  rep;
};

/* Shutdown from a plain thread once every child is in its body. */
static void *
dr_thread(void *arg)
{
	struct dr_run *r = arg;
	while (atomic_load(&g_dr_started) < r->n_kids)
		(void)xtc_sleep_ns(1 * MS);
	r->rc = xtc_app_shutdown(r->app, r->drain_ns, r->force_ns, &r->rep);
	return NULL;
}

static void
dr_go(struct dr_run *r, xtc_child_spec_t *kids, int n, int n_loops)
{
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_app_drain_report_t init = XTC_APP_DRAIN_REPORT_INIT;
	pthread_t th;

	atomic_store(&g_dr_hook_done, 0);
	atomic_store(&g_dr_started, 0);
	opts.no_tuning_check = 1;
	opts.n_loops = n_loops;
	r->n_kids = n;
	r->rep = init;
	munit_assert_int(xtc_app_create(&opts, &r->app), ==, XTC_OK);
	munit_assert_int(xtc_app_start(r->app, kids, n), ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, dr_thread, r), ==, 0);
	munit_assert_int(xtc_app_run(r->app), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
}

/* A child that drains within drain_ns is reported drained -- PERMANENT
 * (which must not be restarted into the drain) and TRANSIENT alike. */
static MunitResult
test_app_shutdown_drains(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[2];
	struct dr_run r;
	(void)p; (void)d;
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], dr_polite, XTC_RESTART_PERMANENT);
	dr_spec(&kids[1], dr_polite, XTC_RESTART_TRANSIENT);
	r.drain_ns = 5000 * MS;
	r.force_ns = 1000 * MS;
	dr_go(&r, kids, 2, 1);
	munit_assert_int(r.rc, ==, XTC_OK);
	munit_assert_size(r.rep.size, ==, sizeof r.rep);
	munit_assert_int(r.rep.n_children, ==, 2);
	munit_assert_int(r.rep.n_drained, ==, 2);
	munit_assert_int(r.rep.n_forced, ==, 0);
	munit_assert_int(r.rep.n_survivors, ==, 0);
	munit_assert_uint64(r.rep.forced_mask | r.rep.survivor_mask, ==, 0);
	/* It returned when they drained, not at the deadline. */
	munit_assert_int64(r.rep.elapsed_ns, <, 2000 * MS);
	xtc_app_destroy(r.app);
	return MUNIT_OK;
}

/* A child that ignores the request is force-cancelled and reported, and
 * shutdown returns only after its (parking) at-exit hook COMPLETED. */
static MunitResult
test_app_shutdown_forces(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[2];
	struct dr_run r;
	(void)p; (void)d;
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], dr_polite, XTC_RESTART_PERMANENT);
	dr_spec(&kids[1], dr_deaf, XTC_RESTART_PERMANENT);
	r.drain_ns = 100 * MS;
	r.force_ns = 2000 * MS;
	dr_go(&r, kids, 2, 1);
	munit_assert_int(r.rc, ==, XTC_OK);
	munit_assert_int(r.rep.n_drained, ==, 1);
	munit_assert_int(r.rep.n_forced, ==, 1);
	munit_assert_int(r.rep.n_survivors, ==, 0);
	munit_assert_uint64(r.rep.forced_mask, ==, 1u << 1);
	munit_assert_int(atomic_load(&g_dr_hook_done), ==, 1);
	munit_assert_int64(r.rep.elapsed_ns, >=, 100 * MS);
	xtc_app_destroy(r.app);
	return MUNIT_OK;
}

/* A MASKED child is reported not-drained and shutdown still returns
 * within drain_ns + force_ns + slack (and so does xtc_app_run). */
static MunitResult
test_app_shutdown_masked_bounded(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[2];
	struct dr_run r;
	int64_t t0, t1;
	(void)p; (void)d;
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], dr_polite, XTC_RESTART_PERMANENT);
	dr_spec(&kids[1], dr_masked, XTC_RESTART_PERMANENT);
	r.drain_ns = 200 * MS;
	r.force_ns = 300 * MS;
	t0 = xtc_clock_mono();
	dr_go(&r, kids, 2, 1);
	t1 = xtc_clock_mono();
	munit_assert_int(r.rc, ==, XTC_E_AGAIN);
	munit_assert_int(r.rep.n_drained, ==, 1);
	munit_assert_int(r.rep.n_forced, ==, 0);
	munit_assert_int(r.rep.n_survivors, ==, 1);
	munit_assert_uint64(r.rep.survivor_mask, ==, 1u << 1);
	munit_assert_int64(r.rep.elapsed_ns, >=, 500 * MS);
	munit_assert_int64(r.rep.elapsed_ns, <, 500 * MS + 250 * MS);
	/* The whole run (incl. waiting for the children to start). */
	munit_assert_int64(t1 - t0, <, 3000 * MS);
	xtc_app_destroy(r.app);
	return MUNIT_OK;
}

/* Multi-loop: the supervisor stops the executor the instant it exits
 * (sup.c), which can freeze a force-cancelled child mid-cleanup.  The
 * report must stay HONEST about that and the call bounded: a child is
 * only "forced" if its cleanup really completed, else a survivor. */
static MunitResult
test_app_shutdown_multiloop(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[3];
	struct dr_run r;
	(void)p; (void)d;
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], dr_polite, XTC_RESTART_PERMANENT);
	dr_spec(&kids[1], dr_deaf, XTC_RESTART_PERMANENT);
	dr_spec(&kids[2], dr_polite, XTC_RESTART_TRANSIENT);
	kids[1].loop = 1;
	kids[2].loop = 2;
	r.drain_ns = 100 * MS;
	r.force_ns = 300 * MS;
	dr_go(&r, kids, 3, 3);
	munit_assert_int(r.rep.n_drained + r.rep.n_forced + r.rep.n_survivors,
	    ==, 3);
	munit_assert_int(r.rc, ==, r.rep.n_survivors ? XTC_E_AGAIN : XTC_OK);
	/* The TRANSIENT child returned and exited while the executor ran. */
	munit_assert_int(r.rep.n_drained, >=, 1);
	munit_assert_uint64(r.rep.survivor_mask & (1u << 2), ==, 0);
	/* Deaf child: forced means its (parking) hook finished. */
	if (r.rep.forced_mask & (1u << 1))
		munit_assert_int(atomic_load(&g_dr_hook_done), ==, 1);
	else
		munit_assert_uint64(r.rep.survivor_mask & (1u << 1), !=, 0);
	munit_assert_int64(r.rep.elapsed_ns, <, 400 * MS + 250 * MS);
	xtc_app_destroy(r.app);
	return MUNIT_OK;
}

static xtc_app_t              *g_inval_app;
static xtc_app_drain_report_t  g_inval_rep;
static int                     g_inval_rc, g_inval_rc2;

static void
inval_driver(void *arg)
{
	(void)arg;
	g_inval_rc = xtc_app_shutdown(g_inval_app, 0, 100 * MS, &g_inval_rep);
	g_inval_rc2 = xtc_app_shutdown(g_inval_app, 0, 0, NULL);
}

/* A child at its mailbox_cap: it fills its own mailbox, sleeps while the
 * request arrives, then reads.  Through 2.1.13 the request was an
 * ordinary send under the cap, refused here, and the child was
 * force-killed at the deadline (API audit D2). */
#define DR_FULL_CAP 4

static void
dr_full(void *arg)
{
	void *m; size_t s;
	char b = 'x';
	int i;
	(void)arg;
	for (i = 0; i < 2 * DR_FULL_CAP; i++)
		if (xtc_send(xtc_self(), &b, 1) != XTC_OK)
			break;
	munit_assert_int(i, ==, DR_FULL_CAP);
	atomic_fetch_add(&g_dr_started, 1);
	(void)xtc_proc_sleep(200 * MS);
	while (xtc_recv(&m, &s, -1) == XTC_OK) {
		int drain = xtc_app_is_shutdown_msg(m, s);
		__os_free(m);
		if (drain)
			return;
	}
}

static MunitResult
test_app_shutdown_full_mailbox(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[1];
	struct dr_run r;
	(void)p; (void)d;
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], dr_full, XTC_RESTART_TRANSIENT);
	kids[0].mailbox_cap = DR_FULL_CAP;
	r.drain_ns = 3000 * MS;
	r.force_ns = 1000 * MS;
	dr_go(&r, kids, 1, 1);
	munit_assert_int(r.rc, ==, XTC_OK);
	munit_assert_int(r.rep.n_drained, ==, 1);
	munit_assert_int(r.rep.n_forced, ==, 0);
	munit_assert_int64(r.rep.elapsed_ns, <, 2000 * MS);
	xtc_app_destroy(r.app);
	return MUNIT_OK;
}

/* Argument validation incl. the size-versioned report. */
static MunitResult
test_app_shutdown_inval(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_app_drain_report_t rep = XTC_APP_DRAIN_REPORT_INIT;
	xtc_pid_t dpid;
	(void)p; (void)d;
	munit_assert_int(xtc_app_shutdown(NULL, 0, 0, NULL), ==, XTC_E_INVAL);
	opts.no_tuning_check = 1;
	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	munit_assert_int(xtc_app_shutdown(a, 0, 0, &rep), ==, XTC_E_INVAL);
	munit_assert_int(xtc_app_start(a, NULL, 0), ==, XTC_OK);
	munit_assert_int(xtc_app_shutdown(a, -1, 0, NULL), ==, XTC_E_INVAL);
	rep.size = sizeof rep.size;
	munit_assert_int(xtc_app_shutdown(a, 0, 0, &rep), ==, XTC_E_INVAL);
	munit_assert_int(xtc_app_is_shutdown_msg(XTC_APP_SHUTDOWN_MSG,
	    sizeof XTC_APP_SHUTDOWN_MSG), ==, 1);
	munit_assert_int(xtc_app_is_shutdown_msg("x", 2), ==, 0);
	/* Not running yet: nothing could drain. */
	rep.size = sizeof rep;
	munit_assert_int(xtc_app_shutdown(a, 0, 0, &rep), ==, XTC_E_INVAL);
	/* Zero children, shutdown from a (non-child) proc: run returns. */
	g_inval_app = a;
	g_inval_rep = rep;
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(a), inval_driver, NULL,
	    NULL, &dpid), ==, XTC_OK);
	munit_assert_int(xtc_app_run(a), ==, XTC_OK);
	munit_assert_int(g_inval_rc, ==, XTC_OK);
	munit_assert_int(g_inval_rep.n_children, ==, 0);
	munit_assert_int(g_inval_rc2, ==, XTC_E_INVAL);   /* one per app */
	xtc_app_destroy(a);
	return MUNIT_OK;
}

#if !defined(_WIN32)
/* The opt-in helper drains on a self-sent SIGTERM, and restores the
 * previous disposition on destroy. */
static xtc_app_drain_report_t g_sig_rep;

static void
sig_sender(void *arg)
{
	(void)arg;
	while (atomic_load(&g_dr_started) < 2)
		(void)xtc_proc_sleep(1 * MS);
	(void)kill(getpid(), SIGTERM);
}

static MunitResult
test_app_drain_on_sigterm(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_app_drain_report_t init = XTC_APP_DRAIN_REPORT_INIT;
	xtc_child_spec_t kids[2];
	struct sigaction before, after;
	xtc_pid_t spid;
	(void)p; (void)d;

	atomic_store(&g_dr_hook_done, 0);
	atomic_store(&g_dr_started, 0);
	g_sig_rep = init;
	opts.no_tuning_check = 1;
	dr_spec(&kids[0], dr_polite, XTC_RESTART_PERMANENT);
	dr_spec(&kids[1], dr_deaf, XTC_RESTART_PERMANENT);
	munit_assert_int(sigaction(SIGTERM, NULL, &before), ==, 0);
	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	munit_assert_int(xtc_app_start(a, kids, 2), ==, XTC_OK);
	munit_assert_int(xtc_app_drain_on_signal(a, 100 * MS, 2000 * MS,
	    &g_sig_rep), ==, XTC_OK);
	munit_assert_int(xtc_app_drain_on_signal(a, 0, 0, NULL), ==,
	    XTC_E_INVAL);                            /* one armed app */
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(a), sig_sender, NULL,
	    NULL, &spid), ==, XTC_OK);
	munit_assert_int(xtc_app_run(a), ==, XTC_OK);
	munit_assert_int(g_sig_rep.n_children, ==, 2);
	munit_assert_int(g_sig_rep.n_drained, ==, 1);
	munit_assert_int(g_sig_rep.n_forced, ==, 1);
	munit_assert_int(g_sig_rep.n_survivors, ==, 0);
	munit_assert_int(atomic_load(&g_dr_hook_done), ==, 1);
	xtc_app_destroy(a);
	munit_assert_int(sigaction(SIGTERM, NULL, &after), ==, 0);
	/* Compare as function pointers: munit_assert_ptr converts to void *,
	 * which -Wpedantic (CI's -Werror jobs) rejects for a function
	 * pointer. */
	munit_assert_true(after.sa_handler == before.sa_handler);
	return MUNIT_OK;
}

/*
 * A SIGTERM for a child process is the child's.  A child forked by
 * xtc_osproc_spawn inherits the armed handler and its pipe: through
 * 2.1.15 the signal drained the PARENT's app, and the child, which
 * xtc_xproc_destroy sends that signal to end, ran on.
 */
static xtc_app_t *g_fk_app;
static int g_fk_status;
static int g_fk_drained;

static int
fk_child(int ctrl_fd, void *arg)
{
	(void)ctrl_fd;
	(void)arg;
	(void)xtc_sleep_ns(3000 * MS);
	return 0;
}

static void
fk_parent(void *arg)
{
	xtc_osproc_t *c = NULL;
	void *m;
	size_t n;

	(void)arg;
	if (xtc_osproc_isolated_spawn("fk", fk_child, NULL, &c) != XTC_OK)
		return;
	(void)xtc_osproc_signal(c, SIGTERM);
	(void)xtc_osproc_wait(c, &g_fk_status, 10000 * MS);
	xtc_osproc_destroy(c);
	/* The watcher looks every 50 ms. */
	if (xtc_recv(&m, &n, 200 * MS) == XTC_OK) {
		g_fk_drained = xtc_app_is_shutdown_msg(m, n);
		xtc_free(m);
	}
	(void)xtc_app_stop(g_fk_app);
}

static MunitResult
test_app_drain_child_sigterm(const MunitParameter p[], void *d)
{
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_child_spec_t kid;

	(void)p;
	(void)d;
	g_fk_status = -1;
	g_fk_drained = 0;
	opts.no_tuning_check = 1;
	dr_spec(&kid, fk_parent, XTC_RESTART_TEMPORARY);
	munit_assert_int(xtc_app_create(&opts, &g_fk_app), ==, XTC_OK);
	munit_assert_int(xtc_app_start(g_fk_app, &kid, 1), ==, XTC_OK);
	munit_assert_int(xtc_app_drain_on_signal(g_fk_app, 100 * MS, 2000 * MS,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_app_run(g_fk_app), ==, XTC_OK);
	xtc_app_destroy(g_fk_app);
	munit_assert_int(g_fk_drained, ==, 0);
	munit_assert_true(WIFSIGNALED(g_fk_status));
	munit_assert_int(WTERMSIG(g_fk_status), ==, SIGTERM);
	return MUNIT_OK;
}
#else
/* xtc_app_drain_on_signal is POSIX-only (XTC_E_NOSYS on Windows, which
 * has no SIGTERM/sigaction); assert exactly that. */
static MunitResult
test_app_drain_on_sigterm(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	(void)p; (void)d;
	opts.no_tuning_check = 1;
	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	munit_assert_int(xtc_app_drain_on_signal(a, 0, 0, NULL), ==,
	    XTC_E_NOSYS);
	xtc_app_destroy(a);
	return MUNIT_OK;
}
#endif /* !_WIN32 */

/* ---- sup exit waits for its children's cleanup (multi-loop) ----
 *
 * A multi-loop app: 3 children on loops 1..3, each with an at-exit hook
 * that takes 50 ms and then records that it finished.  xtc_app_stop ->
 * the supervisor kills them and exits.  Every hook must have FINISHED by
 * the time xtc_app_run returns.  Before the fix the supervisor called
 * xtc_exec_stop right after sending the kills, so the executor stopped
 * while the hooks were still sleeping: hooks_done < 3 when run returned. */
static _Atomic int g_ex_started, g_ex_hooks_done;
static xtc_app_t *g_ex_app;

static void
ex_slow_hook(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	atomic_fetch_add(&g_ex_hooks_done, 1);
}

static void
ex_child(void *a)
{
	void *m = NULL;
	size_t n;
	(void)a;
	(void)xtc_proc_at_exit(ex_slow_hook, NULL);
	atomic_fetch_add(&g_ex_started, 1);
	for (;;) {
		(void)xtc_recv(&m, &n, 100LL * 1000 * 1000);
		if (m != NULL) { xtc_free(m); m = NULL; }
	}
}

static void
ex_driver(void *a)
{
	(void)a;
	while (atomic_load(&g_ex_started) < 3)
		(void)xtc_proc_sleep(5LL * 1000 * 1000);
	(void)xtc_app_stop(g_ex_app);
}

static MunitResult
test_app_stop_waits_cleanup_multiloop(const MunitParameter p[], void *d)
{
	xtc_app_t *a;
	xtc_app_opts_t opts = XTC_APP_OPTS_DEFAULT;
	xtc_child_spec_t kids[3];
	int i;
	(void)p; (void)d;

	atomic_store(&g_ex_started, 0);
	atomic_store(&g_ex_hooks_done, 0);
	opts.name = "test_ex";
	opts.n_loops = 4;
	memset(kids, 0, sizeof kids);
	for (i = 0; i < 3; i++) {
		kids[i].size = sizeof kids[i];
		kids[i].name   = "ex_child";
		kids[i].fn     = ex_child;
		kids[i].loop   = i + 1;
		kids[i].policy = XTC_RESTART_TEMPORARY;
	}
	munit_assert_int(xtc_app_create(&opts, &a), ==, XTC_OK);
	g_ex_app = a;
	munit_assert_int(xtc_app_start(a, kids, 3), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(a), ex_driver, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_app_run(a), ==, XTC_OK);
	munit_assert_int(atomic_load(&g_ex_hooks_done), ==, 3);
	xtc_app_destroy(a);
	return MUNIT_OK;
}


/* PIDs are executor-relative: every standalone loop encodes loop_id 0, so
 * a proc on an UNRELATED standalone loop can carry a pid equal to ours.
 * aeq_by is that bystander: it counts messages it receives and records
 * whether it exited normally (a kill aimed at the wrong proc stops it). */
static _Atomic int g_aeq_stop, g_aeq_by_msgs, g_aeq_by_normal;
static void
aeq_by(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	while (!atomic_load(&g_aeq_stop)) {
		m = NULL;
		if (xtc_recv(&m, &s, 1000000) == XTC_OK) {
			atomic_fetch_add(&g_aeq_by_msgs, 1);
			xtc_free(m);
		}
	}
	atomic_fetch_add(&g_aeq_by_normal, 1);
}
static void *
aeq_loop_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}
/* Spawn n bystanders on a fresh loop b (registered FIRST, so an off-loop
 * pid-only lookup also prefers it) and run it on its own thread. */
static void
aeq_by_start(xtc_loop_t **b, xtc_pid_t *by, int n, pthread_t *th)
{
	int i;
	atomic_store(&g_aeq_stop, 0);
	atomic_store(&g_aeq_by_msgs, 0);
	atomic_store(&g_aeq_by_normal, 0);
	munit_assert_int(xtc_loop_init(b), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(*b, aeq_by, NULL, NULL, &by[i]),
		    ==, XTC_OK);
	munit_assert_int(pthread_create(th, NULL, aeq_loop_thread, *b), ==, 0);
}
static int
aeq_has_equal(const xtc_pid_t *by, int n, xtc_pid_t p)
{
	int i;
	for (i = 0; i < n; i++)
		if (xtc_pid_eq(by[i], p)) return 1;
	return 0;
}

static xtc_pid_t g_aeq_kid_pid;
static void
aeq_kid(void *arg)
{
	g_aeq_kid_pid = xtc_self();
	dr_deaf(arg);
}
/* xtc_app_shutdown from a PLAIN THREAD resolved kid pids by pid alone,
 * which off-loop means "first registered loop with loop_id 0": the drain
 * message and the force-kill went to the bystander on loop B, and the
 * kid (still present) was reported a survivor. */
static MunitResult
test_app_shutdown_equal_pid_other_loop(const MunitParameter p[], void *d)
{
	xtc_child_spec_t kids[1];
	struct dr_run r;
	xtc_loop_t *lb = NULL;
	xtc_pid_t by[8];
	pthread_t th;
	(void)p; (void)d;

	aeq_by_start(&lb, by, 8, &th);
	memset(&r, 0, sizeof r);
	dr_spec(&kids[0], aeq_kid, XTC_RESTART_PERMANENT);
	r.drain_ns = 50 * MS;
	r.force_ns = 1000 * MS;
	dr_go(&r, kids, 1, 1);
	atomic_store(&g_aeq_stop, 1);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_true(aeq_has_equal(by, 8, g_aeq_kid_pid));   /* premise */
	munit_assert_int(atomic_load(&g_aeq_by_normal), ==, 8);   /* none killed */
	munit_assert_int(atomic_load(&g_aeq_by_msgs), ==, 0);     /* no stray msg */
	munit_assert_int(r.rc, ==, XTC_OK);
	munit_assert_int(r.rep.n_forced, ==, 1);
	munit_assert_int(r.rep.n_survivors, ==, 0);
	munit_assert_int(atomic_load(&g_dr_hook_done), ==, 1);
	xtc_app_destroy(r.app);
	munit_assert_int(xtc_loop_fini(lb), ==, XTC_OK);
	return MUNIT_OK;
}

/* ---- the root supervisor's exit ends xtc_app_run (davros report 12) ---- */
#include "xtc_reg.h"

static void
gu_crasher(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(1 * MS);
	(void)xtc_exit_self(7);
}

/* An unsupervised proc parked forever on the app's loop. */
static void
gu_parked(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	for (;;)
		if (xtc_recv(&m, &s, -1) == XTC_OK)
			__os_free(m);
}

struct gu_run {
	xtc_app_t *app;
	int rc;
	_Atomic int done;
};

static void *
gu_thread(void *arg)
{
	struct gu_run *r = arg;
	r->rc = xtc_app_run(r->app);
	atomic_store_explicit(&r->done, 1, memory_order_seq_cst);
	return NULL;
}

/* A single-loop app whose supervisor gives up (restart intensity) while
 * another proc is parked on its loop: xtc_app_run returns.  `extra` is
 * the parked proc's body: a registry reaper spawned as xtc_reg.h says
 * ("spawn ONE proc with this body"), or any proc. */
static void
gu_case(xtc_proc_fn extra, int use_reg)
{
	xtc_app_opts_t ao = XTC_APP_OPTS_DEFAULT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kid = XTC_CHILD_SPEC_INIT;
	struct gu_run r;
	pthread_t th;
	xtc_pid_t pid;
	int i;

	memset(&r, 0, sizeof r);
	ao.no_tuning_check = 1;
	so.max_restarts = 1;
	so.period_ns = 60LL * 1000 * MS;
	ao.sup = &so;
	kid.name = "crasher";
	kid.fn = gu_crasher;
	kid.policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_app_create(&ao, &r.app), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_app_loop(r.app), extra,
	                     use_reg ? (void *)xtc_app_registry(r.app) : NULL,
	                     NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_app_start(r.app, &kid, 1), ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, gu_thread, &r), ==, 0);
	for (i = 0;
	     i < 300 && !atomic_load_explicit(&r.done, memory_order_seq_cst);
	     i++)
		(void)__os_sleep_ns(10 * MS);
	munit_assert_int(atomic_load_explicit(&r.done, memory_order_seq_cst),
	    ==, 1);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(r.rc, ==, XTC_OK);
	xtc_app_destroy(r.app);
}

static MunitResult
test_app_giveup_returns(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	gu_case(gu_parked, 0);
	gu_case(xtc_reg_reaper, 1);
	return MUNIT_OK;
}

/* ---- a kill of the proc that runs xtc_app_shutdown ---- */

/*
 * xtc_app_shutdown called from a proc, a request, that its own listener
 * ends when the listener is asked to finish, so as to leave no request
 * behind.  The kill used to unwind the request out of the shutdown's
 * wait: the supervisor was never stopped, a second shutdown was
 * refused, and xtc_app_run did not return.  The shutdown now masks its
 * caller, so the kill takes effect when the shutdown is done: the
 * report is written, the app stops, and the call does not return.
 * SK_WAITS: a listener that waits for the request to leave cannot
 * finish before the shutdown does, and is forced after its drain_ns.
 */
enum { SK_KILLS, SK_WAITS };
static xtc_app_t *g_sk_app;
static int g_sk_how;
static _Atomic int g_sk_returned, g_sk_left;
static xtc_app_drain_report_t g_sk_rep;

static void
sk_left(void *arg)
{
	(void)arg;
	(void)atomic_fetch_add(&g_sk_left, 1);
}

static void
sk_request(void *arg)
{
	int64_t drain_ns = g_sk_how == SK_WAITS ? 500 * MS : 5000 * MS;
	(void)arg;
	(void)xtc_proc_at_exit(sk_left, NULL);
	(void)xtc_proc_sleep(5 * MS);
	(void)xtc_app_shutdown(g_sk_app, drain_ns, 5000 * MS, &g_sk_rep);
	/* Not reached: the listener's kill is honored as the call ends. */
	(void)atomic_fetch_add(&g_sk_returned, 1);
}

static void
sk_listener(void *arg)
{
	xtc_pid_t req;
	uint64_t ref;
	void *m;
	size_t sz;
	int drain = 0;
	(void)arg;
	if (xtc_proc_spawn_monitor(xtc_app_loop(g_sk_app), sk_request, NULL,
	        NULL, &req, &ref) != XTC_OK)
		return;
	while (!drain) {
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			continue;
		drain = xtc_app_is_shutdown_msg(m, sz);
		__os_free(m);
	}
	(void)xtc_exit_pid(req, 1);
	/* SK_WAITS: its DOWN, which cannot come before the shutdown ends. */
	if (g_sk_how == SK_WAITS && xtc_recv(&m, &sz, -1) == XTC_OK)
		__os_free(m);
}

/* A second child, so that the shutdown is still waiting when the
 * listener's kill comes: it needs 20 ms once it is asked. */
static void
sk_other(void *arg)
{
	void *m;
	size_t sz;
	int drain = 0;
	(void)arg;
	while (!drain) {
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			continue;
		drain = xtc_app_is_shutdown_msg(m, sz);
		__os_free(m);
	}
	(void)xtc_proc_sleep(20 * MS);
}

static void
sk_run(int how)
{
	xtc_app_opts_t ao = XTC_APP_OPTS_DEFAULT;
	xtc_child_spec_t kids[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_app_drain_report_t init = XTC_APP_DRAIN_REPORT_INIT;
	struct gu_run r;
	pthread_t th;
	int i;

	memset(&r, 0, sizeof r);
	g_sk_how = how;
	g_sk_rep = init;
	atomic_store(&g_sk_returned, 0);
	atomic_store(&g_sk_left, 0);
	ao.no_tuning_check = 1;
	kids[0].name = "listener";
	kids[0].fn = sk_listener;
	kids[0].policy = XTC_RESTART_TRANSIENT;
	kids[1].name = "other";
	kids[1].fn = sk_other;
	kids[1].policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_app_create(&ao, &g_sk_app), ==, XTC_OK);
	munit_assert_int(xtc_app_start(g_sk_app, kids, 2), ==, XTC_OK);
	r.app = g_sk_app;
	munit_assert_int(pthread_create(&th, NULL, gu_thread, &r), ==, 0);
	/* 10 s: a run that never returns fails here instead of hanging. */
	for (i = 0; i < 1000 && !atomic_load(&r.done); i++)
		(void)__os_sleep_ns(10 * MS);
	munit_assert_int(atomic_load(&r.done), ==, 1);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(r.rc, ==, XTC_OK);
	xtc_app_destroy(g_sk_app);
	/* The kill took effect, after the shutdown and not inside it. */
	munit_assert_int(atomic_load(&g_sk_returned), ==, 0);
	munit_assert_int(atomic_load(&g_sk_left), ==, 1);
	munit_assert_int(g_sk_rep.n_children, ==, 2);
	munit_assert_int(g_sk_rep.n_survivors, ==, 0);
}

static MunitResult
test_app_shutdown_caller_killed(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	sk_run(SK_KILLS);
	munit_assert_int(g_sk_rep.n_drained, ==, 2);
	munit_assert_int(g_sk_rep.n_forced, ==, 0);

	sk_run(SK_WAITS);
	munit_assert_int(g_sk_rep.n_drained, ==, 1);
	munit_assert_int(g_sk_rep.n_forced, ==, 1);
	munit_assert_uint64(g_sk_rep.forced_mask, ==, 1);
	munit_assert_int64(g_sk_rep.elapsed_ns, >=, 500 * MS);
	return MUNIT_OK;
}

/* ---- destroy with no thread running the app's loop (davros report 69) ---- */

/*
 * xtc_app_destroy on an app that owns its loop, while no thread runs
 * it.  The root supervisor exits on its own fiber, so one that has not
 * exited by then never will: the destroy must not wait its 5 s for it,
 * and must free it.  The cases are what came between xtc_app_start and
 * the destroy.
 */
enum {
	UD_RAN,      /* a run ended by xtc_app_stop: the control */
	UD_NORUN,    /* nothing */
	UD_STOPONLY, /* xtc_app_stop, and no run */
	UD_LOOPSTOP, /* a run on a loop stopped before its first step */
	UD_MIDSTOP,  /* a run whose loop a proc stopped under the supervisor */
	UD_MIDGROUP, /* the same, inside a group restart's cleanup wait */
	UD_MIDEXIT,  /* the same, inside the cleanup wait of its stop */
	UD_NORUN2,   /* nothing, on an app that owns an executor */
	UD_BADSTART, /* an xtc_app_start that failed */
	UD_CASES
};
static xtc_app_t *g_ud_app;
static _Atomic int g_ud_ran, g_ud_crashed;

static void
ud_kid(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	(void)atomic_fetch_add(&g_ud_ran, 1);
	for (;;)
		if (xtc_recv(&m, &s, -1) == XTC_OK)
			__os_free(m);
}

/* Masked forever, so a group restart's kill of it is deferred and the
 * supervisor stays in its cleanup wait. */
static void
ud_masked(void *arg)
{
	(void)xtc_mask_enter();
	ud_kid(arg);
}

/* Crashes once the masked sibling is up: a one_for_all restart. */
static void
ud_crasher(void *arg)
{
	(void)arg;
	while (atomic_load(&g_ud_ran) == 0)
		(void)xtc_proc_sleep(1 * MS);
	atomic_store(&g_ud_crashed, 1);
	(void)xtc_exit_self(7);
}

/* Ends the run once the child is up: stops the app, or (UD_MIDSTOP) the
 * loop under the supervisor, or (UD_MIDGROUP, UD_MIDEXIT) the loop once
 * the supervisor is waiting for the masked child. */
static void
ud_stopper(void *arg)
{
	int how = (int)(intptr_t)arg;
	_Atomic int *up = how == UD_MIDGROUP ? &g_ud_crashed : &g_ud_ran;
	while (atomic_load(up) == 0)
		(void)xtc_proc_sleep(1 * MS);
	if (how == UD_RAN || how == UD_MIDEXIT)
		(void)xtc_app_stop(g_ud_app);
	if (how == UD_MIDGROUP || how == UD_MIDEXIT)
		(void)xtc_proc_sleep(20 * MS);
	if (how != UD_RAN)
		(void)xtc_loop_stop(xtc_app_loop(g_ud_app));
}

/* One case; returns how long xtc_app_destroy took. */
static int64_t
ud_run(int how)
{
	xtc_app_opts_t ao = XTC_APP_OPTS_DEFAULT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_DEFAULT;
	xtc_child_spec_t kids[2] = { XTC_CHILD_SPEC_INIT, XTC_CHILD_SPEC_INIT };
	xtc_loop_t *loop;
	int64_t t0 = 0, t1 = 0;
	int masked = how == UD_MIDGROUP || how == UD_MIDEXIT;
	int ran = how == UD_RAN || how == UD_MIDSTOP || masked;
	int rc;

	atomic_store(&g_ud_ran, 0);
	atomic_store(&g_ud_crashed, 0);
	ao.no_tuning_check = 1;
	if (how == UD_NORUN2)
		ao.n_loops = 2;
	so.strategy = XTC_SUP_ONE_FOR_ALL;
	ao.sup = &so;
	kids[0].name = "kid";
	kids[0].fn = masked ? ud_masked : ud_kid;
	kids[0].policy = XTC_RESTART_PERMANENT;
	if (how == UD_BADSTART)
		so.strategy = (xtc_restart_strategy_t)99;
	kids[1].name = "crasher";
	kids[1].fn = ud_crasher;
	kids[1].policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_app_create(&ao, &g_ud_app), ==, XTC_OK);
	loop = xtc_app_loop(g_ud_app);
	rc = xtc_app_start(g_ud_app, kids, how == UD_MIDGROUP ? 2 : 1);
	munit_assert_int(rc, ==, how == UD_BADSTART ? XTC_E_NOSYS : XTC_OK);
	if (ran) {
		rc = xtc_proc_spawn(loop, ud_stopper, (void *)(intptr_t)how,
		    NULL, NULL);
		munit_assert_int(rc, ==, XTC_OK);
	}
	if (how == UD_STOPONLY)
		munit_assert_int(xtc_app_stop(g_ud_app), ==, XTC_OK);
	if (how == UD_LOOPSTOP)
		munit_assert_int(xtc_loop_stop(loop), ==, XTC_OK);
	if (ran || how == UD_LOOPSTOP)
		munit_assert_int(xtc_app_run(g_ud_app), ==, XTC_OK);
	(void)__os_clock_mono(&t0);
	xtc_app_destroy(g_ud_app);
	(void)__os_clock_mono(&t1);
	munit_assert_int(atomic_load(&g_ud_ran), ==, ran);
	munit_assert_int(atomic_load(&g_ud_crashed), ==, how == UD_MIDGROUP);
	return t1 - t0;
}

static MunitResult
test_app_destroy_unrun(const MunitParameter p[], void *d)
{
	size_t c0 = 0, c1 = 0;
	int64_t took;
	int how;
	(void)p;
	(void)d;

	/* Unaudited: the process-wide caches are made once. */
	(void)ud_run(UD_RAN);
	for (how = 0; how < UD_CASES; how++) {
		munit_assert_int(xtc_alloc_audit_enable(1), ==, XTC_OK);
		xtc_alloc_audit_stats(&c0, NULL);
		took = ud_run(how);
		xtc_alloc_audit_stats(&c1, NULL);
		(void)xtc_alloc_audit_enable(0);
		munit_logf(MUNIT_LOG_INFO,
		    "case %d: destroy took %lld ms, %zu allocation(s) left",
		    how, (long long)(took / MS), c1 - c0);
		munit_assert_int64(took, <, 1000 * MS);
		munit_assert_size(c1, ==, c0);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/app_basic", test_app_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/app_multiloop", test_app_multiloop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_drains", test_app_shutdown_drains, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_forces", test_app_shutdown_forces, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_masked_bounded", test_app_shutdown_masked_bounded, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_multiloop", test_app_shutdown_multiloop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_full_mailbox", test_app_shutdown_full_mailbox, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_inval", test_app_shutdown_inval, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/drain_on_sigterm", test_app_drain_on_sigterm, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/drain_child_sigterm", test_app_drain_child_sigterm, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/stop_waits_cleanup_multiloop", test_app_stop_waits_cleanup_multiloop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_equal_pid_other_loop", test_app_shutdown_equal_pid_other_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/giveup_returns", test_app_giveup_returns, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shutdown_caller_killed", test_app_shutdown_caller_killed, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_unrun", test_app_destroy_unrun, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10.5/app", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
