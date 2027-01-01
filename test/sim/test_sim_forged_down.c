/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_forged_down.c
 *	Deterministic Simulation Testing of the library's receivers against
 *	user messages shaped like the library's own.  A DOWN's byte layout
 *	is public ({'D', ref, pid, reason, exit_kind}, packed), so an
 *	ordinary xtc_send of those bytes must never be taken for a death:
 *	only the DOWN the library sends counts.  The same holds for the
 *	frames of xtc_svr_call, xtc_fsm_call and xtc_sup_add_child and
 *	their replies: a child process whose messages an xtc_xproc relay
 *	forwards can send any bytes, and call tags count up from 1.  Such a
 *	message must not pass for the process's own drain request either,
 *	whose bytes are public.
 *
 *	Per seed, on three loops with seeded cross-loop latency: a
 *	supervisor (one_for_one) over N_KIDS permanent children, a registry
 *	reaper, N_NAMED procs that name themselves with XTC_REG_MONITOR, and
 *	N_CALLERS procs that call a server and a state machine.  Rogue procs
 *	on every loop send seeded bursts of forged DOWNs, naming live
 *	children (to the supervisor) and live named procs (to the reaper),
 *	at seeded times, mixed with ordinary 'D'-led junk, and with them
 *	forged replies carrying the callers' next tags, forged calls (to the
 *	server and the machine), and forged add_child requests (to the
 *	supervisor), each in the layout through 2026.12.31 and in the
 *	current one.  Midway one child crashes for real at a seeded time, so
 *	a real DOWN is in flight among the forged ones.  The rogues also
 *	send drain requests as a relay delivers a child's (the relay and the
 *	child process are real and so not simulated) to the reaper, a child
 *	server, and a nested supervisor; at the end the coordinator sends
 *	each of them a real one.
 *
 *	Invariants (per seed):
 *	  (a) the supervisor restarted exactly the one child that crashed,
 *	      once: no forged DOWN restarted a live child (planted as
 *	      SUP_FORGED_DOWN: "a forged DOWN restarted a live child");
 *	  (b) every named proc's name is still registered to it at the end
 *	      (planted as REG_FORGED_DOWN: "a forged DOWN dropped a live
 *	      name");
 *	  (c) every call got its own answer, handle_call and event() saw only
 *	      the callers' requests, and every other message the server was
 *	      sent reached handle_info (planted as SVR_FORGED_REPLY,
 *	      SVR_FORGED_CALL and FSM_FORGED);
 *	  (d) the supervisor ran no function a forged add_child request
 *	      named (planted as SUP_FORGED_ADD);
 *	  (e) no relayed drain request ended the reaper, the server, or the
 *	      nested supervisor (planted as DRAIN_RELAYED), and the
 *	      coordinator's own ended all three;
 *	  (f) the run quiesces;
 *	  (g) REPLAY: the same seed gives the same counts and state hash.
 *
 *	argv: [base [count]] -- seeds base+1 .. base+count (default 0 16).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_app.h"
#include "xtc_exec.h"
#include "xtc_fsm.h"
#include "xtc_inspect.h"
#include "xtc_orc.h"
#include "xtc_proc.h"
#include "xtc_reg.h"
#include "xtc_svr.h"
#include "xtc_int.h" /* XTC_PACK_PUSH: the packed DOWN shape */
#include "proc_int.h" /* XTC_MK_RELAYED, __xtc_send_user */
#include "sim_int.h"

#define N_LOOPS 3
#define N_KIDS 4
#define N_NAMED 3
#define N_ROGUES 3
#define N_CALLERS 2
#define N_CALLS 20
#define N_DRAIN 3
#define MS (1000LL * 1000)

XTC_PACK_PUSH
struct fake_down {
	uint8_t kind;
	uint64_t ref;
	xtc_pid_t pid;
	int reason;
	uint8_t exit_kind;
} XTC_PACKED;
/* sup.c's add_child request, and the same after the 'A' byte that made
 * it one through 2026.12.31.  Declared as there: packed by MSVC only. */
struct fake_add {
	xtc_pid_t reply;
	xtc_loop_t *reply_loop;
	uint32_t tag;
	xtc_child_spec_t spec;
};
struct fake_add_old {
	uint8_t kind;
	xtc_pid_t reply;
	xtc_loop_t *reply_loop;
	uint32_t tag;
	xtc_child_spec_t spec;
};
XTC_PACK_POP

static xtc_exec_t *g_e;
static xtc_supervisor_t *g_sup;
static xtc_reg_t *g_reg;
static xtc_atomic_pid_t g_kid[N_KIDS];
static xtc_atomic_pid_t g_named[N_NAMED];
static xtc_pid_t g_reaper;
static int g_starts[N_KIDS];
static int g_crash_kid; /* the child that crashes for real */
static int64_t g_crash_at;
static int g_stop, g_rogues_done, g_forged, g_lost_names, g_done;
static xtc_svr_t *g_svr;
static xtc_fsm_t *g_fsm;
static xtc_pid_t g_caller[N_CALLERS];
static int g_callers_done;
static uint64_t g_svr_tag, g_fsm_tag; /* calls so far, all seeds: the tags */
static int g_bad_svr, g_bad_fsm;      /* calls with a wrong answer */
static int g_bad_req, g_bad_event;    /* requests no caller made */
static int g_svr_sent, g_svr_info;    /* other messages to the server */
static int g_evil;                    /* runs of a forged child fn */
/* What takes a drain: the reaper, a child server, a nested supervisor. */
static xtc_pid_t g_drain[N_DRAIN];
static int g_drained;   /* how many a relayed request ended */
static int g_undrained; /* how many the real one did not */

static void
kid(void *arg)
{
	int i = (int)(intptr_t)arg;
	int first;

	first = xtc_atomic_fetch_add_i32(&g_starts[i], 1, xtc_mo_seq_cst) == 0;
	xtc_atomic_pid_store(&g_kid[i], xtc_self());
	if (first && i == g_crash_kid) {
		(void)xtc_proc_sleep(g_crash_at);
		(void)xtc_exit_self(7);
	}
	while (!xtc_atomic_load_i32(&g_stop, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(2 * MS);
}

static void
named(void *arg)
{
	int i = (int)(intptr_t)arg;
	char nm[16];

	(void)snprintf(nm, sizeof nm, "n.%d", i);
	xtc_atomic_pid_store(&g_named[i], xtc_self());
	(void)xtc_reg_put(g_reg, nm, xtc_self(), NULL, XTC_REG_MONITOR);
	while (!xtc_atomic_load_i32(&g_stop, xtc_mo_seq_cst))
		(void)xtc_proc_sleep(2 * MS);
}

/* The supervisor's pid: the proc that is none of ours. */
struct find {
	xtc_pid_t sup;
};

static xtc_atomic_pid_t g_others[N_ROGUES + 1]; /* rogues + coordinator */

/* A caller's request is one long; the server and the machine answer it
 * plus 1 and plus 2. */
static int
svr_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	long v = -1;

	(void)st;
	if (n == sizeof v)
		memcpy(&v, req, sizeof v);
	else
		g_bad_req++;
	v += 1;
	(void)xtc_svr_reply(call, &v, sizeof v);
	return XTC_SVR_CONTINUE;
}

static int
svr_info(void *st, const void *msg, size_t n)
{
	(void)st;
	(void)msg;
	(void)n;
	g_svr_info++;
	return XTC_SVR_CONTINUE;
}

static xtc_fsm_result_t
fsm_event(void *st, int cur, const void *msg, size_t n, xtc_fsm_call_t *call)
{
	xtc_fsm_result_t r = { XTC_FSM_KEEP, 0, 0 };
	long v = -1;

	(void)st;
	(void)cur;
	if (call == NULL || n != sizeof v) {
		g_bad_event++;
		return r;
	}
	memcpy(&v, msg, sizeof v);
	v += 2;
	(void)xtc_fsm_reply(call, &v, sizeof v);
	return r;
}

static void
caller(void *arg)
{
	long v, got;
	void *rep;
	size_t n;
	int i, rc;

	for (i = 0; i < N_CALLS; i++) {
		v = (long)(intptr_t)arg * 1000 + i;
		rep = NULL;
		n = 0;
		got = -1;
		if (i % 2 == 0) {
			g_svr_tag++;
			rc = xtc_svr_call(xtc_svr_pid(g_svr), &v, sizeof v,
			    &rep, &n, XTC_FOREVER);
		} else {
			g_fsm_tag++;
			rc = xtc_fsm_call(xtc_fsm_pid(g_fsm), &v, sizeof v,
			    &rep, &n, XTC_FOREVER);
		}
		if (rc == XTC_OK && n == sizeof got)
			memcpy(&got, rep, sizeof got);
		xtc_free(rep);
		if (i % 2 == 0)
			g_bad_svr += got != v + 1;
		else
			g_bad_fsm += got != v + 2;
		(void)xtc_proc_sleep(
		    (int64_t)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 2) * MS);
	}
	g_callers_done++;
}

static void
evil_child(void *arg)
{
	(void)arg;
	g_evil++;
}

static int
is_ours(xtc_pid_t p)
{
	int i;
	for (i = 0; i < N_KIDS; i++)
		if (xtc_pid_eq(p, xtc_atomic_pid_load(&g_kid[i])))
			return 1;
	for (i = 0; i < N_NAMED; i++)
		if (xtc_pid_eq(p, xtc_atomic_pid_load(&g_named[i])))
			return 1;
	for (i = 0; i <= N_ROGUES; i++)
		if (xtc_pid_eq(p, xtc_atomic_pid_load(&g_others[i])))
			return 1;
	for (i = 0; i < N_CALLERS; i++)
		if (xtc_pid_eq(p, g_caller[i]))
			return 1;
	for (i = 0; i < N_DRAIN; i++)
		if (xtc_pid_eq(p, g_drain[i]))
			return 1;
	return xtc_pid_eq(p, xtc_svr_pid(g_svr)) ||
	    xtc_pid_eq(p, xtc_fsm_pid(g_fsm));
}

static int
find_sup(const xtc_proc_info_t *i, void *u)
{
	struct find *f = u;
	if (i->alive && !is_ours(i->pid))
		f->sup = i->pid;
	return 0;
}

static void
forge(xtc_pid_t to, xtc_pid_t subject, int junk)
{
	struct fake_down f;

	memset(&f, 0, sizeof f);
	f.kind = 'D';
	f.ref = junk ? __xtc_sim_rng_range(XTC_SIM_RNG_APP, 1u << 20) : 0;
	f.pid = subject;
	f.reason = junk ? 0 : 1;
	f.exit_kind = (uint8_t)(junk ? 0 : 1);
	if (xtc_send(to, &f, sizeof f) == XTC_OK)
		xtc_atomic_fetch_add_i32(&g_forged, 1, xtc_mo_seq_cst);
}

/* To caller `c`: replies "FORGED" with the tags its next calls will
 * use, bare (the current layout) and with the trailing magic that made a
 * message a reply through 2026.12.31. */
static void
forge_replies(int c)
{
	static const uint8_t smagic[8] = { 0xfe, 'x', 't', 'c', 's', 'v',
		'r', 0xa5 };
	static const uint8_t fmagic[8] = { 0xfe, 'x', 't', 'c', 'f', 's',
		'm', 0xa5 };
	uint8_t b[22];
	uint64_t t;
	uint32_t t4;
	int k;

	memcpy(b, "FORGED", 6);
	for (k = 0; k < 3; k++) {
		t = g_svr_tag + (uint64_t)k;
		memcpy(b + 6, &t, 8);
		memcpy(b + 14, smagic, 8);
		(void)xtc_send(g_caller[c], b, 14);
		(void)xtc_send(g_caller[c], b, 22);
		t4 = (uint32_t)(g_fsm_tag + (uint64_t)k);
		memcpy(b + 6, &t4, 4);
		memcpy(b + 10, fmagic, 8);
		(void)xtc_send(g_caller[c], b, 10);
		(void)xtc_send(g_caller[c], b, 18);
	}
}

/* A call frame whose reply would go to `victim`: to the server and the
 * machine, which each put the pid and the tag at the end of a header of
 * hdr bytes. */
static void
forge_call(xtc_pid_t to, size_t hdr, size_t tag_size, xtc_pid_t victim)
{
	uint8_t b[64];

	memset(b, 0, sizeof b);
	b[0] = 'C';
	b[1] = 'p';
	memcpy(b + hdr - tag_size - sizeof victim, &victim, sizeof victim);
	memcpy(b + hdr, "forged", 6);
	if (xtc_send(to, b, hdr + 6) == XTC_OK &&
	    xtc_pid_eq(to, xtc_svr_pid(g_svr)))
		g_svr_sent++;
}

/* A request to start evil_child, in both layouts. */
static void
forge_add(xtc_pid_t sup)
{
	struct fake_add a;
	struct fake_add_old o;

	memset(&a, 0, sizeof a);
	memset(&o, 0, sizeof o);
	a.spec = (xtc_child_spec_t)XTC_CHILD_SPEC_INIT;
	a.spec.fn = evil_child;
	a.spec.policy = XTC_RESTART_TEMPORARY;
	(void)xtc_send(sup, &a, sizeof a);
	o.kind = 'A';
	o.spec = a.spec;
	(void)xtc_send(sup, &o, sizeof o);
}

static void
forge_frames(xtc_pid_t sup)
{
	int c = (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, N_CALLERS);
	int i;

	for (i = 0; i < N_DRAIN; i++)
		(void)__xtc_send_user(NULL, g_drain[i], XTC_APP_SHUTDOWN_MSG,
		    sizeof XTC_APP_SHUTDOWN_MSG, NULL, XTC_MK_RELAYED);
	forge_replies(c);
	forge_call(xtc_svr_pid(g_svr), XTC_MSG_HDR(2 + sizeof(xtc_pid_t) + 8),
	    8, g_caller[c]);
	forge_call(xtc_fsm_pid(g_fsm), XTC_MSG_HDR(1 + sizeof(xtc_pid_t) + 4),
	    4, g_caller[c]);
	if (!xtc_pid_is_none(sup))
		forge_add(sup);
}

static void
rogue(void *arg)
{
	struct find f;
	int r, k, n;

	xtc_atomic_pid_store(&g_others[(int)(intptr_t)arg], xtc_self());

	for (r = 0; r < 6; r++) {
		(void)xtc_proc_sleep(
		    (int64_t)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 6) * MS);
		f.sup = XTC_PID_NONE;
		(void)xtc_inspect_procs(find_sup, &f);
		forge_frames(f.sup);
		n = 1 + (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 3);
		for (k = 0; k < n; k++) {
			int ki =
			    (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, N_KIDS);
			int ni =
			    (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, N_NAMED);
			int junk = __xtc_sim_rng_range(XTC_SIM_RNG_APP, 4) == 0;
			if (!xtc_pid_is_none(f.sup))
				forge(f.sup, xtc_atomic_pid_load(&g_kid[ki]),
				    junk);
			forge(g_reaper, xtc_atomic_pid_load(&g_named[ni]),
			    junk);
		}
	}
	xtc_atomic_fetch_add_i32(&g_rogues_done, 1, xtc_mo_seq_cst);
}

