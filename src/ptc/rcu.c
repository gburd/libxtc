/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/rcu.c
 *	Epoch-based reclamation, single-global-epoch flavour.
 *
 *	Per-thread state ('struct rcu_tls') tracks the epoch we
 *	last entered a read-side at, plus a nesting count.  At
 *	read_lock time we publish the global epoch into the slot;
 *	at read_unlock time we clear it.  A writer calling
 *	synchronize advances the epoch and waits until every
 *	thread is either at the new epoch or has no active read.
 *
 *	Retired objects sit on a 4-bucket ring keyed on epoch % 4,
 *	each record stamped with its epoch.  A record retired in
 *	epoch E is freed by the synchronize that takes the epoch to
 *	E+2 or later (one full grace period of buffer ahead); see
 *	xtc_rcu_synchronize for why the stamp, not the bucket, decides.
 *
 *	Fibers: many fibers share one OS thread, and a fiber may yield,
 *	park or migrate to another loop's thread inside a read-side, so
 *	a fiber cannot use the thread's __rcu_self slot: overlapping
 *	read-sides would corrupt each other's active_epoch, and a fiber
 *	that unlocks on another thread would unbalance both threads'
 *	slots.  So when running INSIDE a fiber (__xtc_current_task() !=
 *	NULL) the reader slot is keyed on the CURRENT TASK (each fiber
 *	gets its own struct rcu_tls, still registered into the same
 *	global registry synchronize scans), and synchronize's drain
 *	loop yields to the loop (xtc_yield) instead of sched_yield so
 *	reader fibers actually run and drain, in every build and under
 *	the simulator alike.  The task caches its slot (task->rcu_slot),
 *	so only a fiber's first read-side takes __rcu.lock; later ones
 *	cost one out-of-line load more than a thread's.  Off a fiber
 *	(OS threads, the blocking pool) the path is __rcu_self +
 *	sched_yield.
 */

#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_rcu.h"
#include "xtc_slab.h"
#include "xtc_async.h"     /* xtc_yield (DST drain) */
#include "xtc_proc.h"      /* __xtc_proc_ctx_save/restore */
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore (internal) */
#include "coro_int.h"      /* __xtc_current_task */
#include "loop_int.h"      /* struct xtc_task: rcu_slot / rcu_gen */
#include "xtc_dst_inject.h"
#include "xtc_inject.h" /* rcu.slot_oom / rcu.retire_oom (DST) */
#include "xtc_tail.h"   /* XTC_TAIL_LIFECYCLE_DROP */
#include "tail_int.h"   /* __xtc_tail_emit */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>

#define XTC_RCU_NBUCKETS  4

struct rcu_tls {
	_Atomic uint64_t  active_epoch;   /* 0 = not in a read-side */
	int               nest;
	struct rcu_tls   *next;           /* registered list (synchronize scans) */
	/*
	 * Owning fiber for slots keyed on a task.  NULL for
	 * the OS-thread slot pointed at by __rcu_self.  Also used as the
	 * hash-table key so read_lock can find "my" slot again and so a
	 * recycled task pointer reuses its slot (keeps the fiber-slot
	 * table bounded to peak concurrent fibers, not total spawned).
	 */
	xtc_task_t       *owner;
	struct rcu_tls   *tbl_next;       /* fiber-slot hash bucket chain */
	int heap;                         /* from the heap, not the slab */
};

struct retired {
	void              *p;
	xtc_rcu_free_fn    fn;
	struct retired    *next;
	uint64_t epoch; /* the global epoch it was retired in */
	int heap; /* from the heap, not the slab */
};

struct rcu_state {
	_Atomic uint64_t   epoch;
	pthread_mutex_t    lock;          /* guards: registry list, buckets */
	struct rcu_tls    *registry;
	struct retired    *buckets[XTC_RCU_NBUCKETS];
	int                inited;
};

/*
 * The epoch starts at 1, never 0: a reader publishes the current epoch
 * into its active_epoch and 0 there means "not in a read side", so a
 * reader entering at epoch 0 was invisible to synchronize and could have
 * its object freed under it.  xtc_rcu_fini resets to the same start.
 */
#define XTC_RCU_EPOCH_START 1

static struct rcu_state __rcu = { XTC_RCU_EPOCH_START,
    PTHREAD_MUTEX_INITIALIZER, NULL, {0}, 0 };
