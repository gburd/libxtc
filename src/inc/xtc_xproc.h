/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_xproc.h
 *	Cross-fork spawn / send / link / monitor: extend the Erlang-style
 *	process relations across a fork() boundary, not just between fibers
 *	inside one OS process.  This is the SINGLE-HOST subset of the
 *	distributed design -- a stepping stone toward --enable-dist, built
 *	over a local socketpair rather than TCP.
 *
 *	A parent xtc_xproc_spawn()s a child that runs its own xtc runtime; the
 *	two are joined by the xtc_osproc control socketpair.  The parent
 *	gets an xtc_xpid_t handle for the child.  Over that handle it can:
 *	  - xtc_xproc_send  a message that the child's runtime delivers to its
 *	    root proc (a byte payload, copied);
 *	  - xtc_xproc_monitor / xtc_xproc_link to the child so a child CRASH or EXIT
 *	    surfaces as a normal xtc DOWN in the monitoring fiber, with the
 *	    signal / exit code decoded from the child's waitpid status;
 *	  - observe XTC_DOWN_KIND_NOCONNECTION if the control channel dies
 *	    before a clean exit is seen (the local analog of node-down).
 *
 *	The child side runs xtc_xproc_child_main(ctrl_fd, root_fn, arg): it
 *	stands up a relay that receives xtc_xproc_send payloads and delivers
 *	them to root_fn's proc, and it ENDS THE CHILD PROCESS when the
 *	parent closes the channel or the child's own runtime finishes.  How
 *	a dying parent takes its child with it is spelled out at
 *	xtc_xproc_child_main below; in short, the child does not outlive its
 *	parent, and a root that wants to clean up first asks with
 *	xtc_proc_trap_exit(1) and has two seconds to do it.
 *
 *	PLATFORM: POSIX only (fork + socketpair + waitpid); the Windows
 *	xtc_osproc entry points decline, and so do these.
 */

#ifndef XTC_XPROC_H
#define XTC_XPROC_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"
#include "xtc_loop.h"
#include "xtc_proc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_xproc xtc_xproc_t;

/* A cross-process pid: the child handle plus (reserved) a node-local pid
 * within that child.  For the MVP a message addresses the child's root
 * proc; local_pid is reserved for the future per-child pid routing the
 * distributed design specifies. */
typedef struct xtc_xpid {
	xtc_xproc_t *child;      /* the fork'd child this pid lives in */
	xtc_pid_t    local_pid;  /* reserved: pid within the child (0 = root) */
} xtc_xpid_t;

/* The child's entry: stand up the relay on `ctrl_fd`, spawn root_fn as
 * the child's root proc, and pump the relay + loop until the parent
 * closes the channel.  Call this from the fn passed to xtc_xproc_spawn (it is
 * the child-side counterpart).  Returns the child's exit code. */
typedef void (*xtc_xproc_root_fn)(void *arg);

/*
 * PUBLIC: int  xtc_xproc_spawn __P((xtc_loop_t *, const char *, xtc_xproc_root_fn, const void *, size_t, xtc_xproc_t **));
 * PUBLIC: int  xtc_xproc_register_entry __P((const char *, xtc_xproc_root_fn));
 * PUBLIC: int  xtc_xproc_spawn_entry __P((xtc_loop_t *, const char *, const char *, const void *, size_t, xtc_xproc_t **));
 * PUBLIC: void xtc_xproc_destroy __P((xtc_xproc_t *));
 * PUBLIC: long xtc_xproc_os_pid __P((const xtc_xproc_t *));
 * PUBLIC: int  xtc_xproc_send __P((xtc_xproc_t *, const void *, size_t));
 * PUBLIC: int  xtc_xproc_send_fd __P((xtc_xproc_t *, const void *, size_t, int));
 * PUBLIC: int  xtc_xproc_recv_from __P((xtc_xproc_t *, xtc_pid_t, xtc_pid_t *));
 * PUBLIC: int  xtc_xproc_notify_end __P((xtc_xproc_t *));
 * PUBLIC: int  xtc_xproc_end_info __P((const void *, size_t, xtc_pid_t *));
 * PUBLIC: int  xtc_xproc_parent_send __P((const void *, size_t));
 * PUBLIC: int  xtc_xproc_parent_send_fd __P((const void *, size_t, int));
 * PUBLIC: int  xtc_xproc_monitor __P((xtc_xproc_t *, uint64_t *));
 * PUBLIC: int  xtc_xproc_link __P((xtc_xproc_t *));
 * PUBLIC: int  xtc_xproc_child_main __P((int, xtc_xproc_root_fn, void *));
 * PUBLIC: void xtc_xproc_child_body __P((void *));
 * PUBLIC: int  xtc_xproc_up_info __P((const void *, size_t, xtc_pid_t *));
 * PUBLIC: int  xtc_xproc_win_child_maybe __P((int, char **));
 */

