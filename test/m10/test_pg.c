/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_pg.c
 *	R6 process groups (xtc_pg_subscribe/leave/members/send) over the
 *	duplicate-key registry.  A group of subscriber procs each parks in
 *	xtc_recv; the test joins their pids to a group and broadcasts, then
 *	asserts every subscriber received exactly the broadcast.
 */

#include <stdint.h>
#include <string.h>

#include "munit.h"
#include "io_pipe_compat.h"   /* portable pipe pair (sockets on Windows) */
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_reg.h"
#include "xtc_pg.h"
#include "xtc_int.h"

/* ---------- membership (no procs) ---------- */

static int
count_cb(xtc_pid_t pid, void *user)
{
	int *n = user;
	(void)pid;
	(*n)++;
	return 0;
}

static MunitResult
test_pg_membership(const MunitParameter p[], void *d)
{
	xtc_reg_t *r = NULL;
	xtc_pid_t a = { 0, 1, 1 }, b = { 0, 2, 1 }, c = { 0, 3, 1 };
	int n;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	munit_assert_int(xtc_pg_subscribe(r, "g", a), ==, XTC_OK);
	munit_assert_int(xtc_pg_subscribe(r, "g", b), ==, XTC_OK);
	munit_assert_int(xtc_pg_subscribe(r, "g", c), ==, XTC_OK);
	munit_assert_int(xtc_pg_subscribe(r, "g", a), ==, XTC_OK);  /* idempotent */
	n = 0;
	munit_assert_int(xtc_pg_members(r, "g", count_cb, &n), ==, 3);
	munit_assert_int(n, ==, 3);

	munit_assert_int(xtc_pg_unsubscribe(r, "g", b), ==, XTC_OK);
	n = 0;
	munit_assert_int(xtc_pg_members(r, "g", count_cb, &n), ==, 2);
	munit_assert_int(xtc_pg_unsubscribe(r, "g", b), ==, XTC_E_NOTFOUND);

	/* An empty group sends to nobody. */
	munit_assert_int(xtc_pg_send(r, "empty", "x", 1), ==, 0);

	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/* ---------- broadcast to live subscribers ---------- */

struct sub_state {
	int got;
	int value;
};

static void
sub_proc(void *arg)
{
	struct sub_state *s = arg;
	void *msg = NULL; size_t sz = 0;
	if (xtc_recv(&msg, &sz, 2LL * 1000 * 1000 * 1000) == XTC_OK) {
		if (sz == sizeof(int)) s->value = *(int *)msg;
		xtc_atomic_store_i32(&s->got, 1, xtc_mo_seq_cst);
		if (msg) __os_free(msg);
	}
}

static MunitResult
test_pg_broadcast(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_reg_t *r = NULL;
	struct sub_state st[4];
	xtc_pid_t pid[4];
	int i, sent, payload = 7;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	/* Spawn four subscribers, each parked in recv, and join their pids
	 * to the group.  Spawning does not run them yet (cooperative loop),
	 * so joining here races nothing. */
	for (i = 0; i < 4; i++) {
		memset(&st[i], 0, sizeof st[i]);
		munit_assert_int(xtc_proc_spawn(loop, sub_proc, &st[i], NULL,
		    &pid[i]), ==, XTC_OK);
		munit_assert_int(xtc_pg_subscribe(r, "topic", pid[i]), ==, XTC_OK);
	}

	/* Broadcast before running the loop; the messages queue in each
	 * subscriber's mailbox and are delivered when the loop runs. */
	sent = xtc_pg_send(r, "topic", &payload, sizeof payload);
	munit_assert_int(sent, ==, 4);

	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	for (i = 0; i < 4; i++) {
		munit_assert_int(xtc_atomic_load_i32(&st[i].got,
		                     xtc_mo_seq_cst),
		    ==, 1);
		munit_assert_int(st[i].value, ==, 7);
	}

	xtc_reg_destroy(r);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---------- owned broadcast: N - 1 copies ---------- */

/* xtc_pg_send_owned hands the caller's buffer itself to the last member
 * and copies it for the others: with one member no copy at all.  A
 * plain xtc_pg_send copies for every member, so a group of one cost a
 * copy of the whole payload (rexis PUBLISH built the frame, then copied
 * it again).  Checked by address: the single subscriber must receive
 * the very block the publisher allocated; with 3 subscribers exactly
 * one of them does. */
#define OWN_SZ 4096
static void *g_own_buf;
static int g_own_same, g_own_got;

static void
own_sub(void *arg)
{
	void *msg = NULL;
	size_t sz = 0;
	(void)arg;
	if (xtc_recv(&msg, &sz, 2LL * 1000 * 1000 * 1000) == XTC_OK) {
		if (sz == OWN_SZ && ((unsigned char *)msg)[OWN_SZ - 1] == 0x5a)
			xtc_atomic_fetch_add_i32(&g_own_got, 1, xtc_mo_seq_cst);
		if (msg == g_own_buf)
			xtc_atomic_fetch_add_i32(&g_own_same, 1,
			    xtc_mo_seq_cst);
		xtc_free(msg);
	}
}

static MunitResult
test_pg_send_owned(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_reg_t *r = NULL;
	xtc_pid_t pid;
	int n, i, sent;
	(void)p; (void)d;

	for (n = 1; n <= 3; n += 2) {
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);
		for (i = 0; i < n; i++) {
			munit_assert_int(xtc_proc_spawn(loop, own_sub, NULL,
			    NULL, &pid), ==, XTC_OK);
			munit_assert_int(xtc_pg_subscribe(r, "t", pid), ==, XTC_OK);
		}
		xtc_atomic_store_i32(&g_own_same, 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_own_got, 0, xtc_mo_seq_cst);
		munit_assert_not_null(g_own_buf = xtc_malloc(OWN_SZ));
		memset(g_own_buf, 0x5a, OWN_SZ);
		sent = xtc_pg_send_owned(r, "t", g_own_buf, OWN_SZ);
		munit_assert_int(sent, ==, n);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		munit_assert_int(xtc_atomic_load_i32(&g_own_got,
		                     xtc_mo_seq_cst),
		    ==, n);
		munit_assert_int(xtc_atomic_load_i32(&g_own_same,
		                     xtc_mo_seq_cst),
		    ==, 1);
		xtc_reg_destroy(r);
		xtc_loop_destroy(loop);
	}
	/* No member: the buffer is freed, 0 sent (ASan/valgrind: no leak). */
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);
	munit_assert_int(xtc_pg_send_owned(r, "none", xtc_malloc(64), 64), ==,
	    0);
	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/* ---------- xtc_pg_count (2.5, davros report 29.3) ----------
 *
 * The member count without a visitor.  Every group cap needs it, and
 * before it a caller had to pass a do-nothing callback that the
 * registry then invoked under its own lock once per member.
 */
static MunitResult
test_pg_count(const MunitParameter p[], void *d)
{
	xtc_reg_t *r = NULL;
	xtc_pid_t a = { 0, 1, 1 }, b = { 0, 2, 1 }, c = { 0, 3, 1 };
	int n;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	/* A group nobody joined counts 0, not an error: subscribe is
	 * idempotent and leaves no other trace, so "no members" and
	 * "never subscribed to" are the same state. */
	munit_assert_int(xtc_pg_count(r, "g"), ==, 0);

	munit_assert_int(xtc_pg_subscribe(r, "g", a), ==, XTC_OK);
	munit_assert_int(xtc_pg_subscribe(r, "g", b), ==, XTC_OK);
	munit_assert_int(xtc_pg_subscribe(r, "g", c), ==, XTC_OK);
	munit_assert_int(xtc_pg_count(r, "g"), ==, 3);
	/* Idempotent join does not double-count. */
	munit_assert_int(xtc_pg_subscribe(r, "g", a), ==, XTC_OK);
	munit_assert_int(xtc_pg_count(r, "g"), ==, 3);

	/* It agrees with the visitor walk it replaces, which is the
	 * property that matters: one must never drift from the other. */
	n = 0;
	munit_assert_int(xtc_pg_members(r, "g", count_cb, &n), ==,
	    xtc_pg_count(r, "g"));
	munit_assert_int(n, ==, 3);

	munit_assert_int(xtc_pg_unsubscribe(r, "g", b), ==, XTC_OK);
	munit_assert_int(xtc_pg_count(r, "g"), ==, 2);

	/* Another key's members are not this key's. */
	munit_assert_int(xtc_pg_subscribe(r, "other", a), ==, XTC_OK);
	munit_assert_int(xtc_pg_count(r, "g"), ==, 2);
	munit_assert_int(xtc_pg_count(r, "other"), ==, 1);

	/* Dropping a pid everywhere (what an exit reaping does) is
	 * reflected. */
	munit_assert_int(xtc_reg_drop_pid(r, a), ==, 2);
	munit_assert_int(xtc_pg_count(r, "g"), ==, 1);
	munit_assert_int(xtc_pg_count(r, "other"), ==, 0);

	munit_assert_int(xtc_pg_count(NULL, "g"), ==, XTC_E_INVAL);
	munit_assert_int(xtc_pg_count(r, NULL), ==, XTC_E_INVAL);

	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/* ---------- xtc_pg_wake (2.5, davros report 29.6) ----------
 *
 * Wake a group with no message.  Each member parks in xtc_proc_wait_fd
 * on a pipe nobody writes, with a deadline long enough that only the
 * wake can end the wait early; every one must come back with
 * XTC_WAIT_WAKE well before it.
 *
 * Each member subscribes and then parks on a TIMER before its wait_fd,
 * and the waker fires as soon as everyone has joined -- so every wake
 * lands while its target is parked on something that arms NO receive
 * waker, and must therefore be STORED for the wait_fd that follows.
 * That is the case a group wake built on the pre-2.5 xtc_proc_wake
 * dropped, and planted bug 200 (WAKE_NOSTORE) turns this test red.
 * Without the timer the single loop runs every member to its park
 * before the waker gets the CPU, so the wake would always find a
 * parked target and the stored path would go untested.
 */
#define PGW_N 4
#define PGW_TIMEOUT_NS (2000LL * 1000 * 1000)

static int g_pgw_rc[PGW_N], g_pgw_rev[PGW_N], g_pgw_early[PGW_N];
/* One pipe per member: a live fd registration admits ONE waiter per
 * loop (xtc_proc_wait_fd returns XTC_E_INVAL to the second), so sharing
 * one pipe here would test the duplicate reject, not the wake. */
static int g_pgw_pipe[PGW_N][2];
static xtc_reg_t *g_pgw_reg;
static int g_pgw_woken;

static void
pgw_member(void *arg)
{
	int k = (int)(intptr_t)arg;
	uint32_t rev = 0;
	int64_t t0 = xtc_clock_mono();

	(void)xtc_pg_subscribe(g_pgw_reg, "g", xtc_self());
	/* Parked on a timer, not on a receive waker: the group's wake has
	 * nothing to fire and must be stored for the wait below. */
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	g_pgw_rc[k] = xtc_proc_wait_fd(g_pgw_pipe[k][0],
	    XTC_IO_READABLE | XTC_WAIT_FD_ONLY, PGW_TIMEOUT_NS, &rev);
	g_pgw_rev[k] = (int)rev;
	g_pgw_early[k] = (xtc_clock_mono() - t0) < PGW_TIMEOUT_NS / 2;
}

/* Wake the group as soon as every member has joined: they are all in
 * their timer park by then, so none has a receive waker armed. */
static void
pgw_waker(void *arg)
{
	(void)arg;
	while (xtc_pg_count(g_pgw_reg, "g") < PGW_N)
		(void)xtc_proc_sleep(1000LL * 1000);
	g_pgw_woken = xtc_pg_wake(g_pgw_reg, "g");
}

static MunitResult
test_pg_wake(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	int i;
	(void)p; (void)d;

	memset(g_pgw_rc, 0, sizeof g_pgw_rc);
	memset(g_pgw_rev, 0, sizeof g_pgw_rev);
	memset(g_pgw_early, 0, sizeof g_pgw_early);
	g_pgw_woken = -1;

	for (i = 0; i < PGW_N; i++)
		munit_assert_int(xtc_test_make_pipe(&g_pgw_pipe[i][0],
		    &g_pgw_pipe[i][1]), ==, 0);
	munit_assert_int(xtc_reg_create(&g_pgw_reg), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	for (i = 0; i < PGW_N; i++)
		munit_assert_int(xtc_proc_spawn(loop, pgw_member,
		    (void *)(intptr_t)i, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, pgw_waker, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(g_pgw_woken, ==, PGW_N);
	for (i = 0; i < PGW_N; i++) {
		munit_logf(MUNIT_LOG_INFO, "member %d: rc=%d rev=0x%x early=%d",
		    i, g_pgw_rc[i], (unsigned)g_pgw_rev[i], g_pgw_early[i]);
		munit_assert_int(g_pgw_rc[i], ==, XTC_OK);
		munit_assert_int(g_pgw_rev[i] & XTC_WAIT_WAKE, ==,
		    (int)XTC_WAIT_WAKE);
		munit_assert_int(g_pgw_rev[i] & XTC_WAIT_TIMEOUT, ==, 0);
		munit_assert_int(g_pgw_early[i], ==, 1);
	}

	for (i = 0; i < PGW_N; i++)
		xtc_test_close_pipe(g_pgw_pipe[i][0], g_pgw_pipe[i][1]);
	xtc_reg_destroy(g_pgw_reg);
	xtc_loop_destroy(loop);

	/* An empty group wakes nobody; bad arguments are rejected. */
	munit_assert_int(xtc_reg_create(&g_pgw_reg), ==, XTC_OK);
	munit_assert_int(xtc_pg_wake(g_pgw_reg, "none"), ==, 0);
	munit_assert_int(xtc_pg_wake(NULL, "g"), ==, XTC_E_INVAL);
	munit_assert_int(xtc_pg_wake(g_pgw_reg, NULL), ==, XTC_E_INVAL);
	xtc_reg_destroy(g_pgw_reg);
	return MUNIT_OK;
}

/*
 * What the wake does NOT do: end a member's xtc_recv.  xtc_proc_wake's
 * contract has xtc_recv absorb a wake (its condition is the mailbox,
 * re-checked under the lock that parks it), so a member parked in
 * xtc_recv stays parked to its timeout.  Through 2.7 xtc_pg.h and
 * xtc_pg(3) said the recv returned; nothing tested it.
 */
static xtc_reg_t *g_pgr_reg;
static int g_pgr_rc, g_pgr_woken;
static int64_t g_pgr_ns;

static void
pgr_member(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	int64_t t0;

	(void)arg;
	(void)xtc_pg_subscribe(g_pgr_reg, "g", xtc_self());
	t0 = xtc_clock_mono();
	g_pgr_rc = xtc_recv(&m, &n, 300LL * 1000 * 1000);
	g_pgr_ns = xtc_clock_mono() - t0;
	if (g_pgr_rc == XTC_OK)
		xtc_free(m);
}

static void
pgr_waker(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(50LL * 1000 * 1000);   /* the member is parked */
	g_pgr_woken = xtc_pg_wake(g_pgr_reg, "g");
}

static MunitResult
test_pg_wake_recv(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	(void)p; (void)d;

	g_pgr_rc = 1;
	g_pgr_woken = -1;
	munit_assert_int(xtc_reg_create(&g_pgr_reg), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, pgr_member, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, pgr_waker, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_pgr_woken, ==, 1);
	munit_assert_int(g_pgr_rc, ==, XTC_E_TIMEDOUT);
	munit_assert_int64(g_pgr_ns, >=, 250LL * 1000 * 1000);
	xtc_reg_destroy(g_pgr_reg);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/membership", test_pg_membership, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/broadcast",  test_pg_broadcast,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_owned", test_pg_send_owned, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/count",      test_pg_count,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake",       test_pg_wake,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wake_recv",  test_pg_wake_recv,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10.6/pg", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
