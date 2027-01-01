/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/ptc/lock_lw.c
 *	Lightweight lock implementation, ported from PostgreSQL's
 *	src/backend/storage/lmgr/lwlock.c (its notice is below).
 *
 *	Differences from PG:
 *	  - The wait queue is a pthread_cond rather than PG's proclist of
 *	    PGPROC latches.  pthread_cond_broadcast wakes all waiters and
 *	    they re-CAS -- equivalent to PG's wake_one-then-retry pattern
 *	    after we've released the lock, just less precise.  Acceptable
 *	    for the xtc workload mix; LWLock is not a heavy-contention
 *	    primitive in xtc (use lockmgr or lrlock for those).
 *	  - LW_FLAG_WAKE_IN_PROGRESS / LW_FLAG_QUEUE_LOCKED are kept for
 *	    state-encoding parity but only one of them is used (queue
 *	    serialisation lives in the pthread_mutex).
 *	  - No global held-LWLocks list (held_lwlocks[]) -- xtc has no
 *	    transaction-error backstop equivalent to PG's
 *	    LWLockReleaseAll, and the lockmgr has its own deadlock
 *	    detection.  Held-by-me checks use the holder's own held-list:
 *	    the running fiber's, or the thread's off a fiber.
 *	  - No tranches as a name registry; the `tranche` field is
 *	    user-tag only.
 */

/*
 * Taken from that lwlock.c: the layout of the state word, the names of its
 * flags and values (LW_FLAG_LOCKED is LW_FLAG_QUEUE_LOCKED here), and the
 * sequence of an acquire (try, queue, try again, sleep).  Its notice:
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * Permission to use, copy, modify, and distribute this software and its
 * documentation for any purpose, without fee, and without a written agreement
 * is hereby granted, provided that the above copyright notice and this
 * paragraph and the following two paragraphs appear in all copies.
 *
 * IN NO EVENT SHALL THE UNIVERSITY OF CALIFORNIA BE LIABLE TO ANY PARTY FOR
 * DIRECT, INDIRECT, SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING
 * LOST PROFITS, ARISING OUT OF THE USE OF THIS SOFTWARE AND ITS
 * DOCUMENTATION, EVEN IF THE UNIVERSITY OF CALIFORNIA HAS BEEN ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * THE UNIVERSITY OF CALIFORNIA SPECIFICALLY DISCLAIMS ANY WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS FOR A PARTICULAR PURPOSE.  THE SOFTWARE PROVIDED HEREUNDER IS
 * ON AN "AS IS" BASIS, AND THE UNIVERSITY OF CALIFORNIA HAS NO OBLIGATIONS TO
 * PROVIDE MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.
 */

#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_inject.h"
#include "xtc_dst_inject.h" /* XTC_DST_BUG_LWHELD (planted bug 252) */
#include "xtc_lwlock.h"
#include "xtc_loop.h"      /* xtc_task_waker / xtc_waker_wake / park-on-timer */
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_proc.h"      /* __xtc_proc_ctx_save/restore */
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore (internal) */
#include "xtc_sim.h"       /* XTC_SIM_BUGGIFY / xtc_sim_fault (DST) */
#include "coro_int.h"      /* __xtc_current_task, struct xtc_coro.lw_held */
#include "loop_int.h"      /* xtc_task::park_requested / park_timer */
#include "xtc_probes.h"

#include <stdatomic.h>
#include <string.h>

/* ----- state encoding ----- */
#define LW_FLAG_HAS_WAITERS         ((uint32_t)1u << 31)
#define LW_FLAG_WAKE_IN_PROGRESS    ((uint32_t)1u << 30)
#define LW_FLAG_QUEUE_LOCKED        ((uint32_t)1u << 29)
#define LW_FLAG_BITS                3u
#define LW_FLAG_MASK                (((1u << LW_FLAG_BITS) - 1u) << (32 - LW_FLAG_BITS))

#define LW_VAL_EXCLUSIVE   (XTC_LWLOCK_MAX_BACKENDS)
#define LW_VAL_SHARED      1u
#define LW_SHARED_MASK     (XTC_LWLOCK_MAX_BACKENDS - 1u)
#define LW_LOCK_MASK       (LW_SHARED_MASK | LW_VAL_EXCLUSIVE)

