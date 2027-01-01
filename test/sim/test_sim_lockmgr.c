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
#include "xtc_async.h"
#include "xtc_lockmgr.h"
#include "xtc_sim.h"

/*
 * DST coverage of the heavyweight lock manager (src/ptc/lock_mgr.c).
 * Under contention a waiter that runs inside a fiber (a proc on a loop)
 * PARKS -- it arms a waker, drops the partition lock, and yields to the
 * loop -- instead of blocking the OS thread on the condvar.  A release
 * (or the deadlock detector's abort) re-grants the entry and wakes the
 * waker.  This is the same fiber-park discipline xtc_amutex uses, so the
 * seeded scheduler exercises the lost-wakeup / stuck-waiter / mis-grant
 * interleavings a threaded lock manager hides.
 *
 * Two workloads, both across N loops under the deterministic scheduler:
 *
 *   contend: N procs, each with its own locker id, acquire a lock on one
 *            of a small set of objects (a mix of S and X modes so
 *            waiters actually queue and get granted on release), hold it
 *            across a yield, then release.  Every acquire uses a POSITIVE
 *            timeout so a conflict PARKS the fiber in the wait loop.
 *            Invariants: the run reaches quiescence (rc == XTC_OK, no
 *            hang), every acquire/release pair completes, and the run
 *            replays identically from the seed (both an app-level
 *            acquire-order hash and the engine state hash match).
 *
 *   deadlock: two procs form a classic cycle -- A holds X on obj1 and
 *             waits X on obj2; B holds X on obj2 and waits X on obj1.
 *             With DETECT_ON_BLOCK the detector runs synchronously when
 *             the second waiter parks; exactly one victim is aborted
 *             with XTC_E_DEADLK, deterministically across replays.
 */

#define N_LOOPS   4
#define N_WORK    24
#define N_OBJS    4

/* ---- contention workload ---- */
static xtc_lockmgr_t *g_mgr;
static int g_done;
static int g_pairs;           /* completed acquire+release pairs */
static uint64_t g_order_hash; /* order-sensitive app hash */

struct work_arg {
	int      id;
	uint64_t obj;
	int      mode;
};
static struct work_arg g_args[N_WORK];

static void
mix_hash(uint64_t v)
{
	/* Fold into a running hash under a CAS loop so the fold itself is
	 * deterministic regardless of the (deterministic) interleaving. */
	uint_fast64_t cur, nxt;
	do {
		cur = xtc_atomic_load_u64(&g_order_hash, xtc_mo_relaxed);
		nxt = (cur ^ v) * 1099511628211ULL;
		nxt ^= nxt >> 29;
	} while (!xtc_atomic_cas_weak_u64(&g_order_hash, &cur, nxt,
	    xtc_mo_relaxed, xtc_mo_relaxed));
}

static void
contend_worker(void *arg)
{
	struct work_arg *w = arg;
	xtc_locker_t id = 0;
	int rc;

	if (xtc_lockmgr_id(g_mgr, &id) != XTC_OK) {
		xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_relaxed);
		return;
	}

	/* Positive timeout: a conflict parks the fiber in the wait loop,
	 * a release re-grants us.  1s of virtual time is ample -- the
	 * critical sections are a single yield. */
	rc = xtc_lock_get(g_mgr, id, &w->obj, sizeof w->obj,
	    (xtc_lock_mode_t)w->mode, 1000000000LL);
	if (rc == XTC_OK) {
		/* Record grant order (app-visible, order-sensitive). */
		mix_hash(((uint64_t)w->id << 8) ^ w->obj ^
		    ((uint64_t)w->mode << 32));
		/* Hold across a yield so waiters queue behind us. */
		xtc_yield();
		(void)xtc_lock_put(g_mgr, id, &w->obj, sizeof w->obj);
		xtc_atomic_fetch_add_i32(&g_pairs, 1, xtc_mo_relaxed);
	}
	(void)xtc_lockmgr_id_free(g_mgr, id);
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_relaxed);
}

static int
run_contend(uint64_t seed, int *out_done, int *out_pairs,
    uint64_t *out_order, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, rc;

	/* ON_BLOCK detection: synchronous, no background thread (which
	 * cannot run on the single sim thread). */
	opts.detect_mode = XTC_LOCK_DETECT_ON_BLOCK;
	opts.n_partitions = 8;

	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pairs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_u64(&g_order_hash, 1469598103934665603ULL,
	    xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_lockmgr_create(&opts, &g_mgr) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < N_WORK; i++) {
		xtc_loop_t *l = xtc_exec_loop(e, (unsigned)(i % N_LOOPS));
		g_args[i].id = i;
		g_args[i].obj = (uint64_t)(i % N_OBJS);
		/* Every 3rd worker takes X (exclusive), rest take S (shared):
		 * S waiters coalesce, an X in the middle forces queuing. */
		g_args[i].mode = (i % 3 == 0) ? XTC_LOCK_X : XTC_LOCK_S;
		(void)xtc_proc_spawn(l, contend_worker, &g_args[i], NULL, NULL);
	}
	rc = xtc_sim_exec_run(e, seed, 5000000);
	*out_done = xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst);
	*out_pairs = xtc_atomic_load_i32(&g_pairs, xtc_mo_seq_cst);
	*out_order =
	    (uint64_t)xtc_atomic_load_u64(&g_order_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_mgr);
	g_mgr = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ---- deadlock workload ---- */
static xtc_lockmgr_t *g_dl_mgr;
static int g_dl_ready;  /* both hold their first lock */
static int g_dl_ok;     /* acquired both -> would-be no-deadlock */
static int g_dl_deadlk; /* got XTC_E_DEADLK */
static int g_dl_done;

