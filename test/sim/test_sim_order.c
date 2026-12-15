/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_order.c
 *	The simulator keeps the DELIVERY contract (xtc_proc.h) under its
 *	cross-loop net latency: one sender's messages to one receiver
 *	arrive in send order, and the sender's DOWN after all of them
 *	(davros report 40).
 *
 *	The unit cases pin the latencies instead of drawing them: with
 *	xtc_sim_net_latency_enable(x, x) every message takes exactly x, and no
 *	coin is drawn.  A sender on loop 1 sends 'A' with 5 ms of latency,
 *	then 'B', then exits (its DOWN goes to the receiver on loop 0,
 *	which monitors it):
 *	  "due first"  B and the DOWN take 1 us, so both fall due before A;
 *	  "zero"       B and the DOWN take no latency at all (the path of a
 *	               migrated sender or a same-loop DOWN), so without the
 *	               pair rule they would be queued at once, ahead of A.
 *	Each case runs twice: the receiver monitors the sender (a DOWN), or
 *	links to it and traps exits (a link EXIT, 'E').
 *	INVARIANT: the receiver takes A, B, then the DOWN or EXIT.
 *
 *	Then a seeded sweep: N_RX receivers on loop 0 and 1, each fed by
 *	N_TX senders spread over all loops, half of them migratable, each
 *	sending N_MSG numbered messages (a refused send is retried, so a
 *	refusal is never a gap) and then exiting.  Net latency, completion
 *	swizzle, pessimal scheduling and every buggify site are on.
 *	INVARIANTS, per seed: every receiver takes each sender's messages
 *	in send order ("a pair arrived out of order"), takes each sender's
 *	DOWN after all of its messages ("a DOWN overtook its sender's
 *	message"), gets every message and every DOWN, and the run
 *	replays.  Planted bug 246 (ORDER_PAIR) delivers each deferred
 *	message at its own due time again, 247 (ORDER_DOWN) lets a DOWN
 *	and a link EXIT skip their sender's in-flight messages, and 248
 *	(ORDER_INLINE) queues an undelayed send at once (the unit case
 *	"zero" catches it).  The sweep runs first, so 246 and 247 are
 *	reported with the seed that caught them.
 *
 *	argv: [base [count]]: the sweep's seeds 0x9E3779B97F4A7C15 *
 *	(base + k), k = 1..count (default 0 16); the unit cases always run.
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
#include "xtc_proc.h"
#include "xtc_sim.h"

#define US (1000LL)
#define MS (1000LL * 1000)

static int64_t g_second_lat; /* B's and the DOWN's latency, ns */
static int g_link;            /* link + trap_exit instead of a monitor */
static char g_got[4];         /* 'A', 'B', 'D' in arrival order */
static int g_n;
static xtc_pid_t g_rx;          /* the receiver */

/* The sender: A slow, then B and its own DOWN fast. */
static void
tx(void *arg)
{
	const char a = 'A', b = 'B';
	(void)arg;
	xtc_sim_net_latency_enable(5 * MS, 5 * MS);
	(void)xtc_send(g_rx, &a, 1);
	xtc_sim_net_latency_enable(g_second_lat, g_second_lat);
	(void)xtc_send(g_rx, &b, 1);
}

static void
rx(void *arg)
{
	xtc_exec_t *ex = arg;
	xtc_pid_t t;
	uint64_t ref = 0;
	int i;

	g_rx = xtc_self();
	if (g_link) {
		(void)xtc_proc_trap_exit(1);
		if (xtc_proc_spawn_link(xtc_exec_loop(ex, 1), tx, NULL, NULL,
		        &t) != XTC_OK)
			return;
	} else if (xtc_proc_spawn_monitor(xtc_exec_loop(ex, 1), tx, NULL,
	               NULL, &t, &ref) != XTC_OK)
		return;
	for (i = 0; i < 3; i++) {
		void *m = NULL;
		size_t sz = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_recv(&m, &sz, 100 * MS) != XTC_OK)
			break;
		if (xtc_down_info(m, sz, &di) == XTC_OK ||
		    (sz > 1 && *(char *)m == 'E'))
			g_got[g_n++] = 'D';
		else if (sz == 1)
			g_got[g_n++] = *(char *)m;
		xtc_free(m);
	}
}

