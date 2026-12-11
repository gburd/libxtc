/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_inspect.h
 *	Live process introspection -- the programmatic form of the
 *	debugger's xtc-procs / xtc-loops, callable from a running program
 *	(an admin command, a metrics scraper, a TUI).  Modeled on
 *	Erlang's erlang:process_info/2 + the data observer renders.
 *
 *	Each call takes a best-effort snapshot under the per-loop slot
 *	locks: the proc set is consistent for the duration of the call,
 *	the per-proc counters are read under the mailbox lock, and the
 *	scheduler-owned run state is sampled (it may change the instant
 *	after).  Callbacks run AFTER all internal locks are released, so
 *	they may freely call back into the proc/loop APIs.
 *
 *	See docs/guide/debugging.md.
 */

#ifndef XTC_INSPECT_H
#define XTC_INSPECT_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"
#include "xtc_proc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Run state of a proc (mirrors the scheduler task state). */
typedef enum xtc_proc_run_state {
	XTC_PROC_SCHEDULED = 0,
	XTC_PROC_RUNNING   = 1,
	XTC_PROC_PARKED    = 2,
	XTC_PROC_DONE      = 3
} xtc_proc_run_state_t;

/* Why a PARKED proc is parked (XTC_PROC_PARK_NONE otherwise).  The
 * XTC_PARK_* spellings are deprecated aliases (docs/deprecations.md). */
typedef enum xtc_proc_park {
	XTC_PROC_PARK_NONE    = 0,
	XTC_PROC_PARK_FD      = 1,
	XTC_PROC_PARK_TIMER   = 2,
	XTC_PROC_PARK_MAILBOX = 3,
	XTC_PARK_NONE XTC_DEPRECATED_ENUM("use XTC_PROC_PARK_NONE") =
	    XTC_PROC_PARK_NONE,
	XTC_PARK_FD XTC_DEPRECATED_ENUM("use XTC_PROC_PARK_FD") =
	    XTC_PROC_PARK_FD,
	XTC_PARK_TIMER XTC_DEPRECATED_ENUM("use XTC_PROC_PARK_TIMER") =
	    XTC_PROC_PARK_TIMER,
	XTC_PARK_MAILBOX XTC_DEPRECATED_ENUM("use XTC_PROC_PARK_MAILBOX") =
	    XTC_PROC_PARK_MAILBOX
} xtc_proc_park_t;

/*
 * One proc's snapshot.  mbox_len is the live mailbox depth -- the
 * single most useful health signal in a message-passing system; a
 * large or growing value is the most common pathology.
 */
typedef struct xtc_proc_info {
	size_t    size;             /* sizeof(xtc_proc_info_t): XTC_PROC_INFO_INIT */
	xtc_pid_t pid;
	int       run_state;        /* enum xtc_proc_run_state */
	int       park_reason;      /* enum xtc_proc_park (valid if PARKED) */
	int       alive;
	int       kill_pending;
	/*
	 * A2 cancellation-mask state -- the "is it killable RIGHT NOW?"
	 * signal a supervisor needs to choose between wait, kill, and
	 * escalate.  kill_pending alone cannot distinguish "the fiber is
	 * unwinding" from "the fiber is wedged inside a critical section
	 * that defers the kill indefinitely"; these two do.
	 *
	 *   mask_depth > 0     the proc is inside xtc_uncancelable(), so an
	 *                      async kill will be DEFERRED, not acted on.
	 *   mask_deferred != 0 a kill was delivered and is latched, waiting
	 *                      for the mask to drop to 0.
	 *
	 * mask_depth > 0 with mask_deferred != 0 and no forward progress is
	 * the wedged-critical-section signature: xtc_exit_pid has already
	 * been observed and cannot fire.  A supervisor that sees it should
	 * escalate rather than wait, and MUST NOT assume a further
	 * xtc_exit_pid will help.  See xtc_exit_pid_timeout, which reports
	 * this as XTC_KILL_DEFERRED, and the "Killing a fiber that mutates
	 * shared state" section of xtc_proc(3).
	 *
	 * Both are sampled without synchronizing (like run_state): a
	 * best-effort snapshot, exact for a fiber that is not running.
	 */
	unsigned  mask_depth;
	int       mask_deferred;
	size_t    mbox_len;         /* current depth */
	size_t    mbox_peak;        /* high-water mark */
	size_t    mbox_cap;
	size_t    mbox_saved;       /* selective-receive save queue */
	uint64_t  mbox_recv_total;  /* messages ever accepted */
	uint64_t  mbox_drop_total;  /* messages ever rejected (full/dead) */
	size_t    stack_size;       /* fiber stack bytes (opts or default); 2.2 */
	/*
	 * 2.2 (check XTC_FIELD_OK before reading).  crit_depth is the
	 * xtc_proc_critical_enter nesting depth: a fault inside one is not
	 * contained.  A proc that stays at crit_depth > 0 is the wedge a
	 * watchdog looks for.  Sampled like mask_depth.  name is the
	 * xtc_proc_opts_t.name the proc was spawned with (an
	 * xtc_child_spec_t.name for a supervised child), label the last
	 * xtc_proc_set_label; both truncated and NUL-terminated, "" when
	 * unset.  A label being rewritten while it is read can come out as
	 * a mix of the two.
	 */
	unsigned crit_depth;
	char name[XTC_PROC_NAME_MAX];
	char label[XTC_PROC_LABEL_MAX];
} xtc_proc_info_t;

