/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_proc.h
 *	Lightweight processes with mailboxes, selective receive,
 *	links, monitors, and explicit exit.  The supervisors of
 *	xtc_orc.h sit on top of these primitives.
 *
 *	A process is a coroutine with identity (xtc_pid_t) plus a
 *	mailbox.  Send is fire-and-forget; the message is copied into
 *	an envelope owned by the mailbox.  Receive is selective: the
 *	caller supplies a match function, and envelopes that don't
 *	match are kept in arrival order in a save queue and re-tested
 *	on the next receive.
 */

#ifndef XTC_PROC_H
#define XTC_PROC_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"
#include "xtc_log.h" /* xtc_logarg_t, for an xtc_pid_t in xtc_logf */
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_exec.h"   /* xtc_exec_class_t for xtc_proc_opts_t.sched_class */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Process identifier (16 bytes; 2.0).  Encodes the loop ID, a per-loop
 * slot index, and the slot's generation, so a stale pid (after a
 * process exits and its slot is reused) is recognisably stale on
 * lookup.  The loop ID is process-wide (2.2): every xtc_loop_create, on an
 * executor or standalone, takes the next id from 1, and an id is never
 * reused in the process, so a pid names one proc from any loop of any
 * executor, and a pid of a finalized loop names none.  (Through 2.1 it
 * was the executor slot + 1, 0 for a standalone loop, which two
 * executors or two standalone loops shared.)  The slot index is 32 bits
 * (a loop holds as many live procs as memory and the xtc_res caps
 * allow), and the generation is 64 bits per slot, so it never wraps: a
 * pid held across any number of reuses of its slot never names the new
 * occupant.  Compare with xtc_pid_eq, not memcmp (padding-free today,
 * but that is not part of the contract).
 */
typedef struct xtc_pid {
	uint32_t loop_id;   /* the loop's process-wide id, 1.. (0: NONE) */
	uint32_t local_id;  /* slot in the loop's proc table */
	uint64_t gen;       /* slot generation, 1.. (0 only in XTC_PID_NONE) */
} xtc_pid_t;

#define XTC_PID_NONE ((xtc_pid_t){0, 0, 0})

/*
 * The loop_id of a plain thread's identity (xtc_thread_register, 2.2).
 * No loop has this id (xtc_loop_create stops below it), so such a pid
 * reaches no proc: it only names the sender of that thread's messages
 * and trace events.
 */
#define XTC_LOOP_FOREIGN 0xFFFFFFFEu

/* The bounds of a proc's name and label as introspection reports them
 * (xtc_proc_info_t), NUL included: longer strings are truncated. */
#define XTC_PROC_NAME_MAX  32
#define XTC_PROC_LABEL_MAX 64

static inline int
xtc_pid_eq(xtc_pid_t a, xtc_pid_t b)
{
	return a.loop_id == b.loop_id &&
	       a.local_id == b.local_id &&
	       a.gen == b.gen;
}

static inline int
xtc_pid_is_none(xtc_pid_t p)
{
	return p.loop_id == 0 && p.local_id == 0 && p.gen == 0;
}

/* An xtc_pid_t as an xtc_logf argument: {} prints <loop_id.local_id.gen>.
 * xtc_log.h is included above, so this hook replaces its empty one. */
#ifndef __cplusplus
static inline xtc_logarg_t
xtc__logarg_pid(xtc_pid_t p)
{
	xtc_logarg_t a;

	a.kind = XTC_LOGARG_PID;
	a.size = (int)sizeof p;
	a.v.pid.loop_id = p.loop_id;
	a.v.pid.local_id = p.local_id;
	a.v.pid.gen = p.gen;
	return a;
}
#undef XTC__LOGARG_PID
#define XTC__LOGARG_PID xtc_pid_t: xtc__logarg_pid,
#endif

/*
 * A pid published from one thread and read on others.  A 16-byte pid
 * does not fit one lock-free atomic word (C11 _Atomic of 16 bytes is a
 * libatomic call, and MSVC C has none), so this is a seqlock: a reader
 * never sees a torn pid.  Initialize with XTC_ATOMIC_PID_INIT (or zero
 * memory: it then holds XTC_PID_NONE).  Stores from several threads are
 * safe (they serialize on the sequence word); a load spins only while a
 * store is in progress.  The fields are private.
 */
typedef struct xtc_atomic_pid {
	uint64_t seq_;
	uint64_t w_[2];
} xtc_atomic_pid_t;
#define XTC_ATOMIC_PID_INIT { 0, { 0, 0 } }

/*
 * Match callback for selective receive.  Inspects an envelope's
 * data + size and returns:
 *   1  -> consume this envelope (the receive call returns it)
 *   0  -> skip; envelope stays in the save queue for the next receive
 */
typedef int (*xtc_match_fn)(const void *data, size_t size, void *user_data);

/*
 * Process entry function.  The proc runs as a coroutine and the
 * function returns nothing; exit happens by returning from the entry,
 * by calling xtc_exit_self, or by being killed (xtc_exit_pid, a link).
 */
typedef void (*xtc_proc_fn)(void *arg);

/*
 * Destructor of an owned message nobody took (2.8): xtc_send_owned_dtor
 * and xtc_svr_cast_dtor call it with the buffer and the cookie they were
 * given, and it owns the buffer from then on.
 */
typedef void (*xtc_msg_dtor_fn)(void *buf, void *ud);

typedef struct xtc_proc_opts {
	size_t      size;          /* sizeof(xtc_proc_opts_t): XTC_PROC_OPTS_INIT */
	const char *name;          /* optional: xtc_proc_info, xtc_dump and
	                            * the tail SPAWN event show it (copied,
	                            * up to XTC_PROC_NAME_MAX - 1 bytes) */
	size_t      mailbox_cap;   /* 0 = default */
	/* Mailbox watermark: when an accepted message brings the depth to
	 * this percent of mailbox_cap (1..100; 0 = disabled), the callback
	 * fires once on the rising edge, so the app can shed load before
	 * the hard cap rejects with XTC_E_AGAIN.  The callback runs on the
	 * sender's thread, outside the mailbox lock; keep it cheap and do
	 * not block. */
	int         mailbox_watermark_pct;
	/*
	 * Work-stealing: 0 (default) pins the proc's coroutine to its
	 * spawn loop.  1 makes the coroutine work-stealable: an idle loop
	 * may steal it (only while parked/scheduled, never mid-instruction)
	 * to rebalance runnable work across a multi-loop executor.  The
	 * proc's identity (pid), supervision (links/monitors/DOWN), recovery
	 * frame, and mailbox are unaffected -- only the carrier loop can
	 * change, and only at a yield point.  See xtc_proc(3) MIGRATION.
	 */
	int         migratable;
	void      (*mailbox_watermark_fn)(xtc_pid_t self, size_t depth,
	                                  size_t cap, void *user);
	void       *mailbox_watermark_user;
	/*
	 * L1 proportional-share scheduler: place this proc's task in a
	 * scheduling CLASS created with xtc_exec_class_create.  NULL (the
	 * default) is the implicit plain-FIFO class -- zero overhead.  A
	 * non-NULL handle weights the proc's CPU share against the other
	 * classes on its loop.  INSPIRED BY Glommio.
	 */
	xtc_exec_class_t sched_class;
	/*
	 * This proc's fiber stack in bytes; 0 (the default) is the
	 * process-wide xtc_runtime_get_stack_size().  Validated and rounded like
	 * xtc_runtime_set_stack_size: below 16 KiB the spawn fails with
	 * XTC_E_INVAL; otherwise rounded up to a whole page.  A stack of a
	 * non-default size is mapped for the proc and unmapped at its exit,
	 * never recycled.  2.2.
	 */
	size_t      stack_size;
} xtc_proc_opts_t;

/* All defaults.  Add fields with a designated initializer that sets .size
 * too: { .size = sizeof(xtc_proc_opts_t), .name = "w" }.  A NULL opts
 * pointer also means all defaults. */
#define XTC_PROC_OPTS_INIT { .size = sizeof(xtc_proc_opts_t) }

/* Mailbox statistics snapshot (see xtc_proc_mailbox_stats). */
typedef struct xtc_mailbox_stats {
	size_t   size;         /* sizeof(xtc_mailbox_stats_t): XTC_MAILBOX_STATS_INIT */
	size_t   depth;        /* messages currently in the mailbox */
	size_t   saved;        /* messages held in the selective-receive
	                        * save queue (inspected, not yet matched) */
	size_t   peak;         /* high-water mailbox depth ever reached */
	size_t   cap;          /* capacity bound on depth + saved (0 = none) */
	uint64_t recv_total;   /* messages accepted over the proc's life */
	uint64_t drop_total;   /* messages rejected (full / dead) */
} xtc_mailbox_stats_t;

#define XTC_MAILBOX_STATS_INIT { .size = sizeof(xtc_mailbox_stats_t) }

