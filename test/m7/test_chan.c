/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m7/test_chan.c -- verifies M7 channel APIs.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_chan.h"
#include "xtc_loop.h"
#include "xtc_int.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_preempt.h"
#include "xtc_preempt_involuntary.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"

/* ----- oneshot ---------------------------------------------------- */

static MunitResult
test_oneshot_basic(const MunitParameter p[], void *d)
{
	xtc_chan_oneshot_t *c;
	void *out = NULL;
	int marker = 7;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_oneshot_create(NULL, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_oneshot_try_recv(c, &out), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_chan_oneshot_send(c, &marker), ==, XTC_OK);
	munit_assert_int(xtc_chan_oneshot_try_recv(c, &out), ==, XTC_OK);
	munit_assert_ptr(out, ==, &marker);
	/* Second send must fail. */
	munit_assert_int(xtc_chan_oneshot_send(c, &marker), ==, XTC_E_INVAL);
	xtc_chan_oneshot_destroy(c);
	return MUNIT_OK;
}

/* ----- mpsc ------------------------------------------------------- */

static MunitResult
test_mpsc_basic(const MunitParameter p[], void *d)
{
	xtc_chan_mpsc_t *c;
	int items[8], i;
	void *out = NULL;
	(void)p; (void)d;
	munit_assert_int(xtc_chan_mpsc_create(NULL, 8, &c), ==, XTC_OK);
	for (i = 0; i < 8; i++) {
		items[i] = i;
		munit_assert_int(xtc_chan_mpsc_try_send(c, &items[i]),
		    ==, XTC_OK);
	}
	/* Capacity is now 8 -- next send must fail. */
	munit_assert_int(xtc_chan_mpsc_try_send(c, &items[0]),
	    ==, XTC_E_AGAIN);
	for (i = 0; i < 8; i++) {
		munit_assert_int(xtc_chan_mpsc_try_recv(c, &out), ==, XTC_OK);
		munit_assert_ptr(out, ==, &items[i]);   /* FIFO */
	}
	munit_assert_int(xtc_chan_mpsc_try_recv(c, &out), ==, XTC_E_AGAIN);
	xtc_chan_mpsc_destroy(c);
	return MUNIT_OK;
}

/* mpsc set_waker: NULL guards + the wake_now branch (a message already
 * buffered when the waker is registered) + close firing the waker. */
static MunitResult
test_mpsc_set_waker(const MunitParameter p[], void *d)
{
	xtc_chan_mpsc_t *c;
	xtc_waker_t inert = { NULL, NULL };
	int item = 3;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpsc_create(NULL, 4, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_set_waker(NULL, &inert), ==, XTC_E_INVAL);
	munit_assert_int(xtc_chan_mpsc_set_waker(c, NULL), ==, XTC_E_INVAL);
	/* Buffer a message, then register the waker -> wake_now branch. */
	munit_assert_int(xtc_chan_mpsc_try_send(c, &item), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_set_waker(c, &inert), ==, XTC_OK);
	/* Close fires the registered waker too. */
	munit_assert_int(xtc_chan_mpsc_shutdown(c), ==, XTC_OK);
	xtc_chan_mpsc_destroy(c);
	return MUNIT_OK;
}

/* mpsc N producers, 1 consumer -- no message lost, no duplicates. */
#define NP 8
#define MSG_PER 1000
struct mpsc_ctx { xtc_chan_mpsc_t *c; int id; };

static void *
mpsc_producer(void *arg)
{
	struct mpsc_ctx *cx = arg;
	int i;
	for (i = 0; i < MSG_PER; i++) {
		intptr_t v = ((intptr_t)cx->id << 24) | (i + 1);
		while (xtc_chan_mpsc_try_send(cx->c, (void *)v) == XTC_E_AGAIN)
			__os_thread_yield();
	}
	return NULL;
}

static MunitResult
test_mpsc_concurrent(const MunitParameter p[], void *d)
{
	xtc_chan_mpsc_t *c;
	pthread_t prods[NP];
	struct mpsc_ctx ctxs[NP];
	int i, total = 0;
	int seen[NP] = {0};
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpsc_create(NULL, 64, &c), ==, XTC_OK);
	for (i = 0; i < NP; i++) {
		ctxs[i].c = c; ctxs[i].id = i;
		munit_assert_int(pthread_create(&prods[i], NULL,
		    mpsc_producer, &ctxs[i]), ==, 0);
	}
	while (total < NP * MSG_PER) {
		void *v;
		int rc = xtc_chan_mpsc_try_recv(c, &v);
		if (rc == XTC_E_AGAIN) { __os_thread_yield(); continue; }
		munit_assert_int(rc, ==, XTC_OK);
		{
			int prod = (int)((intptr_t)v >> 24);
			int seq  = (int)((intptr_t)v & 0xffffff);
			munit_assert_int(prod, >=, 0); munit_assert_int(prod, <, NP);
			munit_assert_int(seq, >=, 1);  munit_assert_int(seq, <=, MSG_PER);
			seen[prod]++;
		}
		total++;
	}
	for (i = 0; i < NP; i++) pthread_join(prods[i], NULL);
	for (i = 0; i < NP; i++) munit_assert_int(seen[i], ==, MSG_PER);
	xtc_chan_mpsc_destroy(c);
	return MUNIT_OK;
}

