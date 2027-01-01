/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_app.h
 *	The L4 application container: a root supervisor + a process
 *	registry + lifecycle plumbing.  Models OTP's `application`
 *	concept.  An xtc_app owns a loop (creating one if not given
 *	or borrowing one passed in), starts a top-level supervisor
 *	with the configured children, and exposes the registry that
 *	those children can use to find each other by name.
 *
 *	Typical usage:
 *
 *	    xtc_app_t *app;
 *	    xtc_app_opts_t opts = XTC_APP_OPTS_INIT;
 *	    xtc_app_create(&opts, &app);
 *	    xtc_app_start(app, child_specs, n_children);
 *	    xtc_app_run(app);              // blocks until app stops
 *	    xtc_app_destroy(app);
 */

#ifndef XTC_APP_H
#define XTC_APP_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_orc.h"
#include "xtc_reg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_app xtc_app_t;

typedef struct xtc_app_opts {
	size_t                size;    /* sizeof(xtc_app_opts_t) */
	const char           *name;    /* optional, for logs */
	xtc_loop_t           *loop;    /* optional; NULL = create one */
	int                   n_loops; /* >1 = own an N-loop executor and run
	                                * the root supervisor on loop 0 (the
	                                * other loops host children placed via
	                                * xtc_child_spec.loop, and any work the
	                                * children spawn via xtc_app_exec); 0/1
	                                * = single loop.  Ignored when `loop`
	                                * is supplied. */
	int                   no_tuning_check; /* 1 = skip the
	                                * __os_tuning_check() power/kernel-
	                                * tuning advisor probe xtc_app_start
	                                * runs by default */
	/* Root-supervisor settings, or NULL for XTC_SUP_OPTS_INIT.  A
	 * pointer, not an embedded struct: a sized struct embedded by value
	 * would move every field after it whenever it grew.  Read (copied)
	 * by xtc_app_create; need not outlive the call.  Its .exec is
	 * ignored -- the app owns its executor. */
	const xtc_sup_opts_t *sup;
} xtc_app_opts_t;

#define XTC_APP_OPTS_INIT { \
	.size = sizeof(xtc_app_opts_t), \
	.name = NULL, \
	.loop = NULL, \
	.n_loops = 1, \
	.no_tuning_check = 0, \
	.sup  = NULL \
}

/*
 * Graceful drain.
 *
 * xtc_app_shutdown(app, drain_ns, force_ns, report):
 *   1. sends XTC_APP_SHUTDOWN_MSG to every static child (the children
 *      passed to xtc_app_start) -- test for it with
 *      xtc_app_is_shutdown_msg.  It is never refused for a full mailbox:
 *      a child at its mailbox_cap still gets it (through 2.1.13 and
 *      v2026.12.04 such a child was not asked and was force-cancelled);
 *   2. waits up to drain_ns for each to finish on its own (return from
 *      its body, or exit);
 *   3. stops the supervisor (no more restarts) and force-cancels every
 *      child still there with xtc_exit_pid(pid, XTC_APP_SHUTDOWN_REASON);
 *   4. waits up to force_ns for each to LEAVE THE PROC TABLE -- the
 *      cleanup-complete signal (at-exit hooks and scope finalizers have
 *      returned), not the weaker "no longer alive";
 *   5. stops the app's loop/executor so xtc_app_run returns, and fills
 *      *report.
 * It ALWAYS returns within about drain_ns + force_ns (+ a few ms), even
 * if a child is masked forever: such a child is reported, not waited
 * for.  Returns XTC_OK when every child left the table, XTC_E_AGAIN when
 * at least one survived (report->survivor_mask), XTC_E_INVAL for a
 * NULL app, an app not inside xtc_app_run (nothing could drain), a
 * negative deadline, a report whose .size is too small, a second
 * shutdown, a call from one of the app's own supervised children, or a
 * call from ANY proc on a multi-loop app.  Call it from a plain thread
 * (single-loop: or a non-child proc).  Dynamic children
 * (xtc_sup_add_child) are not drained or reported: the supervisor stop
 * in step 3 kills them.
 *
 * CALLED FROM A PROC, the shutdown masks that proc (as xtc_mask_enter)
 * until it is done: a kill of the caller meanwhile is deferred, and
 * takes effect as the call ends, so the call then does not return
 * (*report is written first).  Through v2026.12.26 such a kill ended
 * the shutdown half way: the supervisor was never stopped, no second
 * shutdown was admitted, and xtc_app_run did not return.  A child that
 * waits for the calling proc to leave before it finishes cannot be
 * seen to drain, and is force-cancelled after drain_ns.  Call it from a
 * proc outside the supervision tree: a dynamic child, or a child of a
 * nested supervisor, is stopped in step 3, and the supervisor and the
 * shutdown then wait for each other until force_ns or the supervisor's
 * 5-second cleanup wait ends.
 *
 * MULTI-LOOP LIMIT: the supervisor stops the executor the moment it
 * exits (step 3), so a child force-cancelled on a multi-loop app may be
 * frozen before its cleanup completes; it is then reported as a
 * SURVIVOR (never falsely as forced) and the call still returns on time.
 * Children that drain cooperatively in step 2 are unaffected.
 *
 * DURING A GIVE-UP'S DRAIN (xtc_sup_opts_t.give_up_drain_ns) the root
 * supervisor has already asked the children once, with its own bound.
 * The shutdown takes that drain over: it asks the static children
 * again, and they get drain_ns from here, not what was left of the
 * supervisor's bound.  A give-up that comes after the shutdown began
 * is taken over likewise.  A dynamic child is not asked again; step 3
 * kills it.  The children of a nested supervisor (xtc_sup_child_main)
 * that is in a give-up drain of its own are not covered: it stops them
 * at its bound.
 *
 * PROCS THE APP DID NOT START ARE NOT DRAINED.  A proc spawned on the
 * app's loop or executor by a child or by the application (a request
 * proc, an xtc_svr outside the tree) is neither told nor killed by the
 * shutdown; one still there when xtc_app_destroy finalizes the loops is
 * freed without unwinding, so its scope finalizers, recovery records,
 * and xtc_proc_at_exit hooks do not run (xtc_loop_destroy, xtc_loop.h).
 * End those procs before the shutdown, from the child that owns them
 * when it takes XTC_APP_SHUTDOWN_MSG: wake or xtc_exit_pid_timeout each
 * and wait until it has left.
 */
