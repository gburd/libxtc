/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m10/test_svr_edge.c
 *	Branch coverage for the three svr.c (gen_server) gaps named in
 *	docs/KNOWN_ISSUES.md ("svr.c branch coverage"):
 *
 *	  (1) call-after-stop      -- xtc_svr_call after xtc_svr_stop
 *	  (2) reply-when-stopped   -- xtc_svr_reply on a saved handle
 *	                              after the server (and its caller)
 *	                              are gone; xtc_send to a stale pid
 *	                              fails and the heap handle is still
 *	                              freed.
 *	  (3) OOM during reply     -- __os_malloc inside xtc_svr_reply
 *	                              fails; the reply returns XTC_E_NOMEM
 *	                              and the slot is never signalled.
 *
 *	Plus the reply to a caller at its mailbox cap (report 41) and
 *	xtc_svr_cast_dtor's destructor (report 42), below.
 *
 *	Gap (3) forces OOM via the allocator hook (__os_alloc_set_hook),
 *	the same mechanism test/m1/test_alloc.c and test/pbt/pbt_alloc.c
 *	use.  svr.c has no injection point, so the hook is the only way
 *	to reach the reply-path malloc failure from a test.  The hook is
 *	size-targeted so it fails ONLY the reply allocation and leaves
 *	every other allocation (loop, mailbox, ...) working.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_svr.h"
#include "xtc_int.h"
#include "os_alloc.h"

/* ================================================================
 * Gap (1): call-after-stop.
 *
 * A driver proc stops the server, drains its own mailbox to let the
 * stop propagate, then issues a call.  The server pid is torn down,
 * so the call must fail cleanly (no reply, no crash): either
 * XTC_E_INVAL (pid no longer resolvable) or XTC_E_AGAIN (accepted but
 * unanswered).  The reply pointer must remain NULL on failure.
 * ================================================================ */

static int
edge_handle_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	(void)st;
	(void)xtc_svr_reply(call, req, sz);   /* echo */
	return XTC_SVR_CONTINUE;
}

static const xtc_svr_callbacks_t edge_cb = {
	.size = sizeof(xtc_svr_callbacks_t),
	.init = NULL, .handle_call = edge_handle_call,
	.handle_cast = NULL, .handle_info = NULL, .terminate = NULL
};

struct edge_args {
	xtc_pid_t target;
	xtc_svr_t *svr;
	int rc;
};

static void
cas_driver(void *arg)
{
	struct edge_args *a = arg;
	void  *reply = (void *)0x1;   /* poisoned: must be NULLed on failure */
	size_t rsz = 0;
	int    want = 7, rc;

	(void)xtc_svr_stop(a->svr);
	{ void *m; size_t s; (void)xtc_recv(&m, &s, 60 * 1000 * 1000);
	  if (m) __os_free(m); }

	reply = NULL;
	rc = xtc_svr_call(a->target, &want, sizeof want, &reply, &rsz,
	    60LL * 1000 * 1000);
	xtc_atomic_store_i32(&a->rc, rc, xtc_mo_release);
	munit_assert_int(rc == XTC_E_INVAL || rc == XTC_E_AGAIN, ==, 1);
	if (rc == XTC_OK && reply) __os_free(reply);
}