/* ----- the holder's held-list -----
 * Each holder tracks a small array of (lock, mode) pairs so
 * xtc_lwlock_release() knows what mode the caller acquired in, and so
 * held_by_me / held_by_me_in_mode work without a search of the entire
 * universe of locks.
 *
 * The holder is the running fiber when there is one, else the thread.
 * A loop runs many fibers on one thread, and a contended acquire parks
 * the fiber, so a list per thread let a fiber see another fiber's hold
 * as its own, release it, and feed it to the order tracker; and a
 * migratable fiber that released on another loop's thread found no
 * entry there and leaked the lock.  A fiber's list hangs off its coro
 * (struct xtc_coro.lw_held), allocated on the fiber's first acquire and
 * freed with the coro, so it moves with the fiber.  A plain thread keeps
 * the thread-local list it always had. */
#define XTC_LWLOCK_TLS_SLOTS 32

struct held_entry {
	const xtc_lwlock_t *lock;
	xtc_lwlock_mode_t   mode;
};

struct held_list {
	int               n;
	struct held_entry e[XTC_LWLOCK_TLS_SLOTS];
};

static XTC_THREAD_LOCAL struct held_list __held_thr;

/*
 * The calling context's held-list: the running fiber's, or the thread's
 * off a fiber.  With create set, a fiber's first call allocates its list
 * and NULL means the allocation failed; without it, NULL means the fiber
 * has never held an lwlock.  Planted bug 252 (LWHELD) keys every caller
 * on its thread again.
 */
static struct held_list *
__held_list(int create)
{
	struct xtc_coro *c = __xtc_current_coro_get();

	if (c == NULL || XTC_DST_BUG(XTC_DST_BUG_LWHELD))
		return &__held_thr;
	if (c->lw_held == NULL && create &&
	    __os_calloc(1, sizeof(struct held_list), &c->lw_held) != XTC_OK)
		return NULL;
	return c->lw_held;
}

/* ----- optional lock-order (WITNESS) tracker -------------------------
 *
 * Off by default.  When enabled, every acquire records the order
 * "tranche A was held when tranche B was acquired" in a global edge
 * set; if the reverse order (B-before-A) was ever seen, that is a
 * lock-order inversion -- the precursor of a two-lock deadlock the
 * lwlock primitive itself cannot detect (unlike xtc_lockmgr).  Keyed
 * by tranche (the lock class), since the frozen lwlock ABI has no
 * room for per-lock bookkeeping.  Enable in test/staging; it has
 * overhead and is not meant for production hot paths. */
#define LW_TRACK_EDGES 8192u            /* power of two */
static _Atomic int        __lw_track_on = 0;
static _Atomic long       __lw_track_viol = 0;
static pthread_mutex_t    __lw_track_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t           __lw_track_edge[LW_TRACK_EDGES];  /* 0 == empty */
static xtc_lwlock_track_fn __lw_track_fn = NULL;
static void              *__lw_track_user = NULL;

static int
__lw_edge_contains(uint32_t key)
{
	uint32_t i = (key * 2654435761u) & (LW_TRACK_EDGES - 1);
	uint32_t probes = 0;
	while (__lw_track_edge[i] != 0) {
		if (__lw_track_edge[i] == key) return 1;
		i = (i + 1) & (LW_TRACK_EDGES - 1);
		if (++probes >= LW_TRACK_EDGES) break;
	}
	return 0;
}

static void
__lw_edge_insert(uint32_t key)
{
	uint32_t i = (key * 2654435761u) & (LW_TRACK_EDGES - 1);
	uint32_t probes = 0;
	while (__lw_track_edge[i] != 0) {
		if (__lw_track_edge[i] == key) return;
		i = (i + 1) & (LW_TRACK_EDGES - 1);
		if (++probes >= LW_TRACK_EDGES) return;   /* full: degrade */
	}
	__lw_track_edge[i] = key;
}

/* Record that every currently-held tranche precedes `acquired`; flag
 * any reverse edge already observed as an inversion. */
static void
__lw_track_acquire(const struct held_list *h, const xtc_lwlock_t *acquired)
{
	int i;
	uint16_t b = acquired->tranche;

	if (!atomic_load_explicit(&__lw_track_on, memory_order_relaxed))
		return;
	(void)__xtc_mtx_lock(&__lw_track_mu);
	for (i = 0; i < h->n; i++) {
		uint16_t a = h->e[i].lock->tranche;
		uint32_t fwd, rev;
		if (a == b) continue;            /* same class: not tracked */
		fwd = ((uint32_t)a << 16) | b;
		rev = ((uint32_t)b << 16) | a;
		if (__lw_edge_contains(rev)) {
			atomic_fetch_add_explicit(&__lw_track_viol, 1,
			    memory_order_relaxed);
			if (__lw_track_fn != NULL)
				__lw_track_fn(a, b, __lw_track_user);
		}
		__lw_edge_insert(fwd);
	}
	(void)__xtc_mtx_unlock(&__lw_track_mu);
}

