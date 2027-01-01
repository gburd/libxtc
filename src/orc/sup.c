/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/sup.c
 *	The L4 supervisor.  Runs as an xtc_proc that monitors each
 *	child and applies the configured restart strategy on DOWN
 *	messages.  Restart intensity uses a sliding-window count: if
 *	more than `max_restarts` happen within `period_ns`, the
 *	supervisor itself exits up the tree.
 */

#include "xtc_int.h"
#include "xtc_orc.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_sync.h"
#include "xtc_reg.h"       /* child names (spec.reg_name) */
#include "proc_int.h"      /* __xtc_proc_loop_contains: owner-qualified presence */
#include "xtc_probes.h"
#include "xtc_dst_inject.h"
#include "xtc_svr.h"  /* xtc_svr_child_main: a child that acks its start */
#include "xtc_app.h"  /* XTC_APP_SHUTDOWN_MSG: a nested supervisor's drain */
#include "loop_int.h" /* __xtc_loop_may_wait: wait_children */
#if XTC_DST_BUG(XTC_DST_BUG_SUP_LOCKPARK)
#include "preempt_int.h"
#include <pthread.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct child {
	xtc_child_spec_t spec;
	xtc_pid_t        pid;
	uint64_t         monitor_ref;
	int              alive;
	int              dynamic;   /* added by xtc_sup_add_child */
	int index;                  /* static: position in the start array */
	/* The incarnation the supervisor killed (group restart, stop) whose
	 * DOWN has not been reported to on_child_down yet.  Its DOWN arrives
	 * after `alive` is cleared and, for a group restart, may arrive after
	 * the child is respawned, so it is matched by this pid. */
	xtc_pid_t        killed_pid;
	int              killed_pending;
	/* Restart backoff (spec.restart_delay_ns > 0).  A child whose
	 * restart waits is dead, `pending`, and respawned by __run_due once
	 * the clock reaches `due`.  `backoff` is the delay the next restart
	 * waits (0 = not started: the spec's first delay); `spawned_at`
	 * dates this incarnation, for the reset. */
	int64_t spawned_at;
	int64_t backoff;
	int64_t due;
	int pending;
	int restart_owed; /* its next spawn is a counted restart */
	int owed_reason;  /* the exit reason of the death it is owed for */
};

/*
 * The child table (children, n_children, recent_restarts) is read and
 * written ONLY by the supervisor proc's own fiber: ADD_CHILD and DOWN
 * both arrive in its mailbox.  So it needs no lock.  Until 2.1.2 a
 * pthread mutex guarded it for xtc_sup_n_alive, and the supervisor held
 * it across the yielding wait of a group restart (__wait_children_gone,
 * up to 5 s): a same-loop xtc_sup_n_alive then blocked the loop thread
 * in pthread_mutex_lock, and the supervisor that would release it never
 * ran again.  The counters other threads read are atomics.
 */
struct xtc_supervisor {
	xtc_loop_t            *loop;
	xtc_sup_opts_t         opts;

	struct child          *children;
	int                    n_children;

	/* Restart-intensity tracking: a small ring of recent restart
	 * timestamps.  When the count of timestamps within period_ns
	 * exceeds max_restarts, we exit. */
	int64_t               *recent_restarts;
	int                    rr_cap;
	int                    rr_n;

	int n_restarts_total;
	/* Per static child (index into the xtc_sup_start array), read from
	 * any thread.  A separate array from `children`, which the
	 * supervisor fiber reallocs (dynamic children) under readers. */
	int *child_restarts;
	int n_static;
	int n_alive; /* children alive (atomic) */
	int alive;
	int stop_requested;
	int abandon_wait; /* __xtc_sup_abandon_wait */
	/* Stored by xtc_sup_start and again (same value)
	 * by the supervisor proc itself, read from any thread. */
	xtc_atomic_pid_t       sup_pid;
	xtc_notify_t          *stopped;
	xtc_pid_t             *restart_old;    /* a group restart's snapshot */
	int                    in_hook;        /* on_child_down is running */
	/* __xtc_sup_start_ex: called on the supervisor's fiber as it exits,
	 * before `stopped` is signalled (the owner is still alive). */
	void (*exit_fn)(void *);
	void *exit_arg;
	/* wait_children (2.2): the start's outcome, signalled once the
	 * children are up (start_rc XTC_OK) or one failed (its code).  NULL
	 * when nobody waits. */
	xtc_notify_t *started;
	int start_rc;
	int start_told; /* started has been signalled */
	/* Two parties release the handle: the supervisor's exit, and its
	 * owner (xtc_sup_join, or a waiting start that failed or whose
	 * caller was killed).  Each adds one as its last access; the second
	 * frees. */
	int release;
	int nested;   /* xtc_sup_child_main: a supervisor that is a child */
	int draining; /* a drain (nested, or a give-up's): restart nothing */
	int64_t give_up_at; /* a give-up's drain ends then; 0 = none */
	int gave_up;        /* the restart budget ran out */
	/* __xtc_sup_keep_draining: give_up_at no longer ends the drain.
	 * Atomic: stored by the thread of an xtc_app_shutdown. */
	int keep_draining;
	int n_pending; /* children whose restart waits (backoff) */
#if XTC_DST_BUG(XTC_DST_BUG_SUP_LOCKPARK)
	pthread_mutex_t        plant_lock;     /* 2.1.1's sup->lock shape */
#endif
};

int __xtc_sup_start_ex(xtc_loop_t *, const xtc_sup_opts_t *,
    const xtc_child_spec_t *, int, void (*)(void *), void *,
    xtc_supervisor_t **);
static int __sup_build(xtc_loop_t *, const xtc_sup_opts_t *,
    const xtc_child_spec_t *, int, struct xtc_supervisor **);
/* svr.c: the synchronous-start wait (wait_children). */
int __xtc_orc_start_wait(xtc_notify_t *, void (*)(void *), void *);

static xtc_pid_t
__sup_pid_load(struct xtc_supervisor *sup)
{
	return xtc_atomic_pid_load(&sup->sup_pid);
}

/* The DOWN signal envelope shape we emit in xtc_proc_exit cleanup. */
XTC_PACK_PUSH
struct down_signal {
	uint8_t  kind;
	uint64_t ref;
	xtc_pid_t pid;
	int      reason;
} XTC_PACKED;

/* Control message (XTC_MK_SUP_ADD): add a dynamic child
 * (SIMPLE_ONE_FOR_ONE).  Sent to the supervisor proc so the spawn +
 * monitor are owned by it.  Same address space, so the spec (incl. fn/arg
 * pointers) is copied by value; the caller must keep spec.name alive for
 * the child's life.  NB: the supervisor calls spec.fn, so it must take
 * this only by the message's kind, never by its bytes. */
struct add_child_msg {
	xtc_pid_t        reply;
	xtc_loop_t      *reply_loop; /* reply's owner: pids are loop-relative */
	uint32_t         tag;
	xtc_child_spec_t spec;
};
/* The reply (XTC_MK_SUP_REPLY). */
struct add_child_reply {
	uint32_t  tag;
	int       ok;
	xtc_pid_t pid;
};
XTC_PACK_POP

static int
__should_restart(struct xtc_supervisor *sup, const struct child *c, int reason)
{
	(void)sup; (void)c;
	switch (c->spec.policy) {
	case XTC_RESTART_PERMANENT:  return 1;
	case XTC_RESTART_TEMPORARY:  return 0;
	case XTC_RESTART_TRANSIENT:
		/*
		 * TRANSIENT restarts only on ABNORMAL termination (OTP
		 * semantics).  "Nonzero reason" is the test for that, with one
		 * exception: XTC_DOWN_NOPROC (-100000) means the monitor was
		 * registered on a target that had already been reaped, so the
		 * real reason is UNKNOWN -- it is explicitly documented as
		 * benign, not as abnormal.  Treating it as abnormal restarts
		 * children that exited cleanly and can fight an orderly
		 * shutdown, with restart-intensity escalation then taking down
		 * a healthy tree.
		 *
		 * __spawn_child no longer produces this (it spawns and monitors
		 * atomically), but xtc_monitor on an already-dead target is a
		 * public route to NOPROC, so the policy is made explicit here
		 * rather than left to depend on the spawn path being correct.
		 * Defence in depth: the atomicity fix removes the cause, this
		 * removes the misclassification.
		 */
		return reason != 0 && reason != XTC_DOWN_NOPROC;
	}
	return 0;
}

static int
__intensity_exceeded(struct xtc_supervisor *sup, int64_t now)
{
	int i, in_window = 0;
	int64_t cutoff = now - sup->opts.period_ns;
	for (i = 0; i < sup->rr_n; i++)
		if (sup->recent_restarts[i] > cutoff) in_window++;
	return in_window > sup->opts.max_restarts;
}

/*
 * Put a restart decision in the intensity window, before the check, so
 * the check sees "more than max_restarts" when that death arrives.  OTP's
 * add_restart checks first and adds only an allowed restart; the two give
 * up on the same death, and a supervisor that gave up exits, so the
 * refused entry is never read again.
 */
static void
__record_restart(struct xtc_supervisor *sup, int64_t now)
{
	if (sup->rr_n < sup->rr_cap) {
		sup->recent_restarts[sup->rr_n++] = now;
	} else {
		/* Slide window: shift left, drop oldest. */
		memmove(&sup->recent_restarts[0],
		    &sup->recent_restarts[1],
		    (size_t)(sup->rr_cap - 1) * sizeof *sup->recent_restarts);
		sup->recent_restarts[sup->rr_cap - 1] = now;
	}
}

/* Count a restart the supervisor performs (n = 1; not one it refuses
 * because the budget is spent), or take the count back (-1). */
static void
__count_restart(struct xtc_supervisor *sup, const struct child *c, int n)
{
	(void)xtc_atomic_fetch_add_i32(&sup->n_restarts_total, n,
	    xtc_mo_relaxed);
	if (!c->dynamic)
		(void)xtc_atomic_fetch_add_i32(&sup->child_restarts[c->index],
		    n, xtc_mo_relaxed);
}

/* Fire the sup-restart probe, once per counted restart, so that a trace
 * counts what xtc_sup_n_restarts counts.  `dead` is the incarnation that
 * died. */
