/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/chan.c
 *	The L3 channel implementations: oneshot, mpsc bounded, watch.
 *	All bounded with explicit caps; all charged through xtc_res so
 *	clients cannot exhaust the host.
 */

#include "xtc_int.h"
#include "xtc_sim.h"       /* XTC_SIM_BUGGIFY: DST pessimal-path injection */
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_chan.h"
#include "xtc_dst_inject.h" /* DST bug-injection harness (no-op in prod) */
#include "xtc_async.h"      /* xtc_yield */
#include "sync_int.h"       /* __xtc_waitq: the parking calls */

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/*
 * The parking calls (2.9) share one shape.  The caller's own try runs
 * first, lock-free or under the channel's lock as the try_ call does;
 * only when it would wait does the call take the channel's lock and
 * hand a re-try to __xtc_waitq_wait, which registers the caller, runs
 * the re-try under the lock, and parks until a wake on the same queue.
 * Every change a waiter waits for wakes its queue under that lock.
 *
 * Buggify: under DST, occasionally yield between the caller's own try
 * and the lock.  That is a legal preemption point (no lock held, the
 * caller has registered nothing), and it is where a change made by
 * another fiber is visible only to the re-try, so a waiter that skipped
 * the re-check (planted bug 260) parks past it.
 */
static void
chan_park_window(void)
{
	if (XTC_SIM_BUGGIFY("chan.park.window") && xtc_sim_fault(500))
		xtc_yield();
}

/* The parking calls' outcomes: a closed channel is XTC_E_CLOSED (rule
 * E3), where the try_ calls keep the XTC_E_INVAL they shipped with. */
static int
chan_closed_rc(int rc)
{
	return rc == XTC_E_INVAL ? XTC_E_CLOSED : rc;
}

/* ===== oneshot ===================================================== */

struct xtc_chan_oneshot {
	xtc_res_t *res;
	int state; /* 0 empty, 3 being written, 1 written */
	void *value;
	xtc_waker_t  waker;
	int has_waker;
	pthread_mutex_t     lock;    /* orders a parked receiver's wake */
	struct __xtc_waitq  rq;      /* xtc_chan_oneshot_recv waiters */
};

int
xtc_chan_oneshot_create(xtc_res_t *res, xtc_chan_oneshot_t **out)
{
	xtc_chan_oneshot_t *c;
	int rc;
	if (out == NULL) return XTC_E_INVAL;
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	c->res = res;
	xtc_atomic_store_i32(&c->state, 0, xtc_mo_relaxed);
	xtc_atomic_store_ptr(&c->value, NULL, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->has_waker, 0, xtc_mo_relaxed);
	(void)pthread_mutex_init(&c->lock, NULL);
	__xtc_waitq_init(&c->rq);
	*out = c;
	return XTC_OK;
}

void
xtc_chan_oneshot_destroy(xtc_chan_oneshot_t *c)
{
	if (c == NULL) return;
	if (c->res != NULL) xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	__xtc_waitq_fini(&c->rq);
	(void)pthread_mutex_destroy(&c->lock);
	__os_free(c);
}

int
xtc_chan_oneshot_send(xtc_chan_oneshot_t *c, void *msg)
{
	int expected = 0;
	if (c == NULL) return XTC_E_INVAL;
	/* Claim the slot, write the value, then publish it: a receiver that
	 * sees state 1 reads the value written (before 2.9 the state was
	 * published first and a racing try_recv could read NULL). */
	if (!xtc_atomic_cas_i32(&c->state, &expected, 3, xtc_mo_acquire,
	        xtc_mo_relaxed))
		return XTC_E_INVAL;       /* already sent */
	xtc_atomic_store_ptr(&c->value, msg, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->state, 1, xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&c->has_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->waker);
	/* The seq_cst store above and the waiter count's seq_cst RMW: a
	 * receiver registering now re-checks and sees the value. */
	if (__xtc_waitq_busy(&c->rq)) {
		(void)__xtc_mtx_lock(&c->lock);
		__xtc_waitq_wake(&c->rq);
		(void)__xtc_mtx_unlock(&c->lock);
	}
	return XTC_OK;
}

int
xtc_chan_oneshot_try_recv(xtc_chan_oneshot_t *c, void **out)
{
	if (c == NULL || out == NULL) return XTC_E_INVAL;
	if (xtc_atomic_load_i32(&c->state, xtc_mo_acquire) != 1)
		return XTC_E_AGAIN;
	*out = xtc_atomic_load_ptr(&c->value, xtc_mo_acquire);
	return XTC_OK;
}

static int
oneshot_try(void *arg)
{
	xtc_chan_oneshot_t *c = arg;
	if (xtc_atomic_load_i32(&c->state, xtc_mo_seq_cst) != 1)
		return XTC_E_AGAIN;
	return XTC_OK;
}

int
xtc_chan_oneshot_recv(xtc_chan_oneshot_t *c, int64_t timeout_ns, void **out)
{
	int rc;

	if (c == NULL || out == NULL) return XTC_E_INVAL;
	rc = xtc_chan_oneshot_try_recv(c, out);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return rc;
	chan_park_window();
	(void)__xtc_mtx_lock(&c->lock);
	rc = __xtc_waitq_wait(&c->rq, &c->lock, timeout_ns, oneshot_try, c);
	if (rc == XTC_OK)
		*out = xtc_atomic_load_ptr(&c->value, xtc_mo_acquire);
	return rc;
}

int
xtc_chan_oneshot_set_waker(xtc_chan_oneshot_t *c, const xtc_waker_t *w)
{
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	c->waker = *w;
	xtc_atomic_store_i32(&c->has_waker, 1, xtc_mo_release);
	/* If a value is already there, fire immediately (one-shot). */
	if (xtc_atomic_load_i32(&c->state, xtc_mo_acquire) == 1)
		(void)xtc_waker_wake(&c->waker);
	return XTC_OK;
}

/* ===== mpsc bounded ===============================================
 *
 * False-sharing fix: head (producers CAS) and tail (consumer writes)
 * are on separate cache lines to avoid contention under load.
 */

struct xtc_chan_mpsc {
	xtc_res_t *res;
	size_t       cap;
	void **slots;

	/* Producer-side: multiple senders CAS head. */
	_Alignas(XTC_CACHE_LINE) uint64_t head;

	/* Consumer-side: single consumer advances tail. */
	_Alignas(XTC_CACHE_LINE) uint64_t tail;

