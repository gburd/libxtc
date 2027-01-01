/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_sup_backoff.c
 *	Deterministic Simulation Testing of a supervised child's restart
 *	backoff (2.4: xtc_child_spec_t.restart_delay_ns,
 *	restart_delay_max_ns, restart_reset_ns), on two loops under the
 *	simulator's virtual clock.
 *
 *	Scenarios (per seed):
 *	  delay   one_for_one, a child that dies at once on every start,
 *	          delay 10 ms doubling to 40 ms, budget 5: each restart waits
 *	          its delay (10, 20, 40, 40, 40 ms), the supervisor answers
 *	          an xtc_sup_add_child while a restart waits, and it gives up
 *	          on the sixth death with 5 restarts counted (planted as
 *	          SUP_BACKOFF_NODELAY: "a restart came before its backoff");
 *	  reset   the third incarnation stays up 150 ms, longer than
 *	          restart_reset_ns (100 ms), so the restart after it waits
 *	          the first delay again (10 ms, not 40) and the next 20 ms
 *	          (planted as SUP_BACKOFF_NORESET: "the backoff did not
 *	          reset after a healthy run");
 *	  group   one_for_all, three children on two loops, the middle one
 *	          dies: all three are down during its delay and come back
 *	          together once it has passed;
 *	  stop    xtc_sup_stop during a restart's delay: the child is never
 *	          restarted and the restart is not counted;
 *	  gstop   rest_for_one: the last child waits its 50 ms delay when
 *	          the first, with no delay of its own, dies; its group
 *	          waits for the last child's time, and an xtc_sup_stop
 *	          meanwhile restarts nothing and counts nothing;
 *	  retry   one_for_one, a child that runs 150 ms and dies, and the
 *	          allocation of its next two incarnations fails: each
 *	          failure is another death of the child, so the third try
 *	          comes after 10 + 20 + 40 ms (or, without a delay, after
 *	          twice 100 ms) and one restart is counted (planted as
 *	          SUP_RESPAWN_LOST: "a child whose restart failed was
 *	          lost");
 *	  nomem   every respawn fails: the supervisor gives up once the
 *	          failures have spent its budget, with no restart counted.
 *	Every scenario replays from its seed (a fingerprint of the virtual
 *	spawn times).
 *
 *	argv: [base [count]] -- seeds base+1 .. base+count (default 0 8).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_orc.h"
#include "xtc_proc.h"
#include "os_alloc.h" /* __os_alloc_set_hook: fail a respawn */
#include "sim_int.h"

#define N_LOOPS 2
#define MS (1000LL * 1000)
#define MAX_SPAWNS 16
#define N_KIDS 3

/* Virtual spawn times per child slot, and the run's fingerprint. */
static int64_t g_at[N_KIDS][MAX_SPAWNS];
static int g_n[N_KIDS];
static int g_n_order;  /* spawns so far, all slots */
static int g_add_late; /* the add_child reply took longer than 5 ms */
static int g_add_rc;
static xtc_supervisor_t *g_sup;
static int g_stopped; /* nomem: it had to be stopped */

enum scen {
	SC_DELAY,
	SC_RESET,
	SC_GROUP,
	SC_STOP,
	SC_GSTOP,
	SC_RETRY,  /* two respawns fail, with a restart delay */
	SC_RETRY0, /* the same without one */
	SC_NOMEM   /* every respawn fails */
};
static enum scen g_scen;

/* Respawns still to fail, and how many have.  A spawn's first allocation
 * is its proc, whose size run() learns from a spawn, so nothing else
 * fails (a park timer, a stack pool). */
static size_t g_proc_size;
static int g_fail, g_failed;

static void *
fail_calloc(size_t n, size_t sz)
{
	if (g_proc_size == 0)
		g_proc_size = n * sz;
	if (g_fail > 0 && n * sz == g_proc_size) {
		g_fail--;
		g_failed++;
		return NULL;
	}
	return calloc(n, sz);
}

static int64_t
now_ns(void)
{
	return xtc_clock_mono();
}

static void
idle(void *arg)
{
	(void)arg;
	for (;;)
		(void)xtc_proc_sleep(1000 * MS);
}

/* Record this spawn, then behave as the scenario's slot does. */
static void
kid(void *arg)
{
	int slot = (int)(intptr_t)arg;
	int k = g_n[slot];

	if (k < MAX_SPAWNS)
		g_at[slot][k] = now_ns();
	g_n[slot]++;
	g_n_order++;
	switch (g_scen) {
	case SC_DELAY:
		(void)xtc_exit_self(1);
		break;
	case SC_RESET:
		/* The third incarnation (k == 2) runs past restart_reset_ns. */
		if (k == 2)
			(void)xtc_proc_sleep(150 * MS);
		if (k < 4)
			(void)xtc_exit_self(1);
		idle(NULL);
		break;
	case SC_GROUP:
	case SC_STOP:
		/* Slot 1's first incarnation dies after a seeded 1-3 ms. */
		if (slot == 1 && k == 0) {
			(void)xtc_proc_sleep(
			    (int64_t)(1 +
			        __xtc_sim_rng_range(XTC_SIM_RNG_APP, 3)) *
			    MS);
			(void)xtc_exit_self(1);
		}
		idle(NULL);
		break;
	case SC_RETRY:
	case SC_RETRY0:
	case SC_NOMEM:
		if (k == 0) {
			(void)xtc_proc_sleep(150 * MS);
			g_fail = g_scen == SC_NOMEM ? 1000 : 2;
			(void)xtc_exit_self(1);
		}
		idle(NULL);
		break;
	case SC_GSTOP:
		/* Slot 2 dies after a seeded 1-3 ms, slot 0 at 10 ms, while
		 * slot 2 waits. */
		if (slot == 2 && k == 0) {
			(void)xtc_proc_sleep(
			    (int64_t)(1 +
			        __xtc_sim_rng_range(XTC_SIM_RNG_APP, 3)) *
			    MS);
			(void)xtc_exit_self(1);
		}
		if (slot == 0 && k == 0) {
			(void)xtc_proc_sleep(10 * MS);
			(void)xtc_exit_self(1);
		}
		idle(NULL);
		break;
	}
}

/* While the delay scenario's second restart waits (20 ms), add a
 * dynamic child: the reply must come at once. */
static void
adder(void *arg)
{
	xtc_child_spec_t s = XTC_CHILD_SPEC_INIT;
	xtc_pid_t pid;
	int64_t t0;
	(void)arg;
	while (g_n[0] < 2)
		(void)xtc_proc_sleep(MS);
	(void)xtc_proc_sleep(2 * MS);
	s.name = "extra";
	s.fn = idle;
	s.policy = XTC_RESTART_TEMPORARY;
	t0 = now_ns();
	g_add_rc = xtc_sup_add_child(g_sup, &s, &pid);
	if (now_ns() - t0 > 5 * MS)
		g_add_late = 1;
}

/* End the run: wait for the scenario's last event, then stop. */
static void
ender(void *arg)
{
	int i;
	(void)arg;
	switch (g_scen) {
	case SC_DELAY:
		return; /* the supervisor gives up by itself */
	case SC_NOMEM:
		/* So does this one, which ends the run with this fiber still
		 * here; a supervisor that does not is stopped. */
		for (i = 0; i < 2000; i++)
			(void)xtc_proc_sleep(MS);
		g_stopped = 1;
		break;
	case SC_RETRY:
	case SC_RETRY0:
		for (i = 0; i < 1000 && g_n[0] < 2; i++)
			(void)xtc_proc_sleep(MS);
		break;
	case SC_RESET:
		for (i = 0; i < 1000 && g_n[0] < 5; i++)
			(void)xtc_proc_sleep(MS);
		break;
	case SC_GROUP:
		for (i = 0; i < 1000 && g_n[2] < 2; i++)
			(void)xtc_proc_sleep(MS);
		break;
	case SC_STOP:
	case SC_GSTOP:
		/* Into the 50 ms delay, then stop. */
		while (g_n_order < N_KIDS)
			(void)xtc_proc_sleep(MS);
		(void)xtc_proc_sleep(25 * MS);
		break;
	}
	(void)xtc_proc_sleep(5 * MS);
	(void)xtc_sup_stop(g_sup);
}

struct result {
	int rc, alive, restarts, add_rc, add_late;
	uint64_t fp;
};

static int
run(uint64_t seed, enum scen sc, struct result *r)
{
	xtc_exec_t *e = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kids[N_KIDS];
	int i, j;
	int n = sc == SC_GROUP || sc == SC_STOP || sc == SC_GSTOP ? N_KIDS : 1;
	uint64_t fp = 1469598103934665603ULL;

	memset(g_at, 0, sizeof g_at);
	memset(g_n, 0, sizeof g_n);
	g_n_order = 0;
	g_add_late = 0;
	g_add_rc = -1;
	g_fail = g_failed = g_stopped = 0;
	g_scen = sc;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = N_LOOPS },
	        &e) != XTC_OK)
		return -1;
	for (i = 0; i < n; i++) {
		kids[i] = (xtc_child_spec_t)XTC_CHILD_SPEC_INIT;
		kids[i].name = "kid";
		kids[i].fn = kid;
		kids[i].arg = (void *)(intptr_t)i;
		kids[i].policy = XTC_RESTART_PERMANENT;
		kids[i].loop = i % N_LOOPS;
		kids[i].restart_delay_ns = 10 * MS;
		if (sc == SC_GROUP)
			kids[i].restart_delay_ns = 30 * MS;
		if (sc == SC_STOP || sc == SC_GSTOP)
			kids[i].restart_delay_ns = 50 * MS;
		kids[i].restart_delay_max_ns = 40 * MS;
		kids[i].restart_reset_ns = 100 * MS;
	}
	if (sc == SC_GSTOP || sc == SC_RETRY0)
		kids[0].restart_delay_ns = 0;
	opts.strategy = sc == SC_GROUP ? XTC_SUP_ONE_FOR_ALL :
	    sc == SC_GSTOP             ? XTC_SUP_REST_FOR_ONE :
	                                 XTC_SUP_ONE_FOR_ONE;
	opts.max_restarts = 5;
	opts.period_ns = 10LL * 1000 * MS;
	opts.exec = e;
	if (xtc_sup_start(xtc_exec_loop(e, 0), &opts, kids, n, &g_sup) !=
	    XTC_OK) {
		xtc_exec_destroy(e);
		return -1;
	}
	g_proc_size = 0;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), ender, NULL, NULL, NULL);
	if (sc == SC_DELAY)
		(void)xtc_proc_spawn(xtc_exec_loop(e, 1), adder, NULL, NULL,
		    NULL);
	r->rc = xtc_sim_exec_run(e, seed, 5000000);
	r->alive = xtc_sup_alive(g_sup);
	r->restarts = xtc_sup_n_restarts(g_sup);
	r->add_rc = g_add_rc;
	r->add_late = g_add_late;
	for (i = 0; i < N_KIDS; i++)
		for (j = 0; j < g_n[i] && j < MAX_SPAWNS; j++)
			fp = (fp ^ (uint64_t)g_at[i][j]) * 1099511628211ULL;
	r->fp = fp ^ xtc_sim_state_hash(e);
	(void)xtc_sup_join(g_sup, 0);
	xtc_exec_destroy(e);
	return 0;
}