/*
 * This thread's reader slot and the __rcu_gen it was registered in, in
 * one thread-local so the read-side fast path reaches one TLS block.
 * xtc_rcu_fini frees every slot but can clear only its caller's
 * pointer; another thread learns its slot is gone from the generation.
 */
struct rcu_self {
	struct rcu_tls *slot;
	uint32_t gen;
	int noslot; /* nesting of read-sides entered without a slot */
};
static XTC_THREAD_LOCAL struct rcu_self __rcu_self;

/*
 * The registry's generation.  xtc_rcu_fini frees every registered slot
 * and bumps this, so a slot pointer cached by a fiber (task->rcu_slot)
 * or by another thread (__rcu_self) that is older than the current
 * generation names freed memory and is looked up again.  Starts at 1 so
 * a zeroed task or thread (generation 0) never matches.  Written under
 * __rcu.lock; read with acquire, so a reader that sees the new value
 * also sees the emptied table.
 */
static _Atomic uint32_t __rcu_gen = 1;

/*
 * Read-sides entered with no reader slot (both the slab and the heap
 * failed), in every thread and fiber.  synchronize waits while it is
 * nonzero: such a reader has no epoch to compare, so it holds off every
 * grace period until it leaves.  Each context counts its own nesting
 * (rcu_self.noslot, task->rcu_noslot) and keeps using the count until
 * its outermost read-side ends, so a nested read_lock never mixes the
 * two kinds of bracket.
 */
static _Atomic int __rcu_noslot;

/* Retirements that could not be recorded, and so were leaked. */
static _Atomic uint64_t __rcu_leaked;

/*
 * Fiber reader slots.  All fibers of a loop share one OS thread, hence
 * one __rcu_self slot -- fiber A's read_lock (which publishes the
 * global epoch into active_epoch) would collide with fiber B's,
 * corrupting the per-reader epoch that synchronize() scans, and a
 * fiber that migrates inside a read-side would unlock another thread's
 * slot.  So when running INSIDE a fiber (__xtc_current_task() != NULL)
 * the reader slot is keyed on the CURRENT TASK instead of the thread:
 * each fiber gets its own struct rcu_tls.  That slot still registers
 * into the SAME global __rcu.registry, so nothing in synchronize's
 * scan changes -- only WHERE "my slot" pointer lives.
 *
 * Off a fiber (OS threads, the blocking pool) the path is __rcu_self,
 * sched_yield().
 *
 * The fiber slots are held in a tiny open-chained hash table keyed on
 * the xtc_task_t pointer, guarded by __rcu.lock (same lock that
 * guards the registry).  A slot is created on the fiber's first
 * read_lock and REUSED if the same task pointer reappears (the loop
 * recycles task structs, so the live-pointer set -- and thus this
 * table -- stays bounded by peak concurrent fibers, not total
 * spawned).  A leftover slot from an exited fiber is always at
 * active_epoch==0 (read_unlock cleared it), so it never blocks
 * reclamation; all slots are freed at xtc_rcu_fini.  The table is
 * the slow path: a task caches the slot it found (task->rcu_slot, see
 * __rcu_reader_slot), so a fiber looks it up once.
 */
#define XTC_RCU_FTBL_SIZE 64
static struct rcu_tls *__rcu_ftbl[XTC_RCU_FTBL_SIZE];  /* guarded by __rcu.lock */

static size_t
__rcu_ftbl_hash(const xtc_task_t *t)
{
	uintptr_t x = (uintptr_t)t;
	x ^= x >> 16;
	return (size_t)(x % XTC_RCU_FTBL_SIZE);
}

/* M11.5b: pools for rcu_tls registry entries and retired records.
 * These are published exactly once under __rcu_slab_init_lock; they are
 * _Atomic so the double-checked fast path in __rcu_slabs_ensure (and
 * every other reader below) loads them race-free with acquire ordering
 * rather than a plain read that TSan (correctly) flags as a data race
 * against the release store under the lock. */
static _Atomic(xtc_slab_t *) __rcu_tls_slab     = NULL;
static _Atomic(xtc_slab_t *) __rcu_retired_slab = NULL;
static pthread_mutex_t __rcu_slab_init_lock = PTHREAD_MUTEX_INITIALIZER;

