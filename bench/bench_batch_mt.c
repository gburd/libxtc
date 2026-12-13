/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * bench/bench_batch_mt.c
 *	The cost of an xtc_batch charge change to its caller: the owner-loop
 *	xtc_batch_recharge, and xtc_batch_post_recharge and an 8-change
 *	xtc_batch_post_change from a plain thread, both while an op runs (the
 *	no-wake path) and on an idle group (every change wakes the driver).
 *	Needs --enable-sched-policy (xtc_batch is XTC_E_NOSYS without it).
 *	Not a scripts/perf-gate.sh cell: the gate builds without
 *	sched-policy (see bench/PERF_GATE.md).
 *
 *	usage: bench_batch_mt [ITERS]   (default 1000000)
 *	prints: owner_ns=A mt_busy_ns=B mt8_busy_ns=C mt_idle_ns=D
 *	        (ns per call; mt8 per change)
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "xtc.h"
#include "xtc_atomic.h"
#include "xtc_batch.h"
#include "xtc_exec.h"
#include "xtc_future.h"
#include "xtc_proc.h"

#define NMEM 8

static xtc_batch_t *g;
static uint64_t h[NMEM];
static xtc_promise_t *prom;
static long iters = 1000000;
static int phase, inflight, idle_done;
static double r_owner, r_busy, r_busy8, r_idle;

/* The first op is a FUTURE that stays outstanding until the owner phase
 * ends, so the busy phases run with an op in flight.  Every later op is
 * SYNC and its members come back BLOCKED, so the driver idles at its
 * boundary for the idle phase. */
static int
bsubmit(const xtc_batch_item_t *it, size_t n, void *u, xtc_batch_exec_t *e)
{
	xtc_future_t *f;
	(void)it;
	(void)n;
	(void)u;
	if (xtc_atomic_load_i32(&inflight, xtc_mo_acquire) != 0) {
		e->kind = XTC_BATCH_EXEC_SYNC;
		return XTC_OK;
	}
	if (xtc_future_create(&prom, &f) != XTC_OK)
		abort();
	e->kind = XTC_BATCH_EXEC_FUTURE;
	e->future = f;
	xtc_atomic_store_i32(&inflight, 1, xtc_mo_release);
	return XTC_OK;
}

static int
bcollect(const xtc_batch_item_t *it, xtc_batch_result_t *r, size_t n, int st,
    void *u)
{
	size_t i;
	(void)it;
	(void)st;
	(void)u;
	for (i = 0; i < n; ++i)
		r[i].state = xtc_atomic_load_i32(&idle_done, xtc_mo_acquire) ?
		    XTC_BATCH_DONE :
		    XTC_BATCH_BLOCKED;
	return XTC_OK;
}

static void
bcomplete(uint64_t hh, void *rq, int o, void *u)
{
	(void)hh;
	(void)rq;
	(void)o;
	(void)u;
}

static void
brefused(uint64_t hh, void *rq, uint64_t a, uint64_t k, void *u)
{
	(void)hh;
	(void)rq;
	(void)a;
	(void)k;
	(void)u;
	abort(); /* every growth fits */
}

/* ns per call of `vec` changes (1: post_recharge), retrying on AGAIN with a
 * short sleep, as xtc_batch(3) BACKING OFF says. */
static double
run_mt(int vec)
{
	xtc_batch_change_t v[NMEM];
	int64_t t0, busy = 0;
	long i;
	int j, rc;
	for (i = 0; i < iters; ++i) {
		for (j = 0; j < vec; ++j)
			v[j] = (xtc_batch_change_t) { XTC_BATCH_CHANGE_RECHARGE,
				h[j], 1 + ((uint64_t)i & 1) };
		t0 = xtc_clock_mono();
		while ((rc = vec == 1 ?
		               xtc_batch_post_recharge(g, h[0], v[0].charge) :
		               xtc_batch_post_change(g, v, (size_t)vec)) ==
		    XTC_E_AGAIN)
			(void)xtc_thrd_sleep_ns(20000);
		busy += xtc_clock_mono() - t0;
		if (rc != XTC_OK)
			abort();
	}
	return (double)busy / (double)iters;
}