/*
 * PUBLIC: int       xtc_proc_spawn __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *));
 * PUBLIC: int       xtc_proc_spawn_link __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *));
 * PUBLIC: int       xtc_proc_spawn_monitor __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *, uint64_t *));
 * PUBLIC: xtc_pid_t xtc_self __P((void));
 * PUBLIC: xtc_loop_t *xtc_proc_loop __P((void));
 * PUBLIC: xtc_pid_t xtc_atomic_pid_load __P((const xtc_atomic_pid_t *));
 * PUBLIC: void      xtc_atomic_pid_store __P((xtc_atomic_pid_t *, xtc_pid_t));
 * PUBLIC: int   xtc_proc_set_userdata __P((void *));
 * PUBLIC: void *xtc_proc_userdata __P((void));
 * PUBLIC: int   xtc_proc_set_class __P((xtc_exec_class_t));
 * PUBLIC: int   xtc_proc_set_label __P((const char *));
 * PUBLIC: int   xtc_thread_register __P((const char *, xtc_pid_t *));
 * PUBLIC: int       xtc_send __P((xtc_pid_t, const void *, size_t));
 * PUBLIC: int       xtc_send_owned __P((xtc_pid_t, void *, size_t));
 * PUBLIC: int       xtc_send_owned_dtor __P((xtc_pid_t, void *, size_t, xtc_msg_dtor_fn, void *));
 * PUBLIC: int       xtc_recv __P((void **, size_t *, int64_t));
 * PUBLIC: int       xtc_recv_match __P((xtc_match_fn, void *, void **, size_t *, int64_t));
 * PUBLIC: int       xtc_recv_correlate __P((const void *, size_t, int, xtc_msg_t *, int *, int64_t));
 * PUBLIC: int       xtc_recv_mark __P((uint64_t *));
 * PUBLIC: int       xtc_recv_match_info __P((uint64_t, xtc_match_info_fn, void *, void **, size_t *, xtc_msg_info_t *, int64_t));
 * PUBLIC: int       xtc_proc_wait_fd __P((int, uint32_t, int64_t, uint32_t *));
 * PUBLIC: int       xtc_proc_sleep __P((int64_t));
 * PUBLIC: int       xtc_exit_self __P((int));
 * PUBLIC: int       xtc_exit_pid __P((xtc_pid_t, int));
 * PUBLIC: int       xtc_exit_pid_timeout __P((xtc_pid_t, int, int64_t, int *));
 * PUBLIC: int       xtc_proc_wake __P((xtc_pid_t));
 * PUBLIC: int       xtc_link __P((xtc_pid_t));
 * PUBLIC: int       xtc_unlink __P((xtc_pid_t));
 * PUBLIC: int       xtc_proc_trap_exit __P((int));
 * PUBLIC: int       xtc_monitor __P((xtc_pid_t, uint64_t *));
 * PUBLIC: int       xtc_demonitor __P((uint64_t, int));
 * PUBLIC: int       xtc_send_wait __P((xtc_pid_t, const void *, size_t, int64_t));
 * PUBLIC: int       xtc_send_notify __P((xtc_pid_t, uint64_t *));
 * PUBLIC: int       xtc_room_decode __P((const void *, size_t, xtc_room_info_t *));
 */

/* @context ANY */
XTC_API int       xtc_proc_spawn(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
                                  const xtc_proc_opts_t *opts, xtc_pid_t *out_pid);

/*
 * Atomic spawn + link / spawn + monitor (Erlang spawn_link /
 * spawn_monitor).  Identical to xtc_proc_spawn, but the parent<->child
 * relationship is established BEFORE the child is made runnable, so
 * there is no window in which the child exists but is not yet
 * linked/monitored -- even if the child runs and exits immediately,
 * its EXIT/DOWN is delivered (no XTC_DOWN_NOPROC race that a
 * spawn-then-link/monitor idiom can hit).  The CALLER MUST be a
 * process (xtc_self() != NONE); returns XTC_E_STATE otherwise.
 *
 * _link:    bidirectional fate, exactly like calling xtc_link(child)
 *           the instant the child is born -- an abnormal exit on either
 *           side kills the other, or delivers it an EXIT message if it
 *           traps exits (see xtc_link / xtc_proc_trap_exit).
 * _monitor: unidirectional; the caller receives a DOWN (with *out_ref
 *           as the monitor reference) when the child exits, exactly
 *           like xtc_monitor(child).
 *
 * @context PROC
 */
XTC_API int       xtc_proc_spawn_link(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
                                  const xtc_proc_opts_t *opts, xtc_pid_t *out_pid);
XTC_API int       xtc_proc_spawn_monitor(xtc_loop_t *loop, xtc_proc_fn fn,
                                  void *arg, const xtc_proc_opts_t *opts,
                                  xtc_pid_t *out_pid, uint64_t *out_ref);

/* From inside a process, return its pid; from outside, returns NONE. */
/*
 * Asynchronous cross-process exit signal.  Sets a kill flag on the
 * target proc; the target raises the exit at its next yield/recv
 * point with the supplied reason.  Idempotent (first call wins).
 * Returns XTC_E_INVAL if the target is unknown or already dead.
 *
 * @context ANY
 */
XTC_API int xtc_exit_pid(xtc_pid_t target, int reason);

/*
 * Kill-delivery outcome, reported by xtc_exit_pid_timeout.
 *
 * xtc_exit_pid is FIRE-AND-FORGET: it returns XTC_OK once the flag is
 * set, which says nothing about whether the target ever acted on it.
 * That is fine for a cooperative sibling, but it leaves a supervisor
 * unable to distinguish the two cases it most needs to tell apart --
 * "the fiber is unwinding" from "the fiber is wedged inside an
 * xtc_uncancelable() region, where the kill is deferred with no bound
 * and will never fire."  Guessing after a fixed timeout is the only
 * option today; these statuses replace the guess with an answer.
 */
typedef enum xtc_kill_status {
	/* The target is no longer ALIVE: it observed the kill and left its
	 * body, or it was already dead (a pid that was never issued is
	 * XTC_E_INVAL, not DELIVERED).  NOT proof that at-exit
	 * hooks finished, that the stack was reclaimed, or even that THIS
	 * request's reason was the one delivered -- see the long note on
	 * xtc_exit_pid_timeout below before using this to release a
	 * shared resource or start a replacement. */
	XTC_KILL_DELIVERED = 0,
	/* Still masked when the deadline expired: the kill is LATCHED and
	 * will fire if the mask ever drops -- but the fiber is inside a
	 * critical section and is not obliged to leave it.  A supervisor
	 * should treat this as "wedged, escalate", NOT "try again": a
	 * second xtc_exit_pid is a no-op (first call wins).  Escalation
	 * means taking down a larger unit -- see the "Killing a fiber that
	 * mutates shared state" section of xtc_proc(3). */
	XTC_KILL_DEFERRED  = 1,
	/* Reported as soon as a nonzero mask depth with a latched kill is
	 * OBSERVED, which can be well before the supplied deadline -- so
	 * DEFERRED is not evidence that the full timeout elapsed, and a
	 * brief mask (any xtc_uncancelable / xtc_mask_enter region) is not
	 * by itself evidence of a wedge.  Sample mask_depth /
	 * mask_deferred over time (xtc_proc_info) to tell a transient mask
	 * from a stuck one. */
	/* Not masked, but still alive at the deadline: it simply has not
	 * reached a yield/recv point yet (a CPU-bound loop with no yield,
	 * or a park that outlives the deadline).  Usually means "wait
	 * longer"; a fiber that never yields will never be killable.
	 * NOT proof the target is unmasked for the whole interval: a fiber
	 * that is masked but has not yet OBSERVED the kill can land here
	 * too.  And when the caller is itself a fiber on a starved loop,
	 * this deadline is an observation budget, not a wall-clock bound --
	 * call from a plain thread if you need the latter. */
	XTC_KILL_TIMEOUT   = 2
} xtc_kill_status_t;

