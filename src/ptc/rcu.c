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
#include "xtc_sim.h"       /* xtc_sim_clock_advance (DST drain) */
#include "xtc_proc.h"      /* __xtc_proc_ctx_save/restore */
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore (internal) */
#include "coro_int.h"      /* __xtc_current_task */
#include "loop_int.h"      /* struct xtc_task: rcu_slot / rcu_gen */
#include "xtc_dst_inject.h"
#include "xtc_inject.h" /* rcu.slot_oom / rcu.retire_oom (DST) */
#include "xtc_tail.h"   /* XTC_TAIL_LIFECYCLE_DROP */
#include "tail_int.h"   /* __xtc_tail_emit */
#include "sim_int.h"    /* __xtc_sim_cond_deadline: the park deadline */

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

#define XTC_RCU_NBUCKETS  4

struct rcu_tls {
	uint64_t active_epoch; /* 0 = not in a read-side */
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
	/*
	 * The next slot on the owner list of the thread that registered
	 * this one (see __rcu_own_link).  Written by that thread while it
	 * holds __rcu.lock at registration, and never again; read by the
	 * fork child's rebuild, which runs single-threaded.
	 */
	struct rcu_tls   *own_next;
	/*
	 * Kept by a fork child's rebuild (__rcu_fork_rebuild): the record
	 * came from the slab the child abandoned, so xtc_rcu_fini leaks it
	 * instead of returning it to the slab it no longer belongs to.
	 */
	int inherited;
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
	uint64_t epoch;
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
	/*
	 * Every slot this thread registered, newest first, linked through
	 * own_next: its own and those of the fibers whose first read-side
	 * ran on it.  A fork child keeps the read sides on the forking
	 * thread's list and drops the rest, which is the only way it can
	 * tell a slot that can still be unlocked in the child from one
	 * belonging to a thread the fork did not copy (see
	 * __rcu_fork_rebuild).  owned_gen is the registry generation the
	 * list was built in: xtc_rcu_fini frees every slot and bumps
	 * __rcu_gen, so an older generation names freed memory and the
	 * list starts over.  One slot is on at most one thread's list,
	 * because __rcu_fiber_slot hands out an existing slot without
	 * moving it: a fiber that migrated and is then forked over is not
	 * kept (xtc_rcu(3) says so).
	 */
	struct rcu_tls *owned;
	uint32_t owned_gen;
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
static uint32_t __rcu_gen = 1;

/*
 * Read-sides entered with no reader slot (both the slab and the heap
 * failed), in every thread and fiber.  synchronize waits while it is
 * nonzero: such a reader has no epoch to compare, so it holds off every
 * grace period until it leaves.  Each context counts its own nesting
 * (rcu_self.noslot, task->rcu_noslot) and keeps using the count until
 * its outermost read-side ends, so a nested read_lock never mixes the
 * two kinds of bracket.  __rcu_noslot_thr counts the share entered off
 * a fiber, which a fork child drops for the threads it does not have.
 */
static int __rcu_noslot;
static int __rcu_noslot_thr;

/*
 * Parking (a thread's synchronize behind a long reader).  A thread that
 * has spun RCU_SPIN_NS without the readers draining sets __rcu_waiters
 * and sleeps on __rcu_park_cv; the outermost read_unlock, and a slotless
 * reader's leave, wake it when they see the flag.  The flag and a
 * reader's active_epoch are a store-buffer (Dekker) pair: the waiter
 * increments the flag (seq_cst RMW) and runs a seq_cst fence, then
 * rescans the slots; the reader clears its slot with a seq_cst store (a
 * slotless reader: its seq_cst decrement) and then loads the flag with a
 * seq_cst load.  If the reader's load misses the increment, the load
 * precedes the increment in the seq_cst order S (P0668), so the
 * reader's clear precedes the waiter's fence in S, and the rescan after
 * that fence reads the clear: either the reader wakes the waiter or the
 * waiter sees the slot clear.  The unlock side needs no fence because
 * the load that must stay after the clear is itself seq_cst (on x86 the
 * store is an xchg; the load a plain mov).  The sleep is still TIMED
 * (RCU_PARK_NS, then a rescan): a wakeup lost to a bug costs that much
 * latency, never a hang.
 *
 * A reader wakes only a waiter that can be waiting for it.  A waiter
 * waits for the readers in an epoch <= its old, so before it increments
 * the flag it raises __rcu_wait_epoch to at least old (a relaxed CAS
 * loop; the value only grows).  The outermost unlock reads its own
 * slot's epoch a before it clears the slot, and after its seq_cst load
 * of the flag reads nonzero it wakes only if a <= __rcu_wait_epoch (a
 * relaxed load); a slotless reader has no epoch and always wakes.
 * Without that test every unlock on every thread took the park lock and
 * a futex wake while any writer was parked, including the readers that
 * entered after the advance, which the waiter never scans for: 16
 * tight readers beside one 5 ms reader lost 75% of their sections, and
 * the writer still used 75% of a core.
 *
 * Why a reader the waiter waits for still wakes it.  Let W be the
 * waiter's increment and L the reader's load of the flag.  If L reads a
 * value before W, the argument above applies unchanged (the rescan sees
 * the clear).  Otherwise L reads W or a later write.  Every write to
 * the flag is an RMW (the fork child's reset runs with no waiter), so L
 * reads from W's release sequence and, being seq_cst (hence acquire),
 * synchronizes with W, which is release.  The waiter's CAS, or the load
 * that found __rcu_wait_epoch already >= old, is sequenced before W, so
 * it happens before the reader's load of __rcu_wait_epoch, which by
 * coherence reads that value or a later one, and the value only grows:
 * the reader reads at least old.  A reader with a <= old therefore
 * wakes; a reader with a > old is not one this waiter waits for.  A
 * value left large by an earlier waiter (or by two waiters with
 * different olds) only causes extra wakes.  xtc_rcu_fini and the fork
 * child reset it to 0, with no waiter.
 */
#define RCU_SPIN_NS (50LL * 1000)
#define RCU_PARK_NS (1LL * 1000 * 1000)
static int __rcu_waiters; /* threads parked, or about to park */
static uint64_t __rcu_wait_epoch; /* the highest old a waiter waits out */
static pthread_mutex_t __rcu_park_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t __rcu_park_cv = PTHREAD_COND_INITIALIZER;
static uint64_t __rcu_park_gen; /* bumped by each wake, under the lock */

/* Retirements that could not be recorded, and so were leaked. */
static uint64_t __rcu_leaked;

/*
 * xtc_rcu_retire_async.  Its records sit on their own list, each
 * stamped with the epoch it was retired in, and only the reclaimer
 * thread frees them: a reader's thread never runs one of their free
 * functions, even if it calls xtc_rcu_synchronize itself.  The thread
 * starts on the first retire_async, and sleeps until there is work.
 * Each pass detaches the list, synchronizes until one of its own calls
 * returns a new_e two past the newest record's stamp (a record stamped
 * e is safe at e + 2 of a call that drained, as in a bucket), and frees
 * the batch with no lock held, so a free function
 * may call into xtc_rcu (retire, retire_async, synchronize; not
 * xtc_rcu_fini).  The list holds at most RCU_ASYNC_MAX_PENDING records;
 * a call above that returns XTC_E_AGAIN.
 *
 * fork: see __rcu_atfork_child.  xtc_rcu_fini stops the thread and
 * frees every pending record before it returns.
 */
struct rcu_async {
	pthread_mutex_t lock;  /* guards everything below */
	pthread_cond_t cv;     /* work, or stop */
	struct retired *head;  /* pending, newest first */
	struct retired *batch; /* the reclaimer's current pass */
	__os_thread_t thr;
	int running; /* thr exists in this process */
	int stop;
	int sleeping; /* the thread waits on cv */
	int pending;  /* records on head and batch; read relaxed off the lock */
};
static struct rcu_async __rcu_async = { PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_COND_INITIALIZER, NULL, NULL, { NULL }, 0, 0, 0, 0 };

/*
 * The most records retire_async keeps pending; above it a call returns
 * XTC_E_AGAIN.  Fixed, not a knob: it bounds the list at about 3 MiB of
 * records plus the objects themselves.  One reclaimer frees for every
 * retirer, so without a bound a few fast retirers outran it without
 * limit (1.2 million records, 164 MiB, a 4 s xtc_rcu_fini after 10 s
 * of four threads).  The call never waits instead: a caller that holds
 * a lock one of its readers waits on would deadlock in a grace period.
 */
#define RCU_ASYNC_MAX_PENDING (64 * 1024)
static void __rcu_async_stop(void);
static int __rcu_free_list(struct retired *r);
static int __rcu_async_busy(void);

#if !defined(_WIN32)
/*
 * This process is a fork child whose rcu state has not been rebuilt
 * yet.  The fork child handler sets it, the rebuild clears it; the fork
 * section near the end of this file holds the whole design and the list
 * of paths __rcu_fork_check guards.  Plain access is enough: a child is
 * single-threaded until it returns from fork() and starts a thread
 * itself, and every path that could be the first to run on such a
 * thread calls the check.
 */
static int __rcu_forked;
static void __rcu_fork_rebuild(void);

static inline void
__rcu_fork_check(void)
{
	if (XTC_UNLIKELY(__rcu_forked))
		__rcu_fork_rebuild();
}
#else
static inline void
__rcu_fork_check(void)
{
}
#endif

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
static xtc_slab_t *__rcu_tls_slab = NULL;
static xtc_slab_t *__rcu_retired_slab = NULL;
static pthread_mutex_t __rcu_slab_init_lock = PTHREAD_MUTEX_INITIALIZER;

static void
__rcu_slabs_ensure(void)
{
	if (xtc_atomic_load_ptr(&__rcu_tls_slab, xtc_mo_acquire) != NULL &&
	    xtc_atomic_load_ptr(&__rcu_retired_slab, xtc_mo_acquire) != NULL)
		return;
	(void)__xtc_mtx_lock(&__rcu_slab_init_lock);
	if (xtc_atomic_load_ptr(&__rcu_tls_slab, xtc_mo_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		xtc_slab_t *sl = NULL;
		o.name = "rcu.tls"; o.obj_size = sizeof(struct rcu_tls);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			xtc_atomic_store_ptr(&__rcu_tls_slab, sl,
			    xtc_mo_release);
	}
	if (xtc_atomic_load_ptr(&__rcu_retired_slab, xtc_mo_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		xtc_slab_t *sl = NULL;
		o.name = "rcu.retired"; o.obj_size = sizeof(struct retired);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			xtc_atomic_store_ptr(&__rcu_retired_slab, sl,
			    xtc_mo_release);
	}
	(void)__xtc_mtx_unlock(&__rcu_slab_init_lock);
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

/*
 * Put a slot this thread just registered on the thread's owner list.
 * Caller holds __rcu.lock, and the slot is not yet reachable by any
 * other thread's read side, so the write to own_next needs no atomic.
 * A list from an older registry generation was freed by xtc_rcu_fini:
 * start over rather than chain onto freed memory.
 */
static void
__rcu_own_link(struct rcu_tls *t, uint32_t gen)
{
	if (__rcu_self.owned_gen != gen) {
		__rcu_self.owned = NULL;
		__rcu_self.owned_gen = gen;
	}
	t->own_next = __rcu_self.owned;
	__rcu_self.owned = t;
}

/* Register a slot for this thread in generation `gen` (the caller's
 * read of __rcu_gen).  On OOM the thread has no slot. */
RCU_SLOW static int
__rcu_register(uint32_t gen)
{
	struct rcu_tls *t;
	int heap;
	__rcu_self.slot = NULL;
	__rcu_slabs_ensure();
	t = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_tls_slab,
	                        xtc_mo_seq_cst),
	    sizeof *t, "rcu.slot_oom", &heap);
	if (t == NULL)
		return XTC_E_NOMEM;
	t->heap = heap;
	(void)__xtc_mtx_lock(&__rcu.lock);
	t->next = __rcu.registry;
	__rcu.registry = t;
	__rcu_own_link(t, gen);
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
 * caller then counts the read-side in __rcu_noslot).  A slot created
 * here goes on the calling thread's owner list; one found already
 * registered stays on the list it is on, so a fiber that migrated keeps
 * the owner it was first seen on.
 */
static struct rcu_tls *
__rcu_fiber_slot(xtc_task_t *cur, uint32_t gen)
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

	t = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_tls_slab,
	                        xtc_mo_seq_cst),
	    sizeof *t, "rcu.slot_oom", &heap);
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
				__rcu_rec_free(
				    xtc_atomic_load_ptr(&__rcu_tls_slab,
				        xtc_mo_seq_cst),
				    t, t->heap);
				return e;
			}
	}
	t->tbl_next = __rcu_ftbl[h];
	__rcu_ftbl[h] = t;
	t->next = __rcu.registry;         /* synchronize scans this list */
	__rcu.registry = t;
	__rcu_own_link(t, gen);
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return t;
}

