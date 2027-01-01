/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/proc_int.h
 *	Internal process primitives that are not part of the consumer
 *	API.  Split out of xtc_proc.h so no __-prefixed symbol leaks into
 *	an installed public header.
 *
 *	(The recovery-frame __xtc_recovery_* / __xtc_proc_recovery_slot
 *	decls stay in xtc_recovery.h: the PUBLIC macro xtc_proc_recovery_arm()
 *	expands to them, so they must be visible in the consumer's TU.
 *	These context save/restore helpers are called only from within
 *	the library, so they belong here.)
 */

#ifndef XTC_PROC_INT_H
#define XTC_PROC_INT_H

#include "xtc_proc.h"

/* Remove the calling proc's newest at-exit hook (fn, arg) while it runs
 * (proc.c).  XTC_OK, XTC_E_NOTFOUND (absent, or the proc is exiting),
 * XTC_E_INVAL off a proc. */
int __xtc_proc_at_exit_cancel(void (*fn)(void *), void *arg);

/* Like xtc_proc_recovery_track, but fn(arg) runs before an exit
 * (xtc_exit_self) unwinds the proc's stack, while its frames still
 * exist (proc.c).  Untracked by xtc_proc_recovery_untrack. */
int __xtc_proc_recovery_track_pre(void (*fn)(void *), void *arg);

/* xtc_scope_defer for the heap wait state the library links outside the
 * calling proc (a waiter node on a registry, on a mailbox) (proc.c).
 * Like any finalizer fn(arg) runs when the scope closes or the proc
 * unwinds; unlike the caller's own it ALSO runs, off the fiber and on
 * the finalizing thread, when the proc is freed with its loop without
 * unwinding, so that no later wake follows the node to the freed fiber.
 * NB: fn must not need the calling proc, park, or touch the loop; it
 * may take the lock of the object the node is linked on. */
int __xtc_scope_defer_own(xtc_scope_t *s, void (*fn)(void *), void *arg);

/* enter 1 / 0: bracket code the calling fiber runs for a non-proc (an
 * xtc_par virtual worker's fn under DST); xtc_exit_self refuses inside
 * with XTC_E_INVAL, as on a pool thread (proc.c).  Nests. */
void __xtc_proc_not_proc(int enter);

/* Owner/quiescent lookup on a live loop, including procs still in exit hooks.
 * One table probe, no registry walk (through 2.1 PIDs were executor-relative
 * and a global info scan could not establish this join). */
int __xtc_proc_loop_contains(xtc_loop_t *, xtc_pid_t);

/* 1 iff pid names a live proc (its body has not ended), from any thread;
 * a snapshot.  0 for XTC_PID_NONE or a proc gone or in its exit hooks. */
int __xtc_proc_alive(xtc_pid_t pid);

/* The calling proc's OWNER loop: the one it was spawned on, whose table
 * holds its slot (p->loop).  Unchanged by work-stealing migration, so it
 * is NOT necessarily the loop the fiber is running on.  NULL off a proc.
 * *out_pid (if non-NULL) gets the same proc's pid.  (pid, owner) is an
 * unambiguous identity; record it on the proc's own fiber. */
xtc_loop_t *__xtc_proc_self_loop(xtc_pid_t *out_pid);

/* Startup acknowledgement (2.2, a supervisor's wait_children): a child
 * spawned with __xtc_proc_spawn_monitor_ack sends the spawner one sys
 * message {'K', monitor ref} when it calls __xtc_proc_start_ack (a server
 * after init, a nested supervisor once its children are up); a child that
 * dies first sends only its DOWN.  __xtc_proc_start_ack_wanted: 1 iff the
 * calling proc's spawner waits for that. */
int __xtc_proc_spawn_monitor_ack(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
    const xtc_proc_opts_t *opts, xtc_pid_t *out_pid, uint64_t *out_ref);
int __xtc_proc_start_ack_wanted(void);
void __xtc_proc_start_ack(void);

/*
 * xtc_recv_match restricted to the messages the library sent: a DOWN, a
 * link EXIT, a ROOM, a start ack, an xproc incarnation start or end
 * notice.  fn sees only those; every other message stays queued
 * untested.  For the library's own receivers of those messages
 * (supervisor, registry reaper, xtc_svr_call, xtc_fsm_call, xtc_launch):
 * their byte layouts are public, so a test of the bytes alone takes an
 * ordinary xtc_send for a death.  Codes as
 * xtc_recv_match; XTC_E_INVAL for a NULL fn or off a proc.
 */
int __xtc_recv_match_sys(xtc_match_fn fn, void *u, void **out,
    size_t *out_size, int64_t timeout_ns);

