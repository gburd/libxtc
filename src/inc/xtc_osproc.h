/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/xtc_osproc.h
 *	OS-process spawn + control socket + lifecycle (R3).
 *
 *	This is the "default-to-fork extension tier" backbone: a way to
 *	run work in a separate OS process -- either an exec'd program or
 *	a forked callback -- with a control channel back to the spawning
 *	loop and non-blocking lifecycle management (signal, reap, wait).
 *	Distinct from xtc_proc_spawn, which spawns an in-process fiber.
 *	Use this tier for un-cooperative or untrusted work that must not
 *	run in a loop thread (no in-thread forcible unwind exists), and
 *	for the classic one-backend-per-connection isolation model.
 *
 *	PLATFORM: POSIX, and since 2.4 Windows for the exec (argv) path.
 *	Two things Windows does not have, both of which decline with
 *	XTC_E_NOSYS rather than approximate:
 *
 *	  opts.fn, the fork-a-callback child.  Its whole point is that
 *	  the child starts as a copy of this process's address space,
 *	  which no Windows primitive gives; the nearest thing would be
 *	  to re-run the program with a flag, which only the program
 *	  itself can arrange.  A caller that wants a child on both
 *	  platforms uses opts.argv.
 *
 *	  opts.ctrl_socket, which exists to talk to such a child: the
 *	  POSIX socketpair is inherited by the fork, and an exec'd
 *	  program finds it in XTC_CTRL_FD.  So xtc_osproc_ctrl_fd is -1
 *	  on Windows, xtc_osproc_isolated_spawn and xtc_osproc_call
 *	  decline, and a Windows parent that needs a channel to an
 *	  exec'd child connects to it over xtc_net.
 *
 *	Everything else behaves the same, including the status encoding
 *	(see xtc_osproc_try_wait) and the handle hygiene: the POSIX child
 *	closes every descriptor at or above 3 before the exec or the
 *	callback, and the Windows child gets a
 *	PROC_THREAD_ATTRIBUTE_HANDLE_LIST holding nothing but the three
 *	standard handles, so neither inherits the loop's descriptors, a
 *	listening socket or a TLS connection.
 *
 *	What a forked callback still has of the parent
 *	  A COPY OF ITS MEMORY, as fork(2) gives it: keys, passwords, other
 *	  clients' data.  Code that must not read those needs a fresh image:
 *	  opts.argv, or xtc_xproc_spawn_entry.  The callback (fn) form
 *	  isolates a crash and a runaway, not a secret.  It is a copy:
 *	  what the child writes there the parent does not see, except in
 *	  memory the program itself mapped shared (an xtc_slab in shared
 *	  memory, say).  Through 2026.12.31 the loops' io_uring rings were
 *	  shared as well, and a child that wrote over them could crash the
 *	  parent.
 *	  Of the descriptors the child keeps 0, 1, 2, its control socket,
 *	  and the ones named in opts.keep_fds, but never an io_uring ring's
 *	  (3.0; through 2026.12.31 a
 *	  callback kept every one, other children's control sockets
 *	  included).  A number the parent's code remembers may name
 *	  something else in the child.  The library forgets its own: the
 *	  default logger, if its sink_fd was closed, writes to stderr, and a
 *	  loop or an xtc_osproc_t that the parent made can be destroyed (not
 *	  used: its descriptors are closed, so create a loop in the
 *	  callback).  Do not destroy an inherited xtc_xproc_t: that ends
 *	  the child it names, which is the parent's.  Leave any other
 *	  inherited handle that holds a descriptor alone (an xtc_fs_watch_t
 *	  or an xtc_bdev_t, say): closing it closes what the child has under
 *	  that number.
 *	  Signal handlers are inherited too, except that an app armed with
 *	  xtc_app_drain_on_signal is not drained by a SIGTERM to its child.
 *
 *	Control socket
 *	  When opts.ctrl_socket is set, spawn creates an AF_UNIX
 *	  SOCK_STREAM socketpair.  The PARENT end is returned by
 *	  xtc_osproc_ctrl_fd(): it is O_NONBLOCK and O_CLOEXEC and is
 *	  pollable with xtc_proc_wait_fd / wrappable with xtc_net, so the
 *	  spawning fiber can exchange control messages (framed via
 *	  xtc_net_send_frame/recv_frame) without blocking its loop.  The
 *	  CHILD end is NOT close-on-exec: a forked callback receives it as
 *	  the fn(ctrl_fd, ...) argument; an exec'd program inherits it and
 *	  finds its number in the environment variable XTC_CTRL_FD.
 *
 *	Exit notification
 *	  On Linux (>= 5.3) spawn opens a pidfd, so xtc_osproc_wait parks
 *	  the caller on a readable fd and reaps in O(1) with no SIGCHLD
 *	  handler.  On Windows it registers the process handle with the
 *	  thread pool (RegisterWaitForSingleObject), whose callback
 *	  signals a notify the waiter parks on, so the loop keeps running
 *	  there too.  On platforms without either, wait falls back to a
 *	  cooperative waitpid(WNOHANG) poll (it yields/sleeps between
 *	  probes, so it never blocks the loop) -- a kqueue EVFILT_PROC
 *	  fast path is a future optimisation.  Either way the library
 *	  installs no process-wide SIGCHLD handler, so it never collides
 *	  with an embedder's own signal handling.
 *
 *	fork() in a threaded process
 *	  An xtc executor has multiple loop + offload-pool threads.  fork
 *	  duplicates only the calling thread; locks held by other threads
 *	  are frozen in the child.  The exec path is therefore safe: the
 *	  parent resolves the program path (the PATH search execvp would
 *	  do) and formats XTC_CTRL_FD BEFORE fork, and the child only
 *	  closes fds and execve()s -- no allocation, no setenv, no lock.
 *	  (Before 1.50 the child called setenv and execvp, and wedged if a
 *	  parent thread held libc's environment lock at fork.)  The fn
 *	  (fork-only) path runs the callback in that half-initialised
 *	  child: the callback must restrict itself to async-signal-safe
 *	  work until it re-initialises its own runtime.
 */

#ifndef XTC_OSPROC_H
#define XTC_OSPROC_H

#include "xtc_export.h"

#include "xtc_base.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_osproc xtc_osproc_t;

typedef struct xtc_osproc_opts {
	size_t       size;            /* sizeof(xtc_osproc_opts_t): XTC_OSPROC_OPTS_INIT */
	const char  *name;            /* label for logs/debug; may be NULL */

	/* Exactly one of argv / fn must be set.
	 *
	 * argv != NULL: the child execvp(argv[0], argv)s a program.
	 * fn   != NULL: the child runs fn(ctrl_fd, arg) and _exit()s with
	 *               its return value (0..255).  ctrl_fd is the child's
	 *               control-socket end, or -1 if ctrl_socket == 0. */
	char *const *argv;
	int        (*fn)(int ctrl_fd, void *arg);
	void        *arg;

	int          ctrl_socket;     /* 1: create the control socketpair */

	/* Windows: 1 starts a console program with CREATE_NO_WINDOW, a
	 * console that shows no window, where by default a parent with no
	 * console of its own gives the child a new console and its window.
	 * The child keeps its standard handles either way, but one that
	 * opens CONOUT$ itself writes to the hidden console.  Ignored on
	 * POSIX.  64 bits so it lies past the 48-byte struct's tail
	 * padding, which a caller built before it passes unset. */
	int64_t      no_window;

	/* 3.0: descriptors above 2 the child keeps, beside its control
	 * socket: the n_keep_fds numbers at keep_fds, or every one with
	 * n_keep_fds XTC_OSPROC_KEEP_ALL.  The child has them under the
	 * same numbers, except that an exec still closes one marked
	 * close-on-exec.  Each is the parent's open file, socket, or
	 * channel, so name only what this child may use.  XTC_E_NOSYS on
	 * Windows when set. */
	const int   *keep_fds;
	int64_t      n_keep_fds;
} xtc_osproc_opts_t;

#define XTC_OSPROC_KEEP_ALL (-1)

#define XTC_OSPROC_OPTS_INIT { .size = sizeof(xtc_osproc_opts_t) }

/*
 * Spawn an OS process.  Callable from a loop fiber; never blocks the
 * loop.  Returns XTC_OK and *out on success; XTC_E_INVAL (bad opts:
 * neither or both of argv/fn, or a bad keep list), XTC_E_NOMEM,
 * XTC_E_NOTFOUND (no such program, on Windows, where the parent resolves
 * the name), XTC_E_NOSYS (on Windows: opts.fn, opts.ctrl_socket, or
 * opts.n_keep_fds; under the simulator: opts.argv or opts.ctrl_socket),
 * or XTC_E_INTERNAL (fork/socketpair/exec setup failed).
 *
 * PUBLIC: int  xtc_osproc_spawn __P((const xtc_osproc_opts_t *, xtc_osproc_t **));
 *
 * @context ANY
 */
XTC_API int  xtc_osproc_spawn(const xtc_osproc_opts_t *opts, xtc_osproc_t **out);

/* The child's OS process id, or -1.
 * PUBLIC: long xtc_osproc_pid __P((const xtc_osproc_t *));
 *
 * @context ANY
 */
XTC_API long xtc_osproc_pid(const xtc_osproc_t *p);

/* The parent end of the control socket (O_NONBLOCK, O_CLOEXEC), or -1
 * if no control socket was requested (and always on Windows).  Owned by
 * the handle; do not close it directly -- xtc_osproc_destroy does.
 * PUBLIC: int  xtc_osproc_ctrl_fd __P((const xtc_osproc_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_osproc_ctrl_fd(const xtc_osproc_t *p);

/* Send signal `sig` to the child (e.g. SIGTERM graceful, SIGKILL hard,
 * SIGINT cancel).  Returns XTC_OK, XTC_E_INVAL (no child, or it has
 * already been reaped), or XTC_E_INTERNAL.  Windows has no signals to
 * send another process: a terminating signal (SIGKILL, SIGTERM,
 * SIGINT) is TerminateProcess, which the child cannot handle, catch or
 * delay, and every other signal returns XTC_E_NOSYS rather than
 * pretending to deliver.  A child terminated that way reports the
 * signal in its status, as a POSIX kill of the same signal would; a
 * child that had already exited keeps its own status, as an unreaped
 * POSIX zombie does.
 * PUBLIC: int  xtc_osproc_signal __P((const xtc_osproc_t *, int));
 *
 * @context ANY
 */
XTC_API int  xtc_osproc_signal(const xtc_osproc_t *p, int sig);

/* Non-blocking reap.  If the child has exited, returns XTC_OK and (when
 * status != NULL) stores the raw waitpid status; if still running,
 * returns XTC_E_AGAIN.  After XTC_OK the child is reaped (no zombie).
 * On Windows the status is built to the same encoding, so the POSIX
 * WIFEXITED / WEXITSTATUS / WIFSIGNALED / WTERMSIG reading of it holds:
 * a child this library terminated for a signal reports that signal, and
 * any other exit reports the low 8 bits of its exit code (an exit code
 * above 255, including an unhandled exception's NTSTATUS, is truncated
 * the way POSIX truncates one).
 * PUBLIC: int  xtc_osproc_try_wait __P((xtc_osproc_t *, int *));
 *
 * @context ANY
 */
XTC_API int  xtc_osproc_try_wait(xtc_osproc_t *p, int *status);

/* Cooperative wait: park the calling fiber until the child exits (or
 * the wait runs out), reap it, and store the raw waitpid status in
 * *status.  Never blocks the loop thread.  timeout_ns: XTC_FOREVER
 * waits until the child exits, XTC_NOWAIT tries once, a positive value
 * bounds the wait.  Returns XTC_OK (exited), XTC_E_TIMEDOUT (the wait
 * ran out), XTC_E_AGAIN (XTC_NOWAIT and still running), or XTC_E_*.  Must be called from a loop fiber (it parks); off
 * a fiber it polls-and-sleeps.
 * PUBLIC: int  xtc_osproc_wait __P((xtc_osproc_t *, int *, int64_t));
 *
 * @context FIBER
 */
XTC_API int  xtc_osproc_wait(xtc_osproc_t *p, int *status, int64_t timeout_ns);

/* Close the control socket + pidfd and free the handle.  Does NOT kill
 * or reap a still-running child (signal + wait first for a clean
 * shutdown); if the child already exited it is reaped here so it does
 * not linger as a zombie.
 * PUBLIC: void xtc_osproc_destroy __P((xtc_osproc_t *));
 *
 * @context ANY
 */
XTC_API void xtc_osproc_destroy(xtc_osproc_t *p);

/* ---- isolated-worker ergonomics ------------------------------------
 *
 * The request/reply convenience over the control socket: real MMU
 * isolation (a separate OS process) with a simple framed call.  The
 * parent spawns a worker, then xtc_osproc_call() ships a request frame
 * and parks for the reply (never blocking the loop).  The child runs
 * xtc_osproc_serve(), which loops handling framed requests until the
 * socket closes.
 */

/* Spawn a forked isolated worker running fn(ctrl_fd, arg), with a
 * control socket always created.  The worker has a copy of this
 * process's memory and none of its descriptors (see "What a forked
 * callback still has of the parent" above).  Equivalent to xtc_osproc_spawn with
 * opts{.name, .fn, .arg, .ctrl_socket=1}, so it is XTC_E_NOSYS on
 * Windows and under the simulator.
 *
 * PUBLIC: int xtc_osproc_isolated_spawn __P((const char *, int (*)(int, void *), void *, xtc_osproc_t **));
 *
 * @context ANY
 */
XTC_API int xtc_osproc_isolated_spawn(const char *name,
                                      int (*fn)(int ctrl_fd, void *arg), void *arg,
                                      xtc_osproc_t **out);

/* Parent side: send a request frame to the worker and park for its
 * reply frame (allocated with the xtc allocator; free with xtc_free).
 * max_reply caps the reply (0 = uncapped).  timeout_ns: XTC_FOREVER
 * waits until the reply is complete, XTC_NOWAIT tries once, a positive
 * value bounds the whole call, the send of the request included.
 * XTC_NOWAIT is of little use here: the worker has had no time to
 * answer, so the call nearly always fails, and then costs the worker
 * (below).  Requires a control socket.  Returns XTC_OK, XTC_E_TIMEDOUT
 * when the wait runs out (XTC_E_AGAIN for XTC_NOWAIT), XTC_E_INVAL for a
 * bad argument, XTC_E_RANGE for a reply over max_reply, XTC_E_STATE as
 * below, or XTC_E_*.  After a failure other than a bad argument *reply is
 * NULL and *reply_len is 0.
 *
 * NB: a call that fails once it has begun to send, by its timeout above
 * all, ends the handle's use for calls: the worker may still answer, and
 * nothing in the frames would tell that reply from the next one.  Every
 * later call returns XTC_E_STATE.  Replace the worker (xtc_osproc_signal,
 * _wait, _destroy, and a new spawn).  A caller killed in the call
 * counts, and so does a second fiber that calls while the first one's
 * call is in progress: that second call is XTC_E_STATE and the first is
 * not disturbed.  Through 2026.12.31 the next call returned the earlier
 * request's reply, and the timeout did not bound the send.
 *
 * PUBLIC: int xtc_osproc_call __P((xtc_osproc_t *, const void *, size_t, void **, size_t *, size_t, int64_t));
 *
 * @context FIBER
 */
XTC_API int xtc_osproc_call(xtc_osproc_t *p, const void *req, size_t req_len,
                            void **reply, size_t *reply_len, size_t max_reply,
                            int64_t timeout_ns);

/* Child-side handler: given a request, produce a reply.  Set *reply
 * (malloc'd, or NULL for an empty reply) and *reply_len; return XTC_OK
 * to send it and keep serving, or non-XTC_OK to stop.  xtc_osproc_serve
 * frees *reply after sending. */
typedef int (*xtc_osproc_handler_fn)(const void *req, size_t req_len,
                                     void **reply, size_t *reply_len,
                                     void *arg);

/* Child side: serve framed requests on ctrl_fd until the peer closes
 * (or a handler stops it).  Returns the handler's stop code, or XTC_OK
 * on clean EOF.
 *
 * PUBLIC: int xtc_osproc_serve __P((int, xtc_osproc_handler_fn, void *));
 *
 * @context THREAD
 */
XTC_API int xtc_osproc_serve(int ctrl_fd, xtc_osproc_handler_fn handler, void *arg);

#ifdef __cplusplus
}
#endif

#endif /* XTC_OSPROC_H */