/*
 * The calling fiber's slot when its cached one is missing or from an
 * older registry generation: look it up under __rcu.lock, creating it
 * on first use, and cache it in the task.  NULL on OOM, and inside a
 * read-side the fiber entered without a slot (it stays slotless until
 * that one ends).
 *
 * The generation is read again here rather than taken from the caller:
 * the fork check may have rebuilt the registry and bumped it, and a
 * slot tagged with the stale value would be looked up again on every
 * single bracket.
 */
RCU_SLOW static struct rcu_tls *
__rcu_fiber_slot_refresh(xtc_task_t *cur)
{
	uint32_t gen;

	__rcu_fork_check();
	if (cur->rcu_noslot > 0)
		return NULL;
	gen = xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire);
	cur->rcu_slot = __rcu_fiber_slot(cur, gen);
	cur->rcu_gen = gen;
	return cur->rcu_slot;
}

/*
 * The calling thread's slot, looked up again: missing, or from an older
 * registry generation.  NULL on OOM, and inside a read-side the thread
 * entered without a slot (it stays slotless until that one ends).  The
 * generation is read again here, as above.
 */
RCU_SLOW static struct rcu_tls *
__rcu_thread_slot_refresh(void)
{
	__rcu_fork_check();
	if (__rcu_self.noslot > 0)
		return NULL;
	(void)__rcu_register(xtc_atomic_load_u32(&__rcu_gen,
	    xtc_mo_acquire));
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
	uint32_t gen = xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire);
	struct rcu_self *self;
	if (cur != NULL) {
		if (XTC_LIKELY(cur->rcu_slot != NULL &&
		        (cur->rcu_gen == gen ||
		            XTC_DST_BUG(XTC_DST_BUG_RCU_SLOT_GEN))))
			return cur->rcu_slot;
		return __rcu_fiber_slot_refresh(cur);
	}
	self = &__rcu_self;
	if (XTC_LIKELY(self->slot != NULL && self->gen == gen))
		return self->slot;
	if (!create)
		return NULL;
	return __rcu_thread_slot_refresh();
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

