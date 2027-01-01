/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/xproc.c
 *	Cross-fork spawn / send / monitor over the xtc_osproc control
 *	socketpair.  See src/inc/xtc_xproc.h.
 *
 *	Design: fork via xtc_osproc (which already gives a pidfd-pollable
 *	child + a control socket + raw waitpid-status reaping).  The child
 *	runs xtc_xproc_child_main, which stands up a child runtime and
 *	pumps parent xtc_xproc_send payloads into the root proc's mailbox.
 *
 *	The parent mirrors the child's fate into a LOCAL "shadow" proc: a
 *	relay fiber xtc_osproc_wait()s the child, decodes its status, and
 *	exits the shadow proc with the matching reason -- so a caller just
 *	xtc_monitors the shadow proc and receives an ordinary, fully
 *	classified xtc DOWN (EXIT / SIGNAL / NOCONNECTION).  This reuses
 *	all existing link/monitor plumbing rather than inventing a second
 *	DOWN path.
 */

#include "xtc_int.h"
#include "xtc_xproc.h"
#include "xtc_osproc.h"
#include "xtc_net.h"
#include "xtc_proc.h"
#include "proc_int.h"       /* __xtc_exit_self_kind, __xtc_send_owned_fd */
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "os_sharp.h"      /* __os_env_get */
#include "os_time.h"       /* __os_sleep_ns: child start-up retry */
#include "xtc_inject.h"    /* xproc.shadow.wait_fail: the shadow's NOCONNECTION path */
#include "xtc_sync.h"      /* xtc_amutex: the child's send serialization */
#include "os_thread.h"     /* __os_call_once: lazy creation of that mutex */
#include "xtc_app.h"       /* xtc_app_is_shutdown_msg */
#include "xtc_fs.h"        /* xtc_fs_close: the portable fd close */
#include "xtc_log.h"       /* xtc_logf: a lost frame's only trace */
#include "xtc_dst_inject.h" /* the planted fd-passing bugs (192-195) */

#include <string.h>
#include <stdlib.h>        /* _Exit: the parent-gone bound's abrupt exit */
#include <pthread.h>
#if !defined(_WIN32)
#include <unistd.h>        /* getppid: how the bound sees the parent go */
#endif

/* ---- portable child-entry registry (both platforms) ----------------
 *
 * A raw function pointer cannot survive process creation on Windows (a
 * child is a fresh image), so a child root function is addressed by a
 * registered NAME that the identical binary resolves the same way in
 * parent and child.  xtc_xproc_spawn_entry uses this; POSIX xtc_xproc_spawn keeps
 * the direct-pointer path (fork preserves the address space).
 */
#define XPROC_MAX_ENTRIES 64
struct xproc_entry { const char *name; xtc_xproc_root_fn fn; };
static struct xproc_entry  __xproc_entries[XPROC_MAX_ENTRIES];
static int                 __xproc_n_entries;
static pthread_mutex_t      __xproc_entry_lock = PTHREAD_MUTEX_INITIALIZER;

int
xtc_xproc_register_entry(const char *name, xtc_xproc_root_fn fn)
{
	int i, rc = XTC_OK;
	if (name == NULL || fn == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&__xproc_entry_lock);
	for (i = 0; i < __xproc_n_entries; i++) {
		if (strcmp(__xproc_entries[i].name, name) == 0) {
			__xproc_entries[i].fn = fn;   /* replace */
			goto out;
		}
	}
	if (__xproc_n_entries == XPROC_MAX_ENTRIES) { rc = XTC_E_RESOURCE; goto out; }
	__xproc_entries[__xproc_n_entries].name = name;
	__xproc_entries[__xproc_n_entries].fn = fn;
	__xproc_n_entries++;
out:
	(void)__xtc_mtx_unlock(&__xproc_entry_lock);
	return rc;
}

/* Resolve a registered entry name to its function (NULL if unknown). */
static xtc_xproc_root_fn
__xproc_lookup_entry(const char *name)
{
	xtc_xproc_root_fn fn = NULL;
	int i;
	if (name == NULL) return NULL;
	(void)__xtc_mtx_lock(&__xproc_entry_lock);
	for (i = 0; i < __xproc_n_entries; i++)
		if (strcmp(__xproc_entries[i].name, name) == 0) {
			fn = __xproc_entries[i].fn;
			break;
		}
	(void)__xtc_mtx_unlock(&__xproc_entry_lock);
	return fn;
}

/* ---- fd passing over the channel (2.5, report 27) ------------------
 *
 * One descriptor rides with one message.  The mechanisms have nothing in
 * common between the platforms -- SCM_RIGHTS on the POSIX socketpair;
 * DuplicateHandle or WSADuplicateSocketW through the child's process
 * handle on Windows -- so each branch of the platform #if below defines
 * the same three operations, and all the code that is NOT
 * platform-specific (the child's sender here, the relays' delivery) uses
 * only those:
 *
 *   __xproc_fd_send(ch, msg, len, fd, peer)
 *	Send one fd-marked frame.  The caller keeps `fd`.  `peer` is the
 *	process to duplicate INTO (the parent sending to its child) or
 *	NULL, and POSIX ignores it: there the kernel duplicates.
 *
 *   __xproc_fd_recv(ch, &msg, &len, max, timeout, &fd, &sock, peer)
 *	xtc_net_recv_frame that also yields a descriptor: *fd is the
 *	receiver's own (-1 for a plain frame) and *sock says closing it
 *	needs closesocket().  `peer` is the process to duplicate OUT OF
 *	(the parent receiving from its child), NULL in the child.
 *
 *   __xtc_fdpass_close(fd, sock)
 *	Close one nobody took ownership of.  Declared in proc_int.h
 *	because proc.c's envelope teardown calls it (that is where a
 *	message freed unread closes its descriptor), and defined in each
 *	platform branch below, where that platform's headers are: a
 *	Windows socket needs closesocket() and a handle CloseHandle(),
 *	while POSIX closes every descriptor kind with close(2).
 *
 *   __xproc_fd_sock(fd)
 *	Is `fd` a descriptor kind whose close differs?  A receiver is
 *	handed a bare int (xtc_msg_info_t.fd), not the kind, so library
 *	code that must release one asks here.  Always 0 on POSIX, where
 *	the question does not arise.
 */

static int __xproc_fd_send(int ch, const void *msg, size_t len, int fd,
    void *peer);
static int __xproc_fd_recv(int ch, void **msg, size_t *len, size_t max_len,
    int64_t timeout_ns, int *out_fd, int *out_sock, void *peer);
static int __xproc_fd_sock(int fd);

/*
 * Deliver one received frame, and the descriptor it brought if any, into
 * a receiver's mailbox.  Shared by the child's pump and both shadows, so
 * the fd ownership rule has ONE implementation.
 *
 * *frame is set to NULL when the mailbox took the buffer, so the caller
 * frees it exactly when it still owns it (xtc_send_wait copies, the owned
 * sends move).  `fd` is taken on the same terms: on XTC_OK it is the
 * library's, and the receiver gets it through xtc_recv_match_info or a free
 * path closes it; on an error this closes it here, so a receiver that has
 * gone away costs a descriptor rather than leaking one.
 *
 * `wait` asks for xtc_send_wait's back-pressure, which is what the
 * parent's relay wants: parking there stops it reading the channel, so
 * the channel fills and the child's next send blocks in turn.  An
 * fd-carrying message does NOT wait, because xtc_send_wait retries by
 * re-sending the payload and an ancillary descriptor cannot be re-sent;
 * it is offered once, and a full mailbox refuses it and loses the
 * descriptor.  That is the one case where an fd message is dropped where
 * a plain one would have waited, and xtc_xproc(3) says so.
 *
 * `kind` says which side this is.  The parent's relay marks what a child
 * sent (XTC_MK_RELAYED), so that no child can drain a part of its parent.
 * The child's side passes on what its parent sent as an application's
 * message (XTC_MK_APP), the parent's drain request included.
 */
static int
__xproc_relay_deliver(xtc_pid_t to, void **frame, size_t flen, int fd,
    int fd_sock, int wait, int kind)
{
	int rc;

	/* A relay forwards the other side's own messages, so they keep
	 * USER admission: the channel's back-pressure bounds them. */
	if (fd >= 0) {
		/* XTC_USER_SEND_OK: forwarded, offered once (above). */
		rc = __xtc_send_owned_fd(to, *frame, flen, fd, fd_sock, kind);
		if (rc == XTC_OK)
			*frame = NULL;
		else
			__xtc_fdpass_close(fd, fd_sock);
		return rc;
	}
	if (*frame == NULL || flen == 0)
		return XTC_OK;        /* nothing to deliver */
	/* XTC_USER_SEND_OK: forwarded, waits for room. */
	if (wait)
		return __xtc_send_wait_kind(to, *frame, flen, -1, kind);
	/* XTC_USER_SEND_OK: forwarded; a refusal is the caller's. */
	if ((rc = __xtc_send_user(NULL, to, *frame, flen, *frame, kind)) ==
	    XTC_OK)
		*frame = NULL;
	return rc;
}

/* ---- child side (shared by both platforms) -------------------------
 *
 * The child-runtime pump procs use only portable primitives (xtc_recv,
 * xtc_send, xtc_net_recv_frame, xtc_monitor, xtc_down_info), so
 * they live above the platform split and are used by both the POSIX and
 * Windows xtc_xproc_child_main. */

/* Delivered to the child root proc as its arg: the copied spawn arg. */
struct child_root_ctx {
	xtc_xproc_root_fn root_fn;
	void             *arg;      /* copy of the parent's arg bytes */
};

/*
 * The child's end of the control channel, published by
 * xtc_xproc_child_main for xtc_xproc_parent_send (2.4).  A child process
 * has exactly one, and only its own runtime writes this, so a plain
 * atomic is enough; -1 means "this process is not an xtc_xproc child".
 *
 * On POSIX this is a dup(2) of the channel, not the pump's own fd: a
 * sender that finds the socket full parks for writability, the pump is
 * parked on the channel for readability on the same loop, and the loop
 * keeps one registration per fd number.  With the pump's fd the
 * sender's park was refused and the send failed (davros report 57).
 * The dup is the same socket under its own number, so the two waits do
 * not collide.
 */
static int64_t __xproc_child_ctrl = -1;

/*
 * Serializes the child's writes to the control channel.  The parent's
 * reader takes whole frames, so two procs calling
 * xtc_xproc_parent_send() at once must not interleave their bytes in
 * one.  The parent needs no such lock: its sends come from the one proc
 * that owns the handle.
 *
 * An xtc_amutex, not a pthread mutex: xtc_net_send_frame PARKS the
 * calling fiber when the channel is not writable, and a plain mutex held
 * across that park blocks the whole OS thread, so a second sender fiber
 * on the same loop could never run to drain it -- a self-deadlock.  The
 * amutex parks the waiter instead.  Created once, lazily, and never
 * destroyed, which is right for a process-global.
 */
static xtc_amutex_t *__xproc_child_send_lock;
static __os_once_t   __xproc_child_send_once = XTC_OS_ONCE_INIT;

static void
__xproc_child_send_lock_init(void)
{
	(void)xtc_amutex_create(&__xproc_child_send_lock);
}

/* The child's root proc: run the user's root_fn with its arg.  Messages
 * the parent sends with xtc_xproc_send are delivered to THIS proc's
 * mailbox by the relay below, so root_fn just xtc_recv()s them. */
static void
child_root_proc(void *a)
{
	struct child_root_ctx *c = a;
	c->root_fn(c->arg);
}

/*
 * How long the child gives its root proc to finish after the parent has
 * gone, before the process leaves anyway.  The same bound
 * xtc_xproc_destroy gives SIGTERM before SIGKILL, for the same reason:
 * a shutdown that cannot be relied on to finish is not a shutdown.
 */
#define XPROC_TERM_WAIT_NS  (2LL * 1000 * 1000 * 1000)

/*
 * Exit status of a child whose parent died and whose root proc did not
 * finish within XPROC_TERM_WAIT_NS.  It extends the XPROC_CHILD_E_*
 * start-up block (250..253, defined with the re-exec child below) and is
 * distinct from every code already in use: the loop-create failure path
 * returns 240 - XTC_E_*, i.e. 241..249, so 254 is the next free value
 * above the block and below 255.  A monitor that sees exit code 254
 * knows the child was abandoned by its parent AND outstayed the grace
 * period, which no other path reports.  Nothing receives it in the usual
 * case -- the parent that would have is dead -- but it reaches a process
 * supervisor (systemd, an init container) and a wait()ing shell, which
 * is the point.
 */
#define XPROC_CHILD_E_PARENT_GONE  254

/*
 * Exit status of a child that ended because its control channel did,
 * ORDERLY: the pump reported it, the link carried NOCONNECTION to the
 * root, and the loop drained.  The companion of 254 above, which means
 * the same cause but a root that had to be cut off.
 *
 * It needs a value of its own because the pump used to store
 * XTC_DOWN_KIND_NOCONNECTION here, which is a KIND constant (4) and not
 * an exit status, so the child reported "exited 4" -- a plausible
 * application code, and the one thing a reader could not tell it from.
 * The kind belongs in the DOWN, where __xtc_exit_self_kind already puts
 * it, and a status is for whoever can only see a status.
 *
 * 240 is the last free value below the loop-create block (241..249 =
 * 240 - XTC_E_*, which cannot yield 240 itself since that path runs only
 * when the rc is an error), so the four causes stay grouped and distinct:
 * 240 the channel ended, 241..249 the loop would not start, 250..253 the
 * re-exec child could not reach its entry, 254 the parent died and the
 * root overstayed.
 *
 * WHO SEES WHICH.  A parent that is alive reads its child's fate from
 * the DOWN its shadow reports, where this path arrives as kind=EXIT with
 * exit_code 240.  It is not kind=NOCONNECTION, because the only channel
 * a shadow has for the kind is the waitpid status, and a process that
 * exits has exited; NOCONNECTION on the parent side means the parent
 * could not learn the fate at all.  A parent that is DEAD reads nothing,
 * and the status is then for the process supervisor above it.
 */
#define XPROC_CHILD_E_CHANNEL_GONE  240

/* Child pump proc: forward each parent frame into the root proc's
 * mailbox, and stop when the root proc goes DOWN (so the child can
 * exit).  Runs as a fiber, so recv_frame parks rather than blocking the
 * OS thread. */
struct child_pump_ctx {
	int                   ctrl_fd;
	xtc_pid_t             root;
	int                  *exit_code;  /* written with the root's exit reason */
	struct child_root_ctx *rctx;      /* the pump spawns the root (below) */
	xtc_loop_t           *loop;      /* the child runtime's one loop */
	int                   spawn_rc;   /* != XTC_OK if that spawn failed */
};

/*
 * The hard bound on a child whose parent has gone (report 28, item 3).
 *
 * Runs on its OWN OS thread, detached, and calls only getppid,
 * __os_sleep_ns and _Exit.  That is deliberate: the cases this exists
 * for include a WEDGED loop -- a root blocked in a C call off the fiber,
 * which a link cannot kill, or a loop thread stuck so that no fiber ever
 * runs again -- so a timer, an alarm or the pump fiber itself could all
 * be starved by exactly the condition being bounded.  A plain thread on
 * the real clock cannot be.
 *
 * It watches for the parent's death ITSELF rather than waiting to be
 * armed by the pump, because the pump is one of the things that can be
 * wedged: a loop that seizes up BEFORE the parent dies would never arm
 * anything, and that is precisely the orphan this must prevent.
 *
 * The parent is gone when getppid() stops returning the value recorded
 * at start-up.  Not "when it returns 1": under a PID namespace, or an
 * ancestor that has claimed PR_SET_CHILD_SUBREAPER, a reparented child
 * gets the subreaper's pid rather than 1, and a test against 1 would
 * wait for ever.
 *
 * Then, and only then, the grace period runs.  Waiting it out HERE is
 * what lets the orderly path keep its promises: the pump's NOCONNECTION
 * exit, the link that kills a non-trapping root, and the cleanup a root
 * that called xtc_proc_trap_exit(1) is documented to get, all have the
 * whole of XPROC_TERM_WAIT_NS to finish in.  In the normal case they
 * finish in milliseconds and this thread dies with the process, never
 * reaching the _Exit.
 *
 * _Exit, not exit: no atexit handler, no stdio flush, nothing that takes
 * a lock another (possibly wedged) thread may hold.  C11's _Exit rather
 * than POSIX _exit because this sits above the platform split; neither
 * runs atexit handlers.  By the time it fires the parent is gone, so
 * there is nobody to report to and nothing worth flushing.
 */
#define XPROC_PARENT_POLL_NS  (100LL * 1000 * 1000)

/*
 * How the watch recognises a dead parent, per platform.
 *
 * POSIX: getppid() stops returning the value recorded at start-up.  NOT
 * "returns 1": under a PID namespace, or an ancestor that has claimed
 * PR_SET_CHILD_SUBREAPER, a reparented child gets the subreaper's pid
 * rather than 1, and a test against 1 would wait for ever.
 *
 * Windows: there is no getppid() and a parent's pid is not a stable
 * handle, so the watch is armed by the control socket's reader thread
 * instead (it is the thing that notices the closed channel) and this
 * only enforces the bound.  __xproc_win_parent_gone is the flag it sets.
 */
#if defined(_WIN32)
static int __xproc_win_parent_gone;

static int
child_parent_has_gone(long start_ppid)
{
	(void)start_ppid;
	return xtc_atomic_load_i32(&__xproc_win_parent_gone,
	    xtc_mo_acquire) != 0;
}
#else
static int
child_parent_has_gone(long start_ppid)
{
	return (long)getppid() != start_ppid;
}
#endif

static void *
child_parent_gone_thread(void *a)
{
	long start_ppid = (long)(intptr_t)a;

	while (!child_parent_has_gone(start_ppid))
		(void)__os_sleep_ns(XPROC_PARENT_POLL_NS);
	(void)__os_sleep_ns(XPROC_TERM_WAIT_NS);
	_Exit(XPROC_CHILD_E_PARENT_GONE);
	return NULL;   /* unreached */
}

/*
 * Start that watch.  Returns XTC_OK if it is running.
 *
 * The thread is detached and never cancelled: a child process exists to
 * serve one parent, so there is no state in which watching for that
 * parent's death stops being the right thing to do.
 *
 * A caller that cannot start it keeps a child that works but has lost
 * its backstop, which is why the failure is LOGGED by the caller rather
 * than swallowed: without it a thread-limit EAGAIN would silently drop a
 * documented guarantee.  It is not fatal, because the orderly path (the
 * pump's NOCONNECTION exit on channel close) is independent of this
 * thread and covers every case but a wedged loop.
 */
static int
child_watch_parent(void)
{
	__os_thread_t thr;
	long start_ppid = 0;
	int rc;

#if !defined(_WIN32)
	start_ppid = (long)getppid();
#endif
	memset(&thr, 0, sizeof thr);
	rc = __os_thread_create(&thr, child_parent_gone_thread,
	    (void *)(intptr_t)start_ppid);
	if (rc == XTC_OK)
		(void)__os_thread_detach(&thr);
	return rc;
}

