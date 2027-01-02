/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/lock_mgr.c
 *	Lock manager with a 9-mode RIW intent lattice, configurable
 *	conflict matrix, 8 victim policies, lock-vec compound ops,
 *	upgrade/downgrade primitives, per-locker timeouts, statistics,
 *	failchk, and a slab pool for entry allocation.
 *
 *	Architecture mirrors libdb's lock manager (~/ws/libdb/src/lock/):
 *	  - N hash partitions; each owns a mutex + table of objects
 *	  - Each object owns granted-list + wait-list of entries
 *	  - Each entry is a (locker, mode, condvar, status) triple
 *	  - Lockers tracked in their own table (timestamps, n_held,
 *	    n_write_held, optional timeout, aborted flag)
 *	  - Detector (periodic / on-block / none) walks wait-for graph
 *	    and aborts victims per the configured policy
 *	  - Slab pool for lock_entry: fixed-size cache, falls back to
 *	    malloc on exhaustion
 */

#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_sim.h"
#include "xtc_dst_inject.h"
#include "xtc_lockmgr.h"
#include "xtc_slab.h"
#include "xtc_loop.h"     /* xtc_task_waker / xtc_waker_wake / park-on-timer */
#include "xtc_async.h"    /* xtc_yield */
#include "xtc_proc.h"     /* __xtc_proc_ctx_save/restore */
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore (internal) */
#include "coro_int.h"     /* __xtc_current_task */
#include "loop_int.h"     /* xtc_task::park_requested */
#include "xtc_probes.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

/* ----- conflict matrix --------------------------------------- */

/*
 * Default 9-mode RIW conflict matrix, verbatim from libdb's
 * `db_riw_conflicts` (src/lock/lock_region.c).  1 = conflict.
 *
 * IMPORTANT: row/column ordering must match xtc_lock_mode_t.
 */
static const uint8_t XTC_DEFAULT_CONFLICTS_9[9 * 9] = {
	/*         NL  S   X   WT  IX  IS  IWR RU  WW  */
	/* NL  */   0,  0,  0,  0,  0,  0,  0,  0,  0,
	/* S   */   0,  0,  1,  0,  1,  0,  1,  0,  1,
	/* X   */   0,  1,  1,  1,  1,  1,  1,  1,  1,
	/* WT  */   0,  0,  0,  0,  0,  0,  0,  0,  0,
	/* IX  */   0,  1,  1,  0,  0,  0,  0,  1,  1,
	/* IS  */   0,  0,  1,  0,  0,  0,  0,  0,  1,
	/* IWR */   0,  1,  1,  0,  0,  0,  0,  1,  1,
	/* RU  */   0,  0,  1,  0,  1,  0,  1,  0,  0,
	/* WW  */   0,  1,  1,  0,  1,  1,  1,  0,  1
};

/* ----- structures -------------------------------------------- */

/*
 * A wait ends in two steps.  The release that grants it moves the entry
 * to the granted list; `owned` is set later, when the waiter itself runs
 * and returns XTC_OK.  In between the entry keeps others out, but the
 * caller still has a pointer to it and has been promised nothing, so
 * every other call for that locker treats it as a wait, not as a lock.
 */
struct lock_entry {
	uint64_t           id;            /* in its partition; never reused */
	xtc_locker_t       locker;
	xtc_lock_mode_t    mode;
	pthread_cond_t     cv;            /* thread waiter (is_fiber == 0) */
	xtc_waker_t        waker;         /* fiber waiter (is_fiber == 1) */
	int                is_fiber;      /* 0 = thread/cv, 1 = fiber/waker */
	int                granted;
	int                owned;         /* the granted lock is the caller's */
	_Atomic int        aborted;
	int                from_pool;     /* 1 = recycle to slab, 0 = free() */
	struct lock_entry *prev;
	struct lock_entry *next;
	struct lock_obj   *obj;

	/* The deadlock detector's, for a waiting entry and valid only while
	 * a pass holds every partition lock (see "deadlock detection"). */
	struct lock_entry *dd_chain;      /* next in xtc_lockmgr.dd_waits */
	struct lock_entry *dd_ahead;      /* the wait it is queued behind */
	struct lock_entry *dd_parent;     /* the wait the search came from */
	struct lock_entry *dd_holder;     /* the holder it is looking at */
	struct lock_entry *dd_wait;       /* that holder's wait it took last */
	uint8_t            dd_state;      /* DD_NEW, DD_PATH, DD_DONE */
	uint8_t            dd_queued;     /* dd_ahead has been taken */
	uint8_t            dd_root;       /* reaches no wait seen before it */
	uint32_t           dd_low;        /* the lowest number it reaches */
};

struct lock_obj {
	void              *key;
	size_t             key_size;
	uint32_t           hash;
	struct lock_entry *granted;
	struct lock_entry *waiting;
	struct lock_entry *waiting_tail;
	struct lock_obj   *next;
};

struct lock_partition {
	pthread_mutex_t  lock;
	struct lock_obj *table;
	uint64_t         last_id;          /* the newest lock_entry.id */
};

struct locker_rec {
	xtc_locker_t       id;
	int64_t            ctime_ns;
	int64_t            timeout_ns;       /* -1 = no expiry */
	int64_t            deadline_ns;      /* ctime_ns + timeout_ns; -1 if none */
	_Atomic int        n_held;
	_Atomic int        n_write_held;     /* X / IX / IWR / WW */
	_Atomic int        aborted;
	_Atomic int        failed;
	struct locker_rec *next;
};

/* Slab pool for lock_entry. */
struct lock_pool {
	xtc_slab_t          *slab;          /* M11.5b: replaces hand-rolled free list */
	pthread_mutex_t      lock;          /* legacy hwm tracking */
	int                  hwm;           /* high-water mark for stats */
};

#define DD_BUCKETS 256

struct xtc_lockmgr {
	xtc_lockmgr_opts_t  opts;
	const uint8_t      *conflicts;       /* either default or user-supplied */
	int                 n_modes;

	struct lock_partition *parts;
	int                    n_parts;

	pthread_mutex_t        locker_lock;
	struct locker_rec     *locker_table[256];
	_Atomic uint64_t       next_locker;
	_Atomic int            n_lockers;

	struct lock_pool       pool;

	_Atomic int            n_held;
	_Atomic int            n_waiting;
	_Atomic int            n_objects;
	_Atomic uint64_t       n_acquires;
	_Atomic uint64_t       n_releases;
	_Atomic uint64_t       n_deadlocks_found;
	_Atomic uint64_t       n_timeouts;

	struct lock_entry     *dd_waits[DD_BUCKETS]; /* by locker; a pass's */

	pthread_t              detector_thread;
	int                    detector_running;
	_Atomic int            detector_stop;
};

/* ----- helpers ----------------------------------------------- */

static int
__conflicts(xtc_lockmgr_t *m, xtc_lock_mode_t held, xtc_lock_mode_t req)
{
	int n = m->n_modes;
	if ((int)held >= n || (int)req >= n) return 1;
	return m->conflicts[(int)held * n + (int)req];
}

/*
 * Does mode `p` DOMINATE mode `q` under this manager's conflict matrix --
 * does holding p exclude at least everything holding q excludes, and is
 * p blocked by at least everything that blocks q?  I.e. for every mode k,
 * conflicts[q][k] implies conflicts[p][k] AND conflicts[k][q] implies
 * conflicts[k][p].  Every mode dominates itself and NL.
 *
 * This, not the numeric enum value, is what "stronger" means.  The
 * default enum is NL0 S1 X2 WT3 IX4 IS5 IWR6 RU7 WW8 -- not a strength
 * order -- and the matrix may be user-supplied.  Comparing enum values
 * made a re-request of IS by an S holder "raise" it to IS (a weakening
 * that let a conflicting IX in), refused the legal downgrade IX -> IS and
 * allowed the illegal IX -> S.
 */
static int
__dominates(const xtc_lockmgr_t *m, xtc_lock_mode_t p, xtc_lock_mode_t q)
{
	int n = m->n_modes, k;
	if ((int)p >= n || (int)q >= n) return 0;
	for (k = 0; k < n; k++) {
		if (m->conflicts[(int)q * n + k] && !m->conflicts[(int)p * n + k])
			return 0;
		if (m->conflicts[k * n + (int)q] && !m->conflicts[k * n + (int)p])
			return 0;
	}
	return 1;
}

static int
__is_write_mode(xtc_lock_mode_t mode)
{
	switch (mode) {
	case XTC_LOCK_X:
	case XTC_LOCK_IX:
	case XTC_LOCK_IWR:
	case XTC_LOCK_WW:
		return 1;
	default:
		return 0;
	}
}

static int64_t
__lockmgr_now_ns(void)
{
	int64_t v = 0;
	(void)__os_clock_mono(&v);
	return v;
}

static uint32_t
__hash(const void *data, size_t size)
{
	const uint8_t *p = data;
	uint32_t h = 2166136261u;
	size_t i;
	for (i = 0; i < size; i++) { h ^= p[i]; h *= 16777619u; }
	return h ? h : 1;
}

