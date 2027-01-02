/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m8/test_proc.c -- verifies M8 process + mailbox + selective receive.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#if defined(_WIN32)
#include <windows.h>          /* GetProcessTimes for the park-CPU check */
#else
#include <errno.h>
#include <sys/mman.h>         /* msync: /fault_guard_altstack */
#include <sys/wait.h>
#include <pthread.h>          /* the foreign-thread sender below */
#endif

#include "munit.h"
#include "fd_probe_compat.h"
#include "io_pipe_compat.h"   /* portable pipe pair for the wait_fd tests */
#include "os_time.h"           /* __os_sleep_ns: the foreign-thread racer */
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_proc.h"
#include "xtc_inspect.h"   /* xtc_proc_info: supervisor-side mask state */
#include "xtc_mctx.h"
#include "xtc_int.h"
#include "os_alloc.h"   /* __os_alloc_set_hook: fail the recv copy-out */
#include "proc_int.h"   /* __xtc_proc_slot_gen_set: the gen-wrap seam */
#include "coro_select.h"   /* XTC_CORO_FCTX: /exit_keeps_signal_mask */
#include "xtc_lrlock.h"
#include "xtc_reg.h"
#include "xtc_res.h"
#include "xtc_inject.h"   /* drive the wait_fd check/arm window deterministically */
#include "xtc_exec.h"     /* >64-loop executor (M10) */
#include "xtc_runtime.h"
#include "xtc_alloc_audit.h"  /* /send_wait_exec_destroyed: nothing left */

#if !defined(__has_feature)
#  define __has_feature(x) 0     /* non-clang: the sanitizer probes are 0 */
#endif

/* Process CPU seconds, portably.  POSIX: CLOCK_PROCESS_CPUTIME_ID.
 * Windows: GetProcessTimes (kernel+user), which IS the clean Win32
 * equivalent -- so the "a park costs no CPU" proof below runs on
 * Windows too, where it is worth more than elsewhere (the IOCP backend
 * has an 8 ms AFD repoll sweep that a regression could turn into a
 * spin). */
static double
test_proc_cpu_secs(void)
{
#if defined(_WIN32)
	FILETIME cr, ex, kt, ut;
	ULARGE_INTEGER k, u;
	if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &kt, &ut))
		return 0.0;
	k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
	u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
	return (double)(k.QuadPart + u.QuadPart) / 1e7;   /* 100 ns units */
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
		return 0.0;
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

/* Helper: a "shared" pointer the test main thread uses to read out
 * results from the proc body.  Each test owns its own. */

/* ---------- basic send/recv ---------- */

struct echo_state { int got; int value; };
static void
echo_proc(void *arg)
{
	struct echo_state *s = arg;
	void *msg; size_t sz;
	int rc = xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000);
	if (rc != XTC_OK) return;
	if (sz == sizeof(int)) s->value = *(int *)msg;
	s->got = 1;
	__os_free(msg);
}

static MunitResult
test_send_recv_basic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct echo_state s = {0, 0};
	xtc_pid_t pid;
	int payload = 42;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, echo_proc, &s, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_send(pid, &payload, sizeof payload), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.got, ==, 1);
	munit_assert_int(s.value, ==, 42);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- selective receive ---------- */

struct sel_state {
	int order_seen[5];
	int n;
};

static int
__match_42(const void *data, size_t size, void *u)
{
	(void)u;
	if (size != sizeof(int)) return 0;
	return *(const int *)data == 42;
}

static int
__match_any(const void *data, size_t size, void *u)
{
	(void)data; (void)size; (void)u;
	return 1;
}

static void
selective_proc(void *arg)
{
	struct sel_state *s = arg;
	void *msg; size_t sz; int rc;
	int v;
	/* First grab the "42" message specifically, even though it's
	 * not the first in the mailbox. */
	rc = xtc_recv_match(__match_42, NULL, &msg, &sz, 1000LL * 1000 * 1000);
	if (rc != XTC_OK) return;
	v = *(int *)msg;
	s->order_seen[s->n++] = v;
	__os_free(msg);

	/* Then drain the rest in order. */
	while (s->n < 5) {
		rc = xtc_recv_match(__match_any, NULL, &msg, &sz,
		    100LL * 1000 * 1000);
		if (rc != XTC_OK) break;
		v = *(int *)msg;
		s->order_seen[s->n++] = v;
		__os_free(msg);
	}
}

static MunitResult
test_selective_receive(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct sel_state s; memset(&s, 0, sizeof s);
	xtc_pid_t pid;
	int sent[5] = { 1, 2, 42, 3, 4 };
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, selective_proc, &s, NULL, &pid),
	    ==, XTC_OK);
	for (i = 0; i < 5; i++)
		munit_assert_int(xtc_send(pid, &sent[i], sizeof(int)), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Order: 42 came out first (selective); then 1, 2, 3, 4 in
	 * arrival order from the save queue / remaining mailbox. */
	munit_assert_int(s.n, ==, 5);
	munit_assert_int(s.order_seen[0], ==, 42);
	munit_assert_int(s.order_seen[1], ==, 1);
	munit_assert_int(s.order_seen[2], ==, 2);
	munit_assert_int(s.order_seen[3], ==, 3);
	munit_assert_int(s.order_seen[4], ==, 4);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- xtc_self ---------- */

struct self_state { xtc_pid_t mine; };
static void
self_proc(void *arg)
{
	struct self_state *s = arg;
	s->mine = xtc_self();
}

static MunitResult
test_self(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct self_state s = {{0,0,0}};
	xtc_pid_t pid;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, self_proc, &s, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(s.mine, pid));
	/* From outside any proc, xtc_self returns NONE. */
	munit_assert_true(xtc_pid_is_none(xtc_self()));
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- xtc_proc_loop ---------- */

/*
 * The loop the calling fiber runs on: the proc's own loop for a proc
 * (which can spawn there), the task's for a coroutine, NULL off a fiber.
 */
struct loop_state {
	xtc_loop_t *proc_got;
	xtc_loop_t *coro_got;
	int         spawned;
};
static void
loop_helper(void *arg)
{
	struct loop_state *s = arg;
	s->spawned = 1;
}
static void
loop_proc(void *arg)
{
	struct loop_state *s = arg;
	s->proc_got = xtc_proc_loop();
	(void)xtc_proc_spawn(s->proc_got, loop_helper, s, NULL, NULL);
}
static intptr_t
loop_coro(void *arg)
{
	struct loop_state *s = arg;
	s->coro_got = xtc_proc_loop();
	return 0;
}

static MunitResult
test_proc_loop(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct loop_state s;
	(void)p; (void)d;
	memset(&s, 0, sizeof s);
	munit_assert_ptr_null(xtc_proc_loop());
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, loop_proc, &s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, loop_coro, &s, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_ptr_equal(s.proc_got, loop);
	munit_assert_ptr_equal(s.coro_got, loop);
	munit_assert_int(s.spawned, ==, 1);
	munit_assert_ptr_null(xtc_proc_loop());
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- a bare coroutine is not a proc (review156 B1) ---------- */

/*
 * A bare xtc_coro_spawn coroutine that yields while a proc is parked used to
 * inherit that proc as its current proc (the proc TLS carried across
 * the coroutine's yield), so xtc_self() named the proc and, once the
 * proc exited and was freed, every later yield read freed memory in the
 * kill check.  A non-proc fiber must always see XTC_PID_NONE.
 */
struct bare_state {
	xtc_pid_t   victim;
	int         victim_done;
	int         n_self_before;   /* xtc_self() != NONE before the exit */
	int         n_self_after;    /* ... and after the victim is freed */
	int         turns;
};

static void
bare_victim(void *arg)
{
	struct bare_state *s = arg;
	void *m;
	size_t sz;
	s->victim = xtc_self();
	(void)xtc_recv(&m, &sz, 3LL * 1000 * 1000);   /* park, then exit */
	s->victim_done = 1;
}

static intptr_t
bare_coro(void *arg)
{
	struct bare_state *s = arg;
	int i;
	for (i = 0; i < 4; i++) {
		xtc_yield();
		if (!xtc_pid_is_none(xtc_self())) s->n_self_before++;
	}
	for (i = 0; !s->victim_done && i < 100000; i++)
		xtc_yield();
	for (i = 0; i < 64; i++) {             /* victim exited + freed */
		xtc_yield();
		if (!xtc_pid_is_none(xtc_self())) s->n_self_after++;
		s->turns++;
	}
	return 0;
}

static void
bare_waiter(void *arg)
{
	struct bare_state *s = arg;
	int i;
	for (i = 0; !s->victim_done && i < 200; i++)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);   /* let the coro yield on */
}

static MunitResult
test_bare_coro_not_a_proc(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_task_t *t;
	xtc_pid_t pid;
	struct bare_state s;
	(void)p; (void)d;
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, bare_victim, &s, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(loop, bare_coro, &s, &t), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, bare_waiter, &s, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.victim_done, ==, 1);
	munit_assert_int(s.turns, ==, 64);
	munit_assert_int(s.n_self_before, ==, 0);
	munit_assert_int(s.n_self_after, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- xtc_proc_userdata ---------- */

struct ud_state {
	int  set_rc;      /* xtc_proc_set_userdata rc, in-proc */
	void *got;        /* xtc_proc_userdata after set, in-proc */
	void *got_default;/* xtc_proc_userdata BEFORE set (must be NULL) */
};
static void
ud_proc(void *arg)
{
	struct ud_state *s = arg;
	s->got_default = xtc_proc_userdata();        /* NULL by default */
	s->set_rc = xtc_proc_set_userdata((void *)(uintptr_t)0xABCD1234);
	s->got = xtc_proc_userdata();                /* reads back the set value */
}

static MunitResult
test_userdata(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct ud_state s = { -1, (void *)1, (void *)1 };
	xtc_pid_t pid;
	(void)p; (void)d;

	/* Off a proc: set returns XTC_E_STATE, get returns NULL. */
	munit_assert_int(xtc_proc_set_userdata((void *)1), ==, XTC_E_STATE);
	munit_assert_ptr_null(xtc_proc_userdata());

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ud_proc, &s, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* In-proc: default NULL, set succeeds, get returns exactly what
	 * was set. */
	munit_assert_ptr_null(s.got_default);
	munit_assert_int(s.set_rc, ==, XTC_OK);
	munit_assert_ptr_equal(s.got, (void *)(uintptr_t)0xABCD1234);

	/* Still off a proc after the loop finishes. */
	munit_assert_ptr_null(xtc_proc_userdata());
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- monitor ---------- */

struct mon_state { int saw_down; int reason; };

static void
mon_target(void *arg)
{
	struct mon_state *s = arg;
	(void)s;
	xtc_exit_self(7);   /* exits with reason 7 */
}

static void
mon_watcher(void *arg)
{
	struct mon_state *s = arg;
	void *msg; size_t sz;
	int rc;
	XTC_PACK_PUSH
	struct mon_down {
		uint8_t kind; uint64_t ref; xtc_pid_t pid; int reason;
	} XTC_PACKED;
	XTC_PACK_POP
	struct mon_down *down;
	xtc_pid_t target_pid;
	uint64_t ref;

	/* The watcher gets the target's pid via the first message. */
	rc = xtc_recv(&msg, &sz, 1000LL * 1000 * 1000);
	if (rc != XTC_OK) return;
	memcpy(&target_pid, msg, sizeof target_pid);
	__os_free(msg);

	if (xtc_monitor(target_pid, &ref) != XTC_OK) return;

	/* Wait for the DOWN signal. */
	rc = xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000);
	if (rc != XTC_OK) return;
	if (sz >= sizeof *down) {
		down = msg;
		if (down->kind == 'D') {
			s->saw_down = 1;
			s->reason = down->reason;
		}
	}
	__os_free(msg);
}

static MunitResult
test_monitor(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct mon_state s = {0, 0};
	xtc_pid_t target, watcher;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	/* Spawn watcher first, then target.  Tell watcher about target via msg. */
	munit_assert_int(xtc_proc_spawn(loop, mon_watcher, &s, NULL, &watcher),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, mon_target, &s, NULL, &target),
	    ==, XTC_OK);
	munit_assert_int(xtc_send(watcher, &target, sizeof target), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.saw_down, ==, 1);
	munit_assert_int(s.reason, ==, 7);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- demonitor (2.2) ---------- */

/*
 * xtc_demonitor: a monitor turned off before its target exits delivers no
 * DOWN; one whose DOWN was already queued reports XTC_E_NOTFOUND, and
 * XTC_DEMONITOR_FLUSH removes that DOWN while leaving other mail and
 * other monitors' DOWNs alone.
 */
struct dm_state {
	int rc_live, rc_fired, rc_unknown, rc_bad, rc_flushed_again;
	int stray_downs, other_mail, kept_down, n_left;
	xtc_pid_t parked;
	xtc_loop_t *loop;
};

static void
dm_parked(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	for (;;) {
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			return;
		if (sz == 1 && *(char *)m == 'q') {
			__os_free(m);
			return;
		}
		__os_free(m);
	}
}

static void
dm_quick(void *arg)
{
	(void)arg;
	(void)xtc_exit_self(5);
}

static void
dm_watcher(void *arg)
{
	struct dm_state *s = arg;
	xtc_loop_t *loop = s->loop;
	xtc_pid_t q1, q2;
	uint64_t r_live, r_fired, r_keep;
	void *m;
	size_t sz;
	int i;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	/* 1. On, then off while the target lives: no DOWN, ever, for any of
	 * 1000 monitors of the same live target. */
	for (i = 0; i < 1000; i++) {
		if (xtc_monitor(s->parked, &r_live) != XTC_OK)
			return;
		s->rc_live = xtc_demonitor(r_live, 0);
		if (s->rc_live != XTC_OK)
			return;
	}
	/* 2. A monitor whose DOWN is queued: NOTFOUND; FLUSH removes only
	 * that DOWN.  Mail and another monitor's DOWN stay. */
	if (xtc_proc_spawn_monitor(loop, dm_quick, NULL, NULL, &q1, &r_fired) !=
	        XTC_OK ||
	    xtc_proc_spawn_monitor(loop, dm_quick, NULL, NULL, &q2, &r_keep) !=
	        XTC_OK)
		return;
	(void)xtc_send(xtc_self(), "mail", 4);
	(void)xtc_proc_sleep(5 * 1000 * 1000); /* both quick ones exit */
	s->rc_fired = xtc_demonitor(r_fired, XTC_DEMONITOR_FLUSH);
	s->rc_flushed_again = xtc_demonitor(r_fired, XTC_DEMONITOR_FLUSH);
	s->rc_unknown = xtc_demonitor(0xdeadbeefULL, 0);
	s->rc_bad = xtc_demonitor(r_keep, 0x80);
	/* 3. Tell the parked target to exit, then drain. */
	(void)xtc_send(s->parked, "q", 1);
	(void)xtc_proc_sleep(5 * 1000 * 1000);
	while (xtc_recv(&m, &sz, 0) == XTC_OK) {
		s->n_left++;
		if (sz == 4 && memcmp(m, "mail", 4) == 0)
			s->other_mail++;
		else if (xtc_down_info(m, sz, &di) == XTC_OK &&
		    di.ref == r_keep)
			s->kept_down++;
		else
			s->stray_downs++;
		__os_free(m);
	}
}

static MunitResult
test_demonitor(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct dm_state s;
	(void)p;
	(void)d;
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_demonitor(1, 0), ==, XTC_E_STATE); /* no proc */
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	s.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, dm_parked, NULL, NULL, &s.parked),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, dm_watcher, &s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(s.rc_live, ==, XTC_OK);
	munit_assert_int(s.rc_fired, ==, XTC_E_NOTFOUND);
	munit_assert_int(s.rc_flushed_again, ==, XTC_E_NOTFOUND);
	munit_assert_int(s.rc_unknown, ==, XTC_E_NOTFOUND);
	munit_assert_int(s.rc_bad, ==, XTC_E_INVAL);
	munit_assert_int(s.other_mail, ==, 1);
	munit_assert_int(s.kept_down, ==, 1);
	munit_assert_int(s.stray_downs, ==, 0); /* none of the 1000 */
	munit_assert_int(s.n_left, ==, 2);
	return MUNIT_OK;
}

/* ---------- waiting for mailbox room (2.2) ---------- */

/*
 * A receiver with cap 4 that drains slowly (one message per 2 ms).  A
 * plain thread and a proc each send 20 messages with xtc_send_wait; none
 * is refused and each of the 40 arrives exactly once.
 * A proc that must not block uses xtc_send_notify: a ROOM message comes
 * when the mailbox has room again, and a gone=1 one when the receiver
 * exits.  The receiver drains half its messages with xtc_recv_match from
 * the save queue, the path a plain mailbox pop does not cover.
 */
#define SW_N   20
#define SW_CAP 4
struct sw_state {
	xtc_pid_t rx;
	int got_thread, got_proc, order_bad, rc_bad;
	unsigned char seen[2 * SW_N];
	int room_ok, room_gone, room_dead_rc, notify_stale;
	int64_t thread_ns;
};

static int
sw_match_odd(const void *data, size_t size, void *u)
{
	(void)u;
	return size == sizeof(int) && (*(const int *)data & 1) == 1;
}

static void
sw_rx(void *arg)
{
	struct sw_state *s = arg;
	int total = 0, v, slot;
	void *m;
	size_t sz;
	while (total < 2 * SW_N) {
		/* Odd values first, from the save queue when they are behind
		 * an even one. */
		if (xtc_recv_match(sw_match_odd, NULL, &m, &sz,
		        2000LL * 1000) != XTC_OK &&
		    xtc_recv(&m, &sz, 2000LL * 1000) != XTC_OK)
			continue;
		memcpy(&v, m, sizeof v);
		xtc_free(m);
		total++;
		slot = v >= 1000 ? SW_N + v - 1000 : v;
		if (slot < 0 || slot >= 2 * SW_N || s->seen[slot]++ != 0)
			s->order_bad++;         /* out of range or a duplicate */
		if (v >= 1000)
			s->got_proc++;
		else
			s->got_thread++;
		(void)xtc_proc_sleep(2LL * 1000 * 1000);
	}
	/* The notifier's last request is answered by this exit. */
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
}

static void
sw_proc_sender(void *arg)
{
	struct sw_state *s = arg;
	int i, v;
	for (i = 0; i < SW_N; i++) {
		v = 1000 + i;
		if (xtc_send_wait(s->rx, &v, sizeof v, 5000LL * 1000 * 1000) !=
		    XTC_OK)
			s->rc_bad++;
	}
}

static void *
sw_thread_sender(void *arg)
{
	struct sw_state *s = arg;
	int i;
	int64_t t0 = xtc_clock_mono();
	for (i = 0; i < SW_N; i++)
		if (xtc_send_wait(s->rx, &i, sizeof i, 5000LL * 1000 * 1000) !=
		    XTC_OK)
			s->rc_bad++;
	s->thread_ns = xtc_clock_mono() - t0;
	return NULL;
}

/* xtc_send_notify: ROOM once the busy receiver drains; then, with the
 * receiver idle in its final sleep, fill its mailbox, ask again (no room:
 * no answer yet) and get gone=1 when it exits; after that, XTC_E_INVAL. */
static int
sw_room(struct sw_state *s, uint64_t ref, xtc_room_info_t *ri)
{
	void *m;
	size_t sz;
	int ok;
	for (;;) {
		if (xtc_recv(&m, &sz, 5000LL * 1000 * 1000) != XTC_OK)
			return 0;
		ok = xtc_room_decode(m, sz, ri) == XTC_OK;
		xtc_free(m);
		if (!ok)
			continue;
		if (ri->ref != ref || !xtc_pid_eq(ri->pid, s->rx))
			s->notify_stale++;
		return 1;
	}
}

static void
sw_notifier(void *arg)
{
	struct sw_state *s = arg;
	xtc_room_info_t ri = XTC_ROOM_INFO_INIT;
	uint64_t ref;
	int i;

	(void)xtc_proc_sleep(30LL * 1000 * 1000);      /* senders busy */
	if (xtc_send_notify(s->rx, &ref) != XTC_OK || !sw_room(s, ref, &ri))
		return;
	if (!ri.gone)
		s->room_ok++;
	while (s->got_thread + s->got_proc < 2 * SW_N)
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
	for (i = 0; i < SW_CAP; i++)
		(void)xtc_send(s->rx, "f", 1);
	if (xtc_send_notify(s->rx, &ref) != XTC_OK || !sw_room(s, ref, &ri))
		return;
	if (ri.gone)
		s->room_gone++;
	s->room_dead_rc = xtc_send_notify(s->rx, &ref);
}

static MunitResult
test_send_wait(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	struct sw_state s;
	pthread_t th;
	uint64_t ref;
	xtc_room_info_t ri = XTC_ROOM_INFO_INIT;
	(void)p;
	(void)d;
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_send_notify(XTC_PID_NONE, &ref), ==, XTC_E_STATE);
	munit_assert_int(xtc_room_decode("x", 1, &ri), ==, XTC_E_INVAL);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	o.mailbox_cap = SW_CAP;
	munit_assert_int(xtc_proc_spawn(loop, sw_rx, &s, &o, &s.rx), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, sw_proc_sender, &s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, sw_notifier, &s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, sw_thread_sender, &s), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	/* After the receiver is gone: a dead target is XTC_E_INVAL at once. */
	munit_assert_int(xtc_send_wait(s.rx, "x", 1, -1), ==, XTC_E_INVAL);
	xtc_loop_destroy(loop);
	munit_assert_int(s.rc_bad, ==, 0);
	munit_assert_int(s.got_thread, ==, SW_N);
	munit_assert_int(s.got_proc, ==, SW_N);
	munit_assert_int(s.order_bad, ==, 0);
	munit_assert_int(s.notify_stale, ==, 0);
	munit_assert_int(s.room_ok, ==, 1);
	munit_assert_int(s.room_gone, ==, 1);
	munit_assert_int(s.room_dead_rc, ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* ---------- atomic spawn_monitor / spawn_link ---------- */

static void
instant_child(void *arg)
{
	(void)arg;
	(void)xtc_exit_self(42);
}

struct sm_state { int saw_down; int reason; int link_saw_exit; xtc_loop_t *loop; };

static void
sm_parent(void *arg)
{
	struct sm_state *s = arg;
	void *msg = NULL; size_t sz = 0;
	XTC_PACK_PUSH
	struct sm_down { uint8_t kind; uint64_t ref; xtc_pid_t pid; int reason; }
	    XTC_PACKED;
	XTC_PACK_POP
	struct sm_down *down;
	xtc_pid_t child;
	uint64_t ref = 0;
	if (xtc_proc_spawn_monitor(s->loop, instant_child,
	    NULL, NULL, &child, &ref) != XTC_OK)
		return;
	(void)child;
	if (xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000) != XTC_OK) return;
	if (sz >= sizeof *down) {
		down = msg;
		if (down->kind == 'D') { s->saw_down = 1; s->reason = down->reason; }
	}
	xtc_free(msg);
}