/*
 * What a message is, carried in its envelope.  Only the library's own
 * sends (__xtc_send_user, __xtc_send_control, __xtc_send_kind_dtor) set
 * a kind; every public send is XTC_MK_APP.  A receiver of the
 * library's messages decides by the kind and never by the payload: any
 * sender can choose the payload's bytes, a hostile child process
 * included.  The one exception is the drain request, which any proc may
 * send and whose bytes are public (XTC_APP_SHUTDOWN_MSG): its readers
 * ask __xtc_app_is_drain, which refuses XTC_MK_RELAYED.  Each protocol
 * has its own reply kind, because its tags come from its own counter.
 */
enum {
	XTC_MK_APP = 0,   /* an application's message */
	XTC_MK_RELAYED,   /* an application's message from a child process,
	                   * delivered by the parent's xtc_xproc relay */
	XTC_MK_SYS,       /* reported to the application as XTC_MSG_SYS: a
	                   * DOWN, link EXIT, ROOM, start ack, or xproc
	                   * incarnation start or end notice */
	XTC_MK_SVR_CALL,  /* xtc_svr_call's request */
	XTC_MK_SVR_CAST,  /* xtc_svr_cast, xtc_svr_cast_dtor */
	XTC_MK_SVR_REPLY, /* xtc_svr_reply to an in-proc caller */
	XTC_MK_FSM_CALL,  /* xtc_fsm_call's request */
	XTC_MK_FSM_EVENT, /* xtc_fsm_send */
	XTC_MK_FSM_REPLY, /* xtc_fsm_reply */
	XTC_MK_SUP_ADD,   /* xtc_sup_add_child's request */
	XTC_MK_SUP_REPLY, /* its reply */
	XTC_MK_REG_MON    /* a registry asks its reaper to watch a pid */
};

/* xtc_recv_match whose predicate is also told the message's kind
 * (XTC_MK_*), for a wait that takes the library's messages. */
typedef int (*__xtc_match_kind_fn)(const void *data, size_t size,
    int kind, void *u);
int __xtc_recv_match_kind(__xtc_match_kind_fn fn, void *u, void **out,
    size_t *out_size, int64_t timeout_ns);

/* xtc_recv that also reports the message's kind (XTC_MK_*), for a
 * receiver that takes every message (a supervisor, a state machine, the
 * registry reaper, xtc_xproc_child_body).  out_fd: gets the descriptor
 * the message carried, then the caller's to close, or -1; NULL to have
 * the library close it.  Codes as xtc_recv; XTC_E_INVAL for a NULL
 * out_kind. */
int __xtc_recv_kind(void **out, size_t *out_size, int *out_kind, int *out_fd,
    int64_t timeout_ns);

/* Whether a received message of that kind asks its receiver to drain
 * (app.c). */
int __xtc_app_is_drain(const void *msg, size_t len, int kind);

/*
 * xtc_svr_cast_dtor's send and its server's receive (report 42).
 * __xtc_send_kind_dtor is xtc_send_owned_dtor with a kind.
 * __xtc_recv_dtor is xtc_recv that also hands over the taken message's
 * destructor (fn NULL for a message sent without one); the receiver then
 * owns it, and runs it if it never dispatches the message.  It reports
 * the envelope's sender and kind too.  Codes as xtc_send_owned_dtor and
 * xtc_recv; XTC_E_INVAL for a NULL t.
 */
struct __xtc_dtor_take {
	void (*fn)(void *buf, void *ud);
	void *ud;
	int kind;         /* XTC_MK_* */
	xtc_pid_t from;   /* the envelope's sender */
};
int __xtc_send_kind_dtor(xtc_pid_t to, void *buf, size_t size,
    void (*dtor)(void *buf, void *ud), void *ud, int kind);
int __xtc_recv_dtor(void **out, size_t *out_size, struct __xtc_dtor_take *t,
    int64_t timeout_ns);

/* xtc_exit_pid_timeout resolved in `owner`'s table only, so an equal pid
 * on another loop is never signalled.  owner must be non-NULL and alive
 * (not finalized) for the call; XTC_E_INVAL if NULL. */
int __xtc_exit_pid_deadline_on(xtc_loop_t *owner, xtc_pid_t target,
    int reason, int64_t timeout_ns, int *out_status);

/* xtc_exit_pid resolved in `owner`'s table only (same owner contract as
 * above; XTC_E_INVAL if owner is NULL). */
int __xtc_exit_pid_on(xtc_loop_t *owner, xtc_pid_t target, int reason);

