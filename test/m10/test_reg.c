/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_reg.c -- verifies M10.5 process registry.
 */

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_reg.h"
#include "xtc_alloc_audit.h" /* /reg_whereis_wait_loop_destroyed */
#include "xtc_runtime.h"
#include "xtc_int.h"
#include "os_thread.h"   /* the visit-lifetime test's second thread */
#include <pthread.h>

#include <string.h>

#include <stdint.h>
#include <stdio.h>

/* Mirror of reg.c's FNV-1a over a NUL-terminated name and its bucket
 * count, so the collision test can find names that land in the same
 * bucket without reaching into reg.c internals. */
#define REG_NBUCKETS 256u
static uint32_t
reg_hash(const char *s)
{
	uint32_t h = 2166136261u;
	for (; *s != '\0'; s++) {
		h ^= (uint8_t)*s;
		h *= 16777619u;
	}
	return h;
}

static MunitResult
test_reg_basic(const MunitParameter p[], void *d)
{
	xtc_reg_t *r;
	xtc_pid_t pid_a = { 0, 1, 1 }, pid_b = { 0, 2, 1 };
	xtc_pid_t got;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);
	munit_assert_int(xtc_reg_count(r), ==, 0);

	munit_assert_int(xtc_reg_put(r, "alpha", pid_a, NULL, 0), ==, XTC_OK);
	munit_assert_int(xtc_reg_register(r, "beta", pid_b), ==, XTC_OK);
	munit_assert_int(xtc_reg_count(r), ==, 2);

	/* Duplicate name rejected. */
	munit_assert_int(xtc_reg_put(r, "alpha", pid_b, NULL, 0), ==, XTC_E_EXIST);
	munit_assert_int(xtc_reg_register(r, "beta", pid_a), ==, XTC_E_EXIST);
	munit_assert_int(xtc_reg_register(NULL, "beta", pid_a), ==, XTC_E_INVAL);

	/* whereis */
	munit_assert_int(xtc_reg_get(r, "alpha", &got), ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(got, pid_a));
	munit_assert_int(xtc_reg_get(r, "beta", &got), ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(got, pid_b));
	munit_assert_int(xtc_reg_get(r, "missing", &got), ==, XTC_E_NOTFOUND);

	/* unregister */
	munit_assert_int(xtc_reg_del(r, "alpha", XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_get(r, "alpha", &got), ==, XTC_E_NOTFOUND);
	munit_assert_int(xtc_reg_del(r, "alpha", XTC_PID_NONE), ==, XTC_E_NOTFOUND);
	munit_assert_int(xtc_reg_count(r), ==, 1);

	/* Re-register under new pid OK. */
	munit_assert_int(xtc_reg_put(r, "alpha", pid_b, NULL, 0), ==, XTC_OK);
	munit_assert_int(xtc_reg_get(r, "alpha", &got), ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(got, pid_b));

	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/*
 * Collision test: register several names that all hash to the same
 * bucket (hash & (REG_NBUCKETS - 1)), and verify each is found and
 * removed independently.  Exercises chain walking and unlink-by-link
 * at the head, middle, and tail of a chain.
 */
static MunitResult
test_reg_collisions(const MunitParameter p[], void *d)
{
#define NCOLL 5
	xtc_reg_t *r;
	char names[NCOLL][32];
	xtc_pid_t pids[NCOLL];
	xtc_pid_t got;
	uint32_t target;
	int found = 0;
	long k;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	/* Find NCOLL distinct names whose hash lands in one bucket. */
	target = reg_hash("k0") & (REG_NBUCKETS - 1);
	for (k = 0; found < NCOLL && k < 5000000L; k++) {
		char cand[32];
		(void)snprintf(cand, sizeof cand, "k%ld", k);
		if ((reg_hash(cand) & (REG_NBUCKETS - 1)) == target) {
			(void)snprintf(names[found], sizeof names[found],
			    "%s", cand);
			pids[found].loop_id = 0;
			pids[found].local_id = (uint32_t)(found + 1);
			pids[found].gen = 1;
			found++;
		}
	}
	munit_assert_int(found, ==, NCOLL);

	/* All collide in the same bucket. */
	for (i = 1; i < NCOLL; i++)
		munit_assert_uint32(reg_hash(names[i]) & (REG_NBUCKETS - 1),
		    ==, target);

	/* Register all, then confirm each resolves to its own pid. */
	for (i = 0; i < NCOLL; i++)
		munit_assert_int(xtc_reg_put(r, names[i], pids[i], NULL, 0), ==,
		    XTC_OK);
	munit_assert_int(xtc_reg_count(r), ==, NCOLL);
	for (i = 0; i < NCOLL; i++) {
		munit_assert_int(xtc_reg_get(r, names[i], &got), ==,
		    XTC_OK);
		munit_assert_true(xtc_pid_eq(got, pids[i]));
	}

	/* Remove the first-inserted (chain tail) and a middle node; the
	 * rest must still resolve. */
	munit_assert_int(xtc_reg_del(r, names[0], XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_del(r, names[2], XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_count(r), ==, NCOLL - 2);
	munit_assert_int(xtc_reg_get(r, names[0], &got), ==, XTC_E_NOTFOUND);
	munit_assert_int(xtc_reg_get(r, names[2], &got), ==, XTC_E_NOTFOUND);
	for (i = 0; i < NCOLL; i++) {
		if (i == 0 || i == 2) continue;
		munit_assert_int(xtc_reg_get(r, names[i], &got), ==,
		    XTC_OK);
		munit_assert_true(xtc_pid_eq(got, pids[i]));
	}

	/* Remove the remaining nodes; bucket empties cleanly. */
	munit_assert_int(xtc_reg_del(r, names[1], XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_del(r, names[3], XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_del(r, names[4], XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_count(r), ==, 0);

	xtc_reg_destroy(r);
	return MUNIT_OK;
#undef NCOLL
}

/*
 * Scale test: register N names, look every one up, then unregister
 * them all.  Demonstrates the table works (and stays correct) far
 * past the bucket count, with chains hashed across all buckets.
 */
static MunitResult
test_reg_scale(const MunitParameter p[], void *d)
{
#define NSCALE 5000
	xtc_reg_t *r;
	xtc_pid_t got;
	char name[32];
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	for (i = 0; i < NSCALE; i++) {
		xtc_pid_t pid = { 0, (uint16_t)(i + 1), (uint32_t)(i + 1) };
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_put(r, name, pid, NULL, 0), ==, XTC_OK);
	}
	munit_assert_int(xtc_reg_count(r), ==, NSCALE);

	/* Every name resolves to the pid it was registered with. */
	for (i = 0; i < NSCALE; i++) {
		xtc_pid_t want = { 0, (uint16_t)(i + 1), (uint32_t)(i + 1) };
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_get(r, name, &got), ==, XTC_OK);
		munit_assert_true(xtc_pid_eq(got, want));
	}

	/* A name that was never registered misses. */
	munit_assert_int(xtc_reg_get(r, "svc-none", &got), ==, XTC_E_NOTFOUND);

	/* Unregister all; count returns to zero. */
	for (i = 0; i < NSCALE; i++) {
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_del(r, name, XTC_PID_NONE), ==, XTC_OK);
	}
	munit_assert_int(xtc_reg_count(r), ==, 0);
	munit_assert_int(xtc_reg_get(r, "svc-0", &got), ==, XTC_E_NOTFOUND);

	xtc_reg_destroy(r);
	return MUNIT_OK;
#undef NSCALE
}

static int
count_cb(xtc_pid_t pid, void *user)
{
	int *n = user;
	(void)pid;
	(*n)++;
	return 0;
}

static MunitResult
test_reg_dup_keys(const MunitParameter p[], void *d)
{
	xtc_reg_t *r = NULL;
	xtc_pid_t a = { 0, 1, 1 }, b = { 0, 2, 1 }, c = { 0, 3, 1 };
	int n;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	/* Three pids join one group key. */
	munit_assert_int(xtc_reg_put(r, "grp", a, NULL, XTC_REG_DUP), ==, XTC_OK);
	munit_assert_int(xtc_reg_put(r, "grp", b, NULL, XTC_REG_DUP), ==, XTC_OK);
	munit_assert_int(xtc_reg_put(r, "grp", c, NULL, XTC_REG_DUP), ==, XTC_OK);
	/* Idempotent re-add. */
	munit_assert_int(xtc_reg_put(r, "grp", a, NULL, XTC_REG_DUP), ==, XTC_OK);
	n = 0;
	munit_assert_int(xtc_reg_members(r, "grp", count_cb, &n), ==, 3);
	munit_assert_int(n, ==, 3);

	/* Leave one. */
	munit_assert_int(xtc_reg_del(r, "grp", b), ==, XTC_OK);
	n = 0;
	munit_assert_int(xtc_reg_members(r, "grp", count_cb, &n), ==, 2);
	/* Leaving a non-member is XTC_E_INVAL. */
	munit_assert_int(xtc_reg_del(r, "grp", b), ==, XTC_E_NOTFOUND);

	/* drop_pid: a pid in several groups + a unique name is removed from
	 * all of them in one call. */
	munit_assert_int(xtc_reg_put(r, "g2", a, NULL, XTC_REG_DUP), ==, XTC_OK);
	munit_assert_int(xtc_reg_put(r, "uniqueA", a, NULL, 0), ==, XTC_OK);
	/* a is now in: grp, g2, and the unique name uniqueA (3 entries). */
	munit_assert_int(xtc_reg_drop_pid(r, a), ==, 3);
	/* c remains in grp. */
	n = 0;
	munit_assert_int(xtc_reg_members(r, "grp", count_cb, &n), ==, 1);
	munit_assert_int(xtc_reg_drop_pid(r, a), ==, 0);   /* idempotent */

	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/* ---------- crash-aware registry (reaper auto-drops on DOWN) ---------- */

struct ca_ctx {
	xtc_reg_t  *reg;
	xtc_loop_t *loop;               /* checker stops it when done */
	int worker_gone_seen;           /* checker: entry absent after crash */
};

/* A worker that registers itself for monitored cleanup, then exits
 * (simulating a crash -- the entry must be auto-dropped). */
static void
ca_worker(void *arg)
{
	struct ca_ctx *c = arg;
	(void)xtc_reg_put(c->reg, "worker", xtc_self(), NULL, XTC_REG_MONITOR);
	/* exit immediately; the reaper's monitor -> DOWN -> drop_pid */
}

/* Checker: waits for the reaper to process the monitor request and the
 * worker's DOWN, then verifies "worker" is no longer resolvable. */
static void
ca_checker(void *arg)
{
	struct ca_ctx *c = arg;
	xtc_pid_t pid;
	int i;
	/* Poll: the reaper must (a) receive+arm the monitor, (b) receive the
	 * DOWN, (c) drop_pid.  Give it several scheduler turns. */
	for (i = 0; i < 200; i++) {
		if (xtc_reg_get(c->reg, "worker", &pid) != XTC_OK) {
			xtc_atomic_store_i32(&c->worker_gone_seen, 1,
			    xtc_mo_seq_cst);
			break;
		}
		xtc_proc_sleep(5LL * 1000 * 1000);   /* 5ms */
	}
	(void)xtc_loop_stop(c->loop);   /* let the blocked reaper's loop exit */
}

static MunitResult
test_reg_crash_aware(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_reg_t *r = NULL;
	struct ca_ctx c;
	xtc_pid_t reaper;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);
	c.reg = r;
	c.loop = loop;

	/* Spawn the reaper first so it publishes its pid before the worker
	 * registers-for-monitoring. */
	munit_assert_int(xtc_proc_spawn(loop, xtc_reg_reaper, r, NULL,
	    &reaper), ==, XTC_OK);
	/* Let the reaper register itself. */
	munit_assert_int(xtc_proc_spawn(loop, ca_worker, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ca_checker, &c, NULL, NULL),
	    ==, XTC_OK);

	/* The reaper loops forever (recv -1); the checker stops the loop
	 * once it has its answer, so xtc_loop_run returns. */
	(void)xtc_loop_run(loop);

	munit_assert_int(xtc_atomic_load_i32(&c.worker_gone_seen,
	                     xtc_mo_seq_cst),
	    ==, 1);

	xtc_reg_destroy(r);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * PLAN 19.27.12: a MONITORED registration must never be left without
 * monitoring.  The reaper's mailbox is capped at 1 and the reaper is not
 * scheduled until we yield, so every enrollment after the first finds it
 * full.  The contract: xtc_reg_put either establishes coverage and
 * returns XTC_OK, or rolls the name back and returns an error.  So after
 * every worker has died, NO name may remain whose put returned XTC_OK,
 * and no name at all may remain for a call that failed.
 *
 * Since 2.8 an enrollment is a library message with CONTROL admission
 * (src/inc/proc_int.h), so the full mailbox refuses none of them: all
 * three puts succeed and all three names go with their pids.  Through
 * 2.7 the second and third were refused (and rolled back); before 1.50
 * they returned XTC_OK and two names outlived their pids.
 */
static xtc_reg_t *g_rm_reg;
static int g_rm_rc[3], g_rm_stale_ok, g_rm_present_failed, g_rm_failed;

static void
rm_worker(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(20LL * 1000 * 1000);
}

static void
rm_driver(void *a)
{
	xtc_loop_t *loop = a;
	xtc_proc_opts_t o;
	xtc_pid_t reaper, w[3], dummy;
	char nm[8];
	int i;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.mailbox_cap = 1;
	(void)xtc_proc_spawn(loop, xtc_reg_reaper, g_rm_reg, &o, &reaper);
	(void)xtc_proc_sleep(1LL * 1000 * 1000);   /* let it publish itself */
	for (i = 0; i < 3; i++) {
		(void)xtc_proc_spawn(loop, rm_worker, NULL, NULL, &w[i]);
		snprintf(nm, sizeof nm, "w%d", i);
		g_rm_rc[i] = xtc_reg_put(g_rm_reg, nm, w[i], NULL, XTC_REG_MONITOR);
		if (g_rm_rc[i] != XTC_OK)
			g_rm_failed++;
	}
	(void)xtc_proc_sleep(200LL * 1000 * 1000);  /* workers die */
	for (i = 0; i < 3; i++) {
		int present;
		snprintf(nm, sizeof nm, "w%d", i);
		present = (xtc_reg_get(g_rm_reg, nm, &dummy) == XTC_OK);
		if (present && g_rm_rc[i] == XTC_OK) g_rm_stale_ok++;
		if (present && g_rm_rc[i] != XTC_OK) g_rm_present_failed++;
	}
	(void)xtc_exit_pid(reaper, 0);
}

static MunitResult
test_reg_mon_no_silent_loss(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	(void)p; (void)d;
	g_rm_stale_ok = g_rm_present_failed = g_rm_failed = 0;
	munit_assert_int(xtc_reg_create(&g_rm_reg), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, rm_driver, l, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	xtc_reg_destroy(g_rm_reg);

	/* The reaper's cap refused no enrollment. */
	munit_assert_int(g_rm_failed, ==, 0);
	/* The property: nothing registered "successfully" outlives its pid,
	 * and a failed registration leaves nothing behind. */
	munit_assert_int(g_rm_stale_ok, ==, 0);
	munit_assert_int(g_rm_present_failed, ==, 0);
	return MUNIT_OK;
}

/*
 * A name registered with XTC_REG_MONITOR goes when its proc does, also
 * when the proc exits while the reaper is monitoring it.  The reaper has
 * a loop of its own, and each proc exits after a pseudo-random spin.
 */
#define MR_PROCS 20000

static xtc_exec_t *g_mr_exec;
static xtc_reg_t *g_mr_reg;
static int g_mr_put_failed, g_mr_stale;

static void
mr_proc(void *arg)
{
	unsigned i = (unsigned)(uintptr_t)arg;
	volatile unsigned k;
	char name[32];

	(void)snprintf(name, sizeof name, "mr-%u", i);
	if (xtc_reg_put(g_mr_reg, name, xtc_self(), NULL, XTC_REG_MONITOR) !=
	    XTC_OK)
		xtc_atomic_fetch_add_i32(&g_mr_put_failed, 1, xtc_mo_relaxed);
	for (k = 0; k < i * 2654435761u % 3000; k++)
		;
}

static void
mr_driver(void *arg)
{
	xtc_pid_t pid;
	char name[32];
	void *m;
	size_t n;
	unsigned i;
	int tries = 0;
	(void)arg;

	/* A put before the reaper runs is a plain put, by design. */
	(void)xtc_proc_sleep(50LL * 1000 * 1000);
	for (i = 0; i < MR_PROCS; i++) {
		if (xtc_proc_spawn_monitor(xtc_exec_loop(g_mr_exec, 1), mr_proc,
		        (void *)(uintptr_t)i, NULL, &pid, NULL) != XTC_OK ||
		    xtc_recv(&m, &n, -1) != XTC_OK)
			break;
		free(m);
	}
	/* The reaper drops them in order; give a slow host 10 s in all. */
	for (i = 0; i < MR_PROCS; i++) {
		(void)snprintf(name, sizeof name, "mr-%u", i);
		while (xtc_reg_get(g_mr_reg, name, &pid) == XTC_OK &&
		    tries++ < 2000)
			(void)xtc_proc_sleep(5LL * 1000 * 1000);
		if (xtc_reg_get(g_mr_reg, name, &pid) == XTC_OK)
			g_mr_stale++;
	}
	(void)xtc_exec_stop(g_mr_exec);
}

static MunitResult
test_reg_mon_exit_race(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	g_mr_put_failed = g_mr_stale = 0;
	munit_assert_int(xtc_reg_create(&g_mr_reg), ==, XTC_OK);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &g_mr_exec), ==,
	    XTC_OK);
	xtc_exec_set_service_mode(g_mr_exec, 1);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(g_mr_exec, 2),
	    xtc_reg_reaper, g_mr_reg, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(g_mr_exec, 0), mr_driver,
	    NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(g_mr_exec), ==, XTC_OK);
	xtc_exec_destroy(g_mr_exec);
	xtc_reg_destroy(g_mr_reg);
	munit_assert_int(g_mr_put_failed, ==, 0);
	munit_assert_int(g_mr_stale, ==, 0);
	return MUNIT_OK;
}

/*
 * E-M11: lookups stay O(1) as the table grows.  Before 1.55.1 the 256
 * buckets were fixed, so at 200k names every whereis walked a ~780-node
 * chain: ~100x the cost at 1k names (measured 47 ns at 100 names, 5.1 us
 * at 100k).  The table now doubles at load factor 1.  Asserts both
 * correctness across many grows (unique + dup keys, drop_pid) and that
 * the per-lookup cost at 200k names is within 25x of that at 1k (best
 * of 3 timings).  The residual growth is cache misses on a table that no
 * longer fits in cache, not chain walks; the fixed table was ~700x.
 */
static int64_t
reg_lookup_ns(xtc_reg_t *r, int n)
{
	char name[32];
	xtc_pid_t got;
	int64_t best = INT64_MAX, t0, t;
	int rep, i;
	for (rep = 0; rep < 3; rep++) {
		t0 = xtc_clock_mono();
		for (i = 0; i < 100000; i++) {
			(void)snprintf(name, sizeof name, "svc-%d",
			    (int)(((int64_t)i * 7919) % n));
			munit_assert_int(xtc_reg_get(r, name, &got), ==,
			    XTC_OK);
		}
		t = xtc_clock_mono() - t0;
		if (t < best) best = t;
	}
	return best / 100000;
}

static int
reg_count_member(xtc_pid_t pid, void *user)
{
	(void)pid;
	(*(int *)user)++;
	return 0;
}

static MunitResult
test_reg_resize(const MunitParameter p[], void *d)
{
#define NBIG 200000
	xtc_reg_t *r;
	xtc_pid_t got, member = { 0, 7, 7 };
	char name[32];
	int64_t small_ns, big_ns;
	int i, seen = 0;
	(void)p; (void)d;

	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);
	for (i = 0; i < 1000; i++) {
		xtc_pid_t pid = { 0, 1, (uint32_t)(i + 1) };
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_put(r, name, pid, NULL, 0), ==, XTC_OK);
	}
	munit_assert_int(xtc_reg_put(r, "group", member, NULL, XTC_REG_DUP), ==, XTC_OK);
	small_ns = reg_lookup_ns(r, 1000);
	for (i = 1000; i < NBIG; i++) {
		xtc_pid_t pid = { 0, 1, (uint32_t)(i + 1) };
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_put(r, name, pid, NULL, 0), ==, XTC_OK);
	}
	munit_assert_int(xtc_reg_count(r), ==, NBIG + 1);
	for (i = 0; i < NBIG; i++) {
		xtc_pid_t want = { 0, 1, (uint32_t)(i + 1) };
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_get(r, name, &got), ==, XTC_OK);
		munit_assert_true(xtc_pid_eq(got, want));
	}
	/* Duplicate a registered name fails; the dup entry survived the
	 * rehashes. */
	munit_assert_int(xtc_reg_put(r, "svc-12345", member, NULL, 0), ==,
	    XTC_E_EXIST);
	munit_assert_int(xtc_reg_members(r, "group", reg_count_member, &seen),
	    ==, 1);
	munit_assert_int(xtc_reg_drop_pid(r, member), ==, 1);
	big_ns = reg_lookup_ns(r, NBIG);
	munit_logf(MUNIT_LOG_INFO, "whereis: %lld ns at 1k, %lld ns at %d",
	    (long long)small_ns, (long long)big_ns, NBIG);
	munit_assert_int64(big_ns, <=, 25 * (small_ns > 0 ? small_ns : 1));

	for (i = 0; i < NBIG; i++) {
		(void)snprintf(name, sizeof name, "svc-%d", i);
		munit_assert_int(xtc_reg_del(r, name, XTC_PID_NONE), ==, XTC_OK);
	}
	munit_assert_int(xtc_reg_count(r), ==, 0);
	xtc_reg_destroy(r);
	return MUNIT_OK;