static void
__probe_restart(const struct xtc_supervisor *sup, xtc_pid_t dead, int reason)
{
	(void)sup; /* all unused with probes off */
	(void)dead;
	(void)reason;
	XTC_PROBE_SUP_RESTART((uintptr_t)sup, XTC_PROBE_PID_ID(dead),
	    XTC_PROBE_PID_GEN(dead), reason);
}

/* The loop a child is spawned on -- its OWNER loop (p->loop, unchanged by
 * migration), a pure function of the spec, so every incarnation of a
 * child index has the same owner.  Multi-loop app: the requested
 * executor loop (clamped); the supervisor itself runs on loop 0 and
 * monitors it cross-loop, restarting it on the same loop on a DOWN. */
static xtc_loop_t *
__child_loop(struct xtc_supervisor *sup, const struct child *c)
{
	if (sup->opts.exec != NULL) {
		int n = xtc_exec_n_loops(sup->opts.exec);
		int idx = c->spec.loop;
		if (idx < 0 || idx >= n) idx = 0;
		return xtc_exec_loop(sup->opts.exec, idx);
	}
	return sup->loop;
}

/* Set a child's alive flag, keeping n_alive in step.  Supervisor fiber. */
static void
__child_alive(struct xtc_supervisor *sup, struct child *c, int v)
{
	if (c->alive == v)
		return;
	c->alive = v;
	(void)xtc_atomic_fetch_add_i32(&sup->n_alive, v ? 1 : -1,
	    xtc_mo_relaxed);
}

/* reg.c, internal: replace-or-insert a unique name. */
int __xtc_reg_set(xtc_reg_t *r, const char *name, xtc_pid_t pid);

/*
 * The child's name (spec.reg_name) is dropped from the registry, if it
 * still names this incarnation (unregister_pid matches the pid, so a name
 * already given to the next incarnation stays).  Supervisor fiber, on
 * every death of the child: its own DOWN, a group restart's kill, a stop.
 * Planted bug 47 (SUP_NAME_STALE) skips it.
 */
static void
__child_unname(struct xtc_supervisor *sup, const struct child *c, xtc_pid_t pid)
{
#if !XTC_DST_BUG(XTC_DST_BUG_SUP_NAME_STALE)
	if (sup->opts.registry != NULL && c->spec.reg_name != NULL)
		(void)xtc_reg_del(sup->opts.registry, c->spec.reg_name, pid);
#else
	(void)sup;
	(void)c;
	(void)pid;
#endif
}

/* app.c: the app's wrapper around a static child's fn, and the spec
 * fn it wraps (NULL when fn is not the wrapper). */
xtc_proc_fn __xtc_app_kid_fn(xtc_proc_fn fn, void *arg);

/*
 * Whether a child acknowledges its start (it is a server or supervisor
 * child, xtc_svr_child_main / xtc_sup_child_main, possibly under the
 * app's wrapper), so a wait_children start waits for that.  Any other
 * body is up once spawned.
 */
static int
__child_acks(const struct child *c)
{
	xtc_proc_fn fn = __xtc_app_kid_fn(c->spec.fn, c->spec.arg);
	return fn == xtc_svr_child_main || fn == xtc_sup_child_main;
}

static int
__spawn_child_ex(struct xtc_supervisor *sup, struct child *c, int ack)
{
	xtc_proc_opts_t pop;
	xtc_loop_t *target = __child_loop(sup, c);
	int rc;
	memset(&pop, 0, sizeof pop);
	pop.size = sizeof pop;
	pop.name = c->spec.name;
	pop.mailbox_cap = c->spec.mailbox_cap;
	pop.mailbox_watermark_pct = c->spec.mailbox_watermark_pct;
	pop.mailbox_watermark_fn = c->spec.mailbox_watermark_fn;
	pop.mailbox_watermark_user = c->spec.mailbox_watermark_user;
	pop.migratable = c->spec.migratable;
	pop.sched_class = c->spec.sched_class;
	pop.stack_size = c->spec.stack_size;
	/*
	 * ATOMIC spawn+monitor, not spawn-then-monitor.
	 *
	 * xtc_proc_spawn followed by xtc_monitor leaves a window in which the
	 * child exists and is runnable but unmonitored.  A child that exits or
	 * faults inside that window is reaped before the monitor lands, so
	 * xtc_monitor delivers XTC_DOWN_NOPROC instead of the real reason --
	 * and the real reason is gone, not merely late.  Two consequences, both
	 * measured on this file before the fix:
	 *
	 *   - a child that FAULTS is reported as NOPROC (documented "benign")
	 *     rather than a signal, so a supervisor cannot tell a segfault from
	 *     a monitor that raced an already-dead target.  For a consumer whose
	 *     policy is "a crashed child means shared state may be corrupt, so
	 *     fail-stop", losing that distinction loses the fail-stop trigger.
	 *   - XTC_DOWN_NOPROC is -100000, which is nonzero, so the TRANSIENT
	 *     policy below ("restart on any nonzero reason") RESTARTS a child
	 *     that in fact exited cleanly.  That violates OTP transient
	 *     semantics and can fight an orderly shutdown.
	 *
	 * The window is not merely theoretical and not merely a cross-loop
	 * thread race: widening it by 5 ms turned a clean fast-exiting child
	 * from reason=0 into reason=-100000 in 40 of 40 runs on a SINGLE loop.
	 * Cross-loop placement (see the comment above) widens it further,
	 * because the child can be made runnable on another OS thread.
	 *
	 * xtc_proc_spawn_monitor establishes the monitor BEFORE the child is
	 * made runnable, so there is no such window.  It requires the caller to
	 * be a process; every path here runs inside __sup_entry (the supervisor
	 * proc), including the restart paths and __handle_add_child, so that
	 * holds at all call sites.
	 */
	rc = ack ? __xtc_proc_spawn_monitor_ack(target, c->spec.fn, c->spec.arg,
	               &pop, &c->pid, &c->monitor_ref) :
	           xtc_proc_spawn_monitor(target, c->spec.fn, c->spec.arg, &pop,
	               &c->pid, &c->monitor_ref);
	if (rc != XTC_OK) return rc;
	(void)__os_clock_mono(&c->spawned_at);
	__child_alive(sup, c, 1);
	/* Name the new incarnation (replacing any earlier one's entry, so
	 * the name never names two).  The child may already be running on
	 * another loop; until this returns, a client's xtc_reg_get
	 * misses it and xtc_reg_whereis_wait waits for it.  A failed
	 * registration (out of memory) is not left as a silently unnamed
	 * child: it is killed with XTC_E_NOMEM, a death the supervisor's
	 * policy and hook see. */
	if (sup->opts.registry != NULL && c->spec.reg_name != NULL &&
	    __xtc_reg_set(sup->opts.registry, c->spec.reg_name, c->pid) !=
	        XTC_OK)
		(void)__xtc_exit_pid_on(target, c->pid, XTC_E_NOMEM);
	return XTC_OK;
}

static int
__spawn_child(struct xtc_supervisor *sup, struct child *c)
{
	return __spawn_child_ex(sup, c, 0);
}

/* Spawn a child the supervisor restarts, counting the restart for the
 * child that died (restart_owed), not for the siblings a group restart
 * brings back with it.  It is counted before the spawn, so that the new
 * incarnation finds itself in the count even when it starts at once on
 * another loop.  After a failure it is not counted, and still owed. */
static int
__respawn(struct xtc_supervisor *sup, struct child *c)
{
	xtc_pid_t dead = c->pid;
	int rc;

	if (!c->restart_owed)
		return __spawn_child(sup, c);
	__count_restart(sup, c, 1);
	if ((rc = __spawn_child(sup, c)) != XTC_OK) {
		__count_restart(sup, c, -1);
		return rc;
	}
	c->restart_owed = 0;
	__probe_restart(sup, dead, c->owed_reason);
	return XTC_OK;
}

/*
 * The delay before restarting `c`, which died at `now`: 0 without a
 * backoff.  The first restart waits spec.restart_delay_ns, and each one
 * after it twice the last, up to spec.restart_delay_max_ns (a cap at or
 * below the first delay keeps it constant).  An incarnation that stayed
 * up spec.restart_reset_ns (0: the supervisor's period_ns) starts over
 * at the first delay.  Planted bugs 94 (SUP_BACKOFF_NODELAY) and 95
 * (SUP_BACKOFF_NORESET) skip the delay and the reset.
 */
static int64_t
__restart_delay(const struct xtc_supervisor *sup, struct child *c, int64_t now)
{
	const xtc_child_spec_t *s = &c->spec;
	int64_t reset, d, cap;

	if (s->restart_delay_ns <= 0 ||
	    XTC_DST_BUG(XTC_DST_BUG_SUP_BACKOFF_NODELAY))
		return 0;
	reset =
	    s->restart_reset_ns > 0 ? s->restart_reset_ns : sup->opts.period_ns;
	if (c->backoff == 0 ||
	    (now - c->spawned_at >= reset &&
	        !XTC_DST_BUG(XTC_DST_BUG_SUP_BACKOFF_NORESET)))
		c->backoff = s->restart_delay_ns;
	d = c->backoff;
	cap = s->restart_delay_max_ns;
	if (cap > c->backoff)
		c->backoff = c->backoff > cap / 2 ? cap : c->backoff * 2;
	return d;
}

/* Restart `c` now (due == 0) or once the clock reaches `due`.  A child
 * already waiting keeps the later of the two times, so a second
 * failure never brings a restart forward.  Returns the spawn's result,
 * XTC_OK when deferred. */
static int
__restart_at(struct xtc_supervisor *sup, struct child *c, int64_t due)
{
	if (due == 0 && !c->pending)
		return __respawn(sup, c);
	if (!c->pending || due > c->due)
		c->due = due;
	if (!c->pending)
		sup->n_pending++;
	c->pending = 1;
	return XTC_OK;
}

/* Whether a death restarts more than the child that died. */
static int
__group_strategy(const struct xtc_supervisor *sup)
{
	return sup->opts.strategy == XTC_SUP_ONE_FOR_ALL ||
	    sup->opts.strategy == XTC_SUP_REST_FOR_ONE;
}