/*
 * Fork a child that runs `root_fn`.  The child's runtime is stood up by
 * the library; root_fn receives, as its arg, a pointer to a copy of the
 * `arg`/`arg_len` bytes the parent passed (or NULL if arg_len == 0).
 * The parent gets an xtc_xproc handle in *out.  Must be called from a
 * fiber on `loop` (it registers a monitor-relay proc there).
 *
 * POSIX ONLY (fork preserves the address space, so a raw function
 * pointer is meaningful in the child).  Returns XTC_E_NOSYS on Windows,
 * where a child is a fresh process image and a function pointer does not
 * survive -- use xtc_xproc_spawn_entry there (and portably).
 *
 * The child has a COPY OF THIS PROCESS'S MEMORY, secrets included, so
 * root_fn must be code you trust with them; for code you do not, use
 * xtc_xproc_spawn_entry, whose child is a fresh image.  It has none of
 * this process's descriptors but 0, 1, and 2 (3.0; through 2026.12.31 it
 * had all of them, other children's channels included): send it what it
 * needs with xtc_xproc_send_fd, or spawn it with xtc_osproc_spawn and
 * keep_fds, its fn calling xtc_xproc_child_main.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_spawn(xtc_loop_t *loop, const char *name,
                             xtc_xproc_root_fn root_fn,
                             const void *arg, size_t arg_len,
                             xtc_xproc_t **out);

/*
 * Register a child root function under a name in a process-global table.
 * The SAME binary (parent and any re-exec'd child) resolves the name to
 * the same function, so this is the portable bridge that works where a
 * raw function pointer cannot survive process creation (Windows).  Call
 * it once, early, in code that runs in BOTH the parent and the child
 * image (e.g. before parsing argv in main, or a constructor).  Names are
 * short strings; re-registering a name replaces the binding.  Returns
 * XTC_OK, XTC_E_INVAL, or XTC_E_RESOURCE if the table is full.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_register_entry(const char *name, xtc_xproc_root_fn fn);

/*
 * Spawn a child that runs the root function registered under `entry`
 * (see xtc_xproc_register_entry).  It RE-EXECS this binary, which looks
 * the name up in its own copy of the registry: CreateProcess on Windows,
 * fork+execve on POSIX (1.50+; before that POSIX forked straight into a
 * child runtime, which could deadlock the child of a multithreaded
 * parent).  The child side is xtc_xproc_win_child_maybe, which the
 * binary must call first thing in main() on EVERY platform.  On POSIX,
 * if this image never called it, the entry path falls back to a plain
 * fork (re-exec would re-run main() in the child) with the async-
 * signal-safety caveat of xtc_xproc_spawn.
 * `arg`/`arg_len` are copied and delivered to the root function as its
 * arg.  Otherwise identical to xtc_xproc_spawn (monitor, send, destroy all
 * work the same).  Returns XTC_E_NOTFOUND if `entry` is not registered.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_spawn_entry(xtc_loop_t *loop, const char *name, const char *entry,
                                   const void *arg, size_t arg_len, xtc_xproc_t **out);

/* Tear down the handle: terminate (SIGTERM, 2s, SIGKILL) and reap the
 * child if still running, close the channel, free the handle.  NULL is a
 * no-op; destroying a handle twice is undefined.  Safe while monitored.
 *
 * @context THREAD
 */
XTC_API void xtc_xproc_destroy(xtc_xproc_t *p);

/* The child's OS pid (for logging), or -1.
 *
 * @context ANY
 */
XTC_API long xtc_xproc_os_pid(const xtc_xproc_t *p);

/* Send a byte payload (copied) to the child's root proc.  It arrives in
 * the child root's mailbox as an ordinary xtc_recv message.  Returns
 * XTC_E_INVAL if the channel is closed, or XTC_E_RANGE above
 * XTC_XPROC_MSG_MAX.  Back-pressure reaches the PARENT: the child's pump
 * waits for room in a full root mailbox instead of dropping the message,
 * which stops it reading the channel, so the channel fills and this call
 * waits in turn, with no timeout: a fiber parks, a plain thread blocks
 * (a message carrying a descriptor is offered once, as xtc_xproc(3)
 * says).  Through 2.1.13 and v2026.12.04 the pump dropped every message
 * past the root's mailbox_cap after this call returned XTC_OK.
 *
 * @context FIBER
 */
XTC_API int  xtc_xproc_send(xtc_xproc_t *p, const void *msg, size_t len);

