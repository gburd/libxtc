/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/coro_common.h
 *	Shared, substrate-agnostic memory-management helpers for the
 *	mmap-based coroutine substrates (coro_fctx.c, coro_uctx.c).
 *	Exactly one substrate is compiled per build (the others are empty
 *	TUs), so the `static` definitions here are instantiated once, into
 *	whichever substrate includes this header.  This consolidates code
 *	that was previously duplicated byte-for-byte between fctx and uctx:
 *	  - the per-thread fiber-stack pool (recycle freed stacks so a
 *	    spawn skips mmap+mprotect),
 *	  - the S1 stack-reclaim lever (madvise the unused stack tail on
 *	    park).
 *
 *	The winfiber substrate owns its stacks via CreateFiberEx (no mmap,
 *	no madvise), so it does NOT include this header.  The sanitizer
 *	fiber-switch annotations remain per-substrate (their switch call
 *	sites are substrate-specific), so they are deliberately NOT here.
 *
 *	Include AFTER coro_int.h (for struct xtc_coro) and the substrate's
 *	own headers (needs sysconf, madvise, atomics, XTC_THREAD_LOCAL).
 */

#ifndef XTC_CORO_COMMON_H
#define XTC_CORO_COMMON_H

/* Self-contained: __stack_pool_drain calls munmap and the reclaim lever
 * madvise.  The includer usually has these already, but the amalgamation
 * emits this header before coro_uctx.c's own <sys/mman.h>, and macOS
 * rejects the implicit declaration (and then the late asm-labelled one). */
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#include "preempt_int.h"   /* __xtc_unsafe_enter/leave around the spare lock */

/* ---- Valgrind stack registration ----------------------------------
 *
 * memcheck tracks one stack per thread and treats a stack-pointer jump
 * into memory it does not know as a stack switch only on a heuristic
 * ("client switching stacks?"); after a fiber resumes on another thread
 * it reports the fiber's own frames as invalid reads and writes.  Each
 * coroutine registers its usable stack range when it is created and
 * deregisters it before the stack is pooled or unmapped, so memcheck
 * knows every fiber stack.  Outside valgrind the requests are skipped: a
 * client request is an asm with a memory clobber that cost 1.9% of
 * spawn+exit throughput, so RUNNING_ON_VALGRIND is asked once per process
 * and the result cached. */
#if defined(XTC_HAVE_VALGRIND_H)
#  include <valgrind/valgrind.h>
/* -1 not asked yet, 0 native, 1 under valgrind.  Racy first use is
 * benign: every thread computes the same answer.  The requests live in
 * cold out-of-line functions so their asm (a memory clobber) stays out
 * of the spawn path; a native run pays one load and branch per spawn and
 * per exit. */
static int __xtc_vg_on = -1;

__attribute__((noinline, cold)) static unsigned
__xtc_vg_register_slow(char *lo, size_t sz)
{
	int on = xtc_atomic_load_i32(&__xtc_vg_on, xtc_mo_relaxed);
	if (on < 0) {
		on = RUNNING_ON_VALGRIND != 0;
		xtc_atomic_store_i32(&__xtc_vg_on, on, xtc_mo_relaxed);
	}
	return on ? (unsigned)VALGRIND_STACK_REGISTER(lo, lo + sz) : 0u;
}

/* Only reached after a register, so the probe has run.  Valgrind's ids
 * start at 0: whether one was taken is a property of the process. */
__attribute__((noinline, cold)) static void
__xtc_vg_deregister_slow(unsigned id)
{
	VALGRIND_STACK_DEREGISTER(id);
}

#define __xtc_vg_stack_register(lo, sz)                                        \
	(XTC_UNLIKELY(                                                         \
	     xtc_atomic_load_i32(&__xtc_vg_on, xtc_mo_relaxed) != 0) ?         \
	        __xtc_vg_register_slow((char *)(lo), (sz)) :                   \
	        0u)
#define __xtc_vg_stack_deregister(id)                                          \
	do {                                                                   \
		if (XTC_UNLIKELY(xtc_atomic_load_i32(&__xtc_vg_on,             \
		                     xtc_mo_relaxed) > 0))                     \
			__xtc_vg_deregister_slow(id);                          \
	} while (0)
#else
#  define __xtc_vg_stack_register(lo, sz)  ((void)(lo), (void)(sz), 0u)
#  define __xtc_vg_stack_deregister(id)    ((void)(id))
#endif

