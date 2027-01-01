/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/slab.c
 *	libumem-inspired slab + magazine allocator.
 *
 *	Layout per chunk (ASCII):
 *	  +-------------------+ <-- chunk_base
 *	  | chunk_hdr_t       |
 *	  +-------------------+
 *	  | obj 0  [redzone] [obj_size] [redzone] |
 *	  | obj 1                                  |
 *	  | ...                                    |
 *	  +-------------------+ <-- chunk_base + chunk_size
 *
 *	Free objects are linked through their first sizeof(void*)
 *	bytes (the slot doubles as "next free" when on the free list).
 *	When REDZONE is enabled, the slot has a buftag at the front
 *	(8 magic bytes + 8 bytes of metadata) and back (8 magic bytes).
 *
 *	Magazines: per-loop arrays of recently-freed pointers.  Lookup
 *	uses a thread-local pointer.  When alloc misses, refill from
 *	the cache's free list under the cache mutex.
 *
 *	M11.5a deliverables (this file):
 *	  - PROCESS_LOCAL mode: full
 *	  - SHARED_MEMORY mode: chunks carved from caller-supplied
 *	    region; offset/resolve work
 *	  - Magazines: per-loop, lock-free fast path
 *	  - Constructor/destructor: called once per object lifetime
 *	  - Stats: full hit/miss/inuse/free/reap counters
 *	  - OOM policies: FAIL, BACKOFF (one-shot retry), ABORT
 *	  - REDZONE: 8-byte magic before+after every object
 *	  - AUDIT: 64-event ring of recent (alloc, free, who) events
 *	  - Memory-pressure: Linux PSI listener (calls reap_all)
 *	  - Reap: drain magazines + return empty chunks to OS
 *
 *	Deferred to M11.5b:
 *	  - BACKTRACE (uses the __os_backtrace seam; no-op where unsupported)
 *	  - Reaper proc (xtc_proc that calls reap_all on a timer)
 */

#include "xtc_int.h"
#include "xtc_slab.h"
#include "preempt_int.h"   /* __xtc_mtx_lock: preemption-safe lock holds */
#include "xtc_log.h"    /* redzone reports go through the library logger */
#include "xtc_probes.h"
#include "xtc_inject.h"   /* slab.magazine_window test hook */
#include "xtc_mem.h"      /* placed chunks: XTC_SLAB_NODE, XTC_SLAB_HUGE */
#include "sim_int.h"      /* __xtc_sim_active: no host node under the sim */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <malloc.h>   /* _aligned_malloc / _aligned_free */
#  define MAP_FAILED ((void *)-1)
#  define PROT_READ  0
#  define PROT_WRITE 0
#  define MAP_PRIVATE   0
#  define MAP_ANONYMOUS 0
/*
 * Chunk backing on Windows.  This stands in for POSIX mmap, so it must
 * match the property the slab RELIES ON: an mmap'd chunk is page
 * aligned, which is why a slot -- and with redzones the padded object
 * inside it -- can honor an alignment up to XTC_CACHE_LINE.  plain
 * malloc guarantees only max_align_t (16 on x86-64), so a 64-byte
 * request came back 16-mod-64 and /m11/slab/redzone_alignment failed on
 * MSVC with "16 == 0" while passing on Linux.  _aligned_malloc is the
 * matching primitive and MUST be released with _aligned_free (the same
 * matched-pair rule AGENTS.md states for __os_aligned_alloc/_free);
 * passing this pointer to plain free() corrupts the CRT heap.
 */
static void *__win_chunk_alloc(size_t sz)
{
	/* Page-size granularity, so the shim is at least as strongly
	 * aligned as the mmap it replaces. */
	return _aligned_malloc(sz, 4096);   /* XTC_RAW_OK: mmap shim on Windows */
}
static int   __win_chunk_free(void *p, size_t sz) { (void)sz; _aligned_free(p); return 0; }   /* XTC_RAW_OK: mmap shim */
#  define mmap(addr, sz, prot, flags, fd, off)  \
     ((void)(addr),(void)(prot),(void)(flags),(void)(fd),(void)(off), \
      __win_chunk_alloc(sz))
#  define munmap(p, sz)  __win_chunk_free((p), (sz))
#else
#  include <sys/mman.h>
#endif
#include <unistd.h>
#include <time.h>
#include "os_backtrace.h"   /* cross-platform backtrace seam (was glibc-only) */

/* ---- redzone magic ---- */
#define XTC_RZ_MAGIC  0xA5A5A5A5A5A5A5A5ULL
#define XTC_RZ_FRONT  16     /* bytes; 8 magic + 8 metadata */
#define XTC_RZ_BACK   8

/* ---- shared-memory header ---- */
/*
 * When mode == XTC_SLAB_SHARED_MEMORY, the first bytes of the region
 * contain a header that synchronizes multiple processes attaching to
 * the same shm segment.  The cursor is an atomic offset into the region
 * that allocation CAS's forward to carve fresh slots; reclaimed slots
 * are returned to a cross-process free list also kept in the header,
 * threaded through region-relative offsets so a slot freed by any
 * attached process is reusable by any other (a pointer would be
 * meaningless under a different mapping address).
 *
 * Layout (64-byte header, one cache line):
 *   +0x00: magic (8 bytes) = 0x5854435F534C4142 "XTC_SLAB"
 *   +0x08: version (8 bytes) = 1
 *   +0x10: cursor (8 bytes, atomic) = next un-carved offset
 *   +0x18: total_size (8 bytes) = size of entire region
 *   +0x20: free_off (8 bytes, atomic) = offset free-list head (NIL = empty)
 *   +0x28: free_lock (4 bytes, atomic) = test-and-set spinlock for the list
 *   +0x2c: pad0 (4 bytes)
 *   +0x30: slot_size (8 bytes) = per-slot stride (all attachers must agree)
 *   +0x38: reserved (8 bytes)
 *   +0x40: usable region starts here
 */
#define XTC_SHM_MAGIC     0x5854435F534C4142ULL  /* "XTC_SLAB" */
#define XTC_SHM_VERSION   1
#define XTC_SHM_HDR_SIZE  64

struct xtc_slab_shm_header {
	uint64_t         magic;
	uint64_t         version;
	uint64_t cursor; /* next free offset from region start */
	uint64_t         total_size;
	/*
	 * Cross-process free list.  Reclaimed slots are linked through
	 * their first 8 bytes as REGION-RELATIVE OFFSETS (not pointers --
	 * the segment may be mapped at a different address in each
	 * process), with XTC_SHM_FREE_NIL as the end sentinel.  free_off
	 * is the head; alloc pops it and free pushes onto it under
	 * free_lock (a test-and-set spinlock in the shared header, since a
	 * pthread mutex is not portably shareable across unrelated
	 * mappings and the critical section is a couple of loads/stores).
	 * slot_size records the stride so a popped offset is a valid slot
	 * boundary regardless of which process carved the chunk it came
	 * from.  All of this lives in the shared header so reclamation is
	 * visible to every attached process.
	 */
	uint64_t free_off;  /* head of the offset free list (NIL = empty) */
	uint32_t free_lock; /* 0 = unlocked, 1 = locked (spin) */
	uint32_t         pad0;
	uint64_t         slot_size;   /* per-slot stride, set by the creator */
	uint8_t          reserved[8];
};

/* End-of-list sentinel for the shared offset free list.  0 is a valid
 * offset (the region start), so use all-ones. */
#define XTC_SHM_FREE_NIL  ((uint64_t)-1)

/* ---- audit ring ---- */
#define XTC_AUDIT_N      64
#define XTC_AUDIT_BTSZ   8
struct audit_event {
	void    *obj;
	uint8_t  op;        /* 'A'=alloc, 'F'=free */
	int64_t  ts_ns;
	/* When XTC_SLAB_BACKTRACE is set, capture up to 8 frames
	 * via __os_backtrace (execinfo on glibc/macOS, an unwinder on musl
	 * and the BSDs, DbgHelp on Windows; a no-op stub where none is
	 * present). */
	void    *bt[XTC_AUDIT_BTSZ];
	int      bt_n;
};

/*
 * ---- the registry: every live cache (for reap_all + pressure) ----
 *
 * Linked through xtc_slab.reg_next.  A cache found here under
 * __slab_reg_lock stays valid while the lock is held, because
 * xtc_slab_destroy takes it off the list before it frees anything.  The
 * registry lock comes before a cache's own lock.
 */
static pthread_mutex_t  __slab_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static xtc_slab_t      *__registry;
static uint64_t         __slab_last_id;   /* under the lock; see xtc_slab.id */
static uint64_t         __slab_destroys;  /* caches destroyed; same lock */
static uint64_t         __slab_inherited; /* ids a fork child inherited: <= */

/* ---- per-loop magazine (TLS) ---- */
struct magazine {
	void  **slots;
	int     n;
	int     cap;
};

/*
 * Each thread holds at most one magazine PER cache, in a small table.
 * Cap at 8 entries per thread: a thread that uses more than 8 live
 * caches takes the slow path for the others.
 *
 * An entry names its cache by xtc_slab.id, never by address.  Another
 * thread may destroy the cache, which this table does not hear of, and
 * the next cache can be given the same address; its id is new, so the
 * old entry, whose slots point into unmapped chunks, is never taken for
 * the new cache's.  See __tls_mag_claim for how such an entry is reused.
 */
#define TLS_MAGS  8

struct tls_mag {
	uint64_t         id;      /* the cache's xtc_slab.id; 0 = unused */
	struct magazine  mag;
};

struct tls_mags {
	struct tls_mag   e[TLS_MAGS];
	uint64_t         swept;   /* __slab_destroys at the last sweep */
	int              exiting; /* the thread-exit destructor has run once */
};

static void __tls_mags_retire(struct tls_mags *mags);