/*
 * The largest message either direction carries (2.4).  A frame bigger
 * than this is refused with XTC_E_RANGE at the sender, and a received
 * one ends the relay rather than allocating it: the channel is a control
 * path, and bulk data belongs in shared memory with a message naming the
 * offset.  Two ways to arrange that: pass the memory's descriptor with
 * xtc_xproc_send_fd (a Linux memfd, a FreeBSD SHM_ANON object, a Windows
 * section handle), so nothing is ever named and nothing can be left
 * behind; or an xtc_slab with XTC_SLAB_SHARED_MEMORY, which both sides
 * open by name.
 */
#define XTC_XPROC_MSG_MAX  (1u * 1024 * 1024)

/*
 * Sending a file descriptor with a message (2.5).
 *
 * xtc_xproc_send_fd is xtc_xproc_send and xtc_xproc_parent_send_fd is
 * xtc_xproc_parent_send, each with ONE descriptor carried alongside the
 * bytes.  `len` may be 0 (a descriptor on its own) and is capped at
 * XTC_XPROC_MSG_MAX as the plain calls are.  Codes are theirs, plus
 * XTC_E_INVAL for a negative fd, XTC_E_IO when the platform would not
 * duplicate it (a Windows handle whose type refuses duplication), and
 * XTC_E_AGAIN when TOO MANY DESCRIPTORS ARE ALREADY IN FLIGHT.  They do
 * not wait out a full channel as the plain calls do: on POSIX one the
 * receiver has stopped reading also returns XTC_E_AGAIN, with nothing
 * sent, for the reason below.
 *
 * That last code is a real limit, not a theoretical one: an AF_UNIX
 * socket caps how many SCM_RIGHTS descriptors may be sent but not yet
 * received, and the cap is small (measured on Linux 6.12 with a plain
 * socketpair and no libxtc: the 279th in-flight descriptor is refused).
 * It does NOT clear with time, nor with the socket becoming writable --
 * the socket is writable throughout -- and only the receiver TAKING
 * descriptors clears it.  So a caller that gets XTC_E_AGAIN must let the
 * receiver catch up before retrying.  Nothing was sent, so the caller
 * still owns its fd and may retry with the same arguments.  A consumer
 * sending one descriptor per unit of work (a fence per step) never
 * approaches the cap; one sending thousands while the receiver does not
 * read must pace itself.
 *
 * THE CALLER KEEPS ITS DESCRIPTOR.  The receiver gets a duplicate of its
 * own, referring to the same open file, socket, pipe or mapping; closing
 * either leaves the other usable.  The duplicate is close-on-exec on
 * POSIX and non-inheritable on Windows, so it does not leak into a
 * further child.
 *
 * THE RECEIVER OWNS IT ONLY IF IT ASKS.  The descriptor arrives WITH its
 * message, in xtc_msg_info_t.fd, and only a receive through
 * xtc_recv_match_info with an out_info whose size covers that field takes
 * ownership (close it with xtc_fs_close, or closesocket on Windows for a
 * socket).  A message taken by xtc_recv, xtc_recv_match, an
 * xtc_recv_match_info with no out_info or an older one -- or freed
 * unread because the receiver died or its mailbox was torn down -- has
 * its descriptor closed by the library.  So a receiver that knows
 * nothing about descriptors leaks none.
 *
 * TYPE.  The fd is an int, the type every libxtc descriptor has
 * (xtc_fs.h, xtc_io.h, xtc_net.h).  On Windows it is a SOCKET or a
 * HANDLE cast to int, the same cast the channel's own control socket
 * uses; handle values are 32-bit-safe by documented guarantee.  It is
 * NOT a CRT file descriptor: a caller holding one (xtc_fs_open returns a
 * CRT fd there) passes _get_osfhandle(fd), and a receiver that wants a
 * CRT fd wraps the value with _open_osfhandle.  A small integer is legal
 * in both namespaces, so the library cannot guess which one it was given
 * and does not try.
 *
 * MECHANISM, per platform (xtc_xproc(3) has the detail):
 *   - POSIX: sendmsg/recvmsg with SCM_RIGHTS on the channel's AF_UNIX
 *     socketpair, received with MSG_CMSG_CLOEXEC where it exists.
 *   - Windows: DuplicateHandle into (or out of) the child, through the
 *     child process handle the parent already holds; a socket goes by
 *     WSADuplicateSocketW + WSASocketW instead, which is the documented
 *     path and the only one that works for a layered provider.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_send_fd(xtc_xproc_t *p, const void *msg, size_t len,
                               int fd);

/*
 * Child-to-parent messages (2.4).
 *
 * xtc_xproc_parent_send, called in the CHILD, sends a byte payload
 * (copied) to the parent.  It is addressed to whichever proc the parent
 * named with xtc_xproc_recv_from; until the parent calls that, the
 * message waits in the channel.  Any proc in the child may call it (its
 * senders are serialized), and from a fiber it parks rather than blocking
 * the child's loop thread.  A receiver that does not read fills the
 * channel, and the send then waits until it reads, with no timeout: a
 * fiber parks, a plain thread blocks.  Through v2026.12.18 a fiber's
 * send on a full channel failed with XTC_E_INTERNAL instead (davros
 * report 57), and so did the parent's xtc_xproc_send when the relay was
 * waiting on the channel.  Returns XTC_OK; XTC_E_STATE in a process
 * that is not an xtc_xproc child; XTC_E_RANGE above XTC_XPROC_MSG_MAX;
 * XTC_E_INVAL for a NULL msg with a nonzero len.
 *
 * xtc_xproc_recv_from, called in the PARENT, names the proc `to` that
 * receives this child's messages (XTC_PID_NONE = the calling proc), and
 * in *out_from (may be NULL) the pid they will arrive FROM.  Each
 * message arrives as an ordinary xtc_recv message, so the receiver needs
 * nothing new to read them.
 *
 * THE BYTES ARE THE CHILD'S CHOICE, so a receiver decides nothing by
 * them that the child may not decide.  The library's own receivers take
 * no child message for a call, a reply, a DOWN, or (3.0) a drain request
 * (XTC_APP_SHUTDOWN_MSG): through 2026.12.31 a child that sent those
 * bytes ended the server, nested supervisor, registry reaper, or other
 * child process's body that `to` named.  xtc_app_is_shutdown_msg sees
 * bytes alone, so a receiver of the program's own that both drains and
 * hears from a child compares the sender with *out_from first.
 *
 * That pid is the same one the child's DOWN comes from (the internal
 * shadow proc reports both), which is what makes the two ordered: the
 * messages and the DOWN sit in one mailbox from one sender, every
 * delivered message is queued before the shadow exits, so the DOWN is
 * necessarily LAST -- a receiver that sees the DOWN has already seen
 * every message the child sent.  Tell them apart the usual way:
 * xtc_down_info accepts the DOWN and rejects a child message, and
 * only the DOWN carries XTC_MSG_SYS (xtc_recv_match_info's msg_info).  A
 * child message is never confused with one from another proc, because no
 * other proc has that pid.
 *
 * Back-pressure reaches the CHILD.  A delivery into a full mailbox waits
 * for room instead of dropping the message, which stops the parent
 * reading the channel, so the channel fills and the child's next
 * xtc_xproc_parent_send blocks in turn.  Nothing is queued without bound
 * on the parent, and nothing is silently lost.  A receiver that exits
 * ends the relay (the remaining messages are discarded); the child's DOWN
 * is still delivered to its monitors.
 *
 * Call xtc_xproc_recv_from BEFORE xtc_xproc_monitor or xtc_xproc_link:
 * the shadow reads the channel, so its target is fixed when it starts.
 * Afterwards it returns XTC_E_STATE, as it does for a second call.  It
 * returns XTC_E_STATE off a proc with `to` NONE, and XTC_E_INVAL for a
 * NULL or destroyed handle.
 *
 * After the PARENT dies the child's send fails: the channel closes, so
 * xtc_xproc_parent_send returns XTC_E_INVAL, and the child's own pump
 * sees the close and SHUTS THE CHILD PROCESS DOWN (xtc_xproc_child_main
 * states exactly how, and what a root that traps exits gets instead).
 *
 * @context FIBER
 * @context PROC xtc_xproc_recv_from
 */