/* One run; 0 iff the receiver took A, B, DOWN. */
static int
run_case(const char *name, int64_t second_lat, uint64_t seed)
{
	xtc_exec_t *ex = NULL;
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	int rc;

	g_second_lat = second_lat;
	g_n = 0;
	memset(g_got, 0, sizeof g_got);
	eo.n_loops = 2;
	if (xtc_exec_create(&eo, &ex) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(ex, 0), rx, ex, NULL, NULL);
	rc = xtc_sim_exec_run(ex, seed, 1000000);
	xtc_exec_destroy(ex);
	xtc_sim_net_latency_enable(0, 0);
	xtc_sim_deactivate();
	if (rc != XTC_OK || g_n != 3 || memcmp(g_got, "ABD", 3) != 0) {
		printf("FAIL: %s: the receiver took \"%.*s\" (rc %d), not "
		    "\"ABD\"\n", name, g_n, g_got, rc);
		return 1;
	}
	return 0;
}

/* ---- the seeded sweep ---- */

#define N_LOOPS 4
#define N_RX    2
#define N_TX    6   /* per receiver */
#define N_MSG   24

struct rx_state {
	xtc_pid_t pid;
	xtc_pid_t tx[N_TX];
	uint32_t next[N_TX];   /* the next sequence number expected */
	int downed[N_TX];
	int misorder, down_early, short_tx, got;
	uint64_t fold;          /* arrival order, for the replay check */
};

static struct rx_state g_rx_st[N_RX];
static xtc_exec_t *g_ex;

struct tx_arg {
	int rx;
	int idx;
};
static struct tx_arg g_tx_arg[N_RX][N_TX];

/* A sender: N_MSG numbered messages {idx, seq}, each resent until the
 * mailbox takes it, then a return (its DOWN). */
static void
sweep_tx(void *arg)
{
	const struct tx_arg *a = arg;
	uint32_t m[2];
	uint32_t i;

	m[0] = (uint32_t)a->idx;
	for (i = 0; i < N_MSG; i++) {
		m[1] = i;
		while (xtc_send(g_rx_st[a->rx].pid, m, sizeof m) != XTC_OK)
			(void)xtc_proc_sleep(20 * US);
		if ((i & 7) == 7)
			xtc_yield();
	}
}

static int
tx_index(const struct rx_state *r, xtc_pid_t pid)
{
	int i;
	for (i = 0; i < N_TX; i++)
		if (xtc_pid_eq(r->tx[i], pid))
			return i;
	return -1;
}

/* A receiver: spawn and monitor its senders, then check every arrival. */
static void
sweep_rx(void *arg)
{
	struct rx_state *r = &g_rx_st[(int)(intptr_t)arg];
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	int i, downs = 0, k;
	uint64_t ref;

	r->pid = xtc_self();
	for (i = 0; i < N_TX; i++) {
		po.migratable = i & 1;
		g_tx_arg[(int)(intptr_t)arg][i].rx = (int)(intptr_t)arg;
		g_tx_arg[(int)(intptr_t)arg][i].idx = i;
		if (xtc_proc_spawn_monitor(xtc_exec_loop(g_ex,
		        (unsigned)((i + 1) % N_LOOPS)), sweep_tx,
		        &g_tx_arg[(int)(intptr_t)arg][i], &po, &r->tx[i],
		        &ref) != XTC_OK)
			return;
	}
	while (downs < N_TX) {
		void *m = NULL;
		size_t sz = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		uint32_t v[2];
		if (xtc_recv(&m, &sz, 2000 * MS) != XTC_OK)
			break;
		if (xtc_down_info(m, sz, &di) == XTC_OK &&
		    (k = tx_index(r, di.pid)) >= 0) {
			if (r->next[k] != N_MSG)
				r->down_early++;
			r->downed[k] = 1;
			downs++;
			r->fold = (r->fold ^ (uint64_t)(k + 1000)) *
			    1099511628211ULL;
		} else if (sz == sizeof v) {
			memcpy(v, m, sizeof v);
			k = (int)v[0];
			if (k < 0 || k >= N_TX || v[1] != r->next[k])
				r->misorder++;
			if (k >= 0 && k < N_TX)
				r->next[k] = v[1] + 1;
			r->got++;
			r->fold = (r->fold ^ ((uint64_t)k << 32 | v[1])) *
			    1099511628211ULL;
		}
		xtc_free(m);
	}
	for (i = 0; i < N_TX; i++)
		if (!r->downed[i] || r->next[i] != N_MSG)
			r->short_tx++;
}

struct sweep_out {
	int rc, misorder, down_early, short_tx, got;
	uint64_t fold, state;
};

