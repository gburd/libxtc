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
 *	so only a fiber's first read-side takes __rcu_lock; later ones
 *	cost one out-of-line load more than a thread's.  Off a fiber
 *	(OS threads, the blocking pool) the path is __rcu_self +
 *	sched_yield.
 */

#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_rcu.h"
#include "xtc_slab.h"
#include "xtc_log.h"    /* the conservative-fork warning */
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
#include "xtc_dump.h"   /* XTC_PANIC: xtc_rcu_fini with a live domain */

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

#define XTC_RCU_NBUCKETS  4

/*
 * Inlined even at -O0.  The fork child handler may make no call at all
 * (see the fork section), and a static helper it uses is a real call
 * until the optimizer inlines it: gcc -O0 emitted calls to
 * __rcu_tp_key and __rcu_ftbl_hash from the handler.  These two are
 * therefore forced, so an unoptimized build is as call-free as -O2.
 */
#if defined(__GNUC__) || defined(__clang__)
#define RCU_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define RCU_ALWAYS_INLINE inline
#endif

/*
 * Copy `src` over `dst` without a memcpy call.  The fork child handler
 * resets each mutex and condition variable by assigning its static
 * initializer, and a plain struct assignment compiles to a call: clang
 * -O0 emitted six `call memcpy` from the handler, one per object.  A
 * pthread_mutex_t is 40 bytes on glibc and a pthread_cond_t 48, with a
 * layout that differs by platform, so there are no portable fields to
 * write out one by one; a byte copy through volatile is the portable
 * equivalent.  Volatile accesses must be performed exactly as written,
 * so no compiler may turn this back into a call.
 *
 * The _Static_assert restores the check the macro took away.  A plain
 * `dst = src` does not compile on mismatched types, where a byte copy
 * of sizeof(dst) silently truncates or overruns instead.  Every call
 * site passes matching types; this keeps it so.
 */
#define RCU_ASSIGN_NOCALL(dst, src)                                            \
	do {                                                                   \
		const volatile unsigned char *s_ =                             \
		    (const volatile unsigned char *)&(src);                    \
		volatile unsigned char *d_ = (volatile unsigned char *)&(dst); \
		size_t n_ = sizeof(dst);                                       \
		_Static_assert(sizeof(dst) == sizeof(src),                     \
		    "RCU_ASSIGN_NOCALL: dst and src differ in size");          \
		while (n_-- > 0)                                               \
			*d_++ = *s_++;                                         \
	} while (0)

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
	 * holds __rcu_lock at registration, and never again; read by the
	 * fork child's rebuild, which runs single-threaded.
	 */
	struct rcu_tls   *own_next;
	/*
	 * Kept by a fork child's rebuild (__rcu_atfork_child): the record
	 * came from the slab the child abandoned, so xtc_rcu_fini leaks it
	 * instead of returning it to the slab it no longer belongs to.
	 */
	int inherited;
	int heap;                         /* from the heap, not the slab */
	/*
	 * The fiber this slot was registered for can never run again, so
	 * `owner` names a task struct the event layer may already have
	 * freed: xtc_loop_destroy frees every task still on all_tasks, and
	 * __xtc_task_free frees one outright when its loop is gone or the
	 * free list is at its cap.  Set by __xtc_rcu_task_gone, which the
	 * loop calls on every route out of a fiber, and cleared when a
	 * recycled task struct takes the slot over (__rcu_fiber_slot).  A
	 * fork child's rebuild must neither dereference `owner` nor keep
	 * the slot: its read side ended when the fiber did.
	 */
	int owner_gone;
	/*
	 * The domain this slot publishes into.  A reader needs one slot per
	 * domain it enters, because two read sides on different domains can
	 * overlap and each publishes its own domain's epoch; the slot is on
	 * that domain's registry and nowhere else.  Part of the fiber-table
	 * key alongside `owner`.
	 */
	struct rcu_state *dom;
};

struct retired {
	void              *p;
	xtc_rcu_free_fn    fn;
	struct retired    *next;
	uint64_t epoch; /* the global epoch it was retired in */
	int heap; /* from the heap, not the slab */
};

/*
 * One reclamation domain: an epoch, the readers registered against it, and
 * what was retired in it.  Every field here is per domain, and nothing
 * outside this struct is: the slabs the records come from, the registry
 * generation, the owner table and the reclaimer thread are process-wide and
 * shared, because they are about the PROCESS's memory and threads rather than
 * about any one domain's grace periods.  `xtc_rcu_domain_t` is this struct.
 *
 * The default domain is the static __rcu below, so the global API is this
 * same code with `d` fixed, and there is exactly one implementation of each
 * operation.
 */
struct rcu_state {
	uint64_t epoch;
	struct rcu_tls    *registry;      /* guarded by __rcu_lock */
	struct retired    *buckets[XTC_RCU_NBUCKETS]; /* by __rcu_lock */
	/*
	 * xtc_rcu_retire_async's records FOR THIS DOMAIN: pending on
	 * async_head, and the reclaimer's current pass on async_batch.  Per
	 * domain because the reclaimer waits out a grace period of the
	 * domain a batch was retired in and of no other, so the lists have
	 * to be separable; guarded by __rcu_async.lock, as the one shared
	 * list was.
	 */
	struct retired    *async_head;
	struct retired    *async_batch;
	/*
	 * 1 while this array slot is a domain a caller may name: always for
	 * the default domain, and between create and destroy for every
	 * other.  Guarded by __rcu_lock, which is also what makes create's
	 * search for a free slot atomic.
	 */
	int                live;
	int                inited;
	/*
	 * Read-sides entered against this domain with no reader slot (both
	 * the slab and the heap failed).  synchronize waits while nonzero.
	 * See the block comment at __rcu_noslot_enter.
	 */
	int                noslot;
	int                noslot_thr;    /* the share entered off a fiber */
	/*
	 * Parking: a writer waiting out this domain's readers.  Per domain,
	 * so a writer on one domain is never woken by a reader of another
	 * (which is the whole point of a domain), and so one domain's stuck
	 * reader cannot hold another's waiter asleep.  See the "Parking"
	 * block comment.
	 */
	int                waiters;       /* parked, or about to park */
	uint64_t           wait_epoch;    /* the highest old a waiter waits out */
	pthread_mutex_t    park_lock;
	pthread_cond_t     park_cv;
	uint64_t           park_gen;      /* bumped by each wake, under park_lock */
};

/*
 * The epoch starts at 1, never 0: a reader publishes the current epoch
 * into its active_epoch and 0 there means "not in a read side", so a
 * reader entering at epoch 0 was invisible to synchronize and could have
 * its object freed under it.  xtc_rcu_fini resets to the same start.
 */
#define XTC_RCU_EPOCH_START 1

/*
 * Every domain, live or not: a FIXED ARRAY OF STRUCTS, which is the one
 * decision the rest of this file's domain handling rests on.
 *
 * Why an array rather than a list: a fork child's handler must reset every
 * domain and may make no call at all (see __rcu_atfork_child), so it can
 * neither allocate nor take a lock to walk a dynamic structure.  A fixed
 * array it scans with plain loads, with the bound a compile-time constant.
 *
 * Why the structs themselves rather than pointers to heap domains: a domain
 * is named by a reader's cached (domain, slot) pair, by every slot's `dom`,
 * by a parked writer's condvar and by the reclaimer's rotation, and freeing
 * one would leave all four naming dead memory.  Here the storage outlives
 * the process, so xtc_rcu_domain_destroy RECYCLES a slot (live = 0) instead
 * of freeing it: a stale handle names a struct that still exists, which turns
 * the whole class of dangling-domain bugs into ordinary misuse.  It also
 * means create allocates nothing, so it cannot fail for memory, and it is
 * safe under the simulator with no allocator question to answer.  The price
 * is XTC_RCU_DOMAINS * sizeof(struct rcu_state) of BSS, about 12 KiB.
 *
 * Element 0 is the default domain, live and statically initialized before any
 * other code runs; the global API is this element.  The others are zero at
 * load, so their park_lock and park_cv are NOT valid mutex objects until
 * xtc_rcu_domain_create assigns the initializers into them.
 */
#define XTC_RCU_DOMAINS 64
static struct rcu_state __rcu_domains[XTC_RCU_DOMAINS] = {
	{
		XTC_RCU_EPOCH_START,              /* epoch */
		NULL,                             /* registry */
		{ 0 },                            /* buckets */
		NULL, NULL,                       /* async_head, async_batch */
		1,                                /* live */
		0,                                /* inited */
		0, 0,                             /* noslot, noslot_thr */
		0, 0,                             /* waiters, wait_epoch */
		PTHREAD_MUTEX_INITIALIZER,        /* park_lock */
		PTHREAD_COND_INITIALIZER,         /* park_cv */
		0                                 /* park_gen */
	}
};

/* The default domain: what a NULL domain argument and every global entry
 * point mean. */
#define __rcu (__rcu_domains[0])

/*
 * The one registry mutex, process-wide and NOT per domain.  It guards every
 * domain's registry list and buckets, the fiber-slot table, the owner table
 * and the owner lists.
 *
 * A per-domain lock looked natural and is wrong here twice over.  It would
 * not buy the isolation a domain exists for, which is about EPOCHS: this lock
 * is held for a registry scan or for bucket surgery and never across a grace
 * period (__rcu_drain releases it between rescans), so a domain whose readers
 * never leave does not hold it.  And registering a slot has to link it into
 * the domain's registry AND into the process-wide fiber table and owner list,
 * so a per-domain lock would mean taking two locks where the file has always
 * taken one, with an order to get right and nothing gained.  The cost of
 * sharing it is that two domains' scans serialise for the length of a scan,
 * which two writers on one domain already do.
 */
static pthread_mutex_t __rcu_lock = PTHREAD_MUTEX_INITIALIZER;
/*
 * This thread's reader slot and the __rcu_gen it was registered in, in
 * one thread-local so the read-side fast path reaches one TLS block.
 * xtc_rcu_fini frees every slot but can clear only its caller's
 * pointer; another thread learns its slot is gone from the generation.
 */
struct rcu_self {
	struct rcu_tls *slot;
	uint32_t gen;
	/* The domain `slot` belongs to: the cached half of the (domain, slot)
	 * pair the read-side fast path compares (see __rcu_reader_slot). */
	struct rcu_state *slot_dom;
	int noslot; /* nesting of read-sides entered without a slot */
	/* The domain that nesting belongs to (NULL: the default), so the
	 * leave gives the count back where the enter took it. */
	struct rcu_state *noslot_dom;
	/*
	 * Every slot this thread registered, newest first, linked through
	 * own_next: its own and those of the fibers whose first read-side
	 * ran on it.  A fork child keeps the read sides on the forking
	 * thread's list and drops the rest, which is the only way it can
	 * tell a slot that can still be unlocked in the child from one
	 * belonging to a thread the fork did not copy (see
	 * __rcu_atfork_child).  owned_gen is the registry generation the
	 * list was built in: xtc_rcu_fini frees every slot and bumps
	 * __rcu_gen, so an older generation names freed memory and the
	 * list starts over.  One slot is on at most one thread's list,
	 * because __rcu_fiber_slot hands out an existing slot without
	 * moving it: the list is "first registered here", not "running here
	 * now".  So a fiber that migrated AWAY from the forking thread is
	 * still kept (its slot is on this list, and this thread exists in
	 * the child to unlock it), while one that migrated TO it is not
	 * (xtc_rcu(3) says so).  Keeping the migrated-away fiber is the
	 * safe direction: a slot kept that could have been dropped only
	 * delays grace periods, where the reverse is a use-after-free.
	 */
	struct rcu_tls *owned;
	uint32_t owned_gen;
	/*
	 * This thread's owner-table entry (see struct rcu_owner): the index
	 * it claimed, and whether it holds one.  Only the owning thread
	 * touches them.
	 */
	size_t owner_slot;
	int owner_claimed;
};
static XTC_THREAD_LOCAL struct rcu_self __rcu_self;

/*
 * The owner table: how a fork child's handler finds the forking
 * thread's slots WITHOUT reading a thread-local.
 *
 * The handler runs inside fork() and so may make no call at all (see
 * the fork section at the end of this file), and in a shared library a
 * thread-local reference compiles to a call to __tls_get_addr, which
 * can allocate for a dlopen'd module.  So __rcu_self is unreachable
 * there.  Instead every thread that registers a slot also claims one
 * entry in this table, keyed on its THREAD POINTER, which the handler
 * can read with a single instruction; the entry points at the head of
 * that thread's owner list, so the handler can walk it.
 *
 * WHAT MAKES A KEY USABLE.  A target may take the eager path only when
 * all three of these have been MEASURED on it, not assumed:
 *   1. the read is call-free (one register read, at -O0 and -O2);
 *   2. the value is distinct for every thread alive at one time;
 *   3. in a fork child's handler it equals the forking thread's value.
 * Call-free alone is NOT enough, and the trap is real: on arm64 Darwin
 * __builtin_thread_pointer() compiles to a plain `mrs x8, TPIDR_EL0`,
 * yet it returns the same constant (0x1005 on 15.8.3) on every thread,
 * because Darwin keeps the CPU number there rather than a TLS base.  A
 * key like that collides every thread onto one entry, so a child would
 * keep the WRONG thread's read sides, which is worse than keeping none.
 * That is why the spelling below is explicit per target and never "the
 * builtin if it compiles"; the measurements are in
 * .agent/p169/NOTES-rcusup.md.
 *
 * A FOURTH property, measured for the same reason, is what rules out a
 * key that drifts onto another live thread's value -- the one shape no
 * runtime check can catch (see __rcu_owner_claim and the handler's
 * live-match count for the three it does).  On every target below the
 * key IS the platform libc's own thread-identity register, in a FIXED
 * relation to pthread_self() across every live thread, for each
 * thread's whole life, and across a fork:
 *   x86-64 glibc      the key IS pthread_self()
 *   x86-64 FreeBSD    word 2 of the TCB the key names IS pthread_self()
 *   x86-64 illumos    pthread_self() is an id; 32-bit word 49 of the
 *                     key's ulwp_t holds it
 *   x86-64 Darwin     the key IS pthread_self()
 *   aarch64 ELF       key - pthread_self() == +1824, constant
 *   aarch64 Darwin    +224 constant, and TSD slot 0 (__TSD_THREAD_SELF)
 *                     IS pthread_self()
 *   riscv64 ELF       key - pthread_self() == +1856, constant
 * So a key that moved would break pthread_self() and every TLS access
 * for the whole process before it reached rcu: the drift is a shape
 * these platforms cannot produce without breaking themselves first.
 *
 * A target with no verified key gets no definition, takes the
 * conservative path (__rcu_tp_key returns NULL, the child keeps no read
 * sides), and says so once at runtime.  That is a compile-time
 * decision, so a new platform cannot silently inherit a colliding key.
 * Defining XTC_RCU_NO_TP_KEY forces that path on a target that HAS a
 * key, which is how a host like this one tests it (see the first arm).
 */
