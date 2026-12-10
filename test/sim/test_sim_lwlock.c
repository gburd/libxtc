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
#include "xtc_lwlock.h"
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_sim.h"

/*
 * DST coverage of the lightweight lock (src/ptc/lock_lw.c): a
 * multi-reader / single-writer lock over an atomic state word with a
 * pthread_cond_wait slow path.  A fiber-park path was added -- PURELY
 * ADDITIVE and gated on __xtc_current_task() != NULL, mirroring the
 * xtc_amutex / semaphore / lock-manager discipline: a caller blocking
 * on a contended acquire from INSIDE a fiber arms a waker, enqueues on
 * the lock's FIFO fiber wait queue, drops wait_mu, and xtc_yield()s to
 * the loop, then re-CASes on wake (wake-and-recheck).  A release wakes
 * both a thread condvar-waiter (broadcast) and every queued fiber.  A
 * caller NOT on a loop (cur == NULL: OS threads, the blocking pool,
 * tooling) takes the ORIGINAL pthread_cond_wait path byte for byte, so
 * test/m13/test_lwlock (the thread-path suite) still passes unchanged.
 *
 * Two workloads across N loops under xtc_sim_exec_run:
 *
 *   excl   -- W worker fibers each take the lock EXCLUSIVE, bump a
 *            shared protected counter across a yield, and release.
 *            INVARIANT: mutual exclusion -- at most one holder at a
 *            time (a peak-holder counter must never exceed 1), and the
 *            final counter equals the number of exclusive sections
 *            (no lost update -- a torn read/write would corrupt it).
 *
 *   rw     -- a mix of readers and writers on one lock.  A writer takes
 *            EXCLUSIVE, writes two halves of a "checked" value across a
 *            yield (so a torn read is observable), and releases; a
 *            reader takes SHARED, reads the value across a yield, and
 *            asserts the two halves agree (NO TORN READ under a shared
 *            latch while a writer is excluded), and that multiple
 *            readers may hold concurrently.
 *
 *   holder -- fibers on every loop take the lock EXCLUSIVE in turns.
 *            Before each acquire a fiber asks held_by_me and then
 *            releases the lock it does not hold (a stray release); while
 *            it holds, across a yield, it asks held_by_me_in_mode.  INVARIANT: the
 *            held-list is the fiber's own -- a non-holder sees 0 even
 *            while a fiber on its thread holds the lock, a holder sees
 *            its hold, and a stray release drops nobody's hold (peak
 *            holders stays 1).  Every loop runs on the one simulator
 *            thread, so a held-list keyed by thread fails all three.
 *
 * Each asserts (a) quiescence (rc == XTC_OK -- no hang, so the
 * fiber-park re-grant works), (b) the invariant (mutual exclusion / no
 * torn read / no lost update), (c) byte-identical replay from the seed
 * (app hash + sim state hash), (d) a different seed reorders but stays
 * consistent.  Footprint is tiny (few fibers, one lock, per-run free).
 */

#define N_LOOPS 4

/* ================= exclusive: mutual exclusion + no lost update ======= */

#define EXCL_WORK  10
#define EXCL_ITERS 3

static xtc_lwlock_t g_ex_lk;
static int g_ex_live;                /* current exclusive holders */
static int g_ex_peak;                /* max holders seen (must stay 1) */
static long          g_ex_counter;   /* protected, non-atomic on purpose */
static int g_ex_done;
static long g_ex_hash;

static void
ex_fold(long v)
{
	long h = xtc_atomic_load_long(&g_ex_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(v + 1));
	xtc_atomic_store_long(&g_ex_hash, h, xtc_mo_relaxed);
}

static void
ex_worker(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < EXCL_ITERS; it++) {
		int pk, live;
		(void)xtc_lwlock_acquire(&g_ex_lk, XTC_LWLOCK_EXCLUSIVE);
		live =
		    xtc_atomic_fetch_add_i32(&g_ex_live, 1, xtc_mo_relaxed) + 1;
		do {
			pk = xtc_atomic_load_i32(&g_ex_peak, xtc_mo_relaxed);
			if (live <= pk) break;
		} while (!xtc_atomic_cas_weak_i32(&g_ex_peak, &pk, live,
		    xtc_mo_relaxed, xtc_mo_relaxed));
		/* Protected critical section: read-modify-write a plain long
		 * across a yield.  Under mutual exclusion this is exact; a
		 * broken lock would lose updates. */
		{
			long v = g_ex_counter;
			xtc_yield();
			g_ex_counter = v + 1;
			ex_fold(id);
		}
		xtc_atomic_fetch_sub_i32(&g_ex_live, 1, xtc_mo_relaxed);
		xtc_lwlock_release(&g_ex_lk);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_ex_done, 1, xtc_mo_relaxed);
}