static MunitResult
test_spawn_monitor_atomic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct sm_state s = {0, 0, 0, NULL};
	xtc_pid_t parent;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	s.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, sm_parent, &s, NULL, &parent),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.saw_down, ==, 1);
	munit_assert_int(s.reason, ==, 42);
	munit_assert_int(xtc_down_is_noproc(s.reason), ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static void
sl_bad_child(void *arg) { (void)arg; (void)xtc_exit_self(9); }

static void
sl_parent(void *arg)
{
	struct sm_state *s = arg;
	void *msg = NULL; size_t sz = 0;
	/* Link EXIT signal layout is { kind='E', reason, pid } -- distinct
	 * from the monitor DOWN { kind='D', ref, pid, reason }. */
	XTC_PACK_PUSH
	struct sl_exit { uint8_t kind; int reason; xtc_pid_t pid; }
	    XTC_PACKED;
	XTC_PACK_POP
	struct sl_exit *ex;
	xtc_pid_t child;
	(void)xtc_proc_trap_exit(1);   /* receive the EXIT, do not die of it */
	if (xtc_proc_spawn_link(s->loop, sl_bad_child,
	    NULL, NULL, &child) != XTC_OK)
		return;
	(void)child;
	if (xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000) != XTC_OK) return;
	if (sz >= sizeof *ex) {
		ex = msg;
		if (ex->kind == 'E') {
			s->link_saw_exit = 1;
			s->reason = ex->reason;
		}
	}
	xtc_free(msg);
}

static MunitResult
test_spawn_link_atomic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct sm_state s = {0, 0, 0, NULL};
	xtc_pid_t parent;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	s.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, sl_parent, &s, NULL, &parent),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.link_saw_exit, ==, 1);
	munit_assert_int(s.reason, ==, 9);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitResult
test_spawn_rel_needs_proc(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_pid_t pid; uint64_t ref;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn_link(loop, instant_child, NULL, NULL,
	    &pid), ==, XTC_E_STATE);
	munit_assert_int(xtc_proc_spawn_monitor(loop, instant_child, NULL,
	    NULL, &pid, &ref), ==, XTC_E_STATE);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- self-describing DOWN: xtc_exit_self(1) is an EXIT code 1, NOT a
 *      signal-1 fault (the carrier team's sharp edge). ---- */
static void
exit1_child(void *arg) { (void)arg; (void)xtc_exit_self(1); }

struct dinfo_state { int kind; int signal; int exit_code; int got; xtc_loop_t *loop; };

static void
dinfo_parent(void *arg)
{
	struct dinfo_state *s = arg;
	void *msg = NULL; size_t sz = 0;
	xtc_pid_t child;
	uint64_t ref = 0;
	xtc_down_info_t info = XTC_DOWN_INFO_INIT;
	if (xtc_proc_spawn_monitor(s->loop, exit1_child, NULL, NULL,
	    &child, &ref) != XTC_OK)
		return;
	if (xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000) != XTC_OK) return;
	if (xtc_down_info(msg, sz, &info) == XTC_OK) {
		s->got = 1;
		s->kind = (int)info.kind;
		s->signal = info.signal;
		s->exit_code = info.exit_code;
	}
	xtc_free(msg);
}