static const uint64_t  g_obj1 = 0x1111;
static const uint64_t  g_obj2 = 0x2222;

struct dl_arg { int which; };          /* 0 = A (1 then 2), 1 = B (2 then 1) */
static struct dl_arg g_dl_a = { 0 };
static struct dl_arg g_dl_b = { 1 };

static void
dl_worker(void *arg)
{
	struct dl_arg *d = arg;
	const uint64_t *first = d->which == 0 ? &g_obj1 : &g_obj2;
	const uint64_t *second = d->which == 0 ? &g_obj2 : &g_obj1;
	xtc_locker_t id = 0;
	int rc, spins;

	if (xtc_lockmgr_id(g_dl_mgr, &id) != XTC_OK) {
		xtc_atomic_fetch_add_i32(&g_dl_done, 1, xtc_mo_relaxed);
		return;
	}
	/* Take the first lock (uncontended -> immediate). */
	rc = xtc_lock_get(g_dl_mgr, id, first, sizeof *first, XTC_LOCK_X, -1);
	if (rc != XTC_OK) goto out;

	/* Wait until BOTH procs hold their first lock, so the second
	 * acquire is guaranteed to conflict and form the cycle.  Bounded
	 * spin-with-yield so a lost peer cannot hang the sim. */
	xtc_atomic_fetch_add_i32(&g_dl_ready, 1, xtc_mo_relaxed);
	for (spins = 0; spins < 100000 &&
	     xtc_atomic_load_i32(&g_dl_ready, xtc_mo_relaxed) < 2;
	     spins++)
		xtc_yield();

	/* Cross-acquire: A wants obj2 (held by B), B wants obj1 (held by A).
	 * A positive timeout still parks the fiber; the detector aborts one
	 * victim.  Forever (-1) would also work under ON_BLOCK detection. */
	rc = xtc_lock_get(g_dl_mgr, id, second, sizeof *second, XTC_LOCK_X, -1);
	if (rc == XTC_E_DEADLK)
		xtc_atomic_fetch_add_i32(&g_dl_deadlk, 1, xtc_mo_relaxed);
	else if (rc == XTC_OK)
		xtc_atomic_fetch_add_i32(&g_dl_ok, 1, xtc_mo_relaxed);
out:
	(void)xtc_lock_release_all(g_dl_mgr, id);
	(void)xtc_lockmgr_id_free(g_dl_mgr, id);
	xtc_atomic_fetch_add_i32(&g_dl_done, 1, xtc_mo_relaxed);
}

static int
run_deadlock(uint64_t seed, int *out_done, int *out_deadlk, int *out_ok,
    uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int rc;

	opts.detect_mode = XTC_LOCK_DETECT_ON_BLOCK;
	opts.victim = XTC_LOCK_VICTIM_DEFAULT;   /* seeded under sim -> replays */
	opts.n_partitions = 8;

	xtc_atomic_store_i32(&g_dl_ready, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dl_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dl_deadlk, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dl_done, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e) != XTC_OK) return -1;
	if (xtc_lockmgr_create(&opts, &g_dl_mgr) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), dl_worker, &g_dl_a, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), dl_worker, &g_dl_b, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);
	*out_done = xtc_atomic_load_i32(&g_dl_done, xtc_mo_seq_cst);
	*out_deadlk = xtc_atomic_load_i32(&g_dl_deadlk, xtc_mo_seq_cst);
	*out_ok = xtc_atomic_load_i32(&g_dl_ok, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_dl_mgr);
	g_dl_mgr = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ---- aborted waiter: a release before it runs must not lose the lock ----
 *
 * H holds obj X; V waits for it.  A boss marks V failed (its wait is
 * aborted, V is woken but has not run) and releases H's lock in the same
 * turn, then asks for the now free lock with no wait, all before V runs.
 * Every seed varies only the schedule around that: the oracle is that
 * the boss gets the lock, V sees XTC_E_DEADLK, and the manager ends with
 * nothing held and nothing waiting.
 *
 * With `granted` the boss releases first, so the lock is granted to V,
 * and then marks V failed before V runs.  The oracle is the same: V has
 * not been told that it holds the lock, so it must not be.
 */
static xtc_lockmgr_t *g_ab_mgr;
static xtc_locker_t g_ab_h, g_ab_v, g_ab_n;
static int g_ab_vrc, g_ab_nrc, g_ab_granted;
static const uint64_t g_ab_obj = 0xAB0;

static void
ab_victim(void *arg)
{
	(void)arg;
	g_ab_vrc = xtc_lock_get(g_ab_mgr, g_ab_v, &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_X, -1);
	(void)xtc_lock_release_all(g_ab_mgr, g_ab_v);
}

static void
ab_boss(void *arg)
{
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_ab_mgr) < 1)
		(void)xtc_proc_sleep(100000);
	if (!g_ab_granted)
		(void)xtc_lockmgr_failchk(g_ab_mgr, g_ab_v);
	(void)xtc_lock_put(g_ab_mgr, g_ab_h, &g_ab_obj, sizeof g_ab_obj);
	if (g_ab_granted)
		(void)xtc_lockmgr_failchk(g_ab_mgr, g_ab_v);
	g_ab_nrc = xtc_lock_get(g_ab_mgr, g_ab_n, &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_X, 0);
	(void)xtc_lock_release_all(g_ab_mgr, g_ab_n);
}

