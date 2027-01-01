/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_orc.h
 *	L4 orchestration: the supervisor, with the four OTP restart
 *	strategies (one_for_one, one_for_all, rest_for_one,
 *	simple_one_for_one) and restart intensity
 *	(max-N-restarts-per-W-seconds).
 *
 *	A supervisor is itself an xtc_proc that monitors its children
 *	and acts on their DOWN messages.  Restart intensity is enforced
 *	by counting child deaths in a sliding window; if the rate
 *	exceeds max_restarts/period_ns, the supervisor exits up the
 *	tree.
 */

#ifndef XTC_ORC_H
#define XTC_ORC_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_base.h"
#include "xtc_exec.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Restart strategies.  All four are implemented; xtc_sup_start returns
 * XTC_E_NOSYS for any other value.
 */
typedef enum xtc_restart_strategy {
	XTC_SUP_ONE_FOR_ONE = 0,
	XTC_SUP_ONE_FOR_ALL = 1,
	XTC_SUP_REST_FOR_ONE = 2,
	XTC_SUP_SIMPLE_OFO = 3
} xtc_restart_strategy_t;

typedef enum xtc_restart_policy {
	XTC_RESTART_PERMANENT  = 0,    /* always restart on exit */
	XTC_RESTART_TRANSIENT  = 1,    /* restart only on abnormal exit */
	XTC_RESTART_TEMPORARY  = 2     /* never restart */
} xtc_restart_policy_t;

/* The L2 multi-loop executor (xtc_exec.h).  A supervisor may be given
 * one so it places children across loops and owns the executor's stop on
 * its own exit. */
struct xtc_exec;
/* The process registry (xtc_reg.h), for child names. */
struct xtc_reg;

typedef struct xtc_child_spec {
	size_t                size;       /* sizeof(xtc_child_spec_t): XTC_CHILD_SPEC_INIT */
	const char           *name;       /* optional, for logs */
	xtc_proc_fn           fn;
	void                 *arg;
	xtc_restart_policy_t  policy;
	size_t                mailbox_cap; /* 0 = default */
	int                   loop;        /* exec loop index to place this
	                                    * child on (only when the supervisor
	                                    * has an exec); 0 = loop 0 */
	/*
	 * 2.2: the xtc_proc_opts_t knobs a plain spawn has, applied to every
	 * incarnation (the first start and each restart), so a child need not
	 * set them on itself.  See xtc_proc_opts_t for their meaning.
	 * sched_class must have been created on the loop the child is placed
	 * on (`loop`); a class from another loop is ignored, as for
	 * xtc_proc_spawn.
	 */
	void (*mailbox_watermark_fn)(xtc_pid_t self, size_t depth, size_t cap,
	    void *user);
	void *mailbox_watermark_user;
	xtc_exec_class_t sched_class; /* NULL = the plain FIFO class */
	/*
	 * 2.2: a name the supervisor registers for every incarnation of the
	 * child in its registry (xtc_sup_opts_t.registry; an xtc_app's own),
	 * replacing the previous incarnation's entry, and removes when the
	 * child dies.  Clients find the current incarnation with
	 * xtc_reg_get, or wait for the next one with
	 * xtc_reg_whereis_wait.  NULL = none.  Must stay valid for the
	 * supervisor's life; at most one child per name.
	 */
	const char *reg_name;
	int mailbox_watermark_pct;    /* 0 = off, 1..100 */
	int migratable;               /* 1 = work-stealable */
	/* 2.2: the child's fiber stack in bytes, as
	 * xtc_proc_opts_t.stack_size (0 = xtc_runtime_get_stack_size()); a size below
	 * 16 KiB fails the spawn with XTC_E_INVAL. */
	size_t stack_size;
	/*
	 * 2.4: restart backoff.  0 = restart at once (as before).  A child
	 * that dies and is to be restarted waits restart_delay_ns first;
	 * each later restart waits twice the one before, up to
	 * restart_delay_max_ns (a cap at or below restart_delay_ns keeps the
	 * delay constant).  An incarnation that stayed up restart_reset_ns
	 * (0 = the supervisor's period_ns) starts over at restart_delay_ns.
	 * The supervisor keeps serving its mailbox while a restart waits.
	 * The restart intensity counts the death when it happens, not when
	 * the restart runs; one_for_all and rest_for_one take their group
	 * down at once and bring it back together after the dead child's
	 * delay.  A restart that waits (for its own delay or its group's)
	 * is counted in xtc_sup_n_restarts when it runs, so one a stop
	 * cancels is never counted.  See xtc_supervisor(3), RESTART
	 * BACKOFF.  Negative values
	 * are XTC_E_INVAL.
	 */
	int64_t restart_delay_ns;
	int64_t restart_delay_max_ns;
	int64_t restart_reset_ns;
} xtc_child_spec_t;