/* How long a child without a restart delay waits after a failed respawn.
 * A spawn fails for want of memory, so trying again at once would spend
 * the whole restart budget before any could be freed. */
#define XTC_SUP_RESPAWN_RETRY_NS (100LL * 1000 * 1000)

static int __give_up(struct xtc_supervisor *sup, int64_t now);

/*
 * The respawn of `c` failed (one_for_one and simple_one_for_one; a group
 * restart stops the supervisor instead).  That is another death of the
 * child: it takes its place in the intensity window, and the restart is
 * tried again after the child's next delay, or the supervisor gives up.
 * Returns what __give_up does, 0 when a retry waits.  Planted bug 308
 * (SUP_RESPAWN_LOST) forgets the child.
 */
static int
__respawn_failed(struct xtc_supervisor *sup, struct child *c)
{
	int64_t now = 0, delay;

	if (XTC_DST_BUG(XTC_DST_BUG_SUP_RESPAWN_LOST))
		return 0;
	(void)__os_clock_mono(&now);
	__record_restart(sup, now);
	if (__intensity_exceeded(sup, now))
		return __give_up(sup, now);
	/* This incarnation ran for no time at all.  Dated by the one before
	 * it, a long healthy run would reset the backoff on every try. */
	c->spawned_at = now;
	delay = __restart_delay(sup, c, now);
	return __restart_at(sup, c,
	    now + (delay > 0 ? delay : XTC_SUP_RESPAWN_RETRY_NS));
}

/*
 * Respawn, in table order, every waiting child whose time has come.  A
 * group restart's children share one time, so they start together and
 * in order; a rest_for_one group's later children never wait less than
 * its earlier ones.  A failed spawn of a group member stops the
 * supervisor, as an immediate group restart does; any other child's is
 * tried again (__respawn_failed).  Returns 1 when the supervisor must
 * stop.  Supervisor fiber.
 */
static int
__run_due(struct xtc_supervisor *sup)
{
	int64_t now = 0;
	int i;

	/* Without a waiting restart, no clock read and no table scan: a
	 * large dynamic pool pays nothing per message for the backoff. */
	if (sup->n_pending == 0)
		return 0;
	(void)__os_clock_mono(&now);
	for (i = 0; i < sup->n_children; i++) {
		struct child *c = &sup->children[i];
		if (!c->pending || c->due > now)
			continue;
		c->pending = 0;
		sup->n_pending--;
		if (__respawn(sup, c) == XTC_OK)
			continue;
		if (__group_strategy(sup)) {
			xtc_atomic_store_i32(&sup->stop_requested, 1,
			    xtc_mo_release);
			return 1;
		}
		if (__respawn_failed(sup, c))
			return 1;
	}
	return 0;
}

/* The time a group restart of [lo, hi) waits for: `due`, or later if
 * a member is already waiting (a group comes back together). */
static int64_t
__group_due(const struct xtc_supervisor *sup, int lo, int hi, int64_t due)
{
	int i;
	for (i = lo; i < hi; i++)
		if (sup->children[i].pending && sup->children[i].due > due)
			due = sup->children[i].due;
	return due;
}

/*
 * Whether a give-up's drain still ends at its bound (give_up_at).  Not
 * once an xtc_app_shutdown has taken the drain over
 * (__xtc_sup_keep_draining): its own drain phase bounds the wait from
 * then on, and the xtc_sup_stop after it ends the drain.  NB: that
 * holds only because xtc_app_shutdown masks its calling proc; a caller
 * killed half way would leave this drain with no bound at all.  Planted
 * bug 296 (SUP_GIVEUP_KEEPBOUND) keeps the bound.
 */
static int
__give_up_bounded(struct xtc_supervisor *sup)
{
	if (sup->give_up_at == 0)
		return 0;
	return XTC_DST_BUG(XTC_DST_BUG_SUP_GIVEUP_KEEPBOUND) ||
	    !xtc_atomic_load_i32(&sup->keep_draining, xtc_mo_acquire);
}

/* How long the main loop may wait for mail: its 100 ms tick, or less
 * when a waiting restart falls due, or a give-up's drain ends, sooner. */
static int64_t
__next_wait(struct xtc_supervisor *sup)
{
	int64_t now = 0, t = 100LL * 1000 * 1000;
	int i;

	if (sup->n_pending == 0 && !__give_up_bounded(sup))
		return t;
	(void)__os_clock_mono(&now);
	if (__give_up_bounded(sup) && sup->give_up_at - now < t)
		t = sup->give_up_at > now ? sup->give_up_at - now : 0;
	for (i = 0; i < sup->n_children; i++)
		if (sup->children[i].pending && sup->children[i].due - now < t)
			t = sup->children[i].due > now ?
			    sup->children[i].due - now :
			    0;
	return t;
}

/* Answer an xtc_sup_add_child caller.  A caller gone since has nobody to
 * tell, so the result is not checked. */
static void
__add_child_reply(const struct add_child_msg *a,
    const struct add_child_reply *rep)
{
#if XTC_DST_BUG(XTC_DST_BUG_REPLYCAP)
	/* XTC_USER_SEND_OK: planted bug 229, the reply capped again. */
	(void)__xtc_send_user(a->reply_loop, a->reply, rep, sizeof *rep,
	    NULL, XTC_MK_SUP_REPLY);
#else
	/* XTC_CONTROL_BOUND: one per add_child request; the caller waits
	 * for one at a time and drops a stale tag's reply as it waits. */
	(void)__xtc_send_control(a->reply_loop, a->reply, rep, sizeof *rep,
	    NULL, XTC_MK_SUP_REPLY);
#endif
}

/* Handle an ADD_CHILD control message inside the supervisor proc, so
 * the spawn + monitor are owned by it (the recv loop reaps the DOWN).
 * Grows the children array, spawns, and replies with the new pid. */
static void
__handle_add_child(struct xtc_supervisor *sup, const struct add_child_msg *a)
{
	struct add_child_reply rep;
	void *nc = NULL;
	int idx, rc;

	memset(&rep, 0, sizeof rep);
	rep.tag = a->tag;
	/* A supervisor that gave up and is draining its children takes no
	 * new one: nothing would ask it to finish, and the drain would
	 * wait for it. */
	if (sup->gave_up) {
		rep.ok = 3; /* -> XTC_E_STATE */
		__add_child_reply(a, &rep);
		return;
	}
	/* Bounded dynamic pool: enforce max_children (0 = unbounded).  Count
	 * only live children so a slot freed by a DOWN can be reused. */
	if (sup->opts.max_children > 0) {
		int live = 0, i;
		for (i = 0; i < sup->n_children; i++)
			if (sup->children[i].alive || sup->children[i].pending)
				live++; /* a waiting restart holds its slot */
		if (live >= sup->opts.max_children) {
			rep.ok = 2;   /* at cap -> XTC_E_RESOURCE */
			__add_child_reply(a, &rep);
			return;
		}
	}
	if (__os_realloc(sup->children,
	    (size_t)(sup->n_children + 1) * sizeof(struct child), &nc)
	    != XTC_OK) {
		rep.ok = 0;
		__add_child_reply(a, &rep);
		return;
	}
	sup->children = nc;
	idx = sup->n_children;
	memset(&sup->children[idx], 0, sizeof(struct child));
	sup->children[idx].spec = a->spec;
	sup->children[idx].dynamic = 1;
	rc = __spawn_child(sup, &sup->children[idx]);
	if (rc != XTC_OK) {
		rep.ok = 0;
		__add_child_reply(a, &rep);
		return;
	}
	sup->n_children++;
	rep.ok = 1;
	rep.pid = sup->children[idx].pid;
	__add_child_reply(a, &rep);
}

/*
 * How long a group restart waits for a killed sibling's cleanup to finish
 * before giving up on the restart.  Not an opts field on purpose:
 * xtc_sup_opts_t is caller-allocated, and appending to it is exactly the
 * 1.x struct-growth ABI break documented in PLAN.md 18.1.
 */
#define XTC_SUP_CLEANUP_WAIT_NS  (5LL * 1000 * 1000 * 1000)

/*
 * Has this pid's CLEANUP completed?  True only once it has left the proc
 * table, which happens after every at-exit callback has returned.  !alive
 * and XTC_KILL_DELIVERED are both documented (xtc_proc.h) as NOT meaning
 * cleanup finished -- the proc clears `alive` BEFORE running its exit
 * hooks -- so neither may gate a respawn.  Same test
 * xtc_arena_group_discard uses for the same reason.  Looked up in the
 * child's OWNER loop only: through 2.1 PIDs were executor-relative, and a
 * global (xtc_proc_info) scan matched an unrelated standalone loop's equal
 * pid, so a group restart waited out XTC_SUP_CLEANUP_WAIT_NS and stopped.
 */
static int
__child_gone(xtc_loop_t *owner, xtc_pid_t pid)
{
	return !__xtc_proc_loop_contains(owner, pid);
}

/*
 * Wait, yielding, until every child in [lo, hi) that we just asked to
 * exit has actually left the proc table.  Returns 1 if all are gone, 0 if
 * the deadline passed with at least one still cleaning up.
 *
 * This is what makes a group restart safe for children that share a C
 * resource.  The previous code killed siblings fire-and-forget, marked
 * them dead, and respawned immediately, so a replacement could run while
 * its predecessor was still inside an exit hook holding the resource --
 * measured as a hold count of 4 where the steady state is 2.
 *
 * Called from the supervisor's own fiber, holding no lock.  It must
 * yield rather than block: the dying siblings need scheduler time,
 * possibly on this very loop, to run their exit hooks.
 */