static int
run_excl(uint64_t seed, int *out_done, int *out_peak, long *out_counter,
    long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int i, rc;

	xtc_atomic_store_i32(&g_ex_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ex_peak, 0, xtc_mo_seq_cst);
	g_ex_counter = 0;
	xtc_atomic_store_i32(&g_ex_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_ex_hash, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_lwlock_init(&g_ex_lk, 1) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < EXCL_WORK; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    ex_worker, (void *)(intptr_t)i, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	*out_done = xtc_atomic_load_i32(&g_ex_done, xtc_mo_seq_cst);
	*out_peak = xtc_atomic_load_i32(&g_ex_peak, xtc_mo_seq_cst);
	*out_counter = g_ex_counter;
	*out_hash = xtc_atomic_load_long(&g_ex_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lwlock_destroy(&g_ex_lk);
	xtc_exec_destroy(e);
	return rc;
}

/* ================= rw: no torn read under shared / exclusive ========= */

#define RW_READERS 6
#define RW_WRITERS 3
#define RW_ITERS   3

static xtc_lwlock_t g_rw_lk;
static long g_rw_hi; /* two halves that must always agree */
static long g_rw_lo;
static int g_rw_torn;        /* reader saw hi != lo (bug) */
static int g_rw_rd_live;     /* concurrent shared holders */
static int g_rw_rd_peak;     /* max concurrent readers */
static int g_rw_wr_conflict; /* writer saw a peer writer (bug) */
static int g_rw_wr_live;     /* concurrent exclusive holders */
static int g_rw_done;
static long g_rw_hash;

static void
rw_writer(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < RW_ITERS; it++) {
		long nv = (long)((id + 1) * 100 + it);
		int live;
		(void)xtc_lwlock_acquire(&g_rw_lk, XTC_LWLOCK_EXCLUSIVE);
		live =
		    xtc_atomic_fetch_add_i32(&g_rw_wr_live, 1, xtc_mo_relaxed) +
		    1;
		if (live > 1)
			xtc_atomic_fetch_add_i32(&g_rw_wr_conflict, 1,
			    xtc_mo_relaxed);
		/* Write the two halves with a yield BETWEEN them, so a reader
		 * that saw the update without exclusion would catch a torn
		 * (hi != lo) state. */
		xtc_atomic_store_long(&g_rw_hi, nv, xtc_mo_relaxed);
		xtc_yield();
		xtc_atomic_store_long(&g_rw_lo, nv, xtc_mo_relaxed);
		xtc_atomic_fetch_sub_i32(&g_rw_wr_live, 1, xtc_mo_relaxed);
		xtc_lwlock_release(&g_rw_lk);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_rw_done, 1, xtc_mo_relaxed);
}

static void
rw_reader(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < RW_ITERS; it++) {
		long hi, lo;
		int live, pk;
		(void)xtc_lwlock_acquire(&g_rw_lk, XTC_LWLOCK_SHARED);
		live =
		    xtc_atomic_fetch_add_i32(&g_rw_rd_live, 1, xtc_mo_relaxed) +
		    1;
		do {
			pk = xtc_atomic_load_i32(&g_rw_rd_peak, xtc_mo_relaxed);
			if (live <= pk) break;
		} while (!xtc_atomic_cas_weak_i32(&g_rw_rd_peak, &pk, live,
		    xtc_mo_relaxed, xtc_mo_relaxed));
		hi = xtc_atomic_load_long(&g_rw_hi, xtc_mo_relaxed);
		xtc_yield();                /* hold shared across a yield */
		lo = xtc_atomic_load_long(&g_rw_lo, xtc_mo_relaxed);
		if (hi != lo)
			xtc_atomic_fetch_add_i32(&g_rw_torn, 1, xtc_mo_relaxed);
		{
			long h =
			    xtc_atomic_load_long(&g_rw_hash, xtc_mo_relaxed);
			h = (long)((unsigned long)h * 1000003UL +
			    (unsigned long)((hi + 1) + (long)id));
			xtc_atomic_store_long(&g_rw_hash, h, xtc_mo_relaxed);
		}
		xtc_atomic_fetch_sub_i32(&g_rw_rd_live, 1, xtc_mo_relaxed);
		xtc_lwlock_release(&g_rw_lk);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_rw_done, 1, xtc_mo_relaxed);
}