#if !defined(_WIN32)
#if defined(XTC_RCU_NO_TP_KEY)
/*
 * Forced conservative, for the build that tests this path.  Every
 * target without a verified key ships it as its ONLY path -- 32-bit
 * x86, arm32, POWER, s390x, riscv32 -- so it needs a test, and a test
 * needs a way to reach it on a host that has a key.  First in the
 * chain, so it overrides every arm below.
 */
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	return NULL;
}
#elif defined(__x86_64__) && !defined(__APPLE__)
#define XTC_RCU_TP_KEY 1 /* x86-64 ELF: glibc, musl, FreeBSD, illumos */
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	void *p;
	__asm__ __volatile__("movq %%fs:0, %0" : "=r"(p));
	return p;
}
#elif defined(__x86_64__) && defined(__APPLE__)
/*
 * x86-64 Darwin.  %gs:0 is the TLS base, where arm64 Darwin keeps the
 * CPU number in TPIDRRO_EL0 (see above), so the builtin's trap does not
 * apply here -- but the rule above asks for measurement, not for an
 * argument.  Measured on 15.8.3 under Rosetta on qmac1: call-free (one
 * `movq %gs:0` at -O0 through -O3 with RCU_ALWAYS_INLINE, and at -O1
 * and up without it), distinct across 8 live threads, unchanged over
 * 2,000,000 reads each with the low 4 bits 0, and equal to the forking
 * thread's value inside a real pthread_atfork child handler across 50
 * forks.
 */
#define XTC_RCU_TP_KEY 1
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	void *p;
	__asm__ __volatile__("movq %%gs:0, %0" : "=r"(p));
	return p;
}
#elif defined(__aarch64__) && defined(__APPLE__)
/*
 * arm64 Darwin.  TPIDRRO_EL0, not the builtin (see above).  Its low
 * bits held the CPU id in older Darwin releases, which would make a
 * migrating thread change key; measured stable per thread on 15.8.3
 * (8 threads, 4,000,000 reads each, 0 changes, low 3 bits 0).  The
 * runtime collision check below is what catches a future change.
 */
#define XTC_RCU_TP_KEY 1
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	void *p;
	__asm__ __volatile__("mrs %0, tpidrro_el0" : "=r"(p));
	return p;
}
#elif defined(__aarch64__)
#define XTC_RCU_TP_KEY 1 /* aarch64 ELF */
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	void *p;
	__asm__ __volatile__("mrs %0, tpidr_el0" : "=r"(p));
	return p;
}
#elif defined(__riscv) && __riscv_xlen == 64
#define XTC_RCU_TP_KEY 1 /* riscv64 ELF */
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	void *p;
	__asm__ __volatile__("mv %0, tp" : "=r"(p));
	return p;
}
#else
/* No verified key on this target: the conservative path. */
static RCU_ALWAYS_INLINE void *
__rcu_tp_key(void)
{
	return NULL;
}
#endif

/*
 * One entry per thread that has registered a reader slot.  A thread
 * claims an entry on its first registration, under __rcu_lock, and is
 * the only writer of it afterwards; it clears the entry when it exits.
 *
 * `owned` points INTO the thread's rcu_self (its owner-list head), not
 * at a copy, so the list the handler walks is always the current one
 * and the owner needs no second write per registration.  That is safe
 * because the entry is cleared at thread exit, before the thread-local
 * block goes away.
 *
 * Holding a POINTER to the thread's rcu_self is what makes the eager
 * handler possible at all.  The handler may not reference a
 * thread-local (that compiles to a __tls_get_addr call), but a pointer
 * captured in the parent is just an address: fork copies the address
 * space, so the forking thread's rcu_self sits at the same address in
 * the child, and the handler can both read and write it through this
 * pointer with plain loads and stores.  It needs to do both: to find
 * the owner list, and to re-tag the thread's own cached slot with the
 * new generation, without which the thread's post-fork unlock would
 * land on a fresh slot and leave its kept slot pinned in the registry
 * for good, hanging every later grace period.
 *
 * The thread pointer alone is NOT a durable identity: a thread created
 * after another exits can be handed the exact same pointer (measured on
 * glibc).  So an entry also carries the registry generation it was
 * claimed in, a stale entry is cleared at exit, and when two entries
 * somehow share a key the highest generation wins.
 */
#define XTC_RCU_OWNERS 4096
struct rcu_owner {
	void *key;              /* thread pointer, NULL = free */
	struct rcu_self *self;  /* -> that thread's rcu_self */
	uint32_t gen;
};
static struct rcu_owner __rcu_owners[XTC_RCU_OWNERS];

/*
 * Set once, by the parent, when the eager path cannot be trusted in
 * this process: there is no verified key on this target, the table was
 * full when a thread tried to claim an entry, or two live threads
 * presented the same key.  A fork child then keeps NO read sides (the
 * conservative path) and reports it once.
 *
 * __rcu_forked_cold says a fork child took that path, so the first rcu
 * slow path after it can warn, and which of the reasons it was.  The
 * handler sets it (a plain store, no call) for the two fork-time
 * reasons; __rcu_owner_claim sets KEYMOVED, which is not about a fork at
 * all.  The warning itself happens outside fork(), where logging is
 * allowed.
 */
static int __rcu_owners_off;
#define XTC_RCU_COLD_TABLE 1  /* the table is unusable for this process */
#define XTC_RCU_COLD_STALE 2  /* an entry was found, from an older gen */
#define XTC_RCU_COLD_KEYMOVED 3 /* this thread's own key changed */
static int __rcu_forked_cold;
static int __rcu_owners_warned;
#endif /* !_WIN32 */

/*
 * The registry's generation.  xtc_rcu_fini frees every registered slot
 * and bumps this, so a slot pointer cached by a fiber (task->rcu_slot)
 * or by another thread (__rcu_self) that is older than the current
 * generation names freed memory and is looked up again.  Starts at 1 so
 * a zeroed task or thread (generation 0) never matches.  Written under
 * __rcu_lock; read with acquire, so a reader that sees the new value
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
 * two kinds of bracket.  d->noslot_thr counts the share entered off a
 * fiber, which a fork child drops for the threads it does not have.
 *
 * Both counts are PER DOMAIN (struct rcu_state), because a slotless reader
 * holds off the grace periods of the domain it entered and no other.  A
 * context's own nesting (rcu_self.noslot, task->rcu_noslot) is NOT per
 * domain: it says "this context is in a slotless bracket", and the bracket
 * it is in belongs to one domain, so the context remembers which
 * (rcu_self.noslot_dom, task->rcu_noslot_dom) and gives the count back to
 * that one.
 */

/*
 * Parking (a thread's synchronize behind a long reader).  A thread that
 * has spun RCU_SPIN_NS without the readers draining sets d->waiters
 * and sleeps on d->park_cv; the outermost read_unlock, and a slotless
 * reader's leave, wake it when they see the flag.
 *
 * THE WAKE IS AN OPTIMISATION, NOT A SAFETY PROPERTY, and that is what
 * lets the read side's fast path be cheap.  A waiter's sleep is TIMED
 * (RCU_PARK_NS, then a rescan of the slots), so a wake this code never
 * delivers costs that waiter at most RCU_PARK_NS of extra latency and
 * nothing else: the rescan finds the slot clear and the grace period
 * completes.  No reader's correctness, and no record's lifetime, depends
 * on a wake arriving.  The grace period rests on the slots themselves
 * and on the F_R / F_U / F_W argument above xtc_rcu_synchronize.
 *
 * So xtc_rcu_read_unlock's fast path pays nothing for the wake: it
 * clears its slot with a RELEASE store and reads the flag RELAXED, which
 * leaves the clear and the flag load free to reorder against each other.
 * The reordering a relaxed pair allows is exactly the lost wake above,
 * priced at RCU_PARK_NS.  Buying the wake instead with a store-buffer
 * (Dekker) pair cost 3.72 ns of 7.49 on bench_micro's chash_get cell,
 * i.e. half of the whole read-side regression that pair introduced, for
 * 256-268 us of a synchronize's worst-case tail (measured on a 96-thread
 * x86-64 host, .agent/p170/REPORT-qual-metal.md section 4).  The relaxed
 * form lost no wake in 27 runs over 16,173 long read sides.
 *
 * The leave paths that are NOT the fast path keep the pair, because
 * their own clear is a seq_cst store or RMW anyway and the load is then
 * free: the slotless leave (a seq_cst decrement) and __xtc_rcu_task_gone
 * (a seq_cst store).  The pair's argument, for those: the waiter
 * increments the flag (seq_cst RMW) and runs a seq_cst fence, then
 * rescans the slots; the reader clears, then loads the flag seq_cst.  If
 * the reader's load misses the increment, the load precedes the
 * increment in the seq_cst order S (P0668), so the reader's clear
 * precedes the waiter's fence in S, and the rescan after that fence
 * reads the clear: either the reader wakes the waiter or the waiter sees
 * the slot clear.  Those paths need no fence of their own because the
 * load that must stay after the clear is itself seq_cst (on x86 the
 * clear is a locked instruction; the load a plain mov).
 *
 * A reader wakes only a waiter that can be waiting for it.  A waiter
 * waits for the readers in an epoch <= its old, so before it increments
 * the flag it raises d->wait_epoch to at least old (a relaxed CAS
 * loop; the value only grows).  The outermost unlock reads its own
 * slot's epoch a before it clears the slot, and after its seq_cst load
 * of the flag reads nonzero it wakes only if a <= d->wait_epoch (a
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
 * that found d->wait_epoch already >= old, is sequenced before W, so
 * it happens before the reader's load of d->wait_epoch, which by
 * coherence reads that value or a later one, and the value only grows:
 * the reader reads at least old.  A reader with a <= old therefore
 * wakes; a reader with a > old is not one this waiter waits for.  A
 * value left large by an earlier waiter (or by two waiters with
 * different olds) only causes extra wakes.  xtc_rcu_fini and the fork
 * child reset it to 0, with no waiter.
 */
#define RCU_SPIN_NS (50LL * 1000)
#define RCU_PARK_NS (1LL * 1000 * 1000)
/*
 * The flag, the wait epoch, the park lock, the condvar and the park generation
 * are all FIELDS OF struct rcu_state (per domain): a writer waiting out one
 * domain's readers must not be woken by a reader of another, which is the
 * property a domain exists to give.  The names below are d->waiters,
 * d->wait_epoch, d->park_lock, d->park_cv and d->park_gen.
 */

/* Retirements that could not be recorded, and so were leaked.  Process-wide,
 * not per domain: it counts allocation failures, which say nothing about any
 * one domain's grace periods. */
static uint64_t __rcu_leaked;

/*
 * xtc_rcu_retire_async.  Its records sit on their domain's own list, each
 * stamped with the epoch it was retired in, and only the reclaimer
 * thread frees them: a reader's thread never runs one of their free
 * functions, even if it calls xtc_rcu_synchronize itself.  The thread
 * starts on the first retire_async, and sleeps until there is work.
 * Each pass detaches ONE DOMAIN's list, synchronizes THAT DOMAIN until
 * one of its own calls returns a new_e two past the newest record's stamp
 * (a record stamped e is safe at e + 2 of a call that drained, as in a
 * bucket), and frees the batch with no lock held, so a free function
 * may call into xtc_rcu (retire, retire_async, synchronize; not
 * xtc_rcu_fini).  The lists hold at most RCU_ASYNC_MAX_PENDING records in
 * total; a call above that returns XTC_E_AGAIN.
 *
 * ONE RECLAIMER FOR THE WHOLE PROCESS, rotating over the domains, not a
 * thread per domain: a domain per model means a thread per model, and
 * davros swaps models continually.  __rcu_reclaim_pass has the rotation
 * and the starvation argument.
 *
 * fork: see __rcu_atfork_child.  xtc_rcu_fini stops the thread and
 * frees every pending record before it returns.
 */
