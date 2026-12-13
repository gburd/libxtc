#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/resource.h>
#include <pthread.h>
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_rcu.h"
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_sim.h"
#include "xtc_inject.h"

/*
 * DST coverage of RCU epoch reclamation (src/ptc/rcu.c) -- the LAST
 * concurrency primitive to come under deterministic simulation.
 *
 * RCU could not run under sim before for two reasons, both now fixed
 * PURELY ADDITIVELY and gated on __xtc_current_task() != NULL (the
 * production OS-thread path -- test/m13/test_rcu -- is byte-identical):
 *
 *   1. The reader slot was a single thread-local __rcu_self.  Under the
 *      single-thread sim ALL fibers share one OS thread, so fiber A's
 *      read_lock (which publishes the global epoch into its slot) would
 *      collide with fiber B's -- corrupting the per-reader epoch that
 *      synchronize() scans, and freeing a node a concurrent reader still
 *      holds.  FIX: on a fiber, key the reader slot on the CURRENT TASK
 *      (each fiber gets its own struct rcu_tls, still registered into the
 *      same global registry synchronize scans).
 *
 *   2. synchronize() spun sched_yield() waiting for readers to drain.
 *      Under sim sched_yield does not reach the DST scheduler, so the
 *      writer fiber would spin forever and the reader fibers would never
 *      run to drain -- a hang.  FIX: on a fiber, yield to the loop
 *      (xtc_yield) so reader fibers get scheduled and clear active_epoch.
 *
 * Workload, all across N loops under xtc_sim_exec_run:
 *
 *   A shared RCU-protected pointer g_ptr points at a `node` carrying a
 *   monotonically-increasing generation and a sentinel word.  READER
 *   fibers repeatedly: read_lock, load g_ptr, remember node->gen, YIELD
 *   (holding the read-side across the yield), then RE-READ node->gen and
 *   node->sentinel -- the node MUST still be live and unchanged, because
 *   RCU must not free a node any active reader could reach.  A freed node
 *   fails the sentinel check (and trips ASan as a heap-use-after-free).
 *   A WRITER fiber repeatedly: allocate a fresh node (gen+1), swap g_ptr,
 *   retire the old node (freed via a callback that bumps a counter and
 *   poisons the sentinel), synchronize().  At the end the writer drains
 *   with extra synchronize()s so every retired node is reclaimed.
 *
 * Asserts: (a) NO reader observed a freed/torn node (use_after_free ==
 * 0), (b) every retired node was eventually reclaimed (freed count ==
 * nodes allocated minus the one still published), (c) quiescence (rc ==
 * XTC_OK -- if synchronize hangs the yield fix is incomplete), (d)
 * byte-identical replay from the seed (app hash + sim state hash), (e) a
 * different seed reorders but stays consistent.  An RLIMIT_AS cap bounds
 * memory so a reclamation bug cannot OOM the box.
 */

#define N_LOOPS 4

#define RCU_READERS   6
#define RCU_WRITERS   2
#define RCU_RD_ITERS  6
#define RCU_WR_ITERS  8

#define NODE_LIVE_MAGIC  0x11FE1111FE111111ULL
#define NODE_FREED_MAGIC 0xDEADBEEFDEADBEEFULL

struct node {
	uint64_t sentinel;           /* LIVE while published; FREED after */
	uint64_t         gen;        /* monotonically increasing */
};

static struct node *g_ptr;
static int g_alloc; /* nodes allocated (incl. the seed) */
static int g_freed; /* free callback fired count */
static int g_uaf;   /* reader saw a freed/torn node (bug) */
static int g_rd_done;
static int g_wr_done;
static long g_hash; /* order-sensitive fold of observed gens */

static void
rcu_fold(long v)
{
	long h = xtc_atomic_load_long(&g_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(v + 1));
	xtc_atomic_store_long(&g_hash, h, xtc_mo_relaxed);
}

static void
node_free(void *p)
{
	struct node *n = p;
	/* Poison BEFORE free so a racing reader that still holds this
	 * node (a bug) sees FREED even under a non-ASan build. */
	xtc_atomic_store_u64(&n->sentinel, NODE_FREED_MAGIC, xtc_mo_release);
	xtc_atomic_fetch_add_i32(&g_freed, 1, xtc_mo_relaxed);
	free(n);
}

static struct node *
node_new(uint64_t gen)
{
	struct node *n = malloc(sizeof *n);
	if (n == NULL) return NULL;
	xtc_atomic_store_u64(&n->sentinel, NODE_LIVE_MAGIC, xtc_mo_relaxed);
	n->gen = gen;
	xtc_atomic_fetch_add_i32(&g_alloc, 1, xtc_mo_relaxed);
	return n;
}

static void
rcu_reader(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < RCU_RD_ITERS; it++) {
		struct node *n;
		uint64_t gen0, gen1, s0, s1;

		xtc_rcu_read_lock();
		/* Load the protected pointer INSIDE the read-side.  RCU
		 * guarantees this node stays live until we read_unlock. */
		n = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
		if (n == NULL) { xtc_rcu_read_unlock(); xtc_yield(); continue; }
		s0 = xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire);
		gen0 = n->gen;
		if (s0 != NODE_LIVE_MAGIC)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		/* Hold the read-side across a yield: a broken synchronize
		 * (freeing a node a reader still holds) surfaces here. */
		xtc_yield();
		s1 = xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire);
		gen1 = n->gen;
		if (s1 != NODE_LIVE_MAGIC || gen1 != gen0)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		rcu_fold((long)(gen0 + id));
		xtc_rcu_read_unlock();
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_rd_done, 1, xtc_mo_relaxed);
}

static void
rcu_writer(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < RCU_WR_ITERS; it++) {
		struct node *old, *nu;
		uint64_t g;

		old = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
		g = (old ? old->gen : 0) + 1;
		nu = node_new(g);
		if (nu == NULL) break;
		/* Publish the new node, then retire the old one and wait a
		 * grace period.  synchronize() must not reclaim `old` while
		 * a reader that already loaded it is still inside its
		 * read-side. */
		old = xtc_atomic_exchange_ptr(&g_ptr, nu, xtc_mo_acq_rel);
		/* Odd writers retire asynchronously: in a simulator build the
		 * reclaimer is a fiber of the run, so the same invariants and
		 * the replay must hold. */
		if (old != NULL && (id & 1) != 0)
			(void)xtc_rcu_retire_async(old, node_free);
		else if (old != NULL)
			xtc_rcu_retire(old, node_free);
		xtc_rcu_synchronize();
		rcu_fold((long)(g * 7 + id));
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

/*
 * Reinit phase: reader fibers that live through an xtc_rcu_fini +
 * xtc_rcu_init (taken while none of them is inside a read-side, as the
 * contract requires) must still be seen by synchronize afterwards.  A
 * fiber caches its reader slot in its task; fini frees every slot, so a
 * fiber that kept using the cached one would publish into a freed,
 * unregistered slot and a writer's synchronize would free a node under
 * it (plant 54, RCU_SLOT_GEN).  Each reader holds its round-2 read-side
 * across RI_HOLD yields so the writers' grace periods overlap it.
 */
#define RI_READERS 4
#define RI_HOLD 4
static int g_ri_phase;  /* 0 round 1, 1 reinit done */
static int g_ri_round1; /* readers done with round 1 */

static void
ri_reader(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it, k;

	for (it = 0; it < 2; it++) { /* round 1: cache the slot */
		xtc_rcu_read_lock();
		rcu_fold((long)id);
		xtc_rcu_read_unlock();
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_ri_round1, 1, xtc_mo_relaxed);
	while (xtc_atomic_load_i32(&g_ri_phase, xtc_mo_acquire) == 0)
		xtc_yield();
	for (it = 0; it < RCU_RD_ITERS; it++) {
		struct node *n;
		uint64_t gen0;

		xtc_rcu_read_lock();
		n = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
		gen0 = n->gen;
		for (k = 0; k < RI_HOLD; k++) {
			xtc_yield();
			if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
			        NODE_LIVE_MAGIC ||
			    n->gen != gen0)
				xtc_atomic_fetch_add_i32(&g_uaf, 1,
				    xtc_mo_relaxed);
		}
		rcu_fold((long)(gen0 + id));
		xtc_rcu_read_unlock();
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_rd_done, 1, xtc_mo_relaxed);
}