XTC_API int  xtc_xproc_recv_from(xtc_xproc_t *p, xtc_pid_t to,
                                 xtc_pid_t *out_from);
XTC_API int  xtc_xproc_parent_send(const void *msg, size_t len);
XTC_API int  xtc_xproc_parent_send_fd(const void *msg, size_t len, int fd);

/*
 * Ask for an end notice (3.0): the receiver that xtc_xproc_recv_from
 * names then gets one XTC_MSG_SYS message, from the pid its messages
 * come from, when the child's end of the channel closes, after the last
 * message and before the DOWN.  xtc_xproc_end_info decodes it.  Call it
 * before xtc_xproc_recv_from, xtc_xproc_monitor or xtc_xproc_link;
 * afterwards it returns XTC_E_STATE, and without xtc_xproc_recv_from no
 * notice is sent.  XTC_E_INVAL for a NULL or destroyed handle.
 *
 * Every child sends one, whatever its end: a clean exit, a crash, a
 * kill, or a channel the parent shut.  What it adds is time.  The kernel
 * holds a dying process's descriptors open until its core is written,
 * so the end of the channel, the exit and the DOWN all wait for the
 * core, which for a large process can take minutes.  A child that has
 * called xtc_crash_handler_install instead closes its side of the
 * channel when one of the signals that handler takes arrives (on
 * Windows, an exception it dumps, or abort()), before the dump and the
 * core, and so does xtc_panic (XTC_PANIC, XTC_ASSERT) with or without
 * the handler.  So the notice comes at once, and the DOWN, with the real
 * signal, when the child is reaped.  A receiver that sees the notice
 * knows the child will send nothing more and should get no more work.
 * A child without the handler sends it with the DOWN, as the channel
 * ends then.  The notice also comes, with the child alive, when the
 * relay stops on a channel that is out of step.  Through v2026.12.21 the
 * receiver learned of a crash only from the DOWN, after the core (davros
 * report 63).
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_notify_end(xtc_xproc_t *p);

/*
 * Decode the end notice of xtc_xproc_notify_end (or
 * xtc_xproc_sup_t.notify_end): XTC_OK with the pid it came from, the
 * pid the child's messages and DOWN come from, in *out_from (out_from
 * may be NULL), or XTC_E_INVAL for any other message.  It reads bytes
 * only, so a receiver that must not be fooled by its peers checks
 * XTC_MSG_SYS.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_end_info(const void *msg, size_t len,
                                xtc_pid_t *out_from);

/*
 * Monitor the child from the calling fiber: when the child exits or
 * crashes -- or its control channel dies -- the caller receives a normal
 * xtc DOWN message (decode with xtc_down_info).  The DOWN's kind is
 * XTC_DOWN_KIND_EXIT / _SIGNAL decoded from the child's waitpid status,
 * or XTC_DOWN_KIND_NOCONNECTION if the channel died first.  *out_ref (if
 * non-NULL) receives the monitor reference.  Must be called from a fiber.
 *
 * @context PROC
 */