/* Wake every parked synchronize.  Out of line: a reader reaches it only
 * when a writer has set __rcu_waiters. */
RCU_SLOW static void
__rcu_wake(void)
{
	(void)__xtc_mtx_lock(&__rcu_park_lock);
	__rcu_park_gen++;
	(void)pthread_cond_broadcast(&__rcu_park_cv);
	(void)__xtc_mtx_unlock(&__rcu_park_lock);
}

/* A reader in epoch a (0: slotless) has just left its outermost read
 * side with a seq_cst store or RMW: wake a parked writer that can be
 * waiting for it.  The seq_cst load is the reader's half of the
 * store-buffer pair (see above). */
static inline void
__rcu_reader_left(uint64_t a)
{
	if (XTC_UNLIKELY(
	        xtc_atomic_load_i32(&__rcu_waiters, xtc_mo_seq_cst) != 0) &&
	    a <= xtc_atomic_load_u64(&__rcu_wait_epoch, xtc_mo_relaxed))
		__rcu_wake();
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
	if (__xtc_current_task() == NULL)
		(void)xtc_atomic_fetch_add_i32(&__rcu_noslot_thr, 1,
		    xtc_mo_relaxed);
	(void)xtc_atomic_fetch_add_i32(&__rcu_noslot, 1, xtc_mo_seq_cst);
	xtc_atomic_thread_fence(xtc_mo_seq_cst); /* F_R, as in read_lock */
}

/* The matching exit, for a read-side that had no slot. */
RCU_SLOW static void
__rcu_noslot_leave(void)
{
	int *noslot = __rcu_noslot_nest();
	if (*noslot <= 0)
		return;
	--*noslot;
	if (__xtc_current_task() == NULL)
		(void)xtc_atomic_fetch_sub_i32(&__rcu_noslot_thr, 1,
		    xtc_mo_relaxed);
	(void)xtc_atomic_fetch_sub_i32(&__rcu_noslot, 1, xtc_mo_seq_cst);
	__rcu_reader_left(0);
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
 * XTC_TASK_DONE and by xtc_loop_destroy's walk, on the thread running
 * or destroying the loop, never concurrently with the fiber itself.
 * The slot pointer is taken only if it is from the current registry
 * generation: an older one names a slot xtc_rcu_fini freed.
 */
void
__xtc_rcu_task_gone(xtc_task_t *t)
{
	struct rcu_tls *slot;
	uint64_t a;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_DEAD_KEEP))
		return;
	__rcu_fork_check();
	slot = t->rcu_slot;
	if (slot != NULL &&
	    t->rcu_gen == xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire) &&
	    slot->nest > 0) {
		a = xtc_atomic_load_u64(&slot->active_epoch, xtc_mo_relaxed);
		slot->nest = 0;
		xtc_atomic_store_u64(&slot->active_epoch, 0, xtc_mo_seq_cst);
		__rcu_reader_left(a);
	}
	if (t->rcu_noslot > 0) {
		(void)xtc_atomic_fetch_sub_i32(&__rcu_noslot, t->rcu_noslot,
		    xtc_mo_seq_cst);
		t->rcu_noslot = 0;
		__rcu_reader_left(0);
	}
}

int
xtc_rcu_init(void)
{
	__rcu_fork_check();
	(void)__xtc_mtx_lock(&__rcu.lock);
	__rcu.inited = 1;
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return XTC_OK;
}

/*
 * Detach every bucket's records, under __rcu.lock.  Returns NULL when
 * the buckets are empty.
 */
static struct retired *
__rcu_take_buckets(void)
{
	struct retired *all = NULL, *r, *next;
	int b;

	(void)__xtc_mtx_lock(&__rcu.lock);
	for (b = 0; b < XTC_RCU_NBUCKETS; b++) {
		for (r = __rcu.buckets[b]; r != NULL; r = next) {
			next = r->next;
			r->next = all;
			all = r;
		}
		__rcu.buckets[b] = NULL;
	}
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return all;
}