#if !defined(_WIN32)
static void
child_pump_proc(void *a)
{
	struct child_pump_ctx *pp = a;
	uint64_t ref = 0;

	/*
	 * Spawn the root AND monitor it atomically.  It used to be spawned by
	 * xtc_xproc_child_main and monitored here afterwards -- a race: a root
	 * that exits before the pump first runs (any short-lived child) is
	 * already gone when xtc_monitor is called, so the pump gets a
	 * synthesized NOPROC DOWN whose reason is XTC_DOWN_NOPROC (-100000),
	 * and the child process exits with that value & 0xff = 96.  Every
	 * short-lived child's real exit status was lost that way -- measured:
	 * exit(0), exit(1) and exit(11) all reached the parent as 96.
	 * xtc_proc_spawn_monitor establishes the monitor before the root can
	 * run, so its DOWN carries its real reason.
	 */
	pp->spawn_rc = xtc_proc_spawn_monitor(pp->loop,
	    child_root_proc, pp->rctx, NULL, &pp->root, &ref);
	if (pp->spawn_rc != XTC_OK)
		return;

	/*
	 * LINK the root to this pump as well (report 28), so the root's fate
	 * follows the pump's when the parent goes away.  The monitor above
	 * stays: it is what reads the root's real exit reason for the normal
	 * case, and a link EXIT to a trapping peer does not carry the kind.
	 *
	 * Trapping exits here is what makes the pair work.  A link is
	 * bidirectional, so without the trap the ROOT's own abnormal exit
	 * would kill this pump before it could read the monitor's DOWN, and
	 * the child would lose the exit status it exists to report.  With the
	 * trap, the root's exit arrives as an ordinary message (the
	 * DOWN-decoding below already handles it) and the link's force acts
	 * only in the direction wanted here: the pump dies, the root is
	 * killed with it.
	 */
	(void)xtc_proc_trap_exit(1);
	(void)xtc_link(pp->root);

	for (;;) {
		void *frame = NULL;
		size_t flen = 0;
		int ffd = -1, fsock = 0;
		int frc;

		/* Wait up to a short slice for a parent frame; a timeout lets
		 * us re-check whether the root proc has exited (its DOWN also
		 * lands in our mailbox, but recv_frame only reads the fd).
		 * Capped at XTC_XPROC_MSG_MAX, as the parent's own reader is:
		 * without the cap an out-of-step or hostile parent could make
		 * this allocate up to the 31-bit maximum. */
		frc = __xproc_fd_recv(pp->ctrl_fd, &frame, &flen,
		    XTC_XPROC_MSG_MAX, 50LL * 1000 * 1000, &ffd, &fsock, NULL);
		if (frc == XTC_OK) {
			/* Into the root's mailbox, with the descriptor it
			 * carried if any.  A plain frame waits for room, as the
			 * parent's relay does: parked here the pump stops
			 * reading, the channel fills, and the parent's
			 * xtc_xproc_send blocks.  The root's exit ends the wait
			 * (XTC_E_INVAL), and its DOWN then ends the pump. */
			(void)__xproc_relay_deliver(pp->root, &frame, flen, ffd,
			    fsock, ffd < 0, XTC_MK_APP);
			if (frame != NULL)
				__os_free(frame);
			continue;
		}
		if (frc == XTC_E_AGAIN) {
			/* No frame this slice.  Did the root proc exit?  Drain
			 * any DOWN sitting in our mailbox. */
			void *m = NULL; size_t mn = 0;
			if (xtc_recv(&m, &mn, 0) == XTC_OK) {
				xtc_down_info_t di = XTC_DOWN_INFO_INIT;
				if (xtc_down_info(m, mn, &di) == XTC_OK &&
				    pp->exit_code != NULL)
					*pp->exit_code = di.reason;
				if (m) __os_free(m);
				return;   /* root gone -> stop pumping */
			}
			continue;
		}
		if (frame != NULL) __os_free(frame);
		/*
		 * One frame could not be received, but the channel is still
		 * there: lose the frame and keep the child.
		 *
		 * These two codes are LOCAL and RECOVERABLE.  XTC_E_IO is a
		 * descriptor the kernel would not install -- ordinary once
		 * this process is near RLIMIT_NOFILE, since recvmsg then
		 * reports MSG_CTRUNC (measured on Linux 6.12) -- or a frame
		 * whose marker and descriptor disagree.  XTC_E_NOMEM is a
		 * payload this process could not allocate.  Neither says
		 * anything about the parent, which is holding the other end
		 * throughout, so ending the process here and reporting
		 * NOCONNECTION would both destroy a working child and tell its
		 * supervisor a falsehood.  __xtc_net_recv_frame_fd leaves the
		 * stream at the next frame's header for exactly these two, so
		 * reading on is sound; when it cannot it reports XTC_E_RANGE
		 * instead, which falls through below.
		 *
		 * This cannot spin.  Each pass through here consumed a whole
		 * frame, so the loop is paced by what the parent sends just as
		 * the success path is, and a peer sending nothing but bad
		 * frames costs one frame's work per frame rather than an
		 * unbounded run of retries on the same bytes.
		 *
		 * The log is the only trace a lost frame leaves: the root sees
		 * no message and the parent gets no error, so without it a
		 * descriptor that vanished at the fd limit would be invisible.
		 */
		if (frc == XTC_E_IO || frc == XTC_E_NOMEM) {
			xtc_logf(XTC_LOG_WARN,
			    "xtc_xproc child: lost one inbound frame ({}); the "
			    "channel is intact and the child continues", frc);
			continue;
		}
		/*
		 * The channel is finished: the PARENT is gone (it crashed, was
		 * SIGKILLed, or exited without destroying the handle), the peer
		 * is out of step, or the socket failed in a way that leaves the
		 * stream's position unknown.  Shut the child down, which is
		 * what xtc_xproc.h has always promised and what until now did
		 * not happen -- a root parked in xtc_recv(-1) kept the loop
		 * alive, so the process was reparented to init still holding
		 * whatever it held (davros report 28: a device child kept the
		 * GPU).
		 *
		 * The codes that reach here: XTC_E_INVAL is end-of-channel,
		 * XTC_E_RANGE is a peer out of step (a length past the cap, or
		 * a frame that could not be drained), and XTC_E_INTERNAL is an
		 * unexpected socket errno.  The last is the least precise and
		 * is terminal deliberately: its dominant cause on this channel
		 * is ECONNRESET, which IS the parent's death, and after it the
		 * stream's position is unknown, so there is no reading on from
		 * it.  A transient errno would end the child under a label it
		 * does not quite deserve, which is why it is logged.
		 *
		 * Three mechanisms, weakest assumption last:
		 *   1. The bound, already running since child_main,
		 *      covers everything below it: a root that traps exits
		 *      and never finishes, or one blocked in a C call off
		 *      the fiber where no link can reach it, still sees the
		 *      process leave within XPROC_TERM_WAIT_NS of the
		 *      parent's death.
		 *   2. Exit with NOCONNECTION as both reason and kind, the
		 *      pair the parent's shadow uses for "the child's fate is
		 *      unknowable".  In the child it states the converse: the
		 *      parent is unreachable.  The link then kills a root
		 *      that does not trap exits, the loop goes idle, and the
		 *      process exits; a root that called
		 *      xtc_proc_trap_exit(1) receives the EXIT as a message
		 *      and may clean up, inside that bound.
		 */
		if (frc == XTC_E_INTERNAL)
			xtc_logf(XTC_LOG_WARN,
			    "xtc_xproc child: the control channel failed ({}); "
			    "ending this child as unreachable", frc);
		if (pp->exit_code != NULL)
			*pp->exit_code = XPROC_CHILD_E_CHANNEL_GONE;
		(void)__xtc_exit_self_kind(XTC_DOWN_KIND_NOCONNECTION,
		    XTC_DOWN_KIND_NOCONNECTION);
		return;
	}
}
#endif

/* ---- child-to-parent messages (2.4) --------------------------------
 *
 * A socketpair (POSIX) and a loopback TCP pair (Windows) are both
 * bidirectional, so the child answers on the SAME channel the parent's
 * xtc_xproc_send uses.  Each direction has one reader and one writer, so
 * the two never interleave with each other; only the child's own
 * concurrent senders need the lock above.
 *
 * On the parent, xtc_xproc_recv_from arms the SHADOW proc to read those
 * frames and deliver each into a receiver's mailbox.  Having the shadow
 * -- the proc whose exit IS the child's DOWN -- do the relaying is what
 * makes the ordering a fact rather than a hope: the messages and the
 * DOWN come from one pid, into one mailbox, and the shadow exits only
 * after its last delivery, so the DOWN is necessarily last.
 */

/*
 * The child's send, with or without a descriptor: the body both
 * xtc_xproc_parent_send and xtc_xproc_parent_send_fd share.  fd < 0 is
 * the plain frame.
 *
 * The amutex serializes the child's senders for the same reason it
 * always did (the parent's reader takes whole frames), and that now also
 * keeps one frame's ancillary descriptor with its own header.
 */
static int
__xproc_child_send(const void *msg, size_t len, int fd)
{
	int64_t ch;
	int rc;

	if (len > 0 && msg == NULL)
		return XTC_E_INVAL;
	if (len > XTC_XPROC_MSG_MAX)
		return XTC_E_RANGE;
	if (xtc_atomic_load_i64(&__xproc_child_ctrl, xtc_mo_acquire) < 0)
		return XTC_E_STATE;   /* not an xtc_xproc child */
	(void)__os_call_once(&__xproc_child_send_once,
	    __xproc_child_send_lock_init);
	if (__xproc_child_send_lock == NULL)
		return XTC_E_NOMEM;
	if ((rc = xtc_amutex_lock(__xproc_child_send_lock, -1)) != XTC_OK)
		return rc;
	/* Again under the lock: __xproc_child_unpublish closes the number only
	 * while it holds the lock, so a sender never writes to a closed
	 * (or reused) descriptor. */
	ch = xtc_atomic_load_i64(&__xproc_child_ctrl, xtc_mo_acquire);
	if (ch < 0)
		rc = XTC_E_STATE;     /* the child is ending */
	else if (fd < 0)
		rc = xtc_net_send_frame((int)ch, msg, len);
	else
		rc = __xproc_fd_send((int)ch, msg, len, fd, NULL);
	(void)xtc_amutex_unlock(__xproc_child_send_lock);
	return rc;
}

int
xtc_xproc_parent_send(const void *msg, size_t len)
{
	return __xproc_child_send(msg, len, -1);
}

int
xtc_xproc_parent_send_fd(const void *msg, size_t len, int fd)
{
	if (fd < 0)
		return XTC_E_INVAL;
	return __xproc_child_send(msg, len, fd);
}

/*
 * How long a relaying shadow waits on the channel before it checks
 * whether the child has exited: the longest an exit waits to be seen
 * while something other than the child holds the channel open.
 */
#define XPROC_INBOX_SLICE_NS  (20LL * 1000 * 1000)

/*
 * How long a shadow that relays nothing waits for the child before it
 * reads its own mailbox, which is where a linked caller's exit lands:
 * the longest a dying linker's child waits to be told.  A shadow wakes
 * ten times a second for it, which costs nothing next to the child.
 */
#define XPROC_LINK_SLICE_NS   (100LL * 1000 * 1000)

/*
 * __shadow_linker_died --
 *	Take everything in the shadow's mailbox and return 1 if it held a
 *	linked proc's ABNORMAL exit.  Waits up to timeout_ns for the first
 *	message, then takes the rest without waiting.
 *
 *	The shadow traps exits, so a linker's exit arrives here as an EXIT
 *	message instead of killing it.  The rule is xtc_link's (BEAM): an
 *	abnormal exit (a kill, a nonzero code) travels down a link, and a
 *	normal one does not.  The caller acts on a 1 by half-closing the
 *	parent's end of the channel (see shadow_proc).  Anything else here
 *	(a normal exit, a stray message) is dropped, with the descriptor it
 *	carried, if any.
 */
static int
__shadow_linker_died(int64_t timeout_ns)
{
	int died = 0;

	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    timeout_ns) != XTC_OK)
			return died;
		timeout_ns = 0;
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK && di.reason != 0)
			died = 1;
		if (mi.fd >= 0)
			__xtc_fdpass_close(mi.fd, __xproc_fd_sock(mi.fd));
		__os_free(m);
	}
}

/*
 * Send the receiver that asked for it (xtc_xproc_notify_end) the
 * channel's end notice, once: *end_to is the receiver, set to NONE once
 * it is sent.  A shadow calls it when its relay reads the end of the
 * channel, and again just before it exits, which is a no-op if the first
 * call sent it.  The notice comes from the shadow, as the frames and the
 * DOWN do, so it is queued after the last frame and before the DOWN
 * (DELIVERY rules 1 and 2 in xtc_proc.h).  A receiver already gone has
 * no use for it.
 */
static void
__shadow_send_end(xtc_pid_t *end_to)
{
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		xtc_pid_t from;
	} XTC_PACKED end;
	XTC_PACK_POP

	if (xtc_pid_is_none(*end_to))
		return;
	end.kind = 'H';
	end.from = xtc_self();
	/* XTC_CONTROL_BOUND: one per child, to the receiver that asked. */
	(void)__xtc_send_control(NULL, *end_to, &end, sizeof end, NULL,
	    XTC_MK_SYS);
	*end_to = XTC_PID_NONE;
}

#if !defined(_WIN32)

#include <sys/wait.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>   /* _NSGetExecutablePath */
#endif

int __xtc_osproc_fds_gone(const xtc_osproc_t *p); /* osproc.c */

/*
 * POSIX fd passing: the kernel does the duplicating, in SCM_RIGHTS
 * ancillary data on the channel's AF_UNIX socketpair.  So there is no
 * peer process to name (the `peer` argument is unused here), the
 * receiver's descriptor IS what recvmsg installed, and every descriptor
 * kind closes with close(2) (so *out_sock is always 0).
 *
 * __xtc_net_send_frame_fd / __xtc_net_recv_frame_fd (src/io/io_net.c)
 * hold the wire format and the hazards: the fd attached to the frame's
 * HEADER so a short read cannot separate them, MSG_CMSG_CLOEXEC where it
 * exists, a truncated cmsg refused, and a descriptor on an unmarked frame
 * (or an unmarked frame with one) refused as a protocol violation.
 */
int __xtc_net_send_frame_fd(int fd, const void *buf, size_t len, int pass_fd);
int __xtc_net_recv_frame_fd(int fd, void **out, size_t *out_len,
    size_t max_len, int64_t timeout_ns, int *out_fd);

static int
__xproc_fd_send(int ch, const void *msg, size_t len, int fd, void *peer)
{
	(void)peer;
	return __xtc_net_send_frame_fd(ch, msg, len, fd);
}

static int
__xproc_fd_recv(int ch, void **msg, size_t *len, size_t max_len,
    int64_t timeout_ns, int *out_fd, int *out_sock, void *peer)
{
	(void)peer;
	*out_sock = 0;
	return __xtc_net_recv_frame_fd(ch, msg, len, max_len, timeout_ns,
	    out_fd);
}

void
__xtc_fdpass_close(int fd, int fd_sock)
{
	(void)fd_sock;   /* one close(2) for every descriptor kind */
	if (fd >= 0)
		(void)xtc_fs_close(fd);
}

static int
__xproc_fd_sock(int fd)
{
	(void)fd;
	return 0;        /* close(2) does not care what it is */
}

/*
 * The descriptor a channel's senders write through: a close-on-exec
 * dup(2) of the channel, or -1.  A sender that meets a full socket parks
 * for writability while the channel's reader (the child's pump, the
 * parent's shadow) may be parked on the channel for readability on the
 * same loop, and every io backend keys its registrations by descriptor
 * number, so one number cannot carry both waits.  The dup is the same
 * socket, so frames, SCM_RIGHTS, a shutdown and end-of-channel behave as
 * they do on the original; end-of-channel needs both of an end's
 * descriptors closed, which its owner does.
 */
static int
__xproc_sender_fd(int ch)
{
	return fcntl(ch, F_DUPFD_CLOEXEC, 0); /* XTC_BLOCKING_OK: dup */
}

/*
 * Keep a channel end visible to macOS's unix socket garbage collector.
 *
 * XNU's unp_gc() marks reachable files starting only from files that are
 * themselves IN FLIGHT (its unp_msghead list), and scans a socket's
 * receive queue only once that socket is marked.  A channel end that just
 * sits in this process's descriptor table is never visited, so a
 * descriptor queued on it whose sender has closed its own copy looks
 * unreachable, and the collector flushes it: a passed socket arrives
 * empty and reads end-of-file (measured on macOS 15, 50 of 50 runs; the
 * collector runs whenever any unix socket on the system is freed).
 *
 * Sending the end over a private socketpair and leaving that message
 * queued puts it in flight while this process still holds it, which makes
 * it a root of the mark phase: its queue, and every descriptor waiting
 * there, is then marked reachable.  It costs one descriptor (the pair's
 * receiving end, returned here) and one in-flight reference per channel
 * end, held for the channel's life and released by closing the returned
 * descriptor, which discards the queued message.  Linux and FreeBSD
 * start their collectors from every unix socket and need none of this,
 * so elsewhere this returns -1.
 *
 * What must be anchored is the end whose RECEIVE queue holds the passed
 * descriptor; anchoring the passer's own end instead does nothing
 * (measured: 0 of 50 delivered, .agent/p173/upstream/
 * macos-scm-rights-inflight/fdsock_gc.c mode J).  Each process anchors
 * the end it holds, because each end receives in one direction: the
 * parent's for xtc_xproc_parent_send_fd, the child's for
 * xtc_xproc_send_fd.
 *
 * A failure is not fatal: the channel works without it and only an
 * early-closed passed socket is at risk, so it is logged and skipped.
 */
static int
__xproc_gc_anchor(int ch)
{
#if defined(__APPLE__)
	int sv[2];

	if (xtc_inject_has_attachment("xproc.gc_anchor.fail")) {
		xtc_logf(XTC_LOG_WARN, "xtc_xproc: no gc anchor for the "
		    "channel (refused by an injection point)");
		return -1;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		xtc_logf(XTC_LOG_WARN, "xtc_xproc: no gc anchor for the "
		    "channel (socketpair errno {})", errno);
		return -1;
	}
	if (__xtc_net_send_frame_fd(sv[1], NULL, 0, ch) != XTC_OK) {
		xtc_logf(XTC_LOG_WARN, "xtc_xproc: no gc anchor for the "
		    "channel (send failed)");
		(void)close(sv[0]);
		(void)close(sv[1]);
		return -1;
	}
	(void)close(sv[1]);
	(void)fcntl(sv[0], F_SETFD, FD_CLOEXEC); /* XTC_BLOCKING_OK: fd flag */
	return sv[0];
#else
	(void)ch;
	return -1;
#endif
}