/* Returns 1 iff the oracle held for this seed. */
static int
run_aborted(uint64_t seed, int granted, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int ok;

	opts.detect_mode = XTC_LOCK_DETECT_NONE;
	g_ab_vrc = g_ab_nrc = 1;
	g_ab_granted = granted;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &e) != XTC_OK)
		return 0;
	if (xtc_lockmgr_create(&opts, &g_ab_mgr) != XTC_OK ||
	    xtc_lockmgr_id(g_ab_mgr, &g_ab_h) != XTC_OK ||
	    xtc_lockmgr_id(g_ab_mgr, &g_ab_v) != XTC_OK ||
	    xtc_lockmgr_id(g_ab_mgr, &g_ab_n) != XTC_OK ||
	    xtc_lock_get(g_ab_mgr, g_ab_h, &g_ab_obj, sizeof g_ab_obj,
	    XTC_LOCK_X, 0) != XTC_OK) {
		xtc_exec_destroy(e);
		return 0;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), ab_victim, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), ab_boss, NULL, NULL, NULL);
	ok = xtc_sim_exec_run(e, seed, 5000000) == XTC_OK;
	ok = ok && g_ab_vrc == XTC_E_DEADLK && g_ab_nrc == XTC_OK &&
	    xtc_lockmgr_n_held(g_ab_mgr) == 0 &&
	    xtc_lockmgr_n_waiting(g_ab_mgr) == 0;
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_ab_mgr);
	g_ab_mgr = NULL;
	xtc_exec_destroy(e);
	return ok;
}

/* ---- a grant out of order must not strand a waiter ----
 *
 * A and B share the lock.  A asks for it exclusively, which waits for B
 * alone and goes to the head of the queue; X and S queue behind it.  When
 * B leaves, A can be granted.  The simulator may pass A over for a later
 * waiter (buggify lock.grant.skip_head), but X cannot be granted beside
 * A's shared lock and S is behind X, so then nobody is, and no release
 * is left to try again.  The oracle: every locker finishes.
 */
static xtc_lockmgr_t *g_po_mgr;
static xtc_locker_t g_po_l[4];
static int g_po_done;
static const uint64_t g_po_obj = 0xC0;

static void
po_worker(void *arg)
{
	static const xtc_lock_mode_t mode[4] = { XTC_LOCK_X, XTC_LOCK_NL,
		XTC_LOCK_X, XTC_LOCK_S };
	static const int turn[4] = { 0, 3, 1, 2 };
	int i = (int)(intptr_t)arg;

	while (xtc_lockmgr_n_waiting(g_po_mgr) < turn[i])
		(void)xtc_proc_sleep(1000);
	if (mode[i] == XTC_LOCK_NL ||
	    xtc_lock_get(g_po_mgr, g_po_l[i], &g_po_obj, sizeof g_po_obj,
	    mode[i], -1) == XTC_OK)
		g_po_done++;
	(void)xtc_lock_release_all(g_po_mgr, g_po_l[i]);
}

/* Returns 1 iff all four lockers finished. */
static int
run_passed_over(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, ok;

	opts.detect_mode = XTC_LOCK_DETECT_NONE;
	g_po_done = 0;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e) != XTC_OK)
		return 0;
	if (xtc_lockmgr_create(&opts, &g_po_mgr) != XTC_OK) {
		xtc_exec_destroy(e);
		return 0;
	}
	for (i = 0; i < 4; i++) {
		(void)xtc_lockmgr_id(g_po_mgr, &g_po_l[i]);
		if (i < 2)
			(void)xtc_lock_get(g_po_mgr, g_po_l[i], &g_po_obj,
			    sizeof g_po_obj, XTC_LOCK_S, 0);
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % 2)),
		    po_worker, (void *)(intptr_t)i, NULL, NULL);
	}
	xtc_sim_buggify_enable(1000);
	ok = xtc_sim_exec_run(e, seed, 5000000) == XTC_OK;
	xtc_sim_buggify_disable();
	ok = ok && g_po_done == 4 && xtc_lockmgr_n_held(g_po_mgr) == 0 &&
	    xtc_lockmgr_n_waiting(g_po_mgr) == 0;
	xtc_lockmgr_destroy(g_po_mgr);
	xtc_exec_destroy(e);
	return ok;
}

/* ---- an upgrade, with a second proc of its locker ----
 *
 * L and H share the lock, and L asks for it exclusively, which waits for
 * H.  H puts its lock and another proc of L asks for a shared one, in
 * whichever order the seed runs them.  Between the grant and the upgrade's
 * return that is a second lock, which the proc puts again on half the
 * seeds; at any other time L's own lock covers it and nothing is added.
 * W tries to share the lock all along.  The oracle: nobody else holds the
 * lock while L was told that it has it exclusively.
 */
static xtc_lockmgr_t *g_up_mgr;
static xtc_locker_t g_up_l, g_up_h, g_up_w;
static int g_up_rc, g_up_excl, g_up_shared, g_up_viol, g_up_drop;
static int g_up_seconds;             /* runs in which L had a second lock */
static const uint64_t g_up_obj = 0xD0;

static void
up_upgrade(void *arg)
{
	int i;
	(void)arg;

	g_up_rc = xtc_lock_upgrade(g_up_mgr, g_up_l, &g_up_obj,
	    sizeof g_up_obj, XTC_LOCK_X);
	g_up_excl = g_up_rc == XTC_OK;
	for (i = 0; i < 16; i++) {
		g_up_viol += g_up_excl && g_up_shared;
		xtc_yield();
	}
	g_up_excl = 0;
	(void)xtc_lock_release_all(g_up_mgr, g_up_l);
}

