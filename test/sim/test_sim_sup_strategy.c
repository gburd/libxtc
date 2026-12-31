/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_sup_strategy.c
 *	Deterministic Simulation Testing of the L4 supervisor's full
 *	RESTART-STRATEGY MATRIX (src/orc/sup.c), driven by the seeded
 *	single-thread simulator.  test_sim_machine_death already covers
 *	one_for_one restart of a single child; this test covers the parts
 *	that were NOT under DST:
 *
 *	  - ONE_FOR_ALL: crashing one child restarts EVERY child (all
 *	    siblings are taken down and respawned together);
 *	  - REST_FOR_ONE: crashing child i restarts i and every child
 *	    started AFTER it, but NOT the ones before;
 *	  - restart POLICIES: PERMANENT restarts on any exit, TRANSIENT
 *	    restarts only on abnormal (reason != 0) exit, TEMPORARY never
 *	    restarts;
 *	  - restart INTENSITY: more than max_restarts crashes within
 *	    period_ns makes the supervisor give up and exit (it does not
 *	    restart forever);
 *	  - SUPERVISOR KILLED at a seeded step (0..9 ms, which lands in its
 *	    receive loop, inside a group restart's cleanup wait, or right
 *	    after one): no child outlives it, it reports !alive, and
 *	    xtc_sup_join frees it.  2.1.1 ran the shutdown inline after the
 *	    receive loop, so a kill left the children running and alive=1
 *	    (planted as SUP_NOHOOK).
 *
 *	  - GIVE-UP DRAIN (xtc_sup_opts_t.give_up_drain_ns, davros report
 *	    68): a supervisor that gives up with children alive asks each of
 *	    them to finish before it stops them (planted as
 *	    SUP_GIVEUP_NODRAIN), restarts nothing meanwhile, and stops a
 *	    child that ignores the request when the bound has passed, not
 *	    before and not later (planted as SUP_GIVEUP_NOBOUND).  A drain
 *	    that a shutdown has taken over (what xtc_app_shutdown does
 *	    first) no longer ends at that bound, but at the shutdown's stop
 *	    (planted as SUP_GIVEUP_KEEPBOUND).
 *
 *	  - on_child_down (2.2): every child death the supervisor owns is
 *	    reported to the hook exactly once -- the crashed child, the
 *	    siblings a one_for_all / rest_for_one restart kills, and the
 *	    children a stop kills -- and a sibling's report comes before
 *	    that sibling is respawned.  2.1 dropped a killed sibling's DOWN
 *	    (planted as SUP_HOOK_SIBLING).
 *
 *	Each scenario is a pure function of the seed (the crash timing is
 *	drawn from the sim RNG), so a repeated seed reproduces the exact
 *	same spawn counts and supervisor-alive outcome -- the FoundationDB
 *	replay property -- verified by a result fingerprint.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_app.h" /* XTC_APP_SHUTDOWN_MSG: the give-up drain */
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_orc.h"
#include "xtc_inspect.h"
#include "sim_int.h"

#define N_LOOPS 2
#define N_KIDS  4

/* Per-kid spawn counts (index = child slot).  A child bumps its slot on
 * every (re)spawn, so we can tell which children were restarted. */
static int g_spawns[N_KIDS];
static int g_running;        /* kids alive (their exit hook decrements) */
static int g_join_rc;        /* the scenario's final xtc_sup_join */
static int g_deaths[N_KIDS]; /* per-slot exits (each child's exit hook) */
static int g_reports[N_KIDS];/* per-slot on_child_down calls */
static int g_report_late;    /* a report after its slot's respawn */
static xtc_pid_t  g_pids[N_KIDS];
static xtc_supervisor_t *g_sup;

/* The give-up drain scenario (g_drain_ns > 0; virtual time): slot 0
 * spends the restart budget, and the give-up is its third death. */
#define DRAIN_NS (50 * 1000 * 1000LL)
#define DRAIN_SLACK_NS (10 * 1000 * 1000LL)
/* The takeover: 10 ms into the drain, and its stop 150 ms into it. */
#define TAKE_AT_NS (10 * 1000 * 1000LL)
#define TAKE_STOP_NS (150 * 1000 * 1000LL)
static int g_takeover;
static int64_t g_drain_ns;
static int64_t g_gave_up_at;      /* the give-up, from on_child_down */
static int64_t g_dead_at[N_KIDS]; /* each slot's exit after it */
static int g_asked[N_KIDS];       /* drain requests the slot took */
static int g_unasked;             /* died after it, never asked */
static int g_kind[N_KIDS];        /* the slot's last DOWN kind */