/* ----- watch ------------------------------------------------------ */

static MunitResult
test_watch_latest_wins(const MunitParameter p[], void *d)
{
	xtc_chan_watch_t *c;
	int a = 1, b = 2, ccc = 3;
	void *out = NULL;
	(void)p; (void)d;
	munit_assert_int(xtc_chan_watch_create(NULL, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_watch_recv(c, &out), ==, XTC_E_AGAIN);
	xtc_chan_watch_send(c, &a);
	xtc_chan_watch_send(c, &b);
	xtc_chan_watch_send(c, &ccc);
	munit_assert_int(xtc_chan_watch_recv(c, &out), ==, XTC_OK);
	munit_assert_ptr(out, ==, &ccc);
	xtc_chan_watch_destroy(c);
	return MUNIT_OK;
}

/* ----- resource governance --------------------------------------- */

static MunitResult
test_res_caps(const MunitParameter p[], void *d)
{
	xtc_res_t r;
	xtc_res_caps_t caps = XTC_RES_CAPS_INIT;
	xtc_chan_mpsc_t *c1, *c2;
	(void)p; (void)d;
	caps.channels = 1;
	caps.chan_slots = 4;
	munit_assert_int(xtc_res_init(&r, &caps), ==, XTC_OK);

	munit_assert_int(xtc_chan_mpsc_create(&r, 8, &c1), ==, XTC_OK);
	/* Second channel rejected by cap. */
	munit_assert_int(xtc_chan_mpsc_create(&r, 8, &c2), ==, XTC_E_RESOURCE);
	munit_assert_int64(xtc_res_rejects(&r, XTC_RES_CHANNELS), ==, 1);

	/* Slot cap. */
	{
		intptr_t v = 1;
		munit_assert_int(xtc_chan_mpsc_try_send(c1, (void *)v), ==, XTC_OK);
		munit_assert_int(xtc_chan_mpsc_try_send(c1, (void *)v), ==, XTC_OK);
		munit_assert_int(xtc_chan_mpsc_try_send(c1, (void *)v), ==, XTC_OK);
		munit_assert_int(xtc_chan_mpsc_try_send(c1, (void *)v), ==, XTC_OK);
		/* 5th send hits the slot cap (4). */
		munit_assert_int(xtc_chan_mpsc_try_send(c1, (void *)v),
		    ==, XTC_E_RESOURCE);
		munit_assert_int64(xtc_res_rejects(&r, XTC_RES_CHAN_SLOTS),
		    ==, 1);
	}
	xtc_chan_mpsc_destroy(c1);
	munit_assert_int64(xtc_res_used(&r, XTC_RES_CHANNELS), ==, 0);
	munit_assert_int64(xtc_res_used(&r, XTC_RES_CHAN_SLOTS), ==, 0);
	return MUNIT_OK;
}

static MunitResult
test_demand_backpressure(const MunitParameter p[], void *d)
{
	xtc_chan_demand_t *c = NULL;
	int items[5] = { 10, 11, 12, 13, 14 };
	void *out = NULL;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_demand_create(NULL, 4, &c), ==, XTC_OK);

	/* No demand yet: a send is refused (backpressure). */
	munit_assert_int(xtc_chan_demand_send(c, &items[0]), ==, XTC_E_AGAIN);
	munit_assert_size(xtc_chan_demand_outstanding(c), ==, 0);

	/* Consumer asks for 2; producer may send exactly 2. */
	munit_assert_int(xtc_chan_demand_ask(c, 2), ==, XTC_OK);
	munit_assert_size(xtc_chan_demand_outstanding(c), ==, 2);
	munit_assert_int(xtc_chan_demand_send(c, &items[0]), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_send(c, &items[1]), ==, XTC_OK);
	/* Demand exhausted: the third send is refused. */
	munit_assert_int(xtc_chan_demand_send(c, &items[2]), ==, XTC_E_AGAIN);
	munit_assert_size(xtc_chan_demand_outstanding(c), ==, 0);
	munit_assert_size(xtc_chan_demand_len(c), ==, 2);

	/* Consumer drains -- recv does NOT itself grant demand. */
	munit_assert_int(xtc_chan_demand_try_recv(c, &out), ==, XTC_OK);
	munit_assert_ptr_equal(out, &items[0]);
	munit_assert_int(xtc_chan_demand_try_recv(c, &out), ==, XTC_OK);
	munit_assert_ptr_equal(out, &items[1]);
	munit_assert_int(xtc_chan_demand_try_recv(c, &out), ==, XTC_E_AGAIN);
	/* Still no demand, so still no send. */
	munit_assert_int(xtc_chan_demand_send(c, &items[2]), ==, XTC_E_AGAIN);

	/* Ask for more than the buffer holds: demand accrues but the
	 * buffer cap (4) still bounds in-flight items. */
	munit_assert_int(xtc_chan_demand_ask(c, 10), ==, XTC_OK);
	for (i = 0; i < 4; i++)
		munit_assert_int(xtc_chan_demand_send(c, &items[i]), ==, XTC_OK);
	/* Buffer full (4) even though demand remains (6). */
	munit_assert_int(xtc_chan_demand_send(c, &items[4]), ==, XTC_E_AGAIN);
	munit_assert_size(xtc_chan_demand_len(c), ==, 4);
	munit_assert_size(xtc_chan_demand_outstanding(c), ==, 6);

	/* Close: buffered items still drain, then XTC_E_INVAL. */
	munit_assert_int(xtc_chan_demand_shutdown(c), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_send(c, &items[4]), ==, XTC_E_INVAL);
	for (i = 0; i < 4; i++)
		munit_assert_int(xtc_chan_demand_try_recv(c, &out), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_try_recv(c, &out), ==, XTC_E_INVAL);

	xtc_chan_demand_destroy(c);
	return MUNIT_OK;
}