/* Reinit the RCU subsystem once every reader is between read-sides. */
static void
ri_reinit(void *arg)
{
	(void)arg;
	while (xtc_atomic_load_i32(&g_ri_round1, xtc_mo_acquire) < RI_READERS)
		xtc_yield();
	xtc_rcu_fini();
	(void)xtc_rcu_init();
	xtc_atomic_store_i32(&g_ri_phase, 1, xtc_mo_release);
}

static void
ri_writer(void *arg)
{
	while (xtc_atomic_load_i32(&g_ri_phase, xtc_mo_acquire) == 0)
		xtc_yield();
	rcu_writer(arg);
}

static int
run_reinit(uint64_t seed, int *out_uaf, int *out_rd, int *out_wr,
    long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	struct node *last;
	int i, rc;

	xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ri_phase, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ri_round1, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	if (xtc_rcu_init() != XTC_OK)
		return -1;
	xtc_atomic_store_ptr(&g_ptr, node_new(1), xtc_mo_release);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	for (i = 0; i < RI_READERS + RCU_WRITERS + 1; i++) {
		xtc_loop_t *l = xtc_exec_loop(e, (unsigned)(i % N_LOOPS));
		if (i < RI_READERS)
			(void)xtc_proc_spawn(l, ri_reader, (void *)(intptr_t)i,
			    NULL, NULL);
		else if (i < RI_READERS + RCU_WRITERS)
			(void)xtc_proc_spawn(l, ri_writer,
			    (void *)(intptr_t)(i - RI_READERS), NULL, NULL);
		else
			(void)xtc_proc_spawn(l, ri_reinit, NULL, NULL, NULL);
	}

	rc = xtc_sim_exec_run(e, seed, 5000000);

	last = xtc_atomic_exchange_ptr(&g_ptr, NULL, xtc_mo_acq_rel);
	if (last != NULL)
		xtc_rcu_retire(last, node_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_synchronize();
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	*out_rd = xtc_atomic_load_i32(&g_rd_done, xtc_mo_seq_cst);
	*out_wr = xtc_atomic_load_i32(&g_wr_done, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	return rc;
}

/* Run the reinit phase twice on one seed: it must pass and replay. */
static int
check_reinit(uint64_t seed)
{
	int uaf1 = 0, rd1 = 0, wr1 = 0, uaf2 = 0, rd2 = 0, wr2 = 0;
	long h1 = 0, h2 = 0;
	uint64_t s1 = 0, s2 = 0;

	if (run_reinit(seed, &uaf1, &rd1, &wr1, &h1, &s1) != XTC_OK) {
		printf("FAIL: reinit: run did not quiesce (seed %llx)\n",
		    (unsigned long long)seed);
		return 1;
	}
	(void)run_reinit(seed, &uaf2, &rd2, &wr2, &h2, &s2);
	printf("rcu reinit seed %llx: rd=%d wr=%d uaf=%d hash=%ld\n",
	    (unsigned long long)seed, rd1, wr1, uaf1, h1);
	if (uaf1 != 0) {
		printf("FAIL: reinit: reader observed a FREED/TORN node %d "
		       "time(s) -- a fiber that lived through xtc_rcu_fini was "
		       "invisible to synchronize\n",
		    uaf1);
		return 1;
	}
	if (rd1 != RI_READERS || wr1 != RCU_WRITERS) {
		printf("FAIL: reinit: not all fibers finished (rd=%d wr=%d)\n",
		    rd1, wr1);
		return 1;
	}
	if (uaf1 != uaf2 || rd1 != rd2 || wr1 != wr2 || h1 != h2 || s1 != s2) {
		printf("FAIL: reinit: did not replay (hash %ld/%ld)\n", h1, h2);
		return 1;
	}
	return 0;
}

/*
 * Out-of-memory phase.  xtc_rcu must never free under a reader when it
 * has no memory.  Reader 0 enters its read-side with no slot (the
 * "rcu.slot_oom" injection point fails its slot allocation) and holds
 * it for OO_HOLD0 yields, far longer than the writer's grace periods
 * take; synchronize must still wait for it (plant 63, RCU_NOSLOT).  The
 * writer's second retirement cannot be recorded ("rcu.retire_oom"),
 * while a reader holds that node: it must be leaked, not freed (plant
 * 64, RCU_RETIRE_FREE).  The writer swaps only once a reader holds the
 * node it retires, so each plant frees a node under a reader on every
 * seed.  The test frees the leaked node itself at the end.
 */
#define OO_READERS 4
#define OO_HOLD0 200
#define OO_WR_ITERS 6
static struct node *g_oo_hold[OO_READERS]; /* node held inside, or NULL */
static struct node *g_oo_leak;             /* the unrecorded retirement */

static void
oo_noop(const char *name, void *user)
{
	(void)name;
	(void)user;
}

static void
oo_hold(int id, int n_yields)
{
	struct node *n;
	uint64_t gen0;
	int k;

	n = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
	gen0 = n->gen;
	xtc_atomic_store_ptr(&g_oo_hold[id], n, xtc_mo_release);
	for (k = 0; k < n_yields; k++) {
		xtc_yield();
		if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
		        NODE_LIVE_MAGIC ||
		    n->gen != gen0)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
	}
	xtc_atomic_store_ptr(&g_oo_hold[id], NULL, xtc_mo_release);
	rcu_fold((long)(gen0 + id));
}

static void
oo_reader(void *arg)
{
	int id = (int)(intptr_t)arg;

	if (id == 0) {
		/* No yield between attach and detach: only this fiber's
		 * slot allocation fails. */
		(void)xtc_inject_attach("rcu.slot_oom", oo_noop, NULL);
		xtc_rcu_read_lock();
		(void)xtc_inject_detach("rcu.slot_oom");
		oo_hold(0, OO_HOLD0);
		xtc_rcu_read_unlock();
	} else {
		while (xtc_atomic_load_i32(&g_wr_done, xtc_mo_acquire) == 0) {
			xtc_rcu_read_lock();
			oo_hold(id, RI_HOLD);
			xtc_rcu_read_unlock();
			xtc_yield();
		}
	}
	xtc_atomic_fetch_add_i32(&g_rd_done, 1, xtc_mo_relaxed);
}

/* 1 if reader `id` (or any reader, id < 0) holds the published node. */
static int
oo_held(int id)
{
	struct node *cur = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
	int i;

	for (i = 0; i < OO_READERS; i++)
		if ((id < 0 || i == id) &&
		    xtc_atomic_load_ptr(&g_oo_hold[i], xtc_mo_acquire) == cur)
			return 1;
	return 0;
}

static void
oo_writer(void *arg)
{
	struct node *old, *nu;
	int it, k;

	(void)arg;
	for (it = 0; it < OO_WR_ITERS; it++) {
		if (it < 2)
			while (!oo_held(it == 0 ? 0 : -1))
				xtc_yield();
		old = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
		nu = node_new(old->gen + 1);
		if (nu == NULL)
			break;
		old = xtc_atomic_exchange_ptr(&g_ptr, nu, xtc_mo_acq_rel);
		if (it == 1) {
			g_oo_leak = old;
			(void)xtc_inject_attach("rcu.retire_oom", oo_noop,
			    NULL);
			xtc_rcu_retire(old, node_free);
			(void)xtc_inject_detach("rcu.retire_oom");
		} else {
			xtc_rcu_retire(old, node_free);
		}
		for (k = 0; k < 3; k++)
			xtc_rcu_synchronize();
		rcu_fold((long)(nu->gen * 7));
		xtc_yield();
	}
	xtc_atomic_store_i32(&g_wr_done, 1, xtc_mo_release);
}

extern uint64_t __xtc_rcu_leaked(void);

static int
run_oom(uint64_t seed, int *out_uaf, int *out_rd, long *out_hash,
    uint64_t *out_state, uint64_t *out_leaked)
{
	xtc_exec_t *e = NULL;
	struct node *last;
	uint64_t leaked0;
	int i, rc;

	xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);
	for (i = 0; i < OO_READERS; i++)
		xtc_atomic_store_ptr(&g_oo_hold[i], NULL, xtc_mo_seq_cst);
	g_oo_leak = NULL;
	leaked0 = __xtc_rcu_leaked();

	if (xtc_rcu_init() != XTC_OK)
		return -1;
	xtc_atomic_store_ptr(&g_ptr, node_new(1), xtc_mo_release);
	if (xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	for (i = 0; i <= OO_READERS; i++) {
		xtc_loop_t *l = xtc_exec_loop(e, (unsigned)(i % N_LOOPS));
		if (i < OO_READERS)
			(void)xtc_proc_spawn(l, oo_reader, (void *)(intptr_t)i,
			    NULL, NULL);
		else
			(void)xtc_proc_spawn(l, oo_writer, NULL, NULL, NULL);
	}

	rc = xtc_sim_exec_run(e, seed, 5000000);

	last = xtc_atomic_exchange_ptr(&g_ptr, NULL, xtc_mo_acq_rel);
	if (last != NULL)
		xtc_rcu_retire(last, node_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_synchronize();
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	*out_rd = xtc_atomic_load_i32(&g_rd_done, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	*out_leaked = __xtc_rcu_leaked() - leaked0;
	/* Every node is freed or is the one leak, which is still live. */
	if (g_oo_leak != NULL && *out_leaked == 1) {
		if (xtc_atomic_load_u64(&g_oo_leak->sentinel, xtc_mo_acquire) !=
		    NODE_LIVE_MAGIC)
			*out_uaf += 1;
		node_free(g_oo_leak);
	}
	if (xtc_atomic_load_i32(&g_freed, xtc_mo_seq_cst) !=
	    xtc_atomic_load_i32(&g_alloc, xtc_mo_seq_cst))
		*out_uaf += 1000;
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	return rc;
}

static int
check_oom(uint64_t seed)
{
	int uaf1 = 0, rd1 = 0, uaf2 = 0, rd2 = 0;
	long h1 = 0, h2 = 0;
	uint64_t s1 = 0, s2 = 0, lk1 = 0, lk2 = 0;

	if (run_oom(seed, &uaf1, &rd1, &h1, &s1, &lk1) != XTC_OK) {
		printf("FAIL: oom: run did not quiesce (seed %llx)\n",
		    (unsigned long long)seed);
		return 1;
	}
	(void)run_oom(seed, &uaf2, &rd2, &h2, &s2, &lk2);
	printf("rcu oom seed %llx: rd=%d uaf=%d leaked=%llu hash=%ld\n",
	    (unsigned long long)seed, rd1, uaf1, (unsigned long long)lk1, h1);
	if (lk1 != 1) {
		printf("FAIL: oom: an unrecorded retire freed a node under a "
		       "reader (leaked %llu, want 1)\n",
		    (unsigned long long)lk1);
		return 1;
	}
	if (uaf1 != 0) {
		printf("FAIL: oom: a slotless reader saw a freed node (%d)\n",
		    uaf1);
		return 1;
	}
	if (rd1 != OO_READERS) {
		printf("FAIL: oom: not all readers finished (rd=%d)\n", rd1);
		return 1;
	}
	if (uaf1 != uaf2 || rd1 != rd2 || h1 != h2 || s1 != s2 || lk1 != lk2) {
		printf("FAIL: oom: did not replay (hash %ld/%ld)\n", h1, h2);
		return 1;
	}
	return 0;
}

/*
 * A reader parked on a TIMED wait inside its read side (xtc_proc_sleep:
 * only the virtual clock wakes it) while a writer on another loop
 * synchronizes.  The writer's drain must let virtual time advance, or
 * the reader never wakes and the run spins to its step budget (sqlxtc
 * hit it: a run-page read inside a read side, under seeded sim I/O
 * latency, while a nursery flush synchronized).
 */
static int g_tr_in, g_tr_done;

static void
tr_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_tr_in, 1, xtc_mo_seq_cst);
	(void)xtc_proc_sleep(5LL * 1000 * 1000);
	xtc_rcu_read_unlock();
	xtc_atomic_fetch_add_i32(&g_tr_done, 1, xtc_mo_seq_cst);
}

static void
tr_writer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_tr_in, xtc_mo_seq_cst))
		xtc_yield();
	xtc_rcu_synchronize();
	xtc_atomic_fetch_add_i32(&g_tr_done, 1, xtc_mo_seq_cst);
}

