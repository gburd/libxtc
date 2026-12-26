/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_tnt.c
 *	Deterministic Simulation Testing of the tnt (Tina) Isolate layer's
 *	deterministic actor core (src/orc/tnt.c), driven by the seeded
 *	single-thread simulator via __xtc_tnt_run_sim.
 *
 *	tnt was designed for DST: a handler returns a TRANSITION (not a
 *	syscall) and I/O is stage-then-commit, so the shard scheduler is a
 *	pure function of message arrival order.  Under sim the shard parks
 *	via a sim-clock sleep (not the real wake pipe) and the seeded
 *	scheduler makes the whole run a pure function of the seed.
 *
 *	This test exercises the deterministic ACTOR CORE across TWO shards,
 *	driving the sim-visible shard-wake seam: under sim the shard parks
 *	on its own proc mailbox and shard_wake wakes it via xtc_send (the
 *	fully-modeled cross-loop park/wake path), so cross-shard delivery
 *	and wall-clock timers wake the target shard deterministically.
 *	The driver mixes self-KICK messages, a cross-SHARD send to a peer
 *	on shard 1, and a one-shot TIMER:
 *	  (a) spawn into typed arenas + every ADD applied exactly once
 *	      (no lost / duplicated message under the seeded interleaving);
 *	  (b) drop-on-full: flooding a bounded mailbox in one turn drops
 *	      the overflow with MAILBOX_FULL feedback; delivered + dropped
 *	      == sent (nothing silently lost);
 *	  (c) generational stale-handle: a send to a torn-down slot's OLD
 *	      handle returns STALE_HANDLE, never mis-delivers to a reused
 *	      slot;
 *	  (d) a CROSS-SHARD send is delivered to a peer on another shard;
 *	  (e) a one-shot TIMER fires (delivered on the sim virtual clock);
 *	  (f) clean quiescence (XTC_OK), no deadlock / livelock;
 *	  (g) REPLAY: identical result fingerprint for a repeated seed;
 *	  (h) LIVENESS: an Isolate with queued messages is dispatched within
 *	      a bounded number of ticks (the shard skips an arena whose
 *	      count of READY slots is 0, so a READY slot the count misses
 *	      would never run);
 *	  (i) FAIRNESS: more always-READY Isolates than their type's
 *	      budget_weight share the turns round-robin (the dispatch
 *	      cursor resumes where the budget stopped it);
 *	  (j) ORDER: a tick the budget did not stop leaves the cursor where
 *	      it was, so the next tick dispatches in the same slot order;
 *	  (k) a handler that YIELDs from a timer completion gets its turn;
 *	  (l) BEHIND: an Isolate made READY by a later slot of its own type,
 *	      during that type's pass, runs (on the next tick).  It is the
 *	      one case where the pass must count a READY slot it has already
 *	      passed; the --enable-diagnostic recount checks that count
 *	      here;
 *	  (m) STARVE: an Isolate that is READY ahead of the pass runs in
 *	      that pass, while an earlier slot of its type keeps making a
 *	      slot between them READY (a pass that took that slot for one
 *	      behind it would end before the one ahead, on every tick);
 *	  (n) WAITIO: the count is kept where a completion, not a pass,
 *	      runs the handler: an Isolate that waits for a timer with a
 *	      message queued handles the message once the timer's turn
 *	      returns WAIT_MESSAGE, and one that has mail queued when its
 *	      timer fires and returns WAIT_IO leaves the count, and keeps
 *	      the mail for later;
 *	  (o) an init that returns CRASH is refused and leaves no READY
 *	      slot counted (a count that stays too high keeps the shard
 *	      from ever parking: here, the run would not end);
 *	  (p) STOP: an xtc_tnt_stop made before the run is honored by it
 *	      (the run returns XTC_OK and no Isolate runs), and by that run
 *	      only.
 *
 *	NOT covered here, deliberately: the socket courier I/O (raw
 *	recv/send) needs a real kernel, not-coverable-by-design; no isolate
 *	here stages fd I/O.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xtc.h"
#include "xtc_tnt.h"
#include "xtc_sim.h"

/* Internal DST harness entry (test-only; not part of the public API). */
extern int __xtc_tnt_run_sim(const xtc_tnt_spec_t *spec, uint64_t seed,
    long max_steps);