static MunitResult
test_down_decode_ex_exit_vs_signal(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct dinfo_state s = {0, 0, 0, 0, NULL};
	xtc_pid_t parent;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	s.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, dinfo_parent, &s, NULL,
	    &parent), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(s.got, ==, 1);
	/* The decisive assertion: xtc_exit_self(1) is an EXIT (code 1),
	 * NOT a signal-1 fault. */
	munit_assert_int(s.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(s.exit_code, ==, 1);
	munit_assert_int(s.signal, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- 2.3: a proc that ends with kind NOCONNECTION (an xtc_xproc
 * shadow whose child's control channel died) reaches its monitor, and a
 * trapping linked peer, as NOCONNECTION.  Its reason is 4, and before the
 * fix the decoder had no case for exit_kind 4 and read it through the
 * legacy numeric fallback as SIGNAL 4 (SIGILL). ---- */
static void
noconn_child(void *arg)
{
	(void)arg;
	(void)__xtc_exit_self_kind(XTC_DOWN_KIND_NOCONNECTION,
	    XTC_DOWN_KIND_NOCONNECTION);
}

static xtc_down_info_t g_nc_down, g_nc_exit;

static void
noconn_parent(void *arg)
{
	xtc_loop_t *loop = arg;
	xtc_down_info_t *di;
	xtc_pid_t c;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;
	int i, rc;

	(void)xtc_proc_trap_exit(1);
	rc = xtc_proc_spawn_monitor(loop, noconn_child, NULL, NULL, &c, &ref);
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(xtc_link(c), ==, XTC_OK);
	for (i = 0; i < 2; i++) {
		rc = xtc_recv(&m, &n, 5LL * 1000 * 1000 * 1000);
		munit_assert_int(rc, ==, XTC_OK);
		di = *(char *)m == 'D' ? &g_nc_down : &g_nc_exit;
		munit_assert_int(xtc_down_info(m, n, di), ==, XTC_OK);
		xtc_free(m);
	}
}

static MunitResult
test_down_decode_noconnection(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p;
	(void)d;
	g_nc_down = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
	g_nc_exit = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
	g_nc_down.kind = g_nc_exit.kind = (xtc_down_kind_t)-1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, noconn_parent, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_nc_down.kind, ==, XTC_DOWN_KIND_NOCONNECTION);
	munit_assert_int(g_nc_down.signal, ==, 0);
	munit_assert_int(g_nc_exit.kind, ==, XTC_DOWN_KIND_NOCONNECTION);
	munit_assert_int(g_nc_exit.signal, ==, 0);
	return MUNIT_OK;
}

/* ---- every int is a deliverable exit reason.  The kill flag and the
 *      exit unwind used to carry reason+1 so that 0 meant "none": -1
 *      then encoded as 0, so xtc_exit_self(-1) read as CLEAN and
 *      xtc_exit_pid(p, -1) returned XTC_OK and dropped the kill. ---- */
struct down_case {
	xtc_loop_t *loop;
	xtc_proc_fn fn;
	void *arg;
	int kill; /* xtc_exit_pid the child after 5 ms */
	int kill_reason;
	int kill_rc;
	int got; /* a DOWN arrived */
	xtc_down_info_t di;
};

static void
down_case_parent(void *arg)
{
	struct down_case *dc = arg;
	xtc_pid_t child;
	uint64_t ref = 0;
	void *m = NULL;
	size_t sz = 0;
	if (xtc_proc_spawn_monitor(dc->loop, dc->fn, dc->arg, NULL, &child,
	        &ref) != XTC_OK)
		return;
	if (dc->kill) {
		(void)xtc_proc_sleep(5LL * 1000 * 1000);
		dc->kill_rc = xtc_exit_pid(child, dc->kill_reason);
	}
	if (xtc_recv(&m, &sz, 2LL * 1000 * 1000 * 1000) != XTC_OK) {
		(void)xtc_exit_pid(child, 9); /* let the loop drain */
		(void)xtc_recv(&m, &sz, 2LL * 1000 * 1000 * 1000);
		xtc_free(m);
		return;
	}
	dc->di.size = sizeof dc->di;
	if (xtc_down_info(m, sz, &dc->di) == XTC_OK)
		dc->got = 1;
	xtc_free(m);
}

/* Run `dc` on a fresh loop: spawn its child monitored, kill it if asked,
 * and decode the DOWN into dc->di. */
static void
down_case_run(struct down_case *dc)
{
	xtc_pid_t parent;
	munit_assert_int(xtc_loop_create(&dc->loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(dc->loop, down_case_parent, dc, NULL,
	                     &parent),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(dc->loop), ==, XTC_OK);
	xtc_loop_destroy(dc->loop);
}

static void
exitneg1_child(void *arg)
{
	(void)arg;
	(void)xtc_exit_self(-1);
}

static void
parked_child(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	for (;;) {
		if (xtc_recv(&m, &sz, -1) == XTC_OK)
			xtc_free(m);
	}
}

static int g_masked_after_leave;

/* Masked across the kill: the sleep's delivery point latches it, and
 * xtc_mask_leave honors it, so the statement after the leave never runs. */
static void
masked_child(void *arg)
{
	(void)arg;
	(void)xtc_mask_enter();
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	(void)xtc_mask_leave();
	xtc_atomic_store_i32(&g_masked_after_leave, 1, xtc_mo_seq_cst);
}

static MunitResult
test_exit_reason_negative(const MunitParameter p[], void *d)
{
	struct down_case dc;
	(void)p;
	(void)d;

	memset(&dc, 0, sizeof dc);
	dc.fn = exitneg1_child;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(dc.di.exit_code, ==, -1);
	munit_assert_int(dc.di.reason, ==, -1);

	memset(&dc, 0, sizeof dc);
	dc.fn = parked_child;
	dc.kill = 1;
	dc.kill_reason = -1;
	down_case_run(&dc);
	munit_assert_int(dc.kill_rc, ==, XTC_OK);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.reason, ==, -1);

	memset(&dc, 0, sizeof dc);
	xtc_atomic_store_i32(&g_masked_after_leave, 0, xtc_mo_seq_cst);
	dc.fn = masked_child;
	dc.kill = 1;
	dc.kill_reason = -1;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.reason, ==, -1);
	munit_assert_int(xtc_atomic_load_i32(&g_masked_after_leave,
	                     xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

static void
exit1_plain_child(void *arg)
{
	(void)arg;
	(void)xtc_exit_self(1);
}

/* Masked across the kill and returns still masked: the kill latched in
 * mask_deferred is never delivered, and the exit path still reports it. */
static void
masked_return_child(void *arg)
{
	(void)arg;
	(void)xtc_mask_enter();
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
}

/* A death by xtc_exit_pid is KILLED with the kill's reason in exit_code,
 * however the kill is delivered; an app's own xtc_exit_self(1) stays
 * EXIT 1, so a monitor can tell the two apart. */
static MunitResult
test_down_kind_killed(const MunitParameter p[], void *d)
{
	static const struct {
		xtc_proc_fn fn;
		int reason;
	} kc[] = {
		{ parked_child, 1 },
		{ parked_child, 0 },
		{ parked_child, -1 },
		{ masked_child, 1 },
		{ masked_return_child, 3 },
	};
	struct down_case dc;
	size_t i;
	(void)p;
	(void)d;

	for (i = 0; i < sizeof kc / sizeof kc[0]; i++) {
		memset(&dc, 0, sizeof dc);
		dc.fn = kc[i].fn;
		dc.kill = 1;
		dc.kill_reason = kc[i].reason;
		down_case_run(&dc);
		munit_assert_int(dc.got, ==, 1);
		munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_KILLED);
		munit_assert_int(dc.di.exit_code, ==, kc[i].reason);
		munit_assert_int(dc.di.reason, ==, kc[i].reason);
		munit_assert_int(dc.di.signal, ==, 0);
	}

	memset(&dc, 0, sizeof dc);
	dc.fn = exit1_plain_child;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(dc.di.exit_code, ==, 1);
	return MUNIT_OK;
}

/* Infinite-wait recv must PARK (not busy-reschedule): a waiter blocks
 * on xtc_recv(timeout = -1) while a sender, after parking ~120 ms on
 * a timer, sends one message.  The whole run consumes far less CPU
 * than its wall-clock duration -- a busy-loop would burn a core for
 * the full 120 ms. */
struct inf_state { xtc_pid_t waiter; int got; };

static void
inf_waiter(void *arg)
{
	struct inf_state *s = arg;
	void *m = NULL; size_t n = 0;
	if (xtc_recv(&m, &n, -1) == XTC_OK) {
		s->got = 1;
		if (m) __os_free(m);
	}
}

static void
inf_sender(void *arg)
{
	struct inf_state *s = arg;
	void *m = NULL; size_t n = 0;
	int v = 1;
	/* Park ~120 ms on a timer via a finite recv that will time out. */
	(void)xtc_recv(&m, &n, 120LL * 1000 * 1000);
	if (m) __os_free(m);
	(void)xtc_send(s->waiter, &v, sizeof v);
}

static MunitResult
test_recv_inf_parks(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct inf_state s = { XTC_PID_NONE, 0 };
	xtc_pid_t sp;
	double c0, c1, w0, w1;
	double cpu, wall;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "inf-waiter";
	munit_assert_int(xtc_proc_spawn(loop, inf_waiter, &s, &opts,
	    &s.waiter), ==, XTC_OK);
	opts.name = "inf-sender";
	munit_assert_int(xtc_proc_spawn(loop, inf_sender, &s, &opts, &sp),
	    ==, XTC_OK);

	c0 = test_proc_cpu_secs();
	w0 = (double)xtc_clock_mono() / 1e9;
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	w1 = (double)xtc_clock_mono() / 1e9;
	c1 = test_proc_cpu_secs();
	xtc_loop_destroy(loop);

	cpu  = c1 - c0;
	wall = w1 - w0;

	munit_assert_int(s.got, ==, 1);           /* message delivered */
	munit_assert_double(wall, >, 0.10);        /* we really waited */
	/* Parked: CPU is a small fraction of the wait.  A busy-loop would
	 * make cpu ~= wall.  Generous bound so a loaded CI runner passes.
	 * Not under valgrind: it charges its own instrumentation to the
	 * process (0.040065 s measured in CI's memcheck step); the park
	 * itself is still checked there by the delivery and wall asserts. */
	if (getenv("XTC_UNDER_VALGRIND") == NULL)
		munit_assert_double(cpu, <, 0.040);
	return MUNIT_OK;
}

/* Mailbox observability + watermark.  Sends accumulate in a small
 * capped mailbox before the proc runs; the watermark callback fires
 * on the rising edge, over-cap sends are rejected and counted, and
 * xtc_proc_mailbox_stats reports depth / peak / totals. */
static int g_wm_fires;
static size_t g_wm_depth;

static void
wm_cb(xtc_pid_t self, size_t depth, size_t cap, void *user)
{
	(void)self; (void)cap; (void)user;
	xtc_atomic_fetch_add_i32(&g_wm_fires, 1, xtc_mo_seq_cst);
	xtc_atomic_store_size(&g_wm_depth, depth, xtc_mo_seq_cst);
}

static void
drainer(void *arg)
{
	void *m; size_t n;
	(void)arg;
	/* Drain whatever is queued, then exit so the loop terminates. */
	while (xtc_recv(&m, &n, 0) == XTC_OK) {
		if (m) __os_free(m);
	}
}

static MunitResult
test_mailbox_stats(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	int i, v = 7;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_wm_fires, 0, xtc_mo_seq_cst);
	xtc_atomic_store_size(&g_wm_depth, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "mbx";
	opts.mailbox_cap = 8;
	opts.mailbox_watermark_pct = 50;        /* level = 4 */
	opts.mailbox_watermark_fn = wm_cb;
	munit_assert_int(xtc_proc_spawn(loop, drainer, NULL, &opts, &pid),
	    ==, XTC_OK);

	/* Send 10 before the loop runs: 8 accepted, 2 rejected. */
	for (i = 0; i < 10; i++) {
		int rc = xtc_send(pid, &v, sizeof v);
		if (i < 8) munit_assert_int(rc, ==, XTC_OK);
		else       munit_assert_int(rc, ==, XTC_E_AGAIN);
	}

	munit_assert_int(xtc_proc_mailbox_stats(pid, &st), ==, XTC_OK);
	munit_assert_size(st.depth, ==, 8);
	munit_assert_size(st.peak, ==, 8);
	munit_assert_size(st.cap, ==, 8);
	munit_assert_uint64(st.recv_total, ==, 8);
	munit_assert_uint64(st.drop_total, ==, 2);

	/* Watermark fired once on the rising edge, at depth >= 4. */
	munit_assert_int(xtc_atomic_load_i32(&g_wm_fires, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_size(xtc_atomic_load_size(&g_wm_depth, xtc_mo_seq_cst), >=,
	    4);

	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Save-queue cap: the mailbox bound must count the selective-receive
 * save queue too, or a flood of non-matching messages drains into the
 * unbounded save queue and defeats mailbox_cap.  A saver proc parks in
 * a selective receive whose predicate never matches, so every message
 * sent to it lands in its save queue; a flooder confirms that once
 * depth+saved reaches cap, further sends are rejected. */
static int
never_match(const void *data, size_t size, void *user)
{
	(void)data; (void)size; (void)user;
	return 0;
}

struct sqc_state {
	xtc_pid_t saver;
	int       accepted;     /* sends that returned XTC_OK */
	int       rejected;     /* sends that returned XTC_E_AGAIN */
	size_t    final_saved;
	size_t    final_depth;
};

static void
sqc_saver(void *arg)
{
	void *m = NULL; size_t n = 0;
	(void)arg;
	/* Never matches: pulls every delivered message into the save
	 * queue, re-parking on each, until the timeout. */
	(void)xtc_recv_match(never_match, NULL, &m, &n, 400LL * 1000 * 1000);
}

static void
sqc_flooder(void *arg)
{
	struct sqc_state *s = arg;
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	int v = 1, i, spins;

	/* Fill to cap (8): all accepted, then drained into the save
	 * queue by the saver. */
	for (i = 0; i < 8; i++) {
		if (xtc_send(s->saver, &v, sizeof v) == XTC_OK) s->accepted++;
		else s->rejected++;
	}
	/* Let the saver move them all from mailbox to save queue. */
	for (spins = 0; spins < 200; spins++) {
		void *m = NULL; size_t n = 0;
		if (xtc_proc_mailbox_stats(s->saver, &st) == XTC_OK &&
		    st.depth == 0 && st.saved == 8)
			break;
		(void)xtc_recv(&m, &n, 2LL * 1000 * 1000);   /* yield ~2ms */
	}
	/* Save queue now holds cap messages.  Further sends must be
	 * rejected because the cap counts mailbox + save, not just the
	 * (now empty) mailbox. */
	for (i = 0; i < 4; i++) {
		if (xtc_send(s->saver, &v, sizeof v) == XTC_OK) s->accepted++;
		else s->rejected++;
	}
	(void)xtc_proc_mailbox_stats(s->saver, &st);
	s->final_saved = st.saved;
	s->final_depth = st.depth;
}

static MunitResult
test_save_queue_cap(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct sqc_state s = { XTC_PID_NONE, 0, 0, 0, 0 };
	xtc_pid_t fl;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "saver";
	opts.mailbox_cap = 8;
	munit_assert_int(xtc_proc_spawn(loop, sqc_saver, NULL, &opts,
	    &s.saver), ==, XTC_OK);
	opts.name = "flooder";
	opts.mailbox_cap = 0;
	munit_assert_int(xtc_proc_spawn(loop, sqc_flooder, &s, &opts, &fl),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* Exactly cap accepted across both bursts; the 4 over-cap sends
	 * after the save queue filled were rejected. */
	munit_assert_int(s.accepted, ==, 8);
	munit_assert_int(s.rejected, ==, 4);
	/* Total held never exceeded the cap. */
	munit_assert_size(s.final_saved + s.final_depth, <=, 8);
	munit_assert_size(s.final_saved, ==, 8);
	return MUNIT_OK;
}

/* R1 fault containment: a REAL SIGSEGV inside one proc must unwind
 * only that proc -- the sibling/monitor survives and observes DOWN
 * with the fault reason.  This is the F5 crash-containment spike made
 * real (an actual wild-pointer write, not a modelled trigger). */
#define FLT_REASON 42

struct flt_state {
	int saw_down;
	int reason;
	int cleanup_ran;
	int atexit_ran;
};

/* Stands in for an embedder's lock-manager release-all: registered
 * with xtc_proc_at_exit, it must run even when the proc dies via a
 * contained fault, so a faulted session never leaves a lock held. */
static void
flt_release(void *arg)
{
	struct flt_state *s = arg;
	s->atexit_ran = 1;
}

static void
flt_faulter(void *arg)
{
	struct flt_state *s = arg;
	void *m = NULL; size_t n = 0;
	int sig = xtc_proc_recovery_arm();
	if (sig != 0) {
		/* Recovered from the contained fault: clean up and exit,
		 * which delivers DOWN(reason) to the monitor. */
		s->cleanup_ran = 1;
		(void)xtc_exit_self(FLT_REASON);
		return;
	}
	/* Normal path: register the resource-release hook (it must run on
	 * the contained-fault exit), wait for the monitor to be
	 * established, then dereference a wild pointer -> genuine SIGSEGV. */
	(void)xtc_proc_at_exit(flt_release, s);
	if (xtc_recv(&m, &n, 2LL * 1000 * 1000 * 1000) == XTC_OK && m)
		__os_free(m);
	{
		/* Route the address through a volatile so the compiler
		 * cannot prove it out of bounds (-Warray-bounds) -- it is a
		 * deliberate wild write. */
		volatile uintptr_t addr = 0x10;
		*(volatile int *)addr = 1;     /* boom */
	}
}

/* Item 3 (xtc-carrier report): a proc that faults in its FIRST
 * statement -- before it ever calls xtc_proc_recovery_arm() -- must
 * still be contained and deliver a DOWN, thanks to the default recovery
 * frame __proc_entry now auto-arms.  This faulter does NO arming and no
 * work: it waits for the monitor to be established, then dereferences a
 * wild pointer immediately. */
static void
flt_early_faulter(void *arg)
{
	struct flt_state *s = arg;
	void *m = NULL; size_t n = 0;
	(void)s;
	/* Wait for the watcher's go (monitor established) with NO prior
	 * xtc_proc_recovery_arm().  Then fault immediately. */
	if (xtc_recv(&m, &n, 2LL * 1000 * 1000 * 1000) == XTC_OK && m)
		__os_free(m);
	{
		volatile uintptr_t addr = 0x10;
		*(volatile int *)addr = 1;     /* boom -- before arming */
	}
}

static void
flt_watcher(void *arg)
{
	struct flt_state *s = arg;
	void *msg = NULL; size_t sz = 0;
	xtc_pid_t target, down_pid;
	uint64_t ref;
	int go = 1, down_reason = 0;

	if (xtc_recv(&msg, &sz, 1000LL * 1000 * 1000) != XTC_OK) return;
	memcpy(&target, msg, sizeof target);
	__os_free(msg);
	if (xtc_monitor(target, &ref) != XTC_OK) return;
	/* Monitor established: tell the faulter to proceed. */
	(void)xtc_send(target, &go, sizeof go);
	/* Await DOWN; decode it with the library helper rather than a
	 * hand-rolled packed struct. */
	if (xtc_recv(&msg, &sz, 5LL * 1000 * 1000 * 1000) != XTC_OK) return;
	if (xtc_down_decode(msg, sz, &down_pid, &down_reason) == XTC_OK) {
		s->saw_down = 1;
		s->reason = down_reason;
	}
	__os_free(msg);
}

/* Recovery resource registry: a proc registers an fd, a memory
 * context, a lock-manager release-all, and a generic callback, then
 * faults.  xtc_proc_recovery_arm_clean's recovered branch releases all
 * four automatically (LIFO) -- the embedder writes no cleanup code. */
struct rec_state {
	int saw_down;
	int reason;
	int cb_ran;          /* generic callback released */
	int lock_released;   /* lock-manager release-all ran */
	int mctx_reset;      /* mctx reset ran (via a register_cleanup hook) */
	int fd;              /* a real pipe fd; closed on recovery */
};
static struct rec_state g_rec;

static void
rec_cb(void *arg)
{
	struct rec_state *s = arg;
	s->cb_ran = 1;
}

/* Stands in for xtc_lock_release_all(mgr, locker): the track_locks
 * callback shape is void(*)(void *mgr, uint64_t locker). */
static void
rec_release_all(void *mgr, uint64_t locker)
{
	struct rec_state *s = mgr;
	(void)locker;
	s->lock_released = 1;
}

static void
rec_mctx_cleanup(void *arg)
{
	struct rec_state *s = arg;
	s->mctx_reset = 1;
}

static void
rec_faulter(void *arg)
{
	struct rec_state *s = arg;
	void *m = NULL; size_t n = 0;
	struct xtc_mctx *mctx;
	int pfd[2];

	/* Arm with the auto-cleanup convenience: on a contained fault it
	 * releases every tracked resource and exits -- no custom block. */
	xtc_proc_recovery_arm_clean();

	/* Register the resources this "session" holds. */
	if (pipe(pfd) == 0) {
		s->fd = pfd[1];
		(void)xtc_proc_recovery_track_fd(pfd[1]);
		(void)close(pfd[0]);
	}
	mctx = xtc_proc_mctx();
	if (mctx != NULL) {
		(void)xtc_mctx_register_cleanup(mctx, rec_mctx_cleanup, s);
		(void)xtc_proc_recovery_track_mctx(mctx);
	}
	(void)xtc_proc_recovery_track_locks(s, 7u, rec_release_all);
	(void)xtc_proc_recovery_track(rec_cb, s);

	/* Wait for the monitor, then fault. */
	if (xtc_recv(&m, &n, 2LL * 1000 * 1000 * 1000) == XTC_OK && m)
		__os_free(m);
	{
		volatile uintptr_t addr = 0x10;
		*(volatile int *)addr = 1;     /* boom */
	}
}

static MunitResult
test_recovery_registry(const MunitParameter p[], void *d)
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
	memset(&g_rec, 0, sizeof g_rec);
	g_rec.fd = -1;

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, flt_watcher, &g_rec, NULL,
	    &watcher), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rec_faulter, &g_rec, NULL,
	    &faulter), ==, XTC_OK);
	munit_assert_int(xtc_send(watcher, &faulter, sizeof faulter),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* All four registered resources were released on the contained
	 * fault, with no hand-written cleanup in the recovery block. */
	munit_assert_int(g_rec.cb_ran, ==, 1);
	munit_assert_int(g_rec.lock_released, ==, 1);
	munit_assert_int(g_rec.mctx_reset, ==, 1);
	/* The tracked fd was closed: probing it reports "not a live fd".
	 * NOT a bare `close(fd) == -1` -- on Windows that is fatal (the
	 * MSVC CRT __fastfail's on an invalid descriptor); see
	 * test/include/fd_probe_compat.h. */
	munit_assert_int(xtc_test_fd_is_closed(g_rec.fd), ==, 1);
	munit_assert_int(g_rec.saw_down, ==, 1);   /* monitor observed it */
	return MUNIT_OK;
}

static MunitResult
test_fault_contain(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct flt_state s = { 0, 0, 0, 0 };
	xtc_pid_t faulter, watcher;
	(void)p; (void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;   /* the sanitizer owns SIGSEGV / flags the
	                      * recovery alloc as signal-unsafe; cannot
	                      * test our fault handler under it (gcc form) */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, flt_watcher, &s, NULL,
	    &watcher), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, flt_faulter, &s, NULL,
	    &faulter), ==, XTC_OK);
	munit_assert_int(xtc_send(watcher, &faulter, sizeof faulter),
	    ==, XTC_OK);
	/* If containment failed, the loop thread takes a SIGSEGV here and
	 * the test crashes -- exactly the regression we are guarding. */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(s.cleanup_ran, ==, 1);   /* faulter recovered */
	munit_assert_int(s.atexit_ran, ==, 1);     /* at-exit ran on fault */
	munit_assert_int(s.saw_down, ==, 1);       /* sibling observed it */
	/* The recovery path passed FLT_REASON, but a contained crash is a
	 * crash: the DOWN's one int carries the signal. */
	munit_assert_int(s.reason, ==, SIGSEGV);
	return MUNIT_OK;
}

/* A contained fault in the app's own recovery frame reports SIGNAL with
 * the fault's signal, whatever code the recovery path exits with; a proc
 * that recovers and re-arms has left the recovery path, so a later
 * return is CLEAN. */
static void
uframe_child(void *arg)
{
	int how = (int)(intptr_t)arg;
	int sig = xtc_proc_recovery_arm();
	volatile uintptr_t addr = 0x10;
	if (sig == 0) {
		*(volatile int *)addr = 1; /* boom */
		return;
	}
	if (how == 0)
		(void)xtc_exit_self(sig); /* the documented way out */
	if (how == 1)
		(void)xtc_exit_self(0);
	/* how == 2: recover, re-arm, carry on, return normally. */
	if (xtc_proc_recovery_arm() != 0)
		(void)xtc_exit_self(99); /* not reached: no second fault */
}

static MunitResult
test_fault_user_frame_kind(const MunitParameter p[], void *d)
{
	struct down_case dc;
	(void)p;
	(void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#endif
#endif

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	memset(&dc, 0, sizeof dc);
	dc.fn = uframe_child;
	dc.arg = (void *)(intptr_t)0;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(dc.di.signal, ==, SIGSEGV);

	memset(&dc, 0, sizeof dc);
	dc.fn = uframe_child;
	dc.arg = (void *)(intptr_t)1;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(dc.di.signal, ==, SIGSEGV);

	memset(&dc, 0, sizeof dc);
	dc.fn = uframe_child;
	dc.arg = (void *)(intptr_t)2;
	down_case_run(&dc);
	munit_assert_int(dc.got, ==, 1);
	munit_assert_int(dc.di.kind, ==, XTC_DOWN_KIND_CLEAN);
	return MUNIT_OK;
}

/* Item 3: a fault BEFORE the app arms its own recovery frame must still
 * be contained and deliver a DOWN (the default frame auto-armed in
 * __proc_entry catches it).  The DOWN reason is the positive signal
 * number (SIGSEGV = 11), NOT swallowed and NOT escalated to a process
 * abort. */
static MunitResult
test_fault_early_contain(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct flt_state s = { 0, 0, 0, 0 };
	xtc_pid_t faulter, watcher;
	(void)p; (void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif

	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, flt_watcher, &s, NULL,
	    &watcher), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, flt_early_faulter, &s, NULL,
	    &faulter), ==, XTC_OK);
	munit_assert_int(xtc_send(watcher, &faulter, sizeof faulter),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	/* The key assertion: a DOWN arrived for the early fault (Item 3
	 * was: no DOWN at all).  Reason is the positive signal number. */
	munit_assert_int(s.saw_down, ==, 1);
	munit_assert_int(s.reason, ==, SIGSEGV);   /* 11 */
	return MUNIT_OK;
}

/* The guard keeps an alternate signal stack the thread already has: its
 * owner (ASan, a language runtime) unmaps it at thread exit, and ASan
 * aborts in UnsetAlternateSignalStack when it was replaced.  Through 2.2
 * the guard always installed its own.  A thread with none, or with one
 * too small for the handler, gets the guard's, which is unmapped when the
 * thread exits.  Runs under ASan too (no fault is raised), where thread
 * exit is the check. */
#if !defined(_WIN32)
static char alt_own[65536];
static void *alt_guards;    /* the stack the guard gave the thread */

static void *
alt_thread(void *arg)
{
	int have = *(int *)arg;
	stack_t ss, after;
	memset(&ss, 0, sizeof ss);
	if (have) {
		ss.ss_sp = alt_own;
		ss.ss_size = sizeof alt_own;
		if (sigaltstack(&ss, NULL) != 0)
			return (void *)1;
	}
	(void)sigaltstack(NULL, &ss);
	if (xtc_fault_guard_install() != XTC_OK ||
	    sigaltstack(NULL, &after) != 0)
		return (void *)2;
	if (have && (ss.ss_flags & SS_DISABLE) == 0 && after.ss_sp != ss.ss_sp)
		return (void *)3; /* replaced */
	alt_guards = after.ss_sp == ss.ss_sp ? NULL : after.ss_sp;
	if (alt_guards != NULL) {
		/* Out of use, then installed again: the same stack. */
		after.ss_flags = SS_DISABLE;
		(void)sigaltstack(&after, NULL);
		if (xtc_fault_guard_install() != XTC_OK ||
		    sigaltstack(NULL, &after) != 0 ||
		    after.ss_sp != alt_guards)
			return (void *)5;
	}
	if ((after.ss_flags & SS_DISABLE) != 0 || after.ss_size < 16384)
		return (void *)4; /* no usable stack */
	if (have) {
		ss.ss_flags = SS_DISABLE;
		(void)sigaltstack(&ss, NULL);
	}
	return NULL;
}

#if !(defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer))
/* A thread that ends in a signal handler on the guard's stack, where some
 * C libraries (musl) also run the destructor that frees that stack. */
static void
alt_exit(int sig)
{
	(void)sig;
	pthread_exit(&alt_guards);
}

static void *
alt_exit_thread(void *arg)
{
	struct sigaction sa;

	(void)arg;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = alt_exit;
	sa.sa_flags = SA_ONSTACK;
	if (xtc_fault_guard_install() != XTC_OK ||
	    sigaction(SIGUSR2, &sa, NULL) != 0)
		return (void *)1;
	(void)pthread_kill(pthread_self(), SIGUSR2);
	return (void *)2;            /* unreached */
}
#endif
#endif

static MunitResult
test_fault_guard_altstack(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	(void)p;
	(void)d;
	return MUNIT_SKIP; /* no sigaltstack; the VEH runs on the thread */
#else
	pthread_t t;
	void *res;
	int have;
	(void)p;
	(void)d;

	for (have = 0; have <= 1; have++) {
		munit_assert_int(pthread_create(&t, NULL, alt_thread, &have),
		    ==, 0);
		munit_assert_int(pthread_join(t, &res), ==, 0);
		munit_assert_ptr_null(res);
		/* msync fails with ENOMEM for memory that is not mapped. */
		if (alt_guards != NULL) {
			munit_assert_int(msync(alt_guards, 4096, MS_ASYNC), ==,
			    -1);
			munit_assert_int(errno, ==, ENOMEM);
		}
	}
#if !(defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer))
	/* A sanitizer has a stack of its own there, and a say in this. */
	munit_assert_int(pthread_create(&t, NULL, alt_exit_thread, NULL), ==,
	    0);
	munit_assert_int(pthread_join(t, &res), ==, 0);
	munit_assert_ptr_equal(res, &alt_guards);
	(void)signal(SIGUSR2, SIG_DFL);
#endif
	return MUNIT_OK;
#endif
}

/*
 * The library's thread-local storage is part of every thread of a program
 * that links it, and glibc takes it out of the thread's own stack: with
 * the guard's 64 KiB signal stack in it, pthread_create refused any stack
 * of 64 KiB or less, and each idle thread took 64 KiB more.
 */
#if defined(_WIN32)
static MunitResult
test_small_thread_stack(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	return MUNIT_SKIP;   /* thread-locals are not in the stack there */
}
#else
static void *
small_thread(void *arg)
{
	return arg;
}

static MunitResult
test_small_thread_stack(const MunitParameter p[], void *d)
{
	pthread_attr_t a;
	pthread_t t;
	size_t sz = 48 * 1024;
	(void)p;
	(void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;   /* the sanitizer has thread-locals of its own */
#endif
#if defined(XTC_TLS_BACKEND_WOLFSSL)
	return MUNIT_SKIP;   /* libwolfssl.so has 49 KiB of thread-locals */
#endif
	munit_assert_int(pthread_attr_init(&a), ==, 0);
	if (pthread_attr_setstacksize(&a, sz) != 0)
		return MUNIT_SKIP;   /* below this system's PTHREAD_STACK_MIN */
	munit_assert_int(pthread_create(&t, &a, small_thread, NULL), ==, 0);
	munit_assert_int(pthread_join(t, NULL), ==, 0);
	(void)pthread_attr_destroy(&a);
	return MUNIT_OK;
}
#endif

/*
 * ASan redzone cleanup after a contained fault (report 21.13(b)).
 *
 * siglongjmp out of the fault handler skips every frame between the
 * faulting one and the recovery frame, so those frames' locals keep
 * ASan's redzone poison and the next call on that stack inherits it.
 * davros saw a post-recovery call report a stack-buffer-overflow that
 * never happened (FreeBSD 15.1, clang 19).
 *
 * ASan's own siglongjmp interceptor cannot help: on POSIX it unpoisons
 * the sigaltstack and the THREAD's default stack, never a fiber's mmap'd
 * one -- and on FreeBSD, whose default stack is 512 MiB, it refuses
 * outright ("ASan is ignoring requested __asan_handle_no_return ...
 * False positive error reports may follow").
 *
 * The measurable property, asserted here: at the recovery landing point
 * the window the fault skipped (the faulting frame's locals through the
 * highest discarded frame's) carries NO poison.  Before the fix that
 * window held 133 bytes of it, on Linux/clang 18 and on FreeBSD
 * 15.1/clang 19 alike.
 *
 * ASan ONLY: the whole point is ASan's shadow, and the rest of the fault
 * cases skip under a sanitizer because it owns SIGSEGV.  This one works
 * because the fault is still contained by our guard -- ASan's handler
 * runs only for a fault the guard escalates.  detect_stack_use_after_
 * return must be off (test/m8 is run with it off; see the SKIP below),
 * otherwise the frames live on ASan's fake stacks, not the fiber's.
 */
#if (__has_feature(address_sanitizer) || defined(__SANITIZE_ADDRESS__)) && \
    !defined(_WIN32)
#include <sanitizer/asan_interface.h>

static volatile int rz_sink;
static char *rz_fault_lo;      /* lowest local of the faulting frame */
static char *rz_dead_hi;       /* just past the highest skipped local */
static void (*volatile rz_call)(void);

/* Through a volatile function pointer so the frames really nest: a
 * direct call at -O2 is inlined or tail-called away, and then there is
 * no skipped window to measure. */
static void
rz_leaf(void)
{
	char p3[7], p2[23], p1[61];
	volatile uintptr_t addr = 0x10;
	char *a = p3, *b = p2, *c = p1;

	memset(p3, 1, sizeof p3);
	memset(p2, 2, sizeof p2);
	memset(p1, 3, sizeof p1);
	rz_sink = p3[0] + p2[0] + p1[0];
	/* The lowest of this frame's own locals: the window to check starts
	 * at their redzones, which are what the skipped epilogue leaves
	 * poisoned.  The frame BASE sits above them and would miss it.
	 * Compared through pointers, since comparing the arrays themselves
	 * is a tautology to the compiler. */
	rz_fault_lo = a < b ? (a < c ? a : c) : (b < c ? b : c);
	*(volatile int *)addr = 1;     /* boom */
	rz_sink = p1[0];               /* unreached; defeats the tail call */
}

static void
rz_mid(void)
{
	char pad[48];
	memset(pad, 4, sizeof pad);
	rz_sink = pad[1];
	/* The top of the window the fault will skip: this frame is the
	 * highest one siglongjmp discards, so everything from the faulting
	 * frame's locals up to here is dead after recovery.  The LANDING
	 * frame's own locals and redzones sit above this and must stay
	 * poisoned, so they are deliberately outside the window. */
	rz_dead_hi = pad + sizeof pad;
	rz_call = rz_leaf;
	rz_call();
	rz_sink = pad[2];
}

struct rz_state { int recovered; long window; size_t poisoned; };

static void
rz_body(void *arg)
{
	struct rz_state *s = arg;
	int sig = xtc_proc_recovery_arm();

	if (sig != 0) {
		const char *p;

		s->recovered = 1;
		s->window = (long)(rz_dead_hi - rz_fault_lo);
		/* A sane window only; a nonsense one means the frames did
		 * not nest (or ASan put them on a fake stack) and the case
		 * proves nothing -- the assertion on window below fails. */
		if (rz_fault_lo < rz_dead_hi && s->window < (1 << 20))
			for (p = rz_fault_lo; p < rz_dead_hi; p++)
				if (__asan_address_is_poisoned((void *)p))
					s->poisoned++;
		return;
	}
	rz_call = rz_mid;
	rz_call();
}

static MunitResult
test_fault_recovery_unpoisons(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct rz_state s;
	(void)p;
	(void)d;

	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_fault_guard_install(), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rz_body, &s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(s.recovered, ==, 1);
	if (s.window <= 0 || s.window >= (1 << 20)) {
		/* The frames are on ASan's fake stacks
		 * (detect_stack_use_after_return=1), so the real fiber stack
		 * is not what the fault unwound and there is nothing here to
		 * measure. */
		munit_logf(MUNIT_LOG_WARNING, "skipping: implausible skipped "
		    "window %ld bytes (fake stacks on?)", s.window);
		return MUNIT_SKIP;
	}
	munit_logf(MUNIT_LOG_INFO, "skipped window %ld bytes, poisoned %zu",
	    s.window, s.poisoned);
	/* THE property: the stack the fault unwound past is clean. */
	munit_assert_size(s.poisoned, ==, 0);
	return MUNIT_OK;
}
#else
static MunitResult
test_fault_recovery_unpoisons(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	return MUNIT_SKIP;   /* nothing to check without ASan's shadow */
}
#endif

/* Escalate path: a fault INSIDE a critical section must NOT be
 * contained -- shared state may be torn -- so it takes the whole
 * process down.  Nor must one raised with a lock of the library's held,
 * in a callback documented to run under one or inside the allocator: the
 * lock would stay held and block the loop that next takes it.  Verified in
 * a forked child per case: the child arms a recovery frame and faults; the
 * parent confirms it died by SIGSEGV rather than recovering. */
enum { ESC_CRIT, ESC_VISIT, ESC_MALLOC, ESC_ALIGNED, ESC_LRWRITE, ESC_N };

static void
esc_fault(void)
{
	volatile uintptr_t addr = 0x10;
	*(volatile int *)addr = 1;
}

static int
esc_visit(xtc_pid_t pid, void *user)
{
	(void)pid;
	(void)user;
	esc_fault();
	return 0;
}

static void *
esc_malloc(size_t n)
{
	esc_fault();
	return malloc(n);
}

static void *
esc_aligned(size_t align, size_t n)
{
	(void)align;
	return esc_malloc(n);
}

static void
esc_faulter(void *arg)
{
	int how = *(int *)arg;
	struct __os_alloc_hook h;
	xtc_lrlock_t *lr = NULL;
	xtc_reg_t *reg = NULL;
	void *m;

	if (xtc_reg_create(&reg) != XTC_OK ||
	    xtc_reg_put(reg, "n", xtc_self(), NULL, 0) != XTC_OK ||
	    __os_alloc_get_hook(&h) != XTC_OK)
		_exit(95);
	if (xtc_proc_recovery_arm() != 0)
		_exit(99);     /* contained -- WRONG */
	switch (how) {
	case ESC_CRIT:
		xtc_proc_critical_enter();
		esc_fault();
		break;
	case ESC_VISIT:
		(void)xtc_reg_members(reg, "n", esc_visit, NULL);
		break;
	case ESC_MALLOC:
		h.malloc = esc_malloc;
		(void)__os_alloc_set_hook(&h);
		m = xtc_malloc(64);
		(void)m;
		break;
	case ESC_LRWRITE:
		if (xtc_lrlock_create(64, NULL, &lr) != XTC_OK)
			_exit(95);
		(void)xtc_lrlock_write_begin(lr);
		esc_fault();
		break;
	default:
		h.aligned = esc_aligned;
		(void)__os_alloc_set_hook(&h);
		m = xtc_aligned_alloc(64, 64);
		(void)m;
		break;
	}
	_exit(98);         /* survived the fault -- also wrong */
}

static MunitResult
test_fault_escalate(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	/* fork() has no Win32 equivalent, and the escalation contract is
	 * observed differently there: the SEH vectored handler returns
	 * EXCEPTION_CONTINUE_SEARCH so the process dies with
	 * 0xC0000005.  That half is verified by a dedicated driver on a
	 * Windows host (see KNOWN_ISSUES.md "Windows fault containment
	 * (SEH)"), not by this fork-based case.  Skipping ONLY this case
	 * lets the other ~40 test_proc cases -- including
	 * /selective_receive -- build and run under MSVC. */
	(void)p; (void)d;
	return MUNIT_SKIP;
#else
	pid_t pid;
	int st, how;
	(void)p; (void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif

	for (how = 0; how < ESC_N; how++) {
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0) {
			/* Child: a single-loop process.  Containment is armed
			 * but must be overridden. */
			xtc_loop_t *loop = NULL;
			xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
			xtc_pid_t fp;
			(void)xtc_fault_guard_install();
			if (xtc_loop_create(&loop) != XTC_OK) _exit(97);
			opts.name = "esc";
			if (xtc_proc_spawn(loop, esc_faulter, &how, &opts, &fp)
			    != XTC_OK) _exit(96);
			(void)xtc_loop_run(loop);
			_exit(0);     /* loop returned -> fault was contained */
		}
		munit_assert_int(waitpid(pid, &st, 0), ==, pid);
		munit_logf(MUNIT_LOG_INFO, "case %d: status %#x", how, st);
		/* The child must have been killed by the fault signal,
		 * proving that the fault escalated instead of being
		 * contained. */
		munit_assert_true(WIFSIGNALED(st));
		munit_assert_true(WTERMSIG(st) == SIGSEGV ||
		    WTERMSIG(st) == SIGBUS);
	}
	return MUNIT_OK;
#endif /* !_WIN32 */
}

/*
 * A proc's exit changes no thread's signal mask.
 *
 * The exit unwind was setjmp and longjmp, which save and restore the
 * signal mask on macOS, and macOS's longjmp restores it with sigprocmask,
 * which there sets the mask of EVERY thread.  A loop thread blocks nearly
 * every signal, so the first proc to end through xtc_exit_self or a kill
 * blocked them in the embedder's signal-handling thread as well: a
 * PostgreSQL postmaster stopped seeing SIGTERM.
 *
 * The main thread opens SIGTERM, as an embedder's signal thread would.  A
 * loop runs on a second thread that has every signal blocked, and one
 * proc ends on it, once for each way below (a contained fault is not one
 * of them).  Neither thread's mask may differ afterwards.  That much
 * tells the old unwind from the new one only where a restored mask
 * reaches other threads, which is macOS.  So the proc also opens SIGUSR2
 * before it ends, and a hook that runs after the unwind requires it to be
 * open still: an unwind that puts back the mask it saved at the proc's
 * entry fails that on every platform.
 *
 * Skipped on a macOS build whose fibers run on ucontext: there
 * swapcontext sets every thread's mask at each fiber switch, whatever the
 * exit does (docs/KNOWN_ISSUES.md).
 */
#if !defined(_WIN32)
enum {
	EM_RETURN,     /* the body returns */
	EM_EXIT0,      /* xtc_exit_self(0) */
	EM_EXIT7,      /* xtc_exit_self(7) */
	EM_KILL_SELF,  /* its own xtc_exit_pid, delivered at a recv */
	EM_KILLED,     /* another proc's xtc_exit_pid, while parked */
	EM_NWAYS
};

static xtc_pid_t g_em_victim;
static int g_em_usr2_blocked;   /* SIGUSR2 as the at-exit hook found it */

static uint64_t em_blocked(void);

/* Runs after the unwind, on the proc's stack: records whether the
 * SIGUSR2 its body opened is still open, then blocks it again so the
 * loop thread's mask ends as it began. */
static void
em_at_exit(void *arg)
{
	sigset_t u;

	(void)arg;
	g_em_usr2_blocked = (em_blocked() >> SIGUSR2) & 1;
	(void)sigemptyset(&u);
	(void)sigaddset(&u, SIGUSR2);
	(void)pthread_sigmask(SIG_BLOCK, &u, NULL);
}

static void
em_killer(void *arg)
{
	(void)arg;
	(void)xtc_exit_pid(g_em_victim, 9);
}

/* Opens SIGUSR2 on its thread, then ends the way *arg says. */
static void
em_body(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	sigset_t u;

	g_em_usr2_blocked = -1;
	(void)xtc_proc_at_exit(em_at_exit, NULL);
	(void)sigemptyset(&u);
	(void)sigaddset(&u, SIGUSR2);
	(void)pthread_sigmask(SIG_UNBLOCK, &u, NULL);
	switch (*(int *)arg) {
	case EM_EXIT0:
		(void)xtc_exit_self(0);
		break;
	case EM_EXIT7:
		(void)xtc_exit_self(7);
		break;
	case EM_KILL_SELF:
		(void)xtc_exit_pid(xtc_self(), 9);
		(void)xtc_recv(&m, &n, XTC_FOREVER);
		break;
	case EM_KILLED:
		(void)xtc_recv(&m, &n, XTC_FOREVER);
		break;
	default:
		break;
	}
}

/* The calling thread's blocked signals, one bit per signal 1..63. */
static uint64_t
em_blocked(void)
{
	sigset_t m;
	uint64_t w = 0;
	int sig;

	(void)sigemptyset(&m);
	(void)pthread_sigmask(SIG_BLOCK, NULL, &m);
	for (sig = 1; sig < 64; sig++)
		if (sigismember(&m, sig) == 1)
			w |= UINT64_C(1) << sig;
	return w;
}

/* One loop on the calling thread, with one proc that ends `way`. */
static int
em_run_loop(int way)
{
	xtc_loop_t *loop = NULL;
	int rc;

	if ((rc = xtc_loop_create(&loop)) != XTC_OK)
		return rc;
	rc = xtc_proc_spawn(loop, em_body, &way, NULL, &g_em_victim);
	if (rc == XTC_OK && way == EM_KILLED)
		rc = xtc_proc_spawn(loop, em_killer, NULL, NULL, NULL);
	if (rc == XTC_OK)
		rc = xtc_loop_run(loop);
	xtc_loop_destroy(loop);
	return rc;
}

struct em_run {
	int      way;
	int      rc;
	uint64_t before, after;   /* the loop thread's own mask */
};

static void *
em_loop_thread(void *arg)
{
	struct em_run *r = arg;
	sigset_t all;

	(void)sigfillset(&all);
	(void)pthread_sigmask(SIG_SETMASK, &all, NULL);
	/* A first loop opens the fault signals a fiber must be able to
	 * take on this thread; the mask after it is the one to keep. */
	r->rc = em_run_loop(EM_RETURN);
	r->before = em_blocked();
	if (r->rc == XTC_OK)
		r->rc = em_run_loop(r->way);
	r->after = em_blocked();
	return NULL;
}
#endif

static MunitResult
test_exit_keeps_signal_mask(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	(void)p;
	(void)d;
	return MUNIT_SKIP;   /* no signal mask */
#else
	sigset_t term, saved;
	struct em_run r;
	pthread_t t;
	uint64_t before;
	int way;
	(void)p;
	(void)d;

#if defined(__APPLE__) && !defined(XTC_CORO_FCTX)
	munit_log(MUNIT_LOG_WARNING, "skipping: this build switches fibers "
	    "with swapcontext, which on macOS sets every thread's signal "
	    "mask at each switch; the exit cannot be checked apart from it");
	return MUNIT_SKIP;
#endif
	(void)sigemptyset(&term);
	(void)sigaddset(&term, SIGTERM);
	munit_assert_int(pthread_sigmask(SIG_UNBLOCK, &term, &saved), ==, 0);
	before = em_blocked();
	munit_assert_uint64(before & (UINT64_C(1) << SIGTERM), ==, 0);
	for (way = 0; way < EM_NWAYS; way++) {
		memset(&r, 0, sizeof r);
		r.way = way;
		munit_assert_int(pthread_create(&t, NULL, em_loop_thread, &r),
		    ==, 0);
		munit_assert_int(pthread_join(t, NULL), ==, 0);
		munit_logf(MUNIT_LOG_INFO, "way %d: main %#llx -> %#llx, "
		    "loop thread %#llx -> %#llx", way,
		    (unsigned long long)before,
		    (unsigned long long)em_blocked(),
		    (unsigned long long)r.before, (unsigned long long)r.after);
		munit_assert_int(r.rc, ==, XTC_OK);
		/* The loop thread still blocks SIGTERM, and what it blocks
		 * did not change. */
		munit_assert_uint64(r.before & (UINT64_C(1) << SIGTERM), !=,
		    0);
		munit_assert_uint64(r.after, ==, r.before);
		/* The unwind put no saved mask back on its own thread. */
		munit_assert_int(g_em_usr2_blocked, ==, 0);
		/* THE property: SIGTERM is still open on this thread. */
		munit_assert_uint64(em_blocked(), ==, before);
	}
	(void)pthread_sigmask(SIG_SETMASK, &saved, NULL);
	return MUNIT_OK;
#endif
}

/*
 * A contained fault changes no other thread's signal mask, and leaves
 * its own thread as a later fault needs it.
 *
 * The recovery frame is sigsetjmp(buf, 1), and the fault handler used to
 * siglongjmp to it.  On macOS that restores the mask with sigprocmask,
 * into every thread, so a contained fault did what an exit did (see
 * /exit_keeps_signal_mask).  The handler there now returns instead, and
 * the fiber resumes in a landing that makes the jump.
 *
 * As in the exit test, the main thread opens SIGTERM and a loop runs on
 * a thread with every signal blocked.  One proc on it takes two contained
 * faults in a row on a frame it arms itself; a second takes one on the
 * frame every proc is given.  Required, on every platform:
 *   - neither thread's mask differs afterwards;
 *   - each recovery finds the thread's mask as it was when the frame was
 *     armed: the body opens SIGUSR2 between the arm and the fault, and it
 *     must be blocked again in the recovery path;
 *   - the fault signal is deliverable again (the second and third faults
 *     are contained, not fatal);
 *   - every fault's handler ran on the thread's alternate signal stack,
 *     and at each recovery the thread is off it again.  The thread gives
 *     the guard a stack of its own, painted, and looks for writes to it
 *     after each fault.  A jump out of the handler that restores no mask
 *     fails this on macOS: the kernel keeps the thread marked as on that
 *     stack, so the next fault's handler runs on the fiber's stack, which
 *     is the one a stack overflow has used up.
 *
 * Skipped under a sanitizer (it owns SIGSEGV) and on a macOS ucontext
 * build (the mask is lost at each fiber switch there).
 */
#if !defined(_WIN32)
#define FM_NREC 3   /* two on the proc's own frame, one on the default */

#define FM_PAINT 0xA5

struct fm_state {
	int      n;                 /* recoveries recorded */
	int      altused[FM_NREC];  /* the handler ran on the alternate stack */
	int      onstack[FM_NREC];  /* still on it at the recovery */
	int      usr2[FM_NREC];     /* SIGUSR2 blocked at the recovery */
	int      rc;
	uint64_t before, after;     /* the loop thread's own mask */
};

/* The loop thread's alternate signal stack.  The guard keeps a stack a
 * thread already has (/fault_guard_altstack), so the test can see who
 * wrote to it. */
static unsigned char fm_alt[65536];

/* Record, in a recovery path, what the fault left of the thread, and
 * paint the alternate stack again for the next fault. */
static void
fm_note(struct fm_state *s)
{
	stack_t ss;
	size_t i;

	if (s->n >= FM_NREC)
		return;
	for (i = 0; i < sizeof fm_alt && fm_alt[i] == FM_PAINT; i++)
		;
	s->altused[s->n] = i < sizeof fm_alt;
	memset(fm_alt, FM_PAINT, sizeof fm_alt);
	memset(&ss, 0, sizeof ss);
	s->onstack[s->n] = sigaltstack(NULL, &ss) != 0 ? -1 :
	    (ss.ss_flags & SS_ONSTACK) != 0;
	s->usr2[s->n] = (int)((em_blocked() >> SIGUSR2) & 1);
	s->n++;
}

/* Open SIGUSR2 on the calling thread, then write through a wild pointer. */
static void
fm_fault(void)
{
	volatile uintptr_t addr = 0x10;
	sigset_t u;

	(void)sigemptyset(&u);
	(void)sigaddset(&u, SIGUSR2);
	(void)pthread_sigmask(SIG_UNBLOCK, &u, NULL);
	*(volatile int *)addr = 1;     /* boom */
}

/* SIGUSR1, on the alternate stack: the fault it takes starts with the
 * thread already there. */
static void
fm_usr1(int sig)
{
	(void)sig;
	fm_fault();
}

/* Two contained faults on a frame the proc arms: each pass arms it
 * anew, and a recovery comes back to the arm.  The first is taken inside
 * a handler that runs on the alternate stack. */
static void
fm_own_frame(void *arg)
{
	struct fm_state *s = arg;
	struct sigaction sa;
	sigset_t u;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = fm_usr1;
	sa.sa_flags = SA_ONSTACK;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGUSR1, &sa, NULL);
	(void)sigemptyset(&u);
	(void)sigaddset(&u, SIGUSR1);
	while (s->n < 2) {
		if (xtc_proc_recovery_arm() != 0) {
			fm_note(s);
			continue;
		}
		if (s->n == 0) {
			(void)pthread_sigmask(SIG_UNBLOCK, &u, NULL);
			(void)raise(SIGUSR1);
		}
		fm_fault();
	}
}

static void
fm_at_exit(void *arg)
{
	fm_note(arg);
}

/* One contained fault on the frame __proc_entry arms: its recovery runs
 * the at-exit hooks. */
static void
fm_default_frame(void *arg)
{
	(void)xtc_proc_at_exit(fm_at_exit, arg);
	fm_fault();
}

static void *
fm_loop_thread(void *arg)
{
	struct fm_state *s = arg;
	xtc_loop_t *loop = NULL;
	sigset_t all;
	stack_t ss;

	(void)sigfillset(&all);
	(void)pthread_sigmask(SIG_SETMASK, &all, NULL);
	memset(fm_alt, FM_PAINT, sizeof fm_alt);
	memset(&ss, 0, sizeof ss);
	ss.ss_sp = fm_alt;
	ss.ss_size = sizeof fm_alt;
	s->rc = sigaltstack(&ss, NULL) == 0 ? xtc_fault_guard_install() :
	    XTC_E_INTERNAL;
	/* As in em_loop_thread: the mask after a first loop is the one
	 * to keep. */
	if (s->rc == XTC_OK)
		s->rc = em_run_loop(EM_RETURN);
	s->before = em_blocked();
	if (s->rc == XTC_OK)
		s->rc = xtc_loop_create(&loop);
	if (s->rc == XTC_OK) {
		s->rc = xtc_proc_spawn(loop, fm_own_frame, s, NULL, NULL);
		if (s->rc == XTC_OK)
			s->rc = xtc_proc_spawn(loop, fm_default_frame, s,
			    NULL, NULL);
		if (s->rc == XTC_OK)
			s->rc = xtc_loop_run(loop);
		xtc_loop_destroy(loop);
	}
	s->after = em_blocked();
	ss.ss_flags = SS_DISABLE;
	(void)sigaltstack(&ss, NULL);
	return NULL;
}
#endif

static MunitResult
test_fault_keeps_signal_mask(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	(void)p;
	(void)d;
	return MUNIT_SKIP;   /* no signal mask */
#else
	sigset_t term, saved;
	struct fm_state s;
	pthread_t t;
	uint64_t before;
	int i;
	(void)p;
	(void)d;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;   /* the sanitizer owns SIGSEGV */
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#  endif
#endif
#if defined(__APPLE__) && !defined(XTC_CORO_FCTX)
	munit_log(MUNIT_LOG_WARNING, "skipping: this build switches fibers "
	    "with swapcontext, which on macOS sets every thread's signal "
	    "mask at each switch; the fault cannot be checked apart from it");
	return MUNIT_SKIP;
#endif
	memset(&s, 0, sizeof s);
	for (i = 0; i < FM_NREC; i++)
		s.altused[i] = s.onstack[i] = s.usr2[i] = -1;
	(void)sigemptyset(&term);
	(void)sigaddset(&term, SIGTERM);
	munit_assert_int(pthread_sigmask(SIG_UNBLOCK, &term, &saved), ==, 0);
	before = em_blocked();
	munit_assert_int(pthread_create(&t, NULL, fm_loop_thread, &s), ==, 0);
	munit_assert_int(pthread_join(t, NULL), ==, 0);
	munit_logf(MUNIT_LOG_INFO, "main %#llx -> %#llx, loop thread %#llx "
	    "-> %#llx; %d recoveries: handler on the alternate stack %d %d "
	    "%d, still on it %d %d %d, SIGUSR2 blocked %d %d %d",
	    (unsigned long long)before, (unsigned long long)em_blocked(),
	    (unsigned long long)s.before, (unsigned long long)s.after, s.n,
	    s.altused[0], s.altused[1], s.altused[2],
	    s.onstack[0], s.onstack[1], s.onstack[2],
	    s.usr2[0], s.usr2[1], s.usr2[2]);
	munit_assert_int(s.rc, ==, XTC_OK);
	/* All three faults were contained. */
	munit_assert_int(s.n, ==, FM_NREC);
	for (i = 0; i < FM_NREC; i++) {
		/* The fault's handler ran on the alternate stack. */
		munit_assert_int(s.altused[i], ==, 1);
		/* The thread has left it: the next handler can use it. */
		munit_assert_int(s.onstack[i], ==, 0);
		/* The mask is the one the frame was armed under. */
		munit_assert_int(s.usr2[i], ==, 1);
	}
	/* The loop thread's mask is what it was. */
	munit_assert_uint64(s.after, ==, s.before);
	/* THE property: SIGTERM is still open on this thread. */
	munit_assert_uint64(em_blocked(), ==, before);
	(void)pthread_sigmask(SIG_SETMASK, &saved, NULL);
	return MUNIT_OK;
#endif
}

/*
 * At-exit hooks run LIFO on a normal proc exit, and the proc's exit is not
 * reported until they have run.  So a link, a spawn_link, and a monitor
 * made while one runs are all reported, after its last message and with
 * the real exit code.
 */
#define ATX_CODE 7
static int g_atx_order;
static int g_atx_a, g_atx_b, g_atx_link, g_atx_spawn;
static xtc_loop_t *g_atx_loop;
static xtc_pid_t   g_atx_peer, g_atx_self;
static char        g_atx_got[2][16];    /* what each process was told */

/* Record messages until one says that the exiting process is down: 'l' the
 * callback's last message, 'E' its EXIT, 'D' its DOWN, '?' a wrong one. */
static void
atx_listen(char *got, char until)
{
	xtc_down_info_t di;
	void *m;
	size_t n, i = strlen(got);

	while (i < 15 && (i == 0 || got[i - 1] != until) &&
	    xtc_recv(&m, &n, 2000LL * 1000 * 1000) == XTC_OK) {
		di = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
		if (xtc_down_info(m, n, &di) != XTC_OK)
			got[i] = 'l';
		else if (!xtc_pid_eq(di.pid, g_atx_self) ||
		    di.kind != XTC_DOWN_KIND_EXIT || di.reason != ATX_CODE)
			got[i] = '?';
		else
			got[i] = di.ref == 0 ? 'E' : 'D';
		i++;
		xtc_free(m);
	}
}
static void
atx_child(void *arg)
{
	(void)arg;
	(void)xtc_proc_trap_exit(1);
	atx_listen(g_atx_got[1], 'E');
}
static void
atx_a(void *u)
{
	(void)u;
	g_atx_a = ++g_atx_order;
}
static void
atx_b(void *u)
{
	(void)u;
	g_atx_link = xtc_link(g_atx_peer);
	g_atx_spawn = xtc_proc_spawn_link(g_atx_loop, atx_child, NULL, NULL,
	    NULL);
	g_atx_b = ++g_atx_order;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);   /* the peer monitors us */
	(void)xtc_send(g_atx_peer, "last", 4);
}
static void
atx_peer(void *arg)
{
	(void)arg;
	(void)xtc_proc_trap_exit(1);
	while (g_atx_b == 0)
		(void)xtc_proc_sleep(1000 * 1000);
	munit_assert_int(xtc_monitor(g_atx_self, NULL), ==, XTC_OK);
	atx_listen(g_atx_got[0], 'D');
}
static void
atx_proc(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_proc_at_exit(atx_a, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_at_exit(atx_b, NULL), ==, XTC_OK);
	(void)xtc_exit_self(ATX_CODE);
}

static MunitResult
test_proc_at_exit(const MunitParameter p[], void *d)
{
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	(void)p; (void)d;
	g_atx_order = g_atx_a = g_atx_b = 0;
	memset(g_atx_got, 0, sizeof g_atx_got);
	munit_assert_int(xtc_loop_create(&g_atx_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_atx_loop, atx_peer, NULL, NULL,
	    &g_atx_peer), ==, XTC_OK);
	opts.name = "atx";
	munit_assert_int(xtc_proc_spawn(g_atx_loop, atx_proc, NULL, &opts,
	    &g_atx_self), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_atx_loop), ==, XTC_OK);
	xtc_loop_destroy(g_atx_loop);
	/* Both ran; LIFO -> b (registered second) ran first. */
	munit_assert_int(g_atx_b, ==, 1);
	munit_assert_int(g_atx_a, ==, 2);
	munit_assert_int(g_atx_link, ==, XTC_OK);
	munit_assert_int(g_atx_spawn, ==, XTC_OK);
	munit_assert_string_equal(g_atx_got[0], "lED");
	munit_assert_string_equal(g_atx_got[1], "E");
	return MUNIT_OK;
}