static int
check_timed_reader(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	int rc;

	xtc_atomic_store_i32(&g_tr_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_tr_done, 0, xtc_mo_seq_cst);
	if (xtc_rcu_init() != XTC_OK ||
	    xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e) != XTC_OK)
		return 1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), tr_reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), tr_writer, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 1000000);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	if (rc != XTC_OK || xtc_atomic_load_i32(&g_tr_done, xtc_mo_seq_cst) != 2) {
		printf("FAIL: timed reader: synchronize never let a reader "
		    "parked on a timed wait inside its read side wake (rc=%d, "
		    "%d of 2 done)\n", rc,
		    xtc_atomic_load_i32(&g_tr_done, xtc_mo_seq_cst));
		return 1;
	}
	return 0;
}

/*
 * Concurrent-writer phases (davros report 22).
 *
 * Count: CW_WRITERS fibers each call synchronize CW_SYNCS times.  The
 * epoch must rise by exactly one per call (plant 92, RCU_EPOCH_STORE:
 * a load and a store lose advances when two writers interleave).
 *
 * Alias: one writer (w1) waits in synchronize for a long reader while a
 * second fiber (w2), the long reader itself, leaves, advances the epoch
 * two more, enters a new read-side, unlinks the node it holds and
 * retires it.  That node sits in the bucket w1 empties when it wakes, so
 * w1 must leave it for its own grace period (plant 93,
 * RCU_RECLAIM_ALIAS).  w1 yields in its drain loop, so the window opens
 * on every seed.
 */
#define CW_WRITERS 3
#define CW_SYNCS 20
#define AL_HOLD 8
static uint64_t g_al_e0; /* the epoch w2 entered its first read-side at */
static int g_al_in;      /* w2 holds its first read-side */

static void
cw_writer(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < CW_SYNCS; i++) {
		xtc_rcu_synchronize();
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

static void
al_w1(void *arg)
{
	(void)arg;
	while (xtc_atomic_load_i32(&g_al_in, xtc_mo_acquire) == 0)
		xtc_yield();
	xtc_rcu_synchronize();
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

static void
al_w2(void *arg)
{
	struct node *n, *nu;
	int k;

	(void)arg;
	xtc_rcu_read_lock();
	g_al_e0 = xtc_rcu_current_epoch();
	xtc_atomic_store_i32(&g_al_in, 1, xtc_mo_release);
	/* Wait for w1 to advance the epoch and park in its drain loop. */
	while (xtc_rcu_current_epoch() == g_al_e0)
		xtc_yield();
	xtc_rcu_read_unlock();
	/* No yield from here to the retire: w1 stays parked. */
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_rcu_read_lock();
	n = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
	nu = node_new(n->gen + 1);
	if (nu == NULL) {
		xtc_rcu_read_unlock();
		return;
	}
	n = xtc_atomic_exchange_ptr(&g_ptr, nu, xtc_mo_acq_rel);
	xtc_rcu_retire(n, node_free);
	for (k = 0; k < AL_HOLD; k++) {
		xtc_yield();
		if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
		    NODE_LIVE_MAGIC)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
	}
	rcu_fold((long)n->gen);
	xtc_rcu_read_unlock();
	xtc_atomic_fetch_add_i32(&g_rd_done, 1, xtc_mo_relaxed);
}

/* One run of the count (alias == 0) or the alias (alias == 1) phase. */
static int
run_cw(uint64_t seed, int alias, uint64_t *out_adv, int *out_uaf,
    long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	struct node *last;
	uint64_t e0;
	int i, rc;

	xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_al_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	if (xtc_rcu_init() != XTC_OK)
		return -1;
	xtc_atomic_store_ptr(&g_ptr, node_new(1), xtc_mo_release);
	if (xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	if (alias) {
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), al_w1, NULL, NULL,
		    NULL);
		(void)xtc_proc_spawn(xtc_exec_loop(e, 1), al_w2, NULL, NULL,
		    NULL);
	} else {
		for (i = 0; i < CW_WRITERS; i++) {
			xtc_loop_t *l = xtc_exec_loop(e, (unsigned)(i % N_LOOPS));
			(void)xtc_proc_spawn(l, cw_writer, NULL, NULL, NULL);
		}
	}
	e0 = xtc_rcu_current_epoch();
	rc = xtc_sim_exec_run(e, seed, 5000000);
	*out_adv = xtc_rcu_current_epoch() - e0;

	last = xtc_atomic_exchange_ptr(&g_ptr, NULL, xtc_mo_acq_rel);
	if (last != NULL)
		xtc_rcu_retire(last, node_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_synchronize();
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&g_freed, xtc_mo_seq_cst) !=
	    xtc_atomic_load_i32(&g_alloc, xtc_mo_seq_cst))
		*out_uaf += 1000;
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	return rc;
}