/* PUBLIC: void xtc_lwlock_track_enable __P((int)); */
void
xtc_lwlock_track_enable(int on)
{
	atomic_store_explicit(&__lw_track_on, on ? 1 : 0,
	    memory_order_relaxed);
}

/* PUBLIC: long xtc_lwlock_track_violations __P((void)); */
long
xtc_lwlock_track_violations(void)
{
	return atomic_load_explicit(&__lw_track_viol, memory_order_relaxed);
}

/* PUBLIC: void xtc_lwlock_track_reset __P((void)); */
void
xtc_lwlock_track_reset(void)
{
	(void)__xtc_mtx_lock(&__lw_track_mu);
	memset(__lw_track_edge, 0, sizeof __lw_track_edge);
	atomic_store_explicit(&__lw_track_viol, 0, memory_order_relaxed);
	(void)__xtc_mtx_unlock(&__lw_track_mu);
}

/* PUBLIC: void xtc_lwlock_track_set_handler __P((xtc_lwlock_track_fn, void *)); */
void
xtc_lwlock_track_set_handler(xtc_lwlock_track_fn fn, void *user)
{
	__lw_track_fn = fn;
	__lw_track_user = user;
}

static int
__held_push(struct held_list *h, const xtc_lwlock_t *l, xtc_lwlock_mode_t m)
{
	/* Record lock-order edges from the currently-held set BEFORE
	 * pushing the new lock (the witness tracker; a no-op when off). */
	__lw_track_acquire(h, l);
	if (h->n >= XTC_LWLOCK_TLS_SLOTS) return -1;
	h->e[h->n].lock = l;
	h->e[h->n].mode = m;
	h->n++;
	return 0;
}

static int
__held_pop(struct held_list *h, const xtc_lwlock_t *l,
    xtc_lwlock_mode_t *out_mode)
{
	int i;
	if (h == NULL) return -1;
	for (i = h->n - 1; i >= 0; i--) {
		if (h->e[i].lock == l) {
			if (out_mode != NULL) *out_mode = h->e[i].mode;
			/* Compact tail. */
			if (i != h->n - 1)
				h->e[i] = h->e[h->n - 1];
			h->n--;
			return 0;
		}
	}
	return -1;
}

static int
__held_find(const struct held_list *h, const xtc_lwlock_t *l,
    xtc_lwlock_mode_t *out_mode)
{
	int i;
	if (h == NULL) return 0;
	for (i = 0; i < h->n; i++) {
		if (h->e[i].lock == l) {
			if (out_mode != NULL) *out_mode = h->e[i].mode;
			return 1;
		}
	}
	return 0;
}

/* ----- low-level acquire/release on the state word ----- */

/* XTC_NOALLOC_BEGIN: lwlock fast path (PLAN.md 19.23) -- the
 * uncontended CAS acquire/release docs/locks.md describes ("The fast
 * paths for shared-acquire and shared-release each compile to a
 * single atomic increment... the exclusive paths add a
 * compare-exchange").  __try_attempt/__release_state touch only the
 * state word; the only allocation in this file is a fiber's held-list,
 * made once per fiber before its first CAS (__held_list), and the slow
 * path below parks on a pthread_cond/fiber waker, never the allocator.
 * The marker names the fast path explicitly per PLAN.md's file list. */