/*
 * [A1] More than 65,536 live procs on ONE loop, each reachable by its pid.
 *
 * Through 1.x, xtc_pid_t.local_id was 16 bits: a loop held at most 65,536
 * live procs and xtc_proc_spawn refused the next with XTC_E_RESOURCE
 * (before that refusal existed, slot 65,536 truncated to 0 and handed out
 * a pid identical to a live one).  2.0 widens local_id to 32 bits.
 *
 * Spawn A1_PROBE_TARGET (100,000) procs that park in xtc_recv; then send
 * proc i its own index and have it check the message names itself -- a
 * pid aliasing another live proc (a truncated slot) delivers to the wrong
 * proc and the check fails.  Every cap that could stop the spawns earlier
 * is raised.  Each fiber stack is two mappings (stack + guard), so the
 * stock vm.max_map_count (65,530) stops a process near 32 K fibers: that
 * surfaces as XTC_E_NOMEM and the test then SKIPs, naming the knob.
 * 16 KiB stacks keep the run near 2 GB of address space and ~1 GB RSS.
 */
#define A1_PROBE_TARGET 100000
static int g_a1_ok, g_a1_bad;
static void
a1_parker(void *arg)
{
	void *m = NULL;
	size_t sz = 0;
	uint32_t want = (uint32_t)(uintptr_t)arg, got;

	if (xtc_recv(&m, &sz, -1) != XTC_OK || sz != sizeof got) {
		xtc_atomic_fetch_add_i32(&g_a1_bad, 1, xtc_mo_seq_cst);
		xtc_free(m);
		return;
	}
	memcpy(&got, m, sizeof got);
	xtc_free(m);
	xtc_atomic_fetch_add_i32(got == want ? &g_a1_ok : &g_a1_bad, 1,
	    xtc_mo_seq_cst);
}

static MunitResult
test_pid_local_id_ceiling(const MunitParameter p[], void *d)
{
	xtc_loop_t *lp = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t *pids;
	struct xtc_res *res;
	size_t old_stack = xtc_runtime_get_stack_size();
	uint32_t i, n = 0, max_local = 0;
	int rc = XTC_OK;
	(void)p; (void)d;

	/* 100,000 fiber stacks: more mappings than valgrind tracks. */
	if (getenv("XTC_UNDER_VALGRIND") != NULL)
		return MUNIT_SKIP;
	xtc_atomic_store_i32(&g_a1_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_a1_bad, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_runtime_set_stack_size(16 * 1024), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&lp), ==, XTC_OK);
	res = xtc_loop_res(lp);
	munit_assert_ptr_not_null(res);
	xtc_res_set_cap(res, XTC_RES_TASKS,      2 * A1_PROBE_TARGET);
	xtc_res_set_cap(res, XTC_RES_FDS,        2 * A1_PROBE_TARGET);
	xtc_res_set_cap(res, XTC_RES_INBOX_MSGS, 2 * A1_PROBE_TARGET);
	xtc_res_set_cap(res, XTC_RES_MEM_BYTES,  16LL * 1024 * 1024 * 1024);

	pids = calloc(A1_PROBE_TARGET, sizeof *pids);
	munit_assert_ptr_not_null(pids);
	o.name = "a1";
	for (i = 0; i < A1_PROBE_TARGET; i++) {
		rc = xtc_proc_spawn(lp, a1_parker, (void *)(uintptr_t)i, &o,
		    &pids[i]);
		if (rc != XTC_OK)
			break;
		if (pids[i].local_id > max_local)
			max_local = pids[i].local_id;
		n = i + 1;
	}
	if (rc == XTC_E_NOMEM && n < A1_PROBE_TARGET) {
		munit_logf(MUNIT_LOG_INFO, "host mapping limit hit at %u procs "
		    "(raise vm.max_map_count to run this test)", n);
		/* Release the spawned procs before skipping.  Not with a
		 * message: at the memory limit that hit the spawn, a send can
		 * fail too (XTC_E_NOMEM for the envelope), and a proc whose
		 * wake was refused stays parked in xtc_recv -- the loop then
		 * never drains and the test hung (OmniOS, where the limit is
		 * address space at ~65,500 procs).  A kill needs no envelope. */
		for (i = 0; i < n; i++)
			(void)xtc_exit_pid(pids[i], 1);
		(void)xtc_loop_run(lp);
		xtc_loop_destroy(lp);
		(void)xtc_runtime_set_stack_size(old_stack);
		free(pids);
		return MUNIT_SKIP;
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_uint32(n, ==, A1_PROBE_TARGET);
	munit_assert_uint32(max_local, >=, 65536);   /* past the 1.x ceiling */

	/* Every pid reaches exactly its own proc. */
	for (i = 0; i < n; i++)
		munit_assert_int(xtc_send(pids[i], &i, sizeof i), ==, XTC_OK);
	(void)xtc_loop_run(lp);
	munit_assert_int(xtc_atomic_load_i32(&g_a1_bad, xtc_mo_seq_cst), ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_a1_ok, xtc_mo_seq_cst), ==,
	    (int)n);
	xtc_loop_destroy(lp);
	(void)xtc_runtime_set_stack_size(old_stack);
	free(pids);
	return MUNIT_OK;
}