/*
 * The fork'd child's osproc handle, shared by the xtc_xproc handle and
 * (once xtc_xproc_monitor / xtc_xproc_link creates one) the SHADOW proc that parks
 * in xtc_osproc_wait on it.  Refcounted, and freed by whichever releases
 * it LAST.
 *
 * Why: xtc_xproc_destroy used to free the osproc outright while the shadow
 * was still parked in xtc_osproc_wait(os) -- when the child later exited,
 * the shadow woke and read the freed struct (heap-use-after-free, caught
 * by ASan; a non-ASan run printed a normal DOWN and looked fine, which is
 * how it shipped).  With a count, destroy drops only its own reference.
 */
struct __xproc_os {
	xtc_osproc_t *os;
	int refs;
	int gc_anchor;   /* __xproc_gc_anchor of the channel, or -1 */
};

static void
__xproc_os_release(struct __xproc_os *h)
{
	if (h == NULL)
		return;
	if (xtc_atomic_fetch_sub_i32(&h->refs, 1, xtc_mo_acq_rel) == 1) {
		if (h->gc_anchor >= 0 && !__xtc_osproc_fds_gone(h->os))
			(void)close(h->gc_anchor);
		xtc_osproc_destroy(h->os);
		__os_free(h);
	}
}

struct xtc_xproc {
	xtc_loop_t        *loop;
	xtc_osproc_t      *os;       /* == hold->os; kept for the accessors */
	struct __xproc_os *hold;     /* refcounted owner of os */
	int                ctrl_fd;  /* parent end (owned by os) */
	int                send_fd;  /* __xproc_sender_fd of it (ours) */
	xtc_pid_t          shadow;   /* local proc mirroring the child's fate */
	int                have_shadow;
	/* xtc_xproc_recv_from: the proc the shadow relays child messages to
	 * (XTC_PID_NONE = none, the shadow only waits for the exit). */
	xtc_pid_t          inbox_to;
	int                notify_end; /* xtc_xproc_notify_end was called */
};


/*
 * Why there is NO kernel parent-death signal here (report 28, item 4).
 *
 * Linux PR_SET_PDEATHSIG and FreeBSD PROC_PDEATHSIG_CTL look like the
 * right backstop, and the first version of this change used
 * PDEATHSIG(SIGKILL).  It is wrong, and measurably so: the kernel
 * delivers that signal the instant the parent dies, which is BEFORE the
 * pump can report NOCONNECTION and before a root that called
 * xtc_proc_trap_exit(1) can run the cleanup this feature documents.
 * Measured, one binary and two entries differing only in whether the
 * root disarms the setting: armed, no cleanup ran at all; disarmed, the
 * root received kind=4 reason=4 and its cleanup completed.  A SIGKILL
 * cannot be caught, so there is no arming of it that preserves the
 * grace period.
 *
 * A catchable signal was considered and rejected: it would land on
 * whichever thread the kernel picks, the runtime masks signals on its
 * own threads (see __os_pthread_create_masked), and a handler would
 * then have to hand the event to the loop -- which is exactly the
 * mechanism that cannot be relied on when the loop is wedged, so it
 * would buy nothing the pump does not already do.
 *
 * What replaces it is child_watch_parent(): a detached thread that polls
 * getppid() and enforces the SAME bound without pre-empting the orderly
 * path.  It is strictly more portable too -- macOS and illumos have no
 * kernel equivalent at all, so they would have needed this anyway, and
 * now every POSIX platform takes one code path.
 */

/*
 * In a child that xtc_osproc_spawn forked: this process's parent is not
 * the one that __xproc_child_ctrl leads to, so xtc_xproc_parent_send
 * refuses until xtc_xproc_child_main publishes a channel of its own.
 *
 * PUBLIC: void __xtc_xproc_forked __P((void));
 */
void
__xtc_xproc_forked(void)
{
	xtc_atomic_store_i64(&__xproc_child_ctrl, -1, xtc_mo_relaxed);
}

/*
 * Withdraw the senders' descriptor published by xtc_xproc_child_main and
 * close it.  A plain OS thread may still be inside a send (blocked on a
 * full channel) after the loop has ended, so the close waits for the lock
 * that send holds; the -1 goes in first, so a sender queued behind it
 * finds XTC_E_STATE instead of the number.
 *
 * shortcut: the wait is bounded by XPROC_TERM_WAIT_NS, and a send still
 * blocked after that keeps the descriptor, which then stays open until
 * the process exits (every library path exits right after this); a
 * caller of xtc_xproc_child_main that goes on running would need the
 * send to be interruptible to get it back.
 */
static void
__xproc_child_unpublish(int send_fd)
{
	__xtc_crash_channel_set(-1);
	xtc_atomic_store_i64(&__xproc_child_ctrl, -1, xtc_mo_release);
	(void)__os_call_once(&__xproc_child_send_once,
	    __xproc_child_send_lock_init);
	if (__xproc_child_send_lock == NULL) {
		(void)close(send_fd);  /* no sender can have loaded it */
		return;
	}
	if (xtc_amutex_lock(__xproc_child_send_lock, XPROC_TERM_WAIT_NS) !=
	    XTC_OK)
		return;
	(void)close(send_fd);
	(void)xtc_amutex_unlock(__xproc_child_send_lock);
}

/* Runs in the fork'd child (from the osproc fn trampoline).  Stands up a
 * child runtime, spawns the root proc + a pump proc that forwards parent
 * frames into the root's mailbox and watches for the root's exit, then
 * runs the loop until both finish.  Exits with the root proc's reason. */
int
xtc_xproc_child_main(int ctrl_fd, xtc_xproc_root_fn root_fn, void *arg)
{
	xtc_loop_t *loop = NULL;
	struct child_root_ctx rctx;
	struct child_pump_ctx pctx;
	int exit_code = 0;
	int gc_anchor;
	int send_fd;
	int rc;
	int64_t nap = 1000 * 1000LL;          /* start-up retry: 1 ms, doubling */
	int64_t slept = 0;

	if (root_fn == NULL) return 2;
	/* A fork of an xproc child inherits its parent's channel slot; this
	 * process's own channel replaces it below. */
	__xtc_crash_channel_set(-1);
	/*
	 * Start watching for the parent's death before anything else can
	 * block.  It goes first because a child that cannot even stand up
	 * its runtime (the loop-create retry below can take 2 s) must still
	 * leave when its parent does, and because the watch must already be
	 * running if the loop is going to wedge.
	 *
	 * A failure here is not fatal but must not be silent: the child goes
	 * on without its backstop, so the orderly path still ends it when the
	 * channel closes and only the WEDGED-loop case is lost.  Ending the
	 * child instead would trade a rare degraded guarantee for a certain
	 * failure to start.
	 */
	if ((rc = child_watch_parent()) != XTC_OK)
		xtc_logf(XTC_LOG_WARN,
		    "xtc_xproc child: could not start the parent-death watch "
		    "({}); this child still exits when the channel closes, but "
		    "a wedged loop will not be bounded", rc);
	/*
	 * Start the child runtime.  Creating the loop's I/O ring can fail
	 * TRANSIENTLY: on a small host with many rings being created and torn
	 * down at once (CI's 4-vCPU runners: up to 73 of 400 children in
	 * /m10.10/xproc/entry_mt_parent) io_uring setup returns an error that
	 * clears once peers release theirs.  Retry for up to ~2 s with a
	 * doubling back-off before giving up.  If it still fails, exit 240 -
	 * XTC_E_* (241..249), not a bare 3, so the parent's DOWN names why.
	 * The sleep is a plain OS sleep: no loop exists yet to yield to.
	 */
	while ((rc = xtc_loop_create(&loop)) != XTC_OK &&
	    (rc == XTC_E_INTERNAL || rc == XTC_E_NOMEM ||
	     rc == XTC_E_RESOURCE) &&
	    slept < 2000 * 1000 * 1000LL) {
		(void)__os_sleep_ns(nap);
		slept += nap;
		if (nap < 256 * 1000 * 1000LL)
			nap *= 2;
	}
	if (rc != XTC_OK)
		return (rc < 0 && rc > -10) ? 240 - rc : 3;

	/* The control fd must be non-blocking so recv_frame parks the pump
	 * fiber instead of blocking the child's loop thread. */
	(void)xtc_net_setnonblock(ctrl_fd);
	gc_anchor = __xproc_gc_anchor(ctrl_fd);
	/* Publish the channel for xtc_xproc_parent_send (2.4): from here on
	 * any proc in this child can answer the parent.  The pump below owns
	 * the inbound direction; a socketpair is bidirectional, so the two
	 * do not contend.  The senders get their own descriptor (see
	 * __xproc_child_ctrl). */
	if ((send_fd = __xproc_sender_fd(ctrl_fd)) < 0) {
		xtc_loop_destroy(loop);
		if (gc_anchor >= 0)
			(void)close(gc_anchor);
		return 5;
	}
	xtc_atomic_store_i64(&__xproc_child_ctrl, (int64_t)send_fd,
	    xtc_mo_release);
	/* A crash ends the parent's view of this child at once, not when
	 * its core is written (davros report 63). */
	__xtc_crash_channel_set(send_fd);

	rctx.root_fn = root_fn;
	rctx.arg = arg;
	memset(&pctx, 0, sizeof pctx);
	pctx.ctrl_fd = ctrl_fd;
	pctx.exit_code = &exit_code;
	pctx.rctx = &rctx;
	pctx.loop = loop;
	/* The pump spawns the root itself (spawn+monitor, race-free); see
	 * child_pump_proc. */
	if (xtc_proc_spawn(loop, child_pump_proc, &pctx, NULL, NULL) != XTC_OK) {
		xtc_loop_destroy(loop);
		__xproc_child_unpublish(send_fd);
		if (gc_anchor >= 0)
			(void)close(gc_anchor);
		return 5;
	}

	/* Run until both the root and the pump finish (loop goes idle).
	 * No fiber is left to send, so the senders' descriptor goes with
	 * the loop. */
	(void)xtc_loop_run(loop);
	xtc_loop_destroy(loop);
	__xproc_child_unpublish(send_fd);
	if (gc_anchor >= 0)
		(void)close(gc_anchor);
	if (pctx.spawn_rc != XTC_OK)
		return 4;                     /* the root never started */
	return exit_code;
}

/*
 * POSIX child re-entry for xtc_xproc_spawn_entry.  The named-entry spawn
 * re-execs THIS binary (see __xproc_self_exe) with the sentinel
 *     --xtc-xproc-exec <entry> <ctrl_fd>
 * and the control fd inherited open.  If the sentinel is present this
 * receives the copied arg (the parent's first frame), resolves the entry
 * in the fresh image's registry, runs xtc_xproc_child_main, and
 * _exit()s -- never returning.  Otherwise it returns 0 and normal
 * startup continues.  The same call Windows children need, so one line
 * in main() serves both platforms.
 */
/*
 * Set once this image has called xtc_xproc_win_child_maybe.  The re-exec
 * path is used ONLY when it is set: a re-exec'd child runs this binary's
 * main() from the top, so if main() never calls the hook the child would
 * redo whatever the parent did -- including spawning more children, a
 * fork bomb (hit in testing: a host without the hook OOM'd a 64 GB box in
 * seconds).  A binary that calls the hook in the PARENT calls it in the
 * child too (same binary, same main), so the flag proves the child will
 * be caught.  Hosts that never call it keep the fork path unchanged.
 */
static int __xproc_hook_seen;

/* Exit status of a re-exec'd child that could not start its entry.  Each
 * cause is distinct so a monitor's DOWN (kind EXIT, exit_code N) says what
 * went wrong; they sit at the top of the 8-bit range, away from typical
 * application codes. */
#define XPROC_CHILD_E_NOFD         250   /* no / bad XTC_CTRL_FD */
#define XPROC_CHILD_E_ARG          251   /* arg frame: channel error */
#define XPROC_CHILD_E_ARG_TIMEOUT  252   /* arg frame: none within 10 s */
#define XPROC_CHILD_E_NOENTRY      253   /* entry not registered here */

int
xtc_xproc_win_child_maybe(int argc, char **argv)
{
	const char *entry;
	xtc_xproc_root_fn fn;
	void *arg = NULL;
	size_t alen = 0;
	long fd;
	char fdbuf[16];
	char *end = NULL;
	int i, r;

	xtc_atomic_store_i32(&__xproc_hook_seen, 1, xtc_mo_release);
	for (i = 1; i < argc; i++)
		if (argv[i] != NULL && strcmp(argv[i], "--xtc-xproc-exec") == 0)
			break;
	if (i >= argc || (argc - i) < 2)
		return 0;   /* not a child launch */
	entry = argv[i + 1];
	/* The control fd number: xtc_osproc_spawn's exec path publishes it
	 * as XTC_CTRL_FD (the documented osproc contract). */
	if (__os_env_get("XTC_CTRL_FD", fdbuf, sizeof fdbuf) != XTC_OK)
		_exit(XPROC_CHILD_E_NOFD);
	fd = strtol(fdbuf, &end, 10);
	if (end == fdbuf || *end != '\0' || fd < 0 || fd > 1 << 20)
		_exit(XPROC_CHILD_E_NOFD);
	(void)xtc_net_setnonblock((int)fd);
	/* First frame is the parent's copied arg (possibly empty). */
	if ((r = xtc_net_recv_frame((int)fd, &arg, &alen, 0,
	    10LL * 1000 * 1000 * 1000)) != XTC_OK)
		_exit(r == XTC_E_TIMEDOUT ? XPROC_CHILD_E_ARG_TIMEOUT
		                       : XPROC_CHILD_E_ARG);
	if ((fn = __xproc_lookup_entry(entry)) == NULL) {
		if (arg != NULL) __os_free(arg);
		_exit(XPROC_CHILD_E_NOENTRY);   /* not registered in this image */
	}
	r = xtc_xproc_child_main((int)fd, fn, arg);
	if (arg != NULL) __os_free(arg);
	_exit(r & 0xff);
	return r;   /* unreached */
}

/* osproc fn trampoline: what the child runs immediately after fork.
 * `arg` is the child_root_ctx pointer we stashed pre-fork (fork copies
 * the address space, so the pointer is valid in the child). */
struct child_spawn_ctx {
	xtc_xproc_root_fn root_fn;
	void             *arg;       /* copied arg bytes (or NULL) */
};

static int
child_fn(int ctrl_fd, void *a)
{
	struct child_spawn_ctx *c = a;
	return xtc_xproc_child_main(ctrl_fd, c->root_fn, c->arg);
}

/* ---- parent side --------------------------------------------------- */

/* The shadow proc: wait for the child, decode its status, and exit with
 * the matching reason so a monitor of THIS proc sees the child's fate.
 * With an inbox target (xtc_xproc_recv_from) it ALSO relays the child's
 * xtc_xproc_parent_send frames into that proc's mailbox while it waits.
 */
struct shadow_ctx {
	struct __xproc_os *hold;   /* the shadow's OWN reference */
	int                ctrl_fd;
	xtc_pid_t          inbox_to;  /* NONE = relay nothing */
	xtc_pid_t          end_to;    /* owed the end notice (NONE: not) */
	int                unlinked;  /* the write side is shut */
	int                ended;     /* the channel has nothing more */
};

/*
 * A linked proc died abnormally: end the child the way its parent's
 * death would.  Shutting the parent's write side gives the child's pump
 * end-of-channel, and the child takes the orderly path
 * xtc_xproc_child_main describes (NOCONNECTION to the root, exit 240).
 * Only the write side: frames the child sends meanwhile still reach a
 * relay, before the DOWN.  The fd stays open; its owner closes it.
 */
static void
__shadow_end_link(struct shadow_ctx *s)
{
	if (s->unlinked || !__shadow_linker_died(0))
		return;
	(void)shutdown(s->ctrl_fd, SHUT_WR);
	s->unlinked = 1;
}

/*
 * Deliver one frame to the inbox, or stop relaying if it cannot be
 * delivered.  Returns 1 if a frame was taken from the channel, 0 if
 * there was none (and sets *eof when the channel has ended).
 *
 * Waiting for room rather than dropping is deliberate: a child's result
 * is not a datagram.  Parking here stops this shadow reading the
 * channel, so the channel fills and the child's own parent_send blocks
 * in turn -- the back-pressure reaches the producer instead of being
 * absorbed by an unbounded parent-side queue.  A receiver that has
 * exited, a frame past the cap, or a channel that ended all stop the
 * relay; the shadow still owes its DOWN, so its caller keeps waiting.
 *
 * A delivery that merely found the mailbox FULL does not.  Before 2.5 a
 * failed delivery had one meaning -- the receiver is gone -- because
 * xtc_send_wait waits out a full mailbox and fails only for a dead
 * target.  An fd-carrying message cannot wait (it is offered once; see
 * __xproc_relay_deliver), so XTC_E_AGAIN became a routine answer from a
 * live, healthy receiver, and retiring the relay on it loses every LATER
 * message from that child, plain ones included.  Losing the refused
 * message is documented; losing the twenty unrelated messages behind it
 * is not, and nothing reports either -- the child's parent_send keeps
 * returning XTC_OK, because the frames do reach this process, where the
 * shadow would read them and throw them away.
 *
 * One frame the parent could not RECEIVE does not stop it either, for
 * the same reason it does not stop the child's pump: XTC_E_IO is most
 * often a descriptor the kernel would not install, which is what this
 * process being near RLIMIT_NOFILE looks like, and XTC_E_NOMEM is a
 * payload this process could not allocate.  Neither says the child has
 * stopped sending, and the reader leaves the stream at the next frame's
 * header for both.
 */
static int
__shadow_relay_one(struct shadow_ctx *s, int64_t timeout_ns, int *eof)
{
	void *frame = NULL;
	size_t flen = 0;
	int ffd = -1, fsock = 0;
	int rc;

	rc = __xproc_fd_recv(s->ctrl_fd, &frame, &flen, XTC_XPROC_MSG_MAX,
	    timeout_ns, &ffd, &fsock, NULL);
	if (rc == XTC_OK && (ffd >= 0 || (frame != NULL && flen > 0))) {
		int drc;

		/* An fd-carrying message is offered once, not waited for:
		 * see __xproc_relay_deliver. */
		drc = __xproc_relay_deliver(s->inbox_to, &frame, flen, ffd,
		    fsock, ffd < 0, XTC_MK_RELAYED);
		if (drc != XTC_OK && drc != XTC_E_AGAIN)
			s->inbox_to = XTC_PID_NONE;   /* really gone */
		if (frame != NULL)
			__os_free(frame);
		return 1;
	}
	if (frame != NULL)
		__os_free(frame);
	/* One frame lost, the channel intact: a whole frame was consumed, so
	 * this counts as progress and the caller comes back for the next. */
	if (rc == XTC_E_IO || rc == XTC_E_NOMEM) {
		xtc_logf(XTC_LOG_WARN,
		    "xtc_xproc parent: lost one frame from a child ({}); the "
		    "channel is intact and the relay continues", rc);
		return 1;
	}
	/* XTC_E_INVAL is end-of-channel (the peer closed, or closed
	 * mid-frame); XTC_E_RANGE means the peer is out of step (a length
	 * past the cap, or a frame that could not be drained); XTC_E_INTERNAL
	 * is a socket error that leaves the stream's position unknown.  None
	 * of them leaves anything more to relay. */
	if (rc == XTC_E_INVAL || rc == XTC_E_RANGE || rc == XTC_E_INTERNAL) {
		s->inbox_to = XTC_PID_NONE;
		if (eof != NULL)
			*eof = 1;
	}
	return rc == XTC_OK;   /* an empty frame still counts as progress */
}

