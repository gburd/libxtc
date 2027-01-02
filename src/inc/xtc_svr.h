/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_svr.h
 *	The L4 gen_server: a structured pattern for a long-running
 *	process that handles three kinds of incoming traffic:
 *
 *	  - call:  a synchronous request expecting a reply.
 *	  - cast:  a fire-and-forget command.
 *	  - info:  any other message that lands in the mailbox
 *	           (timer ticks, monitor DOWNs, raw sends, etc.)
 *
 *	Only xtc_svr_call makes a call and only xtc_svr_cast makes a cast:
 *	the message's envelope says which it is, not its bytes.  Any other
 *	message, an xtc_send of any bytes included, is an info.  An empty
 *	one is dropped.
 *
 *	The server runs as an xtc_proc.  Behaviour is supplied via a
 *	vtable of callbacks.  All callbacks run in the server's
 *	process; they may use any xtc_proc / xtc_sync API.
 *
 *	Modeled on Erlang's gen_server.  The xtc_call_t handle ties
 *	a synchronous reply back to its caller via xtc_chan_oneshot
 *	so the caller can park on the reply with a timeout.
 */

#ifndef XTC_SVR_H
#define XTC_SVR_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc.h"
#include "xtc_chan.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes for handle_call / handle_cast / handle_info: the
 * callback may either keep running (XTC_SVR_CONTINUE) or request
 * the server to stop (XTC_SVR_STOP).  handle_call may also defer its
 * reply (XTC_SVR_NOREPLY): it saved the call with xtc_svr_call_save
 * and will xtc_svr_reply later. */
#define XTC_SVR_CONTINUE   0
#define XTC_SVR_STOP       1
#define XTC_SVR_NOREPLY    2

/* The req / msg a handler is passed is aligned for any fundamental type
 * on a 64-bit target (2.1.14), whatever address the caller sent it from, so
 * a handler may read a typed value straight from it (xtc_proc.h,
 * ALIGNMENT).  Through 2.1.13 a call's payload sat at offset 10 or 26 of
 * its frame and a cast's at 1. */

typedef struct xtc_svr     xtc_svr_t;
typedef struct xtc_svr_call xtc_svr_call_t;

typedef struct xtc_svr_callbacks {
	size_t size;        /* sizeof(xtc_svr_callbacks_t): XTC_SVR_CALLBACKS_INIT */
	int  (*init)        (void *state);                              /* OK to be NULL */
	int  (*handle_call) (void *state, const void *req, size_t req_size,
	                     xtc_svr_call_t *call);                     /* required if calls used */
	int  (*handle_cast) (void *state, const void *msg, size_t size); /* OK to be NULL */
	int  (*handle_info) (void *state, const void *msg, size_t size); /* OK to be NULL */
	/* Runs before the next recv when a callback armed a continuation via
	 * xtc_svr_continue(cont); `cont` is that argument.  Lets init (or a
	 * handler) return fast -- unblocking the caller / the supervisor --
	 * and finish expensive work off the critical path, race-free (no
	 * self-send that could race an incoming message).  A handle_continue
	 * may itself arm another continuation.  OK to be NULL (an armed
	 * continuation with no handler is dropped). */
	void (*terminate)   (void *state, int reason);                  /* OK to be NULL */
	int  (*handle_continue)(void *state, void *cont);               /* OK to be NULL */
} xtc_svr_callbacks_t;

/* Set the callbacks with designated initializers after it:
 * { .size = sizeof(xtc_svr_callbacks_t), .handle_call = f }. */
#define XTC_SVR_CALLBACKS_INIT { .size = sizeof(xtc_svr_callbacks_t) }

typedef struct xtc_svr_opts {
	size_t      size;          /* sizeof(xtc_svr_opts_t): XTC_SVR_OPTS_INIT */
	const char *name;          /* optional, for logs */
	size_t      mailbox_cap;   /* 0 = default */
} xtc_svr_opts_t;

#define XTC_SVR_OPTS_INIT { .size = sizeof(xtc_svr_opts_t) }

/*
 * PUBLIC: int       xtc_svr_start __P((xtc_loop_t *, const xtc_svr_callbacks_t *, void *, const xtc_svr_opts_t *, xtc_svr_t **));
 * PUBLIC: int       xtc_svr_stop __P((xtc_svr_t *));
 * PUBLIC: int       xtc_svr_join __P((xtc_svr_t *, int64_t));
 * PUBLIC: xtc_pid_t xtc_svr_pid __P((const xtc_svr_t *));
 *
 * PUBLIC: int       xtc_svr_call __P((xtc_pid_t, const void *, size_t, void **, size_t *, int64_t));
 * PUBLIC: int       xtc_svr_call_abortable __P((xtc_pid_t, const void *, size_t, void **, size_t *, int64_t, xtc_abort_token_t *));
 * PUBLIC: int       xtc_svr_cast __P((xtc_pid_t, const void *, size_t));
 * PUBLIC: int       xtc_svr_reply __P((xtc_svr_call_t *, const void *, size_t));
 * PUBLIC: int       xtc_svr_continue __P((void *));
 * PUBLIC: xtc_svr_call_t *xtc_svr_call_save __P((const xtc_svr_call_t *));
 */

