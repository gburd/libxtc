/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_svr.c -- verifies M10.5 gen_server (xtc_svr).
 */

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_svr.h"
#include "xtc_reg.h"
#include "xtc_int.h"
#include "xtc_alloc_audit.h"
#include "xtc_app.h"
#include "xtc_orc.h"
#include "xtc_runtime.h"

/* A trivial counter-server: cast to increment, call to read. */
struct counter_state {
	int count;
};

static int
counter_handle_call(void *st, const void *req, size_t size,
                    xtc_svr_call_t *call)
{
	struct counter_state *s = st;
	int v = s->count;
	(void)req; (void)size;
	(void)xtc_svr_reply(call, &v, sizeof v);
	return XTC_SVR_CONTINUE;
}

static int
counter_handle_cast(void *st, const void *msg, size_t size)
{
	struct counter_state *s = st;
	(void)msg; (void)size;
	s->count++;
	return XTC_SVR_CONTINUE;
}

static int g_info_seen;
static int
counter_handle_info(void *st, const void *msg, size_t size)
{
	(void)st; (void)msg; (void)size;
	__os_atomic_fetch_add_i32(&g_info_seen, 1);
	return XTC_SVR_CONTINUE;
}

/* Driver proc that exercises the server, then stops it. */
static xtc_svr_t *g_svr_for_driver;

struct driver_args {
	xtc_pid_t target;
	int call_result;
};

static void
driver_proc(void *arg)
{
	struct driver_args *da = arg;
	xtc_pid_t target = da->target;
	void  *reply;
	size_t reply_size;
	int    rc;
	int    val;

	/* Cast a bunch. */
	(void)xtc_svr_cast(target, NULL, 0);
	(void)xtc_svr_cast(target, NULL, 0);
	(void)xtc_svr_cast(target, NULL, 0);

	/* Send a raw message -- should hit handle_info. */
	{ uint8_t raw[2] = { 'Z', 0 };
	  (void)xtc_send(target, raw, sizeof raw); }

	/* Yield once so the server has a chance to drain its mailbox. */
	{ void *m; size_t s;
	  (void)xtc_recv(&m, &s, 50 * 1000 * 1000);
	  if (m) __os_free(m); }

	/* Synchronous call. */
	rc = xtc_svr_call(target, NULL, 0, &reply, &reply_size,
	    1000LL * 1000 * 1000);
	if (rc == XTC_OK && reply_size == sizeof(int)) {
		memcpy(&val, reply, sizeof val);
		__os_free(reply);
	} else {
		val = -1;
	}
	xtc_atomic_store_i32(&da->call_result, val, xtc_mo_release);

	(void)xtc_svr_stop(g_svr_for_driver);
}

static MunitResult
test_svr_basic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.init        = NULL,
		.handle_call = counter_handle_call,
		.handle_cast = counter_handle_cast,
		.handle_info = counter_handle_info,
		.terminate   = NULL
	};
	xtc_svr_opts_t opts = {
		.size = sizeof(xtc_svr_opts_t),
		.name = "counter",
		.mailbox_cap = 0
	};
	struct counter_state state = {0};
	struct driver_args da;
	xtc_pid_t dpid;
	(void)p; (void)d;

	__os_atomic_store_i32(&g_info_seen, 0);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, &state, &opts, &svr),
	    ==, XTC_OK);
	g_svr_for_driver = svr;

	da.target = xtc_svr_pid(svr);
	xtc_atomic_store_i32(&da.call_result, -2, xtc_mo_relaxed);
	munit_assert_int(xtc_proc_spawn(loop, driver_proc, &da, NULL,
	    &dpid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Three casts incremented the counter to 3.  The synchronous
	 * call read 3 back. */
	munit_assert_int(state.count, ==, 3);
	munit_assert_int(xtc_atomic_load_i32(&da.call_result, xtc_mo_acquire),
	    ==, 3);
	/* The raw-send hit handle_info exactly once. */
	munit_assert_int(__os_atomic_load_i32(&g_info_seen), ==, 1);

	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- abortable call: a server that never replies, a token fired by
 * a peer; the in-proc call must return XTC_E_ABORTED (cooperative
 * cancellation -- the PG statement-timeout lever). ---- */
static int
blackhole_handle_call(void *st, const void *req, size_t size,
                      xtc_svr_call_t *call)
{
	(void)st; (void)req; (void)size; (void)call;
	return XTC_SVR_CONTINUE;            /* never replies */
}

struct abrt_args {
	xtc_pid_t           target;
	xtc_abort_source_t *src;
	xtc_abort_token_t   tok;
	int rc;
};
static xtc_svr_t *g_blackhole_svr;

static void
abrt_caller(void *arg)
{
	struct abrt_args *a = arg;
	void *reply = NULL; size_t rsz = 0;
	int rc = xtc_svr_call_abortable(a->target, NULL, 0, &reply, &rsz,
	    5LL * 1000 * 1000 * 1000, &a->tok);
	xtc_atomic_store_i32(&a->rc, rc, xtc_mo_release);
	if (reply) __os_free(reply);
	(void)xtc_svr_stop(g_blackhole_svr);
}
static void
abrt_canceller(void *arg)
{
	struct abrt_args *a = arg;
	void *m = NULL; size_t n = 0;
	(void)xtc_recv(&m, &n, 60LL * 1000 * 1000);   /* let caller park */
	if (m) __os_free(m);
	(void)xtc_abort_source_fire(a->src, 9);
}

static MunitResult
test_svr_call_abortable(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.init = NULL, .handle_call = blackhole_handle_call,
		.handle_cast = NULL, .handle_info = NULL, .terminate = NULL
	};
	xtc_svr_opts_t opts = {
		.size = sizeof(xtc_svr_opts_t),
		.name = "blackhole",
		.mailbox_cap = 0
	};
	struct abrt_args a;
	xtc_pid_t cpid, kpid;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, &opts, &svr),
	    ==, XTC_OK);
	g_blackhole_svr = svr;

	memset(&a, 0, sizeof a);
	a.target = xtc_svr_pid(svr);
	munit_assert_int(xtc_abort_source_create(&a.src), ==, XTC_OK);
	munit_assert_int(xtc_abort_source_token(a.src, &a.tok), ==, XTC_OK);
	xtc_atomic_store_i32(&a.rc, 0, xtc_mo_relaxed);

	munit_assert_int(xtc_proc_spawn(loop, abrt_caller, &a, NULL, &cpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, abrt_canceller, &a, NULL, &kpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&a.rc, xtc_mo_acquire), ==,
	    XTC_E_ABORTED);

	xtc_abort_source_destroy(a.src);
	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- deferred reply (xtc_svr_call_save + XTC_SVR_NOREPLY): a server
 * that stashes calls and replies to the whole batch later, from a
 * cast.  This is the gen_server:reply/2 pattern the group-commit WAL
 * writer and the 2PC coordinator need. ---- */
#define DEFER_MAGIC 0xBEEF
struct defer_state {
	xtc_svr_call_t *saved[4];
	int             n;
};
static int
defer_handle_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	struct defer_state *s = st;
	(void)req; (void)size;
	/* Stash a heap-survivable handle and answer later. */
	s->saved[s->n++] = xtc_svr_call_save(call);
	return XTC_SVR_NOREPLY;
}
static int
defer_handle_cast(void *st, const void *msg, size_t size)
{
	struct defer_state *s = st;
	int v = DEFER_MAGIC, i;
	(void)msg; (void)size;
	/* Flush: reply to every deferred caller (frees each saved handle). */
	for (i = 0; i < s->n; i++)
		(void)xtc_svr_reply(s->saved[i], &v, sizeof v);
	s->n = 0;
	return XTC_SVR_CONTINUE;
}

struct defer_args {
	xtc_pid_t target;
	int rc;
	int val;
};
static xtc_svr_t *g_defer_svr;
static int g_defer_left;

static void
defer_caller(void *arg)
{
	struct defer_args *a = arg;
	void *reply = NULL; size_t rsz = 0;
	int rc = xtc_svr_call(a->target, NULL, 0, &reply, &rsz,
	    5LL * 1000 * 1000 * 1000);
	xtc_atomic_store_i32(&a->rc, rc, xtc_mo_release);
	if (rc == XTC_OK && rsz == sizeof(int))
		xtc_atomic_store_i32(&a->val, *(int *)reply, xtc_mo_release);
	if (reply) __os_free(reply);
	/* The last caller to get its deferred reply stops the server. */
	if (xtc_atomic_fetch_sub_i32(&g_defer_left, 1, xtc_mo_seq_cst) == 1)
		(void)xtc_svr_stop(g_defer_svr);
}
static void
defer_flusher(void *arg)
{
	struct defer_args *a = arg;
	(void)xtc_proc_sleep(10LL * 1000 * 1000);   /* let both calls register */
	(void)xtc_svr_cast(a->target, "flush", 5);
}

