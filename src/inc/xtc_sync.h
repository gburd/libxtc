/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_sync.h
 *	L3 synchronization primitives:
 *
 *	  notify       Tokio-style one-shot wake-of-any-waiter
 *	  semaphore    counting; backpressure currency
 *	  abort_source Seastar-style structured cancellation
 *	  amutex       mutex whose waiters park the fiber
 *	  arwlock      reader/writer lock whose waiters park the fiber
 *	  rwlock       reader/writer lock that blocks the OS thread
 *	  barrier      N-party rendezvous
 *	  gate         count in-flight work, then close and wait for it
 */

#ifndef XTC_SYNC_H
#define XTC_SYNC_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_base.h"
#include "xtc_loop.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Every blocking call below that parks a fiber (notify_wait,
 * sem_acquire, amutex_lock, arwlock_rdlock/wrlock, barrier_wait,
 * gate_drain) is kill-safe: a proc killed by xtc_exit_pid while parked
 * leaves the wait queue, passes on anything already handed to it and
 * cancels its deadline timer before it unwinds.  A timed wait always
 * cancels its deadline timer on return.  See xtc_sync(3).
 */

/* ----- notify ----------------------------------------------------- */

typedef struct xtc_notify xtc_notify_t;

/*
 * PUBLIC: int  xtc_notify_create __P((xtc_notify_t **));
 * PUBLIC: void xtc_notify_destroy __P((xtc_notify_t *));
 * PUBLIC: int  xtc_notify_signal __P((xtc_notify_t *));
 * PUBLIC: int  xtc_notify_wait __P((xtc_notify_t *, int64_t));
 *
 * @context ANY
 */
XTC_API int  xtc_notify_create(xtc_notify_t **out);
XTC_API void xtc_notify_destroy(xtc_notify_t *n);

/* Wake one waiter (the oldest parked fiber).  If no fiber is waiting,
 * the signal is "stored" and the next wait returns immediately.
 * Subsequent signals before a wait collapse into one.
 *
 * @context ANY
 */
XTC_API int  xtc_notify_signal(xtc_notify_t *n);

/* Block (yield) the calling task until a signal arrives.  timeout_ns:
 * XTC_FOREVER waits for the signal, XTC_NOWAIT tries once, a positive
 * value bounds the wait.  Returns XTC_E_TIMEDOUT when it runs out,
 * XTC_E_AGAIN when XTC_NOWAIT found no signal, XTC_OK on signal
 * received.
 *
 * @context FIBER
 */
XTC_API int  xtc_notify_wait(xtc_notify_t *n, int64_t timeout_ns);

/*
 * Per-object options (2.4).  spin_ns sets how long an OS-thread waiter
 * (not a fiber: a fiber parks at once) polls for the signal before it
 * sleeps on the condition variable:
 *
 *   < 0  the default (xtc_notify_create): an untimed wait polls about
 *        45 us, and at most a quarter of the CPUs poll at once across
 *        the whole process (the shared spin cap); a timed wait does not
 *        poll.
 *     0  never poll: every wait that finds no signal sleeps.  A wake
 *        then costs a futex wake plus the scheduler's wake-to-run, 2-3
 *        us on a busy core and 80-130 us from a deep C-state.
 *   > 0  poll up to spin_ns, outside the shared cap, timed or untimed
 *        (a timed wait polls at most its timeout).  The poller holds a
 *        CPU for that long each time it waits with no signal: size it
 *        to the gap the signal usually arrives within, and give each
 *        poller its own core.
 *
 * Nothing polls on a one-CPU host or under the simulator, whatever the
 * setting.
 *
 * In 3.0 xtc_notify_create takes these options (NULL: the defaults) and
 * this name goes (docs/deprecations.md, "Planned for 3.0").
 *
 * PUBLIC: int  xtc_notify_create_opts __P((const xtc_notify_opts_t *, xtc_notify_t **));
 */
typedef struct xtc_notify_opts {
	size_t  size;      /* sizeof(xtc_notify_opts_t): XTC_NOTIFY_OPTS_INIT */
	int64_t spin_ns;   /* < 0 default, 0 no spin, > 0 own budget */
} xtc_notify_opts_t;

#define XTC_NOTIFY_OPTS_INIT { .size = sizeof(xtc_notify_opts_t), .spin_ns = -1 }