/*
 * xtc_exit_pid with a bounded wait and a REPORT of what happened (2.8;
 * through 2.7 it was xtc_exit_pid_deadline, a name that said deadline
 * for a relative timeout).
 *
 * Identical to xtc_exit_pid (same idempotent flag, same reason
 * encoding), but waits for the target to act, then writes one of the
 * enum xtc_kill_status values to *out_status (out_status may be NULL
 * if only the wait is wanted).  timeout_ns: XTC_FOREVER waits until
 * the kill lands or is deferred, XTC_NOWAIT checks once and reports at
 * once, a positive value bounds the wait.
 * The CALLER MUST NOT be the target (killing yourself is
 * xtc_exit_self); returns XTC_E_INVAL for that, for XTC_PID_NONE, and
 * for an unknown pid.  A target that is already dead reports
 * XTC_KILL_DELIVERED with XTC_OK.
 *
 * Callable from a fiber or a plain thread.  On a fiber the wait yields
 * (xtc_proc_sleep); off one it sleeps the OS thread, so a supervisor
 * thread can use it directly.  Returns XTC_OK whenever a status was
 * determined -- the STATUS, not the return code, says whether the kill
 * landed.
 *
 * IMPORTANT -- WHAT XTC_KILL_DELIVERED DOES *NOT* PROVE.  It means the
 * target is no longer ALIVE, i.e. it observed the kill and left its
 * body.  It is NOT proof that the proc's at-exit hooks and scope
 * finalizers have COMPLETED, and it is NOT proof that the runtime has
 * reclaimed the proc's task/fiber stack.
 *
 * Why: the exit path clears `alive` BEFORE it runs the at-exit list
 * (see proc_exit in src/ptc/proc.c), and this call reports DELIVERED as
 * soon as the pid no longer resolves to a live proc.  A hook that parks
 * -- on a lock, an fd, a mailbox -- therefore leaves cleanup IN
 * PROGRESS while this function already returned DELIVERED.  An earlier
 * version of this comment said DELIVERED meant the hooks had run; that
 * was stronger than the implementation and is corrected here.
 *
 * So do NOT use DELIVERED as the signal to release, reset, or hand a
 * shared resource to a replacement -- that is exactly the overlap it
 * cannot rule out.  The library itself does not rely on `!alive` for
 * that purpose: arena-group discard waits for the pid to leave the proc
 * TABLE (see src/ptc/mctx.c), which happens only after the at-exit list
 * has returned.  Use that same stronger condition when you need
 * cleanup-complete, not merely kill-accepted.
 *
 * DELIVERED is also returned for a target that was already dead (still
 * unwinding, or long gone), so it cannot distinguish "this request's
 * reason was delivered" from "it had already died of something else".
 * Treat it as "not running any more", nothing more.  A pid this
 * runtime never issued is XTC_E_INVAL, exactly as for xtc_exit_pid;
 * releases before 1.50 reported XTC_OK + DELIVERED for it, and
 * XTC_E_INVAL for a target that was still running its at-exit hooks.
 * A pid whose loop has since been finalized cannot be told from one
 * never issued, and is XTC_E_INVAL too.
 *
 * Nor does it mean shared state the fiber was mutating is consistent:
 * releasing a lock does not undo a half-finished mutation.  If a fiber
 * can be killed mid-mutation of state other fibers keep using, an async
 * kill is the wrong tool -- see xtc_proc(3).
 *
 * @context FIBER
 */
XTC_API int xtc_exit_pid_timeout(xtc_pid_t target, int reason,
                                 int64_t timeout_ns, int *out_status);

/*
 * Resume a process parked in xtc_proc_wait_fd / xtc_recv, from ANY OS
 * thread (including a thread libxtc does not manage).  The explicit
 * "poke the target loop" primitive: after a foreign thread makes a
 * watched condition true (writes a self-pipe an fd-park watches, sets
 * an embedder latch, completes an async read), xtc_proc_wake(pid)
 * nudges the target loop out of its I/O wait so the parked proc
 * re-checks its condition.  It delivers no message; the woken proc just
 * re-evaluates, so a spurious wake is always safe.
 *
 * A target that has NOT parked yet gets a STORED wake (2.5), consumed
 * by its next xtc_recv or xtc_proc_wait_fd: so a wake landing between
 * the target's condition check and its park is kept, not lost, and this
 * call is usable by a waker that cannot know which side of that window
 * it is on.  N wakes before one park coalesce into one.  The two park
 * points consume it differently, because their conditions differ:
 * xtc_proc_wait_fd RETURNS AT ONCE with XTC_WAIT_WAKE in *out_revents
 * (its condition is the caller's to re-check), while xtc_recv clears it
 * and keeps waiting (its condition IS the mailbox, which it re-checks
 * under the lock that would park it, so the wake is already answered;
 * it never returns a message or an error for one).  Through 2.4 nothing
 * was stored and such a wake was dropped.
 *
 * NB: any libxtc call that may park can use up a stored wake without
 * reporting it (xtc_net_recv_frame waits for its socket inside, takes
 * the wake, and goes on waiting); only an xtc_proc_wait_fd that returns
 * XTC_OK reports the one it used.  So check the condition after the last
 * such call, directly before the wait.
 *
 * Returns XTC_OK (including when the target is already runnable or
 * gone), XTC_E_INVAL for XTC_PID_NONE.
 *
 * @context ANY
 */
XTC_API int xtc_proc_wake(xtc_pid_t target);

/* @context ANY */
XTC_API xtc_pid_t xtc_self(void);

/*
 * The loop the calling fiber runs on (2.8): a proc's or a coroutine's,
 * so a fiber whose loop someone else created (the root of
 * xtc_xproc_child_main, a coroutine of xtc_exec_async) can spawn beside
 * itself.  NULL off a fiber: a plain thread, or a loop callback that is
 * not a fiber.  A migratable proc (xtc_proc_opts_t.migratable) can be
 * moved to another loop at any yield, so for one the answer holds until
 * its next yield; a pinned proc, the default, always gets its own loop.
 *
 * @context ANY
 */
XTC_API xtc_loop_t *xtc_proc_loop(void);

/* Load / store an xtc_atomic_pid_t (see above).  At least acquire /
 * release (what the storing thread wrote before the store is visible to
 * a thread whose load returned that pid), and both take part in the
 * single seq_cst total order, like an atomic_store / atomic_load.
 *
 * @context ANY
 */
XTC_API xtc_pid_t xtc_atomic_pid_load(const xtc_atomic_pid_t *a);
XTC_API void      xtc_atomic_pid_store(xtc_atomic_pid_t *a, xtc_pid_t p);

/*
 * Per-proc opaque consumer pointer, on the CALLING proc.
 *
 * xtc_proc_set_userdata stores an opaque `void *` on the calling proc
 * (NULL by default); xtc_proc_userdata reads it back.  The pointer
 * belongs to the proc, not the loop or OS thread, so it SURVIVES
 * work-stealing migration -- a migratable proc
 * (xtc_proc_opts_t.migratable) that resumes on a different loop still
 * reads its own value.  This is the supported way to associate
 * per-proc consumer state that must track the running proc across a
 * carrier change (keyed implicitly by xtc_self()).
 *
 * O(1), allocation-free, lock-free: a plain field access on the
 * calling proc, which is running on this thread by definition.  The
 * runtime never dereferences or frees the pointer -- the consumer owns
 * whatever it points to (the same lifetime contract as
 * xtc_proc_at_exit's arg); it is simply dropped when the proc exits.
 *
 * xtc_proc_set_userdata returns XTC_OK, or XTC_E_STATE when called off
 * a proc (xtc_self() == XTC_PID_NONE).  xtc_proc_userdata returns NULL
 * off a proc.
 *
 * @context PROC
 */
XTC_API int   xtc_proc_set_userdata(void *ud);

/*
 * Label the CALLING proc with what it is serving now ("chatcmpl-abc123"),
 * shown wherever its name is: xtc_proc_info_t.label, xtc_dump, and an
 * XTC_TAIL_LABEL tail event.  Copied, up to XTC_PROC_LABEL_MAX - 1
 * bytes; NULL or "" clears it.  Set it as often as you like.  XTC_OK, or
 * XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int   xtc_proc_set_label(const char *label);

/*
 * Give the calling plain thread (not a proc: one with no loop, such as
 * a device worker) an identity: a pseudo-pid {XTC_LOOP_FOREIGN, n, 1}
 * in *out_pid (out_pid may be NULL).  From then on the thread's
 * xtc_send carries it as the sender (an xtc_trace SEND/RECV peer, the
 * tail's records), and xtc_tail_app records it as the pid, so the hop
 * from that thread joins the traces.  `name` goes to the tail as a SPAWN
 * of that pid, and a dial9 dump names the thread until it exits (see
 * xtc_tail_dump_dial9).  The pid reaches no proc: a send to it fails with
 * XTC_E_INVAL.  xtc_self() stays XTC_PID_NONE on the thread.  Calling it
 * again returns the same pid.  XTC_OK, XTC_E_STATE on a proc, or
 * XTC_E_RESOURCE after 2^32 registrations.
 *
 * @context THREAD
 * @context PROC xtc_proc_userdata
 */
XTC_API int   xtc_thread_register(const char *name, xtc_pid_t *out_pid);
XTC_API void *xtc_proc_userdata(void);

/*
 * L1 proportional-share scheduler: place the CALLING proc's task in the
 * scheduling class `cls` (created with xtc_exec_class_create on the
 * proc's loop).  The runtime-side equivalent of setting
 * xtc_proc_opts_t.sched_class at spawn, but callable from inside a
 * running proc so a proc can reclassify itself.  Returns XTC_OK,
 * XTC_E_STATE called off a proc, or XTC_E_INVAL with a handle that is
 * not on the calling proc's loop.  INSPIRED BY Glommio's task-queue placement.
 *
 * @context PROC
 */
XTC_API int   xtc_proc_set_class(xtc_exec_class_t cls);