struct rcu_async {
	pthread_mutex_t lock;  /* guards everything below, and every
	                        * domain's async_head and async_batch */
	pthread_cond_t cv;     /* work, or stop */
	__os_thread_t thr;
	int running; /* thr exists in this process */
	int stop;
	int sleeping; /* the thread waits on cv */
	int pending;  /* records on every head and batch; read relaxed off
	               * the lock */
	/*
	 * Where the next pass starts its rotation, so a domain that cannot
	 * drain is not retried ahead of the others every pass.  Only the
	 * reclaimer writes it, under the lock.
	 */
	int next_dom;
};
static struct rcu_async __rcu_async = { PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_COND_INITIALIZER, { NULL }, 0, 0, 0, 0, 0 };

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
static void __rcu_async_reclaim_domain(struct rcu_state *d);
static int __rcu_async_other_pending(const struct rcu_state *self);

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
 * the xtc_task_t pointer, guarded by __rcu_lock (same lock that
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
static struct rcu_tls *__rcu_ftbl[XTC_RCU_FTBL_SIZE];  /* guarded by __rcu_lock */

static RCU_ALWAYS_INLINE size_t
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
	__os_alloc_unowned_enter();     /* process-wide caches */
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
	__os_alloc_unowned_leave();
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

	if (xtc_inject_has_attachment(oom_point))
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
 * Report once that this process cannot keep a fork child's inherited
 * read sides, so its dropped read sides are explainable rather than
 * mysterious.  Called from the registration slow path, never from the
 * handler: this logs, and a fork handler may not.
 *
 * The three reasons are told apart because they mean different things to
 * an embedder.  COLD_TABLE says the eager path is off for this whole
 * process and every later fork keeps nothing either; COLD_STALE says
 * this one fork found the forking thread's owner entry but from an
 * earlier registry generation, so that thread had registered no slot
 * since xtc_rcu_fini last freed them and there was nothing current to
 * keep.  The second is benign today (fini's contract makes it so), and
 * it is reported anyway because it is the only tell if a future change
 * makes the handler reject an entry it should have trusted -- which is
 * exactly how the owner entry's missing generation re-stamp stayed
 * invisible through a full test run.
 *
 * COLD_KEYMOVED is the one that is NOT about a fork: a thread found its
 * own key changed since it claimed its entry, which breaks the relation
 * the whole owner table rests on.  It is reported at once, from the
 * registration that noticed, rather than waiting for a fork to say
 * "owner table unavailable" -- a process that drifts and never forks
 * again would otherwise go conservative in silence, and one that forks
 * later would learn the effect with no hint of the cause.
 */
#if !defined(_WIN32)
RCU_SLOW static void
__rcu_warn_cold_fork(void)
{
	int why = __rcu_forked_cold;

	__rcu_owners_warned = 1;
	if (why == XTC_RCU_COLD_KEYMOVED) {
		xtc_logf(XTC_LOG_WARN,
		    "xtc_rcu: this thread's thread-pointer key changed since "
		    "it registered, so fork children keep no inherited read "
		    "sides from now on.  See xtc_rcu(3) 'fork'.");
		return;
	}
	if (why == XTC_RCU_COLD_STALE) {
		xtc_logf(XTC_LOG_WARN,
		    "xtc_rcu: fork child kept no inherited read sides (the "
		    "forking thread had registered none since the registry "
		    "generation moved).  See xtc_rcu(3) 'fork'.");
		return;
	}
	xtc_logf(XTC_LOG_WARN,
	    "xtc_rcu: fork child kept no inherited read sides (owner table "
	    "unavailable: unverified thread key, >{} threads, or a "
	    "collision).  See xtc_rcu(3) 'fork'.",
	    (unsigned)XTC_RCU_OWNERS);
}
#endif

/*
 * Claim this thread's owner-table entry, so a fork child's handler can
 * reach its owner list without a thread-local.  Caller holds
 * __rcu_lock; the thread is the only writer of its own entry.  Called
 * on every registration, but does its work once per thread: the TLS
 * `claimed` flag short-circuits it after the first.
 *
 * This also runs the collision self-check the table's correctness rests
 * on, in two halves.  On a thread's FIRST registration the scan below
 * looks for a different live entry already holding this thread's key:
 * such a key does not identify a thread on this host at all (arm64
 * Darwin's TPIDRRO_EL0 returns one constant for every thread), so the
 * eager path is disabled for the whole process.  On EVERY later
 * registration it checks that this thread's own key has not moved since
 * the claim.  Keeping the wrong thread's read sides in a child would be
 * worse than keeping none, which is what both halves prevent, and the
 * handler runs a third check of its own (see __rcu_atfork_child).
 *
 * It also re-stamps the claimed entry's generation on every call, which
 * has to follow the owner list's.
 */
#if !defined(_WIN32)
static void __rcu_owner_release(void *arg);

static void
__rcu_owner_claim(uint32_t gen)
{
	void *key = __rcu_tp_key();
	size_t i, free_i = XTC_RCU_OWNERS;

	/*
	 * A child that took the conservative path says so on the first
	 * registration after the fork, which is the earliest point that may
	 * log.  The warning is one per process.
	 */
	if (__rcu_forked_cold && !__rcu_owners_warned)
		__rcu_warn_cold_fork();
	if (__rcu_self.owner_claimed) {
		if (__rcu_self.owner_slot < XTC_RCU_OWNERS) {
			/*
			 * The entry's generation must stay in step with the
			 * owner list's: the handler trusts an entry only when
			 * both equal the current one, and the list's is reset
			 * here on every registration (__rcu_own_link) while
			 * the entry is claimed once and for all.  Leaving the
			 * entry behind meant that after ANY generation bump
			 * this thread could not reach its own list from a fork
			 * child, so the child kept nothing and dropped the
			 * forking thread's open read side.  Note that
			 * xtc_rcu_fini on ANOTHER thread bumps the generation,
			 * so fini's own re-stamp cannot cover this.
			 */
			__rcu_owners[__rcu_self.owner_slot].gen = gen;
			/*
			 * And check the key has not MOVED since the claim.
			 * The claim-time scan below proves a key is distinct
			 * once; this turns that into "and has not changed",
			 * for a key whose per-thread distinctness is an
			 * unarchitected OS detail.  One load and one compare
			 * on a path that already holds __rcu_lock.
			 *
			 * It narrows the window rather than closing it: a key
			 * that moves after this thread's LAST registration and
			 * before a fork is still unseen here, and if it lands
			 * exactly on another live thread's key with its own
			 * old value gone, the handler's live-match count sees
			 * one match and cannot tell either.  xtc_rcu(3) says
			 * which shape each check catches.
			 *
			 * Saying so is half the fix.  Turning the eager path
			 * off is the right action, but on its own it is a
			 * SILENT downgrade: __rcu_forked_cold is what the
			 * warning reads, and only the handler used to set it,
			 * so a process whose key drifted and never forked
			 * again said nothing at all, and one that forked later
			 * blamed the table.  Report it from here instead,
			 * which is a registration slow path and so may log --
			 * the caller is __rcu_own_link, not the handler.
			 */
			if (__rcu_owners[__rcu_self.owner_slot].key != key) {
				__rcu_owners_off = 1;
				if (!__rcu_owners_warned) {
					__rcu_forked_cold =
					    XTC_RCU_COLD_KEYMOVED;
					__rcu_warn_cold_fork();
				}
			}
		}
		return;
	}
	if (__rcu_owners_off)
		return;
	if (key == NULL) {
		__rcu_owners_off = 1; /* no verified key on this target */
		return;
	}
	/*
	 * A entry already holding our key belongs to a thread that has
	 * exited without clearing it, or to a LIVE thread, which would mean
	 * the key does not identify a thread here.  The two are told apart
	 * by `self`: it points into the owner's thread-local block, so a
	 * live duplicate is one whose `self` is not ours.
	 */
	for (i = 0; i < XTC_RCU_OWNERS; i++) {
		if (__rcu_owners[i].key == key) {
			if (__rcu_owners[i].self != NULL &&
			    __rcu_owners[i].self != &__rcu_self) {
				__rcu_owners_off = 1;
				return;
			}
			free_i = i;
			break;
		}
		if (__rcu_owners[i].key == NULL && free_i == XTC_RCU_OWNERS)
			free_i = i;
	}
	if (free_i == XTC_RCU_OWNERS) {
		__rcu_owners_off = 1; /* table full: over 4096 live threads */
		return;
	}
	/*
	 * Publish `self` and the generation BEFORE the key, with a seq_cst
	 * fence between: an entry carrying our key must already name our
	 * rcu_self.  The ORDER is what the fork handler rests on, and it
	 * matters even though the release below holds __rcu_lock, because
	 * the handler takes NO lock (it may not: it makes no call at all)
	 * and there is no prepare handler to quiesce the parent, so a fork
	 * can still snapshot the table mid-critical-section.  With this
	 * order both halfway states are INVISIBLE rather than wrong: a
	 * half-claimed entry has a self and no key yet, and a half-released
	 * one has had its key cleared first, so neither matches the key the
	 * handler searches by.  The handler's scan therefore never
	 * mis-accepts one, and never counts one as a live match.
	 */
	__rcu_owners[free_i].self = &__rcu_self;
	__rcu_owners[free_i].gen = gen;
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	__rcu_owners[free_i].key = key;
	__rcu_self.owner_slot = free_i;
	__rcu_self.owner_claimed = 1;
	/*
	 * Clear it at thread exit.  If that cannot be arranged, the entry
	 * would outlive the thread and a later thread handed the same
	 * thread pointer would inherit its slots, so give the entry back
	 * now and let this process use the conservative path.
	 */
	if (__os_thread_atexit(__rcu_owner_release,
	        (void *)(uintptr_t)free_i) != XTC_OK) {
		__rcu_owners[free_i].key = NULL;
		__rcu_owners[free_i].self = NULL;
		__rcu_self.owner_claimed = 0;
		__rcu_owners_off = 1;
	}
}

/*
 * Give the entry back when the thread exits.  A thread created later
 * can be handed the exact same thread pointer (measured on glibc), so
 * an entry left behind would make a fork child keep a dead thread's
 * slots under a live thread's key.  Registered with
 * __os_thread_atexit by the first registration, so this runs from the
 * pthread key's destructor, on the exiting thread.
 *
 * Under __rcu_lock, because a claim on another thread scans the whole
 * table and may take THIS index.  Two unlocked stores raced that scan:
 * the key clear let a claim pick the index up as free and publish its
 * own self, gen and key into it, and the `self` clear here then wiped
 * the NEW owner's self.  That entry keeps a key and has no self, so a
 * fork handler skips it (the new owner's child keeps nothing) and the
 * claim-time duplicate check reads it as "a thread that exited without
 * clearing it" rather than as a live duplicate.  TSan reported the race
 * itself, which is how this was found.  The lock costs an exiting
 * thread one mostly-uncontended acquire and makes the release atomic
 * against every scan.
 *
 * The key is still cleared FIRST, and the claim still publishes the key
 * LAST (see __rcu_owner_claim): a fork handler reads this table with no
 * lock at all, so the order, not the lock, is what keeps a halfway
 * entry from matching.
 *
 * Taking a lock in a thread-exit destructor is safe here, and on the
 * platforms that run destructors late in teardown as much as on Linux.
 * This thread holds no rcu lock: the destructor runs outside any rcu
 * call of its own thread, no __rcu_lock critical section in this file
 * can reach a thread exit (none of them calls anything but plain stores
 * and the slab free), and libxtc never calls pthread_exit or
 * pthread_cancel, so a thread cannot leave from inside one.  A fork
 * child's handler assigns the lock a fresh static initializer rather
 * than waiting on it, so an exiting thread holding it at the fork
 * cannot wedge the child either.  Measured with the bare primitive (a
 * key destructor taking a mutex a hog thread holds) on glibc 2.40,
 * FreeBSD 15.1 and macOS 15.8.3 arm64: 160 of 160 destructors ran, 63
 * to 117 of them after waiting.
 */
static void
__rcu_owner_release(void *arg)
{
	size_t i = (size_t)(uintptr_t)arg;

	if (i < XTC_RCU_OWNERS) {
		(void)__xtc_mtx_lock(&__rcu_lock);
		__rcu_owners[i].key = NULL;
		__rcu_owners[i].self = NULL;
		(void)__xtc_mtx_unlock(&__rcu_lock);
	}
}
#else
#define __rcu_owner_claim(gen) ((void)(gen))
#endif

/*
 * Put a slot this thread just registered on the thread's owner list.
 * Caller holds __rcu_lock, and the slot is not yet reachable by any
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
	__rcu_owner_claim(gen);
}

/* Register a slot for this thread in generation `gen` (the caller's
 * read of __rcu_gen).  On OOM the thread has no slot. */
RCU_SLOW static int
__rcu_register(struct rcu_state *d, uint32_t gen)
{
	struct rcu_tls *t;
	int heap;
	__rcu_self.slot = NULL;
	__rcu_self.slot_dom = NULL;
	__rcu_slabs_ensure();
	t = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_tls_slab,
	                        xtc_mo_seq_cst),
	    sizeof *t, "rcu.slot_oom", &heap);
	if (t == NULL)
		return XTC_E_NOMEM;
	t->heap = heap;
	t->dom = d;
	(void)__xtc_mtx_lock(&__rcu_lock);
	t->next = d->registry;
	d->registry = t;
	__rcu_own_link(t, gen);
	(void)__xtc_mtx_unlock(&__rcu_lock);
	__rcu_self.slot = t;
	__rcu_self.slot_dom = d;
	__rcu_self.gen = gen;
	return XTC_OK;
}

/*
 * Return the reader slot for the CURRENT fiber, creating
 * and registering it on first use, reusing an existing slot for a
 * recycled task pointer.  Callers hold nothing; this takes __rcu_lock
 * internally.  Returns NULL only when no record can be had at all (the
 * caller then counts the read-side in d->noslot).  A slot created
 * here goes on the calling thread's owner list; one found already
 * registered stays on the list it is on, so a fiber that migrated keeps
 * the owner it was first seen on.
 */
static struct rcu_tls *
__rcu_fiber_slot(struct rcu_state *d, xtc_task_t *cur, uint32_t gen)
{
	struct rcu_tls *t;
	size_t h;
	int heap;

	__rcu_slabs_ensure();
	h = __rcu_ftbl_hash(cur);

	/*
	 * The table is keyed on (task, domain): a fiber reading two domains
	 * needs a slot in each, because its two read sides can overlap and
	 * each publishes into its own domain's registry.  One table still
	 * serves every domain (the hash is on the task, so a fiber's slots
	 * share a bucket chain and the common one-domain case walks a chain
	 * of one).
	 */
	(void)__xtc_mtx_lock(&__rcu_lock);
	for (t = __rcu_ftbl[h]; t != NULL; t = t->tbl_next)
		if (t->owner == cur && t->dom == d) {
			/*
			 * `cur` is live and about to read through this slot,
			 * so the owner_gone the previous fiber on this struct
			 * left behind no longer holds: clear it, or a fork
			 * would drop this fiber's read side.
			 */
			t->owner_gone = 0;
			(void)__xtc_mtx_unlock(&__rcu_lock);
			return t;
		}
	(void)__xtc_mtx_unlock(&__rcu_lock);

	t = __rcu_rec_alloc(xtc_atomic_load_ptr(&__rcu_tls_slab,
	                        xtc_mo_seq_cst),
	    sizeof *t, "rcu.slot_oom", &heap);
	if (t == NULL) return NULL;
	t->heap = heap;
	t->owner = cur;
	t->dom = d;

	(void)__xtc_mtx_lock(&__rcu_lock);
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
			if (e->owner == cur && e->dom == d) {
				e->owner_gone = 0;   /* as above */
				(void)__xtc_mtx_unlock(&__rcu_lock);
				__rcu_rec_free(
				    xtc_atomic_load_ptr(&__rcu_tls_slab,
				        xtc_mo_seq_cst),
				    t, t->heap);
				return e;
			}
	}
	t->tbl_next = __rcu_ftbl[h];
	__rcu_ftbl[h] = t;
	t->next = d->registry;            /* synchronize scans this list */
	d->registry = t;
	__rcu_own_link(t, gen);
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return t;
}

/*
 * The calling fiber's slot when its cached one is missing or from an
 * older registry generation: look it up under __rcu_lock, creating it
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
__rcu_fiber_slot_refresh(struct rcu_state *d, xtc_task_t *cur)
{
	uint32_t gen;

	if (cur->rcu_noslot > 0)
		return NULL;
	gen = xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire);
	cur->rcu_slot = __rcu_fiber_slot(d, cur, gen);
	cur->rcu_slot_dom = cur->rcu_slot != NULL ? (void *)d : NULL;
	cur->rcu_gen = gen;
	return cur->rcu_slot;
}

/*
 * The calling thread's slot, looked up again: missing, or from an older
 * registry generation.  NULL on OOM, and inside a read-side the thread
 * entered without a slot (it stays slotless until that one ends).  The
 * generation is read again here, as above.
 */
/*
 * This thread's slot for domain d, without creating one: a walk of the
 * slots it has already registered.  The caller's cached pair missed, so
 * either this is another domain or the generation moved.  NULL when the
 * thread has no slot on d, which read_unlock treats as "nothing to clear"
 * exactly as it treats an OOM slot.
 */
RCU_SLOW static struct rcu_tls *
__rcu_thread_slot_find(struct rcu_state *d, uint32_t gen)
{
	struct rcu_tls *t;

	if (__rcu_self.owned_gen != gen)
		return NULL;
	for (t = __rcu_self.owned; t != NULL; t = t->own_next)
		if (t->dom == d && t->owner == NULL) {
			__rcu_self.slot = t;
			__rcu_self.slot_dom = d;
			__rcu_self.gen = gen;
			return t;
		}
	return NULL;
}

/*
 * The calling thread's slot for domain d, looked up again and created if
 * it has none: missing, from an older registry generation, or for a domain
 * this thread has not read before.  NULL on OOM, and inside a read-side
 * the thread entered without a slot (it stays slotless until that one
 * ends).  The generation is read again by the caller, as above.
 */
RCU_SLOW static struct rcu_tls *
__rcu_thread_slot_refresh(struct rcu_state *d, uint32_t gen)
{
	struct rcu_tls *t;

	if (__rcu_self.noslot > 0)
		return NULL;
	t = __rcu_thread_slot_find(d, gen);
	if (t != NULL)
		return t;
	(void)__rcu_register(d, xtc_atomic_load_u32(&__rcu_gen,
	    xtc_mo_acquire));
	return __rcu_self.slot_dom == d ? __rcu_self.slot : NULL;
}

