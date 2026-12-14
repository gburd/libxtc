/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_chan.h
 *	The L3 channels:
 *
 *	  oneshot:    one sender, one receiver, exactly-one message.
 *	  mpsc:       bounded multi-producer single-consumer queue.
 *	  watch:      many-to-many "latest value wins" slot (one frame).
 *	  mpmc:       bounded multi-producer multi-consumer queue.
 *	  broadcast:  every receiver sees every message.
 *	  demand:     a queue whose producer sends only against granted
 *	              demand (backpressure).
 *
 *	All channels have explicit bounded capacity; out-of-capacity
 *	behaviour is documented per type and tracked via xtc_res so
 *	callers cannot exhaust memory.
 *
 *	The try_ calls (and the sends of oneshot, watch, broadcast and
 *	demand, and the receives of watch and broadcast) never wait: they
 *	return XTC_E_AGAIN when the channel is full or empty.  A task that
 *	wants to wait registers a waker (the _set_waker calls) and parks
 *	until it fires, then tries again.  Every side that can find the channel
 *	full or empty has one (2.9: the mpsc and mpmc send sides, the
 *	mpmc receive side and a broadcast subscriber): it fires on every
 *	change the waiter could be waiting for (an item for a receiver,
 *	room for a sender, the close for both), and at once when that
 *	already holds.  A waker is one slot: registering replaces the
 *	previous one, and it stays registered until replaced.
 *
 *	WAITING (2.9).  A coroutine or a proc that would rather wait in
 *	place calls the parking form instead: xtc_chan_<kind>_send and
 *	_recv for mpsc and mpmc, xtc_chan_oneshot_recv,
 *	xtc_chan_demand_recv and xtc_chan_demand_send_timeout, and
 *	xtc_chan_broadcast_recv_timeout.  Each takes `int64_t timeout_ns`:
 *	XTC_FOREVER waits until the operation can complete or the channel
 *	is closed, XTC_NOWAIT tries once, a positive value bounds the
 *	wait.  Each returns XTC_OK, XTC_E_TIMEDOUT when the timeout ran
 *	out, XTC_E_CLOSED on a closed channel (a receive: closed and
 *	drained), XTC_E_AGAIN only for XTC_NOWAIT on a full or empty
 *	channel, and XTC_E_RESOURCE or XTC_E_INVAL as the try_ form does.
 *	The wait parks the calling fiber and the loop runs on; a sender or
 *	a close on any thread or loop wakes it.  Off a fiber it blocks the
 *	calling OS thread on a condvar, as xtc_future_wait does (and on the
 *	simulator's own thread off a fiber it returns XTC_E_STATE, since
 *	nothing could end the wait).  Every waiter is woken by every
 *	change and re-tries, so a waiter that loses the item to another
 *	waits again.  A kill of a waiting proc is delivered as at any
 *	other wait; it never takes the item.
 *
 *	The forms whose name already says _send (oneshot, watch,
 *	broadcast) never wait, and keep their meaning; xtc_chan_demand_send
 *	and xtc_chan_broadcast_recv shipped as non-blocking, so their
 *	parking forms take _timeout.  A watch has nothing to wait for but
 *	its first value, and has no parking form.
 */

#ifndef XTC_CHAN_H
#define XTC_CHAN_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"
#include "xtc_loop.h"
#include "xtc_res.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ----- oneshot ----------------------------------------------------- */

typedef struct xtc_chan_oneshot xtc_chan_oneshot_t;

/*
 * PUBLIC: int  xtc_chan_oneshot_create __P((xtc_res_t *, xtc_chan_oneshot_t **));
 * PUBLIC: void xtc_chan_oneshot_destroy __P((xtc_chan_oneshot_t *));
 * PUBLIC: int  xtc_chan_oneshot_send __P((xtc_chan_oneshot_t *, void *));
 * PUBLIC: int  xtc_chan_oneshot_try_recv __P((xtc_chan_oneshot_t *, void **));
 * PUBLIC: int  xtc_chan_oneshot_set_waker __P((xtc_chan_oneshot_t *, const xtc_waker_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_chan_oneshot_create(xtc_res_t *res, xtc_chan_oneshot_t **out);
XTC_API void xtc_chan_oneshot_destroy(xtc_chan_oneshot_t *c);

/*
 * Send the single message.  Idempotent on a closed channel: a second
 * send returns XTC_E_INVAL.  Always succeeds in the open case (the
 * slot has capacity 1).  If a waker has been registered, fires it.
 *
 * @context ANY
 */