XTC_API int  xtc_xproc_monitor(xtc_xproc_t *p, uint64_t *out_ref);

/*
 * Bidirectionally LINK the calling fiber to the child (like xtc_link,
 * across the fork boundary).  Link semantics are xtc_link's (BEAM, since
 * 1.55.1) in both directions.  If the linking fiber exits ABNORMALLY (a
 * kill, a nonzero code) the child observes its control channel end and
 * shuts down, as it does when the parent process dies (see
 * xtc_xproc_child_main for the child's side of that, including the
 * bounded cleanup window a trapping root gets); the parent half-closes
 * its end within about 100 ms of the exit.  A normal exit of the linker
 * is silent and leaves the child running until xtc_xproc_destroy.
 * Through 2.7 only the parent's death ended the child.  An abnormal
 * child exit (nonzero code, signal) KILLS the linking fiber unless it
 * traps exits; a clean exit is silent.  Call xtc_proc_trap_exit(1) first to
 * receive an EXIT message instead, for every child exit (decode with
 * xtc_down_info).  Must be called from a fiber.  Use xtc_xproc_monitor
 * instead when you want a one-way DOWN without binding the caller's own
 * fate to the child.
 *
 * @context PROC
 */
XTC_API int  xtc_xproc_link(xtc_xproc_t *p);