#undef NBIG
}

/*
 * xtc_reg_put / xtc_reg_visit (2.2): an entry carries a caller-owned
 * value, and visit hands it to a callback under the registry lock.
 */
struct visit_acc {
	int       n;
	xtc_pid_t pid;
	void     *value;
	int       stop_after;
};

static int
visit_acc_fn(xtc_pid_t pid, void *value, void *user)
{
	struct visit_acc *a = user;
	a->n++;
	a->pid = pid;
	a->value = value;
	return a->stop_after != 0 && a->n >= a->stop_after;
}

static MunitResult
test_reg_put_visit(const MunitParameter p[], void *d)
{
	xtc_reg_t *r;
	xtc_pid_t pa = { 0, 1, 1 }, pb = { 0, 2, 1 }, got;
	int va = 1, vb = 2, n = -1;
	struct visit_acc acc;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&r), ==, XTC_OK);

	/* A unique name: the second put is XTC_E_EXIST, and the value comes
	 * back through visit.  whereis still resolves the pid. */
	munit_assert_int(xtc_reg_put(r, "b1", pa, &va, 0), ==, XTC_OK);
	munit_assert_int(xtc_reg_put(r, "b1", pb, &vb, 0), ==, XTC_E_EXIST);
	munit_assert_int(xtc_reg_put(r, "b1", pb, NULL, 0), ==, XTC_E_EXIST);
	memset(&acc, 0, sizeof acc);
	munit_assert_int(xtc_reg_visit(r, "b1", visit_acc_fn, &acc, &n), ==,
	    XTC_OK);
	munit_assert_int(n, ==, 1);
	munit_assert_true(xtc_pid_eq(acc.pid, pa));
	munit_assert_ptr_equal(acc.value, &va);
	munit_assert_int(xtc_reg_get(r, "b1", &got), ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(got, pa));

	/* A miss is XTC_E_NOTFOUND with a count of 0, and fn never runs. */
	memset(&acc, 0, sizeof acc);
	munit_assert_int(xtc_reg_visit(r, "nobody", visit_acc_fn, &acc, &n),
	    ==, XTC_E_NOTFOUND);
	munit_assert_int(n, ==, 0);
	munit_assert_int(acc.n, ==, 0);

	/* Removal by any of the existing calls removes the value with it. */
	munit_assert_int(xtc_reg_del(r, "b1", XTC_PID_NONE), ==, XTC_OK);
	munit_assert_int(xtc_reg_visit(r, "b1", visit_acc_fn, &acc, NULL), ==,
	    XTC_E_NOTFOUND);

	/* Duplicate-key members, each with its own value; the same
	 * (key, pid) again is idempotent and keeps the first value; a
	 * nonzero return stops the walk. */
	munit_assert_int(xtc_reg_put(r, "grp", pa, &va, XTC_REG_DUP), ==,
	    XTC_OK);
	munit_assert_int(xtc_reg_put(r, "grp", pb, &vb, XTC_REG_DUP), ==,
	    XTC_OK);
	munit_assert_int(xtc_reg_put(r, "grp", pb, &va, XTC_REG_DUP), ==,
	    XTC_OK);
	memset(&acc, 0, sizeof acc);
	munit_assert_int(xtc_reg_visit(r, "grp", visit_acc_fn, &acc, &n), ==,
	    XTC_OK);
	munit_assert_int(n, ==, 2);
	memset(&acc, 0, sizeof acc);
	acc.stop_after = 1;
	munit_assert_int(xtc_reg_visit(r, "grp", visit_acc_fn, &acc, &n), ==,
	    XTC_OK);
	munit_assert_int(n, ==, 1);
	munit_assert_int(xtc_reg_drop_pid(r, pb), ==, 1);
	memset(&acc, 0, sizeof acc);
	munit_assert_int(xtc_reg_visit(r, "grp", visit_acc_fn, &acc, &n), ==,
	    XTC_OK);
	munit_assert_int(n, ==, 1);
	munit_assert_ptr_equal(acc.value, &va);

	/* Argument checks. */
	munit_assert_int(xtc_reg_put(r, "x", pa, NULL, 0x80u), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_reg_put(NULL, "x", pa, NULL, 0), ==, XTC_E_INVAL);
	munit_assert_int(xtc_reg_visit(r, "x", NULL, NULL, &n), ==,
	    XTC_E_INVAL);
	munit_assert_int(n, ==, 0);
	xtc_reg_destroy(r);
	return MUNIT_OK;
}