static void
kid_gone(void *arg)
{
	int idx = (int)(intptr_t)arg;
	xtc_atomic_fetch_sub_i32(&g_running, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_deaths[idx], 1, xtc_mo_seq_cst);
	if (g_gave_up_at != 0) {
		g_dead_at[idx] = xtc_clock_mono();
		if (g_asked[idx] == 0)
			g_unasked++;
	}
}

/* on_child_down: count by slot (spec->arg is the slot -- the per-child
 * identity), and check the report precedes the slot's next incarnation:
 * a slot's k-th death is reported while it has had exactly k spawns. */
static void
on_down(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	int idx = (int)(intptr_t)spec->arg;
	int nth;
	(void)sup;
	(void)user;
	if (idx < 0 || idx >= N_KIDS)
		return;
	nth = xtc_atomic_fetch_add_i32(&g_reports[idx], 1, xtc_mo_seq_cst) + 1;
	if (xtc_atomic_load_i32(&g_spawns[idx], xtc_mo_seq_cst) != nth)
		xtc_atomic_fetch_add_i32(&g_report_late, 1, xtc_mo_seq_cst);
	g_kind[idx] = (int)info->kind;
	if (g_drain_ns > 0 && idx == 0 && nth == 3)
		g_gave_up_at = xtc_clock_mono();
}

/* A supervised child: record pid, bump my spawn counter, park forever
 * (the supervisor kills me on stop / strategy takedown). */
static void
kid(void *arg)
{
	int idx = (int)(intptr_t)arg;
	g_pids[idx] = xtc_self();
	xtc_atomic_fetch_add_i32(&g_spawns[idx], 1, xtc_mo_seq_cst);
	if (xtc_proc_at_exit(kid_gone, arg) == XTC_OK)
		xtc_atomic_fetch_add_i32(&g_running, 1, xtc_mo_seq_cst);
	for (;;) {
		void *m = NULL;
		size_t sz = 0;
		(void)xtc_recv(&m, &sz, 50 * 1000 * 1000LL);
		if (m != NULL)
			free(m);
	}
}

/* The give-up drain's child: as kid, but it takes the drain request.
 * The last slot ignores it; the others finish after a seeded 1..3 ms. */
static void
drain_kid(void *arg)
{
	int idx = (int)(intptr_t)arg;
	g_pids[idx] = xtc_self();
	xtc_atomic_fetch_add_i32(&g_spawns[idx], 1, xtc_mo_seq_cst);
	if (xtc_proc_at_exit(kid_gone, arg) == XTC_OK)
		xtc_atomic_fetch_add_i32(&g_running, 1, xtc_mo_seq_cst);
	for (;;) {
		void *m = NULL;
		size_t sz = 0;
		int asked;
		if (xtc_recv(&m, &sz, 50 * 1000 * 1000LL) != XTC_OK)
			continue;
		asked = xtc_app_is_shutdown_msg(m, sz);
		xtc_free(m);
		if (!asked)
			continue;
		g_asked[idx]++;
		if (idx == N_KIDS - 1)
			continue;
		(void)xtc_proc_sleep(
		    (int64_t)(1 + __xtc_sim_rng_range(XTC_SIM_RNG_APP, 3)) *
		    1000 * 1000LL);
		return;
	}
}

/* sup.c, internal: what xtc_app_shutdown calls before its own drain.
 * A simulated run has no xtc_app_run, so no xtc_app_shutdown. */
void __xtc_sup_keep_draining(xtc_supervisor_t *sup);

/* A shutdown that arrives during the give-up's drain: it takes the
 * drain over, and stops the supervisor long after the drain's bound. */
static void
taker(void *arg)
{
	(void)arg;
	while (g_gave_up_at == 0)
		(void)xtc_proc_sleep(1000 * 1000LL);
	(void)xtc_proc_sleep(TAKE_AT_NS);
	__xtc_sup_keep_draining(g_sup);
	(void)xtc_proc_sleep(TAKE_STOP_NS - TAKE_AT_NS);
	(void)xtc_sup_stop(g_sup);
}

