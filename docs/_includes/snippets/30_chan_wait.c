/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * docs/_includes/snippets/30_chan_wait.c -- waiting on a channel, both
 * ways.  Two feeders put jobs on an mpmc queue, two workers square them
 * and queue the results on an mpsc channel, and a collector sums them.
 * The collector forwards each sum through a demand channel whose
 * consumer grants credit one result at a time, broadcasts a progress
 * tick to a monitor, and reports the total through a oneshot.
 *
 * The coroutines wait in the parking calls (2.9): the call parks the
 * coroutine and returns when the channel can take or give.  One feeder
 * and one worker are plain tasks, which cannot park inside a call: they
 * register a waker on the channel and return XTC_TASK_PENDING, and the
 * channel runs them again on the change they wait for.
 */

/* !region full */
#include <stdint.h>
#include <stdio.h>

#include "xtc.h"
#include "xtc_async.h"
#include "xtc_chan.h"
#include "xtc_loop.h"

#define JOBS 12      /* the task feeder sends the odd ones, the other the even */

static xtc_chan_mpmc_t      *jobs;     /* feeder -> workers */
static xtc_chan_mpsc_t      *results;  /* workers -> collector */
static xtc_chan_demand_t    *out;      /* collector -> printer, by credit */
static xtc_chan_broadcast_t *ticks;    /* collector -> monitor */
static xtc_chan_oneshot_t   *total;    /* collector -> reporter */
static xtc_chan_broadcast_recv_t *mon_sub;
static int feeders = 2;
static int failed;

#define IPTR(i) ((void *)(intptr_t)(i))
#define IVAL(p) ((int)(intptr_t)(p))

static void
check(int rc, const char *what)
{
	if (rc != XTC_OK) {
		printf("%s: %s\n", what, xtc_strerror(rc));
		failed = 1;
	}
}

/* The last feeder to finish closes the jobs queue. */
static void
feeder_done(void)
{
	if (--feeders == 0)
		check(xtc_chan_mpmc_shutdown(jobs), "close the jobs");
}

/* A feeder, a task.  A queue of two is full most of the time: it waits
 * for room with a send waker. */
static int
feeder(xtc_task_t *self, void *u)
{
	static int next = 1, armed;
	static xtc_waker_t w;

	(void)u;
	if (!armed) {
		check(xtc_task_waker(self, &w), "feeder waker");
		check(xtc_chan_mpmc_set_send_waker(jobs, &w), "send waker");
		armed = 1;
	}
	while (next <= JOBS) {
		if (xtc_chan_mpmc_try_send(jobs, IPTR(next)) == XTC_E_AGAIN)
			return XTC_TASK_PENDING;   /* the next receive wakes us */
		next += 2;
	}
	feeder_done();
	return XTC_TASK_DONE;
}

/* The same feeder as a coroutine: it waits for room in the send. */
static intptr_t
co_feeder(void *u)
{
	int next;

	(void)u;
	for (next = 2; next <= JOBS; next += 2)
		check(xtc_chan_mpmc_send(jobs, IPTR(next), XTC_FOREVER),
		    "send a job");
	feeder_done();
	return 0;
}

/* A worker, a coroutine: it waits for a job, and for room for its
 * result, in the parking calls. */
static intptr_t
worker(void *u)
{
	void *v;
	int rc;

	(void)u;
	while ((rc = xtc_chan_mpmc_recv(jobs, XTC_FOREVER, &v)) == XTC_OK)
		check(xtc_chan_mpsc_send(results, IPTR(IVAL(v) * IVAL(v)),
		    XTC_FOREVER), "send a result");
	if (rc != XTC_E_CLOSED)
		check(rc, "take a job");
	return 0;
}

/* The same worker as a task.  It holds a result it could not queue yet,
 * and one waker serves both of its waits: a job arriving, and room for
 * the result. */
static int
task_worker(xtc_task_t *self, void *u)
{
	static void *held;
	static int armed;
	static xtc_waker_t w;
	void *v;
	int rc;

	(void)u;
	if (!armed) {
		check(xtc_task_waker(self, &w), "worker waker");
		check(xtc_chan_mpmc_set_recv_waker(jobs, &w), "recv waker");
		check(xtc_chan_mpsc_set_send_waker(results, &w), "room waker");
		armed = 1;
	}
	for (;;) {
		if (held == NULL) {
			rc = xtc_chan_mpmc_try_recv(jobs, &v);
			if (rc == XTC_E_AGAIN)
				return XTC_TASK_PENDING;
			if (rc != XTC_OK)
				return XTC_TASK_DONE;   /* closed and drained */
			held = IPTR(IVAL(v) * IVAL(v));
		}
		if (xtc_chan_mpsc_try_send(results, held) == XTC_E_AGAIN)
			return XTC_TASK_PENDING;
		held = NULL;
	}
}