/*
 * Child-side entry.  Call this from the child body (the process the fork
 * lands in) with the inherited control fd, the root proc function, and
 * its arg.  It stands up a child runtime, delivers parent xtc_xproc_send
 * payloads into root_fn's mailbox, and returns the child's exit code
 * when the channel closes or root_fn's proc finishes.  Most embedders do
 * not call this directly -- xtc_xproc_spawn arranges the child side -- but it
 * is public so a re-exec'd child (a future extension) can re-enter.
 *
 * WHEN THE PARENT DIES (2.5), the child does not outlive it.  The parent
 * going away -- a crash, a SIGKILL, an OOM kill, or simply exiting
 * without xtc_xproc_destroy -- closes the control channel, and the
 * child's pump then:
 *
 *   - exits with XTC_DOWN_KIND_NOCONNECTION as its reason and kind, the
 *     same pair the parent side reports when a child's fate is
 *     unknowable; and
 *   - because the root proc is LINKED to that pump, the root goes with
 *     it.  A root that does not trap exits is killed by the link, the
 *     loop goes idle, and the process exits normally.  A root that
 *     called xtc_proc_trap_exit(1) receives the exit as an ordinary
 *     message instead (decode it with xtc_down_info: kind
 *     XTC_DOWN_KIND_NOCONNECTION) and MAY RUN CLEANUP before returning.
 *
 * Backing both of those is a hard bound: two seconds after the parent's
 * death the process _exit()s with status 254 whatever the runtime is
 * doing.  That covers a root that traps exits and never returns, and a
 * root blocked in a C call off the fiber, which no link can reach.  Two
 * seconds is the same grace period xtc_xproc_destroy gives SIGTERM
 * before SIGKILL.
 *
 * A thread libxtc starts in every child, at the top of this function and
 * before anything can block, enforces it: it polls getppid() every
 * 100 ms and, once the parent has gone, waits out the two seconds and
 * exits.  On a thread and on the real clock rather than a timer or the
 * loop, because the cases it exists for include a WEDGED loop, which
 * would starve any of those; started here rather than when the channel
 * closes, because a loop that seizes up BEFORE the parent dies would
 * never arm anything; and comparing getppid() with the value recorded at
 * start-up rather than with 1, because under a PID namespace, or beneath
 * an ancestor holding PR_SET_CHILD_SUBREAPER, a reparented child is
 * given the subreaper's pid.
 *
 * No kernel parent-death signal is used.  PR_SET_PDEATHSIG and
 * PROC_PDEATHSIG_CTL fire the instant the parent dies, before the pump
 * can report and before a trapping root can clean up, and SIGKILL
 * cannot be caught, so neither can coexist with the grace period.  The
 * thread needs no kernel support, so macOS and illumos -- which have no
 * such primitive -- get the same guarantee as Linux and FreeBSD.
 *
 * IF THAT THREAD CANNOT START (pthread_create at the thread limit, say)
 * the child goes on without it and LOGS the failure to the default
 * logger.  What is lost is only the wedged-loop backstop: the pump still
 * ends the child when the channel closes, and the link still carries
 * NOCONNECTION to the root, so everything above holds for every case but
 * a loop that stops running fibers.  Refusing to start the child
 * instead would trade a rare degraded guarantee for a certain failure,
 * which is the worse bargain for a child that may hold the resource the
 * parent is waiting on.
 *
 * NB: on the xtc_xproc_spawn (fork-without-exec) path this runs in the
 * child of a multithreaded fork, where only async-signal-safe calls are
 * strictly legal, and starting a thread allocates.  If another thread
 * held the allocator lock at the moment of fork, such a child can
 * deadlock.  The exposure is not new or specific to this thread --
 * xtc_loop_create, a few lines later, allocates too, and so does any
 * root that does -- and libxtc has shipped one bug of exactly that shape
 * before (the 2.1.8 blocking-pool atfork fix).  An embedder that cannot
 * accept it uses xtc_xproc_spawn_entry, whose child is a fresh exec'd
 * image with one thread and no inherited locks.
 *
 * So a root that holds a resource the parent cares about (a GPU, a
 * device handle, a lock in shared memory) gets a bounded, documented
 * window to release it, and an embedder that needs none of that need do
 * nothing at all.
 *
 * WHAT A SUPERVISOR SEES.  A parent that is alive learns its child's
 * fate from the DOWN its shadow reports, and the channel-closed case
 * arrives there as kind XTC_DOWN_KIND_EXIT with exit_code 240, not as
 * kind NOCONNECTION: the only channel a shadow has for the kind is the
 * waitpid status, and a process that exits has exited.  (NOCONNECTION on
 * the PARENT side means the parent could not learn the fate at all.)
 * Nothing receives it in the usual case, since the parent that would
 * have is the one that died, so the status is really for the process
 * supervisor above -- systemd, an init container, a wait()ing shell.
 * The four causes are distinct values, so that supervisor can tell them
 * apart:
 *
 *   240  the control channel ended; the child shut down in order
 *   241..249  the child's loop would not start (240 - XTC_E_*)
 *   250..253  a re-exec'd child could not reach its entry
 *   254  the parent died AND the root outstayed the grace period
 *
 * Before 2.5 the channel-closed path stored the KIND CONSTANT (4) as its
 * status and so reported "exited 4", which a reader could not tell from
 * an application exit code 4.
 *
 * @context THREAD
 */
XTC_API int  xtc_xproc_child_main(int ctrl_fd, xtc_xproc_root_fn root_fn, void *arg);