/* Try a single CAS to acquire `mode`.  Returns 1 on success. */
static int
__try_attempt(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode)
{
	uint32_t old_state = atomic_load_explicit(&lock->state,
	    memory_order_relaxed);

	for (;;) {
		uint32_t expected = old_state;
		uint32_t desired;

		if (mode == XTC_LW_EXCLUSIVE) {
			if ((old_state & LW_LOCK_MASK) != 0)
				return 0;        /* held shared or exclusive -- block */
			desired = old_state + LW_VAL_EXCLUSIVE;
		} else {
			if ((old_state & LW_VAL_EXCLUSIVE) != 0)
				return 0;        /* held exclusive -- block */
			desired = old_state + LW_VAL_SHARED;
		}

		/* Race window: we have computed `desired` from `expected`
		 * but not yet attempted the CAS.  A test pauses one
		 * acquirer here, lets another acquirer mutate state, then
		 * releases: the weak CAS observes the change, fails, and we
		 * retry from the new state -- exercising the contended
		 * retry path deterministically. */
		XTC_INJECTION_POINT("lwlock.acquire.pre_cas");
		if (atomic_compare_exchange_weak_explicit(&lock->state,
		    &expected, desired,
		    memory_order_acquire, memory_order_relaxed)) {
			return 1;
		}
		old_state = expected;
	}
}

/* Decrement the holder count; return the new state. */
static uint32_t
__release_state(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode)
{
	uint32_t old_state, desired;
	old_state = atomic_load_explicit(&lock->state, memory_order_relaxed);
	for (;;) {
		if (mode == XTC_LW_EXCLUSIVE)
			desired = old_state - LW_VAL_EXCLUSIVE;
		else
			desired = old_state - LW_VAL_SHARED;
		if (atomic_compare_exchange_weak_explicit(&lock->state,
		    &old_state, desired,
		    memory_order_release, memory_order_relaxed))
			return desired;
	}
}
/* XTC_NOALLOC_END */

/* ----- DST fiber-park support ---------------------------------------
 *
 * PURELY ADDITIVE + gated on __xtc_current_task() != NULL.  A caller
 * blocking on a contended lwlock acquire from INSIDE a fiber (under the
 * sim scheduler) parks the fiber -- arms a waker, enqueues on the lock's
 * FIFO fiber wait queue, drops wait_mu, and xtc_yield()s to the loop --
 * instead of pthread_cond_wait, which would freeze the single sim
 * thread.  A release wakes both kinds of waiter (broadcast the condvar
 * for threads, wake every queued fiber).  On wake the fiber re-CASes the
 * state word (wake-and-recheck, not direct hand-off: the lock is a
 * shared count/exclusive bit, not a single ownable token), so a wake
 * without the lock free simply re-parks -- exactly the semaphore /
 * lock-manager discipline in sync.c / lock_mgr.c.  An OFF-loop caller
 * (cur == NULL: OS threads, the blocking pool, tooling) takes the
 * ORIGINAL pthread_cond_wait path byte for byte. */
struct lw_fiber_waiter {
	xtc_waker_t             waker;
	struct lw_fiber_waiter *next;
};

/* Enqueue w at the tail of the FIFO fiber wait queue (under wait_mu). */
static void
__lw_fw_enqueue(xtc_lwlock_t *l, struct lw_fiber_waiter *w)
{
	struct lw_fiber_waiter *tail = l->wq_tail;
	w->next = NULL;
	if (tail != NULL) tail->next = w;
	else l->wq_head = w;
	l->wq_tail = w;
}

/* Unlink w from the fiber wait queue if still present (under wait_mu). */
static void
__lw_fw_remove(xtc_lwlock_t *l, struct lw_fiber_waiter *w)
{
	struct lw_fiber_waiter *p = l->wq_head, *prev = NULL;
	while (p != NULL) {
		if (p == w) {
			if (prev != NULL) prev->next = p->next;
			else l->wq_head = p->next;
			if (l->wq_tail == p) l->wq_tail = prev;
			return;
		}
		prev = p;
		p = p->next;
	}
}

/* Wake every queued fiber waker WITHOUT detaching -- each waiter
 * removes itself only when it actually acquires (wake-and-recheck), so
 * a loser that re-parks must stay on the queue to be woken by the next
 * release.  Called UNDER wait_mu: a woken fiber cannot re-acquire
 * wait_mu (and thus cannot mutate the list) until the caller drops it,
 * and xtc_waker_wake only marks the task runnable (it does not run it
 * inline), so waking in place is safe.  A duplicate wake of an
 * already-runnable waiter is idempotent. */
static void
__lw_fw_wake_all(xtc_lwlock_t *l)
{
	struct lw_fiber_waiter *p = l->wq_head;
	while (p != NULL) {
		(void)xtc_waker_wake(&p->waker);
		p = p->next;
	}
}

/* Deliver a pending kill to a fiber waiter that has unlinked itself and
 * dropped wait_mu.  Does not return unless the caller's own mask defers
 * the kill. */