#if defined(_WIN32)
/*
 * Windows: the runtime is a cooperative Win32-fiber scheduler, and
 * __declspec(thread) (static TLS) is NOT fiber-safe -- the compiler may
 * cache the static-TLS base across a SwitchToFiber, so a magazine
 * pointer handed out on one fiber can dereference a stale block after a
 * switch (traced on a cloud Windows VM to a hang at mag->slots[--mag->n]).
 * Fiber Local Storage (FlsAlloc/FlsGetValue/FlsSetValue) is the Win32
 * mechanism designed for exactly this: an Fls slot follows the fiber
 * across SwitchToFiber.  Each fiber lazily allocates its own
 * struct tls_mags; the FlsAlloc callback retires it on fiber
 * exit (the analogue of the pthread_key destructor below).
 */
#include <windows.h>
static DWORD __slab_fls_index = FLS_OUT_OF_INDEXES;
static pthread_once_t __slab_fls_once = PTHREAD_ONCE_INIT;

static void WINAPI
__slab_fls_free(void *p)
{
	struct tls_mags *mags = p;
	if (mags == NULL) return;
	__tls_mags_retire(mags);
	__os_free(mags);
}

static void
__slab_fls_init(void)
{
	__slab_fls_index = FlsAlloc(__slab_fls_free);
}

/* Return this fiber's magazine table (allocated on first use), or NULL
 * if FLS or the allocation is unavailable (caller falls back to the
 * locked slow path). */
static struct tls_mags *
__win_fiber_mags(void)
{
	struct tls_mags *mags;
	int rc;
	(void)pthread_once(&__slab_fls_once, __slab_fls_init);
	if (__slab_fls_index == FLS_OUT_OF_INDEXES)
		return NULL;
	mags = (struct tls_mags *)FlsGetValue(__slab_fls_index);
	if (mags == NULL) {
		__os_alloc_unowned_enter();   /* slab state, not a proc's */
		rc = __os_calloc(1, sizeof *mags, (void **)&mags);
		__os_alloc_unowned_leave();
		if (rc != XTC_OK)
			return NULL;
		if (!FlsSetValue(__slab_fls_index, mags)) {
			__os_free(mags);
			return NULL;
		}
	}
	return mags;
}
#else
/*
 * POSIX: the magazines are on the heap, the thread-local holds only
 * their address, and the thread-exit destructor gets that address as
 * its key value.  So the destructor never reads thread-local storage:
 * on macOS dyld frees a thread's _Thread_local block in a key
 * destructor of its own, which may run first (docs/libc-matrix.md).
 */
static XTC_THREAD_LOCAL struct tls_mags *__tls_mags;
#endif

#if !defined(_WIN32)
/*
 * Thread-exit reclamation for per-thread magazines: a pthread_key
 * destructor gives the exiting thread's slots back to their caches and
 * frees its table.
 *
 * The table is freed on the destructor's second run, which setting the
 * key again asks for.  Another key's destructor, the application's own
 * for one, may free slab objects after this one has run, and it finds
 * the table through __tls_mags, which this one may not clear.
 */
static pthread_key_t  __slab_tls_key;
static pthread_once_t __slab_tls_once = PTHREAD_ONCE_INIT;

static void
__slab_tls_cleanup(void *arg)
{
	struct tls_mags *mags = arg;

	__tls_mags_retire(mags);
	if (!mags->exiting) {
		mags->exiting = 1;
		if (pthread_setspecific(__slab_tls_key, mags) == 0)
			return;
	}
	__os_free(mags);
}

static void
__slab_tls_key_init(void)
{
	(void)pthread_key_create(&__slab_tls_key, __slab_tls_cleanup);
}

/* This thread's magazine table, allocated on first use with its
 * thread-exit destructor armed (the key's value is the table), or NULL
 * when either fails (the caller takes the locked slow path). */
static struct tls_mags *
__posix_thread_mags(void)
{
	struct tls_mags *mags = __tls_mags;
	int rc;

	if (XTC_LIKELY(mags != NULL))
		return mags;
	(void)pthread_once(&__slab_tls_once, __slab_tls_key_init);
	/* On an exiting macOS thread the thread-local may be gone and the
	 * table still there, waiting for the key's second run. */
	if ((mags = pthread_getspecific(__slab_tls_key)) != NULL)
		return mags;
	__os_alloc_unowned_enter();     /* the thread's, not a proc's */
	rc = __os_calloc(1, sizeof *mags, (void **)&mags);
	__os_alloc_unowned_leave();
	if (rc != XTC_OK)
		return NULL;
	if (pthread_setspecific(__slab_tls_key, mags) != 0) {
		__os_free(mags);
		return NULL;
	}
	__tls_mags = mags;
	return mags;
}
#endif

/* ---- chunks and slabs ---- */

struct slab_chunk {
	void           *base;        /* chunk start (== this struct in PL mode) */
	size_t          size;        /* chunk byte size */
	struct slab_chunk   *next;
	int             n_inuse;
	int             n_total;
	void           *free_head;   /* singly linked through obj's first 8B */
	int             owns_mmap;   /* 1 = munmap on reap; 0 = shm-backed */
	int             placed;      /* 1 = from xtc_mem_map, xtc_mem_unmap it */
	uint64_t        id;          /* process-local offsets: see xtc_slab_offset */
};

/*
 * Hot-path statistics, striped per thread.  One shared set of counters
 * made every alloc/free a locked RMW on ONE cache line per cache, and
 * the envelope cache behind every xtc_send is process-wide, so with N
 * loops all N bounced that line: cross-loop send/recv round trips
 * stopped scaling at ~3.3M/s at 8-16 loops, ~75% of the CPU on the
 * lock add/sub (3.0x with the RMWs compiled out).  Each thread now
 * counts into its own cache-line-sized stripe (index handed out
 * round-robin on the thread's first alloc/free -- no thread id or clock
 * read, so the simulator stays deterministic; the sums do not depend on
 * which stripe a thread got anyway).  Threads beyond XTC_SLAB_STRIPES
 * share stripes, which stays correct (the RMWs are atomic).
 *
 * n_inuse is not stored: every successful alloc bumps exactly one of
 * alloc_fast/alloc_slow (a ctor refusal is backed out by ctor_fail) and
 * every free bumps exactly one of free_fast/free_slow, so
 *   n_inuse = alloc_fast + alloc_slow - ctor_fail - free_fast - free_slow
 * which halves the hot-path RMWs.  Exact when no alloc/free is in
 * flight; a concurrent reader sums stripes at slightly different times
 * and is clamped at 0.
 */
#ifndef XTC_SLAB_STRIPES
#define XTC_SLAB_STRIPES  64     /* power of two */
#endif

struct slab_stripe {
	_Alignas(XTC_CACHE_LINE) uint64_t alloc_fast;
	uint64_t alloc_slow;
	uint64_t free_fast;
	uint64_t free_slow;
	uint64_t ctor_fail;
};

static unsigned __slab_stripe_next;
static XTC_THREAD_LOCAL unsigned  __slab_stripe_tls;   /* 0 = unassigned */

static struct slab_stripe *
__stripe(xtc_slab_t *s);

struct xtc_slab {
	xtc_slab_opts_t  opts;
	uint64_t         id;            /* never 0 and never reused; fixed */
	size_t           slot_size;     /* obj_size + redzone + alignment pad */
	size_t           rz_front;      /* bytes from slot start to the object */
	size_t           rz_back;       /* bytes from slot start to the back guard */
	int              objs_per_chunk;

	pthread_mutex_t  lock;          /* protects chunk lists + stats */
	struct slab_chunk    *chunks;
	int              n_chunks;
	uint64_t         next_chunk_id; /* under lock; never reused */
	xtc_slab_t      *reg_next;      /* under __slab_reg_lock */

	/* Stats (atomic for lock-free read).  The per-alloc/free counters
	 * live in `stripes` below; these are slow-path or rare. */
	uint64_t s_n_free;
	uint64_t s_n_chunks;
	uint64_t s_reaps;
	uint64_t s_oom_fails;
	uint64_t s_rz_violations;

	/* Audit ring (only allocated if XTC_SLAB_AUDIT). */
	struct audit_event *audit_ring;
	uint64_t audit_pos;

	/* Shared-memory bookkeeping: pointer to header in region. */
	struct xtc_slab_shm_header *shm_hdr;
	uint8_t *shm_base;     /* start of usable region (after header) */
	uint8_t *shm_end;

	/* Per-thread hot-path counters, summed by xtc_slab_stat (see
	 * struct slab_stripe).  Over-aligned: the struct is allocated with
	 * __os_aligned_alloc. */
	struct slab_stripe stripes[XTC_SLAB_STRIPES];
};

/* ---- magazine lookup ---- */

/* The calling thread's (on Windows, fiber's) magazine table, or NULL if
 * it has none yet.  Allocates nothing, so a reap may call it. */
static struct tls_mags *
__my_mags(void)
{
#if defined(_WIN32)
	return __slab_fls_index == FLS_OUT_OF_INDEXES ? NULL :
	    (struct tls_mags *)FlsGetValue(__slab_fls_index);
#else
	return __tls_mags;
#endif
}

/* Empty an entry, forgetting its slots without touching them. */
static void
__tls_mag_drop(struct tls_mag *t)
{
	__os_free(t->mag.slots);
	memset(t, 0, sizeof *t);
}

/*
 * Drop the entries of destroyed caches from a full table.  A cache is
 * destroyed when the registry does not have it; in a fork child the
 * registry does not say that of an inherited cache (see
 * __slab_atfork_child), so an inherited entry stays.
 */
static void
__tls_mags_sweep(struct tls_mags *mags)
{
	const xtc_slab_t *s;
	unsigned live = 0;
	int i;

	/* Tried, not taken: a reap of every cache can hold it for long, and
	 * the slow path serves this call as well. */
	if (pthread_mutex_trylock(&__slab_reg_lock) != 0)
		return;
	for (s = __registry; s != NULL; s = s->reg_next)
		for (i = 0; i < TLS_MAGS; i++)
			if (mags->e[i].id == s->id)
				live |= 1u << i;
	mags->swept = __slab_destroys;
	(void)pthread_mutex_unlock(&__slab_reg_lock);

	for (i = 0; i < TLS_MAGS; i++)
		if (!(live & (1u << i)) && mags->e[i].id > __slab_inherited)
			__tls_mag_drop(&mags->e[i]);
}