/* Count what the relayed requests ended, then send the real one. */
static void
check_drains(void)
{
	int i;

	for (i = 0; i < N_DRAIN; i++)
		g_drained += !__xtc_proc_alive(g_drain[i]);
	for (i = 0; i < N_DRAIN; i++)
		(void)xtc_send(g_drain[i], XTC_APP_SHUTDOWN_MSG,
		    sizeof XTC_APP_SHUTDOWN_MSG);
	(void)xtc_proc_sleep(20 * MS);
	for (i = 0; i < N_DRAIN; i++) {
		g_undrained += __xtc_proc_alive(g_drain[i]);
		(void)xtc_exit_pid(g_drain[i], 1);
	}
}

/* Wait for the rogues and the callers, then check the names and stop
 * everything. */
static void
coordinator(void *arg)
{
	xtc_pid_t p;
	char nm[16];
	int i, tries;
	(void)arg;

	xtc_atomic_pid_store(&g_others[N_ROGUES], xtc_self());
	for (tries = 0; tries < 400; tries++) {
		if (xtc_atomic_load_i32(&g_rogues_done, xtc_mo_seq_cst) ==
		    N_ROGUES && g_callers_done == N_CALLERS)
			break;
		(void)xtc_proc_sleep(MS);
	}
	(void)xtc_proc_sleep(20 * MS); /* in-flight forgeries land */
	for (i = 0; i < N_NAMED; i++) {
		(void)snprintf(nm, sizeof nm, "n.%d", i);
		if (xtc_reg_get(g_reg, nm, &p) != XTC_OK ||
		    !xtc_pid_eq(p, xtc_atomic_pid_load(&g_named[i])))
			g_lost_names++;
	}
	xtc_atomic_store_i32(&g_stop, 1, xtc_mo_seq_cst);
	(void)xtc_sup_stop(g_sup);
	(void)xtc_svr_stop(g_svr);
	(void)xtc_fsm_stop(g_fsm);
	check_drains();
	g_done = 1;
}