/* ----- entry pool -------------------------------------------- */

#define POOL_HWM_LIMIT  4096   /* cap pool size to bound memory */

static struct lock_entry *
__entry_alloc(xtc_lockmgr_t *m, struct lock_partition *p)
{
	struct lock_entry *e = xtc_slab_alloc(m->pool.slab);
	if (e == NULL) return NULL;
	memset(e, 0, sizeof *e);
	e->id = ++p->last_id;
	(void)pthread_cond_init(&e->cv, NULL);
	return e;
}

static void
__entry_release(xtc_lockmgr_t *m, struct lock_entry *e)
{
	(void)pthread_cond_destroy(&e->cv);
	xtc_slab_free(m->pool.slab, e);
}

/*
 * Wake a waiter that has just been granted or aborted, while the
 * partition lock is held.  A fiber waiter parked via its waker (and
 * never sits in pthread_cond_wait), so wake the waker; a thread waiter
 * is in pthread_cond_wait, so signal its condvar.  The two are mutually
 * exclusive per entry (decided once in the wait loop).
 */
static void
__entry_wake(struct lock_entry *e)
{
	if (e->is_fiber) (void)xtc_waker_wake(&e->waker);
	else             (void)pthread_cond_signal(&e->cv);
}

/* ----- locker IDs ------------------------------------------- */

static struct locker_rec *
__locker_find(xtc_lockmgr_t *m, xtc_locker_t id)
{
	struct locker_rec *r;
	int b = (int)(id & 0xff);
	for (r = m->locker_table[b]; r != NULL; r = r->next)
		if (r->id == id) return r;
	return NULL;
}

int
xtc_lockmgr_id(xtc_lockmgr_t *m, xtc_locker_t *out)
{
	struct locker_rec *r;
	int rc, b;
	if (m == NULL || out == NULL) return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *r, (void **)&r)) != XTC_OK) return rc;
	r->id = atomic_fetch_add_explicit(&m->next_locker, 1,
	    memory_order_relaxed) + 1;
	r->ctime_ns = __lockmgr_now_ns();
	r->timeout_ns = -1;
	r->deadline_ns = -1;
	b = (int)(r->id & 0xff);
	(void)__xtc_mtx_lock(&m->locker_lock);
	r->next = m->locker_table[b];
	m->locker_table[b] = r;
	(void)__xtc_mtx_unlock(&m->locker_lock);
	atomic_fetch_add_explicit(&m->n_lockers, 1, memory_order_relaxed);
	*out = r->id;
	return XTC_OK;
}

int
xtc_lockmgr_id_set_timeout(xtc_lockmgr_t *m, xtc_locker_t id, int64_t timeout_ns)
{
	struct locker_rec *r;
	if (m == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&m->locker_lock);
	r = __locker_find(m, id);
	if (r != NULL) {
		r->timeout_ns = timeout_ns;
		r->deadline_ns = (timeout_ns < 0) ? -1 : r->ctime_ns + timeout_ns;
	}
	(void)__xtc_mtx_unlock(&m->locker_lock);
	return r ? XTC_OK : XTC_E_INVAL;
}

int
xtc_lockmgr_id_free(xtc_lockmgr_t *m, xtc_locker_t id)
{
	struct locker_rec *r, **link;
	int b;
	if (m == NULL) return XTC_E_INVAL;
	(void)xtc_lock_release_all(m, id);
	b = (int)(id & 0xff);
	(void)__xtc_mtx_lock(&m->locker_lock);
	for (link = &m->locker_table[b]; (r = *link) != NULL; link = &r->next) {
		if (r->id == id) {
			*link = r->next;
			(void)__xtc_mtx_unlock(&m->locker_lock);
			__os_free(r);
			atomic_fetch_sub_explicit(&m->n_lockers, 1,
			    memory_order_relaxed);
			return XTC_OK;
		}
	}
	(void)__xtc_mtx_unlock(&m->locker_lock);
	return XTC_E_INVAL;
}

/* ----- object lookup --------------------------------------- */

static struct lock_obj *
__obj_lookup(struct lock_partition *p, const void *key, size_t key_size,
             uint32_t hash)
{
	struct lock_obj *o;
	for (o = p->table; o != NULL; o = o->next)
		if (o->hash == hash && o->key_size == key_size &&
		    memcmp(o->key, key, key_size) == 0) return o;
	return NULL;
}

static struct lock_obj *
__obj_get(xtc_lockmgr_t *m, struct lock_partition *p, const void *key,
          size_t key_size, uint32_t hash, int create)
{
	struct lock_obj *o = __obj_lookup(p, key, key_size, hash);
	if (o != NULL || !create) return o;
	if (__os_calloc(1, sizeof *o, (void **)&o) != XTC_OK) return NULL;
	if (key_size > 0) {
		o->key = NULL;
		if (__os_malloc(key_size, &o->key) != XTC_OK) { __os_free(o); return NULL; }
		memcpy(o->key, key, key_size);
	}
	o->key_size = key_size;
	o->hash = hash;
	o->next = p->table;
	p->table = o;
	atomic_fetch_add_explicit(&m->n_objects, 1, memory_order_relaxed);
	return o;
}

static void
__obj_maybe_free(xtc_lockmgr_t *m, struct lock_partition *p, struct lock_obj *o)
{
	struct lock_obj **link;
	if (o->granted != NULL || o->waiting != NULL) return;
	for (link = &p->table; *link != NULL; link = &(*link)->next) {
		if (*link == o) { *link = o->next; break; }
	}
	__os_free(o->key);
	__os_free(o);
	atomic_fetch_sub_explicit(&m->n_objects, 1, memory_order_relaxed);
}

/* ----- conflict checks ------------------------------------- */

static int
__has_conflict_granted(xtc_lockmgr_t *m, struct lock_obj *o,
                       xtc_locker_t locker, xtc_lock_mode_t mode)
{
	struct lock_entry *e;
#if XTC_DST_BUG(XTC_DST_BUG_LOCKEXCL)
	return 0;   /* planted bug: never see a conflict -> grant over a held
	             * conflicting lock, breaking mutual exclusion */
#endif
	for (e = o->granted; e != NULL; e = e->next) {
		if (e->locker == locker) continue;
		if (__conflicts(m, e->mode, mode)) return 1;
	}
	return 0;
}

/* 1 if a live (not aborted) waiter is queued on o.  An aborted waiter
 * is on its way out and must not hold a new request back. */
static int
__has_waiters(struct lock_obj *o)
{
	struct lock_entry *e;

	for (e = o->waiting; e != NULL; e = e->next)
		if (XTC_DST_BUG(XTC_DST_BUG_ABORTGRANT) ||
		    !atomic_load_explicit(&e->aborted, memory_order_acquire))
			return 1;
	return 0;
}

/* The newest entry granted to locker on o, owned or not, or NULL. */
static struct lock_entry *
__find_granted(struct lock_obj *o, xtc_locker_t locker)
{
	struct lock_entry *e;
	for (e = o->granted; e != NULL; e = e->next)
		if (e->locker == locker) return e;
	return NULL;
}

/* The newest lock that locker owns on o, or NULL. */
static struct lock_entry *
__find_owned(struct lock_obj *o, xtc_locker_t locker)
{
	struct lock_entry *e;
	for (e = o->granted; e != NULL; e = e->next)
		if (e->locker == locker && e->owned) return e;
	return NULL;
}

/* ----- create/destroy -------------------------------------- */

static void *__detector_thread(void *arg);

int
xtc_lockmgr_create(const xtc_lockmgr_opts_t *opts, xtc_lockmgr_t **out)
{
	xtc_lockmgr_t *m;
	xtc_lockmgr_opts_t defaults = XTC_LOCKMGR_OPTS_DEFAULT;
	int rc, i;
	if (out == NULL) return XTC_E_INVAL;
	if (opts == NULL) opts = &defaults;
	if ((rc = __os_calloc(1, sizeof *m, (void **)&m)) != XTC_OK) return rc;
	m->opts = *opts;
	if (m->opts.n_partitions <= 0) m->opts.n_partitions = 64;
	if (m->opts.detect_interval_ns <= 0)
		m->opts.detect_interval_ns = 100LL * 1000 * 1000;
	m->n_parts = m->opts.n_partitions;
	(void)pthread_mutex_init(&m->locker_lock, NULL);
	(void)pthread_mutex_init(&m->pool.lock, NULL);

	/* M11.5b: lock_entry pool now backed by xtc_slab. */
	{
		xtc_slab_opts_t so = XTC_SLAB_OPTS_DEFAULT;
		so.name = "lockmgr.lock_entry";
		so.obj_size = sizeof(struct lock_entry);
		if ((rc = xtc_slab_create(&so, &m->pool.slab)) != XTC_OK) {
			(void)pthread_mutex_destroy(&m->pool.lock);
			(void)pthread_mutex_destroy(&m->locker_lock);
			__os_free(m);
			return rc;
		}
	}

	if (m->opts.conflicts != NULL && m->opts.n_modes > 0) {
		m->conflicts = m->opts.conflicts;
		m->n_modes = m->opts.n_modes;
	} else {
		m->conflicts = XTC_DEFAULT_CONFLICTS_9;
		m->n_modes = XTC_LOCK_NMODES;
	}

	if ((rc = __os_calloc((size_t)m->n_parts, sizeof *m->parts,
	    (void **)&m->parts)) != XTC_OK) {
		xtc_slab_destroy(m->pool.slab);
		(void)pthread_mutex_destroy(&m->pool.lock);
		(void)pthread_mutex_destroy(&m->locker_lock);
		__os_free(m);
		return rc;
	}
	for (i = 0; i < m->n_parts; i++)
		(void)pthread_mutex_init(&m->parts[i].lock, NULL);

	if (m->opts.detect_mode == XTC_LOCK_DETECT_PERIODIC) {
		if (__os_pthread_create_masked(&m->detector_thread,
		    __detector_thread, m) == 0)
			m->detector_running = 1;
	}
	*out = m;
	return XTC_OK;
}