/* ---- Fiber-stack pool (per-thread) --------------------------------
 *
 * Every fresh fiber stack costs an mmap + an mprotect to open the part
 * above its guard, and mprotect write-locks the process-wide address-space
 * lock (mmap_lock) -- so many threads spawning fibers concurrently
 * serialize in the kernel, capping spawn throughput far below the core
 * count (192-core finding: spawn flat ~7 M/s while the scheduler
 * scales to 249 M/s).  A per-thread free list recycles freed stacks --
 * the guard is already in place, so a reused stack skips BOTH the
 * mmap and the mprotect, and the list is thread-local so the hot path
 * takes no lock.  Bounded so idle threads do not hoard memory.
 *
 * Stacks are pooled only at the current __xtc_stack_size; a stack freed
 * at a different size (after xtc_runtime_set_stack_size, or a proc spawned with
 * its own xtc_proc_opts_t.stack_size) is munmap'd, not pooled, so the
 * pool never hands back a wrong-sized stack.  Both the pool and the
 * per-loop spare below hold ONE size (the first entry's), so letting a
 * rare large stack in would also evict the default-size stacks every
 * other spawn reuses; a per-size pool would cost a lookup on the spawn
 * path for a case that is not hot. */
static size_t __xtc_stack_size; /* the substrate's default; defined there */
#define XTC_STACK_POOL_MAX 64
struct stack_pool {
	void   *slots[XTC_STACK_POOL_MAX];
	size_t  size;                 /* stack_sz these were allocated at */
	int     n;
};
/* The pool is on the heap and the thread-local holds only its address.
 * The thread-exit drain gets that address as its argument and frees the
 * pool, so it never reads thread-local storage: on macOS dyld frees a
 * thread's _Thread_local block in a key destructor of its own, which
 * may run first (docs/libc-matrix.md). */
static XTC_THREAD_LOCAL struct stack_pool *__stack_pool;

/* Thread exit: unmap the stacks still pooled, then free the pool.
 * Finished fibers now feed the pool while a loop runs (not only at
 * loop_fini), so an executor worker would otherwise strand up to
 * XTC_STACK_POOL_MAX stacks -- two mappings each -- every time it
 * exits. */
static void
__stack_pool_drain(void *arg)
{
	struct stack_pool *p = arg;
	size_t guard = __xtc_stack_guard();
	while (p->n > 0)
		(void)munmap(p->slots[--p->n], p->size + guard);
	__os_free(p);
}

/* Pop a cached stack of `stack_sz` (guard already installed), or NULL. */
static void *
__stack_pool_get(size_t stack_sz)
{
	struct stack_pool *p = __stack_pool;
	if (p == NULL || stack_sz != __xtc_stack_size)
		return NULL;
	if (p->n > 0 && p->size == stack_sz)
		return p->slots[--p->n];
	return NULL;
}

/* Return a stack to the pool if it fits (same size, room left); else the
 * caller munmaps.  Returns 1 if pooled, 0 if the caller must free it. */
static int
__stack_pool_put(void *base, size_t stack_sz)
{
	struct stack_pool *p = __stack_pool;
	if (stack_sz != __xtc_stack_size)
		return 0;
	if (p == NULL) {
		if (__os_calloc(1, sizeof *p, (void **)&p) != XTC_OK)
			return 0;     /* no pool: the caller munmaps */
		if (__os_thread_atexit(__stack_pool_drain, p) != XTC_OK) {
			__os_free(p);
			return 0;     /* cannot drain at exit: do not pool */
		}
		__stack_pool = p;
	}
	if (p->n == 0) p->size = stack_sz;   /* first entry sets the pool size */
	if (p->size != stack_sz || p->n == XTC_STACK_POOL_MAX)
		return 0;
	p->slots[p->n++] = base;
	return 1;
}

/* ---- Fiber-stack mapping ------------------------------------------ */

/*
 * Map a fiber stack of `stack_sz` usable bytes above its guard.  Returns
 * the mapping's base in *out_base.  The whole is mapped inaccessible and
 * the stack opened, not the other way round, so that the guard never
 * counts as writable memory where the system reserves backing for that.
 *
 * The mprotect SPLITS the mapping into two VMAs, so it is where the
 * process map-count limit (Linux vm.max_map_count, 65530 by default: ~32 K
 * fibers) fails, with ENOMEM.  That is memory exhaustion, reported like a
 * failed mmap: not an internal error.
 */
static int
__stack_map(size_t stack_sz, void **out_base)
{
	size_t guard = __xtc_stack_guard();
	size_t total = guard + stack_sz;
	char *base = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
	    -1, 0);
	int e;

	if (base == MAP_FAILED)
		return XTC_E_NOMEM;
	if (mprotect(base + guard, stack_sz, PROT_READ | PROT_WRITE) != 0) {
		e = errno;
		(void)munmap(base, total);
		return e == ENOMEM || e == EAGAIN ? XTC_E_NOMEM :
		                                    XTC_E_INTERNAL;
	}
	*out_base = base;
	return XTC_OK;
}

