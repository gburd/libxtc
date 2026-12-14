/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m8/test_v3_outcomes.c -- the timed-wait and calling-context codes
 * that 3.0 changes (docs/upgrading-3.0.md).
 *
 * Every call here returns one code in 2.x and another in 3.0: a timed
 * wait that runs out returns XTC_E_AGAIN in 2.x and XTC_E_TIMEDOUT in
 * 3.0, and a call refused for its calling context returns XTC_E_INVAL
 * (most of them) in 2.x and XTC_E_STATE in 3.0.  The test asserts the
 * code of the build it is compiled against, so the same file is the 2.x
 * regression test now and the 3.0 acceptance test when the major
 * changes: the 3.0 branch makes the library's change and this file needs
 * none.  scripts/wait_census.py reads the "3.0:" markers below and fails
 * when a call the census says changes has no test here or in the other
 * files that carry the marker.
 */

#include <stdint.h>
#include <string.h>

#include "munit.h"
#include "io_pipe_compat.h"
#include "xtc.h"
#include "xtc_fs.h"
#include "xtc_future.h"
#include "xtc_lockmgr.h"
#include "xtc_loop.h"
#include "xtc_mctx.h"
#include "xtc_orc.h"
#include "xtc_pdict.h"
#include "xtc_pool.h"
#include "xtc_credit.h"
#include "xtc_proc.h"
#include "xtc_recovery.h"
#include "xtc_reg.h"
#include "xtc_svr.h"
#include "xtc_fsm.h"
#include "xtc_sync.h"
#include "xtc_thread.h"

/* The run-out code, and an off-context refusal's code, per major. */
#if XTC_VERSION_MAJOR >= 3
# define V3_RUNOUT XTC_E_TIMEDOUT
# define V3_OFFCTX(v2) ((void)(v2), XTC_E_STATE)
#else
# define V3_RUNOUT XTC_E_AGAIN
# define V3_OFFCTX(v2) (v2)
#endif

#define MS (1000LL * 1000)

/* ----- timed waits that run out, off a fiber ----------------------- */

/*
 * The primitives a plain thread may wait in: each times out with
 * nothing to wake it, and returns the run-out code.  A thread waiting
 * here is the FIBER tag's own fallback.
 */