/*
 * Mailbox admission for the messages the library itself sends.
 *
 * Every message has one of two admissions.  USER is an application's
 * xtc_send, xtc_send_owned or xtc_send_owned_dtor, and the requests of
 * xtc_svr_call, xtc_svr_cast, xtc_fsm_call, xtc_fsm_cast and
 * xtc_sup_add_child, which are the caller's own traffic: refused at the
 * receiver's mailbox_cap (XTC_E_AGAIN), by the simulator's spurious-full
 * buggify and by a sim partition, and the sender decides what to do.
 * CONTROL is a message the library originates for a receiver that must
 * get it: a DOWN, a link EXIT, a ROOM notice, a start ack, an xtc_xproc
 * incarnation start or end notice, an svr/fsm/sup reply, the app and
 * supervisor drain request, the svr, fsm and sup stop kicks, the
 * registry reaper's enrolment, the tnt sim wake.
 * CONTROL passes the cap, the buggify and the partition, and takes no
 * mbox_inflight slot; what refuses it is a dead or unknown receiver
 * (XTC_E_INVAL), or an allocation (XTC_E_NOMEM).
 *
 * The cap no longer bounds a CONTROL message, so its protocol must: one
 * per call in flight, one per link or monitor, one per stop.  Every call
 * site states its bound in a comment that starts XTC_CONTROL_BOUND, and
 * a call that discards the result says why with (void) on the same
 * statement.  A library message that is not must-deliver stays USER and
 * carries an XTC_USER_SEND_OK marker that says why, and checks its
 * result.  test/dist/test_send_admission.sh enforces both.
 *
 * __xtc_send_control sends one CONTROL message, and __xtc_send_user one
 * USER message that is not the application's own xtc_send.  owner:
 * resolve `to` in that loop's table (NULL: by pid alone, as xtc_send).
 * owned: NULL to copy `data`, or `data` itself to move an __os_malloc'd
 * buffer in as xtc_send_owned does (the library's on XTC_OK, still the
 * caller's on any error).  kind: what the message is (XTC_MK_*);
 * admission and kind are independent.  __xtc_send_wait_kind is
 * xtc_send_wait with a kind.
 */
int __xtc_send_control(xtc_loop_t *owner, xtc_pid_t to, const void *data,
    size_t size, void *owned, int kind);
int __xtc_send_user(xtc_loop_t *owner, xtc_pid_t to, const void *data,
    size_t size, void *owned, int kind);
int __xtc_send_wait_kind(xtc_pid_t to, const void *data, size_t size,
    int64_t timeout_ns, int kind);

/*
 * Monitor `target` on behalf of `watcher`: when target exits, watcher
 * gets the DOWN, from target, after every message target sent it, as if
 * watcher had called xtc_monitor itself.  Callable from any context.
 * Nothing can cancel such a monitor (it is on no proc's list), and the
 * target's exit frees it.  Returns XTC_OK, XTC_E_NOMEM, or XTC_E_INVAL
 * for a NONE watcher or a target that exited during the call; a target
 * already gone sends watcher an XTC_DOWN_NOPROC DOWN, as xtc_monitor
 * does.
 */
int __xtc_monitor_for(xtc_pid_t watcher, xtc_pid_t target);

/*
 * 1 while the calling proc's monitor `ref` has not fired: its target
 * still holds the entry.  0 once the target's exit has sent the DOWN (or
 * tried to, to a watcher already exiting), and for a ref that is not one
 * of the caller's.  Usable from an at-exit hook, where the caller's own
 * DOWN is refused but the target still fires it.
 */
int __xtc_monitor_pending(uint64_t ref);

/*
 * Name the descriptor of this process's xtc_xproc channel to its parent
 * (-1: none; on Windows the socket), for xtc_crash_handler_install's
 * handler and xtc_panic to shut its write side before the dump, so the
 * parent sees the child ending while the dump and the core are written
 * (dump.c).  Set by xtc_xproc_child_main once the channel is up and
 * cleared before the descriptor is closed.
 */
void __xtc_crash_channel_set(int fd);

/* Waits for any fiber (see proc.c): a proc parks as the xtc_proc_* call
 * does, a coroutine parks its task, and off a fiber __xtc_fiber_wait_fd
 * returns XTC_E_STATE (the caller polls) and __xtc_fiber_sleep sleeps
 * the thread. */
int __xtc_fiber_wait_fd(int fd, uint32_t interest, int64_t timeout_ns);
int __xtc_fiber_sleep(int64_t ns);

/* Test seam: set the generation of a FREE slot on `loop` (see proc.c). */
int __xtc_proc_slot_gen_set(xtc_loop_t *loop, uint32_t local_id,
    uint64_t gen);

