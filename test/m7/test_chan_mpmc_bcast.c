/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m7/test_chan_mpmc_bcast.c -- M7.5 mpmc + broadcast.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_chan.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"

/* mpmc: P producers + C consumers; every message delivered exactly once. */
#define MPMC_PRODS 4
#define MPMC_CONS  4
#define MPMC_PER   500

struct mpmc_p { xtc_chan_mpmc_t *c; int id; };
struct mpmc_c {
	xtc_chan_mpmc_t *c;
	int taken;
	int *seen;
};

static void *
mpmc_prod(void *a)
{
	struct mpmc_p *p = a;
	int i;
	for (i = 0; i < MPMC_PER; i++) {
		intptr_t v = ((intptr_t)p->id << 24) | (i + 1);
		while (xtc_chan_mpmc_try_send(p->c, (void *)v) == XTC_E_AGAIN)
			sched_yield();
	}
	return NULL;
}

static void *
mpmc_cons(void *a)
{
	struct mpmc_c *c = a;
	int total = MPMC_PRODS * MPMC_PER;
	for (;;) {
		void *v;
		int rc = xtc_chan_mpmc_try_recv(c->c, &v);
		if (rc == XTC_E_AGAIN) {
			if (xtc_atomic_load_i32(c->seen, xtc_mo_relaxed) ==
			    total)
				break;
			sched_yield();
			continue;
		}
		if (rc != XTC_OK) break;
		c->taken++;
		xtc_atomic_fetch_add_i32(c->seen, 1, xtc_mo_relaxed);
	}
	return NULL;
}

static MunitResult
test_mpmc(const MunitParameter p[], void *d)
{
	xtc_chan_mpmc_t *c;
	pthread_t prods[MPMC_PRODS], cons[MPMC_CONS];
	struct mpmc_p ps[MPMC_PRODS];
	struct mpmc_c cs[MPMC_CONS];
	int seen = 0;
	int total_taken = 0, i;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpmc_create(NULL, 32, &c), ==, XTC_OK);
	for (i = 0; i < MPMC_PRODS; i++) {
		ps[i].c = c; ps[i].id = i;
		pthread_create(&prods[i], NULL, mpmc_prod, &ps[i]);
	}
	for (i = 0; i < MPMC_CONS; i++) {
		cs[i].c = c; cs[i].taken = 0; cs[i].seen = &seen;
		pthread_create(&cons[i], NULL, mpmc_cons, &cs[i]);
	}
	for (i = 0; i < MPMC_PRODS; i++) pthread_join(prods[i], NULL);
	for (i = 0; i < MPMC_CONS; i++) pthread_join(cons[i], NULL);
	for (i = 0; i < MPMC_CONS; i++) total_taken += cs[i].taken;
	munit_assert_int(total_taken, ==, MPMC_PRODS * MPMC_PER);
	munit_assert_int((int)xtc_atomic_load_i32(&seen, xtc_mo_seq_cst), ==,
	    MPMC_PRODS * MPMC_PER);
	xtc_chan_mpmc_destroy(c);
	return MUNIT_OK;
}

/* broadcast: every subscriber sees every message until it lags. */
static MunitResult
test_broadcast_basic(const MunitParameter p[], void *d)
{
	xtc_chan_broadcast_t *c;
	xtc_chan_broadcast_recv_t *r1, *r2;
	int items[5] = { 10, 20, 30, 40, 50 };
	void *v; int lagged;
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_chan_broadcast_create(NULL, 8, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_broadcast_subscribe(c, &r1), ==, XTC_OK);
	munit_assert_int(xtc_chan_broadcast_subscribe(c, &r2), ==, XTC_OK);
	for (i = 0; i < 5; i++)
		munit_assert_int(xtc_chan_broadcast_send(c, &items[i]), ==, XTC_OK);
	for (i = 0; i < 5; i++) {
		munit_assert_int(xtc_chan_broadcast_recv(r1, &v, &lagged), ==, XTC_OK);
		munit_assert_ptr(v, ==, &items[i]);
		munit_assert_int(lagged, ==, 0);
		munit_assert_int(xtc_chan_broadcast_recv(r2, &v, &lagged), ==, XTC_OK);
		munit_assert_ptr(v, ==, &items[i]);
	}
	munit_assert_int(xtc_chan_broadcast_recv(r1, &v, &lagged), ==, XTC_E_AGAIN);
	xtc_chan_broadcast_unsubscribe(r1);
	xtc_chan_broadcast_unsubscribe(r2);
	xtc_chan_broadcast_destroy(c);
	return MUNIT_OK;
}