static MunitResult
test_svr_deferred_reply(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_t  *svr;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.init = NULL, .handle_call = defer_handle_call,
		.handle_cast = defer_handle_cast, .handle_info = NULL,
		.terminate = NULL
	};
	xtc_svr_opts_t opts = {
		.size = sizeof(xtc_svr_opts_t),
		.name = "defer",
		.mailbox_cap = 0
	};
	struct defer_state state = {0};
	struct defer_args a1, a2, fa;
	xtc_pid_t p1, p2, pf;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, &state, &opts, &svr), ==, XTC_OK);
	g_defer_svr = svr;
	xtc_atomic_store_i32(&g_defer_left, 2, xtc_mo_seq_cst);

	memset(&a1, 0, sizeof a1); memset(&a2, 0, sizeof a2); memset(&fa, 0, sizeof fa);
	a1.target = a2.target = fa.target = xtc_svr_pid(svr);

	munit_assert_int(xtc_proc_spawn(loop, defer_caller, &a1, NULL, &p1), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, defer_caller, &a2, NULL, &p2), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, defer_flusher, &fa, NULL, &pf), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Both calls deferred past handle_call, then answered from the
	 * cast: each caller got the magic reply. */
	munit_assert_int(xtc_atomic_load_i32(&a1.rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&a2.rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&a1.val, xtc_mo_seq_cst), ==,
	    DEFER_MAGIC);
	munit_assert_int(xtc_atomic_load_i32(&a2.val, xtc_mo_seq_cst), ==,
	    DEFER_MAGIC);

	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* handle_continue: init returns fast after arming a continuation; the
 * continuation runs before the first message and marks state ready. */
struct cont_state {
	int inited;
	int continued;
	int order_bad;
};
static int
cont_init(void *st)
{
	struct cont_state *s = st;
	xtc_atomic_store_i32(&s->inited, 1, xtc_mo_seq_cst);
	/* the continuation must not have run yet */
	if (xtc_atomic_load_i32(&s->continued, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&s->order_bad, 1, xtc_mo_seq_cst);
	return xtc_svr_continue(s);   /* arm; returns XTC_OK */
}
static int
cont_continue(void *st, void *cont)
{
	struct cont_state *s = st;
	(void)cont;   /* == s */
	if (!xtc_atomic_load_i32(&s->inited, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&s->order_bad, 1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&s->continued, 1, xtc_mo_seq_cst);
	return XTC_OK;
}
static int
cont_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	struct cont_state *s = st;
	int ready = xtc_atomic_load_i32(&s->continued,
	    xtc_mo_seq_cst); /* must be 1 by first call */
	(void)req; (void)n;
	(void)xtc_svr_reply(call, &ready, sizeof ready);
	return XTC_SVR_CONTINUE;
}
static const xtc_svr_callbacks_t CONT_CB = {
	.size = sizeof(xtc_svr_callbacks_t),
	.init = cont_init,
	.handle_call = cont_call,
	.handle_continue = cont_continue
};
struct cont_drv { xtc_svr_t *svr; int reply_ready; };
static void
cont_driver(void *arg)
{
	struct cont_drv *d = arg;
	void *rep = NULL; size_t rn = 0;
	if (xtc_svr_call(xtc_svr_pid(d->svr), "go", 2, &rep, &rn,
	    1000LL * 1000 * 1000) == XTC_OK && rn == sizeof(int))
		memcpy(&d->reply_ready, rep, sizeof(int));
	if (rep) xtc_free(rep);
	(void)xtc_svr_stop(d->svr);
}
static MunitResult
test_svr_handle_continue(const MunitParameter p[], void *dp)
{
	xtc_loop_t *loop = NULL;
	struct cont_state st;
	struct cont_drv d;
	(void)p; (void)dp;
	memset(&st, 0, sizeof st); memset(&d, 0, sizeof d);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &CONT_CB, &st, NULL, &d.svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, cont_driver, &d, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&st.continued, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&st.order_bad, xtc_mo_seq_cst), ==,
	    0); /* init before continue before call */
	munit_assert_int(d.reply_ready, ==, 1);               /* continuation ran before first call */
	(void)xtc_svr_join(d.svr, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- xtc_svr_call_name: address the server by registered name via a
 * registry, instead of by pid (the {via, ...}/global-name pattern). ---- */
static xtc_reg_t  *g_cn_reg;
static xtc_svr_t  *g_cn_svr;

struct call_name_args {
	int result;
	int miss_rc;
};

static void
call_name_driver(void *arg)
{
	struct call_name_args *a = arg;
	void  *reply = NULL;
	size_t reply_size = 0;
	int    val = -1, rc;

	/* Bump the counter so the read returns something nonzero. */
	{
		xtc_pid_t p;
		if (xtc_reg_get(g_cn_reg, "counter.named", &p) == XTC_OK) {
			(void)xtc_svr_cast(p, NULL, 0);
			(void)xtc_svr_cast(p, NULL, 0);
		}
	}
	/* Let the casts drain. */
	{ void *m; size_t s; (void)xtc_recv(&m, &s, 50 * 1000 * 1000);
	  if (m) __os_free(m); }

	/* Call by name. */
	rc = xtc_svr_call_name(g_cn_reg, "counter.named", NULL, 0,
	    &reply, &reply_size, 1000LL * 1000 * 1000);
	if (rc == XTC_OK && reply_size == sizeof(int)) {
		memcpy(&val, reply, sizeof val);
		__os_free(reply);
	}
	xtc_atomic_store_i32(&a->result, val, xtc_mo_seq_cst);

	/* Unknown name -> XTC_E_NOTFOUND (registry miss). */
	xtc_atomic_store_i32(&a->miss_rc,
	    xtc_svr_call_name(g_cn_reg, "no.such.server", NULL, 0, &reply,
	        &reply_size, 1000LL * 1000 * 1000),
	    xtc_mo_seq_cst);

	(void)xtc_svr_stop(g_cn_svr);
}

static MunitResult
test_svr_call_name(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.init        = NULL,
		.handle_call = counter_handle_call,
		.handle_cast = counter_handle_cast,
		.handle_info = counter_handle_info,
		.terminate   = NULL
	};
	xtc_svr_opts_t opts = {
		.size = sizeof(xtc_svr_opts_t),
		.name = "counter.named",
		.mailbox_cap = 0
	};
	struct counter_state state = { 0 };
	struct call_name_args a;
	xtc_pid_t dpid;
	(void)p; (void)d;

	munit_assert_int(xtc_reg_create(&g_cn_reg), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, &state, &opts, &g_cn_svr),
	    ==, XTC_OK);
	munit_assert_int(xtc_reg_put(g_cn_reg, "counter.named", xtc_svr_pid(g_cn_svr), NULL, 0), ==, XTC_OK);

	xtc_atomic_store_i32(&a.result, -2, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&a.miss_rc, 12345, xtc_mo_seq_cst);
	munit_assert_int(xtc_proc_spawn(loop, call_name_driver, &a, NULL,
	    &dpid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	/* Two casts -> counter == 2, read back by name. */
	munit_assert_int(xtc_atomic_load_i32(&a.result, xtc_mo_seq_cst), ==, 2);
	munit_assert_int(xtc_atomic_load_i32(&a.miss_rc, xtc_mo_seq_cst), ==,
	    XTC_E_NOTFOUND);

	munit_assert_int(xtc_svr_join(g_cn_svr, 1LL * 1000 * 1000 * 1000),
	    ==, XTC_OK);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(g_cn_reg);
	return MUNIT_OK;
}


/* ---- xtc_svr_call from a PLAIN OS THREAD (the off-loop branch) --------
 *
 * xtc_svr_call routes on whether the caller is a proc:
 *     if (!xtc_pid_is_none(xtc_self()))  -> in-proc path ('Cp' message,
 *                                           reply delivered to the pid)
 *     else                               -> OFF-LOOP path ('Cs' message,
 *                                           reply handed back through a
 *                                           condvar-guarded slot)
 * Every existing case calls from inside a fiber, so the whole off-loop
 * half of svr.c -- the slot construction, its mutex/notify lifecycle, the
 * 'Cs' encoding, and the reply hand-back -- was never executed.  That is
 * the path an embedder uses when ordinary application threads talk to a
 * gen_server, so it is worth a real test.
 *
 * The loop must be RUNNING while the foreign thread calls, so the thread
 * is started first and the server is stopped from the callback once it
 * has served the call (otherwise xtc_loop_run would never return).
 */
struct offloop_args {
	xtc_pid_t target;
	int rc;
	int value;
	int started;
};

static xtc_loop_t *g_ol_loop;

/* Server callback: serve the value, then ask the loop to stop so the
 * test terminates deterministically. */
static int
ol_handle_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	int v = 4242;
	(void)st; (void)req; (void)size;
	(void)xtc_svr_reply(call, &v, sizeof v);
	return XTC_SVR_STOP;
}