static void
__rcu_slabs_ensure(void)
{
	if (atomic_load_explicit(&__rcu_tls_slab, memory_order_acquire) != NULL &&
	    atomic_load_explicit(&__rcu_retired_slab, memory_order_acquire) != NULL)
		return;
	(void)__xtc_mtx_lock(&__rcu_slab_init_lock);
	__os_alloc_unowned_enter();     /* process-wide caches */
	if (atomic_load_explicit(&__rcu_tls_slab, memory_order_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_DEFAULT;
		xtc_slab_t *sl = NULL;
		o.name = "rcu.tls"; o.obj_size = sizeof(struct rcu_tls);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			atomic_store_explicit(&__rcu_tls_slab, sl,
			    memory_order_release);
	}
	if (atomic_load_explicit(&__rcu_retired_slab, memory_order_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_DEFAULT;
		xtc_slab_t *sl = NULL;
		o.name = "rcu.retired"; o.obj_size = sizeof(struct retired);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			atomic_store_explicit(&__rcu_retired_slab, sl,
			    memory_order_release);
	}
	__os_alloc_unowned_leave();
	(void)__xtc_mtx_unlock(&__rcu_slab_init_lock);
}

/* The two record slabs (NULL until created, or if creation failed). */
static xtc_slab_t *
__rcu_tls(void)
{
	return atomic_load_explicit(&__rcu_tls_slab, memory_order_seq_cst);
}

static xtc_slab_t *
__rcu_ret(void)
{
	return atomic_load_explicit(&__rcu_retired_slab, memory_order_seq_cst);
}

/*
 * A zeroed RCU record (a reader slot or a retirement) from `slab`, or
 * from the heap when the slab is missing or empty.  A record that
 * cannot be had is a reader synchronize cannot see, or an object that
 * must be freed under its readers, so the slab is only the fast path.
 * *heap says where it came from, for __rcu_rec_free.  NULL only when
 * the heap fails too, or when a test armed the injection point
 * `oom_point` (test_sim_rcu runs out of memory that way: an allocator
 * that failed would fail the simulator too).
 */
static void *
__rcu_rec_alloc(xtc_slab_t *slab, size_t sz, const char *oom_point, int *heap)
{
	void *r = NULL;

	if (xtc_inject_check(oom_point))
		return NULL;
	if (slab != NULL)
		r = xtc_slab_alloc(slab);
	*heap = (r == NULL);
	if (r == NULL && __os_malloc(sz, &r) != XTC_OK)
		return NULL;
	memset(r, 0, sz);
	return r;
}

static void
__rcu_rec_free(xtc_slab_t *slab, void *r, int heap)
{
	if (heap)
		__os_free(r);
	else
		xtc_slab_free(slab, r);
}

/* Out of line and cold: the slow paths of a read-side, kept out of
 * the inlined fast path. */
#if defined(_MSC_VER)
#define RCU_SLOW __declspec(noinline)
#else
#define RCU_SLOW __attribute__((noinline, cold))
#endif

/* Register a slot for this thread in generation `gen` (the caller's
 * read of __rcu_gen).  On OOM the thread has no slot. */
RCU_SLOW static int
__rcu_register(uint32_t gen)
{
	struct rcu_tls *t;
	int heap;
	__rcu_self.slot = NULL;
	__rcu_slabs_ensure();
	t = __rcu_rec_alloc(__rcu_tls(), sizeof *t, "rcu.slot_oom", &heap);
	if (t == NULL)
		return XTC_E_NOMEM;
	t->heap = heap;
	(void)__xtc_mtx_lock(&__rcu.lock);
	t->next = __rcu.registry;
	__rcu.registry = t;
	(void)__xtc_mtx_unlock(&__rcu.lock);
	__rcu_self.slot = t;
	__rcu_self.gen = gen;
	return XTC_OK;
}

/*
 * Return the reader slot for the CURRENT fiber, creating
 * and registering it on first use, reusing an existing slot for a
 * recycled task pointer.  Callers hold nothing; this takes __rcu.lock
 * internally.  Returns NULL only when no record can be had at all (the
 * caller then counts the read-side in __rcu_noslot).
 */
static struct rcu_tls *
__rcu_fiber_slot(xtc_task_t *cur)
{
	struct rcu_tls *t;
	size_t h;
	int heap;

	__rcu_slabs_ensure();
	h = __rcu_ftbl_hash(cur);

	(void)__xtc_mtx_lock(&__rcu.lock);
	for (t = __rcu_ftbl[h]; t != NULL; t = t->tbl_next)
		if (t->owner == cur) {
			(void)__xtc_mtx_unlock(&__rcu.lock);
			return t;
		}
	(void)__xtc_mtx_unlock(&__rcu.lock);

	t = __rcu_rec_alloc(__rcu_tls(), sizeof *t, "rcu.slot_oom", &heap);
	if (t == NULL) return NULL;
	t->heap = heap;
	t->owner = cur;

	(void)__xtc_mtx_lock(&__rcu.lock);
	/*
	 * Recheck under the lock: a concurrent creation is impossible in
	 * the single-thread sim (only one fiber runs at a time and there
	 * is no preemption inside this critical section), but recheck
	 * anyway so the slab entry is not double-registered if this ever
	 * runs multi-threaded.
	 */
	{
		struct rcu_tls *e;
		for (e = __rcu_ftbl[h]; e != NULL; e = e->tbl_next)
			if (e->owner == cur) {
				(void)__xtc_mtx_unlock(&__rcu.lock);
				__rcu_rec_free(__rcu_tls(), t, t->heap);
				return e;
			}
	}
	t->tbl_next = __rcu_ftbl[h];
	__rcu_ftbl[h] = t;
	t->next = __rcu.registry;         /* synchronize scans this list */
	__rcu.registry = t;
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return t;
}

/*
 * The calling fiber's slot when its cached one is missing or from an
 * older registry generation: look it up under __rcu.lock, creating it
 * on first use, and cache it in the task.  NULL on OOM, and inside a
 * read-side the fiber entered without a slot (it stays slotless until
 * that one ends).
 */
RCU_SLOW static struct rcu_tls *
__rcu_fiber_slot_refresh(xtc_task_t *cur, uint32_t gen)
{
	if (cur->rcu_noslot > 0)
		return NULL;
	cur->rcu_slot = __rcu_fiber_slot(cur);
	cur->rcu_gen = gen;
	return cur->rcu_slot;
}

/*
 * The calling thread's slot, looked up again: missing, or from an older
 * registry generation.  Registers one in generation `gen`.  NULL on OOM,
 * and inside a read-side the thread entered without a slot (it stays
 * slotless until that one ends).
 */
RCU_SLOW static struct rcu_tls *
__rcu_thread_slot_refresh(uint32_t gen)
{
	if (__rcu_self.noslot > 0)
		return NULL;
	(void)__rcu_register(gen);
	return __rcu_self.slot;
}

/*
 * The reader slot for the calling context: the fiber slot when on a
 * fiber, else the OS-thread slot.  NULL on OOM.  A fiber's slot is
 * cached in its task, tagged with the registry generation it was found
 * in, so only the first bracket of a fiber (or the first after an
 * xtc_rcu_fini) takes __rcu.lock.  The task fields are touched only by
 * the fiber running on the task, so they need no lock; a migration
 * hands the fiber, and these fields with it, to the next thread.
 * Inline: this is the whole read-side fast path.
 */
static inline struct rcu_tls *
__rcu_reader_slot(int create)
{
	xtc_task_t *cur = __xtc_current_task();
	uint32_t gen = atomic_load_explicit(&__rcu_gen, memory_order_acquire);
	struct rcu_self *self;
	if (cur != NULL) {
		if (XTC_LIKELY(cur->rcu_slot != NULL &&
		        (cur->rcu_gen == gen ||
		            XTC_DST_BUG(XTC_DST_BUG_RCU_SLOT_GEN))))
			return cur->rcu_slot;
		return __rcu_fiber_slot_refresh(cur, gen);
	}
	self = &__rcu_self;
	if (XTC_LIKELY(self->slot != NULL && self->gen == gen))
		return self->slot;
	if (!create)
		return NULL;
	return __rcu_thread_slot_refresh(gen);
}

/*
 * The calling context's count of read-sides entered without a slot:
 * its task's when on a fiber (a fiber may migrate inside one), else
 * the thread's.
 */
RCU_SLOW static int *
__rcu_noslot_nest(void)
{
	xtc_task_t *cur = __xtc_current_task();
	return cur != NULL ? &cur->rcu_noslot : &__rcu_self.noslot;
}

/*
 * A read-side entered without a reader slot: count it in the caller's
 * nesting and in __rcu_noslot, so synchronize waits for it.  Out of
 * line, so the read side's fast path keeps no frame or branch for it.
 */
RCU_SLOW static void
__rcu_noslot_enter(void)
{
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_NOSLOT))
		return;
	++*__rcu_noslot_nest();
	(void)atomic_fetch_add_explicit(&__rcu_noslot, 1, memory_order_seq_cst);
	atomic_thread_fence(memory_order_seq_cst); /* F_R, as in read_lock */
}