/* The collector: the one reader of the results.  The last worker to
 * finish is the one that closes them, so it counts the jobs instead. */
static intptr_t
collector(void *u)
{
	long sum = 0;
	void *v;
	int n;

	(void)u;
	for (n = 0; n < JOBS; n++) {
		check(xtc_chan_mpsc_recv(results, XTC_FOREVER, &v), "a result");
		sum += IVAL(v);
		/* Waits until the printer grants credit for one more. */
		check(xtc_chan_demand_send_timeout(out, v, XTC_FOREVER),
		    "forward");
		check(xtc_chan_broadcast_send(ticks, IPTR(n + 1)), "tick");
	}
	check(xtc_chan_demand_shutdown(out), "close the output");
	check(xtc_chan_oneshot_send(total, IPTR(sum)), "the total");
	return 0;
}

/* The printer grants credit one result at a time. */
static intptr_t
printer(void *u)
{
	void *v;
	int rc, n = 0;

	(void)u;
	check(xtc_chan_demand_ask(out, 1), "credit");
	while ((rc = xtc_chan_demand_recv(out, XTC_FOREVER, &v)) == XTC_OK) {
		n++;
		(void)xtc_chan_demand_ask(out, 1);  /* INVAL once closed */
	}
	if (rc != XTC_E_CLOSED)
		check(rc, "take a result");
	printf("printer: %d results\n", n);
	return 0;
}

/* The monitor waits for progress ticks, a second at most for each. */
static intptr_t
monitor(void *u)
{
	void *v;
	int lagged, last = 0;

	(void)u;
	while (last < JOBS &&
	    xtc_chan_broadcast_recv_timeout(mon_sub, 1000000000LL, &v,
	    &lagged) == XTC_OK)
		last = IVAL(v);
	printf("monitor: saw tick %d\n", last);
	return 0;
}

static intptr_t
reporter(void *u)
{
	void *v;

	(void)u;
	if (xtc_chan_oneshot_recv(total, XTC_FOREVER, &v) == XTC_OK)
		printf("total: %d\n", IVAL(v));
	return 0;
}

int
main(void)
{
	xtc_loop_t *loop;

	if (xtc_loop_create(&loop) != XTC_OK ||
	    xtc_chan_mpmc_create(NULL, 2, &jobs) != XTC_OK ||
	    xtc_chan_mpsc_create(NULL, 2, &results) != XTC_OK ||
	    xtc_chan_demand_create(NULL, 4, &out) != XTC_OK ||
	    xtc_chan_broadcast_create(NULL, JOBS, &ticks) != XTC_OK ||
	    xtc_chan_broadcast_subscribe(ticks, &mon_sub) != XTC_OK ||
	    xtc_chan_oneshot_create(NULL, &total) != XTC_OK)
		return 1;
	(void)xtc_task_spawn(loop, feeder, NULL, NULL);
	(void)xtc_coro_spawn(loop, co_feeder, NULL, NULL);
	(void)xtc_coro_spawn(loop, worker, NULL, NULL);
	(void)xtc_task_spawn(loop, task_worker, NULL, NULL);
	(void)xtc_coro_spawn(loop, collector, NULL, NULL);
	(void)xtc_coro_spawn(loop, printer, NULL, NULL);
	(void)xtc_coro_spawn(loop, monitor, NULL, NULL);
	(void)xtc_coro_spawn(loop, reporter, NULL, NULL);
	if (xtc_loop_run(loop) != XTC_OK)
		return 1;
	xtc_chan_broadcast_unsubscribe(mon_sub);
	xtc_chan_oneshot_destroy(total);
	xtc_chan_broadcast_destroy(ticks);
	xtc_chan_demand_destroy(out);
	xtc_chan_mpsc_destroy(results);
	xtc_chan_mpmc_destroy(jobs);
	xtc_loop_destroy(loop);
	return failed;
}
/* !endregion full */