static void *
ol_thread(void *arg)
{
	struct offloop_args *a = arg;
	void  *reply = NULL;
	size_t rsz = 0;
	int rc;

	/* Wait until the server pid is published and the loop is running. */
	while (!xtc_atomic_load_i32(&a->started, xtc_mo_seq_cst))
		(void)xtc_thrd_sleep_ns(1000 * 1000LL);

	/* xtc_self() is NONE here (not a proc), so this takes the off-loop
	 * branch. */
	/* The caller sets a->started BEFORE it enters xtc_loop_run, so this
	 * off-loop call can be issued while the loop is not yet running and
	 * the server proc not yet scheduled -- hence a deadline generous
	 * enough for a slow shared runner, but BOUNDED. */
	rc = xtc_svr_call(a->target, "q", 1, &reply, &rsz,
	    10LL * 1000 * 1000 * 1000);
	xtc_atomic_store_i32(&a->rc, rc, xtc_mo_seq_cst);
	if (rc == XTC_OK && reply != NULL && rsz == sizeof(int)) {
		int v;
		memcpy(&v, reply, sizeof v);
		xtc_atomic_store_i32(&a->value, v, xtc_mo_seq_cst);
	}
	xtc_free(reply);
	/* The loop is stopped by ol_handle_call returning XTC_SVR_STOP -- but
	 * ONLY if the call actually reached the handler.  If it timed out, no
	 * handler ran, nothing stops the loop, and xtc_loop_run would block
	 * FOREVER: the test would hang instead of failing, which is strictly
	 * worse (it burned a 45-minute CI job once).  Always stop the loop
	 * from here so a failure is a clean assertion on a->rc below. */
	(void)xtc_loop_stop(g_ol_loop);
	return NULL;
}

static MunitResult
test_svr_call_off_loop(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.init = NULL, .handle_call = ol_handle_call,
		.handle_cast = NULL, .handle_info = NULL, .terminate = NULL
	};
	xtc_svr_opts_t opts = {
		.size = sizeof(xtc_svr_opts_t),
		.name = "offloop",
		.mailbox_cap = 0
	};
	struct offloop_args a;
	pthread_t th;
	(void)p; (void)d;

	memset(&a, 0, sizeof a);
	xtc_atomic_store_i32(&a.rc, -12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&a.value, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&a.started, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, &opts, &svr),
	    ==, XTC_OK);
	g_ol_loop = loop;
	a.target = xtc_svr_pid(svr);

	munit_assert_int(pthread_create(&th, NULL, ol_thread, &a), ==, 0);
	xtc_atomic_store_i32(&a.started, 1, xtc_mo_seq_cst);

	/* Runs until ol_handle_call returns XTC_SVR_STOP. */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_int(xtc_atomic_load_i32(&a.rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&a.value, xtc_mo_seq_cst), ==,
	    4242);

	/* Reap the server before tearing down the loop: xtc_svr_join is what
	 * releases the svr object (the handler returned XTC_SVR_STOP, so it
	 * has already exited and this does not block).  Omitting it leaks the
	 * svr and its state -- 216 bytes LeakSanitizer fails the run on, which
	 * is exactly how this was caught.  Every sibling test in this file
	 * joins; this one did not. */
	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * E-B1: off-proc caller times out, the server replies LATE.
 *
 * The handler sleeps 300 ms; a plain-thread caller gives up at 50 ms and
 * then keeps its stack busy over the region the call frame used.  Before
 * 1.55.1 the request carried the address of the caller's stack reply slot
 * and the late xtc_svr_reply wrote/locked/signalled through it: ASan
 * stack-use-after-return in xtc_svr_reply, SEGV in xtc_notify_signal, or
 * (release) silent corruption of the live frame -- caught here by the
 * canary check.  The late reply must be discarded.
 * ================================================================ */

static xtc_loop_t *g_late_loop;
static int g_late_reply_rc = 12345;

static int
late_handle_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	(void)st; (void)req; (void)size;
	(void)xtc_proc_sleep(300LL * 1000 * 1000);
	xtc_atomic_store_i32(&g_late_reply_rc, xtc_svr_reply(call, "late", 4),
	    xtc_mo_seq_cst);
	return XTC_SVR_STOP;
}

/* Fill a stack area that overlaps the dead call frame and hold it live
 * across the late-reply window; return the number of bytes that changed. */
#if defined(_MSC_VER)
#define LATE_NOINLINE __declspec(noinline)
#else
#define LATE_NOINLINE __attribute__((noinline))
#endif
static LATE_NOINLINE int
late_scrub_and_hold(void)
{
	volatile unsigned char buf[16384];
	size_t i;
	int bad = 0;
	for (i = 0; i < sizeof buf; i++) buf[i] = 0x5a;
	(void)xtc_thrd_sleep_ns(600LL * 1000 * 1000);
	for (i = 0; i < sizeof buf; i++)
		if (buf[i] != 0x5a) bad++;
	return bad;
}

struct late_args {
	xtc_pid_t   target;
	int rc;
	int corrupted;
};

static void *
late_thread(void *arg)
{
	struct late_args *a = arg;
	void  *reply = NULL;
	size_t rsz = 0;
	int rc;

	(void)xtc_thrd_sleep_ns(50LL * 1000 * 1000);   /* let the loop start */
	rc = xtc_svr_call(a->target, "q", 1, &reply, &rsz,
	    50LL * 1000 * 1000);
	xtc_atomic_store_i32(&a->rc, rc, xtc_mo_seq_cst);
	xtc_free(reply);
	xtc_atomic_store_i32(&a->corrupted, late_scrub_and_hold(),
	    xtc_mo_seq_cst);
	(void)xtc_loop_stop(g_late_loop);
	return NULL;
}

static MunitResult
test_svr_off_loop_late_reply(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.handle_call = late_handle_call
	};
	struct late_args a;
	pthread_t th;
	(void)p; (void)d;

	memset(&a, 0, sizeof a);
	xtc_atomic_store_i32(&a.rc, -12345, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&a.corrupted, -1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_late_reply_rc, 12345, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	g_late_loop = loop;
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==, XTC_OK);
	a.target = xtc_svr_pid(svr);
	munit_assert_int(pthread_create(&th, NULL, late_thread, &a), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_int(xtc_atomic_load_i32(&a.rc, xtc_mo_seq_cst), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_atomic_load_i32(&a.corrupted, xtc_mo_seq_cst), ==,
	    0);
	/* The late reply found no caller and was discarded. */
	munit_assert_int(xtc_atomic_load_i32(&g_late_reply_rc, xtc_mo_seq_cst),
	    ==, XTC_E_NOTFOUND);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * Server exits mid-call.  The handler calls xtc_exit_self without
 * replying.  Before 1.55.1 the caller had no way to notice: it waited
 * out its full timeout (forever with -1), and xtc_svr_join never saw the
 * server stop.  Now the call fails fast with XTC_E_NOTFOUND, from a proc
 * and from a plain thread, and the server is joinable.
 * ================================================================ */

static int64_t g_dying_exit_ns; /* when the handler exits */

static int
dying_handle_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	(void)st; (void)req; (void)size; (void)call;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
	xtc_atomic_store_i64(&g_dying_exit_ns, xtc_clock_mono(),
	    xtc_mo_seq_cst);
	xtc_exit_self(3);
	return XTC_SVR_CONTINUE;
}

struct dying_args {
	xtc_pid_t   target;
	xtc_loop_t *loop;
	int rc;
	int64_t elapsed_ns;
};