void
xtc_rcu_fini(void)
{
	struct rcu_tls *t, *next_t;
	struct retired *pending;
	int b;

	__rcu_fork_check();
	/*
	 * Free everything pending, with no lock held, until nothing is: a
	 * free function may call xtc_rcu_retire or xtc_rcu_retire_async
	 * (which starts a new reclaimer), and so may one that fork()s (the
	 * fork handlers take __rcu.lock).  fini's contract (no readers, no
	 * writer in flight) makes the frees safe at once.
	 */
	for (;;) {
		__rcu_async_stop();
		if ((pending = __rcu_take_buckets()) == NULL &&
		    !__rcu_async_busy())
			break;
		__rcu_free_list(pending);
	}
	(void)__xtc_mtx_lock(&__rcu.lock);
	for (t = __rcu.registry; t != NULL; t = next_t) {
		next_t = t->next;
		/*
		 * A slot a fork child kept comes from the slab that child
		 * abandoned, so there is nothing to return it to: leak it,
		 * as the child leaks the retirements it inherited.  It is
		 * bounded by the forking thread's live fibers, once per
		 * fork.
		 */
		if (t->inherited)
			continue;
		__rcu_rec_free(xtc_atomic_load_ptr(&__rcu_tls_slab,
		                   xtc_mo_seq_cst),
		    t, t->heap);
	}
	__rcu.registry = NULL;
	/* Fiber slots were registered into __rcu.registry (freed above);
	 * just drop the table's bucket heads and the thread slot pointer. */
	for (b = 0; b < XTC_RCU_FTBL_SIZE; b++)
		__rcu_ftbl[b] = NULL;
	/* Every slot a fiber or thread cached is freed above: retire them. */
	xtc_atomic_store_u32(&__rcu_gen,
	    xtc_atomic_load_u32(&__rcu_gen, xtc_mo_relaxed) + 1u,
	    xtc_mo_release);
	__rcu_self.slot = NULL;
	/*
	 * Every slot on this thread's owner list was freed above.  Another
	 * thread's list is left dangling and is dropped by its owner at the
	 * next registration, which sees the bumped generation.
	 */
	__rcu_self.owned = NULL;
	__rcu.inited = 0;
	xtc_atomic_store_u64(&__rcu.epoch, XTC_RCU_EPOCH_START, xtc_mo_relaxed);
	xtc_atomic_store_u64(&__rcu_wait_epoch, 0, xtc_mo_relaxed);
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
		uint64_t e = xtc_atomic_load_u64(&__rcu.epoch, xtc_mo_acquire);
		xtc_atomic_store_u64(&t->active_epoch, e, xtc_mo_release);
		/* F_R: the publish before any pointer load (the store-buffer
		 * case; see xtc_rcu_synchronize). */
		xtc_atomic_thread_fence(xtc_mo_seq_cst);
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
	/*
	 * H1b guard: an unlock that lands on a freshly refreshed slot does
	 * nothing.  A fork child's rebuild, and xtc_rcu_fini, bump the
	 * registry generation, so a reader whose slot was dropped gets a
	 * NEW slot at nest 0 from the refresh above, and the unlock closing
	 * the read side it entered on the old slot would drive that nest to
	 * -1.  The slot would then never publish again: every later
	 * read_lock on it increments from -1 to 0, which is not the
	 * outermost, so it skips the publish and the reader is invisible to
	 * synchronize for good.  The read side being closed is one whose
	 * slot no longer exists, so there is nothing to clear; dropping the
	 * unlock is correct, not just safe.
	 */
	if (XTC_UNLIKELY(t->nest == 0))
		return;
	if (--t->nest == 0) {
		uint64_t a =
		    xtc_atomic_load_u64(&t->active_epoch, xtc_mo_relaxed);
		xtc_atomic_store_u64(&t->active_epoch, 0, xtc_mo_seq_cst);
		__rcu_reader_left(a);
	}
}

void
xtc_rcu_retire(void *p, xtc_rcu_free_fn fn)
{
	struct retired *r;
	uint64_t e;
	int b, heap;
	if (p == NULL || fn == NULL) return;
	__rcu_fork_check();
	__rcu_slabs_ensure();
	r = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_retired_slab,
	                        xtc_mo_seq_cst),
	    sizeof *r, "rcu.retire_oom", &heap);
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
		(void)xtc_atomic_fetch_add_u64(&__rcu_leaked, 1,
		    xtc_mo_relaxed);
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_LIFECYCLE_DROP,
		    __xtc_sender_pid(), (uint64_t)(int64_t)XTC_E_NOMEM);
		return;
	}
	r->heap = heap;
	r->p = p;
	r->fn = fn;
	/* F_U: the caller's unlink before the epoch read (see
	 * xtc_rcu_synchronize). */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	(void)__xtc_mtx_lock(&__rcu.lock);
	e = xtc_atomic_load_u64(&__rcu.epoch, xtc_mo_seq_cst);
	b = (int)(e % XTC_RCU_NBUCKETS);
	r->epoch = e;
	r->next = __rcu.buckets[b];
	__rcu.buckets[b] = r;
	(void)__xtc_mtx_unlock(&__rcu.lock);
}

/* Run the free functions of a detached list of records and release
 * the records; returns how many.  No lock held: a free function may
 * call into xtc_rcu. */
static int
__rcu_free_list(struct retired *r)
{
	struct retired *next;
	int n = 0;

	for (; r != NULL; r = next) {
		next = r->next;
		r->fn(r->p);
		__rcu_rec_free(xtc_atomic_load_ptr(&__rcu_retired_slab,
		                   xtc_mo_seq_cst),
		    r, r->heap);
		n++;
	}
	return n;
}

/* 1 while a reader is in an epoch <= old (or slotless). */
static int
__rcu_readers_in(uint64_t old)
{
	struct rcu_tls *t;
	int in = 0;

	(void)__xtc_mtx_lock(&__rcu.lock);
	for (t = __rcu.registry; t != NULL; t = t->next) {
		uint64_t a =
		    xtc_atomic_load_u64(&t->active_epoch, xtc_mo_acquire);
		if (a != 0 && a <= old) {
			in = 1;
			break;
		}
	}
	(void)__xtc_mtx_unlock(&__rcu.lock);
	return in || xtc_atomic_load_i32(&__rcu_noslot, xtc_mo_seq_cst) > 0;
}

/*
 * Sleep until a reader leaves (__rcu_wake) or RCU_PARK_NS pass, unless
 * the readers in epoch <= old are already gone.  __rcu_wait_epoch is
 * raised, then the flag is set, then the fence, then the rescan (the
 * waiter's half of the Dekker pair).  The park generation is read
 * BEFORE the rescan: a reader whose wake runs between the rescan and
 * the sleep has then bumped it, and the waiter does not sleep.  Read
 * after the rescan, that wake would be lost until the timeout.
 */