/*
 * [A2] A pid held across 2^32 reuses of its slot never names the new
 * occupant.
 *
 * A slot's generation is bumped on every hand-out, and a pid is stale
 * when its gen differs from the slot's.  Through 1.x gen was 32 bits:
 * the slot of a churning server (LIFO free list, so ONE slot takes every
 * spawn) wrapped after 2^32 reuses -- 72 minutes at 1M spawns/s -- and a
 * pid kept that long (a cached worker, a registry entry, a mailbox
 * `from`) then named whatever ran in the slot.  2.0's gen is 64 bits.
 *
 * Proc A runs and exits; the test seam advances A's free slot by
 * 2^32 - 1 generations; proc B then takes the slot (gen = A's + 2^32).
 * With a 32-bit gen B's pid equals A's and a send to A's stale pid lands
 * in B's mailbox; with 64 bits the pids differ, the send is refused
 * (XTC_E_INVAL) and B's mailbox stays empty.
 */
static int g_a2_got;
static void a2_exits(void *arg) { (void)arg; }
static void
a2_occupant(void *arg)
{
	void *m = NULL;
	size_t sz = 0;
	(void)arg;
	if (xtc_recv(&m, &sz, 0) == XTC_OK) {
		xtc_atomic_store_i32(&g_a2_got, 1, xtc_mo_seq_cst);
		xtc_free(m);
	}
}

static MunitResult
test_pid_gen_no_wrap(const MunitParameter p[], void *d)
{
	xtc_loop_t *lp = NULL;
	xtc_pid_t a, b;
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_a2_got, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&lp), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(lp, a2_exits, NULL, NULL, &a), ==,
	    XTC_OK);
	(void)xtc_loop_run(lp);                       /* A runs and exits */
	munit_assert_int(__xtc_proc_slot_gen_set(lp, a.local_id,
	    (uint64_t)a.gen + 0xFFFFFFFFull), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(lp, a2_occupant, NULL, NULL, &b), ==,
	    XTC_OK);
	munit_assert_uint32(b.local_id, ==, a.local_id);   /* same slot */
	munit_assert_uint64(b.gen, ==, (uint64_t)a.gen + 0x100000000ull);
	munit_assert_false(xtc_pid_eq(a, b));
	munit_assert_int(xtc_send(a, "x", 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_proc_info(a, &info), !=, XTC_OK);
	(void)xtc_loop_run(lp);
	munit_assert_int(xtc_atomic_load_i32(&g_a2_got, xtc_mo_seq_cst), ==, 0);
	xtc_loop_destroy(lp);
	return MUNIT_OK;
}


/* ---- xtc_cancel_poll: a cancellation window inside a masked region ---
 *
 * xtc_uncancelable(body) defers a kill so a masked region can finish its
 * bookkeeping.  Sometimes a long masked region wants to CHECK for a
 * pending cancellation at a safe point without abandoning the mask
 * wholesale -- that is xtc_cancel_poll(body, ud): it drops mask_depth to
 * 0 for the duration of `body`, drains any deferred kill (so the fiber
 * may not return), then restores the previous depth.
 *
 * It is public and man-paged and had NO test: the whole
 * save/zero/drain/restore sequence in proc.c was unexecuted.  This
 * covers both shapes -- polling with nothing pending (must run the body
 * and restore the mask), and polling with a kill already deferred (must
 * honor it, so the code after the poll never runs).
 */
static int g_cp_body_ran;
static int g_cp_after_poll_ran;
static int g_cp_finalizer_ran;
static int g_cp_nopending_ok;

static int
cp_poll_body(void *ud)
{
	(void)ud;
	xtc_atomic_fetch_add_i32(&g_cp_body_ran, 1, xtc_mo_seq_cst);
	return 7;
}

/* Masked region that polls with NOTHING pending: the body runs, the
 * return value passes through, and the mask is still in force after. */
static int
cp_nothing_pending(void *ud)
{
	(void)ud;
	if (xtc_cancel_poll(cp_poll_body, NULL) == 7)
		xtc_atomic_fetch_add_i32(&g_cp_nopending_ok, 1, xtc_mo_seq_cst);
	/* Still masked here: a kill arriving now must not tear us down
	 * before we record that we got this far. */
	xtc_atomic_fetch_add_i32(&g_cp_after_poll_ran, 1, xtc_mo_seq_cst);
	return 0;
}

static void
cp_proc_nothing(void *arg)
{
	(void)arg;
	(void)xtc_uncancelable(cp_nothing_pending, NULL);
}

/* Masked region that polls AFTER a kill has been deferred: the poll must
 * honor the kill, so the statement after it never executes -- while the
 * at-exit finalizer still runs (the A1+A2 guarantee). */
static int
cp_kill_pending(void *ud)
{
	void  *m = NULL;
	size_t sz = 0;
	(void)ud;
	/*
	 * Kill ourselves while masked.  xtc_exit_pid only LATCHES into
	 * kill_pending; it becomes mask_deferred when a DELIVERY POINT
	 * observes it while masked -- so poll a delivery point (a
	 * zero-timeout recv) to move it into the deferred latch.  Only then
	 * does xtc_cancel_poll's drain have something to honor.
	 */
	(void)xtc_exit_pid(xtc_self(), 42);
	(void)xtc_recv(&m, &sz, 0);   /* delivery point: defers the kill */
	xtc_free(m);
	(void)xtc_cancel_poll(cp_poll_body, NULL);
	/* Unreachable: the poll unmasked and drained the deferred kill. */
	xtc_atomic_fetch_add_i32(&g_cp_after_poll_ran, 100, xtc_mo_seq_cst);
	return 0;
}

static void
cp_finalizer(void *ud)
{
	(void)ud;
	xtc_atomic_fetch_add_i32(&g_cp_finalizer_ran, 1, xtc_mo_seq_cst);
}

static void
cp_proc_killed(void *arg)
{
	(void)arg;
	(void)xtc_proc_at_exit(cp_finalizer, NULL);
	(void)xtc_uncancelable(cp_kill_pending, NULL);
}