	int closed;
	xtc_waker_t       waker;
	int has_waker;

	/* Room for a sender: the send waker, fired by every receive and by
	 * shutdown.  sw is the handshake that keeps the receive fence-free
	 * until a sender first waits (see mpsc_room). */
	xtc_waker_t       swaker;
	int has_swaker;
	int sw;          /* 0 no sender waits, 1 asked, 2 seen by the consumer */

	/* The parking calls: one lock for both queues, so a sender that
	 * wakes the parked consumer and a consumer that wakes parked
	 * senders never take two locks. */
	pthread_mutex_t     wlock;
	struct __xtc_waitq  rq;      /* xtc_chan_mpsc_recv: the consumer */
	struct __xtc_waitq  sq;      /* xtc_chan_mpsc_send: senders */
};

/*
 * MPSC_RWAIT, the top bit of head: the consumer is about to park in
 * xtc_chan_mpsc_recv.  It sets the bit with a fetch_or before its
 * re-check, so a producer's head CAS (which keeps the bit) sees it and
 * wakes the consumer after its slot store, and the receive itself needs
 * no fence.  Every read of head as a count masks it off.  Note that a
 * consumer killed while parked leaves the bit set; until its next
 * parking receive clears it, every send takes wlock once to wake nobody.
 */
#define MPSC_RWAIT   ((uint64_t)1 << 63)
#define MPSC_HEAD(h) ((h) & ~MPSC_RWAIT)

/* Verify head/tail are cache-line separated. */
_Static_assert(
    offsetof(struct xtc_chan_mpsc, tail) - offsetof(struct xtc_chan_mpsc, head)
        >= XTC_CACHE_LINE,
    "mpsc head/tail must be cache-line separated");