static int
check_cw(uint64_t seed, int alias)
{
	const char *ph = alias ? "alias" : "count";
	uint64_t a1 = 0, a2 = 0, s1 = 0, s2 = 0, want;
	int uaf1 = 0, uaf2 = 0;
	long h1 = 0, h2 = 0;

	if (run_cw(seed, alias, &a1, &uaf1, &h1, &s1) != XTC_OK) {
		printf("FAIL: %s: run did not quiesce (seed %llx)\n", ph,
		    (unsigned long long)seed);
		return 1;
	}
	(void)run_cw(seed, alias, &a2, &uaf2, &h2, &s2);
	want = alias ? 3 : (uint64_t)CW_WRITERS * CW_SYNCS;
	printf("rcu %s seed %llx: advanced=%llu want=%llu uaf=%d\n", ph,
	    (unsigned long long)seed, (unsigned long long)a1,
	    (unsigned long long)want, uaf1);
	if (a1 != want) {
		printf("FAIL: %s: the epoch lost an advance (%llu of %llu)\n",
		    ph, (unsigned long long)a1, (unsigned long long)want);
		return 1;
	}
	if (uaf1 != 0) {
		printf("FAIL: %s: an aliased bucket freed a node a reader "
		       "held (%d)\n",
		    ph, uaf1);
		return 1;
	}
	if (a1 != a2 || uaf1 != uaf2 || h1 != h2 || s1 != s2) {
		printf("FAIL: %s: did not replay (hash %ld/%ld)\n", ph, h1, h2);
		return 1;
	}
	return 0;
}

/*
 * Sleep phase: a reader parks on a timed wait (xtc_proc_sleep) INSIDE its
 * read side while a writer synchronizes.  The writer's wait must let
 * virtual time pass: a bare xtc_yield loop keeps the writer runnable, so
 * the simulator never advances the clock, the reader never wakes, and the
 * run fails liveness (sbconv3, 2026-11-24).
 */
static int g_sl_in;  /* the reader holds its read side */
static int g_sl_out; /* the reader left it */

static void
sl_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_sl_in, 1, xtc_mo_release);
	(void)xtc_proc_sleep(5LL * 1000 * 1000); /* 5 ms, virtual */
	xtc_atomic_store_i32(&g_sl_out, 1, xtc_mo_release);
	xtc_rcu_read_unlock();
}

static void
sl_writer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_sl_in, xtc_mo_acquire))
		xtc_yield();
	xtc_rcu_synchronize();
	/* It may return only once the reader has left. */
	if (!xtc_atomic_load_i32(&g_sl_out, xtc_mo_acquire))
		xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

static int
check_sleep(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	int rc;

	xtc_atomic_store_i32(&g_sl_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_sl_out, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	if (xtc_rcu_init() != XTC_OK)
		return 1;
	if (xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = N_LOOPS }, &e) != XTC_OK)
		return 1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), sl_reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), sl_writer, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 5000000);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	printf("rcu sleep seed %llx: rc=%d wr=%d early=%d\n",
	    (unsigned long long)seed, rc,
	    xtc_atomic_load_i32(&g_wr_done, xtc_mo_seq_cst),
	    xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst));
	if (rc != XTC_OK ||
	    xtc_atomic_load_i32(&g_wr_done, xtc_mo_seq_cst) != 1) {
		printf("FAIL: sleep: a writer's synchronize behind a reader "
		       "asleep in its read side did not finish (rc %d): its "
		       "wait kept virtual time from passing\n",
		    rc);
		return 1;
	}
	if (xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst) != 0) {
		printf("FAIL: sleep: synchronize returned while the reader "
		       "was still inside its read side\n");
		return 1;
	}
	return 0;
}

/*
 * Reclaim phase: the xtc_rcu_retire_async reclaimer (a fiber of the run
 * in a simulator build, running the reclaimer thread's pass) must wait
 * out a grace period of its own.  rc_main retires Y, whose free function
 * holds the reclaimer between passes; the reader then enters and holds
 * X; X is retired, and two writers synchronize, advancing the epoch two
 * past X while both wait for the reader.  When Y's free function
 * returns, the reclaimer's next pass must not free X while the reader is
 * still inside (plant 140, RCU_RECL_EPOCH: a pass that trusts the
 * epoch's value frees it at once).
 */
#define RC_HOLD 64
static int g_rc_y_in, g_rc_y_go, g_rc_r_in, g_rc_r_go, g_rc_sync_go;
static int g_rc_x_freed;
static struct node *g_rc_x;

static void
rc_y_free(void *p)
{
	xtc_atomic_store_i32(&g_rc_y_in, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_rc_y_go, xtc_mo_acquire))
		xtc_yield();
	node_free(p);
}

/* Poison and count, but do not free: the reader's late check stays
 * defined, and the phase frees X at the end. */
static void
rc_x_free(void *p)
{
	struct node *n = p;
	xtc_atomic_store_u64(&n->sentinel, NODE_FREED_MAGIC, xtc_mo_release);
	xtc_atomic_store_i32(&g_rc_x_freed, 1, xtc_mo_release);
}

static void
rc_reader(void *arg)
{
	struct node *n;

	(void)arg;
	while (!xtc_atomic_load_i32(&g_rc_y_in, xtc_mo_acquire))
		xtc_yield();
	xtc_rcu_read_lock();
	n = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
	xtc_atomic_store_i32(&g_rc_r_in, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_rc_r_go, xtc_mo_acquire))
		xtc_yield();
	if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
	    NODE_LIVE_MAGIC)
		xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
	xtc_rcu_read_unlock();
	xtc_atomic_fetch_add_i32(&g_rd_done, 1, xtc_mo_relaxed);
}

static void
rc_syncer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_rc_sync_go, xtc_mo_acquire))
		xtc_yield();
	xtc_rcu_synchronize();
	rcu_fold((long)xtc_rcu_current_epoch());
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

static void
rc_main(void *arg)
{
	struct node *y;
	uint64_t e;
	int k;

	(void)arg;
	y = node_new(0);
	if (y == NULL || xtc_rcu_retire_async(y, rc_y_free) != XTC_OK)
		return;
	while (!xtc_atomic_load_i32(&g_rc_r_in, xtc_mo_acquire))
		xtc_yield();
	xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_release);
	e = xtc_rcu_current_epoch();
	if (xtc_rcu_retire_async(g_rc_x, rc_x_free) != XTC_OK)
		return;
	xtc_atomic_store_i32(&g_rc_sync_go, 1, xtc_mo_release);
	while (xtc_rcu_current_epoch() < e + 2)
		xtc_yield();
	xtc_atomic_store_i32(&g_rc_y_go, 1, xtc_mo_release);
	/* Long enough for a pass that does not wait to free X. */
	for (k = 0; k < RC_HOLD; k++)
		xtc_yield();
	if (xtc_atomic_load_i32(&g_rc_x_freed, xtc_mo_acquire))
		xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
	xtc_atomic_store_i32(&g_rc_r_go, 1, xtc_mo_release);
	xtc_atomic_fetch_add_i32(&g_wr_done, 1, xtc_mo_relaxed);
}