static MunitResult
test_cancel_poll(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_cp_body_ran, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_cp_after_poll_ran, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_cp_finalizer_ran, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_cp_nopending_ok, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "cp-none";
	munit_assert_int(xtc_proc_spawn(loop, cp_proc_nothing, NULL, &opts,
	    &pid), ==, XTC_OK);
	opts.name = "cp-kill";
	munit_assert_int(xtc_proc_spawn(loop, cp_proc_killed, NULL, &opts,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Only the nothing-pending proc reaches the poll body: the killed
	 * proc is torn down by the drain INSIDE xtc_cancel_poll, before it
	 * ever calls the body. */
	munit_assert_int(xtc_atomic_load_i32(&g_cp_body_ran, xtc_mo_seq_cst),
	    ==, 1);
	/* Nothing-pending: the body's value passed through and the code
	 * after the poll still ran (mask restored, not abandoned). */
	munit_assert_int(xtc_atomic_load_i32(&g_cp_nopending_ok,
	                     xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_cp_after_poll_ran,
	                     xtc_mo_seq_cst),
	    ==, 1);
	/* Kill-pending: the poll honored the deferred kill, so the +100
	 * after it never ran -- and the finalizer still did. */
	munit_assert_int(xtc_atomic_load_i32(&g_cp_finalizer_ran,
	                     xtc_mo_seq_cst),
	    ==, 1);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- xtc_exit_pid_timeout: report WHICH way a kill went ------------
 *
 * xtc_exit_pid is fire-and-forget -- XTC_OK means "flag set", never
 * "kill landed".  A supervisor could not tell a fiber that is unwinding
 * from one wedged inside xtc_uncancelable(), where the kill is deferred
 * with no bound.  (Reported by the PostgreSQL-on-libxtc integration:
 * pg_ctl -m immediate could not distinguish the two and had to guess
 * after a fixed 5s.)
 *
 * All three statuses are covered, because the DEFERRED one is the whole
 * point and a test that only proved DELIVERED would be the vacuous
 * half: a bug that reported DELIVERED unconditionally would pass it.
 */
static int g_kd_masked_entered;
static int g_kd_release_mask;

/* A fiber that parks forever WITHOUT a mask: killable, so a kill must
 * be reported DELIVERED. */
static void
kd_proc_killable(void *arg)
{
	void  *m = NULL;
	size_t sz = 0;
	(void)arg;
	/* Infinite recv: a delivery point, so the kill fires here. */
	(void)xtc_recv(&m, &sz, -1);
	xtc_free(m);
}

/* The wedged shape: a masked region that never finishes on its own.
 * This is the PostgreSQL case -- a fiber stuck INSIDE the critical
 * section, where masking makes cancellation safe but cannot make the
 * stuck section killable.  It leaves only when the test says so, so the
 * suite cannot hang if the reporting is wrong. */
static int
kd_masked_body(void *ud)
{
	void  *m = NULL;
	size_t sz = 0;
	(void)ud;
	xtc_atomic_store_i32(&g_kd_masked_entered, 1, xtc_mo_seq_cst);
	/* Park at delivery points while masked: each one OBSERVES a pending
	 * kill and latches it into mask_deferred (which is exactly what
	 * xtc_exit_pid_timeout reports as DEFERRED), without unwinding. */
	while (!xtc_atomic_load_i32(&g_kd_release_mask, xtc_mo_seq_cst)) {
		(void)xtc_recv(&m, &sz, 1000000);   /* 1ms */
		xtc_free(m);
		m = NULL;
	}
	return 0;
}

static void
kd_proc_wedged(void *arg)
{
	(void)arg;
	(void)xtc_uncancelable(kd_masked_body, NULL);
}

/* The supervisor fiber: drives the kills and checks the reports. */
struct kd_targets {
	xtc_pid_t killable;
	xtc_pid_t wedged;
	int delivered_ok;
	int deferred_ok;
	int selfkill_rejected;
	int dead_ok;
	int mask_seen;
};

static void
kd_proc_supervisor(void *arg)
{
	struct kd_targets *t = arg;
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	int status = -1;

	/* Killing yourself is xtc_exit_self, not this. */
	if (xtc_exit_pid_timeout(xtc_self(), 1, 0, &status) == XTC_E_INVAL)
		xtc_atomic_store_i32(&t->selfkill_rejected, 1, xtc_mo_seq_cst);

	/* Wait for the wedged fiber to actually be inside its mask, so the
	 * DEFERRED assertion tests the mask and not a startup race. */
	while (!xtc_atomic_load_i32(&g_kd_masked_entered, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(200000);

	/* (1) An unmasked fiber parked at a delivery point: DELIVERED.
	 * XTC_FOREVER waits for it (through 2.7 a negative timeout checked
	 * once and reported TIMEOUT). */
	status = -1;
	if (xtc_exit_pid_timeout(t->killable, 9, XTC_FOREVER, &status) ==
	    XTC_OK && status == XTC_KILL_DELIVERED)
		xtc_atomic_store_i32(&t->delivered_ok, 1, xtc_mo_seq_cst);

	/* (2) The wedged fiber: masked with the kill latched => DEFERRED.
	 * A short deadline is enough BECAUSE the report does not wait it
	 * out -- once the mask is observed holding a latched kill, waiting
	 * longer cannot change the answer. */
	status = -1;
	if (xtc_exit_pid_timeout(t->wedged, 9, 500000000LL, &status) ==
	    XTC_OK && status == XTC_KILL_DEFERRED)
		xtc_atomic_store_i32(&t->deferred_ok, 1, xtc_mo_seq_cst);

	/* (3) The same state is visible to a supervisor through inspection
	 * (item 2 of the request): "is it stuck in a critical section?" */
	if (xtc_proc_info(t->wedged, &info) == XTC_OK &&
	    info.mask_depth > 0 && info.mask_deferred != 0)
		xtc_atomic_store_i32(&t->mask_seen, 1, xtc_mo_seq_cst);

	/* (4) Already-dead target reports DELIVERED, not an error: that IS
	 * the outcome the caller asked for. */
	status = -1;
	if (xtc_exit_pid_timeout(t->killable, 9, 0, &status) == XTC_OK &&
	    status == XTC_KILL_DELIVERED)
		xtc_atomic_store_i32(&t->dead_ok, 1, xtc_mo_seq_cst);

	/* Let the wedged fiber leave its mask; the latched kill fires as the
	 * mask drops, so the loop drains rather than hanging. */
	xtc_atomic_store_i32(&g_kd_release_mask, 1, xtc_mo_seq_cst);
}

static MunitResult
test_exit_pid_deadline(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct kd_targets t;
	xtc_pid_t sup;
	(void)p; (void)d;

	memset(&t, 0, sizeof t);
	xtc_atomic_store_i32(&g_kd_masked_entered, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_kd_release_mask, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "kd-killable";
	munit_assert_int(xtc_proc_spawn(loop, kd_proc_killable, NULL, &opts,
	    &t.killable), ==, XTC_OK);
	opts.name = "kd-wedged";
	munit_assert_int(xtc_proc_spawn(loop, kd_proc_wedged, NULL, &opts,
	    &t.wedged), ==, XTC_OK);
	opts.name = "kd-sup";
	munit_assert_int(xtc_proc_spawn(loop, kd_proc_supervisor, &t, &opts,
	    &sup), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&t.selfkill_rejected,
	                     xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&t.delivered_ok, xtc_mo_seq_cst),
	    ==, 1);
	/* The one that matters: a wedged critical section is REPORTED as
	 * such instead of silently swallowing the kill. */
	munit_assert_int(xtc_atomic_load_i32(&t.deferred_ok, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&t.mask_seen, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&t.dead_ok, xtc_mo_seq_cst), ==,
	    1);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- xtc_mask_enter / xtc_mask_leave: the paired mask -------------
 *
 * The callback-free form for macro-pair bridges (PostgreSQL's
 * START_CRIT_SECTION / END_CRIT_SECTION).  Asserts the property the
 * consumer said it would build on: a fiber BETWEEN enter and leave
 * reports mask_depth > 0 and xtc_exit_pid_timeout returns
 * XTC_KILL_DEFERRED, while the same kill OUTSIDE the pair is DELIVERED.
 * That is what turns "never killed mid-mutation" from a documented hope
 * into a mechanically-checkable invariant.
 */
static xtc_pid_t   g_mk_worker;
static int g_mk_in_mask;       /* worker is between enter and leave */
static int g_mk_release;       /* supervisor tells worker to leave */
static int g_mk_reached_after; /* code after the deferred kill ran? */
static int g_mk_finalizer_ran;

static void
mk_finalizer(void *ud)
{
	(void)ud;
	xtc_atomic_fetch_add_i32(&g_mk_finalizer_ran, 1, xtc_mo_seq_cst);
}

static void
mk_worker_proc(void *arg)
{
	void  *m = NULL;
	size_t sz = 0;
	(void)arg;
	(void)xtc_proc_at_exit(mk_finalizer, NULL);

	/* Straight-line masked region -- exactly the shape a
	 * START_CRIT_SECTION() macro bridge produces: enter, then arbitrary
	 * code with its own control flow, then leave.  No callback body. */
	munit_assert_int(xtc_mask_enter(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_mk_in_mask, 1, xtc_mo_seq_cst);

	/* Park at delivery points while masked so the supervisor's kill is
	 * OBSERVED and latched (mask_deferred) rather than unwinding here. */
	while (!xtc_atomic_load_i32(&g_mk_release, xtc_mo_seq_cst)) {
		(void)xtc_recv(&m, &sz, 1000000);   /* 1ms */
		xtc_free(m);
		m = NULL;
	}

	xtc_atomic_store_i32(&g_mk_in_mask, 0, xtc_mo_seq_cst);
	/* Leaving drops the mask to 0 and honors the latched kill: this call
	 * does NOT return, so the line below must never run. */
	(void)xtc_mask_leave();
	xtc_atomic_fetch_add_i32(&g_mk_reached_after, 1,
	    xtc_mo_seq_cst); /* must stay 0 */
}

struct mk_sup {
	int deferred_ok; /* kill inside the mask -> DEFERRED */
	int mask_seen;   /* xtc_proc_info shows mask_depth > 0 */
};

static void
mk_sup_proc(void *arg)
{
	struct mk_sup *s = arg;
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	int status = -1;

	while (!xtc_atomic_load_i32(&g_mk_in_mask, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(200000);

	/* A supervisor can SEE the fiber is inside a critical section... */
	if (xtc_proc_info(g_mk_worker, &info) == XTC_OK &&
	    info.mask_depth > 0)
		xtc_atomic_store_i32(&s->mask_seen, 1, xtc_mo_seq_cst);

	/* ...and a kill aimed at it is DEFERRED, not delivered, because the
	 * paired mask defers exactly like xtc_uncancelable() would. */
	if (xtc_exit_pid_timeout(g_mk_worker, 42, 500000000LL, &status) ==
	    XTC_OK && status == XTC_KILL_DEFERRED)
		xtc_atomic_store_i32(&s->deferred_ok, 1, xtc_mo_seq_cst);

	/* Release: the latched kill fires as the mask drops in leave(). */
	xtc_atomic_store_i32(&g_mk_release, 1, xtc_mo_seq_cst);
}

static MunitResult
test_mask_enter_leave(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct mk_sup s;
	xtc_pid_t sup;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	xtc_atomic_store_i32(&g_mk_in_mask, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mk_release, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mk_reached_after, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mk_finalizer_ran, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "mk-worker";
	munit_assert_int(xtc_proc_spawn(loop, mk_worker_proc, NULL, &opts,
	    &g_mk_worker), ==, XTC_OK);
	opts.name = "mk-sup";
	munit_assert_int(xtc_proc_spawn(loop, mk_sup_proc, &s, &opts, &sup),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Inside the pair: visible as masked, and the kill was deferred. */
	munit_assert_int(xtc_atomic_load_i32(&s.mask_seen, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&s.deferred_ok, xtc_mo_seq_cst),
	    ==, 1);
	/* leave() honored the deferred kill, so the line after it never ran,
	 * while the at-exit finalizer still did (the A1+A2 guarantee). */
	munit_assert_int(xtc_atomic_load_i32(&g_mk_reached_after,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_mk_finalizer_ran,
	                     xtc_mo_seq_cst),
	    ==, 1);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* enter/leave NEST: N enters need N leaves, only the outermost unwinds;
 * and off a proc both return XTC_E_INVAL (so a bridge macro can ignore
 * the return).  A pure-logic check, no kill involved. */
static int g_mkn_after_inner, g_mkn_after_outer;

static void
mkn_proc(void *arg)
{
	(void)arg;
	/* Depth 2, then a self-kill latched at a delivery point. */
	(void)xtc_mask_enter();
	(void)xtc_mask_enter();
	{
		void *m = NULL; size_t sz = 0;
		(void)xtc_exit_pid(xtc_self(), 7);
		(void)xtc_recv(&m, &sz, 0);   /* delivery point: defers it */
		xtc_free(m);
	}
	(void)xtc_mask_leave();                 /* depth 2->1: must NOT unwind */
	xtc_atomic_fetch_add_i32(&g_mkn_after_inner, 1,
	    xtc_mo_seq_cst);                    /* must reach here (== 1) */
	(void)xtc_mask_leave();                 /* depth 1->0: honors the kill */
	xtc_atomic_fetch_add_i32(&g_mkn_after_outer, 1,
	    xtc_mo_seq_cst); /* must NOT reach here (== 0) */
}

static MunitResult
test_mask_nesting(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	(void)p; (void)d;

	/* Off a proc: both reject cleanly. */
	munit_assert_int(xtc_mask_enter(), ==, XTC_E_STATE);
	munit_assert_int(xtc_mask_leave(), ==, XTC_E_STATE);

	xtc_atomic_store_i32(&g_mkn_after_inner, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mkn_after_outer, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "mkn";
	munit_assert_int(xtc_proc_spawn(loop, mkn_proc, NULL, &opts, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* The inner leave only decremented; the outer leave unwound. */
	munit_assert_int(xtc_atomic_load_i32(&g_mkn_after_inner,
	                     xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_mkn_after_outer,
	                     xtc_mo_seq_cst),
	    ==, 0);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- cross-thread send WAKES a parked receiver ----------------------
 *
 * xtc_send's documented WAKE GUARANTEE: a successful send makes a
 * receiver parked in xtc_recv runnable, from ANY thread -- including a
 * plain OS thread with no loop and no proc identity (envelope `from` is
 * XTC_PID_NONE).  Windows had this covered (test/msvc/smoke.c scenario
 * 2, via PostQueuedCompletionStatus); POSIX did not, so the epoll /
 * io_uring inbox+wakeup path had no gate.
 *
 * Shape taken from a consumer report of a wedged per-loop supervisor: a
 * non-fiber "postmaster" thread bursts sends at fibers blocked in
 * xtc_recv(-1) while the loop thread sits in epoll_wait/io_uring.  A lost
 * wake here leaves the receiver PARKED with a non-empty mailbox forever
 * -- so this test HANGS on regression rather than failing fast, which is
 * why the receivers exit and let xtc_loop_run return only once every send
 * has been received (n_alive -> 0).
 */
#if !defined(_WIN32)
#define XT_N          64
#define XT_PER_PROC   16

static xtc_pid_t   g_xt_pid[XT_N];
static int g_xt_ready;
static int g_xt_recv;
static int g_xt_sent;

static void
xt_worker(void *arg)
{
	int want = XT_PER_PROC;
	(void)arg;
	xtc_atomic_fetch_add_i32(&g_xt_ready, 1, xtc_mo_seq_cst);
	while (want > 0) {
		void  *m = NULL;
		size_t sz = 0;
		/* Infinite park: ONLY a send can wake this.  No timeout to
		 * paper over a lost wake with a timer-driven re-check. */
		if (xtc_recv(&m, &sz, -1) != XTC_OK)
			continue;
		xtc_free(m);
		xtc_atomic_fetch_add_i32(&g_xt_recv, 1, xtc_mo_seq_cst);
		want--;
	}
}

/* A plain OS thread: no loop, no proc, xtc_self() == XTC_PID_NONE. */
static void *
xt_sender(void *u)
{
	int i, k;
	(void)u;
	while (xtc_atomic_load_i32(&g_xt_ready, xtc_mo_seq_cst) < XT_N)
		(void)usleep(1000);
	/* Burst every target, retrying only the backpressure code so a full
	 * mailbox is not miscounted as a lost wake. */
	for (i = 0; i < XT_PER_PROC; i++) {
		for (k = 0; k < XT_N; k++) {
			unsigned char msg[24];
			memset(msg, (unsigned char)i, sizeof msg);
			for (;;) {
				int rc = xtc_send(g_xt_pid[k], msg, sizeof msg);
				if (rc == XTC_OK) {
					xtc_atomic_fetch_add_i32(&g_xt_sent, 1,
					    xtc_mo_seq_cst);
					break;
				}
				if (rc != XTC_E_AGAIN && rc != XTC_E_RESOURCE)
					break;   /* real error: counted below */
				(void)usleep(200);
			}
		}
	}
	return NULL;
}

static MunitResult
test_cross_thread_send_wakes(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	pthread_t th;
	int i;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_xt_ready, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_xt_recv, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_xt_sent, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	o.name = "xt-worker";
	for (i = 0; i < XT_N; i++)
		munit_assert_int(xtc_proc_spawn(loop, xt_worker, NULL, &o,
		    &g_xt_pid[i]), ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, xt_sender, NULL), ==, 0);

	/* Returns only when every worker got all its messages and exited.
	 * A lost wake strands a worker here (n_alive never reaches 0). */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_int(xtc_atomic_load_i32(&g_xt_sent, xtc_mo_seq_cst), ==,
	    XT_N * XT_PER_PROC);
	munit_assert_int(xtc_atomic_load_i32(&g_xt_recv, xtc_mo_seq_cst), ==,
	    XT_N * XT_PER_PROC);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}
#endif /* !_WIN32 */

/* ---- arena groups: wholesale shared-state discard on kill --------
 *
 * The two-phase safety property: discard() kills every member, waits
 * until ALL are gone, and only THEN resets the arena.  A killable
 * cohort -> arena reset (all_gone=1).  A cohort with a fiber WEDGED
 * inside xtc_uncancelable -> the deferred kill leaves it alive, so the
 * arena is NOT reset (all_gone=0) and the caller must escalate.
 */
static xtc_arena_group_t *g_ag;
static int g_ag_ready; /* members that have added + parked */
static int g_ag_release;

static void
ag_member_proc(void *arg)
{
	void  *m = NULL;
	size_t sz = 0;
	int wedge = (int)(intptr_t)arg;
	/* Join the group and allocate SHARED state in its arena. */
	(void)xtc_arena_group_add(g_ag);
	(void)xtc_mctx_alloc(xtc_arena_group_mctx(g_ag), 128);
	xtc_atomic_fetch_add_i32(&g_ag_ready, 1, xtc_mo_seq_cst);
	if (wedge) {
		/* Wedged inside the mask: observe the kill (park at a
		 * delivery point) but defer it, so discard's deadline
		 * expires with this fiber still alive. */
		(void)xtc_mask_enter();
		while (!xtc_atomic_load_i32(&g_ag_release, xtc_mo_seq_cst)) {
			(void)xtc_recv(&m, &sz, 1000000);
			xtc_free(m); m = NULL;
		}
		(void)xtc_mask_leave();
	} else {
		/* Killable: an unmasked infinite park honors the kill. */
		(void)xtc_recv(&m, &sz, -1);
		xtc_free(m);
	}
}

struct ag_sup {
	int all_gone;
	int rc;
	int chunks_after;
	int done;
};

static void
ag_sup_proc(void *arg)
{
	struct ag_sup *s = arg;
	int all_gone = -1, r;

	while (xtc_atomic_load_i32(&g_ag_ready, xtc_mo_seq_cst) < 2)
		(void)xtc_proc_sleep(200000);
	/* Let the wedged member reach its mask before we kill. */
	(void)xtc_proc_sleep(20LL * 1000 * 1000);

	r = xtc_arena_group_discard(g_ag, 9, 300000000LL, &all_gone);
	xtc_atomic_store_i32(&s->rc, r, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&s->all_gone, all_gone, xtc_mo_seq_cst);
	/* Arena reset iff all_gone: chunks drop to 0 only then. */
	xtc_atomic_store_i32(&s->chunks_after,
	    (int)xtc_mctx_total_chunks(xtc_arena_group_mctx(g_ag)),
	    xtc_mo_seq_cst);
	xtc_atomic_store_i32(&s->done, 1, xtc_mo_seq_cst);

	/* Release any wedged member so the loop can drain and finish. */
	xtc_atomic_store_i32(&g_ag_release, 1, xtc_mo_seq_cst);
}

static MunitResult
ag_run(int wedge, int expect_all_gone, int expect_chunks_zero)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	struct ag_sup s;
	xtc_pid_t p;

	memset(&s, 0, sizeof s);
	xtc_atomic_store_i32(&g_ag_ready, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ag_release, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_arena_group_create("ag", &g_ag), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "ag-killable";
	munit_assert_int(xtc_proc_spawn(loop, ag_member_proc, (void *)0,
	    &opts, &p), ==, XTC_OK);
	opts.name = "ag-other";
	munit_assert_int(xtc_proc_spawn(loop, ag_member_proc,
	    (void *)(intptr_t)wedge, &opts, &p), ==, XTC_OK);
	opts.name = "ag-sup";
	munit_assert_int(xtc_proc_spawn(loop, ag_sup_proc, &s, &opts, &p),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&s.done, xtc_mo_seq_cst), ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&s.rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&s.all_gone, xtc_mo_seq_cst), ==,
	    expect_all_gone);
	if (expect_chunks_zero)
		munit_assert_int(xtc_atomic_load_i32(&s.chunks_after,
		                     xtc_mo_seq_cst),
		    ==, 0);
	else
		munit_assert_int(xtc_atomic_load_i32(&s.chunks_after,
		                     xtc_mo_seq_cst),
		    >, 0);

	xtc_arena_group_destroy(g_ag);
	g_ag = NULL;
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitResult
test_arena_group_discard(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* Killable cohort: every member dies, arena is reset (chunks -> 0). */
	return ag_run(/*wedge=*/0, /*all_gone=*/1, /*chunks_zero=*/1);
}

static MunitResult
test_arena_group_wedged(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* One member wedged in a mask: kill is deferred, it stays alive at
	 * the deadline, so all_gone=0 and the arena is NOT reset -- its
	 * chunks survive.  Discarding under a live member is exactly the
	 * corruption the two-phase order avoids. */
	return ag_run(/*wedge=*/1, /*all_gone=*/0, /*chunks_zero=*/0);
}

/* ---- xtc_exit_pid_timeout: unknown pid vs already-dead pid ----------
 *
 * PLAN 19.27.13.  An UNKNOWN pid is a caller bug and must be XTC_E_INVAL,
 * as xtc_exit_pid says; an ALREADY-DEAD pid is the outcome the caller
 * wanted and must be XTC_OK + DELIVERED -- including while the target is
 * still in the table running its at-exit hooks.  Pre-fix both were
 * backwards: a never-issued pid got XTC_OK + DELIVERED, and a target
 * inside its at-exit hook got XTC_E_INVAL.
 */
static int g_ku_in_hook, g_ku_release_hook;
static int g_ku_gen_rc, g_ku_gen_st, g_ku_cap_rc, g_ku_loop_rc;
static int g_ku_dying_rc, g_ku_dying_st, g_ku_dead_rc, g_ku_dead_st;
static xtc_pid_t g_ku_victim;

static void
ku_hook(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_ku_in_hook, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_ku_release_hook, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(1000000);
}

static void
ku_victim_proc(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_proc_at_exit(ku_hook, NULL), ==, XTC_OK);
}

static void
ku_checker_proc(void *arg)
{
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	xtc_pid_t bogus;
	int st, spins = 0;
	(void)arg;

	/* Never issued: a generation the victim's slot has not reached. */
	bogus = g_ku_victim;
	bogus.gen += 1000;
	st = -1;
	xtc_atomic_store_i32(&g_ku_gen_rc,
	    xtc_exit_pid_timeout(bogus, 9, 0, &st), xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_gen_st, st, xtc_mo_seq_cst);
	/* Never issued: a slot index past the table. */
	bogus = g_ku_victim;
	bogus.local_id = 60000;
	xtc_atomic_store_i32(&g_ku_cap_rc,
	    xtc_exit_pid_timeout(bogus, 9, 0, NULL), xtc_mo_seq_cst);
	/* Never issued: a loop id no loop has (ids count up from 1 per
	 * process, so a small constant can name a live loop). */
	bogus = g_ku_victim;
	bogus.loop_id = UINT32_MAX;
	xtc_atomic_store_i32(&g_ku_loop_rc,
	    xtc_exit_pid_timeout(bogus, 9, 0, NULL), xtc_mo_seq_cst);

	/* Dying: body returned, at-exit hook parked, pid still in table. */
	while (!xtc_atomic_load_i32(&g_ku_in_hook, xtc_mo_seq_cst) &&
	    spins++ < 5000)
		(void)xtc_proc_sleep(1000000);
	st = -1;
	xtc_atomic_store_i32(&g_ku_dying_rc,
	    xtc_exit_pid_timeout(g_ku_victim, 9, 0, &st), xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_dying_st, st, xtc_mo_seq_cst);

	/* Dead and reaped: still DELIVERED (the control). */
	xtc_atomic_store_i32(&g_ku_release_hook, 1, xtc_mo_seq_cst);
	spins = 0;
	while (xtc_proc_info(g_ku_victim, &info) == XTC_OK && spins++ < 5000)
		(void)xtc_proc_sleep(1000000);
	st = -1;
	xtc_atomic_store_i32(&g_ku_dead_rc,
	    xtc_exit_pid_timeout(g_ku_victim, 9, 0, &st), xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_dead_st, st, xtc_mo_seq_cst);
}

static MunitResult
test_exit_pid_deadline_unknown(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t checker;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_ku_in_hook, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_release_hook, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_gen_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_dying_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ku_dead_rc, 12345, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "ku-victim";
	munit_assert_int(xtc_proc_spawn(loop, ku_victim_proc, NULL, &opts,
	    &g_ku_victim), ==, XTC_OK);
	opts.name = "ku-checker";
	munit_assert_int(xtc_proc_spawn(loop, ku_checker_proc, NULL, &opts,
	    &checker), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* The header contract, matching xtc_exit_pid: unknown -> INVAL, and
	 * the out-status is not written. */
	munit_assert_int(xtc_atomic_load_i32(&g_ku_gen_rc, xtc_mo_seq_cst), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_gen_st, xtc_mo_seq_cst), ==,
	    -1);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_cap_rc, xtc_mo_seq_cst), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_loop_rc, xtc_mo_seq_cst), ==,
	    XTC_E_INVAL);
	/* Already dead -> DELIVERED, whether unwinding or reaped. */
	munit_assert_int(xtc_atomic_load_i32(&g_ku_in_hook, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_dying_rc, xtc_mo_seq_cst),
	    ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_dying_st, xtc_mo_seq_cst),
	    ==, XTC_KILL_DELIVERED);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_dead_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_ku_dead_st, xtc_mo_seq_cst), ==,
	    XTC_KILL_DELIVERED);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- cancellation safety in xtc_proc_wait_fd + the exit path -------
 *
 * Four regressions, each of which FAILED (hung, or returned the wrong
 * code) before the fix it guards.  A pipe read end that is never written
 * is the "never ready" fd throughout: it makes the fd wake source
 * provably absent, so what is left is exactly the path under test.
 */

/* [wait_fd/wake_is_not_timeout] An explicit wake of a TIMED wait must
 * report XTC_OK, not XTC_E_AGAIN.  Pre-fix, wait_fd returned XTC_E_AGAIN
 * whenever no non-timeout bit was seen and a timeout had been SUPPLIED,
 * so a 1s wait woken at ~10ms reported "deadline expired" with revents
 * == 0 and consumers ended waits ~990ms early. */
static int g_wnt_rc, g_wnt_revents, g_wnt_early;
static xtc_pid_t g_wnt_victim;

static void
wnt_victim_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	int64_t t0, t1;
	int rc;

	t0 = xtc_clock_mono();
	rc = xtc_proc_wait_fd(rfd, XTC_IO_READABLE,
	    2000LL * 1000 * 1000, &revents);
	t1 = xtc_clock_mono();
	xtc_atomic_store_i32(&g_wnt_rc, rc, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnt_revents, (int)revents, xtc_mo_seq_cst);
	/* Woken well before the 2s deadline: proves the wake -- not an
	 * expiry -- is what returned, independently of the return code. */
	xtc_atomic_store_i32(&g_wnt_early, (t1 - t0) < 1000LL * 1000 * 1000,
	    xtc_mo_seq_cst);
}

static void
wnt_waker_proc(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	(void)xtc_proc_wake(g_wnt_victim);
}

static MunitResult
test_wait_fd_wake_is_not_timeout(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t other;
	int pipefd[2];
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_wnt_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnt_revents, -1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnt_early, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&pipefd[0], &pipefd[1]), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "wnt-victim";
	munit_assert_int(xtc_proc_spawn(loop, wnt_victim_proc,
	    (void *)(intptr_t)pipefd[0], &opts, &g_wnt_victim), ==, XTC_OK);
	opts.name = "wnt-waker";
	munit_assert_int(xtc_proc_spawn(loop, wnt_waker_proc, NULL, &opts,
	    &other), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* It really was the wake, not the deadline. */
	munit_assert_int(xtc_atomic_load_i32(&g_wnt_early, xtc_mo_seq_cst), ==,
	    1);
	/* The timeout bit must NOT be set -- the timer never fired. */
	munit_assert_int(xtc_atomic_load_i32(&g_wnt_revents, xtc_mo_seq_cst) &
	        XTC_WAIT_TIMEOUT,
	    ==, 0);
	/* The wake names itself (2.5): through 2.4 this wake set no bit at
	 * all, which a caller could not tell from a readiness it had
	 * already consumed. */
	munit_assert_int(xtc_atomic_load_i32(&g_wnt_revents, xtc_mo_seq_cst) &
	        XTC_WAIT_WAKE,
	    ==, (int)XTC_WAIT_WAKE);
	/* THE REGRESSION: a non-timeout wake returns XTC_OK (xtc_proc.h). */
	munit_assert_int(xtc_atomic_load_i32(&g_wnt_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);

	xtc_test_close_pipe(pipefd[0], pipefd[1]);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [wait_fd/kill_releases_registration] A KILLED fd-waiter must leave no
 * fd registration behind.  Pre-fix the kill unwound inside xtc_yield --
 * before wait_fd's unregister ran -- so the dead proc's registration
 * survived and the NEXT waiter on that same fd got XTC_E_INTERNAL from
 * the duplicate-registration reject instead of its own timeout.  Proc
 * exit does not cover this: the recovery registry and at-exit hooks know
 * nothing about scheduler park state. */
static int g_krr_second_rc, g_krr_second_revents;
static xtc_pid_t g_krr_victim;

static void
krr_victim_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	/* Infinite wait on an fd that never becomes ready: the only way out
	 * is the kill. */
	(void)xtc_proc_wait_fd(rfd, XTC_IO_READABLE, -1, &revents);
}

static void
krr_reuser_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	int rc;

	/* Let the victim reach its park, then kill it and let it unwind. */
	(void)xtc_proc_sleep(30LL * 1000 * 1000);
	munit_assert_int(xtc_exit_pid(g_krr_victim, 42), ==, XTC_OK);
	(void)xtc_proc_sleep(30LL * 1000 * 1000);

	/* Re-wait on the SAME fd.  This must behave like a fresh wait and
	 * time out; XTC_E_INTERNAL here means the dead proc's registration
	 * is still in the loop's registry. */
	rc = xtc_proc_wait_fd(rfd, XTC_IO_READABLE, 30LL * 1000 * 1000,
	    &revents);
	xtc_atomic_store_i32(&g_krr_second_rc, rc, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_krr_second_revents, (int)revents,
	    xtc_mo_seq_cst);
}

static MunitResult
test_wait_fd_kill_releases_registration(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t reuser;
	int pipefd[2];
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_krr_second_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_krr_second_revents, -1, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&pipefd[0], &pipefd[1]), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "krr-victim";
	munit_assert_int(xtc_proc_spawn(loop, krr_victim_proc,
	    (void *)(intptr_t)pipefd[0], &opts, &g_krr_victim), ==, XTC_OK);
	opts.name = "krr-reuser";
	munit_assert_int(xtc_proc_spawn(loop, krr_reuser_proc,
	    (void *)(intptr_t)pipefd[0], &opts, &reuser), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* THE REGRESSION: pre-fix this was XTC_E_INTERNAL (a leaked
	 * registration); it must be the clean timeout the wait asked for. */
	munit_assert_int(xtc_atomic_load_i32(&g_krr_second_rc, xtc_mo_seq_cst),
	    ==, XTC_E_TIMEDOUT);
	munit_assert_int(xtc_atomic_load_i32(&g_krr_second_revents,
	                     xtc_mo_seq_cst) &
	        XTC_WAIT_TIMEOUT,
	    ==, XTC_WAIT_TIMEOUT);

	xtc_test_close_pipe(pipefd[0], pipefd[1]);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [wait_fd/mailbox_wake_not_lost] A message or kill delivered by a
 * FOREIGN OS thread while a proc is ENTERING wait_fd must never be parked
 * on.  Pre-fix the mailbox check and the waker arming sat in two separate
 * mbox_lock holds with the fd/timer registration in between; a sender or
 * killer landing in that gap pushed its message / latched its kill, found
 * waker_armed == 0, fired NO waker, and the proc then parked on the
 * already-pending event.  The fd here is a pipe read end that is NEVER
 * written and the timeout is INFINITE, so the gap wake is the only way
 * out: a lost wake is an unconditional hang, not a slow test.
 *
 * The window is a few instructions wide, so timing alone does not hit it
 * -- a purely time-based version of this test PASSED on the unfixed
 * source, i.e. proved nothing.  It is therefore driven through the
 * "proc.wait_fd.armed" injection point: the callback runs ON the victim's
 * loop thread and holds it until a foreign thread has done its send/kill,
 * so the foreign action provably lands in the window.  Placing the same
 * hook at the pre-fix gap makes this test hang on the unfixed source,
 * which is how it was verified to have teeth.
 */
#if !defined(_WIN32)
static int g_wnl_in_window, g_wnl_release, g_wnl_returned;
static int g_wnl_rc, g_wnl_revents;
static xtc_pid_t g_wnl_victim;
static int g_wnl_mode;               /* 0 = send, 1 = kill */

/* Runs on the victim's loop thread, inside the check/arm window. */
static void
wnl_window_cb(const char *name, void *user)
{
	int spins = 0;
	(void)name; (void)user;
	if (xtc_atomic_exchange_i32(&g_wnl_in_window, 1, xtc_mo_seq_cst))
		return;                      /* hold only the first pass */
	while (!xtc_atomic_load_i32(&g_wnl_release, xtc_mo_seq_cst) &&
	    spins++ < 200000)
		__os_sleep_ns(100LL * 1000);
}

static void
wnl_victim_proc(void *arg)
{
	int rfd = (int)(intptr_t)arg;
	uint32_t revents = 0;
	int rc;

	rc = xtc_proc_wait_fd(rfd, XTC_IO_READABLE, -1, &revents);
	xtc_atomic_store_i32(&g_wnl_rc, rc, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_revents, (int)revents, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_returned, 1, xtc_mo_seq_cst);
}

static void *
wnl_racer_thread(void *arg)
{
	int spins = 0;
	(void)arg;
	/* Wait until the victim is provably stopped inside the window. */
	while (!xtc_atomic_load_i32(&g_wnl_in_window, xtc_mo_seq_cst) &&
	    spins++ < 200000)
		__os_sleep_ns(100LL * 1000);
	if (xtc_atomic_load_i32(&g_wnl_in_window, xtc_mo_seq_cst)) {
		if (g_wnl_mode == 0) {
			int v = 7;
			(void)xtc_send(g_wnl_victim, &v, sizeof v);
		} else {
			(void)xtc_exit_pid(g_wnl_victim, 42);
		}
	}
	xtc_atomic_store_i32(&g_wnl_release, 1, xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
wnl_run(int mode)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	pthread_t racer;
	int pipefd[2];

	g_wnl_mode = mode;
	xtc_atomic_store_i32(&g_wnl_in_window, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_release, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_returned, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wnl_revents, -1, xtc_mo_seq_cst);

	munit_assert_int(xtc_test_make_pipe(&pipefd[0], &pipefd[1]), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_inject_attach("proc.wait_fd.armed",
	    wnl_window_cb, NULL), ==, XTC_OK);
	opts.name = "wnl-victim";
	munit_assert_int(xtc_proc_spawn(loop, wnl_victim_proc,
	    (void *)(intptr_t)pipefd[0], &opts, &g_wnl_victim), ==, XTC_OK);
	munit_assert_int(pthread_create(&racer, NULL, wnl_racer_thread,
	    NULL), ==, 0);
	/* THE REGRESSION: pre-fix this loop_run never returns -- the victim
	 * parks forever on the message/kill delivered in the window. */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(racer, NULL), ==, 0);
	munit_assert_int(xtc_inject_detach("proc.wait_fd.armed"), ==, XTC_OK);

	/* The window really was held; otherwise the test proved nothing. */
	munit_assert_int(xtc_atomic_load_i32(&g_wnl_in_window, xtc_mo_seq_cst),
	    ==, 1);
	if (mode == 0) {
		/* Sent: wait_fd returned and reported the mailbox. */
		munit_assert_int(xtc_atomic_load_i32(&g_wnl_returned,
		                     xtc_mo_seq_cst),
		    ==, 1);
		munit_assert_int(xtc_atomic_load_i32(&g_wnl_rc, xtc_mo_seq_cst),
		    ==, XTC_OK);
		munit_assert_int(xtc_atomic_load_i32(&g_wnl_revents,
		                     xtc_mo_seq_cst) &
		        XTC_WAIT_MAILBOX,
		    ==, XTC_WAIT_MAILBOX);
	} else {
		/* Killed: the proc unwound instead of parking, so wait_fd
		 * never returned normally. */
		munit_assert_int(xtc_atomic_load_i32(&g_wnl_returned,
		                     xtc_mo_seq_cst),
		    ==, 0);
	}

	xtc_test_close_pipe(pipefd[0], pipefd[1]);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitResult
test_wait_fd_mailbox_wake_not_lost(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return wnl_run(/*mode=*/0);
}

static MunitResult
test_wait_fd_kill_wake_not_lost(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return wnl_run(/*mode=*/1);
}
#endif /* !_WIN32 */

#if !defined(_WIN32)
/* [wait_fd/closed_fd_is_inval] PLAN 19.27.13.  Waiting on a CLOSED fd
 * is a programming error and must say so: XTC_E_INVAL, no park, no
 * revents.  Pre-fix it presented as something else on every backend --
 * io_uring returned XTC_E_AGAIN + XTC_WAIT_TIMEOUT for timeout 0 and
 * XTC_OK + XTC_IO_ERR for a finite or infinite one; epoll returned
 * XTC_E_INTERNAL.  The infinite wait is included on purpose: it must not
 * park.  Control: the surviving read end of the same pipe (EOF) works. */
static int g_cf_rc[3], g_cf_rev[3], g_cf_ctl_rc, g_cf_ran;

static void
cf_proc(void *arg)
{
	static const int64_t to[3] = { 0, 50LL * 1000 * 1000, -1 };
	int pipefd[2], i;
	uint32_t revents;
	(void)arg;
	munit_assert_int(xtc_test_make_pipe(&pipefd[0], &pipefd[1]), ==, 0);
	/* Close the WRITE end and probe it: a genuinely closed fd.  The
	 * control below then waits READABLE on the surviving read end, which
	 * is readable at once (EOF: its writer is gone) on every backend.
	 * The first cut closed the read end and used "write end WRITABLE" as
	 * the control -- but a pipe with no reader is not a portable
	 * writability case: FreeBSD's kqueue refuses EVFILT_WRITE on it
	 * (EPIPE -> XTC_E_INTERNAL), which failed the CI freebsd job. */
	munit_assert_int(close(pipefd[1]), ==, 0);
	for (i = 0; i < 3; i++) {
		revents = 0;
		xtc_atomic_store_i32(&g_cf_rc[i],
		    xtc_proc_wait_fd(pipefd[1], XTC_IO_READABLE, to[i],
		        &revents),
		    xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_cf_rev[i], (int)revents,
		    xtc_mo_seq_cst);
	}
	revents = 0;
	xtc_atomic_store_i32(&g_cf_ctl_rc,
	    xtc_proc_wait_fd(pipefd[0], XTC_IO_READABLE, 1000LL * 1000 * 1000,
	        &revents),
	    xtc_mo_seq_cst);
	(void)close(pipefd[0]);
	xtc_atomic_store_i32(&g_cf_ran, 1, xtc_mo_seq_cst);
}

static MunitResult
test_wait_fd_closed_fd_is_inval(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	int i;
	(void)p; (void)d;
	for (i = 0; i < 3; i++) {
		xtc_atomic_store_i32(&g_cf_rc[i], 12345, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_cf_rev[i], -1, xtc_mo_seq_cst);
	}
	xtc_atomic_store_i32(&g_cf_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, cf_proc, NULL, NULL, &pid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_cf_ran, xtc_mo_seq_cst), ==, 1);
	for (i = 0; i < 3; i++) {
		munit_assert_int(xtc_atomic_load_i32(&g_cf_rc[i],
		                     xtc_mo_seq_cst),
		    ==, XTC_E_INVAL);
		munit_assert_int(xtc_atomic_load_i32(&g_cf_rev[i],
		                     xtc_mo_seq_cst),
		    ==, 0);
	}
	munit_assert_int(xtc_atomic_load_i32(&g_cf_ctl_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [wait_fd/fd_only] XTC_WAIT_FD_ONLY makes the wait mail-blind.  The
 * waiter waits READABLE on a pipe with one message already queued while
 * a peer sends it 20 more, 2 ms apart, then writes the pipe at ~60 ms.
 * Each wait must park until the fd fires (one return, revents READABLE,
 * no MAILBOX bit), then a 30 ms wait on the drained pipe must end by its
 * timeout although mail is queued, and a kill must still end an
 * infinite mail-blind wait.  Without the flag the first wait returned at
 * once with XTC_WAIT_MAILBOX, and a retry loop around it spun. */
static int g_fo_rd, g_fo_wr, g_fo_returns, g_fo_rc1, g_fo_rev1, g_fo_rc2;
static int g_fo_rev2, g_fo_depth, g_fo_killed_parked;
static xtc_pid_t g_fo_victim;

static void
fo_waiter(void *arg)
{
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	uint32_t rev = 0;
	char c;
	(void)arg;
	(void)xtc_send(xtc_self(), "pre", 3);
	do {
		rev = 0;
		g_fo_rc1 = xtc_proc_wait_fd(g_fo_rd,
		    XTC_IO_READABLE | XTC_WAIT_FD_ONLY, 1000LL * 1000 * 1000,
		    &rev);
		g_fo_returns++;
	} while (g_fo_rc1 == XTC_OK && (rev & XTC_IO_READABLE) == 0 &&
	    g_fo_returns < 1000);
	g_fo_rev1 = (int)rev;
	if ((rev & XTC_IO_READABLE) == 0)
		return; /* the pipe is not written yet: reading would block */
	munit_assert_int((int)read(g_fo_rd, &c, 1), ==, 1);
	rev = 0;
	g_fo_rc2 = xtc_proc_wait_fd(g_fo_rd, XTC_IO_READABLE | XTC_WAIT_FD_ONLY,
	    30LL * 1000 * 1000, &rev);
	g_fo_rev2 = (int)rev;
	(void)xtc_proc_mailbox_stats(xtc_self(), &st);
	g_fo_depth = (int)st.depth;
}

static void
fo_sender(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 20; i++) {
		(void)xtc_proc_sleep(2LL * 1000 * 1000);
		(void)xtc_send(g_fo_victim, "m", 1);
	}
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	munit_assert_int((int)write(g_fo_wr, "x", 1), ==, 1);
}

static void
fo_kill_victim(void *arg)
{
	uint32_t rev = 0;
	(void)arg;
	(void)xtc_send(xtc_self(), "pre", 3);
	(void)xtc_proc_wait_fd(g_fo_rd, XTC_IO_READABLE | XTC_WAIT_FD_ONLY, -1,
	    &rev);
	g_fo_killed_parked = -1; /* the kill must unwind, not return */
}

static void
fo_killer(void *arg)
{
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	(void)arg;
	(void)xtc_proc_sleep(10LL * 1000 * 1000);
	(void)xtc_send(g_fo_victim, "m", 1);
	(void)xtc_proc_sleep(10LL * 1000 * 1000);
	if (xtc_proc_info(g_fo_victim, &info) == XTC_OK &&
	    info.park_reason == XTC_PROC_PARK_FD && g_fo_killed_parked == 0)
		g_fo_killed_parked = 1;
	(void)xtc_exit_pid(g_fo_victim, 1);
}

static MunitResult
test_wait_fd_fd_only(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_pid_t pid;
	(void)p;
	(void)d;
	g_fo_returns = 0;
	g_fo_killed_parked = 0;
	munit_assert_int(xtc_test_make_pipe(&g_fo_rd, &g_fo_wr), ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fo_waiter, NULL, NULL,
	                     &g_fo_victim),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fo_sender, NULL, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_fo_returns, ==, 1);
	munit_assert_int(g_fo_rc1, ==, XTC_OK);
	munit_assert_int(g_fo_rev1, ==, (int)XTC_IO_READABLE);
	munit_assert_int(g_fo_rc2, ==, XTC_E_TIMEDOUT);
	munit_assert_int(g_fo_rev2, ==, (int)XTC_WAIT_TIMEOUT);
	munit_assert_int(g_fo_depth, ==, 21); /* every message kept */

	munit_assert_int(xtc_proc_spawn(loop, fo_kill_victim, NULL, NULL,
	                     &g_fo_victim),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fo_killer, NULL, NULL, &pid), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_fo_killed_parked, ==, 1);

	xtc_test_close_pipe(g_fo_rd, g_fo_wr);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}
#endif /* !_WIN32 */

/* [at_exit/park_after_kill] An at-exit hook may PARK even when the proc
 * is dying from an async KILL.  Pre-fix kill_pending was still latched
 * when the hooks ran, so the hook's first park point re-delivered the
 * same kill, longjmp'd back to the exit path, and re-ran the whole
 * at-exit list -- unboundedly, with the hook's xtc_proc_sleep never
 * returning.  The hook must run EXACTLY ONCE and its park must complete.
 *
 * `kill` parameterises the control: on a CLEAN exit the identical hook
 * always worked, which is what isolated the defect to the kill path. */
static int g_pak_entered, g_pak_sleep_rc, g_pak_completed;
static int g_pak_kill_status;
static xtc_pid_t g_pak_victim;

static void
pak_hook(void *arg)
{
	(void)arg;
	xtc_atomic_fetch_add_i32(&g_pak_entered, 1, xtc_mo_seq_cst);
	/* The park that used to re-trigger the latched kill. */
	xtc_atomic_store_i32(&g_pak_sleep_rc,
	    xtc_proc_sleep(20LL * 1000 * 1000), xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_pak_completed, 1, xtc_mo_seq_cst);
}

static void
pak_victim_proc(void *arg)
{
	int killed = (int)(intptr_t)arg;
	void *msg = NULL;
	size_t sz = 0;

	munit_assert_int(xtc_proc_at_exit(pak_hook, NULL), ==, XTC_OK);
	if (!killed) {
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
		return;                  /* control: clean exit */
	}
	/* Park forever; the killer ends this. */
	(void)xtc_recv(&msg, &sz, -1);
	if (msg != NULL) xtc_free(msg);
}

static void
pak_killer_proc(void *arg)
{
	int st = -1;
	int rc;
	(void)arg;
	(void)xtc_proc_sleep(30LL * 1000 * 1000);
	rc = xtc_exit_pid_timeout(g_pak_victim, 9, 2000LL * 1000 * 1000,
	    &st);
	munit_assert_int(rc, ==, XTC_OK);
	xtc_atomic_store_i32(&g_pak_kill_status, st, xtc_mo_seq_cst);
}

static MunitResult
pak_run(int killed)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t opts = XTC_PROC_OPTS_INIT;
	xtc_pid_t killer;

	xtc_atomic_store_i32(&g_pak_entered, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pak_sleep_rc, 12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pak_completed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pak_kill_status, -1, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	opts.name = "pak-victim";
	munit_assert_int(xtc_proc_spawn(loop, pak_victim_proc,
	    (void *)(intptr_t)killed, &opts, &g_pak_victim), ==, XTC_OK);
	if (killed) {
		opts.name = "pak-killer";
		munit_assert_int(xtc_proc_spawn(loop, pak_killer_proc, NULL,
		    &opts, &killer), ==, XTC_OK);
	}
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* THE REGRESSION: exactly one entry (pre-fix: hundreds), and the
	 * hook's own park completed (pre-fix: it never returned). */
	munit_assert_int(xtc_atomic_load_i32(&g_pak_entered, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_pak_sleep_rc, xtc_mo_seq_cst),
	    ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_pak_completed, xtc_mo_seq_cst),
	    ==, 1);
	if (killed) {
		/* The kill still lands: masking the hook run must not turn a
		 * delivered kill into a DEFERRED/TIMEOUT report. */
		munit_assert_int(xtc_atomic_load_i32(&g_pak_kill_status,
		                     xtc_mo_seq_cst),
		    ==, XTC_KILL_DELIVERED);
	}

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitResult
test_at_exit_park_after_kill(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return pak_run(/*killed=*/1);
}

static MunitResult
test_at_exit_park_clean_control(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* Control: the same parking hook on a clean exit.  This ALWAYS
	 * passed, which is what proved the defect was kill-specific rather
	 * than "a hook may not park". */
	return pak_run(/*killed=*/0);
}


/* ===================== 1.55.1 regression tests ===================== */

#define F155_MS (1000LL * 1000)

/* ---- B2: selective receive must test envelopes already in the save
 * queue when the predicate VALUE changes behind the same user pointer.
 * Pre-fix: the second recv_match skipped the saved 'B' (stale recv-mark
 * keyed on the (fn, user) pointer pair) and timed out. ---- */
struct b2_want { char c; };
static int
b2_match(const void *d, size_t n, void *u)
{
	return n == 1 && *(const char *)d == ((struct b2_want *)u)->c;
}
static xtc_pid_t b2_self;
static int b2_r1 = -99, b2_r2 = -99;
static void
b2_helper(void *a)
{
	char c = 'A';
	(void)a;
	(void)xtc_proc_sleep(5 * F155_MS);
	(void)xtc_send(b2_self, &c, 1);
}
static int
b2_wait(xtc_loop_t *loop, struct b2_want *w, char which)
{
	void *m = NULL; size_t n = 0; int rc;
	(void)loop;
	w->c = which;
	rc = xtc_recv_match(b2_match, w, &m, &n, 500 * F155_MS);
	if (m) xtc_free(m);
	return rc;
}
static void
b2_main(void *a)
{
	xtc_loop_t *loop = a;
	struct b2_want w;          /* ONE struct, reused with a new value */
	char b = 'B';
	b2_self = xtc_self();
	(void)xtc_send(b2_self, &b, 1);
	(void)xtc_proc_spawn(loop, b2_helper, NULL, NULL, NULL);
	b2_r1 = b2_wait(loop, &w, 'A');   /* 'B' -> save queue, park, 'A' */
	b2_r2 = b2_wait(loop, &w, 'B');   /* 'B' is in the save queue */
}
static MunitResult
test_recv_match_reused_user(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, b2_main, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(b2_r1, ==, XTC_OK);
	munit_assert_int(b2_r2, ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- 2.3: a receive whose copy-out fails (XTC_E_NOMEM) puts the
 * message back where it was, so the mailbox keeps its arrival order.
 * Pre-fix the message went to the head of the save queue: queue a, b, c,
 * fail the copy of c, and a plain xtc_recv then returned c, a, b. ---- */
static struct __os_alloc_hook nm_down;
static int nm_fail;
static void *
nm_malloc(size_t sz)
{
	return nm_fail ? NULL : nm_down.malloc(sz);
}

static int
nm_match_c(const void *d, size_t n, void *u)
{
	(void)u;
	return n == 1 && *(const char *)d == 'c';
}

static int
nm_match_none(const void *d, size_t n, void *u)
{
	(void)d;
	(void)n;
	(void)u;
	return 0;
}

static char nm_order[2][4];
static int nm_rc[2];

/* Queue a, b, c (c saved, or c still in the mailbox when c_in_mailbox),
 * fail the copy-out of c, and record the order plain receives see. */
static void
nm_run(int c_in_mailbox)
{
	struct __os_alloc_hook h;
	const char *abc = "abc";
	void *m = NULL;
	size_t n = 0;
	int i;

	for (i = 0; i < 3 - c_in_mailbox; i++)
		munit_assert_int(xtc_send(xtc_self(), abc + i, 1), ==, XTC_OK);
	/* Everything queued is now saved. */
	munit_assert_int(xtc_recv_match(nm_match_none, NULL, &m, &n, 0), ==,
	    XTC_E_AGAIN);
	if (c_in_mailbox)
		munit_assert_int(xtc_send(xtc_self(), abc + 2, 1), ==, XTC_OK);
	munit_assert_int(__os_alloc_get_hook(&nm_down), ==, XTC_OK);
	h = nm_down;
	h.malloc = nm_malloc;
	munit_assert_int(__os_alloc_set_hook(&h), ==, XTC_OK);
	nm_fail = 1;
	nm_rc[c_in_mailbox] = xtc_recv_match(nm_match_c, NULL, &m, &n, 0);
	nm_fail = 0;
	(void)__os_alloc_set_hook(&nm_down);
	for (i = 0; i < 3 && xtc_recv(&m, &n, 0) == XTC_OK; i++) {
		nm_order[c_in_mailbox][i] = *(char *)m;
		xtc_free(m);
	}
}

static void
nm_main(void *a)
{
	(void)a;
	nm_run(0);
	nm_run(1);
}

static MunitResult
test_recv_nomem_keeps_order(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p;
	(void)d;
	memset(nm_order, 0, sizeof nm_order);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, nm_main, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(nm_rc[0], ==, XTC_E_NOMEM);
	munit_assert_int(nm_rc[1], ==, XTC_E_NOMEM);
	munit_assert_string_equal(nm_order[0], "abc"); /* c was saved */
	munit_assert_string_equal(nm_order[1], "abc"); /* c in the mailbox */
	return MUNIT_OK;
}

/* ---- 2.3: the receive mark.  A marked receive tests only what arrived
 * after the mark, the mark survives takes (the marked envelope's own
 * included), a stale mark walks everything, and an XTC_E_NOMEM copy-out
 * of the marked envelope keeps the mark exact. ---- */
static int
rm_match(const xtc_msg_info_t *msg, void *u)
{
	const void *d = msg->data;
	size_t n = msg->data_size;
	return n == 1 && *(const char *)d == *(const char *)u;
}

static int rm_calls;
static int
rm_count(const xtc_msg_info_t *msg, void *u)
{
	rm_calls++;
	return rm_match(msg, u);
}

static void
rm_send(char c)
{
	munit_assert_int(xtc_send(xtc_self(), &c, 1), ==, XTC_OK);
}

/* Take one c with xtc_recv_match_info(mark, ...), 0 timeout; count the
 * predicate calls in rm_calls. */
static int
rm_take(uint64_t mark, char c)
{
	void *m = NULL;
	size_t n = 0;
	int rc;

	rm_calls = 0;
	rc = xtc_recv_match_info(mark, rm_count, &c, &m, &n, NULL, 0);
	xtc_free(m);
	return rc;
}

static int rm_done;
static void
rm_main(void *a)
{
	struct __os_alloc_hook h;
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;
	uint64_t mark, m2;
	void *m = NULL;
	size_t n = 0;
	int i;

	(void)a;
	/* Twenty old messages and an 'x', the mark, then a reply. */
	for (i = 0; i < 20; i++)
		rm_send('o');
	rm_send('x');
	munit_assert_int(xtc_recv_mark(&mark), ==, XTC_OK);
	munit_assert_uint64(mark, !=, 0);
	(void)xtc_proc_mailbox_stats(xtc_self(), &st);
	munit_assert_size(st.depth, ==, 0); /* moved to the save queue */
	munit_assert_size(st.saved, ==, 21);
	rm_send('r');
	munit_assert_int(rm_take(mark, 'r'), ==, XTC_OK);
	munit_assert_int(rm_calls, ==, 1); /* the reply alone */
	/* The 'x' before the mark is skipped, and still there. */
	munit_assert_int(rm_take(mark, 'x'), ==, XTC_E_AGAIN);
	munit_assert_int(rm_calls, ==, 0);
	munit_assert_int(rm_take(0, 'x'), ==, XTC_OK);
	munit_assert_int(rm_calls, ==, 21); /* mark 0 walks everything */
	/* Takes before and of the marked envelope (the last 'o') keep the
	 * mark exact: it moves to the envelope before. */
	munit_assert_int(xtc_recv(&m, &n, 0), ==, XTC_OK); /* oldest 'o' */
	xtc_free(m);
	for (i = 0; i < 18; i++)
		munit_assert_int(rm_take(0, 'o'), ==, XTC_OK);
	munit_assert_int(rm_take(mark, 'o'), ==, XTC_E_AGAIN);
	munit_assert_int(rm_take(0, 'o'), ==, XTC_OK); /* the marked one */
	rm_send('r');
	munit_assert_int(rm_take(mark, 'r'), ==, XTC_OK);
	munit_assert_int(rm_calls, ==, 1);
	/* A newer mark makes the old one stale: a full walk, nothing lost. */
	rm_send('o');
	munit_assert_int(xtc_recv_mark(&m2), ==, XTC_OK);
	munit_assert_uint64(m2, !=, mark);
	munit_assert_int(rm_take(mark, 'o'), ==, XTC_OK);
	munit_assert_int(rm_calls, ==, 1);
	/* NOMEM on the marked envelope: it goes back, and the mark with it,
	 * so a marked receive still skips a, b and c. */
	for (i = 0; i < 3; i++)
		rm_send((char)('a' + i));
	munit_assert_int(xtc_recv_mark(&mark), ==, XTC_OK);
	rm_send('r');
	munit_assert_int(__os_alloc_get_hook(&nm_down), ==, XTC_OK);
	h = nm_down;
	h.malloc = nm_malloc;
	munit_assert_int(__os_alloc_set_hook(&h), ==, XTC_OK);
	nm_fail = 1;
	i = rm_take(0, 'c');
	nm_fail = 0;
	(void)__os_alloc_set_hook(&nm_down);
	munit_assert_int(i, ==, XTC_E_NOMEM);
	munit_assert_int(rm_take(mark, 'r'), ==, XTC_OK);
	munit_assert_int(rm_calls, ==, 1);
	for (i = 0; i < 3; i++) {
		munit_assert_int(xtc_recv(&m, &n, 0), ==, XTC_OK);
		munit_assert_char(*(char *)m, ==, (char)('a' + i));
		xtc_free(m);
	}
	munit_assert_int(xtc_recv(&m, &n, 0), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_recv_mark(NULL), ==, XTC_E_INVAL);
	rm_done = 1;
}

static MunitResult
test_recv_mark(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	uint64_t mark = 0;
	void *m = NULL;
	size_t n = 0;
	char c = 'r';
	(void)p;
	(void)d;
	munit_assert_int(xtc_recv_mark(&mark), ==, XTC_E_STATE);
	munit_assert_int(xtc_recv_match_info(1, rm_match, &c, &m, &n, NULL, 0),
	    ==, XTC_E_STATE);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, rm_main, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(rm_done, ==, 1);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- 2.3: xtc_recv_match_info shows the predicate the sender and whether
 * the library sent the message.  A user payload shaped like a DOWN
 * decodes as one with xtc_down_info (the layout is public); only
 * XTC_MSG_SYS tells the real DOWN apart. ---- */
struct ex_seen {
	int n;
	xtc_pid_t from[4];
	uint32_t flags[4];
};

static int
ex_down(const xtc_msg_info_t *mi, void *u)
{
	struct ex_seen *s = u;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	if (s->n < 4) {
		s->from[s->n] = mi->from;
		s->flags[s->n] = mi->flags;
		s->n++;
	}
	return (mi->flags & XTC_MSG_SYS) != 0 &&
	    xtc_down_info(mi->data, mi->data_size, &di) == XTC_OK;
}

/* Any message whose bytes decode as a DOWN. */
static int
ex_down_bytes(const void *data, size_t size, void *u)
{
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	(void)u;
	return xtc_down_info(data, size, &di) == XTC_OK;
}

static int
ex_from(const xtc_msg_info_t *mi, void *u)
{
	return xtc_pid_eq(mi->from, *(const xtc_pid_t *)u);
}

static void
ex_quick(void *a)
{
	(void)a;
}

static void
ex_sender(void *a)
{
	char c = 's';
	(void)xtc_send(*(const xtc_pid_t *)a, &c, 1);
}

static int ex_done;
static void
ex_main(void *a)
{
	xtc_loop_t *loop = a;
	unsigned char fake[29];
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
	struct ex_seen seen;
	xtc_pid_t self = xtc_self(), child, other;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;
	char c = 'u';

	/* A user payload starting with 'D', then a real DOWN. */
	memset(fake, 0, sizeof fake);
	fake[0] = 'D';
	munit_assert_int(xtc_send(self, fake, sizeof fake), ==, XTC_OK);
	munit_assert_int(xtc_down_info(fake, sizeof fake, &di), ==,
	    XTC_OK); /* the bytes alone cannot tell */
	/* The library's own DOWN receivers never see it. */
	munit_assert_int(__xtc_recv_match_sys(ex_down_bytes, NULL, &m, &n, 0),
	    ==, XTC_E_AGAIN);
	munit_assert_int(xtc_proc_spawn_monitor(loop, ex_quick, NULL, NULL,
	                     &child, &ref),
	    ==, XTC_OK);
	memset(&seen, 0, sizeof seen);
	munit_assert_int(xtc_recv_match_info(0, ex_down, &seen, &m, &n, &mi,
	                     1000 * F155_MS),
	    ==, XTC_OK);
	munit_assert_int(xtc_down_info(m, n, &di), ==, XTC_OK);
	munit_assert_uint64(di.ref, ==, ref); /* the real one, not the fake */
	munit_assert_uint32(mi.flags, ==, XTC_MSG_SYS);
	munit_assert_true(xtc_pid_eq(mi.from, child));
	xtc_free(m);
	munit_assert_int(seen.n, ==, 2); /* the fake was shown, unflagged */
	munit_assert_uint32(seen.flags[0], ==, 0);
	munit_assert_true(xtc_pid_eq(seen.from[0], self));
	/* The fake is still queued, an ordinary message from self. */
	munit_assert_int(xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, 0), ==,
	    XTC_OK);
	munit_assert_size(n, ==, sizeof fake);
	munit_assert_uint32(mi.flags, ==, 0);
	munit_assert_true(xtc_pid_eq(mi.from, self));
	xtc_free(m);
	/* Select by sender. */
	munit_assert_int(xtc_send(self, &c, 1), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ex_sender, &self, NULL, &other),
	    ==, XTC_OK);
	munit_assert_int(xtc_recv_match_info(0, ex_from, &other, &m, &n, &mi,
	                     1000 * F155_MS),
	    ==, XTC_OK);
	munit_assert_char(*(char *)m, ==, 's');
	xtc_free(m);
	munit_assert_int(xtc_recv(&m, &n, 0), ==, XTC_OK); /* 'u' stayed */
	munit_assert_char(*(char *)m, ==, 'u');
	xtc_free(m);
	/* A 0 out_info size is rejected; out_info NULL is fine. */
	mi.size = 0;
	munit_assert_int(xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, 0), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_recv_match_info(0, NULL, NULL, &m, &n, NULL, 0),
	    ==, XTC_E_AGAIN);
	ex_done = 1;
}

static MunitResult
test_recv_match_info(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	void *m = NULL;
	size_t n = 0;
	(void)p;
	(void)d;
	munit_assert_int(xtc_recv_match_info(0, NULL, NULL, &m, &n, NULL, 0),
	    ==, XTC_E_STATE);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ex_main, loop, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(ex_done, ==, 1);
	return MUNIT_OK;
}

/* ---- M1/D4: a DOWN reaches a watcher whose mailbox is FULL.  Pre-fix
 * the DOWN was an ordinary capped send and was dropped. ---- */
static int m1_got_down;
static void
m1_target(void *a) { (void)a; (void)xtc_proc_sleep(10 * F155_MS); }
static void
m1_watch(void *a)
{
	xtc_loop_t *loop = a;
	xtc_pid_t t, me = xtc_self();
	uint64_t ref;
	void *m; size_t n; int i;
	munit_assert_int(xtc_proc_spawn_monitor(loop, m1_target, NULL, NULL,
	    &t, &ref), ==, XTC_OK);
	for (i = 0; i < 8; i++) {
		char j = 'j';
		munit_assert_int(xtc_send(me, &j, 1), ==, XTC_OK);
	}
	{
		char j = 'j';   /* the mailbox really is full */
		munit_assert_int(xtc_send(me, &j, 1), ==, XTC_E_AGAIN);
	}
	(void)xtc_proc_sleep(40 * F155_MS);    /* target exits meanwhile */
	while (xtc_recv(&m, &n, 50 * F155_MS) == XTC_OK) {
		if (n > 1 && *(char *)m == 'D') m1_got_down = 1;
		xtc_free(m);
	}
}
static MunitResult
test_down_bypasses_full_mailbox(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_proc_opts_t o;
	(void)p; (void)d;
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.mailbox_cap = 8;
	m1_got_down = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, m1_watch, loop, &o, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(m1_got_down, ==, 1);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- M2/D3: link semantics.  (a) a non-trapping peer is KILLED by a
 * linked abnormal exit with the same reason; (b) it hears nothing on a
 * linked normal exit; (c) a trapping peer gets 'E' for both.  Pre-fix:
 * (a) the peer kept running, (b) it got an 'E' anyway. ---- */
struct m2_st {
	xtc_loop_t *loop;
	int child_reason;    /* reason the linked child exits with */
	int trap;            /* parent traps exits */
	int unlink;          /* parent unlinks the child before it exits */
	int parent_reason;   /* parent's DOWN reason, seen by the observer */
	int parent_down;
	int got_e, e_reason; /* parent saw an 'E' (trap) */
	int survived;        /* parent ran past its wait */
};
static void
m2_child(void *a)
{
	struct m2_st *s = a;
	(void)xtc_proc_sleep(2 * F155_MS);
	(void)xtc_exit_self(s->child_reason);
}
static void
m2_parent(void *a)
{
	struct m2_st *s = a;
	xtc_pid_t c;
	void *m = NULL; size_t n = 0;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	if (s->trap)
		munit_assert_int(xtc_proc_trap_exit(1), ==, 0);
#endif
	munit_assert_int(xtc_proc_spawn_link(s->loop, m2_child, s, NULL, &c),
	    ==, XTC_OK);
	if (s->unlink)
		munit_assert_int(xtc_unlink(c), ==, XTC_OK);
	if (xtc_recv(&m, &n, 100 * F155_MS) == XTC_OK) {
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (n > 0 && *(char *)m == 'E' &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			s->got_e = 1;
			s->e_reason = di.reason;
		}
		xtc_free(m);
	}
	s->survived = 1;
}
static void
m2_observer(void *a)
{
	struct m2_st *s = a;
	xtc_pid_t pp;
	uint64_t ref;
	void *m = NULL; size_t n = 0;
	munit_assert_int(xtc_proc_spawn_monitor(s->loop, m2_parent, s, NULL,
	    &pp, &ref), ==, XTC_OK);
	if (xtc_recv(&m, &n, 2000 * F155_MS) == XTC_OK) {
		xtc_pid_t dp; int r;
		if (xtc_down_decode(m, n, &dp, &r) == XTC_OK) {
			s->parent_down = 1;
			s->parent_reason = r;
		}
		xtc_free(m);
	}
}
static void
m2_run(struct m2_st *s)
{
	xtc_loop_t *loop;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	s->loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, m2_observer, s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}
static MunitResult
test_link_semantics(const MunitParameter p[], void *d)
{
	struct m2_st s;
	(void)p; (void)d;
	/* (a) abnormal exit kills a non-trapping peer with the same reason */
	memset(&s, 0, sizeof s); s.child_reason = 7;
	m2_run(&s);
	munit_assert_int(s.parent_down, ==, 1);
	munit_assert_int(s.survived, ==, 0);
	munit_assert_int(s.got_e, ==, 0);
	munit_assert_int(s.parent_reason, ==, 7);
	/* (b) normal exit is silent to a non-trapping peer */
	memset(&s, 0, sizeof s); s.child_reason = 0;
	m2_run(&s);
	munit_assert_int(s.survived, ==, 1);
	munit_assert_int(s.got_e, ==, 0);
	munit_assert_int(s.parent_reason, ==, 0);
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	/* (c) a trapping peer gets 'E' (abnormal and normal) and lives */
	memset(&s, 0, sizeof s); s.child_reason = 7; s.trap = 1;
	m2_run(&s);
	munit_assert_int(s.survived, ==, 1);
	munit_assert_int(s.got_e, ==, 1);
	munit_assert_int(s.e_reason, ==, 7);
	memset(&s, 0, sizeof s); s.child_reason = 0; s.trap = 1;
	m2_run(&s);
	munit_assert_int(s.survived, ==, 1);
	munit_assert_int(s.got_e, ==, 1);
	munit_assert_int(s.e_reason, ==, 0);
	/* (d) xtc_unlink removes both ends: the child's abnormal exit then
	 * neither kills the parent nor, trapping, sends it an 'E'.  Before
	 * the fix only the caller's end went, and the child's end still
	 * reached the parent. */
	memset(&s, 0, sizeof s); s.child_reason = 7; s.unlink = 1;
	m2_run(&s);
	munit_assert_int(s.survived, ==, 1);
	munit_assert_int(s.parent_reason, ==, 0);
	memset(&s, 0, sizeof s); s.child_reason = 7; s.unlink = 1; s.trap = 1;
	m2_run(&s);
	munit_assert_int(s.survived, ==, 1);
	munit_assert_int(s.got_e, ==, 0);
	/* off a proc */
	munit_assert_int(xtc_proc_trap_exit(1), ==, XTC_E_STATE);
#endif
	return MUNIT_OK;
}

/* ---- M3/D2: xtc_exit_pid interrupts a proc parked in xtc_proc_sleep
 * (and on a semaphore).  Pre-fix the DOWN came when the 3 s sleep ended
 * (2.999 s), and the sem-parked proc never died. ---- */
static int64_t m3_lat_ns;
static int m3_reason, m3_status;
static void
m3_sleeper(void *a) { (void)a; (void)xtc_proc_sleep(3000 * F155_MS); }
static void
m3_killer(void *a)
{
	xtc_loop_t *loop = xtc_proc_userdata();
	xtc_pid_t t;
	uint64_t ref;
	void *m = NULL; size_t n = 0;
	int64_t t0;
	(void)a;
	munit_assert_int(xtc_proc_spawn_monitor(loop, m3_sleeper, NULL, NULL,
	    &t, &ref), ==, XTC_OK);
	(void)xtc_proc_sleep(2 * F155_MS);
	t0 = xtc_clock_mono();
	munit_assert_int(xtc_exit_pid_timeout(t, 9, 1000 * F155_MS,
	    &m3_status), ==, XTC_OK);
	if (xtc_recv(&m, &n, 5000 * F155_MS) == XTC_OK) {
		xtc_pid_t dp;
		m3_lat_ns = xtc_clock_mono() - t0;
		(void)xtc_down_decode(m, n, &dp, &m3_reason);
		xtc_free(m);
	}
}
static void
m3_killer_entry(void *a)
{
	(void)xtc_proc_set_userdata(((void **)a)[0]);
	m3_killer(((void **)a)[1]);
}
static void
m3_run(int sem)
{
	xtc_loop_t *loop;
	void *args[2];
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	args[0] = loop; args[1] = sem ? (void *)1 : NULL;
	m3_lat_ns = -1; m3_reason = -1; m3_status = -1;
	munit_assert_int(xtc_proc_spawn(loop, m3_killer_entry, args, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}
static MunitResult
test_kill_interrupts_park(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	m3_run(0);
	(void)m3_run;
	munit_assert_int(m3_status, ==, XTC_KILL_DELIVERED);
	munit_assert_int(m3_reason, ==, 9);
	munit_assert_int64(m3_lat_ns, >=, 0);
	munit_assert_int64(m3_lat_ns, <, 500 * F155_MS);
	/* The sem-parked case is the sync lane's (sync.c delivers at its
	 * own safe point); here only the wake itself is proc.c's. */
	return MUNIT_OK;
}

/*
 * A proc parked in xtc_send_wait when its executor is destroyed (davros
 * report 67).  It never unwinds, so the scope finalizer that unlinks its
 * heap wait node from the target's mailbox never ran: the node, its
 * notify, and the target it pinned leaked, and when the waiter's loop
 * was finalized before the target's, the target's teardown woke the
 * node's waiter through its freed task (AddressSanitizer: a
 * heap-use-after-free in notify_give_locked).  The teardown now unlinks
 * and frees the node first, for every loop of the executor before any
 * of them is finalized.  Both orders: the waiter on loop 0 with the
 * full mailbox on loop 1, and the reverse.  The allocation auditor sees
 * nothing left, which also fails this test on the old library without a
 * sanitizer.
 *
 * And a waiter that another loop carries (/send_wait_exec_destroyed_stolen):
 * a migratable sender spawned on loop 2 behind a proc that keeps that
 * loop busy, so idle loop 0 steals it, and it parks there; the full
 * mailbox is on loop 1, which a spinner keeps from stealing.  Its wake
 * goes through loop 0, the first loop the destroy frees, so its node
 * has to be gone before ANY loop is: with only a per-loop unlink, loop
 * 1's teardown wrote the wake into loop 0's freed inbox
 * (AddressSanitizer: a heap-use-after-free in __inbox_stack_push).
 */
#define FWD_MS (1000LL * 1000)
static xtc_pid_t g_fwd_sink;
static int g_fwd_parked, g_fwd_returned, g_fwd_carrier;

static void
fwd_sink(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(3600LL * 1000 * FWD_MS);
}

static void
fwd_waiter(void *arg)
{
	(void)arg;
	xtc_atomic_store_i32(&g_fwd_carrier, xtc_exec_loop_id(),
	    xtc_mo_seq_cst);
	(void)xtc_send(g_fwd_sink, "a", 1); /* the cap is 1: now full */
	xtc_atomic_store_i32(&g_fwd_parked, 1, xtc_mo_seq_cst);
	(void)xtc_send_wait(g_fwd_sink, "b", 1, XTC_FOREVER);
	xtc_atomic_store_i32(&g_fwd_returned, 1, xtc_mo_seq_cst);
}

static void
fwd_stopper(void *arg)
{
	int i;
	for (i = 0; i < 2000 &&
	    !xtc_atomic_load_i32(&g_fwd_parked, xtc_mo_seq_cst); i++)
		(void)xtc_proc_sleep(1 * FWD_MS);
	(void)xtc_proc_sleep(20 * FWD_MS); /* parked in the wait */
	(void)xtc_exec_stop(arg);
}

/* One executor: the waiter on loop `wl`, the full mailbox on the other. */
static void
fwd_run(int wl)
{
	xtc_exec_t *e;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;

	xtc_atomic_store_i32(&g_fwd_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fwd_returned, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e), ==, XTC_OK);
	xtc_exec_set_service_mode(e, 1);
	o.mailbox_cap = 1;
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1 - wl), fwd_sink,
	    NULL, &o, &g_fwd_sink), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, wl), fwd_waiter, NULL,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, wl), fwd_stopper, e,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	xtc_exec_destroy(e);
	munit_assert_int(xtc_atomic_load_i32(&g_fwd_parked, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_fwd_returned, xtc_mo_seq_cst),
	    ==, 0);
}

/* Spawns the migratable waiter on its own loop and keeps the loop busy
 * until another loop has stolen and started it. */
static void
fwd_hog(void *arg)
{
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	int64_t t0 = xtc_clock_mono();

	o.migratable = 1;
	if (xtc_proc_spawn(arg, fwd_waiter, NULL, &o, NULL) != XTC_OK)
		return;
	while (xtc_atomic_load_i32(&g_fwd_carrier, xtc_mo_seq_cst) < 0 &&
	    xtc_clock_mono() - t0 < 5000 * FWD_MS)
		;
	(void)xtc_proc_sleep(3600LL * 1000 * FWD_MS);
}

/* A loop that always has work to run does not steal. */
static void
fwd_spinner(void *arg)
{
	(void)arg;
	for (;;)
		xtc_yield();
}

static MunitResult
test_send_wait_exec_destroyed_stolen(const MunitParameter p[], void *d)
{
	xtc_exec_t *e;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_fwd_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fwd_returned, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fwd_carrier, -1, xtc_mo_seq_cst);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &e), ==, XTC_OK);
	xtc_exec_set_service_mode(e, 1);
	o.mailbox_cap = 1;
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1), fwd_sink, NULL,
	    &o, &g_fwd_sink), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1), fwd_spinner, NULL,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 2), fwd_hog,
	    xtc_exec_loop(e, 2), NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), fwd_stopper, e,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	xtc_exec_destroy(e);
	munit_assert_int(xtc_atomic_load_i32(&g_fwd_parked, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_fwd_returned, xtc_mo_seq_cst),
	    ==, 0);
	/* The case is the waiter parked on loop 0.  Where no steal happened
	 * (loop 0's thread did not run in time) this run did not make it. */
	if (xtc_atomic_load_i32(&g_fwd_carrier, xtc_mo_seq_cst) != 0) {
		munit_logf(MUNIT_LOG_INFO, "the waiter ran on loop %d, not "
		    "the stealing loop", xtc_atomic_load_i32(&g_fwd_carrier,
		    xtc_mo_seq_cst));
		return MUNIT_SKIP;
	}
	return MUNIT_OK;
}