/*
 * Send a message.  Copies `size` bytes from `data` (once: into a pooled
 * envelope up to 256 bytes, else into a buffer the receiver is then handed
 * without a second copy); the caller retains ownership of `data`.  To send
 * without any copy, build the message in an xtc_malloc'd buffer and use
 * xtc_send_owned below.  Returns:
 *   XTC_OK            queued successfully
 *   XTC_E_INVAL       NULL data with non-zero size, or stale/unknown pid
 *   XTC_E_AGAIN       target mailbox at capacity
 *   XTC_E_RESOURCE    global slot cap (XTC_RES_CHAN_SLOTS) hit
 *
 * BACKPRESSURE CONTRACT -- read this.  Mailboxes are bounded (the
 * cap is xtc_proc_opts_t.mailbox_cap, default 4096).  This is
 * deliberate: an unbounded mailbox is how an actor system OOMs when
 * a fast sender outruns a slow receiver (the classic unbounded-mailbox failure).
 * The price is that send can fail with XTC_E_AGAIN when the target
 * is full, and a dropped XTC_E_AGAIN is a SILENT MESSAGE LOSS.
 *
 * Senders MUST check the return value and decide a policy:
 *   - retry later (re-arm on a timer, or yield and resend),
 *   - shed load (drop the message and account it),
 *   - apply end-to-end flow control (e.g. stop reading the upstream
 *     socket until the target drains -- see examples/07_kaka for a
 *     credit-based scheme), or
 *   - treat it as fatal for a must-deliver path.
 * Ignoring the return is a bug, not a shortcut.
 *
 * ADMISSION: which messages the cap can refuse (2.8).
 *
 *   refused at the cap (XTC_E_AGAIN to the sender):
 *     xtc_send, xtc_send_owned, xtc_send_owned_dtor; and the requests
 *     the library carries for a caller, refused back to that caller:
 *     xtc_svr_call/_cast, xtc_fsm_call/_cast, xtc_sup_add_child, each
 *     xtc_pg_send member, the frames an xtc_xproc relay forwards
 *   never refused for a full mailbox (bounded by protocol instead):
 *     DOWN, link EXIT          one per link or monitor   XTC_MSG_SYS
 *     ROOM notice              one per xtc_send_notify   XTC_MSG_SYS
 *     start acknowledgement    one per start             XTC_MSG_SYS
 *     xproc incarnation start  one per incarnation       XTC_MSG_SYS
 *     xproc end notice         one per child             XTC_MSG_SYS
 *     svr/fsm/add_child reply  one per call
 *     app/supervisor drain     one per child per shutdown
 *     svr/fsm/sup stop kick    one per stop
 *     reaper enrolment         one per monitored entry
 *
 * Only a dead receiver, or an allocation failure, loses a message of the
 * second group.  Through 2.7 the drain request, the stop kicks and the
 * reaper enrolment were capped like an application's send.
 *
 * DELIVERY: the order and loss contract (2.8; Erlang's, per pair).
 *   1. Messages from one sender to one receiver are queued in the order
 *      sent.  A sender is a proc, named by its pid, wherever it runs (a
 *      migratable proc that moves to another loop between two sends is
 *      still one sender), or a plain thread, each thread one sender
 *      whether or not it called xtc_thread_register.  A message the
 *      library sends counts as sent by the proc whose action caused it:
 *      a DOWN or link EXIT by the proc that died, a reply by the server.
 *   2. A proc's DOWN and link EXIT reach each watcher after every message
 *      that proc sent that watcher.
 *   3. There is no order across senders, not even a causal one: if A
 *      sends to C and then to B, and B forwards to C, C may get B's first.
 *   4. In-process delivery is at most once.  A send that returned XTC_OK
 *      is delivered unless the receiver dies first; its payload is then
 *      freed, or its xtc_send_owned_dtor destructor runs.  A refused send
 *      (XTC_E_AGAIN) leaves a gap in the pair's sequence, not a reorder.
 * The order is of arrival in the mailbox: xtc_recv takes the oldest
 * message, xtc_recv_match the oldest that matches, so a selective
 * receiver may take a pair's messages out of order on purpose.  The
 * simulator keeps 1 and 2: xtc_sim_net_latency_enable delays a cross-loop
 * message by a seeded latency, but never past a later one of the same
 * pair.  Through 2.7 it could reorder a pair, and a DOWN could overtake
 * the dead proc's last message.
 *
 * ALIGNMENT (2.8).  On a 64-bit target every payload a receiver is
 * handed, and every payload a match predicate is shown, starts at an
 * address aligned for any fundamental type (max_align_t, as xtc_malloc
 * blocks are), whatever address the sender copied it from: a receiver
 * may read `*(const int64_t *)msg` or a long double straight from it.
 * The library's own frames keep that for the payload they hand a
 * callback (xtc_svr's handle_call and handle_cast, xtc_fsm's event, the
 * op xtc_lrlock replays into apply_fn).  Through 2.7 those frames put it
 * at an odd offset, and a predicate saw a small payload at 8 (mod 16).
 * A type stricter than max_align_t is never guaranteed: copy it out.
 *
 * WAKE GUARANTEE.  A successful send WAKES a receiver parked in
 * xtc_recv / xtc_recv_match / xtc_proc_wait_fd, and this holds from ANY
 * thread -- fiber-to-fiber, cross-loop, and from a plain OS thread that
 * libxtc knows nothing about (no loop, no proc identity, so the
 * envelope's `from` is XTC_PID_NONE).  There is no weaker cross-thread
 * mode: the receiver arms its waker under the same mailbox lock that
 * observed the mailbox empty, so a delivery either finds the waker armed
 * and fires it, or lands before the receiver commits to parking and the
 * receiver sees the message on its own re-check.  A cross-thread wake
 * posts to the target loop's inbox and pings its I/O backend, so a loop
 * blocked in epoll_wait / io_uring / kqueue / IOCP returns and
 * re-polls.  If a send returns XTC_OK and the target then stays parked
 * with a non-empty mailbox, that is a libxtc bug -- report it.
 *
 * A parked receiver is therefore never left holding an undelivered
 * message, but note what the guarantee does NOT promise: it says the
 * receiver is made runnable, not that it runs before the sender
 * continues.  Send is asynchronous and never blocks waiting for a
 * receive.
 *
 * @context ANY
 */
XTC_API int       xtc_send(xtc_pid_t to, const void *data, size_t size);

/*
 * Send a message WITHOUT copying it: move `buf` itself into the target's
 * mailbox.  `buf` must come from libxtc's allocator (xtc_malloc /
 * xtc_calloc / xtc_realloc, or a buffer libxtc handed you to free with
 * xtc_free, e.g. one from xtc_recv); the receiver gets the same pointer
 * from xtc_recv / xtc_recv_match / xtc_recv_correlate and frees it with
 * xtc_free.  Zero copies end to end, at any size, same-loop or
 * cross-thread.
 *
 * OWNERSHIP: on XTC_OK the buffer belongs to the library (and then to
 * the receiver); the caller must not touch it again.  On ANY error the
 * caller still owns it, unchanged, and must free or retry it -- the same
 * XTC_E_AGAIN backpressure contract as xtc_send.  buf == NULL is allowed
 * only with size == 0 (an empty message).
 *
 * Returns the same codes as xtc_send.  Unlike xtc_send it never returns
 * XTC_E_NOMEM for the payload (there is nothing to allocate but the
 * fixed-size envelope header, which may still fail).
 *
 * @context ANY
 */
XTC_API int       xtc_send_owned(xtc_pid_t to, void *buf, size_t size);

/*
 * xtc_send_owned, and tell me if nobody ever takes it (2.8, davros report
 * 42).  As xtc_send_owned, `buf` must come from libxtc's allocator, and
 * on ANY error the caller still owns it and dtor is NOT called.  On
 * XTC_OK, a receiver that takes the message (xtc_recv and friends) gets
 * buf as usual and dtor never runs.  If instead libxtc frees the message
 * untaken -- the target exits with it in its mailbox or save queue, its
 * loop is finalized with the message queued or (under the simulator) in
 * flight, a delayed delivery finds the target gone -- it calls
 * dtor(buf, ud) in place of freeing buf, exactly once, and dtor owns
 * buf: it must free it (xtc_free for an xtc_malloc block).  That is the
 * way to release what an owned message carries (a reservation, a pointer
 * inside the payload) when its receiver dies first.
 *
 * NB: dtor runs on whatever thread frees the message, possibly another
 * loop's or a thread that is finalizing a loop, with no libxtc lock held.
 * It must not block; it may call xtc_send / xtc_send_owned (not
 * xtc_recv: it is not running as any proc's code).  Codes as
 * xtc_send_owned; XTC_E_INVAL also for a NULL buf or dtor.
 *
 * A proc freed by loop finalization (xtc_loop_destroy, xtc_exec_destroy
 * with procs still on the loop) runs no xtc_proc_at_exit hook; its queued
 * plain owned payloads are freed unread, and only this variant learns of
 * them.
 *
 * @context ANY
 */
XTC_API int       xtc_send_owned_dtor(xtc_pid_t to, void *buf, size_t size,
                                      xtc_msg_dtor_fn dtor, void *ud);