/*
 * The lifetime guarantee the value slot exists for: an owner that
 * removes its entry before freeing the value cannot free it while a
 * visitor uses it.  One thread puts a fresh heap value, unregisters it
 * and frees it at once, in a loop; another visits the name and reads
 * through the value.  Under ASan a visitor that saw a freed value is a
 * heap-use-after-free; without ASan the value's magic word must always
 * be intact.  This is the PostgreSQL backend-interrupt pattern
 * (lookup + use under the registry lock).
 */
#define PV_MAGIC 0x5a17c0deu
struct pv_obj { unsigned magic; unsigned flips; };
static xtc_reg_t *g_pv_reg;
static int g_pv_stop, g_pv_bad, g_pv_hits;

static int
pv_visit_fn(xtc_pid_t pid, void *value, void *user)
{
	struct pv_obj *o = value;
	(void)pid; (void)user;
	if (o->magic != PV_MAGIC)
		g_pv_bad++;
	o->flips++;     /* the "set the interrupt bit" write */
	g_pv_hits++;
	return 0;
}

static void *
pv_visitor(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_pv_stop, xtc_mo_acquire))
		(void)xtc_reg_visit(g_pv_reg, "backend:7", pv_visit_fn, NULL,
		    NULL);
	return NULL;
}

static MunitResult
test_reg_visit_lifetime(const MunitParameter p[], void *d)
{
	__os_thread_t th = {0};
	xtc_pid_t pa = { 0, 7, 1 };
	int i;
	(void)p; (void)d;
	munit_assert_int(xtc_reg_create(&g_pv_reg), ==, XTC_OK);
	g_pv_stop = g_pv_bad = g_pv_hits = 0;
	munit_assert_int(__os_thread_create(&th, pv_visitor, NULL), ==, XTC_OK);
	for (i = 0; i < 200000; i++) {
		struct pv_obj *o;
		o = xtc_malloc(sizeof *o);
		munit_assert_not_null(o);
		o->magic = PV_MAGIC;
		o->flips = 0;
		munit_assert_int(xtc_reg_put(g_pv_reg, "backend:7", pa, o, 0),
		    ==, XTC_OK);
		munit_assert_int(xtc_reg_del(g_pv_reg, "backend:7", XTC_PID_NONE), ==,
		    XTC_OK);
		o->magic = 0;   /* poison, then free: a late visitor sees it */
		xtc_free(o);
	}
	xtc_atomic_store_i32(&g_pv_stop, 1, xtc_mo_release);
	munit_assert_int(__os_thread_join(&th, NULL), ==, XTC_OK);
	munit_assert_int(g_pv_bad, ==, 0);
	munit_logf(MUNIT_LOG_INFO, "visit_lifetime: %d visits", g_pv_hits);
	xtc_reg_destroy(g_pv_reg);
	return MUNIT_OK;
}