/*
 * Relay what the child has sent, then report whether it has exited.
 * Returns 1 once the wait is done (status in *status, its rc in *wrc), 0
 * to be called again.
 *
 * The shadow waits on the channel for up to a slice and checks the exit
 * after every read, with a waitpid(WNOHANG) that every POSIX platform
 * has.  So a frame is relayed as it arrives, and an exit is seen at the
 * end-of-channel the dead child's close produces, or within a slice when
 * something else still holds the channel open (a descendant that
 * inherited it).  Through v2026.12.18 the shadow alternated a slice on
 * the channel with a slice on the exit that did not watch the channel,
 * so a reply sent in the second waited it out (davros report 44).  Once
 * the channel has ended there is nothing to read, and the shadow waits
 * on the exit alone: on the pidfd where there is one, which also covers
 * the moment between the child's close and its exit.  Without an inbox
 * the caller parks in xtc_osproc_wait instead, as it always did.
 *
 * NB: once the child HAS exited, the channel is drained before the step
 * reports done.  A child that sends and then dies at once -- the shape a
 * crashing worker has, and the shape a supervised child body produces --
 * leaves its last frames sitting unread in the socket buffer, and the
 * exit is then observable at the same instant they are.  Reporting the
 * exit first would discard them, and the ordering this relay promises
 * (every message before the DOWN) would be false.  Measured: without the
 * drain, FreeBSD 15.1 lost 20 of 20 such messages while Linux lost none,
 * so it is a race that one platform's timing merely hides.  The drain
 * terminates because the child is dead and held the only other end: the
 * reads run to end-of-channel, with no timeout to wait out.
 */
static int
__shadow_relay_step(struct shadow_ctx *s, int *status, int *wrc)
{
	int eof = s->ended;

	__shadow_end_link(s);
	if (s->ended) {
		*wrc = xtc_osproc_wait(s->hold->os, status,
		    XPROC_INBOX_SLICE_NS);
	} else {
		(void)__shadow_relay_one(s, XPROC_INBOX_SLICE_NS, &eof);
		s->ended = eof;
		/* The child's end is closed: it sends nothing more, and may
		 * still be writing a core (davros report 63). */
		if (s->ended)
			__shadow_send_end(&s->end_to);
		*wrc = xtc_osproc_try_wait(s->hold->os, status);
	}
	if (*wrc == XTC_E_AGAIN || *wrc == XTC_E_TIMEDOUT)
		return 0;                    /* still running: keep relaying */
	/*
	 * The child has exited.  Take everything it left behind before
	 * saying so.  The loop ends on the first read that yields no frame:
	 * end-of-channel (XTC_E_INVAL, the usual case, since the dead child
	 * held the only other end) or an empty buffer (XTC_E_AGAIN at a zero
	 * timeout).  Either way nothing more can arrive -- nobody is left to
	 * write -- so one non-delivering read is the end of the data.
	 */
	while (!eof && !xtc_pid_is_none(s->inbox_to) &&
	    __shadow_relay_one(s, 0, &eof))
		continue;
	return 1;
}

static void
shadow_proc(void *a)
{
	struct shadow_ctx *s = a;
	struct __xproc_os *hold = s->hold;
	xtc_osproc_t *os = hold->os;
	int status = 0;
	int wrc;
	int reason;
	int kind;

#ifdef XTC_HAVE_PROC_TRAP_EXIT
	/* A linked caller's abnormal exit must not kill the shadow inside
	 * xtc_osproc_wait: s and hold are released only below. */
	(void)xtc_proc_trap_exit(1);
#endif
	/* Park until the child exits (never blocks the loop thread).  `os`
	 * stays valid for the whole wait: this proc holds its own reference
	 * and drops it only below, after the last access. */
	if (xtc_inject_has_attachment("xproc.shadow.wait_fail")) {
		wrc = XTC_E_INTERNAL;
	} else if (xtc_pid_is_none(s->inbox_to)) {
		/* In slices, so a linked caller's exit is read between them:
		 * the wait itself is mail-blind. */
		while ((wrc = xtc_osproc_wait(os, &status,
		    XPROC_LINK_SLICE_NS)) == XTC_E_TIMEDOUT)
			__shadow_end_link(s);
	} else {
		/* Relaying: read the channel and check the child, until
		 * its exit is in hand.  Every message delivered
		 * here is queued in the receiver's mailbox BEFORE this proc
		 * exits, so the DOWN its exit sends necessarily arrives after
		 * all of them. */
		while (!__shadow_relay_step(s, &status, &wrc))
			continue;
	}
	/* The end notice, if the channel outlived the child (a descendant
	 * holds it) or the wait failed: still before the DOWN. */
	__shadow_send_end(&s->end_to);
	if (wrc != XTC_OK) {
		/* The child's fate is unknowable: report NOCONNECTION as a
		 * kind, not as exit code 4. */
		__os_free(s);
		__xproc_os_release(hold);
		(void)__xtc_exit_self_kind(XTC_DOWN_KIND_NOCONNECTION,
		    XTC_DOWN_KIND_NOCONNECTION);
		return;
	}
	/* Decode the raw waitpid status into an exit reason AND a kind.
	 *   exit(0)     -> CLEAN,  reason 0
	 *   exit(code)  -> EXIT,   reason code
	 *   signal N    -> SIGNAL, reason N  (same convention the in-process
	 *                                     fault path uses)
	 * The KIND is what used to be lost: xtc_exit_self(N) can only mean
	 * "exited with code N", so a child killed by SIGSEGV reached the
	 * monitor as kind=EXIT exit_code=11 -- indistinguishable from
	 * exit(11).  __xtc_exit_self_kind carries the kind through. */
	if (WIFSIGNALED(status)) {
		reason = WTERMSIG(status);
		kind = XTC_DOWN_KIND_SIGNAL;
	} else if (WIFEXITED(status)) {
		reason = WEXITSTATUS(status);
		kind = (reason == 0) ? XTC_DOWN_KIND_CLEAN : XTC_DOWN_KIND_EXIT;
	} else {
		reason = XTC_DOWN_KIND_NOCONNECTION;
		kind = XTC_DOWN_KIND_NOCONNECTION;
	}
	__os_free(s);          /* freed here; the exit below longjmps away */
	__xproc_os_release(hold);   /* last access to os was above */
	(void)__xtc_exit_self_kind(reason, kind);
}

int
xtc_xproc_spawn(xtc_loop_t *loop, const char *name, xtc_xproc_root_fn root_fn,
                const void *arg, size_t arg_len, xtc_xproc_t **out)
{
	struct xtc_xproc *p = NULL;
	struct child_spawn_ctx *cctx = NULL;
	xtc_osproc_opts_t oo;
	void *arg_copy = NULL;
	int rc;

	if (loop == NULL || root_fn == NULL || out == NULL)
		return XTC_E_INVAL;
	*out = NULL;

	if ((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof *cctx, (void **)&cctx)) != XTC_OK)
		goto fail_p;

	/* Copy the arg bytes so the child (post-fork) has its own copy at a
	 * stable address (fork preserves the address space, so a heap copy
	 * made before fork is valid in the child). */
	if (arg_len > 0 && arg != NULL) {
		if ((rc = __os_malloc(arg_len, &arg_copy)) != XTC_OK)
			goto fail_c;
		memcpy(arg_copy, arg, arg_len);
	}
	cctx->root_fn = root_fn;
	cctx->arg = arg_copy;

	memset(&oo, 0, sizeof oo);
	oo.size = sizeof oo;
	oo.name = name;
	oo.fn = child_fn;
	oo.arg = cctx;
	oo.ctrl_socket = 1;

	/* The refcounted holder the handle and a future shadow will share;
	 * allocated BEFORE the fork so a failure cannot leave a live child
	 * with no handle able to reap it. */
	if ((rc = __os_calloc(1, sizeof *p->hold, (void **)&p->hold)) != XTC_OK)
		goto fail_arg;
	xtc_atomic_store_i32(&p->hold->refs, 1, xtc_mo_relaxed);
	p->hold->gc_anchor = -1;

	if ((rc = xtc_osproc_spawn(&oo, &p->os)) != XTC_OK) {
		__os_free(p->hold);
		p->hold = NULL;
		goto fail_arg;
	}
	p->hold->os = p->os;
	p->hold->gc_anchor = __xproc_gc_anchor(xtc_osproc_ctrl_fd(p->os));

	/* The child inherited its own copy of cctx/arg_copy via fork; the
	 * parent no longer needs them. */
	if (arg_copy != NULL) __os_free(arg_copy);
	__os_free(cctx);

	p->loop = loop;
	p->ctrl_fd = xtc_osproc_ctrl_fd(p->os);
	if ((p->send_fd = __xproc_sender_fd(p->ctrl_fd)) < 0) {
		rc = XTC_E_SYS(errno);
		xtc_xproc_destroy(p);   /* terminates + reaps the child */
		return rc;
	}
	*out = p;
	return XTC_OK;

fail_arg:
	if (arg_copy != NULL) __os_free(arg_copy);
fail_c:
	__os_free(cctx);
fail_p:
	__os_free(p);
	return rc;
}

/* The longest executable path xtc_xproc_spawn_entry re-execs. */
#define XPROC_EXE_MAX 4096

/*
 * POSIX xtc_xproc_spawn_entry: RE-EXEC this binary and resolve the entry in
 * the fresh image, as Windows does.
 *
 * It used to resolve the entry and fork straight into
 * xtc_xproc_child_main -- standing a whole runtime up (malloc, mutex
 * init, ring setup, the process-global proc-table lock) in the child of
 * a multithreaded parent, where only async-signal-safe calls are legal.
 * A parent thread holding one of those locks at fork wedged the child
 * forever: reproduced, the child blocked in __xtc_mtx_lock(&__lt_lock)
 * (proc.c __table_for) about once per 200 spawns while other threads
 * created loops.  Re-exec gives the child a fresh image with no
 * inherited lock state.  The fork child now only execve()s (through
 * xtc_osproc_spawn's exec path, which prepares argv/envp pre-fork).
 *
 * The child side is xtc_xproc_win_child_maybe(argc, argv), which the
 * hosting binary calls first thing in main() -- the requirement Windows
 * always had.  Re-exec is used only once that hook has run in this image
 * (see __xproc_hook_seen); a binary that never calls it keeps the old
 * fork path, as does xtc_xproc_spawn (raw function pointer).  The man page
 * states the async-signal-safety caveat for both.
 */
static int
__xproc_self_exe(char *buf, size_t bufsz)
{
#if defined(__linux__)
	ssize_t n = readlink("/proc/self/exe", buf, bufsz - 1);
	if (n <= 0 || (size_t)n >= bufsz - 1) return XTC_E_NOSYS;
	buf[n] = '\0';
	return XTC_OK;
#elif defined(__FreeBSD__)
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
	size_t len = bufsz;
	if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0)
		return XTC_E_NOSYS;
	return XTC_OK;
#elif defined(__APPLE__)
	uint32_t len = (uint32_t)bufsz;
	if (_NSGetExecutablePath(buf, &len) != 0) return XTC_E_NOSYS;
	return XTC_OK;
#elif defined(__sun)
	/* illumos/Solaris: /proc/self/path/a.out links to the executable. */
	ssize_t n = readlink("/proc/self/path/a.out", buf, bufsz - 1);
	if (n <= 0 || (size_t)n >= bufsz - 1) return XTC_E_NOSYS;
	buf[n] = '\0';
	return XTC_OK;
#else
	(void)buf; (void)bufsz;
	return XTC_E_NOSYS;
#endif
}

int
xtc_xproc_spawn_entry(xtc_loop_t *loop, const char *name, const char *entry,
                      const void *arg, size_t arg_len, xtc_xproc_t **out)
{
	struct xtc_xproc *p = NULL;
	xtc_osproc_opts_t oo;
	xtc_xproc_root_fn fn;
	char *exe = NULL;   /* XPROC_EXE_MAX: off the fiber's stack */
	char *argv[4];
	int rc;

	if (out != NULL) *out = NULL;
	if (loop == NULL || entry == NULL || out == NULL) return XTC_E_INVAL;
	if (arg_len > 0 && arg == NULL) return XTC_E_INVAL;
	/* Fail fast in the parent for an unknown name (same binary, same
	 * registry): the child would only _exit(4) later. */
	if ((fn = __xproc_lookup_entry(entry)) == NULL) return XTC_E_NOTFOUND;
	/* No hook in this binary's main(): re-exec would re-run main() in
	 * the child (see __xproc_hook_seen).  Keep the fork path, with its
	 * documented async-signal-safety caveat.  Also the fallback where
	 * this platform cannot name its own executable. */
	if (!xtc_atomic_load_i32(&__xproc_hook_seen, xtc_mo_acquire))
		return xtc_xproc_spawn(loop, name, fn, arg, arg_len, out);
	if ((rc = __os_malloc(XPROC_EXE_MAX, (void **)&exe)) != XTC_OK)
		return rc;
	if (__xproc_self_exe(exe, XPROC_EXE_MAX) != XTC_OK) {
		__os_free(exe);
		return xtc_xproc_spawn(loop, name, fn, arg, arg_len, out);
	}

	if ((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK) {
		__os_free(exe);
		return rc;
	}
	if ((rc = __os_calloc(1, sizeof *p->hold, (void **)&p->hold)) != XTC_OK) {
		__os_free(p);
		__os_free(exe);
		return rc;
	}
	xtc_atomic_store_i32(&p->hold->refs, 1, xtc_mo_relaxed);
	p->hold->gc_anchor = -1;

	/* The child finds its control fd in XTC_CTRL_FD, which osproc's
	 * exec path sets in the pre-built envp. */
	argv[0] = exe;
	argv[1] = (char *)"--xtc-xproc-exec";
	argv[2] = (char *)entry;
	argv[3] = NULL;

	memset(&oo, 0, sizeof oo);
	oo.size = sizeof oo;
	oo.name = name;
	oo.argv = argv;
	oo.ctrl_socket = 1;
	rc = xtc_osproc_spawn(&oo, &p->os);
	__os_free(exe);     /* the child has its own copy, or none */
	if (rc != XTC_OK) {
		__os_free(p->hold);
		__os_free(p);
		return rc;
	}
	p->hold->os = p->os;
	p->hold->gc_anchor = __xproc_gc_anchor(xtc_osproc_ctrl_fd(p->os));
	p->loop = loop;
	p->ctrl_fd = xtc_osproc_ctrl_fd(p->os);
	if ((p->send_fd = __xproc_sender_fd(p->ctrl_fd)) < 0) {
		rc = XTC_E_SYS(errno);
		xtc_xproc_destroy(p);
		return rc;
	}

	/* Ship the copied arg as the first frame (the child waits for it). */
	if ((rc = xtc_net_send_frame(p->send_fd, arg, arg_len)) != XTC_OK) {
		xtc_xproc_destroy(p);   /* terminates + reaps the child */
		return rc;
	}
	*out = p;
	return XTC_OK;
}

/*
 * Bounded terminate-and-reap of a still-running child: SIGTERM, wait up
 * to XPROC_TERM_WAIT_NS, then SIGKILL and wait for the (now certain)
 * exit.  Uses xtc_osproc_wait, which parks the calling fiber on the pidfd
 * (or polls cooperatively) and records the reap in the osproc, so a
 * shadow that is also waiting sees the cached status rather than calling
 * waitpid on an already-reaped pid.
 */

static void
__xproc_terminate_and_reap(xtc_osproc_t *os)
{
	int st = 0;
	if (os == NULL || xtc_osproc_try_wait(os, &st) == XTC_OK)
		return;                                 /* already exited */
	(void)xtc_osproc_signal(os, SIGTERM);
	if (xtc_osproc_wait(os, &st, XPROC_TERM_WAIT_NS) == XTC_OK)
		return;
	(void)xtc_osproc_signal(os, SIGKILL);       /* cannot be ignored */
	(void)xtc_osproc_wait(os, &st, XPROC_TERM_WAIT_NS);
}

void
xtc_xproc_destroy(xtc_xproc_t *p)
{
	if (p == NULL) return;
	/*
	 * Make the man page's promise true: "signals and reaps the child if
	 * still running".  Before 1.50 this only did a best-effort WNOHANG
	 * reap (inside xtc_osproc_destroy) and freed the handle, so a live
	 * child was ORPHANED and later became a zombie -- and, worse, the
	 * osproc was freed under a shadow still parked in xtc_osproc_wait on
	 * it (heap-use-after-free).  Terminate first, then drop only THIS
	 * handle's reference: if a shadow still holds one, it frees the
	 * osproc when it finishes, not before.
	 */
	if (p->os != NULL)
		__xproc_terminate_and_reap(p->os);
	if (p->send_fd >= 0 && (p->os == NULL || !__xtc_osproc_fds_gone(p->os)))
		(void)close(p->send_fd);
	if (p->hold != NULL)
		__xproc_os_release(p->hold);
	else if (p->os != NULL)
		xtc_osproc_destroy(p->os);   /* no holder (defensive) */
	__os_free(p);
}

long
xtc_xproc_os_pid(const xtc_xproc_t *p)
{
	if (p == NULL || p->os == NULL) return -1;
	return xtc_osproc_pid(p->os);
}

int
xtc_xproc_send(xtc_xproc_t *p, const void *msg, size_t len)
{
	if (p == NULL || p->ctrl_fd < 0) return XTC_E_INVAL;
	if (len > 0 && msg == NULL) return XTC_E_INVAL;
	if (len > XTC_XPROC_MSG_MAX) return XTC_E_RANGE;
	return xtc_net_send_frame(p->send_fd, msg, len);
}

int
xtc_xproc_send_fd(xtc_xproc_t *p, const void *msg, size_t len, int fd)
{
	if (p == NULL || p->ctrl_fd < 0 || fd < 0) return XTC_E_INVAL;
	if (len > 0 && msg == NULL) return XTC_E_INVAL;
	if (len > XTC_XPROC_MSG_MAX) return XTC_E_RANGE;
	/* One sender here (the proc that owns the handle), so no lock: the
	 * child's side needs one because any of its procs may send. */
	return __xproc_fd_send(p->send_fd, msg, len, fd, NULL);
}

/* Ensure the local shadow proc (mirroring the child's fate) is spawned.
 * Idempotent.  The caller then xtc_monitor or xtc_link's p->shadow. */
static int
__xproc_ensure_shadow(xtc_xproc_t *p)
{
	struct shadow_ctx *s = NULL;
	int rc;
	if (p->have_shadow) return XTC_OK;
	if ((rc = __os_calloc(1, sizeof *s, (void **)&s)) != XTC_OK)
		return rc;
	xtc_atomic_fetch_add_i32(&p->hold->refs, 1, xtc_mo_relaxed);
	s->hold = p->hold;
	s->ctrl_fd = p->ctrl_fd;
	s->inbox_to = p->inbox_to;
	s->end_to = p->notify_end ? p->inbox_to : XTC_PID_NONE;
	/* Spawn the shadow; the caller binds to it BEFORE it can run
	 * (spawn-then-monitor/link on the same loop is race-free: the shadow
	 * cannot execute until the caller yields).  The shadow frees `s`
	 * itself before it exits (it runs exactly once). */
	if ((rc = xtc_proc_spawn(p->loop, shadow_proc, s, NULL,
	    &p->shadow)) != XTC_OK) {
		__os_free(s);
		__xproc_os_release(p->hold);   /* undo the shadow's ref */
		return rc;
	}
	p->have_shadow = 1;
	return XTC_OK;
}

int
xtc_xproc_notify_end(xtc_xproc_t *p)
{
	if (p == NULL || p->os == NULL || p->ctrl_fd < 0)
		return XTC_E_INVAL;
	/* The shadow takes its receiver when it starts. */
	if (p->have_shadow)
		return XTC_E_STATE;
	p->notify_end = 1;
	return XTC_OK;
}

int
xtc_xproc_recv_from(xtc_xproc_t *p, xtc_pid_t to, xtc_pid_t *out_from)
{
	int rc;

	if (p == NULL || p->os == NULL || p->ctrl_fd < 0)
		return XTC_E_INVAL;
	if (xtc_pid_is_none(to))
		to = xtc_self();
	if (xtc_pid_is_none(to))
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_xproc_recv_from",
		    "PROC");
	/* The shadow reads the channel, so its target is fixed when it
	 * starts: a monitor or link already armed owns the reader side. */
	if (p->have_shadow)
		return XTC_E_STATE;
	p->inbox_to = to;
	if ((rc = __xproc_ensure_shadow(p)) != XTC_OK) {
		p->inbox_to = XTC_PID_NONE;
		return rc;
	}
	if (out_from != NULL)
		*out_from = p->shadow;
	return XTC_OK;
}