static void
__rcu_park(uint64_t old)
{
	struct timespec ts;
	uint64_t gen, we;

	we = xtc_atomic_load_u64(&__rcu_wait_epoch, xtc_mo_relaxed);
	while (we < old &&
	    !xtc_atomic_cas_weak_u64(&__rcu_wait_epoch, &we, old,
	        xtc_mo_relaxed, xtc_mo_relaxed))
		;
	(void)xtc_atomic_fetch_add_i32(&__rcu_waiters, 1, xtc_mo_seq_cst);
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	(void)__xtc_mtx_lock(&__rcu_park_lock);
	gen = __rcu_park_gen;
	(void)__xtc_mtx_unlock(&__rcu_park_lock);
	if (__rcu_readers_in(old)) {
		(void)__xtc_sim_cond_deadline(RCU_PARK_NS, &ts);
		(void)__xtc_mtx_lock(&__rcu_park_lock);
		/* XTC_BLOCKING_OK: off a fiber only (__rcu_drain). */
		if (__rcu_park_gen == gen)
			(void)pthread_cond_timedwait(&__rcu_park_cv, /* XTC_BLOCKING_OK */
			    &__rcu_park_lock, &ts);
		(void)__xtc_mtx_unlock(&__rcu_park_lock);
	}
	(void)xtc_atomic_fetch_sub_i32(&__rcu_waiters, 1, xtc_mo_seq_cst);
}

/*
 * Wait until no reader is in an epoch <= old.  On a fiber, give the loop
 * to the readers (sched_yield would not reach the simulator's scheduler,
 * and parking the thread would park the loop); __current_proc is saved
 * and restored around it.  Under the virtual clock each turn also
 * advances the clock 1 us: a yield leaves the writer runnable, so the
 * simulator would never advance its clock and a reader asleep inside its
 * read side (xtc_proc_sleep, simulated I/O latency) would never wake, a
 * livelock (test_sim_rcu's sleep phase).  Off a fiber, spin with
 * sched_yield for RCU_SPIN_NS, which covers a short read side, then park
 * (__rcu_park) so a long read side costs the writer no CPU.
 */
static void
__rcu_drain(uint64_t old)
{
	int64_t start = 0, now = 0;
	int spun = 0;

	while (__rcu_readers_in(old)) {
		if (__xtc_current_task() != NULL) {
			void *proc_ctx = __xtc_proc_ctx_save();
			if (xtc_sim_clock_active())
				xtc_sim_clock_advance(1000);
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
			continue;
		}
		/* A plain thread during a simulation run (a device worker
		 * beside the run) neither parks nor reads a clock: the park's
		 * deadline is wall-clock time, and the virtual clock's skew
		 * jitter would draw from the run's stream at a wall-clock-
		 * dependent point.  It spins, as before the park existed. */
		if (__xtc_sim_active()) {
			sched_yield();
			continue;
		}
		if (!spun) {
			(void)__os_clock_mono(&now);
			if (start == 0)
				start = now;
			spun = now - start >= RCU_SPIN_NS;
			sched_yield();
			continue;
		}
		__rcu_park(old);
	}
}

/*
 * Advance the epoch, wait for every reader in an older epoch to leave,
 * then free what was retired two or more epochs back.  Returns this
 * call's new_e: a record stamped r <= new_e - 2 is past a grace period
 * this call waited out itself.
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
 *      so W waits; a later store is the reader's unlock or a store
 *      after it (the slot's next publish), either a release store W's
 *      acquire scan reads, and the unlock is sequenced before it, so
 *      the read side that reached X happens before the free.  The scan
 *      does see the slot: it was registered under __rcu.lock before P,
 *      and had W's scan held the lock first, F_W would happen before
 *      F_R.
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
 *
 * NB: only a caller's own new_e proves a grace period.  The epoch's
 * value does not: other callers advance it before they drain, so it
 * can read r + 2 while both of the calls that advanced it still wait
 * for a reader that holds r.
 */
static uint64_t
__rcu_synchronize(void)
{
	uint64_t old, new_e;
	struct retired *to_free, *r, **pp;
	int reclaim_bucket;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_EPOCH_STORE)) {
		old = xtc_atomic_load_u64(&__rcu.epoch, xtc_mo_acquire);
		if (__xtc_current_task() != NULL) {
			/* The preemption between load and store, on the sim. */
			void *proc_ctx = __xtc_proc_ctx_save();
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
		}
		xtc_atomic_store_u64(&__rcu.epoch, old + 1, xtc_mo_release);
	} else {
		old = xtc_atomic_fetch_add_u64(&__rcu.epoch, 1, xtc_mo_seq_cst);
	}
	new_e = old + 1;
	/* F_W: the advance before the scan (see above). */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);

	/* Wait for all readers active in epoch <= old to drain.
	 * (Readers see the new epoch on their next read_lock.) */
	__rcu_drain(old);

	if (new_e < 2)
		return new_e;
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

	__rcu_free_list(to_free);
	return new_e;
}

void
xtc_rcu_synchronize(void)
{
	__rcu_fork_check();
	(void)__rcu_synchronize();
}

/*
 * Take the pending list as the reclaimer's batch (NULL when there is
 * nothing pending).  __rcu_async.lock held.
 */
/* n records retire_async queued were freed. */
static void
__rcu_async_freed(int n)
{
	if (n == 0)
		return;
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	xtc_atomic_store_i32(&__rcu_async.pending, __rcu_async.pending - n,
	    xtc_mo_relaxed);
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
}

static struct retired *
__rcu_async_take(void)
{
	struct retired *batch = __rcu_async.head;

	__rcu_async.head = NULL;
	__rcu_async.batch = batch;
	return batch;
}

/*
 * One reclaimer pass over a batch __rcu_async_take returned: synchronize
 * until one of this pass's own calls returns a new_e two past every
 * record in it, then free it.  No lock held, so a free function may call
 * into xtc_rcu.  The thread and, under the simulator, the reclaimer
 * fiber both run it.
 */
static void
__rcu_reclaim(struct retired *batch)
{
	struct retired *r;
	uint64_t newest = 0;

	for (r = batch; r != NULL; r = r->next)
		if (r->epoch > newest)
			newest = r->epoch;
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_RECL_EPOCH)) {
		while (xtc_rcu_current_epoch() < newest + 2)
			xtc_rcu_synchronize();
	} else {
		while (__rcu_synchronize() < newest + 2)
			;
	}
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	__rcu_async.batch = NULL;
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	__rcu_async_freed(__rcu_free_list(batch));
}

