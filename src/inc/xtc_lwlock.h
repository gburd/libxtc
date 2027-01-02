/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/xtc_lwlock.h
 *	Lightweight lock -- multi-reader / single-writer lock with an
 *	atomic state word and an explicit wait queue.  Ported from
 *	PostgreSQL's src/backend/storage/lmgr/lwlock.c (its notice is
 *	below), retaining the state-encoding scheme:
 *
 *	  bit 31:  LW_FLAG_HAS_WAITERS        -- wakeups are pending
 *	  bit 30:  LW_FLAG_WAKE_IN_PROGRESS   -- another thread is waking
 *	  bit 29:  LW_FLAG_QUEUE_LOCKED       -- wait-queue spinlock
 *	  bits 0..N-1: shared-holder count
 *	  bit N:   LW_VAL_EXCLUSIVE           -- exclusive owner present
 *
 *	N is configurable via XTC_LWLOCK_MAX_BACKENDS (default 4096).
 *
 *	Trade-offs vs xtc_rwlock:
 *	  + Single-CAS fast path for both acquire and release.
 *	  + No fairness guarantees beyond FIFO wakeup order.
 *	  + Cache-line-aligned struct (avoid false sharing).
 *	  - Caller must release in reverse order of acquire.
 *	  - No timeout/cancellable acquire (use xtc_amutex, or xtc_arwlock
 *	    for a reader/writer lock, for those scenarios).
 *
 *	A contended acquire inside a fiber (a process or an
 *	xtc_coro_spawn coroutine, in every build) parks the fiber, so other
 *	fibers on its loop keep running; on a plain thread it waits on a
 *	condition variable.
 *
 *	Trade-offs vs xtc_lrlock:
 *	  + Multiple writers (serialized).
 *	  + No second copy of the data.
 *	  + Reads aren't wait-free: they CAS the state word.
 *	  - Bigger contention surface; pick lrlock for read-mostly.
 */

/*
 * The state word's layout and the names of its flags (LW_FLAG_LOCKED is
 * LW_FLAG_QUEUE_LOCKED here) are taken from PostgreSQL's
 * src/backend/storage/lmgr/lwlock.c, whose notice is:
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

#ifndef XTC_LWLOCK_H
#define XTC_LWLOCK_H

#include "xtc_export.h"

#include <pthread.h>
#include <stdint.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef XTC_LWLOCK_MAX_BACKENDS
#define XTC_LWLOCK_MAX_BACKENDS 4096   /* power of 2; bits 0..11 = shared count */
#endif

/* The lock layer is frozen (docs/abi-stability.md): XTC_LWLOCK_* are the
 * names to use, and XTC_LW_* stay as plain aliases until 3.0. */
typedef enum xtc_lwlock_mode {
	XTC_LW_EXCLUSIVE = 0,
	XTC_LW_SHARED    = 1,
	XTC_LWLOCK_EXCLUSIVE = XTC_LW_EXCLUSIVE,
	XTC_LWLOCK_SHARED    = XTC_LW_SHARED
} xtc_lwlock_mode_t;

/* The lock itself.  Caller embeds in any structure or stack-allocates. */
typedef struct xtc_lwlock {
	uint32_t state;
	pthread_mutex_t   wait_mu;
	pthread_cond_t    wait_cv;
	int               n_waiters;     /* protected by wait_mu */
	int               wakers_pending;/* protected by wait_mu */
	uint16_t          tranche;       /* user-tag; for diagnostics only */
	uint8_t           initialised;
	uint8_t           pad_;
	/* Fiber-park wait queue (protected by wait_mu).  Only touched when
	 * a caller acquires from inside a fiber, in any build; the plain
	 * thread path uses wait_cv and never reads/writes these.  Opaque
	 * here -- struct fiber_waiter lives in lock_lw.c. */
	void             *wq_head;
	void             *wq_tail;
} xtc_lwlock_t;