/* Every spec, including each element of an xtc_sup_start / xtc_app_start
 * array, carries .size; the library strides an array by children[0].size
 * and requires every element to carry that same size. */
#define XTC_CHILD_SPEC_INIT { .size = sizeof(xtc_child_spec_t) }

typedef struct xtc_supervisor xtc_supervisor_t;

/*
 * A child of the supervisor went DOWN (2.2).  Called on the supervisor's
 * own fiber, BEFORE the supervisor decides whether to restart that child,
 * once for each DOWN of a child it owns:
 *   - a child that crashed, exited or was killed by someone else;
 *   - a sibling the supervisor itself killed in a one_for_all /
 *     rest_for_one restart, before that sibling is respawned (its DOWN has
 *     kind XTC_DOWN_KIND_KILLED or EXIT, by the reason it was killed with);
 *   - a child killed when the supervisor stops, before the stop completes.
 * `spec` is the supervisor's copy of the child's spec, borrowed for the
 * call: spec->name and spec->arg are a per-child identity that survives a
 * restart (the pid does not).  `info` is the classified DOWN
 * (xtc_down_info), borrowed.
 *
 * The hook observes; it cannot veto or change the restart.  It runs on the
 * supervisor, so it must be brief and MUST NOT park (no xtc_recv,
 * xtc_proc_sleep, blocking I/O, xtc_amutex): setting a flag, an atomic
 * store, xtc_proc_wake and xtc_sup_stop are fine.  xtc_sup_add_child on
 * this supervisor returns XTC_E_STATE from inside the hook.  Do not use a
 * plain xtc_send to forward the DOWN: it honours the target's mailbox cap
 * and can fail; record what you need and wake the reader instead.
 */
typedef void (*xtc_sup_down_fn)(xtc_supervisor_t *sup,
                                const xtc_child_spec_t *spec,
                                const xtc_down_info_t *info, void *user);