/*
 * An xtc_xproc child as a SUPERVISED child (2.4).
 *
 * Name xtc_xproc_child_body as an xtc_child_spec_t's fn and a const
 * xtc_xproc_sup_t * as its arg, and the supervised child IS a child
 * PROCESS running `entry`.  The supervisor's whole policy then applies
 * unchanged -- XTC_RESTART_PERMANENT or _TRANSIENT, the restart
 * intensity (opts.max_restarts in opts.period_ns), and the restart
 * backoff (spec.restart_delay_ns / _max_ns) -- because the spec is an
 * ORDINARY one: this is a proc body, not a new spec kind, so nothing
 * about the spec's layout changes and the supervisor needs to know
 * nothing about processes.
 *
 *   - The body spawns the process with xtc_xproc_spawn_entry, monitors
 *     it, and exits with the SAME reason and kind the child did.  So a
 *     child process killed by a signal reaches the supervisor as
 *     XTC_DOWN_KIND_SIGNAL, a nonzero exit as _EXIT with that code, and a
 *     clean exit as _CLEAN -- which is what a TRANSIENT spec needs in
 *     order to leave a child that finished alone and restart one that
 *     crashed.  Each restart spawns a FRESH process.
 *   - A spawn that fails ends the incarnation with that error, so the
 *     supervisor's intensity and backoff govern the retry rather than a
 *     loop inside the body.
 *   - XTC_APP_SHUTDOWN_MSG (an xtc_app drain) is forwarded to the child
 *     process, and the body then waits for it to end, so the drain covers
 *     the process; xtc_xproc_destroy's bounded SIGTERM/SIGKILL is the
 *     backstop for a child that ignores it.  One that another child
 *     process sent to this body is dropped, forward or not.
 *   - recv_to (optional) is the proc the child's xtc_xproc_parent_send
 *     messages are delivered to, exactly as xtc_xproc_recv_from would.
 *     It must be a proc that outlives the restarts, since each
 *     incarnation re-arms it; XTC_PID_NONE = the child's messages are not
 *     relayed.
 *   - notify_down (optional, 3.0): when nonzero and recv_to is set,
 *     recv_to also receives each incarnation's DOWN, an XTC_MSG_SYS
 *     message from the pid that incarnation's messages come from, after
 *     the last of them.  So a receiver that sees the DOWN has every
 *     message the dead child sent, and the next incarnation's arrive
 *     from a new pid.  It is xtc_xproc_recv_from's ordering, given to the
 *     receiver rather than to the body.  The DOWN carries the child's
 *     fate (the kind and code the body exits with) and a monitor ref
 *     the receiver did not ask for, which xtc_demonitor does not know.
 *     Through v2026.12.18 recv_to never learned that a child had died
 *     (davros report 56).
 *   - notify_up (optional, 3.0): when nonzero and recv_to is set, recv_to
 *     also receives an XTC_MSG_SYS message at the start of each
 *     incarnation, naming the pid that incarnation's messages and DOWN
 *     will come from; decode it with xtc_xproc_up_info.  It arrives
 *     before the first of them, and after every message and the DOWN of
 *     the incarnation before, so a receiver can tell an incarnation that
 *     has started and not yet spoken (to send it work, or monitor it)
 *     from one it has not heard of.  It comes from the body, not from
 *     that pid.  When the body is killed (xtc_exit_pid, xtc_sup_stop, a
 *     group restart) it waits for the dying incarnation's last message
 *     to reach recv_to before it ends, for up to 4 s from the kill (the
 *     longest xtc_xproc_destroy takes): a recv_to that takes nothing
 *     for longer than that, while the dead child's messages wait for
 *     room, may see the next start before them.  That wait is the
 *     body's exit, so with a recv_to that does not drain, a killed body
 *     takes up to those 4 s to leave the proc table instead of
 *     milliseconds: a group restart and xtc_sup_stop wait for it (within
 *     their 5 s cleanup bound), and xtc_app_shutdown with a force_ns
 *     under 4 s may report it as a survivor.
 *     Through v2026.12.21 recv_to learned an incarnation's pid only from
 *     its first message (davros report 59).
 *   - notify_end (optional, 3.0): when nonzero and recv_to is set,
 *     recv_to also receives each incarnation's end notice, as
 *     xtc_xproc_notify_end describes: after its last message, before its
 *     DOWN, and long before the DOWN when the child crashes with
 *     xtc_crash_handler_install's handler and writes a core (davros
 *     report 63).  So with all three set recv_to sees, per incarnation,
 *     start, messages, end, DOWN.
 *   - forward (optional, 2.5): when nonzero, every message the body
 *     receives that is not its child's DOWN is passed to the child
 *     process with xtc_xproc_send, in arrival order.  The body is the
 *     only sender on that channel, so arrival order IS send order.  This
 *     is what lets a supervised child process be SENT WORK: the parent's
 *     only handle on it is the body's pid (by spec.reg_name, or
 *     xtc_app_registry), and without this nothing sent to that pid
 *     reaches the child.  XTC_APP_SHUTDOWN_MSG is forwarded either way.
 *
 *     BYTES CROSS, NOT WHAT THEY WERE SENT AS (3.0).  An xtc_svr_cast or
 *     xtc_fsm_send to the body reaches the child's root as a plain
 *     message: a server there gets it in handle_info, where through
 *     2026.12.31 handle_cast got it, and a machine drops it.  An
 *     xtc_svr_call or xtc_fsm_call to the body times out, as it always
 *     did, since a reply has no way back.  Send the child a plain message
 *     and have it answer with xtc_xproc_parent_send.
 *
 *     A DESCRIPTOR GOES WITH ITS MESSAGE.  A forwarded message that
 *     carries one (xtc_msg_info_t.fd) is sent with xtc_xproc_send_fd, so
 *     a request may name a fence, a step buffer or any other object by
 *     descriptor and the child receives its own duplicate.  The body then
 *     closes ITS copy, which is the ownership rule applied to the body
 *     like any other receiver: it took the message with a full-size
 *     out_info, so the descriptor was its to pass on and to release.
 *     Nothing the forwarding caller holds is touched.
 *
 *     A send that fails is DROPPED, and the message with it: the only
 *     reason it fails is that the child is already dying, and its DOWN
 *     is already on its way to the supervisor.  There is deliberately no
 *     delivery report -- a caller cannot learn that its message reached
 *     no child, because between a death and the restart there is no body
 *     to reach: xtc_send to the old pid fails with XTC_E_INVAL, and a
 *     caller that needs the next incarnation waits for it with
 *     xtc_reg_whereis_wait(reg, name, old_pid, ...).  Treat the channel
 *     as what it is, a pipe to a process that can die, and make the
 *     request idempotent or re-issue it after the restart.
 *
 *     A DROPPED SEND TAKES ITS DESCRIPTOR WITH IT.  The body closes its
 *     copy either way, so a forward that fails leaves the child with no
 *     handle on the object and tells nobody.  Besides a dying child
 *     there is one other way to get here: xtc_xproc_send_fd answers
 *     XTC_E_AGAIN when too many descriptors are already in flight on the
 *     channel (see xtc_xproc_send_fd below), which a sender pacing
 *     itself would retry and the body does not -- it has one message in
 *     hand and no queue to defer it to.  A consumer sending one
 *     descriptor per unit of work never approaches that cap; one that
 *     might, and that must know the object arrived, asks the child
 *     rather than the body.
 *   - A supervisor started with wait_children waits for this child: it is
 *     up once its process exists and is monitored.
 *
 * The body registers an exit hook (xtc_proc_at_exit) that destroys its
 * child process, so ANY end of the body ends the process with it: a
 * clean stop, an xtc_exit_pid from a watchdog, xtc_sup_stop (which kills
 * its children with xtc_exit_pid), or a contained fault.  Until 2.5 only
 * the child's own DOWN and the drain path did that, so a killed body
 * left its process running and the supervisor's restart started a
 * second one beside it.
 *
 * The xtc_xproc_sup_t, its entry name and its arg bytes must outlive the
 * supervisor.  `entry` must be registered with xtc_xproc_register_entry
 * in code that runs in both the parent and the child image, and the
 * binary must call xtc_xproc_win_child_maybe first thing in main(), as
 * xtc_xproc_spawn_entry always requires.
 */