/* ---- Per-run observed results (reset each run) --------------------- */
typedef struct results {
	int counter_msgs;  /* ADDs handled by the counter */
	int counter_value; /* accumulated total */
	int sink_handled;  /* PINGs the overflow sink actually ran */
	int drop_full;     /* sends that hit MAILBOX_FULL */
	int drop_stale;    /* sends that hit STALE_HANDLE */
	int done_seen;     /* isolates torn down (DONE) */
	int peer_got;      /* CROSS-SHARD delivery to shard 1 */
	int timer_fired;   /* one-shot timer delivered */
	int stalled;       /* phase whose wait ran past POLL_MAX ticks */
	int spin_turns[5]; /* turns each always-READY spinner got */
	int spin_total;
	int ping_order;    /* the Sink slots that took a PING, base 4 */
	int yield_turns;   /* tag-0 turns the driver got after a YIELD */
	int hops;          /* the Hop slots that ran, in order, base 4 */
	int starve[3];     /* turns of the feeder, the eater, the bystander */
	int starve_fed;    /* messages the feeder sent the eater */
	int starved;       /* the bystander fell behind the feeder */
	int wio;           /* the WIO Isolate's steps, one bit each */
	int crash_refused; /* a spawn whose init returns CRASH was refused */
	int all_pass;      /* driver verdict for this run */
} results_t;

static results_t g_res;

#define N_ADD   8              /* ADDs; expected total 1+..+8 = 36 */
#define N_FLOOD 20             /* flood count for the drop-on-full sink */
#define SINK_CAP 4             /* that sink's mailbox capacity */
#define POLL_MAX 64            /* ticks a queued message may wait */
#define N_SPIN  5              /* always-READY spinners ... */
#define SPIN_BUDGET 3          /* ... of a type dispatched 3 a tick */
#define SPIN_TOTAL (N_SPIN * 40) /* turns they take between them */
#define PING_ORDER ((((1 * 4 + 1) * 4 + 2) * 4 + 1) * 4 + 1)
/* Turns the feeder takes.  More than POLL_MAX, so that a wake lost for
 * every Isolate is reported by the driver's bound, as LIVENESS, before
 * the feeder's count reports its own Isolates' share of it. */
#define STARVE_TURNS 100

/* ---- Type ids ---- */
#define T_COUNTER 0
#define T_SINK    1
#define T_PEER    2
#define T_DRIVER  3
#define T_SPIN    4
#define T_HOP     5
#define T_STARVE  6
#define T_WIO     7

/* ---- User tags ---- */
#define TAG_ADD  (XTC_TNT_USER_TAG_BASE + 0)
#define TAG_PING (XTC_TNT_USER_TAG_BASE + 1)
#define TAG_DONE (XTC_TNT_USER_TAG_BASE + 2)
#define TAG_PEER (XTC_TNT_USER_TAG_BASE + 3)
#define TAG_KICK (XTC_TNT_USER_TAG_BASE + 4)
#define TAG_HOP  (XTC_TNT_USER_TAG_BASE + 5)
#define TAG_FEED (XTC_TNT_USER_TAG_BASE + 6)
#define TAG_WIO  (XTC_TNT_USER_TAG_BASE + 7)

/* ==== COUNTER: accumulate an int payload ==== */
typedef struct counter_iso { int total; } counter_iso_t;

static xtc_tnt_transition_t
counter_init(void *s, const void *a, size_t n)
{ counter_iso_t *c = xtc_tnt_self_as(counter_iso_t, s); (void)a; (void)n;
  c->total = 0; return XTC_TNT_TRANSITION_WAIT_MESSAGE; }