/*
 * Receive the next envelope from this process's mailbox.  The caller
 * owns the returned buffer and frees it with xtc_free.  A message from
 * xtc_send_owned, or an xtc_send larger than 256 bytes, is handed over
 * in the buffer it already travels in (no copy, no allocation here); a
 * small xtc_send payload is copied out of its pooled envelope.  Parks
 * the proc until a message arrives.  timeout_ns: XTC_FOREVER waits for
 * one, XTC_NOWAIT tries once, a positive value bounds the wait.
 *
 * Returns:
 *   XTC_OK            *out / *size set
 *   XTC_E_TIMEDOUT    the wait ran out with no message
 *   XTC_E_AGAIN       XTC_NOWAIT and no message
 *   XTC_E_STATE       called outside a process
 *
 * @context PROC
 */
XTC_API int       xtc_recv(void **out, size_t *out_size, int64_t timeout_ns);

/*
 * Selective receive.  match_fn is called for each envelope in
 * arrival order; the first one for which match_fn returns 1 is
 * delivered.  Non-matching envelopes are kept in the save queue.
 * timeout_ns and the codes as xtc_recv (XTC_E_TIMEDOUT when the wait
 * runs out with no match, XTC_E_STATE off a proc), and XTC_E_INVAL for a
 * NULL match_fn, out or out_size.  To start after a receive mark, see
 * the sender, or take a carried fd, use xtc_recv_match_info.
 *
 * @context PROC
 */
XTC_API int       xtc_recv_match(xtc_match_fn match_fn, void *user_data,
                                  void **out, size_t *out_size,
                                  int64_t timeout_ns);

/*
 * Receive `n_expected` messages whose leading `corr_size` bytes
 * match `corr_value`.  The first `n_expected` matching messages
 * are delivered as an array via `out_msgs[]`; non-matching
 * messages stay in the mailbox / save queue for subsequent
 * receives.  Returns XTC_OK on full collection; XTC_E_TIMEDOUT if
 * the wait runs out before n_expected matches arrive (XTC_E_AGAIN with
 * XTC_NOWAIT) (in which
 * case `*out_n` is the number actually collected; out_msgs[0..*out_n]
 * are still owned by the caller and must be freed with xtc_free).
 *
 * This is the canonical helper for fork-join and request-reply
 * patterns: pick a correlation id, send N children a request
 * containing that id, wait for N replies whose first corr_size
 * bytes equal the id.  Avoids manual save-queue management.
 *
 * Each delivered message conforms to the same ownership contract
 * as xtc_recv: the caller owns the buffer and frees it with xtc_free
 * (not free(3): the library may use its own allocator).
 */
typedef struct xtc_msg {
	void   *data;
	size_t  size;
} xtc_msg_t;

/* XTC_E_TIMEDOUT when the wait runs out first (see above), XTC_E_AGAIN
 * when XTC_NOWAIT found fewer than n_expected, XTC_E_STATE off a proc,
 * or the error of the receive that failed.  *out_n counts what was
 * collected in every case.
 *
 * @context PROC
 */
XTC_API int       xtc_recv_correlate(const void *corr_value, size_t corr_size,
                                      int n_expected,
                                      xtc_msg_t *out_msgs,
                                      int *out_n,
                                      int64_t timeout_ns);

/*
 * Receive mark (2.3), Erlang's make_ref receive optimisation.  A
 * selective receive tests every queued message before it waits, so
 * waiting for a reply costs time in proportion to the unrelated messages
 * queued ahead of it.  xtc_recv_mark records, in *out_mark, the position
 * of the last message that has arrived; xtc_recv_match_info(mark, ...)
 * then starts after it, so match_fn sees only messages that arrived after
 * the mark.  The caller promises that nothing that arrived before the mark
 * matches, which holds for the reply to a request sent after the mark
 * with a tag made after it.  A message the receive skips is not lost: it
 * stays queued for later receives.
 *
 *   xtc_recv_mark(&mark);              before the request goes out
 *   xtc_send(server, &req, sizeof req);
 *   xtc_recv_match_info(mark, match_reply, &tag, &m, &n, NULL, timeout_ns);
 *
 * A proc has one mark.  It stays valid through any number of receives,
 * of any kind, until the proc calls xtc_recv_mark again.  A mark that is
 * not the proc's current one (a later mark replaced it, or another proc
 * made it), or 0, makes xtc_recv_match_info walk the whole queue: a call
 * nested inside a marked wait costs the outer wait one full walk, never
 * a message.  xtc_recv_mark moves the mailbox's queued messages to the
 * save queue (xtc_proc_mailbox_stats then counts them as saved; the
 * total is unchanged).
 *
 * xtc_recv_mark returns XTC_OK, XTC_E_INVAL for a NULL out_mark, or
 * XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int xtc_recv_mark(uint64_t *out_mark);

/*
 * What a selective receive's predicate is shown (2.3).  The DOWN, link
 * EXIT and ROOM layouts are public, and xtc_down_info decodes any payload
 * of the right shape, so the payload alone cannot tell who sent a
 * message, nor a DOWN the library sent from a user message with the same
 * bytes.  An xtc_match_info_fn is shown an xtc_msg_info_t:
 *
 *   from       the sender's pid: a proc's own, a registered thread's
 *              (xtc_thread_register), XTC_PID_NONE from a plain thread.
 *              For a DOWN or link EXIT it is the proc whose exit sent it
 *              (or the watcher itself for a NOPROC DOWN).
 *   flags      XTC_MSG_SYS: the library sent it (a DOWN, link EXIT,
 *              ROOM, start ack, or xtc_xproc incarnation start or end
 *              notice).  No xtc_send can set it.
 *   data, data_size  the payload.
 *   fd         a file descriptor the message carries (2.5), or -1.  Only
 *              xtc_xproc_send_fd / xtc_xproc_parent_send_fd produce one;
 *              see the ownership rule below.
 *
 * The struct is the library's and sized by it: read a field newer than
 * the oldest library you support only if XTC_FIELD_OK(msg, field).
 * Valid during the call only.  Return 1 to take the message, 0 to leave
 * it queued.  A message is a DOWN only when xtc_down_info accepts it AND
 * XTC_MSG_SYS is set.
 */
#define XTC_MSG_SYS 0x1u /* the library sent it (DOWN, EXIT, ROOM, ack) */

/*
 * The fd a cross-process message carried, and who owns it (2.5).
 *
 * A message that crossed an xtc_xproc channel with xtc_xproc_send_fd or
 * xtc_xproc_parent_send_fd arrives with a file descriptor of its own,
 * duplicated out of the sender (the sender keeps its copy).  The
 * RECEIVER OWNS IT only if it took the message through
 * xtc_recv_match_info with an out_info whose size covers `fd`; it then
 * closes it with xtc_fs_close (closesocket, on Windows, for a socket --
 * xtc_xproc(3) says which).
 *
 * Taken any other way, the library closes the fd instead: through
 * xtc_recv, xtc_recv_match, xtc_recv_correlate, an xtc_recv_match_info
 * with no out_info or one too small to hold `fd`, a message freed unread
 * because the receiver died, or a mailbox torn down.  So a receiver that
 * knows nothing about fds leaks none, and a receiver that wants one asks
 * for it explicitly.
 *
 * The field is -1 on every other message, and inside an
 * xtc_match_info_fn predicate: a predicate may be shown a message it does
 * not take, so handing it the fd would hand it to code that never owns
 * it.  Read the fd from the out_info the receive filled, not from the
 * predicate's view.
 *
 * On Windows the value is a HANDLE or SOCKET cast to int, the same cast
 * the rest of the library uses for a descriptor (see xtc_xproc(3)); it is
 * not a CRT file descriptor.
 */
typedef struct xtc_msg_info {
	size_t      size;      /* sizeof(xtc_msg_info_t): XTC_MSG_INFO_INIT */
	xtc_pid_t   from;      /* the sender (see above) */
	uint32_t    flags;     /* XTC_MSG_* */
	const void *data;      /* the payload (predicate only) */
	size_t      data_size; /* its size in bytes */
	int         fd;        /* 2.5: a carried fd the receive gives you, or -1 */
} xtc_msg_info_t;

#define XTC_MSG_INFO_INIT { .size = sizeof(xtc_msg_info_t), .fd = -1 }

typedef int (*xtc_match_info_fn)(const xtc_msg_info_t *msg, void *user);

/*
 * Selective receive that sees the envelope (2.3; xtc_recv_match_ex
 * through 2.x).  match_fn is shown each queued message in arrival order,
 * as an xtc_msg_info_t, starting after receive mark `mark` (0: the whole
 * queue; see xtc_recv_mark); the first one it returns 1 for is delivered,
 * and the messages it skips stay queued for later receives.  match_fn
 * NULL takes the first message, as xtc_recv does.  out_info, if not NULL,
 * gets the taken message's from, flags and fd (its data and data_size
 * are NULL and 0: the payload is *out): set its size first
 * (XTC_MSG_INFO_INIT), it is written up to that size.  timeout_ns as
 * xtc_recv.
 *
 * Returns XTC_OK (*out and *out_size set), XTC_E_TIMEDOUT when the wait
 * runs out with no match, XTC_E_AGAIN for XTC_NOWAIT and no match,
 * XTC_E_STATE off a proc, and XTC_E_INVAL for a NULL out or out_size or
 * an out_info with a size of 0.
 *
 * @context PROC
 */