/*
 * Save / restore the current-proc context across a yield done by a
 * lower-level primitive (e.g. xtc_amutex parking the fiber), so the
 * proc still sees itself on resume.  Opaque to the caller.
 */
void     *__xtc_proc_ctx_save(void);
void      __xtc_proc_ctx_restore(void *ctx);

/*
 * Exit the calling proc with `reason` and an explicit DOWN `kind`
 * (xtc_down_kind_t) rather than the CLEAN/EXIT xtc_exit_self infers from
 * the code.  For a proc that reports someone else's fate as its own --
 * the xproc shadow standing in for an OS child killed by a signal.
 * Does not return on success; XTC_E_INVAL off a proc or for a bad kind.
 */
int       __xtc_exit_self_kind(int reason, int kind);

/*
 * A3 async causal trace hook: record one suspend/resume boundary on the
 * CALLING proc's per-fiber ring.  `kind` is an enum xtc_causal_kind and
 * `site` a static string label (e.g. __func__).  A no-op fast path (one
 * relaxed load + branch) when the causal trace is disabled or off a
 * proc, so a default build writes nothing on the park/resume path.
 * Single-writer / core-private: called only on the proc's own fiber.
 */
void      __xtc_trace_causal(int kind, const char *site);

/*
 * Deliver a kill pending on the calling proc, at a park site's safe
 * point (after it has dequeued its waiter, returned any grant, cancelled
 * its park timer and dropped its locks).  No-op off a proc, when no kill
 * is pending, or when the kill is masked (it is latched, as at any other
 * delivery point); otherwise unwinds via xtc_exit_self.  The resume hook
 * inside xtc_yield does NOT deliver after a park yield, so a park site
 * that never calls this simply sees the kill at the proc's next delivery
 * point.
 */
void      __xtc_proc_kill_poll(void);

/*
 * Whether dropping one mask level now unwinds the calling proc: it is on
 * a proc, exactly one mask level is held (the caller's own), and a kill
 * is pending or latched.  A site that holds a resource under its own
 * xtc_mask_enter asks this before deciding to release the resource:
 * when it is 1, the site releases, calls xtc_mask_leave and then
 * __xtc_proc_kill_poll (a kill that arrived from another thread after
 * the last park is pending but not latched, so the leave alone would
 * return); when it is 0, an enclosing mask holds the kill (or there is
 * none) and the site returns the resource to its caller as usual.
 * xtc_cancel_requested cannot make this decision: it is also 1 inside
 * an enclosing mask, where nothing unwinds.  Owner-only.
 */
int       __xtc_mask_will_unwind(void);

/* Unbind any xtc_cfg session bound by task `t` (cfg.c).  Called on the
 * proc exit path after the at-exit hooks, before the task can be
 * recycled for another proc. */
void      __xtc_cfg_task_exit(xtc_task_t *t);

/* Release the pdict entries of proc `pid`, running their destructors
 * (pdict.c).  Called on the proc exit path after the at-exit hooks, and
 * by xtc_loop_destroy for a proc it tears down. */
void __xtc_pdict_proc_exit(xtc_pid_t pid);

/* Free the directory watches proc `pid` opened and did not close
 * (fswatch.c).  Called where __xtc_pdict_proc_exit is. */
void __xtc_fswatch_proc_exit(xtc_pid_t pid);

/* xtc_exit_pid makes a target parked anywhere runnable (except inside
 * xtc_coro_join), so a park site re-checks promptly and can deliver the kill. */
#define XTC_HAVE_PROC_KILL_WAKE 1

/*
 * Cross-process fd passing, the library side (2.5, report 27).
 *
 * __xtc_send_owned_fd is xtc_send_owned with a descriptor and a kind
 * (XTC_MK_*): the xtc_xproc relays' delivery call (src/orc/xproc.c).  On
 * XTC_OK the message is queued and both the buffer and the fd are the
 * library's; on any error the caller still owns both.  A receiver takes
 * the fd through xtc_recv_match_info with an out_info covering
 * xtc_msg_info_t.fd, or through __xtc_recv_kind with an out_fd, and every
 * other path closes it.  fd_sock: closing needs closesocket() rather than
 * CloseHandle() on Windows (no difference on POSIX).
 *
 * __xtc_fdpass_close is that close, where the Win32 headers are
 * (src/orc/xproc.c), so proc.c's envelope teardown needs none.
 */
int __xtc_send_owned_fd(xtc_pid_t to, void *buf, size_t size, int fd,
    int fd_sock, int kind);
void __xtc_fdpass_close(int fd, int fd_sock);

#endif /* XTC_PROC_INT_H */
