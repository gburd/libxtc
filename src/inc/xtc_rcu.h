/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_rcu.h
 *	Read-Copy-Update epoch reclamation.  Wait-free readers,
 *	deferred-reclaim writers.  xtc_chash and xtc_cskip build on it.
 *
 *	Model:
 *	  - A global epoch counter advances on each "grace period".
 *	  - Each thread records the epoch it entered a read-side
 *	    critical section.
 *	  - To free an object, a writer hands it to xtc_rcu_retire;
 *	    the object is held until every thread has either left its
 *	    read-side or moved to a strictly newer epoch.
 *
 *	There is one global epoch and a reader slot per thread (per
 *	fiber on a fiber), registered lazily.  A writer's call to
 *	xtc_rcu_synchronize advances the epoch.
 */

#ifndef XTC_RCU_H
#define XTC_RCU_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*xtc_rcu_free_fn)(void *p);

/*
 * PUBLIC: int  xtc_rcu_init __P((void));
 * PUBLIC: void xtc_rcu_fini __P((void));
 *
 * PUBLIC: void xtc_rcu_read_lock __P((void));
 * PUBLIC: void xtc_rcu_read_unlock __P((void));
 *
 * PUBLIC: void xtc_rcu_retire __P((void *, xtc_rcu_free_fn));
 * PUBLIC: int  xtc_rcu_retire_async __P((void *, xtc_rcu_free_fn));
 * PUBLIC: void xtc_rcu_synchronize __P((void));
 *
 * PUBLIC: uint64_t xtc_rcu_current_epoch __P((void));
 */

/* Initialise the RCU subsystem.  Idempotent.  Called automatically by
 * the first read_lock or retire; explicit init lets callers fail
 * early if storage allocation fails. */
/*
 * A reclamation domain: an epoch of its own, so a writer waiting out one
 * domain's readers never waits for another's.  Create one per independent set
 * of objects (davros report 21.8: one per model, so swapping model A does not
 * wait for model B's forward step).  Opaque; NULL means the default domain
 * everywhere a domain is taken, so the global functions below and the
 * xtc_rcu_domain_* ones are interchangeable on it.  2.4.
 */
typedef struct rcu_state xtc_rcu_domain_t;

/* @context ANY */
XTC_API int  xtc_rcu_init(void);

/* Finalise: drain all pending callbacks and free per-thread state.
 * Safe to call only when no readers are active and no xtc_rcu_retire
 * or xtc_rcu_synchronize is in flight (fini resets the epoch).  The
 * callbacks run with no lock held and may retire again, retire_async,
 * or fork -- fini runs them on ITS CALLER's thread, which is the thread
 * the child is rebuilt around, so the fork's contract is the ordinary
 * one.  A callback the reclaimer runs must NOT fork (see
 * xtc_rcu_retire_async).  fini returns when nothing is pending and no
 * reclaimer runs.
 *
 * fork(): the child's handler rebuilds this state before fork returns.
 * It keeps the read sides of the forking thread and of every fiber
 * whose slot was first registered on it (the child may run those), and
 * drops every other slot, since its thread does not exist there.  A
 * kept reader the child never resumes holds the grace period open, as a
 * stopped loop's does; xtc_loop_fini releases it.  A fiber whose slot
 * was first registered on another thread is not kept and must not be
 * resumed, even if it later ran on the forking thread.  Inherited
 * retirements are leaked, running no callback.  A child thread that
 * synchronizes while still holding an inherited read side waits
 * forever, as in the parent: unlock first.  xtc_rcu(3).
 *
 * @context THREAD
 */
XTC_API void xtc_rcu_fini(void);

/* Mark the start / end of a read-side critical section.  Reads
 * between lock and unlock see a consistent snapshot of any
 * RCU-protected pointer that was loaded after the lock.
 *
 * Lock/unlock are nestable on the same thread or fiber
 * (refcount-style).  A read-side on a fiber may span a yield, a park
 * or a migration to another loop.  A fiber that is killed or exits
 * inside one, or whose loop is destroyed while it is parked there, ends
 * it at that point; a parked fiber on a loop that stopped but still
 * exists keeps it (xtc_rcu(3)).  No system call, no lock, no atomic
 * compare-exchange on the fast path (a fiber's first read-side takes a
 * lock once, to register its slot); an outermost read_lock runs one
 * full memory fence after publishing its epoch.
 *
 * @context ANY
 */