int
xtc_xproc_monitor(xtc_xproc_t *p, uint64_t *out_ref)
{
	int rc;
	if (p == NULL || p->os == NULL) return XTC_E_INVAL;
	if ((rc = __xproc_ensure_shadow(p)) != XTC_OK) return rc;
	return xtc_monitor(p->shadow, out_ref);
}

int
xtc_xproc_link(xtc_xproc_t *p)
{
	int rc;
	if (p == NULL || p->os == NULL) return XTC_E_INVAL;
	if ((rc = __xproc_ensure_shadow(p)) != XTC_OK) return rc;
	/* Link the caller to the shadow: the shadow mirrors the child's
	 * exit, so linking to it binds the caller's fate to the child.  The
	 * reverse direction is the shadow's: a linked caller's abnormal exit
	 * shuts the channel (__shadow_end_link), and the parent's death
	 * closes it, either of which the child's pump reads as its end. */
	return xtc_link(p->shadow);
}

#else /* _WIN32 -- no fork; a real re-exec + loopback-control port. */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include "loop_int.h"   /* struct xtc_loop { xtc_io_t *io; } for the exit-cb wakeup */
#include "xtc_io.h"     /* xtc_io_wakeup -- cross-thread-safe loop nudge */

/*
 * Windows cross-process spawn/monitor.  There is no fork(): a child is
 * a fresh CreateProcess'd image, so the child body cannot be a raw
 * function pointer -- it must be a REGISTERED ENTRY NAME the identical
 * binary resolves the same way (xtc_xproc_register_entry).  Hence
 * xtc_xproc_spawn (pointer form) declines with XTC_E_NOSYS on Windows; the
 * portable xtc_xproc_spawn_entry works here.
 *
 * Contract mirrors POSIX: the parent gets an xtc_xproc handle it can
 * xtc_xproc_send to and xtc_xproc_monitor; a child exit / crash surfaces as a
 * normal xtc DOWN whose reason is the exit code, or a signal number
 * mapped from the unhandled-exception NTSTATUS (Cygwin's table), or
 * XTC_DOWN_KIND_NOCONNECTION if the control channel died first.
 *
 * Control channel: a hardened loopback-TCP socket pair (Winsock has no
 * socketpair) -- listen on 127.0.0.1:0, the child connects, and both
 * sides exchange a random nonce so a local process cannot hijack the
 * ephemeral port (the ZeroMQ make_fdpair technique).
 *
 * Child re-entry: the re-exec'd image detects the sentinel argv
 * ("--xtc-xproc-child <entry> <port> <nonce>"), connects the control
 * socket, verifies the nonce, receives the copied arg, looks up the
 * entry, and runs xtc_xproc_child_main.  The embedder wires this by
 * calling xtc_xproc_win_child_maybe() early in main() (a no-op unless
 * the sentinel is present).
 */

/*
 * What the shadow proc and the exit-wait callback read, shared by the
 * xtc_xproc handle and the shadow and freed by whichever releases it
 * last: the Windows counterpart of struct __xproc_os, for the same
 * reason.  xtc_xproc_destroy may run while the shadow is parked between
 * polls of the channel, and the shadow must then still find the process
 * handle, the socket, and the exit latch when it wakes.  Destroy latches
 * the child's fate itself, because it unregisters the exit wait.
 */
struct __xproc_win_os {
	xtc_loop_t   *loop;
	HANDLE        proc;        /* child process handle */
	HANDLE        wait;        /* RegisterWaitForSingleObject handle */
	SOCKET        ctrl;        /* parent end of the loopback control pair */
	int           ctrl_fd;     /* ctrl as an int for xtc_net_* framing */
	DWORD         exit_code;
	int           exited;      /* set by the wait callback or destroy */
	int           wait_failed; /* exit code unknowable: NOCONNECTION */
	int           refs;
};

struct xtc_xproc {
	xtc_loop_t   *loop;
	struct __xproc_win_os *hold; /* refcounted owner of the three below */
	HANDLE        proc;        /* == hold->proc */
	SOCKET        ctrl;        /* == hold->ctrl */
	int           ctrl_fd;     /* == hold->ctrl_fd */
	long          os_pid;
	xtc_pid_t     shadow;
	int           have_shadow;
	/* xtc_xproc_recv_from: the proc the shadow relays child messages to
	 * (XTC_PID_NONE = none, the shadow only waits for the exit). */
	xtc_pid_t     inbox_to;
	int           notify_end;  /* xtc_xproc_notify_end was called */
};

/* ---- Windows fd passing (2.5, report 27) ---------------------------
 *
 * There is no SCM_RIGHTS, so a descriptor is not carried BY the channel:
 * it is duplicated directly between the two process tables and only its
 * VALUE travels, in the frame's payload.  The parent does the
 * duplicating in both directions, because it already holds the child's
 * process handle (p->proc, from CreateProcessW, which gives the creator
 * PROCESS_ALL_ACCESS and therefore PROCESS_DUP_HANDLE) while the child
 * holds no handle to the parent.
 *
 *   parent -> child	DuplicateHandle(self, h, child, &h2, ...) and send
 *			h2, a value valid in the CHILD's table.  If the
 *			frame never gets there, the parent closes h2
 *			remotely with DUPLICATE_CLOSE_SOURCE, so a failed
 *			send leaves nothing in the child's table.
 *
 *   child -> parent	the child cannot duplicate into the parent, so it
 *			duplicates its own handle into a child-local
 *			TEMPORARY, sends that value, and keeps its own (the
 *			contract: the caller keeps its fd).  The parent
 *			duplicates the temporary OUT with
 *			DUPLICATE_CLOSE_SOURCE, which closes it in the
 *			child -- so no acknowledgement is needed and the
 *			child leaks nothing even if the parent never reads.
 *
 * SOCKETS go a different way.  A SOCKET is a kernel handle and
 * DuplicateHandle appears to work on it, but Microsoft documents that it
 * may not for a layered service provider; the documented mechanism is
 * WSADuplicateSocketW into a WSAPROTOCOL_INFOW for a NAMED TARGET PID,
 * which the receiver passes to WSASocketW.  So the payload carries either
 * a handle value or a protocol-info blob, and the receiver is told which.
 * The child needs the parent's pid for its direction, which it gets on
 * its command line at spawn (see the sentinel in xtc_xproc_spawn_entry).
 *
 * The receiving side is told whether what it got is a socket, because
 * closing one needs closesocket() and a handle CloseHandle(); that
 * reaches the envelope as ENV_F_FDSOCK.
 */

/* The framing layer's Windows fd-frame primitives (src/io/io_net.c):
 * the marker bit set on send, reported on receive, and decoded from a
 * raw header for the reader thread that does its own header read. */
int __xtc_net_send_frame_marked(int fd, const void *buf, size_t len);
int __xtc_net_recv_frame_mark(int fd, void **out, size_t *out_len,
    size_t max_len, int64_t timeout_ns, int *out_marked);
int __xtc_net_frame_marked(const uint8_t *hdr, size_t *out_len);

/* The payload prelude of an fd-carrying frame: this, then the descriptor
 * blob, then the user's bytes.  Fixed 8 bytes so the user payload stays
 * 8-aligned, and little-endian by fiat -- both ends are the same binary
 * on the same machine (the channel is loopback), so this never crosses an
 * endianness boundary; it is a local IPC marshalling, not a protocol. */
#define XPROC_FD_KIND_HANDLE  1u   /* blob: a 4-byte handle value */
#define XPROC_FD_KIND_SOCKET  2u   /* blob: a WSAPROTOCOL_INFOW */

struct xproc_fd_hdr {
	uint32_t kind;      /* XPROC_FD_KIND_* */
	uint32_t blob_len;  /* bytes of descriptor blob after this */
};

/* The parent's pid, told to a child on its command line so it can name a
 * WSADuplicateSocketW target.  0 in a parent (which needs no such thing:
 * it knows its child's pid from CreateProcessW). */
static long __xproc_parent_pid;

/* Is this descriptor value a socket?  getsockopt(SO_TYPE) succeeds only
 * on one, and a non-socket HANDLE passed to it fails with ENOTSOCK rather
 * than doing anything, so this is the cheap and documented test. */
static int
__xproc_is_socket(int fd)
{
	int type = 0;
	int len = (int)sizeof type;

	return getsockopt((SOCKET)fd, SOL_SOCKET, SO_TYPE, (char *)&type,
	    &len) == 0;
}

/*
 * Marshal `fd` for `peer` (the process that will own the duplicate; NULL
 * means the peer is the parent and we are the child, so the duplicate
 * stays here as a temporary it will take out).  *out_blob gets
 * __os_malloc'd bytes the caller frees, *out_dup the handle this call
 * created -- which the caller must close remotely (parent side) or
 * locally if the send fails.
 */
static int
__xproc_fd_marshal(int fd, HANDLE peer, void **out_blob, size_t *out_blen,
    uint32_t *out_kind, HANDLE *out_dup)
{
	void *blob = NULL;
	int rc;

	*out_blob = NULL; *out_blen = 0; *out_dup = NULL;
	if (__xproc_is_socket(fd)) {
		WSAPROTOCOL_INFOW *pi;
		DWORD target;

		/* The target pid: the child's when the parent sends, the
		 * parent's (from the command line) when the child does. */
		target = peer != NULL ? GetProcessId(peer)
		                      : (DWORD)__xproc_parent_pid;
		if (target == 0)
			return XTC_E_STATE;   /* no pid to duplicate for */
		if ((rc = __os_malloc(sizeof *pi, &blob)) != XTC_OK)
			return rc;
		pi = blob;
		if (WSADuplicateSocketW((SOCKET)fd, target, pi) != 0) {
			__os_free(blob);
			return XTC_E_IO;
		}
		*out_blob = blob;
		*out_blen = sizeof *pi;
		*out_kind = XPROC_FD_KIND_SOCKET;
		return XTC_OK;
	}
	{
		HANDLE dup = NULL;
		HANDLE into = peer != NULL ? peer : GetCurrentProcess();
		uint32_t val;

		/* Not inheritable: the duplicate must not leak into a further
		 * child of the receiver (the POSIX half's close-on-exec). */
		if (!DuplicateHandle(GetCurrentProcess(),
		    (HANDLE)(intptr_t)fd, into, &dup, 0, FALSE,
		    DUPLICATE_SAME_ACCESS))
			return XTC_E_IO;
		if ((rc = __os_malloc(sizeof val, &blob)) != XTC_OK) {
			/* Only closable here when the duplicate landed in OUR
			 * table; a parent's duplicate into the child is
			 * cleaned up by its caller, which knows the peer. */
			if (peer == NULL)
				(void)CloseHandle(dup);
			return rc;
		}
		val = (uint32_t)(uintptr_t)dup;
		memcpy(blob, &val, sizeof val);
		*out_blob = blob;
		*out_blen = sizeof val;
		*out_kind = XPROC_FD_KIND_HANDLE;
		*out_dup = dup;
		return XTC_OK;
	}
}

/* Close a handle this process created in ANOTHER process's table. */
static void
__xproc_close_remote(HANDLE peer, HANDLE h)
{
	HANDLE sink = NULL;

	if (peer == NULL || h == NULL)
		return;
	(void)DuplicateHandle(peer, h, GetCurrentProcess(), &sink, 0, FALSE,
	    DUPLICATE_CLOSE_SOURCE);
	if (sink != NULL)
		(void)CloseHandle(sink);
}

static int
__xproc_fd_send(int ch, const void *msg, size_t len, int fd, void *peer)
{
	struct xproc_fd_hdr fh;
	HANDLE hpeer = peer;
	HANDLE dup = NULL;
	void *blob = NULL, *frame = NULL;
	size_t blen = 0;
	int rc;

	if ((rc = __xproc_fd_marshal(fd, hpeer, &blob, &blen, &fh.kind,
	    &dup)) != XTC_OK)
		return rc;
	fh.blob_len = (uint32_t)blen;
	/*
	 * One frame: prelude, blob, payload.  Built in a buffer because the
	 * Windows send path has no scatter-gather frame call (POSIX's
	 * sendmsg does it in place).
	 *
	 * The size is a sum of three, so it is guarded against wrapping
	 * before the allocation: a wrapped total would allocate a small
	 * block and the memcpy below would run off it.  `len` is already
	 * capped at XTC_XPROC_MSG_MAX by both callers and blen is at most a
	 * WSAPROTOCOL_INFOW, so this cannot trigger today; it is here
	 * because the guard must not depend on a caller two layers up
	 * keeping its cap.
	 */
	if (len > SIZE_MAX - sizeof fh - blen) {
		rc = XTC_E_INVAL;
		goto out;
	}
	if ((rc = __os_malloc(sizeof fh + blen + len, &frame)) != XTC_OK)
		goto out;
	memcpy(frame, &fh, sizeof fh);
	memcpy((char *)frame + sizeof fh, blob, blen);
	if (len > 0)
		memcpy((char *)frame + sizeof fh + blen, msg, len);
	rc = __xtc_net_send_frame_marked(ch, frame, sizeof fh + blen + len);
out:
	if (frame != NULL)
		__os_free(frame);
	__os_free(blob);
	if (rc != XTC_OK && dup != NULL) {
		/* The value never reached the peer, so nothing there will ever
		 * close it: undo the duplicate rather than leave it in the
		 * receiver's table until that process exits. */
		if (hpeer != NULL)
			__xproc_close_remote(hpeer, dup);
		else
			(void)CloseHandle(dup);
	}
	return rc;
}

/*
 * Turn a received frame's descriptor blob into a descriptor of OURS.
 * `peer` is the process to duplicate out of (the parent reading from its
 * child); NULL in the child, whose blob already names a handle the
 * parent put in its own table.
 */