static int
__wait_children_gone(struct xtc_supervisor *sup, int lo, int hi,
                     const xtc_pid_t *old)
{
	int64_t start = 0, now = 0;
	int i, pending;

	(void)__os_clock_mono(&start);
	for (;;) {
		/* The owner (xtc_app_shutdown) has already accounted for the
		 * stragglers as survivors: stop waiting on them. */
		if (xtc_atomic_load_i32(&sup->abandon_wait, xtc_mo_acquire))
			return 0;
		pending = 0;
		for (i = lo; i < hi; i++)
			if (!xtc_pid_is_none(old[i]) &&
			    !__child_gone(__child_loop(sup, &sup->children[i]),
			    old[i]))
				pending++;
		if (pending == 0)
			return 1;
		(void)__os_clock_mono(&now);
		if (now - start >= XTC_SUP_CLEANUP_WAIT_NS)
			return 0;
#if XTC_DST_BUG(XTC_DST_BUG_SUP_LOCKPARK)
		(void)__xtc_mtx_lock(&sup->plant_lock);
		(void)xtc_proc_sleep(1LL * 1000 * 1000);
		(void)__xtc_mtx_unlock(&sup->plant_lock);
#else
		(void)xtc_proc_sleep(1LL * 1000 * 1000);   /* 1 ms */
#endif
	}
}

/*
 * __wait_children_gone for a group restart or a stop, which owns `old`
 * (freed here; calloc'd, so the slots outside [lo, hi) are
 * XTC_PID_NONE).  The wait sleeps, and a kill of the supervisor unwinds
 * out of it: `old` is published in sup->restart_old meanwhile, so the
 * exit hook waits for those children too and frees it.
 */
static int
__wait_children_gone_owned(struct xtc_supervisor *sup, int lo, int hi,
    xtc_pid_t *old)
{
	int gone;
	sup->restart_old = old;
	gone = __wait_children_gone(sup, lo, hi, old);
	sup->restart_old = NULL;
	__os_free(old);
	return gone;
}

/* Kill a still-alive sibling; we only mark it as not-alive once we
 * see its DOWN come back through the mailbox. */
static void
__kill_sibling(struct xtc_supervisor *sup, struct child *c)
{
	if (!c->alive) return;
	/* Owner-qualified: pids are loop-relative (reason 1 = shutdown). */
	(void)__xtc_exit_pid_on(__child_loop(sup, c), c->pid, 1);
}

static void __mark_killed(struct xtc_supervisor *sup, int lo, int hi);
static void __drain_killed_downs(struct xtc_supervisor *sup);
static int __sup_drain(struct xtc_supervisor *sup);

/* For one_for_all: after a child crash, kill every sibling that's
 * still alive, drain pending DOWN signals, then respawn all in
 * original order, now or (a backoff) together at `due`. */
static void
__do_one_for_all(struct xtc_supervisor *sup, int dead_idx, int64_t due)
{
	int i;
	xtc_pid_t *old = NULL;
	(void)dead_idx;

	/* Snapshot every child's pid (the crashed one included: its slot may
	 * still be draining its own exit hooks) BEFORE killing, so the wait
	 * below names exactly the generation being replaced. */
	if (sup->n_children > 0 &&
	    __os_calloc((size_t)sup->n_children, sizeof *old,
	    (void **)&old) != XTC_OK) {
		xtc_atomic_store_i32(&sup->stop_requested, 1, xtc_mo_release);
		return;
	}
	for (i = 0; i < sup->n_children; i++)
		old[i] = sup->children[i].pid;
	__mark_killed(sup, 0, sup->n_children);
	for (i = 0; i < sup->n_children; i++)
		if (sup->children[i].alive) __kill_sibling(sup, &sup->children[i]);
	for (i = 0; i < sup->n_children; i++)
		__child_alive(sup, &sup->children[i], 0);

	/* Do not respawn into an overlap: wait for every old child's cleanup
	 * to COMPLETE.  If one will not finish, give up on the restart rather
	 * than run a replacement beside it -- stopping the supervisor is the
	 * documented escalation, and its caller sees it exit. */
	if (!__wait_children_gone_owned(sup, 0, sup->n_children, old)) {
		xtc_atomic_store_i32(&sup->stop_requested, 1, xtc_mo_release);
		return;
	}
	/* The killed siblings' DOWNs, before any of them is respawned.
	 * Planted bug 35 (SUP_HOOK_SIBLING) skips this and the late match
	 * in the receive loop: the 2.1 shape, where a killed sibling's DOWN
	 * matched no live child and was dropped. */
#if !XTC_DST_BUG(XTC_DST_BUG_SUP_HOOK_SIBLING)
	__drain_killed_downs(sup);
#endif

	due = __group_due(sup, 0, sup->n_children, due);
	for (i = 0; i < sup->n_children; i++) {
		if (__restart_at(sup, &sup->children[i], due) != XTC_OK) {
			/* Spawn failure aborts the supervisor. */
			xtc_atomic_store_i32(&sup->stop_requested, 1,
			    xtc_mo_release);
			return;
		}
	}
}

/* For rest_for_one: kill children dead_idx+1..end (in reverse),
 * then respawn dead_idx..end in forward order, now or at `due`. */
static void
__do_rest_for_one(struct xtc_supervisor *sup, int dead_idx, int64_t due)
{
	int i;
	xtc_pid_t *old = NULL;

	if (sup->n_children > 0 &&
	    __os_calloc((size_t)sup->n_children, sizeof *old,
	    (void **)&old) != XTC_OK) {
		xtc_atomic_store_i32(&sup->stop_requested, 1, xtc_mo_release);
		return;
	}
	for (i = dead_idx; i < sup->n_children; i++)
		old[i] = sup->children[i].pid;
	__mark_killed(sup, dead_idx + 1, sup->n_children);
	for (i = sup->n_children - 1; i > dead_idx; i--)
		if (sup->children[i].alive) __kill_sibling(sup, &sup->children[i]);
	for (i = dead_idx; i < sup->n_children; i++)
		__child_alive(sup, &sup->children[i], 0);

	/* As in one_for_all: no replacement until the old generation's
	 * cleanup has completed; escalate (stop) if it does not. */
	if (!__wait_children_gone_owned(sup, dead_idx, sup->n_children, old)) {
		xtc_atomic_store_i32(&sup->stop_requested, 1, xtc_mo_release);
		return;
	}
#if !XTC_DST_BUG(XTC_DST_BUG_SUP_HOOK_SIBLING)
	__drain_killed_downs(sup);
#endif

	due = __group_due(sup, dead_idx, sup->n_children, due);
	for (i = dead_idx; i < sup->n_children; i++) {
		if (__restart_at(sup, &sup->children[i], due) != XTC_OK) {
			xtc_atomic_store_i32(&sup->stop_requested, 1,
			    xtc_mo_release);
			return;
		}
	}
}

static int
__find_child_by_pid(struct xtc_supervisor *sup, xtc_pid_t p)
{
	int i;
	for (i = 0; i < sup->n_children; i++) {
		if (sup->children[i].alive &&
		    xtc_pid_eq(sup->children[i].pid, p))
			return i;
	}
	return -1;
}

/* The child whose supervisor-killed incarnation is `p`, or -1. */
static int
__find_killed_child(struct xtc_supervisor *sup, xtc_pid_t p)
{
	int i;
	for (i = 0; i < sup->n_children; i++)
		if (sup->children[i].killed_pending &&
		    xtc_pid_eq(sup->children[i].killed_pid, p))
			return i;
	return -1;
}

/*
 * Report one child DOWN to the embedder's on_child_down hook (2.2), once.
 * Supervisor fiber only.  The hook gets the supervisor's own spec copy;
 * it must not park (xtc_orc.h), and sup->in_hook makes a same-supervisor
 * xtc_sup_add_child fail fast instead of waiting on its own mailbox.
 */
static void
__report_down(struct xtc_supervisor *sup, int idx, const xtc_down_info_t *info)
{
	if (sup->opts.on_child_down == NULL)
		return;
	sup->in_hook = 1;
	sup->opts.on_child_down(sup, &sup->children[idx].spec, info,
	    sup->opts.on_child_down_user);
	sup->in_hook = 0;
}

/* Mark children [lo, hi) that are alive as about to be killed by the
 * supervisor, so their DOWNs are reported against the right spec. */
static void
__mark_killed(struct xtc_supervisor *sup, int lo, int hi)
{
	int i;
	for (i = lo; i < hi; i++)
		if (sup->children[i].alive) {
			sup->children[i].killed_pid = sup->children[i].pid;
			sup->children[i].killed_pending = 1;
			/* Unnamed before the kill: no client is sent to a child
			 * the supervisor is taking down. */
			__child_unname(sup, &sup->children[i],
			    sup->children[i].pid);
		}
}

/* A DOWN ('D') of a child the supervisor killed and has not reported. */
static int
__match_killed_down(const void *data, size_t size, void *u)
{
	struct xtc_supervisor *sup = u;
	xtc_down_info_t info = XTC_DOWN_INFO_INIT;
	if (size < 1 || *(const uint8_t *)data != 'D' ||
	    xtc_down_info(data, size, &info) != XTC_OK)
		return 0;
	return __find_killed_child(sup, info.pid) >= 0;
}

/*
 * Report the DOWNs of supervisor-killed children that are already in the
 * mailbox (the wait for their cleanup has just finished, and a child
 * sends its DOWN before it leaves the proc table), without blocking and
 * leaving every other message queued.  A DOWN not yet here is reported
 * later from the main loop by the same killed_pid match.
 */
static void
__drain_killed_downs(struct xtc_supervisor *sup)
{
	void *msg;
	size_t sz;
	xtc_down_info_t info;
	int idx;

	if (sup->opts.on_child_down == NULL)
		return;
	while (__xtc_recv_match_sys(__match_killed_down, sup, &msg, &sz, 0) ==
	    XTC_OK) {
		info = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
		(void)xtc_down_info(msg, sz, &info);
		__os_free(msg);
		if ((idx = __find_killed_child(sup, info.pid)) < 0)
			continue;
		sup->children[idx].killed_pending = 0;
		__report_down(sup, idx, &info);
	}
}

/*
 * Shut the supervisor down: kill every still-alive child, wait (bounded)
 * for their cleanup, then announce the stop.  An xtc_proc_at_exit hook,
 * so it runs on EVERY exit of the supervisor proc -- the recv loop
 * ending (xtc_sup_stop, intensity give-up), an xtc_exit_pid kill, a
 * contained fault -- the same fix svr.c got in 1.55.1.  Until 2.1.2 this
 * was inline after the recv loop, so a killed supervisor longjmp'd past
 * it: its children ran on unsupervised, xtc_sup_alive stayed 1, and
 * xtc_sup_join returned XTC_E_AGAIN forever, so the handle could never
 * be freed.
 *
 * Hooks run masked with any kill already consumed (proc.c,
 * __run_proc_at_exit), so the sleeping wait below is not unwound.
 */