#define XTC_APP_SHUTDOWN_MSG     "$xtc_shutdown"
#define XTC_APP_SHUTDOWN_REASON  1     /* force-cancel exit reason */

/*
 * Size-versioned: set .size = sizeof(xtc_app_drain_report_t)
 * before the call (XTC_APP_DRAIN_REPORT_INIT does).  The library writes
 * only the first .size bytes, so fields appended in a later minor release
 * are invisible to, and harmless for, a caller built against this one.
 */
typedef struct xtc_app_drain_report {
	size_t    size;           /* IN: sizeof(xtc_app_drain_report_t) */
	int       n_children;     /* static children at shutdown */
	int       n_drained;      /* finished on their own within drain_ns */
	int       n_forced;       /* force-cancelled, then left the table */
	int       n_survivors;    /* still in the proc table at return */
	uint64_t  forced_mask;    /* bit i = child i was forced (i < 64) */
	uint64_t  survivor_mask;  /* bit i = child i survived (i < 64) */
	int64_t   elapsed_ns;     /* time spent in the shutdown */
} xtc_app_drain_report_t;

#define XTC_APP_DRAIN_REPORT_INIT { .size = sizeof(xtc_app_drain_report_t) }

/*
 * PUBLIC: int        xtc_app_create __P((const xtc_app_opts_t *, xtc_app_t **));
 * PUBLIC: void       xtc_app_destroy __P((xtc_app_t *));
 * PUBLIC: int        xtc_app_start __P((xtc_app_t *, const xtc_child_spec_t *, int));
 * PUBLIC: int        xtc_app_run __P((xtc_app_t *));
 * PUBLIC: int        xtc_app_stop __P((xtc_app_t *));
 * PUBLIC: xtc_loop_t *xtc_app_loop __P((const xtc_app_t *));
 * PUBLIC: xtc_exec_t *xtc_app_exec __P((const xtc_app_t *));
 * PUBLIC: xtc_reg_t  *xtc_app_registry __P((const xtc_app_t *));
 * PUBLIC: xtc_supervisor_t *xtc_app_supervisor __P((const xtc_app_t *));
 * PUBLIC: int        xtc_app_shutdown __P((xtc_app_t *, int64_t, int64_t, xtc_app_drain_report_t *));
 * PUBLIC: int        xtc_app_drain_on_signal __P((xtc_app_t *, int64_t, int64_t, xtc_app_drain_report_t *));
 * PUBLIC: int        xtc_app_is_shutdown_msg __P((const void *, size_t));
 */

/* @context ANY */
XTC_API int        xtc_app_create(const xtc_app_opts_t *opts, xtc_app_t **out);

/* Free the app, its registry, and the loop or executor it owns.  Call it
 * once xtc_app_run has returned, or on an app that was never run (a
 * start whose next step failed).  A root supervisor that has not exited
 * by then (it never ran, or the app's loop was stopped under it) is
 * freed with the loop, like any proc still there, without a wait;
 * through v2026.12.26 the destroy waited 5 s for it and left it
 * allocated.  On a BORROWED loop (opts.loop) such a supervisor can still
 * run when the embedder next runs the loop: the destroy waits up to 5 s
 * for it to exit and, if it has not, leaves the app allocated.
 *
 * @context THREAD
 */
XTC_API void       xtc_app_destroy(xtc_app_t *app);