/*
 * Demand-channel wakers.  Two fibers on one loop:
 *   - the CONSUMER parks after registering its consumer waker on an
 *     empty channel (deferred: no immediate wake), then asks for demand
 *     via its own waker so the producer can send; when the producer
 *     sends, the consumer's waker fires and it drains + finishes.
 *   - the PRODUCER parks after registering its producer waker on a
 *     channel with no demand; when the consumer asks, the producer
 *     waker fires and it sends, consuming the demand.
 * This drives the deferred branch of both set_*_waker (wake_now == 0)
 * and both wake paths (ask -> producer waker, send -> consumer waker).
 */
struct demand_pair {
	xtc_chan_demand_t *c;
	xtc_waker_t        prod_waker;
	xtc_waker_t        cons_waker;
	int                prod_runs;
	int                cons_runs;
	int                got;          /* item value the consumer received */
	int                item;
};

static int
demand_producer(xtc_task_t *self, void *u)
{
	struct demand_pair *dp = u;
	dp->prod_runs++;
	if (dp->prod_runs == 1) {
		/* No demand yet: register producer waker (deferred) and park. */
		(void)xtc_task_waker(self, &dp->prod_waker);
		munit_assert_int(
		    xtc_chan_demand_set_producer_waker(dp->c, &dp->prod_waker),
		    ==, XTC_OK);
		return XTC_TASK_PENDING;
	}
	/* Woken by the consumer's ask: demand is available, send one. */
	munit_assert_int(xtc_chan_demand_send(dp->c, &dp->item), ==, XTC_OK);
	return XTC_TASK_DONE;
}

static int
demand_consumer(xtc_task_t *self, void *u)
{
	struct demand_pair *dp = u;
	void *out = NULL;
	dp->cons_runs++;
	if (dp->cons_runs == 1) {
		/* Empty channel: register consumer waker (deferred), grant
		 * demand (wakes the parked producer), then park for the item. */
		(void)xtc_task_waker(self, &dp->cons_waker);
		munit_assert_int(
		    xtc_chan_demand_set_consumer_waker(dp->c, &dp->cons_waker),
		    ==, XTC_OK);
		munit_assert_int(xtc_chan_demand_ask(dp->c, 1), ==, XTC_OK);
		return XTC_TASK_PENDING;
	}
	/* Woken by the producer's send: drain it. */
	munit_assert_int(xtc_chan_demand_try_recv(dp->c, &out), ==, XTC_OK);
	dp->got = *(int *)out;
	return XTC_TASK_DONE;
}