/* Start is asynchronous: xtc_svr_start spawns the server and returns
 * before init runs.  A failed init runs terminate and ends the server
 * with xtc_exit_self(init's code): a monitor sees DOWN kind EXIT with
 * that code (2.1.3; before, the DOWN was CLEAN). */
XTC_API int       xtc_svr_start(xtc_loop_t *loop,
                                const xtc_svr_callbacks_t *cb,
                                void *state,
                                const xtc_svr_opts_t *opts,
                                xtc_svr_t **out);

XTC_API int       xtc_svr_stop(xtc_svr_t *svr);
XTC_API int       xtc_svr_join(xtc_svr_t *svr, int64_t timeout_ns);
XTC_API xtc_pid_t xtc_svr_pid(const xtc_svr_t *svr);

/* Synchronous call: send `req`, wait for reply, copy reply into a
 * heap-allocated buffer that the caller must xtc_free.  Callable from a
 * proc or from a plain thread.  Returns:
 *   XTC_OK          -- *out_reply / *out_size populated
 *   XTC_E_AGAIN     -- timeout
 *   XTC_E_NOTFOUND  -- the server exited before replying (noticed
 *                      within ~25 ms; any timeout, including -1)
 *   XTC_E_INVAL     -- bad pid / not a server / server already gone
 * A timed-out, aborted or server-gone call only stops the CALLER
 * waiting.  A reply the server sends afterwards to an off-proc caller is
 * discarded (that xtc_svr_reply returns XTC_E_NOTFOUND); to an in-proc
 * caller it is delivered to the caller's mailbox (the reply's bytes and
 * the call's 8-byte tag; never confused with an application message,
 * whatever its bytes), which the
 * caller's next xtc_svr_call discards; a proc that makes no further call
 * can still see it with a plain xtc_recv. */
XTC_API int xtc_svr_call(xtc_pid_t target,
                         const void *req, size_t req_size,
                         void **out_reply, size_t *out_size,
                         int64_t timeout_ns);

/* Like xtc_svr_call, but cancellable: while waiting for the reply the
 * abort token is polled, and the call returns XTC_E_ABORTED if it
 * fires first.  Fire the token's source (xtc_abort_source_fire) from
 * a timeout or a cancel-request path -- the cooperative cancellation
 * primitive (e.g. a statement timeout delivering a cancel at the next
 * wait point).  Cancellation stops only the caller's wait; the
 * server keeps processing, and a late reply is handled as for a
 * timed-out xtc_svr_call. */
XTC_API int xtc_svr_call_abortable(xtc_pid_t target,
                                   const void *req, size_t req_size,
                                   void **out_reply, size_t *out_size,
                                   int64_t timeout_ns, xtc_abort_token_t *tok);

/* Fire-and-forget: send `msg` to the server.  Server's handle_cast
 * (if non-NULL) will see it; if NULL, falls through to handle_info. */
XTC_API int xtc_svr_cast(xtc_pid_t target, const void *msg, size_t size);

/* From inside handle_call, send the reply and release the call.
 * Each call must be replied exactly once.  The reply to an in-process
 * caller is never refused for a full mailbox (mailbox_cap), as a DOWN is
 * not: only a caller that has exited refuses it.  Through 2.1.13 a
 * caller at its cap lost the reply and waited out its timeout. */
XTC_API int xtc_svr_reply(xtc_svr_call_t *call,
                          const void *reply, size_t size);

/*
 * Arm a continuation from within a server callback (init or a handle_*):
 * handle_continue(state, cont) runs before the server's next recv.  Use
 * it to return from init quickly (unblocking the supervisor / the
 * xtc_svr_start caller) and finish expensive setup before the first
 * message, without the self-send that races an incoming message.
 * Returns XTC_E_INVAL if called outside a server callback.
 */
XTC_API int xtc_svr_continue(void *cont);

/*
 * Deferred reply (gen_server:reply/2).  The xtc_svr_call_t passed to
 * handle_call is valid only for the duration of that callback.  To
 * reply LATER -- after a batch fills, after other shards answer, after
 * a timer fires -- call xtc_svr_call_save() inside handle_call to get
 * a heap-allocated handle that outlives the callback, stash it in the
 * server state, return XTC_SVR_NOREPLY, and call xtc_svr_reply() on
 * the saved handle from any later callback.  xtc_svr_reply frees a
 * saved handle after sending.  Each saved handle must be replied
 * exactly once.
 *
 * Safe for in-proc callers (the reply routes to the caller's mailbox
 * by tag, so it is harmless even if the caller has gone).  For an
 * off-proc caller the reply targets the caller's stack-resident reply
 * slot, so the caller must remain blocked in xtc_svr_call (not time
 * out) until the deferred reply is sent.
 */
XTC_API xtc_svr_call_t *xtc_svr_call_save(const xtc_svr_call_t *call);

#ifdef __cplusplus
}
#endif

#endif /* XTC_SVR_H */