static int
sweep_once(uint64_t seed, struct sweep_out *o)
{
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	int i;

	memset(g_rx_st, 0, sizeof g_rx_st);
	memset(o, 0, sizeof *o);
	eo.n_loops = N_LOOPS;
	if (xtc_exec_create(&eo, &g_ex) != XTC_OK)
		return -1;
	for (i = 0; i < N_RX; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(g_ex, (unsigned)i), sweep_rx,
		    (void *)(intptr_t)i, NULL, NULL);
	xtc_sim_net_latency_enable(10 * US, 2 * MS);
	xtc_sim_swizzle_enable(300);
	xtc_sim_sched_pessimal_enable(200);
	xtc_sim_buggify_enable(1000);
	o->rc = xtc_sim_exec_run(g_ex, seed, 5000000);
	xtc_sim_buggify_disable();
	xtc_sim_sched_pessimal_enable(0);
	xtc_sim_swizzle_disable();
	xtc_sim_net_latency_enable(0, 0);
	for (i = 0; i < N_RX; i++) {
		o->misorder += g_rx_st[i].misorder;
		o->down_early += g_rx_st[i].down_early;
		o->short_tx += g_rx_st[i].short_tx;
		o->got += g_rx_st[i].got;
		o->fold = o->fold * 31u + g_rx_st[i].fold;
	}
	o->state = xtc_sim_state_hash(g_ex);
	xtc_exec_destroy(g_ex);
	xtc_sim_deactivate();
	return 0;
}

/* The sweep over seeds base+1 .. base+n; the number of failing seeds. */
static int
sweep(uint64_t base, int n)
{
	struct sweep_out a, b;
	uint64_t s;
	int k, fails = 0, got = 0;

	for (k = 1; k <= n; k++) {
		s = base + (uint64_t)k;
		if (sweep_once(0x9E3779B97F4A7C15ull * s, &a) != 0 ||
		    sweep_once(0x9E3779B97F4A7C15ull * s, &b) != 0) {
			printf("FAIL: seed %llu: setup failed\n",
			    (unsigned long long)s);
			return n;
		}
		if (a.misorder > 0) {
			printf("FAIL: seed %llu: a pair arrived out of order "
			    "(%d messages)\n", (unsigned long long)s,
			    a.misorder);
			fails++;
		} else if (a.down_early > 0) {
			printf("FAIL: seed %llu: a DOWN overtook its sender's "
			    "message (%d DOWNs)\n", (unsigned long long)s,
			    a.down_early);
			fails++;
		} else if (a.rc != XTC_OK || a.short_tx > 0) {
			printf("FAIL: seed %llu: lost messages or DOWNs (rc "
			    "%d, %d senders short)\n", (unsigned long long)s,
			    a.rc, a.short_tx);
			fails++;
		} else if (a.fold != b.fold || a.state != b.state) {
			printf("FAIL: seed %llu: did not replay\n",
			    (unsigned long long)s);
			fails++;
		}
		got += a.got;
	}
	if (fails == 0)
		printf("  sweep: %d seeds, %d messages from %d senders on %d "
		    "loops, in order, each DOWN last, all replay\n", n, got,
		    N_RX * N_TX, N_LOOPS);
	return fails;
}

int
main(int argc, char **argv)
{
	int fails = 0, n = 16;
	uint64_t s, base = 0;

	if (argc > 1) base = strtoull(argv[1], NULL, 0);
	if (argc > 2) n = atoi(argv[2]);
	printf("== per-pair delivery order under the simulator ==\n");
	if ((fails = sweep(base, n)) != 0) {
		printf("FAIL: %d of %d seeds\n", fails, n);
		return 1;
	}
	for (s = 1; s <= 4; s++) {
		for (g_link = 0; g_link <= 1; g_link++) {
			fails += run_case(g_link ? "due first, link" :
			    "due first, monitor", 1 * US, s);
			fails += run_case(g_link ? "zero, link" :
			    "zero, monitor", 0, s);
		}
	}
	if (fails != 0) {
		printf("FAIL: %d of 16 unit runs out of order\n", fails);
		return 1;
	}
	printf("OK: a pair's later message and its DOWN or link EXIT, due "
	    "first or not delayed at all, arrived after the earlier message "
	    "(16 runs), and %d seeds of %d senders kept per-pair order "
	    "under latency, swizzle and buggify\n", n, N_RX * N_TX);
	return 0;
}