static void
up_holder(void *arg)
{
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_up_mgr) < 1)
		xtc_yield();
	(void)xtc_lock_put(g_up_mgr, g_up_h, &g_up_obj, sizeof g_up_obj);
}

static void
up_second(void *arg)
{
	int held;
	(void)arg;
	while (xtc_lockmgr_n_waiting(g_up_mgr) < 1 && g_up_rc == 1)
		xtc_yield();
	held = xtc_lockmgr_n_held(g_up_mgr);
	if (xtc_lock_get(g_up_mgr, g_up_l, &g_up_obj, sizeof g_up_obj,
	    XTC_LOCK_S, 0) != XTC_OK || xtc_lockmgr_n_held(g_up_mgr) == held)
		return;
	g_up_seconds++;
	xtc_yield();
	if (g_up_drop)
		(void)xtc_lock_put(g_up_mgr, g_up_l, &g_up_obj,
		    sizeof g_up_obj);
}

static void
up_other(void *arg)
{
	(void)arg;
	while (g_up_rc == 1 || g_up_excl) {
		if (xtc_lock_get(g_up_mgr, g_up_w, &g_up_obj, sizeof g_up_obj,
		    XTC_LOCK_S, 0) == XTC_OK) {
			g_up_shared = 1;
			g_up_viol += g_up_excl;
			xtc_yield();
			g_up_shared = 0;
			(void)xtc_lock_put(g_up_mgr, g_up_w, &g_up_obj,
			    sizeof g_up_obj);
		}
		xtc_yield();
	}
}

/* Returns 1 iff the oracle held for this seed. */
static int
run_upgrade(uint64_t seed, uint64_t *out_state)
{
	static void (*const fn[4])(void *) = { up_upgrade, up_holder,
		up_second, up_other };
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, ok;

	opts.detect_mode = XTC_LOCK_DETECT_NONE;
	g_up_rc = 1;
	g_up_excl = g_up_shared = g_up_viol = 0;
	g_up_drop = (int)(seed & 1);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return 0;
	if (xtc_lockmgr_create(&opts, &g_up_mgr) != XTC_OK) {
		xtc_exec_destroy(e);
		return 0;
	}
	(void)xtc_lockmgr_id(g_up_mgr, &g_up_l);
	(void)xtc_lockmgr_id(g_up_mgr, &g_up_h);
	(void)xtc_lockmgr_id(g_up_mgr, &g_up_w);
	(void)xtc_lock_get(g_up_mgr, g_up_l, &g_up_obj, sizeof g_up_obj,
	    XTC_LOCK_S, 0);
	(void)xtc_lock_get(g_up_mgr, g_up_h, &g_up_obj, sizeof g_up_obj,
	    XTC_LOCK_S, 0);
	for (i = 0; i < 4; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)i), fn[i], NULL,
		    NULL, NULL);
	ok = xtc_sim_exec_run(e, seed, 5000000) == XTC_OK;
	(void)xtc_lock_release_all(g_up_mgr, g_up_l);
	ok = ok && g_up_rc == XTC_OK && g_up_viol == 0 &&
	    xtc_lockmgr_n_held(g_up_mgr) == 0 &&
	    xtc_lockmgr_n_waiting(g_up_mgr) == 0;
	*out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_up_mgr);
	xtc_exec_destroy(e);
	return ok;
}

/* Returns 0 when every seed held the oracle. */
static int
check_upgrade(uint64_t base, int n_seeds)
{
	uint64_t sd, s1 = 0, s2 = 0;
	int i;

	g_up_seconds = 0;
	for (i = 0; i < n_seeds; i++) {
		sd = base + (uint64_t)i;
		if (!run_upgrade(sd, &s1)) {
			printf("FAIL: seed 0x%llx: an upgrade returned XTC_OK "
			    "without the lock (rc %d, shared %d times)\n",
			    (unsigned long long)sd, g_up_rc, g_up_viol);
			return 1;
		}
		if (i == 0 && (!run_upgrade(sd, &s2) || s1 != s2)) {
			printf("FAIL: seed 0x%llx: an upgrade did not replay\n",
			    (unsigned long long)sd);
			return 1;
		}
	}
	if (g_up_seconds == 0 && n_seeds >= 64) {
		printf("FAIL: no upgrade met a second lock of its locker\n");
		return 1;
	}
	printf("upgrade: %d seeds, nobody shared the lock with an upgrade that "
	    "returned XTC_OK (%d met a second lock of its locker)\n",
	    n_seeds, g_up_seconds);
	return 0;
}

/* ---- re-request workload: the MUTUAL-EXCLUSION oracle ----
 *
 * N procs share ONE object.  Each takes a first mode, yields, then
 * RE-REQUESTS a second mode on the same object (the same-locker path),
 * yields, and releases everything.  The mode pairs deliberately include
 * a weaker re-request (S then IS) and a sideways one (IS then S, IX then
 * S) -- the shapes 1.49.5 got wrong.
 *
 * The oracle: a per-proc record of the mode each locker CURRENTLY holds
 * (its strongest granted mode, as the lock manager must enforce it),
 * updated on every grant and checked against every other record through
 * the default RIW conflict matrix.  Any pair of concurrent holders whose
 * modes conflict is a mutual-exclusion violation.  A re-request that is
 * refused (XTC_E_AGAIN / DEADLK) is fine: the invariant is only
 * "granted implies compatible".  The lock manager's own "held" view
 * cannot be the oracle -- the bug was exactly that it recorded the wrong
 * mode -- so the oracle tracks what each proc was TOLD it holds: after a
 * successful re-request of M while holding P, it holds (at least) both.
 */