XTC_API void xtc_rcu_read_lock(void);
XTC_API void xtc_rcu_read_unlock(void);

/* Schedule `p` to be freed (via fn(p)) after every reader currently
 * inside a read-side has finished.  The actual free happens lazily
 * on the next epoch advance + a writer's synchronize call.
 *
 * @context ANY
 */
XTC_API void xtc_rcu_retire(void *p, xtc_rcu_free_fn fn);

/*
 * Schedule `p` to be freed (fn(p)) once every reader inside a read-side
 * now has left, with no further call from the caller: a libxtc
 * reclaimer thread, started on first use, waits out the grace period
 * and runs fn there, never on a reader's thread (xtc_rcu_fini runs what
 * is still pending on its caller's thread).  fn runs with no lock
 * held and may call xtc_rcu_retire, xtc_rcu_retire_async and
 * xtc_rcu_synchronize, but not xtc_rcu_fini.  xtc_rcu_fini stops the
 * thread and runs every pending fn before it returns.  After fork() the
 * child's next xtc_rcu_retire_async starts its own thread, which frees
 * only what the child itself retires: what it inherited is leaked, and
 * no inherited fn runs there.  fn must not fork() except to exec or
 * _exit: the child's only thread would be the reclaimer, so the child's
 * rcu state is rebuilt around a thread the caller never sees and the
 * read sides it keeps are the reclaimer's.  (xtc_rcu_fini's callbacks
 * may fork; it runs them on its caller's thread.)  At most 65,536
 * retirements are pending (fixed); above that it
 * returns XTC_E_AGAIN at once and never waits, so it may be called with
 * a lock held that a reader waits on.  XTC_OK; XTC_E_INVAL for a NULL p
 * or fn; XTC_E_AGAIN above the bound; XTC_E_NOMEM (or the thread's start
 * failure, or XTC_E_RESOURCE if the fork handler could not be
 * registered at load) when it cannot be recorded.  On any error p is
 * still the caller's: on XTC_E_AGAIN and XTC_E_NOMEM alike, hand it to
 * xtc_rcu_retire (and synchronize later, holding no lock a reader can
 * block on) or retry later.  A simulator build
 * (--with-io-backend=sim) starts no thread: on a fiber during a run a
 * fiber of the run reclaims instead, and any other call is
 * xtc_rcu_retire (fn runs in a later xtc_rcu_synchronize, on whatever
 * calls it).  2.4.
 *
 * @context ANY
 */
XTC_API int xtc_rcu_retire_async(void *p, xtc_rcu_free_fn fn);

/* Advance the global epoch and reclaim everything that's now safe.
 * Safe to call from any thread, and from several at once: each call
 * advances the epoch by one.  Blocks while waiting for readers in the
 * previous epoch to drain: a thread spins briefly, then sleeps until the
 * last of them leaves; a fiber yields to its loop.
 *
 * @context FIBER
 */
XTC_API void xtc_rcu_synchronize(void);

/* The global epoch, for diagnostics and tests.  Not proof that a grace
 * period has ended: xtc_rcu_synchronize advances it before it waits.
 *
 * @context ANY
 */
XTC_API uint64_t xtc_rcu_current_epoch(void);

/*
 * Create a reclamation domain.  XTC_OK, or XTC_E_INVAL on a NULL out, or
 * XTC_E_AGAIN when 64 domains already exist (the default one included).  It
 * allocates nothing and cannot fail for memory.  2.4.
 *
 * @context ANY
 */
XTC_API int  xtc_rcu_domain_create(xtc_rcu_domain_t **out);