/* Kill child `victim` after a seeded delay, then settle and stop the
 * supervisor so the run quiesces.  reason != 0 == abnormal. */
struct reaper_arg { int victim; int reason; int64_t settle_ns; };

static void
reaper(void *arg)
{
	struct reaper_arg *ra = arg;
	int64_t delay = (int64_t)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 4) *
	    1000 * 1000LL;                       /* 0..3 ms, seeded */
	xtc_pid_t v;
	int tries;

	(void)xtc_proc_sleep(delay);
	/* Wait until the victim's initial spawn has recorded its pid, so a
	 * zero-delay draw does not race the child's first run.  Bounded, so
	 * a genuinely-never-spawned child still lets the run quiesce. */
	for (tries = 0; tries < 50; tries++) {
		v = g_pids[ra->victim];
		if (!xtc_pid_is_none(v))
			break;
		(void)xtc_proc_sleep(1000 * 1000LL);
	}
	v = g_pids[ra->victim];
	if (!xtc_pid_is_none(v))
		(void)xtc_exit_pid(v, ra->reason);

	(void)xtc_proc_sleep(ra->settle_ns);
	if (g_sup != NULL)
		(void)xtc_sup_stop(g_sup);
}

/* Kill the SAME child repeatedly to blow the restart-intensity budget. */
struct hammer_arg {
	int victim;
	int times;
	int64_t settle_ns;
};

static void
hammer(void *arg)
{
	struct hammer_arg *ha = arg;
	int i;
	for (i = 0; i < ha->times; i++) {
		xtc_pid_t v;
		int tries;
		(void)xtc_proc_sleep(
		    (int64_t)(1 + __xtc_sim_rng_range(XTC_SIM_RNG_APP, 2)) *
		    1000 * 1000LL);              /* 1..2 ms between kills */
		for (tries = 0; tries < 50; tries++) {
			v = g_pids[ha->victim];
			if (!xtc_pid_is_none(v))
				break;
			(void)xtc_proc_sleep(1000 * 1000LL);
		}
		v = g_pids[ha->victim];
		if (!xtc_pid_is_none(v))
			(void)xtc_exit_pid(v, 99);
	}
	/* Give the supervisor time to exceed intensity and exit on its own;
	 * if it survived (should not for the intensity case) stop it. */
	(void)xtc_proc_sleep(ha->settle_ns);
	if (g_sup != NULL && xtc_sup_alive(g_sup))
		(void)xtc_sup_stop(g_sup);
}

/* sup_kill: the supervisor proc, found as the one live proc that is
 * neither a kid nor the killer (the test spawns nothing else). */
static xtc_pid_t g_sup_pid;

static int
find_sup(const xtc_proc_info_t *info, void *u)
{
	int i;
	(void)u;
	if (xtc_pid_eq(info->pid, xtc_self()))
		return 0;
	for (i = 0; i < N_KIDS; i++)
		if (xtc_pid_eq(info->pid, g_pids[i]))
			return 0;
	g_sup_pid = info->pid;
	return 1;
}

/*
 * Kill the supervisor proc itself at a seeded step: crash child 1 first
 * (a one_for_all restart, whose cleanup wait sleeps), then kill the
 * supervisor 0..9 ms later.  The run must still quiesce: the killed
 * supervisor kills and waits for its children, and stops the executor.
 * A child that outlived it would keep the run alive until the step
 * budget, so `alive`, g_running and the run's rc all witness it.
 */
static void
sup_killer(void *arg)
{
	int64_t delay =
	    (int64_t)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 10) * 1000 * 1000LL;
	xtc_pid_t v;
	int tries;
	(void)arg;
	for (tries = 0; tries < 50; tries++) {
		v = g_pids[1];
		if (!xtc_pid_is_none(v))
			break;
		(void)xtc_proc_sleep(1000 * 1000LL);
	}
	g_sup_pid = XTC_PID_NONE;
	(void)xtc_inspect_procs(find_sup, NULL);
	if (!xtc_pid_is_none(g_pids[1]))
		(void)xtc_exit_pid(g_pids[1], 99);
	(void)xtc_proc_sleep(delay);
	(void)xtc_exit_pid(g_sup_pid, 9);
}