#define RR_WORK 16
static xtc_lockmgr_t *g_rr_mgr;
static int g_rr_done, g_rr_viol, g_rr_grants;
static const uint64_t g_rr_obj = 0x5151;
/* held[i] is a bitmask of modes proc i was granted and still holds. */
static unsigned g_rr_held[RR_WORK];
static const uint8_t RR_CONF[9 * 9] = {
	/*         NL  S   X   WT  IX  IS  IWR RU  WW  */
	/* NL  */   0,  0,  0,  0,  0,  0,  0,  0,  0,
	/* S   */   0,  0,  1,  0,  1,  0,  1,  0,  1,
	/* X   */   0,  1,  1,  1,  1,  1,  1,  1,  1,
	/* WT  */   0,  0,  0,  0,  0,  0,  0,  0,  0,
	/* IX  */   0,  1,  1,  0,  0,  0,  0,  1,  1,
	/* IS  */   0,  0,  1,  0,  0,  0,  0,  0,  1,
	/* IWR */   0,  1,  1,  0,  0,  0,  0,  1,  1,
	/* RU  */   0,  0,  1,  0,  1,  0,  1,  0,  0,
	/* WW  */   0,  1,  1,  0,  1,  1,  1,  0,  1
};
static const int RR_PAIRS[][2] = {
	{ XTC_LOCK_S,  XTC_LOCK_IS },   /* weaker re-request */
	{ XTC_LOCK_IS, XTC_LOCK_S  },   /* sideways, S vs others' IX */
	{ XTC_LOCK_IX, XTC_LOCK_S  },   /* sideways */
	{ XTC_LOCK_IS, XTC_LOCK_IX },
	{ XTC_LOCK_S,  XTC_LOCK_X  },   /* real upgrade */
	{ XTC_LOCK_IX, XTC_LOCK_IS },
	{ XTC_LOCK_RU, XTC_LOCK_S  },
	{ XTC_LOCK_IS, XTC_LOCK_IS },
};
#define RR_NPAIRS ((int)(sizeof RR_PAIRS / sizeof RR_PAIRS[0]))

static void
rr_check(int self)
{
	unsigned mine = xtc_atomic_load_u32(&g_rr_held[self], xtc_mo_seq_cst);
	int j, a, b;
	for (j = 0; j < RR_WORK; j++) {
		unsigned theirs;
		if (j == self) continue;
		theirs = xtc_atomic_load_u32(&g_rr_held[j], xtc_mo_seq_cst);
		for (a = 1; a < 9; a++) {
			if (!(mine & (1u << a))) continue;
			for (b = 1; b < 9; b++)
				if ((theirs & (1u << b)) && RR_CONF[a * 9 + b])
					xtc_atomic_store_i32(&g_rr_viol, 1,
					    xtc_mo_seq_cst);
		}
	}
}

static void
rr_worker(void *arg)
{
	int i = (int)(intptr_t)arg;
	int m1 = RR_PAIRS[i % RR_NPAIRS][0], m2 = RR_PAIRS[i % RR_NPAIRS][1];
	xtc_locker_t id = 0;

	if (xtc_lockmgr_id(g_rr_mgr, &id) != XTC_OK)
		goto out;
	if (xtc_lock_get(g_rr_mgr, id, &g_rr_obj, sizeof g_rr_obj,
	    (xtc_lock_mode_t)m1, 1000000LL) == XTC_OK) {
		xtc_atomic_fetch_or_u32(&g_rr_held[i], 1u << m1,
		    xtc_mo_seq_cst);
		xtc_atomic_fetch_add_i32(&g_rr_grants, 1, xtc_mo_seq_cst);
		rr_check(i);
		xtc_yield();
		/* Short timeout: a refused re-request is legal. */
		if (xtc_lock_get(g_rr_mgr, id, &g_rr_obj, sizeof g_rr_obj,
		    (xtc_lock_mode_t)m2, 1000000LL) == XTC_OK) {
			xtc_atomic_fetch_or_u32(&g_rr_held[i], 1u << m2,
			    xtc_mo_seq_cst);
			xtc_atomic_fetch_add_i32(&g_rr_grants, 1,
			    xtc_mo_seq_cst);
			rr_check(i);
		}
		xtc_yield();
		rr_check(i);
		xtc_atomic_store_u32(&g_rr_held[i], 0,
		    xtc_mo_seq_cst); /* before release */
		(void)xtc_lock_release_all(g_rr_mgr, id);
	}
	(void)xtc_lockmgr_id_free(g_rr_mgr, id);
out:
	xtc_atomic_fetch_add_i32(&g_rr_done, 1, xtc_mo_seq_cst);
}

static int
run_reget(uint64_t seed, int *out_done, int *out_viol, int *out_grants,
    uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, rc;

	/* NO deadlock detection: a victim's locks are released by the
	 * detector BEFORE the victim runs to see XTC_E_DEADLK, so its oracle
	 * record would briefly overstate what it holds (a false violation).
	 * Short timeouts break every cycle instead; then a lock is released
	 * only by its owner, after the owner has cleared its record, and the
	 * oracle is exact. */
	opts.detect_mode = XTC_LOCK_DETECT_NONE;
	opts.n_partitions = 4;
	xtc_atomic_store_i32(&g_rr_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rr_viol, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rr_grants, 0, xtc_mo_seq_cst);
	for (i = 0; i < RR_WORK; i++)
		xtc_atomic_store_u32(&g_rr_held[i], 0, xtc_mo_seq_cst);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_lockmgr_create(&opts, &g_rr_mgr) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < RR_WORK; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    rr_worker, (void *)(intptr_t)i, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 5000000);
	*out_done = xtc_atomic_load_i32(&g_rr_done, xtc_mo_seq_cst);
	*out_viol = xtc_atomic_load_i32(&g_rr_viol, xtc_mo_seq_cst);
	*out_grants = xtc_atomic_load_i32(&g_rr_grants, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_rr_mgr);
	g_rr_mgr = NULL;
	xtc_exec_destroy(e);
	return rc;
}