/*
 * Destroy one.  Every read side on d must have ENDED; retirements on d need
 * not have been reclaimed, because this call drains them: it runs grace
 * periods of its own and the free functions they release, until d has
 * nothing pending, and only then returns.  So a caller may retire
 * asynchronously and destroy immediately, and the memory is gone when this
 * returns.
 *
 * XTC_OK; XTC_E_INVAL for NULL, for the default domain (which only
 * xtc_rcu_fini ends) or for a domain already destroyed; XTC_E_STATE when a
 * read side on d is still open after the drain, which is the caller's error
 * and the one thing the call will not wait for -- a reader it cannot reach
 * would hang the teardown.  On XTC_E_STATE the domain stays live and the
 * handle stays valid.
 *
 * NB: AFTER THIS RETURNS XTC_OK THE HANDLE IS DEAD, and using it is
 * undefined -- treat it exactly as a pointer you have freed.  It fails
 * SILENTLY, not loudly: the storage is reused, so a later
 * xtc_rcu_domain_create may hand the same handle value to another part of
 * the program, and a domain_read_lock or domain_retire through the stale
 * handle then joins THAT domain.  A record retired that way is freed on an
 * unrelated subsystem's grace period, and a read side taken that way holds
 * up an unrelated subsystem's writers.  Nothing diagnoses it, because the
 * handle is the domain's address and checking a generation would put an
 * indirection on the read side's fast path.  2.4.
 *
 * @context FIBER
 */
XTC_API int  xtc_rcu_domain_destroy(xtc_rcu_domain_t *d);

/*
 * The domain-taking siblings of the calls above.  Each behaves exactly as
 * its global counterpart, on the domain `d` names instead of the default one;
 * a NULL `d` IS the default domain, so a caller with one code path may pass a
 * pointer that is sometimes NULL rather than branch.
 *
 * What a domain costs a reader: a read side finds its slot for the domain
 * named, which is one pointer compare and a not-taken branch when the caller
 * stays on one domain (every read side of one domain in a row hits a cached
 * (domain, slot) pair).  Measured at +0.15 ns per lock/unlock pair on a
 * 96-thread x86-64 host, inside that host's noise.  A reader ALTERNATING
 * between domains misses the cache and walks its own slots, which costs more;
 * a reader that holds read sides on several domains at once needs a slot in
 * each (one slab record per (reader, domain) pair it enters).
 *
 * At most 64 domains exist at once, the default one included;
 * xtc_rcu_domain_create returns XTC_E_AGAIN above that.  The cap is fixed
 * because a fork child's handler must reach every domain without allocating.
 * 2.4; named xtc_rcu_<verb>_d until 2.9.
 *
 * @context ANY
 * @context FIBER xtc_rcu_domain_synchronize
 */
XTC_API void     xtc_rcu_domain_read_lock(xtc_rcu_domain_t *d);
XTC_API void     xtc_rcu_domain_read_unlock(xtc_rcu_domain_t *d);
XTC_API void     xtc_rcu_domain_synchronize(xtc_rcu_domain_t *d);
XTC_API void     xtc_rcu_domain_retire(xtc_rcu_domain_t *d, void *p,
                     xtc_rcu_free_fn fn);
XTC_API int      xtc_rcu_domain_retire_async(xtc_rcu_domain_t *d, void *p,
                     xtc_rcu_free_fn fn);
XTC_API uint64_t xtc_rcu_domain_current_epoch(const xtc_rcu_domain_t *d);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.  The domain
 * calls were named xtc_rcu_<verb>_d through 2.8.
 *
 * @context ANY
 * @context FIBER xtc_rcu_synchronize_d
 */
XTC_DEPRECATED("use xtc_rcu_domain_read_lock")
XTC_API void     xtc_rcu_read_lock_d(xtc_rcu_domain_t *d);
XTC_DEPRECATED("use xtc_rcu_domain_read_unlock")
XTC_API void     xtc_rcu_read_unlock_d(xtc_rcu_domain_t *d);
XTC_DEPRECATED("use xtc_rcu_domain_synchronize")
XTC_API void     xtc_rcu_synchronize_d(xtc_rcu_domain_t *d);
XTC_DEPRECATED("use xtc_rcu_domain_retire")
XTC_API void     xtc_rcu_retire_d(xtc_rcu_domain_t *d, void *p,
                     xtc_rcu_free_fn fn);
XTC_DEPRECATED("use xtc_rcu_domain_retire_async")
XTC_API int      xtc_rcu_retire_async_d(xtc_rcu_domain_t *d, void *p,
                     xtc_rcu_free_fn fn);
XTC_DEPRECATED("use xtc_rcu_domain_current_epoch")
XTC_API uint64_t xtc_rcu_current_epoch_d(const xtc_rcu_domain_t *d);

#ifdef __cplusplus
}
#endif

#endif /* XTC_RCU_H */