static int
start_drained(void)
{
	static xtc_svr_callbacks_t scb = XTC_SVR_CALLBACKS_INIT;
	static xtc_svr_child_t svr = XTC_SVR_CHILD_INIT;
	static xtc_sup_child_t sup = XTC_SUP_CHILD_INIT;

	g_drained = g_undrained = 0;
	scb.handle_call = svr_call;
	svr.cb = &scb;
	g_drain[0] = g_reaper;
	if (xtc_proc_spawn(xtc_exec_loop(g_e, 1), xtc_svr_child_main, &svr,
	        NULL, &g_drain[1]) != XTC_OK ||
	    xtc_proc_spawn(xtc_exec_loop(g_e, 2), xtc_sup_child_main, &sup,
	        NULL, &g_drain[2]) != XTC_OK)
		return -1;
	return 0;
}

static int
start_called(void)
{
	xtc_svr_callbacks_t scb = XTC_SVR_CALLBACKS_INIT;
	xtc_fsm_callbacks_t fcb = XTC_FSM_CALLBACKS_INIT;
	int i;

	g_bad_svr = g_bad_fsm = g_bad_req = g_bad_event = 0;
	g_svr_sent = g_svr_info = g_evil = g_callers_done = 0;
	scb.handle_call = svr_call;
	scb.handle_info = svr_info;
	fcb.event = fsm_event;
	if (xtc_svr_start(xtc_exec_loop(g_e, 0), &scb, NULL, NULL, &g_svr) !=
	        XTC_OK ||
	    xtc_fsm_start(xtc_exec_loop(g_e, 1), &fcb, NULL, 0, NULL,
	        &g_fsm) != XTC_OK)
		return -1;
	for (i = 0; i < N_CALLERS; i++)
		if (xtc_proc_spawn(xtc_exec_loop(g_e,
		                       (unsigned)(1 + i % (N_LOOPS - 1))),
		        caller, (void *)(intptr_t)i, NULL, &g_caller[i]) !=
		    XTC_OK)
			return -1;
	return 0;
}