static void
__sup_stop_children(struct xtc_supervisor *sup)
{
	xtc_pid_t *old = NULL, *rold = sup->restart_old;
	int k;

	/* Killed inside the wait of a group restart or of the body's stop
	 * (rold != NULL): the children it killed are marked dead but may
	 * still be cleaning up, so they are waited for too. */
	sup->restart_old = NULL;

	/*
	 * Kill, then WAIT (bounded) for the children's cleanup to finish
	 * before announcing the stop.  Before 1.50 the supervisor signalled
	 * `stopped` and, as the root of a multi-loop app, called
	 * xtc_exec_stop immediately after sending the kills -- freezing the
	 * executor while the children were still in their exit hooks, so a
	 * graceful shutdown left them half-cleaned (reported by the shutdown
	 * work, 19.27.10).  The same proc-table absence wait the group
	 * restarts use (__wait_children_gone, XTC_SUP_CLEANUP_WAIT_NS); a
	 * child that will not finish in time is abandoned, not waited on
	 * forever.
	 */
	if (sup->n_children > 0 &&
	    __os_calloc((size_t)sup->n_children, sizeof *old,
	    (void **)&old) != XTC_OK)
		old = NULL;             /* no memory: kill, do not wait */
	__mark_killed(sup, 0, sup->n_children);
	for (k = 0; k < sup->n_children; k++) {
		if (old != NULL)
			old[k] = sup->children[k].alive ? sup->children[k].pid :
			    rold != NULL                ? rold[k] :
			                                  XTC_PID_NONE;
		if (sup->children[k].alive) {
			(void)__xtc_exit_pid_on(__child_loop(sup,
			    &sup->children[k]), sup->children[k].pid, 1);
			__child_alive(sup, &sup->children[k], 0);
		}
	}
	if (rold != NULL)
		__os_free(rold);
	if (old != NULL)
		(void)__wait_children_gone_owned(sup, 0, sup->n_children, old);
	/* Children killed by this stop (and by an interrupted group
	 * restart): report their DOWNs before announcing the stop.  Only a
	 * live mailbox receives them, so this reports on the body's stop
	 * path; from the at-exit hook (the supervisor itself was killed) the
	 * mailbox is closed and the DOWNs are not delivered. */
	__drain_killed_downs(sup);
}

/* Signal a waiting xtc_sup_start with rc, once. */
static void
__sup_tell_start(struct xtc_supervisor *sup, int rc)
{
	if (sup->started == NULL || sup->start_told)
		return;
	sup->start_told = 1;
	sup->start_rc = rc;
	(void)xtc_notify_signal(sup->started);
}

/* Free a supervisor handle (its exit has completed, nobody uses it). */
static void
__sup_free(struct xtc_supervisor *sup)
{
	xtc_notify_destroy(sup->stopped);
	if (sup->started != NULL)
		xtc_notify_destroy(sup->started);
	__os_free(sup->child_restarts);
	__os_free(sup->children);
	__os_free(sup->recent_restarts);
	/* Set only in a supervisor frozen inside a cleanup wait. */
	__os_free(sup->restart_old);
	__os_free(sup);
}

/* One party (the exit, or the owner) is done with sup; the second frees. */
static void
__sup_release(struct xtc_supervisor *sup)
{
	if (xtc_atomic_fetch_add_i32(&sup->release, 1, xtc_mo_acq_rel) == 1)
		__sup_free(sup);
}

/* A supervisor nobody will join (a wait_children start that failed or
 * whose caller was killed): stop it; it goes when it has exited. */
static void
__sup_orphan(void *arg)
{
	struct xtc_supervisor *sup = arg;
	(void)xtc_sup_stop(sup);
	__sup_release(sup);
}

static void
__sup_exited(void *arg)
{
	struct xtc_supervisor *sup = arg;
	xtc_exec_t *exec;

	/* Normally the body has stopped the children already (with its
	 * mailbox open, so their DOWNs reached on_child_down); this kills
	 * whatever is still alive when the supervisor proc itself was
	 * killed or faulted. */
	__sup_stop_children(sup);

	/*
	 * `alive` drops only NOW, with the exit complete and `stopped` about
	 * to be signalled -- not before the child wait above.  Callers read
	 * !xtc_sup_alive as "the supervisor has exited, a join will succeed"
	 * (xtc_app_shutdown's force phase does); clearing it earlier let one
	 * stop the loop while this proc still slept in __wait_children_gone,
	 * so the join timed out and -- correctly, since f6637ef -- freed
	 * nothing: the supervisor leaked (LSan, 12_graceful_drain under ASan).
	 */
	if (sup->exit_fn != NULL)
		sup->exit_fn(sup->exit_arg);
	/* Killed while starting: a waiting xtc_sup_start fails. */
	__sup_tell_start(sup, XTC_E_NOTFOUND);
	xtc_atomic_store_i32(&sup->alive, 0, xtc_mo_release);
	/* Read before the release: the owner may free sup after it. */
	exec = sup->opts.exec;
	(void)xtc_notify_signal(sup->stopped);
	__sup_release(sup);
	/* Root of a multi-loop app: stopping the supervisor stops the whole
	 * application -- release the executor so xtc_exec_run (driving all
	 * loops) returns.  This fires on an intentional xtc_sup_stop, on a
	 * restart-intensity giveup, and on a kill of the supervisor. */
	if (exec != NULL)
		(void)xtc_exec_stop(exec);
}

/*
 * The restart budget is spent at `now`.  Returns 1 to stop at once, or
 * 0 to go on serving the mailbox while the children drain
 * (opts.give_up_drain_ns): each live child is asked as a nested
 * supervisor's drain asks it (__sup_drain), nothing is restarted from
 * here on, and the main loop stops when the last child has ended or the
 * bound has passed (__give_up_over).  Planted bug 294
 * (SUP_GIVEUP_NODRAIN) stops at once; 295 (SUP_GIVEUP_NOBOUND) sets no
 * bound.
 */
static int
__give_up(struct xtc_supervisor *sup, int64_t now)
{
	int64_t wait = sup->opts.give_up_drain_ns;

	/* A nested supervisor's give-up is a failure its parent restarts
	 * (the root's ends the app).  Planted bug 61 (SUP_NESTED_CLEAN)
	 * exits cleanly instead. */
	if (sup->nested && !XTC_DST_BUG(XTC_DST_BUG_SUP_NESTED_CLEAN))
		sup->start_rc = XTC_E_RESOURCE;
	sup->gave_up = 1;
	if (wait <= 0 || XTC_DST_BUG(XTC_DST_BUG_SUP_GIVEUP_NODRAIN))
		return 1;
	if (!XTC_DST_BUG(XTC_DST_BUG_SUP_GIVEUP_NOBOUND))
		sup->give_up_at =
		    wait > INT64_MAX - now ? INT64_MAX : now + wait;
	return __sup_drain(sup);
}

/* Whether a give-up's drain has used its bound, if it still has one
 * (__give_up_bounded): the children still there are then stopped like
 * any others. */
static int
__give_up_over(struct xtc_supervisor *sup)
{
	int64_t now = 0;

	if (!__give_up_bounded(sup))
		return 0;
	(void)__os_clock_mono(&now);
	return now >= sup->give_up_at;
}

/*
 * A child's DOWN, d, in the main loop: mark it dead, unname it, report
 * it, then restart it as its policy and the strategy say.  Returns 0 to
 * keep supervising, 1 to stop (a stop was requested, or the restart
 * budget is spent and no child is left to drain).  Supervisor fiber.
 */
static int
__child_down(struct xtc_supervisor *sup, const xtc_down_info_t *d)
{
	int64_t now, delay, due;
	int idx = __find_child_by_pid(sup, d->pid);

	if (idx < 0) {
		/* A child the supervisor killed, whose DOWN came after the
		 * drain: report it (once); there is nothing to decide, it was
		 * already restarted or is stopping. */
#if !XTC_DST_BUG(XTC_DST_BUG_SUP_HOOK_SIBLING)
		if ((idx = __find_killed_child(sup, d->pid)) >= 0) {
			sup->children[idx].killed_pending = 0;
			__report_down(sup, idx, d);
		}
#endif
		return 0;
	}
	__child_alive(sup, &sup->children[idx], 0);
	__child_unname(sup, &sup->children[idx], d->pid);
	/* Before the stop check and the restart decision, so a crash during
	 * a stop is reported too. */
	__report_down(sup, idx, d);

	if (xtc_atomic_load_i32(&sup->stop_requested, xtc_mo_acquire))
		return 1;
	/* A draining supervisor restarts nothing, and is done when the
	 * last child has ended. */
	if (sup->draining)
		return xtc_atomic_load_i32(&sup->n_alive, xtc_mo_relaxed) == 0;

	if (!__should_restart(sup, &sup->children[idx], d->reason)) {
		/* A dynamic child that is not coming back (TEMPORARY, or
		 * TRANSIENT after a normal exit) leaves the table, as in OTP.
		 * Before 1.55.1 its slot stayed forever: 20000 short-lived pool
		 * workers left n_children at 20000 and made every add and DOWN
		 * scan them.  Order-preserving removal, so rest_for_one
		 * ordering is unchanged. */
		if (sup->children[idx].dynamic) {
			memmove(&sup->children[idx], &sup->children[idx + 1],
			    (size_t)(sup->n_children - idx - 1) *
			        sizeof(struct child));
			sup->n_children--;
		}
		return 0;
	}

	(void)__os_clock_mono(&now);
	__record_restart(sup, now);
	if (__intensity_exceeded(sup, now))
		return __give_up(sup, now);
	/* The intensity window has the death.  The restart counts when it
	 * runs (__respawn), so one a stop cancels, or one that fails, does
	 * not; an immediate group restart counts now, so that the hooks of
	 * its siblings see it.  A group restart waits for a member already
	 * waiting even when the dead child has no delay of its own, so its
	 * time is known before the decision: the kill and the drain change
	 * no waiting child. */
	delay = __restart_delay(sup, &sup->children[idx], now);
	due = delay > 0 ? now + delay : 0;
	if (sup->opts.strategy == XTC_SUP_ONE_FOR_ALL)
		due = __group_due(sup, 0, sup->n_children, due);
	else if (sup->opts.strategy == XTC_SUP_REST_FOR_ONE)
		due = __group_due(sup, idx, sup->n_children, due);
	if (due == 0 && __group_strategy(sup)) {
		__count_restart(sup, &sup->children[idx], 1);
		__probe_restart(sup, d->pid, d->reason);
	} else {
		sup->children[idx].restart_owed = 1;
		sup->children[idx].owed_reason = d->reason;
	}

	switch (sup->opts.strategy) {
	case XTC_SUP_ONE_FOR_ONE:
	case XTC_SUP_SIMPLE_OFO:
		/* simple_one_for_one is dynamic-only: children spawned via
		 * xtc_sup_add_child are automatically one-for-one'd here. */
		if (__restart_at(sup, &sup->children[idx], due) != XTC_OK)
			return __respawn_failed(sup, &sup->children[idx]);
		break;
	case XTC_SUP_ONE_FOR_ALL:
		__do_one_for_all(sup, idx, due);
		break;
	case XTC_SUP_REST_FOR_ONE:
		__do_rest_for_one(sup, idx, due);
		break;
	}
	return 0;
}