XTC_API int  xtc_chan_oneshot_send(xtc_chan_oneshot_t *c, void *msg);

/* Non-blocking receive.  Returns XTC_E_AGAIN if nothing yet.
 *
 * @context ANY
 */
XTC_API int  xtc_chan_oneshot_try_recv(xtc_chan_oneshot_t *c, void **out);

/*
 * Wait for the message (2.9).  timeout_ns: XTC_FOREVER waits until the
 * message is sent, XTC_NOWAIT tries once, a positive value bounds the
 * wait.  XTC_OK and *out, XTC_E_TIMEDOUT, or XTC_E_AGAIN for XTC_NOWAIT
 * before the send.  The message stays: a second call returns it again.
 *
 * PUBLIC: int  xtc_chan_oneshot_recv __P((xtc_chan_oneshot_t *, int64_t, void **));
 *
 * @context FIBER
 */
XTC_API int  xtc_chan_oneshot_recv(xtc_chan_oneshot_t *c, int64_t timeout_ns,
                                   void **out);

/*
 * Register a waker to fire when send happens.  Replaces any prior
 * waker.  The receiver pattern: register waker, return PENDING from
 * the task; when waker fires, try_recv.
 *
 * @context ANY
 */
XTC_API int  xtc_chan_oneshot_set_waker(xtc_chan_oneshot_t *c, const xtc_waker_t *w);

/* ----- mpsc bounded ------------------------------------------------ */

typedef struct xtc_chan_mpsc xtc_chan_mpsc_t;

/*
 * PUBLIC: int  xtc_chan_mpsc_create __P((xtc_res_t *, size_t, xtc_chan_mpsc_t **));
 * PUBLIC: void xtc_chan_mpsc_destroy __P((xtc_chan_mpsc_t *));
 * PUBLIC: int  xtc_chan_mpsc_try_send __P((xtc_chan_mpsc_t *, void *));
 * PUBLIC: int  xtc_chan_mpsc_try_recv __P((xtc_chan_mpsc_t *, void **));
 * PUBLIC: int  xtc_chan_mpsc_set_waker __P((xtc_chan_mpsc_t *, const xtc_waker_t *));
 * PUBLIC: int  xtc_chan_mpsc_shutdown __P((xtc_chan_mpsc_t *));
 * PUBLIC: size_t xtc_chan_mpsc_len __P((const xtc_chan_mpsc_t *));
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_create(xtc_res_t *res, size_t capacity,
                                    xtc_chan_mpsc_t **out);
XTC_API void   xtc_chan_mpsc_destroy(xtc_chan_mpsc_t *c);

/*
 * Try to send.  Returns:
 *   XTC_OK            on success
 *   XTC_E_AGAIN       channel full (caller is responsible for backpressure;
 *                     register a waker via _set_waker if you want to
 *                     wait for capacity)
 *   XTC_E_INVAL       closed channel
 *   XTC_E_RESOURCE    global slot cap (xtc_res XTC_RES_CHAN_SLOTS) hit
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_try_send(xtc_chan_mpsc_t *c, void *msg);

/* Non-blocking receive.  Returns XTC_E_AGAIN on empty, and also when the
 * oldest slot is reserved by a sender that has not finished writing it
 * (len may then be nonzero); it never spins.  The sender's write fires
 * the waker.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_try_recv(xtc_chan_mpsc_t *c, void **out);

/*
 * The parking send and receive (2.9; see WAITING above).  timeout_ns:
 * XTC_FOREVER waits until there is room (an item, for recv) or the
 * channel is closed, XTC_NOWAIT tries once, a positive value bounds the
 * wait.  XTC_OK, XTC_E_TIMEDOUT, XTC_E_CLOSED (recv: closed and
 * drained), XTC_E_AGAIN for XTC_NOWAIT only, XTC_E_RESOURCE (send) as
 * try_send, XTC_E_INVAL for a NULL argument.  xtc_chan_mpsc_recv is the
 * single consumer's, like try_recv.
 *
 * Note that a waiting sender turns on the receive's fence, as
 * xtc_chan_mpsc_set_send_waker does, and that a recv that finds a slot
 * reserved by a producer that has not written it yet re-polls it every
 * 100 us until it is written.
 *
 * PUBLIC: int    xtc_chan_mpsc_send __P((xtc_chan_mpsc_t *, void *, int64_t));
 * PUBLIC: int    xtc_chan_mpsc_recv __P((xtc_chan_mpsc_t *, int64_t, void **));
 *
 * @context FIBER
 */
