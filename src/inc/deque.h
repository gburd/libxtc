/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/deque.h
 *	A bounded Chase-Lev work-stealing deque.  Single-owner pushes
 *	and pops on the bottom; multiple thieves CAS-steal from the
 *	top.  See:
 *	  Chase, D. & Lev, Y. "Dynamic Circular Work-Stealing Deque",
 *	  SPAA 2005.
 *
 *	M5 ships a fixed-capacity variant: callers fall back to a
 *	mutex-protected slow-path queue when push fails with
 *	XTC_E_AGAIN.  M5.5 may add CAS-based growth.
 *
 *	The deque stores `void *` and is generic; the run-queue uses
 *	xtc_task_t* by convention.
 */

#ifndef XTC_DEQUE_H
#define XTC_DEQUE_H

#include "xtc_atomic.h"
#include <stdint.h>

#include "xtc_base.h"

/*
 * Capacity must be a power of two.  256 is generous for a per-loop
 * run queue; PG-style backends typically have <128 in flight.
 * Overridable (bounded model checking builds it small -- the
 * algorithm is capacity-agnostic, indices are unbounded and masked at
 * access, so a small cap exercises identical logic in a tractable
 * state space; see test/cbmc/deque_harness.c).
 */
#ifndef XTC_DEQUE_CAP
#define XTC_DEQUE_CAP 256
#endif
#define XTC_DEQUE_MASK (XTC_DEQUE_CAP - 1)

typedef struct xtc_deque {
	/*
	 * top and bottom are 64-bit indices; we mask them by the
	 * capacity at slot access.  Using 64-bit indices avoids any
	 * wrap concern inside the lifetime of a process.
	 *
	 * - `bottom` is owned by the owner thread; only it writes.
	 * - `top` is read by everyone, written via CAS by thieves
	 *   (to claim a slot) and by the owner (when popping the
	 *   last item to break a tie with a thief).
	 */
	int64_t top;
	int64_t bottom;
	void *buf[XTC_DEQUE_CAP];
} xtc_deque_t;

static inline void
xtc_deque_init(xtc_deque_t *d)
{
	int i;
	xtc_atomic_store_i64(&d->top, 0, xtc_mo_relaxed);
	xtc_atomic_store_i64(&d->bottom, 0, xtc_mo_relaxed);
	for (i = 0; i < XTC_DEQUE_CAP; i++)
		xtc_atomic_store_ptr(&d->buf[i], NULL, xtc_mo_relaxed);
}

/*
 * Owner-side push.  Returns XTC_OK on success, XTC_E_AGAIN if the
 * deque is full (caller must use the slow-path overflow queue).
 */
static inline int
xtc_deque_push(xtc_deque_t *d, void *v)
{
	int64_t b = xtc_atomic_load_i64(&d->bottom, xtc_mo_relaxed);
	int64_t t = xtc_atomic_load_i64(&d->top, xtc_mo_acquire);
	if (b - t >= XTC_DEQUE_CAP) return XTC_E_AGAIN;
	xtc_atomic_store_ptr(&d->buf[b & XTC_DEQUE_MASK], v, xtc_mo_relaxed);
	/* A release store, not fence + relaxed store: the same ordering, but
	 * ThreadSanitizer does not model standalone fences, so the fence form
	 * hid the push->steal edge and every write a thief makes to a stolen
	 * task (q_next, inbox_next) was reported as a race. */
	xtc_atomic_store_i64(&d->bottom, b + 1, xtc_mo_release);
	return XTC_OK;
}

/*
 * Owner-side pop (LIFO).  Returns NULL if the deque is empty.
 *
 * The tricky case is a single-element deque: both the owner and a
 * thief can race for it.  We resolve via CAS on `top`: whoever wins
 * gets the item; the loser sees empty.
 */
static inline void *
xtc_deque_pop(xtc_deque_t *d)
{
	int64_t b = xtc_atomic_load_i64(&d->bottom, xtc_mo_relaxed) - 1;
	int64_t t;
	void *x;

	xtc_atomic_store_i64(&d->bottom, b, xtc_mo_relaxed);
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	t = xtc_atomic_load_i64(&d->top, xtc_mo_relaxed);

	if (t > b) {
		/* Empty. */
		xtc_atomic_store_i64(&d->bottom, t, xtc_mo_relaxed);
		return NULL;
	}

	x = xtc_atomic_load_ptr(&d->buf[b & XTC_DEQUE_MASK], xtc_mo_relaxed);
	if (t < b) return x;        /* uncontested */

	/* t == b: last element, race with thief. */
	if (!xtc_atomic_cas_i64(&d->top, &t, t + 1, xtc_mo_seq_cst,
	        xtc_mo_relaxed))
		x = NULL;             /* lost the race */
	xtc_atomic_store_i64(&d->bottom, b + 1, xtc_mo_relaxed);
	return x;
}

/*
 * Thief-side steal (FIFO).  Returns NULL on empty or on losing the
 * CAS race with another thief or with the owner's pop.
 */
static inline void *
xtc_deque_steal(xtc_deque_t *d)
{
	int64_t t = xtc_atomic_load_i64(&d->top, xtc_mo_acquire);
	int64_t b;
	void *x;

	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	b = xtc_atomic_load_i64(&d->bottom, xtc_mo_acquire);

	if (t >= b) return NULL;    /* empty */
	x = xtc_atomic_load_ptr(&d->buf[t & XTC_DEQUE_MASK], xtc_mo_relaxed);
	if (!xtc_atomic_cas_i64(&d->top, &t, t + 1, xtc_mo_seq_cst,
	        xtc_mo_relaxed))
		return NULL;          /* lost race */
	return x;
}

/*
 * Owner-side FIFO take: the oldest item, from the steal end.  The run
 * queue uses this instead of the LIFO xtc_deque_pop so a task that
 * re-queues itself (XTC_TASK_RESCHED) goes behind everything already
 * queued rather than straight back to the front.  It is the owner
 * stealing from itself: xtc_deque_steal is multi-consumer safe, so the
 * owner's take and peer thieves are arbitrated by the same CAS on top.
 * A NULL from steal on a non-empty deque means another consumer won the
 * slot, so retry; each lost race is someone else's progress.
 */
static inline void *
xtc_deque_take(xtc_deque_t *d)
{
	void *x;

	while (xtc_atomic_load_i64(&d->bottom, xtc_mo_relaxed) >
	    xtc_atomic_load_i64(&d->top, xtc_mo_acquire))
		if ((x = xtc_deque_steal(d)) != NULL)
			return x;
	return NULL;
}

/*
 * Approximate length.  May return slightly stale values; useful for
 * stealing heuristics ("which loop is busiest?").
 */
static inline int64_t
xtc_deque_len(const xtc_deque_t *d)
{
	int64_t b = xtc_atomic_load_i64(&d->bottom, xtc_mo_acquire);
	int64_t t = xtc_atomic_load_i64(&d->top, xtc_mo_acquire);
	return b - t;
}

#endif /* XTC_DEQUE_H */