/*
 * The reader slot for the calling context: the fiber slot when on a
 * fiber, else the OS-thread slot.  NULL on OOM.  A fiber's slot is
 * cached in its task, tagged with the registry generation it was found
 * in, so only the first bracket of a fiber (or the first after an
 * xtc_rcu_fini) takes __rcu_lock.  The task fields are touched only by
 * the fiber running on the task, so they need no lock; a migration
 * hands the fiber, and these fields with it, to the next thread.
 * Inline: this is the whole read-side fast path.
 *
 * The cache is ONE (domain, slot) pair, not a per-domain table, and the
 * domain compare is what makes the global API cost the same as before: a
 * caller that stays on one domain (every existing caller, and a davros
 * thread serving one model) hits the pair every time, so the whole cost of
 * domains on the fast path is that compare and a branch.  Measured at
 * +0.15 ns on bench_micro's chash_get, inside the host's noise, with the
 * ranges overlapping (.agent/p170/NOTES-rep-rcu.md, Part 2 step 1).  A
 * reader alternating between domains misses the pair and takes the lookup
 * below, which walks its task's or thread's own slots; that is the cost a
 * domain caller pays and xtc_rcu(3) names it.
 */
static inline struct rcu_tls *
__rcu_reader_slot(struct rcu_state *d, int create)
{
	xtc_task_t *cur = __xtc_current_task();
	uint32_t gen = xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire);
	struct rcu_self *self;
	/*
	 * The plant takes whatever slot this reader already has, ignoring
	 * the domain, which is the whole point of the per-(reader, domain)
	 * slot.  Two overlapping read sides on different domains then share
	 * one slot: the inner one publishes into a slot on the OUTER
	 * domain's registry, so the inner domain's grace period sees no
	 * reader and frees under it.
	 */
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_DOMAIN_SLOT_SHARED)) {
		if (cur != NULL && cur->rcu_slot != NULL &&
		    cur->rcu_gen == gen)
			return cur->rcu_slot;
		if (cur == NULL && __rcu_self.slot != NULL &&
		    __rcu_self.gen == gen)
			return __rcu_self.slot;
	}
	if (cur != NULL) {
		if (XTC_LIKELY(cur->rcu_slot != NULL &&
		        cur->rcu_slot_dom == (void *)d &&
		        (cur->rcu_gen == gen ||
		            XTC_DST_BUG(XTC_DST_BUG_RCU_SLOT_GEN))))
			return cur->rcu_slot;
		return __rcu_fiber_slot_refresh(d, cur);
	}
	self = &__rcu_self;
	if (XTC_LIKELY(self->slot != NULL && self->slot_dom == d &&
	        self->gen == gen))
		return self->slot;
	if (!create)
		return __rcu_thread_slot_find(d, gen);
	return __rcu_thread_slot_refresh(d, gen);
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
 * Where the calling context remembers the domain its open slotless bracket
 * belongs to, so the leave gives the count back to the right one: its task's
 * when on a fiber (a fiber may migrate inside the bracket and must carry the
 * domain with it), else the thread's.  NULL means the default domain, which is
 * also what a context that never entered one reads.
 */
RCU_SLOW static struct rcu_state **
__rcu_noslot_dom(void)
{
	xtc_task_t *cur = __xtc_current_task();
	return cur != NULL ? (struct rcu_state **)&cur->rcu_noslot_dom
	                   : &__rcu_self.noslot_dom;
}

/* Wake every parked synchronize.  Out of line: a reader reaches it only
 * when a writer has set d->waiters. */
RCU_SLOW static void
__rcu_wake(struct rcu_state *d)
{
	(void)__xtc_mtx_lock(&d->park_lock);
	d->park_gen++;
	(void)pthread_cond_broadcast(&d->park_cv);
	(void)__xtc_mtx_unlock(&d->park_lock);
}

/*
 * Wake a parked writer that can be waiting for a reader in epoch a (0:
 * slotless) which has just left its outermost read side.  waiters_mo is
 * the order of the flag load, and it is the caller's whole decision
 * about the wake: seq_cst completes the store-buffer pair above, so no
 * wake is ever lost; relaxed allows one, bounded by RCU_PARK_NS.  Both
 * read d->wait_epoch relaxed, which only grows.
 */
static inline void
__rcu_wake_if_waiting(struct rcu_state *d, uint64_t a, xtc_mo_t waiters_mo)
{
	if (XTC_UNLIKELY(
	        xtc_atomic_load_i32(&d->waiters, waiters_mo) != 0) &&
	    a <= xtc_atomic_load_u64(&d->wait_epoch, xtc_mo_relaxed))
		__rcu_wake(d);
}

/* The leave paths whose own clear is already a seq_cst store or RMW, so
 * the pair's seq_cst load is free: see above. */
static inline void
__rcu_reader_left(struct rcu_state *d, uint64_t a)
{
	__rcu_wake_if_waiting(d, a, xtc_mo_seq_cst);
}

/*
 * A read-side entered without a reader slot: count it in the caller's
 * nesting and in d->noslot, so synchronize waits for it.  Out of
 * line, so the read side's fast path keeps no frame or branch for it.
 */
RCU_SLOW static void
__rcu_noslot_enter(struct rcu_state *d)
{
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_NOSLOT))
		return;
	/*
	 * The context remembers WHICH domain its slotless bracket belongs to,
	 * so the matching leave gives the count back to that one.  A slotless
	 * bracket cannot nest across domains: the nesting count is the
	 * context's, singular, and a reader with no slot has nothing to key a
	 * second one on.  So an inner read_lock naming another domain while
	 * this bracket is open counts against THIS domain, which is the safe
	 * direction (it holds off a grace period that did not need holding,
	 * never the reverse).  xtc_rcu(3) says so.
	 */
	*__rcu_noslot_dom() = d;
	++*__rcu_noslot_nest();
	if (__xtc_current_task() == NULL)
		(void)xtc_atomic_fetch_add_i32(&d->noslot_thr, 1,
		    xtc_mo_relaxed);
	(void)xtc_atomic_fetch_add_i32(&d->noslot, 1, xtc_mo_seq_cst);
	xtc_atomic_thread_fence(xtc_mo_seq_cst); /* F_R, as in read_lock */
}

/* The matching exit, for a read-side that had no slot.  It returns the count
 * to the domain the bracket was entered against, not to the one the caller
 * names now (see __rcu_noslot_enter). */
RCU_SLOW static void
__rcu_noslot_leave(void)
{
	int *noslot = __rcu_noslot_nest();
	struct rcu_state *d;
	if (*noslot <= 0)
		return;
	d = *__rcu_noslot_dom();
	if (d == NULL)
		d = &__rcu;
	--*noslot;
	if (__xtc_current_task() == NULL)
		(void)xtc_atomic_fetch_sub_i32(&d->noslot_thr, 1,
		    xtc_mo_relaxed);
	(void)xtc_atomic_fetch_sub_i32(&d->noslot, 1, xtc_mo_seq_cst);
	/*
	 * The plant gives the count back twice, which is how a decrement and
	 * a leave are mixed up when one call takes an argument the other does
	 * not (__rcu_reader_left against __rcu_wake_if_waiting).  d->noslot
	 * then falls below the live slotless readers, so synchronize stops
	 * waiting for one and frees a node under it.
	 */
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_NOSLOT_DOUBLE))
		(void)xtc_atomic_fetch_sub_i32(&d->noslot, 1,
		    xtc_mo_seq_cst);
	__rcu_reader_left(d, 0);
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
 *
 * The slot is also marked owner_gone and dropped from the task's cache,
 * because the task struct itself is about to go while the slot keeps
 * naming it as the fiber-table key: every route out of a fiber reaches
 * a free or a recycle of that struct (xtc_loop_destroy's all_tasks walk
 * and its free-list drain, __xtc_task_free when the loop is gone or the
 * free list is at its cap, and __task_alloc handing the struct on).
 * See the mark's readers at struct rcu_tls.
 */
void
__xtc_rcu_task_gone(xtc_task_t *t)
{
	struct rcu_tls *slot;
	uint64_t a;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_DEAD_KEEP))
		return;
	slot = t->rcu_slot;
	if (slot != NULL &&
	    t->rcu_gen == xtc_atomic_load_u32(&__rcu_gen, xtc_mo_acquire)) {
		if (slot->nest > 0) {
			a = xtc_atomic_load_u64(&slot->active_epoch,
			    xtc_mo_relaxed);
			slot->nest = 0;
			xtc_atomic_store_u64(&slot->active_epoch, 0,
			    xtc_mo_seq_cst);
			/* The slot carries the domain it publishes into, so
			 * the release reaches the writers of THAT domain. */
			__rcu_reader_left(slot->dom, a);
		}
		/*
		 * A plain store, like `inherited`: its only reader is a fork
		 * child's handler, which is single-threaded, so fork() orders
		 * every parent thread's store before that read.  The writer
		 * here need not be the thread whose owner list holds the slot
		 * (the loop being destroyed need not be the loop the fiber
		 * first read on), which is why no lock buys anything.
		 */
		slot->owner_gone = 1;
		/*
		 * Decache it, so a fiber on a recycled struct looks the slot
		 * up again (__rcu_fiber_slot finds this same slot under the
		 * task key and clears the mark) rather than reading through
		 * the cached pointer with the mark still set.
		 */
		t->rcu_slot = NULL;
	}
	if (t->rcu_noslot > 0) {
		/*
		 * To the domain the bracket was entered against, which the
		 * task remembers for exactly this reason (a fiber that dies
		 * inside a slotless read side cannot tell us itself).
		 */
		struct rcu_state *nd = t->rcu_noslot_dom != NULL
		    ? (struct rcu_state *)t->rcu_noslot_dom
		    : &__rcu;
		(void)xtc_atomic_fetch_sub_i32(&nd->noslot, t->rcu_noslot,
		    xtc_mo_seq_cst);
		t->rcu_noslot = 0;
		__rcu_reader_left(nd, 0);
	}
}

int
xtc_rcu_init(void)
{
	(void)__xtc_mtx_lock(&__rcu_lock);
	__rcu.inited = 1;
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return XTC_OK;
}

/*
 * Detach every bucket's records, on every domain, under __rcu_lock.
 * Returns NULL when they are all empty.  xtc_rcu_fini's contract (no
 * readers, no writer in flight) is what lets this free a record without a
 * grace period; it covers every domain, because fini refuses while a
 * created one is live and so only ever runs with the default domain's
 * buckets to clear plus whatever a destroyed one left behind.
 */
static struct retired *
__rcu_take_buckets(void)
{
	struct retired *all = NULL, *r, *next;
	int b, di;

	(void)__xtc_mtx_lock(&__rcu_lock);
	for (di = 0; di < XTC_RCU_DOMAINS; di++) {
		struct rcu_state *d = &__rcu_domains[di];
		for (b = 0; b < XTC_RCU_NBUCKETS; b++) {
			for (r = d->buckets[b]; r != NULL; r = next) {
				next = r->next;
				r->next = all;
				all = r;
			}
			d->buckets[b] = NULL;
		}
	}
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return all;
}

/*
 * How many domains xtc_rcu_domain_create handed out and destroy has not
 * taken back.  Only xtc_rcu_fini reads it, to refuse while one is live.
 * Guarded by __rcu_lock, as `live` is.
 */
static int __rcu_domains_live;

void
xtc_rcu_fini(void)
{
	struct rcu_tls *t, *next_t;
	struct retired *pending;
	int b, di, live;

	/*
	 * A DOMAIN STILL LIVE IS A CALLER ERROR, and this call cannot
	 * proceed past it.  fini frees every slot record in the process,
	 * bumps the registry generation and resets every domain's epoch, so
	 * running it while a created domain is in use leaves that domain's
	 * readers holding freed slots: the next read_unlock on it writes
	 * into a record the slab has taken back.  Finalising the process's
	 * RCU state is not something a domain can survive.
	 *
	 * It PANICS rather than returning, for the reason xtc_par_destroy
	 * does the same thing (par.c: a pool destroyed mid-dispatch): the
	 * function returns void, so there is no code to hand back, and the
	 * alternative -- returning silently with the state half torn down,
	 * or quietly finalising anyway -- turns a caller's teardown-order
	 * bug into a use-after-free somewhere else entirely.  The message
	 * names the count, which is the thing the caller forgot.
	 *
	 * Note that this is NOT the same as a destroyed domain's leftovers:
	 * those are counted out of __rcu_domains_live by destroy, and fini
	 * is expected to clean up after them (that is why the loops below
	 * walk every element rather than only the default one).
	 */
	(void)__xtc_mtx_lock(&__rcu_lock);
	live = __rcu_domains_live;
	(void)__xtc_mtx_unlock(&__rcu_lock);
	if (live != 0)
		XTC_PANIC("xtc_rcu_fini: %d RCU domain(s) still live; "
		    "xtc_rcu_domain_destroy them first", live);

	/*
	 * Free everything pending, with no lock held, until nothing is: a
	 * free function may call xtc_rcu_retire or xtc_rcu_retire_async
	 * (which starts a new reclaimer), and so may one that fork()s (the
	 * fork handlers take __rcu_lock).  fini's contract (no readers, no
	 * writer in flight) makes the frees safe at once.
	 */
	for (;;) {
		__rcu_async_stop();
		if ((pending = __rcu_take_buckets()) == NULL &&
		    !__rcu_async_busy())
			break;
		__rcu_free_list(pending);
	}
	(void)__xtc_mtx_lock(&__rcu_lock);
	/*
	 * Every domain's registry, not just the default one's: a destroyed
	 * domain leaves its readers' idle slot records on its registry (the
	 * records belong to the process's slab, not to the domain), and this
	 * is where they go back.
	 */
	for (di = 0; di < XTC_RCU_DOMAINS; di++) {
		struct rcu_state *d = &__rcu_domains[di];
		for (t = d->registry; t != NULL; t = next_t) {
			next_t = t->next;
			/*
			 * A slot a fork child kept comes from the slab that
			 * child abandoned, so there is nothing to return it
			 * to: leak it, as the child leaks the retirements it
			 * inherited.  It is bounded by the forking thread's
			 * live fibers, once per fork.
			 */
			if (t->inherited)
				continue;
			__rcu_rec_free(xtc_atomic_load_ptr(&__rcu_tls_slab,
			                   xtc_mo_seq_cst),
			    t, t->heap);
		}
		d->registry = NULL;
		d->inited = 0;
		xtc_atomic_store_u64(&d->epoch, XTC_RCU_EPOCH_START,
		    xtc_mo_relaxed);
		xtc_atomic_store_u64(&d->wait_epoch, 0, xtc_mo_relaxed);
	}
	/* Fiber slots were registered into a domain's registry (freed
	 * above); just drop the table's bucket heads and the thread slot
	 * pointer. */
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
#if !defined(_WIN32)
	/*
	 * The owner entry follows the generation too (see
	 * __rcu_owner_claim): this thread keeps its entry across a fini by
	 * design, so an entry left at the old generation would make every
	 * later fork on this thread keep nothing.  Another thread's entry
	 * is re-stamped by that thread's next registration, which is also
	 * when its dangling owner list is dropped.
	 */
	if (__rcu_self.owner_claimed && __rcu_self.owner_slot < XTC_RCU_OWNERS)
		__rcu_owners[__rcu_self.owner_slot].gen =
		    xtc_atomic_load_u32(&__rcu_gen, xtc_mo_relaxed);
#endif
	(void)__xtc_mtx_unlock(&__rcu_lock);
}