static int
run_reclaim(uint64_t seed, int *out_uaf, int *out_freed, long *out_hash,
    uint64_t *out_state)
{
	xtc_exec_opts_t eo = { 0 };
	xtc_exec_t *e = NULL;
	int rc;

	g_rc_y_in = g_rc_y_go = g_rc_r_in = g_rc_r_go = g_rc_sync_go = 0;
	g_rc_x_freed = 0;
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);
	if (xtc_rcu_init() != XTC_OK)
		return -1;
	if ((g_rc_x = node_new(1)) == NULL)
		return -1;
	xtc_atomic_store_ptr(&g_ptr, g_rc_x, xtc_mo_release);
	eo.size = sizeof eo;
	eo.n_loops = N_LOOPS;
	if (xtc_exec_create(&eo, &e) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), rc_main, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), rc_reader, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), rc_syncer, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 3), rc_syncer, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 5000000);
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	*out_freed = g_rc_x_freed;
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	if (xtc_atomic_load_i32(&g_rd_done, xtc_mo_seq_cst) != 1 ||
	    xtc_atomic_load_i32(&g_wr_done, xtc_mo_seq_cst) != 3)
		rc = rc == XTC_OK ? XTC_E_INTERNAL : rc;
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	free(g_rc_x);
	return rc;
}

static int
check_reclaim(uint64_t seed)
{
	int uaf1 = 0, uaf2 = 0, fr1 = 0, fr2 = 0, rc;
	long h1 = 0, h2 = 0;
	uint64_t s1 = 0, s2 = 0;

	rc = run_reclaim(seed, &uaf1, &fr1, &h1, &s1);
	printf("rcu reclaim seed %llx: rc=%d uaf=%d x_freed=%d\n",
	    (unsigned long long)seed, rc, uaf1, fr1);
	if (uaf1 != 0) {
		printf("FAIL: reclaim: the reclaimer freed a node a reader "
		       "held (%d)\n",
		    uaf1);
		return 1;
	}
	if (rc != XTC_OK || fr1 != 1) {
		printf("FAIL: reclaim: run did not finish or X was never freed "
		       "(rc %d, freed %d)\n",
		    rc, fr1);
		return 1;
	}
	(void)run_reclaim(seed, &uaf2, &fr2, &h2, &s2);
	if (uaf1 != uaf2 || fr1 != fr2 || h1 != h2 || s1 != s2) {
		printf("FAIL: reclaim: did not replay (hash %ld/%ld)\n", h1,
		    h2);
		return 1;
	}
	return 0;
}

/*
 * Off a run, a simulator build has no reclaimer: xtc_rcu_retire_async is
 * a plain retire, freed by the calling thread's second synchronize.  A
 * reclaimer thread started here would still run during the next run and
 * read the wall clock there (REVIEW-rcusup2 B-S3).
 */
static pthread_t g_or_thread;
static int g_or_freed, g_or_wrong;

static void
or_free(void *p)
{
	if (!pthread_equal(pthread_self(), g_or_thread))
		g_or_wrong = 1;
	g_or_freed++;
	free(p);
}

static int
check_offrun(void)
{
	void *p = malloc(16);

	if (p == NULL || xtc_rcu_init() != XTC_OK)
		return 1;
	g_or_thread = pthread_self();
	g_or_freed = g_or_wrong = 0;
	if (xtc_rcu_retire_async(p, or_free) != XTC_OK)
		return 1;
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	printf("rcu offrun: freed=%d on another thread=%d\n", g_or_freed,
	    g_or_wrong);
	xtc_rcu_fini();
	if (g_or_freed != 1 || g_or_wrong) {
		printf("FAIL: offrun: retire_async off a run was not a plain "
		       "retire (freed %d, on another thread %d)\n",
		    g_or_freed, g_or_wrong);
		return 1;
	}
	return 0;
}

/*
 * Dead phase: a reader fiber is killed (xtc_exit_pid) while it sleeps
 * inside its read side, and another exits (xtc_exit_self) inside one.
 * Neither runs its read_unlock: a kill or an exit unwinds past it.  A
 * writer then synchronizes and must return: a fiber that can never run
 * again holds no grace period open (plant 141, RCU_DEAD_KEEP: it keeps
 * its slot and the writer waits forever, so the run never quiesces).
 */
static xtc_pid_t g_dd_victim;
static int g_dd_in, g_dd_synced;

static void
dd_sleeper(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_fetch_add_i32(&g_dd_in, 1, xtc_mo_release);
	for (;;)
		(void)xtc_proc_sleep(1000LL * 1000 * 1000);
}

static void
dd_exiter(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_fetch_add_i32(&g_dd_in, 1, xtc_mo_release);
	(void)xtc_exit_self(0);
}

static void
dd_killer(void *arg)
{
	(void)arg;
	while (xtc_atomic_load_i32(&g_dd_in, xtc_mo_acquire) < 2)
		xtc_yield();
	(void)xtc_exit_pid(g_dd_victim, 9);
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_atomic_store_i32(&g_dd_synced, 1, xtc_mo_release);
	rcu_fold((long)xtc_rcu_current_epoch());
}

static int
run_dead(uint64_t seed, int *out_synced, long *out_hash, uint64_t *out_state)
{
	xtc_exec_opts_t eo = { 0 };
	xtc_exec_t *e = NULL;
	int rc;

	g_dd_in = g_dd_synced = 0;
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);
	if (xtc_rcu_init() != XTC_OK)
		return -1;
	eo.size = sizeof eo;
	eo.n_loops = N_LOOPS;
	if (xtc_exec_create(&eo, &e) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), dd_sleeper, NULL, NULL,
	    &g_dd_victim);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), dd_exiter, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), dd_killer, NULL, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 200000);
	*out_synced = g_dd_synced;
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	return rc;
}

static int
check_dead(uint64_t seed)
{
	int sy1 = 0, sy2 = 0, rc;
	long h1 = 0, h2 = 0;
	uint64_t s1 = 0, s2 = 0;

	rc = run_dead(seed, &sy1, &h1, &s1);
	printf("rcu dead seed %llx: rc=%d synced=%d\n",
	    (unsigned long long)seed, rc, sy1);
	if (rc != XTC_OK || !sy1) {
		printf("FAIL: dead: a killed reader held a grace period open "
		       "(rc %d)\n",
		    rc);
		return 1;
	}
	(void)run_dead(seed, &sy2, &h2, &s2);
	if (sy1 != sy2 || h1 != h2 || s1 != s2) {
		printf("FAIL: dead: did not replay (hash %ld/%ld)\n", h1, h2);
		return 1;
	}
	return 0;
}

/*
 * Thread phase: a plain thread beside the run (a device worker, the
 * pattern xtc_sim_external_complete serves) calls xtc_rcu_synchronize
 * while a fiber of the run holds its read side across 100 virtual
 * milliseconds.  The synchronize must not park: its deadline was the
 * wall clock, which the determinism guard refuses, so every such run
 * failed (REVIEW-rcusup2 A-S1).  Count-only mode, so a violation fails
 * the run instead of aborting the test.
 */
static int g_th_in, g_th_synced;

static void
th_reader(void *arg)
{
	int i;

	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_th_in, 1, xtc_mo_seq_cst);
	for (i = 0; i < 100; i++)
		(void)xtc_proc_sleep(1000LL * 1000);
	xtc_rcu_read_unlock();
}

static void *
th_device(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_th_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_synchronize();
	xtc_atomic_store_i32(&g_th_synced, 1, xtc_mo_seq_cst);
	return NULL;
}

static int
check_thread(uint64_t seed)
{
	xtc_exec_opts_t eo = { 0 };
	xtc_exec_t *e = NULL;
	pthread_t th;
	int rc, nd;

	g_th_in = g_th_synced = 0;
	if (xtc_rcu_init() != XTC_OK)
		return 1;
	eo.size = sizeof eo;
	eo.n_loops = 1;
	if (xtc_exec_create(&eo, &e) != XTC_OK)
		return 1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), th_reader, NULL, NULL, NULL);
	if (pthread_create(&th, NULL, th_device, NULL) != 0)
		return 1;
	xtc_sim_strict(0);
	rc = xtc_sim_exec_run(e, seed, 5000000);
	nd = xtc_sim_nondeterminism_count();
	xtc_sim_strict(1);
	pthread_join(th, NULL);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	printf("rcu thread seed %llx: rc=%d nondeterminism=%d synced=%d\n",
	    (unsigned long long)seed, rc, nd, g_th_synced);
	if (rc != XTC_OK || nd != 0 || !g_th_synced) {
		printf("FAIL: thread: a plain thread's synchronize during a "
		       "run read the wall clock (rc %d, %d hits)\n",
		    rc, nd);
		return 1;
	}
	return 0;
}

