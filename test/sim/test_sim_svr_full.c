#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_svr.h"
#include "xtc_fsm.h"
#include "xtc_orc.h"
#include "sim_int.h"

/*
 * test/sim/test_sim_svr_full.c
 *	A library reply to a caller that waits for it is never lost to a
 *	full mailbox (davros report 41).
 *
 *	xtc_svr_reply, xtc_fsm_reply and the supervisor's add_child reply
 *	go to an in-proc caller's mailbox, and the caller waits on the
 *	reply's tag.  Through v2026.12.07 those replies were ordinary
 *	sends: a caller whose mailbox was at its cap, or a send the
 *	simulator's proc.mbox.spurious_full buggify refused, lost its
 *	reply, and a caller with timeout -1 waited forever on a live
 *	server.  A reply now bypasses the cap as a DOWN does.
 *
 *	Workload, per seed: an xtc_svr, an xtc_fsm and a supervisor on loop
 *	0; N_CLIENTS client procs on the other loops, each with mailbox_cap
 *	4 and a filler proc that sends it junk, so its mailbox (junk the
 *	selective reply waits leave in the save queue) is at its cap while
 *	it waits.  Each client makes N_OPS calls, rotating xtc_svr_call and
 *	xtc_fsm_call with timeout -1 and xtc_sup_add_child, and retries
 *	only a REQUEST the server's mailbox refused.  Buggify is on for
 *	every site (spurious_full refuses a quarter of the ordinary sends),
 *	cross-loop deliveries take a seeded latency, and the edge from loop
 *	0 to the last loop is cut one way, so the replies to that loop's
 *	clients must cross a partition the way a DOWN does.
 *
 *	INVARIANT: every client finishes every call within a virtual-time
 *	budget far above what the workload needs (a lost reply leaves its
 *	caller waiting past it), and the run replays from its seed.
 *	Planted bug 229 (REPLYCAP) sends the replies as ordinary messages
 *	again and must fail here with "a call was never answered".
 *
 *	Then the three are stopped, and each must be gone within STOP_MS of
 *	virtual time.  A stop kick is a library message too (2.8): sent as
 *	an ordinary one, the spurious-full buggify refused it and the stop
 *	waited for the server's 100 ms receive poll.  Planted bug 243
 *	(STOPKICKCAP) sends the kicks as ordinary messages again and must
 *	fail here with "a stop was not prompt".
 *
 *	argv: <base> <count>, seeds 0x9E3779B97F4A7C15 * (base + k), k =
 *	1..count, as test_sim_svr_stop_race.
 */

#define N_LOOPS   4
#define N_CLIENTS 6
#define N_OPS     6
#define N_JUNK    16
#define MS        (1000LL * 1000)
#define BUDGET_MS 8000   /* > the add_child reply wait (5 s) */
#define STOP_MS   20     /* < the servers' 100 ms receive poll */

static xtc_loop_t *g_loops[N_LOOPS];
static xtc_svr_t *g_svr;
static xtc_fsm_t *g_fsm;
static xtc_supervisor_t *g_sup;
static xtc_pid_t g_svr_pid, g_fsm_pid;
static xtc_pid_t g_cpid[N_CLIENTS];
static int g_cdone[N_CLIENTS];
static int g_done, g_unanswered, g_sup_lost, g_answered, g_stop_ms;
static uint64_t g_fold;

static void
fold(uint64_t v)
{
	g_fold = (g_fold ^ v) * 1099511628211ULL;
}

/* The server and the machine reply with the request plus 1 and 2. */
static int
svr_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	long v = 0;
	(void)st;
	if (n == sizeof v)
		memcpy(&v, req, sizeof v);
	v += 1;
	(void)xtc_svr_reply(call, &v, sizeof v);
	return XTC_SVR_CONTINUE;
}

static xtc_fsm_result_t
fsm_event(void *st, int cur, const void *msg, size_t len,
    xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	long v = 0;
	(void)st;
	(void)cur;
	if (call == NULL)
		return r;
	if (len == sizeof v)
		memcpy(&v, msg, sizeof v);
	v += 2;
	(void)xtc_fsm_reply(call, &v, sizeof v);
	return r;
}

static void
sup_kid(void *arg)
{
	(void)arg;
}

/* Fill the client's mailbox; a refused send is the point, not an error. */
static void
filler(void *arg)
{
	xtc_pid_t to = g_cpid[(int)(intptr_t)arg];
	char b = 'j';
	int i;

	for (i = 0; i < N_JUNK; i++) {
		(void)xtc_send(to, &b, 1);
		if ((i & 3) == 3)
			xtc_yield();
	}
}

/* One call of each kind, by op number.  A refused request is retried; a
 * request that was taken must be answered. */