/* The matching exit, for a read-side that had no slot. */
RCU_SLOW static void
__rcu_noslot_leave(void)
{
	int *noslot = __rcu_noslot_nest();
	if (*noslot <= 0)
		return;
	--*noslot;
	(void)atomic_fetch_sub_explicit(&__rcu_noslot, 1, memory_order_seq_cst);
}

/*
 * PUBLIC: void __xtc_rcu_task_gone __P((xtc_task_t *));
 *
 * End whatever read side the fiber on task t still holds: it can never
 * run again (it finished, or it was killed, exited or faulted inside a
 * read side, which unwinds past its read_unlock), or its loop is being
 * destroyed with it parked.  Such a fiber never dereferences again, so
 * its slot is cleared as if it had unlocked, and its slotless count is
 * given back: a later synchronize no longer waits for it, and a fiber
 * that reuses the task struct starts at nest 0.  Called by the loop at
 * XTC_TASK_DONE and by xtc_loop_fini's walk, on the thread running or
 * finalizing the loop, never concurrently with the fiber itself.  The
 * slot pointer is taken only if it is from the current registry
 * generation: an older one names a slot xtc_rcu_fini freed.
 */
void
__xtc_rcu_task_gone(xtc_task_t *t)
{
	struct rcu_tls *slot = t->rcu_slot;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_DEAD_KEEP))
		return;
	if (slot != NULL &&
	    t->rcu_gen ==
	        atomic_load_explicit(&__rcu_gen, memory_order_acquire) &&
	    slot->nest > 0) {
		slot->nest = 0;
		atomic_store_explicit(&slot->active_epoch, 0,
		    memory_order_release);
	}
	if (t->rcu_noslot > 0) {
		(void)atomic_fetch_sub_explicit(&__rcu_noslot, t->rcu_noslot,
		    memory_order_seq_cst);
		t->rcu_noslot = 0;
	}
}