/* broadcast: lagger reports drops. */
static MunitResult
test_broadcast_lag(const MunitParameter p[], void *d)
{
	xtc_chan_broadcast_t *c;
	xtc_chan_broadcast_recv_t *r;
	int items[20], i;
	void *v; int lagged;
	(void)p; (void)d;
	munit_assert_int(xtc_chan_broadcast_create(NULL, 4, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_broadcast_subscribe(c, &r), ==, XTC_OK);
	for (i = 0; i < 20; i++) {
		items[i] = i;
		munit_assert_int(xtc_chan_broadcast_send(c, &items[i]), ==, XTC_OK);
	}
	/* Receiver wasn't consuming; cap=4 so we lost 16. */
	munit_assert_int(xtc_chan_broadcast_recv(r, &v, &lagged), ==, XTC_OK);
	munit_assert_int(lagged, ==, 16);
	/* The remaining 4 items are visible. */
	for (i = 0; i < 3; i++) {
		munit_assert_int(xtc_chan_broadcast_recv(r, &v, &lagged), ==, XTC_OK);
		munit_assert_int(lagged, ==, 0);
	}
	xtc_chan_broadcast_unsubscribe(r);
	xtc_chan_broadcast_destroy(c);
	return MUNIT_OK;
}


/* ----- wakers (2.9), the harness of test_chan.c's waker tests ----- */

/*
 * A counter task parks forever and counts its runs; a driver task on
 * the same loop acts on a channel one step per run and checks the
 * count.  A wake enqueues the counter ahead of the driver's RESCHED, so
 * at step k+1 the counter has run once for each wake step k gave it.
 */
struct wk_counter {
	xtc_waker_t w;
	int runs;
	int stop;
};

struct wk_drv {
	struct wk_counter *k;
	int step;
	int (*script)(struct wk_drv *, int);   /* 1 while more steps */
	void *chan;
};

static int
wk_counter_step(xtc_task_t *self, void *u)
{
	struct wk_counter *k = u;
	if (k->runs++ == 0)
		munit_assert_int(xtc_task_waker(self, &k->w), ==, XTC_OK);
	return k->stop ? XTC_TASK_DONE : XTC_TASK_PENDING;
}

static int
wk_drv_step(xtc_task_t *self, void *u)
{
	struct wk_drv *d = u;
	(void)self;
	if (d->script(d, d->step++))
		return XTC_TASK_RESCHED;
	d->k->stop = 1;
	(void)xtc_waker_wake(&d->k->w);
	return XTC_TASK_DONE;
}

static void
wk_run(int (*script)(struct wk_drv *, int), void *chan)
{
	xtc_loop_t *loop = NULL;
	struct wk_counter k;
	struct wk_drv d;

	memset(&k, 0, sizeof k);
	memset(&d, 0, sizeof d);
	d.k = &k;
	d.script = script;
	d.chan = chan;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, wk_counter_step, &k, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, wk_drv_step, &d, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
}

/* The mpmc wakers: a send fires the receive waker, a receive the send
 * waker, shutdown both; each fires at once when its condition holds. */
static int
mpmc_waker_script(struct wk_drv *d, int step)
{
	xtc_chan_mpmc_t *c = d->chan;
	static int a = 1;
	void *v;

	switch (step) {
	case 0:
		/* Empty: no receive wake until a send. */
		munit_assert_int(xtc_chan_mpmc_set_recv_waker(c, &d->k->w), ==,
		    XTC_OK);
		return 1;
	case 1:
		munit_assert_int(d->k->runs, ==, 1);
		munit_assert_int(xtc_chan_mpmc_try_send(c, &a), ==, XTC_OK);
		return 1;
	case 2:
		munit_assert_int(d->k->runs, ==, 2);
		munit_assert_int(xtc_chan_mpmc_try_send(c, &a), ==, XTC_OK);
		/* Full: the send waker waits for a receive. */
		munit_assert_int(xtc_chan_mpmc_set_send_waker(c, &d->k->w), ==,
		    XTC_OK);
		return 1;
	case 3:
		/* The second send woke the receive waker once more. */
		munit_assert_int(d->k->runs, ==, 3);
		munit_assert_int(xtc_chan_mpmc_try_recv(c, &v), ==, XTC_OK);
		return 1;
	case 4:
		munit_assert_int(d->k->runs, ==, 4);   /* room */
		/* An item is there: the receive waker fires at once. */
		munit_assert_int(xtc_chan_mpmc_set_recv_waker(c, &d->k->w), ==,
		    XTC_OK);
		return 1;
	case 5:
		munit_assert_int(d->k->runs, ==, 5);
		munit_assert_int(xtc_chan_mpmc_shutdown(c), ==, XTC_OK);
		return 1;
	default:
		munit_assert_int(d->k->runs, ==, 6);   /* the close */
		return 0;
	}
}

static MunitResult
test_mpmc_wakers(const MunitParameter p[], void *d)
{
	xtc_chan_mpmc_t *c;
	xtc_waker_t inert = { NULL, NULL };
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpmc_create(NULL, 2, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpmc_set_recv_waker(NULL, &inert), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_chan_mpmc_set_send_waker(c, NULL), ==,
	    XTC_E_INVAL);
	wk_run(mpmc_waker_script, c);
	xtc_chan_mpmc_destroy(c);
	return MUNIT_OK;
}

/* A subscriber's waker: every send fires it, and it fires at once when a
 * message is already there. */
struct bc_pair {
	xtc_chan_broadcast_t      *c;
	xtc_chan_broadcast_recv_t *r;
};

static int
bcast_waker_script(struct wk_drv *d, int step)
{
	struct bc_pair *bp = d->chan;
	xtc_chan_broadcast_recv_t *r = bp->r;
	xtc_chan_broadcast_t *c = bp->c;
	static int a = 1;
	void *v;
	int lagged;

	switch (step) {
	case 0:
		munit_assert_int(xtc_chan_broadcast_recv_set_waker(r, &d->k->w),
		    ==, XTC_OK);
		return 1;
	case 1:
		munit_assert_int(d->k->runs, ==, 1);
		munit_assert_int(xtc_chan_broadcast_send(c, &a), ==, XTC_OK);
		return 1;
	case 2:
		munit_assert_int(d->k->runs, ==, 2);
		munit_assert_int(xtc_chan_broadcast_recv_set_waker(r, &d->k->w),
		    ==, XTC_OK);
		return 1;
	case 3:
		munit_assert_int(d->k->runs, ==, 3);   /* one is there */
		munit_assert_int(xtc_chan_broadcast_recv(r, &v, &lagged), ==,
		    XTC_OK);
		munit_assert_int(xtc_chan_broadcast_recv_set_waker(r, &d->k->w),
		    ==, XTC_OK);
		return 1;
	default:
		munit_assert_int(d->k->runs, ==, 3);   /* caught up */
		return 0;
	}
}

static MunitResult
test_broadcast_recv_waker(const MunitParameter p[], void *d)
{
	xtc_chan_broadcast_t *c;
	xtc_chan_broadcast_recv_t *r;
	xtc_waker_t inert = { NULL, NULL };
	struct bc_pair bp;
	static int a = 1;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_broadcast_create(NULL, 4, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_broadcast_subscribe(c, &r), ==, XTC_OK);
	bp.c = c;
	bp.r = r;
	munit_assert_int(xtc_chan_broadcast_recv_set_waker(NULL, &inert), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_chan_broadcast_recv_set_waker(r, NULL), ==,
	    XTC_E_INVAL);
	wk_run(bcast_waker_script, &bp);
	/* A subscriber's waker goes with it. */
	xtc_chan_broadcast_unsubscribe(r);
	munit_assert_int(xtc_chan_broadcast_send(c, &a), ==, XTC_OK);
	xtc_chan_broadcast_destroy(c);
	return MUNIT_OK;
}


/* ----- parking calls (2.9) ---------------------------------------- */

/*
 * Three senders and three receivers park on an mpmc channel of
 * capacity 2 across three loops; every item arrives exactly once, in
 * per-sender order, and every receiver sees XTC_E_CLOSED at the end.
 */
#define PM_SEND 3
#define PM_RECV 3
#define PM_PER  4000

struct pm_ctx {
	xtc_chan_mpmc_t *c;
	int sent_done;
	int seen[PM_SEND * PM_PER];
	int last[PM_RECV][PM_SEND];
	int bad, closed;
};

struct pm_arg { struct pm_ctx *x; int id; };

static void
pm_sender(void *arg)
{
	struct pm_arg *a = arg;
	int i;
	for (i = 0; i < PM_PER; i++) {
		intptr_t v = (intptr_t)a->id * PM_PER + i + 1;
		if (xtc_chan_mpmc_send(a->x->c, (void *)v, XTC_FOREVER) !=
		    XTC_OK)
			xtc_atomic_store_i32(&a->x->bad, 1, xtc_mo_relaxed);
	}
	if (xtc_atomic_fetch_add_i32(&a->x->sent_done, 1, xtc_mo_acq_rel) ==
	    PM_SEND - 1)
		(void)xtc_chan_mpmc_shutdown(a->x->c);
}

static void
pm_receiver(void *arg)
{
	struct pm_arg *a = arg;
	void *v;
	int rc, s, i;
	while ((rc = xtc_chan_mpmc_recv(a->x->c, XTC_FOREVER, &v)) ==
	    XTC_OK) {
		i = (int)(intptr_t)v - 1;
		s = i / PM_PER;
		if (i % PM_PER < a->x->last[a->id][s])
			xtc_atomic_store_i32(&a->x->bad, 1, xtc_mo_relaxed);
		a->x->last[a->id][s] = i % PM_PER;
		xtc_atomic_fetch_add_i32(&a->x->seen[i], 1, xtc_mo_relaxed);
	}
	if (rc == XTC_E_CLOSED)
		xtc_atomic_fetch_add_i32(&a->x->closed, 1, xtc_mo_relaxed);
}

static MunitResult
test_mpmc_park(const MunitParameter p[], void *d)
{
	static struct pm_ctx x;
	struct pm_arg sa[PM_SEND], ra[PM_RECV];
	xtc_exec_t *e = NULL;
	void *v;
	int i;
	(void)p; (void)d;

	memset(&x, 0, sizeof x);
	munit_assert_int(xtc_chan_mpmc_create(NULL, 2, &x.c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpmc_recv(x.c, XTC_NOWAIT, &v), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_chan_mpmc_recv(x.c, 1000000, &v), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &e), ==, XTC_OK);
	for (i = 0; i < PM_RECV; i++) {
		ra[i].x = &x;
		ra[i].id = i;
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, (unsigned)i),
		    pm_receiver, &ra[i], NULL, NULL), ==, XTC_OK);
	}
	for (i = 0; i < PM_SEND; i++) {
		sa[i].x = &x;
		sa[i].id = i;
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e,
		    (unsigned)(i + 1) % 3), pm_sender, &sa[i], NULL, NULL), ==,
		    XTC_OK);
	}
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	munit_assert_int(x.bad, ==, 0);
	munit_assert_int(x.closed, ==, PM_RECV);
	for (i = 0; i < PM_SEND * PM_PER; i++)
		munit_assert_int(x.seen[i], ==, 1);
	munit_assert_int(xtc_chan_mpmc_send(x.c, &x, XTC_FOREVER), ==,
	    XTC_E_CLOSED);
	xtc_exec_destroy(e);
	xtc_chan_mpmc_destroy(x.c);

	/* A full channel: NOWAIT is AGAIN, a bounded wait TIMEDOUT. */
	munit_assert_int(xtc_chan_mpmc_create(NULL, 1, &x.c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpmc_send(x.c, &x, XTC_NOWAIT), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpmc_send(x.c, &x, XTC_NOWAIT), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_chan_mpmc_send(x.c, &x, 1000000), ==,
	    XTC_E_TIMEDOUT);
	xtc_chan_mpmc_destroy(x.c);
	return MUNIT_OK;
}