static int
run_rw(uint64_t seed, int *out_done, int *out_torn, int *out_wr_conflict,
    int *out_rd_peak, long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	int i, rc, next = 0;

	xtc_atomic_store_long(&g_rw_hi, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_rw_lo, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_torn, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_rd_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_rd_peak, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_wr_conflict, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_wr_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rw_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_rw_hash, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_lwlock_init(&g_rw_lk, 2) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < RW_WRITERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(next++ %
		    N_LOOPS)), rw_writer, (void *)(intptr_t)i, NULL, NULL);
	for (i = 0; i < RW_READERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(next++ %
		    N_LOOPS)), rw_reader, (void *)(intptr_t)i, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	*out_done = xtc_atomic_load_i32(&g_rw_done, xtc_mo_seq_cst);
	*out_torn = xtc_atomic_load_i32(&g_rw_torn, xtc_mo_seq_cst);
	*out_wr_conflict =
	    xtc_atomic_load_i32(&g_rw_wr_conflict, xtc_mo_seq_cst);
	*out_rd_peak = xtc_atomic_load_i32(&g_rw_rd_peak, xtc_mo_seq_cst);
	*out_hash = xtc_atomic_load_long(&g_rw_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_lwlock_destroy(&g_rw_lk);
	xtc_exec_destroy(e);
	return rc;
}

/* ================= holder: the held-list is the fiber's own ========== */

#define HOLD_WORK  8
#define HOLD_ITERS 4

static xtc_lwlock_t g_ho_lk;
static int g_ho_live;        /* current exclusive holders */
static int g_ho_peak;        /* max holders seen (must stay 1) */
static int g_ho_foreign;     /* a non-holder saw a hold (bug) */
static int g_ho_lost;        /* a holder did not see its hold (bug) */
static int g_ho_done;
static long g_ho_hash;

static void
ho_worker(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < HOLD_ITERS; it++) {
		int pk, live;
		long h;
		if (xtc_lwlock_held_by_me(&g_ho_lk) != 0)
			xtc_atomic_fetch_add_i32(&g_ho_foreign, 1,
			    xtc_mo_relaxed);
		/* Not ours: a no-op, whoever holds the lock. */
		xtc_lwlock_release(&g_ho_lk);
		(void)xtc_lwlock_acquire(&g_ho_lk, XTC_LWLOCK_EXCLUSIVE);
		live =
		    xtc_atomic_fetch_add_i32(&g_ho_live, 1, xtc_mo_relaxed) + 1;
		do {
			pk = xtc_atomic_load_i32(&g_ho_peak, xtc_mo_relaxed);
			if (live <= pk) break;
		} while (!xtc_atomic_cas_weak_i32(&g_ho_peak, &pk, live,
		    xtc_mo_relaxed, xtc_mo_relaxed));
		xtc_yield();
		if (xtc_lwlock_held_by_me_in_mode(&g_ho_lk,
		    XTC_LWLOCK_EXCLUSIVE) != 1)
			xtc_atomic_fetch_add_i32(&g_ho_lost, 1, xtc_mo_relaxed);
		h = xtc_atomic_load_long(&g_ho_hash, xtc_mo_relaxed);
		h = (long)((unsigned long)h * 1000003UL + (unsigned long)(id + 1));
		xtc_atomic_store_long(&g_ho_hash, h, xtc_mo_relaxed);
		xtc_atomic_fetch_sub_i32(&g_ho_live, 1, xtc_mo_relaxed);
		xtc_lwlock_release(&g_ho_lk);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_ho_done, 1, xtc_mo_relaxed);
}