static int
run_one(uint64_t seed, int *out_restarts, uint64_t *out_state)
{
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kids[N_KIDS];
	int i, rc;

	memset(g_starts, 0, sizeof g_starts);
	memset(kids, 0, sizeof kids);
	g_stop = g_rogues_done = g_forged = g_lost_names = g_done = 0;
	for (i = 0; i < N_KIDS; i++)
		xtc_atomic_pid_store(&g_kid[i], XTC_PID_NONE);
	for (i = 0; i < N_NAMED; i++)
		xtc_atomic_pid_store(&g_named[i], XTC_PID_NONE);
	for (i = 0; i <= N_ROGUES; i++)
		xtc_atomic_pid_store(&g_others[i], XTC_PID_NONE);
	eo.n_loops = N_LOOPS;
	if (xtc_exec_create(&eo, &g_e) != XTC_OK)
		return -1;
	if (xtc_reg_create(&g_reg) != XTC_OK)
		return -1;
	xtc_sim_net_latency_enable(10 * 1000LL, 600 * 1000LL);
	/* The crash plan is a function of the seed, picked before the run. */
	g_crash_kid = (int)((seed >> 7) % N_KIDS);
	g_crash_at = (int64_t)(3 + (seed >> 11) % 7) * MS;
	so.strategy = XTC_SUP_ONE_FOR_ONE;
	so.max_restarts = 10;
	for (i = 0; i < N_KIDS; i++) {
		kids[i].size = sizeof kids[i];
		kids[i].name = "kid";
		kids[i].fn = kid;
		kids[i].arg = (void *)(intptr_t)i;
		kids[i].policy = XTC_RESTART_PERMANENT;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(g_e, 1), xtc_reg_reaper, g_reg, NULL,
	    &g_reaper);
	for (i = 0; i < N_NAMED; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(g_e,
		                         (unsigned)(i % N_LOOPS)),
		    named, (void *)(intptr_t)i, NULL, NULL);
	if (xtc_sup_start(xtc_exec_loop(g_e, 0), &so, kids, N_KIDS, &g_sup) !=
	    XTC_OK)
		return -1;
	if (start_called() != 0 || start_drained() != 0)
		return -1;
	for (i = 0; i < N_ROGUES; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(g_e,
		                         (unsigned)(i % N_LOOPS)),
		    rogue, (void *)(intptr_t)i, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(g_e, 2), coordinator, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(g_e, seed, 20000000);
	xtc_sim_net_latency_enable(0, 0);
	*out_restarts = xtc_sup_n_restarts(g_sup);
	*out_state = xtc_sim_state_hash(g_e);
	(void)xtc_sup_join(g_sup, 0);
	(void)xtc_svr_join(g_svr, 0);
	(void)xtc_fsm_join(g_fsm, 0);
	xtc_exec_destroy(g_e);
	xtc_reg_destroy(g_reg);
	return rc;
}

/* 1 iff the seed's run met (c), (d), and (e); prints what failed. */
static int
check_frames(uint64_t k)
{
	unsigned long long s = (unsigned long long)k;
	int pass = 1;

	if (g_bad_svr != 0) {
		printf("  seed %llu: a forged message answered an "
		       "xtc_svr_call (%d of %d)\n",
		    s, g_bad_svr, N_CALLERS * N_CALLS / 2);
		pass = 0;
	}
	if (g_bad_req != 0 || g_svr_info != g_svr_sent) {
		printf("  seed %llu: a forged call reached handle_call (%d; "
		       "%d of %d other messages reached handle_info)\n",
		    s, g_bad_req, g_svr_info, g_svr_sent);
		pass = 0;
	}
	if (g_bad_fsm != 0 || g_bad_event != 0) {
		printf("  seed %llu: a forged message passed for the "
		       "machine's (%d wrong answers, %d strange events)\n",
		    s, g_bad_fsm, g_bad_event);
		pass = 0;
	}
	if (g_evil != 0) {
		printf("  seed %llu: a forged add_child request started a "
		       "child (%d)\n",
		    s, g_evil);
		pass = 0;
	}
	if (g_drained != 0) {
		printf("  seed %llu: a relayed message drained %d of %d procs "
		       "that take a drain\n",
		    s, g_drained, N_DRAIN);
		pass = 0;
	}
	if (g_undrained != 0) {
		printf("  seed %llu: a real drain request ended only %d of %d "
		       "procs\n",
		    s, N_DRAIN - g_undrained, N_DRAIN);
		pass = 0;
	}
	return pass;
}

/* 1 iff the seed's run met (a)-(f); prints what failed. */
static int
check_one(uint64_t k, int rc, int restarts)
{
	int i, pass = check_frames(k), extra = 0;

	for (i = 0; i < N_KIDS; i++)
		extra += g_starts[i] - (i == g_crash_kid ? 2 : 1);
	if (extra != 0 || restarts != 1) {
		printf("  seed %llu: a forged DOWN restarted a live child "
		       "(starts beyond the one crash %d, restarts %d)\n",
		    (unsigned long long)k, extra, restarts);
		pass = 0;
	}
	if (g_lost_names != 0) {
		printf("  seed %llu: a forged DOWN dropped a live name (%d of "
		       "%d)\n",
		    (unsigned long long)k, g_lost_names, N_NAMED);
		pass = 0;
	}
	if (rc != XTC_OK || !g_done) {
		printf("  seed %llu: rc=%d done=%d\n", (unsigned long long)k,
		    rc, g_done);
		pass = 0;
	}
	return pass;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0, seed, st, st2;
	int n = 16, k, fails = 0, rc, rc2, r, r2, forged = 0;
	int starts[N_KIDS];

	if (argc > 1)
		base = strtoull(argv[1], NULL, 0);
	if (argc > 2)
		n = atoi(argv[2]);
	printf("== forged DOWN DST: %d seeds from base %llu ==\n", n,
	    (unsigned long long)base);
	for (k = 1; k <= n; k++) {
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)k);
		rc = run_one(seed, &r, &st);
		forged += g_forged;
		if (!check_one(base + (uint64_t)k, rc, r)) {
			fails++;
			continue;
		}
		memcpy(starts, g_starts, sizeof starts);
		rc2 = run_one(seed, &r2, &st2);
		if (rc2 != rc || r2 != r || st2 != st ||
		    memcmp(starts, g_starts, sizeof starts) != 0) {
			printf("  seed %llu: replay diverged\n",
			    (unsigned long long)(base + (uint64_t)k));
			fails++;
		}
	}
	if (fails != 0) {
		printf("FAIL: %d/%d forged DOWN seeds failed\n", fails, n);
		return 1;
	}
	if (forged == 0) {
		printf("FAIL: no forged DOWN was delivered\n");
		return 1;
	}
	printf("OK: forged DOWN DST -- %d seeds, %d forged DOWNs to a "
	       "supervisor and a reaper across 3 loops with latency, one real "
	       "crash each: only it restarted, every name kept; every call "
	       "answered by its server or machine; only a real drain request "
	       "drained; all replay\n",
	    n, forged);
	return 0;
}