/* Run one scenario.  strategy/policy/victim/reason configure the crash;
 * hammer_times>0 selects the intensity scenario.  Returns the sup-alive
 * flag in *out_alive and the total restart count in *out_restarts. */
static int
run_scenario(uint64_t seed, xtc_restart_strategy_t strat,
    xtc_restart_policy_t policy, int victim, int reason, int max_restarts,
    int hammer_times, int kill_sup, int *out_alive, int *out_restarts,
    uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kids[N_KIDS];
	struct reaper_arg ra;
	struct hammer_arg ha;
	int i, rc;

	for (i = 0; i < N_KIDS; i++) {
		xtc_atomic_store_i32(&g_spawns[i], 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_deaths[i], 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_reports[i], 0, xtc_mo_seq_cst);
		g_pids[i] = (xtc_pid_t){0};
	}
	xtc_atomic_store_i32(&g_running, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_report_late, 0, xtc_mo_seq_cst);
	g_sup = NULL;
	g_gave_up_at = 0;
	g_unasked = 0;
	memset(g_dead_at, 0, sizeof g_dead_at);
	memset(g_asked, 0, sizeof g_asked);
	memset(g_kind, 0, sizeof g_kind);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;

	for (i = 0; i < N_KIDS; i++) {
		memset(&kids[i], 0, sizeof(kids[i]));
		kids[i].size = sizeof kids[i];
		kids[i].name = "kid";
		kids[i].fn = g_drain_ns > 0 ? drain_kid : kid;
		kids[i].arg = (void *)(intptr_t)i;
		kids[i].policy = policy;
		kids[i].loop = i % N_LOOPS;
	}

	opts.strategy = strat;
	opts.max_restarts = max_restarts;
	opts.period_ns = 1000LL * 1000 * 1000;   /* 1 s window */
	opts.exec = e;
	opts.on_child_down = on_down;
	opts.give_up_drain_ns = g_drain_ns;

	if (xtc_sup_start(xtc_exec_loop(e, 0), &opts, kids, N_KIDS,
	    &g_sup) != XTC_OK) {
		xtc_exec_destroy(e);
		return -1;
	}

	if (kill_sup) {
		(void)xtc_proc_spawn(xtc_exec_loop(e, 1), sup_killer, NULL,
		    NULL, NULL);
	} else if (hammer_times > 0) {
		ha.victim = victim;
		ha.times = hammer_times;
		/* A drain that never ends is stopped long after its bound. */
		ha.settle_ns = (g_drain_ns > 0 ? 500 : 30) * 1000 * 1000LL;
		(void)xtc_proc_spawn(xtc_exec_loop(e, 1), hammer, &ha,
		    NULL, NULL);
		if (g_takeover)
			(void)xtc_proc_spawn(xtc_exec_loop(e, 1), taker, NULL,
			    NULL, NULL);
	} else {
		ra.victim = victim;
		ra.reason = reason;
		ra.settle_ns = 20 * 1000 * 1000LL;   /* 20 ms settle */
		(void)xtc_proc_spawn(xtc_exec_loop(e, 1), reaper, &ra,
		    NULL, NULL);
	}

	rc = xtc_sim_exec_run(e, seed, 5000000);

	if (out_alive != NULL)
		*out_alive = (g_sup != NULL) ? xtc_sup_alive(g_sup) : 0;
	if (out_restarts != NULL)
		*out_restarts = (g_sup != NULL) ? xtc_sup_n_restarts(g_sup) : 0;
	if (out_state != NULL)
		*out_state = xtc_sim_state_hash(e);

	/* Reclaim the supervisor struct.  The exec has stopped, so the
	 * supervisor fiber is no longer running; a poll-once join (called
	 * from outside the supervisor loop) frees it -- otherwise the
	 * struct + its children/recent_restarts arrays leak (ASan). */
	g_join_rc = XTC_E_INVAL;
	if (g_sup != NULL) {
		g_join_rc = xtc_sup_join(g_sup, 0);
		/* AGAIN: still running, so not freed; leak it rather than
		 * free it under its proc (the 2.1.1 killed-sup case). */
		g_sup = NULL;
	}

	xtc_exec_destroy(e);
	return rc;
}

/* Fingerprint the observable outcome for replay checking. */
/* Every child death was reported once, and no report came after its
 * slot's respawn.  Prints the first violation. */