void
xtc_rcu_domain_read_lock(xtc_rcu_domain_t *dom)
{
	struct rcu_state *d = dom != NULL ? dom : &__rcu;
	struct rcu_tls *t = __rcu_reader_slot(d, 1);
	if (XTC_UNLIKELY(t == NULL)) {
		__rcu_noslot_enter(d);
		return;
	}
	if (t->nest++ == 0) {
		uint64_t e = xtc_atomic_load_u64(&d->epoch, xtc_mo_acquire);
#if defined(__x86_64__)
		/*
		 * The publish, and F_R, in one locked instruction.  The
		 * ordering F_R exists for is StoreLoad: this publish before
		 * every later pointer load (see xtc_rcu_synchronize).  A
		 * seq_cst exchange compiles to a bare xchg on gcc and clang at
		 * -O2, where the store plus the fence compile to a mov plus
		 * `lock orq $0,(%rsp)` (gcc) or a mov plus mfence (clang); and
		 * a locked instruction on x86 has the same ordering effect as
		 * a fence (Intel SDM vol. 3, 8.2.2: locked instructions are
		 * not reordered with any load or store, and they drain the
		 * store buffer).  So the one instruction gives what the store
		 * and the fence give, for one bus lock instead of two: 11.1 ns
		 * per lock/unlock pair against 16.0
		 * (.agent/p169/REVIEW-rcusup.md A.5).
		 *
		 * NB: THE HARDWARE JUSTIFIES THIS, NOT C11.  Under C11 an
		 * exchange is not a fence -- it orders nothing it does not
		 * itself touch, so a conforming weakly-ordered implementation
		 * may hoist the pointer load above it -- which is why this is
		 * the x86-64 arm alone (x86 Darwin included).  Every other
		 * target keeps the release store and the fence that the proof
		 * above xtc_rcu_synchronize is written against, and so does a
		 * new target, until someone makes the same hardware argument
		 * for it.
		 */
		/* The plant publishes what the exchange RETURNS (an idle
		 * slot's 0) instead of the epoch, the way an exchange is
		 * mis-written when it replaces a store. */
		if (XTC_DST_BUG(XTC_DST_BUG_RCU_PUBLISH_STALE))
			e = xtc_atomic_exchange_u64(&t->active_epoch, e,
			    xtc_mo_seq_cst);
		(void)xtc_atomic_exchange_u64(&t->active_epoch, e,
		    xtc_mo_seq_cst);
#else
		/* The same plant, so it does not depend on the target. */
		if (XTC_DST_BUG(XTC_DST_BUG_RCU_PUBLISH_STALE))
			e = xtc_atomic_exchange_u64(&t->active_epoch, e,
			    xtc_mo_seq_cst);
		xtc_atomic_store_u64(&t->active_epoch, e, xtc_mo_release);
		/* F_R: the publish before any pointer load (the store-buffer
		 * case; see xtc_rcu_synchronize). */
		xtc_atomic_thread_fence(xtc_mo_seq_cst);
#endif
	}
}

void
xtc_rcu_domain_read_unlock(xtc_rcu_domain_t *dom)
{
	struct rcu_state *d = dom != NULL ? dom : &__rcu;
	struct rcu_tls *t = __rcu_reader_slot(d, 0);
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
		/*
		 * A release store, and the wake check's loads relaxed.  The
		 * grace period does not need this clear ordered against the
		 * flag load: a wake lost to that reordering costs a parked
		 * writer at most RCU_PARK_NS, after which its timed rescan
		 * sees the clear.  See "Parking" above for the price of the
		 * alternative.
		 */
		xtc_atomic_store_u64(&t->active_epoch, 0, xtc_mo_release);
		__rcu_wake_if_waiting(d, a, xtc_mo_relaxed);
	}
}

/* The global API is the default domain, and nothing else: one body per
 * operation, so the two cannot drift. */
void
xtc_rcu_read_lock(void)
{
	xtc_rcu_domain_read_lock(&__rcu);
}

void
xtc_rcu_read_unlock(void)
{
	xtc_rcu_domain_read_unlock(&__rcu);
}

void
xtc_rcu_domain_retire(xtc_rcu_domain_t *dom, void *p, xtc_rcu_free_fn fn)
{
	struct rcu_state *d = dom != NULL ? dom : &__rcu;
	struct retired *r;
	uint64_t e;
	int b, heap;
	if (p == NULL || fn == NULL) return;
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
	(void)__xtc_mtx_lock(&__rcu_lock);
	e = xtc_atomic_load_u64(&d->epoch, xtc_mo_seq_cst);
	b = (int)(e % XTC_RCU_NBUCKETS);
	r->epoch = e;
	r->next = d->buckets[b];
	d->buckets[b] = r;
	(void)__xtc_mtx_unlock(&__rcu_lock);
}

void
xtc_rcu_retire(void *p, xtc_rcu_free_fn fn)
{
	xtc_rcu_domain_retire(&__rcu, p, fn);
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
__rcu_readers_in(struct rcu_state *d, uint64_t old)
{
	struct rcu_tls *t;
	int in = 0;

	/*
	 * The plant scans the DEFAULT domain's registry whatever domain it
	 * was asked about, which is how a per-domain refactor goes wrong in
	 * one character.  It breaks the feature in both directions at once:
	 * a period of B waits out A's readers (the cost davros reported) and
	 * a period of A ignores A's own readers (a use-after-free).
	 */
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_DOMAIN_CROSS))
		d = &__rcu;
	(void)__xtc_mtx_lock(&__rcu_lock);
	for (t = d->registry; t != NULL; t = t->next) {
		uint64_t a =
		    xtc_atomic_load_u64(&t->active_epoch, xtc_mo_acquire);
		if (a != 0 && a <= old) {
			in = 1;
			break;
		}
	}
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return in || xtc_atomic_load_i32(&d->noslot, xtc_mo_seq_cst) > 0;
}

/*
 * Sleep until a reader leaves (__rcu_wake) or RCU_PARK_NS pass, unless
 * the readers in epoch <= old are already gone.  d->wait_epoch is
 * raised, then the flag is set, then the fence, then the rescan (the
 * waiter's half of the Dekker pair).  The park generation is read
 * BEFORE the rescan: a reader whose wake runs between the rescan and
 * the sleep has then bumped it, and the waiter does not sleep.  Read
 * after the rescan, that wake would be lost until the timeout.
 */
static void
__rcu_park(struct rcu_state *d, uint64_t old)
{
	struct timespec ts;
	uint64_t gen, we;

	we = xtc_atomic_load_u64(&d->wait_epoch, xtc_mo_relaxed);
	while (we < old &&
	    !xtc_atomic_cas_weak_u64(&d->wait_epoch, &we, old,
	        xtc_mo_relaxed, xtc_mo_relaxed))
		;
	(void)xtc_atomic_fetch_add_i32(&d->waiters, 1, xtc_mo_seq_cst);
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	(void)__xtc_mtx_lock(&d->park_lock);
	gen = d->park_gen;
	(void)__xtc_mtx_unlock(&d->park_lock);
	if (__rcu_readers_in(d, old)) {
		(void)__xtc_sim_cond_deadline(RCU_PARK_NS, &ts);
		(void)__xtc_mtx_lock(&d->park_lock);
		/* XTC_BLOCKING_OK: off a fiber only (__rcu_drain). */
		if (d->park_gen == gen)
			(void)pthread_cond_timedwait(&d->park_cv, /* XTC_BLOCKING_OK */
			    &d->park_lock, &ts);
		(void)__xtc_mtx_unlock(&d->park_lock);
	}
	(void)xtc_atomic_fetch_sub_i32(&d->waiters, 1, xtc_mo_seq_cst);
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
 *
 * Returns 1 when the readers drained.  With `yield_to_others` it may
 * instead GIVE UP and return 0, which is what lets the reclaimer rotate
 * over the domains: it gives up only when ANOTHER domain has retirements
 * waiting, re-checked after each park (or every RCU_DRAIN_TURNS turns on a
 * fiber), never on a timer alone.
 *
 * Why the test is a re-check and not a bound measured from the start.  A
 * bound decided when the pass began cannot work: the reclaimer takes
 * domain A's batch while A is the only domain with work, commits to A's
 * drain, and only THEN does a retire arrive on B.  A snapshot says
 * "nothing else is waiting", so the pass waits out A's reader for ever and
 * B starves -- which is the very hazard the rotation exists to prevent,
 * reintroduced.  Measured, not reasoned: a probe with a read side held
 * open on A showed B's epoch never advancing past 1 for 5 s.
 *
 * Re-checking also keeps the cost right, which a plain timeout would not.
 * A writer behind a long reader must not burn CPU: that is what the park
 * is for, and it is what davros's 5 ms forward step needs (a pass that
 * gave up every RCU_PARK_NS would re-run the RCU_SPIN_NS spin phase each
 * time, several percent of a core for the whole read side).  Here a pass
 * with no other domain waiting parks exactly as it did before domains
 * existed, and one with another domain waiting gives up after at most one
 * park, so the other domain waits about RCU_PARK_NS.
 */
#define RCU_DRAIN_TURNS 64
static int
__rcu_drain(struct rcu_state *d, uint64_t old, int yield_to_others)
{
	int64_t start = 0, now = 0;
	int spun = 0, turns = 0;

	while (__rcu_readers_in(d, old)) {
		if (__xtc_current_task() != NULL) {
			void *proc_ctx = __xtc_proc_ctx_save();
			if (xtc_sim_clock_is_active())
				xtc_sim_clock_advance(1000);
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
			if (yield_to_others && ++turns >= RCU_DRAIN_TURNS) {
				turns = 0;
				if (__rcu_async_other_pending(d))
					return 0;
			}
			continue;
		}
		/* A plain thread during a simulation run (a device worker
		 * beside the run) neither parks nor reads a clock: the park's
		 * deadline is wall-clock time, and the virtual clock's skew
		 * jitter would draw from the run's stream at a wall-clock-
		 * dependent point.  It spins, as before the park existed. */
		if (__xtc_sim_active()) {
			sched_yield();
			if (yield_to_others && ++turns >= RCU_DRAIN_TURNS) {
				turns = 0;
				if (__rcu_async_other_pending(d))
					return 0;
			}
			continue;
		}
		if (!spun) {
			(void)__os_clock_mono(&now);
			if (start == 0)
				start = now;
			spun = now - start >= RCU_SPIN_NS;
			/*
			 * Once the budget is spent it parks at once.  One more
			 * yield on a CPU busy with other runnable threads can
			 * cost a whole scheduler quantum (94 ms under FreeBSD's
			 * ULE), and the reader's wake cannot reach a writer that
			 * is not parked.
			 */
			if (!spun) {
				sched_yield();
				continue;
			}
		}
		__rcu_park(d, old);
		if (yield_to_others && __rcu_async_other_pending(d))
			return 0;
	}
	return 1;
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
 * (On x86-64 the publish and F_R are one seq_cst exchange rather than a
 * release store and a fence.  That substitution rests on the hardware,
 * not on this argument; read_lock says why.  Everywhere else F_R is the
 * fence this argument names.)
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
 *      does see the slot: it was registered under __rcu_lock before P,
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
 *
 * `yield_to_others` passes the give-up test through to __rcu_drain: the
 * call may then return WITHOUT having drained, which it reports by
 * returning 0 rather than its new_e.  Only the reclaimer's rotation uses
 * it, and a 0 return is what makes the reclaimer move on to another domain
 * rather than block here.  A 0 return proves nothing and must free nothing,
 * which is why the reclaim below is skipped as well: the epoch was advanced
 * (that is harmless and never undone, the epoch only rises), but this call
 * waited out no reader.
 */
static uint64_t
__rcu_synchronize_b(struct rcu_state *d, int yield_to_others)
{
	uint64_t old, new_e;
	struct retired *to_free, *r, **pp;
	int reclaim_bucket;

	if (XTC_DST_BUG(XTC_DST_BUG_RCU_EPOCH_STORE)) {
		old = xtc_atomic_load_u64(&d->epoch, xtc_mo_acquire);
		if (__xtc_current_task() != NULL) {
			/* The preemption between load and store, on the sim. */
			void *proc_ctx = __xtc_proc_ctx_save();
			xtc_yield();
			__xtc_proc_ctx_restore(proc_ctx);
		}
		xtc_atomic_store_u64(&d->epoch, old + 1, xtc_mo_release);
	} else {
		old = xtc_atomic_fetch_add_u64(&d->epoch, 1, xtc_mo_seq_cst);
	}
	new_e = old + 1;
	/* F_W: the advance before the scan (see above). */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);

	/* Wait for all readers active in epoch <= old to drain.
	 * (Readers see the new epoch on their next read_lock.) */
	if (!__rcu_drain(d, old, yield_to_others))
		return 0;

	if (new_e < 2)
		return new_e;
	reclaim_bucket = (int)((new_e - 2) % XTC_RCU_NBUCKETS);
	to_free = NULL;
	(void)__xtc_mtx_lock(&__rcu_lock);
	pp = &d->buckets[reclaim_bucket];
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
	(void)__xtc_mtx_unlock(&__rcu_lock);

	__rcu_free_list(to_free);
	return new_e;
}

/* The unbounded synchronize: it returns only once it has drained, so its
 * return is always this call's own new_e. */
static uint64_t
__rcu_synchronize(struct rcu_state *d)
{
	return __rcu_synchronize_b(d, 0);
}

void
xtc_rcu_domain_synchronize(xtc_rcu_domain_t *dom)
{
	(void)__rcu_synchronize(dom != NULL ? dom : &__rcu);
}

void
xtc_rcu_synchronize(void)
{
	(void)__rcu_synchronize(&__rcu);
}

/*
 * Create a reclamation domain, out of the fixed array: the first element
 * no caller holds.  Returns XTC_OK; XTC_E_INVAL on a NULL out; XTC_E_AGAIN
 * at the cap (XTC_RCU_DOMAINS, the default domain included), which is the
 * shape of every other caller-visible resource limit in the library.
 *
 * It allocates nothing, which is the point of the array of structs, so it
 * cannot fail for memory and has nothing to answer for under the simulator.
 *
 * THE EPOCH IS MONOTONIC PER ELEMENT, and never reset.  A recycled element
 * carries on from where its previous domain stopped; only an element that
 * has never been used is lifted from 0 to XTC_RCU_EPOCH_START.  That is a
 * safety property, not tidiness, and it is the reason this call resets so
 * little:
 *
 * A reader publishes the epoch it read into its slot's active_epoch, and
 * __rcu_readers_in treats a slot as holding a read side when
 * `a != 0 && a <= old`.  That comparison is sound only while every value
 * the element's epoch ever takes rises.  Reset the epoch here and it is
 * not: a reader that loaded 7 from the outgoing domain, and publishes it
 * after this call has stored 1, leaves a = 7 in a slot on this element's
 * registry, so the new domain's first writers scan with old near 1, read
 * 7 > old, and conclude there is no reader -- then free a record under
 * one.  Monotonicity removes that case rather than relying on the window
 * being narrow, and it costs nothing: the epoch is 64 bits.
 *
 * It also keeps the retired records honest, for the same reason: a record
 * stamped 7 in the outgoing domain could be freed by a new domain's
 * synchronize reaching new_e = 3.  xtc_rcu_domain_destroy drains every
 * record, so no such record should exist, but the stamp argument should not
 * depend on destroy having succeeded.
 *
 * THE READER'S CACHED (domain, slot) PAIR SURVIVES RECYCLING, which is the
 * other thing this element being reused has to answer for.  Take a thread T
 * that read domain A, so T's rcu_self caches (A, s) and s sits on A's
 * element's registry; A is destroyed; a create hands the same element back
 * as A'; T now reads A'.  T's fast path compares the cached domain against
 * the element address, which matches, and the registry generation, which
 * create and destroy do not touch -- so it HITS and uses s.  That is
 * correct, because s is legitimately this element's slot: it is still on
 * this element's registry (destroy leaves idle slots there), its `dom`
 * names this element, and its active_epoch is 0 because destroy returns
 * XTC_E_STATE rather than succeeding while a read side is open.  So s is
 * exactly what a fresh registration would have produced, minus the work.
 * The generation compare is what covers the one case where s is NOT valid:
 * xtc_rcu_fini between the two reads frees every slot and bumps the
 * generation, so the cache misses and the refresh registers a new slot.
 * test_rcu /domain_recycle_cached_slot pins both arms, on a thread and on a
 * fiber.
 *
 * The park lock and condvar are assigned their static initializers rather
 * than pthread_mutex_init'd, so the objects in a recycled element are valid
 * whether or not it was ever used, and so the FORK CHILD's handler, which
 * may make no call, can reset them the same way (see __rcu_atfork_child).
 */