/*
 * xtc_reg_whereis_wait (2.2): parks until the name names a live pid
 * other than not_pid, woken by the registration.  A fiber waiter and a
 * plain-thread waiter both wake within a few ms of the register (the
 * timeout is 5 s); not_pid and a dead holder are skipped; timeout 0 and
 * a bounded timeout return XTC_E_AGAIN; a killed waiter is unlinked.
 */
#define WW_MS (1000LL * 1000)
static xtc_loop_t *g_ww_loop;
struct ww {
	xtc_reg_t *r;
	xtc_pid_t holder, got_fiber, got_thread, dead;
	int rc_fiber, rc_thread, rc_none, rc_bounded, rc_dead;
	int64_t fiber_ns, thread_ns;
	int thread_started;
};

static void
ww_holder(void *arg)
{
	void *m;
	size_t sz;
	(void)arg;
	(void)xtc_recv(&m, &sz, 2000 * WW_MS);
	xtc_free(m);
}

static void
ww_dead(void *arg)
{
	(void)arg;
}

static void
ww_waiter(void *arg)
{
	struct ww *w = arg;
	int64_t t0 = xtc_clock_mono();
	w->rc_fiber = xtc_reg_whereis_wait(w->r, "svc", XTC_PID_NONE,
	    5000 * WW_MS, &w->got_fiber);
	w->fiber_ns = xtc_clock_mono() - t0;
}