/* ---- deadlock shapes: who is on the cycle ----
 *
 * Each proc takes its first lock, waits until all have theirs, and asks
 * for its second in turn, with no timeout.  Only the detector, which runs
 * as each one blocks, can end the deadlock that closes with the last.
 *
 *   through the queue: 0 shares k1, 1 wants k1 exclusively, 2 holds k2
 *	and queues behind 1 to share k1, and 0 wants k2.  No holder keeps 2
 *	out.  The oracle: one victim, and everybody finishes.
 *   bystander: 1 and 2 deadlock over k1 and k2, and 0, the oldest, which
 *	the policy prefers, only waits for 1.  The oracle: one victim, and
 *	it is not 0.
 */
struct ds_step { int first, fmode, second, smode, turn; };
static const struct ds_step DS_QUEUE[3] = {
	{ 1, XTC_LOCK_S, 2, XTC_LOCK_X, 2 },
	{ 3, XTC_LOCK_X, 1, XTC_LOCK_X, 0 },
	{ 2, XTC_LOCK_X, 1, XTC_LOCK_S, 1 },
};
static const struct ds_step DS_BYSTANDER[3] = {
	{ 3, XTC_LOCK_X, 1, XTC_LOCK_X, 0 },
	{ 1, XTC_LOCK_X, 2, XTC_LOCK_X, 1 },
	{ 2, XTC_LOCK_X, 1, XTC_LOCK_X, 2 },
};
static xtc_lockmgr_t *g_ds_mgr;
static const struct ds_step *g_ds_steps;
static xtc_locker_t g_ds_l[3];
static int g_ds_rc[3], g_ds_ready;

static void
ds_worker(void *arg)
{
	int i = (int)(intptr_t)arg;
	const struct ds_step *d = &g_ds_steps[i];

	/* The policy goes by age: 0 is the oldest, on the virtual clock. */
	(void)xtc_proc_sleep(1000 * (i + 1));
	(void)xtc_lockmgr_id(g_ds_mgr, &g_ds_l[i]);
	(void)xtc_lock_get(g_ds_mgr, g_ds_l[i], &d->first, sizeof d->first,
	    (xtc_lock_mode_t)d->fmode, -1);
	g_ds_ready++;
	while (g_ds_ready < 3 || xtc_lockmgr_n_waiting(g_ds_mgr) < d->turn)
		(void)xtc_proc_sleep(1000);
	g_ds_rc[i] = xtc_lock_get(g_ds_mgr, g_ds_l[i], &d->second,
	    sizeof d->second, (xtc_lock_mode_t)d->smode, -1);
	(void)xtc_lock_release_all(g_ds_mgr, g_ds_l[i]);
}

/* Returns the number of victims, or -1 when the run did not finish. */
static int
run_shape(uint64_t seed, const struct ds_step *steps, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, rc, n = 0;

	opts.detect_mode = XTC_LOCK_DETECT_ON_BLOCK;
	opts.victim = XTC_LOCK_VICTIM_OLDEST;
	g_ds_steps = steps;
	g_ds_ready = 0;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &e) != XTC_OK)
		return -1;
	if (xtc_lockmgr_create(&opts, &g_ds_mgr) != XTC_OK) {
		xtc_exec_destroy(e);
		return -1;
	}
	for (i = 0; i < 3; i++) {
		g_ds_rc[i] = 1;
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)i), ds_worker,
		    (void *)(intptr_t)i, NULL, NULL);
	}
	rc = xtc_sim_exec_run(e, seed, 5000000);
	for (i = 0; i < 3; i++) {
		if (g_ds_rc[i] == 1)
			rc = XTC_E_DEADLK;
		n += g_ds_rc[i] == XTC_E_DEADLK;
	}
	*out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_ds_mgr);
	xtc_exec_destroy(e);
	return rc == XTC_OK ? n : -1;
}

/* ---- deadlock storm ----
 *
 * Every locker takes three locks out of four in an order and in modes
 * drawn from the seed, shared and exclusive, waits without a timeout, and
 * starts over when it is the victim.  So deadlocks of every shape form
 * all the time, and one the detector misses leaves its lockers waiting
 * for good.  The oracle: every locker finishes its rounds and the manager
 * ends empty.  Half the seeds also let a release grant out of order
 * (buggify lock.grant.skip_head).
 */
#define ST_WORK   8
#define ST_ROUNDS 4
static xtc_lockmgr_t *g_st_mgr;
static int g_st_done, g_st_deadlk;
static uint64_t g_st_seed;