/* The start acknowledgement ('K', the monitor ref) of `u` (struct
 * child *). */
static int
__match_ack(const void *data, size_t size, void *u)
{
	const struct child *c = u;
	uint64_t ref;
	if (size != 1 + sizeof ref || *(const uint8_t *)data != 'K')
		return 0;
	memcpy(&ref, (const uint8_t *)data + 1, sizeof ref);
	return ref == c->monitor_ref;
}

/* A start acknowledgement ('K', the monitor ref) or a DOWN of the child
 * being started, `u` (struct child *), both sent by the library
 * (XTC_MK_SYS), or the stop kick of xtc_sup_stop, an empty message. */
static int
__match_start(const void *data, size_t size, int kind, void *u)
{
	const struct child *c = u;
	xtc_down_info_t info = XTC_DOWN_INFO_INIT;

	if (size == 0)
		return 1;
	if (kind != XTC_MK_SYS)
		return 0;
	if (__match_ack(data, size, u))
		return 1;
	return size >= 1 && *(const uint8_t *)data == 'D' &&
	    xtc_down_info(data, size, &info) == XTC_OK &&
	    xtc_pid_eq(info.pid, c->pid);
}

/*
 * Start the static children.  Without wait_children all at once.  With
 * it, in order, each once the one before it is up: a child that
 * acknowledges its start (__child_acks) is waited for, and its DOWN
 * first fails the start with its exit code, or XTC_E_NOTFOUND when it
 * carries none.  An xtc_sup_stop ends the start (XTC_OK: the main loop
 * then stops).  Planted bug 60 (SUP_WAIT_SKIP) never waits.  Returns
 * XTC_OK or the failure; on a failure the caller stops what started.
 */
static int
__start_children(struct xtc_supervisor *sup)
{
	xtc_down_info_t d;
	void *msg;
	size_t sz;
	int i, ack, rc;

	for (i = 0; i < sup->n_children; i++) {
		struct child *c = &sup->children[i];
		ack = sup->opts.wait_children && __child_acks(c) &&
		    !XTC_DST_BUG(XTC_DST_BUG_SUP_WAIT_SKIP);
		if ((rc = __spawn_child_ex(sup, c, ack)) != XTC_OK)
			return rc;
		while (ack) {
			if ((rc = __xtc_recv_match_kind(__match_start, c, &msg,
			         &sz, -1)) != XTC_OK)
				return rc;
			if (sz == 0) {
				__os_free(msg); /* the stop kick */
				if (xtc_atomic_load_i32(&sup->stop_requested,
				        xtc_mo_acquire))
					return XTC_OK;
				continue;
			}
			if (*(const uint8_t *)msg != 'K')
				break; /* the child's DOWN */
			__os_free(msg);
			ack = 0;
		}
		if (!ack)
			continue;
		d = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
		(void)xtc_down_info(msg, sz, &d);
		__os_free(msg);
		/* The child acks before it can exit, from its own fiber, so
		 * per-pair order (which the simulator keeps too: xtc_proc.h
		 * DELIVERY) puts an ack ahead of the DOWN: a DOWN first means
		 * the child never started. */
		__child_alive(sup, c, 0);
		__child_unname(sup, c, d.pid);
		__report_down(sup, i, &d);
		return d.kind == XTC_DOWN_KIND_EXIT && d.exit_code != 0 ?
		    d.exit_code :
		    XTC_E_NOTFOUND;
	}
	return XTC_OK;
}

/* A nested supervisor's drain, and a give-up's: pass
 * XTC_APP_SHUTDOWN_MSG to every live child, and restart nothing from
 * now on.  Returns 1 when no child is left to wait for.  As in
 * xtc_app_shutdown, a child at its mailbox_cap must still be asked, so
 * the request takes CONTROL admission; only the first drain sends it,
 * which bounds it at one per child however many requests reach this
 * supervisor.  Planted bug 240 (DRAINCAP) sends it as an ordinary
 * message. */
static int
__sup_drain(struct xtc_supervisor *sup)
{
	struct child *c;
	int i;
	if (sup->draining)
		return xtc_atomic_load_i32(&sup->n_alive, xtc_mo_relaxed) == 0;
	sup->draining = 1;
	for (i = 0; i < sup->n_children; i++)
		sup->children[i].pending = 0; /* a drain restarts nothing */
	sup->n_pending = 0;
	for (i = 0; i < sup->n_children; i++) {
		c = &sup->children[i];
		if (!c->alive)
			continue;
		if (XTC_DST_BUG(XTC_DST_BUG_DRAINCAP))
			/* XTC_USER_SEND_OK: planted bug 240, the drain capped. */
			(void)__xtc_send_user(__child_loop(sup, c), c->pid,
			    XTC_APP_SHUTDOWN_MSG, sizeof XTC_APP_SHUTDOWN_MSG,
			    NULL, XTC_MK_APP);
		else
			/* XTC_CONTROL_BOUND: one per child per drain (only
			 * the first drain sends, above). */
			(void)__xtc_send_control(__child_loop(sup, c), c->pid,
			    XTC_APP_SHUTDOWN_MSG, sizeof XTC_APP_SHUTDOWN_MSG,
			    NULL, XTC_MK_APP);
	}
	return xtc_atomic_load_i32(&sup->n_alive, xtc_mo_relaxed) == 0;
}

static void
__sup_entry(void *arg)
{
	struct xtc_supervisor *sup = arg;
	int hooked, rc;

	xtc_atomic_pid_store(&sup->sup_pid, xtc_self());
#if XTC_DST_BUG(XTC_DST_BUG_SUP_NOHOOK)
	hooked = 0; /* the 2.1.1 shape: shutdown runs inline, if reached */
#else
	hooked = (xtc_proc_at_exit(__sup_exited, sup) == XTC_OK);
#endif

	/* The start's outcome goes to a waiting xtc_sup_start (`started`)
	 * or, for a nested supervisor, to its parent (the ack; a failure
	 * is our exit code, from __sup_exited). */
	rc = __start_children(sup);
	__sup_tell_start(sup, rc);
	if (rc != XTC_OK) {
		sup->start_rc = rc;
		goto out; /* the children already spawned are killed */
	}
	__xtc_proc_start_ack();

	while (!xtc_atomic_load_i32(&sup->stop_requested, xtc_mo_acquire)) {
		void *msg;
		size_t sz;
		xtc_down_info_t d;
		int kind;

		/* Restarts whose backoff has run out, then wait for mail no
		 * longer than the next one's time: the receive's timeout is
		 * the backoff timer, so the mailbox is served meanwhile. */
		if (__run_due(sup) ||
		    xtc_atomic_load_i32(&sup->stop_requested, xtc_mo_acquire) ||
		    __give_up_over(sup))
			break;
		/* Receive ANY message (not a selective match): DOWN signals
		 * AND ADD_CHILD control messages share this mailbox, and a
		 * selective match would pile the others into the (capped)
		 * save queue. */
		rc = __xtc_recv_kind(&msg, &sz, &kind, __next_wait(sup));
		if (xtc_err_is_timeout(rc)) continue;
		if (rc != XTC_OK) break;

		if (kind == XTC_MK_SUP_ADD ||
		    (XTC_DST_BUG(XTC_DST_BUG_SUP_FORGED_ADD) &&
		        kind == XTC_MK_APP &&
		        sz == sizeof(struct add_child_msg))) {
			struct add_child_msg a;
			memcpy(&a, msg, sizeof a);
			__os_free(msg);
			__handle_add_child(sup, &a);
			continue;
		}
		/* Planted bug 62 (SUP_NESTED_NODRAIN) drops the drain. */
		if (sup->nested && sz == sizeof XTC_APP_SHUTDOWN_MSG &&
		    memcmp(msg, XTC_APP_SHUTDOWN_MSG, sz) == 0 &&
		    !XTC_DST_BUG(XTC_DST_BUG_SUP_NESTED_NODRAIN)) {
			__os_free(msg);
			if (__sup_drain(sup))
				break;
			continue;
		}
		/* Only a DOWN the library sent: the layout is public, so an
		 * xtc_send of the same bytes would otherwise restart a live
		 * child.  Planted bug 77 (SUP_FORGED_DOWN) takes any. */
		if (sz < sizeof(struct down_signal) ||
		    *(const uint8_t *)msg != 'D' ||
		    (kind != XTC_MK_SYS &&
		        !XTC_DST_BUG(XTC_DST_BUG_SUP_FORGED_DOWN))) {
			__os_free(msg);
			continue;
		}
		/* The full classification (kind, signal, exit code), which
		 * the hook reports; the restart policy still keys on reason. */
		d = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
		if (xtc_down_info(msg, sz, &d) != XTC_OK) {
			__os_free(msg);
			continue;
		}
		__os_free(msg);
		if (__child_down(sup, &d))
			break;
	}

out:
	/* A nested supervisor that failed to start or gave up exits with
	 * the failure, which its parent sees.  Read now: sup may be freed by
	 * the exit below. */
	rc = sup->nested ? sup->start_rc : XTC_OK;
	/* Stop the children from the body, while this proc's mailbox still
	 * takes their DOWNs (it closes when the proc starts exiting), so
	 * on_child_down sees each of them.  The at-exit hook then finds none
	 * alive.  No hook (the at-exit table was full): shut down inline. */
	__sup_stop_children(sup);
	if (!hooked)
		__sup_exited(sup);
	if (rc != XTC_OK)
		(void)xtc_exit_self(rc);
}