static int
hook_ok(uint64_t seed, const char *what)
{
	int i;
	for (i = 0; i < N_KIDS; i++) {
		int dd = xtc_atomic_load_i32(&g_deaths[i], xtc_mo_seq_cst);
		int rr = xtc_atomic_load_i32(&g_reports[i], xtc_mo_seq_cst);
		if (dd != rr) {
			printf("  seed 0x%016llx: %s: on_child_down missed "
			       "deaths: slot %d died %d times, reported %d\n",
			    (unsigned long long)seed, what, i, dd, rr);
			return 0;
		}
	}
	if (xtc_atomic_load_i32(&g_report_late, xtc_mo_seq_cst) != 0) {
		printf("  seed 0x%016llx: %s: on_child_down reported %d "
		       "deaths after the respawn\n", (unsigned long long)seed,
		    what, xtc_atomic_load_i32(&g_report_late, xtc_mo_seq_cst));
		return 0;
	}
	return 1;
}

/*
 * The give-up drain: slot 0 is killed until the budget of 2 is spent.
 * At its third death the three other children are alive; each is asked
 * to finish before any is stopped, slots 1 and 2 end by themselves, and
 * slot 3, which ignores the request, is stopped when the bound has
 * passed; or, with `takeover`, when the shutdown that took the drain
 * over stops the supervisor, 150 ms into a drain bounded at 50 ms.
 * Returns 1 when all of it held, and the run's fingerprint.
 */
static int
drain_ok(uint64_t seed, int takeover, uint64_t *out_fp)
{
	int alive = 0, restarts = 0, rc, i, ok = 1;
	uint64_t st = 0, fp;
	int64_t took, want = takeover ? TAKE_STOP_NS : DRAIN_NS;

	g_drain_ns = DRAIN_NS;
	g_takeover = takeover;
	rc = run_scenario(seed, XTC_SUP_ONE_FOR_ONE, XTC_RESTART_PERMANENT, 0,
	    99, 2, 5, 0, &alive, &restarts, &st);
	g_drain_ns = 0;
	g_takeover = 0;
	took = g_dead_at[N_KIDS - 1] - g_gave_up_at;
	fp = st * 1099511628211ull ^ (uint64_t)took;
	for (i = 0; i < N_KIDS; i++)
		fp = (fp ^ (uint64_t)g_dead_at[i]) * 1099511628211ull;
	*out_fp = fp;
	if (rc != XTC_OK || alive != 0 || restarts != 2 || g_gave_up_at == 0) {
		printf("  seed 0x%016llx: give-up drain: rc=%d alive=%d "
		       "restarts=%d gave up at %lld\n",
		    (unsigned long long)seed, rc, alive, restarts,
		    (long long)g_gave_up_at);
		return 0;
	}
	if (g_unasked != 0) {
		printf("  seed 0x%016llx: a give-up killed a child it had not "
		       "asked to drain (%d of %d)\n",
		    (unsigned long long)seed, g_unasked, N_KIDS - 1);
		return 0;
	}
	for (i = 1; i < N_KIDS; i++) {
		int want = i == N_KIDS - 1 ? XTC_DOWN_KIND_KILLED :
		                             XTC_DOWN_KIND_CLEAN;
		if (g_asked[i] != 1 || g_kind[i] != want ||
		    xtc_atomic_load_i32(&g_spawns[i], xtc_mo_seq_cst) != 1) {
			printf("  seed 0x%016llx: give-up drain: slot %d asked "
			       "%d times, ended with kind %d (want %d), "
			       "spawned %d times\n",
			    (unsigned long long)seed, i, g_asked[i], g_kind[i],
			    want,
			    xtc_atomic_load_i32(&g_spawns[i], xtc_mo_seq_cst));
			ok = 0;
		}
	}
	if (takeover && took < want) {
		printf("  seed 0x%016llx: a drain that a shutdown took over "
		       "was cut at the give-up's bound (the deaf child was "
		       "stopped after %lld us, the shutdown's stop came at "
		       "%lld us)\n",
		    (unsigned long long)seed, (long long)(took / 1000),
		    (long long)(want / 1000));
		ok = 0;
	} else if (took > want + DRAIN_SLACK_NS) {
		printf("  seed 0x%016llx: a give-up's drain outlasted its "
		       "bound (the deaf child was stopped after %lld us, "
		       "bound %lld us)\n",
		    (unsigned long long)seed, (long long)(took / 1000),
		    (long long)(want / 1000));
		ok = 0;
	} else if (took < DRAIN_NS) {
		printf("  seed 0x%016llx: a give-up's drain ended before its "
		       "bound (the deaf child was stopped after %lld us, "
		       "bound %lld us)\n",
		    (unsigned long long)seed, (long long)(took / 1000),
		    (long long)(DRAIN_NS / 1000));
		ok = 0;
	}
	return hook_ok(seed, "give-up drain") && ok;
}