void
xtc_lockmgr_destroy(xtc_lockmgr_t *m)
{
	int i;
	struct locker_rec *r, *nx;
	struct lock_entry *e;
	if (m == NULL) return;
	if (m->detector_running) {
		atomic_store_explicit(&m->detector_stop, 1,
		    memory_order_release);
		(void)pthread_join(m->detector_thread, NULL);
	}
	for (i = 0; i < m->n_parts; i++) {
		struct lock_obj *o, *no;
		for (o = m->parts[i].table; o != NULL; o = no) {
			struct lock_entry *ne;
			no = o->next;
			for (e = o->granted; e != NULL; e = ne) {
				ne = e->next;
				(void)pthread_cond_destroy(&e->cv);
				/* Entries are slab-backed; xtc_slab_destroy below
				 * reclaims the storage.  Do NOT __os_free here --
				 * that frees a slab chunk with the OS allocator (a
				 * bad-free).  Latent because a correct caller
				 * releases every lock before destroy, leaving these
				 * lists empty; an entry left granted/waiting (e.g.
				 * a still-parked waiter) reached the bug. */
			}
			for (e = o->waiting; e != NULL; e = ne) {
				ne = e->next;
				(void)pthread_cond_destroy(&e->cv);
			}
			__os_free(o->key);
			__os_free(o);
		}
		(void)pthread_mutex_destroy(&m->parts[i].lock);
	}
	for (i = 0; i < 256; i++) {
		for (r = m->locker_table[i]; r != NULL; r = nx) {
			nx = r->next;
			__os_free(r);
		}
	}
	/* Drain the pool. */
	xtc_slab_destroy(m->pool.slab);
	(void)pthread_mutex_destroy(&m->pool.lock);
	(void)pthread_mutex_destroy(&m->locker_lock);
	__os_free(m->parts);
	__os_free(m);
}

/* ----- acquire / release / upgrade / downgrade ------------ */

static void __release_entry_locked(xtc_lockmgr_t *m,
    struct lock_partition *p, struct lock_obj *o, struct lock_entry *e);
static void __promote_waiters_locked(xtc_lockmgr_t *m, struct lock_obj *o);

/*
 * Get mode on o for locker, waiting up to timeout_ns.  The caller holds
 * p->lock, which a wait drops.  When the call waited and returns XTC_OK,
 * *waited is the entry it was granted.  XTC_OK without a wait leaves it
 * alone, and after an error it may point to an entry that is gone.
 */