#if !defined(XTC_IO_BACKEND_SIM)
/*
 * The reclaimer thread (see struct rcu_async).  Sleeps until there is a
 * pending record or a stop, then runs a pass over the whole list.
 * Records that arrive during a pass wait for the next.
 */
static void *
__rcu_reclaimer(void *arg)
{
	struct retired *batch;

	(void)arg;
	(void)__os_thread_setname("xtc-rcu-reclaim");
	for (;;) {
		(void)__xtc_mtx_lock(&__rcu_async.lock);
		/* The reclaimer's own thread, never a fiber. */
		while (__rcu_async.head == NULL && !__rcu_async.stop) {
			__rcu_async.sleeping = 1;
			(void)pthread_cond_wait(&__rcu_async.cv, /* XTC_BLOCKING_OK */
			    &__rcu_async.lock);
			__rcu_async.sleeping = 0;
		}
		batch = __rcu_async_take();
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		if (batch == NULL)
			return NULL; /* stop, nothing left */
		__rcu_reclaim(batch);
	}
}
#else
/*
 * The reclaimer in a simulator build: a fiber of the run, spawned on the
 * caller's loop by the retire_async that finds none, which runs passes
 * until the list is empty and then ends.  It runs the thread's pass, so
 * DST covers the reclaimer's grace-period logic, and the run cannot
 * reach quiescence before it has freed what was retired during it.  A
 * run that stops early (its step budget, a deadlock) leaves the fiber
 * with its loop; xtc_rcu_fini then forgets it and frees the list, and
 * the batch the fiber held is leaked with the failed run.
 */
static intptr_t
__rcu_reclaimer_fiber(void *arg)
{
	struct retired *batch;

	(void)arg;
	for (;;) {
		(void)__xtc_mtx_lock(&__rcu_async.lock);
		batch = __rcu_async_take();
		if (batch == NULL)
			__rcu_async.running = 0;
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		if (batch == NULL)
			return 0;
		__rcu_reclaim(batch);
	}
}
#endif

/*
 * fork.  Only the forking thread survives in the child, and rcu's state
 * crosses the fork as a fuzzy snapshot: any other thread may have held
 * one of rcu's locks (the reclaimer rescans under __rcu.lock every
 * millisecond while it waits, a reader wakes a writer under the park
 * lock, a retire or a free holds a slab's chunk lock), may have been
 * half way through linking a slot into the registry or a record into a
 * bucket, and may have been inside a read side.  On a weakly ordered
 * CPU the child can even see a list head without the stores that filled
 * in the node it points at.
 *
 * So the child does not repair that state, it DISCARDS AND REBUILDS it.
 * The work splits in two, because of what a fork handler may do:
 *
 *   - __rcu_atfork_child, inside fork(), only STORES.  It assigns the
 *     static initializer to every lock and condition variable and sets
 *     __rcu_forked.  It makes no call, not even to read a thread-local
 *     (in a shared library a TLS reference compiles to a call to
 *     __tls_get_addr, which can allocate for a dlopen'd module), and
 *     walks no list, because a list it walked might be the torn one.
 *
 *   - __rcu_fork_rebuild, outside fork() on the child's first rcu
 *     operation that reads shared state, does everything that needs a
 *     lock, a thread-local or a traversal.
 *
 * Why the handler cannot do more: FreeBSD's pthread_cond_init allocates
 * with the public, interposable calloc, and libthr runs child handlers
 * in registration order, so this handler, registered at load, runs
 * before the child handler of any allocator that registered later,
 * while that allocator's prepare still holds its lock.  A handler that
 * allocated would hang every fork child of every program that links
 * libxtc.  There is also no prepare handler, for the mirror-image
 * reason: a prepare handler that took an rcu lock would deadlock the
 * PARENT inside fork() against an allocator that registered after
 * libxtc, since a thread can hold an rcu lock across an allocation
 * (__chunk_new under a slab's chunk lock) while that allocator's
 * earlier-run prepare waits for it.  Both failures were measured; see
 * .agent/p169/REREVIEW-lts218.md.
 *
 * What the child keeps, and what it drops, is the contract in
 * xtc_rcu(3): the read sides of the forking thread and of every fiber
 * whose slot was first registered on that thread stand in the child,
 * because the child can still run them and they will unlock; every
 * other slot is dropped, because the thread it belongs to does not
 * exist in the child and would never unlock; inherited retirements are
 * leaked without running a single free function, as the blocking pool
 * leaks its inherited queue, because their callbacks may need threads,
 * loops or locks the child does not have.
 */
#if !defined(_WIN32)
/*
 * fork child: assign the static initializers, and nothing else.  A
 * condition variable's waiters are gone with their threads, and a
 * mutex's holder may be too, so a fresh object is the only correct
 * state; on FreeBSD these initializers are NULL and the objects are
 * built again on first use, outside fork().  Every store here is plain:
 * the child is single-threaded at this point.
 */
static void
__rcu_atfork_child(void)
{
	static const pthread_mutex_t mtx0 = PTHREAD_MUTEX_INITIALIZER;
	static const pthread_cond_t cv0 = PTHREAD_COND_INITIALIZER;

	__rcu.lock = mtx0;
	__rcu_park_lock = mtx0;
	__rcu_park_cv = cv0;
	__rcu_async.lock = mtx0;
	__rcu_async.cv = cv0;
	__rcu_slab_init_lock = mtx0;
	__rcu_forked = 1;
}

/*
 * Rebuild the child's rcu state.  Runs outside fork(), single-threaded
 * (the child cannot have started a thread without returning from fork
 * first, and __rcu_fork_check is on every path that could be the first
 * to run on a new thread), so it takes no lock and every access is
 * plain.
 *
 * The registry is rebuilt from the slots the forking thread owns, which
 * is the one set the child can reason about: that thread wrote the list
 * itself, before the fork, and is the thread now running here.  Kept
 * are its own slot, the slots of the fibers whose first read-side ran
 * on it, and the slot of the task running right now (a fiber that
 * migrated to this thread and is the current one can still unlock, so
 * ambiguity is resolved by keeping: a dead slot kept costs liveness,
 * a live slot dropped is a use-after-free).  Everything else is
 * dropped, registry links, fiber hash table, buckets, async list and
 * all, without a free: those records came from the two rcu slabs, which
 * this abandons, and running a free function here would run application
 * code the child did not ask for.
 *
 * Abandoning the slabs rather than destroying them is deliberate: a
 * slab's chunk lock may be inherited held, and xtc_slab_destroy would
 * take it and hang.  The child's first allocation creates fresh ones
 * (__rcu_slabs_ensure, whose init lock the handler reset).
 *
 * The generation bump retires every cached slot pointer in the process,
 * so a thread or fiber whose slot was dropped looks one up again
 * instead of writing into a record this no longer tracks.  The kept
 * slots are re-tagged with the new generation, and marked inherited so
 * xtc_rcu_fini leaks them instead of returning them to a slab they do
 * not come from.
 *
 * NB: a kept slot is left at whatever nest and active_epoch it had.
 * That is the point of keeping it: the read side its fiber or this
 * thread holds stands in the child and ends when that reader unlocks.
 * A dropped slot's reader, by contrast, gets a fresh slot from the
 * refresh, and the unlock closing its old read side lands on nest 0,
 * which xtc_rcu_read_unlock ignores (the H1b guard there).
 */