static void
one_call(int op, long v)
{
	xtc_child_spec_t s = XTC_CHILD_SPEC_INIT;
	xtc_pid_t pid;
	void *rep = NULL;
	size_t n = 0;
	long got = 0;
	int rc;

	switch (op % 3) {
	case 0:
		while ((rc = xtc_svr_call(g_svr_pid, &v, sizeof v, &rep, &n,
		            -1)) == XTC_E_AGAIN)
			xtc_yield();
		break;
	case 1:
		while ((rc = xtc_fsm_call(g_fsm_pid, &v, sizeof v, &rep, &n,
		            -1)) == XTC_E_AGAIN)
			xtc_yield();
		break;
	default:
		s.name = "kid";
		s.fn = sup_kid;
		s.policy = XTC_RESTART_TEMPORARY;
		/* A refused request and a lost reply are both XTC_E_AGAIN;
		 * the refusal comes back at once, the lost reply only after
		 * the 5 s reply wait. */
		for (;;) {
			int64_t t0 = xtc_clock_mono(), t1;

			rc = xtc_sup_add_child(g_sup, &s, &pid);
			t1 = xtc_clock_mono();
			if (rc != XTC_E_AGAIN)
				break;
			if (t1 - t0 >= 5000 * MS) {
				g_sup_lost++;
				break;
			}
			xtc_yield();
		}
		break;
	}
	if (rc == XTC_OK)
		g_answered++;
	if (rc == XTC_OK && rep != NULL && n == sizeof got)
		memcpy(&got, rep, sizeof got);
	xtc_free(rep);
	fold((uint64_t)(op * 1000 + rc) ^ ((uint64_t)got << 20));
}

static void
client(void *arg)
{
	int id = (int)(intptr_t)arg, i;
	void *m;
	size_t n;

	(void)xtc_proc_spawn(g_loops[(id % (N_LOOPS - 1)) + 1], filler, arg,
	    NULL, NULL);
	for (i = 0; i < N_OPS; i++)
		one_call(id + i, (long)(id * 100 + i));
	while (xtc_recv(&m, &n, 0) == XTC_OK)
		xtc_free(m);
	g_cdone[id] = 1;
	g_done++;
}

/* 1 while any of the three still runs. */
static int
any_running(void)
{
	xtc_mailbox_stats_t st = XTC_MAILBOX_STATS_INIT;

	return xtc_proc_mailbox_stats(g_svr_pid, &st) == XTC_OK ||
	    xtc_proc_mailbox_stats(g_fsm_pid, &st) == XTC_OK ||
	    xtc_sup_alive(g_sup);
}

/* Wait out the budget, kill any client still waiting, then stop the
 * three and time how long they take to go. */
static void
winder(void *arg)
{
	int64_t t0;
	int i;
	(void)arg;
	for (i = 0; i < BUDGET_MS / 10 && g_done < N_CLIENTS; i++)
		(void)xtc_proc_sleep(10 * MS);
	for (i = 0; i < N_CLIENTS; i++)
		if (!g_cdone[i]) {
			g_unanswered++;
			(void)xtc_exit_pid(g_cpid[i], 1);
		}
	t0 = xtc_clock_mono();
	(void)xtc_svr_stop(g_svr);
	(void)xtc_fsm_stop(g_fsm);
	(void)xtc_sup_stop(g_sup);
	while (any_running() && xtc_clock_mono() - t0 < 200 * MS)
		(void)xtc_proc_sleep(MS);
	g_stop_ms = (int)((xtc_clock_mono() - t0) / MS);
}

struct out {
	int rc, unanswered, sup_lost, done, stopped, answered, stop_ms;
	uint64_t fold, state;
};

static int
start_servers(xtc_loop_t *l)
{
	xtc_svr_callbacks_t scb = XTC_SVR_CALLBACKS_INIT;
	xtc_fsm_callbacks_t fcb = XTC_FSM_CALLBACKS_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;

	scb.handle_call = svr_call;
	fcb.event = fsm_event;
	if (xtc_svr_start(l, &scb, NULL, NULL, &g_svr) != XTC_OK)
		return -1;
	if (xtc_fsm_start(l, &fcb, NULL, 0, NULL, &g_fsm) != XTC_OK)
		return -1;
	if (xtc_sup_start(l, &so, NULL, 0, &g_sup) != XTC_OK)
		return -1;
	g_svr_pid = xtc_svr_pid(g_svr);
	g_fsm_pid = xtc_fsm_pid(g_fsm);
	return 0;
}