/*
 * Give cache an entry of the calling thread's table, or NULL when every
 * entry belongs to another live cache (the caller takes the slow path).
 * A full table is swept once for each destroy since the last sweep, so
 * a thread that really uses more than TLS_MAGS caches does not pay for
 * one on every call.  Called with preemption held off, as __tls_mag_for.
 */
static struct magazine *
__tls_mag_claim(struct tls_mags *mags, const xtc_slab_t *cache)
{
	int i, pass;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < TLS_MAGS; i++)
			if (mags->e[i].id == 0) {
				mags->e[i].id = cache->id;
				return &mags->e[i].mag;
			}
		if (xtc_atomic_load_u64(&__slab_destroys, xtc_mo_relaxed) ==
		    mags->swept)
			break;
		__tls_mags_sweep(mags);
	}
	return NULL;
}

/* The calling thread's magazine for cache, its table created on first
 * use, or NULL: the slow path. */
XTC_HOT
static struct magazine *
__tls_mag_for(const xtc_slab_t *cache)
{
#if defined(_WIN32)
	struct tls_mags *mags = __win_fiber_mags();
#else
	struct tls_mags *mags = __posix_thread_mags();
#endif
	int i;

	if (mags == NULL) return NULL;
	for (i = 0; i < TLS_MAGS; i++)
		if (mags->e[i].id == cache->id)
			return &mags->e[i].mag;
	return __tls_mag_claim(mags, cache);
}

/* ---- helpers ---- */

/* This thread's stats stripe in s (assigned on first use). */
static struct slab_stripe *
__stripe(xtc_slab_t *s)
{
	unsigned i = __slab_stripe_tls;
	if (XTC_UNLIKELY(i == 0)) {
		i = xtc_atomic_fetch_add_u32(&__slab_stripe_next, 1,
		        xtc_mo_relaxed) %
		        XTC_SLAB_STRIPES +
		    1;
		__slab_stripe_tls = i;
	}
	return &s->stripes[(i - 1) & (XTC_SLAB_STRIPES - 1)];
}

#define __STAT_INC(s, f)                                                       \
	xtc_atomic_fetch_add_u64(&__stripe(s)->f, 1, xtc_mo_relaxed)

static int64_t
__now_ns_slab(void)
{
	int64_t ns = 0;
	(void)__os_clock_mono(&ns);
	return ns;
}

static size_t
__slab_align_up(size_t n, size_t a)
{
	return (n + a - 1) & ~(a - 1);
}

static void
__audit_record(xtc_slab_t *s, void *obj, uint8_t op)
{
	uint64_t pos;
	struct audit_event *ev;
	if (s->audit_ring == NULL) return;
	pos = xtc_atomic_fetch_add_u64(&s->audit_pos, 1, xtc_mo_relaxed);
	ev = &s->audit_ring[pos % XTC_AUDIT_N];
	ev->obj = obj;
	ev->op = op;
	ev->ts_ns = __now_ns_slab();
	ev->bt_n = 0;
	if (s->opts.flags & XTC_SLAB_BACKTRACE)
		ev->bt_n = __os_backtrace(ev->bt, XTC_AUDIT_BTSZ);
}

/* ---- redzone helpers ---- */

static int
__rz_enabled(const xtc_slab_t *s) { return (s->opts.flags & XTC_SLAB_REDZONE) != 0; }

/*
 * Slot-to-object offset with redzones on.  It is s->rz_front, NOT the
 * bare XTC_RZ_FRONT: the slot base is aligned to opts.align, so adding
 * a fixed 16 handed the caller an address 16 (mod align) -- a 64-byte
 * request came back 16-mod-64, which is exactly the over-alignment UBSan
 * flags and can fault on stricter targets.  xtc_slab_create rounds
 * rz_front UP to opts.align so the object keeps the requested alignment
 * with the diagnostic enabled.
 */
static void *
__obj_from_slot(const xtc_slab_t *s, void *slot)
{
	if (__rz_enabled(s)) return (uint8_t *)slot + s->rz_front;
	return slot;
}

static void *
__slot_from_obj(const xtc_slab_t *s, void *obj)
{
	if (__rz_enabled(s)) return (uint8_t *)obj - s->rz_front;
	return obj;
}

/* The front guard occupies the LAST XTC_RZ_FRONT bytes before the
 * object, so a one-byte underrun still lands on it even when rz_front
 * carries extra alignment padding ahead of it.  Word order inside the
 * guard is [slab metadata][magic], putting the MAGIC immediately before
 * the object -- the word an underrun hits first. */
static uint64_t *
__rz_front_at(const xtc_slab_t *s, void *slot)
{
	/* slot and rz_front are multiples of opts.align (>= 8), and
	 * XTC_RZ_FRONT of 8: aligned. */
	return (uint64_t *)(void *)((uint8_t *)slot + s->rz_front -
	    XTC_RZ_FRONT);
}

/* The back guard sits at s->rz_back, which is rz_front + obj_size
 * rounded up to the guard word's own alignment.  Writing it at the bare
 * rz_front + obj_size was a MISALIGNED uint64_t store for any obj_size
 * that is not a multiple of 8 (UBSan: "store to misaligned address ...
 * requires 8 byte alignment"), and faults outright on stricter targets.
 * The cost is that an overrun of 1..7 bytes into that padding is not
 * flagged until it reaches the guard word -- acceptable granularity for
 * a diagnostic, where a misaligned access is not. */
static uint64_t *
__rz_back_at(const xtc_slab_t *s, void *slot)
{
	/* rz_back is rounded up to 8 and slot is >= 8-aligned. */
	return (uint64_t *)(void *)((uint8_t *)slot + s->rz_back);
}

static void
__rz_paint(xtc_slab_t *s, void *slot)
{
	uint64_t *front;
	if (!__rz_enabled(s)) return;
	front = __rz_front_at(s, slot);
	front[0] = (uint64_t)(uintptr_t)s;   /* metadata */
	front[1] = XTC_RZ_MAGIC;
	*__rz_back_at(s, slot) = XTC_RZ_MAGIC;
}

static int
__rz_check(xtc_slab_t *s, void *slot)
{
	uint64_t *front;
	if (!__rz_enabled(s)) return 0;
	front = __rz_front_at(s, slot);
	if (front[1] != XTC_RZ_MAGIC ||
	    *__rz_back_at(s, slot) != XTC_RZ_MAGIC) {
		xtc_atomic_fetch_add_u64(&s->s_rz_violations, 1,
		    xtc_mo_relaxed);
		return 1;
	}
	return 0;
}

/* ---- chunk management ---- */

/* Chunks come from xtc_mem_map: the cache asked for a node or huge pages. */
static int
__slab_placed(const xtc_slab_t *s)
{
	return (s->opts.flags & (XTC_SLAB_NODE | XTC_SLAB_HUGE)) != 0;
}

/* The node a placed chunk is mapped on (XTC_MEM_NODE_LOCAL without
 * XTC_SLAB_NODE: the node of the thread that grows the cache). */
static int
__slab_node(const xtc_slab_t *s)
{
	return (s->opts.flags & XTC_SLAB_NODE) ? s->opts.node :
	    XTC_MEM_NODE_LOCAL;
}

static unsigned
__slab_mem_flags(const xtc_slab_t *s)
{
	return (s->opts.flags & XTC_SLAB_HUGE) ? XTC_MEM_HUGE : 0;
}

static struct slab_chunk *
__chunk_new(xtc_slab_t *s)
{
	struct slab_chunk *c;
	uint8_t *base;
	int      i, rc;
	size_t   total = s->opts.chunk_size;

	/* Charge res before allocating; if cap exceeded, fail. */
	if (s->opts.res != NULL) {
		if (xtc_res_acquire(s->opts.res, XTC_RES_MEM_BYTES,
		    (int64_t)total) != XTC_OK) {
			return NULL;
		}
	}

	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		/* Carve from the shared region using atomic CAS on the header cursor. */
		uint64_t old_cursor, new_cursor;
		for (;;) {
			old_cursor = xtc_atomic_load_u64(&s->shm_hdr->cursor,
			    xtc_mo_acquire);
			new_cursor = old_cursor + total;
			if (new_cursor > s->shm_hdr->total_size) {
				if (s->opts.res != NULL)
					xtc_res_release(s->opts.res, XTC_RES_MEM_BYTES,
					    (int64_t)total);
				return NULL;
			}
			if (xtc_atomic_cas_weak_u64(&s->shm_hdr->cursor,
			        &old_cursor, new_cursor, xtc_mo_acq_rel,
			        xtc_mo_acquire))
				break;
			/* CAS failed, another process won; retry. */
		}
		base = (uint8_t *)s->opts.shm_base + old_cursor;
	} else if (__slab_placed(s)) {
		void *m = NULL;
		if (xtc_mem_map(total, __slab_node(s), __slab_mem_flags(s),
		    &m) != XTC_OK) {
			if (s->opts.res != NULL)
				xtc_res_release(s->opts.res, XTC_RES_MEM_BYTES,
				    (int64_t)total);
			return NULL;
		}
		base = m;
	} else {
		void *m = mmap(NULL, total, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED) {
			if (s->opts.res != NULL)
				xtc_res_release(s->opts.res, XTC_RES_MEM_BYTES,
				    (int64_t)total);
			return NULL;
		}
#if defined(_WIN32)
		/* mmap shim on Windows is plain malloc; zero for parity
		 * with POSIX MAP_ANONYMOUS. */
		memset(m, 0, total);
#endif
		base = m;
	}

	/* The chunk is the cache's: it outlives the object that made it. */
	__os_alloc_unowned_enter();
	rc = __os_calloc(1, sizeof *c, (void **)&c);
	__os_alloc_unowned_leave();
	if (rc != XTC_OK) {
		if (__slab_placed(s))
			xtc_mem_unmap(base, total);
		else if (s->opts.mode == XTC_SLAB_PROCESS_LOCAL)
			(void)munmap(base, total);
		if (s->opts.res != NULL)
			xtc_res_release(s->opts.res, XTC_RES_MEM_BYTES,
			    (int64_t)total);
		return NULL;
	}
	c->base = base;
	c->size = total;
	XTC_PROBE_SLAB_GROW((uintptr_t)s, total);
	c->owns_mmap = (s->opts.mode == XTC_SLAB_PROCESS_LOCAL);
	c->placed = __slab_placed(s);
	c->n_total = s->objs_per_chunk;
	c->n_inuse = 0;

	/* Build the free list through the slots.  base is page-aligned and
	 * slot_size a multiple of opts.align (>= 8), so every link is
	 * aligned. */
	{
		uint8_t *p = base;
		for (i = 0; i < s->objs_per_chunk; i++) {
			void **slot = (void **)(void *)p;
			*slot = (i + 1 < s->objs_per_chunk)
			    ? (void *)(p + s->slot_size)
			    : NULL;
			p += s->slot_size;
		}
		c->free_head = base;
	}

	c->id = s->next_chunk_id++;
	c->next = s->chunks;
	s->chunks = c;
	s->n_chunks++;
	xtc_atomic_fetch_add_u64(&s->s_n_chunks, 1, xtc_mo_relaxed);
	xtc_atomic_fetch_add_u64(&s->s_n_free, (uint64_t)s->objs_per_chunk,
	    xtc_mo_relaxed);
	return c;
}