static void
__rcu_fork_rebuild(void)
{
	struct rcu_tls *keep = NULL, *t, *next;
	xtc_task_t *cur;
	uint32_t old_gen, new_gen;
	int b;

	__rcu_forked = 0;
	old_gen = xtc_atomic_load_u32(&__rcu_gen, xtc_mo_relaxed);

	/*
	 * The kept set: this thread's owner list, plus the slot of the task
	 * running right now if the list does not already hold it.  Both are
	 * taken only when tagged with the current generation; an older tag
	 * names a slot xtc_rcu_fini freed.  The search is linear over a
	 * list whose length is this thread's live fibers, and it runs once
	 * per fork child.
	 */
	if (__rcu_self.owned_gen == old_gen)
		keep = __rcu_self.owned;
	cur = __xtc_current_task();
	if (cur != NULL && cur->rcu_slot != NULL && cur->rcu_gen == old_gen) {
		for (t = keep; t != NULL && t != cur->rcu_slot; t = t->own_next)
			;
		if (t == NULL) {
			t = cur->rcu_slot;
			t->own_next = keep;
			keep = t;
		}
	}

	/* Everything the child does not keep, dropped without a free. */
	__rcu.registry = NULL;
	for (b = 0; b < XTC_RCU_FTBL_SIZE; b++)
		__rcu_ftbl[b] = NULL;
	for (b = 0; b < XTC_RCU_NBUCKETS; b++)
		__rcu.buckets[b] = NULL;
	__rcu_async.head = NULL;
	__rcu_async.batch = NULL;
	__rcu_async.running = 0;
	__rcu_async.stop = 0;
	__rcu_async.sleeping = 0;
	xtc_atomic_store_i32(&__rcu_async.pending, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&__rcu_waiters, 0, xtc_mo_relaxed);
	xtc_atomic_store_u64(&__rcu_wait_epoch, 0, xtc_mo_relaxed);
	__rcu_park_gen = 0;

	/*
	 * The slabs are abandoned, so the records the child keeps are the
	 * only ones left pointing into them.  A kept slot is marked so
	 * fini leaks it; the slab objects themselves are unmapped with the
	 * child's address space.
	 */
	xtc_atomic_store_ptr(&__rcu_tls_slab, NULL, xtc_mo_relaxed);
	xtc_atomic_store_ptr(&__rcu_retired_slab, NULL, xtc_mo_relaxed);

	/*
	 * Only the slotless read sides this thread entered itself survive:
	 * the others belonged to threads the child does not have.  A fiber
	 * keeps its count in its task, so a kept fiber's count is already
	 * right and is not touched here.
	 */
	xtc_atomic_store_i32(&__rcu_noslot, __rcu_self.noslot,
	    xtc_mo_relaxed);
	xtc_atomic_store_i32(&__rcu_noslot_thr, __rcu_self.noslot,
	    xtc_mo_relaxed);

	/*
	 * The bump retires every cached slot pointer in the process, so a
	 * thread or fiber whose slot was dropped looks one up again instead
	 * of writing into a record this no longer tracks.  Only a cache
	 * that names a KEPT slot is re-tagged: one that was already stale
	 * (its generation is not old_gen) names a slot xtc_rcu_fini freed,
	 * and re-tagging it would hand that freed record back to a reader.
	 * Leaving it stale is what the generation mechanism already does
	 * with it.  Single-threaded here, so the release store is only for
	 * the threads the child starts later.
	 */
	new_gen = old_gen + 1u;
	for (t = keep; t != NULL; t = next) {
		size_t h;
		next = t->own_next;
		t->inherited = 1;
		t->next = __rcu.registry;
		__rcu.registry = t;
		if (t->owner != NULL) {
			h = __rcu_ftbl_hash(t->owner);
			t->tbl_next = __rcu_ftbl[h];
			__rcu_ftbl[h] = t;
		}
	}
	__rcu_self.owned = keep;
	__rcu_self.owned_gen = new_gen;
	if (__rcu_self.slot != NULL && __rcu_self.gen == old_gen)
		__rcu_self.gen = new_gen;
	if (cur != NULL && cur->rcu_slot != NULL && cur->rcu_gen == old_gen)
		cur->rcu_gen = new_gen;
	xtc_atomic_store_u32(&__rcu_gen, new_gen, xtc_mo_release);
}

/*
 * Rebuild if this process is a fork child that has not yet.  Called at
 * the top of every rcu entry point that reads state the fork could have
 * torn, which is every one that takes a lock or walks a list:
 *
 *   xtc_rcu_fini            (registry, buckets, async list, slabs)
 *   xtc_rcu_init            (takes __rcu.lock)
 *   xtc_rcu_retire          (buckets, under __rcu.lock)
 *   xtc_rcu_retire_async    (async list, under its lock)
 *   xtc_rcu_synchronize     (registry scan, buckets)
 *   __xtc_rcu_task_gone     (a task's cached slot, and the wake)
 *   the read-side slow path  (__rcu_reader_slot's refresh: the fiber
 *                             hash table and the registry; the fast
 *                             path, a cached slot of the current
 *                             generation, is left alone, which is what
 *                             keeps a kept reader's unlock correct)
 *
 * xtc_rcu_current_epoch and __xtc_rcu_leaked are not on the list: they
 * read one word and are informational.  The epoch itself needs no
 * repair; it is a plain counter, and a child continuing from the
 * parent's value is correct.
 */