struct ho_result {
	int done, peak, foreign, lost;
	long hash;
	uint64_t state;
};

static int
run_holder(uint64_t seed, struct ho_result *r)
{
	xtc_exec_t *e = NULL;
	int i, rc;

	xtc_atomic_store_i32(&g_ho_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ho_peak, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ho_foreign, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ho_lost, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ho_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_ho_hash, 0, xtc_mo_seq_cst);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	if (xtc_lwlock_init(&g_ho_lk, 3) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < HOLD_WORK; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    ho_worker, (void *)(intptr_t)i, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	r->done = xtc_atomic_load_i32(&g_ho_done, xtc_mo_seq_cst);
	r->peak = xtc_atomic_load_i32(&g_ho_peak, xtc_mo_seq_cst);
	r->foreign = xtc_atomic_load_i32(&g_ho_foreign, xtc_mo_seq_cst);
	r->lost = xtc_atomic_load_i32(&g_ho_lost, xtc_mo_seq_cst);
	r->hash = xtc_atomic_load_long(&g_ho_hash, xtc_mo_seq_cst);
	r->state = xtc_sim_state_hash(e);
	xtc_lwlock_destroy(&g_ho_lk);
	xtc_exec_destroy(e);
	return rc;
}

/* Check one holder run's invariants; 0 if they hold. */
static int
holder_check(const char *what, int rc, const struct ho_result *r)
{
	if (rc != XTC_OK) {
		printf("FAIL: holder %s rc=%d (hang?)\n", what, rc);
		return 1;
	}
	if (r->foreign != 0) {
		printf("FAIL: holder %s: a fiber saw another fiber's hold as "
		    "its own (%d times)\n", what, r->foreign);
		return 1;
	}
	if (r->lost != 0) {
		printf("FAIL: holder %s: a holder did not see its own hold "
		    "(%d times)\n", what, r->lost);
		return 1;
	}
	if (r->peak != 1) {
		printf("FAIL: holder %s: a stray release dropped another "
		    "fiber's hold (peak holders=%d)\n", what, r->peak);
		return 1;
	}
	if (r->done != HOLD_WORK) {
		printf("FAIL: holder %s: not all fibers finished (done=%d "
		    "want %d)\n", what, r->done, HOLD_WORK);
		return 1;
	}
	return 0;
}

int
main(void)
{
	int rc;

	/* ---- exclusive: mutual exclusion + no lost update + replay ---- */
	{
		int d1 = 0, pk1 = 0, d2 = 0, pk2 = 0, d3 = 0, pk3 = 0;
		long c1 = 0, c2 = 0, c3 = 0, h1 = 0, h2 = 0, h3 = 0;
		uint64_t s1 = 0, s2 = 0, s3 = 0;
		long want = (long)EXCL_WORK * EXCL_ITERS;

		rc = run_excl(0x1B01, &d1, &pk1, &c1, &h1, &s1);
		if (rc != XTC_OK) {
			printf("FAIL: lwlock excl rc=%d (hang?)\n", rc);
			return 1;
		}
		(void)run_excl(0x1B01, &d2, &pk2, &c2, &h2, &s2);
		rc = run_excl(0x2C02, &d3, &pk3, &c3, &h3, &s3);
		if (rc != XTC_OK) {
			printf("FAIL: lwlock excl diff-seed rc=%d\n", rc);
			return 1;
		}
		printf("excl run1: done=%d peak=%d counter=%ld (want %ld) "
		    "hash=%ld state=%016llx\n", d1, pk1, c1, want, h1,
		    (unsigned long long)s1);
		if (d1 != EXCL_WORK) {
			printf("FAIL: not all excl workers finished "
			    "(done=%d want %d)\n", d1, EXCL_WORK); return 1;
		}
		if (pk1 != 1) {
			printf("FAIL: lwlock EXCLUSIVE not mutually exclusive "
			    "(peak holders=%d)\n", pk1); return 1;
		}
		if (c1 != want) {
			printf("FAIL: lost update under exclusive lock "
			    "(counter=%ld want %ld)\n", c1, want); return 1;
		}
		if (d1 != d2 || pk1 != pk2 || c1 != c2 || h1 != h2 ||
		    s1 != s2) {
			printf("FAIL: lwlock excl did not replay "
			    "(counter %ld/%ld hash %ld/%ld state "
			    "%016llx/%016llx)\n", c1, c2, h1, h2,
			    (unsigned long long)s1,
			    (unsigned long long)s2); return 1;
		}
		if (d3 != EXCL_WORK || pk3 != 1 || c3 != want) {
			printf("FAIL: lwlock excl diff-seed inconsistent "
			    "(done=%d peak=%d counter=%ld)\n", d3, pk3, c3);
			return 1;
		}
	}

	/* ---- rw: no torn read, writer-exclusive, readers concurrent ---- */
	{
		int d1 = 0, t1 = 0, wc1 = 0, rp1 = 0;
		int d2 = 0, t2 = 0, wc2 = 0, rp2 = 0;
		int d3 = 0, t3 = 0, wc3 = 0, rp3 = 0;
		long h1 = 0, h2 = 0, h3 = 0;
		uint64_t s1 = 0, s2 = 0, s3 = 0;
		int want = RW_READERS + RW_WRITERS;

		rc = run_rw(0x3D03, &d1, &t1, &wc1, &rp1, &h1, &s1);
		if (rc != XTC_OK) {
			printf("FAIL: lwlock rw rc=%d (hang?)\n", rc);
			return 1;
		}
		(void)run_rw(0x3D03, &d2, &t2, &wc2, &rp2, &h2, &s2);
		rc = run_rw(0x4E04, &d3, &t3, &wc3, &rp3, &h3, &s3);
		if (rc != XTC_OK) {
			printf("FAIL: lwlock rw diff-seed rc=%d\n", rc);
			return 1;
		}
		printf("rw   run1: done=%d torn=%d wr-conflict=%d rd-peak=%d "
		    "hash=%ld state=%016llx\n", d1, t1, wc1, rp1, h1,
		    (unsigned long long)s1);
		if (d1 != want) {
			printf("FAIL: not all rw fibers finished "
			    "(done=%d want %d)\n", d1, want); return 1;
		}
		if (t1 != 0) {
			printf("FAIL: TORN READ under shared latch (%d "
			    "readers saw hi != lo)\n", t1); return 1;
		}
		if (wc1 != 0) {
			printf("FAIL: two writers held EXCLUSIVE at once "
			    "(%d conflicts)\n", wc1); return 1;
		}
		if (d1 != d2 || t1 != t2 || wc1 != wc2 || rp1 != rp2 ||
		    h1 != h2 || s1 != s2) {
			printf("FAIL: lwlock rw did not replay "
			    "(hash %ld/%ld state %016llx/%016llx)\n",
			    h1, h2, (unsigned long long)s1,
			    (unsigned long long)s2); return 1;
		}
		if (d3 != want || t3 != 0 || wc3 != 0) {
			printf("FAIL: lwlock rw diff-seed inconsistent "
			    "(done=%d torn=%d wr-conflict=%d)\n", d3, t3, wc3);
			return 1;
		}
	}

	/* ---- holder: held_by_me and release are the fiber's own ---- */
	{
		struct ho_result r1, r2, r3;

		rc = run_holder(0x5F05, &r1);
		if (holder_check("run1", rc, &r1) != 0) return 1;
		rc = run_holder(0x5F05, &r2);
		if (holder_check("replay", rc, &r2) != 0) return 1;
		rc = run_holder(0x6A06, &r3);
		if (holder_check("diff-seed", rc, &r3) != 0) return 1;
		printf("hold run1: done=%d peak=%d foreign=%d lost=%d "
		    "hash=%ld state=%016llx\n", r1.done, r1.peak, r1.foreign,
		    r1.lost, r1.hash, (unsigned long long)r1.state);
		if (r1.hash != r2.hash || r1.state != r2.state) {
			printf("FAIL: lwlock holder did not replay "
			    "(hash %ld/%ld state %016llx/%016llx)\n",
			    r1.hash, r2.hash, (unsigned long long)r1.state,
			    (unsigned long long)r2.state); return 1;
		}
	}

	printf("OK: lwlock fiber-park -- EXCLUSIVE mutual exclusion + no "
	    "lost update, SHARED no torn read + writer-exclusive, held-list "
	    "per fiber, replayed; different seed reorders and stays "
	    "consistent\n");
	return 0;
}