typedef struct xtc_xproc_sup {
	size_t      size;      /* sizeof(xtc_xproc_sup_t) */
	const char *entry;     /* xtc_xproc_register_entry name (required) */
	const char *name;      /* optional, for logs */
	const void *arg;       /* copied to each incarnation (or NULL) */
	size_t      arg_len;
	xtc_pid_t   recv_to;   /* child messages go here (NONE = nowhere) */
	/* Pass messages the body receives on to the child process (2.5).
	 * int64_t, not int: the released struct is 56 bytes with no tail
	 * padding to reuse, so a 32-bit field would leave 4 bytes of
	 * padding that a later field could not portably claim. */
	int64_t     forward;
	int64_t     notify_down; /* recv_to gets each child's DOWN (3.0) */
	int64_t     notify_up;   /* recv_to gets each child's pid first (3.0) */
	int64_t     notify_end;  /* recv_to gets each child's end notice (3.0) */
} xtc_xproc_sup_t;

#define XTC_XPROC_SUP_INIT { .size = sizeof(xtc_xproc_sup_t) }

/* @context HANDLER */
XTC_API void xtc_xproc_child_body(void *arg);

/*
 * Decode the incarnation-start message xtc_xproc_sup_t.notify_up sends
 * recv_to: XTC_OK with the pid the incarnation's messages and DOWN come
 * from in *out_from (out_from may be NULL), or XTC_E_INVAL for any other
 * message.  Like xtc_down_info it reads bytes only, so a receiver that
 * must not be fooled by its peers takes the message with
 * xtc_recv_match_info and checks XTC_MSG_SYS.
 *
 * @context ANY
 */
XTC_API int  xtc_xproc_up_info(const void *msg, size_t len,
                               xtc_pid_t *out_from);

/*
 * The re-exec'd child image's entry point, on every platform (the name
 * predates POSIX re-exec).  Call it as the first statement of main() --
 * after registering entries -- in a binary that hosts xtc_xproc_spawn_entry
 * children: if the cross-process-child sentinel argv is present it
 * connects the control channel, receives its arg, runs the registered
 * entry, and _exit()s -- never returning.  Otherwise it returns 0 and
 * normal startup continues; on POSIX it also records that this binary
 * has the hook, which is what enables re-exec for xtc_xproc_spawn_entry.
 *
 * @context THREAD
 */
XTC_API int  xtc_xproc_win_child_maybe(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* XTC_XPROC_H */
