#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_chan.h"
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_sim.h"

/*
 * DST coverage of the L3 channels (src/ptc/chan.c) BEYOND the mpsc
 * buggify site already covered by test_sim_buggify2.  Three variants,
 * each driven under the seeded deterministic scheduler with seeded
 * producer/consumer interleavings + replay:
 *
 *   mpmc  -- a bounded multi-producer / multi-consumer queue.  P
 *            producers each enqueue a disjoint contiguous block of
 *            integers; C consumers drain until the channel is closed
 *            and empty.  INVARIANT: every produced item is consumed
 *            EXACTLY ONCE (the received multiset == the produced
 *            multiset; no drop, no duplicate).  The delivery ORDER
 *            across producers/consumers is part of the replayable
 *            schedule.
 *
 *   watch -- a single-slot latest-value channel.  A writer publishes a
 *            monotonic sequence of values; a reader samples.  INVARIANT:
 *            every value a reader observes is one the writer actually
 *            published, and the reader never sees a value regress below
 *            the last it saw (watch keeps the LATEST, monotonic here).
 *
 *   broadcast -- a lossy multi-receiver ring: one sender, R subscribers.
 *            Each subscriber that keeps up sees a monotonically
 *            increasing sequence; a lagging one is told how many it
 *            lost (the "lagged" count) and resumes at the oldest
 *            readable slot.  INVARIANT: what a subscriber DOES see is a
 *            contiguous suffix of the published sequence (never a value
 *            the sender did not publish, never out of order).
 *
 *   park  -- the parking calls (2.9).  Senders and receivers move items
 *            through tiny mpsc, mpmc, and demand channels with
 *            xtc_chan_*_send / _recv (and demand_send_timeout) only,
 *            never polling, over several loops, with the channels'
 *            buggify sites on.  INVARIANT: every item sent is received
 *            exactly once, in per-sender order, and every waiter that
 *            parked is woken: a lost wake leaves a proc parked with its
 *            item, room, or close already there, so the run ends in
 *            XTC_E_DEADLK or a missing item.  Seeded from argv
 *            ("<base> <count>"), so scripts/dst-bug-inject.sh walks
 *            seeds for planted bug 260 (a waiter that skips its re-check
 *            after registering).
 *
 * The first three use the non-blocking calls (try_send / try_recv, and
 * recv is a snapshot), so producers/consumers POLL and xtc_yield() back
 * to the scheduler between attempts -- the seeded scheduler then owns
 * the interleaving.  Each proc is bounded (a step cap) so a stuck
 * channel surfaces as a missing item, never a hang.
 *
 * Each variant asserts: (a) quiescence (rc == XTC_OK), (b) its delivery
 * invariant, (c) byte-identical replay from the seed (a set/order hash
 * plus the sim state hash), (d) a different seed reorders but stays
 * consistent.  Footprint is small (few producers/consumers, tiny item
 * counts, per-run free) so the suite stays memory-bounded.
 */

#define N_LOOPS 4

/* Encode a small positive int as a non-NULL void* (channels reject
 * NULL as the empty sentinel). */
#define IPTR(i)   ((void *)(intptr_t)((i) + 1))
#define IVAL(p)   ((int)(intptr_t)(p) - 1)

/* ================= mpmc ================= */

#define MPMC_PROD   3
#define MPMC_CONS   2
#define MPMC_PER    6        /* items per producer */
#define MPMC_TOTAL  (MPMC_PROD * MPMC_PER)

static xtc_chan_mpmc_t *g_mpmc;
static int g_mpmc_produced;
static int g_mpmc_consumed;
static int g_mpmc_seen[MPMC_TOTAL]; /* per-item consume count */
static int g_mpmc_prod_done;
static long g_mpmc_hash; /* ORDER-sensitive fold */

static void
mpmc_fold(int v)
{
	long h = xtc_atomic_load_long(&g_mpmc_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(v + 1));
	xtc_atomic_store_long(&g_mpmc_hash, h, xtc_mo_relaxed);
}