/* ---- Fiber-stack spare (per loop) ---------------------------------
 *
 * The pool above recycles a stack only on the thread that freed it.  A
 * proc spawned onto ANOTHER loop takes its stack on the spawner's thread
 * and frees it on the target's (since 1.56 at DONE, not at loop_fini), so
 * in the round-robin acceptor shape the spawner's pool is always empty
 * (mmap + mprotect per spawn) and the target's always full (munmap per
 * exit, which with every loop thread running is a TLB-shootdown IPI to
 * each of them).  So a stack the finishing thread cannot pool goes to a
 * small locked spare on its task's HOME loop, and a spawn onto that loop
 * whose thread pool is empty takes from it.  Bounded per loop
 * (XTC_LOOP_STACK_SPARE), filled only on a loop that other threads spawn
 * onto, and unmapped at xtc_loop_destroy, so retention stays bounded by the
 * live count plus the pools, never by history.
 * The spinlock is held for a few loads and stores; never across a yield,
 * an allocation, a syscall or another lock; preemption deferred. */
static void
__stack_spare_lock(xtc_loop_t *l)
{
	__xtc_unsafe_enter();
	while (xtc_atomic_exchange_i32(&l->stack_spare_lock, 1, xtc_mo_acquire))
		while (
		    xtc_atomic_load_i32(&l->stack_spare_lock, xtc_mo_relaxed))
			__os_pause();
}

static void
__stack_spare_unlock(xtc_loop_t *l)
{
	xtc_atomic_store_i32(&l->stack_spare_lock, 0, xtc_mo_release);
	__xtc_unsafe_leave();
}

/* Pop a spare stack of `stack_sz` from loop l, or NULL.  Any thread. */
static void *
__stack_spare_get(xtc_loop_t *l, size_t stack_sz)
{
	void *base = NULL;
	int n;
	if (stack_sz != __xtc_stack_size)
		return NULL;
	if (__xtc_current_loop != l &&
	    xtc_atomic_load_i32(&l->stack_spare_want, xtc_mo_relaxed) <
	        XTC_LOOP_STACK_SPARE)
		xtc_atomic_fetch_add_i32(&l->stack_spare_want, 1,
		    xtc_mo_relaxed);
	if (xtc_atomic_load_i32(&l->stack_spare_n, xtc_mo_relaxed) == 0)
		return NULL;
	__stack_spare_lock(l);
	n = xtc_atomic_load_i32(&l->stack_spare_n, xtc_mo_relaxed);
	if (n > 0 && l->stack_spare_sz == stack_sz) {
		base = l->stack_spare[--n];
		xtc_atomic_store_i32(&l->stack_spare_n, n, xtc_mo_relaxed);
	}
	__stack_spare_unlock(l);
	return base;
}

/* Give a stack to loop l's spare.  1 if taken, 0 if the caller must
 * munmap it (spare full or a different size).  Any thread. */
static int
__stack_spare_put(xtc_loop_t *l, void *base, size_t stack_sz)
{
	int n, ok = 0;
	if (stack_sz != __xtc_stack_size)
		return 0;
	if (xtc_atomic_load_i32(&l->stack_spare_want, xtc_mo_relaxed) <
	        XTC_LOOP_STACK_SPARE ||
	    xtc_atomic_load_i32(&l->stack_spare_n, xtc_mo_relaxed) >=
	        XTC_LOOP_STACK_SPARE)
		return 0;
	__stack_spare_lock(l);
	n = xtc_atomic_load_i32(&l->stack_spare_n, xtc_mo_relaxed);
	if (n == 0)
		l->stack_spare_sz = stack_sz;  /* first entry sets the size */
	if (l->stack_spare_sz == stack_sz && n < XTC_LOOP_STACK_SPARE) {
		l->stack_spare[n++] = base;
		xtc_atomic_store_i32(&l->stack_spare_n, n, xtc_mo_relaxed);
		ok = 1;
	}
	__stack_spare_unlock(l);
	return ok;
}

/* xtc_loop_destroy, after every task's cleanup has run (single-threaded). */
void
__xtc_coro_stack_spare_fini(xtc_loop_t *l)
{
	size_t guard = __xtc_stack_guard();
	int n = xtc_atomic_load_i32(&l->stack_spare_n, xtc_mo_relaxed);
	while (n > 0)
		(void)munmap(l->stack_spare[--n], l->stack_spare_sz + guard);
	xtc_atomic_store_i32(&l->stack_spare_n, 0, xtc_mo_relaxed);
}