static int
run_once(uint64_t seed, struct out *o)
{
	xtc_exec_t *e = NULL;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	int i;

	memset(g_cdone, 0, sizeof g_cdone);
	g_done = g_unanswered = g_sup_lost = g_answered = g_stop_ms = 0;
	g_fold = 1469598103934665603ULL;
	g_svr = NULL;
	g_fsm = NULL;
	g_sup = NULL;
	if (xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	        .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	for (i = 0; i < N_LOOPS; i++)
		g_loops[i] = xtc_exec_loop(e, (unsigned)i);
	if (start_servers(g_loops[0]) != 0) {
		xtc_exec_destroy(e);
		return -1;
	}
	po.mailbox_cap = 4;
	for (i = 0; i < N_CLIENTS; i++)
		(void)xtc_proc_spawn(g_loops[(i % (N_LOOPS - 1)) + 1], client,
		    (void *)(intptr_t)i, &po, &g_cpid[i]);
	(void)xtc_proc_spawn(g_loops[0], winder, NULL, NULL, NULL);

	xtc_sim_buggify_enable(1000);
	xtc_sim_net_latency_enable(10 * 1000LL, 500 * 1000LL);
	xtc_sim_partition_set(1, N_LOOPS, 1);   /* loop 0 -> the last loop */
	o->rc = xtc_sim_exec_run(e, seed, 5000000);
	xtc_sim_partition_clear();
	xtc_sim_net_latency_enable(0, 0);
	xtc_sim_buggify_disable();

	o->unanswered = g_unanswered;
	o->sup_lost = g_sup_lost;
	o->done = g_done;
	o->answered = g_answered;
	o->stop_ms = g_stop_ms;
	o->fold = g_fold;
	o->state = xtc_sim_state_hash(e);
	o->stopped = xtc_svr_join(g_svr, 0) == XTC_OK;
	o->stopped &= xtc_fsm_join(g_fsm, 0) == XTC_OK;
	o->stopped &= xtc_sup_join(g_sup, 0) == XTC_OK;
	xtc_exec_destroy(e);
	return 0;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0, seed, s;
	struct out a, b;
	int n = 16, k, fails = 0, answered = 0;

	if (argc > 1) base = strtoull(argv[1], NULL, 0);
	if (argc > 2) n = atoi(argv[2]);
	printf("== svr/fsm/sup reply to a full mailbox DST: %d seeds from "
	    "base %llu ==\n", n, (unsigned long long)base);
	for (k = 1; k <= n; k++) {
		s = base + (uint64_t)k;
		seed = 0x9E3779B97F4A7C15ull * s;
		memset(&a, 0, sizeof a);
		memset(&b, 0, sizeof b);
		if (run_once(seed, &a) != 0 || run_once(seed, &b) != 0) {
			printf("FAIL: seed %llu: setup failed\n",
			    (unsigned long long)s);
			return 1;
		}
		if (a.unanswered > 0 || a.sup_lost > 0) {
			printf("FAIL: seed %llu: a call was never answered "
			    "(%d clients still waiting after %d ms, %d "
			    "add_child replies lost)\n", (unsigned long long)s,
			    a.unanswered, BUDGET_MS, a.sup_lost);
			fails++;
			continue;
		}
		if (a.stop_ms > STOP_MS) {
			printf("FAIL: seed %llu: a stop was not prompt (the "
			    "three took %d ms, more than %d)\n",
			    (unsigned long long)s, a.stop_ms, STOP_MS);
			fails++;
			continue;
		}
		if (a.rc != XTC_OK || !a.stopped) {
			printf("FAIL: seed %llu: the run did not quiesce "
			    "(rc %d, servers stopped %d)\n",
			    (unsigned long long)s, a.rc, a.stopped);
			fails++;
			continue;
		}
		answered += a.answered;
		if (a.fold != b.fold || a.state != b.state ||
		    a.done != b.done || a.stop_ms != b.stop_ms) {
			printf("FAIL: seed %llu: did not replay (fold "
			    "%016llx/%016llx state %016llx/%016llx)\n",
			    (unsigned long long)s, (unsigned long long)a.fold,
			    (unsigned long long)b.fold,
			    (unsigned long long)a.state,
			    (unsigned long long)b.state);
			fails++;
		}
	}
	if (fails > 0) {
		printf("FAIL: %d of %d seeds\n", fails, n);
		return 1;
	}
	if (answered != n * N_CLIENTS * N_OPS) {
		printf("FAIL: %d of %d calls answered\n", answered,
		    n * N_CLIENTS * N_OPS);
		return 1;
	}
	printf("OK: %d seeds, all %d svr, fsm and add_child calls of %d "
	    "clients at their mailbox cap were answered, under buggify, net "
	    "latency and a one-way cut, and each seed replayed\n", n,
	    answered, N_CLIENTS);
	return 0;
}