static int
__do_acquire_locked(xtc_lockmgr_t *m, struct lock_partition *p,
    struct lock_obj *o, xtc_locker_t locker, xtc_lock_mode_t mode,
    int64_t timeout_ns, struct lock_entry **waited)
{
	struct lock_entry *e, *prior;
	struct locker_rec *lr;
	xtc_task_t *cur;
	int rc, killed_granted;

	/*
	 * Re-request by a locker that already holds a lock on this object.
	 *
	 * Before 1.50 any mode compatible with the locker's OWN held mode
	 * was merged in place, raising the entry's mode whenever the new
	 * enum value was larger.  That checked neither the OTHER holders --
	 * an IS holder asking for S was granted S beside another locker's
	 * IX -- nor real strength (see __dominates) -- an S holder asking for
	 * IS was silently weakened to IS, admitting a conflicting IX.  Now:
	 *   - the held mode already dominates the request: nothing to do;
	 *   - the request dominates the held mode and no OTHER holder
	 *     conflicts with it: raise the entry in place;
	 *   - anything else takes the normal path below, as a CONVERSION.
	 */
	prior = __find_granted(o, locker);
	if (prior != NULL && prior->owned &&
	    !__conflicts(m, prior->mode, mode)) {
		if (__dominates(m, prior->mode, mode))
			return XTC_OK;
		if (__dominates(m, mode, prior->mode) &&
		    !__has_conflict_granted(m, o, locker, mode)) {
			/* Keep n_write_held in step with the mode change, as
			 * upgrade/downgrade do: xtc_lock_vec's rollback undoes
			 * this merge with a downgrade, which decrements it. */
			int dw = __is_write_mode(mode) -
			    __is_write_mode(prior->mode);
			if (dw != 0) {
				(void)__xtc_mtx_lock(&m->locker_lock);
				lr = __locker_find(m, locker);
				(void)__xtc_mtx_unlock(&m->locker_lock);
				if (lr)
					atomic_fetch_add_explicit(
					    &lr->n_write_held, dw,
					    memory_order_relaxed);
			}
			prior->mode = mode;
			return XTC_OK;
		}
	}

	/*
	 * A CONVERSION -- a request by a locker that already holds a lock on
	 * this object -- is not queued behind waiters.  Those waiters may be
	 * waiting for this very locker to release, so FIFO-queueing the
	 * conversion would make a deadlock of its own: A holds S, W waits for
	 * X (blocked by A), A asks for X and, though A is the sole holder,
	 * waits behind W.  A conversion is granted when no other HOLDER conflicts,
	 * and if it must wait it goes to the head of the queue (conversions
	 * before new requests, as in Gray and Reuter).
	 */
	if (!__has_conflict_granted(m, o, locker, mode) &&
	    (prior != NULL || !__has_waiters(o))) {
		e = __entry_alloc(m, p);
		if (e == NULL) return XTC_E_NOMEM;
		e->locker = locker;
		e->mode = mode;
		e->granted = 1;
		e->owned = 1;
		e->obj = o;
		e->next = o->granted;
		if (o->granted) o->granted->prev = e;
		o->granted = e;
		atomic_fetch_add_explicit(&m->n_held, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&m->n_acquires, 1, memory_order_relaxed);
		(void)__xtc_mtx_lock(&m->locker_lock);
		lr = __locker_find(m, locker);
		(void)__xtc_mtx_unlock(&m->locker_lock);
		if (lr) {
			atomic_fetch_add_explicit(&lr->n_held, 1,
			    memory_order_relaxed);
			if (__is_write_mode(mode))
				atomic_fetch_add_explicit(&lr->n_write_held, 1,
				    memory_order_relaxed);
		}
		return XTC_OK;
	}

	if (timeout_ns == 0) return XTC_E_AGAIN;

	e = __entry_alloc(m, p);
	if (e == NULL) return XTC_E_NOMEM;
	e->locker = locker;
	e->mode = mode;
	e->granted = 0;
	e->obj = o;
	if (prior != NULL) {
		/* Conversion: head of the queue (see above). */
		e->prev = NULL;
		e->next = o->waiting;
		if (o->waiting) o->waiting->prev = e;
		else            o->waiting_tail  = e;
		o->waiting = e;
	} else {
		e->prev = o->waiting_tail;
		if (o->waiting_tail) o->waiting_tail->next = e;
		else                 o->waiting        = e;
		o->waiting_tail = e;
	}
	atomic_fetch_add_explicit(&m->n_waiting, 1, memory_order_relaxed);

	/* If detect-on-block, kick the detector synchronously. */
	if (m->opts.detect_mode == XTC_LOCK_DETECT_ON_BLOCK) {
		(void)__xtc_mtx_unlock(&p->lock);
		(void)xtc_lockmgr_check_deadlocks(m, NULL);
		(void)__xtc_mtx_lock(&p->lock);
	}

	rc = XTC_OK;
	/*
	 * Decide ONCE whether this waiter parks as a fiber (running inside
	 * a coroutine on a loop) or blocks the OS thread on the condvar.
	 * The thread path is unchanged from the original blocking design;
	 * the fiber path is purely additive and mirrors xtc_amutex_lock in
	 * sync.c -- it drops the partition lock, yields to the loop, and
	 * re-acquires on wake so the single sim thread is never wedged.
	 */
	cur = __xtc_current_task();
	if (cur != NULL) {
		int64_t deadline = -1;
		/* The park runs under the cancellation mask: the resume hook
		 * would otherwise unwind a kill inside xtc_yield with e still
		 * queued (or granted) for a dead fiber.  A pending kill ends
		 * the wait with XTC_E_ABORTED; e is unlinked or its grant
		 * released below, and the caller delivers the kill once the
		 * partition lock is dropped (__lockmgr_kill_deliver). */
		int masked = xtc_mask_enter() == XTC_OK ? 1 : 0;
		(void)xtc_task_waker(cur, &e->waker);
		e->is_fiber = 1;
		if (timeout_ns > 0) {
			int64_t now;
			(void)__os_clock_mono(&now);
			deadline = now + timeout_ns;
		}
		for (;;) {
			void *proc_ctx;
			int64_t now;
			if (masked == 1 && xtc_cancel_requested()) {
				rc = XTC_E_ABORTED;
				break;
			}
			if (atomic_load_explicit(&e->aborted,
			    memory_order_acquire)) {
				rc = XTC_E_DEADLK;
				break;
			}
			if (e->granted) { rc = XTC_OK; break; }
			if (deadline >= 0) {
				(void)__os_clock_mono(&now);
				if (now >= deadline) {
					/* Deadline reached; a grant may have
					 * raced it (checked above), so this is
					 * a genuine timeout. */
					rc = XTC_E_AGAIN;
					atomic_fetch_add_explicit(
					    &m->n_timeouts, 1,
					    memory_order_relaxed);
					break;
				}
				/* Re-arm a fresh timer each park.  A prior
				 * timer that the WAKER (a grant) woke us on is
				 * still in the heap -- cancel it first, else
				 * park_on_timer returns INVAL and the orphan
				 * keeps advancing the sim clock (mirrors the
				 * xtc_recv park-timer discipline in proc.c). */
				__xtc_task_cancel_park_timer(cur);
				(void)__xtc_task_park_on_timer_at(cur,
				    deadline);
			} else {
				cur->park_requested = 1;
			}
			/* Re-arm: name the loop we run on now.  Drop the
			 * partition lock across the park so the releaser /
			 * detector can run and re-grant us. */
			(void)xtc_task_waker(cur, &e->waker);
			(void)__xtc_mtx_unlock(&p->lock);
			proc_ctx = __xtc_proc_ctx_save();
			XTC_PROBE_LOCK_WAIT_START((uintptr_t)o,
			    XTC_PROBE_LOCK_LOCKMGR, (int)mode, (uintptr_t)cur);
			XTC_PROBE_FIBER_PARK((uintptr_t)cur,
			    XTC_PROBE_PARK_LOCKMGR, (uintptr_t)m);
			xtc_yield();
			XTC_PROBE_FIBER_RESUME((uintptr_t)cur,
			    XTC_PROBE_PARK_LOCKMGR, (uintptr_t)m);
			XTC_PROBE_LOCK_WAIT_DONE((uintptr_t)o,
			    XTC_PROBE_LOCK_LOCKMGR, (int)mode, (uintptr_t)cur);
			__xtc_proc_ctx_restore(proc_ctx);
			(void)__xtc_mtx_lock(&p->lock);
			/* Loop: recheck granted / aborted / deadline. */
		}
		/* Stopped parking: cancel any timer still armed so it does
		 * not linger in the heap and advance the sim clock. */
		__xtc_task_cancel_park_timer(cur);
		/* On XTC_E_ABORTED the mask stays raised: dropping it here
		 * could unwind with p->lock held.  __lockmgr_kill_deliver
		 * drops it in the caller, after the unlock. */
		if (masked != 0 && rc != XTC_E_ABORTED)
			(void)xtc_mask_leave();
	} else {
		XTC_PROBE_LOCK_WAIT_START((uintptr_t)o, XTC_PROBE_LOCK_LOCKMGR,
		    (int)mode, (uintptr_t)0);
		for (;;) {
			if (atomic_load_explicit(&e->aborted,
			    memory_order_acquire)) {
				rc = XTC_E_DEADLK;
				break;
			}
			if (e->granted) { rc = XTC_OK; break; }

			if (timeout_ns < 0) {
				(void)pthread_cond_wait(&e->cv, &p->lock);
			} else {
				struct timespec ts;
				int wait_rc;
				(void)__xtc_sim_cond_deadline(timeout_ns, &ts);
				wait_rc = pthread_cond_timedwait(&e->cv,
				    &p->lock, &ts);
				if (wait_rc != 0 && !e->granted &&
				    !atomic_load_explicit(&e->aborted,
				        memory_order_acquire)) {
					rc = XTC_E_AGAIN;
					atomic_fetch_add_explicit(
					    &m->n_timeouts, 1,
					    memory_order_relaxed);
					break;
				}
			}
		}
		XTC_PROBE_LOCK_WAIT_DONE((uintptr_t)o, XTC_PROBE_LOCK_LOCKMGR,
		    (int)mode, (uintptr_t)0);
	}

	/* Killed after the grant: account the grant as usual, then release
	 * it below (which also promotes the next waiters). */
	killed_granted = rc == XTC_E_ABORTED && e->granted;
	if (killed_granted)
		rc = XTC_OK;
	if (rc != XTC_OK || !e->granted) {
		if (e->prev) e->prev->next = e->next;
		else         o->waiting    = e->next;
		if (e->next) e->next->prev = e->prev;
		else         o->waiting_tail = e->prev;
		atomic_fetch_sub_explicit(&m->n_waiting, 1,
		    memory_order_relaxed);
		__entry_release(m, e);
		/* A release while this entry sat at the head of the queue
		 * stopped there (it conflicted, or was aborted and skipped);
		 * now it is gone, so the waiters behind it may be grantable. */
		__promote_waiters_locked(m, o);
		__obj_maybe_free(m, p, o);
	} else {
		e->owned = 1;
		*waited = e;
		atomic_fetch_sub_explicit(&m->n_waiting, 1,
		    memory_order_relaxed);
		atomic_fetch_add_explicit(&m->n_held, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&m->n_acquires, 1, memory_order_relaxed);
		(void)__xtc_mtx_lock(&m->locker_lock);
		lr = __locker_find(m, locker);
		(void)__xtc_mtx_unlock(&m->locker_lock);
		if (lr) {
			atomic_fetch_add_explicit(&lr->n_held, 1,
			    memory_order_relaxed);
			if (__is_write_mode(mode))
				atomic_fetch_add_explicit(&lr->n_write_held, 1,
				    memory_order_relaxed);
		}
	}
	if (killed_granted) {
		__release_entry_locked(m, p, o, e);
		rc = XTC_E_ABORTED;
	}
	return rc;
}

/*
 * After a fiber wait in __do_acquire_locked ended with XTC_E_ABORTED (a
 * pending kill) and the partition lock is dropped: drop the wait's mask
 * and deliver the kill.  Does not return unless an enclosing mask of the
 * caller defers it, in which case the caller sees XTC_E_ABORTED (the
 * request was not granted) and the kill fires at its next park point.
 */
static void
__lockmgr_kill_deliver(void)
{
	(void)xtc_mask_leave();
#ifdef XTC_HAVE_PROC_KILL_WAKE
	__xtc_proc_kill_poll();
#else
	if (__xtc_fiber_kill_check != NULL) __xtc_fiber_kill_check();
#endif
}

int
xtc_lock_get(xtc_lockmgr_t *m, xtc_locker_t locker,
             const void *obj, size_t obj_size,
             xtc_lock_mode_t mode, int64_t timeout_ns)
{
	uint32_t h;
	struct lock_partition *p;
	struct lock_obj *o;
	struct lock_entry *waited;
	int rc;

	if (m == NULL || obj == NULL || obj_size == 0) return XTC_E_INVAL;
	if (mode <= XTC_LOCK_NL || mode >= (xtc_lock_mode_t)m->n_modes)
		return XTC_E_INVAL;
	if (mode == XTC_LOCK_WAIT) return XTC_E_INVAL;  /* never get'able */

	h = __hash(obj, obj_size);
	p = &m->parts[h % (uint32_t)m->n_parts];
	(void)__xtc_mtx_lock(&p->lock);
	o = __obj_get(m, p, obj, obj_size, h, 1);
	if (o == NULL) {
		(void)__xtc_mtx_unlock(&p->lock);
		return XTC_E_NOMEM;
	}
	rc = __do_acquire_locked(m, p, o, locker, mode, timeout_ns, &waited);
	(void)__xtc_mtx_unlock(&p->lock);
	if (rc == XTC_E_ABORTED) __lockmgr_kill_deliver();
	return rc;
}

/*
 * Grant the waiters at the head of o's queue that no longer conflict
 * with the granted set.  Called with the partition lock held after a
 * release, and after a waiter leaves the queue ungranted (aborted or
 * timed out), since that can unblock the waiters behind it.  On return
 * no waiter is left that could be granted: a holder keeps out the first
 * live one.
 *
 * Buggify (lock.grant.skip_head): on a seeded coin, pass a waiter over so
 * that a later one is granted before it, a legal reordering (the manager
 * makes no strict-FIFO promise) that explores the pessimal wake order
 * where fairness/detector bugs hide.  A second walk then grants each one
 * passed over, unless a later one that was granted keeps it out.  A no-op
 * in production.
 */