static void
__chunk_release(xtc_slab_t *s, struct slab_chunk *c)
{
	if (c->placed)
		xtc_mem_unmap(c->base, c->size);
	else if (c->owns_mmap)
		(void)munmap(c->base, c->size);
	if (s->opts.res != NULL)
		xtc_res_release(s->opts.res, XTC_RES_MEM_BYTES,
		    (int64_t)c->size);
	__os_free(c);
}

/* Slow-path: pop one slot from any partial/free chunk; create chunk
 * if needed.  Caller holds s->lock. */
static void *
__pop_slot_locked(xtc_slab_t *s)
{
	struct slab_chunk *c;
	void *slot;
	for (c = s->chunks; c != NULL; c = c->next) {
		if (c->free_head != NULL) {
			slot = c->free_head;
			c->free_head = *(void **)slot;
			c->n_inuse++;
			return slot;
		}
	}
	c = __chunk_new(s);
	if (c == NULL) return NULL;
	slot = c->free_head;
	c->free_head = *(void **)slot;
	c->n_inuse++;
	return slot;
}

/* Slow-path: push slot back onto its owning chunk.  Caller holds lock. */
static void
__push_slot_locked(xtc_slab_t *s, void *slot)
{
	struct slab_chunk *c;
	for (c = s->chunks; c != NULL; c = c->next) {
		if ((uint8_t *)slot >= (uint8_t *)c->base &&
		    (uint8_t *)slot <  (uint8_t *)c->base + c->size) {
			*(void **)slot = c->free_head;
			c->free_head = slot;
			c->n_inuse--;
			return;
		}
	}
	/* Slot not in any chunk -- programming error. */
}

/*
 * Lock m while a thread exits.  On Windows the exit may be the whole
 * process's, after its other threads were killed where they stood, so
 * m may never be unlocked: give up after a while.  0 if it was locked.
 */
static int
__exit_lock(pthread_mutex_t *m)
{
#if defined(_WIN32)
	int i;

	for (i = 0; i < 1000; i++) {
		if (pthread_mutex_trylock(m) == 0)
			return 0;
		Sleep(0);
	}
	return -1;
#else
	return __xtc_mtx_lock(m);
#endif
}

static void
__exit_unlock(pthread_mutex_t *m)
{
#if defined(_WIN32)
	(void)pthread_mutex_unlock(m);
#else
	(void)__xtc_mtx_unlock(m);
#endif
}

/*
 * Empty the table of a thread (on Windows, a fiber) that is going away.
 * The slots go back to the caches that are still in the registry, or
 * their chunks would count as in use for as long as the cache lives.  A
 * cache that is not there was destroyed, and its slots with it, or a
 * fork child inherited it, and then its slots stay stranded.
 */
static void
__tls_mags_retire(struct tls_mags *mags)
{
	struct tls_mag *t;
	xtc_slab_t *s;
	int i;

	if (__exit_lock(&__slab_reg_lock) == 0) {
		for (s = __registry; s != NULL; s = s->reg_next) {
			for (i = 0; i < TLS_MAGS && mags->e[i].id != s->id; i++)
				;
			if (i == TLS_MAGS || mags->e[i].mag.n == 0)
				continue;
			t = &mags->e[i];
			if (__exit_lock(&s->lock) != 0)
				continue;
			xtc_atomic_fetch_add_u64(&s->s_n_free,
			    (uint64_t)t->mag.n, xtc_mo_relaxed);
			while (t->mag.n > 0)
				__push_slot_locked(s, t->mag.slots[--t->mag.n]);
			__exit_unlock(&s->lock);
		}
		__exit_unlock(&__slab_reg_lock);
	}
	for (i = 0; i < TLS_MAGS; i++)
		__tls_mag_drop(&mags->e[i]);
}

/*
 * Is this slot already on its chunk's free list?  O(free list), so this
 * is ONLY for the teardown drain below -- never the alloc/free hot path.
 *
 * The magazine and the chunk free lists are not disjoint in every state:
 * a slot can sit in the magazine while already being linked on its
 * chunk's list.  __push_slot_locked pushes unconditionally, so draining
 * such a slot links it to itself (*slot = free_head == slot), which makes
 * the list cyclic and drives n_inuse negative.  xtc_slab_destroy's own
 * free-list walk then never terminates.
 */
static int
__slot_on_free_list_locked(xtc_slab_t *s, void *slot)
{
	struct slab_chunk *c;
	void *fh;
	int guard;

	for (c = s->chunks; c != NULL; c = c->next) {
		if ((uint8_t *)slot < (uint8_t *)c->base ||
		    (uint8_t *)slot >= (uint8_t *)c->base + c->size)
			continue;
		guard = c->n_total + 1;
		for (fh = c->free_head; fh != NULL && guard-- > 0;
		     fh = *(void **)fh)
			if (fh == slot)
				return 1;
		return 0;
	}
	return 0;
}

/* ---- public API ---- */

