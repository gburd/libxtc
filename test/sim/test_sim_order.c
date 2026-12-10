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
 *	xtc_sim_net_latency(x, x) every message takes exactly x, and no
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
	xtc_sim_net_latency(5 * MS, 5 * MS);
	(void)xtc_send(g_rx, &a, 1);
	xtc_sim_net_latency(g_second_lat, g_second_lat);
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
		if (xtc_down_decode_ex(m, sz, &di) == XTC_OK ||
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
	xtc_sim_net_latency(0, 0);
	xtc_sim_deactivate();
	if (rc != XTC_OK || g_n != 3 || memcmp(g_got, "ABD", 3) != 0) {
		printf("FAIL: %s: the receiver took \"%.*s\" (rc %d), not "
		    "\"ABD\"\n", name, g_n, g_got, rc);
		return 1;
	}
	return 0;
}

int
main(void)
{
	int fails = 0;
	uint64_t s;

	printf("== per-pair delivery order under the simulator ==\n");
	for (s = 1; s <= 4; s++) {
		for (g_link = 0; g_link <= 1; g_link++) {
			fails += run_case(g_link ? "due first, link" :
			    "due first, monitor", 1 * US, s);
			fails += run_case(g_link ? "zero, link" :
			    "zero, monitor", 0, s);
		}
	}
	if (fails != 0) {
		printf("FAIL: %d of 16 runs out of order\n", fails);
		return 1;
	}
	printf("OK: a pair's later message and its DOWN or link EXIT, due "
	    "first or not delayed at all, arrived after the earlier message "
	    "(16 runs)\n");
	return 0;
}