/*
 * PUBLIC: int  xtc_lwlock_init __P((xtc_lwlock_t *, uint16_t));
 * PUBLIC: void xtc_lwlock_destroy __P((xtc_lwlock_t *));
 *
 * PUBLIC: int  xtc_lwlock_acquire __P((xtc_lwlock_t *, xtc_lwlock_mode_t));
 * PUBLIC: int  xtc_lwlock_try_acquire __P((xtc_lwlock_t *, xtc_lwlock_mode_t));
 * PUBLIC: void xtc_lwlock_release __P((xtc_lwlock_t *));
 *
 * PUBLIC: int  xtc_lwlock_held_by_me __P((const xtc_lwlock_t *));
 * PUBLIC: int  xtc_lwlock_held_by_me_in_mode __P((const xtc_lwlock_t *, xtc_lwlock_mode_t));
 *
 * PUBLIC: void xtc_lwlock_track_enable __P((int));
 * PUBLIC: long xtc_lwlock_track_violations __P((void));
 * PUBLIC: void xtc_lwlock_track_reset __P((void));
 * PUBLIC: void xtc_lwlock_track_set_handler __P((xtc_lwlock_track_fn, void *));
 */

/* @context ANY */
XTC_API int   xtc_lwlock_init(xtc_lwlock_t *lock, uint16_t tranche);
/* @context ANY */
XTC_API void  xtc_lwlock_destroy(xtc_lwlock_t *lock);

/* Acquire blocks until the lock is held in `mode`.  Returns XTC_OK, or
 * XTC_E_NOMEM when a fiber's first acquire cannot allocate its
 * held-list (the lock is not taken).
 *
 * @context FIBER
 */
XTC_API int   xtc_lwlock_acquire(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode);

/* Conditional acquire -- non-blocking.  Returns XTC_OK on success,
 * XTC_E_AGAIN if the lock would block.  xtc_lwlock_acquire_cond is the
 * same call under its old name; the lock layer is frozen, so it stays,
 * unmarked, until 3.0.
 *
 * @context ANY
 */
XTC_API int   xtc_lwlock_try_acquire(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode);
XTC_API int   xtc_lwlock_acquire_cond(xtc_lwlock_t *lock, xtc_lwlock_mode_t mode);

/* Release the lock.  Mode is recorded in the caller's held-list (the
 * calling fiber's, or the thread's off a fiber), so the caller doesn't
 * have to pass it back.  A release of a lock the caller does not hold
 * does nothing.
 *
 * @context ANY
 */
XTC_API void  xtc_lwlock_release(xtc_lwlock_t *lock);

/* Diagnostics: whether the calling fiber (or thread, off a fiber)
 * holds the lock.
 *
 * @context ANY
 */
XTC_API int   xtc_lwlock_held_by_me(const xtc_lwlock_t *lock);
XTC_API int   xtc_lwlock_held_by_me_in_mode(const xtc_lwlock_t *lock,
                                            xtc_lwlock_mode_t mode);

/*
 * Optional lock-order (WITNESS) tracker.  Off by default; enable in
 * test/staging to catch lock-order inversions among lwlocks (the
 * deadlock precursor the lwlock primitive cannot detect on its own,
 * unlike xtc_lockmgr).  Edges are keyed by tranche (the lock class):
 * the handler, if set, fires with (held_tranche, acquired_tranche)
 * each time an acquisition reverses a previously-seen order.
 * xtc_lwlock_track_violations counts those; xtc_lwlock_track_reset
 * clears the edge set + counter.
 */
typedef void (*xtc_lwlock_track_fn)(uint16_t held_tranche,
                                    uint16_t acquired_tranche, void *user);
/* @context ANY */
XTC_API void  xtc_lwlock_track_enable(int on);
/* @context ANY */
XTC_API long  xtc_lwlock_track_violations(void);
/* @context ANY */
XTC_API void  xtc_lwlock_track_reset(void);
/* @context ANY */
XTC_API void  xtc_lwlock_track_set_handler(xtc_lwlock_track_fn fn, void *user);

#ifdef __cplusplus
}
#endif

#endif /* XTC_LWLOCK_H */