static int
__xproc_fd_adopt(const void *blob, size_t blen, uint32_t kind, HANDLE peer,
    int *out_fd, int *out_sock)
{
	*out_fd = -1;
	*out_sock = 0;
	if (kind == XPROC_FD_KIND_SOCKET) {
		WSAPROTOCOL_INFOW pi;
		SOCKET s;

		if (blen != sizeof pi)
			return XTC_E_IO;
		memcpy(&pi, blob, sizeof pi);
		/* WSA_FLAG_NO_HANDLE_INHERIT is the socket half of "the
		 * duplicate does not leak into a further child". */
		s = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
		    FROM_PROTOCOL_INFO, &pi, 0,
		    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
		if (s == INVALID_SOCKET)
			return XTC_E_IO;
		*out_fd = (int)s;
		*out_sock = 1;
		return XTC_OK;
	}
	if (kind != XPROC_FD_KIND_HANDLE || blen != sizeof(uint32_t))
		return XTC_E_IO;
	{
		uint32_t val;
		HANDLE h;

		memcpy(&val, blob, sizeof val);
		h = (HANDLE)(uintptr_t)val;
		if (peer == NULL) {
			/* The child: the parent duplicated INTO our table, so
			 * the value is already ours. */
			*out_fd = (int)(intptr_t)h;
			return XTC_OK;
		}
		/* The parent: take the child's temporary out of its table and
		 * CLOSE THE SOURCE, which is what frees the child of having to
		 * wait for an acknowledgement. */
		{
			HANDLE mine = NULL;
			if (!DuplicateHandle(peer, h, GetCurrentProcess(),
			    &mine, 0, FALSE,
			    DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
				return XTC_E_IO;
			*out_fd = (int)(intptr_t)mine;
			return XTC_OK;
		}
	}
}

/*
 * Split a received fd-marked frame into its descriptor and the user's
 * bytes.  *msg is rewritten to a block holding just the payload (the
 * receive contract hands the receiver a payload, not our marshalling),
 * so the caller frees exactly one block either way.
 */
static int
__xproc_fd_unframe(void **msg, size_t *len, HANDLE peer, int *out_fd,
    int *out_sock)
{
	struct xproc_fd_hdr fh;
	const char *p = *msg;
	void *payload = NULL;
	size_t plen;
	int rc;

	if (*msg == NULL || *len < sizeof fh)
		return XTC_E_IO;
	memcpy(&fh, p, sizeof fh);
	if (fh.blob_len > *len - sizeof fh)
		return XTC_E_IO;
	plen = *len - sizeof fh - fh.blob_len;
	if ((rc = __xproc_fd_adopt(p + sizeof fh, fh.blob_len, fh.kind, peer,
	    out_fd, out_sock)) != XTC_OK)
		return rc;
	if (plen > 0) {
		if ((rc = __os_malloc(plen, &payload)) != XTC_OK) {
			__xtc_fdpass_close(*out_fd, *out_sock);
			*out_fd = -1;
			return rc;
		}
		memcpy(payload, p + sizeof fh + fh.blob_len, plen);
	}
	__os_free(*msg);
	*msg = payload;
	*len = plen;
	return XTC_OK;
}

static int
__xproc_fd_recv(int ch, void **msg, size_t *len, size_t max_len,
    int64_t timeout_ns, int *out_fd, int *out_sock, void *peer)
{
	int marked = 0, rc;

	*out_fd = -1;
	*out_sock = 0;
	/* The cap applies to the USER payload, and a marked frame also
	 * carries the prelude and the descriptor blob, so allow for those
	 * here: a message at exactly the cap must not be refused for the
	 * marshalling we added to it. */
	rc = __xtc_net_recv_frame_mark(ch, msg, len,
	    max_len > 0 ? max_len + sizeof(struct xproc_fd_hdr) +
	        sizeof(WSAPROTOCOL_INFOW) : 0, timeout_ns, &marked);
	if (rc != XTC_OK || !marked)
		return rc;
	return __xproc_fd_unframe(msg, len, (HANDLE)peer, out_fd, out_sock);
}

void
__xtc_fdpass_close(int fd, int fd_sock)
{
	if (fd < 0)
		return;
	if (fd_sock)
		(void)closesocket((SOCKET)fd);
	else
		(void)CloseHandle((HANDLE)(intptr_t)fd);
}

static int
__xproc_fd_sock(int fd)
{
	return fd >= 0 && __xproc_is_socket(fd);
}

/* NTSTATUS unhandled-exception exit code -> POSIX signal number
 * (Cygwin winsup/cygwin/exceptions.cc mapping; the de-facto reference). */
static int
__ntstatus_to_signal(DWORD code)
{
	switch (code) {
	case 0xC0000005: return 11;   /* ACCESS_VIOLATION      -> SIGSEGV */
	case 0xC00000FD: return 11;   /* STACK_OVERFLOW        -> SIGSEGV */
	case 0xC000001D: return 4;    /* ILLEGAL_INSTRUCTION   -> SIGILL  */
	case 0xC0000096: return 4;    /* PRIVILEGED_INSTRUCTION-> SIGILL  */
	case 0xC0000094: return 8;    /* INTEGER_DIVIDE_BY_ZERO-> SIGFPE  */
	case 0xC000008E: return 8;    /* FLT_DIVIDE_BY_ZERO    -> SIGFPE  */
	case 0xC0000090: return 8;    /* FLT_INVALID_OPERATION -> SIGFPE  */
	case 0xC000008C: return 11;   /* ARRAY_BOUNDS_EXCEEDED -> SIGSEGV */
	case 0xC0000409: return 6;    /* abort(), __fastfail   -> SIGABRT */
	case 0x80000003: return 5;    /* BREAKPOINT            -> SIGTRAP */
	case 0xC000013A: return 2;    /* CONTROL_C_EXIT        -> SIGINT  */
	default:         return 0;    /* not a recognized fault */
	}
}

/* One-time Winsock init (idempotent; the embedder may also have done it). */
static void
__xproc_wsa_init(void)
{
	static int done;
	int expected = 0;
	if (xtc_atomic_cas_i32(&done, &expected, 1, xtc_mo_seq_cst,
	        xtc_mo_seq_cst)) {
		WSADATA w;
		(void)WSAStartup(MAKEWORD(2, 2), &w);
	}
}

/* Hardened loopback-TCP pair: returns a connected (listener-side) SOCKET
 * in *server and the ephemeral port + nonce the child must use (via the
 * out params).  The child connects and echoes the nonce; the server
 * accepts and verifies it, defeating the port-hijack race. */
static int
__xproc_listen(SOCKET *listener, unsigned short *port, uint32_t *nonce)
{
	SOCKET ls;
	struct sockaddr_in a;
	int alen = (int)sizeof a;
	__xproc_wsa_init();
	ls = socket(AF_INET, SOCK_STREAM, 0);
	if (ls == INVALID_SOCKET) return XTC_E_IO;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = 0;
	if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 ||
	    listen(ls, 1) != 0 ||
	    getsockname(ls, (struct sockaddr *)&a, &alen) != 0) {
		closesocket(ls);
		return XTC_E_IO;
	}
	*listener = ls;
	*port = ntohs(a.sin_port);
	/* A per-spawn nonce.  xtc_rand is the seeded/portable RNG. */
	*nonce = (uint32_t)xtc_rand_u64();
	return XTC_OK;
}

/* Accept the child's connection and verify its nonce; return the
 * connected socket or INVALID_SOCKET. */
static SOCKET
__xproc_accept(SOCKET listener, uint32_t nonce)
{
	SOCKET c = accept(listener, NULL, NULL); /* XTC_BLOCKING_OK: one-time control-channel handshake, parent setup */
	uint32_t got = 0;
	if (c == INVALID_SOCKET) return INVALID_SOCKET;
	if (recv(c, (char *)&got, sizeof got, 0) != (int)sizeof got || /* XTC_BLOCKING_OK: nonce verify, setup */
	    got != nonce) {
		closesocket(c);
		return INVALID_SOCKET;   /* hijack / mismatch: reject */
	}
	return c;
}

/* Exit-wait thread-pool callback: latch the exit + code, then let the
 * shadow proc observe it. */
static VOID CALLBACK
__xproc_exit_cb(PVOID ctx, BOOLEAN timedout)
{
	struct __xproc_win_os *p = ctx;
	DWORD code = 0;
	(void)timedout;
	if (GetExitCodeProcess(p->proc, &code))
		p->exit_code = code;
	else
		p->wait_failed = 1;
	xtc_atomic_store_i32(&p->exited, 1, xtc_mo_seq_cst);
	/* This runs on a thread-pool thread, NOT the loop thread.  It must
	 * NOT touch the proc table (xtc_send/__resolve take tbl->lock, which
	 * the loop thread also holds inside xtc_monitor -- a cross-thread
	 * deadlock observed on a cloud Windows VM).  Nudge only the loop's I/O
	 * backend, which is cross-thread-safe (a coalesced
	 * PostQueuedCompletionStatus) and touches no proc state; the shadow
	 * proc, running on the loop thread, then observes the latch. */
	if (p->loop != NULL && p->loop->io != NULL)
		(void)xtc_io_wakeup(p->loop->io);
}

/* Shadow proc: wait for the child's exit latch (set by the thread-pool
 * callback above), then exit with the decoded reason so a local monitor
 * sees a normal DOWN.  Parks in short recv timeouts and re-checks the
 * latch; the exit callback's loop wakeup cuts the wait short.  No
 * cross-thread proc touch and no busy spin.  The bounded recv cap also
 * covers the case where the child exited before the shadow first
 * parked.
 *
 * With an inbox target (xtc_xproc_recv_from) it also relays the child's
 * xtc_xproc_parent_send frames into that proc's mailbox between latch
 * checks, exactly as the POSIX shadow does -- and, as there, every
 * delivery is queued before this proc exits, so the DOWN comes last.
 * The read polls rather than parks on the socket: the IOCP backend keeps
 * one registration per socket, and a proc in xtc_xproc_send may be
 * parked on its writability (see __net_win_wait_readable).
 */
struct win_shadow_ctx {
	struct __xproc_win_os *hold;   /* the shadow's OWN reference */
	xtc_pid_t              inbox_to;  /* NONE = relay nothing */
	xtc_pid_t              end_to;    /* owed the end notice (NONE: not) */
};

/* Drop one reference to `h`; the last closes the process handle and the
 * socket.  The exit wait is already unregistered by then: only
 * xtc_xproc_destroy, which drops the handle's reference, unregisters it,
 * and the shadow's reference cannot be the last until destroy has run. */
static void
__xproc_win_os_release(struct __xproc_win_os *h)
{
	if (xtc_atomic_fetch_sub_i32(&h->refs, 1, xtc_mo_acq_rel) != 1)
		return;
	(void)CloseHandle(h->proc);
	(void)closesocket(h->ctrl);
	__os_free(h);
}

/* Deliver one child frame to the inbox; 1 if one was taken, 0 if there
 * was none.  The Windows half of __shadow_relay_one, with the same
 * wait-for-room and stop-relaying rules. */
static int
__win_relay_one(struct win_shadow_ctx *s, int64_t timeout_ns)
{
	struct __xproc_win_os *p = s->hold;
	void *frame = NULL;
	size_t flen = 0;
	int ffd = -1, fsock = 0;
	int rc;

	/* The peer to duplicate a descriptor OUT of is the child: its blob
	 * names a temporary in ITS table (see the fd-passing comment). */
	rc = __xproc_fd_recv(p->ctrl_fd, &frame, &flen, XTC_XPROC_MSG_MAX,
	    timeout_ns, &ffd, &fsock, p->proc);
	if (rc == XTC_OK && (ffd >= 0 || (frame != NULL && flen > 0))) {
		int drc;

		/* An fd-carrying message is offered once, not waited for:
		 * see __xproc_relay_deliver.  A full mailbox (XTC_E_AGAIN)
		 * costs that message and no more -- see __shadow_relay_one,
		 * which carries the reasoning. */
		drc = __xproc_relay_deliver(s->inbox_to, &frame, flen, ffd,
		    fsock, ffd < 0, XTC_MK_RELAYED);
		if (drc != XTC_OK && drc != XTC_E_AGAIN)
			s->inbox_to = XTC_PID_NONE;   /* really gone */
		if (frame != NULL)
			__os_free(frame);
		return 1;
	}
	if (frame != NULL)
		__os_free(frame);
	/* One frame lost, the channel intact, as on POSIX: a descriptor this
	 * process could not adopt (DuplicateHandle or WSASocketW refused it)
	 * or a payload it could not allocate.  The whole frame was read
	 * before either could be decided -- __xtc_net_recv_frame_mark takes
	 * it, and only then does __xproc_fd_unframe look inside -- so the
	 * stream is at the next header and this counts as progress. */
	if (rc == XTC_E_IO || rc == XTC_E_NOMEM) {
		xtc_logf(XTC_LOG_WARN,
		    "xtc_xproc parent: lost one frame from a child ({}); the "
		    "channel is intact and the relay continues", rc);
		return 1;
	}
	/* Out of step or the channel has ended: stop relaying.  The exit is
	 * still reported by the caller.  The child's end is closed, and it
	 * may still be writing its crash dump (davros report 63). */
	if (rc == XTC_E_RANGE || rc == XTC_E_INVAL || rc == XTC_E_INTERNAL) {
		s->inbox_to = XTC_PID_NONE;
		__shadow_send_end(&s->end_to);
	}
	return rc == XTC_OK;
}

static void
win_shadow_proc(void *a)
{
	struct win_shadow_ctx *s = a;
	struct __xproc_win_os *p = s->hold;
	int reason, sig, lost;
	int died, unlinked = 0;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	/* As shadow_proc: a linked caller's abnormal exit must not kill the
	 * shadow before it frees `s`. */
	(void)xtc_proc_trap_exit(1);
#endif
	while (!xtc_atomic_load_i32(&p->exited, xtc_mo_seq_cst)) {
		if (!xtc_pid_is_none(s->inbox_to)) {
			(void)__win_relay_one(s, XPROC_INBOX_SLICE_NS);
			died = __shadow_linker_died(0);
		} else {
			died = __shadow_linker_died(XPROC_INBOX_SLICE_NS);
		}
		/* As __shadow_end_link: the child's reader thread sees the
		 * end of the channel, as it does when the parent dies. */
		if (died && !unlinked) {
			(void)shutdown(p->ctrl, SD_SEND);
			unlinked = 1;
		}
	}
	/* Exited: take what the child left in the channel before reporting
	 * it, for the reason __shadow_relay_step drains on POSIX -- a child
	 * that sends and dies at once must not lose its last messages, or
	 * the ordering this relay promises is false. */
	while (!xtc_pid_is_none(s->inbox_to) && __win_relay_one(s, 0))
		continue;
	/* The end notice, if the channel outlived the child: still before
	 * the DOWN. */
	__shadow_send_end(&s->end_to);
	lost = p->wait_failed ||
	    xtc_inject_has_attachment("xproc.shadow.wait_fail");
	sig = __ntstatus_to_signal(p->exit_code);
	reason = (sig != 0) ? sig : (int)(p->exit_code & 0xff);
	__os_free(s);
	__xproc_win_os_release(p);   /* last access to p was above */
	if (lost) {
		/* As shadow_proc: the child's fate is unknowable. */
		(void)__xtc_exit_self_kind(XTC_DOWN_KIND_NOCONNECTION,
		    XTC_DOWN_KIND_NOCONNECTION);
		return;
	}
	xtc_exit_self(reason);
}

int
xtc_xproc_spawn(xtc_loop_t *loop, const char *name, xtc_xproc_root_fn root_fn,
                const void *arg, size_t arg_len, xtc_xproc_t **out)
{
	/* Pointer form cannot cross a fresh process image; use
	 * xtc_xproc_spawn_entry on Windows. */
	(void)loop; (void)name; (void)root_fn; (void)arg; (void)arg_len;
	if (out) *out = NULL;
	return XTC_E_NOSYS;
}

int
xtc_xproc_spawn_entry(xtc_loop_t *loop, const char *name, const char *entry,
                      const void *arg, size_t arg_len, xtc_xproc_t **out)
{
	struct xtc_xproc *p = NULL;
	SOCKET listener = INVALID_SOCKET, ctrl = INVALID_SOCKET;
	unsigned short port = 0;
	uint32_t nonce = 0;
	wchar_t exe[MAX_PATH];
	wchar_t cmd[MAX_PATH + 128];
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	uint32_t alen;
	int rc;
	(void)name;

	if (loop == NULL || entry == NULL || out == NULL) return XTC_E_INVAL;
	*out = NULL;
	if (__xproc_lookup_entry(entry) == NULL) return XTC_E_NOTFOUND;
	if (arg_len > 0 && arg == NULL) return XTC_E_INVAL;

	if ((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK) return rc;
	p->proc = NULL; p->ctrl = INVALID_SOCKET;
	p->ctrl_fd = -1; p->os_pid = -1;

	if ((rc = __xproc_listen(&listener, &port, &nonce)) != XTC_OK) {
		__os_free(p); return rc;
	}

	/* Re-exec this same binary with the child sentinel. */
	if (GetModuleFileNameW(NULL, exe, MAX_PATH) == 0) {
		closesocket(listener); __os_free(p); return XTC_E_IO;
	}
	/* The parent's pid goes on the command line for report 27: a child
	 * sending a SOCKET needs WSADuplicateSocketW's target pid, and the
	 * command line is the one channel that is in place before any frame
	 * and carries no handle, so it raises no inheritance question.  An
	 * older child image that does not parse it simply ignores a trailing
	 * token -- but both ends are always the same binary, so that case
	 * does not arise either. */
	_snwprintf(cmd, sizeof cmd / sizeof cmd[0],
	    L"\"%s\" --xtc-xproc-child %hs %u %u %lu", exe, entry,
	    (unsigned)port, (unsigned)nonce,
	    (unsigned long)GetCurrentProcessId());
	memset(&si, 0, sizeof si); si.cb = sizeof si;
	memset(&pi, 0, sizeof pi);
	if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL,
	    &si, &pi)) {
		closesocket(listener); __os_free(p); return XTC_E_IO;
	}
	CloseHandle(pi.hThread);
	p->proc = pi.hProcess;
	p->os_pid = (long)pi.dwProcessId;

	/* Accept the child's control connection + verify the nonce. */
	ctrl = __xproc_accept(listener, nonce);
	closesocket(listener);
	if (ctrl == INVALID_SOCKET) {
		TerminateProcess(p->proc, 1);
		CloseHandle(p->proc); __os_free(p); return XTC_E_IO;
	}
	p->ctrl = ctrl;
	p->ctrl_fd = (int)ctrl;   /* xtc_net_* framing operates on this */

	/* Ship the copied arg to the child as the first frame. */
	alen = (uint32_t)arg_len;
	if (xtc_net_send_frame(p->ctrl_fd, arg, arg_len) != XTC_OK) {
		(void)alen;
		TerminateProcess(p->proc, 1);
		closesocket(p->ctrl); CloseHandle(p->proc);
		__os_free(p); return XTC_E_IO;
	}
	/* Non-blocking from here, as the POSIX parent's end is: the shadow
	 * reads it with a bounded wait, and a blocking recv there would
	 * stall the whole loop until the child wrote or exited. */
	if ((rc = xtc_net_setnonblock(p->ctrl_fd)) != XTC_OK) {
		TerminateProcess(p->proc, 1);
		closesocket(p->ctrl); CloseHandle(p->proc);
		__os_free(p); return rc;
	}
	if ((rc = __os_calloc(1, sizeof *p->hold, (void **)&p->hold))
	    != XTC_OK) {
		TerminateProcess(p->proc, 1);
		closesocket(p->ctrl); CloseHandle(p->proc);
		__os_free(p); return rc;
	}
	p->hold->loop = loop;
	p->hold->proc = p->proc;
	p->hold->ctrl = p->ctrl;
	p->hold->ctrl_fd = p->ctrl_fd;
	p->hold->refs = 1;

	p->loop = loop;
	*out = p;
	return XTC_OK;
}

/* How often xtc_xproc_destroy looks for a terminated child's end. */
#define XPROC_WIN_REAP_STEP_NS  (1000LL * 1000)

void
xtc_xproc_destroy(xtc_xproc_t *p)
{
	struct __xproc_win_os *h;
	DWORD code = 0;

	if (p == NULL) return;
	h = p->hold;
	/* INVALID_HANDLE_VALUE waits for a callback already running, so
	 * none runs after this and the latch below is ours to set. */
	if (h->wait != NULL) {
		(void)UnregisterWaitEx(h->wait, INVALID_HANDLE_VALUE);
		h->wait = NULL;
	}
	if (GetExitCodeProcess(h->proc, &code) && code == STILL_ACTIVE)
		TerminateProcess(h->proc, 1);
	/* Wait for the end, as on POSIX, and leave the child's fate for a
	 * shadow still parked: it reports the DOWN, then drops the last
	 * reference.  The wait sleeps the fiber in steps, so a caller on a
	 * loop does not stall it. */
	if (!xtc_atomic_load_i32(&h->exited, xtc_mo_seq_cst)) {
		int64_t now = 0, end;

		(void)__os_clock_mono(&now);
		end = now + XPROC_TERM_WAIT_NS;
		while (WaitForSingleObject(h->proc, 0) != WAIT_OBJECT_0 &&
		    now < end) {
			(void)__xtc_fiber_sleep(XPROC_WIN_REAP_STEP_NS);
			(void)__os_clock_mono(&now);
		}
		if (WaitForSingleObject(h->proc, 0) == WAIT_OBJECT_0 &&
		    GetExitCodeProcess(h->proc, &code))
			h->exit_code = code;
		else
			h->wait_failed = 1;
		xtc_atomic_store_i32(&h->exited, 1, xtc_mo_seq_cst);
	}
	__xproc_win_os_release(h);
	__os_free(p);
}

long
xtc_xproc_os_pid(const xtc_xproc_t *p)
{
	return p == NULL ? -1 : p->os_pid;
}

int
xtc_xproc_send(xtc_xproc_t *p, const void *msg, size_t len)
{
	if (p == NULL || p->ctrl_fd < 0) return XTC_E_INVAL;
	if (len > 0 && msg == NULL) return XTC_E_INVAL;
	if (len > XTC_XPROC_MSG_MAX) return XTC_E_RANGE;
	return xtc_net_send_frame(p->ctrl_fd, msg, len);
}

int
xtc_xproc_send_fd(xtc_xproc_t *p, const void *msg, size_t len, int fd)
{
	if (p == NULL || p->ctrl_fd < 0 || fd < 0) return XTC_E_INVAL;
	if (len > 0 && msg == NULL) return XTC_E_INVAL;
	if (len > XTC_XPROC_MSG_MAX) return XTC_E_RANGE;
	/* The peer is the child: we duplicate INTO its table, which we can
	 * because CreateProcessW gave us PROCESS_DUP_HANDLE on it. */
	return __xproc_fd_send(p->ctrl_fd, msg, len, fd, p->proc);
}