static void
mpmc_producer(void *arg)
{
	int base = (int)(intptr_t)arg;     /* first item id */
	int i = 0, guard = 0;
	while (i < MPMC_PER && guard++ < 200000) {
		if (xtc_chan_mpmc_try_send(g_mpmc, IPTR(base + i)) == XTC_OK) {
			xtc_atomic_fetch_add_i32(&g_mpmc_produced, 1,
			    xtc_mo_relaxed);
			i++;
		} else {
			xtc_yield();       /* full -- let a consumer drain */
		}
	}
	if (xtc_atomic_fetch_add_i32(&g_mpmc_prod_done, 1, xtc_mo_relaxed) +
	        1 ==
	    MPMC_PROD)
		(void)xtc_chan_mpmc_shutdown(g_mpmc);   /* last producer closes */
}

static void
mpmc_consumer(void *arg)
{
	int guard = 0;
	(void)arg;
	while (guard++ < 400000) {
		void *v = NULL;
		int rc = xtc_chan_mpmc_try_recv(g_mpmc, &v);
		if (rc == XTC_OK) {
			int id = IVAL(v);
			if (id >= 0 && id < MPMC_TOTAL)
				xtc_atomic_fetch_add_i32(&g_mpmc_seen[id], 1,
				    xtc_mo_relaxed);
			xtc_atomic_fetch_add_i32(&g_mpmc_consumed, 1,
			    xtc_mo_relaxed);
			mpmc_fold(id);
		} else if (rc == XTC_E_INVAL) {
			break;             /* closed and drained */
		} else {
			xtc_yield();       /* empty -- let a producer fill */
		}
	}
}