static void
st_worker(void *arg)
{
	uint64_t r = g_st_seed * 0x9E3779B97F4A7C15ULL +
	    (uint64_t)(intptr_t)arg * 0xBF58476D1CE4E5B9ULL + 1;
	xtc_locker_t id = 0;
	int round, i, obj, rc;

	if (xtc_lockmgr_id(g_st_mgr, &id) != XTC_OK)
		return;
	for (round = 0; round < ST_ROUNDS; ) {
		rc = XTC_OK;
		for (i = 0; i < 3 && rc == XTC_OK; i++) {
			r ^= r << 13; r ^= r >> 7; r ^= r << 17;
			obj = (int)(r >> 32) & 3;
			rc = xtc_lock_get(g_st_mgr, id, &obj, sizeof obj,
			    (r & 1) ? XTC_LOCK_X : XTC_LOCK_S, -1);
			xtc_yield();
		}
		if (rc == XTC_E_DEADLK)
			g_st_deadlk++;
		else
			round++;
		(void)xtc_lock_release_all(g_st_mgr, id);
	}
	(void)xtc_lockmgr_id_free(g_st_mgr, id);
	g_st_done++;
}

static int
run_storm(uint64_t seed, int *out_deadlk, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_lockmgr_opts_t opts = XTC_LOCKMGR_OPTS_INIT;
	int i, ok;

	opts.detect_mode = XTC_LOCK_DETECT_ON_BLOCK;
	g_st_done = g_st_deadlk = 0;
	g_st_seed = seed;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return 0;
	if (xtc_lockmgr_create(&opts, &g_st_mgr) != XTC_OK) {
		xtc_exec_destroy(e);
		return 0;
	}
	for (i = 0; i < ST_WORK; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    st_worker, (void *)(intptr_t)i, NULL, NULL);
	if (seed & 1)
		xtc_sim_buggify_enable(1000);
	ok = xtc_sim_exec_run(e, seed, 5000000) == XTC_OK;
	xtc_sim_buggify_disable();
	ok = ok && g_st_done == ST_WORK && xtc_lockmgr_n_held(g_st_mgr) == 0 &&
	    xtc_lockmgr_n_waiting(g_st_mgr) == 0;
	*out_deadlk = g_st_deadlk;
	*out_state = xtc_sim_state_hash(e);
	xtc_lockmgr_destroy(g_st_mgr);
	xtc_exec_destroy(e);
	return ok;
}

/* Returns 0 when every shape and every storm held its oracle. */
static int
check_detector(uint64_t base, int n_seeds)
{
	uint64_t sd, s1 = 0, s2 = 0;
	int i, n, d1 = 0, d2 = 0, total = 0;

	for (i = 0; i < n_seeds; i++) {
		sd = base + (uint64_t)i;
		n = run_shape(sd, DS_QUEUE, &s1);
		if (n != 1) {
			printf("FAIL: seed 0x%llx: a deadlock through the queue "
			    "was not found (%d victims, rc %d %d %d)\n",
			    (unsigned long long)sd, n, g_ds_rc[0], g_ds_rc[1],
			    g_ds_rc[2]);
			return 1;
		}
		n = run_shape(sd, DS_BYSTANDER, &s1);
		if (n != 1 || g_ds_rc[0] != XTC_OK) {
			printf("FAIL: seed 0x%llx: the victim was not on the "
			    "cycle (%d victims, rc %d %d %d)\n",
			    (unsigned long long)sd, n, g_ds_rc[0], g_ds_rc[1],
			    g_ds_rc[2]);
			return 1;
		}
		if (!run_storm(sd, &d1, &s1)) {
			printf("FAIL: seed 0x%llx: a deadlock storm did not "
			    "finish (%d of %d lockers, %d victims)\n",
			    (unsigned long long)sd, g_st_done, ST_WORK, d1);
			return 1;
		}
		total += d1;
		if (i == 0 && (!run_storm(sd, &d2, &s2) || d1 != d2 ||
		    s1 != s2)) {
			printf("FAIL: seed 0x%llx: a deadlock storm did not "
			    "replay\n", (unsigned long long)sd);
			return 1;
		}
	}
	if (total == 0 && n_seeds > 1) {
		printf("FAIL: the storms made no deadlock\n");
		return 1;
	}
	printf("detector: %d seeds, the queue and bystander shapes broke one "
	    "locker on the cycle, and every storm finished (%d victims)\n",
	    n_seeds, total);
	return 0;
}