static uint64_t
fingerprint(int alive, int restarts, uint64_t state, int rc)
{
	uint64_t fp = 1469598103934665603ull;
	int i;
#define MIX(v) do { fp ^= (uint64_t)(v); fp *= 1099511628211ull; } while (0)
	for (i = 0; i < N_KIDS; i++)
		MIX(xtc_atomic_load_i32(&g_spawns[i], xtc_mo_seq_cst));
	MIX(alive); MIX(restarts); MIX(state); MIX(rc);
#undef MIX
	return fp;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0x5570; /* "Sup" */
	int n = 16, i, fails = 0;

	if (argc > 1) base = strtoull(argv[1], NULL, 0);
	if (argc > 2) n = atoi(argv[2]);

	printf("== supervisor-strategy DST: %d seeds from base 0x%llx ==\n",
	    n, (unsigned long long)base);

	for (i = 0; i < n; i++) {
		uint64_t seed = base + (uint64_t)i * 0x9E3779B97F4A7C15ull;
		int alive = 0, restarts = 0, pass = 1, rc;
		uint64_t st = 0, fp, fp2, dfp = 0, dfp2 = 0;
		int s0, s1, s2, s3;

		/* --- ONE_FOR_ALL: crash child 1 -> ALL restart. --- */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ALL,
		    XTC_RESTART_PERMANENT, 1, 99, 10, 0, 0, &alive, &restarts,
		    &st);
		fp = fingerprint(alive, restarts, st, rc);
		s0 = xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst);
		s1 = xtc_atomic_load_i32(&g_spawns[1], xtc_mo_seq_cst);
		s2 = xtc_atomic_load_i32(&g_spawns[2], xtc_mo_seq_cst);
		s3 = xtc_atomic_load_i32(&g_spawns[3], xtc_mo_seq_cst);
		if (rc != XTC_OK) { pass = 0; }
		/* every child spawned at least twice (initial + restart). */
		else if (!(s0 >= 2 && s1 >= 2 && s2 >= 2 && s3 >= 2))
			pass = 0;
		if (!hook_ok(seed, "one_for_all"))
			pass = 0;

		/* --- REST_FOR_ONE: crash child 2 -> 2 and 3 restart, 0/1 do
		 * NOT (they started before the victim). --- */
		rc = run_scenario(seed, XTC_SUP_REST_FOR_ONE,
		    XTC_RESTART_PERMANENT, 2, 99, 10, 0, 0, &alive, &restarts,
		    &st);
		s0 = xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst);
		s1 = xtc_atomic_load_i32(&g_spawns[1], xtc_mo_seq_cst);
		s2 = xtc_atomic_load_i32(&g_spawns[2], xtc_mo_seq_cst);
		s3 = xtc_atomic_load_i32(&g_spawns[3], xtc_mo_seq_cst);
		if (rc != XTC_OK) pass = 0;
		else if (!(s0 == 1 && s1 == 1 && s2 >= 2 && s3 >= 2))
			pass = 0;
		if (!hook_ok(seed, "rest_for_one"))
			pass = 0;

		/* --- TEMPORARY policy: crashed child is NEVER restarted. --- */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ONE,
		    XTC_RESTART_TEMPORARY, 0, 99, 10, 0, 0, &alive, &restarts,
		    &st);
		s0 = xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst);
		if (rc != XTC_OK) pass = 0;
		else if (s0 != 1) pass = 0;     /* spawned once, never again */
		if (!hook_ok(seed, "temporary"))
			pass = 0;

		/* --- TRANSIENT policy + NORMAL exit (reason 0): NO restart. */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ONE,
		    XTC_RESTART_TRANSIENT, 0, 0, 10, 0, 0, &alive, &restarts,
		    &st);
		s0 = xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst);
		if (rc != XTC_OK) pass = 0;
		else if (s0 != 1) pass = 0;     /* normal exit -> no restart */

		/* --- TRANSIENT policy + ABNORMAL exit (reason != 0): restart. */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ONE,
		    XTC_RESTART_TRANSIENT, 0, 99, 10, 0, 0, &alive, &restarts,
		    &st);
		s0 = xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst);
		if (rc != XTC_OK) pass = 0;
		else if (s0 < 2) pass = 0;      /* abnormal exit -> restart */

		/* --- INTENSITY: hammer child 0 more than max_restarts=2 in
		 * the window -> supervisor gives up and is NOT alive. --- */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ONE,
		    XTC_RESTART_PERMANENT, 0, 99, 2, 5, 0, &alive, &restarts,
		    &st);
		if (rc != XTC_OK) pass = 0;
		else if (alive != 0) pass = 0;  /* must have exited */
		else if (restarts != 2) {
			/* The restarts that ran, not the refused third. */
			printf("  seed 0x%016llx: a give-up counted %d restarts, "
			       "want 2\n",
			    (unsigned long long)seed, restarts);
			pass = 0;
		}

		/* --- GIVE-UP DRAIN: the children alive at a give-up are
		 * asked to finish, within the bound; and it replays. --- */
		if (!drain_ok(seed, 0, &dfp))
			pass = 0;
		else if (!drain_ok(seed, 0, &dfp2) || dfp2 != dfp) {
			printf("  seed 0x%016llx: the give-up drain did not "
			       "replay\n",
			    (unsigned long long)seed);
			pass = 0;
		}
		/* ... and one a shutdown takes over ends at the shutdown's
		 * stop, not at the give-up's bound. */
		if (!drain_ok(seed, 1, &dfp))
			pass = 0;
		else if (!drain_ok(seed, 1, &dfp2) || dfp2 != dfp) {
			printf("  seed 0x%016llx: the taken-over drain did "
			       "not replay\n",
			    (unsigned long long)seed);
			pass = 0;
		}

		/* --- SUPERVISOR KILLED at a seeded step: it takes its
		 * children with it, reports !alive, and the run quiesces. */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ALL,
		    XTC_RESTART_PERMANENT, 1, 99, 10, 0, 1, &alive, &restarts,
		    &st);
		if (rc != XTC_OK || alive != 0 ||
		    xtc_atomic_load_i32(&g_running, xtc_mo_seq_cst) != 0 ||
		    g_join_rc != XTC_OK) {
			printf("  seed 0x%016llx: children outlived a killed "
			       "supervisor (alive=%d running=%d join=%d "
			       "rc=%d)\n",
			    (unsigned long long)seed, alive,
			    xtc_atomic_load_i32(&g_running, xtc_mo_seq_cst),
			    g_join_rc, rc);
			pass = 0;
		}

		/* --- REPLAY: the ONE_FOR_ALL scenario reproduces. --- */
		rc = run_scenario(seed, XTC_SUP_ONE_FOR_ALL,
		    XTC_RESTART_PERMANENT, 1, 99, 10, 0, 0, &alive, &restarts,
		    &st);
		fp2 = fingerprint(alive, restarts, st, rc);
		if (fp2 != fp) pass = 0;

		if (!pass) {
			printf("  seed 0x%016llx: FAIL "
			       "(last spawns %d/%d/%d/%d alive=%d restarts=%d "
			       "rc=%d)\n",
			    (unsigned long long)seed,
			    xtc_atomic_load_i32(&g_spawns[0], xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_spawns[1], xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_spawns[2], xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_spawns[3], xtc_mo_seq_cst),
			    alive, restarts, rc);
			fails++;
		}
	}

	if (fails == 0) {
		printf(
		    "OK: supervisor-strategy DST -- %d seeds, all strategy/"
		    "policy/intensity invariants hold, a give-up with a drain "
		    "asks its children first and keeps its bound unless a "
		    "shutdown took the drain over, a "
		    "supervisor killed at "
		    "a seeded step takes its children with it, every child "
		    "death reaches on_child_down once and before its "
		    "respawn, and replay\n",
		    n);
		return 0;
	}
	printf("FAIL: %d/%d supervisor-strategy seeds failed\n", fails, n);
	return 1;
}