int
xtc_slab_create(const xtc_slab_opts_t *opts, xtc_slab_t **out)
{
	xtc_slab_t *s;
	xtc_slab_opts_t defaults = XTC_SLAB_OPTS_INIT, o;
	int rc;
	size_t slot;

	if (out == NULL) return XTC_E_INVAL;
	if (opts == NULL) return XTC_E_INVAL;   /* obj_size is required */
	/* name and obj_size are required: the size must cover them. */
	if ((rc = __xtc_sized_in(&o, &defaults, sizeof o, opts,
	    offsetof(xtc_slab_opts_t, obj_size) + sizeof o.obj_size)) != XTC_OK)
		return rc;
	opts = &o;
	if (opts->obj_size == 0) return XTC_E_INVAL;
	/*
	 * Overflow guard: slot_size is obj_size + redzones, then rounded up
	 * to align.  Reject an obj_size so large that adding the redzones or
	 * the align-1 rounding term in __slab_align_up() would wrap size_t.  A
	 * 1 GiB ceiling is far above any legitimate slab object and leaves
	 * ample headroom for the additive terms.  Without this a hostile or
	 * buggy obj_size could wrap slot_size to a tiny value and hand out
	 * overlapping slots (heap corruption).
	 */
	if (opts->obj_size > (size_t)1 << 30) return XTC_E_INVAL;
	/* The stride rounds with a mask, so align must be a power of two. */
	if ((opts->align & (opts->align - 1)) != 0) return XTC_E_INVAL;
	/* A shared region is the caller's mapping: nothing to place. */
	if ((opts->flags & (XTC_SLAB_NODE | XTC_SLAB_HUGE)) != 0 &&
	    opts->mode != XTC_SLAB_PROCESS_LOCAL)
		return XTC_E_INVAL;

	/* Over-aligned (the stats stripes): aligned alloc, zeroed. */
	if ((rc = __os_aligned_alloc(XTC_CACHE_LINE, sizeof *s,
	    (void **)&s)) != XTC_OK)
		return rc;
	memset(s, 0, sizeof *s);
	s->opts = *opts;
	if (s->opts.align == 0)         s->opts.align = 64;
	/* A free slot holds pointers (the free-list link, the destroy pass's
	 * marker), so a slot is never less aligned than one; below that the
	 * links were misaligned stores, and so were the redzone words. */
	if (s->opts.align < sizeof(uint64_t))
		s->opts.align = sizeof(uint64_t);
	if (s->opts.chunk_size == 0)    s->opts.chunk_size = 64 * 1024;
	if (s->opts.magazine_size <= 0) s->opts.magazine_size = 16;

	/* Compute slot_size: obj + redzones, then aligned. */
	slot = s->opts.obj_size;
	/* Two words minimum: the first holds the free-list link, and
	 * xtc_slab_destroy's live/free marker pass writes the SECOND word of
	 * every slot.  With a one-word slot (e.g. align 8, obj_size <= 8)
	 * that marker landed in the NEXT slot's link word and corrupted the
	 * chunk free list. */
	if (slot < 2 * sizeof(void *)) slot = 2 * sizeof(void *);
	s->rz_front = 0;
	s->rz_back = 0;
	if (s->opts.flags & XTC_SLAB_REDZONE) {
		/* Pad the front guard out to opts.align so the OBJECT (the
		 * address handed to the caller), not just the slot, honors the
		 * requested alignment.  Enabling a diagnostic must not weaken
		 * the alignment guarantee.  The back guard is then placed on
		 * its own word boundary (see __rz_back_at). */
		s->rz_front = __slab_align_up(XTC_RZ_FRONT, s->opts.align);
		s->rz_back = __slab_align_up(s->rz_front + s->opts.obj_size,
		    sizeof(uint64_t));
		if (s->rz_back < s->rz_front + 2 * sizeof(void *))
			s->rz_back = s->rz_front + 2 * sizeof(void *);
		slot = s->rz_back + XTC_RZ_BACK;
	}
	slot = __slab_align_up(slot, s->opts.align);
	s->slot_size = slot;
	s->objs_per_chunk = (int)(s->opts.chunk_size / slot);
	if (s->objs_per_chunk < 1) {
		__os_aligned_free(s);
		return XTC_E_INVAL;
	}

	(void)pthread_mutex_init(&s->lock, NULL);

	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		struct xtc_slab_shm_header *hdr;
		/* The header holds atomics and the slots start 64 bytes in,
		 * so a base aligned to the slot alignment keeps both aligned
		 * (an mmap is page-aligned; an offset into one may not be). */
		if (s->opts.shm_base == NULL || s->opts.shm_size == 0 ||
		    (uintptr_t)s->opts.shm_base % s->opts.align != 0) {
			(void)pthread_mutex_destroy(&s->lock);
			__os_aligned_free(s);
			return XTC_E_INVAL;
		}
		if (s->opts.shm_size < (size_t)XTC_SHM_HDR_SIZE ||
		    s->opts.shm_size - (size_t)XTC_SHM_HDR_SIZE < s->opts.chunk_size) {
			/* Region too small for header + one chunk.  Written as a
			 * subtraction so a huge chunk_size cannot wrap the
			 * HDR + chunk_size addition past shm_size. */
			(void)pthread_mutex_destroy(&s->lock);
			__os_aligned_free(s);
			return XTC_E_RESOURCE;
		}
		hdr = (struct xtc_slab_shm_header *)s->opts.shm_base;
		/*
		 * Init protocol: first attacher writes magic + cursor;
		 * subsequent attachers verify magic and use existing cursor.
		 * We use a CAS on magic to handle the race.
		 */
		if (hdr->magic != XTC_SHM_MAGIC) {
			uint64_t expected = 0;
			/* Try to be the initializer. */
			if (xtc_atomic_cas_u64((uint64_t *)&hdr->magic,
			        &expected, XTC_SHM_MAGIC, xtc_mo_acq_rel,
			        xtc_mo_acquire)) {
				/* We won the race; initialize header. */
				hdr->version = XTC_SHM_VERSION;
				hdr->total_size = s->opts.shm_size;
				hdr->slot_size = (uint64_t)s->slot_size;
				xtc_atomic_store_u64(&hdr->free_off,
				    XTC_SHM_FREE_NIL, xtc_mo_relaxed);
				xtc_atomic_store_u32(&hdr->free_lock, 0,
				    xtc_mo_relaxed);
				xtc_atomic_store_u64(&hdr->cursor,
				    XTC_SHM_HDR_SIZE, xtc_mo_release);
			} else {
				/* Another process init'd; spin until magic visible. */
				while (hdr->magic != XTC_SHM_MAGIC)
					;  /* spin */
			}
		}
		if (hdr->version != XTC_SHM_VERSION) {
			(void)pthread_mutex_destroy(&s->lock);
			__os_aligned_free(s);
			return XTC_E_VERSION;
		}
		/* All attachers must agree on the slot stride, or the shared
		 * offset free list would hand a process a slot of the wrong
		 * size.  The initializer wrote it; everyone else verifies. */
		if (hdr->slot_size != (uint64_t)s->slot_size) {
			(void)pthread_mutex_destroy(&s->lock);
			__os_aligned_free(s);
			return XTC_E_INVAL;
		}
		s->shm_hdr = hdr;
		s->shm_base = (uint8_t *)s->opts.shm_base + XTC_SHM_HDR_SIZE;
		s->shm_end = (uint8_t *)s->opts.shm_base + s->opts.shm_size;
		/* The magazine caches process-local pointers, which are
		 * meaningless to other attachers; route every alloc/free
		 * through the shared offset free list. */
		s->opts.flags |= XTC_SLAB_NO_MAGAZINE;
	}

	/*
	 * Placement.  One page mapped and unmapped on the node now, so a
	 * node the host does not have, or a platform that cannot place
	 * memory, is refused here and not as a NULL on some later alloc.
	 */
	if (__slab_placed(s)) {
		void *probe = NULL;
		/* -1 is the creating thread's node, fixed now, not the node of
		 * whichever thread later grows the cache. */
#if !defined(XTC_IO_BACKEND_SIM)
		if ((s->opts.flags & XTC_SLAB_NODE) &&
		    s->opts.node == XTC_MEM_NODE_LOCAL && !__xtc_sim_active())
			s->opts.node = __os_numa_current_node();
#endif
		if ((rc = xtc_mem_map(1, __slab_node(s), 0, &probe)) == XTC_OK)
			xtc_mem_unmap(probe, 1);
		if (rc != XTC_OK) {
			(void)pthread_mutex_destroy(&s->lock);
			__os_aligned_free(s);
			return rc;
		}
	}

	if (s->opts.flags & XTC_SLAB_AUDIT) {
		if (__os_calloc(XTC_AUDIT_N, sizeof *s->audit_ring,
		    (void **)&s->audit_ring) != XTC_OK)
			s->audit_ring = NULL;   /* audit disabled if it can't alloc */
	}

	/* Register globally for reap_all / pressure broadcasts. */
	(void)__xtc_mtx_lock(&__slab_reg_lock);
	s->id = ++__slab_last_id;
	s->reg_next = __registry;
	__registry = s;
	(void)__xtc_mtx_unlock(&__slab_reg_lock);

	*out = s;
	return XTC_OK;
}

void
xtc_slab_destroy(xtc_slab_t *s)
{
	struct slab_chunk *c, *next;
	struct tls_mags *mags;
	xtc_slab_t **link;
	int i;
	if (s == NULL) return;

	/* Leave the registry before anything is freed: a reap_all on another
	 * thread holds its lock for the whole walk, so once this has the
	 * lock no walk is inside s and none can reach it. */
	(void)__xtc_mtx_lock(&__slab_reg_lock);
	for (link = &__registry; *link != NULL; link = &(*link)->reg_next) {
		if (*link == s) {
			*link = s->reg_next;
			break;
		}
	}
	xtc_atomic_fetch_add_u64(&__slab_destroys, 1, xtc_mo_relaxed);
	(void)__xtc_mtx_unlock(&__slab_reg_lock);

	/*
	 * Return our magazine-cached slots to their chunk free lists before
	 * dropping the magazine.  Simply freeing the slots array lost those
	 * slots: destroy's "not on a free list => still live" scan below then
	 * classified every magazine-cached slot as LIVE and ran its
	 * destructor a SECOND time (xtc_slab_free already ran it before
	 * caching the slot), so a dtor that closes an fd or drops a refcount
	 * double-released it.
	 */
	mags = __my_mags();
	for (i = 0; mags != NULL && i < TLS_MAGS; i++) {
		struct magazine *mag = &mags->e[i].mag;
		if (mags->e[i].id != s->id)
			continue;
		(void)__xtc_mtx_lock(&s->lock);
		while (mag->n > 0) {
			void *sl = mag->slots[--mag->n];
			if (!__slot_on_free_list_locked(s, sl))
				__push_slot_locked(s, sl);
		}
		(void)__xtc_mtx_unlock(&s->lock);
		__tls_mag_drop(&mags->e[i]);
	}

	/* Run dtors on every still-live object?  We don't track which
	 * are in-use vs free per se; for simplicity, run dtor on all
	 * slots that are NOT on a free list.  (Caller is expected to
	 * have freed everything before destroy; we just clean up.) */
	for (c = s->chunks; c != NULL; c = c->next) {
		uint8_t *p = c->base;
		void   *fh;
		int     j;
		/* Mark all slots that are on the free list. */
		/* Slots are aligned as in __chunk_new's free-list build. */
		for (j = 0; j < s->objs_per_chunk; j++)
			((void **)(void *)(p + (size_t)j * s->slot_size))[1] =
			    (void *)0;   /* repurpose; we'll restore */
		for (fh = c->free_head; fh != NULL; fh = *(void **)fh)
			((void **)fh)[1] = (void *)(uintptr_t)0xfeedf00dUL;
		if (s->opts.dtor != NULL) {
			for (j = 0; j < s->objs_per_chunk; j++) {
				void *slot = p + (size_t)j * s->slot_size;
				if (((void **)slot)[1] != (void *)(uintptr_t)0xfeedf00dUL) {
					void *obj = __obj_from_slot(s, slot);
					s->opts.dtor(obj, s->opts.cb_user);
				}
			}
		}
	}

	for (c = s->chunks; c != NULL; c = next) {
		next = c->next;
		__chunk_release(s, c);
	}

	if (s->audit_ring) __os_free(s->audit_ring);
	(void)pthread_mutex_destroy(&s->lock);
	__os_aligned_free(s);
}

/* ---- shared-memory cross-process offset free list ----------------
 *
 * In SHARED_MEMORY mode the per-chunk pointer free list is useless
 * across processes (a slot's *(void **) link is an address valid only
 * in the process that carved it).  Instead, reclaimed slots are linked
 * through their first 8 bytes as REGION-RELATIVE OFFSETS and threaded
 * onto a single list in the shared header, so any attached process can
 * pop a slot another freed.  A test-and-set spinlock in the header
 * guards the head; the critical section is one load + one store. */
static void
__shm_lock(struct xtc_slab_shm_header *hdr)
{
	while (xtc_atomic_exchange_u32(&hdr->free_lock, 1, xtc_mo_acquire) != 0)
		;   /* spin: held only for two memory ops */
}

static void
__shm_unlock(struct xtc_slab_shm_header *hdr)
{
	xtc_atomic_store_u32(&hdr->free_lock, 0, xtc_mo_release);
}

/* Pop a reclaimed slot offset, or XTC_SHM_FREE_NIL if the list is
 * empty (caller then bumps the cursor for a fresh slot). */