int
main(int argc, char **argv)
{
	int d1 = 0, d2 = 0, p1 = 0, p2 = 0, rc;
	uint64_t o1 = 0, o2 = 0, s1 = 0, s2 = 0;
	int dd1 = 0, dd2 = 0, dok1 = 0, dok2 = 0;

	/* --- contention: quiescence + all pairs + replay --- */
	rc = run_contend(0x10C4, &d1, &p1, &o1, &s1);
	if (rc != XTC_OK) {
		printf("FAIL: contend run rc=%d (hang/deadlock?)\n", rc);
		return 1;
	}
	(void)run_contend(0x10C4, &d2, &p2, &o2, &s2);
	printf("contend: done=%d (want %d) pairs=%d (want %d) "
	    "order=%016llx state=%016llx\n",
	    d1, N_WORK, p1, N_WORK,
	    (unsigned long long)o1, (unsigned long long)s1);
	if (d1 != N_WORK || p1 != N_WORK) {
		printf("FAIL: not all lock acquire/release pairs completed "
		    "(done=%d pairs=%d want %d)\n", d1, p1, N_WORK);
		return 1;
	}
	if (d1 != d2 || p1 != p2 || o1 != o2 || s1 != s2) {
		printf("FAIL: contend run did not replay "
		    "(order %016llx/%016llx state %016llx/%016llx)\n",
		    (unsigned long long)o1, (unsigned long long)o2,
		    (unsigned long long)s1, (unsigned long long)s2);
		return 1;
	}

	/* --- deadlock: exactly one victim + replay --- */
	rc = run_deadlock(0xDEAD, &d1, &dd1, &dok1, &s1);
	if (rc != XTC_OK) {
		printf("FAIL: deadlock run rc=%d (hang?)\n", rc);
		return 1;
	}
	(void)run_deadlock(0xDEAD, &d2, &dd2, &dok2, &s2);
	printf("deadlock: done=%d (want 2) victims=%d (want 1) "
	    "acquired-both=%d state=%016llx\n",
	    d1, dd1, dok1, (unsigned long long)s1);
	if (d1 != 2) {
		printf("FAIL: deadlock workers did not all finish "
		    "(done=%d)\n", d1);
		return 1;
	}
	if (dd1 != 1) {
		printf("FAIL: expected exactly one deadlock victim, got %d "
		    "(cycle not detected or over-aborted)\n", dd1);
		return 1;
	}
	if (dd1 != dd2 || dok1 != dok2 || s1 != s2) {
		printf("FAIL: deadlock run did not replay "
		    "(victims %d/%d state %016llx/%016llx)\n", dd1, dd2,
		    (unsigned long long)s1, (unsigned long long)s2);
		return 1;
	}

	/* --- aborted waiter: the lock is not lost + replay --- */
	{
		int seed_i;
		for (seed_i = 0; seed_i < 16; seed_i++) {
			if (!run_aborted(0xAB000ULL + (uint64_t)seed_i, 0, &s1)) {
				printf("FAIL: seed 0x%llx: a lock released before "
				    "its aborted waiter ran was lost (victim "
				    "rc=%d, next locker rc=%d)\n",
				    (unsigned long long)(0xAB000ULL +
				    (uint64_t)seed_i), g_ab_vrc, g_ab_nrc);
				return 1;
			}
			if (!run_aborted(0xAB000ULL + (uint64_t)seed_i, 1, &s1)) {
				printf("FAIL: seed 0x%llx: a wait granted and then "
				    "released for its locker returned the lock "
				    "(victim rc=%d, next locker rc=%d)\n",
				    (unsigned long long)(0xAB000ULL +
				    (uint64_t)seed_i), g_ab_vrc, g_ab_nrc);
				return 1;
			}
		}
		(void)run_aborted(0xAB000ULL, 1, &s1);
		(void)run_aborted(0xAB000ULL, 1, &s2);
		if (s1 != s2) {
			printf("FAIL: aborted-waiter run did not replay\n");
			return 1;
		}
		printf("aborted: 16 seeds, the lock released before its "
		    "aborted waiter ran went to the next locker, whichever "
		    "of the two came first\n");
	}

	/* --- a waiter passed over by a grant is not stranded --- */
	{
		int seed_i;
		for (seed_i = 0; seed_i < 64; seed_i++)
			if (!run_passed_over(0xC0000ULL + (uint64_t)seed_i)) {
				printf("FAIL: seed 0x%llx: a waiter passed over "
				    "by a grant was stranded (%d of 4 lockers "
				    "finished)\n", (unsigned long long)
				    (0xC0000ULL + (uint64_t)seed_i), g_po_done);
				return 1;
			}
		printf("passed over: 64 seeds, every locker finished\n");
	}

	/* --- re-request: mutual-exclusion oracle over many seeds --- */
	{
		/* argv: [<base seed> [<count>]] (the corpus convention, see
		 * test/sim/corpus/seeds.txt); default 64 seeds from
		 * 0x5EED0000. */
		int seed_i, n_seeds = 64, rd = 0, rv = 0, rg = 0, rd2 = 0,
		    rv2 = 0, rg2 = 0, total_grants = 0;
		uint64_t rs = 0, rs2 = 0, base = 0x5EED0000ULL;
		if (argc > 1)
			base = strtoull(argv[1], NULL, 0);
		if (argc > 2 && atoi(argv[2]) > 0)
			n_seeds = atoi(argv[2]);
		for (seed_i = 0; seed_i < n_seeds; seed_i++) {
			uint64_t sd = base + (uint64_t)seed_i;
			rc = run_reget(sd, &rd, &rv, &rg, &rs);
			if (rc != XTC_OK || rd != RR_WORK) {
				printf("FAIL: reget seed 0x%llx rc=%d done=%d "
				    "(want %d)\n", (unsigned long long)sd, rc, rd,
				    RR_WORK);
				return 1;
			}
			if (rv != 0) {
				printf("FAIL: reget seed 0x%llx: MUTUAL EXCLUSION "
				    "VIOLATED -- two lockers held conflicting "
				    "modes (%d grants)\n",
				    (unsigned long long)sd, rg);
				return 1;
			}
			total_grants += rg;
			if (seed_i == 0) {
				(void)run_reget(sd, &rd2, &rv2, &rg2, &rs2);
				if (rd != rd2 || rv != rv2 || rg != rg2 ||
				    rs != rs2) {
					printf("FAIL: reget run did not replay "
					    "(state %016llx/%016llx)\n",
					    (unsigned long long)rs,
					    (unsigned long long)rs2);
					return 1;
				}
			}
		}
		printf("reget: %d seeds x %d lockers, %d grants, 0 "
		    "mutual-exclusion violations\n", n_seeds, RR_WORK,
		    total_grants);
		if (check_upgrade(base, n_seeds) != 0 ||
		    check_detector(base, n_seeds) != 0)
			return 1;
	}

	printf("OK: lock manager parks fibers under contention (all %d "
	    "acquire/release pairs complete, no hang), detects a "
	    "deadlock (1 victim), and never co-grants conflicting modes on "
	    "same-locker re-requests; all replay from seed\n", N_WORK);
	return 0;
}