static void
__promote_waiters_locked(xtc_lockmgr_t *m, struct lock_obj *o)
{
	struct lock_entry *w, *nw;
	int passed_over = 0, second = 0;

again:
	for (w = o->waiting; w != NULL; w = nw) {
		nw = w->next;
		/* An aborted waiter (a deadlock victim, a failchk'd or
		 * released locker) stays queued until its own fiber or thread
		 * runs and unlinks it from this list; granting it would hand
		 * the lock to a caller that returns XTC_E_DEADLK and never
		 * releases it.  Skip it: it blocks nothing behind it. */
		if (!XTC_DST_BUG(XTC_DST_BUG_ABORTGRANT) &&
		    atomic_load_explicit(&w->aborted, memory_order_acquire))
			continue;
		if (__has_conflict_granted(m, o, w->locker, w->mode)) break;
		if (!second && XTC_SIM_BUGGIFY("lock.grant.skip_head") &&
		    xtc_sim_buggify_fault(250)) {
			passed_over = 1;
			continue;
		}
		if (w->prev) w->prev->next = w->next;
		else         o->waiting    = w->next;
		if (w->next) w->next->prev = w->prev;
		else         o->waiting_tail = w->prev;
		w->prev = NULL;
		w->next = o->granted;
		if (o->granted) o->granted->prev = w;
		o->granted = w;
		w->granted = 1;
		__entry_wake(w);
	}
	if (passed_over && !second) {
		second = 1;
		goto again;
	}
}

static void
__release_entry_locked(xtc_lockmgr_t *m, struct lock_partition *p,
                       struct lock_obj *o, struct lock_entry *e)
{
	struct locker_rec *lr;

	if (e->granted) {
		atomic_fetch_sub_explicit(&m->n_held, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&m->n_releases, 1, memory_order_relaxed);
		(void)__xtc_mtx_lock(&m->locker_lock);
		lr = __locker_find(m, e->locker);
		(void)__xtc_mtx_unlock(&m->locker_lock);
		if (lr) {
			atomic_fetch_sub_explicit(&lr->n_held, 1,
			    memory_order_relaxed);
			if (__is_write_mode(e->mode))
				atomic_fetch_sub_explicit(&lr->n_write_held, 1,
				    memory_order_relaxed);
		}
		if (e->prev) e->prev->next = e->next;
		else         o->granted    = e->next;
		if (e->next) e->next->prev = e->prev;
	} else {
		atomic_fetch_sub_explicit(&m->n_waiting, 1,
		    memory_order_relaxed);
		if (e->prev) e->prev->next = e->next;
		else         o->waiting    = e->next;
		if (e->next) e->next->prev = e->prev;
		else         o->waiting_tail = e->prev;
	}
	__entry_release(m, e);

	__promote_waiters_locked(m, o);
	__obj_maybe_free(m, p, o);
}

/*
 * Take back a lock whose waiter has not run since it was granted: the
 * entry goes back to the queue as an aborted wait, which its owner then
 * unlinks and frees.  The lock is free at once, not when that owner runs.
 */
static void
__ungrant_locked(xtc_lockmgr_t *m, struct lock_obj *o, struct lock_entry *e)
{
	if (e->prev) e->prev->next = e->next;
	else         o->granted    = e->next;
	if (e->next) e->next->prev = e->prev;
	e->granted = 0;
	e->next = NULL;
	e->prev = o->waiting_tail;
	if (o->waiting_tail) o->waiting_tail->next = e;
	else                 o->waiting            = e;
	o->waiting_tail = e;
	atomic_store_explicit(&e->aborted, 1, memory_order_release);
	__entry_wake(e);
	__promote_waiters_locked(m, o);
}

/*
 * Abort every wait and release every lock of locker in partition p, whose
 * lock the caller holds.  Returns the number of locks released.
 */
static int
__drop_locker_locked(xtc_lockmgr_t *m, struct lock_partition *p,
                     xtc_locker_t locker)
{
	struct lock_obj *o, *no;
	struct lock_entry *e, *ne;
	int rel = 0;

	for (o = p->table; o != NULL; o = no) {
		no = o->next;
		/* The waits first.  That only sets the aborted flag and wakes;
		 * the last release below may free o. */
		for (e = o->waiting; e != NULL; e = e->next) {
			if (e->locker != locker) continue;
			atomic_store_explicit(&e->aborted, 1, memory_order_release);
			__entry_wake(e);
		}
		for (e = o->granted; e != NULL; e = ne) {
			ne = e->next;
			if (e->locker != locker) continue;
			if (e->owned || XTC_DST_BUG(XTC_DST_BUG_UNSEENGRANT)) {
				__release_entry_locked(m, p, o, e);
				rel++;
			} else {
				__ungrant_locked(m, o, e);
			}
		}
	}
	return rel;
}

int
xtc_lock_put(xtc_lockmgr_t *m, xtc_locker_t locker,
             const void *obj, size_t obj_size)
{
	uint32_t h;
	struct lock_partition *p;
	struct lock_obj *o;
	struct lock_entry *e;
	int rc = XTC_E_INVAL;

	if (m == NULL || obj == NULL || obj_size == 0) return XTC_E_INVAL;
	h = __hash(obj, obj_size);
	p = &m->parts[h % (uint32_t)m->n_parts];
	(void)__xtc_mtx_lock(&p->lock);
	o = __obj_lookup(p, obj, obj_size, h);
	if (o != NULL && (e = __find_owned(o, locker)) != NULL) {
		__release_entry_locked(m, p, o, e);
		rc = XTC_OK;
	}
	(void)__xtc_mtx_unlock(&p->lock);
	return rc;
}

int
xtc_lock_release_all(xtc_lockmgr_t *m, xtc_locker_t locker)
{
	int i, rel = 0;
	if (m == NULL) return XTC_E_INVAL;
	for (i = 0; i < m->n_parts; i++) {
		struct lock_partition *p = &m->parts[i];
		(void)__xtc_mtx_lock(&p->lock);
		rel += __drop_locker_locked(m, p, locker);
		(void)__xtc_mtx_unlock(&p->lock);
	}
	return rel;
}

/* Change the mode of a lock its locker owns, and the locker's count of
 * write locks with it. */
static void
__set_mode_locked(xtc_lockmgr_t *m, struct lock_entry *e,
    xtc_lock_mode_t mode)
{
	struct locker_rec *lr;
	int dw = __is_write_mode(mode) - __is_write_mode(e->mode);

	e->mode = mode;
	if (dw == 0)
		return;
	(void)__xtc_mtx_lock(&m->locker_lock);
	lr = __locker_find(m, e->locker);
	(void)__xtc_mtx_unlock(&m->locker_lock);
	if (lr != NULL)
		atomic_fetch_add_explicit(&lr->n_write_held, dw, memory_order_relaxed);
}

/*
 * An upgrade waited and was granted e, a second lock of its locker on o.
 * An upgrade does not add a lock, it changes the mode of one: raise the
 * lock it was called for, number id, and drop e.
 *
 * Another proc of the same locker may have put, upgraded, or converted
 * that lock during the wait.  When it is gone e stands in for it, and when
 * neither mode covers the other the locker needs both.
 */
static void
__upgrade_finish_locked(xtc_lockmgr_t *m, struct lock_partition *p,
    struct lock_obj *o, struct lock_entry *e, uint64_t id)
{
	struct lock_entry *held;

#if XTC_DST_BUG(XTC_DST_BUG_UPGRADE_DROPS_SECOND)
	int n = 0;

	(void)id;
	for (held = o->granted; held != NULL; held = held->next)
		if (held->locker == e->locker && held->owned && n++ == 1)
			break;
	if (held != NULL)
		__release_entry_locked(m, p, o, held);
	return;
#endif
	for (held = o->granted; held != NULL; held = held->next)
		if (held->id == id)
			break;
	if (held == NULL)
		return;
	if (__dominates(m, e->mode, held->mode))
		__set_mode_locked(m, held, e->mode);
	else if (!__dominates(m, held->mode, e->mode))
		return;
	__release_entry_locked(m, p, o, e);
}