/* A caller's child spec, read up to its .size (unset fields default to 0). */
static int
__sup_spec_in(xtc_child_spec_t *dst, const void *src)
{
	int rc = __xtc_sized_in(dst, NULL, sizeof *dst, src, 0);
	if (rc == XTC_OK &&
	    (dst->restart_delay_ns < 0 || dst->restart_delay_max_ns < 0 ||
	        dst->restart_reset_ns < 0))
		rc = XTC_E_INVAL;
	return rc;
}

int
xtc_sup_start(xtc_loop_t *loop, const xtc_sup_opts_t *opts,
              const xtc_child_spec_t *children, int n_children,
              xtc_supervisor_t **out_sup)
{
	return __xtc_sup_start_ex(loop, opts, children, n_children, NULL, NULL,
	    out_sup);
}

/*
 * xtc_sup_start with an exit callback, for xtc_app: exit_fn(exit_arg)
 * runs on the supervisor's fiber on every exit of the supervisor proc
 * (stop, restart-intensity give-up, a kill), after its children are
 * stopped and before xtc_sup_join can return.  It must not park.
 *
 * PUBLIC: int __xtc_sup_start_ex __P((xtc_loop_t *, const xtc_sup_opts_t *, const xtc_child_spec_t *, int, void (*)(void *), void *, xtc_supervisor_t **));
 */
/*
 * Validate the options and child array and build a supervisor handle for
 * `loop` (not yet running).  The options are the caller's, already read
 * to their .size when `o` comes from __xtc_sized_in.  On failure nothing
 * is left allocated.
 */
static int
__sup_build(xtc_loop_t *loop, const xtc_sup_opts_t *o,
    const xtc_child_spec_t *children, int n_children,
    struct xtc_supervisor **out)
{
	struct xtc_supervisor *sup;
	size_t stride = 0;
	int i, rc;

	if (loop == NULL || n_children < 0 ||
	    (n_children > 0 && children == NULL))
		return XTC_E_INVAL;
	if (o->strategy != XTC_SUP_ONE_FOR_ONE &&
	    o->strategy != XTC_SUP_ONE_FOR_ALL &&
	    o->strategy != XTC_SUP_REST_FOR_ONE &&
	    o->strategy != XTC_SUP_SIMPLE_OFO)
		return XTC_E_NOSYS;
	if (o->give_up_drain_ns < 0)
		return XTC_E_INVAL;
	/* The array strides at its elements' own size, which all agree. */
	if (n_children > 0) {
		stride = children[0].size;
		if (stride < sizeof(size_t))
			return XTC_E_INVAL;
		for (i = 1; i < n_children; i++)
			if (((const xtc_child_spec_t *)(const void *)
			    ((const char *)children + (size_t)i * stride))->size
			    != stride)
				return XTC_E_INVAL;
	}

	if ((rc = __os_calloc(1, sizeof *sup, (void **)&sup)) != XTC_OK)
		return rc;
	sup->loop = loop;
	sup->opts = *o;
	xtc_atomic_store_i32(&sup->alive, 1, xtc_mo_relaxed);
#if XTC_DST_BUG(XTC_DST_BUG_SUP_LOCKPARK)
	(void)pthread_mutex_init(&sup->plant_lock, NULL);
#endif

	sup->rr_cap = sup->opts.max_restarts + 4;
	if ((rc = __os_calloc((size_t)sup->rr_cap, sizeof *sup->recent_restarts,
	    (void **)&sup->recent_restarts)) != XTC_OK) goto fail0;

	if (n_children > 0) {
		if ((rc = __os_calloc((size_t)n_children, sizeof *sup->children,
		    (void **)&sup->children)) != XTC_OK) goto fail1;
		if ((rc = __os_calloc((size_t)n_children,
		         sizeof *sup->child_restarts,
		         (void **)&sup->child_restarts)) != XTC_OK)
			goto fail2;
	}
	sup->n_children = n_children;
	sup->n_static = n_children;
	for (i = 0; i < n_children; i++) {
		sup->children[i].index = i;
		if ((rc = __sup_spec_in(&sup->children[i].spec,
		    (const char *)children + (size_t)i * stride)) != XTC_OK)
			goto fail2;
	}

	if ((rc = xtc_notify_create(NULL, &sup->stopped)) != XTC_OK) goto fail2;
	*out = sup;
	return XTC_OK;

fail2:
	__os_free(sup->child_restarts);
	__os_free(sup->children);
fail1:
	__os_free(sup->recent_restarts);
fail0:
	__os_free(sup);
	return rc;
}