XTC_API int xtc_recv_match_info(uint64_t mark, xtc_match_info_fn match_fn,
    void *user, void **out, size_t *out_size, xtc_msg_info_t *out_info,
    int64_t timeout_ns);

/*
 * Wait until ANY of the following becomes true:
 *   - the given fd has any of `interest` bits set
 *     (XTC_IO_READABLE / WRITABLE / ERR / HUP),
 *   - a message arrives in the calling proc's mailbox,
 *   - the timeout runs out (never for XTC_FOREVER; at once for
 *     XTC_NOWAIT; a positive timeout_ns bounds the wait),
 *   - the proc is killed (xtc_exit_pid raises the exit as usual).
 *
 * Returns:
 *   XTC_OK       on a non-timeout wakeup.  *out_revents has the
 *                XTC_IO_* bits that fired, plus XTC_WAIT_MAILBOX if
 *                a message is queued and XTC_WAIT_WAKE if an
 *                xtc_proc_wake ended the wait.  Multiple bits can be
 *                set if more than one source raced to wake.
 *   XTC_E_TIMEDOUT
 *                the wait ran out with nothing else.  *out_revents has
 *                XTC_WAIT_TIMEOUT.
 *   XTC_E_AGAIN  XTC_NOWAIT and nothing ready, *out_revents as above.
 *   XTC_E_STATE  called from outside a process.
 *   XTC_E_INVAL  bad args (NULL out_revents, fd<0, interest == 0, an
 *                fd that is not open -- POSIX), OR the fd could not be
 *                registered because ANOTHER waiter already holds a live
 *                registration for it on this loop's io.  One fd, one
 *                waiter: two procs cannot wait on the same fd on the
 *                same loop at the same time; give the second a dup(2)
 *                of it, which has its own number.  A closed fd was
 *                reported as XTC_E_INTERNAL (epoll) or as a timeout /
 *                XTC_IO_ERR wake (io_uring) before 1.50.
 *   XTC_E_NOMEM / XTC_E_RESOURCE / XTC_E_NOSYS
 *                propagated unchanged from the fd registration.
 *   XTC_E_INTERNAL
 *                a libxtc invariant broke.  This is now reserved for
 *                genuinely unexpected failures: it previously ALSO
 *                covered every registration error above, which left a
 *                consumer unable to tell a bad argument from resource
 *                pressure, and led one to classify the opaque code as a
 *                spurious wake and retry it forever.
 *
 * EVERY non-XTC_OK return above means the proc did NOT park.  None of
 * them is a wake, and none should be retried in a tight loop: treat an
 * error as an error.  (A spurious wake IS possible, but it arrives as
 * XTC_OK -- see the note on re-checking your condition.)
 *
 * The fd is auto-unregistered before return -- including on the
 * cancellation path, and including when the fiber MIGRATED while parked
 * (the unregister is routed to the io that owns the registration, and
 * deferred to its owning thread when that is not this one).  A
 * subsequent wait on the SAME fd is therefore expected to succeed, and a
 * pending deferred unregister no longer makes it fail: the re-register
 * consumes it.  The caller never needs to drive a poll or drain step to
 * make that true.
 *
 * The mailbox is left untouched (caller still calls xtc_recv to
 * actually drain).
 *
 * XTC_WAIT_FD_ONLY in `interest` (2.2) makes the wait mail-blind: it
 * parks even when the mailbox holds a message, a message arriving
 * during the park does not wake it, and *out_revents never carries
 * XTC_WAIT_MAILBOX.  The fd, the timeout, a kill and xtc_proc_wake
 * still end it.  For a proc that must finish an fd operation (a write
 * to a slow client) while peers keep sending it messages it will read
 * afterwards: without the flag that wait returns at once on every
 * pass and the proc spins.  The flag is not an fd interest; at least
 * one XTC_IO_* bit is still required.
 *
 * XTC_WAIT_WAKE (2.5) says an xtc_proc_wake ended the wait.  It is set
 * both for a wake that found this park and for one STORED before the
 * park began (see xtc_proc_wake), so a waker that cannot know whether
 * its target had parked yet gets the same result either way -- which is
 * the point of the bit.  Through 2.4 an explicit wake set NO bit, so
 * *out_revents was 0 and a caller could not tell a wake from a
 * readiness it had already consumed; code that tested for zero there
 * must test for XTC_WAIT_WAKE instead.  A stored wake returns at once,
 * so it ends at most one park and the "a spurious wake is always safe"
 * rule below still holds.
 */
#define XTC_WAIT_MAILBOX  0x10000u   /* in out_revents only */
#define XTC_WAIT_TIMEOUT  0x20000u   /* in out_revents only */
#define XTC_WAIT_FD_ONLY 0x40000u    /* in interest only: ignore mail */
#define XTC_WAIT_WAKE 0x80000u       /* in out_revents only (2.5) */

/* XTC_E_TIMEDOUT when the wait runs out, XTC_E_STATE off a proc (see
 * above).
 *
 * @context PROC
 */
XTC_API int       xtc_proc_wait_fd(int fd, uint32_t interest, int64_t timeout_ns,
                                    uint32_t *out_revents);

/* Sleep the calling process for at least ns nanoseconds by parking it
 * on a timer (the loop runs other work meanwhile -- it does not block
 * the thread).  Unlike a timed xtc_recv it does not touch the mailbox.
 * Returns XTC_E_STATE if not called from a process.
 *
 * @context PROC
 */
XTC_API int       xtc_proc_sleep(int64_t ns);

/* Explicit exit from inside a process; reason is delivered via
 * EXIT/DOWN signals to linked / monitoring procs.  Returns XTC_E_STATE
 * off a proc (on one it does not return).
 *
 * @context PROC
 */
XTC_API int       xtc_exit_self(int reason);

/*
 * Link / unlink: bidirectional fate (BEAM semantics, since 1.55.1).
 * When a linked proc exits with a NON-normal reason (!= 0), each linked
 * peer that does not trap exits is killed with the same reason (as if by
 * xtc_exit_pid).  A normal exit (reason 0) is silent to a non-trapping
 * peer.  A peer that traps exits (xtc_proc_trap_exit(1)) is never killed
 * by a link; it receives an 'E' message for every linked exit, normal or
 * not (decode with xtc_down_info; ref is 0).
 *
 * Before 1.55.1 a link never killed anything: every peer received an 'E'
 * message for every exit, normal included.  Code that links and then
 * waits for that 'E' must now call xtc_proc_trap_exit(1) first.
 *
 * xtc_link returns XTC_OK when the link is made: the peer's exit then
 * reaches the caller, however soon it comes, and the caller's reaches the
 * peer.  A proc that is running its at-exit callbacks still reports its
 * exit, after they end, but hears of no other: its mailbox takes no more
 * messages.  A peer that is gone, or whose exit
 * completes during the call, is XTC_E_INVAL and no link; XTC_E_NOMEM
 * makes none either.  In an xtc_send_owned_dtor destructor that runs
 * because the calling proc is gone, xtc_link and xtc_proc_spawn_link are
 * XTC_E_STATE: its exit has been reported already.
 *
 * xtc_unlink removes both ends of the link (through 2.7 only the
 * caller's, so the peer's exit still reached the caller); an 'E' already
 * queued for the caller stays queued.  Both return XTC_E_STATE off a
 * proc.
 *
 * @context PROC
 */
XTC_API int       xtc_link(xtc_pid_t other);
XTC_API int       xtc_unlink(xtc_pid_t other);

/*
 * Set whether the CALLING proc traps exits (default off).  Returns the
 * previous setting (0 or 1), or XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int       xtc_proc_trap_exit(int on);
#define XTC_HAVE_PROC_TRAP_EXIT 1

/* ---- Monitor DOWN reasons ------------------------------------------
 *
 * A monitor's DOWN carries an int `reason` describing how the target
 * ended.  The reason space is:
 *
 *   0            -- clean exit (the target returned, or called
 *                   xtc_exit_self(0)).
 *   > 0          -- an application exit code the target passed to
 *                   xtc_exit_self(code), or the POSITIVE signal number
 *                   of a contained fault (e.g. 11 for SIGSEGV).  A proc
 *                   that leaves through its recovery path reports the
 *                   signal whatever code it passes; see
 *                   xtc_proc_recovery_arm.
 *   < 0          -- an application exit code, typically an XTC_E_*
 *                   error code passed to xtc_exit_self.
 *   XTC_DOWN_NOPROC -- the monitor was registered on a target that had
 *                   ALREADY exited (or exited during the call: the
 *                   monitor raced it), so its real exit reason was reaped
 *                   and is unknown.  This is NOT a crash: a short-lived
 *                   target that a supervisor monitors just after it
 *                   finished delivers this, and it is expected.  It is a
 *                   distinct value (not XTC_E_NOTFOUND, and outside the
 *                   1..255 signal-number range) precisely so a
 *                   supervisor can tell "already gone" apart from a real
 *                   fault exit -- a DOWN reason of, say, 11 is a
 *                   contained SIGSEGV, whereas XTC_DOWN_NOPROC is not.
 *
 * xtc_down_is_noproc(reason) is the readable test for the last case.
 */