/*
 * DOMAIN phase: the feature itself, under DST (davros report 21.8 point 3).
 * Two domains, A and B, each with its own protected pointer, its own reader
 * and its own writer, and the two invariants a domain exists for:
 *
 *   COST (what davros asked for): a grace period of B must not wait for a
 *   reader of A.  B's writer synchronizes while A's reader holds a LONG read
 *   side -- long in virtual time, DM_HOLD sleeps of a virtual millisecond --
 *   and the cost is measured as the VIRTUAL TIME B's slowest synchronize
 *   took (g_dm_b_wait_ns, from xtc_clock_mono, which the simulator
 *   virtualizes).  With domains it is a fraction of a millisecond; sharing
 *   one epoch it is the remainder of A's hold, milliseconds.
 *
 *   Counting B's completed ROUNDS does not measure this, and the first
 *   version of this phase made that mistake: under the cooperative
 *   scheduler a writer that waits for the wrong domain's reader still
 *   finishes every round, just later in virtual time, so the count read 6
 *   of 6 with plant 180 active and the cost check never fired.  Virtual
 *   time is the quantity that actually moves, and it is deterministic and
 *   replayable, which wall-clock time would not be.
 *
 *   SAFETY: a grace period of A must still wait for A's own reader, and a
 *   record retired in a domain must be freed only by that domain's periods.
 *   Both show up as the usual g_uaf: A's reader re-reads its node's sentinel
 *   after every yield, so anything freed under it is seen.
 *
 * The plants this phase is the catcher for: 180 (synchronize scans the
 * default domain's registry -- breaks COST one way and SAFETY the other),
 * 181 (the reclaimer frees a batch on another domain's period), 182 (the
 * slot lookup ignores the domain, so the two overlapping read sides share a
 * slot).  183 is the fork handler's and is caught by test_rcu /fork_domain,
 * which forks; a sim run does not.
 *
 * Both domains' writers use retire_async as well as retire, so the
 * reclaimer fiber's ROTATION is on the path the replay check covers: its
 * order is by domain array index, so two runs of one seed must reclaim
 * identically.
 */
#define DM_RD_ITERS 6
#define DM_WR_ITERS 6
#define DM_HOLD     8

static xtc_rcu_domain_t *g_dm_a, *g_dm_b;
static struct node *g_dm_ptr_a, *g_dm_ptr_b;
static int g_dm_a_in;      /* A's reader is inside its long read side */
static int g_dm_b_rounds;  /* grace periods B's writer completed */
/* The longest VIRTUAL time one of B's synchronizes took, in ns: the cost
 * invariant.  Only B's writer touches it, so a plain store is enough. */
static int64_t g_dm_b_wait_ns;
static int g_dm_rd_done, g_dm_wr_done;

/* A's reader: a LONG read side, held across DM_HOLD virtual milliseconds,
 * re-reading its node so anything freed under it is seen. */
static void
dm_reader_a(void *arg)
{
	int it, i;

	(void)arg;
	for (it = 0; it < DM_RD_ITERS; it++) {
		struct node *n;
		uint64_t s0, g0;

		xtc_rcu_domain_read_lock(g_dm_a);
		n = xtc_atomic_load_ptr(&g_dm_ptr_a, xtc_mo_acquire);
		if (n == NULL) {
			xtc_rcu_domain_read_unlock(g_dm_a);
			xtc_yield();
			continue;
		}
		s0 = xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire);
		g0 = n->gen;
		if (s0 != NODE_LIVE_MAGIC)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		xtc_atomic_store_i32(&g_dm_a_in, 1, xtc_mo_seq_cst);
		/* The long hold: B's writer must get through its work while
		 * this is open, and A's must not. */
		for (i = 0; i < DM_HOLD; i++) {
			(void)xtc_proc_sleep(1000LL * 1000);
			if (xtc_atomic_load_u64(&n->sentinel,
			        xtc_mo_acquire) != NODE_LIVE_MAGIC ||
			    n->gen != g0)
				xtc_atomic_fetch_add_i32(&g_uaf, 1,
				    xtc_mo_relaxed);
		}
		rcu_fold((long)g0);
		xtc_rcu_domain_read_unlock(g_dm_a);
		xtc_atomic_store_i32(&g_dm_a_in, 0, xtc_mo_seq_cst);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_dm_rd_done, 1, xtc_mo_relaxed);
}

/* B's reader: ordinary short read sides on B. */
static void
dm_reader_b(void *arg)
{
	int it;

	(void)arg;
	for (it = 0; it < DM_RD_ITERS; it++) {
		struct node *n;
		uint64_t s0, g0;

		xtc_rcu_domain_read_lock(g_dm_b);
		n = xtc_atomic_load_ptr(&g_dm_ptr_b, xtc_mo_acquire);
		if (n == NULL) {
			xtc_rcu_domain_read_unlock(g_dm_b);
			xtc_yield();
			continue;
		}
		s0 = xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire);
		g0 = n->gen;
		if (s0 != NODE_LIVE_MAGIC)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		xtc_yield();
		if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
		        NODE_LIVE_MAGIC || n->gen != g0)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		rcu_fold((long)(g0 * 3));
		xtc_rcu_domain_read_unlock(g_dm_b);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_dm_rd_done, 1, xtc_mo_relaxed);
}

/*
 * The OVERLAP reader: one fiber inside read sides on BOTH domains at once,
 * which is what the per-(reader, domain) slot exists for.  With one slot
 * shared between the domains (plant 182) the inner read side publishes into
 * a slot on the OUTER domain's registry, so the inner domain's grace period
 * sees no reader and frees under it, and the inner unlock clears a nesting
 * that is not its own.
 *
 * It takes A as the outer and B as the inner, holds both across a yield and
 * a virtual millisecond, then checks BOTH nodes are still live -- so either
 * domain freeing under it is caught.
 */
static void
dm_reader_both(void *arg)
{
	int it;

	(void)arg;
	for (it = 0; it < DM_RD_ITERS; it++) {
		struct node *na, *nb;
		uint64_t sa, sb, ga, gb;

		xtc_rcu_domain_read_lock(g_dm_a);	/* outer */
		na = xtc_atomic_load_ptr(&g_dm_ptr_a, xtc_mo_acquire);
		xtc_rcu_domain_read_lock(g_dm_b);	/* inner, other domain */
		nb = xtc_atomic_load_ptr(&g_dm_ptr_b, xtc_mo_acquire);
		if (na == NULL || nb == NULL) {
			xtc_rcu_domain_read_unlock(g_dm_b);
			xtc_rcu_domain_read_unlock(g_dm_a);
			xtc_yield();
			continue;
		}
		sa = xtc_atomic_load_u64(&na->sentinel, xtc_mo_acquire);
		sb = xtc_atomic_load_u64(&nb->sentinel, xtc_mo_acquire);
		ga = na->gen;
		gb = nb->gen;
		if (sa != NODE_LIVE_MAGIC || sb != NODE_LIVE_MAGIC)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		/* Hold both across a yield AND a virtual millisecond, so a
		 * writer on either domain runs a whole grace period here. */
		xtc_yield();
		(void)xtc_proc_sleep(1000LL * 1000);
		if (xtc_atomic_load_u64(&na->sentinel, xtc_mo_acquire) !=
		        NODE_LIVE_MAGIC || na->gen != ga ||
		    xtc_atomic_load_u64(&nb->sentinel, xtc_mo_acquire) !=
		        NODE_LIVE_MAGIC || nb->gen != gb)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		rcu_fold((long)(ga * 5 + gb));
		/* The INNER one first: a shared slot's damage shows here,
		 * because this unlock would clear the outer read side too. */
		xtc_rcu_domain_read_unlock(g_dm_b);
		/* With the outer read side still open, A's writer must not
		 * free na.  One more yield to give it the chance. */
		xtc_yield();
		if (xtc_atomic_load_u64(&na->sentinel, xtc_mo_acquire) !=
		        NODE_LIVE_MAGIC || na->gen != ga)
			xtc_atomic_fetch_add_i32(&g_uaf, 1, xtc_mo_relaxed);
		xtc_rcu_domain_read_unlock(g_dm_a);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_dm_rd_done, 1, xtc_mo_relaxed);
}

/* A writer on one domain: swap, retire (half of them asynchronously, so the
 * reclaimer's rotation is covered), synchronize THAT domain. */