int
xtc_rcu_init(void)
{
	(void)__xtc_mtx_lock(&__rcu.lock);
	__rcu.inited = 1;
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return XTC_OK;
}

void
xtc_rcu_fini(void)
{
	struct rcu_tls *t, *next_t;
	int b;
	(void)__xtc_mtx_lock(&__rcu.lock);
	for (b = 0; b < XTC_RCU_NBUCKETS; b++) {
		struct retired *r, *next_r;
		for (r = __rcu.buckets[b]; r != NULL; r = next_r) {
			next_r = r->next;
			r->fn(r->p);
			__rcu_rec_free(__rcu_ret(), r, r->heap);
		}
		__rcu.buckets[b] = NULL;
	}
	for (t = __rcu.registry; t != NULL; t = next_t) {
		next_t = t->next;
		__rcu_rec_free(__rcu_tls(), t, t->heap);
	}
	__rcu.registry = NULL;
	/* Fiber slots were registered into __rcu.registry (freed above);
	 * just drop the table's bucket heads and the thread slot pointer. */
	for (b = 0; b < XTC_RCU_FTBL_SIZE; b++)
		__rcu_ftbl[b] = NULL;
	/* Every slot a fiber or thread cached is freed above: retire them. */
	atomic_store_explicit(&__rcu_gen,
	    atomic_load_explicit(&__rcu_gen, memory_order_relaxed) + 1u,
	    memory_order_release);
	__rcu_self.slot = NULL;
	__rcu.inited = 0;
	atomic_store_explicit(&__rcu.epoch, XTC_RCU_EPOCH_START,
	    memory_order_relaxed);
	(void)__xtc_mtx_unlock(&__rcu.lock);
}

void
xtc_rcu_read_lock(void)
{
	struct rcu_tls *t = __rcu_reader_slot(1);
	if (XTC_UNLIKELY(t == NULL)) {
		__rcu_noslot_enter();
		return;
	}
	if (t->nest++ == 0) {
		uint64_t e = atomic_load_explicit(&__rcu.epoch,
		    memory_order_acquire);
		atomic_store_explicit(&t->active_epoch, e,
		    memory_order_release);
		/* F_R: the publish before any pointer load (the store-buffer
		 * case; see xtc_rcu_synchronize). */
		atomic_thread_fence(memory_order_seq_cst);
	}
}