/* Two subscribers park for each broadcast message on their own loops.
 * The ring holds every message, so a subscriber that falls behind (a
 * loaded host, a sanitizer) catches up instead of lagging. */
#define PB_N 200

struct pb_ctx {
	xtc_chan_broadcast_t *c;
	xtc_chan_broadcast_recv_t *r[2];
	int got[2], bad;
};

struct pb_arg { struct pb_ctx *x; int id; };

static void
pb_subscriber(void *arg)
{
	struct pb_arg *a = arg;
	void *v;
	int lagged;
	while (a->x->got[a->id] < PB_N) {
		if (xtc_chan_broadcast_recv_timeout(a->x->r[a->id], XTC_FOREVER,
		    &v, &lagged) != XTC_OK || lagged != 0 ||
		    (intptr_t)v != a->x->got[a->id] + 1) {
			xtc_atomic_store_i32(&a->x->bad, 1, xtc_mo_relaxed);
			return;
		}
		a->x->got[a->id]++;
	}
}

static void
pb_sender(void *arg)
{
	struct pb_ctx *x = arg;
	intptr_t i;
	for (i = 1; i <= PB_N; i++) {
		(void)xtc_chan_broadcast_send(x->c, (void *)i);
		/* Space the sends so the subscribers park for most of them. */
		(void)xtc_proc_sleep(20000);
	}
}