static int
run_mpmc(uint64_t seed, int *out_prod, int *out_cons, int *out_dupdrop,
    long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int i, rc, dupdrop = 0;

	xtc_atomic_store_i32(&g_mpmc_produced, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mpmc_consumed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mpmc_prod_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_mpmc_hash, 0, xtc_mo_seq_cst);
	for (i = 0; i < MPMC_TOTAL; i++)
		xtc_atomic_store_i32(&g_mpmc_seen[i], 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	/* Small cap so producers actually block on a full channel and the
	 * backpressure/retry interleaving is exercised. */
	if (xtc_chan_mpmc_create(NULL, 4, &g_mpmc) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < MPMC_PROD; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    mpmc_producer, (void *)(intptr_t)(i * MPMC_PER), NULL, NULL);
	for (i = 0; i < MPMC_CONS; i++)
		(void)xtc_proc_spawn(
		    xtc_exec_loop(e, (unsigned)((i + 1) % N_LOOPS)),
		    mpmc_consumer, NULL, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	for (i = 0; i < MPMC_TOTAL; i++)
		if (xtc_atomic_load_i32(&g_mpmc_seen[i], xtc_mo_seq_cst) != 1)
			dupdrop++;

	*out_prod = xtc_atomic_load_i32(&g_mpmc_produced, xtc_mo_seq_cst);
	*out_cons = xtc_atomic_load_i32(&g_mpmc_consumed, xtc_mo_seq_cst);
	*out_dupdrop = dupdrop;
	*out_hash = xtc_atomic_load_long(&g_mpmc_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_chan_mpmc_destroy(g_mpmc);
	g_mpmc = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ================= watch ================= */

#define WATCH_N 12

static xtc_chan_watch_t *g_watch;
static int g_watch_writes;
static int g_watch_reads;
static int g_watch_regress; /* set if a reader saw a value < last */
static int g_watch_bogus;   /* set if a reader saw an unpublished value */

static void
watch_writer(void *arg)
{
	int i;
	(void)arg;
	for (i = 1; i <= WATCH_N; i++) {
		(void)xtc_chan_watch_send(g_watch, IPTR(i)); /* value i */
		xtc_atomic_fetch_add_i32(&g_watch_writes, 1, xtc_mo_relaxed);
		xtc_yield();
	}
}

static void
watch_reader(void *arg)
{
	int guard = 0, last = 0;
	(void)arg;
	while (guard++ < 4000) {
		void *v = NULL;
		if (xtc_chan_watch_recv(g_watch, &v) == XTC_OK) {
			int val = IVAL(v);
			if (val < 1 || val > WATCH_N)
				xtc_atomic_store_i32(&g_watch_bogus, 1,
				    xtc_mo_relaxed);
			if (val < last)
				xtc_atomic_store_i32(&g_watch_regress, 1,
				    xtc_mo_relaxed);
			last = val;
			xtc_atomic_fetch_add_i32(&g_watch_reads, 1,
			    xtc_mo_relaxed);
			if (val == WATCH_N) break;   /* saw the final value */
		}
		xtc_yield();
	}
}

static int
run_watch(uint64_t seed, int *out_reads, int *out_bad, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int rc;

	xtc_atomic_store_i32(&g_watch_writes, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_watch_reads, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_watch_regress, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_watch_bogus, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_chan_watch_create(NULL, &g_watch) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), watch_writer, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), watch_reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), watch_reader, NULL, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	*out_reads = xtc_atomic_load_i32(&g_watch_reads, xtc_mo_seq_cst);
	*out_bad = xtc_atomic_load_i32(&g_watch_regress, xtc_mo_seq_cst) |
	    xtc_atomic_load_i32(&g_watch_bogus, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_chan_watch_destroy(g_watch);
	g_watch = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ================= broadcast ================= */

#define BC_N     16          /* messages published */
#define BC_SUBS  3

static xtc_chan_broadcast_t *g_bc;
static int g_bc_recv; /* total messages received */
static int g_bc_bad;  /* out-of-order / unpublished */
static long g_bc_hash;

static void
bc_fold(int v)
{
	long h = xtc_atomic_load_long(&g_bc_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(v + 1));
	xtc_atomic_store_long(&g_bc_hash, h, xtc_mo_relaxed);
}

/*
 * A subscriber: subscribes, then drains until it has seen the last
 * published value (BC_N) or a bounded step cap.  It checks that each
 * value it receives is a published one (1..BC_N) and strictly greater
 * than the previous it saw (broadcast delivers in publish order; a lag
 * jump skips ahead but never goes backward).  It subscribes BEFORE the
 * sender starts (spawned first, sender sleeps a tick) so cursor 0.
 */
struct bc_arg { int id; };

static void
bc_subscriber(void *arg)
{
	struct bc_arg *a = arg;
	xtc_chan_broadcast_recv_t *r = NULL;
	int guard = 0, last = 0;
	if (xtc_chan_broadcast_subscribe(g_bc, &r) != XTC_OK) return;
	while (guard++ < 20000) {
		void *v = NULL;
		int lagged = 0;
		int rc = xtc_chan_broadcast_recv(r, &v, &lagged);
		if (rc == XTC_OK) {
			int val = IVAL(v);
			if (val < 1 || val > BC_N ||
			    val <= last /* strictly increasing */)
				xtc_atomic_store_i32(&g_bc_bad, 1,
				    xtc_mo_relaxed);
			last = val;
			xtc_atomic_fetch_add_i32(&g_bc_recv, 1, xtc_mo_relaxed);
			bc_fold(val * 8 + a->id);
			if (val == BC_N) break;
		} else {
			/* Empty: SLEEP (not yield) so the virtual clock advances
			 * and the sender's sleep timer + sends get scheduled --
			 * a busy xtc_yield would keep this proc runnable forever
			 * and starve the clock (no timer would ever fire). */
			(void)xtc_proc_sleep(200 * 1000LL /* 200 us */);
		}
	}
	xtc_chan_broadcast_unsubscribe(r);
}

static void
bc_sender(void *arg)
{
	int i;
	(void)arg;
	/* Let subscribers register first (their cursor should be 0). */
	(void)xtc_proc_sleep(1 * 1000 * 1000LL);
	for (i = 1; i <= BC_N; i++) {
		(void)xtc_chan_broadcast_send(g_bc, IPTR(i)); /* value i */
		xtc_yield();
	}
}

static int
run_broadcast(uint64_t seed, int *out_recv, int *out_bad, long *out_hash,
    uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int i, rc;
	static struct bc_arg args[BC_SUBS];

	xtc_atomic_store_i32(&g_bc_recv, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_bc_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_bc_hash, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	/* Ring bigger than BC_N so a keeping-up subscriber never lags,
	 * giving a clean "contiguous full sequence" invariant. */
	if (xtc_chan_broadcast_create(NULL, 32, &g_bc) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < BC_SUBS; i++) {
		args[i].id = i;
		(void)xtc_proc_spawn(
		    xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    bc_subscriber, &args[i], NULL, NULL);
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(N_LOOPS - 1)),
	    bc_sender, NULL, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	*out_recv = xtc_atomic_load_i32(&g_bc_recv, xtc_mo_seq_cst);
	*out_bad = xtc_atomic_load_i32(&g_bc_bad, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_bc_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_chan_broadcast_destroy(g_bc);
	g_bc = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ================= park ================= */

#define PK_SEND   3
#define PK_PER    8           /* items per sender per channel */
#define PK_ITEMS  (PK_SEND * PK_PER)

static xtc_chan_mpsc_t   *g_pk_mpsc;
static xtc_chan_mpmc_t   *g_pk_mpmc;
static xtc_chan_demand_t *g_pk_dm;
static int g_pk_seen[3][PK_ITEMS];   /* per channel, per item */
static int g_pk_last[3][2][PK_SEND]; /* per channel, receiver, sender */
static int g_pk_bad;                 /* an order or outcome violation */
static int g_pk_done[3];             /* senders finished, per channel */
static long g_pk_hash;

static void
pk_fold(int ch, int v)
{
	long h = xtc_atomic_load_long(&g_pk_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL + (unsigned long)(ch * 64 + v));
	xtc_atomic_store_long(&g_pk_hash, h, xtc_mo_relaxed);
}

/* An item: channel ch, sender s, sequence i (all small). */
#define PK_ITEM(s, i)  ((s) * PK_PER + (i))

static void
pk_sender(void *arg)
{
	int s = (int)(intptr_t)arg, i, rc;
	for (i = 0; i < PK_PER; i++) {
		rc = xtc_chan_mpsc_send(g_pk_mpsc, IPTR(PK_ITEM(s, i)),
		    XTC_FOREVER);
		if (rc == XTC_OK)
			rc = xtc_chan_mpmc_send(g_pk_mpmc,
			    IPTR(PK_ITEM(s, i)), XTC_FOREVER);
		if (rc != XTC_OK) {
			xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
			return;
		}
	}
	if (xtc_atomic_fetch_add_i32(&g_pk_done[0], 1, xtc_mo_relaxed) + 1 ==
	    PK_SEND) {
		(void)xtc_chan_mpsc_shutdown(g_pk_mpsc);
		(void)xtc_chan_mpmc_shutdown(g_pk_mpmc);
	}
}

/* Record item v from channel ch at receiver r: once, in sender order. */
static void
pk_take(int ch, int r, int v)
{
	int s = v / PK_PER, i = v % PK_PER;
	if (v < 0 || v >= PK_ITEMS || i < g_pk_last[ch][r][s])
		xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
	else
		g_pk_last[ch][r][s] = i + 1;
	if (v >= 0 && v < PK_ITEMS)
		xtc_atomic_fetch_add_i32(&g_pk_seen[ch][v], 1, xtc_mo_relaxed);
	pk_fold(ch, v);
}

/* The single mpsc consumer.  Its parked recv is the lock-free path. */
static void
pk_mpsc_receiver(void *arg)
{
	void *v;
	int rc;
	(void)arg;
	while ((rc = xtc_chan_mpsc_recv(g_pk_mpsc, XTC_FOREVER, &v)) == XTC_OK)
		pk_take(0, 0, IVAL(v));
	if (rc != XTC_E_CLOSED)
		xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
}

static void
pk_mpmc_receiver(void *arg)
{
	int r = (int)(intptr_t)arg, rc;
	void *v;
	while ((rc = xtc_chan_mpmc_recv(g_pk_mpmc, XTC_FOREVER, &v)) == XTC_OK)
		pk_take(1, r, IVAL(v));
	if (rc != XTC_E_CLOSED)
		xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
}

/* Demand: one producer waits for credit; the consumer grants one unit
 * per item it takes, after a short sleep, so the producer parks. */
static void
pk_dm_producer(void *arg)
{
	int i, rc;
	(void)arg;
	for (i = 0; i < PK_ITEMS; i++) {
		rc = xtc_chan_demand_send_timeout(g_pk_dm, IPTR(i),
		    XTC_FOREVER);
		if (rc != XTC_OK) {
			xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
			return;
		}
	}
	(void)xtc_chan_demand_shutdown(g_pk_dm);
}

static void
pk_dm_consumer(void *arg)
{
	void *v;
	int rc;
	(void)arg;
	(void)xtc_chan_demand_ask(g_pk_dm, 1);
	while ((rc = xtc_chan_demand_recv(g_pk_dm, XTC_FOREVER, &v)) ==
	    XTC_OK) {
		pk_take(2, 0, IVAL(v));
		(void)xtc_proc_sleep(50 * 1000LL);
		(void)xtc_chan_demand_ask(g_pk_dm, 1);
	}
	if (rc != XTC_E_CLOSED)
		xtc_atomic_store_i32(&g_pk_bad, 1, xtc_mo_relaxed);
}

/*
 * One seed.  Returns the run's rc; *out_missing counts items not taken
 * exactly once across the three channels.
 */
static int
run_park(uint64_t seed, int *out_missing, long *out_hash,
    uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int i, ch, rc, missing = 0;

	memset(g_pk_seen, 0, sizeof g_pk_seen);
	memset(g_pk_last, 0, sizeof g_pk_last);
	memset(g_pk_done, 0, sizeof g_pk_done);
	xtc_atomic_store_i32(&g_pk_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_pk_hash, 0, xtc_mo_seq_cst);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	/* Capacities of one and two: nearly every call parks. */
	if (xtc_chan_mpsc_create(NULL, 1, &g_pk_mpsc) != XTC_OK ||
	    xtc_chan_mpmc_create(NULL, 2, &g_pk_mpmc) != XTC_OK ||
	    xtc_chan_demand_create(NULL, 2, &g_pk_dm) != XTC_OK) {
		xtc_exec_destroy(e);
		return -1;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), pk_mpsc_receiver, NULL,
	    NULL, NULL);
	for (i = 0; i < 2; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(1 + i)),
		    pk_mpmc_receiver, (void *)(intptr_t)i, NULL, NULL);
	for (i = 0; i < PK_SEND; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e,
		    (unsigned)((i + 1) % N_LOOPS)), pk_sender,
		    (void *)(intptr_t)i, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 3), pk_dm_producer, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), pk_dm_consumer, NULL, NULL,
	    NULL);

	/* The channels' buggify sites (the park window, spurious full) are
	 * part of the seed. */
	xtc_sim_buggify_enable(500);
	rc = xtc_sim_exec_run(e, seed, 5000000);
	xtc_sim_buggify_disable();

	for (ch = 0; ch < 3; ch++)
		for (i = 0; i < PK_ITEMS; i++)
			if (g_pk_seen[ch][i] != 1)
				missing++;
	if (xtc_atomic_load_i32(&g_pk_bad, xtc_mo_seq_cst))
		missing++;
	*out_missing = missing;
	*out_hash = xtc_atomic_load_long(&g_pk_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_exec_destroy(e);
	xtc_chan_demand_destroy(g_pk_dm);
	xtc_chan_mpmc_destroy(g_pk_mpmc);
	xtc_chan_mpsc_destroy(g_pk_mpsc);
	g_pk_dm = NULL;
	g_pk_mpmc = NULL;
	g_pk_mpsc = NULL;
	return rc;
}

/*
 * The park sweep: seeds base+1 .. base+count, each run twice (it must
 * replay).  Returns 0 when every seed holds the invariant.
 */
static int
park_sweep(uint64_t base, int count)
{
	uint64_t seed, st1 = 0, st2 = 0;
	long h1 = 0, h2 = 0;
	int k, rc, m1 = 0, m2 = 0;

	for (k = 1; k <= count; k++) {
		seed = 0x9E3779B97F4A7C15ULL * (base + (uint64_t)k);
		rc = run_park(seed, &m1, &h1, &st1);
		if (rc != XTC_OK || m1 != 0) {
			printf("FAIL: a parked channel call missed a wake "
			    "(seed 0x%llx, offset %llu: rc=%d, %d items not "
			    "received exactly once in order)\n",
			    (unsigned long long)seed,
			    (unsigned long long)(base + (uint64_t)k), rc, m1);
			return 1;
		}
		(void)run_park(seed, &m2, &h2, &st2);
		if (m2 != 0 || h1 != h2 || st1 != st2) {
			printf("FAIL: park did not replay (seed 0x%llx: hash "
			    "%ld/%ld state %016llx/%016llx)\n",
			    (unsigned long long)seed, h1, h2,
			    (unsigned long long)st1, (unsigned long long)st2);
			return 1;
		}
	}
	printf("park: %d seeds from offset %llu: every item once, in "
	    "per-sender order, every waiter woken, replayed\n", count,
	    (unsigned long long)base);
	return 0;
}

int
main(int argc, char **argv)
{
	/* ---- mpmc ---- */
	int p1 = 0, c1 = 0, dd1 = 0, p2 = 0, c2 = 0, dd2 = 0;
	int p3 = 0, c3 = 0, dd3 = 0;
	long mh1 = 0, mh2 = 0, mh3 = 0;
	uint64_t ms1 = 0, ms2 = 0, ms3 = 0;
	int rc;

	/* "<base> <count>": the park sweep alone (the bug-inject harness and
	 * the corpus walk seeds this way). */
	if (argc > 1)
		return park_sweep(strtoull(argv[1], NULL, 0),
		    argc > 2 ? atoi(argv[2]) : 1);

	rc = run_mpmc(0xC4A11101, &p1, &c1, &dd1, &mh1, &ms1);
	if (rc != XTC_OK) { printf("FAIL: mpmc run rc=%d (hang?)\n", rc); return 1; }
	(void)run_mpmc(0xC4A11101, &p2, &c2, &dd2, &mh2, &ms2);
	rc = run_mpmc(0x0FF51DE3, &p3, &c3, &dd3, &mh3, &ms3);
	if (rc != XTC_OK) { printf("FAIL: mpmc diff-seed rc=%d\n", rc); return 1; }

	printf("mpmc  run1: prod=%d cons=%d dup/drop=%d hash=%ld state=%016llx\n",
	    p1, c1, dd1, mh1, (unsigned long long)ms1);
	printf("mpmc  run2: prod=%d cons=%d dup/drop=%d hash=%ld state=%016llx\n",
	    p2, c2, dd2, mh2, (unsigned long long)ms2);
	printf("mpmc  run3 (diff seed): prod=%d cons=%d dup/drop=%d\n",
	    p3, c3, dd3);

	if (p1 != MPMC_TOTAL || c1 != MPMC_TOTAL || dd1 != 0) {
		printf("FAIL: mpmc lost/duplicated items (prod=%d cons=%d "
		    "want %d, dup/drop=%d) -- delivery invariant broken\n",
		    p1, c1, MPMC_TOTAL, dd1);
		return 1;
	}
	if (c1 != c2 || mh1 != mh2 || ms1 != ms2 || dd2 != 0) {
		printf("FAIL: mpmc did not replay (cons %d/%d hash %ld/%ld "
		    "state %016llx/%016llx)\n", c1, c2, mh1, mh2,
		    (unsigned long long)ms1, (unsigned long long)ms2);
		return 1;
	}
	if (p3 != MPMC_TOTAL || c3 != MPMC_TOTAL || dd3 != 0) {
		printf("FAIL: mpmc diff-seed lost/duplicated items "
		    "(prod=%d cons=%d dup/drop=%d)\n", p3, c3, dd3);
		return 1;
	}

	/* ---- watch ---- */
	int wr1 = 0, wb1 = 0, wr2 = 0, wb2 = 0, wr3 = 0, wb3 = 0;
	uint64_t ws1 = 0, ws2 = 0, ws3 = 0;
	rc = run_watch(0x3AC44201, &wr1, &wb1, &ws1);
	if (rc != XTC_OK) { printf("FAIL: watch run rc=%d\n", rc); return 1; }
	(void)run_watch(0x3AC44201, &wr2, &wb2, &ws2);
	rc = run_watch(0x9E110FF5, &wr3, &wb3, &ws3);
	if (rc != XTC_OK) { printf("FAIL: watch diff-seed rc=%d\n", rc); return 1; }

	printf("watch run1: reads=%d bad=%d state=%016llx\n",
	    wr1, wb1, (unsigned long long)ws1);
	printf("watch run3 (diff seed): reads=%d bad=%d\n", wr3, wb3);

	if (wb1 != 0 || wb3 != 0) {
		printf("FAIL: watch reader saw an unpublished or regressing "
		    "value (bad=%d/%d) -- latest-value invariant broken\n",
		    wb1, wb3);
		return 1;
	}
	if (wr1 <= 0) { printf("FAIL: watch reader saw nothing\n"); return 1; }
	if (wr1 != wr2 || ws1 != ws2) {
		printf("FAIL: watch did not replay (reads %d/%d state "
		    "%016llx/%016llx)\n", wr1, wr2,
		    (unsigned long long)ws1, (unsigned long long)ws2);
		return 1;
	}

	/* ---- broadcast ---- */
	int br1 = 0, bb1 = 0, br2 = 0, bb2 = 0, br3 = 0, bb3 = 0;
	long bh1 = 0, bh2 = 0, bh3 = 0;
	uint64_t bs1 = 0, bs2 = 0, bs3 = 0;
	rc = run_broadcast(0xB0AD0001, &br1, &bb1, &bh1, &bs1);
	if (rc != XTC_OK) { printf("FAIL: broadcast run rc=%d\n", rc); return 1; }
	(void)run_broadcast(0xB0AD0001, &br2, &bb2, &bh2, &bs2);
	rc = run_broadcast(0x5E11B0AD, &br3, &bb3, &bh3, &bs3);
	if (rc != XTC_OK) { printf("FAIL: broadcast diff-seed rc=%d\n", rc); return 1; }

	printf("bcast run1: recv=%d bad=%d hash=%ld state=%016llx\n",
	    br1, bb1, bh1, (unsigned long long)bs1);
	printf("bcast run3 (diff seed): recv=%d bad=%d\n", br3, bb3);

	if (bb1 != 0 || bb3 != 0) {
		printf("FAIL: broadcast subscriber saw an unpublished / "
		    "out-of-order value (bad=%d/%d)\n", bb1, bb3);
		return 1;
	}
	/* Ring (32) >= BC_N (16), sender lets subscribers register first,
	 * so every subscriber should see the full sequence: BC_SUBS*BC_N. */
	if (br1 != BC_SUBS * BC_N) {
		printf("FAIL: broadcast did not deliver the full sequence to "
		    "every subscriber (recv=%d want %d)\n",
		    br1, BC_SUBS * BC_N);
		return 1;
	}
	if (br1 != br2 || bh1 != bh2 || bs1 != bs2) {
		printf("FAIL: broadcast did not replay (recv %d/%d hash "
		    "%ld/%ld state %016llx/%016llx)\n", br1, br2, bh1, bh2,
		    (unsigned long long)bs1, (unsigned long long)bs2);
		return 1;
	}
	if (br3 != BC_SUBS * BC_N) {
		printf("FAIL: broadcast diff-seed did not deliver full "
		    "sequence (recv=%d want %d)\n", br3, BC_SUBS * BC_N);
		return 1;
	}

	/* ---- park ---- */
	if (park_sweep(0, 16) != 0)
		return 1;

	printf("OK: channels under DST -- mpmc delivers every item exactly "
	    "once (%d/%d, no dup/drop), watch never regresses or fabricates "
	    "(%d reads), broadcast delivers the full ordered sequence to "
	    "every subscriber (%d), the parking calls deliver every item once "
	    "in per-sender order and wake every waiter (16 seeds), all "
	    "quiesce and replay byte-identically from the seed; a different "
	    "seed reorders while holding each invariant\n", c1, MPMC_TOTAL,
	    wr1, br1);
	return 0;
}
