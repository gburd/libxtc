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
#include "xtc_svr.h"
#include "xtc_dst_inject.h"
#include "sim_int.h"

/*
 * DST coverage of the one svr.c edge test_sim_svr deliberately does not
 * reach: a call that races xtc_svr_stop.  test_sim_svr stops the server
 * only AFTER every client has finished, so the stop never interleaves
 * with a call in flight.  That ordering is what KNOWN_ISSUES calls out
 * as needing "a scheduler-ordering harness rather than a plain
 * injection point", and the simulator is that harness: it orders the
 * stop against each client's call deterministically from the seed, and
 * walking seeds walks the orderings.
 *
 * Shape: one server (an accumulator that replies with the running total
 * after its add) on loop 0, N_CLIENTS clients spread over the other
 * loops, each issuing N_OPS calls with a seeded pause between them, and
 * a STOPPER proc that sleeps a seeded number of ticks and then calls
 * xtc_svr_stop.  The stopper's delay is drawn from the APP stream, so it
 * lands anywhere from before the first call to after the last one, and a
 * different seed moves it.
 *
 * THE INVARIANT (what a call racing a stop must guarantee).  A call
 * returns exactly one of:
 *   XTC_OK        -- the server dispatched it.  The reply is then the
 *                    running total after THIS call's add, so it is
 *                    positive, is at most the sum of every payload the
 *                    server could have seen, and -- the load-bearing
 *                    part -- the server's handler ran exactly once for
 *                    it.
 *   an error      -- the server never dispatched it, so the accumulator
 *                    did NOT move for it.
 * Both are correct; which one a given call gets is the scheduler's
 * business.  What must never happen is a THIRD outcome:
 *   (a) a reply for a call the handler never ran (a fabricated reply),
 *   (b) the handler running for a call that got an error (a lost reply
 *       on an applied update: the caller believes nothing happened and
 *       retries, double-applying),
 *   (c) a call that neither replies nor errors (a hang: the stop
 *       released the server without waking the waiter).
 * The test counts, per run: calls that got XTC_OK (ok), calls that got
 * an error (err), and the server's own handler count (handled).  The
 * server adds a payload to the total exactly when it handles a call, so
 * the three are tied together by arithmetic that no scheduling can
 * change:
 *     handled == ok            (every handled call replied, and only
 *                               handled calls replied)
 *     ok + err == attempted    (no call vanished)
 *     total    == sum of the payloads of the handled calls
 * Each is checked per seed.  (c) shows up as the run failing to quiesce,
 * which xtc_sim_exec_run reports.
 *
 * The run also checks what every DST tier here checks: the whole run
 * replays byte-identically from its seed (same counts, same reply fold,
 * same sim state hash), and that BOTH outcomes actually occur across the
 * seed set -- a sweep where every call succeeded never exercised the
 * race at all, so the test fails rather than reporting a vacuous pass.
 *
 * Planted bug 160 (SVR_STOP_LOSTCALL) is the negative control: the
 * server checks stop_requested after dispatching the message instead of
 * before its recv, so a call that arrived before the stop is dropped
 * without a reply while its update has already been applied -- outcome
 * (b).  The handled == ok check catches it.
 */

#define N_LOOPS   4
#define N_CLIENTS 4
#define N_OPS     4

struct acc_state {
	long total;        /* sum of the payloads of handled calls */
	int  handled;      /* calls the handler ran for */
};

static struct acc_state g_st;

static int
acc_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	struct acc_state *s = st;
	long add = 0;
	if (n >= sizeof(long)) memcpy(&add, req, sizeof(long));
	s->total += add;
	s->handled++;
	(void)xtc_svr_reply(call, &s->total, sizeof s->total);
	return XTC_SVR_CONTINUE;
}

/* ---- per-run state ---- */

static xtc_pid_t  g_svr_pid;
static xtc_svr_t *g_svr;
static int  g_ok;          /* calls that returned XTC_OK */
static int  g_err;         /* calls that returned an error */
static int  g_attempted;   /* calls issued */
static long g_payload_sum; /* payloads of calls that returned XTC_OK */
static long g_reply_fold;  /* order-sensitive fold of the replies */
static int  g_bad_reply;   /* a reply outside its legal range */
static int  g_clients_done;

static void
fold(long *h, long v)
{
	long x = xtc_atomic_load_long(h, xtc_mo_relaxed);
	x = (long)((unsigned long)x * 1000003UL + (unsigned long)(v + 1));
	xtc_atomic_store_long(h, x, xtc_mo_relaxed);
}