static uint64_t
__shm_free_pop(xtc_slab_t *s)
{
	struct xtc_slab_shm_header *hdr = s->shm_hdr;
	uint64_t off;

	__shm_lock(hdr);
	off = xtc_atomic_load_u64(&hdr->free_off, xtc_mo_relaxed);
	if (off != XTC_SHM_FREE_NIL) {
		/* The slot's first 8 bytes hold the next offset.  shm_base is
		 * opts.align-aligned (create checks) and off is 64 plus a
		 * multiple of slot_size: aligned. */
		uint64_t *link =
		    (uint64_t *)(void *)((uint8_t *)s->opts.shm_base + off);
		xtc_atomic_store_u64(&hdr->free_off, *link, xtc_mo_relaxed);
	}
	__shm_unlock(hdr);
	return off;
}

/* Push a slot offset back onto the shared free list. */
static void
__shm_free_push(xtc_slab_t *s, uint64_t off)
{
	struct xtc_slab_shm_header *hdr = s->shm_hdr;
	/* Aligned as in __shm_free_pop. */
	uint64_t *link =
	    (uint64_t *)(void *)((uint8_t *)s->opts.shm_base + off);

	__shm_lock(hdr);
	*link = xtc_atomic_load_u64(&hdr->free_off, xtc_mo_relaxed);
	xtc_atomic_store_u64(&hdr->free_off, off, xtc_mo_relaxed);
	__shm_unlock(hdr);
}

/* Carve one fresh slot from the shared cursor (when the free list is
 * empty).  Returns the slot offset, or XTC_SHM_FREE_NIL if the region
 * is exhausted. */
static uint64_t
__shm_cursor_carve(xtc_slab_t *s)
{
	struct xtc_slab_shm_header *hdr = s->shm_hdr;
	uint64_t old, neu;

	for (;;) {
		old = xtc_atomic_load_u64(&hdr->cursor, xtc_mo_acquire);
		neu = old + (uint64_t)s->slot_size;
		if (neu > hdr->total_size)
			return XTC_SHM_FREE_NIL;   /* region full */
		if (xtc_atomic_cas_weak_u64(&hdr->cursor, &old, neu,
		        xtc_mo_acq_rel, xtc_mo_acquire))
			return old;
	}
}

XTC_HOT
void *
xtc_slab_alloc(xtc_slab_t *s)
{
	struct magazine *mag;
	void *slot = NULL;
	void *obj;

	if (XTC_UNLIKELY(s == NULL)) return NULL;

	/*
	 * SHARED_MEMORY mode: serve from the cross-process offset free
	 * list (reuse a slot any process freed), falling back to carving
	 * one from the shared cursor.  Bypasses the magazine and per-chunk
	 * pointer free lists, which are process-local and not valid across
	 * mappings.
	 */
	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		uint64_t off = __shm_free_pop(s);
		if (off == XTC_SHM_FREE_NIL)
			off = __shm_cursor_carve(s);
		if (off == XTC_SHM_FREE_NIL) {
			xtc_atomic_fetch_add_u64(&s->s_oom_fails, 1,
			    xtc_mo_relaxed);
			if (s->opts.oom_policy == XTC_SLAB_OOM_ABORT) abort();
			return NULL;
		}
		slot = (uint8_t *)s->opts.shm_base + off;
		__STAT_INC(s, alloc_slow);
		goto have_slot;
	}

	/*
	 * Magazine fast path.  The magazine and the stats stripe are per
	 * THREAD, not per fiber, so the lookup + pop + count must not be
	 * involuntarily preempted: a fiber redirected between `--mag->n` and
	 * the slot read lets another fiber on this thread pop the same slot
	 * (one object, two owners), and one resumed on another thread
	 * finishes on the wrong thread's magazine.  The unsafe bracket makes
	 * the preemption tick defer to the next cooperative yield; it is two
	 * thread-local increments.  (The cache-lock paths below already hold
	 * the bracket through __xtc_mtx_lock.)
	 */
	if (XTC_LIKELY(!(s->opts.flags & XTC_SLAB_NO_MAGAZINE))) {
		__xtc_unsafe_enter();
		mag = __tls_mag_for(s);
		if (XTC_LIKELY(mag != NULL && mag->n > 0)) {
			slot = mag->slots[--mag->n];
			/* Test hook inside the window (one relaxed load when
			 * nothing is attached); see test_slab /magazine_preempt. */
			XTC_INJECTION_POINT("slab.magazine_window");
			__STAT_INC(s, alloc_fast);
			__xtc_unsafe_leave();
			goto have_slot;
		}
		__xtc_unsafe_leave();
	}

	/* Slow path: take cache lock and pop. */
	(void)__xtc_mtx_lock(&s->lock);
	slot = __pop_slot_locked(s);
	if (XTC_UNLIKELY(slot == NULL && s->opts.oom_policy == XTC_SLAB_OOM_BACKOFF)) {
		(void)__xtc_mtx_unlock(&s->lock);
		(void)__os_sleep_ns(100 * 1000);    /* 0.1 ms */
		(void)__xtc_mtx_lock(&s->lock);
		slot = __pop_slot_locked(s);
	}
	if (XTC_UNLIKELY(slot == NULL)) {
		xtc_atomic_fetch_add_u64(&s->s_oom_fails, 1, xtc_mo_relaxed);
		(void)__xtc_mtx_unlock(&s->lock);
		if (s->opts.oom_policy == XTC_SLAB_OOM_ABORT) abort();
		return NULL;
	}
	xtc_atomic_fetch_sub_u64(&s->s_n_free, 1, xtc_mo_relaxed);
	(void)__xtc_mtx_unlock(&s->lock);
	__STAT_INC(s, alloc_slow);

have_slot:
	if (s->opts.flags & XTC_SLAB_REDZONE) __rz_paint(s, slot);
	obj = __obj_from_slot(s, slot);
	if (s->opts.ctor != NULL) {
		if (s->opts.ctor(obj, s->opts.cb_user) != XTC_OK) {
			/* Constructor refused; return slot to its free list. */
			if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
				__shm_free_push(s, (uint64_t)
				    ((uint8_t *)slot - (uint8_t *)s->opts.shm_base));
			} else {
				(void)__xtc_mtx_lock(&s->lock);
				__push_slot_locked(s, slot);
				xtc_atomic_fetch_add_u64(&s->s_n_free, 1,
				    xtc_mo_relaxed);
				(void)__xtc_mtx_unlock(&s->lock);
			}
			__STAT_INC(s, ctor_fail);   /* back out the alloc */
			return NULL;
		}
	}
	__audit_record(s, obj, 'A');
	return obj;
}

XTC_HOT
void
xtc_slab_free(xtc_slab_t *s, void *obj)
{
	void *slot;
	struct magazine *mag;

	if (XTC_UNLIKELY(s == NULL || obj == NULL)) return;
	slot = __slot_from_obj(s, obj);

	if (XTC_UNLIKELY(__rz_check(s, slot))) {
		/* Redzone violation: counted in xtc_slab_stat_t
		 * (redzone_violations) and reported through the library
		 * logger -- a no-op until the application installs one with
		 * xtc_log_set_default.  Library code never writes to the
		 * process's stderr on its own. */
		xtc_log_write(xtc_log_default(), XTC_LOG_ERROR,
		    "xtc_slab[%s]: redzone violation at %p",
		    s->opts.name != NULL ? s->opts.name : "(unnamed)", obj);
	}

	if (s->opts.dtor != NULL) s->opts.dtor(obj, s->opts.cb_user);
	__audit_record(s, obj, 'F');

	/*
	 * SHARED_MEMORY mode: push the slot's region offset onto the
	 * cross-process free list so another process can reuse it.  No
	 * magazine (it caches process-local pointers).
	 */
	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		__shm_free_push(s, (uint64_t)
		    ((uint8_t *)slot - (uint8_t *)s->opts.shm_base));
		__STAT_INC(s, free_slow);
		return;
	}

	/* Magazine fast path: bracketed as in xtc_slab_alloc. */
	if (XTC_LIKELY(!(s->opts.flags & XTC_SLAB_NO_MAGAZINE))) {
		__xtc_unsafe_enter();
		mag = __tls_mag_for(s);
		if (XTC_LIKELY(mag != NULL)) {
			if (XTC_UNLIKELY(mag->slots == NULL)) {
				int mrc;
				__os_alloc_unowned_enter();   /* the cache's */
				mrc = __os_calloc((size_t)s->opts.magazine_size,
				    sizeof(void *), (void **)&mag->slots);
				__os_alloc_unowned_leave();
				if (mrc != XTC_OK) {
					__xtc_unsafe_leave();
					goto slow;
				}
				mag->cap = s->opts.magazine_size;
			}
			if (XTC_LIKELY(mag->n < mag->cap)) {
				mag->slots[mag->n++] = slot;
				__STAT_INC(s, free_fast);
				__xtc_unsafe_leave();
				return;
			}
		}
		__xtc_unsafe_leave();
	}

slow:
	(void)__xtc_mtx_lock(&s->lock);
	__push_slot_locked(s, slot);
	(void)__xtc_mtx_unlock(&s->lock);
	xtc_atomic_fetch_add_u64(&s->s_n_free, 1, xtc_mo_relaxed);
	__STAT_INC(s, free_slow);
}

int
xtc_slab_reap(xtc_slab_t *s)
{
	int reaped = 0, i;
	struct tls_mags *mags;
	struct slab_chunk *c, **link, *next;
	if (s == NULL) return 0;

	/* Drain magazines associated with this thread. */
	mags = __my_mags();
	for (i = 0; mags != NULL && i < TLS_MAGS; i++) {
		struct magazine *mag = &mags->e[i].mag;
		if (mags->e[i].id != s->id)
			continue;
		(void)__xtc_mtx_lock(&s->lock);
		while (mag->n > 0) {
			__push_slot_locked(s, mag->slots[--mag->n]);
			xtc_atomic_fetch_add_u64(&s->s_n_free, 1,
			    xtc_mo_relaxed);
			reaped++;
		}
		(void)__xtc_mtx_unlock(&s->lock);
	}

	/* Release empty chunks. */
	(void)__xtc_mtx_lock(&s->lock);
	for (link = &s->chunks; (c = *link) != NULL; ) {
		if (c->n_inuse == 0) {
			next = c->next;
			*link = next;
			s->n_chunks--;
			xtc_atomic_fetch_sub_u64(&s->s_n_chunks, 1,
			    xtc_mo_relaxed);
			xtc_atomic_fetch_sub_u64(&s->s_n_free,
			    (uint64_t)s->objs_per_chunk, xtc_mo_relaxed);
			__chunk_release(s, c);
			reaped += s->objs_per_chunk;
		} else {
			link = &c->next;
		}
	}
	(void)__xtc_mtx_unlock(&s->lock);
	xtc_atomic_fetch_add_u64(&s->s_reaps, 1, xtc_mo_relaxed);
	return reaped;
}