int
xtc_lock_upgrade(xtc_lockmgr_t *m, xtc_locker_t locker,
                 const void *obj, size_t obj_size, xtc_lock_mode_t new_mode)
{
	uint32_t h;
	struct lock_partition *p;
	struct lock_obj *o;
	struct lock_entry *cur;
	int rc;

	if (m == NULL || obj == NULL || obj_size == 0) return XTC_E_INVAL;
	if (new_mode <= XTC_LOCK_NL || new_mode >= (xtc_lock_mode_t)m->n_modes)
		return XTC_E_INVAL;
	h = __hash(obj, obj_size);
	p = &m->parts[h % (uint32_t)m->n_parts];
	(void)__xtc_mtx_lock(&p->lock);
	o = __obj_lookup(p, obj, obj_size, h);
	if (o == NULL) {
		(void)__xtc_mtx_unlock(&p->lock);
		return XTC_E_INVAL;
	}
	cur = __find_owned(o, locker);
	if (cur == NULL) {
		(void)__xtc_mtx_unlock(&p->lock);
		return XTC_E_INVAL;
	}
	if (new_mode == cur->mode || !__dominates(m, new_mode, cur->mode)) {
		(void)__xtc_mtx_unlock(&p->lock);
		return XTC_E_INVAL;     /* not an upgrade (by the matrix) */
	}
	/* Check conflicts excluding self. */
	if (__has_conflict_granted(m, o, locker, new_mode)) {
		/*
		 * Must wait.  The API has no timeout argument (frozen ABI), so
		 * the wait is bounded by the locker's deadline
		 * (xtc_lockmgr_id_set_timeout): past it -> XTC_E_AGAIN at
		 * once; none -> wait until granted or chosen as a deadlock
		 * victim.  Before 1.50 this always waited forever, ignoring
		 * the deadline.
		 */
		struct locker_rec *lr;
		struct lock_entry *e = NULL;
		uint64_t id = cur->id;
		int64_t bound = -1;
		(void)__xtc_mtx_lock(&m->locker_lock);
		lr = __locker_find(m, locker);
		if (lr != NULL && lr->deadline_ns >= 0) {
			int64_t now = __lockmgr_now_ns();
			bound = (lr->deadline_ns > now) ? lr->deadline_ns - now : 0;
		}
		(void)__xtc_mtx_unlock(&m->locker_lock);
		rc = __do_acquire_locked(m, p, o, locker, new_mode, bound, &e);
		if (rc == XTC_OK && e != NULL)
			__upgrade_finish_locked(m, p, o, e, id);
		(void)__xtc_mtx_unlock(&p->lock);
		if (rc == XTC_E_ABORTED) __lockmgr_kill_deliver();
		return rc;
	}
	/* In-place upgrade. */
	__set_mode_locked(m, cur, new_mode);
	(void)__xtc_mtx_unlock(&p->lock);
	return XTC_OK;
}

int
xtc_lock_downgrade(xtc_lockmgr_t *m, xtc_locker_t locker,
                   const void *obj, size_t obj_size, xtc_lock_mode_t new_mode)
{
	uint32_t h;
	struct lock_partition *p;
	struct lock_obj *o;
	struct lock_entry *cur;
	struct locker_rec *lr;

	if (m == NULL || obj == NULL || obj_size == 0) return XTC_E_INVAL;
	if (new_mode < XTC_LOCK_NL || new_mode >= (xtc_lock_mode_t)m->n_modes)
		return XTC_E_INVAL;
	h = __hash(obj, obj_size);
	p = &m->parts[h % (uint32_t)m->n_parts];
	(void)__xtc_mtx_lock(&p->lock);
	o = __obj_lookup(p, obj, obj_size, h);
	if (o == NULL) { (void)__xtc_mtx_unlock(&p->lock); return XTC_E_INVAL; }
	cur = __find_owned(o, locker);
	if (cur == NULL) { (void)__xtc_mtx_unlock(&p->lock); return XTC_E_INVAL; }
	if (!__dominates(m, cur->mode, new_mode)) {
		/* Not a downgrade by the matrix: new_mode would exclude
		 * something cur->mode does not (before 1.50 an enum-order
		 * check refused IX -> IS and allowed IX -> S). */
		(void)__xtc_mtx_unlock(&p->lock);
		return XTC_E_INVAL;
	}

	(void)__xtc_mtx_lock(&m->locker_lock);
	lr = __locker_find(m, locker);
	(void)__xtc_mtx_unlock(&m->locker_lock);
	if (lr && __is_write_mode(cur->mode) && !__is_write_mode(new_mode))
		atomic_fetch_sub_explicit(&lr->n_write_held, 1,
		    memory_order_relaxed);

	cur->mode = new_mode;
	/* Promote head-of-line waiters now that we hold a weaker mode. */
	__promote_waiters_locked(m, o);
	(void)__xtc_mtx_unlock(&p->lock);
	return XTC_OK;
}

/* ----- lock_vec compound ------------------------------------ */

/* Snapshot what `locker` holds on obj: the number of granted entries
 * and the mode of the NEWEST one (the head-most match, which is the one
 * xtc_lock_put / xtc_lock_downgrade act on).  NL / 0 if none. */
static void
__held_snapshot(xtc_lockmgr_t *m, xtc_locker_t locker, const void *obj,
                size_t obj_size, int *out_n, xtc_lock_mode_t *out_mode)
{
	uint32_t h = __hash(obj, obj_size);
	struct lock_partition *p = &m->parts[h % (uint32_t)m->n_parts];
	struct lock_obj *o;
	struct lock_entry *e;
	int n = 0;
	xtc_lock_mode_t mode = XTC_LOCK_NL;

	(void)__xtc_mtx_lock(&p->lock);
	o = __obj_lookup(p, obj, obj_size, h);
	for (e = (o != NULL) ? o->granted : NULL; e != NULL; e = e->next) {
		if (e->locker != locker || !e->owned) continue;
		if (n++ == 0) mode = e->mode;
	}
	(void)__xtc_mtx_unlock(&p->lock);
	*out_n = n;
	*out_mode = mode;
}

/* What one GET in a vec changed, so a failure can undo it. */
struct vec_undo {
	int             n_before;     /* entries held before the GET */
	xtc_lock_mode_t mode_before;  /* newest entry's mode before */
};

int
xtc_lock_vec(xtc_lockmgr_t *m, xtc_locker_t locker,
             xtc_lock_req_t *reqs, int n_reqs, int *out_executed)
{
	struct vec_undo *undo = NULL;
	int i, executed = 0, keep = 0, rc = XTC_OK;
	if (m == NULL || reqs == NULL || n_reqs <= 0) return XTC_E_INVAL;

	/* Validate every op BEFORE executing any, so a malformed request
	 * late in the vector cannot leave the earlier ones applied. */
	for (i = 0; i < n_reqs; i++) {
		const xtc_lock_req_t *r = &reqs[i];
		if (r->op == XTC_LOCK_OP_PUT_ALL) continue;
		if (r->op != XTC_LOCK_OP_GET && r->op != XTC_LOCK_OP_PUT &&
		    r->op != XTC_LOCK_OP_UPGRADE &&
		    r->op != XTC_LOCK_OP_DOWNGRADE)
			goto invalid;
		if (r->obj == NULL || r->obj_size == 0) goto invalid;
		if (r->op == XTC_LOCK_OP_GET &&
		    (r->mode <= XTC_LOCK_NL || r->mode == XTC_LOCK_WAIT ||
		     r->mode >= (xtc_lock_mode_t)m->n_modes))
			goto invalid;
	}
	if (__os_calloc((size_t)n_reqs, sizeof *undo, (void **)&undo) != XTC_OK) {
		if (out_executed) *out_executed = 0;
		return XTC_E_NOMEM;
	}

	for (i = 0; i < n_reqs; i++) {
		xtc_lock_req_t *r = &reqs[i];
		switch (r->op) {
		case XTC_LOCK_OP_GET:
			__held_snapshot(m, locker, r->obj, r->obj_size,
			    &undo[i].n_before, &undo[i].mode_before);
			rc = xtc_lock_get(m, locker, r->obj, r->obj_size,
			    r->mode, r->timeout_ns);
			break;
		case XTC_LOCK_OP_PUT:
			rc = xtc_lock_put(m, locker, r->obj, r->obj_size);
			break;
		case XTC_LOCK_OP_PUT_ALL:
			(void)xtc_lock_release_all(m, locker);
			rc = XTC_OK;
			break;
		case XTC_LOCK_OP_UPGRADE:
			rc = xtc_lock_upgrade(m, locker, r->obj, r->obj_size,
			    r->mode);
			break;
		case XTC_LOCK_OP_DOWNGRADE:
			rc = xtc_lock_downgrade(m, locker, r->obj, r->obj_size,
			    r->mode);
			break;
		default:
			rc = XTC_E_INVAL;     /* unreachable: validated */
			break;
		}
		if (rc != XTC_OK) break;
		executed++;
		/* A PUT / PUT_ALL / UPGRADE / DOWNGRADE cannot be undone (a
		 * released lock may already be granted to someone else), and
		 * it may act on a lock an earlier GET here took -- so it is a
		 * rollback barrier: everything up to and including it stays. */
		if (r->op != XTC_LOCK_OP_GET) keep = executed;
	}

	/* ROLLBACK: on failure, undo the GETs after the last barrier, newest
	 * first, so a GET-only vector is all-or-none.  A GET either created
	 * a new entry (release it: xtc_lock_put drops the newest match, which
	 * is the one just made) or raised the mode of an entry this locker
	 * already held (downgrade it back).  rc of the undo is ignored: a
	 * deadlock victim has already had every lock released for it. */
	if (rc != XTC_OK) {
		for (i = executed - 1; i >= keep; i--) {
			xtc_lock_req_t *r = &reqs[i];
			int n_now;
			xtc_lock_mode_t mode_now;
			__held_snapshot(m, locker, r->obj, r->obj_size, &n_now,
			    &mode_now);
			if (n_now > undo[i].n_before)
				(void)xtc_lock_put(m, locker, r->obj,
				    r->obj_size);
			else if (n_now > 0 && mode_now != undo[i].mode_before)
				(void)xtc_lock_downgrade(m, locker, r->obj,
				    r->obj_size, undo[i].mode_before);
		}
		executed = keep;
	}
	__os_free(undo);
	if (out_executed) *out_executed = executed;
	return rc;

invalid:
	if (out_executed) *out_executed = 0;
	return XTC_E_INVAL;
}