/* Ensure the exit-wait + shadow proc are armed (Windows).  Idempotent. */
static int
__xproc_ensure_shadow_win(xtc_xproc_t *p)
{
	struct win_shadow_ctx *s = NULL;
	struct __xproc_win_os *h = p->hold;
	int rc;
	if (p->have_shadow) return XTC_OK;
	if ((rc = __os_calloc(1, sizeof *s, (void **)&s)) != XTC_OK) return rc;
	xtc_atomic_fetch_add_i32(&h->refs, 1, xtc_mo_relaxed);
	s->hold = h;
	s->inbox_to = p->inbox_to;
	s->end_to = p->notify_end ? p->inbox_to : XTC_PID_NONE;
	/* Spawn the shadow and publish p->shadow BEFORE arming the wait, so
	 * the shadow is parked and ready when the exit callback wakes the
	 * loop; the shadow's recv re-check covers the residual race. */
	if ((rc = xtc_proc_spawn(p->loop, win_shadow_proc, s, NULL,
	    &p->shadow)) != XTC_OK) {
		__os_free(s);
		__xproc_win_os_release(h);   /* undo the shadow's ref */
		return rc;
	}
	if (h->wait == NULL) {
		if (!RegisterWaitForSingleObject(&h->wait, h->proc,
		    __xproc_exit_cb, h, INFINITE, WT_EXECUTEONLYONCE)) {
			/* No exit wait: release the shadow, which reports
			 * NOCONNECTION, instead of leaving it parked forever.
			 */
			h->wait = NULL;
			h->wait_failed = 1;
			xtc_atomic_store_i32(&h->exited, 1, xtc_mo_seq_cst);
		}
	}
	p->have_shadow = 1;
	return XTC_OK;
}

int
xtc_xproc_notify_end(xtc_xproc_t *p)
{
	if (p == NULL || p->proc == NULL || p->ctrl_fd < 0)
		return XTC_E_INVAL;
	/* The shadow takes its receiver when it starts. */
	if (p->have_shadow)
		return XTC_E_STATE;
	p->notify_end = 1;
	return XTC_OK;
}

int
xtc_xproc_recv_from(xtc_xproc_t *p, xtc_pid_t to, xtc_pid_t *out_from)
{
	int rc;

	if (p == NULL || p->proc == NULL || p->ctrl_fd < 0)
		return XTC_E_INVAL;
	if (xtc_pid_is_none(to))
		to = xtc_self();
	if (xtc_pid_is_none(to))
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_xproc_recv_from",
		    "PROC");
	/* The shadow reads the channel, so its target is fixed when it
	 * starts: a monitor or link already armed owns the reader side. */
	if (p->have_shadow)
		return XTC_E_STATE;
	p->inbox_to = to;
	if ((rc = __xproc_ensure_shadow_win(p)) != XTC_OK) {
		p->inbox_to = XTC_PID_NONE;
		return rc;
	}
	if (out_from != NULL)
		*out_from = p->shadow;
	return XTC_OK;
}

int
xtc_xproc_monitor(xtc_xproc_t *p, uint64_t *out_ref)
{
	int rc;
	if (p == NULL || p->proc == NULL) return XTC_E_INVAL;
	if ((rc = __xproc_ensure_shadow_win(p)) != XTC_OK) return rc;
	return xtc_monitor(p->shadow, out_ref);
}

int
xtc_xproc_link(xtc_xproc_t *p)
{
	int rc;
	if (p == NULL || p->proc == NULL) return XTC_E_INVAL;
	if ((rc = __xproc_ensure_shadow_win(p)) != XTC_OK) return rc;
	return xtc_link(p->shadow);
}

int
xtc_xproc_register_entry(const char *name, xtc_xproc_root_fn fn);   /* portable, above */

/* Child-side: the re-exec'd image calls this early in main().  If the
 * sentinel argv is present, it connects the control socket, sends the
 * nonce, receives the arg frame, looks up the entry, runs
 * xtc_xproc_child_main, and _exit()s with its result -- never returning.
 * Otherwise it is a no-op and returns 0 (normal startup continues).
 * (Declared in xtc_xproc.h, like the rest of the xtc_xproc surface; no
 * PUBLIC marker here so s_include does not also emit it into orc_ext.h.)
 */
int
xtc_xproc_win_child_maybe(int argc, char **argv)
{
	const char *entry;
	unsigned port, nonce;
	SOCKET c;
	struct sockaddr_in a;
	xtc_xproc_root_fn fn;
	void *arg = NULL;
	size_t alen = 0;
	int i, r;

	/* Find the child sentinel:
	 *   --xtc-xproc-child <entry> <port> <nonce> [parent_pid]
	 * The pid is 2.5 (report 27): a child that sends a SOCKET needs it
	 * as WSADuplicateSocketW's target.  Optional in the parse so the
	 * sentinel's older four-token form still starts a child. */
	for (i = 1; i < argc; i++)
		if (strcmp(argv[i], "--xtc-xproc-child") == 0)
			break;
	if (i >= argc || (argc - i) < 4)
		return 0;   /* not a child launch (or missing args) */
	entry = argv[i + 1];
	port = (unsigned)strtoul(argv[i + 2], NULL, 10);
	nonce = (unsigned)strtoul(argv[i + 3], NULL, 10);
	if ((argc - i) > 4)
		__xproc_parent_pid = (long)strtoul(argv[i + 4], NULL, 10);

	__xproc_wsa_init();
	c = socket(AF_INET, SOCK_STREAM, 0);
	if (c == INVALID_SOCKET) return 3;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons((unsigned short)port);
	if (connect(c, (struct sockaddr *)&a, sizeof a) != 0) { /* XTC_BLOCKING_OK: child control-channel connect, setup */
		closesocket(c); return 3;
	}
	{ uint32_t n32 = (uint32_t)nonce;
	  (void)send(c, (const char *)&n32, sizeof n32, 0); } /* XTC_BLOCKING_OK: nonce send, setup */

	/* First frame is the parent's copied arg. */
	(void)xtc_net_recv_frame((int)c, &arg, &alen, 0, -1);
	fn = __xproc_lookup_entry(entry);
	if (fn == NULL) { closesocket(c); return 4; }

	r = xtc_xproc_child_main((int)c, fn, arg);
	if (arg != NULL) __os_free(arg);
	closesocket(c);
	_exit(r & 0xff);
	return r;   /* unreached */
}

/* Windows control-socket reader thread.  The IOCP loop cannot yet wait
 * on an arbitrary socket's readability (the AFD-poll path is unfinished
 * -- see KNOWN_ISSUES), so the child cannot park a fiber on recv_frame
 * as POSIX does.  Instead a dedicated OS thread does a BLOCKING recv on
 * the control socket and forwards each frame into the root proc's
 * mailbox with a cross-thread xtc_send (which nudges the loop via its
 * IOCP wakeup).  This mirrors the BEAM's Windows port reader threads.
 * Runs until the socket closes (parent gone) or the root proc exits. */
struct win_reader_ctx {
	SOCKET     sock;
	xtc_pid_t  root;
	int stop;
};

static DWORD WINAPI
win_reader_thread(LPVOID a)
{
	struct win_reader_ctx *r = a;
	for (;;) {
		uint32_t be = 0;
		size_t off = 0, len;
		char *buf;
		void *payload;
		int marked;
		if (xtc_atomic_load_i32(&r->stop, xtc_mo_seq_cst))
			break;
		/* 4-byte big-endian length prefix (the xtc_net_frame layout),
		 * whose top bit marks a frame carrying a descriptor (2.5,
		 * report 27).  Decoded by __xtc_net_frame_marked so this
		 * hand-rolled header read cannot drift from the framing
		 * layer's own. */
		while (off < 4) {
			int n = recv(r->sock, (char *)&be + off, (int)(4 - off), 0); /* XTC_BLOCKING_OK: dedicated reader thread */
			if (n <= 0) goto done;
			off += (size_t)n;
		}
		marked = __xtc_net_frame_marked((const uint8_t *)&be, &len);
		/* A zero length is a keepalive -- but only on an UNMARKED
		 * frame.  Marked means the frame carries a descriptor's
		 * marshalling, which is never empty (a prelude plus a blob at
		 * minimum), so a marked zero length is corrupt and is refused
		 * like every other malformed case rather than quietly
		 * skipped. */
		if (len == 0) {
			if (marked) break;
			continue;
		}
		if (len > (16u * 1024 * 1024)) break;  /* sanity cap */
		if (__os_malloc(len, (void **)&buf) != XTC_OK) break;
		off = 0;
		while (off < len) {
			int n = recv(r->sock, buf + off, (int)(len - off), 0); /* XTC_BLOCKING_OK */
			if (n <= 0) { __os_free(buf); goto done; }
			off += (size_t)n;
		}
		if (marked) {
			/* The parent duplicated the handle into OUR table
			 * already, so there is no peer to duplicate out of
			 * (NULL) and the blob names something of ours. */
			int ffd = -1, fsock = 0;
			size_t plen = len;
			payload = buf;
			if (__xproc_fd_unframe(&payload, &plen, NULL, &ffd,
			    &fsock) != XTC_OK) {
				__os_free(buf);
				continue;
			}
			(void)__xproc_relay_deliver(r->root, &payload, plen,
			    ffd, fsock, 0, XTC_MK_APP);
			if (payload != NULL)
				__os_free(payload);
			continue;
		}
		/* Deliver to the root proc (cross-thread; wakes its loop),
		 * waiting for room as the POSIX pump does: blocked here this
		 * thread stops reading, so the parent's send blocks in turn.
		 * The root's exit ends the wait. */
		payload = buf;
		(void)__xproc_relay_deliver(r->root, &payload, len, -1, 0, 1,
		    XTC_MK_APP);
		if (payload != NULL)
			__os_free(payload);
	}
done:
	/*
	 * The socket closed: the PARENT is gone.  Do what POSIX's pump does
	 * (report 28), not the old bare xtc_proc_wake, which ended nothing
	 * unless the root itself thought to check for a dead parent -- the
	 * Windows half of the same defect.
	 *
	 * This thread only RAISES A FLAG.  win_pdeath_proc, on the loop
	 * thread, is what exits with NOCONNECTION as reason and kind, so the
	 * link carries that reason to the root.  A kill from here would not:
	 * xtc_exit_pid ignores xtc_proc_trap_exit, so a root that wants to
	 * clean up would be unwound without the chance (measured; see
	 * win_pdeath_proc).  The wake below cuts short the slice that proc is
	 * sleeping in, so it acts at once rather than up to one slice later.
	 * child_watch_parent has been enforcing the 2 s bound since
	 * start-up, so this path cannot hang either.
	 *
	 * The flag is file-scope rather than a pointer into
	 * xtc_xproc_child_main's frame: this thread can still be inside recv
	 * when that function returns, and a pointer into a frame the caller's
	 * exit path is already reusing would be written through here.  The
	 * same reasoning applies to `r`, which child_main now waits for this
	 * thread to finish before freeing.
	 */
	if (!xtc_atomic_load_i32(&r->stop, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&__xproc_win_parent_gone, 1,
		    xtc_mo_release);
	/* Nudge the loop so the parent-death proc's slice ends at once rather
	 * than after its timeout. */
	(void)xtc_proc_wake(r->root);
	return 0;
}

/* The parent-death proc's context; see win_pdeath_proc below. */
struct win_pdeath_ctx { xtc_pid_t root; };
static void win_pdeath_proc(void *a);

/*
 * Monitor proc: start the root, the parent-death proc and the reader
 * thread, then record the root's exit reason and stop the loop.  It
 * does NOT link the root: it has to outlive the root's exit in order to
 * report it, and a link would kill it (or, trapping, complicate the one
 * job it has).  start_rc is the child's exit status when a start fails,
 * else 0; reader is the thread xtc_xproc_child_main joins.
 */
struct win_rootmon_ctx {
	xtc_loop_t *loop;
	int *exit_code;
	struct child_root_ctx *rctx;
	struct win_pdeath_ctx *pctx;
	struct win_reader_ctx *reader_ctx;
	HANDLE reader;
	int start_rc;
};
static void
win_rootmon_proc(void *a)
{
	struct win_rootmon_ctx *m = a;
	void *msg = NULL; size_t n = 0;
	uint64_t ref = 0;
	xtc_pid_t root;

	/*
	 * Spawn the root AND monitor it atomically, as child_pump_proc does
	 * on POSIX, where its comment gives the race: a root that exits
	 * before a later xtc_monitor is reported as XTC_DOWN_NOPROC, and
	 * the child exits 96.  The parent-death proc goes first, so a
	 * failure to start it leaves no root running.  Neither runs before
	 * this proc parks (all three are pinned to this loop), so the
	 * parent-death proc and the reader read the root's pid after it is
	 * set.
	 */
	if (xtc_proc_spawn(m->loop, win_pdeath_proc, m->pctx, NULL,
	    NULL) != XTC_OK) {
		m->start_rc = 7;
		(void)xtc_loop_stop(m->loop);
		return;
	}
	if (xtc_proc_spawn_monitor(m->loop, child_root_proc, m->rctx, NULL,
	    &root, &ref) != XTC_OK) {
		m->start_rc = 4;
		(void)xtc_loop_stop(m->loop);
		return;
	}
	m->pctx->root = root;
	/* The blocking control-socket reader, on its own OS thread. */
	m->reader_ctx->root = root;
	m->reader = CreateThread(NULL, 0, win_reader_thread, m->reader_ctx,
	    0, NULL);
	if (xtc_recv(&msg, &n, -1) == XTC_OK) {
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_down_info(msg, n, &di) == XTC_OK && m->exit_code) {
			/*
			 * The root's own reason IS the process's status, with
			 * one substitution: when the root died because the
			 * CHANNEL did, its reason is the kind constant
			 * XTC_DOWN_KIND_NOCONNECTION that win_pdeath_proc sent
			 * down the link, and a kind is not a status.  Report
			 * the same code the POSIX pump does, so one cause
			 * reads the same on both platforms instead of as a
			 * plausible application exit 4.
			 */
			*m->exit_code =
			    di.reason == XTC_DOWN_KIND_NOCONNECTION ?
			    XPROC_CHILD_E_CHANNEL_GONE : di.reason;
		}
	}
	if (msg) __os_free(msg);
	(void)xtc_loop_stop(m->loop);
}

/*
 * Parent-death proc: the Windows counterpart of the POSIX pump's exit
 * path (report 28).  It LINKS the root and, when the reader thread says
 * the parent has gone, exits with XTC_DOWN_KIND_NOCONNECTION as reason
 * and kind.  The link then does exactly what it does on POSIX: a root
 * that does not trap exits is killed with that reason, and one that
 * called xtc_proc_trap_exit(1) receives an 'E' it can decode and clean
 * up from.
 *
 * It exists as its own proc because the two jobs have incompatible
 * lifetimes.  The monitor above must OUTLIVE the root to report its exit
 * code; this one must DIE to deliver the parent's death through the
 * link.  One proc cannot do both, and the alternatives are worse:
 *
 *   - A kill from the reader thread (xtc_exit_pid) ignores
 *     xtc_proc_trap_exit, which governs a linked peer's exit only (see
 *     proc.c's link walk).  Measured on Windows: the child died
 *     promptly but its root never received NOCONNECTION, and the kill's
 *     reason became the process's exit code -- 4 whatever the root did,
 *     on x64 every run and on ARM64 only sometimes, so a
 *     timing-dependent wrong answer.
 *   - Having the monitor proc exit instead loses the root's exit code,
 *     since nothing is then left to read its DOWN.
 *
 * Trapping exits here keeps the link one-directional in effect: the
 * root's own exit arrives as a message this proc ignores on its way
 * out, rather than killing it early.
 */
static void
win_pdeath_proc(void *a)
{
	struct win_pdeath_ctx *m = a;

#ifdef XTC_HAVE_PROC_TRAP_EXIT
	(void)xtc_proc_trap_exit(1);
#endif
	(void)xtc_link(m->root);
	/*
	 * Short slices: the flag is set by a thread, not a message, so there
	 * is nothing to park on.  The slice matches the POSIX watch thread's
	 * XPROC_PARENT_POLL_NS rather than the pump's 20 ms, because this
	 * proc does NOTHING until the flag flips -- the pump spends its slice
	 * reading the channel, which is work, while waking this one 50 times
	 * a second for the whole life of the child buys nothing.  The reader
	 * thread's xtc_proc_wake ends the current slice as soon as the flag
	 * IS set, so the slice length does not delay the response.
	 */
	while (!xtc_atomic_load_i32(&__xproc_win_parent_gone,
	    xtc_mo_acquire)) {
		void *msg = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &msg, &n, &mi,
		    XPROC_PARENT_POLL_NS) != XTC_OK)
			continue;
		/*
		 * The root exited first (the ordinary case): its 'E' lands
		 * here because of the link.  Nothing to do -- the monitor
		 * proc reports the status and stops the loop, and this proc
		 * simply leaves.
		 *
		 * It must BE that 'E', though, and not merely any message:
		 * this proc has a pid, so an application message addressed to
		 * it would otherwise retire the parent-death delivery for the
		 * rest of the process's life.  XTC_MSG_SYS is the
		 * discriminator no xtc_send can set, and the pid must be the
		 * root's, since another proc's DOWN says nothing about this
		 * one's job.
		 */
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(msg, n, &di) == XTC_OK &&
		    xtc_pid_eq(di.pid, m->root)) {
			if (msg) __os_free(msg);
			return;
		}
		if (msg) __os_free(msg);
	}
	(void)__xtc_exit_self_kind(XTC_DOWN_KIND_NOCONNECTION,
	    XTC_DOWN_KIND_NOCONNECTION);
}