XTC_API int    xtc_chan_mpsc_send(xtc_chan_mpsc_t *c, void *msg,
                                  int64_t timeout_ns);
XTC_API int    xtc_chan_mpsc_recv(xtc_chan_mpsc_t *c, int64_t timeout_ns,
                                  void **out);

/* Register the consumer's waker.  Fired on every successful send.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_set_waker(xtc_chan_mpsc_t *c, const xtc_waker_t *w);

/*
 * Register a sender's waker (2.9): fired by every receive and by
 * xtc_chan_mpsc_shutdown, so a producer that found the channel full
 * learns there is room.  It also fires at once when there is room, the
 * channel is closed, or the consumer has not yet seen that a sender
 * waits (its receive in flight may not wake it).  A wake is a hint:
 * the woken sender tries again and re-registers if it is still full.
 *
 * Note that the receive stays fence-free until a send waker is first
 * registered; from then on every receive pays one full fence, the cost
 * of waking a sender exactly.
 *
 * PUBLIC: int  xtc_chan_mpsc_set_send_waker __P((xtc_chan_mpsc_t *, const xtc_waker_t *));
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_set_send_waker(xtc_chan_mpsc_t *c,
                                            const xtc_waker_t *w);

/*
 * Close the channel.  Subsequent sends fail; pending receives drain
 * the buffer then return XTC_E_INVAL on the next call.  Fires both
 * wakers.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpsc_shutdown(xtc_chan_mpsc_t *c);

/* @context ANY */
XTC_API size_t xtc_chan_mpsc_len(const xtc_chan_mpsc_t *c);

/* ----- watch (latest-value-wins) ----------------------------------- */

typedef struct xtc_chan_watch xtc_chan_watch_t;

/*
 * PUBLIC: int  xtc_chan_watch_create __P((xtc_res_t *, xtc_chan_watch_t **));
 * PUBLIC: void xtc_chan_watch_destroy __P((xtc_chan_watch_t *));
 * PUBLIC: int  xtc_chan_watch_send __P((xtc_chan_watch_t *, void *));
 * PUBLIC: int  xtc_chan_watch_recv __P((xtc_chan_watch_t *, void **));
 *
 * @context ANY
 */
XTC_API int  xtc_chan_watch_create(xtc_res_t *res, xtc_chan_watch_t **out);
XTC_API void xtc_chan_watch_destroy(xtc_chan_watch_t *c);
XTC_API int  xtc_chan_watch_send(xtc_chan_watch_t *c, void *value);
XTC_API int  xtc_chan_watch_recv(xtc_chan_watch_t *c, void **out);

/* ----- mpmc bounded ----------------------------------------------- */

typedef struct xtc_chan_mpmc xtc_chan_mpmc_t;