/* Parks in the wait until it is killed. */
static void
ww_victim(void *arg)
{
	struct ww *w = arg;
	xtc_pid_t p;
	(void)xtc_reg_whereis_wait(w->r, "never", XTC_PID_NONE, -1, &p);
}

static void *
ww_thread(void *arg)
{
	struct ww *w = arg;
	int64_t t0 = xtc_clock_mono();
	xtc_atomic_store_i32(&w->thread_started, 1, xtc_mo_seq_cst);
	w->rc_thread = xtc_reg_whereis_wait(w->r, "svc", XTC_PID_NONE,
	    5000 * WW_MS, &w->got_thread);
	w->thread_ns = xtc_clock_mono() - t0;
	return NULL;
}

static void
ww_driver(void *arg)
{
	struct ww *w = arg;
	xtc_pid_t p, victim;
	/* A name that names a dead pid is not a hit. */
	(void)xtc_proc_spawn(g_ww_loop, ww_dead, NULL, NULL, &w->dead);
	(void)xtc_proc_sleep(2 * WW_MS);
	(void)xtc_reg_put(w->r, "gone", w->dead, NULL, 0);
	w->rc_dead = xtc_reg_whereis_wait(w->r, "gone", XTC_PID_NONE, 0, &p);
	w->rc_none = xtc_reg_whereis_wait(w->r, "svc", XTC_PID_NONE, 0, &p);
	w->rc_bounded =
	    xtc_reg_whereis_wait(w->r, "svc", XTC_PID_NONE, 5 * WW_MS, &p);
	(void)xtc_proc_spawn(g_ww_loop, ww_waiter, w, NULL, NULL);
	(void)xtc_proc_spawn(g_ww_loop, ww_victim, w, NULL, &victim);
	while (!xtc_atomic_load_i32(&w->thread_started, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(1 * WW_MS);
	(void)xtc_proc_sleep(20 * WW_MS); /* all three parked */
	(void)xtc_exit_pid(victim, 1);
	(void)xtc_proc_spawn(g_ww_loop, ww_holder, NULL, NULL, &w->holder);
	(void)xtc_reg_put(w->r, "svc", w->holder, NULL, 0);
	(void)xtc_proc_sleep(20 * WW_MS);
	/* not_pid: the only holder is excluded, so no hit. */
	if (xtc_reg_whereis_wait(w->r, "svc", w->holder, 0, &p) != XTC_E_AGAIN)
		w->rc_none = 99;
	(void)xtc_send(w->holder, "q", 1);
}

static MunitResult
test_reg_whereis_wait(const MunitParameter p[], void *d)
{
	struct ww w;
	pthread_t th;
	(void)p;
	(void)d;
	memset(&w, 0, sizeof w);
	munit_assert_int(xtc_loop_create(&g_ww_loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&w.r), ==, XTC_OK);
	munit_assert_int(xtc_reg_whereis_wait(NULL, "x", XTC_PID_NONE, 0,
	                     &w.got_fiber),
	    ==, XTC_E_INVAL);
	munit_assert_int(pthread_create(&th, NULL, ww_thread, &w), ==, 0);
	munit_assert_int(xtc_proc_spawn(g_ww_loop, ww_driver, &w, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_ww_loop), ==, XTC_OK);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(w.rc_dead, ==, XTC_E_AGAIN);
	munit_assert_int(w.rc_none, ==, XTC_E_AGAIN);
	munit_assert_int(w.rc_bounded, ==, XTC_E_TIMEDOUT);
	munit_assert_int(w.rc_fiber, ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(w.got_fiber, w.holder));
	munit_assert_int(w.rc_thread, ==, XTC_OK);
	munit_assert_true(xtc_pid_eq(w.got_thread, w.holder));
	/* Woken by the registration (~20 ms after parking), not the 5 s
	 * timeout. */
	munit_assert_int64(w.fiber_ns, <, 1000 * WW_MS);
	munit_assert_int64(w.thread_ns, <, 1000 * WW_MS);
	xtc_reg_destroy(w.r);
	xtc_loop_destroy(g_ww_loop);
	return MUNIT_OK;
}

/*
 * A proc parked in xtc_reg_whereis_wait when its loop is destroyed
 * (davros report 67).  It never unwinds, so the scope finalizer that
 * unlinks its heap waiter from the registry never ran: the waiter and
 * its notify leaked, and a later registration of the name on a registry
 * that outlived the loop woke the waiter through its freed task
 * (AddressSanitizer: a heap-use-after-free in notify_give_locked).  The
 * loop's teardown now unlinks and frees the waiter.  Three orders: the
 * registry outlives the loop and the name is registered afterwards; the
 * registry is destroyed first, and the teardown must then not use what
 * the destroy freed; the registry is destroyed and the waiters are then
 * killed, so that they unwind and unlink themselves.  Two procs wait:
 * a destroyed registry is freed by the LAST waiter to leave it, and one
 * waiter cannot tell the last from the first.  The allocation auditor
 * sees nothing left, which also fails this test on the old library
 * without a sanitizer.
 */
enum { WD_LOOP_FIRST, WD_REG_FIRST, WD_REG_THEN_KILL, WD_ORDERS };
#define WD_WAITERS 2
static xtc_reg_t *g_wd_reg;
static xtc_pid_t g_wd_waiter[WD_WAITERS];
static int g_wd_parked, g_wd_returned, g_wd_order;

static void
wd_waiter(void *arg)
{
	xtc_pid_t p;
	(void)arg;
	(void)xtc_atomic_fetch_add_i32(&g_wd_parked, 1, xtc_mo_seq_cst);
	(void)xtc_reg_whereis_wait(g_wd_reg, "late", XTC_PID_NONE, XTC_FOREVER,
	    &p);
	(void)xtc_atomic_fetch_add_i32(&g_wd_returned, 1, xtc_mo_seq_cst);
}

static void
wd_stopper(void *arg)
{
	int i;

	(void)xtc_proc_sleep(5 * WW_MS); /* the waiters are parked */
	if (g_wd_order == WD_REG_THEN_KILL) {
		xtc_reg_destroy(g_wd_reg);
		for (i = 0; i < WD_WAITERS; i++)
			(void)xtc_exit_pid(g_wd_waiter[i], 1);
		(void)xtc_proc_sleep(5 * WW_MS); /* they have unwound */
	}
	(void)xtc_loop_stop(arg);
}

static void
wd_run(int order)
{
	xtc_loop_t *loop;
	xtc_pid_t stopper;
	int i;

	g_wd_order = order;
	xtc_atomic_store_i32(&g_wd_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wd_returned, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&g_wd_reg), ==, XTC_OK);
	for (i = 0; i < WD_WAITERS; i++)
		munit_assert_int(xtc_proc_spawn(loop, wd_waiter, NULL, NULL,
		    &g_wd_waiter[i]), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wd_stopper, loop, NULL,
	    &stopper), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (order == WD_LOOP_FIRST) {
		xtc_loop_destroy(loop);
		/* Wakes the name's waiters: none may be left. */
		munit_assert_int(xtc_reg_put(g_wd_reg, "late", stopper, NULL,
		    0), ==, XTC_OK);
		xtc_reg_destroy(g_wd_reg);
	} else {
		if (order == WD_REG_FIRST)
			xtc_reg_destroy(g_wd_reg);
		xtc_loop_destroy(loop);
	}
	munit_assert_int(xtc_atomic_load_i32(&g_wd_parked, xtc_mo_seq_cst), ==,
	    WD_WAITERS);
	munit_assert_int(xtc_atomic_load_i32(&g_wd_returned, xtc_mo_seq_cst),
	    ==, 0);
}

static MunitResult
test_reg_whereis_wait_loop_destroyed(const MunitParameter p[], void *d)
{
	size_t c0 = 0, c1 = 0;
	int order;
	(void)p;
	(void)d;

	/* Unaudited: the process-wide caches are made once. */
	wd_run(WD_LOOP_FIRST);
	for (order = 0; order < WD_ORDERS; order++) {
		munit_assert_int(xtc_runtime_set_alloc_audit(1), ==, XTC_OK);
		xtc_alloc_audit_stats(&c0, NULL);
		wd_run(order);
		xtc_alloc_audit_stats(&c1, NULL);
		(void)xtc_runtime_set_alloc_audit(0);
		munit_assert_size(c1, ==, c0);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/reg_basic", test_reg_basic, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_collisions", test_reg_collisions, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_scale", test_reg_scale, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_resize", test_reg_resize, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_dup_keys", test_reg_dup_keys, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_crash_aware", test_reg_crash_aware, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_mon_no_silent_loss", test_reg_mon_no_silent_loss, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_mon_exit_race", test_reg_mon_exit_race, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_put_visit", test_reg_put_visit, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_visit_lifetime", test_reg_visit_lifetime, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_whereis_wait", test_reg_whereis_wait, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reg_whereis_wait_loop_destroyed",
	    test_reg_whereis_wait_loop_destroyed, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m10.5/reg", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