/* ----- failchk ---------------------------------------------- */

int
xtc_lockmgr_failchk(xtc_lockmgr_t *m, xtc_locker_t locker)
{
	struct locker_rec *r;
	if (m == NULL) return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&m->locker_lock);
	r = __locker_find(m, locker);
	if (r) atomic_store_explicit(&r->failed, 1, memory_order_release);
	(void)__xtc_mtx_unlock(&m->locker_lock);
	if (r) {
		(void)xtc_lock_release_all(m, locker);
		return XTC_OK;
	}
	return XTC_E_INVAL;
}

/* ----- deadlock detection ---------------------------------- */

/*
 * A pass holds every partition lock, so the queues stand still, and looks
 * for a cycle among the waits.  A wait w cannot end before
 *   - each locker that holds a lock w conflicts with has released it,
 *     which it does not do while it is itself waiting: w leads to every
 *     wait of that locker; and
 *   - every waiter ahead of w that a holder keeps out has left the queue,
 *     since a release grants from the head and stops at the first waiter
 *     it cannot grant: w leads to the nearest of those, which leads to
 *     the one before it.  A waiter ahead that no holder keeps out waits
 *     for the same ones as w, and aborting it would not help w.
 *
 * Cycles of the first kind alone are broken before the others are looked
 * for.  Otherwise a locker queued between two that deadlock over the locks
 * they hold would be a candidate, and aborting it would not help them.
 *
 * The search is depth-first and keeps its path and its place in each wait
 * in the entries themselves.  So it needs no memory, which could run out,
 * and no recursion: a pass can run on a fiber's stack, over any number of
 * waits.
 */
enum { DD_NEW = 0, DD_PATH, DD_DONE };

static unsigned
__dd_bucket(xtc_locker_t id)
{
	return (unsigned)(id % DD_BUCKETS);
}

/* File o's waits that have not been aborted in m->dd_waits. */
static void
__dd_collect_obj(xtc_lockmgr_t *m, struct lock_obj *o)
{
	struct lock_entry *w, *ahead = NULL;
	unsigned b;

	for (w = o->waiting; w != NULL; w = w->next) {
		if (atomic_load_explicit(&w->aborted, memory_order_acquire))
			continue;
		b = __dd_bucket(w->locker);
		w->dd_chain = m->dd_waits[b];
		m->dd_waits[b] = w;
		w->dd_ahead = ahead;
		if (__has_conflict_granted(m, o, w->locker, w->mode))
			ahead = w;
	}
}

static void
__dd_collect(xtc_lockmgr_t *m)
{
	struct lock_obj *o;
	int i;

	memset(m->dd_waits, 0, sizeof m->dd_waits);
	for (i = 0; i < m->n_parts; i++)
		for (o = m->parts[i].table; o != NULL; o = o->next)
			__dd_collect_obj(m, o);
}

/* Mark every wait unseen, for a new search. */
static void
__dd_reset(xtc_lockmgr_t *m)
{
	struct lock_entry *w;
	int b;

	for (b = 0; b < DD_BUCKETS; b++)
		for (w = m->dd_waits[b]; w != NULL; w = w->dd_chain)
			w->dd_state = DD_NEW;
}

/* Put w on the search's path, after parent (NULL: w starts it). */
static void
__dd_enter(struct lock_entry *w, struct lock_entry *parent)
{
	w->dd_state = DD_PATH;
	w->dd_parent = parent;
	w->dd_holder = w->obj->granted;
	w->dd_wait = NULL;
	w->dd_queued = 0;
}

/*
 * The next wait that w leads to, or NULL when there are no more.  The
 * wait it is queued behind comes last, and only with queue set.
 */
static struct lock_entry *
__dd_next(xtc_lockmgr_t *m, struct lock_entry *w, int queue)
{
	struct lock_entry *g, *n;

	while ((g = w->dd_holder) != NULL) {
		if (g->locker != w->locker && __conflicts(m, g->mode, w->mode)) {
			n = w->dd_wait != NULL ? w->dd_wait->dd_chain :
			    m->dd_waits[__dd_bucket(g->locker)];
			while (n != NULL && n->locker != g->locker)
				n = n->dd_chain;
			if (n != NULL) {
				w->dd_wait = n;
				return n;
			}
		}
		w->dd_wait = NULL;
		w->dd_holder = g->next;
	}
	if (!queue || w->dd_queued)
		return NULL;
	w->dd_queued = 1;
	return w->dd_ahead;
}

/*
 * Search from start for a cycle.  Returns the last wait of the cycle and
 * sets *first to the wait it leads back to: the cycle is the path from the
 * one to the other through dd_parent.  NULL if there is none.
 */
static struct lock_entry *
__dd_search(xtc_lockmgr_t *m, struct lock_entry *start, int queue,
    struct lock_entry **first)
{
	struct lock_entry *w = start, *n;

	__dd_enter(start, NULL);
	while (w != NULL) {
		n = __dd_next(m, w, queue);
		if (n == NULL) {
			w->dd_state = DD_DONE;
			w = w->dd_parent;
		} else if (n->dd_state == DD_NEW) {
			__dd_enter(n, w);
			w = n;
		} else if (n->dd_state == DD_PATH) {
			*first = n;
			return w;
		}
	}
	return NULL;
}

/* Score a locker for victim selection.  Higher = more likely victim.
 * lr is NULL for a locker the manager does not know. */
static int64_t
__dd_score(xtc_lockmgr_t *m, const struct locker_rec *lr)
{
	int held = 0, write_held = 0;
	int64_t ctime = 0;

	if (lr != NULL) {
		ctime = lr->ctime_ns;
		held = atomic_load_explicit(&lr->n_held, memory_order_relaxed);
		write_held =
		    atomic_load_explicit(&lr->n_write_held, memory_order_relaxed);
	}
	switch (m->opts.victim) {
	case XTC_LOCK_VICTIM_OLDEST:    return -ctime;
	case XTC_LOCK_VICTIM_YOUNGEST:  return  ctime;
	case XTC_LOCK_VICTIM_MIN_LOCKS: return -held;
	case XTC_LOCK_VICTIM_MAX_LOCKS: return  held;
	case XTC_LOCK_VICTIM_MIN_WRITE: return -write_held;
	case XTC_LOCK_VICTIM_MAX_WRITE: return  write_held;
	case XTC_LOCK_VICTIM_RANDOM:
	case XTC_LOCK_VICTIM_DEFAULT:
	default:
		/* Seeded under sim so the deadlock-victim choice replays. */
		if (__xtc_sim_active())
			return (int)(__xtc_sim_rng(XTC_SIM_RNG_LOCKVIC) & 0x7fffffff);
		return rand();
	}
}

/*
 * Ask opts.victim_pick_fn.  It gets locker IDs (the user-visible
 * identifier), so it can decide in stable terms.  Returns 0 and the
 * victim, or -1 on a bad pick or when memory ran out.
 */
static int
__dd_pick_custom(xtc_lockmgr_t *m, struct lock_entry *last,
    struct lock_entry *first, xtc_locker_t *victim)
{
	struct lock_entry *w;
	uint64_t *cand = NULL;
	int n = 1, pick;

	for (w = last; w != first; w = w->dd_parent)
		n++;
	if (__os_calloc((size_t)n, sizeof *cand, (void **)&cand) != XTC_OK)
		return -1;
	n = 0;
	for (w = last; w != first; w = w->dd_parent)
		cand[n++] = w->locker;
	cand[n++] = first->locker;
	pick = m->opts.victim_pick_fn(cand, n, m->opts.victim_pick_user);
	if (pick >= 0 && pick < n)
		*victim = cand[pick];
	__os_free(cand);
	return pick >= 0 && pick < n ? 0 : -1;
}

/* Choose the victim among the lockers of the cycle from last to first. */
static xtc_locker_t
__dd_pick_victim(xtc_lockmgr_t *m, struct lock_entry *last,
    struct lock_entry *first)
{
	struct lock_entry *w;
	xtc_locker_t victim = last->locker;
	int64_t score, best = INT64_MIN;