static MunitResult
test_demand_wakers(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct demand_pair dp;
	xtc_chan_demand_t *c = NULL;
	(void)p; (void)d;

	/* NULL-arg guards on both setters. */
	munit_assert_int(xtc_chan_demand_create(NULL, 4, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_set_producer_waker(NULL, NULL),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_chan_demand_set_producer_waker(c, NULL),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_chan_demand_set_consumer_waker(NULL, NULL),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_chan_demand_set_consumer_waker(c, NULL),
	    ==, XTC_E_INVAL);
	xtc_chan_demand_destroy(c);

	memset(&dp, 0, sizeof dp);
	dp.item = 77;
	munit_assert_int(xtc_chan_demand_create(NULL, 4, &dp.c), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	/* Spawn producer first so it parks before the consumer asks. */
	munit_assert_int(xtc_task_spawn(loop, demand_producer, &dp, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, demand_consumer, &dp, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	munit_assert_int(dp.prod_runs, ==, 2);   /* park + resume */
	munit_assert_int(dp.cons_runs, ==, 2);   /* park + resume */
	munit_assert_int(dp.got, ==, 77);

	xtc_loop_destroy(loop);
	xtc_chan_demand_destroy(dp.c);
	return MUNIT_OK;
}

/*
 * Immediate (wake_now) branch of both setters: registering a producer
 * waker while demand already exists, or a consumer waker while items are
 * already buffered, fires the waker synchronously inside the setter.
 * We exercise that branch with an inert waker ({NULL,NULL}, which
 * xtc_waker_wake treats as a harmless no-op) -- no loop needed; the
 * point is the wake_now path in the setter, and that the return is
 * still XTC_OK.
 */
static MunitResult
test_demand_waker_wake_now(const MunitParameter p[], void *d)
{
	xtc_chan_demand_t *c = NULL;
	xtc_waker_t inert = { NULL, NULL };
	int item = 5;
	(void)p; (void)d;

	/* Producer waker registered while demand > 0 -> wake_now branch. */
	munit_assert_int(xtc_chan_demand_create(NULL, 4, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_ask(c, 2), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_set_producer_waker(c, &inert),
	    ==, XTC_OK);
	/* Consumer waker registered while an item is buffered -> wake_now. */
	munit_assert_int(xtc_chan_demand_send(c, &item), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_set_consumer_waker(c, &inert),
	    ==, XTC_OK);
	xtc_chan_demand_destroy(c);
	return MUNIT_OK;
}


/* ----- wakers (2.9): every change a waiter could wait for fires --- */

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

/* The mpsc send waker: a receive makes room, shutdown closes. */
static int
mpsc_send_waker_script(struct wk_drv *d, int step)
{
	xtc_chan_mpsc_t *c = d->chan;
	static int a = 1, b = 2;
	void *v;

	switch (step) {
	case 0:
		munit_assert_int(xtc_chan_mpsc_try_send(c, &a), ==, XTC_OK);
		munit_assert_int(xtc_chan_mpsc_try_send(c, &b), ==, XTC_OK);
		munit_assert_int(xtc_chan_mpsc_try_send(c, &a), ==,
		    XTC_E_AGAIN);
		/* The consumer has not seen a sender wait yet: fires now. */
		munit_assert_int(xtc_chan_mpsc_set_send_waker(c, &d->k->w), ==,
		    XTC_OK);
		return 1;
	case 1:
		munit_assert_int(d->k->runs, ==, 2);
		munit_assert_int(xtc_chan_mpsc_try_recv(c, &v), ==, XTC_OK);
		return 1;
	case 2:
		munit_assert_int(d->k->runs, ==, 3);   /* the receive's room */
		munit_assert_int(xtc_chan_mpsc_try_send(c, &a), ==, XTC_OK);
		/* Full, and the consumer answered: no wake until a change. */
		munit_assert_int(xtc_chan_mpsc_set_send_waker(c, &d->k->w), ==,
		    XTC_OK);
		return 1;
	case 3:
		munit_assert_int(d->k->runs, ==, 3);
		munit_assert_int(xtc_chan_mpsc_shutdown(c), ==, XTC_OK);
		return 1;
	default:
		munit_assert_int(d->k->runs, ==, 4);   /* the close */
		return 0;
	}
}

static MunitResult
test_mpsc_send_waker(const MunitParameter p[], void *d)
{
	xtc_chan_mpsc_t *c;
	xtc_waker_t inert = { NULL, NULL };
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpsc_create(NULL, 2, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_set_send_waker(NULL, &inert), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_chan_mpsc_set_send_waker(c, NULL), ==,
	    XTC_E_INVAL);
	wk_run(mpsc_send_waker_script, c);
	xtc_chan_mpsc_destroy(c);
	return MUNIT_OK;
}

/* The demand producer waker also fires when a receive makes room in a
 * full buffer that still has demand, and on shutdown. */
static int
demand_room_script(struct wk_drv *d, int step)
{
	xtc_chan_demand_t *c = d->chan;
	static int a = 1;
	void *v;

	switch (step) {
	case 0:
		munit_assert_int(xtc_chan_demand_ask(c, 3), ==, XTC_OK);
		munit_assert_int(xtc_chan_demand_send(c, &a), ==, XTC_OK);
		munit_assert_int(xtc_chan_demand_send(c, &a), ==, XTC_OK);
		munit_assert_int(xtc_chan_demand_send(c, &a), ==, XTC_E_AGAIN);
		/* Demand left, buffer full: nothing to do yet. */
		munit_assert_int(xtc_chan_demand_set_producer_waker(c,
		    &d->k->w), ==, XTC_OK);
		return 1;
	case 1:
		munit_assert_int(d->k->runs, ==, 1);
		munit_assert_int(xtc_chan_demand_try_recv(c, &v), ==, XTC_OK);
		return 1;
	case 2:
		munit_assert_int(d->k->runs, ==, 2);   /* room, demand left */
		munit_assert_int(xtc_chan_demand_shutdown(c), ==, XTC_OK);
		return 1;
	default:
		munit_assert_int(d->k->runs, ==, 3);   /* the close */
		return 0;
	}
}

static MunitResult
test_demand_room_waker(const MunitParameter p[], void *d)
{
	xtc_chan_demand_t *c;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_demand_create(NULL, 2, &c), ==, XTC_OK);
	wk_run(demand_room_script, c);
	xtc_chan_demand_destroy(c);
	return MUNIT_OK;
}

/* ----- mpsc under involuntary preemption -------------------------- */

/* A producer fiber preempted (Phase 2, signal-context) between the
 * ring's head CAS and its slot store, on the SAME loop as a consumer
 * that drains without yielding (here: inside a critical section, like
 * the batch driver's unsafe-bracketed drain), used to hang the loop:
 * try_recv spun forever on the reserved-but-unwritten slot and the
 * preempted producer could never run again.  The producer window is now
 * unpreemptible and try_recv reports AGAIN on an unwritten slot.  A
 * watchdog thread turns a hang into an abort (a test failure). */
#ifndef __has_feature
#define __has_feature(x) 0
#endif

struct pr_ctx {
	xtc_chan_mpsc_t *c;
	uint64_t sent, recvd;
	int stop, done, bad;
};

XTC_PREEMPTIBLE static void
pr_producer(void *arg)
{
	struct pr_ctx *x = arg;
	int64_t t0 = xtc_clock_mono(), now = t0;
	uint64_t seq = 0;
	unsigned k = 0;
	munit_assert_int(xtc_preempt_arm(20000), ==, XTC_OK);
	while (now - t0 < 1500LL * 1000 * 1000) {
		/* Count the message as sent BEFORE it is visible: the consumer
		 * (same loop, but the send can be preempted after its slot
		 * store) may receive it before try_send returns, and its exit
		 * test compares recvd with sent. */
		xtc_atomic_store_u64(&x->sent, seq + 1, xtc_mo_seq_cst);
		if (xtc_chan_mpsc_try_send(x->c, (void *)(uintptr_t)(seq + 1))
		    == XTC_OK)
			seq++;
		else
			xtc_atomic_store_u64(&x->sent, seq, xtc_mo_seq_cst);
		if ((++k & 63) == 0) {
			xtc_yield();
			now = xtc_clock_mono();
		}
	}
	(void)xtc_preempt_disarm();
	xtc_atomic_store_i32(&x->stop, 1, xtc_mo_seq_cst);
}

XTC_PREEMPTIBLE static void
pr_consumer(void *arg)
{
	struct pr_ctx *x = arg;
	uint64_t want = 1;
	void *v;
	for (;;) {
		xtc_proc_critical_enter();
		while (xtc_chan_mpsc_try_recv(x->c, &v) == XTC_OK) {
			if ((uintptr_t)v != want)
				xtc_atomic_store_i32(&x->bad, 1,
				    xtc_mo_seq_cst); /* FIFO broken */
			want++;
			xtc_atomic_store_u64(&x->recvd, want - 1,
			    xtc_mo_seq_cst);
		}
		xtc_proc_critical_leave();
		if (xtc_atomic_load_i32(&x->stop, xtc_mo_seq_cst) &&
		    xtc_atomic_load_u64(&x->recvd, xtc_mo_seq_cst) ==
		        xtc_atomic_load_u64(&x->sent, xtc_mo_seq_cst))
			break;
		xtc_yield();
	}
}

static void *
pr_watchdog(void *arg)
{
	struct pr_ctx *x = arg;
	uint64_t last = 0, cur;
	int stall = 0;
	while (!xtc_atomic_load_i32(&x->done, xtc_mo_seq_cst)) {
		usleep(100000);
		cur = xtc_atomic_load_u64(&x->recvd, xtc_mo_seq_cst);
		if (cur == last && ++stall >= 30) {
			fprintf(stderr,
			    "mpsc_involuntary_preempt: HANG, no "
			    "message received for 3 s (sent=%llu recvd=%llu)\n",
			    (unsigned long long)xtc_atomic_load_u64(&x->sent,
			        xtc_mo_seq_cst),
			    (unsigned long long)cur);
			abort();
		}
		if (cur != last)
			stall = 0;
		last = cur;
	}
	return NULL;
}

static MunitResult
test_mpsc_involuntary_preempt(const MunitParameter p[], void *d)
{
	extern int __xtc_coro_preempt_effective(void);
	static struct pr_ctx x;
	xtc_exec_t *e = NULL;
	pthread_t w;
	(void)p; (void)d;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	/* Signal-context preemption nests inside the sanitizer fiber-switch
	 * annotations (see test/m14/test_preempt_p2.c). */
	return MUNIT_SKIP;
#endif
	if (!xtc_preempt_supported() || !__xtc_coro_preempt_effective())
		return MUNIT_SKIP;
	/* valgrind cannot follow the signal-context redirect onto a fiber
	 * stack (it reports the trampoline's own pushes as invalid writes);
	 * like a sanitizer, not a supported combination. */
	if (getenv("XTC_UNDER_VALGRIND") != NULL)
		return MUNIT_SKIP;
	/* The 1.55/1.56 "busy same-loop pair": this stalled or tripped the
	 * stack protector because the x86-64 trampoline clobbered RFLAGS
	 * (fixed in 1.59, a98816b6; docs/KNOWN_ISSUES.md).  Natural CPU-time
	 * ticks rarely land between a flag set and its jump, so this is a
	 * smoke test (bounded: 1.5 s, and the watchdog aborts on a 3 s
	 * stall); test_preempt_p2 /red_zone_flags is the sensitive guard. */
	memset(&x, 0, sizeof x);
	munit_assert_int(xtc_chan_mpsc_create(NULL, 64, &x.c), ==, XTC_OK);
	munit_assert_int(xtc_runtime_set_preempt_involuntary(1), ==, XTC_OK);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &e), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), pr_consumer, &x,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), pr_producer, &x,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(pthread_create(&w, NULL, pr_watchdog, &x), ==, 0);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	xtc_atomic_store_i32(&x.done, 1, xtc_mo_seq_cst);
	(void)pthread_join(w, NULL);
	(void)xtc_runtime_set_preempt_involuntary(0);
	munit_assert_int(xtc_atomic_load_i32(&x.bad, xtc_mo_seq_cst), ==, 0);
	munit_assert_uint64(xtc_atomic_load_u64(&x.recvd, xtc_mo_seq_cst), ==,
	    xtc_atomic_load_u64(&x.sent, xtc_mo_seq_cst));
	munit_assert_uint64(xtc_atomic_load_u64(&x.sent, xtc_mo_seq_cst), >, 0);
	munit_logf(MUNIT_LOG_INFO, "sent=recvd=%llu",
	    (unsigned long long)xtc_atomic_load_u64(&x.sent, xtc_mo_seq_cst));
	xtc_exec_destroy(e);
	xtc_chan_mpsc_destroy(x.c);
	return MUNIT_OK;
}


/* ----- parking calls (2.9) ---------------------------------------- */

/*
 * A pair of procs moves N items through an mpsc channel of capacity 2
 * with the parking calls: the sender parks on a full channel, the
 * receiver on an empty one, and every item arrives once, in order.  Run
 * on one loop and with the two procs on two loops (each wake crosses
 * threads).  The sender closes the channel, so the receiver's last call
 * returns XTC_E_CLOSED.
 */
#define PK_N 20000

struct pk_ctx {
	xtc_chan_mpsc_t *c;
	int sent, got, bad, closed_rc;
};

static void
pk_mpsc_sender(void *arg)
{
	struct pk_ctx *x = arg;
	int i;
	for (i = 1; i <= PK_N; i++) {
		if (xtc_chan_mpsc_send(x->c, (void *)(intptr_t)i,
		    XTC_FOREVER) != XTC_OK) {
			x->bad = 1;
			break;
		}
		x->sent++;
	}
	(void)xtc_chan_mpsc_shutdown(x->c);
}

static void
pk_mpsc_receiver(void *arg)
{
	struct pk_ctx *x = arg;
	void *v;
	int rc;
	while ((rc = xtc_chan_mpsc_recv(x->c, XTC_FOREVER, &v)) == XTC_OK) {
		if ((intptr_t)v != x->got + 1)
			x->bad = 1;
		x->got++;
	}
	x->closed_rc = rc;
}

static void
pk_mpsc_run(unsigned n_loops)
{
	xtc_exec_t *e = NULL;
	struct pk_ctx x;

	memset(&x, 0, sizeof x);
	munit_assert_int(xtc_chan_mpsc_create(NULL, 2, &x.c), ==, XTC_OK);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = n_loops }, &e), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), pk_mpsc_receiver,
	    &x, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, n_loops - 1),
	    pk_mpsc_sender, &x, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	munit_assert_int(x.bad, ==, 0);
	munit_assert_int(x.sent, ==, PK_N);
	munit_assert_int(x.got, ==, PK_N);
	munit_assert_int(x.closed_rc, ==, XTC_E_CLOSED);
	xtc_exec_destroy(e);
	xtc_chan_mpsc_destroy(x.c);
}