/*
 * Bounded multi-producer multi-consumer queue: a mutex-protected
 * ring.  Out-of-capacity behaviour matches mpsc:
 * try_send returns XTC_E_AGAIN, callers register a waker if they
 * want to wait.
 *
 * PUBLIC: int    xtc_chan_mpmc_create __P((xtc_res_t *, size_t, xtc_chan_mpmc_t **));
 * PUBLIC: void   xtc_chan_mpmc_destroy __P((xtc_chan_mpmc_t *));
 * PUBLIC: int    xtc_chan_mpmc_try_send __P((xtc_chan_mpmc_t *, void *));
 * PUBLIC: int    xtc_chan_mpmc_try_recv __P((xtc_chan_mpmc_t *, void **));
 * PUBLIC: int    xtc_chan_mpmc_shutdown __P((xtc_chan_mpmc_t *));
 * PUBLIC: size_t xtc_chan_mpmc_len __P((const xtc_chan_mpmc_t *));
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpmc_create(xtc_res_t *res, size_t capacity,
                                    xtc_chan_mpmc_t **out);
XTC_API void   xtc_chan_mpmc_destroy(xtc_chan_mpmc_t *c);
XTC_API int    xtc_chan_mpmc_try_send(xtc_chan_mpmc_t *c, void *msg);
XTC_API int    xtc_chan_mpmc_try_recv(xtc_chan_mpmc_t *c, void **out);
XTC_API int    xtc_chan_mpmc_shutdown(xtc_chan_mpmc_t *c);
XTC_API size_t xtc_chan_mpmc_len(const xtc_chan_mpmc_t *c);

/*
 * The mpmc wakers (2.9).  The receive waker fires on every send and on
 * shutdown, and at once when an item is queued or the channel is
 * closed; the send waker fires on every receive and on shutdown, and at
 * once when there is room or the channel is closed.  One slot each: with
 * several receivers (or senders) waiting, register a waker that wakes
 * them all, or use the parking calls, which queue every waiter.
 *
 * PUBLIC: int    xtc_chan_mpmc_set_recv_waker __P((xtc_chan_mpmc_t *, const xtc_waker_t *));
 * PUBLIC: int    xtc_chan_mpmc_set_send_waker __P((xtc_chan_mpmc_t *, const xtc_waker_t *));
 *
 * @context ANY
 */
XTC_API int    xtc_chan_mpmc_set_recv_waker(xtc_chan_mpmc_t *c,
                                            const xtc_waker_t *w);
XTC_API int    xtc_chan_mpmc_set_send_waker(xtc_chan_mpmc_t *c,
                                            const xtc_waker_t *w);

/*
 * The parking send and receive (2.9; see WAITING above).  timeout_ns:
 * XTC_FOREVER waits until there is room (an item, for recv) or the
 * channel is closed, XTC_NOWAIT tries once, a positive value bounds the
 * wait.  XTC_OK, XTC_E_TIMEDOUT, XTC_E_CLOSED (recv: closed and
 * drained), XTC_E_AGAIN for XTC_NOWAIT only, XTC_E_RESOURCE (send) as
 * try_send, XTC_E_INVAL for a NULL argument.  Any number of senders
 * and receivers may wait at once.
 *
 * PUBLIC: int    xtc_chan_mpmc_send __P((xtc_chan_mpmc_t *, void *, int64_t));
 * PUBLIC: int    xtc_chan_mpmc_recv __P((xtc_chan_mpmc_t *, int64_t, void **));
 *
 * @context FIBER
 */
XTC_API int    xtc_chan_mpmc_send(xtc_chan_mpmc_t *c, void *msg,
                                  int64_t timeout_ns);
XTC_API int    xtc_chan_mpmc_recv(xtc_chan_mpmc_t *c, int64_t timeout_ns,
                                  void **out);

/* ----- broadcast --------------------------------------------------- */

typedef struct xtc_chan_broadcast      xtc_chan_broadcast_t;
typedef struct xtc_chan_broadcast_recv xtc_chan_broadcast_recv_t;

/*
 * Broadcast channel: every subscribed receiver sees every message
 * (best-effort).  Each receiver carries its own cursor; if a
 * receiver lags more than `capacity` messages it observes a
 * "lagged" indicator and skips ahead to the latest available.  This
 * is Tokio's broadcast semantics.
 *
 * Senders never block; the ring is lossy on slow consumers, by
 * design.  For lossless multi-receiver use mpmc + a per-consumer
 * filter, or supervise the slow consumer.
 *
 * PUBLIC: int  xtc_chan_broadcast_create __P((xtc_res_t *, size_t, xtc_chan_broadcast_t **));
 * PUBLIC: void xtc_chan_broadcast_destroy __P((xtc_chan_broadcast_t *));
 * PUBLIC: int  xtc_chan_broadcast_send __P((xtc_chan_broadcast_t *, void *));
 * PUBLIC: int  xtc_chan_broadcast_subscribe __P((xtc_chan_broadcast_t *, xtc_chan_broadcast_recv_t **));
 * PUBLIC: void xtc_chan_broadcast_unsubscribe __P((xtc_chan_broadcast_recv_t *));
 * PUBLIC: int  xtc_chan_broadcast_recv __P((xtc_chan_broadcast_recv_t *, void **, int *));
 *
 * @context ANY
 */