static MunitResult
test_broadcast_park(const MunitParameter p[], void *d)
{
	static struct pb_ctx x;
	struct pb_arg a[2];
	xtc_exec_t *e = NULL;
	void *v;
	int lagged, i;
	(void)p; (void)d;

	memset(&x, 0, sizeof x);
	munit_assert_int(xtc_chan_broadcast_create(NULL, PB_N, &x.c), ==,
	    XTC_OK);
	for (i = 0; i < 2; i++)
		munit_assert_int(xtc_chan_broadcast_subscribe(x.c, &x.r[i]), ==,
		    XTC_OK);
	munit_assert_int(xtc_chan_broadcast_recv_timeout(x.r[0], XTC_NOWAIT,
	    &v, &lagged), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_chan_broadcast_recv_timeout(x.r[0], 1000000, &v,
	    &lagged), ==, XTC_E_TIMEDOUT);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &e), ==, XTC_OK);
	for (i = 0; i < 2; i++) {
		a[i].x = &x;
		a[i].id = i;
		munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, (unsigned)i),
		    pb_subscriber, &a[i], NULL, NULL), ==, XTC_OK);
	}
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 2), pb_sender, &x,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	munit_assert_int(x.bad, ==, 0);
	munit_assert_int(x.got[0], ==, PB_N);
	munit_assert_int(x.got[1], ==, PB_N);
	xtc_exec_destroy(e);
	xtc_chan_broadcast_unsubscribe(x.r[0]);
	xtc_chan_broadcast_unsubscribe(x.r[1]);
	xtc_chan_broadcast_destroy(x.c);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/mpmc",            test_mpmc,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/broadcast_basic", test_broadcast_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/broadcast_lag",   test_broadcast_lag,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpmc_wakers",     test_mpmc_wakers,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/broadcast_recv_waker", test_broadcast_recv_waker, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpmc_park",       test_mpmc_park,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/broadcast_park",  test_broadcast_park,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m7.5/chan", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