int
__xtc_sup_start_ex(xtc_loop_t *loop, const xtc_sup_opts_t *opts,
    const xtc_child_spec_t *children, int n_children, void (*exit_fn)(void *),
    void *exit_arg, xtc_supervisor_t **out_sup)
{
	xtc_supervisor_t *sup;
	xtc_sup_opts_t defaults = XTC_SUP_OPTS_INIT, o = defaults;
	int rc, wait;
	xtc_pid_t pid;

	if (out_sup == NULL)
		return XTC_E_INVAL;
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, &defaults, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	/* A waiting start needs the loop to run while it waits.  The app
	 * (exit_fn set) starts before its loop runs, so it never waits: its
	 * supervisor still starts in order and stops on a failure, which
	 * xtc_app_run returns. */
	wait = o.wait_children && exit_fn == NULL;
	if (wait && !__xtc_loop_may_wait(loop))
		return XTC_E_STATE;
	if ((rc = __sup_build(loop, &o, children, n_children, &sup)) != XTC_OK)
		return rc;
	sup->exit_fn = exit_fn;
	sup->exit_arg = exit_arg;
	if (wait && (rc = xtc_notify_create(NULL, &sup->started)) != XTC_OK) {
		__sup_free(sup);
		return rc;
	}

	/*
	 * Plain spawn, deliberately: nothing monitors the supervisor proc from
	 * here, so there is no link/monitor window to close (RULE 5 in
	 * test_api_discipline.sh matches a spawn FOLLOWED BY monitor/link, and
	 * there is none).  xtc_proc_spawn_monitor would not even be available:
	 * it requires the caller to be a process, and xtc_sup_start is called
	 * from outside any proc (see the tests, which call it from the test
	 * function).  Callers wanting the supervisor's exit use xtc_sup_join.
	 */
	if ((rc = xtc_proc_spawn(loop, __sup_entry, sup, NULL, &pid)) !=
	    XTC_OK) {
		__sup_free(sup);
		return rc;
	}
	xtc_atomic_pid_store(&sup->sup_pid, pid);
	if (wait) {
		/* The start's outcome.  A failed supervisor is stopping on its
		 * own: orphan it, nobody joins. */
		if ((rc = __xtc_orc_start_wait(sup->started, __sup_orphan,
		         sup)) == XTC_OK)
			rc = sup->start_rc;
		if (rc != XTC_OK) {
			__sup_orphan(sup);
			return rc;
		}
	}
	*out_sup = sup;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_sup_stop __P((xtc_supervisor_t *));
 *
 * Non-blocking: requests stop and returns immediately.  The actual
 * wind-down happens on the supervisor's loop the next time it
 * processes its mailbox.  Use xtc_sup_join to synchronously wait
 * for the supervisor to finish (must be called from outside the
 * supervisor's loop thread).
 *
 * The previous implementation called xtc_notify_wait here, which
 * deadlocked when xtc_sup_stop was called from a process running
 * on the same loop as the supervisor: the wait blocks the loop
 * thread, preventing the supervisor from reaching its exit cleanup
 * to fire the notify.  Splitting stop and join is the correct shape.
 */
/* Any add_child reply; the tag is checked by the caller. */
static int
__match_add_reply(const void *data, size_t size, int kind, void *u)
{
	(void)data;
	(void)size;
	(void)u;
	return kind == XTC_MK_SUP_REPLY;
}

/*
 * PUBLIC: int xtc_sup_add_child __P((xtc_supervisor_t *, const xtc_child_spec_t *, xtc_pid_t *));
 *
 * Waits for the reply with a selective receive: the caller's other mail
 * stays queued.  Until 2.1.2 this was a plain xtc_recv that freed every
 * message that was not its reply, a monitor DOWN included.  A reply
 * whose tag is not this call's answers an earlier call that timed out,
 * and is dropped.  The 5 s bound is one deadline for the whole call.
 */
int
xtc_sup_add_child(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
                  xtc_pid_t *out_pid)
{
	static uint32_t tagctr;
	struct add_child_msg a;
	struct add_child_reply rep;
	void *msg; size_t sz;
	int64_t deadline = 0, now = 0;
	int rc;

	if (sup == NULL || spec == NULL) return XTC_E_INVAL;
	if (!xtc_atomic_load_i32(&sup->alive, xtc_mo_acquire))
		return XTC_E_INVAL;
	memset(&a, 0, sizeof a);
	if ((rc = __sup_spec_in(&a.spec, spec)) != XTC_OK)
		return rc;
	if (xtc_pid_is_none(xtc_self()))
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_sup_add_child",
		    "PROC");
	/* From the supervisor's own fiber (its on_child_down hook, or a
	 * child fn the supervisor runs inline -- it runs none) the request
	 * would wait for a reply only this fiber can send: refuse at once. */
	if (sup->in_hook || xtc_pid_eq(xtc_self(), __sup_pid_load(sup)))
		return XTC_E_STATE;

	/* Record (pid, owner): through 2.1 a pid-only reply from the
	 * supervisor's loop resolved loop_id 0 to ITS loop, not ours. */
	a.reply_loop = __xtc_proc_self_loop(&a.reply);
	a.tag = xtc_atomic_fetch_add_u32(&tagctr, 1, xtc_mo_relaxed) + 1;
	/* XTC_USER_SEND_OK: the caller's own request; a full supervisor
	 * mailbox is its XTC_E_AGAIN, a supervisor that has exited its
	 * XTC_E_INVAL. */
	if ((rc = __xtc_send_user(sup->loop, __sup_pid_load(sup), &a,
	        sizeof a, NULL, XTC_MK_SUP_ADD)) != XTC_OK)
		return rc;

	(void)__os_clock_mono(&deadline);
	deadline += 5LL * 1000 * 1000 * 1000;
	for (;;) {
		(void)__os_clock_mono(&now);
		if (now >= deadline)
			return XTC_E_AGAIN;
		rc = __xtc_recv_match_kind(__match_add_reply, NULL, &msg, &sz,
		    deadline - now);
		if (rc != XTC_OK)
			return XTC_E_AGAIN;
		memcpy(&rep, msg, sizeof rep);
		__os_free(msg);
		if (rep.tag != a.tag)
			continue; /* a late reply: drop */
		if (rep.ok == 2)
			return XTC_E_RESOURCE; /* pool at max_children */
		if (rep.ok == 3)
			return XTC_E_STATE; /* draining after a give-up */
		if (!rep.ok)
			return XTC_E_NOMEM;
		if (out_pid != NULL)
			*out_pid = rep.pid;
		return XTC_OK;
	}
}

int
xtc_sup_stop(xtc_supervisor_t *sup)
{
	if (sup == NULL) return XTC_E_INVAL;
	/* An empty kick so the supervisor wakes from its 100ms recv poll
	 * and observes stop_requested.  Owner-qualified: off-loop, a
	 * pid-only send landed on the first standalone loop with an equal
	 * pid (stray message). */
	if (xtc_atomic_exchange_i32(&sup->stop_requested, 1,
	        xtc_mo_acq_rel) == 0)
#if XTC_DST_BUG(XTC_DST_BUG_STOPKICKCAP)
		/* XTC_USER_SEND_OK: planted bug 243, the kick capped again. */
		(void)__xtc_send_user(sup->loop, __sup_pid_load(sup), NULL, 0,
		    NULL, XTC_MK_APP);
#else
		/* XTC_CONTROL_BOUND: one per stop (only the first request
		 * kicks; a supervisor that set the flag itself is already
		 * stopping), so a supervisor at its cap still wakes now; a
		 * supervisor gone already has nothing to wake. */
		(void)__xtc_send_control(sup->loop, __sup_pid_load(sup), NULL,
		    0, NULL, XTC_MK_APP);
#endif
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_sup_join __P((xtc_supervisor_t *, int64_t));
 *
 * Wait up to timeout_ns for the supervisor to exit, then free its
 * resources.  -1 = forever, 0 = poll once.  Must be called from
 * outside the supervisor's loop thread (otherwise the loop can't
 * make progress during the wait).
 *
 * XTC_OK: the supervisor exited and is freed; the pointer is invalid.
 * XTC_E_TIMEDOUT: it is STILL RUNNING -- nothing was freed, the pointer
 * stays valid, and the caller may stop it and join again.
 *
 * Before 1.50 the wait's result was discarded and the supervisor freed
 * either way, so a join that timed out freed sup, its child table and
 * its lock under the still-running supervisor proc: a heap-use-after-
 * free at its next mailbox iteration (ASan: READ in __sup_entry of
 * memory freed by xtc_sup_join), and XTC_OK returned for a supervisor
 * that had not stopped.
 */
/*
 * Internal, for xtc_app_shutdown: make the supervisor stop waiting for
 * its killed children's cleanup (__wait_children_gone) and finish exiting
 * now.  The app calls it once it has reported the children that did not
 * finish as survivors (e.g. masked forever); without it the supervisor
 * sat in its bounded 5 s wait after the app had stopped the loop, so it
 * never signalled `stopped`, xtc_app_destroy's join timed out, and the
 * supervisor leaked (LSan: /m10.5/app/shutdown_masked_bounded).
 *
 * PUBLIC: int __xtc_sup_abandon_wait __P((xtc_supervisor_t *));
 */
int
__xtc_sup_abandon_wait(xtc_supervisor_t *sup)
{
	if (sup == NULL) return XTC_E_INVAL;
	xtc_atomic_store_i32(&sup->abandon_wait, 1, xtc_mo_release);
	return XTC_OK;
}

/*
 * Internal, for xtc_app_shutdown: the caller takes over a drain that
 * the supervisor may be running after a give-up (opts.give_up_drain_ns).
 * From here on the give-up's bound does not end that drain; the caller
 * does, with the xtc_sup_stop its force phase begins with.  Without
 * this the supervisor killed, at its own bound, children that the
 * shutdown was still waiting for, and the shutdown then counted them as
 * drained.  Any thread.  The flag stays set, so a give-up that comes
 * after this call is not ended by its bound either: the shutdown is
 * already draining the same children.  No effect on a supervisor whose
 * bound has already passed: it is stopping.
 * NB: the root only.  A nested supervisor in its own give-up drain
 * still ends it at its own bound.
 *
 * PUBLIC: void __xtc_sup_keep_draining __P((xtc_supervisor_t *));
 */
void
__xtc_sup_keep_draining(xtc_supervisor_t *sup)
{
	xtc_atomic_store_i32(&sup->keep_draining, 1, xtc_mo_release);
}

int
xtc_sup_join(xtc_supervisor_t *sup, int64_t timeout_ns)
{
	int rc;

	if (sup == NULL) return XTC_E_INVAL;
	/* XTC_E_AGAIN is a poll (timeout_ns 0) that found it running. */
	if ((rc = xtc_notify_wait(sup->stopped, timeout_ns)) != XTC_OK)
		return rc;
	__sup_release(sup);
	return XTC_OK;
}

/*
 * Internal, for xtc_app_destroy: free a supervisor that has not exited
 * and whose loop has been destroyed.  Its proc was freed with the loop,
 * unrun, so the exit hook that signals `stopped` and releases the other
 * half of the handle never runs: a join would wait for nothing and free
 * nothing.  NB: only when no thread could have run the supervisor
 * between the caller's last failed join and the destroy of its loop.
 *
 * PUBLIC: void __xtc_sup_loop_gone __P((xtc_supervisor_t *));
 */
void
__xtc_sup_loop_gone(xtc_supervisor_t *sup)
{
	__sup_free(sup);
}

int xtc_sup_n_children(const xtc_supervisor_t *sup) {
	/* A snapshot of a field only the supervisor fiber writes. */
	return sup ? sup->n_children : 0;
}
int xtc_sup_n_alive(const xtc_supervisor_t *sup) {
	if (sup == NULL)
		return 0;
	return xtc_atomic_load_i32(&((xtc_supervisor_t *)sup)->n_alive,
	    xtc_mo_relaxed);
}
int xtc_sup_n_restarts(const xtc_supervisor_t *sup) {
	return sup ?
	    xtc_atomic_load_i32(&((xtc_supervisor_t *)sup)->n_restarts_total,
	        xtc_mo_relaxed) :
	    0;
}
/* PUBLIC: int xtc_sup_child_restarts __P((const xtc_supervisor_t *, int, int *)); */
int
xtc_sup_child_restarts(const xtc_supervisor_t *sup, int index, int *out)
{
	if (sup == NULL || out == NULL)
		return XTC_E_INVAL;
	if (index < 0 || index >= sup->n_static)
		return XTC_E_NOTFOUND;
	*out = xtc_atomic_load_i32(&sup->child_restarts[index], xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int __xtc_sup_start_rc __P((const xtc_supervisor_t *)); */
/* The root supervisor's failure, for xtc_app_run: a start that failed
 * (wait_children), or XTC_E_RESOURCE for a give-up when the caller
 * asked for its drain (give_up_drain_ns; without it a give-up is
 * XTC_OK, as it always was).  XTC_OK while none.  Read after the
 * supervisor has exited. */
int
__xtc_sup_start_rc(const xtc_supervisor_t *sup)
{
	if (sup == NULL)
		return XTC_OK;
	if (sup->opts.wait_children && sup->start_rc != XTC_OK)
		return sup->start_rc;
	if (sup->gave_up && sup->opts.give_up_drain_ns > 0)
		return XTC_E_RESOURCE;
	return XTC_OK;
}

/* PUBLIC: void xtc_sup_child_main __P((void *)); */
void
xtc_sup_child_main(void *arg)
{
	xtc_sup_child_t sc = XTC_SUP_CHILD_INIT;
	xtc_sup_opts_t defaults = XTC_SUP_OPTS_INIT, o = defaults;
	struct xtc_supervisor *sup = NULL;
	int rc;

	/* A bad arg ends the child with the error, which the parent sees. */
	rc = arg == NULL ? XTC_E_INVAL :
	                   __xtc_sized_in(&sc, NULL, sizeof sc, arg, 0);
	if (rc == XTC_OK && sc.opts != NULL)
		rc = __xtc_sized_in(&o, &defaults, sizeof o, sc.opts, 0);
	if (rc == XTC_OK) {
		o.exec = NULL; /* never the app's executor */
		/* Its parent waiting for it means it waits for its own. */
		if (__xtc_proc_start_ack_wanted())
			o.wait_children = 1;
		rc = __sup_build(__xtc_proc_self_loop(NULL), &o, sc.children,
		    sc.n_children, &sup);
	}
	if (rc != XTC_OK) {
		(void)xtc_exit_self(rc);
		return;
	}
	sup->nested = 1;
	/* Nobody joins a nested supervisor: its exit is its own release
	 * and this body's. */
	sup->release = 1;
	__sup_entry(sup);
}

int xtc_sup_alive(const xtc_supervisor_t *sup) {
	return sup ? xtc_atomic_load_i32(&((xtc_supervisor_t *)sup)->alive,
	                 xtc_mo_relaxed) :
	             0;
}