/* @context ANY */
XTC_API int  xtc_notify_create_opts(const xtc_notify_opts_t *opts,
             xtc_notify_t **out);

/* ----- semaphore -------------------------------------------------- */

typedef struct xtc_sem xtc_sem_t;

/*
 * PUBLIC: int  xtc_sem_create __P((unsigned, xtc_sem_t **));
 * PUBLIC: void xtc_sem_destroy __P((xtc_sem_t *));
 * PUBLIC: int  xtc_sem_post __P((xtc_sem_t *, unsigned));
 * PUBLIC: int  xtc_sem_acquire __P((xtc_sem_t *, unsigned, int64_t));
 * PUBLIC: int  xtc_sem_try_acquire __P((xtc_sem_t *, unsigned));
 * PUBLIC: int  xtc_sem_count __P((const xtc_sem_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_sem_create(unsigned initial, xtc_sem_t **out);
XTC_API void xtc_sem_destroy(xtc_sem_t *s);

/* Add `n` units.  Wakes the parked fibers the new count can satisfy,
 * oldest first.
 *
 * @context ANY
 */
XTC_API int  xtc_sem_post(xtc_sem_t *s, unsigned n);

/* Take `n` units, blocking up to timeout_ns.  A parked fiber stays
 * queued until it takes its units, times out or is killed.  timeout_ns:
 * XTC_FOREVER waits until it takes them, XTC_NOWAIT tries once, a
 * positive value bounds the wait (XTC_E_TIMEDOUT when it runs out).
 *
 * @context FIBER
 */
XTC_API int  xtc_sem_acquire(xtc_sem_t *s, unsigned n, int64_t timeout_ns);

/* Take `n` units, returning XTC_E_AGAIN immediately if not enough.
 *
 * @context ANY
 */
XTC_API int  xtc_sem_try_acquire(xtc_sem_t *s, unsigned n);

/* @context ANY */
XTC_API int  xtc_sem_count(const xtc_sem_t *s);

/* ----- abort_source ----------------------------------------------- */

typedef struct xtc_abort_source xtc_abort_source_t;
typedef struct xtc_abort_token  xtc_abort_token_t;
/*
 * Structured cancellation.  An abort_source is owned by some parent
 * (e.g. a supervisor) and produces tokens that children check.
 * When the source is fired, every token answers true to is_aborted.
 *
 * PUBLIC: int  xtc_abort_source_create __P((xtc_abort_source_t **));
 * PUBLIC: void xtc_abort_source_destroy __P((xtc_abort_source_t *));
 * PUBLIC: int  xtc_abort_source_fire __P((xtc_abort_source_t *, int));
 * PUBLIC: int  xtc_abort_source_token __P((xtc_abort_source_t *, xtc_abort_token_t *));
 *
 * PUBLIC: int  xtc_abort_token_is_aborted __P((const xtc_abort_token_t *));
 * PUBLIC: int  xtc_abort_token_reason __P((const xtc_abort_token_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_abort_source_create(xtc_abort_source_t **out);
XTC_API void xtc_abort_source_destroy(xtc_abort_source_t *s);

/* Atomically fire the source with a reason code.  All current and
 * future tokens see is_aborted=true.
 *
 * @context ANY
 */
XTC_API int  xtc_abort_source_fire(xtc_abort_source_t *s, int reason);

/* Mint a token bound to the source.
 *
 * @context ANY
 */
XTC_API int  xtc_abort_source_token(xtc_abort_source_t *s, xtc_abort_token_t *out);

/*
 * Public token shape (so callers can keep one on the stack).  The
 * implementation only reads fields documented here.
 */
struct xtc_abort_token {
	xtc_abort_source_t *src;
};

/* @context ANY */
XTC_API int  xtc_abort_token_is_aborted(const xtc_abort_token_t *t);
/* @context ANY */
XTC_API int  xtc_abort_token_reason(const xtc_abort_token_t *t);

/* ----- mutex ------------------------------------------------------ */

typedef struct xtc_amutex xtc_amutex_t;