int
xtc_rcu_domain_create(xtc_rcu_domain_t **out)
{
	static const pthread_mutex_t mtx0 = PTHREAD_MUTEX_INITIALIZER;
	static const pthread_cond_t cv0 = PTHREAD_COND_INITIALIZER;
	struct rcu_state *d = NULL;
	int i;

	if (out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	(void)__xtc_mtx_lock(&__rcu_lock);
	for (i = 1; i < XTC_RCU_DOMAINS; i++)
		if (!__rcu_domains[i].live) {
			d = &__rcu_domains[i];
			break;
		}
	if (d != NULL) {
		/*
		 * Only an element never used before: its epoch is 0, which
		 * is the "not in a read side" value a reader must never
		 * publish.  A recycled element keeps its epoch, for the
		 * reason above.
		 */
		if (d->epoch < XTC_RCU_EPOCH_START)
			xtc_atomic_store_u64(&d->epoch, XTC_RCU_EPOCH_START,
			    xtc_mo_relaxed);
		d->waiters = 0;
		d->wait_epoch = 0;
		d->park_gen = 0;
		d->noslot = 0;
		d->noslot_thr = 0;
		d->park_lock = mtx0;
		d->park_cv = cv0;
		d->inited = 1;
		/*
		 * Published last, under the lock: a reader naming this
		 * domain can only have the pointer this call is about to
		 * return, so nothing reaches it before the stores above.
		 */
		d->live = 1;
		__rcu_domains_live++;
	}
	(void)__xtc_mtx_unlock(&__rcu_lock);
	if (d == NULL)
		return XTC_E_AGAIN;
	*out = d;
	return XTC_OK;
}

/*
 * Destroy a domain: DRAIN rather than refuse.
 *
 * THE RULE AND WHY IT IS THIS ONE.  The caller's contract is that no read
 * side on d is open and no writer of d is in flight, exactly as
 * xtc_rcu_fini's is for the default domain.  What destroy does about
 * retirements, though, is drain them: it runs a grace period of its own and
 * frees what that period released, repeatedly, until d has nothing pending.
 * It does not refuse while retirements are outstanding.
 *
 * Refusing would be the easier contract to implement and the worse one to
 * use.  A caller gets the pending state from xtc_rcu_retire_async, which is
 * asynchronous by construction: the reclaimer frees a batch some time after
 * the retire returns, so a caller who wants to destroy a domain would have
 * to poll an error code with no event to wait on, and the obvious loop
 * (`while (destroy(d) == XTC_E_AGAIN) ;`) is a spin whose exit depends on a
 * thread the caller cannot see.  Draining puts that wait where it belongs,
 * inside the call, and matches what xtc_rcu_fini already does for the
 * process.  davros's use is exactly this: unload a model, destroy its
 * domain, and the mapping must be gone when the call returns.
 *
 * What it CANNOT do is wait out a reader.  A read side still open on d
 * belongs to a thread or fiber this call cannot reach, and whose next
 * read_unlock will write into a slot on d's registry; draining would hang
 * instead of returning, and a hang in a teardown path is worse than an
 * error.  So a reader still inside after the drain is XTC_E_STATE and the
 * domain stays live, which is the one case the caller broke the contract.
 * Note that the drain's own grace period is what makes that check sharp: a
 * reader that merely overlapped the start of destroy has left by then, so
 * XTC_E_STATE means a read side the caller really did leave open.
 *
 * The element goes back to the array for xtc_rcu_domain_create to hand out
 * again (live = 0), never to the heap: see __rcu_domains.  d's registry of
 * IDLE slot records stays on the element, because those records belong to
 * the process's slab and to the readers that registered them, which may
 * read this element again if create hands it back; xtc_rcu_fini frees them,
 * as it frees the default domain's.
 *
 * USING THE HANDLE AFTER THIS RETURNS IS UNDEFINED, and it fails SILENTLY
 * rather than loudly, which is worth being plain about because recycling is
 * what makes it so.  The handle names an element that still exists, so a
 * domain_read_lock or domain_retire on it does not fault: it joins whatever
 * domain a later create put there, so a record retired through a stale handle
 * is freed on another subsystem's grace period, and a read side taken through
 * one holds up another subsystem's writers.  Nothing here can detect it -- a
 * generation on the handle would, but the handle is the element address and
 * giving it a generation means an indirection on the read side's fast path,
 * which is the cost this whole design exists to avoid.  So it is the caller's
 * rule, stated in xtc_rcu(3) and the header: a destroyed handle is dead, like
 * a freed pointer.
 */
int
xtc_rcu_domain_destroy(xtc_rcu_domain_t *d)
{
	uint64_t newest;
	struct retired *r;
	int b, pending;

	if (d == NULL || d == &__rcu || !d->live)
		return XTC_E_INVAL;
	/*
	 * Drain: a grace period of this call's own, then the records it
	 * released.  __rcu_synchronize frees what it proved safe itself, so
	 * the loop is "synchronize until nothing is left".  It terminates
	 * because nothing new is retired on d (the caller's contract) and
	 * each pass advances the epoch by one, so every bucket index is
	 * visited within XTC_RCU_NBUCKETS passes.
	 *
	 * The reclaimer's records for d come first, because they are not in
	 * a bucket yet and a synchronize would not see them: they are taken
	 * off d's pending list and retired into d's buckets, which the loop
	 * then drains.  A batch the reclaimer is in the middle of (d's
	 * async_batch) is NOT taken -- it belongs to that pass, which will
	 * free it or put it back -- so destroy waits for it to settle first.
	 */
	__rcu_async_reclaim_domain(d);
	for (;;) {
		newest = 0;
		pending = 0;
		(void)__xtc_mtx_lock(&__rcu_lock);
		for (b = 0; b < XTC_RCU_NBUCKETS; b++)
			for (r = d->buckets[b]; r != NULL; r = r->next) {
				pending = 1;
				if (r->epoch > newest)
					newest = r->epoch;
			}
		(void)__xtc_mtx_unlock(&__rcu_lock);
		if (!pending)
			break;
		while (__rcu_synchronize(d) < newest + 2)
			;
	}
	/*
	 * A reader still inside is the caller's error, and the one thing
	 * this call must not wait for: see the block comment.  The epoch
	 * read is the current one, so a reader in ANY epoch counts.
	 */
	if (__rcu_readers_in(d, xtc_atomic_load_u64(&d->epoch,
	        xtc_mo_acquire)))
		return XTC_E_STATE;
	(void)__xtc_mtx_lock(&__rcu_lock);
	d->live = 0;
	d->inited = 0;
	__rcu_domains_live--;
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return XTC_OK;
}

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

/*
 * Take one domain's pending list as the reclaimer's batch for that domain,
 * scanning the domains in ROTATION from __rcu_async.next_dom.  Returns the
 * batch and names its domain through *out_d, or NULL when no domain has
 * anything pending.  __rcu_async.lock held.
 *
 * The rotation starts one PAST the domain taken, so the next pass reaches a
 * different domain first.  That is half of the starvation argument in
 * __rcu_reclaim_pass; the drain's give-up test is the other half.
 *
 * The order is by ARRAY INDEX, never by pointer value, so two runs of one
 * seed under the simulator reclaim in the same order (the replay check in
 * test_sim_rcu depends on it; see AGENTS.md on hlc_phys_ms for the class of
 * bug this avoids).
 */
static struct retired *
__rcu_async_take(struct rcu_state **out_d)
{
	int i, di;

	for (i = 0; i < XTC_RCU_DOMAINS; i++) {
		di = (__rcu_async.next_dom + i) % XTC_RCU_DOMAINS;
		if (__rcu_domains[di].async_head != NULL) {
			struct rcu_state *d = &__rcu_domains[di];
			struct retired *batch = d->async_head;
			d->async_head = NULL;
			d->async_batch = batch;
			__rcu_async.next_dom = (di + 1) % XTC_RCU_DOMAINS;
			*out_d = d;
			return batch;
		}
	}
	*out_d = NULL;
	return NULL;
}

/* 1 while any domain has a record pending or a batch in a pass.
 * __rcu_async.lock held. */
static int
__rcu_async_any_pending(void)
{
	int di;

	for (di = 0; di < XTC_RCU_DOMAINS; di++)
		if (__rcu_domains[di].async_head != NULL ||
		    __rcu_domains[di].async_batch != NULL)
			return 1;
	return 0;
}

/*
 * 1 while a domain OTHER than `self` has retirements waiting for the
 * reclaimer.  This is what a drain inside a reclaimer pass re-checks to
 * decide whether to give up and let the rotation move on, so it is called
 * from the drain loop and takes __rcu_async.lock itself.
 *
 * It is re-read rather than passed in from the start of the pass, because
 * the work it asks about can ARRIVE during the pass: see the argument in
 * __rcu_drain.
 */
static int
__rcu_async_other_pending(const struct rcu_state *self)
{
	int di, other = 0;

	(void)__xtc_mtx_lock(&__rcu_async.lock);
	for (di = 0; di < XTC_RCU_DOMAINS; di++)
		if (&__rcu_domains[di] != self &&
		    __rcu_domains[di].async_head != NULL) {
			other = 1;
			break;
		}
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return other;
}

/*
 * ONE RECLAIMER PASS over a batch __rcu_async_take returned, on the domain
 * it came from.  Returns 1 when the batch was freed, 0 when this pass could
 * not prove a grace period of that domain and PUT THE BATCH BACK for a later
 * pass.  No lock held while it synchronizes or frees, so a free function may
 * call into xtc_rcu.  The thread and, under the simulator, the reclaimer
 * fiber both run it.
 *
 * d->async_batch stays set until the free functions have RUN, not just until
 * the list is detached, and xtc_rcu_domain_destroy depends on that: it waits
 * for async_batch to clear before it decides the domain has nothing pending.
 * Clearing the field before the frees let destroy return while the reclaimer
 * was still running callbacks, so a caller that destroyed a domain right
 * after retiring asynchronously could see a record not yet freed -- which is
 * exactly what destroy promises not to do.  Found by test_rcu
 * /domain_async_destroy_drains under TSan, 1 run in 25 (it reported "1 == 2":
 * one of two records freed).
 *
 * THE GRACE-PERIOD RULE, which is per domain and is the thing to get right.
 * A record stamped r is safe to free only when a synchronize OF ITS OWN
 * DOMAIN that THIS pass made returned new_e >= r + 2.  Neither half is
 * negotiable:
 *
 * - Its own domain, because r is a stamp from that domain's epoch.  A grace
 *   period of another domain says nothing about it: domain B's readers are
 *   not domain A's, so B's drain never waited for the reader that holds a
 *   record retired in A.  Freeing A's batch on B's period is a
 *   use-after-free, and it is exactly what plant 181 does.
 * - Its own call, because the EPOCH'S VALUE does not prove a grace period:
 *   xtc_rcu_synchronize advances the epoch with its fetch-add BEFORE it
 *   drains, so the epoch can read r + 2 while both of the calls that
 *   advanced it still wait for a reader holding r.  That was the blocker
 *   p169's rv-rcu found (REVIEW-rcusup2 B-B1, fixed in 2a10ecb7, and a
 *   measured use-after-free in 20 of 20 runs with two other threads
 *   synchronizing).  __rcu_synchronize returns the new_e its OWN drain
 *   proved, and only that value is compared.  Note that the comparison is
 *   inside the per-domain loop and must stay there: each domain's pass
 *   tests its own call's return against its own batch's newest stamp.
 *
 * THE STARVATION HAZARD, which the rotation exists for.  A domain whose
 * readers never leave must not stop another domain's reclamation.  With a
 * naive loop it would: the reclaimer would block in that domain's drain
 * forever and never look at the others, so a stuck reader on a dead model's
 * domain would leak every other model's memory.  Three things together
 * bound it:
 *
 * - the drain GIVES UP when another domain has retirements waiting, which
 *   it RE-CHECKS as it waits (__rcu_async_other_pending, after each park)
 *   rather than deciding once at the start.  That is the correction a probe
 *   forced: with the test taken as a snapshot when the batch was taken, the
 *   reclaimer commits to A's drain while A is the only domain with work,
 *   and a retire that arrives on B afterwards waits for ever -- measured,
 *   B's epoch never left 1 for 5 s with a read side held on A.  Re-checking
 *   also keeps the common case cheap: with nothing else waiting the drain
 *   parks exactly as it did before domains existed, so a writer behind a
 *   long reader still costs no CPU;
 * - __rcu_async_take rotates, so the next pass starts at the domain AFTER
 *   this one and reaches every other domain before coming back;
 * - a 0 return puts the batch back on the domain's pending list rather than
 *   dropping it, so nothing is lost: the records are tried again, once per
 *   trip round the rotation.
 *
 * So a domain with a stuck reader delays only its OWN reclamation, and
 * costs the others about one RCU_PARK_NS per trip.  The alternative the
 * design named -- parking on the union of the domains' condvars -- needs one
 * shared condvar, which would undo the per-domain parking that makes a
 * domain's writer deaf to another domain's readers, so the timed park plus
 * the re-check is the right one.
 *
 * Progress, since a drain can now return without draining: a pass that
 * returns 0 leaves the epoch advanced (harmless, the epoch only rises) and
 * the batch pending, and the reclaimer loop does not sleep while anything is
 * pending, so it keeps trying.  A give-up happens only when another domain
 * has work, i.e. only when there is something else to make progress on, so
 * the loop cannot spin between two stuck domains without each park.  The one
 * thing that does not finish is a domain whose reader never leaves, which is
 * the application's doing and which no reclaimer can fix.
 */
static int
__rcu_reclaim_pass(struct rcu_state *d, struct retired *batch)
{
	struct retired *r, *last;
	uint64_t newest = 0, new_e;
	int ok = 0;

	for (r = batch; r != NULL; r = r->next)
		if (r->epoch > newest)
			newest = r->epoch;
	if (XTC_DST_BUG(XTC_DST_BUG_RCU_RECL_EPOCH)) {
		while (xtc_rcu_domain_current_epoch(d) < newest + 2)
			xtc_rcu_domain_synchronize(d);
		ok = 1;
	} else {
		/*
		 * The plant synchronizes the DEFAULT domain instead of this
		 * batch's own, i.e. it frees A's batch on the strength of B's
		 * grace period.  That is the cross-domain use-after-free the
		 * rule above forbids.
		 */
		struct rcu_state *sd =
		    XTC_DST_BUG(XTC_DST_BUG_RCU_DOMAIN_RECLAIM_CROSS)
		    ? &__rcu : d;
		while ((new_e = __rcu_synchronize_b(sd, 1)) != 0) {
			if (new_e >= newest + 2) {
				ok = 1;
				break;
			}
		}
	}
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	if (!ok) {
		/* Back on the pending list, at the end, so records that
		 * arrived during the pass are not starved behind it. */
		for (last = batch; last->next != NULL; last = last->next)
			;
		last->next = d->async_head;
		d->async_head = batch;
		d->async_batch = NULL;
	}
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	if (!ok)
		return 0;
	/*
	 * The frees run with async_batch STILL SET (see above), and it is
	 * cleared after them.  A free function may call into xtc_rcu, so the
	 * lock cannot be held across them.
	 */
	__rcu_async_freed(__rcu_free_list(batch));
	(void)__xtc_mtx_lock(&__rcu_async.lock);
	d->async_batch = NULL;
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return 1;
}

#if !defined(XTC_IO_BACKEND_SIM)
/*
 * The reclaimer thread (see struct rcu_async).  Sleeps until some domain
 * has a pending record or a stop arrives, then runs one pass per
 * non-empty domain in rotation.  Records that arrive during a pass wait
 * for the next.
 */
static void *
__rcu_reclaimer(void *arg)
{
	struct rcu_state *d;
	struct retired *batch;

	(void)arg;
	(void)__os_thread_setname("xtc-rcu-reclaim");
	/*
	 * The reclaimer calls the RETIRING CALLER's xtc_rcu_free_fn, so a
	 * fault in that function happens here, on a thread that starts with
	 * every signal blocked -- which the kernel force-kills with the
	 * default action, leaving no crash dump (report 34's class).  No
	 * preemption signal: this is a thread, never a fiber.
	 */
	__os_thread_open_fault_signals(0);
	for (;;) {
		(void)__xtc_mtx_lock(&__rcu_async.lock);
		/* The reclaimer's own thread, never a fiber. */
		while (!__rcu_async_any_pending() && !__rcu_async.stop) {
			__rcu_async.sleeping = 1;
			(void)pthread_cond_wait(&__rcu_async.cv, /* XTC_BLOCKING_OK */
			    &__rcu_async.lock);
			__rcu_async.sleeping = 0;
		}
		batch = __rcu_async_take(&d);
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		if (batch == NULL)
			return NULL; /* stop, nothing left */
		(void)__rcu_reclaim_pass(d, batch);
	}
}
#else
/*
 * The reclaimer in a simulator build: a fiber of the run, spawned on the
 * caller's loop by the retire_async that finds none, which runs passes
 * until every domain's list is empty and then ends.  It runs the thread's
 * pass, so DST covers the reclaimer's grace-period logic and its rotation,
 * and the run cannot reach quiescence before it has freed what was retired
 * during it.  A run that stops early (its step budget, a deadlock) leaves
 * the fiber with its loop; xtc_rcu_fini then forgets it and frees the
 * lists, and the batch the fiber held is leaked with the failed run.
 */
static intptr_t
__rcu_reclaimer_fiber(void *arg)
{
	struct rcu_state *d;
	struct retired *batch;

	(void)arg;
	for (;;) {
		(void)__xtc_mtx_lock(&__rcu_async.lock);
		batch = __rcu_async_take(&d);
		if (batch == NULL)
			__rcu_async.running = 0;
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		if (batch == NULL)
			return 0;
		(void)__rcu_reclaim_pass(d, batch);
	}
}
#endif

/*
 * fork.  Only the forking thread survives in the child, and rcu's state
 * crosses the fork as a fuzzy snapshot: any other thread may have held
 * one of rcu's locks (the reclaimer rescans under __rcu_lock every
 * millisecond while it waits, a reader wakes a writer under the park
 * lock, a retire or a free holds a slab's chunk lock), may have been
 * half way through linking a slot into the registry or a record into a
 * bucket, and may have been inside a read side.  On a weakly ordered
 * CPU the child can even see a list head without the stores that filled
 * in the node it points at.
 *
 * So the child does not repair that state, it DISCARDS AND REBUILDS it,
 * EAGERLY, in the handler, on the forking thread.
 *
 * Why eager.  A lazy rebuild (on the child's first rcu call) reads the
 * owner list of whatever thread happens to run it.  If that is a thread
 * the CHILD created, its list is empty, so the rebuild keeps nothing
 * and drops the FORKING thread's own read side, which every version of
 * this contract treats as surviving the fork.  That is a
 * use-after-free, reachable from supported use: fork, start a thread,
 * call rcu there.  Doing the whole rebuild in the handler removes the
 * question of which thread runs it, and with it a class of bug that
 * depended on timing (an earlier lazy design, and two holes found in
 * review before it; .agent/p169/NOTES-rcusup.md).
 *
 * What the handler may do.  It makes NO CALL, not one, and only stores.
 * FreeBSD's pthread_cond_init allocates with the public, interposable
 * calloc, and libthr runs child handlers in registration order, so this
 * handler, registered at load, runs before the child handler of any
 * allocator that registered later, while that allocator's prepare still
 * holds its lock.  A handler that allocated would hang every fork child
 * of every program that links libxtc.  That is why the locks and
 * condition variables are reset by assigning their static initializers
 * (NULL on FreeBSD, rebuilt lazily outside fork), why the forking
 * thread's slots are found through the owner table rather than a
 * thread-local (a TLS reference in a shared library compiles to a call
 * to __tls_get_addr, which can allocate for a dlopen'd module), and why
 * the struct copies below are written out field by field, so no
 * compiler emits a memcpy.  There is no prepare handler either, for the
 * mirror-image reason: one that took an rcu lock would deadlock the
 * PARENT inside fork() against an allocator registered after libxtc,
 * since a thread can hold an rcu lock across an allocation (__chunk_new
 * under a slab's chunk lock).  Both failures were measured; see
 * .agent/p169/REREVIEW-lts218.md.
 *
 * "No call" means in every SHIPPED build, and test/dist/
 * test_rcu_nocall.sh holds the line by disassembling this function out
 * of the built library.  A SANITIZER build does instrument it, so the
 * handler there calls into the sanitizer runtime: that is why the gate
 * skips an instrumented build and why test_rcu skips the fork cases
 * under TSan (which refuses a fork in a multi-threaded process
 * anyway).  Neither configuration ships, and a sanitizer runtime is
 * loaded before libxtc rather than interposed after it, so it is not
 * the hazard the rule exists for.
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
 *
 * When the owner table cannot be trusted (no verified thread-pointer
 * key on this target, the table was full, or two live threads presented
 * one key), the child keeps NO read sides and says so once.  That costs
 * liveness, never safety: a kept slot that should have been dropped
 * only delays grace periods, while a dropped slot that should have been
 * kept is a use-after-free.
 */
#if !defined(_WIN32)
/*
 * fork child: the whole rebuild, with stores only.
 *
 * Runs on the forking thread, single-threaded (the child has no other
 * thread until it creates one, which it cannot do before fork returns),
 * so nothing here takes a lock and every access is plain.
 */
static void
__rcu_atfork_child(void)
{
	static const pthread_mutex_t mtx0 = PTHREAD_MUTEX_INITIALIZER;
	static const pthread_cond_t cv0 = PTHREAD_COND_INITIALIZER;
	struct rcu_tls *keep = NULL, *t, *next;
	struct rcu_self *me = NULL;
	void *key;
	uint32_t old_gen, new_gen;
	size_t i, h;
	int b, di;

	/*
	 * The locks and condition variables first: a condvar's waiters are
	 * gone with their threads and a mutex's holder may be too, so a
	 * fresh object is the only correct state.  Assignment of the
	 * static initializer calls nothing.
	 */
	/* The one registry lock; each domain's park lock and condvar go
	 * through the per-domain loop below. */
	RCU_ASSIGN_NOCALL(__rcu_lock, mtx0);
	RCU_ASSIGN_NOCALL(__rcu_async.lock, mtx0);
	RCU_ASSIGN_NOCALL(__rcu_async.cv, cv0);
	RCU_ASSIGN_NOCALL(__rcu_slab_init_lock, mtx0);

	old_gen = __rcu_gen;
	new_gen = old_gen + 1u;

	/*
	 * Find the forking thread's owner list through the table, keyed on
	 * its thread pointer (one register read).  An entry whose key does
	 * not match cannot belong to this thread.
	 *
	 * TWO live entries under one key mean the key does not identify a
	 * thread on this host, and the handler cannot tell which of them is
	 * the forking thread's: keeping the wrong one's read sides would
	 * leave the child holding a slot no thread there can ever unlock, so
	 * every grace period in it would hang.  That is worse than keeping
	 * none, so the child goes conservative and says so.  Two entries
	 * MATCHING one key are two live threads: a thread claims at most one
	 * entry per process, and the publish order (self and gen, fence,
	 * then the key; the key cleared first on release, both under
	 * __rcu_lock) leaves a halfway entry without a key, so the test
	 * below skips it and it is counted as no match at all.
	 *
	 * The claim-time check cannot cover this.  It runs once per thread,
	 * on that thread's first registration, so a key that is distinct
	 * then and AMBIGUOUS later -- the Darwin hazard the key comment
	 * names, where the low bits could move with the CPU -- is never
	 * looked at again.  This is the check that protects the child, and
	 * it reads the key as it stands at the fork.
	 */
	if (!__rcu_owners_off && (key = __rcu_tp_key()) != NULL) {
		uint32_t best = 0;
		struct rcu_self *found = NULL;
		int matches = 0;
		for (i = 0; i < XTC_RCU_OWNERS; i++) {
			/* A halfway entry fails one of these and so is
			 * neither accepted nor counted as a match. */
			if (__rcu_owners[i].key != key ||
			    __rcu_owners[i].self == NULL)
				continue;
			matches++;
			if (found == NULL || __rcu_owners[i].gen >= best) {
				found = __rcu_owners[i].self;
				best = __rcu_owners[i].gen;
			}
		}
		if (matches > 1) {
			__rcu_owners_off = 1;
			found = NULL;
		}
		/*
		 * The list was written by this thread, before the fork, so
		 * it is consistent.  Take it only if it belongs to the
		 * current registry generation; an older one names slots
		 * xtc_rcu_fini freed.
		 */
		if (found != NULL && best == old_gen &&
		    found->owned_gen == old_gen) {
			me = found;
			keep = me->owned;
		} else if (found != NULL) {
			/*
			 * An entry naming this thread that the handler does
			 * not trust.  Keeping nothing is the right answer (an
			 * older generation's list names slots xtc_rcu_fini
			 * freed), but it is NOT the same event as having
			 * nothing to keep, so report it rather than let a
			 * rejection pass in silence.
			 */
			__rcu_forked_cold = XTC_RCU_COLD_STALE;
		}
	}
	/*
	 * No owner entry for the forking thread: it had registered no slot
	 * (nothing to keep, which is the common case and not worth a word),
	 * or the eager path is off for this process.  Only the second is
	 * worth reporting; so is the rejected entry above.  Either way the
	 * report happens outside fork(), where logging is allowed.
	 */
	if (__rcu_owners_off)
		__rcu_forked_cold = XTC_RCU_COLD_TABLE;

	/*
	 * Everything the child does not keep, dropped without a free.
	 *
	 * NB: the two table clears write through a volatile pointer, which
	 * stops the compiler turning a loop of NULL stores into a memset
	 * call.  It does exactly that otherwise: clang -O2 emitted
	 * `call memset` here for the 64-entry fiber table, and a call is
	 * the one thing this handler may not make.  Volatile forbids the
	 * rewrite without forbidding the stores.
	 */
	for (b = 0; b < XTC_RCU_FTBL_SIZE; b++)
		*(struct rcu_tls *volatile *)&__rcu_ftbl[b] = NULL;
	__rcu_async.running = 0;
	__rcu_async.stop = 0;
	__rcu_async.sleeping = 0;
	__rcu_async.pending = 0;
	__rcu_async.next_dom = 0;
	/*
	 * EVERY DOMAIN, not just the default: a child that keeps a read side
	 * on domain 1 and finds domain 1's registry still naming the parent's
	 * threads would wait forever on its first synchronize there.  The
	 * fixed array of STRUCTS is what makes this reachable from a handler
	 * that may not call: the loop is plain loads and stores over storage
	 * that always exists, with no pointer to test, no count to read
	 * without the lock it may not take, and nothing to allocate.  Every
	 * element is reset, live or not, because resetting an idle one costs
	 * a handful of stores and removes the question of whether a create
	 * raced the fork (it cannot: fork() is a serialisation point for the
	 * forking thread, but another thread's create may have published
	 * `live` without the stores that filled the struct in, which the
	 * blanket reset makes harmless).
	 *
	 * Each domain's park lock and condvar go through the same
	 * RCU_ASSIGN_NOCALL byte copy as the one registry lock above, for the
	 * same reason: pthread_mutex_init is a call.
	 */
	for (di = 0; di < XTC_RCU_DOMAINS; di++) {
		struct rcu_state *d = &__rcu_domains[di];
		/*
		 * The plant stops after domain 0, so every other domain's
		 * registry still names the parent's threads and its parking
		 * state is the parent's.  The child's first grace period on
		 * such a domain waits for a thread it does not have.
		 */
		if (di > 0 &&
		    XTC_DST_BUG(XTC_DST_BUG_RCU_DOMAIN_FORK_FIRST_ONLY))
			break;
		d->registry = NULL;
		/* The inherited retirements, pending and in a pass alike,
		 * dropped without a free: their callbacks may need threads,
		 * loops or locks the child does not have. */
		d->async_head = NULL;
		d->async_batch = NULL;
		for (b = 0; b < XTC_RCU_NBUCKETS; b++)
			*(struct retired *volatile *)&d->buckets[b] = NULL;
		RCU_ASSIGN_NOCALL(d->park_lock, mtx0);
		RCU_ASSIGN_NOCALL(d->park_cv, cv0);
		d->waiters = 0;
		d->wait_epoch = 0;
		d->park_gen = 0;
		/*
		 * The slotless counts: the forking thread's own count lives in
		 * a thread-local the handler cannot read, so every domain
		 * starts from zero and a slotless reader on this thread is
		 * released early.  Precision, never safety.
		 */
		d->noslot = 0;
		d->noslot_thr = 0;
	}
	/*
	 * `live` and __rcu_domains_live are NOT reset: a domain the parent
	 * created is still a domain in the child, holding the same objects,
	 * and the child may go on using it (that is what plant 183's case
	 * and /fork_domain_reader check).  So the child inherits the count
	 * as it inherits the memory, and xtc_rcu_fini in the child refuses
	 * for the same reason it would in the parent.  Nothing to do here,
	 * which is worth saying explicitly: the reset loop above deals with
	 * what the FORK invalidated (locks, registries, parking), and a
	 * domain's existence is not that.
	 */

	/*
	 * The slabs are abandoned rather than destroyed: a chunk lock may
	 * be inherited held, and xtc_slab_destroy would take it and hang.
	 * The child's first allocation creates fresh ones
	 * (__rcu_slabs_ensure, whose init lock is reset above).  The
	 * records the child keeps are the last pointers into the old
	 * slabs, so they are marked inherited and leaked at fini.
	 */
	__rcu_tls_slab = NULL;
	__rcu_retired_slab = NULL;

	/*
	 * Only the slotless read sides this thread entered itself survive;
	 * the rest belonged to threads the child does not have.  Reading
	 * them needs the thread's own count, which lives in a
	 * thread-local, so the handler cannot have it: the child starts
	 * from zero and a slotless reader on the forking thread is
	 * released early.  Such a reader has no slot to free under it (it
	 * is already counted as "hold off everything"), so this costs a
	 * grace period's precision in a path that only runs when both the
	 * slab and the heap failed, never safety.
	 */
	/*
	 * Re-link the kept slots into a fresh registry and fiber table.
	 *
	 * A kept fiber slot's TASK is re-tagged with the new generation
	 * too, through the slot's own `owner` pointer (a plain field, so
	 * still no call and no thread-local).  The task's cached gen must
	 * keep matching the registry, because both the read-side fast path
	 * and __xtc_rcu_task_gone ignore a slot whose cached gen is stale.
	 * Leaving it stale silently broke the loop-destroy route in the
	 * child: task_gone skipped the release, so the kept read side was
	 * never ended and every later grace period hung.
	 *
	 * A slot whose fiber is gone is NOT kept, and its `owner` is never
	 * dereferenced: the task struct may already be freed (that read and
	 * write were a use-after-free inside fork(), silent on an
	 * uninstrumented build), and the read side ended with the fiber, so
	 * there is nothing to keep.  The slot stays out of the child's
	 * registry and fiber table altogether; the child registers afresh
	 * if that task pointer ever comes back.
	 */
	for (t = keep; t != NULL; t = next) {
		next = t->own_next;
		if (t->owner_gone)
			continue;
		t->inherited = 1;
		/*
		 * Back onto ITS OWN domain's registry.  The owner list spans
		 * domains (it is per thread), which is exactly why each slot
		 * carries the domain it belongs to: the handler sorts the kept
		 * slots back by `dom` with no lookup and no allocation.
		 */
		t->next = t->dom->registry;
		t->dom->registry = t;
		if (t->owner != NULL) {
			h = __rcu_ftbl_hash(t->owner);
			t->tbl_next = __rcu_ftbl[h];
			__rcu_ftbl[h] = t;
			if (t->owner->rcu_slot == t)
				t->owner->rcu_gen = new_gen;
		}
	}

	/*
	 * The generation bump retires every cached slot pointer in the
	 * process, so a reader whose slot was dropped looks one up again
	 * instead of writing into a record this no longer tracks.  A kept
	 * fiber slot's owner finds it again through the fiber table, which
	 * is keyed on the task and was rebuilt above.
	 *
	 * The forking thread's own cache is re-tagged HERE, through the
	 * table's pointer to its rcu_self (not a thread-local reference,
	 * so still no call).  Without this its next read_unlock would
	 * refresh into a brand new slot and the H1b guard would swallow
	 * the unlock, leaving the kept slot at nest > 0 in the registry
	 * for good: every later grace period in the child would wait on a
	 * reader that has already left.  Only a cache that names a kept
	 * slot is re-tagged; one that was already stale names a slot
	 * xtc_rcu_fini freed, and the generation must keep hiding it.
	 */
	if (me != NULL) {
		me->owned = keep;
		me->owned_gen = new_gen;
		/*
		 * And the entry the handler itself read to get here: without
		 * this every LATER fork in the child would find it a
		 * generation behind, reject it, and keep nothing -- dropping
		 * the forking thread's open read side, the use-after-free the
		 * eager rebuild exists to close.  The other entries stay
		 * stale, which is right: they belong to threads the child
		 * does not have, so a later fork must not match them either,
		 * and a thread the CHILD creates claims a fresh entry at the
		 * generation of its own first registration.
		 */
		if (me->owner_claimed && me->owner_slot < XTC_RCU_OWNERS)
			__rcu_owners[me->owner_slot].gen = new_gen;
		if (me->slot != NULL && me->gen == old_gen)
			me->gen = new_gen;
		me->noslot = 0; /* its slotless count is dropped above */
	}
	__rcu_gen = new_gen;
}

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
	struct retired *rest = NULL, *r, *next;
	int join, di;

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
	for (di = 0; di < XTC_RCU_DOMAINS; di++) {
		for (r = __rcu_domains[di].async_head; r != NULL; r = next) {
			next = r->next;
			r->next = rest;
			rest = r;
		}
		__rcu_domains[di].async_head = NULL;
	}
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	__rcu_async_freed(__rcu_free_list(rest));
}

