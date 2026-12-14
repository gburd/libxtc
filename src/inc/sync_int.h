/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/sync_int.h
 *	Internal (NOT public): the seam between xtc_notify (src/ptc/sync.c)
 *	and xtc_thrd_wait (src/ptc/thrd_wait.c).  A thread in xtc_thrd_wait
 *	links a waiter on each notify it waits for; a signal no fiber takes
 *	goes to the oldest such waiter, which sync.c unlinks and grants.
 */
#ifndef XTC_SYNC_INT_H
#define XTC_SYNC_INT_H

#include "xtc_sync.h"

#include <pthread.h>
#include <stdint.h>

struct fiber_waiter;

/* The link a notify keeps; first member of thrd_wait.c's waiter record. */
struct __xtc_thrd_waiter {
	struct __xtc_thrd_waiter *next;
};

/*
 * Register w on n, or take a stored signal: 1 when a stored signal was
 * taken (w is not linked), 0 when w was linked.
 */
int  __xtc_notify_thrd_add(xtc_notify_t *n, struct __xtc_thrd_waiter *w);

/* Unlink w from n: 1 when a signal granted w first (sync.c already
 * unlinked it), 0 otherwise. */
int  __xtc_notify_thrd_del(xtc_notify_t *n, struct __xtc_thrd_waiter *w);

/* thrd_wait.c: hand w the signal (called under n's lock). */
void __xtc_thrd_waiter_grant(struct __xtc_thrd_waiter *w);

/*
 * A wait queue for an object that keeps its own lock (the parking
 * xtc_chan calls, src/ptc/chan.c).  The caller tries its operation
 * first; when that would wait, it takes the object's lock and calls
 * __xtc_waitq_wait, which on each pass registers the caller on q, runs
 * `try` under the lock, and parks until a __xtc_waitq_wake on q (made
 * under the same lock) or the timeout.  Registering before the re-check
 * is what makes a change between the caller's first try and the
 * registration safe: try sees it, or its wake reaches the waiter.
 *
 * A fiber parks (the loop runs on); a plain thread blocks on the
 * queue's condvar.  A wake wakes every waiter, which re-runs try: the
 * state behind it (a count, a ring) is not a token to hand to one
 * waiter.  A waiter stays queued until it stops waiting, so a wake
 * reaches a waiter that lost the re-check to a sibling.
 *
 * Returns try's result, or XTC_E_TIMEDOUT once timeout_ns (nonzero:
 * the caller handles XTC_NOWAIT) has passed with try still at
 * XTC_E_AGAIN; negative waits until try stops returning it.  On the
 * simulator's thread off a fiber during a run it returns XTC_E_STATE
 * (nothing could end the wait, as xtc_send_wait refuses there).  Called
 * with the lock held, returns with it RELEASED.  A kill of a waiting proc is delivered once the waiter
 * has unlinked itself and dropped the lock, as in the xtc_sync waits.
 *
 * NB: the queue lives inside the object, so its fini must come after
 * every waiter has returned.
 */
typedef int (*__xtc_waitq_try_fn)(void *arg);

/*
 * A try may also return __XTC_WAITQ_POLL: the condition is not met, and
 * no wake is promised for the change that would meet it (a lock-free
 * producer that reserved a slot before the waiter registered).  The
 * waiter then parks for at most __XTC_WAITQ_POLL_NS and tries again.
 */
#define __XTC_WAITQ_POLL      1
#define __XTC_WAITQ_POLL_NS   (100 * 1000)

struct __xtc_waitq {
	struct fiber_waiter *head;     /* fiber waiters, FIFO */
	struct fiber_waiter *tail;
	pthread_cond_t       cv;       /* thread waiters */
	int                  n_thr;    /* thread waiters, under the lock */
	int                  n_wait;   /* every waiter; atomic, read lock-free */
};

void __xtc_waitq_init(struct __xtc_waitq *q);
void __xtc_waitq_fini(struct __xtc_waitq *q);
int  __xtc_waitq_wait(struct __xtc_waitq *q, pthread_mutex_t *lk,
         int64_t timeout_ns, __xtc_waitq_try_fn try, void *arg);
/* Wake every waiter (under the lock).  The test for an empty queue is
 * inline: a channel's every send and receive makes it. */
void __xtc_waitq_wake_all(struct __xtc_waitq *q);
static inline void
__xtc_waitq_wake(struct __xtc_waitq *q)
{
	if (q->head != NULL || q->n_thr > 0)
		__xtc_waitq_wake_all(q);
}
/* Nonzero while a waiter is registered.  A seq_cst load, so a lock-free
 * caller that fences after its own store reads it Dekker-style. */
int  __xtc_waitq_busy(struct __xtc_waitq *q);

#endif /* XTC_SYNC_INT_H */