static void
__lw_kill_deliver(void)
{
#ifdef XTC_HAVE_PROC_KILL_WAKE
	__xtc_proc_kill_poll();
#else
	if (__xtc_fiber_kill_check != NULL) __xtc_fiber_kill_check();
#endif
}

/* ----- public API ----- */

int
xtc_lwlock_init(xtc_lwlock_t *lock, uint16_t tranche)
{
	if (lock == NULL) return XTC_E_INVAL;
	memset(lock, 0, sizeof *lock);
	atomic_store_explicit(&lock->state, 0, memory_order_relaxed);
	(void)pthread_mutex_init(&lock->wait_mu, NULL);
	(void)pthread_cond_init (&lock->wait_cv, NULL);
	lock->tranche = tranche;
	lock->initialised = 1;
	return XTC_OK;
}

void
xtc_lwlock_destroy(xtc_lwlock_t *lock)
{
	if (lock == NULL || !lock->initialised) return;
	(void)pthread_cond_destroy (&lock->wait_cv);
	(void)pthread_mutex_destroy(&lock->wait_mu);
	lock->initialised = 0;
}

int
xtc_lwlock_acquire(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode)
{
	int kill_deferred = 0;   /* the caller's own mask deferred a kill */
	struct held_list *h;

	if (lock == NULL || !lock->initialised) return XTC_E_INVAL;
	if ((h = __held_list(1)) == NULL) return XTC_E_NOMEM;

	for (;;) {
		if (__try_attempt(lock, mode)) {
			(void)__held_push(h, lock, mode);
			return XTC_OK;
		}

		/* Slow path: enqueue + cond_wait. */
		(void)__xtc_mtx_lock(&lock->wait_mu);
		/* Set HAS_WAITERS on the state.  Use compare_exchange so we
		 * don't wipe other flags. */
		{
			uint32_t s = atomic_load_explicit(&lock->state,
			    memory_order_acquire);
			while ((s & LW_FLAG_HAS_WAITERS) == 0) {
				if (atomic_compare_exchange_weak_explicit(&lock->state,
				    &s, s | LW_FLAG_HAS_WAITERS,
				    memory_order_release, memory_order_acquire)) break;
			}
		}
		lock->n_waiters++;
		/* Re-check before sleeping. */
		if (__try_attempt(lock, mode)) {
			lock->n_waiters--;
			(void)__xtc_mtx_unlock(&lock->wait_mu);
			(void)__held_push(h, lock, mode);
			return XTC_OK;
		}

		/* Fiber-park path: a caller inside a fiber (any build, the
		 * simulator included) PARKS instead of pthread_cond_wait, so
		 * the other fibers on its loop keep running. */
		{
			xtc_task_t *cur = __xtc_current_task();
			if (cur != NULL) {
				/* The park runs under the cancellation mask:
				 * the resume hook would otherwise unwind a
				 * kill inside xtc_yield with w still linked,
				 * and a later release would wake a dead stack
				 * frame.  A pending kill ends the wait; it is
				 * delivered once w is unlinked and wait_mu
				 * dropped. */
				struct lw_fiber_waiter w;
				void *proc_ctx;
				int granted = 0;
				int masked = xtc_mask_enter() == XTC_OK ?
				    (kill_deferred ? 2 : 1) : 0;
				w.next = NULL;
				__lw_fw_enqueue(lock, &w);
				for (;;) {
					if (masked == 1 && xtc_cancel_requested())
						break;          /* killed */
					if (__try_attempt(lock, mode)) {
						granted = 1;
						break;
					}
					/* Wake-and-recheck: park until a release
					 * wakes our waker, then re-CAS.  No
					 * spurious-decline buggify here -- an
					 * uncontended acquire has no timeout, so a
					 * decline-and-re-park with no pending wake
					 * would hang (unlike the semaphore, whose
					 * caller retries on a finite timeout). */
					cur->park_requested = 1;
					/* Re-arm: name the loop we run on now. */
					(void)xtc_task_waker(cur, &w.waker);
					(void)__xtc_mtx_unlock(&lock->wait_mu);
					proc_ctx = __xtc_proc_ctx_save();
					XTC_PROBE_LOCK_WAIT_START((uintptr_t)lock,
					    XTC_PROBE_LOCK_LWLOCK, (int)mode,
					    (uintptr_t)cur);
					XTC_PROBE_FIBER_PARK((uintptr_t)cur,
					    XTC_PROBE_PARK_LWLOCK,
					    (uintptr_t)lock);
					xtc_yield();
					XTC_PROBE_FIBER_RESUME((uintptr_t)cur,
					    XTC_PROBE_PARK_LWLOCK,
					    (uintptr_t)lock);
					XTC_PROBE_LOCK_WAIT_DONE((uintptr_t)lock,
					    XTC_PROBE_LOCK_LWLOCK, (int)mode,
					    (uintptr_t)cur);
					__xtc_proc_ctx_restore(proc_ctx);
					(void)__xtc_mtx_lock(&lock->wait_mu);
				}
				lock->n_waiters--;
				__lw_fw_remove(lock, &w);
				(void)__xtc_mtx_unlock(&lock->wait_mu);
				if (granted)
					(void)__held_push(h, lock, mode);
				if (masked != 0)
					(void)xtc_mask_leave();
				if (granted)
					return XTC_OK;
				/* Killed.  Deliver it (no return unless the
				 * caller's mask defers it; then retry the slow
				 * path from the top without checking again). */
				__lw_kill_deliver();
				kill_deferred = 1;
				continue;
			}
		}

		XTC_PROBE_LOCK_WAIT_START((uintptr_t)lock, XTC_PROBE_LOCK_LWLOCK,
		    (int)mode, (uintptr_t)0);
		(void)pthread_cond_wait(&lock->wait_cv, &lock->wait_mu);
		XTC_PROBE_LOCK_WAIT_DONE((uintptr_t)lock, XTC_PROBE_LOCK_LWLOCK,
		    (int)mode, (uintptr_t)0);
		lock->n_waiters--;
		(void)__xtc_mtx_unlock(&lock->wait_mu);
		/* Loop: try CAS again.  Spurious wakeups are harmless; a
		 * legitimate wakeup means the lock just became free and we
		 * should beat the next thread to it. */
	}
}