XTC_API int  xtc_chan_broadcast_create(xtc_res_t *res, size_t capacity,
                                        xtc_chan_broadcast_t **out);
XTC_API void xtc_chan_broadcast_destroy(xtc_chan_broadcast_t *c);
XTC_API int  xtc_chan_broadcast_send(xtc_chan_broadcast_t *c, void *msg);
XTC_API int  xtc_chan_broadcast_subscribe(xtc_chan_broadcast_t *c,
                                           xtc_chan_broadcast_recv_t **out_recv);
XTC_API void xtc_chan_broadcast_unsubscribe(xtc_chan_broadcast_recv_t *r);

/*
 * Receive the next message visible to this subscriber.  On success
 * returns XTC_OK and writes *out plus *lagged (count of skipped
 * messages because we fell behind).  XTC_E_AGAIN if the cursor is
 * caught up; XTC_E_INVAL if r is NULL.
 *
 * @context ANY
 */
XTC_API int  xtc_chan_broadcast_recv(xtc_chan_broadcast_recv_t *r,
                                      void **out, int *lagged);

/*
 * Register this subscriber's waker (2.9): fired by every
 * xtc_chan_broadcast_send, and at once when a message is already there
 * for it.  A subscriber's waker goes with it at
 * xtc_chan_broadcast_unsubscribe.
 *
 * PUBLIC: int  xtc_chan_broadcast_recv_set_waker __P((xtc_chan_broadcast_recv_t *, const xtc_waker_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_chan_broadcast_recv_set_waker(xtc_chan_broadcast_recv_t *r,
                                               const xtc_waker_t *w);

/*
 * Wait for the next message for this subscriber (2.9; see WAITING
 * above).  timeout_ns: XTC_FOREVER waits until a message is sent,
 * XTC_NOWAIT tries once, a positive value bounds the wait.  XTC_OK with
 * *out and *lagged as xtc_chan_broadcast_recv, XTC_E_TIMEDOUT, or
 * XTC_E_AGAIN for XTC_NOWAIT only.  A broadcast channel has no close, so
 * an XTC_FOREVER wait ends only with a send.
 *
 * PUBLIC: int  xtc_chan_broadcast_recv_timeout __P((xtc_chan_broadcast_recv_t *, int64_t, void **, int *));
 *
 * @context FIBER
 */
XTC_API int  xtc_chan_broadcast_recv_timeout(xtc_chan_broadcast_recv_t *r,
                                             int64_t timeout_ns, void **out,
                                             int *lagged);

/* ----- demand (pull-based / GenStage backpressure) ----------------- */

typedef struct xtc_chan_demand xtc_chan_demand_t;