int
xtc_chan_mpsc_create(xtc_res_t *res, size_t capacity, xtc_chan_mpsc_t **out)
{
	xtc_chan_mpsc_t *c;
	int rc;
	size_t i;

	if (out == NULL || capacity == 0) return XTC_E_INVAL;
	/* Round up to power of two for cheap masking, guarding the shift
	 * against wrap: a capacity above the top power-of-two representable
	 * in size_t would loop p to 0 and then calloc a zero/garbage size.
	 * Reject it (the allocation could never succeed anyway). */
	if (capacity > (SIZE_MAX / 2) + 1) return XTC_E_RANGE;
	{
		size_t p = 1;
		while (p < capacity) p <<= 1;
		capacity = p;
	}
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_aligned_alloc(XTC_CACHE_LINE, sizeof *c,
	    (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	/* The struct has _Alignas(XTC_CACHE_LINE) members (head/tail on
	 * separate cache lines), so it must be at least cache-line
	 * aligned -- plain calloc only guarantees max_align_t.  Aligned
	 * memory must be released with __os_aligned_free, not __os_free. */
	memset(c, 0, sizeof *c);
	if ((rc = __os_calloc(capacity, sizeof *c->slots,
	    (void **)&c->slots)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		__os_aligned_free(c);
		return rc;
	}
	for (i = 0; i < capacity; i++)
		xtc_atomic_store_ptr(&c->slots[i], NULL, xtc_mo_relaxed);
	c->res = res;
	c->cap = capacity;
	xtc_atomic_store_u64(&c->head, 0, xtc_mo_relaxed);
	xtc_atomic_store_u64(&c->tail, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->closed, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->has_waker, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->has_swaker, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->sw, 0, xtc_mo_relaxed);
	(void)pthread_mutex_init(&c->wlock, NULL);
	__xtc_waitq_init(&c->rq);
	__xtc_waitq_init(&c->sq);
	*out = c;
	return XTC_OK;
}

/*
 * A receive made room: tell a waiting sender.  Called by the consumer
 * after its tail store once it has seen sw nonzero, so a channel no
 * sender ever waited on pays one relaxed load per receive and no fence.
 * The fence orders the tail store before the reads of the waiter state,
 * against the sender's registration (an RMW of sw, then a read of tail):
 * one of the two sees the other.  A receive that read sw as 0 just
 * before a sender asked can still miss it; the sender covers that one
 * receive itself (xtc_chan_mpsc_set_send_waker fires at once until the
 * consumer has answered with sw == 2).
 */
static void
mpsc_room(xtc_chan_mpsc_t *c, int locked)
{
	int asked = 1;

	(void)xtc_atomic_cas_i32(&c->sw, &asked, 2, xtc_mo_relaxed,
	    xtc_mo_relaxed);
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&c->has_swaker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->swaker);
	if (!__xtc_waitq_busy(&c->sq))
		return;
	if (!locked)
		(void)__xtc_mtx_lock(&c->wlock);
	__xtc_waitq_wake(&c->sq);
	if (!locked)
		(void)__xtc_mtx_unlock(&c->wlock);
}

/* Wake the consumer parked in xtc_chan_mpsc_recv: a producer saw
 * MPSC_RWAIT.  `locked`: the caller is a parked sender's re-try, which
 * holds wlock. */
static void
mpsc_wake_consumer(xtc_chan_mpsc_t *c, int locked)
{
	if (!locked)
		(void)__xtc_mtx_lock(&c->wlock);
	__xtc_waitq_wake(&c->rq);
	if (!locked)
		(void)__xtc_mtx_unlock(&c->wlock);
}

void
xtc_chan_mpsc_destroy(xtc_chan_mpsc_t *c)
{
	if (c == NULL) return;
	if (c->res != NULL) {
		size_t inflight = xtc_chan_mpsc_len(c);
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, (int64_t)inflight);
		xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	}
	__xtc_waitq_fini(&c->rq);
	__xtc_waitq_fini(&c->sq);
	(void)pthread_mutex_destroy(&c->wlock);
	__os_free((void *)c->slots);
	__os_aligned_free(c);
}

/*
 * The send, shared by xtc_chan_mpsc_try_send and a parked sender's
 * re-try (`locked`: the re-try holds wlock, and is not offered the
 * spurious-full buggify, which would only make it poll).
 */
static int
mpsc_send_one(xtc_chan_mpsc_t *c, void *msg, int locked)
{
	uint64_t head, tail;
	if (XTC_UNLIKELY(c == NULL)) return XTC_E_INVAL;
	if (XTC_UNLIKELY(xtc_atomic_load_i32(&c->closed, xtc_mo_acquire)))
		return XTC_E_INVAL;
	if (XTC_UNLIKELY(msg == NULL)) return XTC_E_INVAL;     /* NULL is the empty sentinel */

	/* Charge a global slot first; release if we fail to enqueue. */
	if (c->res != NULL) {
		int rc = xtc_res_acquire(c->res, XTC_RES_CHAN_SLOTS, 1);
		if (XTC_UNLIKELY(rc != XTC_OK)) return rc;
	}

	/* The reserve (head CAS) .. publish (slot store) window must not be
	 * involuntarily preempted: the consumer cannot take a reserved slot
	 * until it is written, so a producer preempted there stalls every
	 * later message (and, before try_recv stopped spinning, hung a
	 * consumer on the producer's own loop forever).  The unsafe bracket
	 * makes the preemption timer defer; it is a TLS increment. */
	__xtc_unsafe_enter();
	for (;;) {
		head = xtc_atomic_load_u64(&c->head, xtc_mo_relaxed);
		tail = xtc_atomic_load_u64(&c->tail, xtc_mo_acquire);
		if (XTC_UNLIKELY(MPSC_HEAD(head) - tail >= c->cap) ||
		    /* Buggify: under DST, occasionally report a not-yet-full
		     * channel as full.  A legal pessimal choice -- try_send is
		     * documented to return XTC_E_AGAIN and callers must retry --
		     * that stresses the backpressure/retry path deterministically
		     * (a fresh per-call fault draw so senders retry rather than
		     * permanently fail; the site coin gates whether it is live). */
		    (!locked && XTC_SIM_BUGGIFY("chan.mpsc.spurious_full") &&
		     xtc_sim_fault(250))) {
			__xtc_unsafe_leave();
			if (c->res != NULL)
				xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
			return XTC_E_AGAIN;
		}
		if (XTC_LIKELY(xtc_atomic_cas_weak_u64(&c->head, &head,
		        head + 1, xtc_mo_acq_rel, xtc_mo_relaxed)))
			break;
	}
	xtc_atomic_store_ptr(&c->slots[MPSC_HEAD(head) & (c->cap - 1)], msg,
	    xtc_mo_release);
	__xtc_unsafe_leave();
	if (xtc_atomic_load_i32(&c->has_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->waker);
	if (XTC_UNLIKELY(head & MPSC_RWAIT))
		mpsc_wake_consumer(c, locked);
	return XTC_OK;
}

int
xtc_chan_mpsc_try_send(xtc_chan_mpsc_t *c, void *msg)
{
	return mpsc_send_one(c, msg, 0);
}

/* The receive, shared by xtc_chan_mpsc_try_recv and the parked
 * consumer's re-try (`locked`: it holds wlock). */
static int
mpsc_recv_one(xtc_chan_mpsc_t *c, void **out, int locked)
{
	uint64_t tail, head;
	void *v;
	if (XTC_UNLIKELY(c == NULL || out == NULL)) return XTC_E_INVAL;
	tail = xtc_atomic_load_u64(&c->tail, xtc_mo_relaxed);
	head = MPSC_HEAD(xtc_atomic_load_u64(&c->head, xtc_mo_acquire));
	if (XTC_UNLIKELY(tail >= head)) {
		if (xtc_atomic_load_i32(&c->closed, xtc_mo_acquire))
			return XTC_E_INVAL;
		return XTC_E_AGAIN;
	}
	/* The producer may have reserved this slot but not yet stored it.
	 * Never spin for it: the producer can be a preempted or descheduled
	 * fiber on this very thread.  Report AGAIN without consuming; the
	 * store fires the waker, and the next try_recv takes this slot (FIFO
	 * order is kept: a later slot is never taken first). */
	v = xtc_atomic_load_ptr(&c->slots[tail & (c->cap - 1)], xtc_mo_acquire);
	if (XTC_UNLIKELY(v == NULL))
		return XTC_E_AGAIN;
	xtc_atomic_store_ptr(&c->slots[tail & (c->cap - 1)], NULL,
	    xtc_mo_relaxed);
	xtc_atomic_store_u64(&c->tail, tail + 1, xtc_mo_release);
	if (c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
	*out = v;
	if (XTC_UNLIKELY(xtc_atomic_load_i32(&c->sw, xtc_mo_relaxed) != 0))
		mpsc_room(c, locked);
	return XTC_OK;
}

int
xtc_chan_mpsc_try_recv(xtc_chan_mpsc_t *c, void **out)
{
	return mpsc_recv_one(c, out, 0);
}

int
xtc_chan_mpsc_set_waker(xtc_chan_mpsc_t *c, const xtc_waker_t *w)
{
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	c->waker = *w;
	xtc_atomic_store_i32(&c->has_waker, 1, xtc_mo_release);
	if (MPSC_HEAD(xtc_atomic_load_u64(&c->head, xtc_mo_acquire)) >
	    xtc_atomic_load_u64(&c->tail, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->waker);
	return XTC_OK;
}

int
xtc_chan_mpsc_set_send_waker(xtc_chan_mpsc_t *c, const xtc_waker_t *w)
{
	int none = 0;

	if (c == NULL || w == NULL) return XTC_E_INVAL;
	c->swaker = *w;
	xtc_atomic_store_i32(&c->has_swaker, 1, xtc_mo_release);
	(void)xtc_atomic_cas_i32(&c->sw, &none, 1, xtc_mo_seq_cst,
	    xtc_mo_seq_cst);
	/* Pairs with mpsc_room's fence: the waker is visible to a receive
	 * that read sw as 2, or this caller sees that receive's tail. */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	/* Fire now if there is room or the channel is closed, and also while
	 * the consumer has not yet answered the handshake: its receive in
	 * flight may have read sw as 0 (mpsc_room), and the extra wake only
	 * makes the sender try once more. */
	if (xtc_atomic_load_i32(&c->sw, xtc_mo_seq_cst) != 2 ||
	    xtc_atomic_load_i32(&c->closed, xtc_mo_seq_cst) ||
	    xtc_chan_mpsc_len(c) < c->cap)
		(void)xtc_waker_wake(&c->swaker);
	return XTC_OK;
}

int
xtc_chan_mpsc_shutdown(xtc_chan_mpsc_t *c)
{
	if (c == NULL) return XTC_E_INVAL;
	xtc_atomic_store_i32(&c->closed, 1, xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&c->has_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->waker);
	if (xtc_atomic_load_i32(&c->has_swaker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->swaker);
	(void)__xtc_mtx_lock(&c->wlock);
	__xtc_waitq_wake(&c->rq);
	__xtc_waitq_wake(&c->sq);
	(void)__xtc_mtx_unlock(&c->wlock);
	return XTC_OK;
}

/*
 * The consumer's re-try, under wlock.  xtc_chan_mpsc_recv has set
 * MPSC_RWAIT, the registration a producer sees: a send whose head CAS
 * comes after it wakes rq (and takes wlock to do it, so the wake waits
 * for this waiter to park).  A slot reserved before the bit may be
 * written without a wake, so that one is polled.
 */
static int
mpsc_recv_try(void *arg)
{
	void **a = arg;
	xtc_chan_mpsc_t *c = a[0];
	uint64_t head, tail;
	int rc;

	rc = mpsc_recv_one(c, (void **)a[1], 1);
	if (rc != XTC_E_AGAIN)
		return rc;
	head = MPSC_HEAD(xtc_atomic_load_u64(&c->head, xtc_mo_acquire));
	tail = xtc_atomic_load_u64(&c->tail, xtc_mo_relaxed);
	return head > tail ? __XTC_WAITQ_POLL : XTC_E_AGAIN;
}

int
xtc_chan_mpsc_recv(xtc_chan_mpsc_t *c, int64_t timeout_ns, void **out)
{
	void *a[2];
	int rc;

	if (c == NULL || out == NULL) return XTC_E_INVAL;
	rc = xtc_chan_mpsc_try_recv(c, out);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a[0] = c;
	a[1] = out;
	(void)__xtc_mtx_lock(&c->wlock);
	(void)xtc_atomic_fetch_or_u64(&c->head, MPSC_RWAIT, xtc_mo_seq_cst);
	rc = __xtc_waitq_wait(&c->rq, &c->wlock, timeout_ns, mpsc_recv_try, a);
	(void)xtc_atomic_fetch_and_u64(&c->head, ~MPSC_RWAIT, xtc_mo_relaxed);
	return chan_closed_rc(rc);
}

/*
 * A sender's re-try, under wlock.  xtc_chan_mpsc_send has asked for the
 * handshake; until the consumer has answered it (sw == 2) a receive may
 * make room without a wake, so the wait polls; from then on every
 * receive wakes sq.
 */
static int
mpsc_send_try(void *arg)
{
	void **a = arg;
	xtc_chan_mpsc_t *c = a[0];
	int rc;

	rc = mpsc_send_one(c, a[1], 1);
	if (rc == XTC_E_AGAIN &&
	    xtc_atomic_load_i32(&c->sw, xtc_mo_seq_cst) != 2)
		return __XTC_WAITQ_POLL;
	return rc;
}

int
xtc_chan_mpsc_send(xtc_chan_mpsc_t *c, void *msg, int64_t timeout_ns)
{
	void *a[2];
	int none = 0, rc;

	if (c == NULL || msg == NULL) return XTC_E_INVAL;
	if (xtc_atomic_load_i32(&c->closed, xtc_mo_acquire))
		return XTC_E_CLOSED;
	rc = xtc_chan_mpsc_try_send(c, msg);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a[0] = c;
	a[1] = msg;
	(void)__xtc_mtx_lock(&c->wlock);
	(void)xtc_atomic_cas_i32(&c->sw, &none, 1, xtc_mo_seq_cst,
	    xtc_mo_seq_cst);
	rc = __xtc_waitq_wait(&c->sq, &c->wlock, timeout_ns, mpsc_send_try, a);
	return chan_closed_rc(rc);
}

size_t
xtc_chan_mpsc_len(const xtc_chan_mpsc_t *c)
{
	uint64_t head, tail;
	if (c == NULL) return 0;
	head = MPSC_HEAD(xtc_atomic_load_u64(&c->head, xtc_mo_acquire));
	tail = xtc_atomic_load_u64(&c->tail, xtc_mo_acquire);
	return (size_t)(head - tail);
}

/* ===== watch ====================================================== */

struct xtc_chan_watch {
	xtc_res_t *res;
	void *value;
	int has_value;
};

int
xtc_chan_watch_create(xtc_res_t *res, xtc_chan_watch_t **out)
{
	xtc_chan_watch_t *c;
	int rc;
	if (out == NULL) return XTC_E_INVAL;
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	c->res = res;
	xtc_atomic_store_ptr(&c->value, NULL, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->has_value, 0, xtc_mo_relaxed);
	*out = c;
	return XTC_OK;
}

void
xtc_chan_watch_destroy(xtc_chan_watch_t *c)
{
	if (c == NULL) return;
	if (c->res != NULL) xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	__os_free(c);
}

int
xtc_chan_watch_send(xtc_chan_watch_t *c, void *value)
{
	if (c == NULL) return XTC_E_INVAL;
	xtc_atomic_store_ptr(&c->value, value, xtc_mo_release);
	xtc_atomic_store_i32(&c->has_value, 1, xtc_mo_release);
	return XTC_OK;
}

int
xtc_chan_watch_recv(xtc_chan_watch_t *c, void **out)
{
	if (c == NULL || out == NULL) return XTC_E_INVAL;
	if (!xtc_atomic_load_i32(&c->has_value, xtc_mo_acquire))
		return XTC_E_AGAIN;
	*out = xtc_atomic_load_ptr(&c->value, xtc_mo_acquire);
	return XTC_OK;
}

/* ===== mpmc bounded =============================================== */

struct xtc_chan_mpmc {
	xtc_res_t       *res;
	size_t           cap;
	void           **slots;
	size_t           head;       /* next write */
	size_t           tail;       /* next read */
	size_t           n;
	int              closed;
	pthread_mutex_t  lock;
	xtc_waker_t      rwaker;     /* an item or close, for a receiver */
	xtc_waker_t      swaker;     /* room or close, for a sender */
	int              has_rwaker;
	int              has_swaker;
	struct __xtc_waitq rq;       /* xtc_chan_mpmc_recv waiters */
	struct __xtc_waitq sq;       /* xtc_chan_mpmc_send waiters */
};

/* Queue msg (under the lock; room checked, its slot charged), and tell
 * the receive side. */
static void
mpmc_put_l(xtc_chan_mpmc_t *c, void *msg)
{
	c->slots[c->head] = msg;
	c->head = (c->head + 1) % c->cap;
	c->n++;
	if (c->has_rwaker)
		(void)xtc_waker_wake(&c->rwaker);
	__xtc_waitq_wake(&c->rq);
}

/* Take the oldest item (under the lock; n > 0), and tell the send side.
 * The caller releases its slot charge. */
static void *
mpmc_take_l(xtc_chan_mpmc_t *c)
{
	void *v = c->slots[c->tail];

	c->tail = (c->tail + 1) % c->cap;
	c->n--;
	if (c->has_swaker)
		(void)xtc_waker_wake(&c->swaker);
	__xtc_waitq_wake(&c->sq);
	return v;
}

int
xtc_chan_mpmc_create(xtc_res_t *res, size_t capacity, xtc_chan_mpmc_t **out)
{
	xtc_chan_mpmc_t *c;
	int rc;
	if (out == NULL || capacity == 0) return XTC_E_INVAL;
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	if ((rc = __os_calloc(capacity, sizeof *c->slots,
	    (void **)&c->slots)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		__os_free(c);
		return rc;
	}
	c->res = res;
	c->cap = capacity;
	(void)pthread_mutex_init(&c->lock, NULL);
	__xtc_waitq_init(&c->rq);
	__xtc_waitq_init(&c->sq);
	*out = c;
	return XTC_OK;
}

void
xtc_chan_mpmc_destroy(xtc_chan_mpmc_t *c)
{
	if (c == NULL) return;
	if (c->res != NULL) {
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, (int64_t)c->n);
		xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	}
	__xtc_waitq_fini(&c->rq);
	__xtc_waitq_fini(&c->sq);
	(void)pthread_mutex_destroy(&c->lock);
	__os_free(c->slots);
	__os_free(c);
}

int
xtc_chan_mpmc_try_send(xtc_chan_mpmc_t *c, void *msg)
{
	int rc = XTC_OK;
	if (c == NULL || msg == NULL) return XTC_E_INVAL;
	if (c->res != NULL) {
		if ((rc = xtc_res_acquire(c->res, XTC_RES_CHAN_SLOTS, 1)) != XTC_OK)
			return rc;
	}
	(void)__xtc_mtx_lock(&c->lock);
	if (c->closed) {
		rc = XTC_E_INVAL;
	} else if (c->n >= c->cap ||
	    /* Buggify: under DST, occasionally report a not-yet-full mpmc
	     * channel as full.  A legal pessimal choice -- try_send is
	     * documented to return XTC_E_AGAIN and callers must retry --
	     * stressing the backpressure/retry path deterministically (a
	     * fresh per-call fault draw so senders retry rather than fail;
	     * the site coin gates whether it is live).  Mirrors the mpsc
	     * chan.mpsc.spurious_full site. */
	    (XTC_SIM_BUGGIFY("chan.mpmc.spurious_full") && xtc_sim_fault(250))) {
		rc = XTC_E_AGAIN;
	} else {
		mpmc_put_l(c, msg);
	}
	(void)__xtc_mtx_unlock(&c->lock);
	if (rc != XTC_OK && c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
	return rc;
}

int
xtc_chan_mpmc_try_recv(xtc_chan_mpmc_t *c, void **out)
{
	int rc = XTC_E_AGAIN;
	if (c == NULL || out == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	if (c->n > 0) {
		*out = mpmc_take_l(c);
		rc = XTC_OK;
#if XTC_DST_BUG(XTC_DST_BUG_CHANDROP)
		/* planted bug (CHANDROP): on the Nth successful recv, consume
		 * the slot (tail already advanced) but report EMPTY -- the
		 * message is silently DROPPED.  The single-threaded sim makes
		 * this counter deterministic, so exactly one item is lost per
		 * run and test_sim_chan's exactly-once mpmc invariant fires. */
		{
			static int drop_ctr;
			if (++drop_ctr == 3) {
				*out = NULL;
				rc = XTC_E_AGAIN;
			}
		}
#endif
	} else if (c->closed) {
		rc = XTC_E_INVAL;
	}
	(void)__xtc_mtx_unlock(&c->lock);
	if (rc == XTC_OK && c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
	return rc;
}

int
xtc_chan_mpmc_shutdown(xtc_chan_mpmc_t *c)
{
	if (c == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->closed = 1;
	if (c->has_rwaker)
		(void)xtc_waker_wake(&c->rwaker);
	if (c->has_swaker)
		(void)xtc_waker_wake(&c->swaker);
	__xtc_waitq_wake(&c->rq);
	__xtc_waitq_wake(&c->sq);
	(void)__xtc_mtx_unlock(&c->lock);
	return XTC_OK;
}

/* A parked sender's re-try (under the lock). */
static int
mpmc_send_try(void *arg)
{
	void **a = arg;
	xtc_chan_mpmc_t *c = a[0];
	int rc;

	if (c->closed)
		return XTC_E_CLOSED;
	if (c->n >= c->cap)
		return XTC_E_AGAIN;
	if (c->res != NULL &&
	    (rc = xtc_res_acquire(c->res, XTC_RES_CHAN_SLOTS, 1)) != XTC_OK)
		return rc;
	mpmc_put_l(c, a[1]);
	return XTC_OK;
}

int
xtc_chan_mpmc_send(xtc_chan_mpmc_t *c, void *msg, int64_t timeout_ns)
{
	void *a[2];
	int rc;

	if (c == NULL || msg == NULL) return XTC_E_INVAL;
	rc = xtc_chan_mpmc_try_send(c, msg);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a[0] = c;
	a[1] = msg;
	(void)__xtc_mtx_lock(&c->lock);
	return __xtc_waitq_wait(&c->sq, &c->lock, timeout_ns, mpmc_send_try,
	    a);
}

/* A parked receiver's re-try (under the lock). */
static int
mpmc_recv_try(void *arg)
{
	void **a = arg;
	xtc_chan_mpmc_t *c = a[0];

	if (c->n == 0)
		return c->closed ? XTC_E_CLOSED : XTC_E_AGAIN;
	*(void **)a[1] = mpmc_take_l(c);
	if (c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
	return XTC_OK;
}

int
xtc_chan_mpmc_recv(xtc_chan_mpmc_t *c, int64_t timeout_ns, void **out)
{
	void *a[2];
	int rc;

	if (c == NULL || out == NULL) return XTC_E_INVAL;
	rc = xtc_chan_mpmc_try_recv(c, out);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a[0] = c;
	a[1] = out;
	(void)__xtc_mtx_lock(&c->lock);
	return __xtc_waitq_wait(&c->rq, &c->lock, timeout_ns, mpmc_recv_try,
	    a);
}

/*
 * The mpmc wakers.  Each is one slot, kept until replaced, fired under
 * the lock on every change its holder could wait for, and at once when
 * that already holds.  The wake only posts to the waker's loop, so it
 * takes no other lock.
 */
int
xtc_chan_mpmc_set_recv_waker(xtc_chan_mpmc_t *c, const xtc_waker_t *w)
{
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->rwaker = *w;
	c->has_rwaker = 1;
	if (c->n > 0 || c->closed)
		(void)xtc_waker_wake(&c->rwaker);
	(void)__xtc_mtx_unlock(&c->lock);
	return XTC_OK;
}

int
xtc_chan_mpmc_set_send_waker(xtc_chan_mpmc_t *c, const xtc_waker_t *w)
{
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->swaker = *w;
	c->has_swaker = 1;
	if (c->n < c->cap || c->closed)
		(void)xtc_waker_wake(&c->swaker);
	(void)__xtc_mtx_unlock(&c->lock);
	return XTC_OK;
}

size_t
xtc_chan_mpmc_len(const xtc_chan_mpmc_t *c)
{
	size_t n;
	if (c == NULL) return 0;
	(void)__xtc_mtx_lock((pthread_mutex_t *)&c->lock);
	n = c->n;
	(void)__xtc_mtx_unlock((pthread_mutex_t *)&c->lock);
	return n;
}

/* ===== broadcast (lossy multi-receiver ring) ===================== */

struct xtc_chan_broadcast_recv {
	struct xtc_chan_broadcast *chan;
	uint64_t                   cursor;     /* next sequence to read */
	struct xtc_chan_broadcast_recv *next;   /* in chan->recvs */
	xtc_waker_t                waker;      /* fired by every send */
	int                        has_waker;
};

struct xtc_chan_broadcast {
	xtc_res_t   *res;
	size_t       cap;
	void       **slots;
	uint64_t    *seqs;          /* per-slot sequence number */
	uint64_t pos;               /* monotonic publish counter */
	pthread_mutex_t   lock;
	struct xtc_chan_broadcast_recv *recvs;
	int               n_wakers;   /* subscribers with a waker */
	struct __xtc_waitq q;         /* xtc_chan_broadcast_recv_timeout */
};

int
xtc_chan_broadcast_create(xtc_res_t *res, size_t capacity,
                          xtc_chan_broadcast_t **out)
{
	xtc_chan_broadcast_t *c;
	int rc;
	if (out == NULL || capacity == 0) return XTC_E_INVAL;
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	if ((rc = __os_calloc(capacity, sizeof *c->slots,
	    (void **)&c->slots)) != XTC_OK) goto fail0;
	if ((rc = __os_calloc(capacity, sizeof *c->seqs,
	    (void **)&c->seqs)) != XTC_OK) goto fail1;
	c->res = res;
	c->cap = capacity;
	xtc_atomic_store_u64(&c->pos, 0, xtc_mo_relaxed);
	(void)pthread_mutex_init(&c->lock, NULL);
	__xtc_waitq_init(&c->q);
	*out = c;
	return XTC_OK;
fail1:	__os_free(c->slots);
fail0:	if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
	__os_free(c);
	return rc;
}

void
xtc_chan_broadcast_destroy(xtc_chan_broadcast_t *c)
{
	struct xtc_chan_broadcast_recv *r, *n;
	if (c == NULL) return;
	for (r = c->recvs; r != NULL; r = n) { n = r->next; __os_free(r); }
	if (c->res != NULL) xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	__xtc_waitq_fini(&c->q);
	(void)pthread_mutex_destroy(&c->lock);
	__os_free(c->seqs);
	__os_free(c->slots);
	__os_free(c);
}

int
xtc_chan_broadcast_send(xtc_chan_broadcast_t *c, void *msg)
{
	uint64_t seq;
	if (c == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	seq = xtc_atomic_load_u64(&c->pos, xtc_mo_relaxed);
	c->slots[seq % c->cap] = msg;
	c->seqs[seq % c->cap]  = seq + 1;     /* +1 so 0 = unset */
	xtc_atomic_store_u64(&c->pos, seq + 1, xtc_mo_release);
	if (c->n_wakers > 0) {
		struct xtc_chan_broadcast_recv *r;
		for (r = c->recvs; r != NULL; r = r->next)
			if (r->has_waker)
				(void)xtc_waker_wake(&r->waker);
	}
	__xtc_waitq_wake(&c->q);
	(void)__xtc_mtx_unlock(&c->lock);
	return XTC_OK;
}

int
xtc_chan_broadcast_subscribe(xtc_chan_broadcast_t *c,
                             xtc_chan_broadcast_recv_t **out_recv)
{
	xtc_chan_broadcast_recv_t *r;
	int rc;
	if (c == NULL || out_recv == NULL) return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *r, (void **)&r)) != XTC_OK)
		return rc;
	r->chan = c;
	(void)__xtc_mtx_lock(&c->lock);
	r->cursor = xtc_atomic_load_u64(&c->pos, xtc_mo_acquire);
	r->next = c->recvs;
	c->recvs = r;
	(void)__xtc_mtx_unlock(&c->lock);
	*out_recv = r;
	return XTC_OK;
}

void
xtc_chan_broadcast_unsubscribe(xtc_chan_broadcast_recv_t *r)
{
	xtc_chan_broadcast_t *c;
	xtc_chan_broadcast_recv_t **pp;
	if (r == NULL) return;
	c = r->chan;
	(void)__xtc_mtx_lock(&c->lock);
	for (pp = &c->recvs; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == r) { *pp = r->next; break; }
	}
	if (r->has_waker)
		c->n_wakers--;
	(void)__xtc_mtx_unlock(&c->lock);
	__os_free(r);
}

int
xtc_chan_broadcast_recv_set_waker(xtc_chan_broadcast_recv_t *r,
    const xtc_waker_t *w)
{
	xtc_chan_broadcast_t *c;

	if (r == NULL || w == NULL) return XTC_E_INVAL;
	c = r->chan;
	(void)__xtc_mtx_lock(&c->lock);
	r->waker = *w;
	if (!r->has_waker)
		c->n_wakers++;
	r->has_waker = 1;
	if (r->cursor < xtc_atomic_load_u64(&c->pos, xtc_mo_relaxed))
		(void)xtc_waker_wake(&r->waker);
	(void)__xtc_mtx_unlock(&c->lock);
	return XTC_OK;
}

/* A subscriber's receive (under the lock). */
static int
bcast_recv_l(xtc_chan_broadcast_recv_t *r, void **out, int *lagged)
{
	xtc_chan_broadcast_t *c = r->chan;
	uint64_t pos;

	pos = xtc_atomic_load_u64(&c->pos, xtc_mo_acquire);
	if (r->cursor >= pos)
		return XTC_E_AGAIN;
	/* Lag check: if we're behind by > cap, we missed slots that
	 * were overwritten.  Skip ahead to the oldest still-readable
	 * slot and report how many we lost. */
	if (pos - r->cursor > c->cap) {
		if (lagged)
			*lagged = (int)(pos - r->cursor - c->cap);
		r->cursor = pos - c->cap;
	}
	*out = c->slots[r->cursor % c->cap];
	r->cursor++;
	return XTC_OK;
}

int
xtc_chan_broadcast_recv(xtc_chan_broadcast_recv_t *r, void **out, int *lagged)
{
	xtc_chan_broadcast_t *c;
	int rc;
	if (r == NULL || out == NULL) return XTC_E_INVAL;
	c = r->chan;
	if (lagged) *lagged = 0;

	(void)__xtc_mtx_lock(&c->lock);
	rc = bcast_recv_l(r, out, lagged);
	(void)__xtc_mtx_unlock(&c->lock);
	return rc;
}

struct bcast_wait {
	xtc_chan_broadcast_recv_t *r;
	void **out;
	int *lagged;
};

static int
bcast_recv_try(void *arg)
{
	struct bcast_wait *a = arg;
	return bcast_recv_l(a->r, a->out, a->lagged);
}

int
xtc_chan_broadcast_recv_timeout(xtc_chan_broadcast_recv_t *r,
    int64_t timeout_ns, void **out, int *lagged)
{
	struct bcast_wait a;
	int rc;

	if (r == NULL || out == NULL) return XTC_E_INVAL;
	rc = xtc_chan_broadcast_recv(r, out, lagged);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return rc;
	chan_park_window();
	a.r = r;
	a.out = out;
	a.lagged = lagged;
	(void)__xtc_mtx_lock(&r->chan->lock);
	return __xtc_waitq_wait(&r->chan->q, &r->chan->lock, timeout_ns,
	    bcast_recv_try, &a);
}

/* ===== demand (pull-based / GenStage backpressure) ================= */

/*
 * A bounded ring like mpsc, but the producer's send is gated by demand
 * the consumer explicitly grants.  demand counts items the consumer has
 * asked for and the producer has not yet delivered; each send consumes
 * one unit.  This is the reactive-streams / GenStage semantic: a fast
 * producer cannot outrun a slow consumer because it runs out of demand.
 */
struct xtc_chan_demand {
	xtc_res_t       *res;
	pthread_mutex_t  lock;
	void           **slots;      /* [cap] ring buffer */
	size_t           cap;
	size_t           head;       /* next recv index */
	size_t           tail;       /* next send index */
	size_t           n;          /* buffered items */
	size_t           demand;     /* outstanding, un-consumed demand */
	int              closed;
	xtc_waker_t      prod_waker; /* fired when demand is granted */
	xtc_waker_t      cons_waker; /* fired when an item is sent */
	int has_prod_waker;
	int has_cons_waker;
	struct __xtc_waitq rq;       /* xtc_chan_demand_recv: an item */
	struct __xtc_waitq sq;       /* xtc_chan_demand_send_timeout */
};

int
xtc_chan_demand_create(xtc_res_t *res, size_t capacity,
                       xtc_chan_demand_t **out)
{
	struct xtc_chan_demand *c = NULL;
	int rc;
	if (out == NULL || capacity == 0) return XTC_E_INVAL;
	*out = NULL;
	if (res != NULL) {
		if ((rc = xtc_res_acquire(res, XTC_RES_CHANNELS, 1)) != XTC_OK)
			return rc;
	}
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		return rc;
	}
	if ((rc = __os_calloc(capacity, sizeof *c->slots,
	    (void **)&c->slots)) != XTC_OK) {
		if (res != NULL) xtc_res_release(res, XTC_RES_CHANNELS, 1);
		__os_free(c);
		return rc;
	}
	(void)pthread_mutex_init(&c->lock, NULL);
	__xtc_waitq_init(&c->rq);
	__xtc_waitq_init(&c->sq);
	c->res = res;
	c->cap = capacity;
	xtc_atomic_store_i32(&c->has_prod_waker, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&c->has_cons_waker, 0, xtc_mo_relaxed);
	*out = c;
	return XTC_OK;
}

void
xtc_chan_demand_destroy(xtc_chan_demand_t *c)
{
	if (c == NULL) return;
	if (c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHANNELS, 1);
	__xtc_waitq_fini(&c->rq);
	__xtc_waitq_fini(&c->sq);
	(void)pthread_mutex_destroy(&c->lock);
	__os_free(c->slots);
	__os_free(c);
}

int
xtc_chan_demand_ask(xtc_chan_demand_t *c, size_t n)
{
	int fire = 0;
	if (c == NULL) return XTC_E_INVAL;
	if (n == 0) return XTC_OK;
	(void)__xtc_mtx_lock(&c->lock);
	if (c->closed) { (void)__xtc_mtx_unlock(&c->lock); return XTC_E_INVAL; }
	c->demand += n;
	fire = 1;
	__xtc_waitq_wake(&c->sq);
	(void)__xtc_mtx_unlock(&c->lock);
	/* Tell the producer there is demand to satisfy. */
	if (fire && xtc_atomic_load_i32(&c->has_prod_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->prod_waker);
	return XTC_OK;
}

/* The send (under the lock); *fire is set when the consumer's waker
 * must run once the lock is dropped. */
static int
demand_send_l(xtc_chan_demand_t *c, void *msg, int *fire)
{
	int rc;

	if (c->closed) return XTC_E_INVAL;
	if (c->demand == 0 || c->n == c->cap) return XTC_E_AGAIN;
	if (c->res != NULL &&
	    (rc = xtc_res_acquire(c->res, XTC_RES_CHAN_SLOTS, 1)) != XTC_OK)
		return rc;
	c->slots[c->tail] = msg;
	c->tail = (c->tail + 1) % c->cap;
	c->n++;
	c->demand--;
	*fire = 1;
	__xtc_waitq_wake(&c->rq);
	return XTC_OK;
}

int
xtc_chan_demand_send(xtc_chan_demand_t *c, void *msg)
{
	int rc, fire = 0;
	if (c == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	rc = demand_send_l(c, msg, &fire);
	(void)__xtc_mtx_unlock(&c->lock);
	if (fire && xtc_atomic_load_i32(&c->has_cons_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->cons_waker);
	return rc;
}

struct demand_wait {
	xtc_chan_demand_t *c;
	void *msg;
	void **out;
	int fire;
};

/* A parked producer's re-try (under the lock).  The consumer's waker is
 * fired under the lock here: the wake only posts to its loop. */
static int
demand_send_try(void *arg)
{
	struct demand_wait *a = arg;
	int rc = demand_send_l(a->c, a->msg, &a->fire);

	if (a->fire &&
	    xtc_atomic_load_i32(&a->c->has_cons_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&a->c->cons_waker);
	a->fire = 0;
	return chan_closed_rc(rc);
}

int
xtc_chan_demand_send_timeout(xtc_chan_demand_t *c, void *msg,
    int64_t timeout_ns)
{
	struct demand_wait a;
	int rc;

	if (c == NULL) return XTC_E_INVAL;
	rc = xtc_chan_demand_send(c, msg);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a.c = c;
	a.msg = msg;
	a.out = NULL;
	a.fire = 0;
	(void)__xtc_mtx_lock(&c->lock);
	return __xtc_waitq_wait(&c->sq, &c->lock, timeout_ns, demand_send_try,
	    &a);
}

/* The receive (under the lock). */
static int
demand_recv_l(xtc_chan_demand_t *c, void **out)
{
	if (c->n == 0)
		return c->closed ? XTC_E_INVAL : XTC_E_AGAIN;
	*out = c->slots[c->head];
	c->head = (c->head + 1) % c->cap;
	c->n--;
	if (c->res != NULL)
		xtc_res_release(c->res, XTC_RES_CHAN_SLOTS, 1);
	/* A full buffer refuses a send even with demand left: the room this
	 * receive made is what that producer waits for. */
	if (c->n == c->cap - 1 && c->demand > 0) {
		if (xtc_atomic_load_i32(&c->has_prod_waker, xtc_mo_relaxed))
			(void)xtc_waker_wake(&c->prod_waker);
		__xtc_waitq_wake(&c->sq);
	}
	return XTC_OK;
}

int
xtc_chan_demand_try_recv(xtc_chan_demand_t *c, void **out)
{
	int rc;
	if (c == NULL || out == NULL) return XTC_E_INVAL;
	*out = NULL;
	(void)__xtc_mtx_lock(&c->lock);
	rc = demand_recv_l(c, out);
	(void)__xtc_mtx_unlock(&c->lock);
	return rc;
}

static int
demand_recv_try(void *arg)
{
	struct demand_wait *a = arg;
	return chan_closed_rc(demand_recv_l(a->c, a->out));
}

int
xtc_chan_demand_recv(xtc_chan_demand_t *c, int64_t timeout_ns, void **out)
{
	struct demand_wait a;
	int rc;

	if (c == NULL || out == NULL) return XTC_E_INVAL;
	rc = xtc_chan_demand_try_recv(c, out);
	if (rc != XTC_E_AGAIN || timeout_ns == 0)
		return chan_closed_rc(rc);
	chan_park_window();
	a.c = c;
	a.msg = NULL;
	a.out = out;
	a.fire = 0;
	(void)__xtc_mtx_lock(&c->lock);
	return __xtc_waitq_wait(&c->rq, &c->lock, timeout_ns, demand_recv_try,
	    &a);
}

size_t
xtc_chan_demand_outstanding(const xtc_chan_demand_t *c)
{
	size_t d;
	if (c == NULL) return 0;
	(void)__xtc_mtx_lock((pthread_mutex_t *)&c->lock);
	d = c->demand;
	(void)__xtc_mtx_unlock((pthread_mutex_t *)&c->lock);
	return d;
}

size_t
xtc_chan_demand_len(const xtc_chan_demand_t *c)
{
	size_t n;
	if (c == NULL) return 0;
	(void)__xtc_mtx_lock((pthread_mutex_t *)&c->lock);
	n = c->n;
	(void)__xtc_mtx_unlock((pthread_mutex_t *)&c->lock);
	return n;
}

int
xtc_chan_demand_set_producer_waker(xtc_chan_demand_t *c, const xtc_waker_t *w)
{
	int wake_now = 0;
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->prod_waker = *w;
	xtc_atomic_store_i32(&c->has_prod_waker, 1, xtc_mo_release);
	/* A send would succeed now, or must learn of the close. */
	if ((c->demand > 0 && c->n < c->cap) || c->closed) wake_now = 1;
	(void)__xtc_mtx_unlock(&c->lock);
	if (wake_now)
		(void)xtc_waker_wake(&c->prod_waker);
	return XTC_OK;
}

int
xtc_chan_demand_set_consumer_waker(xtc_chan_demand_t *c, const xtc_waker_t *w)
{
	int wake_now = 0;
	if (c == NULL || w == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->cons_waker = *w;
	xtc_atomic_store_i32(&c->has_cons_waker, 1, xtc_mo_release);
	if (c->n > 0) wake_now = 1;        /* items already buffered */
	(void)__xtc_mtx_unlock(&c->lock);
	if (wake_now)
		(void)xtc_waker_wake(&c->cons_waker);
	return XTC_OK;
}

int
xtc_chan_demand_shutdown(xtc_chan_demand_t *c)
{
	int fire = 0;
	if (c == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&c->lock);
	c->closed = 1;
	fire = 1;
	__xtc_waitq_wake(&c->rq);
	__xtc_waitq_wake(&c->sq);
	(void)__xtc_mtx_unlock(&c->lock);
	/* Wake both sides so each observes the close. */
	if (fire && xtc_atomic_load_i32(&c->has_cons_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->cons_waker);
	if (fire && xtc_atomic_load_i32(&c->has_prod_waker, xtc_mo_acquire))
		(void)xtc_waker_wake(&c->prod_waker);
	return XTC_OK;
}