/* 1 while a reclaimer runs or records are pending on any domain's list. */
static int
__rcu_async_busy(void)
{
	int busy;

	(void)__xtc_mtx_lock(&__rcu_async.lock);
	busy = __rcu_async.running || __rcu_async_any_pending();
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return busy;
}

/*
 * Move d's pending retire_async records into d's retire buckets, on the
 * CALLER's thread, so a caller that must know when they are gone can drain
 * them with grace periods of its own.  Only xtc_rcu_domain_destroy wants
 * this: the reclaimer frees a batch some time after the retire returns, and
 * destroy's contract is that the memory is gone when it returns.
 *
 * It waits for a batch the reclaimer is in the middle of (d->async_batch) to
 * settle rather than taking it: that batch belongs to that pass, which will
 * free it or put it back on d->async_head, and two threads freeing one list
 * is a double free.  The wait covers the pass's FREE FUNCTIONS too, because
 * the pass clears async_batch only after they have run (see
 * __rcu_reclaim_pass) -- without that, destroy returned while callbacks were
 * still running and a caller saw a record it had retired not yet freed.  The
 * wait is bounded in practice by the pass's own give-up test, and destroy's
 * contract (no reader of d) is what makes that pass succeed.
 *
 * Each record keeps the epoch stamp retire_async gave it, which is a stamp
 * from d's epoch, so putting it in d's bucket by that stamp is exactly what
 * xtc_rcu_domain_retire would have done.  The pending count goes down here
 * because the record is no longer the reclaimer's.
 */