/* The gap from spawn k to spawn k+1 of slot 0 is at least `want` and
 * less than want + 5 ms (the child dies at once, so the gap is the
 * delay plus cross-loop latency). */
static int
gap_ok(int k, int64_t want)
{
	int64_t g = g_at[0][k + 1] - g_at[0][k];
	return g >= want && g < want + 5 * MS;
}

static int
check_delay(uint64_t seed)
{
	static const int64_t want[5] = { 10, 20, 40, 40, 40 };
	struct result r;
	int k;

	if (run(seed, SC_DELAY, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: delay: run rc %d\n", r.rc), 1;
	if (g_n[0] != 6)
		return printf("FAIL: delay: %d starts, want 6\n", g_n[0]), 1;
	for (k = 0; k < 5; k++)
		if (!gap_ok(k, want[k] * MS)) {
			printf("FAIL: delay seed %llx: a restart came before "
			       "its backoff (restart %d after %lld us, want "
			       "%lld ms)\n",
			    (unsigned long long)seed, k + 1,
			    (long long)((g_at[0][k + 1] - g_at[0][k]) / 1000),
			    (long long)want[k]);
			return 1;
		}
	if (r.alive || r.restarts != 5)
		return printf("FAIL: delay: alive %d restarts %d, want 0 5\n",
		           r.alive, r.restarts),
		       1;
	if (r.add_rc != XTC_OK || r.add_late)
		return printf("FAIL: delay: add_child during a backoff rc %d "
		              "late %d (the mailbox was not served)\n",
		           r.add_rc, r.add_late),
		       1;
	return 0;
}

static int
check_reset(uint64_t seed)
{
	struct result r;

	if (run(seed, SC_RESET, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: reset: run rc %d\n", r.rc), 1;
	if (g_n[0] != 5)
		return printf("FAIL: reset: %d starts, want 5\n", g_n[0]), 1;
	/* Gaps: 10, 20, then a 150 ms run and 10 (reset, not 40), then 20
	 * (doubling again from the first delay). */
	if (!gap_ok(0, 10 * MS) || !gap_ok(1, 20 * MS) ||
	    !gap_ok(2, 160 * MS) || !gap_ok(3, 20 * MS)) {
		printf("FAIL: reset seed %llx: the backoff did not reset after "
		       "a healthy run (gaps %lld %lld %lld us)\n",
		    (unsigned long long)seed,
		    (long long)((g_at[0][1] - g_at[0][0]) / 1000),
		    (long long)((g_at[0][3] - g_at[0][2]) / 1000),
		    (long long)((g_at[0][4] - g_at[0][3]) / 1000));
		return 1;
	}
	return 0;
}

static int
check_group(uint64_t seed)
{
	struct result r;
	int i;

	if (run(seed, SC_GROUP, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: group: run rc %d\n", r.rc), 1;
	for (i = 0; i < N_KIDS; i++)
		if (g_n[i] != 2)
			return printf("FAIL: group: slot %d started %d times\n",
			           i, g_n[i]),
			       1;
	/* Back together once slot 1's 30 ms delay passed (it died 1-3 ms
	 * after its start): all three within 2 ms of each other.  The order
	 * they first run in is the cross-loop latency's, not the
	 * supervisor's, so it is not checked. */
	if (g_at[1][1] - g_at[1][0] < 31 * MS ||
	    llabs(g_at[0][1] - g_at[1][1]) > 2 * MS ||
	    llabs(g_at[2][1] - g_at[1][1]) > 2 * MS) {
		printf(
		    "FAIL: group seed %llx: a one_for_all group did not come "
		    "back together after the delay (at %lld %lld %lld "
		    "us, first %lld %lld %lld us)\n",
		    (unsigned long long)seed, (long long)(g_at[0][1] / 1000),
		    (long long)(g_at[1][1] / 1000),
		    (long long)(g_at[2][1] / 1000),
		    (long long)(g_at[0][0] / 1000),
		    (long long)(g_at[1][0] / 1000),
		    (long long)(g_at[2][0] / 1000));
		return 1;
	}
	if (r.restarts != 1)
		return printf("FAIL: group: restarts %d, want 1\n", r.restarts),
		       1;
	return 0;
}

static int
check_stop(uint64_t seed)
{
	struct result r;

	if (run(seed, SC_STOP, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: stop: run rc %d\n", r.rc), 1;
	if (g_n[1] != 1 || r.restarts != 0) {
		printf(
		    "FAIL: stop seed %llx: a stop during a backoff restarted "
		    "the child (starts %d, restarts %d)\n",
		    (unsigned long long)seed, g_n[1], r.restarts);
		return 1;
	}
	return 0;
}

/* A restart that waits for its group counts when it runs, even for a
 * child with no delay of its own, so a stop that cancels it leaves the
 * count at 0. */
static int
check_gstop(uint64_t seed)
{
	struct result r;

	if (run(seed, SC_GSTOP, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: gstop: run rc %d\n", r.rc), 1;
	if (g_n[0] != 1 || g_n[2] != 1 || r.restarts != 0) {
		printf("FAIL: gstop seed %llx: a stop cancelled a group "
		       "restart that was counted (starts %d %d %d, restarts "
		       "%d)\n",
		    (unsigned long long)seed, g_n[0], g_n[1], g_n[2],
		    r.restarts);
		return 1;
	}
	return 0;
}

/* A respawn that fails is another death of the child: tried again after
 * its next delay, and counted as a restart only when it succeeds. */
static int
check_retry(uint64_t seed, enum scen sc)
{
	int64_t want = (150 + (sc == SC_RETRY ? 10 + 20 + 40 : 100 + 100)) * MS;
	struct result r;

	if (run(seed, sc, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: retry: run rc %d\n", r.rc), 1;
	if (g_n[0] != 2) {
		printf("FAIL: retry seed %llx: a child whose restart failed "
		       "was lost (starts %d, restarts %d)\n",
		    (unsigned long long)seed, g_n[0], r.restarts);
		return 1;
	}
	if (g_failed != 2)
		return printf("FAIL: retry: %d respawns failed, want 2\n",
		           g_failed),
		       1;
	if (!gap_ok(0, want) || r.restarts != 1) {
		printf("FAIL: retry seed %llx: back after %lld us, want %lld; "
		       "restarts %d, want 1\n",
		    (unsigned long long)seed,
		    (long long)((g_at[0][1] - g_at[0][0]) / 1000),
		    (long long)(want / 1000), r.restarts);
		return 1;
	}
	return 0;
}

/* The budget of 5: the death and four failures fit, the fifth failure
 * does not. */
static int
check_nomem(uint64_t seed)
{
	struct result r;

	if (run(seed, SC_NOMEM, &r) != 0 || r.rc != XTC_OK)
		return printf("FAIL: nomem: run rc %d\n", r.rc), 1;
	if (g_stopped || r.alive || g_failed != 5 || g_n[0] != 1 ||
	    r.restarts != 0) {
		printf("FAIL: nomem seed %llx: gave up %d after %d failed "
		       "respawns, want 1 after 5 (starts %d, restarts %d)\n",
		    (unsigned long long)seed, !g_stopped && !r.alive, g_failed,
		    g_n[0], r.restarts);
		return 1;
	}
	return 0;
}

/* Run the scenario twice: same fingerprint. */
static int
replays(uint64_t seed, enum scen sc)
{
	struct result a, b;
	if (run(seed, sc, &a) != 0 || run(seed, sc, &b) != 0)
		return 0;
	return a.fp == b.fp && a.restarts == b.restarts;
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 0;
	int n = argc > 2 ? atoi(argv[2]) : 8, i, fails = 0;
	struct __os_alloc_hook hook;
	enum scen sc;

	if (__os_alloc_get_hook(&hook) != XTC_OK)
		return 1;
	hook.calloc = fail_calloc;
	if (__os_alloc_set_hook(&hook) != XTC_OK)
		return 1;

	for (i = 1; i <= n; i++) {
		uint64_t seed = (base + (uint64_t)i) * 0x9E3779B97F4A7C15ULL;
		if (check_delay(seed) || check_reset(seed) ||
		    check_group(seed) || check_stop(seed) ||
		    check_gstop(seed) || check_retry(seed, SC_RETRY) ||
		    check_retry(seed, SC_RETRY0) || check_nomem(seed)) {
			printf("  seed %llx (base offset %llu)\n",
			    (unsigned long long)seed,
			    (unsigned long long)(base + (uint64_t)i));
			fails++;
			continue;
		}
		for (sc = SC_DELAY; sc <= SC_NOMEM; sc++)
			if (!replays(seed, sc)) {
				printf("FAIL: scenario %d did not replay (seed "
				       "%llx)\n",
				    (int)sc, (unsigned long long)seed);
				fails++;
				break;
			}
	}
	if (fails != 0) {
		printf("FAIL: %d of %d seeds\n", fails, n);
		return 1;
	}
	printf("OK: supervisor restart backoff under DST -- %d seeds: each "
	       "restart waits its doubling delay, the backoff resets after a "
	       "healthy run, a one_for_all group comes back together after "
	       "the delay, a stop during a delay restarts nothing and "
	       "counts nothing (a group's too), the mailbox is served "
	       "meanwhile, a failed respawn is tried again and spends the "
	       "budget; all replay\n",
	    n);
	return 0;
}