/*
 * A client: N_OPS calls, each with a seeded payload and a seeded pause
 * before it, so the stopper's single delay lands at a different point in
 * each client's sequence.  Every call's outcome is counted, and a
 * successful call's reply is range-checked on the spot: it is the total
 * after this call's add, so it must be at least this payload (the
 * server's total only grows) and at most the sum of every payload any
 * client could have sent.
 */
static void
client(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < N_OPS; i++) {
		void  *rep = NULL;
		size_t rn = 0;
		long   payload;
		int    rc;

		(void)xtc_proc_sleep((int64_t)
		    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 4) * 1000 * 1000LL);
		payload = 1 + (long)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 8);
		xtc_atomic_fetch_add_i32(&g_attempted, 1, xtc_mo_relaxed);
		rc = xtc_svr_call(g_svr_pid, &payload, sizeof payload,
		    &rep, &rn, 200 * 1000 * 1000LL);
		if (rc == XTC_OK) {
			long val = 0;
			if (rn >= sizeof(long)) memcpy(&val, rep, sizeof val);
			xtc_atomic_fetch_add_i32(&g_ok, 1, xtc_mo_relaxed);
			xtc_atomic_fetch_add_long(&g_payload_sum, payload,
			    xtc_mo_relaxed);
			fold(&g_reply_fold, val);
			/* The running total after this add: at least this
			 * payload, at most every payload in the run. */
			if (val < payload ||
			    val > (long)(N_CLIENTS * N_OPS) * 8L)
				xtc_atomic_store_i32(&g_bad_reply, 1,
				    xtc_mo_relaxed);
		} else {
			xtc_atomic_fetch_add_i32(&g_err, 1, xtc_mo_relaxed);
		}
		if (rep != NULL) free(rep);
	}
	xtc_atomic_fetch_add_i32(&g_clients_done, 1, xtc_mo_relaxed);
}

/*
 * The stopper: sleep a seeded number of ticks, then stop the server.
 * The delay spans the clients' whole window (each client sleeps up to
 * 3 ms before each of its 4 calls), so across seeds the stop lands
 * before any call, between calls, and after them all.
 */
static void
stopper(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep((int64_t)
	    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 14) * 1000 * 1000LL);
	(void)xtc_svr_stop(g_svr);
}

/*
 * The winder: wait for the clients, then make sure the server is stopped
 * whatever the stopper did, so the run quiesces instead of sitting in
 * the server's 100 ms recv poll forever.
 */
static void
winder(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 4000; i++) {
		if (xtc_atomic_load_i32(&g_clients_done, xtc_mo_relaxed) >=
		    N_CLIENTS)
			break;
		(void)xtc_proc_sleep(1 * 1000 * 1000LL);
	}
	(void)xtc_svr_stop(g_svr);
}

struct run_out {
	int      ok, err, attempted, handled, bad_reply;
	long     total, payload_sum, reply_fold;
	uint64_t state;
};