static MunitResult
test_mpsc_park(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	pk_mpsc_run(1);
	pk_mpsc_run(2);
	return MUNIT_OK;
}

/* The outcomes: NOWAIT on full/empty is AGAIN, a bounded wait that runs
 * out is TIMEDOUT, a closed channel is CLOSED (a receive once drained),
 * and off a fiber the wait blocks the thread until a send. */
struct pk_thr {
	xtc_chan_mpsc_t *c;
	void *got;
	int rc;
};

static void *
pk_thr_recv(void *arg)
{
	struct pk_thr *t = arg;
	t->rc = xtc_chan_mpsc_recv(t->c, XTC_FOREVER, &t->got);
	return NULL;
}

static MunitResult
test_mpsc_park_outcomes(const MunitParameter p[], void *d)
{
	xtc_chan_mpsc_t *c;
	struct pk_thr t;
	pthread_t th;
	int a = 1, b = 2;
	void *v = NULL;
	int64_t t0;
	(void)p; (void)d;

	munit_assert_int(xtc_chan_mpsc_create(NULL, 1, &c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_recv(NULL, XTC_NOWAIT, &v), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_chan_mpsc_send(c, NULL, XTC_NOWAIT), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_chan_mpsc_recv(c, XTC_NOWAIT, &v), ==,
	    XTC_E_AGAIN);
	t0 = xtc_clock_mono();
	munit_assert_int(xtc_chan_mpsc_recv(c, 2000000, &v), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int64(xtc_clock_mono() - t0, >=, 2000000);
	munit_assert_int(xtc_chan_mpsc_send(c, &a, XTC_NOWAIT), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_send(c, &b, XTC_NOWAIT), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_chan_mpsc_send(c, &b, 2000000), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_chan_mpsc_recv(c, XTC_FOREVER, &v), ==, XTC_OK);
	munit_assert_ptr(v, ==, &a);

	/* A thread parked in recv is woken by a send from another. */
	memset(&t, 0, sizeof t);
	t.c = c;
	munit_assert_int(pthread_create(&th, NULL, pk_thr_recv, &t), ==, 0);
	xtc_thrd_sleep_ns(10000000);
	munit_assert_int(xtc_chan_mpsc_send(c, &b, XTC_FOREVER), ==, XTC_OK);
	(void)pthread_join(th, NULL);
	munit_assert_int(t.rc, ==, XTC_OK);
	munit_assert_ptr(t.got, ==, &b);

	/* ... and by a close; a buffered item drains first. */
	munit_assert_int(xtc_chan_mpsc_send(c, &a, XTC_NOWAIT), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_shutdown(c), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_send(c, &b, XTC_FOREVER), ==,
	    XTC_E_CLOSED);
	munit_assert_int(xtc_chan_mpsc_recv(c, XTC_FOREVER, &v), ==, XTC_OK);
	munit_assert_int(xtc_chan_mpsc_recv(c, XTC_FOREVER, &v), ==,
	    XTC_E_CLOSED);
	xtc_chan_mpsc_destroy(c);

	munit_assert_int(xtc_chan_mpsc_create(NULL, 1, &c), ==, XTC_OK);
	memset(&t, 0, sizeof t);
	t.c = c;
	munit_assert_int(pthread_create(&th, NULL, pk_thr_recv, &t), ==, 0);
	xtc_thrd_sleep_ns(10000000);
	munit_assert_int(xtc_chan_mpsc_shutdown(c), ==, XTC_OK);
	(void)pthread_join(th, NULL);
	munit_assert_int(t.rc, ==, XTC_E_CLOSED);
	xtc_chan_mpsc_destroy(c);
	return MUNIT_OK;
}

/* The oneshot and demand parking forms: a fiber waits for the one
 * message; a producer waits for credit, then for room; a consumer waits
 * for an item and then the close. */
struct pk_od {
	xtc_chan_oneshot_t *os;
	xtc_chan_demand_t *dm;
	int got_os, dm_sent, dm_got, dm_rc, send_rc;
};

static void
pk_os_waiter(void *arg)
{
	struct pk_od *x = arg;
	void *v = NULL;
	if (xtc_chan_oneshot_recv(x->os, XTC_FOREVER, &v) == XTC_OK)
		x->got_os = *(int *)v;
}

static void
pk_os_sender(void *arg)
{
	static int val = 41;
	struct pk_od *x = arg;
	(void)xtc_proc_sleep(1000000);
	(void)xtc_chan_oneshot_send(x->os, &val);
}

static void
pk_dm_producer(void *arg)
{
	static int item[8];
	struct pk_od *x = arg;
	int i;
	for (i = 0; i < 8; i++) {
		x->send_rc = xtc_chan_demand_send_timeout(x->dm, &item[i],
		    XTC_FOREVER);
		if (x->send_rc != XTC_OK)
			return;
		x->dm_sent++;
	}
	(void)xtc_chan_demand_shutdown(x->dm);
}

static void
pk_dm_consumer(void *arg)
{
	struct pk_od *x = arg;
	void *v;
	int i;
	/* Credit two at a time, after a pause, so the producer waits for
	 * credit; the buffer of two makes it wait for room as well. */
	for (i = 0; i < 4; i++) {
		(void)xtc_proc_sleep(500000);
		(void)xtc_chan_demand_ask(x->dm, 2);
	}
	while ((x->dm_rc = xtc_chan_demand_recv(x->dm, XTC_FOREVER, &v)) ==
	    XTC_OK)
		x->dm_got++;
}

static MunitResult
test_oneshot_demand_park(const MunitParameter p[], void *d)
{
	xtc_exec_t *e = NULL;
	struct pk_od x;
	void *v;
	(void)p; (void)d;

	memset(&x, 0, sizeof x);
	munit_assert_int(xtc_chan_oneshot_create(NULL, &x.os), ==, XTC_OK);
	munit_assert_int(xtc_chan_demand_create(NULL, 8, &x.dm), ==, XTC_OK);
	munit_assert_int(xtc_chan_oneshot_recv(x.os, XTC_NOWAIT, &v), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_chan_oneshot_recv(x.os, 1000000, &v), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_chan_demand_send_timeout(x.dm, &x, XTC_NOWAIT),
	    ==, XTC_E_AGAIN);
	munit_assert_int(xtc_chan_demand_send_timeout(x.dm, &x, 1000000), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_chan_demand_recv(x.dm, 1000000, &v), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), pk_os_waiter, &x,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1), pk_os_sender, &x,
	    NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 0), pk_dm_producer,
	    &x, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(e, 1), pk_dm_consumer,
	    &x, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	munit_assert_int(x.got_os, ==, 41);
	munit_assert_int(x.send_rc, ==, XTC_OK);
	munit_assert_int(x.dm_sent, ==, 8);
	munit_assert_int(x.dm_got, ==, 8);
	munit_assert_int(x.dm_rc, ==, XTC_E_CLOSED);
	munit_assert_int(xtc_chan_demand_send_timeout(x.dm, &x, XTC_FOREVER),
	    ==, XTC_E_CLOSED);
	xtc_exec_destroy(e);
	xtc_chan_demand_destroy(x.dm);
	xtc_chan_oneshot_destroy(x.os);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/oneshot_basic",       test_oneshot_basic,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_basic",          test_mpsc_basic,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_set_waker",      test_mpsc_set_waker,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_concurrent",     test_mpsc_concurrent,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_involuntary_preempt", test_mpsc_involuntary_preempt, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/watch_latest_wins",   test_watch_latest_wins,NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/res_caps",            test_res_caps,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/demand_backpressure", test_demand_backpressure, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/demand_wakers",       test_demand_wakers,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/demand_waker_wake_now", test_demand_waker_wake_now, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_send_waker",     test_mpsc_send_waker,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/demand_room_waker",   test_demand_room_waker, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_park",           test_mpsc_park,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mpsc_park_outcomes",  test_mpsc_park_outcomes, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/oneshot_demand_park", test_oneshot_demand_park, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m7/chan", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