void
xtc_rcu_read_unlock(void)
{
	struct rcu_tls *t = __rcu_reader_slot(0);
	if (XTC_UNLIKELY(t == NULL)) {
		__rcu_noslot_leave();
		return;
	}
	if (--t->nest == 0)
		atomic_store_explicit(&t->active_epoch, 0,
		    memory_order_release);
}

void
xtc_rcu_retire(void *p, xtc_rcu_free_fn fn)
{
	struct retired *r;
	uint64_t e;
	int b, heap;
	if (p == NULL || fn == NULL) return;
	__rcu_slabs_ensure();
	r = __rcu_rec_alloc(__rcu_ret(), sizeof *r, "rcu.retire_oom", &heap);
	if (r == NULL) {
		/*
		 * Nowhere to record it.  Freeing it now could free it under
		 * a reader, and waiting for a grace period here deadlocks
		 * chash, which retires while holding the stripe locks its
		 * readers take.  So leak it, count it, and say so.
		 */
		if (XTC_DST_BUG(XTC_DST_BUG_RCU_RETIRE_FREE)) {
			fn(p);
			return;
		}
		(void)atomic_fetch_add_explicit(&__rcu_leaked, 1,
		    memory_order_relaxed);
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_LIFECYCLE_DROP,
		    xtc_self(), (uint64_t)(int64_t)XTC_E_NOMEM);
		return;
	}
	r->heap = heap;
	r->p = p;
	r->fn = fn;
	/* F_U: the caller's unlink before the epoch read (see
	 * xtc_rcu_synchronize). */
	atomic_thread_fence(memory_order_seq_cst);
	(void)__xtc_mtx_lock(&__rcu.lock);
	e = atomic_load_explicit(&__rcu.epoch, memory_order_seq_cst);
	b = (int)(e % XTC_RCU_NBUCKETS);
	r->epoch = e;
	r->next = __rcu.buckets[b];
	__rcu.buckets[b] = r;
	(void)__xtc_mtx_unlock(&__rcu.lock);
}

/*
 * Advance the epoch, wait for every reader in an older epoch to leave,
 * then free what was retired two or more epochs back.
 *
 * Several threads may call this at once, so the argument is per caller
 * W (old = the value its fetch-add returned, new_e = old + 1).  The
 * fetch-add gives every caller its own epoch: the epoch rises by one per
 * call and never moves backwards.  W frees exactly the records stamped
 * r <= new_e - 2.  The buckets are only an index (epoch % N): while W
 * waits, other callers can advance the epoch N or more past it and a
 * later retirement lands in the bucket W empties, so each record's own
 * stamp decides.  A record stamped r is still always freed: the caller
 * that advances to r + 2 scans its bucket after the retire released the
 * lock.
 *
 * Why no reader can hold a record W frees.  A reader's read_lock loads
 * the epoch (e), publishes it (P), then runs fence F_R; xtc_rcu_retire
 * runs fence F_U after the caller's unlink and before reading the epoch
 * (r); W runs fence F_W after its fetch-add and before scanning the
 * slots.  All three are seq_cst fences, so they are totally ordered.
 * Suppose a reader reached X (its pointer load missed the unlink) and W
 * frees X (r <= old - 1).
 *
 *   1. F_R precedes F_U: otherwise the unlink, before F_U, is visible to
 *      the reader's pointer load, after F_R, and it cannot reach X.
 *   2. F_U precedes F_W: otherwise retire's epoch read, after F_U, sees
 *      W's fetch-add, before F_W, and r >= new_e.
 *   3. e <= r.  Otherwise retire's epoch read, after F_U, read a value
 *      older in the epoch's modification order than the seq_cst
 *      fetch-add A that wrote e (or one before what the reader read), so
 *      F_U precedes A in S; and A is coherence-ordered before the
 *      reader's epoch load, before F_R, so A precedes F_R in S.  Then F_U
 *      precedes F_R, against 1.  (C11 as revised by P0668, the rules
 *      on S and coherence-ordered-before.)
 *   4. F_R precedes F_W (1, 2), and P is before F_R, so W's scan, after
 *      F_W, reads P or a later store to that slot.  P is e <= r < old,
 *      so W waits; a later store is the reader's unlock, a release
 *      store W's acquire scan reads, so the read side that reached X
 *      happens before the free.  The scan does see the slot: it was
 *      registered under __rcu.lock before P, and had W's scan held the
 *      lock first, F_W would happen before F_R.
 *
 * Steps 1 and 2 use the fence rule for reads (a load after fence Y sees
 * a store before fence X, or a later one, when X precedes Y), step 4 the
 * same rule for the slot, and step 3 the P0668 rules tying S to
 * coherence order.  The epoch's writers are seq_cst fetch-adds, plus
 * xtc_rcu_fini, which runs with no readers.
 *
 * A reader preempted between loading the epoch and publishing it is
 * covered: its e is stale, but step 3 bounds it by r whenever it is
 * inside, and step 4 needs only P before F_R.  Without F_R and F_W, the
 * scan can miss a publish still in the reader's store buffer while the
 * reader's pointer load has already run (the store-buffer case; test/m13
 * test_rcu /publish_order shows it on x86).  Without F_U the unlink can
 * likewise be late against retire's epoch read.  A slotless reader's
 * count works the same way, with F_R after its increment.
 */
