/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_fsm.c -- xtc_fsm (gen_statem) behaviour.
 */

#include <stdint.h>
#include <string.h>
#include <time.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_fsm.h"
#include "os_alloc.h" /* __os_alloc_set_hook: track one block */
#include "xtc_alloc_audit.h"
#include "xtc_runtime.h"

/* States for a tiny door: CLOSED -> OPEN -> CLOSED. */
enum { S_CLOSED = 0, S_OPEN = 1, S_LOCKED = 2 };

struct door {
	int enters;         /* enter() call count */
	int last_new;       /* last new_state seen by enter() */
	int opens;          /* times we transitioned into OPEN */
	int timeouts;       /* state-timeout events seen */
	int postpone_seen;  /* order marker for postponed replay */
	int replay_order[8];
	int replay_n;
};

/* Event payloads are a single int "command". */
enum { EV_OPEN = 100, EV_CLOSE = 101, EV_LOCK = 102, EV_PING = 103 };

static int
door_enter(void *st, int old_state, int new_state)
{
	struct door *d = st;
	(void)old_state;
	d->enters++;
	d->last_new = new_state;
	if (new_state == S_OPEN) d->opens++;
	return XTC_OK;
}

static xtc_fsm_result_t
door_event(void *st, int state, const void *msg, size_t len,
           xtc_fsm_call_t *call)
{
	struct door *d = st;
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	int cmd = -1;

	if (XTC_FSM_IS_STATE_TIMEOUT(msg, len)) {
		d->timeouts++;
		/* On timeout in OPEN, auto-close. */
		if (state == S_OPEN) { r.action = XTC_FSM_NEXT; r.next_state = S_CLOSED; }
		return r;
	}
	if (len >= (int)sizeof(int)) memcpy(&cmd, msg, sizeof(int));

	/* A sync call: reply with the current state, keep state. */
	if (call != NULL) {
		int reply = state;
		(void)xtc_fsm_reply(call, &reply, sizeof reply);
		return r;
	}

	switch (state) {
	case S_CLOSED:
		if (cmd == EV_OPEN) { r.action = XTC_FSM_NEXT; r.next_state = S_OPEN; }
		else if (cmd == EV_LOCK) { r.action = XTC_FSM_NEXT; r.next_state = S_LOCKED; }
		return r;
	case S_OPEN:
		if (cmd == EV_CLOSE) { r.action = XTC_FSM_NEXT; r.next_state = S_CLOSED; }
		/* record replay order for postponed-event test */
		if (cmd >= 200) {
			if (d->replay_n < 8) d->replay_order[d->replay_n++] = cmd;
		}
		return r;
	case S_LOCKED:
		/* In LOCKED, an OPEN is postponed until we CLOSE-unlock. */
		if (cmd == EV_OPEN) { r.action = XTC_FSM_POSTPONE; return r; }
		if (cmd == EV_CLOSE) { r.action = XTC_FSM_NEXT; r.next_state = S_CLOSED; }
		return r;
	}
	return r;
}

static void
door_terminate(void *st, int reason)
{
	(void)st; (void)reason;
}

static const xtc_fsm_callbacks_t DOOR_CB = {
	.size = sizeof(xtc_fsm_callbacks_t),
	.enter = door_enter,
	.event = door_event,
	.terminate = door_terminate
};

/* ---- driver proc: runs the scenario, then stops the fsm ---- */

struct scenario {
	xtc_pid_t fsm_pid;
	struct door *d;
	xtc_fsm_t *fsm;
	int done;
	int call_reply_state;
};

static void
driver(void *arg)
{
	struct scenario *sc = arg;
	int cmd;

	/* CLOSED -> OPEN (transition + enter fires) */
	cmd = EV_OPEN;  (void)xtc_fsm_send(sc->fsm_pid, &cmd, sizeof cmd);
	/* sync call: current state should be OPEN */
	{
		void *rep = NULL; size_t rn = 0;
		if (xtc_fsm_call(sc->fsm_pid, "?", 1, &rep, &rn,
		    1000LL * 1000 * 1000) == XTC_OK && rn == sizeof(int))
			memcpy(&sc->call_reply_state, rep, sizeof(int));
		if (rep) xtc_free(rep);
	}
	cmd = EV_CLOSE; (void)xtc_fsm_send(sc->fsm_pid, &cmd, sizeof cmd);

	/* Postpone test: LOCK, then OPEN (postponed in LOCKED), then a
	 * couple of tagged events (>=200) that only OPEN handles, then
	 * CLOSE (unlock -> replays the postponed OPEN first). */
	cmd = EV_LOCK;  (void)xtc_fsm_send(sc->fsm_pid, &cmd, sizeof cmd);
	cmd = EV_OPEN;  (void)xtc_fsm_send(sc->fsm_pid, &cmd, sizeof cmd);
	cmd = EV_CLOSE; (void)xtc_fsm_send(sc->fsm_pid, &cmd, sizeof cmd);

	/* let the machine settle */
	xtc_proc_sleep(50LL * 1000 * 1000);
	sc->done = 1;
	(void)xtc_fsm_stop(sc->fsm);
}