#define XTC_DOWN_NOPROC  (-100000)

static inline int
xtc_down_is_noproc(int reason)
{
	return reason == XTC_DOWN_NOPROC;
}

/* Monitor: unidirectional notification.  out_ref is filled with the
 * monitor reference; the watcher receives a DOWN message of shape
 * { uint8_t kind = 'D'; uint64_t ref; xtc_pid_t pid; int reason; }
 * when the monitored process exits (reason per the DOWN-reason space
 * above).  Registering a monitor on an ALREADY-dead target is not an
 * error: it delivers an immediate DOWN with reason XTC_DOWN_NOPROC, and
 * so does a target whose exit completes during the call.  A target that
 * is running its at-exit callbacks is not dead yet: its DOWN comes after
 * them, with its real reason.  XTC_OK therefore means
 * that one DOWN is or will be sent.  XTC_E_NOMEM monitors nothing, and
 * XTC_E_STATE is off a proc.
 *
 * @context PROC
 */
XTC_API int       xtc_monitor(xtc_pid_t target, uint64_t *out_ref);

/*
 * Turn off a monitor the calling proc created (2.2), by its reference
 * (from xtc_monitor or xtc_proc_spawn_monitor).  Returns:
 *   XTC_OK          -- the monitor was on and is now off: no DOWN for it
 *                      reached the mailbox, and none will;
 *   XTC_E_NOTFOUND  -- no such monitor is on: its DOWN was already
 *                      delivered (the target ended first), or ref is not
 *                      one of the caller's;
 *   XTC_E_INVAL     -- ref 0, or an unknown flag;
 *   XTC_E_STATE     -- not called from a proc.
 * With XTC_DEMONITOR_FLUSH a delivered DOWN for the monitor is also
 * removed from the caller's mailbox (and save queue): after the call no
 * DOWN with this ref is, or will be, in the mailbox, whichever code is
 * returned.  The request/reply pattern:
 *   xtc_monitor(server, &ref); send the request;
 *   wait for the reply or a DOWN with ref;
 *   on the reply: xtc_demonitor(ref, XTC_DEMONITOR_FLUSH).
 */
#define XTC_DEMONITOR_FLUSH 0x1
/* XTC_E_STATE off a proc (see above).
 *
 * @context PROC
 */
XTC_API int xtc_demonitor(uint64_t ref, int flags);

/*
 * Waiting for room in a full mailbox (2.2).  A mailbox "has room" when
 * its messages plus its save queue are at most half its cap, so a sender
 * that was refused is not refused again at once.
 *
 * xtc_send_wait is xtc_send that waits for room instead of returning
 * XTC_E_AGAIN: from a proc it parks the fiber, from a plain thread it
 * blocks the thread.  It is woken by the receiver taking messages, not
 * by a timer.  timeout_ns: XTC_FOREVER waits for room, XTC_NOWAIT is
 * xtc_send, a positive value bounds the wait.
 * Returns xtc_send's codes: XTC_OK, XTC_E_TIMEDOUT when the wait runs
 * out, XTC_E_AGAIN for a full mailbox with XTC_NOWAIT,
 * XTC_E_INVAL for a dead target (at once, or when the target exits while
 * the sender waits), XTC_E_NOMEM.  For a plain thread reporting to a proc
 * (a device or I/O worker).  A proc that must not block on one slow
 * receiver uses xtc_send_notify instead.  Under a simulation run, on the
 * simulator's own thread outside a proc (an xtc_sim_external_complete
 * delivery fn), it returns XTC_E_STATE at once where it would wait: no
 * fiber runs and no virtual time passes while that thread is blocked, so
 * nothing could make room.  A delivery fn uses xtc_send; on XTC_E_AGAIN
 * the message stays the delivery fn's, to keep and retry (hand it to a
 * proc that can wait).
 *
 * xtc_send_notify asks for one ROOM message, sent to the calling proc
 * when `to`'s mailbox has room (at once if it has now), or when `to`
 * exits first (then .gone is 1).  *out_ref names it.  The message
 * bypasses the caller's own mailbox cap; decode it with xtc_room_decode.
 * Returns XTC_OK, XTC_E_INVAL for a dead or NONE target or a NULL
 * out_ref, XTC_E_STATE off a proc, XTC_E_NOMEM.
 *
 * xtc_room_decode: XTC_OK if (msg, len) is a ROOM message (out filled up
 * to out->size), else XTC_E_INVAL.
 */
typedef struct xtc_room_info {
	size_t    size;   /* sizeof(xtc_room_info_t): XTC_ROOM_INFO_INIT */
	xtc_pid_t pid;    /* the receiver that has room (or exited) */
	uint64_t  ref;    /* the xtc_send_notify reference */
	int       gone;   /* 1: the receiver exited; a send to it fails */
} xtc_room_info_t;

#define XTC_ROOM_INFO_INIT { .size = sizeof(xtc_room_info_t) }

/* XTC_E_TIMEDOUT when the wait runs out (see above).
 *
 * @context FIBER
 */
XTC_API int xtc_send_wait(xtc_pid_t to, const void *data, size_t size,
                          int64_t timeout_ns);
/* XTC_E_STATE off a proc (see above).
 *
 * @context PROC
 */
XTC_API int xtc_send_notify(xtc_pid_t to, uint64_t *out_ref);
/* @context ANY */
XTC_API int xtc_room_decode(const void *msg, size_t len,
                            xtc_room_info_t *out);

/* Snapshot a process's mailbox statistics into *out.  Returns XTC_OK,
 * or XTC_E_INVAL if the pid is dead / unknown.  Safe to call from any
 * thread.
 *
 * @context ANY
 */
XTC_API int xtc_proc_mailbox_stats(xtc_pid_t pid, xtc_mailbox_stats_t *out);

/* ---- A2: cancellation masking (uncancelable / poll) ----
 *
 * MonadCancel's masking discipline, for C.  Structured cancellation via
 * xtc_exit_pid is cooperative: a running fiber observes it
 * only at a yield/recv point.  Masking makes it COMPOSABLE: inside an
 * xtc_uncancelable() region an asynchronous kill delivered at a park
 * point is DEFERRED, not acted on, and is observed only when the region
 * returns (mask depth back to 0).  This is what lets a resource acquired
 * in the region always register its release before cancellation unwinds
 * the fiber -- the guarantee xtc_scope / xtc_bracket rely on.
 *
 * Run `body(ud)` with cancellation masked; returns body's return value
 * (or XTC_E_INVAL if body is NULL).  Nests: each call bumps a per-proc
 * mask counter.  Off a proc it simply runs body.
 *
 * PUBLIC: int xtc_uncancelable __P((int (*)(void *), void *));
 *
 * @context PROC
 */
XTC_API int xtc_uncancelable(int (*body)(void *), void *ud);

/*
 * Cats Effect's poll: inside an xtc_uncancelable() body, run `body(ud)`
 * with the mask temporarily lifted so cancellation IS observed for that
 * sub-region.  A kill already deferred by the enclosing mask fires at
 * the poll site (before body runs); the caller's mask depth is restored
 * on return.  Outside a masked region it just runs body.  Returns body's
 * value (or XTC_E_INVAL if body is NULL).
 *
 * PUBLIC: int xtc_cancel_poll __P((int (*)(void *), void *));
 *
 * @context PROC
 */
XTC_API int xtc_cancel_poll(int (*body)(void *), void *ud);

/*
 * True iff cancellation is pending for the calling proc -- either an
 * async kill has been requested (xtc_exit_pid) or one was deferred by a
 * mask.  A cheap, allocation-free probe for a masked region that wants
 * to unwind early and cleanly rather than wait for the park point.
 * Returns 0 off a proc.
 *
 * PUBLIC: int xtc_cancel_requested __P((void));
 *
 * @context PROC
 */
XTC_API int xtc_cancel_requested(void);