/* The plain thread: the busy phases, then (once the owner has ended the
 * FUTURE op and the members are BLOCKED) the idle phase. */
static void *
thread_fn(void *arg)
{
	int i;
	(void)arg;
	while (xtc_atomic_load_i32(&inflight, xtc_mo_acquire) == 0)
		(void)xtc_thrd_sleep_ns(1000000);
	r_busy = run_mt(1);
	r_busy8 = run_mt(NMEM) / NMEM;
	xtc_atomic_store_i32(&phase, 1, xtc_mo_release);
	while (xtc_atomic_load_i32(&phase, xtc_mo_acquire) != 2)
		(void)xtc_thrd_sleep_ns(1000000);
	(void)xtc_thrd_sleep_ns(50000000); /* the members are BLOCKED */
	r_idle = run_mt(1);
	xtc_atomic_store_i32(&idle_done, 1, xtc_mo_release);
	for (i = 0; i < NMEM; ++i)
		(void)xtc_batch_post_resume(g, h[i]);
	return NULL;
}

/* Owner loop: the owner-form recharge while the op is in flight, then
 * end the op and close the group once the thread is done. */
static void
owner(void *arg)
{
	int64_t t0;
	long i;
	(void)arg;
	while (xtc_atomic_load_i32(&phase, xtc_mo_acquire) != 1)
		(void)xtc_proc_sleep(1000000);
	t0 = xtc_clock_mono();
	for (i = 0; i < iters; ++i)
		if (xtc_batch_recharge(g, h[0], 1 + ((uint64_t)i & 1)) !=
		    XTC_OK)
			abort();
	r_owner = (double)(xtc_clock_mono() - t0) / (double)iters;
	(void)xtc_promise_set(prom, 0, XTC_OK);
	xtc_atomic_store_i32(&phase, 2, xtc_mo_release);
	while (!xtc_atomic_load_i32(&idle_done, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000000);
	(void)xtc_batch_shutdown(g, XTC_BATCH_DRAIN);
}

int
main(int argc, char **argv)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = NMEM,
		.max_active = NMEM,
		.resource_capacity = 2 * NMEM,
		.mt_queue_cap = 1024,
		.submit = bsubmit,
		.collect = bcollect,
		.complete = bcomplete,
		.charge_refused = brefused };
	xtc_exec_t *e;
	pthread_t t;
	int i;
	if (argc > 1)
		iters = atol(argv[1]);
	if (iters < 1)
		return 2;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 1 },
	        &e) != XTC_OK)
		return 1;
	if (xtc_batch_create_async(xtc_exec_loop(e, 0), &o, &g) != XTC_OK) {
		fprintf(stderr,
		    "bench_batch_mt: needs --enable-sched-policy\n");
		return 1;
	}
	for (i = 0; i < NMEM; ++i)
		if (xtc_batch_submit(g, NULL, 1, &h[i]) != XTC_OK)
			return 1;
	if (pthread_create(&t, NULL, thread_fn, NULL) != 0 ||
	    xtc_proc_spawn(xtc_exec_loop(e, 0), owner, NULL, NULL, NULL) !=
	        XTC_OK)
		return 1;
	if (xtc_exec_run(e) != XTC_OK)
		return 1;
	(void)pthread_join(t, NULL);
	printf("owner_ns=%.1f mt_busy_ns=%.1f mt8_busy_ns=%.1f "
	       "mt_idle_ns=%.1f\n",
	    r_owner, r_busy, r_busy8, r_idle);
	(void)xtc_batch_destroy(g);
	xtc_exec_destroy(e);
	return 0;
}