int
xtc_slab_stat(const xtc_slab_t *s, xtc_slab_stat_t *uout)
{
	xtc_slab_stat_t full, *out = &full;
	uint64_t ctor_fail = 0, live;
	int i;
	if (s == NULL || !__XTC_SIZED_OUT_OK(uout)) return XTC_E_INVAL;
	full.size = sizeof full;
	out->alloc_fast = out->alloc_slow = out->free_fast = out->free_slow = 0;
	for (i = 0; i < XTC_SLAB_STRIPES; i++) {
		const struct slab_stripe *st = &s->stripes[i];
		out->alloc_fast +=
		    xtc_atomic_load_u64(&st->alloc_fast, xtc_mo_relaxed);
		out->alloc_slow +=
		    xtc_atomic_load_u64(&st->alloc_slow, xtc_mo_relaxed);
		out->free_fast +=
		    xtc_atomic_load_u64(&st->free_fast, xtc_mo_relaxed);
		out->free_slow +=
		    xtc_atomic_load_u64(&st->free_slow, xtc_mo_relaxed);
		ctor_fail +=
		    xtc_atomic_load_u64(&st->ctor_fail, xtc_mo_relaxed);
	}
	live = out->alloc_fast + out->alloc_slow - ctor_fail;
	/* Clamp: a concurrent free counted before its alloc's stripe was
	 * read must not wrap n_inuse to ~2^64. */
	out->n_inuse = live > out->free_fast + out->free_slow ?
	    live - (out->free_fast + out->free_slow) : 0;
	out->n_free = xtc_atomic_load_u64(&s->s_n_free, xtc_mo_relaxed);
	out->n_chunks = xtc_atomic_load_u64(&s->s_n_chunks, xtc_mo_relaxed);
	out->bytes_inuse   = out->n_inuse * s->opts.obj_size;
	out->bytes_total   = out->n_chunks * s->opts.chunk_size;
	out->reaps = xtc_atomic_load_u64(&s->s_reaps, xtc_mo_relaxed);
	out->oom_fails = xtc_atomic_load_u64(&s->s_oom_fails, xtc_mo_relaxed);
	out->redzone_violations =
	    xtc_atomic_load_u64(&s->s_rz_violations, xtc_mo_relaxed);
	return __xtc_sized_out(uout, &full, sizeof full);
}

xtc_slab_off_t
xtc_slab_offset(const xtc_slab_t *s, const void *p)
{
	xtc_slab_t *ms = (xtc_slab_t *)(uintptr_t)s;   /* for the lock */
	xtc_slab_off_t off = XTC_SLAB_OFF_NONE;
	struct slab_chunk *c;

	if (s == NULL || p == NULL) return XTC_SLAB_OFF_NONE;
	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		if ((const uint8_t *)p < (const uint8_t *)s->opts.shm_base ||
		    (const uint8_t *)p >= (const uint8_t *)s->opts.shm_base +
		                          s->opts.shm_size)
			return XTC_SLAB_OFF_NONE;
		return (xtc_slab_off_t)((const uint8_t *)p -
		    (const uint8_t *)s->opts.shm_base);
	}
	/* Process-local: offset = chunk id * chunk_size + slot offset.  The
	 * id is the chunk's own, fixed when it was made, not its place in
	 * the list: new chunks go to the front and a reap unlinks empty
	 * ones, so a position names another chunk once the cache grows or
	 * shrinks.  The walk holds the lock those two take. */
	(void)__xtc_mtx_lock(&ms->lock);
	for (c = s->chunks; c != NULL; c = c->next) {
		if ((const uint8_t *)p >= (const uint8_t *)c->base &&
		    (const uint8_t *)p <  (const uint8_t *)c->base + c->size) {
			off = (xtc_slab_off_t)
			    ((int64_t)c->id * (int64_t)s->opts.chunk_size +
			     ((const uint8_t *)p - (const uint8_t *)c->base));
			break;
		}
	}
	(void)__xtc_mtx_unlock(&ms->lock);
	return off;
}

void *
xtc_slab_resolve(const xtc_slab_t *s, xtc_slab_off_t off)
{
	xtc_slab_t *ms = (xtc_slab_t *)(uintptr_t)s;   /* for the lock */
	struct slab_chunk *c;
	uint64_t id;
	void *p = NULL;

	if (s == NULL || off < 0) return NULL;   /* XTC_SLAB_OFF_NONE too */
	if (s->opts.mode == XTC_SLAB_SHARED_MEMORY) {
		if ((size_t)off >= s->opts.shm_size) return NULL;
		return (uint8_t *)s->opts.shm_base + off;
	}
	id = (uint64_t)off / (uint64_t)s->opts.chunk_size;
	(void)__xtc_mtx_lock(&ms->lock);
	for (c = s->chunks; c != NULL; c = c->next) {
		if (c->id == id) {
			p = (uint8_t *)c->base +
			    (uint64_t)off % (uint64_t)s->opts.chunk_size;
			break;
		}
	}
	(void)__xtc_mtx_unlock(&ms->lock);
	return p;
}

#if !defined(_WIN32)
/*
 * fork child: only the forking thread survives, and any other thread
 * may have held __slab_reg_lock at the fork (a create inserting, a
 * destroy unlinking, a reap_all walking).  So the child gets a fresh
 * lock and an EMPTY registry.
 *
 * The inherited registry is untrusted, which is why it is dropped
 * rather than kept.  It is linked with plain stores under the lock, so
 * a child whose fork caught another thread inside xtc_slab_create can
 * see the new head without the stores that filled it in: a slab with a
 * garbage reg_next.  And an intact slab's own chunk lock may be
 * inherited held by a thread the child does not have, so reaping it
 * would hang.
 *
 * What that costs the child: xtc_slab_reap_all and the memory-pressure
 * listener reach only the slabs the child itself creates, never an
 * inherited one.  Nothing else reads the registry: xtc_slab_destroy
 * only unlinks, and it walks from the head, so an inherited slab it
 * destroys is simply not found.  The slabs themselves still work in the
 * child, allocation and free included.
 *
 * NB: this handler makes no libc call.  FreeBSD runs child handlers in
 * registration order, so this one, registered at load, runs before the
 * child handler of anything registered later, such as a preloaded
 * allocator whose prepare handler still holds its lock; and there
 * pthread_mutex_init allocates with the public calloc.  The lock is
 * re-initialized by assigning the static initializer, which calls
 * nothing (see src/ptc/blocking.c and src/ptc/rcu.c, under the same
 * rule).
 */
static void
__slab_atfork_child(void)
{
	static const pthread_mutex_t mtx0 = PTHREAD_MUTEX_INITIALIZER;

	__slab_reg_lock = mtx0;
	__registry = NULL;
	__slab_inherited = __slab_last_id;
}

/*
 * Register the fork handler when the library is loaded, as rcu.c and
 * the blocking pool do: before main for a program linked with it,
 * before dlopen returns for a plugin, so every later fork runs it.
 * There is no prepare handler, hence no lock for a fork to wait on and
 * no window between the first slab and the registration.  A failure
 * (out of memory at load) is not reported: it leaves a fork child with
 * the inherited registry, which is what every release before this one
 * gave it, and no caller could do anything else about it.
 */
__attribute__((constructor)) static void
__slab_atfork_register(void)
{
	(void)pthread_atfork(NULL, NULL, __slab_atfork_child);
}
#endif

int
xtc_slab_reap_all(void)
{
	int total = 0;
	xtc_slab_t *s;
	(void)__xtc_mtx_lock(&__slab_reg_lock);
	for (s = __registry; s != NULL; s = s->reg_next)
		total += xtc_slab_reap(s);
	(void)__xtc_mtx_unlock(&__slab_reg_lock);
	return total;
}

/* The optional slab-reaper proc (xtc_slab_reaper_spawn / __reaper_main)
 * lives in src/ptc/slab_reaper.c: it is the one part of the slab
 * subsystem that depends on the L3 process layer, kept apart so this
 * core allocator depends only on the __os_* primitives and can be used
 * from the L2 event loop (the per-loop timer slab) without an upward
 * layer dependency. */

/* ---- Linux PSI memory-pressure listener ---- */

/*
 * The trigger: PSI_STALL_US of memory stall within PSI_WINDOW_US.  An
 * unprivileged process (no CAP_SYS_RESOURCE) may only use a window that
 * is a multiple of 2 s; the kernel refused the 1 s window this used
 * through 2.2.  PSI_LINE is the trigger's line ("some") and also the
 * line whose total the listener checks.
 */
#define PSI_LINE       "some"
#define PSI_STALL_US   150000
#define PSI_WINDOW_US  2000000
#define PSI_STR_(x)    #x
#define PSI_STR(x)     PSI_STR_(x)

/*
 * The listener checks each event the kernel reports against the stall
 * total the file itself shows, because an unprivileged trigger can fire
 * with no stall at all.  The kernel seeds a new trigger's window from
 * its real-time poller's total but then updates it from the averaging
 * aggregator's, and on a group no privileged trigger has watched the
 * two differ by most of the stall since boot, which the first update
 * reads as growth and the next window carries over (davros report 38).
 * So the listener reads the total when it is created and at each event,
 * and passes an event on only when the total grew by PSI_STALL_US since
 * the reading before.  The kernel's events are a window or more apart;
 * the readings, taken when the listener's thread wakes, can be a little
 * closer.  Stall already counted at the previous event is not counted
 * again, so a second burst within about a window of a reported one is
 * passed on only if its own new stall reaches PSI_STALL_US; a sustained
 * stall at the trigger's rate and the first burst after create are
 * always passed on.
 *
 * NB: the total is read only then.  Reading the file runs the kernel's
 * averaging step without its trigger step, so a listener that read it
 * on a timer could consume the update that would have raised a real
 * event (measured: a 0.4 s stall under a 32 MiB memory.high raised no
 * event in 4 of 4 runs with a read every second).
 */