void
xtc_rcu_synchronize(void)
{
	uint64_t old, new_e;
	struct rcu_tls *t;
	struct retired *to_free, *r, *next, **pp;
	int reclaim_bucket;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_EPOCH_STORE)) {
		old = atomic_load_explicit(&__rcu.epoch, memory_order_acquire);
		if (__xtc_current_task() != NULL) {
			/* The preemption between load and store, on the sim. */
			void *proc_ctx = __xtc_proc_ctx_save();
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
		}
		atomic_store_explicit(&__rcu.epoch, old + 1,
		    memory_order_release);
	} else {
		old = atomic_fetch_add_explicit(&__rcu.epoch, 1,
		    memory_order_seq_cst);
	}
	new_e = old + 1;
	/* F_W: the advance before the scan (see above). */
	atomic_thread_fence(memory_order_seq_cst);

	/* Wait for all readers active in epoch <= old to drain.
	 * (Readers see the new epoch on their next read_lock.) */
	for (;;) {
		int still_in_old = 0;
		(void)__xtc_mtx_lock(&__rcu.lock);
		for (t = __rcu.registry; t != NULL; t = t->next) {
			uint64_t a = atomic_load_explicit(&t->active_epoch,
			    memory_order_acquire);
			if (a != 0 && a <= old) { still_in_old = 1; break; }
		}
		(void)__xtc_mtx_unlock(&__rcu.lock);
		if (atomic_load_explicit(&__rcu_noslot, memory_order_seq_cst) >
		    0)
			still_in_old = 1;
		if (!still_in_old) break;
		/*
		 * Hand control to a reader so it can leave the old epoch.
		 * On a fiber (DST) sched_yield does NOT reach the sim
		 * scheduler -- the writer fiber would spin forever and the
		 * reader fibers would never run to drain -- so yield
		 * cooperatively to the loop instead.  __current_proc is
		 * saved/restored across the yield (another proc runs while
		 * we are parked).  Off a fiber the original sched_yield()
		 * spin is unchanged.
		 */
		if (__xtc_current_task() != NULL) {
			void *proc_ctx = __xtc_proc_ctx_save();
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
		} else {
			sched_yield();
		}
	}

	if (new_e < 2) return;
	reclaim_bucket = (int)((new_e - 2) % XTC_RCU_NBUCKETS);
	to_free = NULL;
	(void)__xtc_mtx_lock(&__rcu.lock);
	pp = &__rcu.buckets[reclaim_bucket];
	while ((r = *pp) != NULL) {
		if (r->epoch + 2 <= new_e ||
		    XTC_DST_BUG(XTC_DST_BUG_RCU_RECLAIM_ALIAS)) {
			*pp = r->next;
			r->next = to_free;
			to_free = r;
		} else {
			pp = &r->next;
		}
	}
	(void)__xtc_mtx_unlock(&__rcu.lock);

	for (r = to_free; r != NULL; r = next) {
		next = r->next;
		r->fn(r->p);
		__rcu_rec_free(__rcu_ret(), r, r->heap);
	}
}

uint64_t
xtc_rcu_current_epoch(void)
{
	return atomic_load_explicit(&__rcu.epoch, memory_order_acquire);
}

/* Test-only (not PUBLIC): retirements leaked because they could not be
 * recorded. */
uint64_t
__xtc_rcu_leaked(void)
{
	return atomic_load_explicit(&__rcu_leaked, memory_order_relaxed);
}