/*
 * Register the fork handler when the library is loaded: before main for
 * a program linked with it, before dlopen returns for a plugin, so
 * every later fork runs it.  Registering on first use left a window: a
 * fork that raced the registration, or one before it while another
 * thread held an rcu lock, left the child with a lock held and nothing
 * to reset it.  If the registration fails (out of memory at load) a
 * fork child inherits the state untouched, so xtc_rcu_retire_async
 * refuses with XTC_E_RESOURCE rather than start a reclaimer whose locks
 * such a child could inherit.  The same shape as the blocking pool's
 * (blocking.c) and the slab registry's (slab.c).
 */
static int __rcu_atfork_rc = XTC_OK;

__attribute__((constructor)) static void
__rcu_atfork_register(void)
{
	if (pthread_atfork(NULL, NULL, __rcu_atfork_child) != 0)
		__rcu_atfork_rc = XTC_E_RESOURCE;
}
#else
static const int __rcu_atfork_rc = XTC_OK; /* no fork */
#endif

/*
 * Start the reclaimer if this process has none: the thread, or in a
 * simulator build a fiber on the caller's loop.  Caller holds the lock.
 */
static int
__rcu_async_start(void)
{
	int rc;

	if (__rcu_async.running)
		return XTC_OK;
	if (__rcu_atfork_rc != XTC_OK)
		return __rcu_atfork_rc;
	__rcu_async.stop = 0;
#if defined(XTC_IO_BACKEND_SIM)
	rc = xtc_coro_spawn(__xtc_current_loop, __rcu_reclaimer_fiber, NULL,
	    NULL);
#else
	rc = __os_thread_create(&__rcu_async.thr, __rcu_reclaimer, NULL);
#endif
	if (rc != XTC_OK)
		return rc;
	__rcu_async.running = 1;
	return XTC_OK;
}

/*
 * Stop the reclaimer and free what it had not yet freed: called by
 * xtc_rcu_fini, under its contract (no readers).  The thread finishes
 * its pass (its synchronize sees no readers), then exits; what is left
 * on the list is freed here.  A simulator build has no thread to join.
 */
static void
__rcu_async_stop(void)
{
	struct retired *rest;
	int join;

	(void)__xtc_mtx_lock(&__rcu_async.lock);
	join = __rcu_async.running;
	__rcu_async.stop = 1;
	(void)pthread_cond_broadcast(&__rcu_async.cv);
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
#if !defined(XTC_IO_BACKEND_SIM)
	if (join)
		(void)__os_thread_join(&__rcu_async.thr, NULL);
#else
	(void)join;
#endif
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	__rcu_async.running = 0;
	__rcu_async.stop = 0;
	rest = __rcu_async.head;
	__rcu_async.head = NULL;
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	__rcu_async_freed(__rcu_free_list(rest));
}

/* 1 while a reclaimer runs or records are pending on its list. */
static int
__rcu_async_busy(void)
{
	int busy;

	(void)__xtc_mtx_lock(&__rcu_async.lock);
	busy = __rcu_async.running || __rcu_async.head != NULL;
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return busy;
}

/*
 * Where xtc_rcu_retire_async hands its record: to the reclaimer (1), or
 * to a plain xtc_rcu_retire (0).  In a simulator build there is no
 * thread: a call on a fiber of a run goes to the run's reclaimer fiber,
 * and any other call is a plain retire, freed by a later synchronize on
 * whatever thread makes it.  A native build cannot run the simulator,
 * but xtc_sim_activate exists in every build, so an activation there is
 * a plain retire too.
 */
static int
__rcu_async_reclaims(void)
{
#if defined(XTC_IO_BACKEND_SIM)
	return __xtc_sim_active() && __xtc_current_task() != NULL &&
	    __xtc_current_loop != NULL;
#else
	return !__xtc_sim_active();
#endif
}

/*
 * Refuse a retire_async above RCU_ASYNC_MAX_PENDING: XTC_E_AGAIN, p is
 * still the caller's.  Reported as an XTC_TAIL_LIFECYCLE_DROP event with
 * detail XTC_E_AGAIN, so a refusal storm is visible in xtc_tail.
 */
RCU_SLOW static int
__rcu_async_refuse(void)
{
	__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_LIFECYCLE_DROP,
	    __xtc_sender_pid(), (uint64_t)(int64_t)XTC_E_AGAIN);
	return XTC_E_AGAIN;
}

int
xtc_rcu_retire_async(void *p, xtc_rcu_free_fn fn)
{
	struct retired *r;
	int heap, rc;

	if (p == NULL || fn == NULL)
		return XTC_E_INVAL;
	__rcu_fork_check();
	if (!__rcu_async_reclaims()) {
		xtc_rcu_retire(p, fn);
		return XTC_OK;
	}
	if (xtc_atomic_load_i32(&__rcu_async.pending, xtc_mo_relaxed) >=
	    RCU_ASYNC_MAX_PENDING)
		return __rcu_async_refuse();
	__rcu_slabs_ensure();
	r = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_retired_slab,
	                        xtc_mo_seq_cst),
	    sizeof *r, "rcu.retire_oom", &heap);
	if (r == NULL)
		return XTC_E_NOMEM;
	r->heap = heap;
	r->p = p;
	r->fn = fn;
	/* F_U, as in xtc_rcu_retire: the unlink before the epoch read. */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	r->epoch = xtc_atomic_load_u64(&__rcu.epoch, xtc_mo_seq_cst);
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	if (__rcu_async.pending >= RCU_ASYNC_MAX_PENDING)
		rc = XTC_E_AGAIN;
	else
		rc = __rcu_async_start();
	if (rc != XTC_OK) {
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		__rcu_rec_free(xtc_atomic_load_ptr(&__rcu_retired_slab,
		                   xtc_mo_seq_cst),
		    r, r->heap);
		return rc == XTC_E_AGAIN ? __rcu_async_refuse() : rc;
	}
	r->next = __rcu_async.head;
	__rcu_async.head = r;
	xtc_atomic_store_i32(&__rcu_async.pending, __rcu_async.pending + 1,
	    xtc_mo_relaxed);
	/* Only a sleeping thread waits on the cv; one in a pass takes the
	 * list again when it ends. */
	if (__rcu_async.sleeping)
		(void)pthread_cond_signal(&__rcu_async.cv);
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return XTC_OK;
}

uint64_t
xtc_rcu_current_epoch(void)
{
	return xtc_atomic_load_u64(&__rcu.epoch, xtc_mo_acquire);
}

/* Test-only (not PUBLIC): retirements leaked because they could not be
 * recorded. */
uint64_t
__xtc_rcu_leaked(void)
{
	return xtc_atomic_load_u64(&__rcu_leaked, xtc_mo_relaxed);
}