static MunitResult
test_fsm_basic(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	struct door d;
	struct scenario sc;
	(void)p; (void)data;

	memset(&d, 0, sizeof d);
	memset(&sc, 0, sizeof sc);
	sc.d = &d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &DOOR_CB, &d, S_CLOSED, NULL,
	    &sc.fsm), ==, XTC_OK);
	sc.fsm_pid = xtc_fsm_pid(sc.fsm);
	munit_assert_int(xtc_proc_spawn(loop, driver, &sc, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(sc.done, ==, 1);
	/* enter fired: initial CLOSED + OPEN + CLOSED + LOCKED + CLOSED
	 * (+ the postponed OPEN replays into OPEN). */
	munit_assert_int(d.enters, >=, 4);
	munit_assert_int(sc.call_reply_state, ==, S_OPEN);
	munit_assert_int(d.opens, >=, 2);   /* opened directly, and via replay */

	(void)xtc_fsm_join(sc.fsm, 0);   /* reclaim the handle (proc already gone) */
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* State-timeout test: a machine that arms a timeout and expects the
 * synthetic timeout event. */
enum { T_WAIT = 0, T_DONE = 1 };

struct timer_fsm { int timeouts; int reached_done; };

static xtc_fsm_result_t
timer_event(void *st, int state, const void *msg, size_t len,
            xtc_fsm_call_t *call)
{
	struct timer_fsm *t = st;
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	(void)call;
	if (state == T_WAIT) {
		if (XTC_FSM_IS_STATE_TIMEOUT(msg, len)) {
			t->timeouts++;
			r.action = XTC_FSM_NEXT; r.next_state = T_DONE;
			return r;
		}
	}
	return r;
}

static int
timer_enter(void *st, int old_state, int new_state)
{
	struct timer_fsm *t = st;
	(void)old_state;
	if (new_state == T_DONE) t->reached_done = 1;
	return XTC_OK;
}

static const xtc_fsm_callbacks_t TIMER_CB = {
	.size = sizeof(xtc_fsm_callbacks_t),
	.enter = timer_enter,
	.event = timer_event
};

struct timer_scn { xtc_fsm_t *fsm; xtc_pid_t pid; };

static void
timer_driver(void *arg)
{
	struct timer_scn *s = arg;
	/* arm the state timeout by sending one event that returns KEEP with
	 * a timeout -- but our timer_event only arms on initial state via a
	 * result; simplest: send a dummy to trigger a KEEP + timeout. */
	/* Instead we rely on the fsm arming the timeout from the initial
	 * KEEP: send nothing; the machine's first event must set it.  So
	 * send one no-op that returns KEEP+timeout. */
	int dummy = 0;
	(void)dummy;
	/* Actually arm via a first event that requests a timeout. */
	xtc_proc_sleep(120LL * 1000 * 1000);   /* let the timeout fire */
	(void)xtc_fsm_stop(s->fsm);
}

static xtc_fsm_result_t
timer_event_arm(void *st, int state, const void *msg, size_t len,
                xtc_fsm_call_t *call)
{
	struct timer_fsm *t = st;
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	(void)call;
	if (XTC_FSM_IS_STATE_TIMEOUT(msg, len)) {
		if (state == T_WAIT) {
			t->timeouts++;
			r.action = XTC_FSM_NEXT; r.next_state = T_DONE;
		}
		return r;
	}
	/* a real event: keep, arm a 30ms state timeout */
	r.action = XTC_FSM_KEEP; r.state_timeout_ns = 30LL * 1000 * 1000;
	return r;
}

static int
timer_enter_arm(void *st, int old_state, int new_state)
{
	struct timer_fsm *t = st;
	(void)old_state;
	if (new_state == T_DONE) t->reached_done = 1;
	return XTC_OK;
}

static const xtc_fsm_callbacks_t TIMER_CB2 = {
	.size = sizeof(xtc_fsm_callbacks_t),
	.enter = timer_enter_arm,
	.event = timer_event_arm
};

static void
timer_driver2(void *arg)
{
	struct timer_scn *s = arg;
	int ev = 1;
	(void)xtc_fsm_send(s->pid, &ev, sizeof ev);  /* arms the 30ms timeout */
	xtc_proc_sleep(120LL * 1000 * 1000);          /* let it fire + transition */
	(void)xtc_fsm_stop(s->fsm);
}

static MunitResult
test_fsm_state_timeout(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	struct timer_fsm t;
	struct timer_scn s;
	(void)p; (void)data; (void)TIMER_CB; (void)timer_event;
	(void)timer_enter; (void)timer_driver;

	memset(&t, 0, sizeof t);
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &TIMER_CB2, &t, T_WAIT, NULL,
	    &s.fsm), ==, XTC_OK);
	s.pid = xtc_fsm_pid(s.fsm);
	munit_assert_int(xtc_proc_spawn(loop, timer_driver2, &s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(t.timeouts, >=, 1);      /* the state timeout fired */
	munit_assert_int(t.reached_done, ==, 1);  /* and drove the transition */

	(void)xtc_fsm_join(s.fsm, 0);   /* reclaim the handle */
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

#include <pthread.h>

/* Through 2.1 PIDs were executor-relative: every standalone loop encoded
 * loop_id 0, so a proc on an UNRELATED standalone loop could carry a pid
 * equal to ours.  Since 2.2 the loop ids differ, but the bystander still
 * holds our (local_id, gen) -- the part a 2.1 pid could not tell apart.
 * feq_by is that bystander: it counts messages it receives and records
 * whether it exited normally (a kill aimed at the wrong proc stops it). */
static int g_feq_stop, g_feq_by_msgs, g_feq_by_normal;
static void
feq_by(void *arg)
{
	void *m;
	size_t s;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_feq_stop, xtc_mo_seq_cst)) {
		m = NULL;
		if (xtc_recv(&m, &s, 1000000) == XTC_OK) {
			xtc_atomic_fetch_add_i32(&g_feq_by_msgs, 1,
			    xtc_mo_seq_cst);
			xtc_free(m);
		}
	}
	xtc_atomic_fetch_add_i32(&g_feq_by_normal, 1, xtc_mo_seq_cst);
}
static void *
feq_loop_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}
/* Spawn n bystanders on a fresh loop b (registered FIRST, so an off-loop
 * pid-only lookup also prefers it) and run it on its own thread. */