static MunitResult
test_send_wait_exec_destroyed(const MunitParameter p[], void *d)
{
	size_t c0 = 0, c1 = 0;
	int wl;
	(void)p; (void)d;

	fwd_run(0); /* unaudited: the process-wide caches are made once */
	fwd_run(1);
	for (wl = 0; wl < 2; wl++) {
		munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
		xtc_alloc_audit_stats(&c0, NULL);
		fwd_run(wl);
		xtc_alloc_audit_stats(&c1, NULL);
		(void)xtc_runtime_set_alloc_audit(0);
		munit_assert_size(c1, ==, c0);
	}
	return MUNIT_OK;
}

/* ---- M10: procs on more than 64 loops.  Pre-fix the 65th loop's spawn
 * failed with XTC_E_NOMEM. ---- */
#define M10_NL 80
static int m10_ran;
static void
m10_proc(void *a)
{
	(void)a;
	xtc_atomic_fetch_add_i32(&m10_ran, 1, xtc_mo_seq_cst);
}
static MunitResult
test_many_loops(const MunitParameter p[], void *d)
{
	xtc_exec_t *e;
	int i;
	(void)p; (void)d;
	xtc_atomic_store_i32(&m10_ran, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = M10_NL }, &e), ==, XTC_OK);
	for (i = 0; i < M10_NL; i++)
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, i), m10_proc,
		    NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&m10_ran, xtc_mo_seq_cst), ==,
	    M10_NL);
	xtc_exec_destroy(e);
	return MUNIT_OK;
}