static int
run_once(uint64_t seed, struct run_out *o)
{
	xtc_exec_t *e = NULL;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	int i, rc;

	xtc_atomic_store_i32(&g_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_err, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_attempted, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_bad_reply, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_clients_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_payload_sum, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_reply_fold, 0, xtc_mo_seq_cst);
	memset(&g_st, 0, sizeof g_st);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) !=
	    XTC_OK)
		return -1;

	cb.handle_call = acc_call;
	if (xtc_svr_start(xtc_exec_loop(e, 0), &cb, &g_st, NULL, &g_svr) !=
	    XTC_OK) {
		xtc_exec_destroy(e);
		return -1;
	}
	g_svr_pid = xtc_svr_pid(g_svr);

	for (i = 0; i < N_CLIENTS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e,
		    (unsigned)((i % (N_LOOPS - 1)) + 1)), client, NULL, NULL,
		    NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), stopper, NULL, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), winder, NULL, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	o->ok         = xtc_atomic_load_i32(&g_ok, xtc_mo_seq_cst);
	o->err        = xtc_atomic_load_i32(&g_err, xtc_mo_seq_cst);
	o->attempted  = xtc_atomic_load_i32(&g_attempted, xtc_mo_seq_cst);
	o->bad_reply  = xtc_atomic_load_i32(&g_bad_reply, xtc_mo_seq_cst);
	o->payload_sum = xtc_atomic_load_long(&g_payload_sum, xtc_mo_seq_cst);
	o->reply_fold  = xtc_atomic_load_long(&g_reply_fold, xtc_mo_seq_cst);
	o->handled    = g_st.handled;
	o->total      = g_st.total;
	o->state      = xtc_sim_state_hash(e);

	if (g_svr != NULL) {
		(void)xtc_svr_join(g_svr, 0);
		g_svr = NULL;
	}
	xtc_exec_destroy(e);
	return rc;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0, seed;
	struct run_out a, b;
	int n = 24, k, fails = 0, any_err = 0, any_ok = 0, rc, rc2;

	if (argc > 1) base = strtoull(argv[1], NULL, 0);
	if (argc > 2) n = atoi(argv[2]);
	printf("== svr stop-race DST: %d seeds from base %llu ==\n", n,
	    (unsigned long long)base);

	for (k = 1; k <= n; k++) {
		int pass = 1;
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)k);
		memset(&a, 0, sizeof a);
		memset(&b, 0, sizeof b);
		rc = run_once(seed, &a);

		if (rc != XTC_OK) {
			printf("  seed %llu: the run did not quiesce (rc=%d) "
			       "-- a call racing the stop neither replied nor "
			       "errored\n",
			    (unsigned long long)(base + (uint64_t)k), rc);
			pass = 0;
		}
		/* Every handled call replied, and only handled calls did. */
		if (a.handled != a.ok) {
			printf("  seed %llu: the server handled %d calls but "
			       "%d replied -- a call racing the stop %s\n",
			    (unsigned long long)(base + (uint64_t)k),
			    a.handled, a.ok,
			    a.handled > a.ok ?
			        "applied its update and lost its reply" :
			        "got a reply the handler never ran");
			pass = 0;
		}
		/* No call vanished. */
		if (a.ok + a.err != a.attempted) {
			printf("  seed %llu: %d calls issued but %d replied "
			       "and %d errored\n",
			    (unsigned long long)(base + (uint64_t)k),
			    a.attempted, a.ok, a.err);
			pass = 0;
		}
		/* The accumulator moved exactly for the replied calls. */
		if (a.total != a.payload_sum) {
			printf("  seed %llu: the server's total is %ld but the "
			       "replied calls' payloads sum to %ld -- an "
			       "errored call moved the accumulator\n",
			    (unsigned long long)(base + (uint64_t)k),
			    a.total, a.payload_sum);
			pass = 0;
		}
		if (a.bad_reply) {
			printf("  seed %llu: a reply was outside the running "
			       "total's legal range\n",
			    (unsigned long long)(base + (uint64_t)k));
			pass = 0;
		}
		if (pass) {
			rc2 = run_once(seed, &b);
			if (rc2 != rc || b.ok != a.ok || b.err != a.err ||
			    b.handled != a.handled || b.total != a.total ||
			    b.reply_fold != a.reply_fold ||
			    b.state != a.state) {
				printf("  seed %llu: replay diverged "
				       "(ok %d/%d err %d/%d handled %d/%d "
				       "total %ld/%ld fold %ld/%ld "
				       "state %016llx/%016llx)\n",
				    (unsigned long long)(base + (uint64_t)k),
				    a.ok, b.ok, a.err, b.err, a.handled,
				    b.handled, a.total, b.total, a.reply_fold,
				    b.reply_fold,
				    (unsigned long long)a.state,
				    (unsigned long long)b.state);
				pass = 0;
			}
		}
		if (a.err > 0) any_err++;
		if (a.ok > 0) any_ok++;
		if (!pass)
			fails++;
	}

	if (fails != 0) {
		printf("FAIL: %d/%d svr stop-race seeds failed\n", fails, n);
		return 1;
	}
	/*
	 * Both sides of the race must have happened, or the seeds never
	 * ordered a call against the stop and the pass means nothing.  A
	 * planted-bug build is exempt: the bug is allowed to collapse the
	 * outcome distribution, and the invariant checks above are what
	 * must catch it.
	 */
#if !defined(XTC_DST_INJECT_BUG)
	if (any_ok == 0 || any_err == 0) {
		printf("FAIL: the stop never raced a call (%d/%d seeds had a "
		       "served call, %d/%d had a refused one) -- widen the "
		       "stopper's delay\n", any_ok, n, any_err, n);
		return 1;
	}
#endif
	printf("OK: svr call-vs-stop under DST -- %d seeds, %d with a served "
	       "call and %d with a refused one; every handled call replied "
	       "and only handled calls did, no call vanished, the "
	       "accumulator moved only for replied calls, and every seed "
	       "replays byte-identically\n", n, any_ok, any_err);
	return 0;
}