static void
feq_by_start(xtc_loop_t **b, xtc_pid_t *by, int n, pthread_t *th)
{
	int i;
	xtc_atomic_store_i32(&g_feq_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_feq_by_msgs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_feq_by_normal, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(b), ==, XTC_OK);
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_proc_spawn(*b, feq_by, NULL, NULL, &by[i]),
		    ==, XTC_OK);
	munit_assert_int(pthread_create(th, NULL, feq_loop_thread, *b), ==, 0);
}
/* A bystander in p's slot (local_id, gen) on another loop. */
static int
feq_has_equal(const xtc_pid_t *by, int n, xtc_pid_t p)
{
	int i;
	for (i = 0; i < n; i++)
		if (by[i].local_id == p.local_id && by[i].gen == p.gen &&
		    by[i].loop_id != p.loop_id)
			return 1;
	return 0;
}

static xtc_fsm_result_t
feq_event(void *st, int state, const void *msg, size_t len,
          xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	(void)st; (void)state; (void)msg; (void)len; (void)call;
	return r;
}
/* xtc_fsm_join polled a pid-only global lookup: the machine on loop A had
 * exited, but the bystander with its pid on loop B kept join at E_AGAIN.
 * xtc_fsm_stop's off-loop kick also went to that bystander. */
static MunitResult
test_fsm_join_equal_pid_other_loop(const MunitParameter p[], void *d)
{
	xtc_loop_t *la = NULL, *lb = NULL;
	xtc_fsm_callbacks_t cb;
	xtc_fsm_t *fsm = NULL;
	xtc_pid_t by[4];
	pthread_t th;
	int rc;
	(void)p; (void)d;

	feq_by_start(&lb, by, 4, &th);
	memset(&cb, 0, sizeof cb);
	cb.size = sizeof cb;
	cb.event = feq_event;
	munit_assert_int(xtc_loop_create(&la), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(la, &cb, NULL, 0, NULL, &fsm), ==, XTC_OK);
	munit_assert_true(feq_has_equal(by, 4, xtc_fsm_pid(fsm)));   /* premise */
	munit_assert_int(xtc_fsm_stop(fsm), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(la), ==, XTC_OK);   /* machine exits */
	rc = xtc_fsm_join(fsm, 0);
	xtc_atomic_store_i32(&g_feq_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_feq_by_msgs, xtc_mo_seq_cst),
	    ==, 0); /* no stray kick */
	xtc_loop_destroy(la);
	xtc_loop_destroy(lb);
	return MUNIT_OK;
}