static void
__rcu_async_reclaim_domain(struct rcu_state *d)
{
	struct retired *take, *r, *next;
	int n = 0, b;

	for (;;) {
		(void)__xtc_mtx_lock(&__rcu_async.lock);
		if (d->async_batch == NULL) {
			take = d->async_head;
			d->async_head = NULL;
			(void)__xtc_mtx_unlock(&__rcu_async.lock);
			break;
		}
		(void)__xtc_mtx_unlock(&__rcu_async.lock);
		sched_yield();
	}
	if (take == NULL)
		return;
	(void)__xtc_mtx_lock(&__rcu_lock);
	for (r = take; r != NULL; r = next) {
		next = r->next;
		b = (int)(r->epoch % XTC_RCU_NBUCKETS);
		r->next = d->buckets[b];
		d->buckets[b] = r;
		n++;
	}
	(void)__xtc_mtx_unlock(&__rcu_lock);
	__rcu_async_freed(n);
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
xtc_rcu_domain_retire_async(xtc_rcu_domain_t *dom, void *p, xtc_rcu_free_fn fn)
{
	struct rcu_state *d = dom != NULL ? dom : &__rcu;
	struct retired *r;
	int heap, rc;

	if (p == NULL || fn == NULL)
		return XTC_E_INVAL;
	if (!__rcu_async_reclaims()) {
		xtc_rcu_domain_retire(d, p, fn);
		return XTC_OK;
	}
	/*
	 * The pending cap is for the PROCESS, not per domain: it bounds the
	 * memory the records themselves hold, which is one allocator's
	 * worth however many domains the records are spread over.  A caller
	 * at the cap gets XTC_E_AGAIN whichever domain it names, which is
	 * the honest answer (the reclaimer is behind) and is what keeps a
	 * program with 64 domains from pinning 64 times the memory one with
	 * a single domain may.
	 */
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
	/* THIS DOMAIN's epoch: the stamp is what the reclaimer compares
	 * against a grace period of this same domain, and a stamp from
	 * another domain's epoch would make that comparison meaningless. */
	r->epoch = xtc_atomic_load_u64(&d->epoch, xtc_mo_seq_cst);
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
	r->next = d->async_head;
	d->async_head = r;
	xtc_atomic_store_i32(&__rcu_async.pending, __rcu_async.pending + 1,
	    xtc_mo_relaxed);
	/* Only a sleeping thread waits on the cv; one in a pass takes the
	 * lists again when it ends. */
	if (__rcu_async.sleeping)
		(void)pthread_cond_signal(&__rcu_async.cv);
	(void)__xtc_mtx_unlock(&__rcu_async.lock);
	return XTC_OK;
}

int
xtc_rcu_retire_async(void *p, xtc_rcu_free_fn fn)
{
	return xtc_rcu_domain_retire_async(&__rcu, p, fn);
}

uint64_t
xtc_rcu_domain_current_epoch(const xtc_rcu_domain_t *dom)
{
	const struct rcu_state *d = dom != NULL ? dom : &__rcu;
	return xtc_atomic_load_u64(&d->epoch, xtc_mo_acquire);
}

uint64_t
xtc_rcu_current_epoch(void)
{
	return xtc_rcu_domain_current_epoch(&__rcu);
}

/* Test-only (not PUBLIC): retirements leaked because they could not be
 * recorded. */
uint64_t
__xtc_rcu_leaked(void)
{
	return xtc_atomic_load_u64(&__rcu_leaked, xtc_mo_relaxed);
}

/*
 * Test-only (not PUBLIC): this thread's owner-table key, or NULL on a
 * target with no verified one.  test_rcu uses it to tell whether a
 * thread pointer was reused after a thread exited, which is the case
 * the table's clear-at-exit exists for; exported so the test does not
 * carry its own copy of the per-target asm.
 *
 * NB: this and the two hooks below are the only external-linkage
 * test-only symbols in rcu.c, and what keeps them out of the ABI is
 * dist/libxtc.map, not their linkage: the version script exports only
 * what it names, so the shared library has none of them (test_symbols.sh
 * [C8] gates that).  libxtc.a does carry them as T, where a static
 * consumer defining a function of the same name would collide.  The
 * __xtc_ prefix is what makes that acceptable rather than a hazard; a
 * new hook here inherits the same bargain, and must not be added to the
 * map.
 */
void *
__xtc_rcu_tp_key(void)
{
#if defined(_WIN32)
	return NULL;
#else
	return __rcu_tp_key();
#endif
}

#if !defined(_WIN32)
/*
 * Test-only (not PUBLIC): plant a second live owner entry under this
 * thread's key, or take it away again.  `on` != 0 plants, 0 removes;
 * XTC_E_RESOURCE when there is no key on this target or no free entry.
 *
 * This models "two live threads presented one key", which the handler
 * must survive by keeping nothing: it cannot tell which entry is the
 * forking thread's, and keeping the wrong thread's read sides leaves
 * the child holding a slot nothing there can unlock.  A test cannot
 * reach that branch any other way -- a genuinely colliding key needs a
 * platform whose thread pointer is not per-thread, which is the hazard
 * the branch exists for and not something a host can be asked to do.
 * The planted entry's `self` names a static object rather than a live
 * thread, so the handler's rejection is the only correct answer and a
 * mistake would be loud rather than a wild pointer.
 */
static struct rcu_self __rcu_collide_self;
static size_t __rcu_collide_slot = XTC_RCU_OWNERS;

int
__xtc_rcu_owner_collide(int on)
{
	void *key = __rcu_tp_key();
	int rc = XTC_E_RESOURCE;
	size_t i;

	if (key == NULL)
		return rc;
	(void)__xtc_mtx_lock(&__rcu_lock);
	if (!on) {
		if (__rcu_collide_slot < XTC_RCU_OWNERS) {
			__rcu_owners[__rcu_collide_slot].key = NULL;
			__rcu_owners[__rcu_collide_slot].self = NULL;
			__rcu_collide_slot = XTC_RCU_OWNERS;
			rc = XTC_OK;
		}
		(void)__xtc_mtx_unlock(&__rcu_lock);
		return rc;
	}
	for (i = 0; i < XTC_RCU_OWNERS; i++) {
		if (__rcu_owners[i].key != NULL)
			continue;
		__rcu_owners[i].self = &__rcu_collide_self;
		__rcu_owners[i].gen = xtc_atomic_load_u32(&__rcu_gen,
		    xtc_mo_relaxed);
		xtc_atomic_thread_fence(xtc_mo_seq_cst);
		__rcu_owners[i].key = key;
		__rcu_collide_slot = i;
		rc = XTC_OK;
		break;
	}
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return rc;
}

/*
 * Test-only (not PUBLIC): make this thread's claimed owner entry carry a
 * key that is NOT the one __rcu_tp_key() now returns, as a thread whose
 * key MOVED after it registered would, and put it back again.  `on` != 0
 * moves it, 0 restores the real key and the process's conservative-path
 * state with it; XTC_E_RESOURCE when there is no key on this target or
 * this thread holds no entry.
 *
 * The check it exercises compares the STORED key against the live one
 * (__rcu_owner_claim), so changing either side models the same event.
 * Changing the stored one is what a test can do: the live key is a
 * register the platform owns, and a build able to override it would be a
 * different library from the one that ships.  No target can actually
 * produce the drift (the key comment above measures why on each), which
 * is precisely why the REPORTING path needs a test -- the condition is
 * unreachable, so only a planted one ever exercises the warning.
 */
static size_t __rcu_keymoved_slot = XTC_RCU_OWNERS;
static void *__rcu_keymoved_was;

int
__xtc_rcu_owner_keymove(int on)
{
	if (__rcu_tp_key() == NULL)
		return XTC_E_RESOURCE;
	(void)__xtc_mtx_lock(&__rcu_lock);
	if (!on) {
		if (__rcu_keymoved_slot >= XTC_RCU_OWNERS) {
			(void)__xtc_mtx_unlock(&__rcu_lock);
			return XTC_E_RESOURCE;
		}
		__rcu_owners[__rcu_keymoved_slot].key = __rcu_keymoved_was;
		__rcu_keymoved_slot = XTC_RCU_OWNERS;
		/* The downgrade is per-process and permanent in a real one;
		 * a test must hand the next case an undrifted process. */
		__rcu_owners_off = 0;
		__rcu_owners_warned = 0;
		__rcu_forked_cold = 0;
		(void)__xtc_mtx_unlock(&__rcu_lock);
		return XTC_OK;
	}
	if (!__rcu_self.owner_claimed ||
	    __rcu_self.owner_slot >= XTC_RCU_OWNERS) {
		(void)__xtc_mtx_unlock(&__rcu_lock);
		return XTC_E_RESOURCE;
	}
	__rcu_keymoved_slot = __rcu_self.owner_slot;
	__rcu_keymoved_was = __rcu_owners[__rcu_keymoved_slot].key;
	/* A value this thread's key cannot hold, and not NULL: a NULL key
	 * marks a FREE entry, which the claim scan would hand to someone. */
	__rcu_owners[__rcu_keymoved_slot].key = (void *)&__rcu_keymoved_slot;
	(void)__xtc_mtx_unlock(&__rcu_lock);
	return XTC_OK;
}
#endif