typedef struct xtc_sup_opts {
	size_t                 size;             /* sizeof(xtc_sup_opts_t) */
	xtc_restart_strategy_t strategy;
	int                    max_restarts;     /* default 3 */
	int64_t                period_ns;        /* default 5 s */
	struct xtc_exec       *exec;             /* optional: place children
	                                          * across its loops and stop
	                                          * it when the supervisor exits;
	                                          * NULL = single-loop */
	int                    max_children;     /* 0 = unbounded; > 0 caps the
	                                          * dynamic child count
	                                          * (xtc_sup_add_child returns
	                                          * XTC_E_RESOURCE at the cap) --
	                                          * the simple_one_for_one pool
	                                          * bound */
	xtc_sup_down_fn        on_child_down;    /* NULL = none (2.2) */
	void                  *on_child_down_user;
	/* 2.2: the registry for child specs' reg_name.  xtc_app sets its
	 * own; NULL = no names.  Must outlive the supervisor. */
	struct xtc_reg *registry;
	/*
	 * 2.2: 1 = start the children in order, each once the one before it
	 * is up, and fail the start on the first that is not: xtc_sup_start
	 * returns that child's failure (its init's code for a server child,
	 * the first failure of a nested supervisor's own start, XTC_E_NOTFOUND
	 * for a child that ended without a code), the supervisor and the
	 * children it started are gone, and *out_sup is untouched.  A child
	 * is up when it has started: at once for a plain body; after init for
	 * xtc_svr_child_main; once its own children are up for
	 * xtc_sup_child_main.  Legal from a proc (it parks) or a thread while
	 * another thread runs the loop; else XTC_E_STATE.  The children of a
	 * nested supervisor are waited for too.  xtc_app_start cannot wait
	 * (its loop runs later, in xtc_app_run): with wait_children the app's
	 * supervisor still starts in order and, on a failure, stops, and
	 * xtc_app_run returns the failure.  0 = start them all at once.
	 */
	int wait_children;
	/*
	 * 3.0: > 0 = when the supervisor gives up (the restart intensity is
	 * exceeded), it first asks every live child to finish, with the
	 * message an xtc_app drain sends (XTC_APP_SHUTDOWN_MSG, xtc_app.h;
	 * never refused for a full mailbox), restarts nothing more, and
	 * waits up to this long for them to end, serving its mailbox
	 * meanwhile.  When the last has ended, or the time is up, it stops
	 * as without a drain: the children still there are killed.  So a
	 * child that owns other procs (a listener and its request procs)
	 * can end them before the supervisor's loop stops; without a drain
	 * such procs are never told.  xtc_sup_stop and xtc_app_stop end
	 * the drain at once.  An xtc_app_shutdown meanwhile (a signal's
	 * too, xtc_app_drain_on_signal) takes the drain over: the static
	 * children (xtc_app_start's) are asked a second time and get the
	 * shutdown's drain_ns, not what is left of this bound, whichever
	 * is the shorter; a dynamic child (xtc_sup_add_child) is not asked
	 * again and is killed at the shutdown's stop.  A give-up that
	 * comes after a shutdown has begun is taken over likewise.  A nested
	 * supervisor (xtc_sup_child_main) drains its own children first and
	 * then exits with XTC_E_RESOURCE; NB: no shutdown takes that drain
	 * over, so a nested supervisor still kills its children at its own
	 * bound, however long the app's shutdown would have waited.
	 *
	 * Only an exceeded restart intensity drains.  A supervisor that
	 * stops itself for another reason (a group restart that cannot
	 * finish, because a killed sibling is still there after the 5 s
	 * cleanup wait or a respawn failed) kills its children at once, as
	 * xtc_sup_stop does.
	 *
	 * 0 = no drain: the children are killed at once, as through
	 * v2026.12.26.  Negative is XTC_E_INVAL.
	 */
	int64_t give_up_drain_ns;
} xtc_sup_opts_t;

#define XTC_SUP_OPTS_INIT { \
	.size         = sizeof(xtc_sup_opts_t), \
	.strategy     = XTC_SUP_ONE_FOR_ONE, \
	.max_restarts = 3, \
	.period_ns    = 5LL * 1000 * 1000 * 1000, \
	.exec         = NULL, \
	.max_children = 0 \
}

/*
 * PUBLIC: int  xtc_sup_start __P((xtc_loop_t *, const xtc_sup_opts_t *, const xtc_child_spec_t *, int, xtc_supervisor_t **));
 * PUBLIC: int  xtc_sup_add_child __P((xtc_supervisor_t *, const xtc_child_spec_t *, xtc_pid_t *));
 * PUBLIC: int  xtc_sup_stop __P((xtc_supervisor_t *));
 * PUBLIC: int  xtc_sup_n_children __P((const xtc_supervisor_t *));
 * PUBLIC: int  xtc_sup_n_alive __P((const xtc_supervisor_t *));
 * PUBLIC: int  xtc_sup_n_restarts __P((const xtc_supervisor_t *));
 * PUBLIC: int  xtc_sup_alive __P((const xtc_supervisor_t *));
 * PUBLIC: int  xtc_sup_child_restarts __P((const xtc_supervisor_t *, int, int *));
 */

/*
 * Start a supervisor on `loop` with `n_children` initial children.
 * The supervisor itself runs as a process; the returned handle lets
 * callers query/stop it from outside.
 *
 * @context ANY
 */
XTC_API int  xtc_sup_start(xtc_loop_t *loop,
                           const xtc_sup_opts_t *opts,
                           const xtc_child_spec_t *children,
                           int n_children,
                           xtc_supervisor_t **out_sup);

/* Ask the supervisor to terminate.  Non-blocking; returns immediately
 * after setting the flag and sending a kick.  Children get DOWN'd as
 * the supervisor processes its mailbox; supervisor exits.
 *
 * Safe to call from any thread, multiple times.
 *
 * @context ANY
 */
XTC_API int  xtc_sup_stop(xtc_supervisor_t *sup);