int
xtc_xproc_child_main(int ctrl_fd, xtc_xproc_root_fn root_fn, void *arg)
{
	xtc_loop_t *loop = NULL;
	struct child_root_ctx rctx;
	struct win_rootmon_ctx mctx;
	struct win_pdeath_ctx pctx;
	struct win_reader_ctx *rctxp = NULL;
	HANDLE reader = NULL;
	int exit_code = 0;
	int rc;
	int64_t nap = 1000 * 1000LL;          /* start-up retry: 1 ms, doubling */
	int64_t slept = 0;

	if (root_fn == NULL) return 2;
	/* As the POSIX child: start the bound before anything can block, so
	 * a wedged runtime cannot leave an orphan.  Windows has no
	 * getppid(), so the reader thread below is what tells this watch the
	 * parent has gone.  A failure is logged and survivable for the same
	 * reason it is on POSIX. */
	if ((rc = child_watch_parent()) != XTC_OK)
		xtc_logf(XTC_LOG_WARN,
		    "xtc_xproc child: could not start the parent-death watch "
		    "({}); this child still exits when the channel closes, but "
		    "a wedged loop will not be bounded", rc);
	/*
	 * Start the child runtime.  Creating the loop's I/O ring can fail
	 * TRANSIENTLY: on a small host with many rings being created and torn
	 * down at once (CI's 4-vCPU runners: up to 73 of 400 children in
	 * /m10.10/xproc/entry_mt_parent) io_uring setup returns an error that
	 * clears once peers release theirs.  Retry for up to ~2 s with a
	 * doubling back-off before giving up.  If it still fails, exit 240 -
	 * XTC_E_* (241..249), not a bare 3, so the parent's DOWN names why.
	 * The sleep is a plain OS sleep: no loop exists yet to yield to.
	 */
	while ((rc = xtc_loop_create(&loop)) != XTC_OK &&
	    (rc == XTC_E_INTERNAL || rc == XTC_E_NOMEM ||
	     rc == XTC_E_RESOURCE) &&
	    slept < 2000 * 1000 * 1000LL) {
		(void)__os_sleep_ns(nap);
		slept += nap;
		if (nap < 256 * 1000 * 1000LL)
			nap *= 2;
	}
	if (rc != XTC_OK)
		return (rc < 0 && rc > -10) ? 240 - rc : 3;

	/* Publish the channel for xtc_xproc_parent_send (2.4): from here on
	 * any proc in this child can answer the parent.  The reader thread
	 * below owns the inbound direction; a socket is bidirectional, so
	 * the two do not contend. */
	xtc_atomic_store_i64(&__xproc_child_ctrl, (int64_t)ctrl_fd,
	    xtc_mo_release);

	rctx.root_fn = root_fn;
	rctx.arg = arg;
	if (__os_calloc(1, sizeof *rctxp, (void **)&rctxp) != XTC_OK) {
		xtc_loop_destroy(loop);
		return 6;
	}
	/* As on POSIX: a crash ends the parent's view of this child at
	 * once, not when its dump is written (davros report 63).  Cleared
	 * below, before the caller closes the socket. */
	__xtc_crash_channel_set(ctrl_fd);
	rctxp->sock = (SOCKET)ctrl_fd;
	/* The parent-death side (report 28) links the root and exits with
	 * NOCONNECTION when the reader thread reports the parent gone. */
	memset(&pctx, 0, sizeof pctx);
	/* The monitor proc starts the root, that side, and the reader. */
	memset(&mctx, 0, sizeof mctx);
	mctx.loop = loop; mctx.exit_code = &exit_code;
	mctx.rctx = &rctx; mctx.pctx = &pctx; mctx.reader_ctx = rctxp;
	if (xtc_proc_spawn(loop, win_rootmon_proc, &mctx, NULL, NULL) != XTC_OK) {
		__xtc_crash_channel_set(-1);
		__os_free(rctxp);
		xtc_loop_destroy(loop);
		return 5;
	}

	(void)xtc_loop_run(loop);
	reader = mctx.reader;
	__xtc_crash_channel_set(-1);

	/*
	 * The root has exited.  Stop the reader, and do not free what it
	 * reads through until it has certainly finished with it.
	 *
	 * The wait is bounded at one second, as it always was, and NOTHING
	 * here tries to cut short a recv the reader is already blocked in.
	 * Two attempts at that were both worse, measured on santorini:
	 *
	 *   - shutdown(SD_BOTH) plus an untimed wait DEADLOCKS.  Windows
	 *     documents shutdown as ending further transmission, not as
	 *     returning a recv already in progress; only closesocket reliably
	 *     does that, and the socket belongs to the caller, which closes
	 *     it after this returns.  The smoke gate's xproc case hung for
	 *     over an hour.
	 *   - Even bounded, a LONGER wait changes behaviour: with the reader
	 *     still in recv the wait always runs to its limit, so the bound is
	 *     added to every child's exit latency.  Five seconds pushed the
	 *     smoke gate's own five-second wait for a DOWN past its deadline.
	 *
	 * So the wait is left alone and what changes is the FREE: the context
	 * is abandoned when the wait expires.  That is the trade the original
	 * had backwards -- it waited, discarded the result, and freed anyway,
	 * so a reader still inside recv wrote through a dangling pointer once
	 * the caller's closesocket woke it.  One abandoned 40-byte block in a
	 * process about to _exit costs nothing; a write into freed memory is
	 * a bug.  The parent-gone flag the thread also writes is file-scope
	 * now (see win_reader_thread), so no pointer into this frame reaches
	 * it either way.
	 */
	if (rctxp != NULL)
		xtc_atomic_store_i32(&rctxp->stop, 1, xtc_mo_seq_cst);
	if (reader != NULL) {
		if (WaitForSingleObject(reader, 1000) == WAIT_OBJECT_0) {
			if (rctxp != NULL) __os_free(rctxp);
		} else {
			xtc_logf(XTC_LOG_WARN,
			    "xtc_xproc child: the control reader is still "
			    "blocked; abandoning its context rather than "
			    "freeing memory it may still write");
		}
		CloseHandle(reader);
	} else if (rctxp != NULL) {
		__os_free(rctxp);   /* the thread never started */
	}
	xtc_loop_destroy(loop);
	if (mctx.start_rc != 0)
		return mctx.start_rc;
	return exit_code;
}

#endif /* _WIN32 */

/* ---- an xtc_xproc child as a supervised child (2.4) ----------------
 *
 * xtc_xproc_child_body is an ordinary proc body, so an ordinary
 * xtc_child_spec_t supervises it: name it as spec.fn with an
 * xtc_xproc_sup_t as spec.arg and the supervisor's whole policy applies
 * unchanged -- PERMANENT or TRANSIENT, the restart intensity
 * (max_restarts in period_ns), and the restart backoff
 * (spec.restart_delay_ns, 2.4).  No new spec kind and no change to the
 * spec's layout, which is why this shape was chosen over adding one: the
 * supervisor needs to know nothing about processes.
 *
 * The body is the child process's local proxy.  It spawns the OS child,
 * links its own fate to it, and exits with the SAME reason, so a crash of
 * the child process reaches the supervisor exactly as a crashing fiber
 * would, and the restart spawns a fresh process.  It is built entirely on
 * the public surface above (spawn_entry, recv_from, monitor, destroy), so
 * it needs no platform code of its own and works wherever
 * xtc_xproc_spawn_entry does.
 */

/* The incarnation-start message: see xtc_xproc_child_body. */
int
xtc_xproc_up_info(const void *msg, size_t len, xtc_pid_t *out_from)
{
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		xtc_pid_t from;
	} XTC_PACKED up;
	XTC_PACK_POP

	if (msg == NULL || len != sizeof up)
		return XTC_E_INVAL;
	memcpy(&up, msg, sizeof up);
	if (up.kind != 'U' || xtc_pid_is_none(up.from))
		return XTC_E_INVAL;
	if (out_from != NULL)
		*out_from = up.from;
	return XTC_OK;
}

/* The end-of-channel notice: see __shadow_send_end. */
int
xtc_xproc_end_info(const void *msg, size_t len, xtc_pid_t *out_from)
{
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		xtc_pid_t from;
	} XTC_PACKED end;
	XTC_PACK_POP

	if (msg == NULL || len != sizeof end)
		return XTC_E_INVAL;
	memcpy(&end, msg, sizeof end);
	if (end.kind != 'H' || xtc_pid_is_none(end.from))
		return XTC_E_INVAL;
	if (out_from != NULL)
		*out_from = end.from;
	return XTC_OK;
}

/*
 * The body's handle on its child process, reached from two places: the
 * body itself, and the exit hook below.  Heap-allocated and owned by the
 * hook, which runs exactly once on every exit path of the body proc.
 */
struct body_child {
	xtc_xproc_t *child;
	uint64_t     ref;   /* with notify_up: the body's monitor of the shadow */
};

/*
 * Destroy the body's child process (report 26.2).  Registered with
 * xtc_proc_at_exit, so it runs on EVERY end of the body proc: the recv
 * loop ending, an xtc_exit_pid from a watchdog, xtc_sup_stop (which
 * kills its children with xtc_exit_pid), or a contained fault.  Until
 * 2.5 the body destroyed its child only after the child's own DOWN, so a
 * killed body left its process running -- holding, in davros's case, a
 * GPU -- and the supervisor's restart started a second one beside it.
 *
 * It is the SOLE destroy path, which is what keeps it from running
 * twice: the DOWN path no longer destroys the child itself, it just
 * exits, and this hook then reaps an already-dead child cheaply
 * (xtc_xproc_destroy's try_wait sees it has exited and skips the
 * signals).  So there is no pointer to clear and no hook to cancel.
 *
 * Hooks run with the proc still current, outside signal context, with
 * any pending kill consumed and further kills masked (proc.c,
 * __run_proc_at_exit), which is what makes it legal for
 * xtc_xproc_destroy to PARK here on the child's pidfd: the same
 * guarantee sup.c's bounded __wait_children_gone already depends on.
 */
static void
body_destroy_child(void *a)
{
	struct body_child *h = a;
	int64_t start = 0, now = 0;

	(void)__os_clock_mono(&start);
	if (h->child != NULL)
		xtc_xproc_destroy(h->child);
	/*
	 * With notify_up, the next incarnation's start message must reach
	 * recv_to after this one's last message and DOWN.  A body that ends
	 * on its child's DOWN has that already.  A killed body does not: its
	 * shadow may still be relaying, or parked for room in recv_to's
	 * mailbox, when the supervisor starts the next body.  So wait until
	 * the shadow has fired this body's monitor, which it does after it
	 * has sent recv_to everything (recv_to's monitor of it is armed
	 * later, so its DOWN is sent first).  The bound counts from the
	 * start of the hook and is the longest the destroy itself can take
	 * (SIGTERM, then SIGKILL), so the hook never outlasts what a group
	 * restart already waits for (sup.c, XTC_SUP_CLEANUP_WAIT_NS).  A
	 * receiver that takes nothing for that long may see the next start
	 * first.
	 */
	if (h->ref != 0) {
		while (__xtc_monitor_pending(h->ref) &&
		    __os_clock_mono(&now) == XTC_OK &&
		    now - start < 2 * XPROC_TERM_WAIT_NS)
			(void)xtc_proc_sleep(1000LL * 1000);
	}
	__os_free(h);
}

/* Declared in xtc_xproc.h, like the rest of the xtc_xproc surface; no
 * PUBLIC marker here so s_include does not also emit it into orc_ext.h. */
void
xtc_xproc_child_body(void *arg)
{
	xtc_xproc_sup_t sc = XTC_XPROC_SUP_INIT;
	struct body_child *hold = NULL;
	xtc_xproc_t *child = NULL;
	xtc_loop_t *loop;
	xtc_pid_t to;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int rc;

	/* A bad spec arg ends this incarnation with the error, which its
	 * supervisor sees and a TRANSIENT spec retries until its budget --
	 * the same contract xtc_svr_child_main has for a bad arg. */
	rc = arg == NULL ? XTC_E_INVAL :
	                   __xtc_sized_in(&sc, NULL, sizeof sc, arg, 0);
	if (rc == XTC_OK && sc.entry == NULL)
		rc = XTC_E_INVAL;
	if (rc != XTC_OK) {
		(void)xtc_exit_self(rc);
		return;
	}
	if ((loop = __xtc_proc_self_loop(NULL)) == NULL) {
		(void)xtc_exit_self(XTC_E_STATE);
		return;
	}
	rc = xtc_xproc_spawn_entry(loop, sc.name, sc.entry, sc.arg,
	    sc.arg_len, &child);
	if (rc != XTC_OK) {
		/* The process would not start.  Exiting with the failure makes
		 * it the supervisor's decision, with its intensity and
		 * backoff, rather than a silent retry loop here. */
		(void)xtc_exit_self(rc);
		return;
	}
	/*
	 * Hand the child to the exit hook straight away, so every path out
	 * of this body from here on ends the process too.  A fresh proc has
	 * an empty hook table, so this only fails if something already
	 * filled it; without the hook the child could outlive a kill, which
	 * is the defect being fixed, so refuse the incarnation rather than
	 * run one that can leak a process.
	 */
	if (__os_calloc(1, sizeof *hold, (void **)&hold) != XTC_OK) {
		xtc_xproc_destroy(child);
		(void)xtc_exit_self(XTC_E_NOMEM);
		return;
	}
	hold->child = child;
	if (xtc_proc_at_exit(body_destroy_child, hold) != XTC_OK) {
		__os_free(hold);
		xtc_xproc_destroy(child);
		(void)xtc_exit_self(XTC_E_RESOURCE);
		return;
	}
	/* Child messages go wherever the spec asked, or to this body, which
	 * then forwards nothing -- a caller that wants them names a
	 * receiver.  Armed BEFORE the monitor, as recv_from requires. */
	to = xtc_pid_is_none(sc.recv_to) ? xtc_self() : sc.recv_to;
	/* Nothing can refuse a fresh handle. */
	if (!xtc_pid_is_none(sc.recv_to) && sc.notify_end != 0)
		(void)xtc_xproc_notify_end(child);
	if (!xtc_pid_is_none(sc.recv_to) &&
	    xtc_xproc_recv_from(child, to, &from) != XTC_OK)
		from = XTC_PID_NONE;
	if ((rc = xtc_xproc_monitor(child, &ref)) != XTC_OK) {
		/* The hook destroys the child on the way out.  The shadow
		 * relays to the receiver until then, so arm the receiver's
		 * monitor of it anyway, so that a DOWN still follows the last
		 * frame: best effort, as this is out of memory. */
		if (!xtc_pid_is_none(from) && sc.notify_down != 0)
			(void)__xtc_monitor_for(to, from);
		(void)xtc_exit_self(rc);
		return;
	}
	if (!xtc_pid_is_none(from) && sc.notify_down != 0) {
		/*
		 * The receiver also watches the shadow the frames come from,
		 * so its DOWN reaches the receiver from the same pid after
		 * the last of them (davros report 56).  A copy sent by this
		 * body would come from another sender, which nothing orders
		 * after the shadow's frames.  Armed after this body's own
		 * monitor, so the shadow's exit sends the receiver's DOWN
		 * first.  The shadow is on this loop and has not run yet, so
		 * it cannot have exited.  The hook destroys the child if this
		 * fails.
		 */
		if ((rc = __xtc_monitor_for(to, from)) != XTC_OK) {
			(void)xtc_exit_self(rc);
			return;
		}
	}
	if (!xtc_pid_is_none(from) && sc.notify_up != 0) {
		XTC_PACK_PUSH
		struct {
			uint8_t   kind;
			xtc_pid_t from;
		} XTC_PACKED up;
		XTC_PACK_POP

		/*
		 * Name the shadow to the receiver before it relays anything
		 * (davros report 59).  The shadow has not run yet, so this is
		 * queued before its first frame; the hook orders it after the
		 * previous incarnation's last message.  A receiver already
		 * gone has no use for it; any other failure ends the
		 * incarnation, which the supervisor retries, rather than leave
		 * the receiver unaware of a child that may then speak.
		 */
		up.kind = 'U';
		up.from = from;
		/* XTC_CONTROL_BOUND: one per incarnation. */
		rc = __xtc_send_control(NULL, to, &up, sizeof up, NULL,
		    XTC_MK_SYS);
		if (rc == XTC_OK)
			hold->ref = ref;
		else if (rc != XTC_E_INVAL) {
			(void)xtc_exit_self(rc);
			return;
		}
	}
	/* Up: tell a supervisor started with wait_children that this child
	 * has started, now that its process exists and is monitored. */
	if (__xtc_proc_start_ack_wanted())
		__xtc_proc_start_ack();

	/*
	 * Wait for the child's fate, forwarding what reaches us meanwhile.
	 * An xtc_app drain (XTC_APP_SHUTDOWN_MSG) is passed to the child so
	 * the drain covers the process too, and then we keep waiting for it
	 * to end -- xtc_xproc_destroy's bounded SIGTERM/SIGKILL is the
	 * backstop if it does not.  With sc.forward set, every other
	 * ordinary message is passed on as well (report 26.1), which is what
	 * makes a supervised child process reachable at all: the parent's
	 * only handle on it is this body's pid.
	 *
	 * The body looks at each message's kind, because forwarding makes
	 * the difference between a library signal and an application message
	 * load-bearing.  The DOWN, EXIT and ROOM layouts are public, so
	 * xtc_down_info accepts any payload of the right shape: a caller
	 * that forwarded such bytes would otherwise end the incarnation, and
	 * this body would report a fate its child never had.
	 *
	 * A drain request that another child process sent here (sc.recv_to
	 * of its body, or xtc_xproc_recv_from, names this pid) goes no
	 * further, with sc.forward too: the channel carries bytes alone, so
	 * the child would take it for its parent's.
	 *
	 * So: a SYS message that decodes as a DOWN is the child's fate; any
	 * other SYS message (a ROOM notification, a start ack) is dropped
	 * rather than forwarded, since it is addressed to this body's own
	 * runtime and would be meaningless in the child; everything else is
	 * an application message to pass on.
	 */
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		int kind, mfd, pass;

		if (__xtc_recv_kind(&m, &n, &kind, &mfd, -1) != XTC_OK)
			continue;             /* a spurious wake: keep waiting */
		if (kind == XTC_MK_SYS) {
			if (xtc_down_info(m, n, &di) == XTC_OK) {
				__os_free(m);
				/* A library signal never carries a descriptor,
				 * so there is none to release here. */
				/* Exit AS the child did, so the supervisor's
				 * policy reads the process's fate: a clean exit
				 * is clean (a TRANSIENT spec leaves it alone), a
				 * nonzero code or a signal is a failure it
				 * restarts.  The exit hook destroys the child.
				 */
				(void)__xtc_exit_self_kind(di.reason,
				    (int)di.kind);
				return;
			}
			__os_free(m);
			continue;
		}
		/*
		 * A send that fails is dropped with its message: the only
		 * reason it fails is a child already dying, whose DOWN is
		 * already on its way here.  Nothing reports the drop, because
		 * between a death and the restart there is no body to reach --
		 * see the forward note in xtc_xproc.h.
		 *
		 * A DESCRIPTOR GOES WITH ITS MESSAGE (2.5).  The receive above
		 * took any descriptor the message carried, so this body owns
		 * it, and the two features davros asked for in this round are
		 * meant to combine: forward carries requests, and a request
		 * names a fence or a step buffer by descriptor.  So the
		 * forward is xtc_xproc_send_fd, which duplicates the
		 * descriptor into the child and leaves this process its own
		 * copy -- which is then ours to close, whether the send
		 * succeeded, failed, or was never made because forward is
		 * unset.  Closing it in every case is what keeps a long-lived
		 * body (one per supervised child, re-created per restart) from
		 * costing a descriptor per message.
		 */
		pass = sc.forward != 0;
		if (xtc_app_is_shutdown_msg(m, n))
			pass = __xtc_app_is_drain(m, n, kind);
		if (pass) {
			if (mfd >= 0)
				(void)xtc_xproc_send_fd(child, m, n, mfd);
			else
				(void)xtc_xproc_send(child, m, n);
		}
		if (mfd >= 0)
			__xtc_fdpass_close(mfd, __xproc_fd_sock(mfd));
		__os_free(m);
	}
}