/*
 * Demand-driven channel: the GenStage / reactive-streams backpressure
 * primitive.  A consumer explicitly ASKS for N items with
 * xtc_chan_demand_ask; the producer's xtc_chan_demand_send succeeds
 * only while there is outstanding demand, so a fast producer cannot
 * outrun a slow consumer -- backpressure is expressed as demand, not as
 * a fixed buffer that silently drops or blocks.  Delivered items still
 * buffer (up to `capacity`) so the consumer pulls at its own pace.
 *
 * xtc_chan_demand_send returns XTC_E_AGAIN when demand is exhausted (the
 * producer should stop until the consumer asks again -- register a
 * waker to be told when demand is granted).  The consumer drains with
 * xtc_chan_demand_try_recv, which does NOT itself grant demand; the
 * consumer decides its own high-water policy by calling _ask.
 *
 * PUBLIC: int    xtc_chan_demand_create __P((xtc_res_t *, size_t, xtc_chan_demand_t **));
 * PUBLIC: void   xtc_chan_demand_destroy __P((xtc_chan_demand_t *));
 * PUBLIC: int    xtc_chan_demand_ask __P((xtc_chan_demand_t *, size_t));
 * PUBLIC: int    xtc_chan_demand_send __P((xtc_chan_demand_t *, void *));
 * PUBLIC: int    xtc_chan_demand_try_recv __P((xtc_chan_demand_t *, void **));
 * PUBLIC: size_t xtc_chan_demand_outstanding __P((const xtc_chan_demand_t *));
 * PUBLIC: size_t xtc_chan_demand_len __P((const xtc_chan_demand_t *));
 * PUBLIC: int    xtc_chan_demand_set_producer_waker __P((xtc_chan_demand_t *, const xtc_waker_t *));
 * PUBLIC: int    xtc_chan_demand_set_consumer_waker __P((xtc_chan_demand_t *, const xtc_waker_t *));
 * PUBLIC: int    xtc_chan_demand_shutdown __P((xtc_chan_demand_t *));
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_create(xtc_res_t *res, size_t capacity,
                                      xtc_chan_demand_t **out);
XTC_API void   xtc_chan_demand_destroy(xtc_chan_demand_t *c);

/* Grant `n` units of demand.  Wakes the producer's waker if set.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_ask(xtc_chan_demand_t *c, size_t n);

/* Send an item, consuming one unit of demand.  XTC_E_AGAIN if demand is
 * exhausted or the buffer is full; XTC_E_INVAL if closed.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_send(xtc_chan_demand_t *c, void *msg);

/* Non-blocking receive.  XTC_E_AGAIN if empty.  Does not grant demand.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_try_recv(xtc_chan_demand_t *c, void **out);

/*
 * The parking forms (2.9; see WAITING above).  timeout_ns: XTC_FOREVER
 * waits until the consumer grants demand and there is room (an item,
 * for recv) or the channel is closed, XTC_NOWAIT tries once, a positive
 * value bounds the wait.  XTC_OK, XTC_E_TIMEDOUT, XTC_E_CLOSED (recv:
 * closed and drained), XTC_E_AGAIN for XTC_NOWAIT only, XTC_E_RESOURCE
 * (send) as xtc_chan_demand_send.  Neither grants demand.
 *
 * PUBLIC: int    xtc_chan_demand_send_timeout __P((xtc_chan_demand_t *, void *, int64_t));
 * PUBLIC: int    xtc_chan_demand_recv __P((xtc_chan_demand_t *, int64_t, void **));
 *
 * @context FIBER
 */
XTC_API int    xtc_chan_demand_send_timeout(xtc_chan_demand_t *c, void *msg,
                                            int64_t timeout_ns);
XTC_API int    xtc_chan_demand_recv(xtc_chan_demand_t *c, int64_t timeout_ns,
                                    void **out);

/* Outstanding (un-consumed) demand.
 *
 * @context ANY
 */
XTC_API size_t xtc_chan_demand_outstanding(const xtc_chan_demand_t *c);

/* Buffered items not yet received.
 *
 * @context ANY
 */
XTC_API size_t xtc_chan_demand_len(const xtc_chan_demand_t *c);

/* Producer waker: fired when the consumer grants demand (xtc_chan_demand_ask),
 * when a receive makes room in a full buffer that still has demand, and on
 * xtc_chan_demand_shutdown (2.9: before, only the grant fired it).
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_set_producer_waker(xtc_chan_demand_t *c,
                                                  const xtc_waker_t *w);

/* Consumer waker: fired when the producer sends an item.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_set_consumer_waker(xtc_chan_demand_t *c,
                                                  const xtc_waker_t *w);

/* Close the channel; subsequent sends fail, buffered items still drain.
 *
 * @context ANY
 */
XTC_API int    xtc_chan_demand_shutdown(xtc_chan_demand_t *c);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 *
 * @context ANY
 */
XTC_DEPRECATED("use xtc_chan_mpsc_shutdown")
XTC_API int xtc_chan_mpsc_close(xtc_chan_mpsc_t *c);
XTC_DEPRECATED("use xtc_chan_mpmc_shutdown")
XTC_API int xtc_chan_mpmc_close(xtc_chan_mpmc_t *c);
XTC_DEPRECATED("use xtc_chan_demand_shutdown")
XTC_API int xtc_chan_demand_close(xtc_chan_demand_t *c);

#ifdef __cplusplus
}
#endif

#endif /* XTC_CHAN_H */