static void
dm_writer(void *arg)
{
	int which = (int)(intptr_t)arg;
	xtc_rcu_domain_t *d = which ? g_dm_b : g_dm_a;
	struct node **slot = which ? &g_dm_ptr_b : &g_dm_ptr_a;
	int it;

	/* B's writer waits until A's reader is inside its long read side,
	 * so the COST invariant is measured against a real overlap. */
	if (which)
		while (!xtc_atomic_load_i32(&g_dm_a_in, xtc_mo_seq_cst))
			xtc_yield();

	for (it = 0; it < DM_WR_ITERS; it++) {
		struct node *old, *nu;
		uint64_t g;
		int64_t t0, dt;

		old = xtc_atomic_load_ptr(slot, xtc_mo_acquire);
		g = (old ? old->gen : 0) + 1;
		if ((nu = node_new(g)) == NULL)
			break;
		old = xtc_atomic_exchange_ptr(slot, nu, xtc_mo_acq_rel);
		if (old != NULL && (it & 1) != 0)
			(void)xtc_rcu_domain_retire_async(d, old, node_free);
		else if (old != NULL)
			xtc_rcu_domain_retire(d, old, node_free);
		/* The virtual time THIS domain's grace period took.  For B
		 * that is the cost invariant; A's is expected to be long. */
		t0 = xtc_clock_mono();
		xtc_rcu_domain_synchronize(d);
		dt = xtc_clock_mono() - t0;
		if (which) {
			if (dt > g_dm_b_wait_ns)
				g_dm_b_wait_ns = dt;
			xtc_atomic_fetch_add_i32(&g_dm_b_rounds, 1,
			    xtc_mo_relaxed);
		}
		rcu_fold((long)(g * 11 + which));
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_dm_wr_done, 1, xtc_mo_relaxed);
}

static int
run_domain(uint64_t seed, int *out_b_rounds, int64_t *out_b_wait,
    int *out_uaf, int *out_rd, int *out_wr, long *out_hash,
    uint64_t *out_state)
{
	xtc_exec_opts_t eo = { 0 };
	xtc_exec_t *e = NULL;
	struct node *last;
	int i, rc;

	xtc_atomic_store_ptr(&g_dm_ptr_a, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_ptr(&g_dm_ptr_b, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dm_a_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dm_b_rounds, 0, xtc_mo_seq_cst);
	g_dm_b_wait_ns = 0;
	xtc_atomic_store_i32(&g_dm_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dm_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	if (xtc_rcu_init() != XTC_OK)
		return -1;
	g_dm_a = g_dm_b = NULL;
	if (xtc_rcu_domain_create(&g_dm_a) != XTC_OK ||
	    xtc_rcu_domain_create(&g_dm_b) != XTC_OK) {
		xtc_rcu_fini();
		return -1;
	}
	xtc_atomic_store_ptr(&g_dm_ptr_a, node_new(1), xtc_mo_release);
	xtc_atomic_store_ptr(&g_dm_ptr_b, node_new(1), xtc_mo_release);
	eo.size = sizeof eo;
	eo.n_loops = N_LOOPS;
	if (xtc_exec_create(&eo, &e) != XTC_OK) {
		(void)xtc_rcu_domain_destroy(g_dm_a);
		(void)xtc_rcu_domain_destroy(g_dm_b);
		xtc_rcu_fini();
		return -1;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), dm_reader_a, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), dm_reader_b, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), dm_reader_both, NULL, NULL,
	    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 2), dm_writer,
	    (void *)(intptr_t)0, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 3), dm_writer,
	    (void *)(intptr_t)1, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	/* Drain both domains off the fiber, as the other phases do. */
	last = xtc_atomic_exchange_ptr(&g_dm_ptr_a, NULL, xtc_mo_acq_rel);
	if (last != NULL)
		xtc_rcu_domain_retire(g_dm_a, last, node_free);
	last = xtc_atomic_exchange_ptr(&g_dm_ptr_b, NULL, xtc_mo_acq_rel);
	if (last != NULL)
		xtc_rcu_domain_retire(g_dm_b, last, node_free);
	for (i = 0; i < 4; i++) {
		xtc_rcu_domain_synchronize(g_dm_a);
		xtc_rcu_domain_synchronize(g_dm_b);
	}
	*out_b_rounds = xtc_atomic_load_i32(&g_dm_b_rounds, xtc_mo_seq_cst);
	*out_b_wait = g_dm_b_wait_ns;
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	*out_rd = xtc_atomic_load_i32(&g_dm_rd_done, xtc_mo_seq_cst);
	*out_wr = xtc_atomic_load_i32(&g_dm_wr_done, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	*out_state = xtc_sim_state_hash(e);
	/* Every node retired in either domain must have been reclaimed. */
	if (xtc_atomic_load_i32(&g_freed, xtc_mo_seq_cst) !=
	    xtc_atomic_load_i32(&g_alloc, xtc_mo_seq_cst))
		*out_uaf += 1000;
	xtc_exec_destroy(e);
	/* destroy drains, so it must succeed: nothing is left pending and
	 * no read side is open by now. */
	if (xtc_rcu_domain_destroy(g_dm_a) != XTC_OK ||
	    xtc_rcu_domain_destroy(g_dm_b) != XTC_OK)
		*out_uaf += 2000;
	g_dm_a = g_dm_b = NULL;
	xtc_rcu_fini();
	return rc;
}

static int
check_domain(uint64_t seed)
{
	int b1 = 0, b2 = 0, u1 = 0, u2 = 0, rd1 = 0, rd2 = 0, wr1 = 0, wr2 = 0;
	int64_t w1 = 0, w2 = 0;
	long h1 = 0, h2 = 0;
	uint64_t s1 = 0, s2 = 0;
	int rc;

	rc = run_domain(seed, &b1, &w1, &u1, &rd1, &wr1, &h1, &s1);
	printf("rcu domain seed %llx: rc=%d b_rounds=%d b_wait=%lldus uaf=%d "
	    "rd=%d wr=%d\n", (unsigned long long)seed, rc, b1,
	    (long long)(w1 / 1000), u1, rd1, wr1);
	if (rc != XTC_OK) {
		printf("FAIL: domain: did not reach quiescence (rc %d) -- a "
		       "grace period waited for a reader of another domain, or "
		       "a fork child dropped a domain's kept slot\n", rc);
		return 1;
	}
	/* SAFETY. */
	if (u1 != 0) {
		printf("FAIL: domain: reader observed a FREED/TORN node %d "
		       "time(s)%s\n", u1,
		    u1 >= 1000 ? " (or a retired node was never reclaimed)" : "");
		return 1;
	}
	/*
	 * COST, the invariant the feature IS: B's worst grace period, in
	 * VIRTUAL time, is not the remainder of A's hold.  A's reader holds
	 * DM_HOLD virtual milliseconds, so sharing one epoch puts B's
	 * synchronize into the milliseconds; with its own domain B waits only
	 * for its own short readers.  The bar is a quarter of A's hold, which
	 * is far above what B needs (measured: 1-2 ms of its own readers'
	 * yields against A's 8 ms hold) and far below what sharing costs.
	 */
	if (w1 > (int64_t)DM_HOLD * 1000 * 1000 / 4) {
		printf("FAIL: domain: domain B's grace period waited for "
		       "domain A's reader (%lldus, bar %lldus)\n",
		    (long long)(w1 / 1000),
		    (long long)((int64_t)DM_HOLD * 1000 / 4));
		return 1;
	}
	if (b1 != DM_WR_ITERS) {
		printf("FAIL: domain: domain B's writer did not finish "
		       "(%d of %d rounds)\n", b1, DM_WR_ITERS);
		return 1;
	}
	if (rd1 != 3 || wr1 != 2) {
		printf("FAIL: domain: not all fibers finished (rd=%d/3 "
		       "wr=%d/2)\n", rd1, wr1);
		return 1;
	}
	/* And it replays: the reclaimer's rotation is by domain index, not
	 * by pointer value, so one seed reclaims identically twice -- and
	 * B's measured wait is virtual time, so it replays exactly too. */
	(void)run_domain(seed, &b2, &w2, &u2, &rd2, &wr2, &h2, &s2);
	if (b1 != b2 || w1 != w2 || u1 != u2 || h1 != h2 || s1 != s2) {
		printf("FAIL: domain: did not replay (b_rounds %d/%d, "
		       "b_wait %lld/%lld, hash %ld/%ld, "
		       "state %016llx/%016llx)\n", b1, b2,
		    (long long)w1, (long long)w2, h1, h2,
		    (unsigned long long)s1, (unsigned long long)s2);
		return 1;
	}
	return 0;
}