/* ---- Lever S1: stack-memory reclamation on park -------------------
 *
 * OFF by default.  When enabled, a parking fiber returns the unused
 * tail of its stack (everything below its current SP, beyond a live
 * margin, page-aligned, above the guard) to the OS with
 * madvise(MADV_DONTNEED); it faults back zero-filled on resume.  See
 * xtc_async.h. */
#if defined(MADV_DONTNEED)
static int g_reclaim_on = 0;
static size_t g_reclaim_keep = 0;    /* live margin below SP */
static uint64_t g_reclaim_count = 0; /* madvise calls made */

int
xtc_runtime_set_stack_reclaim(size_t keep_bytes)
{
	if (keep_bytes == 0) {
		xtc_atomic_store_i32(&g_reclaim_on, 0, xtc_mo_seq_cst);
		return XTC_OK;
	}
	xtc_atomic_store_size(&g_reclaim_keep, keep_bytes, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_reclaim_on, 1, xtc_mo_seq_cst);
	return XTC_OK;
}

size_t
xtc_runtime_get_stack_reclaim(void)
{
	if (!xtc_atomic_load_i32(&g_reclaim_on, xtc_mo_seq_cst))
		return 0;
	return xtc_atomic_load_size(&g_reclaim_keep, xtc_mo_seq_cst);
}

uint64_t
xtc_stack_reclaim_count(void)
{
	return xtc_atomic_load_u64(&g_reclaim_count, xtc_mo_seq_cst);
}

/*
 * Reclaim the unused tail of the current fiber's stack.  Called from a
 * PARK path just before it jumps to the scheduler.  Stacks grow DOWN, so
 * the unused region is [stack_base + guard, sp - keep), page-aligned
 * inward, where sp is this function's own frame address: below every
 * frame of the parking call chain, and on the fiber's real stack.  (A
 * local's address is not: AddressSanitizer's use-after-return detection
 * moves locals to a heap fake stack, and the reclaim never fired under
 * it.)  noinline keeps the frame below the caller's.  An sp outside the
 * fiber's stack is refused rather than trusted.  No-op unless the
 * reclaimable span exceeds one page (avoids fault churn on shallow
 * fibers).  Reached only through coro_stack_shrink, which has checked
 * that reclaim is on and c has a stack.
 */
__attribute__((noinline)) static void
coro_stack_shrink_slow(struct xtc_coro *c)
{
	long pgl;
	size_t page, keep;
	uintptr_t lo, hi, base;

	pgl = sysconf(_SC_PAGESIZE);
	page = (pgl > 0) ? (size_t)pgl : 4096u;
	keep = xtc_atomic_load_size(&g_reclaim_keep, xtc_mo_seq_cst);

	base = (uintptr_t)c->stack + __xtc_stack_guard(); /* first usable byte */
	hi = (uintptr_t)__builtin_frame_address(0);
	if (hi >= base + c->stack_sz)
		return; /* not on this fiber's stack */
	if (hi <= base + keep)
		return;                  /* SP too close to the base */
	/* Reclaimable tail: [base, hi - keep), rounded to whole pages so we
	 * never touch a partially-live page. */
	hi = (hi - keep) & ~(uintptr_t)(page - 1);   /* round DOWN */
	lo = (base + page - 1) & ~(uintptr_t)(page - 1); /* round UP */
	if (hi <= lo || hi - lo < page)
		return;                  /* nothing worth a syscall */
	if (madvise((void *)lo, (size_t)(hi - lo), MADV_DONTNEED) == 0)
		(void)xtc_atomic_fetch_add_u64(&g_reclaim_count, 1,
		    xtc_mo_seq_cst);
}

/*
 * The park path's entry to the reclaim: inline, so a yield with reclaim
 * off (the default) pays a load and a branch, not a call (a call on
 * every xtc_yield cost about 4 ns, 68.5 -> 72.1 ns per fiber switch).
 * The work stays out of line in coro_stack_shrink_slow for its frame
 * address.
 */
static inline void
coro_stack_shrink(struct xtc_coro *c)
{
	if (c != NULL && c->stack != NULL &&
	    xtc_atomic_load_i32(&g_reclaim_on, xtc_mo_seq_cst))
		coro_stack_shrink_slow(c);
}
#else  /* no MADV_DONTNEED: reclaim is a no-op */
int
xtc_runtime_set_stack_reclaim(size_t k)
{
	return k == 0 ? XTC_OK : XTC_E_NOSYS;
}
size_t
xtc_runtime_get_stack_reclaim(void)
{
	return 0;
}
uint64_t xtc_stack_reclaim_count(void) { return 0; }
#define coro_stack_shrink(c) ((void)(c))
#endif

#endif  /* XTC_CORO_COMMON_H */