/*
 * Async parking mutex.  When free, the lock is a fast uncontended
 * flag.  When contended, a caller running inside a process /
 * coroutine parks the fiber (yields to its loop) rather than blocking
 * the OS thread, so a process can hold the lock across its own park
 * (e.g. a blocking-pool offload) without wedging the loop when
 * another process on that loop contends.  Fiber waiters form a FIFO
 * queue with direct hand-off (fair, no thundering herd); a caller
 * that is not on a loop blocks on a condvar as a fallback.
 *
 * PUBLIC: int  xtc_amutex_create __P((xtc_amutex_t **));
 * PUBLIC: int  xtc_amutex_create_flags __P((unsigned, xtc_amutex_t **));
 * PUBLIC: xtc_amutex_t *xtc_amutex_static __P((unsigned));
 * PUBLIC: void xtc_amutex_destroy __P((xtc_amutex_t *));
 * PUBLIC: int  xtc_amutex_lock __P((xtc_amutex_t *, int64_t));
 * PUBLIC: int  xtc_amutex_try_lock __P((xtc_amutex_t *));
 * PUBLIC: int  xtc_amutex_unlock __P((xtc_amutex_t *));
 *
 * @context ANY
 */
XTC_API int  xtc_amutex_create(xtc_amutex_t **out);

/*
 * Recursive variant: with XTC_AMUTEX_RECURSIVE the same owner may
 * re-lock without deadlocking; the lock is released only when the
 * matching number of unlocks have run.  Ownership is tracked by FIBER
 * identity on a loop (so two fibers sharing one OS thread are distinct
 * owners) and by OS thread off a loop.  Owner/count are maintained
 * under the mutex's own lock, so the recursion accounting is race-free
 * across loops.
 */
#define XTC_AMUTEX_RECURSIVE 0x1u
/* @context ANY */
XTC_API int  xtc_amutex_create_flags(unsigned flags, xtc_amutex_t **out);

/*
 * Process-global static mutexes.  Returns a stable, lazily-created
 * recursive amutex for `slot` (0 .. XTC_AMUTEX_STATIC_MAX-1); repeated
 * calls with the same slot return the same object.  Never destroyed by
 * the caller.  Intended for adapters (e.g. a SQLite mutex vtable) that
 * need named, never-freed mutexes.
 */
#define XTC_AMUTEX_STATIC_MAX 32u
/* @context ANY */
XTC_API xtc_amutex_t *xtc_amutex_static(unsigned slot);

/* @context ANY */
XTC_API void xtc_amutex_destroy(xtc_amutex_t *m);
/* Take the mutex.  timeout_ns: XTC_FOREVER waits until granted,
 * XTC_NOWAIT tries once, a positive value bounds the wait
 * (XTC_E_TIMEDOUT when it runs out).
 *
 * @context FIBER
 */
XTC_API int  xtc_amutex_lock(xtc_amutex_t *m, int64_t timeout_ns);
/* @context ANY */
XTC_API int  xtc_amutex_try_lock(xtc_amutex_t *m);
/* @context ANY */
XTC_API int  xtc_amutex_unlock(xtc_amutex_t *m);

/* ----- arwlock (parking reader/writer latch) --------------------- */

typedef struct xtc_arwlock xtc_arwlock_t;

/*
 * Shared/exclusive latch whose contended waiters PARK the fiber
 * (yield to the loop) rather than blocking the OS thread -- the
 * reader/writer analogue of xtc_amutex.  A holder may park on I/O
 * while latched, and lock coupling may hold a parent latch across a
 * child fix, without wedging a cooperative loop.  Off a loop, waiters
 * block on a condvar.  FIFO fairness: an acquirer that finds a waiter
 * queued ahead queues too, so a read stream cannot starve a writer.
 * timeout_ns: XTC_FOREVER waits until granted, XTC_NOWAIT tries once, a
 * positive value bounds the wait (XTC_E_TIMEDOUT when it runs out).
 * Release with xtc_arwlock_unlock regardless of mode.
 *
 * PUBLIC: int  xtc_arwlock_create __P((xtc_arwlock_t **));
 * PUBLIC: void xtc_arwlock_destroy __P((xtc_arwlock_t *));
 * PUBLIC: int  xtc_arwlock_rdlock __P((xtc_arwlock_t *, int64_t));
 * PUBLIC: int  xtc_arwlock_wrlock __P((xtc_arwlock_t *, int64_t));
 * PUBLIC: int  xtc_arwlock_unlock __P((xtc_arwlock_t *));
 *
 * @context ANY
 * @context FIBER xtc_arwlock_rdlock xtc_arwlock_wrlock
 */