/*
 * The PSI_LINE line's total= value (microseconds of stall since boot)
 * in the file text `buf`, or -1 when it has none.
 */
static int64_t
__psi_parse_total(const char *buf)
{
	const char *line, *eol, *t;
	int64_t v;

	for (line = buf; *line != '\0'; line = eol + 1) {
		eol = strchr(line, '\n');
		if (eol == NULL)
			eol = line + strlen(line) - 1;
		if (strncmp(line, PSI_LINE " ", sizeof PSI_LINE) != 0)
			continue;
		t = strstr(line, "total=");
		if (t == NULL || t > eol)
			return -1;
		t += 6;
		if (*t < '0' || *t > '9')
			return -1;
		for (v = 0; *t >= '0' && *t <= '9'; t++) {
			if (v > (INT64_MAX - 9) / 10)
				return -1;
			v = v * 10 + (*t - '0');
		}
		return v;
	}
	return -1;
}

/*
 * 1 if a kernel event is real: the total, total_us now, grew by
 * PSI_STALL_US since *last_us, the reading before.  *last_us becomes
 * total_us either way.  A total that cannot be read (negative, not
 * expected of a PSI file) passes the event on as the kernel sent it.
 */
static int
__psi_event_is_real(int64_t *last_us, int64_t total_us)
{
	int real;

	if (total_us < 0 || *last_us < 0)
		real = 1;
	else
		real = total_us - *last_us >= PSI_STALL_US;
	*last_us = total_us;
	return real;
}

/*
 * Test-only (not PUBLIC): the listener's decision without a PSI file.
 * first_us is the total read at create and total_us[0..n) the totals
 * read at n kernel events; returns how many events it passes on.
 */
int
__xtc_slab_psi_replay(int64_t first_us, const int64_t *total_us, int n)
{
	int64_t last = first_us;
	int i, fired = 0;

	for (i = 0; i < n; i++)
		fired += __psi_event_is_real(&last, total_us[i]);
	return fired;
}

/* Test-only (not PUBLIC): __psi_parse_total, for test_slab. */
int64_t
__xtc_slab_psi_parse_total(const char *buf)
{
	return __psi_parse_total(buf);
}

#if defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include "os_errno.h" /* __os_errno_map */
struct psi_listener {
	pthread_t              th;
	xtc_slab_pressure_fn   fn;
	void                  *user;
	int                    stop_fd;     /* read end of stop pipe */
	int                    stop_wfd;    /* write end; close()'d to signal stop */
	int                    psi_fd;
	int64_t                first_total; /* PSI_LINE total at create, or -1 */
};

/*
 * The trigger descriptor's PSI_LINE total, or -1 when it cannot be read.
 * A trigger descriptor reads back the whole file from offset 0.
 */
static int64_t
__psi_read_total(int fd)
{
	char buf[256];
	ssize_t n;

	n = pread(fd, buf, sizeof buf - 1, 0); /* XTC_BLOCKING_OK: procfs */
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return __psi_parse_total(buf);
}

static void *
__psi_thread(void *arg)
{
	struct psi_listener *l = arg;
	struct pollfd        pfds[2];
	int64_t              last = l->first_total;

	/*
	 * This thread calls the caller's pressure fn below, so it needs the
	 * fault signals open for the same reason the compute pools do: a
	 * fault in consumer code on a thread created by
	 * __os_pthread_create_masked would die with no dump.  0: no
	 * SIGVTALRM, as this thread runs no fiber.
	 */
	__os_thread_open_fault_signals(0);
	for (;;) {
		pfds[0].fd = l->psi_fd;     pfds[0].events = POLLPRI;
		pfds[1].fd = l->stop_fd;    pfds[1].events = POLLIN;
		int rc = poll(pfds, 2, -1);
		if (rc <= 0) continue;
		if (pfds[1].revents & (POLLIN | POLLHUP)) break;
		if ((pfds[0].revents & POLLPRI) &&
		    __psi_event_is_real(&last, __psi_read_total(l->psi_fd))) {
			(void)xtc_slab_reap_all();
			if (l->fn) l->fn(2, l->user);   /* level 2 = critical */
		}
	}
	return NULL;
}

/*
 * The calling process's own cgroup v2 memory.pressure file, from the
 * "0::<path>" line of /proc/self/cgroup.  0 and the path in `buf`, or -1
 * (cgroup v1 only, or the path does not fit).
 *
 * shortcut: assumes cgroup2 is mounted at /sys/fs/cgroup (true on every
 * unified-hierarchy host); a hybrid host's /sys/fs/cgroup/unified is not
 * found and the caller falls back to /proc/pressure/memory.
 */
static int
__psi_cgroup_path(char *buf, size_t n)
{
	char line[1024];
	FILE *f;
	int rc = -1;
	size_t len;
	int w;

	f = fopen("/proc/self/cgroup", "r"); /* XTC_BLOCKING_OK */
	if (f == NULL)
		return -1;
	while (fgets(line, sizeof line, f) != NULL) {
		if (strncmp(line, "0::", 3) != 0)
			continue;
		len = strlen(line);
		if (len == 0 || line[len - 1] != '\n')
			break; /* truncated: no usable path */
		line[len - 1] = '\0';
		w = snprintf(buf, n, "/sys/fs/cgroup%s/memory.pressure",
		    strcmp(line + 3, "/") == 0 ? "" : line + 3);
		if (w > 0 && (size_t)w < n)
			rc = 0;
		break;
	}
	(void)fclose(f);
	return rc;
}

/*
 * Open the PSI file and register the trigger.  The fd, or a negative
 * XTC_E_*: XTC_E_NOSYS when the file does not exist (no PSI), XTC_E_INVAL
 * when the kernel refuses the trigger, else the mapped open/write errno
 * (XTC_E_IO for a permission failure).
 */
static int
__psi_open(const char *path)
{
	/* The newline matters: the kernel overwrites the last byte written
	 * with NUL. */
	static const char trigger[] = PSI_LINE " " PSI_STR(PSI_STALL_US) " "
	    PSI_STR(PSI_WINDOW_US) "\n";
	int fd, e;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0 && (errno == ENOENT || errno == ENOTDIR))
		return XTC_E_NOSYS;
	if (fd < 0)
		return __os_errno_map(errno);
	/* PSI register, one-shot at startup. */
	if (write(fd, trigger, sizeof trigger - 1) < 0) { /* XTC_BLOCKING_OK */
		e = errno;
		(void)close(fd);
		return __os_errno_map(e);
	}
	return fd;
}

int
xtc_slab_pressure_create(const char *psi_path,
                         xtc_slab_pressure_fn fn, void *user,
                         xtc_slab_pressure_t **out)
{
	struct psi_listener *l;
	int fd;
	char cg[1024];
	int rc;
	int pipefd[2];

	if (out == NULL) return XTC_E_INVAL;
	*out = NULL;

	/* The default is the process's own cgroup, whose pressure is the
	 * one a memory limit (memory.max) produces and which a delegated
	 * cgroup lets an unprivileged process watch; then the system-wide
	 * file.  An explicit path is used alone. */
	if (psi_path != NULL)
		fd = __psi_open(psi_path);
	else if (__psi_cgroup_path(cg, sizeof cg) != 0 ||
	    (fd = __psi_open(cg)) < 0)
		fd = __psi_open("/proc/pressure/memory");
	if (fd < 0)
		return fd;
	if ((rc = __os_calloc(1, sizeof *l, (void **)&l)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	if (pipe(pipefd) != 0) {
		__os_free(l); (void)close(fd); return XTC_E_INTERNAL;
	}
	/* Close-on-exec as every other libxtc descriptor.  The flag goes on
	 * after the pipe rather than in it (pipe2 needs _GNU_SOURCE, which
	 * this translation unit does not ask for); the window is harmless
	 * here, since the pipe is internal to the listener and a child that
	 * inherited it would only hold the stop channel open. */
	(void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);  /* XTC_BLOCKING_OK: fd flag set */
	(void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);  /* XTC_BLOCKING_OK: fd flag set */
	l->psi_fd = fd;
	l->first_total = __psi_read_total(fd);
	l->stop_fd = pipefd[0];
	l->stop_wfd = pipefd[1];   /* write a byte + close to signal stop */
	l->fn = fn; l->user = user;
	if (__os_pthread_create_masked(&l->th, __psi_thread, l) != 0) {
		(void)close(fd); (void)close(pipefd[0]); (void)close(pipefd[1]);
		__os_free(l);
		return XTC_E_INTERNAL;
	}
	*out = l;
	return XTC_OK;
}

void
xtc_slab_pressure_destroy(xtc_slab_pressure_t *h)
{
	if (h == NULL)
		return;
	/* Write a byte AND close the write end: closing alone raises only
	 * POLLHUP on the read end, but a written byte guarantees POLLIN, so
	 * the poll loop wakes on either. */
	{ char b = 1; ssize_t n = write(h->stop_wfd, &b, 1); (void)n; }  /* XTC_BLOCKING_OK: 1 byte to a pipe, never blocks */
	(void)close(h->stop_wfd);
	(void)pthread_join(h->th, NULL);  /* XTC_BLOCKING_OK: joining the listener thread on teardown, not on a loop */
	(void)close(h->stop_fd);
	(void)close(h->psi_fd);
	__os_free(h);
}
#else
int
xtc_slab_pressure_create(const char *psi_path,
                         xtc_slab_pressure_fn fn, void *user,
                         xtc_slab_pressure_t **out)
{
	(void)psi_path; (void)fn; (void)user;
	if (out == NULL) return XTC_E_INVAL;   /* arg contract before NOSYS */
	*out = NULL;
	return XTC_E_NOSYS;
}
void
xtc_slab_pressure_destroy(xtc_slab_pressure_t *handle)
{
	(void)handle;
}
#endif