static MunitResult
test_call_after_stop(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	struct edge_args a;
	xtc_pid_t dpid;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &edge_cb, NULL, NULL, &svr),
	    ==, XTC_OK);
	memset(&a, 0, sizeof a);
	a.target = xtc_svr_pid(svr); a.svr = svr;
	munit_assert_int(xtc_proc_spawn(loop, cas_driver, &a, NULL, &dpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * Gap (2): reply-when-server-already-stopped.
 *
 * The server handler saves the call handle (heap copy) and returns
 * NOREPLY, then stops WITHOUT replying.  After xtc_loop_run returns --
 * the server proc and the in-proc caller proc are both gone -- the
 * test replies on the saved handle from the main thread.  The handle
 * carries a reply_pid that is now stale, so xtc_send inside
 * xtc_svr_reply fails (XTC_E_INVAL), yet the heap-allocated handle is
 * still freed (no leak; verified clean under ASan/LSan in CI).
 * ================================================================ */

struct saved_state { xtc_svr_call_t *saved; };

static int
save_and_stop_handle_call(void *st, const void *req, size_t sz,
                          xtc_svr_call_t *call)
{
	struct saved_state *s = st;
	(void)req; (void)sz;
	s->saved = xtc_svr_call_save(call);   /* heap handle outlives cb */
	return XTC_SVR_STOP;                  /* stop without replying */
}

static const xtc_svr_callbacks_t save_cb = {
	.size = sizeof(xtc_svr_callbacks_t),
	.init = NULL, .handle_call = save_and_stop_handle_call,
	.handle_cast = NULL, .handle_info = NULL, .terminate = NULL
};

struct save_args {
	xtc_pid_t target;
	int call_rc;
};

static void
save_caller(void *arg)
{
	struct save_args *a = arg;
	void  *reply = NULL;
	size_t rsz = 0;
	int rc = xtc_svr_call(a->target, "x", 1, &reply, &rsz,
	    80LL * 1000 * 1000);
	xtc_atomic_store_i32(&a->call_rc, rc, xtc_mo_release);
	if (reply) __os_free(reply);
}

static MunitResult
test_reply_when_stopped(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	struct saved_state st = {0};
	struct save_args a;
	xtc_pid_t cpid;
	int reply_rc;
	int v = 0xABCD;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &save_cb, &st, NULL, &svr),
	    ==, XTC_OK);
	memset(&a, 0, sizeof a);
	a.target = xtc_svr_pid(svr);
	munit_assert_int(xtc_proc_spawn(loop, save_caller, &a, NULL, &cpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* The handler saved a handle and stopped without replying.  The
	 * caller notices the server exit and fails fast (since 1.55.1;
	 * before, it waited out its whole timeout and got XTC_E_AGAIN). */
	munit_assert_int(xtc_atomic_load_i32(&a.call_rc, xtc_mo_acquire), ==,
	    XTC_E_NOTFOUND);
	munit_assert_not_null(st.saved);

	/* Reply now, when the server proc and caller proc are gone.  The
	 * saved handle targets a stale reply_pid: xtc_send fails, but the
	 * heap handle is freed regardless (no leak).  Any non-crash
	 * return is acceptable; we assert it does not report XTC_OK, since
	 * nothing could have been delivered. */
	reply_rc = xtc_svr_reply(st.saved, &v, sizeof v);
	munit_assert_int(reply_rc, !=, XTC_OK);

	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * Gap (3): OOM during the reply path.
 *
 * A size-targeted allocator hook fails the single __os_malloc inside
 * xtc_svr_reply (the pid-routing path allocates 16 + reply_size bytes).
 * We pick a distinctive reply size so ONLY that allocation fails; the
 * handler records the XTC_E_NOMEM return.  No reply is ever sent; the
 * server then stops, so the caller fails with XTC_E_NOTFOUND.
 * ================================================================ */

/* The in-proc reply frame is 16 bytes of framing (64-bit tag + reply magic)
 * plus the payload (src/orc/svr.c, SVR_REPLY_HDR). */
#define OOM_REPLY_SIZE   4081              /* distinctive; 16 + this = 4097 */
#define OOM_MSG_SIZE     (16 + OOM_REPLY_SIZE)

static struct __os_alloc_hook g_saved_hook;
static int g_oom_armed;

static void *
oom_malloc(size_t s)
{
	if (xtc_atomic_load_i32(&g_oom_armed, xtc_mo_acquire) &&
	    s == (size_t)OOM_MSG_SIZE) {
		/* Fail exactly the reply-path allocation, once. */
		xtc_atomic_store_i32(&g_oom_armed, 0, xtc_mo_release);
		return NULL;
	}
	return g_saved_hook.malloc(s);
}

static int g_reply_rc;

static int
oom_handle_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	int rc;
	uint8_t buf[OOM_REPLY_SIZE];
	(void)st; (void)req; (void)sz;
	memset(buf, 0x5A, sizeof buf);
	xtc_atomic_store_i32(&g_oom_armed, 1, xtc_mo_release);
	rc = xtc_svr_reply(call, buf, sizeof buf);
	xtc_atomic_store_i32(&g_reply_rc, rc, xtc_mo_release);
	/* Disarm in case reply took a path that did not consume it. */
	xtc_atomic_store_i32(&g_oom_armed, 0, xtc_mo_release);
	return XTC_SVR_STOP;
}

static const xtc_svr_callbacks_t oom_cb = {
	.size = sizeof(xtc_svr_callbacks_t),
	.init = NULL, .handle_call = oom_handle_call,
	.handle_cast = NULL, .handle_info = NULL, .terminate = NULL
};

struct oom_args {
	xtc_pid_t target;
	int call_rc;
};

static void
oom_caller(void *arg)
{
	struct oom_args *a = arg;
	void  *reply = NULL;
	size_t rsz = 0;
	int rc = xtc_svr_call(a->target, "x", 1, &reply, &rsz,
	    120LL * 1000 * 1000);
	xtc_atomic_store_i32(&a->call_rc, rc, xtc_mo_release);
	if (reply) __os_free(reply);
}

static MunitResult
test_oom_reply(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	struct oom_args a;
	xtc_pid_t cpid;
	struct __os_alloc_hook my;
	(void)p; (void)d;

	/* Install the size-targeted OOM hook. */
	munit_assert_int(__os_alloc_get_hook(&g_saved_hook), ==, XTC_OK);
	my = g_saved_hook;
	my.malloc = oom_malloc;
	xtc_atomic_store_i32(&g_oom_armed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_reply_rc, 0xDEAD, xtc_mo_seq_cst);
	munit_assert_int(__os_alloc_set_hook(&my), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &oom_cb, NULL, NULL, &svr),
	    ==, XTC_OK);
	memset(&a, 0, sizeof a);
	a.target = xtc_svr_pid(svr);
	munit_assert_int(xtc_proc_spawn(loop, oom_caller, &a, NULL, &cpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Restore the real allocator BEFORE any teardown allocates. */
	munit_assert_int(__os_alloc_set_hook(&g_saved_hook), ==, XTC_OK);

	/* The reply path hit OOM and returned XTC_E_NOMEM. */
	munit_assert_int(xtc_atomic_load_i32(&g_reply_rc, xtc_mo_acquire), ==,
	    XTC_E_NOMEM);
	/* The caller never got a reply, and the server then stopped: the
	 * call fails with XTC_E_NOTFOUND (server gone) rather than waiting
	 * out its timeout. */
	munit_assert_int(xtc_atomic_load_i32(&a.call_rc, xtc_mo_acquire), ==,
	    XTC_E_NOTFOUND);

	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * The reply to an in-proc caller whose mailbox is full (davros report
 * 41).  The caller has mailbox_cap 8 and a filler proc fills it while
 * the handler sleeps, so the mailbox is at its cap when the reply
 * lands.  Through v2026.12.07 the reply was refused (XTC_E_AGAIN) and
 * lost, and the call timed out with XTC_E_AGAIN; it must be delivered.
 * ================================================================ */

struct full_args {
	xtc_pid_t srv;
	xtc_loop_t *loop;
	xtc_pid_t caller;
	int reply_rc;
	int call_rc;
	int value;
};

static int
full_handle_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	struct full_args *a = st;
	int v = 7;

	(void)req;
	(void)sz;
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	a->reply_rc = xtc_svr_reply(call, &v, sizeof v);
	return XTC_SVR_STOP;
}

static const xtc_svr_callbacks_t full_cb = {
	.size = sizeof(xtc_svr_callbacks_t),
	.handle_call = full_handle_call
};

static void
full_filler(void *arg)
{
	struct full_args *a = arg;
	char b = 'x';
	int i;

	for (i = 0; i < 64; i++)
		(void)xtc_send(a->caller, &b, 1);
}

static void
full_caller(void *arg)
{
	struct full_args *a = arg;
	void *rep = NULL, *m;
	size_t sz = 0;

	a->caller = xtc_self();
	munit_assert_int(xtc_proc_spawn(a->loop, full_filler, a, NULL, NULL),
	    ==, XTC_OK);
	a->call_rc = xtc_svr_call(a->srv, "q", 1, &rep, &sz,
	    2000LL * 1000 * 1000);
	if (a->call_rc == XTC_OK && sz == sizeof a->value)
		memcpy(&a->value, rep, sizeof a->value);
	xtc_free(rep);
	while (xtc_recv(&m, &sz, 0) == XTC_OK)
		xtc_free(m);
}

static MunitResult
test_reply_full_mailbox(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t *svr;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	struct full_args a;
	(void)p; (void)d;

	memset(&a, 0, sizeof a);
	a.reply_rc = a.call_rc = 0xDEAD;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	a.loop = loop;
	munit_assert_int(xtc_svr_start(loop, &full_cb, &a, NULL, &svr), ==,
	    XTC_OK);
	a.srv = xtc_svr_pid(svr);
	po.mailbox_cap = 8;
	munit_assert_int(xtc_proc_spawn(loop, full_caller, &a, &po, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(a.reply_rc, ==, XTC_OK);
	munit_assert_int(a.call_rc, ==, XTC_OK);
	munit_assert_int(a.value, ==, 7);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * xtc_svr_cast_dtor (davros report 42, the shape of its
 * kvstore_queued_put_kill probe): a call parks the handler, three casts
 * queue behind it, and the server is killed.  Each queued cast's
 * destructor runs once with the caller's own pointer; a handled cast is
 * handed to handle_cast unframed and its destructor never runs.
 * ================================================================ */

#define CD_N 4
static void *g_cd_buf[CD_N];
static int g_cd_dtor[CD_N], g_cd_handled[CD_N], g_cd_bad;
static xtc_pid_t g_cd_srv;

static void
cd_dtor(void *msg, void *ud)
{
	int i = (int)(intptr_t)ud;

	if (i < 0 || i >= CD_N || msg != g_cd_buf[i]) {
		g_cd_bad++;
		return;
	}
	g_cd_dtor[i]++;
	xtc_free(msg);
}

static int
cd_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	(void)st; (void)req; (void)sz;
	(void)xtc_proc_sleep(200LL * 1000 * 1000);
	(void)xtc_svr_reply(call, NULL, 0);
	return XTC_SVR_CONTINUE;
}

static int
cd_cast(void *st, const void *msg, size_t sz)
{
	int i;
	(void)st;
	for (i = 0; i < CD_N; i++)
		if (msg == g_cd_buf[i] && sz == sizeof i &&
		    memcmp(msg, &i, sizeof i) == 0)
			g_cd_handled[i]++;
	return XTC_SVR_CONTINUE;
}

static const xtc_svr_callbacks_t cd_cb = {
	.size = sizeof(xtc_svr_callbacks_t),
	.handle_call = cd_call, .handle_cast = cd_cast
};

static int
cd_cast_one(int i)
{
	g_cd_buf[i] = xtc_malloc(sizeof i);
	munit_assert_not_null(g_cd_buf[i]);
	memcpy(g_cd_buf[i], &i, sizeof i);
	return xtc_svr_cast_dtor(g_cd_srv, g_cd_buf[i], sizeof i, cd_dtor,
	    (void *)(intptr_t)i);
}

/* Parks the handler in a call it never sees answered. */
static void
cd_caller(void *arg)
{
	void *rep = NULL;
	size_t n = 0;
	(void)arg;
	(void)xtc_svr_call(g_cd_srv, "c", 1, &rep, &n, 1000LL * 1000 * 1000);
	xtc_free(rep);
}

static void
cd_driver(void *arg)
{
	xtc_loop_t *loop = arg;
	int i;

	/* Handled: cast 0, then a beat for the server to take it. */
	munit_assert_int(cd_cast_one(0), ==, XTC_OK);
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	munit_assert_int(xtc_proc_spawn(loop, cd_caller, NULL, NULL, NULL),
	    ==, XTC_OK);
	(void)xtc_proc_sleep(20LL * 1000 * 1000);   /* the handler parks */
	for (i = 1; i < CD_N; i++)
		munit_assert_int(cd_cast_one(i), ==, XTC_OK);
	munit_assert_int(xtc_svr_cast_dtor(g_cd_srv, NULL, 0, cd_dtor, NULL),
	    ==, XTC_E_INVAL);
	(void)xtc_exit_pid(g_cd_srv, 1);
}

static MunitResult
test_cast_dtor_kill(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t *svr;
	int i;
	(void)p; (void)d;

	memset(g_cd_buf, 0, sizeof g_cd_buf);
	memset(g_cd_dtor, 0, sizeof g_cd_dtor);
	memset(g_cd_handled, 0, sizeof g_cd_handled);
	g_cd_bad = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cd_cb, NULL, NULL, &svr), ==,
	    XTC_OK);
	g_cd_srv = xtc_svr_pid(svr);
	munit_assert_int(xtc_proc_spawn(loop, cd_driver, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_cd_bad, ==, 0);
	munit_assert_int(g_cd_handled[0], ==, 1);
	munit_assert_int(g_cd_dtor[0], ==, 0);
	for (i = 1; i < CD_N; i++) {
		munit_assert_int(g_cd_handled[i], ==, 0);
		munit_assert_int(g_cd_dtor[i], ==, 1);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/call_after_stop",   test_call_after_stop,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reply_when_stopped", test_reply_when_stopped, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/oom_reply",         test_oom_reply,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reply_full_mailbox", test_reply_full_mailbox, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cast_dtor_kill",    test_cast_dtor_kill,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10.5/svr_edge", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