/* Dynamically add a child to a running supervisor (the
 * SIMPLE_ONE_FOR_ONE pattern: a pool of identical children spawned on
 * demand).  Routed through the supervisor proc so it owns the
 * monitor; returns the new child's pid.  Must be called from within a
 * proc (it awaits the supervisor's reply): XTC_E_STATE off a proc.  Keep
 * spec->name alive for the child's lifetime.  XTC_E_AGAIN when the
 * supervisor's mailbox is full (the request was not queued: retry) or no
 * reply came within 5 s; through 2.7 a full mailbox returned
 * XTC_E_INTERNAL.  XTC_E_STATE also while the supervisor drains its
 * children after a give-up (opts.give_up_drain_ns).
 *
 * @context PROC
 */
XTC_API int  xtc_sup_add_child(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
                               xtc_pid_t *out_pid);

/* Wait for the supervisor to actually exit, then free its handle.
 * Must be called from outside the supervisor's loop thread.
 * timeout_ns: XTC_FOREVER waits until it exits, XTC_NOWAIT tries once,
 * a positive value bounds the wait (XTC_E_TIMEDOUT when it runs out).
 * After a successful join the handle is invalid.
 *
 * @context FIBER
 */
XTC_API int xtc_sup_join(xtc_supervisor_t *sup, int64_t timeout_ns);

/* @context ANY */
XTC_API int  xtc_sup_n_children(const xtc_supervisor_t *sup);
/* @context ANY */
XTC_API int  xtc_sup_n_alive(const xtc_supervisor_t *sup);
/* @context ANY */
XTC_API int  xtc_sup_n_restarts(const xtc_supervisor_t *sup);
/* @context ANY */
XTC_API int  xtc_sup_alive(const xtc_supervisor_t *sup);

/*
 * Restarts of one static child (2.2): the child at `index` in the array
 * given to xtc_sup_start (or xtc_app_start), counted the way
 * xtc_sup_n_restarts counts them all (one per restart the supervisor
 * performs; a one_for_all or rest_for_one restart counts for the child
 * that died, not for the siblings restarted with it).  Since 2.4 the
 * restart refused because the budget is spent is not counted, so after
 * a give-up the count is opts.max_restarts within the window, not one
 * more; nor, since 3.0, is a restart that failed for want of memory,
 * which spends the budget as a death does and is tried again.  Any
 * thread, any time while the handle is valid.  XTC_E_INVAL for a NULL
 * sup or out, XTC_E_NOTFOUND for an index outside the static array.
 *
 * @context ANY
 */
XTC_API int
xtc_sup_child_restarts(const xtc_supervisor_t *sup, int index, int *out);

/*
 * A supervisor as a supervised child (2.2): name xtc_sup_child_main as a
 * child spec's fn and a const xtc_sup_child_t * as its arg, and the child
 * proc IS a nested supervisor with its own strategy and restart budget
 * (opts.max_restarts in opts.period_ns).  A failure it cannot absorb
 * stays inside it until the budget runs out; then it stops its children
 * and exits with XTC_E_RESOURCE, which its parent sees as a failed child
 * (a TRANSIENT or PERMANENT spec restarts the whole subtree).
 *
 *   - XTC_APP_SHUTDOWN_MSG (an xtc_app drain) is forwarded to each of its
 *     children, past a full mailbox as xtc_app_shutdown sends it; it
 *     stops restarting, and returns once they have all ended, so the
 *     drain covers the subtree.
 *   - opts.exec is ignored: a nested supervisor places its children on
 *     its own loop and never stops the app's executor.  opts.registry is
 *     not inherited from the parent: set it for reg_name children.
 *
 * The xtc_sup_child_t, its opts and its children must outlive the
 * parent supervisor.
 *
 * PUBLIC: void xtc_sup_child_main __P((void *));
 */
typedef struct xtc_sup_child {
	size_t size;                /* sizeof(xtc_sup_child_t) */
	const xtc_sup_opts_t *opts; /* NULL = XTC_SUP_OPTS_INIT */
	const xtc_child_spec_t *children;
	int n_children;
} xtc_sup_child_t;

#define XTC_SUP_CHILD_INIT { .size = sizeof(xtc_sup_child_t) }

/* @context HANDLER */
XTC_API void xtc_sup_child_main(void *arg);

#ifdef __cplusplus
}
#endif

#endif /* XTC_ORC_H */