/*
 * Paired form of the cancellation mask, for straight-line code that
 * cannot be expressed as a callback body.
 *
 * xtc_uncancelable() brackets a `body(ud)` lambda; that is the right
 * shape for a self-contained region, but not for a macro pair wrapped
 * around arbitrary code that goto/break/returns or longjmps out
 * (PostgreSQL's START_CRIT_SECTION() / END_CRIT_SECTION() over WAL
 * insertion, buffer writes, page splits -- straight-line code that
 * cannot be hoisted into a callback without a wholesale control-flow
 * rewrite).  These expose the same per-proc mask counter directly:
 *
 *   xtc_mask_enter()   bumps the mask depth; a kill delivered at a
 *                      later park point is DEFERRED, not acted on.
 *   xtc_mask_leave()   drops the depth (saturating at 0) and, once the
 *                      depth is back to 0, honors any kill latched
 *                      while masked -- which, exactly like the end of
 *                      an xtc_uncancelable() body, may not return
 *                      (it unwinds the fiber via xtc_exit_self).
 *
 * They NEST: N enters need N leaves, and only the outermost leave can
 * unwind.  xtc_uncancelable() and the pair share the one counter and
 * compose freely.
 *
 * Both return XTC_OK on a proc and XTC_E_STATE off one (mirroring how
 * xtc_uncancelable() just runs body off a proc -- there is nothing to
 * mask, so a bridge macro can ignore the return).  UNLIKE
 * xtc_uncancelable(), which brackets a synchronous body, enter and
 * leave are separated in time and a yield may occur between them, so
 * each independently re-anchors onto the running fiber -- a bridge that
 * enters, yields (any park), and later leaves stays correct even if the
 * fiber migrated in between.
 *
 * A leave with no matching enter is a no-op, not an error: the
 * saturating decrement means an unbalanced END_CRIT_SECTION() cannot
 * drive the counter negative and mask cancellation forever.
 *
 * PUBLIC: int xtc_mask_enter __P((void));
 * PUBLIC: int xtc_mask_leave __P((void));
 *
 * @context PROC
 */
XTC_API int xtc_mask_enter(void);
XTC_API int xtc_mask_leave(void);

/* ---- A1: resource scope / bracket ----
 *
 * A blessed, runtime-ENFORCED resource scope.  Cats Effect's
 * Resource/bracket was, for years, a "paper door": a convention the API
 * carroted you toward but nothing stopped you walking past, leaking a
 * socket on the cancellation path.  xtc_scope makes
 * "this WILL be released on EVERY exit path" a MECHANISM, not a manner.
 *
 * Open a scope on the calling proc, defer finalizers into it, and close
 * it.  Finalizers run LIFO -- on the normal xtc_scope_leave, AND on an
 * error return, xtc_exit_self, an async kill (xtc_exit_pid), or a
 * fault-guard-contained crash, because the scope is pushed as a marker
 * on the same recovery registry that releases fds and locks on unwind.
 * Scopes nest; an outer unwind closes inner-then-outer LIFO.
 *
 * NB: "every exit path" is every path on which the proc exits.  A proc
 * still on its loop when the loop is finalized (xtc_loop_destroy,
 * xtc_exec_destroy, xtc_app_destroy) does not exit: it is freed, its
 * open scopes are freed with it, and their finalizers do NOT run.  End
 * the proc before its loop stops if a finalizer must run (xtc_loop.h).
 *
 * xtc_scope_enter returns NULL off a proc or on resource exhaustion.
 */
typedef struct xtc_scope xtc_scope_t;
typedef void (*xtc_finalizer_fn)(void *arg);

/*
 * PUBLIC: xtc_scope_t *xtc_scope_enter __P((void));
 * PUBLIC: int  xtc_scope_defer __P((xtc_scope_t *, xtc_finalizer_fn, void *));
 * PUBLIC: void xtc_scope_leave __P((xtc_scope_t *));
 *
 * @context PROC
 */
XTC_API xtc_scope_t *xtc_scope_enter(void);
XTC_API int  xtc_scope_defer(xtc_scope_t *s, xtc_finalizer_fn fn, void *arg);
XTC_API void xtc_scope_leave(xtc_scope_t *s);

/*
 * bracket sugar (acquire -> use -> guaranteed release), the load-bearing
 * correctness core.  `acquire` runs abort-MASKED so `release` is always
 * registered before cancellation can be observed; `release` then runs on
 * EVERY exit path of `use` (normal, error, kill, crash).  acquire writes
 * the resource through *res and returns XTC_OK (else bracket returns its
 * code and nothing else runs); use returns a code that bracket returns;
 * release is void.  `ud` threads a caller context through all three.
 *
 * PUBLIC: int xtc_bracket __P((int (*)(void **, void *), int (*)(void *, void *), void (*)(void *, void *), void *));
 *
 * @context PROC
 */
XTC_API int xtc_bracket(int (*acquire)(void **res, void *ud),
                        int (*use)(void *res, void *ud),
                        void (*release)(void *res, void *ud),
                        void *ud);

/* Decode a DOWN signal (delivered to a monitor when its target exits)
 * into the target pid and exit reason, without hand-rolling the
 * on-wire layout.  The DOWN/EXIT signals are sent packed; a mismatched
 * (unpacked) mirror struct misreads `reason`.  Returns XTC_OK if msg
 * is a DOWN, XTC_E_INVAL otherwise.  out_pid / out_reason may be NULL.
 *
 * @context ANY
 */
XTC_API int xtc_down_decode(const void *msg, size_t len, xtc_pid_t *out_pid,
    int *out_reason);

/*
 * Self-describing DOWN classification (requested by embedders whose
 * app exit codes and signal numbers would otherwise share the single
 * `reason` integer: a bare xtc_exit_self(1) was indistinguishable from
 * a signal-1 (SIGHUP) contained fault).  xtc_down_info fills an
 * xtc_down_info_t whose `kind` says HOW the target ended, with the
 * signal number and the app exit code in SEPARATE fields that never
 * collide.  The legacy single-integer xtc_down_decode still works and
 * returns the same `reason` it always did.
 */
typedef enum xtc_down_kind {
	XTC_DOWN_KIND_CLEAN  = 0,  /* target returned or xtc_exit_self(0) */
	XTC_DOWN_KIND_EXIT   = 1,  /* xtc_exit_self(code), code in .exit_code */
	XTC_DOWN_KIND_SIGNAL = 2,  /* R1 contained fault, signal in .signal */
	XTC_DOWN_KIND_NOPROC = 3,  /* monitor raced a dead target (benign) */
	XTC_DOWN_KIND_NOCONNECTION = 4, /* the cross-process channel died
	                                 * before a clean exit was seen
	                                 * (xtc_xproc: the fork'd child's
	                                 * control socket closed) */
	XTC_DOWN_KIND_KILLED = 5        /* xtc_exit_pid (a supervisor's
	                                 * kill too), any reason; the
	                                 * reason is in .exit_code (2.2) */
} xtc_down_kind_t;

typedef struct xtc_down_info {
	size_t          size;       /* sizeof(xtc_down_info_t): XTC_DOWN_INFO_INIT */
	xtc_pid_t       pid;        /* the target that went DOWN */
	xtc_down_kind_t kind;       /* how it ended (never ambiguous) */
	int             signal;     /* signal number iff kind == SIGNAL, else 0 */
	int             exit_code;  /* app code iff kind == EXIT, the kill
	                             * reason iff KILLED, else 0 */
	int             reason;     /* the legacy xtc_down_decode reason value */
	uint64_t        ref;        /* the monitor reference (0 for a link EXIT) */
} xtc_down_info_t;

#define XTC_DOWN_INFO_INIT { .size = sizeof(xtc_down_info_t) }

/*
 * Decode a DOWN or EXIT signal into a fully-classified xtc_down_info_t.
 * Accepts both the monitor DOWN ('D') and the link EXIT ('E') signal
 * shapes.  Returns XTC_OK on either, XTC_E_INVAL for any other message.
 * A monitor need no longer know the producer's encoding convention:
 * kind + signal + exit_code are unambiguous by construction.  It reads
 * bytes only: an ordinary message with the same bytes decodes too, so
 * a receiver that must not be fooled by its peers takes the message with
 * xtc_recv_match_info and checks XTC_MSG_SYS.  It was xtc_down_decode_ex
 * through 2.8 (rule N5: info is the verb that fills one entity's struct).
 *
 * PUBLIC: int xtc_down_info __P((const void *, size_t, xtc_down_info_t *));
 *
 * @context ANY
 */
XTC_API int       xtc_down_info(const void *msg, size_t len,
                                xtc_down_info_t *out);

/* Predicate + accessor helpers over a legacy `reason` integer, for
 * callers that keep using xtc_down_decode.  A signal-N fault and a
 * bare xtc_exit_self(N) are STILL not distinguishable from `reason`
 * alone (that is the whole reason to prefer xtc_down_info); these
 * helpers only classify the two unambiguous sentinels. */
static inline int xtc_down_is_signal_reason(int reason)
{
	return reason >= 1 && reason <= 255;
}
static inline int xtc_down_is_exit_reason(int reason)
{
	return reason == 0 || reason >= 256;
}

/* The internal current-proc context save/restore across a yield
 * (__xtc_proc_ctx_save / __xtc_proc_ctx_restore) is library-internal
 * (the __ prefix) and lives in "proc_int.h", not in this installed
 * public header. */

#ifdef __cplusplus
}
#endif

/* Fault containment (xtc_proc_recovery_arm and friends), which builds on
 * the declarations above; it was declared here through 2.7. */
#include "xtc_recovery.h"

#endif /* XTC_PROC_H */