XTC_API int  xtc_arwlock_create(xtc_arwlock_t **out);
XTC_API void xtc_arwlock_destroy(xtc_arwlock_t *r);
XTC_API int  xtc_arwlock_rdlock(xtc_arwlock_t *r, int64_t timeout_ns);
XTC_API int  xtc_arwlock_wrlock(xtc_arwlock_t *r, int64_t timeout_ns);
XTC_API int  xtc_arwlock_unlock(xtc_arwlock_t *r);

/* ----- rwlock ----------------------------------------------------- */

typedef struct xtc_rwlock xtc_thrd_rwlock_t;

/*
 * Reader/writer lock with writer priority (writers don't starve).  A
 * contended acquire BLOCKS THE OS THREAD (pthread mutex and condition
 * variable); it does not park the fiber.  So two procs on one loop
 * deadlock if one waits while the other holds the lock across a park
 * (a sleep, I/O, a receive): the waiter blocks the thread the holder
 * needs to run.  On a loop use xtc_arwlock, the parking reader/writer
 * lock above; this one is for plain threads.  The _thrd_ in the name
 * says so (2.2); the old xtc_rwlock_* names are deprecated, and 3.0
 * gives the xtc_rwlock name to the fiber lock.  timeout_ns: XTC_FOREVER
 * waits until granted, XTC_NOWAIT tries once, a positive value bounds
 * the wait (XTC_E_TIMEDOUT when it runs out).
 *
 * PUBLIC: int  xtc_thrd_rwlock_create __P((xtc_thrd_rwlock_t **));
 * PUBLIC: void xtc_thrd_rwlock_destroy __P((xtc_thrd_rwlock_t *));
 * PUBLIC: int  xtc_thrd_rwlock_rdlock __P((xtc_thrd_rwlock_t *, int64_t));
 * PUBLIC: int  xtc_thrd_rwlock_wrlock __P((xtc_thrd_rwlock_t *, int64_t));
 * PUBLIC: int  xtc_thrd_rwlock_unlock __P((xtc_thrd_rwlock_t *));
 *
 * @context ANY
 * @context THREAD xtc_thrd_rwlock_rdlock xtc_thrd_rwlock_wrlock
 */
XTC_API int  xtc_thrd_rwlock_create(xtc_thrd_rwlock_t **out);
XTC_API void xtc_thrd_rwlock_destroy(xtc_thrd_rwlock_t *r);
XTC_API int  xtc_thrd_rwlock_rdlock(xtc_thrd_rwlock_t *r, int64_t timeout_ns);
XTC_API int  xtc_thrd_rwlock_wrlock(xtc_thrd_rwlock_t *r, int64_t timeout_ns);
XTC_API int  xtc_thrd_rwlock_unlock(xtc_thrd_rwlock_t *r);

/* ----- barrier ---------------------------------------------------- */

typedef struct xtc_barrier xtc_barrier_t;

/*
 * N-task rendezvous.  Reusable: after the Nth waiter arrives, all
 * are released and the barrier resets to wait for another N.
 *
 * PUBLIC: int  xtc_barrier_create __P((unsigned, xtc_barrier_t **));
 * PUBLIC: void xtc_barrier_destroy __P((xtc_barrier_t *));
 * PUBLIC: int  xtc_barrier_wait __P((xtc_barrier_t *));
 *
 * @context ANY
 * @context FIBER xtc_barrier_wait
 */
XTC_API int  xtc_barrier_create(unsigned n, xtc_barrier_t **out);
XTC_API void xtc_barrier_destroy(xtc_barrier_t *b);
XTC_API int  xtc_barrier_wait(xtc_barrier_t *b);

/*
 * Barrier options (2.4).  parties is the N of xtc_barrier_create.
 * spin_ns is how long an OS-thread party (a fiber parks at once) polls
 * for the release before it sleeps; 0 (the default, and
 * xtc_barrier_create) sleeps at once.  The poller holds its CPU that
 * long per wait, so give each party its own core.
 *
 * In 3.0 xtc_barrier_create takes these options and this name goes
 * (docs/deprecations.md, "Planned for 3.0").
 *
 * PUBLIC: int  xtc_barrier_create_opts __P((const xtc_barrier_opts_t *, xtc_barrier_t **));
 */