int
xtc_lwlock_acquire_cond(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode)
{
	struct held_list *h;

	if (lock == NULL || !lock->initialised) return XTC_E_INVAL;
	if ((h = __held_list(1)) == NULL) return XTC_E_NOMEM;
	if (__try_attempt(lock, mode)) {
		(void)__held_push(h, lock, mode);
		return XTC_OK;
	}
	return XTC_E_AGAIN;
}

void
xtc_lwlock_release(xtc_lwlock_t *lock)
{
	xtc_lwlock_mode_t mode;
	uint32_t new_state;

	if (lock == NULL || !lock->initialised) return;
	if (__held_pop(__held_list(0), lock, &mode) != 0)
		return;                                 /* not held by us */

	new_state = __release_state(lock, mode);

	/* Wake waiters if the lock is now free or only-shared and someone
	 * is queued. */
	if ((new_state & LW_FLAG_HAS_WAITERS) != 0 &&
	    (new_state & LW_VAL_EXCLUSIVE) == 0) {
		(void)__xtc_mtx_lock(&lock->wait_mu);
		if (lock->n_waiters > 0) {
			(void)pthread_cond_broadcast(&lock->wait_cv);
		} else {
			/* Clear the HAS_WAITERS flag -- no one is queued. */
			uint32_t s = atomic_load_explicit(&lock->state,
			    memory_order_relaxed);
			while ((s & LW_FLAG_HAS_WAITERS) != 0) {
				if (atomic_compare_exchange_weak_explicit(&lock->state,
				    &s, s & ~LW_FLAG_HAS_WAITERS,
				    memory_order_release, memory_order_relaxed)) break;
			}
		}
		/* Wake any parked fibers (DST): each re-CASes the state and
		 * re-parks if it lost the race.  Woken IN PLACE under wait_mu
		 * (not detached) so a re-parking loser stays queued for the
		 * next release -- avoiding a lost wakeup when several fibers
		 * contend and only one wins. */
		__lw_fw_wake_all(lock);
		(void)__xtc_mtx_unlock(&lock->wait_mu);
	}
}

int
xtc_lwlock_held_by_me(const xtc_lwlock_t *lock)
{
	return __held_find(__held_list(0), lock, NULL);
}

int
xtc_lwlock_held_by_me_in_mode(const xtc_lwlock_t *lock,
                              xtc_lwlock_mode_t mode)
{
	xtc_lwlock_mode_t m;
	if (!__held_find(__held_list(0), lock, &m)) return 0;
	return m == mode;
}