static void
dying_do_call(struct dying_args *a)
{
	void  *reply = NULL;
	size_t rsz = 0;
	xtc_atomic_store_i32(&a->rc,
	    xtc_svr_call(a->target, "q", 1, &reply, &rsz,
	        5LL * 1000 * 1000 * 1000),
	    xtc_mo_seq_cst);
	xtc_atomic_store_i64(&a->elapsed_ns,
	    xtc_clock_mono() -
	        xtc_atomic_load_i64(&g_dying_exit_ns, xtc_mo_seq_cst),
	    xtc_mo_seq_cst);
	xtc_free(reply);
}

static void
dying_caller_proc(void *arg)
{
	dying_do_call(arg);
}

static void *
dying_caller_thread(void *arg)
{
	struct dying_args *a = arg;
	(void)xtc_thrd_sleep_ns(50LL * 1000 * 1000);
	dying_do_call(a);
	(void)xtc_loop_stop(a->loop);
	return NULL;
}

static MunitResult
test_svr_server_dies_mid_call(const MunitParameter p[], void *d)
{
	const char *mode = munit_parameters_get(p, "caller");
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.handle_call = dying_handle_call
	};
	struct dying_args a;
	pthread_t th;
	(void)d;

	memset(&a, 0, sizeof a);
	xtc_atomic_store_i32(&a.rc, -12345, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==, XTC_OK);
	a.target = xtc_svr_pid(svr);
	a.loop = loop;
	if (strcmp(mode, "proc") == 0) {
		munit_assert_int(xtc_proc_spawn(loop, dying_caller_proc, &a,
		    NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	} else {
		munit_assert_int(pthread_create(&th, NULL, dying_caller_thread,
		    &a), ==, 0);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		munit_assert_int(pthread_join(th, NULL), ==, 0);
	}
	munit_assert_int(xtc_atomic_load_i32(&a.rc, xtc_mo_seq_cst), ==,
	    XTC_E_NOTFOUND);
	/* At once (2.2): the handler sleeps 20 ms and exits; through 2.2 the
	 * call polled the server's liveness every 25 ms from the call, so it
	 * returned 30 ms after the exit (on a 48-core x86-64 host).  Timed
	 * from the exit, not the call: the 20 ms sleep takes up to 31 ms on a
	 * 15.6 ms Windows tick.  10 ms of slack for a loaded host.  Not under
	 * valgrind, which alone adds 10 to 15 ms (10.6 ms in CI's memcheck
	 * step, 14.4 ms on the 48-core host); every other job checks it. */
	if (getenv("XTC_UNDER_VALGRIND") == NULL)
		munit_assert_int64(xtc_atomic_load_i64(&a.elapsed_ns,
		                       xtc_mo_seq_cst),
		    <, 10LL * 1000 * 1000);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ================================================================
 * In-proc late replies, reply spoofing, huge timeouts, pid publication
 * (re-review of 1.55.1).
 * ================================================================ */

/* Echo server: the request is {delay_us, seq}; sleep delay_us, echo. */
static int
echo_handle_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	uint32_t d;
	(void)st;
	memcpy(&d, req, sizeof d);
	if (d != 0)
		(void)xtc_proc_sleep((int64_t)d * 1000);
	(void)xtc_svr_reply(call, req, size);
	return XTC_SVR_CONTINUE;
}

struct inproc_args {
	xtc_svr_t *svr;
	int n, ok, tmo, wrong;
	uint64_t saved;
};

/* (a) A proc caller whose call times out must not keep the late reply in
 * its save queue forever (before: one saved envelope per timed-out call,
 * each walked by every later call). Odd calls: 200 us timeout vs a 2 ms
 * handler; even calls: plenty of time. Every reply must be its own. */
static void
inproc_late_caller(void *arg)
{
	struct inproc_args *a = arg;
	xtc_mailbox_stats_t ms = XTC_MAILBOX_STATS_INIT;
	uint32_t req[2], *r;
	size_t rs;
	int i, rc;
	for (i = 1; i <= a->n; i++) {
		req[0] = (i % 2) ? 2000 : 0;
		req[1] = (uint32_t)i;
		r = NULL;
		rs = 0;
		rc = xtc_svr_call(xtc_svr_pid(a->svr), req, sizeof req,
		    (void **)&r, &rs, (i % 2) ? 200000 : 5000000000LL);
		if (rc == XTC_OK) {
			if (rs != sizeof req || r[1] != (uint32_t)i)
				a->wrong++;
			else
				a->ok++;
		} else if (rc == XTC_E_TIMEDOUT)
			a->tmo++;
		else
			a->wrong++;
		xtc_free(r);
	}
	munit_assert_int(xtc_proc_mailbox_stats(xtc_self(), &ms), ==, XTC_OK);
	a->saved = ms.saved + ms.depth;
	(void)xtc_svr_stop(a->svr);
}

static MunitResult
test_svr_inproc_late_replies(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.handle_call = echo_handle_call
	};
	struct inproc_args a;
	(void)p; (void)d;
	memset(&a, 0, sizeof a);
	a.n = 400;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==, XTC_OK);
	a.svr = svr;
	munit_assert_int(xtc_proc_spawn(loop, inproc_late_caller, &a, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "ok=%d timeout=%d wrong=%d left queued=%llu",
	    a.ok, a.tmo, a.wrong, (unsigned long long)a.saved);
	munit_assert_int(a.wrong, ==, 0);
	munit_assert_int(a.ok, >=, a.n / 2);
	munit_assert_int(a.tmo, >, 0);
	/* At most the last timed-out call's reply may still be in flight. */
	munit_assert_uint64(a.saved, <=, 1);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* (b) An ordinary app message already queued on the caller must not be
 * taken as the reply, whatever its bytes: its first bytes a small tag
 * (before 1.55.1 {1,0,0,0,...} was returned as the first call's reply), or
 * its last ones the tag and the marker that made a message a reply
 * through 2026.12.31, or the tag alone.  It must still be there for the
 * proc afterwards. */
#define SPOOF_N 12 /* tags 1 to 4, in each of three shapes */
struct spoof_args {
	xtc_svr_t *svr;
	int rc, got_real, app_kept;
};

static void
spoof_caller(void *arg)
{
	struct spoof_args *a = arg;
	unsigned char app[32] = { 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
		'E', 'V', 'I', 'L', 1, 0, 0, 0, 0, 0, 0, 0,
		0xfe, 'x', 't', 'c', 's', 'v', 'r', 0xa5 };
	static const size_t len[] = { 16, 24, 32 };
	uint32_t req[2] = { 1000, 7 }, *r = NULL;
	size_t rs = 0;
	void *m = NULL;
	size_t ms = 0;
	int i;
	for (i = 0; i < SPOOF_N; i++) {
		app[0] = app[8] = app[16] = (unsigned char)(1 + i / 3);
		munit_assert_int(xtc_send(xtc_self(), app, len[i % 3]), ==,
		    XTC_OK);
	}
	a->rc = xtc_svr_call(xtc_svr_pid(a->svr), req, sizeof req,
	    (void **)&r, &rs, 5000000000LL);
	a->got_real = a->rc == XTC_OK && rs == sizeof req && r[1] == 7;
	xtc_free(r);
	for (i = 0; i < SPOOF_N; i++) {
		if (xtc_recv(&m, &ms, 0) == XTC_OK && ms == len[i % 3] &&
		    memcmp((unsigned char *)m + 12, "EVIL", 4) == 0)
			a->app_kept++;
		xtc_free(m);
		m = NULL;
	}
	(void)xtc_svr_stop(a->svr);
}

static MunitResult
test_svr_inproc_reply_not_spoofed(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.handle_call = echo_handle_call
	};
	struct spoof_args a;
	(void)p; (void)d;
	memset(&a, 0, sizeof a);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==, XTC_OK);
	a.svr = svr;
	munit_assert_int(xtc_proc_spawn(loop, spoof_caller, &a, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(a.rc, ==, XTC_OK);
	munit_assert_int(a.got_real, ==, 1);
	munit_assert_int(a.app_kept, ==, SPOOF_N);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A plain xtc_send reaches handle_info as it was sent, whatever its
 * first byte.  Through 2026.12.31 a server told calls, casts, and the
 * stop kick from an application's message by the message's own bytes:
 * of these, only the first arrived.  "Cancel order 42" and "S" reached no
 * callback, the 'X' one handle_cast without its first 16 bytes, and the
 * last handle_call.
 */
static const char *const g_raw[] = { "hello", "Cancel order 42", "S",
	"Xylophone solo in the third act", "Cs: Czech locale file loaded" };
#define RAW_N (int)(sizeof g_raw / sizeof g_raw[0])
static int g_raw_info, g_raw_other;

static int
raw_info(void *st, const void *msg, size_t size)
{
	(void)st;
	if (g_raw_info < RAW_N && size == strlen(g_raw[g_raw_info]) &&
	    memcmp(msg, g_raw[g_raw_info], size) == 0)
		g_raw_info++;
	else
		g_raw_other++;
	return XTC_SVR_CONTINUE;
}

static int
raw_cast(void *st, const void *msg, size_t size)
{
	(void)st;
	(void)msg;
	(void)size;
	g_raw_other++;
	return XTC_SVR_CONTINUE;
}

static int
raw_call(void *st, const void *req, size_t size, xtc_svr_call_t *call)
{
	(void)st;
	if (size != 4 || memcmp(req, "done", 4) != 0)
		g_raw_other++;
	(void)xtc_svr_reply(call, NULL, 0);
	return XTC_SVR_CONTINUE;
}

static void
raw_driver(void *arg)
{
	xtc_svr_t *s = arg;
	void *r = NULL;
	size_t n;
	int i;

	for (i = 0; i < RAW_N; i++)
		munit_assert_int(xtc_send(xtc_svr_pid(s), g_raw[i],
		    strlen(g_raw[i])), ==, XTC_OK);
	munit_assert_int(xtc_svr_call(xtc_svr_pid(s), "done", 4, &r, &n,
	    5000000000LL), ==, XTC_OK);
	xtc_free(r);
	(void)xtc_svr_stop(s);
}

static MunitResult
test_svr_raw_send_verbatim(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t *svr = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;

	(void)p;
	(void)d;
	g_raw_info = g_raw_other = 0;
	cb.handle_call = raw_call;
	cb.handle_cast = raw_cast;
	cb.handle_info = raw_info;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, raw_driver, svr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_raw_other, ==, 0);
	munit_assert_int(g_raw_info, ==, RAW_N);
	return MUNIT_OK;
}

/* (c) timeout_ns == INT64_MAX: the deadline must saturate (before: signed
 * overflow, UB; UBSan reports it, release wrapped to "no deadline"), from
 * a proc and from a plain thread. (d) xtc_svr_pid is read from another
 * thread while the server proc publishes its own pid (TSan). */
struct bigto_args {
	xtc_svr_t *svr;
	xtc_loop_t *loop;
	int proc_rc;
	int thread_rc;
	xtc_pid_t seen;
};

static void
bigto_caller(void *arg)
{
	struct bigto_args *a = arg;
	uint32_t req[2] = { 0, 1 };
	void *r = NULL;
	size_t rs = 0;
	xtc_atomic_store_i32(&a->proc_rc,
	    xtc_svr_call(xtc_svr_pid(a->svr), req, sizeof req, &r, &rs,
	        INT64_MAX),
	    xtc_mo_seq_cst);
	xtc_free(r);
}

static void *
bigto_thread(void *arg)
{
	struct bigto_args *a = arg;
	uint32_t req[2] = { 0, 2 };
	void *r = NULL;
	size_t rs = 0;
	a->seen = xtc_svr_pid(a->svr);
	a->thread_rc = xtc_svr_call(a->seen, req, sizeof req, &r, &rs,
	    INT64_MAX);
	xtc_free(r);
	while (xtc_atomic_load_i32(&a->proc_rc, xtc_mo_seq_cst) == -12345)
		(void)xtc_thrd_sleep_ns(1000000);
	(void)xtc_svr_stop(a->svr);
	return NULL;
}

static MunitResult
test_svr_huge_timeout(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t  *svr = NULL;
	xtc_svr_callbacks_t cb = {
		.size = sizeof(xtc_svr_callbacks_t),
		.handle_call = echo_handle_call
	};
	struct bigto_args a;
	pthread_t th;
	(void)p; (void)d;
	memset(&a, 0, sizeof a);
	xtc_atomic_store_i32(&a.proc_rc, -12345, xtc_mo_seq_cst);
	a.thread_rc = -12345;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==, XTC_OK);
	a.svr = svr;
	a.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, bigto_caller, &a, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, bigto_thread, &a), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&a.proc_rc, xtc_mo_seq_cst), ==,
	    XTC_OK);
	munit_assert_int(a.thread_rc, ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* xtc_svr_start returns before init runs, so a failed init is reported
 * by the server's DOWN: kind EXIT with init's code. */
static int
nomem_init(void *st)
{
	(void)st;
	return XTC_E_NOMEM;
}

static const xtc_svr_callbacks_t NOMEM_CB = {
	.size = sizeof(xtc_svr_callbacks_t),
	.init = nomem_init,
};

struct init_fail {
	xtc_loop_t *loop;
	xtc_svr_t *svr;
	int start_rc;
	int got;
	xtc_down_info_t di;
};

static void
init_fail_watcher(void *arg)
{
	struct init_fail *f = arg;
	uint64_t ref;
	void *m = NULL;
	size_t sz;
	/* The server cannot run before this fiber yields: the monitor is
	 * in place before init does. */
	f->start_rc = xtc_svr_start(f->loop, &NOMEM_CB, NULL, NULL, &f->svr);
	if (f->start_rc != XTC_OK ||
	    xtc_monitor(xtc_svr_pid(f->svr), &ref) != XTC_OK)
		return;
	if (xtc_recv(&m, &sz, 2LL * 1000 * 1000 * 1000) != XTC_OK)
		return;
	f->di.size = sizeof f->di;
	if (xtc_down_info(m, sz, &f->di) == XTC_OK)
		f->got = 1;
	xtc_free(m);
}

static MunitResult
test_svr_init_fail_exits(const MunitParameter p[], void *d)
{
	struct init_fail f;
	(void)p;
	(void)d;
	memset(&f, 0, sizeof f);
	munit_assert_int(xtc_loop_create(&f.loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(f.loop, init_fail_watcher, &f, NULL,
	                     NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(f.loop), ==, XTC_OK);
	munit_assert_int(f.start_rc, ==, XTC_OK);
	munit_assert_int(f.got, ==, 1);
	munit_assert_int(f.di.kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(f.di.exit_code, ==, XTC_E_NOMEM);
	munit_assert_int(xtc_svr_join(f.svr, 0), ==, XTC_OK);
	xtc_loop_destroy(f.loop);
	return MUNIT_OK;
}

static char *dying_modes[] = { "proc", "thread", NULL };
static MunitParameterEnum dying_params[] = {
	{ "caller", dying_modes }, { NULL, NULL }
};

/*
 * A call from a long-lived proc leaves nothing behind (2.2): xtc_svr_call
 * monitors the server only for the call.  Through 2.2 there was no
 * demonitor; a monitoring implementation without one would hand the
 * caller a stale DOWN for every finished call when the server later
 * exits.  Here 50 calls, then the server stops: the caller's mailbox
 * holds only the message it sent itself.
 */
static int
echo_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	(void)st;
	(void)xtc_svr_reply(call, req, n);
	return XTC_SVR_CONTINUE;
}

struct stale_args {
	xtc_svr_t *svr;
	int ok, left, stray;
};

static void
stale_caller(void *arg)
{
	struct stale_args *a = arg;
	void *r, *m;
	size_t rn, sz;
	int i;
	for (i = 0; i < 50; i++) {
		r = NULL;
		if (xtc_svr_call(xtc_svr_pid(a->svr), "x", 1, &r, &rn,
		        1000LL * 1000 * 1000) == XTC_OK)
			a->ok++;
		xtc_free(r);
	}
	(void)xtc_send(xtc_self(), "mine", 4);
	(void)xtc_svr_stop(a->svr);
	(void)xtc_proc_sleep(50LL * 1000 * 1000); /* the server exits */
	while (xtc_recv(&m, &sz, 0) == XTC_OK) {
		a->left++;
		if (sz != 4 || memcmp(m, "mine", 4) != 0)
			a->stray++;
		xtc_free(m);
	}
}

static MunitResult
test_svr_call_leaves_no_monitor(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	struct stale_args a;
	(void)p;
	(void)d;
	memset(&a, 0, sizeof a);
	cb.handle_call = echo_call;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &a.svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, stale_caller, &a, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(a.ok, ==, 50);
	munit_assert_int(a.left, ==, 1);
	munit_assert_int(a.stray, ==, 0);
	munit_assert_int(xtc_svr_join(a.svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.2: xtc_svr_opts_t carries the proc knobs.  A server started with a
 * scheduling class runs in it (the class counts its runs), and a cap-4
 * mailbox with a 50% watermark fires the callback once, with the
 * server's pid, when two messages are queued.  Report 15: a server had
 * name and mailbox_cap only, and set its class on itself in init.
 */
static int g_so_wm, g_so_wm_bad;
static xtc_pid_t g_so_pid;

static void
so_wm(xtc_pid_t self, size_t depth, size_t cap, void *user)
{
	if (user != (void *)&g_so_wm || depth != 2 || cap != 4 ||
	    !xtc_pid_eq(self, g_so_pid))
		g_so_wm_bad++;
	g_so_wm++;
}

static int
so_init(void *st)
{
	(void)st;
	g_so_pid = xtc_self();
	/* Two messages queued before the first recv: the watermark (2 of
	 * 4) fires on the second. */
	(void)xtc_send(xtc_self(), "a", 1);
	(void)xtc_send(xtc_self(), "b", 1);
	return XTC_OK;
}

static int
so_info(void *st, const void *msg, size_t size)
{
	(void)st;
	(void)msg;
	(void)size;
	return XTC_SVR_CONTINUE;
}

static void
so_stopper(void *arg)
{
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	(void)xtc_svr_stop(arg);
}

static MunitResult
test_svr_opts_proc_knobs(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	xtc_svr_opts_t o = XTC_SVR_OPTS_INIT;
	xtc_exec_class_t cls;
	xtc_svr_t *svr = NULL;
	(void)p;
	(void)d;
	g_so_wm = g_so_wm_bad = 0;
	cb.init = so_init;
	cb.handle_info = so_info;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_exec_class_create(loop, 1, 0, &cls), ==, XTC_OK);
	o.mailbox_cap = 4;
	o.mailbox_watermark_pct = 50;
	o.mailbox_watermark_fn = so_wm;
	o.mailbox_watermark_user = &g_so_wm;
	o.sched_class = cls;
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, &o, &svr), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, so_stopper, svr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(g_so_wm, ==, 1);
	munit_assert_int(g_so_wm_bad, ==, 0);
	munit_assert_uint64(xtc_exec_class_runs(cls), >=, 1);
	munit_assert_int(xtc_svr_join(svr, 1000LL * 1000 * 1000), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * 2.2 (B10): xtc_svr_opts_t.wait_init.  From a proc, a waiting start
 * returns init's code: XTC_E_NOMEM for a failing init, with *out
 * untouched and nothing to join (the handle goes with the server), and
 * XTC_OK for a good one, after init ran.  From a plain thread with the
 * loop not running, XTC_E_STATE (init could never run).  The allocation
 * auditor sees nothing left behind by the failed start.
 */
static int g_wi_inited;

static int
wi_init_ok(void *st)
{
	(void)st;
	g_wi_inited++;
	return XTC_OK;
}

struct wait_init {
	xtc_loop_t *loop;
	int bad_rc, good_rc, inited_at_return;
	xtc_svr_t *bad, *good;
	size_t live0, live1;
};

static void
wait_init_driver(void *arg)
{
	struct wait_init *w = arg;
	xtc_svr_callbacks_t good = XTC_SVR_CALLBACKS_INIT;
	xtc_svr_opts_t o = XTC_SVR_OPTS_INIT;
	o.wait_init = 1;
	good.init = wi_init_ok;
	/* One failed start first: process-wide caches (slabs, the scope
	 * pool) are made once and kept. */
	(void)xtc_svr_start(w->loop, &NOMEM_CB, NULL, &o, &w->bad);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	xtc_alloc_audit_stats(&w->live0, NULL);
	w->bad_rc = xtc_svr_start(w->loop, &NOMEM_CB, NULL, &o, &w->bad);
	/* The failed server finishes exiting on this loop. */
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	xtc_alloc_audit_stats(&w->live1, NULL);
	w->good_rc = xtc_svr_start(w->loop, &good, NULL, &o, &w->good);
	w->inited_at_return = g_wi_inited;
	if (w->good_rc == XTC_OK)
		(void)xtc_svr_stop(w->good);
}

static MunitResult
test_svr_wait_init(const MunitParameter p[], void *d)
{
	struct wait_init w;
	xtc_svr_opts_t o = XTC_SVR_OPTS_INIT;
	xtc_svr_t *s = NULL;
	(void)p;
	(void)d;
	memset(&w, 0, sizeof w);
	g_wi_inited = 0;
	munit_assert_int(xtc_loop_create(&w.loop), ==, XTC_OK);
	o.wait_init = 1;
	munit_assert_int(xtc_svr_start(w.loop, &NOMEM_CB, NULL, &o, &s), ==,
	    XTC_E_STATE);
	munit_assert_ptr_null(s);
	munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(w.loop, wait_init_driver, &w, NULL,
	                     NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(w.loop), ==, XTC_OK);
	(void)xtc_runtime_set_alloc_audit(0);
	munit_assert_int(w.bad_rc, ==, XTC_E_NOMEM);
	munit_assert_ptr_null(w.bad);
	munit_assert_size(w.live1, ==, w.live0);
	munit_assert_int(w.good_rc, ==, XTC_OK);
	munit_assert_int(w.inited_at_return, ==, 1);
	munit_assert_int(xtc_svr_join(w.good, 1000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(w.loop);
	return MUNIT_OK;
}

/*
 * A proc killed while it waits in a wait_init start: the server it was
 * starting is stopped and its handle freed (the start's scope finalizer
 * orphans it), whether the kill lands before init ends or after.
 */
static int g_wk_svr_ran, g_wk_svr_stopped;

static int
wk_init_slow(void *st)
{
	(void)st;
	g_wk_svr_ran++;
	(void)xtc_proc_sleep(10LL * 1000 * 1000);
	return XTC_OK;
}

static void
wk_terminate(void *st, int reason)
{
	(void)st;
	(void)reason;
	g_wk_svr_stopped++;
}

static void
wk_starter(void *arg)
{
	xtc_loop_t *loop = arg;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	xtc_svr_opts_t o = XTC_SVR_OPTS_INIT;
	xtc_svr_t *s = NULL;
	cb.init = wk_init_slow;
	cb.terminate = wk_terminate;
	o.wait_init = 1;
	(void)xtc_svr_start(loop, &cb, NULL, &o, &s);
	g_wk_svr_ran = -100; /* not reached: killed in the wait */
}

struct wk_drive {
	xtc_loop_t *loop;
	size_t live0, live1;
};

static void
wk_driver(void *arg)
{
	struct wk_drive *w = arg;
	xtc_pid_t pid;
	int i;
	/* Round 0 warms the caches; round 1 is measured. */
	for (i = 0; i < 2; i++) {
		if (i == 1)
			xtc_alloc_audit_stats(&w->live0, NULL);
		if (xtc_proc_spawn(w->loop, wk_starter, w->loop, NULL, &pid) !=
		    XTC_OK)
			return;
		(void)xtc_proc_sleep(2LL * 1000 * 1000); /* inside init */
		(void)xtc_exit_pid(pid, 5);
		(void)xtc_proc_sleep(30LL * 1000 * 1000); /* all exit */
	}
	xtc_alloc_audit_stats(&w->live1, NULL);
	/* A server left running would keep the loop up: end the run so the
	 * assertions report it. */
	(void)xtc_loop_stop(w->loop);
}

static MunitResult
test_svr_wait_init_killed(const MunitParameter p[], void *d)
{
	struct wk_drive w;
	(void)p;
	(void)d;
	memset(&w, 0, sizeof w);
	g_wk_svr_ran = g_wk_svr_stopped = 0;
	munit_assert_int(xtc_loop_create(&w.loop), ==, XTC_OK);
	munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(w.loop, wk_driver, &w, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(w.loop), ==, XTC_OK);
	(void)xtc_runtime_set_alloc_audit(0);
	munit_assert_int(g_wk_svr_ran, ==, 2);
	munit_assert_int(g_wk_svr_stopped, ==, 2);
	munit_assert_size(w.live1, ==, w.live0);
	xtc_loop_destroy(w.loop);
	return MUNIT_OK;
}

/*
 * 2.2 (report 15): xtc_svr_child_main makes the server the supervised
 * child.  A server whose handler crashes on request is restarted by the
 * supervisor on the same state (the count survives), answers by its
 * reg_name after the restart, and a drain (XTC_APP_SHUTDOWN_MSG) reaches
 * its handle_info, which stops it.  No xtc_svr_t exists to join.
 */
struct sc_state {
	int inits, count, drained;
};

static int
sc_init(void *st)
{
	((struct sc_state *)st)->inits++;
	return XTC_OK;
}

static int
sc_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	struct sc_state *s = st;
	if (n == 5 && memcmp(req, "crash", 5) == 0)
		(void)xtc_exit_self(7);
	s->count++;
	(void)xtc_svr_reply(call, &s->count, sizeof s->count);
	return XTC_SVR_CONTINUE;
}

static int
sc_info(void *st, const void *msg, size_t n)
{
	if (xtc_app_is_shutdown_msg(msg, n)) {
		((struct sc_state *)st)->drained = 1;
		return XTC_SVR_STOP;
	}
	return XTC_SVR_CONTINUE;
}

struct sc_drive {
	xtc_reg_t *reg;
	xtc_supervisor_t *sup;
	int c1, c2, c3, crash_rc;
	xtc_pid_t first, second;
};

static int
sc_call_int(xtc_reg_t *reg, const char *req, int *out)
{
	void *rep = NULL;
	size_t n = 0;
	int rc;
	rc = xtc_svr_call_name(reg, "counter", req, strlen(req), &rep, &n,
	    1000LL * 1000 * 1000);
	if (rc == XTC_OK && n == sizeof *out)
		memcpy(out, rep, sizeof *out);
	xtc_free(rep);
	return rc;
}

static void
sc_driver(void *arg)
{
	struct sc_drive *dr = arg;
	(void)xtc_reg_whereis_wait(dr->reg, "counter", XTC_PID_NONE,
	    1000LL * 1000 * 1000, &dr->first);
	(void)sc_call_int(dr->reg, "inc", &dr->c1);
	(void)sc_call_int(dr->reg, "inc", &dr->c2);
	dr->crash_rc = sc_call_int(dr->reg, "crash", &dr->c3);
	(void)xtc_reg_whereis_wait(dr->reg, "counter", dr->first,
	    1000LL * 1000 * 1000, &dr->second);
	(void)sc_call_int(dr->reg, "inc", &dr->c3);
	/* The drain an xtc_app_shutdown sends: handle_info stops it. */
	(void)xtc_send(dr->second, XTC_APP_SHUTDOWN_MSG,
	    sizeof XTC_APP_SHUTDOWN_MSG);
	(void)xtc_proc_sleep(10LL * 1000 * 1000);
	(void)xtc_sup_stop(dr->sup);
}

static MunitResult
test_svr_child_main(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	xtc_svr_child_t sc = XTC_SVR_CHILD_INIT;
	xtc_child_spec_t kid = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	struct sc_state st;
	struct sc_drive dr;
	(void)p;
	(void)d;
	memset(&st, 0, sizeof st);
	memset(&dr, 0, sizeof dr);
	cb.init = sc_init;
	cb.handle_call = sc_call;
	cb.handle_info = sc_info;
	sc.cb = &cb;
	sc.state = &st;
	kid.name = "counter";
	kid.reg_name = "counter";
	kid.fn = xtc_svr_child_main;
	kid.arg = &sc;
	kid.policy = XTC_RESTART_TRANSIENT;
	munit_assert_int(xtc_reg_create(&dr.reg), ==, XTC_OK);
	so.registry = dr.reg;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &so, &kid, 1, &dr.sup), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, sc_driver, &dr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(dr.c1, ==, 1);
	munit_assert_int(dr.c2, ==, 2);
	munit_assert_int(dr.crash_rc, ==, XTC_E_NOTFOUND);
	munit_assert_false(xtc_pid_eq(dr.first, dr.second));
	munit_assert_int(dr.c3, ==, 3); /* same state after the restart */
	munit_assert_int(st.inits, ==, 2);
	munit_assert_int(st.drained, ==, 1);
	munit_assert_int(xtc_sup_n_restarts(dr.sup), ==, 1);
	munit_assert_int(xtc_sup_join(dr.sup, 1000LL * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(dr.reg);
	return MUNIT_OK;
}

/* ================================================================
 * The payload a callback is handed is aligned (2.8), whatever the
 * caller's source address.  Each request carries a uint64_t and a long
 * double, sent from a byte buffer at offsets 0..7 as an in-proc call,
 * an off-proc (plain-thread) call, and a cast, and every callback
 * reads both as typed values straight from its pointer.  Through
 * v2026.12.04 the frames put the payload at + 26 (an in-proc call),
 * + 10 (an off-proc call), and + 1 (a cast): UBSan's alignment check
 * fails those reads, and a strict-alignment host faults.
 * ================================================================ */
struct al_req {
	uint64_t    u;
	long double ld;
};

static int g_al_calls, g_al_casts, g_al_bad;

static void
al_check(const void *msg, size_t size)
{
	const struct al_req *q = msg;
	if (size != sizeof *q ||
	    (uintptr_t)msg % _Alignof(struct al_req) != 0 ||
	    q->ld != (long double)q->u + 0.5L)    /* the typed reads */
		xtc_atomic_fetch_add_i32(&g_al_bad, 1, xtc_mo_seq_cst);
}

static int
al_handle_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	(void)st;
	al_check(req, sz);
	xtc_atomic_fetch_add_i32(&g_al_calls, 1, xtc_mo_seq_cst);
	(void)xtc_svr_reply(call, NULL, 0);
	return XTC_SVR_CONTINUE;
}

static int
al_handle_cast(void *st, const void *msg, size_t sz)
{
	(void)st;
	al_check(msg, sz);
	xtc_atomic_fetch_add_i32(&g_al_casts, 1, xtc_mo_seq_cst);
	return XTC_SVR_CONTINUE;
}

/* Send struct al_req { off, off + 0.5 } from raw + off. */
static const void *
al_at(unsigned char *raw, size_t off)
{
	struct al_req q;
	memset(&q, 0, sizeof q);
	q.u = off;
	q.ld = (long double)off + 0.5L;
	memcpy(raw + off, &q, sizeof q);
	return raw + off;
}

static void *
al_thread(void *arg)
{
	xtc_svr_t *s = arg;
	unsigned char raw[sizeof(struct al_req) + 8];
	size_t off;
	for (off = 0; off < 8; off++) {
		void *r = NULL;
		size_t n = 0;
		if (xtc_svr_call(xtc_svr_pid(s), al_at(raw, off),
		    sizeof(struct al_req), &r, &n,
		    10LL * 1000 * 1000 * 1000) != XTC_OK)
			xtc_atomic_fetch_add_i32(&g_al_bad, 1, xtc_mo_seq_cst);
		xtc_free(r);
	}
	return NULL;
}

static void
al_driver(void *arg)
{
	xtc_svr_t *s = arg;
	unsigned char raw[sizeof(struct al_req) + 8];
	pthread_t th;
	size_t off;
	for (off = 0; off < 8; off++) {
		void *r = NULL;
		size_t n = 0;
		(void)xtc_svr_cast(xtc_svr_pid(s), al_at(raw, off),
		    sizeof(struct al_req));
		if (xtc_svr_call(xtc_svr_pid(s), al_at(raw, off),
		    sizeof(struct al_req), &r, &n,
		    5LL * 1000 * 1000 * 1000) != XTC_OK)
			xtc_atomic_fetch_add_i32(&g_al_bad, 1, xtc_mo_seq_cst);
		xtc_free(r);
	}
	/* The off-proc calls, while this proc keeps the loop alive. */
	if (pthread_create(&th, NULL, al_thread, s) != 0) {
		xtc_atomic_fetch_add_i32(&g_al_bad, 1, xtc_mo_seq_cst);
	} else {
		while (xtc_atomic_load_i32(&g_al_calls, xtc_mo_seq_cst) < 16)
			(void)xtc_proc_sleep(1000 * 1000LL);
		(void)pthread_join(th, NULL);
	}
	(void)xtc_svr_stop(s);
}

static MunitResult
test_svr_payload_aligned(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t *svr = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	(void)p; (void)d;

	g_al_calls = g_al_casts = g_al_bad = 0;
	cb.handle_call = al_handle_call;
	cb.handle_cast = al_handle_cast;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, &cb, NULL, NULL, &svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, al_driver, svr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_al_bad, ==, 0);
	munit_assert_int(g_al_calls, ==, 16);
	munit_assert_int(g_al_casts, ==, 8);
	return MUNIT_OK;
}

/*
 * handle_cast_info / handle_info_info see the envelope's sender (davros
 * report 39): two procs and a registered plain thread cast, each seen
 * with its own pid, a raw send reaches handle_info_info, and a DOWN is
 * marked XTC_MSG_SYS and comes from the dead proc.  A server built with
 * the struct as it was before the two fields gets the plain callbacks.
 */
#define SI_MAX 16
static struct {
	char kind;          /* 'c' cast_info, 'i' info_info, 'C', 'I' plain */
	xtc_pid_t from;
	uint32_t flags;
	int tag;
} g_si[SI_MAX];
static int g_si_n;
static xtc_pid_t g_si_a, g_si_b, g_si_thr;
static xtc_atomic_pid_t g_si_srv;

static void
si_note(char kind, const void *msg, size_t size, const xtc_msg_info_t *mi)
{
	int tag = -1;
	if (g_si_n >= SI_MAX)
		return;
	if (size == sizeof tag)
		memcpy(&tag, msg, sizeof tag);
	g_si[g_si_n].kind = kind;
	g_si[g_si_n].from = mi != NULL ? mi->from : XTC_PID_NONE;
	g_si[g_si_n].flags = mi != NULL ? mi->flags : 0;
	g_si[g_si_n].tag = tag;
	g_si_n++;
}

static int
si_cast_info(void *st, const void *msg, size_t size,
    const xtc_msg_info_t *mi)
{
	(void)st;
	si_note('c', msg, size, mi);
	return XTC_SVR_CONTINUE;
}

static int
si_info_info(void *st, const void *msg, size_t size,
    const xtc_msg_info_t *mi)
{
	(void)st;
	si_note('i', msg, size, mi);
	return XTC_SVR_CONTINUE;
}

static int
si_cast(void *st, const void *msg, size_t size)
{
	(void)st;
	si_note('C', msg, size, NULL);
	return XTC_SVR_CONTINUE;
}

static int
si_info(void *st, const void *msg, size_t size)
{
	(void)st;
	si_note('I', msg, size, NULL);
	return XTC_SVR_CONTINUE;
}

/* A caster proc: cast its tag, then wait to be told to exit. */
static void
si_caster(void *arg)
{
	int tag = (int)(intptr_t)arg;
	void *m = NULL;
	size_t n = 0;
	(void)xtc_svr_cast(xtc_atomic_pid_load(&g_si_srv), &tag, sizeof tag);
	(void)xtc_recv(&m, &n, 5LL * 1000 * 1000 * 1000);
	xtc_free(m);
}

static void *
si_thread(void *arg)
{
	int tag = 3;
	(void)arg;
	if (xtc_thread_register("si-thread", &g_si_thr) == XTC_OK)
		(void)xtc_svr_cast(xtc_atomic_pid_load(&g_si_srv), &tag,
		    sizeof tag);
	return NULL;
}

static int
si_seen(int from_n)
{
	return g_si_n >= from_n;
}

/* Wait (parked) until the server has noted n messages. */
static void
si_wait(int n)
{
	int i;
	for (i = 0; i < 5000 && !si_seen(n); i++)
		(void)xtc_proc_sleep(1000 * 1000LL);
}

static void
si_driver(void *arg)
{
	xtc_svr_t *svr = arg;
	xtc_pid_t srv = xtc_svr_pid(svr);
	pthread_t th;
	void *r = NULL;
	size_t rn = 0;
	int tag = 4, go = 0;

	xtc_atomic_pid_store(&g_si_srv, srv);
	(void)xtc_proc_spawn(xtc_proc_loop(), si_caster, (void *)(intptr_t)1,
	    NULL, &g_si_a);
	(void)xtc_proc_spawn(xtc_proc_loop(), si_caster, (void *)(intptr_t)2,
	    NULL, &g_si_b);
	si_wait(2);
	if (pthread_create(&th, NULL, si_thread, NULL) == 0) {
		(void)pthread_join(th, NULL);
		si_wait(3);
	}
	(void)xtc_send(srv, &tag, sizeof tag);   /* raw: an info */
	si_wait(4);
	/* The server monitors caster a, which then exits: a DOWN. */
	if (xtc_svr_call(srv, &go, sizeof go, &r, &rn,
	    5LL * 1000 * 1000 * 1000) == XTC_OK)
		xtc_free(r);
	(void)xtc_send(g_si_a, &go, sizeof go);
	si_wait(5);
	(void)xtc_send(g_si_b, &go, sizeof go);
	(void)xtc_svr_stop(svr);
}

/* The call asks the server to monitor caster a. */
static int
si_call(void *st, const void *req, size_t sz, xtc_svr_call_t *call)
{
	uint64_t ref;
	(void)st; (void)req; (void)sz;
	(void)xtc_monitor(g_si_a, &ref);
	(void)xtc_svr_reply(call, NULL, 0);
	return XTC_SVR_CONTINUE;
}

static void
si_run(const xtc_svr_callbacks_t *cb)
{
	xtc_loop_t *loop = NULL;
	xtc_svr_t *svr = NULL;

	memset(g_si, 0, sizeof g_si);
	g_si_n = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_start(loop, cb, NULL, NULL, &svr), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, si_driver, svr, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_svr_join(svr, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
}

static MunitResult
test_svr_callbacks_see_sender(const MunitParameter p[], void *d)
{
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	int i;
	(void)p; (void)d;

	/* The envelope callbacks, with the plain ones set too: the
	 * envelope ones win. */
	cb.handle_call = si_call;
	cb.handle_cast = si_cast;
	cb.handle_info = si_info;
	cb.handle_cast_info = si_cast_info;
	cb.handle_info_info = si_info_info;
	si_run(&cb);
	munit_assert_int(g_si_n, ==, 5);
	for (i = 0; i < 2; i++) {
		munit_assert_char(g_si[i].kind, ==, 'c');
		munit_assert_int(g_si[i].flags, ==, 0);
		munit_assert_true(xtc_pid_eq(g_si[i].from,
		    g_si[i].tag == 1 ? g_si_a : g_si_b));
	}
	munit_assert_true(!xtc_pid_eq(g_si_a, g_si_b));
	munit_assert_char(g_si[2].kind, ==, 'c');
	munit_assert_int(g_si[2].tag, ==, 3);
	munit_assert_false(xtc_pid_is_none(g_si_thr));
	munit_assert_true(xtc_pid_eq(g_si[2].from, g_si_thr));
	munit_assert_char(g_si[3].kind, ==, 'i');
	munit_assert_int(g_si[3].tag, ==, 4);
	munit_assert_int(g_si[3].flags, ==, 0);
	munit_assert_char(g_si[4].kind, ==, 'i');
	munit_assert_int(g_si[4].flags, ==, XTC_MSG_SYS);
	munit_assert_true(xtc_pid_eq(g_si[4].from, g_si_a));

	/* A server built with the struct before the two fields: plain
	 * callbacks, whatever lies past its size. */
	cb.size = offsetof(xtc_svr_callbacks_t, handle_cast_info);
	si_run(&cb);
	munit_assert_int(g_si_n, ==, 5);
	for (i = 0; i < 3; i++)
		munit_assert_char(g_si[i].kind, ==, 'C');
	munit_assert_char(g_si[3].kind, ==, 'I');
	munit_assert_char(g_si[4].kind, ==, 'I');
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/svr_basic", test_svr_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/call_name", test_svr_call_name, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/call_abortable", test_svr_call_abortable, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/deferred_reply", test_svr_deferred_reply, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/handle_continue", test_svr_handle_continue, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/init_fail_exits", test_svr_init_fail_exits, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/call_off_loop",  test_svr_call_off_loop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/off_loop_late_reply", test_svr_off_loop_late_reply, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/inproc_late_replies", test_svr_inproc_late_replies, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/inproc_reply_not_spoofed", test_svr_inproc_reply_not_spoofed, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/raw_send_verbatim", test_svr_raw_send_verbatim, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/huge_timeout", test_svr_huge_timeout, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/server_dies_mid_call", test_svr_server_dies_mid_call, NULL, NULL, MUNIT_TEST_OPTION_NONE, dying_params },
	{ "/call_leaves_no_monitor", test_svr_call_leaves_no_monitor, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/opts_proc_knobs", test_svr_opts_proc_knobs, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_init", test_svr_wait_init, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_init_killed", test_svr_wait_init_killed, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/child_main", test_svr_child_main, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/payload_aligned", test_svr_payload_aligned, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/callbacks_see_sender", test_svr_callbacks_see_sender, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10.5/svr", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