static int
run_rcu(uint64_t seed, int *out_rd, int *out_wr, int *out_uaf,
    int *out_alloc, int *out_freed, long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	struct node *seed_node, *last;
	int i, rc, next = 0;

	xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_uaf, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rd_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	if (xtc_rcu_init() != XTC_OK) return -1;
	seed_node = node_new(1);
	if (seed_node == NULL) { xtc_rcu_fini(); return -1; }
	xtc_atomic_store_ptr(&g_ptr, seed_node, xtc_mo_release);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) {
		free(seed_node); xtc_rcu_fini(); return -1;
	}
	for (i = 0; i < RCU_WRITERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(next++ %
		    N_LOOPS)), rcu_writer, (void *)(intptr_t)i, NULL, NULL);
	for (i = 0; i < RCU_READERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(next++ %
		    N_LOOPS)), rcu_reader, (void *)(intptr_t)i, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	/* Drain: retire the last published node and flush all buckets so
	 * every retired node is reclaimed.  Off a fiber here (the sim run
	 * has returned), so synchronize takes the plain thread path. */
	last = xtc_atomic_load_ptr(&g_ptr, xtc_mo_acquire);
	if (last != NULL) {
		xtc_atomic_store_ptr(&g_ptr, NULL, xtc_mo_release);
		xtc_rcu_retire(last, node_free);
	}
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();

	*out_rd = xtc_atomic_load_i32(&g_rd_done, xtc_mo_seq_cst);
	*out_wr = xtc_atomic_load_i32(&g_wr_done, xtc_mo_seq_cst);
	*out_uaf = xtc_atomic_load_i32(&g_uaf, xtc_mo_seq_cst);
	*out_alloc = xtc_atomic_load_i32(&g_alloc, xtc_mo_seq_cst);
	*out_freed = xtc_atomic_load_i32(&g_freed, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_exec_destroy(e);
	xtc_rcu_fini();
	return rc;
}

int
main(void)
{
	int rc;

	/* Bound memory so a reclamation bug (unbounded retire) cannot OOM
	 * the box -- 512 MiB is far more than this tiny workload needs.
	 * Skipped under ASan: the sanitizer reserves a huge shadow VA
	 * region, so an RLIMIT_AS cap would make it abort at startup; a
	 * leak/OOM there is caught by the sanitizer's own detector. */
#if !defined(__SANITIZE_ADDRESS__)
# if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#   define XTC_RCU_TEST_ASAN 1
#  endif
# endif
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(XTC_RCU_TEST_ASAN)
	{
		struct rlimit rl;
		if (getrlimit(RLIMIT_AS, &rl) == 0) {
			rlim_t cap = (rlim_t)512 * 1024 * 1024;
			if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > cap) {
				rl.rlim_cur = cap;
				(void)setrlimit(RLIMIT_AS, &rl);
			}
		}
	}
#endif

	{
		int rd1 = 0, wr1 = 0, uaf1 = 0, al1 = 0, fr1 = 0;
		int rd2 = 0, wr2 = 0, uaf2 = 0, al2 = 0, fr2 = 0;
		int rd3 = 0, wr3 = 0, uaf3 = 0, al3 = 0, fr3 = 0;
		long h1 = 0, h2 = 0, h3 = 0;
		uint64_t s1 = 0, s2 = 0, s3 = 0;

		rc = run_rcu(0x5C0FF, &rd1, &wr1, &uaf1, &al1, &fr1, &h1, &s1);
		if (rc != XTC_OK) {
			printf("FAIL: rcu run rc=%d (synchronize hang?)\n", rc);
			return 1;
		}
		(void)run_rcu(0x5C0FF, &rd2, &wr2, &uaf2, &al2, &fr2, &h2, &s2);
		rc = run_rcu(0xB1DE7, &rd3, &wr3, &uaf3, &al3, &fr3, &h3, &s3);
		if (rc != XTC_OK) {
			printf("FAIL: rcu diff-seed rc=%d\n", rc);
			return 1;
		}

		printf("rcu   run1: rd=%d wr=%d uaf=%d alloc=%d freed=%d "
		    "hash=%ld state=%016llx\n", rd1, wr1, uaf1, al1, fr1, h1,
		    (unsigned long long)s1);

		if (rd1 != RCU_READERS || wr1 != RCU_WRITERS) {
			printf("FAIL: not all fibers finished (rd=%d/%d "
			    "wr=%d/%d)\n", rd1, RCU_READERS, wr1, RCU_WRITERS);
			return 1;
		}
		/* THE data-integrity assertion: no reader ever saw a freed
		 * or torn node. */
		if (uaf1 != 0) {
			printf("FAIL: reader observed a FREED/TORN node %d "
			    "time(s) -- RCU freed a node a reader held\n",
			    uaf1);
			return 1;
		}
		/* Every allocated node must be reclaimed by the end drain
		 * (g_ptr was retired + flushed, so freed == alloc). */
		if (fr1 != al1) {
			printf("FAIL: retired nodes not all reclaimed "
			    "(freed=%d alloc=%d) -- leak or lost retire\n",
			    fr1, al1);
			return 1;
		}
		if (rd1 != rd2 || wr1 != wr2 || uaf1 != uaf2 || al1 != al2 ||
		    fr1 != fr2 || h1 != h2 || s1 != s2) {
			printf("FAIL: rcu did not replay (hash %ld/%ld "
			    "state %016llx/%016llx alloc %d/%d freed %d/%d)\n",
			    h1, h2, (unsigned long long)s1,
			    (unsigned long long)s2, al1, al2, fr1, fr2);
			return 1;
		}
		if (rd3 != RCU_READERS || wr3 != RCU_WRITERS || uaf3 != 0 ||
		    fr3 != al3) {
			printf("FAIL: rcu diff-seed inconsistent (rd=%d wr=%d "
			    "uaf=%d freed=%d alloc=%d)\n", rd3, wr3, uaf3, fr3,
			    al3);
			return 1;
		}
	}

	if (check_reinit(0x5C0FF) != 0 || check_reinit(0xB1DE7) != 0)
		return 1;
	if (check_oom(0x5C0FF) != 0 || check_oom(0xB1DE7) != 0)
		return 1;
	if (check_timed_reader(0x5C0FF) != 0 ||
	    check_timed_reader(0xB1DE7) != 0)
		return 1;
	if (check_cw(0x5C0FF, 0) != 0 || check_cw(0xB1DE7, 0) != 0 ||
	    check_cw(0x5C0FF, 1) != 0 || check_cw(0xB1DE7, 1) != 0)
		return 1;
	if (check_sleep(0x5C0FF) != 0 || check_sleep(0xB1DE7) != 0)
		return 1;
	if (check_reclaim(0x5C0FF) != 0 || check_reclaim(0xB1DE7) != 0)
		return 1;
	if (check_offrun() != 0)
		return 1;
	if (check_dead(0x5C0FF) != 0 || check_dead(0xB1DE7) != 0)
		return 1;
	if (check_thread(0x5C0FF) != 0 || check_thread(0xB1DE7) != 0)
		return 1;
	if (check_domain(0x5C0FF) != 0 || check_domain(0xB1DE7) != 0)
		return 1;

	printf(
	    "OK: rcu under DST -- per-fiber reader slot keeps read-sides "
	    "isolated (no reader saw a freed node), cooperative-yield "
	    "synchronize drains without hanging, every retired node "
	    "reclaimed, fibers that live through xtc_rcu_fini stay "
	    "visible, nothing freed under a reader out of memory, concurrent "
	    "writers advance the epoch once each and free nothing early, a "
	    "reader asleep in its read side wakes, the retire_async reclaimer "
	    "waits out its own grace period, a reader killed inside its read "
	    "side holds nothing open, a plain thread's synchronize during a "
	    "run stays off the wall clock, a grace period of one domain "
	    "neither waits for nor frees under another domain's reader; "
	    "replayed byte-identically and a different seed "
	    "reorders but stays consistent\n");
	return 0;
}