/*
 * Every payload a receive hands out, and every payload a match
 * predicate is shown, is aligned for a long double (2.8).  Messages of
 * a uint64_t and a long double are sent from a byte buffer at offsets
 * 0..7, once small (the predicate sees them inside the envelope) and
 * once over 256 bytes (in their own block); the predicate and the
 * receiver both read them as typed values.  Through v2026.12.04 a small
 * payload sat at offset 56 of its envelope, so a predicate saw it at 8
 * (mod 16): UBSan's alignment check fails the long double read.
 */
struct al_msg {
	uint64_t    u;
	long double ld;
	char        big[1];   /* sized at send time: 1 or 300 bytes */
};

static int g_alm_bad, g_alm_got;

static int
alm_ok(const void *data, size_t size)
{
	const struct al_msg *m = data;
	return size >= offsetof(struct al_msg, big) &&
	    (uintptr_t)data % _Alignof(struct al_msg) == 0 &&
	    m->ld == (long double)m->u + 0.5L;    /* the typed reads */
}

static int
alm_match(const void *data, size_t size, void *u)
{
	(void)u;
	if (!alm_ok(data, size))
		g_alm_bad++;
	return 1;
}

static void
alm_receiver(void *arg)
{
	void *m;
	size_t n;
	(void)arg;
	while (g_alm_got < 16 && xtc_recv_match(alm_match, NULL, &m, &n,
	    1000LL * 1000 * 1000) == XTC_OK) {
		if (!alm_ok(m, n))
			g_alm_bad++;
		g_alm_got++;
		xtc_free(m);
	}
}

static MunitResult
test_recv_payload_aligned(const MunitParameter p[], void *d)
{
	unsigned char raw[offsetof(struct al_msg, big) + 300 + 8];
	xtc_loop_t *loop;
	struct al_msg m;
	xtc_pid_t pid;
	size_t off, size;
	(void)p; (void)d;

	g_alm_bad = g_alm_got = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, alm_receiver, NULL, NULL, &pid),
	    ==, XTC_OK);
	memset(raw, 0, sizeof raw);
	for (off = 0; off < 16; off++) {
		memset(&m, 0, sizeof m);
		m.u = off;
		m.ld = (long double)off + 0.5L;
		size = off < 8 ? sizeof m : offsetof(struct al_msg, big) + 300;
		memcpy(raw + off % 8, &m, offsetof(struct al_msg, big));
		munit_assert_int(xtc_send(pid, raw + off % 8, size), ==, XTC_OK);
	}
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_alm_got, ==, 16);
	munit_assert_int(g_alm_bad, ==, 0);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/send_recv_basic",   test_send_recv_basic,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/self",              test_self,             NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/proc_loop",         test_proc_loop,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/userdata",          test_userdata,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/selective_receive", test_selective_receive,NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/monitor",           test_monitor,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/demonitor", test_demonitor, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/send_wait", test_send_wait, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/send_wait_exec_destroyed", test_send_wait_exec_destroyed, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_wait_exec_destroyed_stolen",
	    test_send_wait_exec_destroyed_stolen, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/spawn_monitor_atomic", test_spawn_monitor_atomic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/spawn_link_atomic",  test_spawn_link_atomic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/spawn_rel_needs_proc", test_spawn_rel_needs_proc, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_decode_ex",      test_down_decode_ex_exit_vs_signal, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_decode_noconnection", test_down_decode_noconnection, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_reason_negative", test_exit_reason_negative, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_kind_killed", test_down_kind_killed, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recv_inf_parks",    test_recv_inf_parks,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mailbox_stats",     test_mailbox_stats,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/save_queue_cap",    test_save_queue_cap,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_contain",     test_fault_contain,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_early_contain", test_fault_early_contain, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_user_frame_kind", test_fault_user_frame_kind, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recovery_registry", test_recovery_registry, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_escalate",    test_fault_escalate,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_guard_altstack", test_fault_guard_altstack, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/small_thread_stack", test_small_thread_stack, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_recovery_unpoisons", test_fault_recovery_unpoisons, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_keeps_signal_mask", test_exit_keeps_signal_mask, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fault_keeps_signal_mask", test_fault_keeps_signal_mask, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/proc_at_exit",      test_proc_at_exit,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pid_local_id_ceiling", test_pid_local_id_ceiling, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pid_gen_no_wrap", test_pid_gen_no_wrap, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cancel_poll",       test_cancel_poll,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mask_enter_leave",  test_mask_enter_leave, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mask_nesting",      test_mask_nesting,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/arena_group_discard", test_arena_group_discard, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/arena_group_wedged",  test_arena_group_wedged,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_pid_deadline", test_exit_pid_deadline, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_pid_deadline_unknown", test_exit_pid_deadline_unknown, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_wake_is_not_timeout", test_wait_fd_wake_is_not_timeout, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_kill_releases_registration", test_wait_fd_kill_releases_registration, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/wait_fd_mailbox_wake_not_lost", test_wait_fd_mailbox_wake_not_lost, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_kill_wake_not_lost", test_wait_fd_kill_wake_not_lost, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_closed_fd_is_inval", test_wait_fd_closed_fd_is_inval, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fd_fd_only", test_wait_fd_fd_only, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/at_exit_park_after_kill", test_at_exit_park_after_kill, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/at_exit_park_clean_control", test_at_exit_park_clean_control, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/cross_thread_send_wakes", test_cross_thread_send_wakes, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/recv_match_reused_user", test_recv_match_reused_user, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recv_nomem_keeps_order", test_recv_nomem_keeps_order, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recv_mark", test_recv_mark, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/recv_match_info", test_recv_match_info, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_bypasses_full_mailbox", test_down_bypasses_full_mailbox, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link_semantics", test_link_semantics, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/kill_interrupts_park", test_kill_interrupts_park, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/many_loops", test_many_loops, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/bare_coro_not_a_proc", test_bare_coro_not_a_proc, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/recv_payload_aligned", test_recv_payload_aligned, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m8/proc", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
