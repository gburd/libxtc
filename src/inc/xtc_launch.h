/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_launch.h
 *	Bounded-time / cancellable work: xtc_launch (the libinger
 *	launch(f, timeout) model, reimplemented natively).
 *
 *	Run fn(arg) on a child fiber with a one-shot DEADLINE.  If fn
 *	finishes within the deadline, its return value is delivered; if it
 *	exceeds the deadline it is CANCELLED at the deadline (its recovery
 *	/ at-exit cleanup runs, so locks, fds, and memory contexts it
 *	registered are released -- no leak) and xtc_launch returns
 *	XTC_E_AGAIN.  This is the statement-timeout / bounded-untrusted-
 *	work primitive.
 *
 *	Precise-timeout on a RUNAWAY (a fn that never reaches a cooperative
 *	yield point) requires involuntary preemption to be enabled on the
 *	executor (xtc_exec_set_preempt + xtc_runtime_set_preempt_involuntary(1), on
 *	the arches where it is effective); otherwise a purely-uncooperative
 *	fn can only be cancelled once it next reaches a safe point.  A
 *	cooperating fn (one that yields, recvs, or does I/O) is bounded at
 *	its next such point regardless.
 *
 *	Composable: a launched fn may itself xtc_launch.  Must be called
 *	from a process (it parks the caller waiting on the child); off a
 *	process it returns XTC_E_INVAL.
 */

#ifndef XTC_LAUNCH_H
#define XTC_LAUNCH_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_base.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The launched function.  Runs on its own fiber; its intptr_t return is
 * delivered to the launcher on a clean finish. */
typedef intptr_t (*xtc_launch_fn)(void *arg);

/* The exit reason xtc_launch uses when it cancels a timed-out child, so
 * the child's DOWN is distinguishable from a fault. */
#define XTC_LAUNCH_CANCEL_REASON  0x4c43   /* 'LC' */

typedef struct xtc_launch_opts {
	size_t      size;        /* sizeof(xtc_launch_opts_t): XTC_LAUNCH_OPTS_INIT */
	const char *name;        /* child proc label (logs); may be NULL */
	size_t      mailbox_cap; /* child mailbox cap; 0 = default */
} xtc_launch_opts_t;

#define XTC_LAUNCH_OPTS_INIT { .size = sizeof(xtc_launch_opts_t) }

/*
 * Launch fn(arg) on `loop` and wait for it, cancelling it if the wait
 * runs out.  timeout_ns: XTC_FOREVER waits until fn finishes (a plain
 * awaited spawn), XTC_NOWAIT cancels it unless it has already finished,
 * a positive value bounds the wait.  A NULL `loop` means the loop
 * the caller is currently running on (the natural default when
 * launching from inside a fiber).  Blocks (parks) the caller until fn
 * finishes or the deadline fires.
 *
 * On a clean finish within the deadline: returns XTC_OK and, if result
 * != NULL, stores fn's return value.
 *
 * On deadline: cancels the child (xtc_exit_pid -> its recovery/at-exit
 * cleanup releases resources) and returns XTC_E_AGAIN (the runtime's
 * timeout/try-again code, as xtc_recv / xtc_svr_call use).
 *
 * On a fault inside fn (contained by the per-fiber recovery): returns
 * XTC_E_ABORTED.
 *
 * The bound is fixed at the call: mail the caller receives meanwhile does not
 * extend it, and stays in the caller's mailbox (xtc_launch takes only
 * its child's DOWN).  If the caller exits while it waits (it is killed,
 * or faults), the child is cancelled too.  Before 2.1.2 unrelated mail
 * was read and freed, each message restarted the timeout, and a killed
 * caller left the child running.
 *
 * Other returns: XTC_E_INVAL (bad args, or not called from a process),
 * XTC_E_RESOURCE (the caller's recovery registry is full),
 * XTC_E_NOMEM / spawn failure.
 *
 * PUBLIC: int xtc_launch __P((xtc_loop_t *, xtc_launch_fn, void *, int64_t, const xtc_launch_opts_t *, intptr_t *));
 *
 * @context PROC
 */
XTC_API int xtc_launch(xtc_loop_t *loop, xtc_launch_fn fn, void *arg,
                       int64_t timeout_ns, const xtc_launch_opts_t *opts,
                       intptr_t *result);

#ifdef __cplusplus
}
#endif

#endif /* XTC_LAUNCH_H */