static MunitResult
test_runout_thread(const MunitParameter p[], void *d)
{
	xtc_notify_t *n = NULL;
	xtc_sem_t *s = NULL;
	xtc_amutex_t *m = NULL;
	xtc_arwlock_t *a = NULL;
	xtc_thrd_rwlock_t *r = NULL;
	xtc_gate_t *g = NULL;
	xtc_promise_t *prom = NULL;
	xtc_future_t *fut = NULL;
	xtc_pool_t *pool = NULL;
	xtc_credit_t *cr = NULL;
	xtc_reg_t *reg = NULL;
	xtc_pid_t pid;
	intptr_t v = 0;
	void *res = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(&n), ==, XTC_OK);
	munit_assert_int(xtc_notify_wait(n, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_notify_wait */
	xtc_notify_destroy(n);

	munit_assert_int(xtc_sem_create(0, &s), ==, XTC_OK);
	munit_assert_int(xtc_sem_acquire(s, 1, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_sem_acquire */
	xtc_sem_destroy(s);

	munit_assert_int(xtc_amutex_create(&m), ==, XTC_OK);
	munit_assert_int(xtc_amutex_lock(m, -1), ==, XTC_OK);
	munit_assert_int(xtc_amutex_lock(m, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_amutex_lock */
	munit_assert_int(xtc_amutex_unlock(m), ==, XTC_OK);
	xtc_amutex_destroy(m);

	munit_assert_int(xtc_arwlock_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_arwlock_wrlock(a, -1), ==, XTC_OK);
	munit_assert_int(xtc_arwlock_rdlock(a, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_arwlock_rdlock */
	munit_assert_int(xtc_arwlock_wrlock(a, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_arwlock_wrlock */
	munit_assert_int(xtc_arwlock_unlock(a), ==, XTC_OK);
	xtc_arwlock_destroy(a);

	munit_assert_int(xtc_thrd_rwlock_create(&r), ==, XTC_OK);
	munit_assert_int(xtc_thrd_rwlock_wrlock(r, -1), ==, XTC_OK);
	munit_assert_int(xtc_thrd_rwlock_rdlock(r, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_thrd_rwlock_rdlock */
	munit_assert_int(xtc_thrd_rwlock_wrlock(r, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_thrd_rwlock_wrlock */
	munit_assert_int(xtc_thrd_rwlock_unlock(r), ==, XTC_OK);
	xtc_thrd_rwlock_destroy(r);

	munit_assert_int(xtc_gate_create(&g), ==, XTC_OK);
	munit_assert_int(xtc_gate_enter(g), ==, XTC_OK);
	munit_assert_int(xtc_gate_drain(g, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_gate_drain */
	munit_assert_int(xtc_gate_leave(g), ==, XTC_OK);
	xtc_gate_destroy(g);

	munit_assert_int(xtc_future_create(&prom, &fut), ==, XTC_OK);
	munit_assert_int(xtc_future_wait(fut, &v, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_future_wait */
	munit_assert_int(xtc_promise_set(prom, 1, XTC_OK), ==, XTC_OK);
	munit_assert_int(xtc_future_wait(fut, &v, -1), ==, XTC_OK);
	xtc_promise_destroy(prom);

	munit_assert_int(xtc_pool_create(1, &pool), ==, XTC_OK);
	munit_assert_int(xtc_pool_checkout(pool, 2 * MS, &res), ==,
	    V3_RUNOUT); /* 3.0: xtc_pool_checkout */
	xtc_pool_destroy(pool);

	munit_assert_int(xtc_credit_create(1, &cr), ==, XTC_OK);
	munit_assert_int(xtc_credit_acquire(cr, -1), ==, XTC_OK);
	munit_assert_int(xtc_credit_acquire(cr, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_credit_acquire */
	xtc_credit_release(cr);
	xtc_credit_destroy(cr);

	munit_assert_int(xtc_reg_create(&reg), ==, XTC_OK);
	munit_assert_int(xtc_reg_whereis_wait(reg, "none", XTC_PID_NONE,
	    2 * MS, &pid), ==, V3_RUNOUT); /* 3.0: xtc_reg_whereis_wait */
	munit_assert_int(xtc_reg_send_wait(reg, "none", "x", 1, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_reg_send_wait */
	xtc_reg_destroy(reg);
	return MUNIT_OK;
}

/* xtc_thrd_wait on a notify nobody signals. */
static MunitResult
test_runout_thrd_wait(const MunitParameter p[], void *d)
{
	xtc_notify_t *n = NULL;
	xtc_wait_item_t it;
	int ready = -1;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(&n), ==, XTC_OK);
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = n;
	munit_assert_int(xtc_thrd_wait(&it, 1, 2 * MS, &ready), ==,
	    V3_RUNOUT); /* 3.0: xtc_thrd_wait */
	xtc_notify_destroy(n);
	return MUNIT_OK;
}

/* A lock manager's timed acquire against a held exclusive lock. */
static MunitResult
test_runout_lock_get(const MunitParameter p[], void *d)
{
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	xtc_lockmgr_t *m = NULL;
	xtc_locker_t l1, l2;

	(void)p;
	(void)d;
	o.detect_mode = XTC_LOCK_DETECT_NONE;
	munit_assert_int(xtc_lockmgr_create(&o, &m), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l1), ==, XTC_OK);
	munit_assert_int(xtc_lockmgr_id(m, &l2), ==, XTC_OK);
	munit_assert_int(xtc_lock_get(m, l1, "o", 1, XTC_LOCK_X, 0), ==,
	    XTC_OK);
	munit_assert_int(xtc_lock_get(m, l2, "o", 1, XTC_LOCK_X, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_lock_get */
	(void)xtc_lock_release_all(m, l1);
	xtc_lockmgr_destroy(m);
	return MUNIT_OK;
}

/* A directory watch with nothing changing in it. */
static MunitResult
test_runout_fs_watch(const MunitParameter p[], void *d)
{
	char dir[] = "xtcv3XXXXXX";
	xtc_fs_watch_t *w = NULL;
	int fd = -1;

	(void)p;
	(void)d;
	munit_assert_int(xtc_fs_mkstemp(dir, &fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_close(fd), ==, XTC_OK);
	munit_assert_int(xtc_fs_unlink(dir), ==, XTC_OK);
	munit_assert_int(xtc_fs_mkdir(dir), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_open(dir, &w), ==, XTC_OK);
	munit_assert_int(xtc_fs_watch_wait(w, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_fs_watch_wait */
	xtc_fs_watch_close(w);
	munit_assert_int(xtc_fs_rmdir(dir), ==, XTC_OK);
	return MUNIT_OK;
}

/* ----- timed waits that run out, in a proc ------------------------- */

static xtc_svr_t *g_svr;
static xtc_fsm_t *g_fsm;
static xtc_reg_t *g_reg;
static int g_proc_ok;

/* A server that never replies: the caller's wait runs out. */
static int
svr_silent(void *state, const void *req, size_t req_size,
    xtc_svr_call_t *call)
{
	(void)state;
	(void)req;
	(void)req_size;
	(void)call;
	return XTC_SVR_NOREPLY;
}

/* A machine slower than its caller's wait: it answers a call after
 * 20 ms (the library replies for it when the callback returns). */
static xtc_fsm_result_t
fsm_silent(void *state, int cur, const void *msg, size_t len,
    xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r;

	(void)state;
	(void)cur;
	(void)msg;
	(void)len;
	if (call != NULL)
		(void)xtc_proc_sleep(20 * MS);
	memset(&r, 0, sizeof r);
	r.action = XTC_FSM_KEEP;
	return r;
}

/* A proc that sleeps longer than its launcher waits. */
static intptr_t
launch_slow(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(500 * MS);
	return 0;
}

static int
match_none(const void *data, size_t size, void *user)
{
	(void)data;
	(void)size;
	(void)user;
	return 0;
}

static int
match_ex_none(const xtc_msg_info_t *msg, void *user)
{
	(void)msg;
	(void)user;
	return 0;
}

/*
 * The mailbox, call, join and launch waits, each from a proc with
 * nothing coming: every one runs out.
 */
static void
proc_runouts(void *arg)
{
	xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
	xtc_msg_t msgs[1];
	uint64_t mark = 0;
	uint32_t rev = 0;
	void *out = NULL;
	size_t n = 0;
	int got = 0, rfd = -1, wfd = -1;
	intptr_t res = 0;

	(void)arg;
	munit_assert_int(xtc_recv(&out, &n, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_recv */
	munit_assert_int(xtc_recv_match(match_none, NULL, &out, &n, 2 * MS),
	    ==, V3_RUNOUT); /* 3.0: xtc_recv_match */
	munit_assert_int(xtc_recv_mark(&mark), ==, XTC_OK);
	munit_assert_int(xtc_recv_match_since(mark, match_none, NULL, &out, &n,
	    2 * MS), ==, V3_RUNOUT); /* 3.0: xtc_recv_match_since */
	munit_assert_int(xtc_recv_match_ex(0, match_ex_none, NULL, &out, &n,
	    &mi, 2 * MS), ==, V3_RUNOUT); /* 3.0: xtc_recv_match_ex */
	munit_assert_int(xtc_recv_correlate("c", 1, 1, msgs, &got, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_recv_correlate */
	munit_assert_int(xtc_test_make_pipe(&rfd, &wfd), ==, 0);
	munit_assert_int(xtc_proc_wait_fd(rfd, XTC_IO_READABLE, 2 * MS,
	    &rev), ==, V3_RUNOUT); /* 3.0: xtc_proc_wait_fd */
	xtc_test_close_pipe(rfd, wfd);

	munit_assert_int(xtc_svr_call(xtc_svr_pid(g_svr), "q", 1, &out, &n,
	    2 * MS), ==, V3_RUNOUT); /* 3.0: xtc_svr_call */
	munit_assert_int(xtc_svr_call_abortable(xtc_svr_pid(g_svr), "q", 1,
	    &out, &n, 2 * MS, NULL), ==,
	    V3_RUNOUT); /* 3.0: xtc_svr_call_abortable */
	munit_assert_int(xtc_reg_put(g_reg, "svc", xtc_svr_pid(g_svr), NULL, 0),
	    ==, XTC_OK);
	munit_assert_int(xtc_svr_call_name(g_reg, "svc", "q", 1, &out, &n,
	    2 * MS), ==, V3_RUNOUT); /* 3.0: xtc_svr_call_name */
	munit_assert_int(xtc_svr_join(g_svr, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_svr_join */
	munit_assert_int(xtc_fsm_call(xtc_fsm_pid(g_fsm), "q", 1, &out, &n,
	    2 * MS), ==, V3_RUNOUT); /* 3.0: xtc_fsm_call */
	munit_assert_int(xtc_fsm_join(g_fsm, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_fsm_join */
	munit_assert_int(xtc_launch(NULL, launch_slow, NULL, 2 * MS, NULL,
	    &res), ==, V3_RUNOUT); /* 3.0: xtc_launch */
	munit_assert_int(xtc_svr_stop(g_svr), ==, XTC_OK);
	munit_assert_int(xtc_fsm_stop(g_fsm), ==, XTC_OK);
	g_proc_ok++;
}

/* Fill a mailbox, then wait for room that never comes. */
static void
proc_holds(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(200 * MS);
}

static void
proc_send_wait(void *arg)
{
	xtc_pid_t *target = arg;
	int rc;

	do
		rc = xtc_send(*target, "m", 1);
	while (rc == XTC_OK);
	munit_assert_int(rc, ==, XTC_E_AGAIN);   /* full: not a run-out */
	munit_assert_int(xtc_send_wait(*target, "m", 1, 2 * MS), ==,
	    V3_RUNOUT); /* 3.0: xtc_send_wait */
	g_proc_ok++;
}

static MunitResult
test_runout_proc(const MunitParameter p[], void *d)
{
	xtc_svr_callbacks_t scb = XTC_SVR_CALLBACKS_INIT;
	xtc_fsm_callbacks_t fcb = XTC_FSM_CALLBACKS_INIT;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	xtc_loop_t *loop = NULL;
	xtc_pid_t holder;

	(void)p;
	(void)d;
	scb.handle_call = svr_silent;
	fcb.event = fsm_silent;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&g_reg), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &scb, NULL, NULL, &g_svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &fcb, NULL, 0, NULL, &g_fsm), ==,
	    XTC_OK);
	g_proc_ok = 0;
	munit_assert_int(xtc_proc_spawn(loop, proc_runouts, NULL, NULL, NULL),
	    ==, XTC_OK);
	po.mailbox_cap = 4;
	munit_assert_int(xtc_proc_spawn(loop, proc_holds, NULL, &po, &holder),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, proc_send_wait, &holder, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_proc_ok, ==, 2);
	munit_assert_int(xtc_svr_join(g_svr, -1), ==, XTC_OK);
	munit_assert_int(xtc_fsm_join(g_fsm, -1), ==, XTC_OK);
	xtc_reg_destroy(g_reg);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ----- a negative timeout waits ------------------------------------ */

static xtc_arena_group_t *g_group;
static int g_discard_rc = 1, g_discard_gone = -1;

/* A member that ignores its kill for 30 ms (a mask), then goes. */
static int
member_body(void *ud)
{
	(void)ud;
	(void)xtc_proc_sleep(30 * MS);
	return XTC_OK;
}

static void
member(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_arena_group_add(g_group), ==, XTC_OK);
	(void)xtc_uncancelable(member_body, NULL);
	(void)xtc_proc_sleep(1000 * MS);
}

static void
discarder(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(5 * MS);
	g_discard_rc = xtc_arena_group_discard(g_group, 9, XTC_FOREVER,
	    &g_discard_gone); /* 3.0: xtc_arena_group_discard */
}

/*
 * xtc_arena_group_discard with XTC_FOREVER: 2.x checks each member
 * once, so a member still masked is "not gone" at once; 3.0 waits until
 * it goes.  xtc_exit_pid_deadline, the other call with that contract,
 * is removed in 3.0.
 */
static MunitResult
test_negative_waits(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_arena_group_create("v3", &g_group), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, member, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, discarder, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_discard_rc, ==, XTC_OK);
#if XTC_VERSION_MAJOR >= 3
	munit_assert_int(g_discard_gone, ==, 1);
#else
	munit_assert_int(g_discard_gone, ==, 0);
#endif
	xtc_arena_group_destroy(g_group);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ----- off-context refusals --------------------------------------- */

static void
on_exit_noop(void *arg)
{
	(void)arg;
}

static void
spawn_noop(void *arg)
{
	(void)arg;
}

static void
release_noop(void *mgr, uint64_t locker)
{
	(void)mgr;
	(void)locker;
}

/*
 * Every PROC call refused on a plain thread, with the code each returns
 * in 2.x; 3.0 returns XTC_E_STATE for every one.
 */
static MunitResult
test_offctx_thread(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_arena_group_t *g = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_msg_t msgs[1];
	xtc_pid_t pid;
	uint64_t ref = 0;
	uint32_t rev = 0;
	int got = 0;
	void *v = NULL, *out = NULL;
	size_t n = 0;
	intptr_t res = 0;

	(void)p;
	(void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_sleep(MS), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_sleep */
	munit_assert_int(xtc_recv(&out, &n, 0), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_recv */
	munit_assert_int(xtc_recv_match(match_none, NULL, &out, &n, 0), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_recv_match */
	munit_assert_int(xtc_recv_correlate("c", 1, 1, msgs, &got, 0), ==,
	    V3_OFFCTX(XTC_E_AGAIN)); /* 3.0: xtc_recv_correlate */
	munit_assert_int(xtc_proc_wait_fd(0, XTC_IO_READABLE, 0, &rev), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_wait_fd */
	munit_assert_int(xtc_proc_set_userdata(NULL), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_set_userdata */
	munit_assert_int(xtc_proc_set_label("x"), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_set_label */
	munit_assert_int(xtc_proc_set_class(NULL), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_set_class */
	munit_assert_int(xtc_proc_trap_exit(1), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_trap_exit */
	munit_assert_int(xtc_link(xtc_self()), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_link */
	munit_assert_int(xtc_unlink(xtc_self()), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_unlink */
	munit_assert_int(xtc_monitor(xtc_self(), &ref), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_monitor */
	munit_assert_int(xtc_exit_self(1), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_exit_self */
	munit_assert_int(xtc_proc_at_exit(on_exit_noop, NULL), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_at_exit */
	munit_assert_int(xtc_proc_recovery_track(on_exit_noop, NULL), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_track */
	munit_assert_int(xtc_proc_recovery_untrack(on_exit_noop, NULL), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_untrack */
	munit_assert_int(xtc_proc_recovery_track_fd(0), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_track_fd */
	munit_assert_int(xtc_proc_recovery_untrack_fd(0), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_untrack_fd */
	munit_assert_int(xtc_proc_recovery_track_mctx((xtc_mctx_t *)&ref), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_track_mctx */
	munit_assert_int(xtc_proc_recovery_track_locks(&ref, 1, release_noop),
	    ==, V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_recovery_track_locks */
	munit_assert_int(xtc_mask_enter(), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_mask_enter */
	munit_assert_int(xtc_mask_leave(), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_mask_leave */
	munit_assert_int(xtc_pdict_put("k", &v), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_pdict_put */
	munit_assert_int(xtc_pdict_put_with_dtor("k", &v, on_exit_noop), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_pdict_put_with_dtor */
	munit_assert_int(xtc_pdict_get("k", &v), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_pdict_get */
	munit_assert_int(xtc_pdict_erase("k"), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_pdict_erase */
	munit_assert_int(xtc_pdict_clear(), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_pdict_clear */
	munit_assert_int(xtc_proc_spawn_link(loop, spawn_noop, NULL, NULL,
	    &pid), ==, V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_spawn_link */
	munit_assert_int(xtc_proc_spawn_monitor(loop, spawn_noop, NULL, NULL,
	    &pid, &ref), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_proc_spawn_monitor */
	munit_assert_int(xtc_fsm_call(xtc_self(), "q", 1, &out, &n, 0), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_fsm_call */
	munit_assert_int(xtc_launch(loop, launch_slow, NULL, 0, NULL, &res),
	    ==, V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_launch */
	munit_assert_int(xtc_arena_group_create("v3", &g), ==, XTC_OK);
	munit_assert_int(xtc_arena_group_add(g), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_arena_group_add */
	xtc_arena_group_destroy(g);
	spec.fn = spawn_noop;
	munit_assert_int(xtc_sup_start(loop, NULL, NULL, 0, &sup), ==, XTC_OK);
	munit_assert_int(xtc_sup_add_child(sup, &spec, &pid), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_sup_add_child */
	munit_assert_int(xtc_sup_stop(sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, -1), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* The FIBER calls refused off a fiber, and the THREAD call refused on
 * one, with their 2.x codes. */
static int g_fib_rc = 1;

static int
blk_fn(void *arg)
{
	(void)arg;
	return 0;
}

static intptr_t
coro_blocking_off_loop(void *arg)
{
	int r = 0;

	(void)arg;
	g_fib_rc = xtc_blocking_run_off_loop(blk_fn, NULL, &r);
	return 0;
}

static MunitResult
test_offctx_fiber(const MunitParameter p[], void *d)
{
	xtc_promise_t *prom = NULL;
	xtc_future_t *fut = NULL;
	xtc_loop_t *loop = NULL;
	intptr_t v = 0;

	(void)p;
	(void)d;
	munit_assert_int(xtc_future_create(&prom, &fut), ==, XTC_OK);
	munit_assert_int(xtc_future_await(fut, &v), ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_future_await */
	munit_assert_int(xtc_promise_set(prom, 1, XTC_OK), ==, XTC_OK);
	munit_assert_int(xtc_future_wait(fut, &v, -1), ==, XTC_OK);
	xtc_promise_destroy(prom);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, coro_blocking_off_loop, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_fib_rc, ==,
	    V3_OFFCTX(XTC_E_INVAL)); /* 3.0: xtc_blocking_run_off_loop */
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/runout_thread", test_runout_thread, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/runout_thrd_wait", test_runout_thrd_wait, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/runout_lock_get", test_runout_lock_get, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/runout_fs_watch", test_runout_fs_watch, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/runout_proc", test_runout_proc, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/negative_waits", test_negative_waits, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offctx_thread", test_offctx_thread, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offctx_fiber", test_offctx_fiber, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = { "/m8/v3_outcomes", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