/* xtc_fsm_join off a proc: a plain thread joins a machine another
 * thread's loop runs.  A 50 ms timed join must take about 50 ms, and a
 * join that waits 200 ms for a stop must sleep, not spin.  Through 2.7
 * the 1 ms step was xtc_proc_sleep, which refuses a plain thread: the
 * join spun, and a timeout counted 1 ms per failed call and returned at
 * once. */
static xtc_fsm_t *g_jo_fsm;

static void *
jo_loop_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}

static void *
jo_stopper(void *arg)
{
	(void)arg;
	(void)xtc_thrd_sleep_ns(200LL * 1000 * 1000);
	(void)xtc_fsm_stop(g_jo_fsm);
	return NULL;
}

/* The calling thread's CPU time in seconds; 0 where there is no
 * per-thread CPU clock (Windows here), which makes the check vacuous. */
static double
jo_thread_cpu(void)
{
#if defined(CLOCK_THREAD_CPUTIME_ID)
	struct timespec ts;
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
		return 0;
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#else
	return 0;
#endif
}

static MunitResult
test_fsm_join_off_proc(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_fsm_callbacks_t cb;
	pthread_t lt, st;
	int64_t t0;
	double c0;
	(void)p; (void)d;

	memset(&cb, 0, sizeof cb);
	cb.size = sizeof cb;
	cb.event = feq_event;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &cb, NULL, 0, NULL, &g_jo_fsm), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&lt, NULL, jo_loop_thread, loop), ==, 0);
	t0 = xtc_clock_mono();
	munit_assert_int(xtc_fsm_join(g_jo_fsm, 50LL * 1000 * 1000), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int64(xtc_clock_mono() - t0, >=, 40LL * 1000 * 1000);
	munit_assert_int(pthread_create(&st, NULL, jo_stopper, NULL), ==, 0);
	c0 = jo_thread_cpu();
	munit_assert_int(xtc_fsm_join(g_jo_fsm, -1), ==, XTC_OK);
	munit_assert_double(jo_thread_cpu() - c0, <, 0.1);
	munit_assert_int(pthread_join(st, NULL), ==, 0);
	munit_assert_int(pthread_join(lt, NULL), ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A3: a proc with a monitor DOWN already queued makes an xtc_fsm_call.
 * 2.1.1 waited for the reply with a plain xtc_recv and freed every
 * message that was not it: the call returned XTC_OK and the DOWN was
 * gone.
 */
struct call_keep {
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	int call_rc;
	int down_kept;
};

static void
ck_quick(void *a)
{
	(void)a;
	(void)xtc_exit_self(3);
}

static void
ck_caller(void *arg)
{
	struct call_keep *ck = arg;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	xtc_pid_t x;
	uint64_t ref;
	void *rep = NULL, *m = NULL;
	size_t rn = 0, sz;
	(void)xtc_proc_spawn_monitor(ck->loop, ck_quick, NULL, NULL, &x, &ref);
	(void)xtc_proc_sleep(20LL * 1000 * 1000); /* the DOWN is queued */
	ck->call_rc = xtc_fsm_call(xtc_fsm_pid(ck->fsm), "?", 1, &rep, &rn,
	    1000LL * 1000 * 1000);
	if (rep != NULL)
		xtc_free(rep);
	if (xtc_recv(&m, &sz, 50LL * 1000 * 1000) == XTC_OK &&
	    xtc_down_info(m, sz, &di) == XTC_OK && di.ref == ref)
		ck->down_kept = 1;
	if (m != NULL)
		xtc_free(m);
	(void)xtc_fsm_stop(ck->fsm);
}

static MunitResult
test_fsm_call_keeps_mail(const MunitParameter p[], void *data)
{
	struct door d;
	struct call_keep ck;
	(void)p;
	(void)data;
	memset(&d, 0, sizeof d);
	memset(&ck, 0, sizeof ck);
	ck.call_rc = -999;
	munit_assert_int(xtc_loop_create(&ck.loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(ck.loop, &DOOR_CB, &d, S_CLOSED, NULL,
	                     &ck.fsm),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(ck.loop, ck_caller, &ck, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(ck.loop), ==, XTC_OK);
	munit_assert_int(ck.call_rc, ==, XTC_OK);
	munit_assert_int(ck.down_kept, ==, 1);
	(void)xtc_fsm_join(ck.fsm, 0);
	xtc_loop_destroy(ck.loop);
	return MUNIT_OK;
}

/* xtc_fsm_start returns before the initial enter() runs, so a failed
 * enter() is reported by the machine's DOWN: kind EXIT with its code. */
static int
nomem_enter(void *st, int old_state, int new_state)
{
	(void)st;
	(void)old_state;
	(void)new_state;
	return XTC_E_NOMEM;
}

struct enter_fail {
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	int start_rc;
	int got;
	xtc_down_info_t di;
};

static void
enter_fail_watcher(void *arg)
{
	struct enter_fail *f = arg;
	xtc_fsm_callbacks_t cb = DOOR_CB;
	uint64_t ref;
	void *m = NULL;
	size_t sz;
	cb.enter = nomem_enter;
	/* The machine cannot run before this fiber yields: the monitor is
	 * in place before enter() does. */
	f->start_rc =
	    xtc_fsm_start(f->loop, &cb, NULL, S_CLOSED, NULL, &f->fsm);
	if (f->start_rc != XTC_OK ||
	    xtc_monitor(xtc_fsm_pid(f->fsm), &ref) != XTC_OK)
		return;
	if (xtc_recv(&m, &sz, 2LL * 1000 * 1000 * 1000) != XTC_OK)
		return;
	f->di.size = sizeof f->di;
	if (xtc_down_info(m, sz, &f->di) == XTC_OK)
		f->got = 1;
	xtc_free(m);
}

static MunitResult
test_fsm_enter_fail_exits(const MunitParameter p[], void *data)
{
	struct enter_fail f;
	(void)p;
	(void)data;
	memset(&f, 0, sizeof f);
	munit_assert_int(xtc_loop_create(&f.loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(f.loop, enter_fail_watcher, &f, NULL,
	                     NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(f.loop), ==, XTC_OK);
	munit_assert_int(f.start_rc, ==, XTC_OK);
	munit_assert_int(f.got, ==, 1);
	munit_assert_int(f.di.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(f.di.exit_code, ==, XTC_E_NOMEM);
	munit_assert_int(xtc_fsm_join(f.fsm, 0), ==, XTC_OK);
	xtc_loop_destroy(f.loop);
	return MUNIT_OK;
}

/*
 * A machine that is killed (xtc_exit_pid) frees its run state and its
 * postponed events.  Before 2.2 both were freed inline after the event
 * loop, which the kill unwinds past (LSan: 102 blocks for 51 killed
 * machines).  The allocator hook tracks every block whose size is near
 * the postponed event's distinctive size: one must not outlive the join.
 */
#define KF_LEN 3001 /* distinctive event size */

static struct __os_alloc_hook g_kf_saved;
static void *g_kf_live[8];

static int
kf_mine(size_t sz)
{
	return sz >= KF_LEN && sz < KF_LEN + 64;
}

static void *
kf_malloc(size_t sz)
{
	void *p = g_kf_saved.malloc(sz);
	int i;
	if (p != NULL && kf_mine(sz))
		for (i = 0; i < 8; i++)
			if (g_kf_live[i] == NULL) {
				g_kf_live[i] = p;
				break;
			}
	return p;
}

static void
kf_free(void *p)
{
	int i;
	for (i = 0; p != NULL && i < 8; i++)
		if (g_kf_live[i] == p)
			g_kf_live[i] = NULL;
	g_kf_saved.free(p);
}

static xtc_fsm_result_t
kf_event(void *st, int state, const void *msg, size_t len, xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_POSTPONE, 0, 0 };
	(void)st;
	(void)state;
	(void)msg;
	(void)len;
	(void)call;
	return r;
}

static xtc_pid_t g_kf_pid;

static void
kf_killer(void *arg)
{
	static char ev[KF_LEN];
	(void)arg;
	(void)xtc_fsm_send(g_kf_pid, ev, sizeof ev);
	(void)xtc_proc_sleep(2LL * 1000 * 1000);
	(void)xtc_exit_pid(g_kf_pid, 1);
}

static MunitResult
test_fsm_killed_frees(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	xtc_fsm_callbacks_t cb = XTC_FSM_CALLBACKS_INIT;
	struct __os_alloc_hook my;
	int i, live = 0;
	(void)p;
	(void)data;
	cb.event = kf_event;
	memset(g_kf_live, 0, sizeof g_kf_live);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(__os_alloc_get_hook(&g_kf_saved), ==, XTC_OK);
	my = g_kf_saved;
	my.malloc = kf_malloc;
	my.free = kf_free;
	munit_assert_int(__os_alloc_set_hook(&my), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &cb, NULL, 0, NULL, &fsm), ==,
	    XTC_OK);
	g_kf_pid = xtc_fsm_pid(fsm);
	munit_assert_int(xtc_proc_spawn(loop, kf_killer, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_join(fsm, 0), ==, XTC_OK);
	munit_assert_int(__os_alloc_set_hook(&g_kf_saved), ==, XTC_OK);
	for (i = 0; i < 8; i++)
		if (g_kf_live[i] != NULL)
			live++;
	munit_assert_int(live, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A machine that dies while a call waits on it (2.2): xtc_fsm_call holds
 * a monitor of the machine for the call, so the caller gets
 * XTC_E_NOTFOUND at once.  Through 2.2 there was no liveness check at
 * all; the caller waited out its whole timeout (here 2 s).  The call also
 * leaves no DOWN behind for the caller.
 */
static xtc_fsm_result_t
stop_event(void *st, int state, const void *msg, size_t len,
    xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	(void)st;
	(void)state;
	(void)msg;
	(void)len;
	(void)call;
	(void)xtc_exit_self(3); /* the call is never replied */
	return r;
}

struct stop_call {
	xtc_pid_t fsm_pid;
	int rc;
	int64_t elapsed_ns;
	int left;
};

static void
stop_caller(void *arg)
{
	struct stop_call *c = arg;
	void *rep = NULL, *m;
	size_t rn = 0, sz;
	int64_t t0 = xtc_clock_mono();
	c->rc =
	    xtc_fsm_call(c->fsm_pid, "?", 1, &rep, &rn, 2000LL * 1000 * 1000);
	c->elapsed_ns = xtc_clock_mono() - t0;
	xtc_free(rep);
	(void)xtc_proc_sleep(10LL * 1000 * 1000);
	while (xtc_recv(&m, &sz, 0) == XTC_OK) {
		c->left++;
		xtc_free(m);
	}
}

static MunitResult
test_fsm_call_machine_stops(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	xtc_fsm_callbacks_t cb = XTC_FSM_CALLBACKS_INIT;
	struct stop_call c;
	(void)p;
	(void)data;
	memset(&c, 0, sizeof c);
	cb.event = stop_event;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &cb, NULL, 0, NULL, &fsm), ==,
	    XTC_OK);
	c.fsm_pid = xtc_fsm_pid(fsm);
	munit_assert_int(xtc_proc_spawn(loop, stop_caller, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(c.rc, ==, XTC_E_NOTFOUND);
	munit_assert_int64(c.elapsed_ns, <, 500LL * 1000 * 1000);
	munit_assert_int(c.left, ==, 0);
	(void)xtc_fsm_join(fsm, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.2 (B10): xtc_fsm_opts_t.wait_init.  A waiting start from a proc
 * returns the initial enter()'s code (XTC_E_NOMEM, *out untouched,
 * nothing to join, nothing left behind) or XTC_OK once enter() ran; from
 * a thread whose loop is not running, XTC_E_STATE.
 */
static int g_fw_entered;

static int
fw_enter_ok(void *st, int old_state, int new_state)
{
	(void)st;
	(void)old_state;
	(void)new_state;
	g_fw_entered++;
	return XTC_OK;
}

struct fsm_wait {
	xtc_loop_t *loop;
	xtc_fsm_t *bad, *good;
	int bad_rc, good_rc, entered_at_return;
	size_t live0, live1;
};

static void
fsm_wait_driver(void *arg)
{
	struct fsm_wait *w = arg;
	xtc_fsm_callbacks_t bad = DOOR_CB, good = DOOR_CB;
	xtc_fsm_opts_t o = XTC_FSM_OPTS_INIT;
	o.wait_init = 1;
	bad.enter = nomem_enter;
	good.enter = fw_enter_ok;
	/* One failed start first: one-time caches stay. */
	(void)xtc_fsm_start(w->loop, &bad, NULL, S_CLOSED, &o, &w->bad);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	xtc_alloc_audit_stats(&w->live0, NULL);
	w->bad_rc = xtc_fsm_start(w->loop, &bad, NULL, S_CLOSED, &o, &w->bad);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	xtc_alloc_audit_stats(&w->live1, NULL);
	w->good_rc =
	    xtc_fsm_start(w->loop, &good, NULL, S_CLOSED, &o, &w->good);
	w->entered_at_return = g_fw_entered;
	if (w->good_rc == XTC_OK)
		(void)xtc_fsm_stop(w->good);
}

static MunitResult
test_fsm_wait_init(const MunitParameter p[], void *data)
{
	struct fsm_wait w;
	xtc_fsm_callbacks_t cb = DOOR_CB;
	xtc_fsm_opts_t o = XTC_FSM_OPTS_INIT;
	xtc_fsm_t *f = NULL;
	(void)p;
	(void)data;
	memset(&w, 0, sizeof w);
	g_fw_entered = 0;
	munit_assert_int(xtc_loop_create(&w.loop), ==, XTC_OK);
	o.wait_init = 1;
	munit_assert_int(xtc_fsm_start(w.loop, &cb, NULL, S_CLOSED, &o, &f), ==,
	    XTC_E_STATE);
	munit_assert_ptr_null(f);
	munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
	munit_assert_int(xtc_runtime_get_alloc_audit(), ==, 1);
	munit_assert_int(xtc_proc_spawn(w.loop, fsm_wait_driver, &w, NULL,
	                     NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(w.loop), ==, XTC_OK);
	(void)xtc_runtime_set_alloc_audit(0);
	munit_assert_int(xtc_runtime_get_alloc_audit(), ==, 0);
	munit_assert_int(w.bad_rc, ==, XTC_E_NOMEM);
	munit_assert_ptr_null(w.bad);
	munit_assert_size(w.live1, ==, w.live0);
	munit_assert_int(w.good_rc, ==, XTC_OK);
	munit_assert_int(w.entered_at_return, ==, 1);
	munit_assert_int(xtc_fsm_join(w.good, 0), ==, XTC_OK);
	xtc_loop_destroy(w.loop);
	return MUNIT_OK;
}

/*
 * The reply to an in-proc caller whose mailbox is full (davros report
 * 41), as for xtc_svr: the caller has mailbox_cap 8, a filler fills it
 * while the machine's event() sleeps, and the reply must still arrive.
 * Through v2026.12.07 xtc_fsm_reply was refused and the call timed out
 * with XTC_E_AGAIN.
 */
struct ffull {
	xtc_pid_t fsm_pid;
	xtc_loop_t *loop;
	xtc_pid_t caller;
	int reply_rc;
	int call_rc;
	int value;
};

static struct ffull g_ffull;

static xtc_fsm_result_t
ffull_event(void *st, int state, const void *msg, size_t len,
    xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	int v = 7;
	(void)st;
	(void)state;
	(void)msg;
	(void)len;
	if (call == NULL)
		return r;
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	g_ffull.reply_rc = xtc_fsm_reply(call, &v, sizeof v);
	(void)xtc_exit_self(0);
	return r;
}

static void
ffull_filler(void *arg)
{
	char b = 'x';
	int i;
	(void)arg;
	for (i = 0; i < 64; i++)
		(void)xtc_send(g_ffull.caller, &b, 1);
}

static void
ffull_caller(void *arg)
{
	void *rep = NULL, *m;
	size_t sz = 0;
	(void)arg;
	g_ffull.caller = xtc_self();
	munit_assert_int(xtc_proc_spawn(g_ffull.loop, ffull_filler, NULL, NULL,
	    NULL), ==, XTC_OK);
	g_ffull.call_rc = xtc_fsm_call(g_ffull.fsm_pid, "q", 1, &rep, &sz,
	    2000LL * 1000 * 1000);
	if (g_ffull.call_rc == XTC_OK && sz == sizeof g_ffull.value)
		memcpy(&g_ffull.value, rep, sizeof g_ffull.value);
	xtc_free(rep);
	while (xtc_recv(&m, &sz, 0) == XTC_OK)
		xtc_free(m);
}

static MunitResult
test_fsm_reply_full_mailbox(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	xtc_fsm_callbacks_t cb = XTC_FSM_CALLBACKS_INIT;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	(void)p;
	(void)data;
	memset(&g_ffull, 0, sizeof g_ffull);
	g_ffull.reply_rc = g_ffull.call_rc = 0xDEAD;
	cb.event = ffull_event;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	g_ffull.loop = loop;
	munit_assert_int(xtc_fsm_start(loop, &cb, NULL, 0, NULL, &fsm), ==,
	    XTC_OK);
	g_ffull.fsm_pid = xtc_fsm_pid(fsm);
	po.mailbox_cap = 8;
	munit_assert_int(xtc_proc_spawn(loop, ffull_caller, NULL, &po, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_ffull.reply_rc, ==, XTC_OK);
	munit_assert_int(g_ffull.call_rc, ==, XTC_OK);
	munit_assert_int(g_ffull.value, ==, 7);
	munit_assert_int(xtc_fsm_join(fsm, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * The payload event() is handed is aligned (2.8), whatever the
 * caller's source address.  Each event and each call carries a
 * uint64_t and a long double, sent from a byte buffer at offsets 0..7,
 * and event() reads both as typed values straight from msg.  Through
 * v2026.12.04 the frame put the payload at msg + 1 (an event) or + 21
 * (a call), so the reads were misaligned: UBSan's alignment check
 * fails them, and a strict-alignment host faults.  Event 0 is
 * postponed once, so a replayed payload is read too.
 */
struct aligned_ev {
	uint64_t    u;
	long double ld;
};

static int g_al_seen, g_al_bad, g_al_postponed;

static xtc_fsm_result_t
al_event(void *st, int state, const void *msg, size_t len,
    xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	const struct aligned_ev *ev = msg;
	uint64_t want;
	(void)st;
	if (len != sizeof *ev) {
		g_al_bad++;
		return r;
	}
	if ((uintptr_t)msg % _Alignof(struct aligned_ev) != 0)
		g_al_bad++;
	want = ev->u;                    /* the typed reads under test */
	if (ev->ld != (long double)want + 0.5L)
		g_al_bad++;
	g_al_seen++;
	if (call != NULL) {
		(void)xtc_fsm_reply(call, &want, sizeof want);
	} else if (want == 0 && !g_al_postponed) {
		g_al_postponed = 1;      /* replayed after the NEXT below */
		r.action = XTC_FSM_POSTPONE;
	} else if (state == 0) {
		r.action = XTC_FSM_NEXT;
		r.next_state = 1;
	}
	return r;
}

static void
al_driver(void *arg)
{
	xtc_fsm_t *f = arg;
	unsigned char raw[sizeof(struct aligned_ev) + 8];
	struct aligned_ev ev;
	size_t off;
	for (off = 0; off < 8; off++) {
		void *rep = NULL;
		size_t rn = 0;
		memset(&ev, 0, sizeof ev);
		ev.u = off;
		ev.ld = (long double)off + 0.5L;
		memcpy(raw + off, &ev, sizeof ev);
		(void)xtc_fsm_send(xtc_fsm_pid(f), raw + off, sizeof ev);
		if (xtc_fsm_call(xtc_fsm_pid(f), raw + off, sizeof ev, &rep,
		    &rn, 1000LL * 1000 * 1000) != XTC_OK || rn != sizeof off)
			g_al_bad++;
		xtc_free(rep);
	}
	(void)xtc_fsm_stop(f);
}

static MunitResult
test_fsm_payload_aligned(const MunitParameter p[], void *data)
{
	xtc_loop_t *loop;
	xtc_fsm_t *fsm;
	xtc_fsm_callbacks_t cb = XTC_FSM_CALLBACKS_INIT;
	(void)p;
	(void)data;
	g_al_seen = g_al_bad = g_al_postponed = 0;
	cb.event = al_event;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_start(loop, &cb, NULL, 0, NULL, &fsm), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, al_driver, fsm, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_fsm_join(fsm, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_al_bad, ==, 0);
	munit_assert_int(g_al_postponed, ==, 1);
	munit_assert_int(g_al_seen, ==, 17);   /* 8 events, 8 calls, 1 replay */
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/fsm_basic", test_fsm_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_state_timeout", test_fsm_state_timeout, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_join_equal_pid_other_loop", test_fsm_join_equal_pid_other_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_join_off_proc", test_fsm_join_off_proc, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_call_keeps_mail", test_fsm_call_keeps_mail, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_enter_fail_exits", test_fsm_enter_fail_exits, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_killed_frees", test_fsm_killed_frees, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_call_machine_stops", test_fsm_call_machine_stops, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_wait_init", test_fsm_wait_init, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_reply_full_mailbox", test_fsm_reply_full_mailbox, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fsm_payload_aligned", test_fsm_payload_aligned, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/m10.5/fsm", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