typedef struct xtc_barrier_opts {
	size_t   size;      /* sizeof(xtc_barrier_opts_t): XTC_BARRIER_OPTS_INIT */
	unsigned parties;   /* required, > 0 */
	int64_t  spin_ns;   /* 0 no spin (default), > 0 poll budget */
} xtc_barrier_opts_t;

#define XTC_BARRIER_OPTS_INIT { .size = sizeof(xtc_barrier_opts_t) }

/* @context ANY */
XTC_API int  xtc_barrier_create_opts(const xtc_barrier_opts_t *opts,
             xtc_barrier_t **out);

/* ----- gate ------------------------------------------------------- */

typedef struct xtc_gate xtc_gate_t;

/*
 * Seastar-style gate: counts outstanding operations so callers can
 * drain.  enter/leave around each protected operation; close stops
 * accepting new entries; drain blocks until count reaches zero.
 *
 * Pattern:
 *    xtc_gate_enter(g);
 *    do_work();
 *    xtc_gate_leave(g);
 *    ...
 *    xtc_gate_shutdown(g);
 *    xtc_gate_drain(g, timeout_ns);    // wait for in-flight ops to finish
 *
 * xtc_gate_drain's timeout_ns: XTC_FOREVER waits until the count is
 * zero, XTC_NOWAIT tries once, a positive value bounds the wait
 * (XTC_E_TIMEDOUT when it runs out).
 *
 * PUBLIC: int  xtc_gate_create __P((xtc_gate_t **));
 * PUBLIC: void xtc_gate_destroy __P((xtc_gate_t *));
 * PUBLIC: int  xtc_gate_enter __P((xtc_gate_t *));
 * PUBLIC: int  xtc_gate_leave __P((xtc_gate_t *));
 * PUBLIC: int  xtc_gate_shutdown __P((xtc_gate_t *));
 * PUBLIC: int  xtc_gate_drain __P((xtc_gate_t *, int64_t));
 * PUBLIC: int  xtc_gate_count __P((const xtc_gate_t *));
 *
 * @context ANY
 * @context FIBER xtc_gate_drain
 */
XTC_API int  xtc_gate_create(xtc_gate_t **out);
XTC_API void xtc_gate_destroy(xtc_gate_t *g);
XTC_API int  xtc_gate_enter(xtc_gate_t *g);
XTC_API int  xtc_gate_leave(xtc_gate_t *g);
XTC_API int  xtc_gate_shutdown(xtc_gate_t *g);
XTC_API int  xtc_gate_drain(xtc_gate_t *g, int64_t timeout_ns);
XTC_API int  xtc_gate_count(const xtc_gate_t *g);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 *
 * @context ANY
 */
XTC_DEPRECATED("use xtc_gate_shutdown")
XTC_API int xtc_gate_close(xtc_gate_t *g);
XTC_DEPRECATED("use xtc_amutex_create_flags")
XTC_API int xtc_amutex_create_ex(xtc_amutex_t **out, unsigned flags);
XTC_DEPRECATED("use xtc_thrd_rwlock_t (blocks the OS thread) or xtc_arwlock_t")
typedef xtc_thrd_rwlock_t xtc_rwlock_t;
/* @context ANY */
XTC_DEPRECATED("use xtc_thrd_rwlock_create")
XTC_API int xtc_rwlock_create(xtc_thrd_rwlock_t **out);
/* @context ANY */
XTC_DEPRECATED("use xtc_thrd_rwlock_destroy")
XTC_API void xtc_rwlock_destroy(xtc_thrd_rwlock_t *r);
/* @context THREAD */
XTC_DEPRECATED("use xtc_thrd_rwlock_rdlock")
XTC_API int xtc_rwlock_rdlock(xtc_thrd_rwlock_t *r, int64_t timeout_ns);
/* @context THREAD */
XTC_DEPRECATED("use xtc_thrd_rwlock_wrlock")
XTC_API int xtc_rwlock_wrlock(xtc_thrd_rwlock_t *r, int64_t timeout_ns);
/* @context ANY */
XTC_DEPRECATED("use xtc_thrd_rwlock_unlock")
XTC_API int xtc_rwlock_unlock(xtc_thrd_rwlock_t *r);

#ifdef __cplusplus
}
#endif

#endif /* XTC_SYNC_H */