static xtc_tnt_transition_t
counter_handler(void *s, xtc_tnt_message_t *m)
{
	counter_iso_t *c = xtc_tnt_self_as(counter_iso_t, s);
	if (m->tag == TAG_ADD) {
		c->total += *xtc_tnt_payload_as(int, m);
		xtc_atomic_fetch_add_i32(&g_res.counter_msgs, 1,
		    xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_res.counter_value, c->total,
		    xtc_mo_seq_cst);
	}
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* ==== SINK: count PINGs; TAG_DONE tears down (generation bump) ==== */
typedef struct sink_iso { int seen; } sink_iso_t;

static xtc_tnt_transition_t
sink_init(void *s, const void *a, size_t n)
{ sink_iso_t *k = xtc_tnt_self_as(sink_iso_t, s); (void)a; (void)n;
  k->seen = 0; return XTC_TNT_TRANSITION_WAIT_MESSAGE; }

static xtc_tnt_transition_t
sink_handler(void *s, xtc_tnt_message_t *m)
{
	sink_iso_t *k = xtc_tnt_self_as(sink_iso_t, s);
	if (m->tag == TAG_DONE) {
		xtc_atomic_fetch_add_i32(&g_res.done_seen, 1, xtc_mo_seq_cst);
		return XTC_TNT_TRANSITION_DONE;
	}
	if (m->tag == TAG_PING) {
		k->seen++;
		g_res.ping_order = g_res.ping_order * 4 +
		    (int)xtc_tnt_handle_slot(xtc_tnt_self());
		xtc_atomic_fetch_add_i32(&g_res.sink_handled, 1,
		    xtc_mo_seq_cst);
	}
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* ==== PEER: another isolate type; receives a same-shard send ==== */
typedef struct peer_iso { int hits; } peer_iso_t;

static xtc_tnt_transition_t
peer_init(void *s, const void *a, size_t n)
{ peer_iso_t *p = xtc_tnt_self_as(peer_iso_t, s); (void)a; (void)n;
  p->hits = 0; return XTC_TNT_TRANSITION_WAIT_MESSAGE; }

static xtc_tnt_transition_t
peer_handler(void *s, xtc_tnt_message_t *m)
{
	peer_iso_t *p = xtc_tnt_self_as(peer_iso_t, s);
	if (m->tag == TAG_PEER) {
		p->hits++;
		xtc_atomic_store_i32(&g_res.peer_got, 1, xtc_mo_seq_cst);
	}
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* ==== SPIN: READY on every tick (YIELD) until SPIN_TOTAL turns ==== */
typedef struct spin_iso { int idx; } spin_iso_t;

static xtc_tnt_transition_t
spin_init(void *s, const void *a, size_t n)
{ spin_iso_t *p = xtc_tnt_self_as(spin_iso_t, s); (void)n;
  p->idx = *(const int *)a; return XTC_TNT_TRANSITION_YIELD; }

static xtc_tnt_transition_t
spin_handler(void *s, xtc_tnt_message_t *m)
{
	spin_iso_t *p = xtc_tnt_self_as(spin_iso_t, s);
	(void)m;
	if (g_res.spin_total >= SPIN_TOTAL)
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	g_res.spin_turns[p->idx]++;
	g_res.spin_total++;
	return XTC_TNT_TRANSITION_YIELD;
}

/* ==== HOP: three waiting Isolates; the last one's turn wakes the first,
 * which the pass over their arena has already gone by ==== */
static xtc_tnt_handle_t g_hop[3];

static xtc_tnt_transition_t
hop_init(void *s, const void *a, size_t n)
{ (void)s; (void)a; (void)n; return XTC_TNT_TRANSITION_WAIT_MESSAGE; }

static xtc_tnt_transition_t
hop_handler(void *s, xtc_tnt_message_t *m)
{
	(void)s;
	if (m->tag != TAG_HOP)
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	g_res.hops = g_res.hops * 4 +
	    (int)xtc_tnt_handle_slot(xtc_tnt_self()) + 1;
	if (xtc_tnt_self() == g_hop[2])
		(void)xtc_tnt_send(g_hop[0], TAG_HOP, NULL, 0);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* ==== STARVE: slot 0 (the feeder) yields every turn and wakes slot 1
 * (the eater) whenever it waits again; slot 2 (the bystander) yields
 * every turn.  In every pass the eater becomes READY ahead of the pass
 * and leaves READY again, and the bystander is READY ahead of the pass
 * throughout: it must get a turn in every pass the feeder does ==== */
typedef struct starve_iso { int idx; } starve_iso_t;
static xtc_tnt_handle_t g_starve[3];

static xtc_tnt_transition_t
starve_init(void *s, const void *a, size_t n)
{
	starve_iso_t *v = xtc_tnt_self_as(starve_iso_t, s);

	(void)n;
	v->idx = *(const int *)a;
	return v->idx == 1 ? XTC_TNT_TRANSITION_WAIT_MESSAGE :
	    XTC_TNT_TRANSITION_YIELD;
}

static xtc_tnt_transition_t
starve_handler(void *s, xtc_tnt_message_t *m)
{
	starve_iso_t *v = xtc_tnt_self_as(starve_iso_t, s);

	if (v->idx == 1) {
		if (m->tag == TAG_FEED)
			g_res.starve[1]++;
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}
	if (g_res.starve[0] >= STARVE_TURNS)
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;   /* the feeder ended */
	if (v->idx == 2) {
		g_res.starve[2]++;
		return XTC_TNT_TRANSITION_YIELD;
	}
	if (++g_res.starve[0] == STARVE_TURNS) {
		/* The bystander follows the feeder in each pass, so it is
		 * one turn behind here.  One that starved stays READY for
		 * good and the run would never go idle: end it. */
		if (g_res.starve[2] + 2 < STARVE_TURNS) {
			g_res.starved = 1;
			xtc_tnt_stop();
		}
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}
	if (g_res.starve[1] == g_res.starve_fed) {   /* it waits again */
		g_res.starve_fed++;
		(void)xtc_tnt_send(g_starve[1], TAG_FEED, NULL, 0);
	}
	return XTC_TNT_TRANSITION_YIELD;
}

/* ==== WIO: the READY count where a completion runs the handler.  The
 * driver sends it a PING as soon as it is spawned; its turns:
 *   init          arm a timer, WAIT_IO (the PING queues; no READY);
 *   timer         WAIT_MESSAGE: READY, because the PING is queued;
 *   PING          arm a timer that is due at once, send itself a PING,
 *                 WAIT_MESSAGE: READY with mail when the timer fires
 *                 (a PING that gets its turn first is sent again);
 *   timer         arm a timer, WAIT_IO: out of READY, the PING kept;
 *   timer         WAIT_MESSAGE: READY again, for the kept PING;
 *   PING          the end.
 * A second spawn of the type, with a nonzero argument, fails in init. ==== */
typedef struct wio_iso { int step; } wio_iso_t;

static xtc_tnt_transition_t
wio_init(void *s, const void *a, size_t n)
{
	wio_iso_t *w = xtc_tnt_self_as(wio_iso_t, s);

	(void)n;
	if (*(const int *)a != 0)
		return xtc_tnt_transition_to_crash(XTC_TNT_FAULT_INIT_FAILED);
	w->step = 0;
	xtc_tnt_register_timer(100 * 1000, TAG_WIO);
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
wio_handler(void *s, xtc_tnt_message_t *m)
{
	wio_iso_t *w = xtc_tnt_self_as(wio_iso_t, s);

	if (m->tag == TAG_WIO && w->step == 0) {
		w->step = 1;
	} else if (m->tag == TAG_PING && w->step == 1) {
		g_res.wio |= 1;
		w->step = 2;
		xtc_tnt_register_timer(0, TAG_WIO);
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_PING, NULL, 0);
	} else if (m->tag == TAG_PING && w->step == 2) {
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_PING, NULL, 0);
	} else if (m->tag == TAG_WIO && w->step == 2) {
		g_res.wio |= 2;
		w->step = 3;
		xtc_tnt_register_timer(100 * 1000, TAG_WIO);
		return XTC_TNT_TRANSITION_WAIT_IO;
	} else if (m->tag == TAG_WIO && w->step == 3) {
		w->step = 4;
	} else if (m->tag == TAG_PING && w->step == 4) {
		g_res.wio |= 4;
		w->step = 5;
	}
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* ==== DRIVER: purely message-driven; each phase self-KICKs and only
 * advances once it has observed the prior phase's effect. ==== */
typedef struct driver_iso {
	int          phase;
	int          polls;     /* ticks spent waiting in this phase */
	xtc_tnt_handle_t counter;
	xtc_tnt_handle_t sink;      /* torn down for the staleness check */
	xtc_tnt_handle_t fullsink;  /* flooded for drop-on-full */
	xtc_tnt_handle_t latesink;  /* one PING, a tick after the flood */
	int          yielded;   /* the first timer turn YIELDed */
	xtc_tnt_handle_t peer;
} driver_iso_t;

static xtc_tnt_transition_t
driver_init(void *s, const void *a, size_t n)
{
	driver_iso_t *d = xtc_tnt_self_as(driver_iso_t, s); (void)a; (void)n;
	memset(d, 0, sizeof(*d));
	(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t driver_timer(driver_iso_t *d);

/* One more tick of waiting for an Isolate that has a message queued.
 * Every tick dispatches each READY slot (the budgets here cover every
 * slot but the spinners'), so the wait is a few ticks; past POLL_MAX
 * the Isolate was not dispatched at all. */
static xtc_tnt_transition_t
driver_poll(driver_iso_t *d)
{
	if (++d->polls > POLL_MAX) {
		xtc_atomic_store_i32(&g_res.stalled, d->phase, xtc_mo_seq_cst);
		xtc_tnt_stop();
		return XTC_TNT_TRANSITION_DONE;
	}
	(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
driver_handler(void *s, xtc_tnt_message_t *m)
{
	driver_iso_t *d = xtc_tnt_self_as(driver_iso_t, s);

	if (m->tag == XTC_TNT_TAG_TIMER)
		return driver_timer(d);
	if (m->tag == 0 && d->yielded) {
		/* The turn a YIELD buys: carry on where the timer left. */
		g_res.yield_turns++;
		return driver_timer(d);
	}
	if (m->tag != TAG_KICK)
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;

	/* phase 0: spawn same-shard isolates; route the PEER onto shard 1
	 * via spawn_on (asynchronous -- it materialises when shard 1 next
	 * ticks, so we must not send to it until a barrier confirms it). */
	if (d->phase == 0) {
		xtc_tnt_handle_t wio = XTC_TNT_HANDLE_NONE;
		int i;
		xtc_tnt_spawn(T_COUNTER, NULL, 0, &d->counter);
		xtc_tnt_spawn(T_SINK, NULL, 0, &d->sink);
		xtc_tnt_spawn(T_SINK, NULL, 0, &d->fullsink);
		xtc_tnt_spawn(T_SINK, NULL, 0, &d->latesink);
		for (i = 0; i < N_SPIN; i++)
			xtc_tnt_spawn(T_SPIN, &i, sizeof i, NULL);
		for (i = 0; i < 3; i++)
			xtc_tnt_spawn(T_HOP, NULL, 0, &g_hop[i]);
		(void)xtc_tnt_send(g_hop[2], TAG_HOP, NULL, 0);
		for (i = 0; i < 3; i++)
			xtc_tnt_spawn(T_STARVE, &i, sizeof i, &g_starve[i]);
		i = 0;
		xtc_tnt_spawn(T_WIO, &i, sizeof i, &wio);
		(void)xtc_tnt_send(wio, TAG_PING, NULL, 0);
		i = 1;
		g_res.crash_refused = xtc_tnt_spawn(T_WIO, &i, sizeof i,
		    &wio) == XTC_TNT_SPAWN_INIT_FAILED &&
		    wio == XTC_TNT_HANDLE_NONE;
		(void)xtc_tnt_spawn_on(1, T_PEER, NULL, 0);
		/* Deterministic peer handle: shard 1, type PEER, slot 0, gen 1. */
		d->peer = xtc_tnt_handle_make(1, T_PEER, 0, 1);
		d->phase = 1;
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}

	/* phase 1: send N_ADD ADDs, then poll (via self-KICK) until the
	 * counter has applied all of them.  Proves every message is
	 * delivered exactly once regardless of the seeded interleaving. */
	if (d->phase == 1) {
		int i, total = 0;
		for (i = 1; i <= N_ADD; i++)
			(void)xtc_tnt_send(d->counter, TAG_ADD, &i, sizeof i);
		for (i = 1; i <= N_ADD; i++) total += i;
		(void)total;
		d->phase = 2;
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}
	if (d->phase == 2) {
		if (xtc_atomic_load_i32(&g_res.counter_msgs, xtc_mo_seq_cst) <
		    N_ADD)
			return driver_poll(d);   /* not drained yet */
		d->polls = 0;
		d->phase = 3;
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}

	/* phase 3: flood fullsink in ONE turn -> mailbox fills, overflow
	 * dropped with MAILBOX_FULL. */
	if (d->phase == 3) {
		int i;
		for (i = 0; i < N_FLOOD; i++)
			if (xtc_tnt_send(d->fullsink, TAG_PING, NULL, 0) ==
			    XTC_TNT_SEND_MAILBOX_FULL)
				xtc_atomic_fetch_add_i32(&g_res.drop_full, 1,
				    xtc_mo_seq_cst);
		d->phase = 4;
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}

	/* phase 4: tear down sink, then poll until its DONE is processed.
	 * The tick before this turn dispatched only fullsink (slot 1) of
	 * the Sink arena, which left its cursor at slot 0; the PING to
	 * latesink (slot 2) is therefore handled AFTER fullsink's next one
	 * (a cursor left behind slot 1 would handle it first). */
	if (d->phase == 4) {
		(void)xtc_tnt_send(d->latesink, TAG_PING, NULL, 0);
		(void)xtc_tnt_send(d->sink, TAG_DONE, NULL, 0);
		d->phase = 5;
		(void)xtc_tnt_send(xtc_tnt_self(), TAG_KICK, NULL, 0);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}
	if (d->phase == 5) {
		if (xtc_atomic_load_i32(&g_res.done_seen, xtc_mo_seq_cst) < 1)
			return driver_poll(d);
		/* sink slot is torn down + generation bumped: a send to the
		 * OLD handle must be STALE (never mis-delivered). */
		if (xtc_tnt_send(d->sink, TAG_PING, NULL, 0) ==
		    XTC_TNT_SEND_STALE_HANDLE)
			xtc_atomic_fetch_add_i32(&g_res.drop_stale, 1,
			    xtc_mo_seq_cst);
		/* Arm a one-shot TIMER.  The cross-SHARD send to the peer on
		 * shard 1 (and its retry until the async spawn_on materialises
		 * the peer) happens in the timer handler -- so this run
		 * exercises a timer redelivered around a cross-shard send, the
		 * exact case the sim-visible shard-wake seam fixed. */
		xtc_tnt_register_timer(2LL * 1000 * 1000, XTC_TNT_TAG_TIMER);
		d->phase = 6;
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}

	/* phase 6 is driven by the TIMER, not a KICK -- see driver_timer. */
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
driver_timer(driver_iso_t *d)
{
	xtc_atomic_store_i32(&g_res.timer_fired, 1, xtc_mo_seq_cst);
	/* The first timer turn YIELDs: the completion leaves the driver
	 * READY with an empty mailbox, and its next turn (tag 0) comes
	 * back here. */
	if (!d->yielded) {
		d->yielded = 1;
		return XTC_TNT_TRANSITION_YIELD;
	}
	/* CROSS-SHARD send to the peer on shard 1.  spawn_on is async, so
	 * the peer may not exist on the first attempt (STALE); retry on the
	 * next timer tick.  The seam guarantees a successful cross-shard
	 * send wakes shard 1 deterministically -- and this timer being
	 * redelivered after a cross-shard send is the exact case the seam
	 * fixed. */
	if (xtc_atomic_load_i32(&g_res.peer_got, xtc_mo_seq_cst) < 1) {
		(void)xtc_tnt_send(d->peer, TAG_PEER, NULL, 0);
		xtc_tnt_register_timer(2LL * 1000 * 1000, XTC_TNT_TAG_TIMER);
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	}
	{
		int total = 0, i, pass = 1;
		for (i = 1; i <= N_ADD; i++) total += i;
		pass &= (xtc_atomic_load_i32(&g_res.counter_value,
		             xtc_mo_seq_cst) == total);
		pass &= (xtc_atomic_load_i32(&g_res.counter_msgs,
		             xtc_mo_seq_cst) == N_ADD);
		/* Flooding N_FLOOD into a cap-SINK_CAP mailbox in ONE turn
		 * accepts exactly SINK_CAP and drops the rest with
		 * MAILBOX_FULL (nothing silently lost).  The accepted ones are
		 * then handled, but the last may still be pending when we stop,
		 * so assert the drop count exactly and handled as a bound. */
		pass &= (xtc_atomic_load_i32(&g_res.drop_full,
		             xtc_mo_seq_cst) == N_FLOOD - SINK_CAP);
		pass &= (xtc_atomic_load_i32(&g_res.sink_handled,
		             xtc_mo_seq_cst) >= 1);
		pass &= (xtc_atomic_load_i32(&g_res.sink_handled,
		             xtc_mo_seq_cst) <= SINK_CAP + 1);
		/* fullsink is slot 1, latesink slot 2: 1 1 2 1 1. */
		pass &= (g_res.ping_order == PING_ORDER);
		pass &= (g_res.yield_turns == 1);
		/* Hop slot 2 ran, then slot 0: (2 + 1) * 4 + (0 + 1). */
		pass &= (g_res.hops == 13);
		pass &= (g_res.starve[0] == STARVE_TURNS &&
		    g_res.starve[2] + 2 >= STARVE_TURNS);
		pass &= (g_res.wio == 7);
		pass &= (g_res.crash_refused == 1);
		pass &= (xtc_atomic_load_i32(&g_res.drop_stale,
		             xtc_mo_seq_cst) == 1);
		pass &= (xtc_atomic_load_i32(&g_res.done_seen,
		             xtc_mo_seq_cst) == 1);
		pass &=
		    (xtc_atomic_load_i32(&g_res.peer_got, xtc_mo_seq_cst) == 1);
		pass &= (xtc_atomic_load_i32(&g_res.timer_fired,
		             xtc_mo_seq_cst) == 1);
		/* Round-robin: no spinner is more than one turn ahead. */
		pass &= (g_res.spin_total == SPIN_TOTAL);
		for (i = 0; i < N_SPIN; i++)
			pass &= (g_res.spin_turns[i] >= SPIN_TOTAL / N_SPIN - 1 &&
			    g_res.spin_turns[i] <= SPIN_TOTAL / N_SPIN + 1);
		xtc_atomic_store_i32(&g_res.all_pass, pass, xtc_mo_seq_cst);
		xtc_tnt_stop();
		return XTC_TNT_TRANSITION_DONE;
	}
}

static const xtc_tnt_type_t test_types[] = {
	{ .id = T_COUNTER, .name = "Counter", .slot_count = 8,
	  .stride = sizeof(counter_iso_t), .mailbox_capacity = 32,
	  .budget_weight = 32, .init_fn = counter_init,
	  .handler_fn = counter_handler },
	{ .id = T_SINK, .name = "Sink", .slot_count = 8,
	  .stride = sizeof(sink_iso_t), .mailbox_capacity = SINK_CAP,
	  .budget_weight = 32, .init_fn = sink_init,
	  .handler_fn = sink_handler },
	{ .id = T_PEER, .name = "Peer", .slot_count = 8,
	  .stride = sizeof(peer_iso_t), .mailbox_capacity = 8,
	  .budget_weight = 8, .init_fn = peer_init,
	  .handler_fn = peer_handler },
	{ .id = T_DRIVER, .name = "Driver", .slot_count = 2,
	  .stride = sizeof(driver_iso_t), .mailbox_capacity = 8,
	  .budget_weight = 2, .init_fn = driver_init,
	  .handler_fn = driver_handler },
	{ .id = T_SPIN, .name = "Spin", .slot_count = 8,
	  .stride = sizeof(spin_iso_t), .mailbox_capacity = 4,
	  .budget_weight = SPIN_BUDGET, .init_fn = spin_init,
	  .handler_fn = spin_handler },
	{ .id = T_HOP, .name = "Hop", .slot_count = 4,
	  .stride = 8, .mailbox_capacity = 2,
	  .budget_weight = 0, .init_fn = hop_init,
	  .handler_fn = hop_handler },
	{ .id = T_STARVE, .name = "Starve", .slot_count = 8,
	  .stride = sizeof(starve_iso_t), .mailbox_capacity = 4,
	  .budget_weight = 0, .init_fn = starve_init,
	  .handler_fn = starve_handler },
	{ .id = T_WIO, .name = "Wio", .slot_count = 4,
	  .stride = sizeof(wio_iso_t), .mailbox_capacity = 4,
	  .budget_weight = 0, .init_fn = wio_init,
	  .handler_fn = wio_handler },
};

/* Run one seeded simulation; return a 64-bit result fingerprint.
 * pass_out receives the driver verdict, rc_out the run result. */
static uint64_t
run_one(uint64_t seed, int *pass_out, int *rc_out)
{
	xtc_tnt_spec_t spec = XTC_TNT_SPEC_INIT;
	int rc, i;
	uint64_t fp;

	memset(&g_res, 0, sizeof(g_res));
	spec.name = "tnt-sim";
	spec.types = test_types;
	spec.n_types = 8;
	spec.shard_count = 2;          /* shard 0 drives; shard 1 hosts the
	                                * cross-shard peer -- exercises the
	                                * sim-visible shard-wake seam. */
	spec.scratch_size = 65536;
	spec.recv_buf_size = 256;
	spec.boot_type = T_DRIVER;

	rc = __xtc_tnt_run_sim(&spec, seed, 5000000);
	if (rc_out) *rc_out = rc;
	if (pass_out)
		*pass_out =
		    xtc_atomic_load_i32(&g_res.all_pass, xtc_mo_seq_cst);

	fp = 1469598103934665603ull;
#define MIX(v) do { fp ^= (uint64_t)(uint32_t)(v); \
	                    fp *= 1099511628211ull; } while (0)
	MIX(xtc_atomic_load_i32(&g_res.counter_msgs, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.counter_value, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.sink_handled, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.drop_full, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.drop_stale, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.done_seen, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.peer_got, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.timer_fired, xtc_mo_seq_cst));
	MIX(xtc_atomic_load_i32(&g_res.stalled, xtc_mo_seq_cst));
	for (i = 0; i < N_SPIN; i++)
		MIX(g_res.spin_turns[i]);
	MIX(g_res.ping_order);
	MIX(g_res.yield_turns);
	MIX(g_res.hops);
	for (i = 0; i < 3; i++)
		MIX(g_res.starve[i]);
	MIX(g_res.starve_fed);
	MIX(g_res.starved);
	MIX(g_res.wio);
	MIX(g_res.crash_refused);
	MIX(rc);
#undef MIX
	return fp;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0x7473726174ull;  /* "tnt" seed base */
	int n = 24;
	int i, j, fails = 0;

	if (argc > 1) base = strtoull(argv[1], NULL, 0);
	if (argc > 2) n = atoi(argv[2]);

	printf("== tnt DST: %d seeds from base 0x%llx ==\n", n,
	    (unsigned long long)base);

	for (i = 0; i < n; i++) {
		uint64_t seed = base + (uint64_t)i * 0x9E3779B97F4A7C15ull;
		int pass = 0, rc = 0, pass2 = 0, rc2 = 0;
		uint64_t fp, fp2;

		/* STOP: requested with no system up, so the next run must
		 * not start; the run after it (below) must. */
		xtc_tnt_stop();
		(void)run_one(seed, &pass, &rc);
		if (rc != XTC_OK || g_res.spin_total != 0 ||
		    xtc_atomic_load_i32(&g_res.counter_msgs, xtc_mo_seq_cst)) {
			printf("  seed 0x%016llx: FAIL STOP: a stop requested "
			    "before the run did not stop it (rc=%d, the "
			    "system ran)\n", (unsigned long long)seed, rc);
			fails++;
			continue;
		}

		fp = run_one(seed, &pass, &rc);
		if (rc != XTC_OK) {
			/* XTC_E_AGAIN: still busy at the step budget.  A shard
			 * whose count of READY slots stays above zero with no
			 * READY slot never parks, and the virtual clock, which
			 * moves only when every loop is idle, stops. */
			printf("  seed 0x%016llx: rc=%d (want OK) FAIL%s\n",
			    (unsigned long long)seed, rc, rc == XTC_E_AGAIN ?
			    ": the run never went idle (a shard that does "
			    "not park)" : "");
			fails++;
			continue;
		}
		if (g_res.starved) {
			printf("  seed 0x%016llx: FAIL STARVE: a READY Isolate "
			    "ahead of an ended pass got %d turns to its "
			    "neighbour's %d\n", (unsigned long long)seed,
			    g_res.starve[2], g_res.starve[0]);
			fails++;
			continue;
		}
		if (xtc_atomic_load_i32(&g_res.stalled, xtc_mo_seq_cst)) {
			printf("  seed 0x%016llx: FAIL LIVENESS: an Isolate "
			    "with queued messages was not dispatched in %d "
			    "ticks (driver phase %d)\n",
			    (unsigned long long)seed, POLL_MAX,
			    xtc_atomic_load_i32(&g_res.stalled,
			        xtc_mo_seq_cst));
			fails++;
			continue;
		}
		if (!pass && g_res.spin_total != SPIN_TOTAL) {
			printf("  seed 0x%016llx: FAIL: the spinners took %d "
			    "of %d turns\n", (unsigned long long)seed,
			    g_res.spin_total, SPIN_TOTAL);
			fails++;
			continue;
		}
		for (j = 0; !pass && j < N_SPIN; j++)
			if (g_res.spin_turns[j] < SPIN_TOTAL / N_SPIN - 1 ||
			    g_res.spin_turns[j] > SPIN_TOTAL / N_SPIN + 1) {
				printf("  seed 0x%016llx: FAIL FAIRNESS: the "
				    "always-READY spinners' turns were %d %d "
				    "%d %d %d (want %d each, round-robin)\n",
				    (unsigned long long)seed,
				    g_res.spin_turns[0], g_res.spin_turns[1],
				    g_res.spin_turns[2], g_res.spin_turns[3],
				    g_res.spin_turns[4], SPIN_TOTAL / N_SPIN);
				break;
			}
		if (!pass && g_res.ping_order != PING_ORDER)
			printf("  seed 0x%016llx: FAIL ORDER: the Sink slots "
			    "took their PINGs in order %d (base 4; want %d)\n",
			    (unsigned long long)seed, g_res.ping_order,
			    PING_ORDER);
		if (!pass && g_res.hops != 13)
			printf("  seed 0x%016llx: FAIL BEHIND: the Hop slots "
			    "ran as %d (base 4; want 13: slot 2, then the "
			    "slot it woke behind the pass)\n",
			    (unsigned long long)seed, g_res.hops);
		if (!pass && g_res.wio != 7)
			printf("  seed 0x%016llx: FAIL WAITIO: the Isolate that "
			    "waits for timers took steps %d (want 7; 1: the "
			    "message queued while it waited, 2: a timer that "
			    "fired with mail queued, 4: that mail, after the "
			    "next timer)\n", (unsigned long long)seed,
			    g_res.wio);
		if (!pass && !g_res.crash_refused)
			printf("  seed 0x%016llx: FAIL: a spawn whose init "
			    "returns CRASH was not refused\n",
			    (unsigned long long)seed);
		if (!pass && g_res.yield_turns != 1)
			printf("  seed 0x%016llx: FAIL: a YIELD from a timer "
			    "completion bought %d turns (want 1)\n",
			    (unsigned long long)seed, g_res.yield_turns);
		if (!pass) {
			printf(
			    "  seed 0x%016llx: invariants FAIL "
			    "(cv=%d cm=%d sh=%d df=%d ds=%d dn=%d pg=%d tf=%d)\n",
			    (unsigned long long)seed,
			    xtc_atomic_load_i32(&g_res.counter_value,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.counter_msgs,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.sink_handled,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.drop_full,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.drop_stale,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.done_seen,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.peer_got,
			        xtc_mo_seq_cst),
			    xtc_atomic_load_i32(&g_res.timer_fired,
			        xtc_mo_seq_cst));
			fails++;
			continue;
		}

		/* Replay: same seed reproduces the same fingerprint. */
		fp2 = run_one(seed, &pass2, &rc2);
		if (fp2 != fp || pass2 != pass || rc2 != rc) {
			printf("  seed 0x%016llx: REPLAY MISMATCH "
			    "fp %016llx != %016llx  FAIL\n",
			    (unsigned long long)seed,
			    (unsigned long long)fp,
			    (unsigned long long)fp2);
			fails++;
		}
	}

	if (fails == 0) {
		printf("OK: tnt DST -- %d seeds, all invariants hold and "
		    "replay is bit-identical\n", n);
		return 0;
	}
	printf("FAIL: %d/%d tnt DST seeds failed\n", fails, n);
	return 1;
}