/* Set before xtc_proc_info(); the library writes at most .size bytes.  An
 * info handed to an xtc_inspect_proc_fn carries the LIBRARY's size: check
 * XTC_FIELD_OK(info, field) before reading a field newer than your oldest
 * supported library. */
#define XTC_PROC_INFO_INIT { .size = sizeof(xtc_proc_info_t) }

/*
 * Link/monitor topology is intentionally NOT in the live snapshot: a
 * proc mutates its own link/monitor lists without a lock, so walking
 * them from another thread would race.  Use the debugger (xtc-proc,
 * which runs against a stopped program) to inspect link/monitor
 * topology; the live API reports only fields that are safe to read
 * concurrently (mailbox counters under the mailbox lock, plus the
 * sampled run state).
 */

/* One loop's scheduler snapshot. */
typedef struct xtc_loop_info {
	size_t   size;              /* the LIBRARY's sizeof: see XTC_FIELD_OK */
	int loop_id;                /* the loop's id, as in its pids (2.2) */
	int      n_procs;           /* live procs homed on this loop */
	int      n_alive;           /* live tasks (procs + plain tasks) */
	uint64_t tasks_run;
	uint64_t steals;
	/*
	 * Handles xtc_timer_set returned that xtc_timer_detach has not taken
	 * back (2.4).  Each holds its timer's block until xtc_loop_destroy,
	 * so a number that only grows is a caller forgetting to detach.  Not
	 * an error on its own: a live timer's handle is legitimately held
	 * until it fires or is cancelled.
	 */
	int      timers_held;
} xtc_loop_info_t;

/* Enumeration callbacks: return 0 to continue, nonzero to stop early. */
typedef int (*xtc_inspect_proc_fn)(const xtc_proc_info_t *info, void *user);
typedef int (*xtc_inspect_loop_fn)(const xtc_loop_info_t *info, void *user);

/*
 * PUBLIC: int xtc_inspect_procs __P((xtc_inspect_proc_fn, void *));
 * PUBLIC: int xtc_inspect_loops __P((xtc_inspect_loop_fn, void *));
 * PUBLIC: int xtc_proc_info __P((xtc_pid_t, xtc_proc_info_t *));
 */

/* Invoke `cb` once per live proc (across all loops).  Returns the
 * number of procs visited, or a negative XTC_E_* on error.
 *
 * @context ANY
 */
XTC_API int xtc_inspect_procs(xtc_inspect_proc_fn cb, void *user);

/* Invoke `cb` once per registered loop.  Returns the loop count or a
 * negative XTC_E_*.
 *
 * @context ANY
 */
XTC_API int xtc_inspect_loops(xtc_inspect_loop_fn cb, void *user);

/* Snapshot one proc by pid into *out, writing at most out->size bytes.
 * XTC_OK on success, XTC_E_NOTFOUND if no live proc has that pid,
 * XTC_E_INVAL on a NULL out-pointer or an out->size of 0.
 *
 * @context ANY
 */
XTC_API int xtc_proc_info(xtc_pid_t pid, xtc_proc_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* XTC_INSPECT_H */