/* Start the root supervisor with `n_children` initial children, and the
 * registry's reaper (xtc_reg_reaper) on the app's loop.
 *
 * @context ANY
 */
XTC_API int        xtc_app_start(xtc_app_t *app,
                                 const xtc_child_spec_t *children,
                                 int n_children);

/* Run the loop until the root supervisor exits (xtc_app_stop, restart-
 * intensity give-up, a kill) or an xtc_app_shutdown completes.  Other
 * procs still parked on the app's loop do not keep it running.  On
 * return, xtc_app_destroy may be called.
 *
 * Returns XTC_OK when the app stopped; the first failure of a
 * wait_children start; and XTC_E_RESOURCE when the root supervisor gave
 * up, if opts.sup->give_up_drain_ns is set (xtc_orc.h: the children are
 * then asked to finish first, as xtc_app_shutdown asks them).  Without
 * that option a give-up kills the children at once and returns XTC_OK.
 * NB: a give-up is an exceeded restart intensity.  A root supervisor
 * that stops itself because a group restart could not finish kills its
 * children at once and the run returns XTC_OK, with the option or
 * without.
 *
 * @context THREAD
 */
XTC_API int        xtc_app_run(xtc_app_t *app);

/* Asynchronously request the app to stop (kicks the root sup).  NOT a
 * drain: the supervisor immediately xtc_exit_pid()s every child and
 * does not wait for their cleanup.  Use xtc_app_shutdown for that.
 *
 * @context ANY
 */
XTC_API int        xtc_app_stop(xtc_app_t *app);

/* Bounded graceful drain; see the block comment above.
 *
 * @context THREAD
 */
XTC_API int        xtc_app_shutdown(xtc_app_t *app, int64_t drain_ns,
                                    int64_t force_ns,
                                    xtc_app_drain_report_t *report);

/*
 * OPT-IN: drain the app on SIGTERM or SIGINT.  The library installs no
 * signal handler unless this is called.  The handler only write()s one
 * byte to a non-blocking self-pipe (async-signal-safe, nothing else); a
 * watcher proc on the app's loop waits on the pipe with xtc_proc_wait_fd
 * and runs xtc_app_shutdown(app, drain_ns, force_ns, report) there.
 * `report` (may be NULL) must stay valid until xtc_app_run returns; it
 * is filled before that.  Call after xtc_app_start, before xtc_app_run.
 * xtc_app_destroy restores the previous dispositions.  One app per
 * process at a time: a second call while one is armed returns
 * XTC_E_INVAL.
 *
 * Windows (2.7; XTC_E_NOSYS before): the triggers are Ctrl-C, Ctrl-Break,
 * a console close and a system shutdown (SetConsoleCtrlHandler), and the
 * C runtime's SIGTERM, which only raise() delivers; so any thread, e.g.,
 * a service's SERVICE_CONTROL_STOP handler, may start the drain with
 * raise(SIGTERM).  A logoff is not taken.  Windows ends the process
 * when the handler returns from a console close, or after 5 s: the
 * handler does not return, so drain_ns + force_ns and the program's own
 * teardown after xtc_app_run must fit in about 5 s for a close.
 *
 * @context ANY
 */
XTC_API int        xtc_app_drain_on_signal(xtc_app_t *app, int64_t drain_ns,
                                           int64_t force_ns,
                                           xtc_app_drain_report_t *report);

/* 1 if (msg, len) is the XTC_APP_SHUTDOWN_MSG drain request, else 0.
 * It sees bytes alone: a proc that also receives from a child process
 * (xtc_xproc_recv_from) checks the sender as well, since a child can send
 * the same bytes.
 *
 * @context ANY
 */
XTC_API int        xtc_app_is_shutdown_msg(const void *msg, size_t len);

/* @context ANY */
XTC_API xtc_loop_t *xtc_app_loop(const xtc_app_t *app);

/* The executor backing a multi-loop app (n_loops > 1), or NULL for a
 * single-loop app.  Children use it to spawn work across loops -- e.g.
 * a listener spawning a proc per connection round-robin.
 *
 * @context ANY
 */
XTC_API xtc_exec_t *xtc_app_exec(const xtc_app_t *app);

/* @context ANY */
XTC_API xtc_reg_t  *xtc_app_registry(const xtc_app_t *app);

/* The root supervisor (2.2), for xtc_sup_n_restarts,
 * xtc_sup_child_restarts (index = position in the xtc_app_start array),
 * xtc_sup_n_alive and xtc_sup_add_child.  NULL before xtc_app_start.
 * Borrowed: valid until xtc_app_destroy; do not xtc_sup_stop or
 * xtc_sup_join it (use xtc_app_stop / xtc_app_shutdown).
 *
 * @context ANY
 */
XTC_API xtc_supervisor_t *xtc_app_supervisor(const xtc_app_t *app);

#ifdef __cplusplus
}
#endif

#endif /* XTC_APP_H */