	if (m->opts.victim == XTC_LOCK_VICTIM_CUSTOM &&
	    m->opts.victim_pick_fn != NULL &&
	    __dd_pick_custom(m, last, first, &victim) == 0)
		return victim;

	(void)__xtc_mtx_lock(&m->locker_lock);
	for (w = last; w != NULL; w = w->dd_parent) {
		score = __dd_score(m, __locker_find(m, w->locker));
		if (score > best) {
			best = score;
			victim = w->locker;
		}
		if (w == first && !XTC_DST_BUG(XTC_DST_BUG_VICTIM_PASTCYCLE))
			break;
	}
	(void)__xtc_mtx_unlock(&m->locker_lock);
	return victim;
}

/* 1 if the locker's deadline (xtc_lockmgr_id_set_timeout) has passed. */
static int
__dd_expired(xtc_lockmgr_t *m, xtc_locker_t id, int64_t now)
{
	const struct locker_rec *lr;
	int expired;

	(void)__xtc_mtx_lock(&m->locker_lock);
	lr = __locker_find(m, id);
	expired = lr != NULL && lr->deadline_ns > 0 && now > lr->deadline_ns;
	(void)__xtc_mtx_unlock(&m->locker_lock);
	return expired;
}

/* Put w on the path of a search for expired waits, as number low. */
static void
__dd_enter_low(struct lock_entry *w, struct lock_entry *parent, uint32_t low)
{
	__dd_enter(w, parent);
	w->dd_low = low;
	w->dd_root = 1;
}

/* w leads to n: take n's number if it is lower. */
static void
__dd_take_low(struct lock_entry *w, const struct lock_entry *n)
{
	if (n->dd_low < w->dd_low) {
		w->dd_low = n->dd_low;
		w->dd_root = 0;
	}
}

/*
 * w leads nowhere else.  If it can reach a wait seen before it, set it
 * aside on *aside, linked through dd_parent, which its caller has read.
 * Otherwise w and the waits set aside since it was entered are all those
 * that lead to each other, and if there is more than one, each is on a
 * cycle: return one whose locker has expired, or NULL.
 */
static struct lock_entry *
__dd_leave_low(xtc_lockmgr_t *m, struct lock_entry *w,
    struct lock_entry **aside, int64_t now)
{
	struct lock_entry *n, *hit = NULL;

	if (!w->dd_root) {
		w->dd_parent = *aside;
		*aside = w;
		return NULL;
	}
	for (n = *aside; n != NULL && n->dd_low >= w->dd_low;
	     n = n->dd_parent) {
		if (hit == NULL && __dd_expired(m, n->locker, now))
			hit = n;
		n->dd_low = UINT32_MAX;
	}
	if (n != *aside && hit == NULL && __dd_expired(m, w->locker, now))
		hit = w;
	*aside = n;
	w->dd_low = UINT32_MAX;
	return hit;
}

/*
 * Search from start for a wait that is on a cycle and whose locker has
 * expired, or NULL.  It visits each wait once, however many are expired:
 * Pearce's form of Tarjan's algorithm for strongly connected components,
 * where a wait carries one number, the lowest of any wait it was found to
 * reach, and UINT32_MAX once its component is known.
 */
static struct lock_entry *
__dd_search_expired(xtc_lockmgr_t *m, struct lock_entry *start, int queue,
    int64_t now)
{
	struct lock_entry *w = start, *n, *parent, *aside = NULL, *hit;
	uint32_t next = 1;

	__dd_enter_low(start, NULL, next++);
	while (w != NULL) {
		n = __dd_next(m, w, queue);
		if (n != NULL && n->dd_state == DD_NEW) {
			__dd_enter_low(n, w, next++);
			w = n;
		} else if (n != NULL) {
			__dd_take_low(w, n);
		} else {
			parent = w->dd_parent;
			hit = __dd_leave_low(m, w, &aside, now);
			if (hit != NULL)
				return hit;
			if (parent != NULL)
				__dd_take_low(parent, w);
			w = parent;
		}
	}
	return NULL;
}

/*
 * Find a cycle and the locker to abort for it.  0 if there is no cycle,
 * or, under XTC_LOCK_VICTIM_EXPIRE, none with an expired locker on it.
 */
static int
__dd_find_victim(xtc_lockmgr_t *m, int queue, xtc_locker_t *victim)
{
	struct lock_entry *w, *last, *first;
	int expire = m->opts.victim == XTC_LOCK_VICTIM_EXPIRE;
	int64_t now = expire ? __lockmgr_now_ns() : 0;
	int b;

	__dd_reset(m);
	for (b = 0; b < DD_BUCKETS; b++)
		for (w = m->dd_waits[b]; w != NULL; w = w->dd_chain) {
			if (w->dd_state != DD_NEW)
				continue;
			if (expire) {
				last = __dd_search_expired(m, w, queue, now);
				if (last != NULL) {
					*victim = last->locker;
					return 1;
				}
				continue;
			}
			last = __dd_search(m, w, queue, &first);
			if (last != NULL) {
				*victim = __dd_pick_victim(m, last, first);
				return 1;
			}
		}
	return 0;
}

int
xtc_lockmgr_check_deadlocks(xtc_lockmgr_t *m, int *n_aborted)
{
	xtc_locker_t victim;
	int i, n_killed = 0;

	if (m == NULL) return XTC_E_INVAL;
	for (i = 0; i < m->n_parts; i++)
		(void)__xtc_mtx_lock(&m->parts[i].lock);

	/* Each round aborts one locker's waits, so this ends. */
	for (;;) {
		__dd_collect(m);
		if (!__dd_find_victim(m, 0, &victim) &&
		    (XTC_DST_BUG(XTC_DST_BUG_NOQUEUEEDGE) ||
		        !__dd_find_victim(m, 1, &victim)))
			break;
		for (i = 0; i < m->n_parts; i++)
			(void)__drop_locker_locked(m, &m->parts[i], victim);
		n_killed++;
		atomic_fetch_add_explicit(&m->n_deadlocks_found, 1,
		    memory_order_relaxed);
	}

	for (i = m->n_parts - 1; i >= 0; i--)
		(void)__xtc_mtx_unlock(&m->parts[i].lock);
	if (n_aborted) *n_aborted = n_killed;
	return XTC_OK;
}

/* ----- detector thread ------------------------------------ */

static void *
__detector_thread(void *arg)
{
	xtc_lockmgr_t *m = arg;
	int64_t  iv = m->opts.detect_interval_ns;

	/*
	 * This thread runs the caller's victim_pick_fn.  In the DEFAULT
	 * detect mode (XTC_LOCK_DETECT_PERIODIC) it is itself the caller of
	 * xtc_lockmgr_check_deadlocks, so a picker supplied through
	 * opts.victim_pick_fn runs here, with every signal blocked by
	 * __os_pthread_create_masked -- and a fault in it would be
	 * force-delivered with the default action, past the crash handler.
	 * 0: no SIGVTALRM, as this thread runs no fiber.
	 */
	__os_thread_open_fault_signals(0);
	while (!atomic_load_explicit(&m->detector_stop, memory_order_acquire)) {
		(void)__os_sleep_ns(iv);   /* portable; Windows uses Sleep() */
		(void)xtc_lockmgr_check_deadlocks(m, NULL);
	}
	return NULL;
}

/* ----- stats ---------------------------------------------- */

int
xtc_lockmgr_stat(const xtc_lockmgr_t *m, xtc_lockmgr_stat_t *out)
{
	xtc_lockmgr_t *mm = (xtc_lockmgr_t *)m;
	if (m == NULL || out == NULL) return XTC_E_INVAL;
	out->n_held    = atomic_load_explicit(&mm->n_held,    memory_order_relaxed);
	out->n_waiting = atomic_load_explicit(&mm->n_waiting, memory_order_relaxed);
	out->n_objects = atomic_load_explicit(&mm->n_objects, memory_order_relaxed);
	out->n_lockers = atomic_load_explicit(&mm->n_lockers, memory_order_relaxed);
	out->n_acquires = atomic_load_explicit(&mm->n_acquires,
	    memory_order_relaxed);
	out->n_releases = atomic_load_explicit(&mm->n_releases,
	    memory_order_relaxed);
	out->n_deadlocks_found = atomic_load_explicit(&mm->n_deadlocks_found,
	    memory_order_relaxed);
	out->n_timeouts = atomic_load_explicit(&mm->n_timeouts,
	    memory_order_relaxed);
	return XTC_OK;
}

int xtc_lockmgr_n_held(const xtc_lockmgr_t *m) {
	return m ? atomic_load_explicit(&((xtc_lockmgr_t *)m)->n_held,
	    memory_order_relaxed) : 0;
}
int xtc_lockmgr_n_waiting(const xtc_lockmgr_t *m) {
	return m ? atomic_load_explicit(&((xtc_lockmgr_t *)m)->n_waiting,
	    memory_order_relaxed) : 0;
}
