/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/lock_lr.c
 *	Left-Right lock implementation, ported faithfully from
 *	src/backend/storage/lmgr/lrlock.c of a patch to PostgreSQL by the
 *	same author (its notice is below).
 *
 *	Differences from the PG version:
 *	  - Backend slots are assigned lazily from a process-global
 *	    atomic counter (xtc has no MyProcNumber); see __slot_for().
 *	  - Memory comes from mmap(MAP_ANONYMOUS|MAP_PRIVATE) so we
 *	    can MADV_FREE pages back to the OS in COW mode.
 *	  - SeqCst fence on the read path uses C11 atomic_thread_fence.
 *	  - No shared-memory init-in-place variant (xtc has no shmem
 *	    request system yet -- coming in M16 for the PG adapter).
 *	  - XTC_LRLOCK_COW: data[1] is allocated lazily on first
 *	    write_begin, and posix_madvise(MADV_FREE) is called on the
 *	    stale copy after publish so the OS can reclaim its pages.
 *	    On the next write_begin we always memcpy from the read
 *	    copy, so it's correct even if pages were reclaimed.
 */

/*
 * Taken from that lrlock.c: the algorithm.  Its notice:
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
#include "xtc_lrlock.h"
#include "xtc_proc.h"      /* xtc_mask_enter / _leave, xtc_proc_critical_* */
#include "xtc_sync.h"      /* xtc_amutex: the write side */
#include "coro_int.h"      /* __xtc_current_task: fiber-aware publish wait */
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_dst_inject.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <malloc.h>
   /* No mmap/munmap/madvise on Windows MinGW; the COW path silently
    * falls through to malloc/free with a no-op madvise. */
#  define MAP_FAILED ((void *)-1)
#  define PROT_READ    0
#  define PROT_WRITE   0
#  define MAP_PRIVATE   0
#  define MAP_ANONYMOUS 0
#  define mmap(addr, sz, prot, flags, fd, off)  \
     ((void)(addr),(void)(prot),(void)(flags),(void)(fd),(void)(off), \
      malloc(sz))   /* XTC_RAW_OK: mmap shim on a no-mmap platform */
#  define munmap(p, sz)  ((void)(sz), free(p), 0)
#  define madvise(p, sz, adv)  ((void)(p),(void)(sz),(void)(adv), 0)
#else
#  include <sys/mman.h>
#endif
#include <unistd.h>
/* ---- per-process global slot allocator ----
 *
 * Reader slots are a finite per-process resource (cap
 * XTC_LRLOCK_MAX_GLOBAL_SLOTS).  Each thread that ever opens an
 * lrlock read acquires one slot, cached in a __thread variable.
 *
 * Slots MUST be reclaimed on thread exit, or a process that recycles
 * worker threads exhausts the counter; once exhausted, __slot_for
 * returns -1, read_begin can no longer announce an epoch, and a
 * reader that still dereferences the buffer races the COW writer's
 * MADV_FREE -- a use-after-free.  To prevent that, a pthread_key
 * destructor returns the slot to a free list on thread exit, and
 * __slot_for prefers the free list before bumping the counter.
 *
 * The free list is guarded by a mutex.  Slot acquire/release happens
 * at most once per thread lifetime, so this is not a hot path and the
 * mutex cost is irrelevant.
 */

#define XTC_LRLOCK_MAX_GLOBAL_SLOTS  4096

static _Atomic int     __global_slot_counter = 0;
static XTC_THREAD_LOCAL int    __my_global_slot = -1;

static pthread_mutex_t __slot_free_lock = PTHREAD_MUTEX_INITIALIZER;
static int             __slot_free_list[XTC_LRLOCK_MAX_GLOBAL_SLOTS];
static int             __slot_free_n = 0;

static pthread_key_t   __slot_key;
static pthread_once_t  __slot_key_once = PTHREAD_ONCE_INIT;

static void
__slot_release(void *value)
{
	/* The slot comes from the pthread_setspecific value, NOT the
	 * thread-local __my_global_slot: on macOS the C11 thread_local
	 * storage is torn down before this pthread_key destructor runs,
	 * so reading __my_global_slot here reclaims a stale value (slots
	 * never return -> reader-slot exhaustion).  The value is slot+1
	 * (so 0 means "unset"); decode it. */
	int slot = (int)(intptr_t)value - 1;
	if (slot < 0) return;
	(void)__xtc_mtx_lock(&__slot_free_lock);
	if (__slot_free_n < XTC_LRLOCK_MAX_GLOBAL_SLOTS)
		__slot_free_list[__slot_free_n++] = slot;
	(void)__xtc_mtx_unlock(&__slot_free_lock);
	/* No write to __my_global_slot either: on macOS that block may be
	 * freed already, and the thread is exiting, so nothing reads it. */
}

static void
__slot_key_init(void)
{
	(void)pthread_key_create(&__slot_key, __slot_release);
}

static int
__slot_for(xtc_lrlock_t *lr)
{
	(void)lr;
	if (__my_global_slot < 0) {
		int s = -1;
		(void)pthread_once(&__slot_key_once, __slot_key_init);

		/* Prefer a reclaimed slot. */
		(void)__xtc_mtx_lock(&__slot_free_lock);
		if (__slot_free_n > 0)
			s = __slot_free_list[--__slot_free_n];
		(void)__xtc_mtx_unlock(&__slot_free_lock);

		if (s < 0) {
			s = atomic_fetch_add_explicit(&__global_slot_counter, 1,
			    memory_order_relaxed);
			if (s >= XTC_LRLOCK_MAX_GLOBAL_SLOTS) {
				/* Hard cap: more concurrently-live reader
				 * threads than the process supports.  Undo
				 * the bump so the counter does not run away,
				 * and fail closed -- callers must treat a
				 * negative slot as "cannot read safely". */
				(void)atomic_fetch_sub_explicit(
				    &__global_slot_counter, 1,
				    memory_order_relaxed);
				return -1;
			}
		}
		/* Register for thread-exit reclamation.  Encode slot+1 as
		 * the thread-specific value so the destructor recovers it
		 * without depending on the thread_local still being live
		 * (macOS tears thread_locals down first). */
		__my_global_slot = s;
		(void)pthread_setspecific(__slot_key,
		    (void *)(intptr_t)(s + 1));
	}
	return __my_global_slot;
}

/* ---- cache-line padded epoch entry ----
 * Use the central XTC_CACHE_LINE definition from xtc_int.h.
 * This ensures each reader's epoch counter is on its own cache
 * line, avoiding false sharing between concurrent readers.
 */

typedef union epoch_entry {
	struct {
		_Atomic uint32_t epoch;     /* even = idle, odd = active */
		uint32_t         enters;    /* nesting depth, owner-only */
	};
	char pad[XTC_CACHE_LINE];
} epoch_entry_t;

/* Compile-time check: epoch_entry_t must be exactly one cache line. */
_Static_assert(sizeof(epoch_entry_t) == XTC_CACHE_LINE,
    "epoch_entry_t must be cache-line sized");

/* ---- oplog header per entry ----
 *
 * An entry is this header, then the op, then padding to the next
 * XTC_MSG_ALIGN boundary; the oplog is an allocator block, so every op
 * the replay hands apply_fn starts as aligned as the caller's own
 * (max_align_t), the same as the op apply_op hands it directly. */

typedef struct op_header {
	uint32_t op_size;
	uint8_t  pad[XTC_MSG_ALIGN - sizeof(uint32_t)];
} op_header_t;

#define XTC_LRLOCK_SPIN_LIMIT  20
#define XTC_LRLOCK_OPLOG_INITIAL  4096

/* round n up to multiple of a (a is power of two) */
#define XTC_ALIGN(n, a)  (((n) + (a) - 1) & ~(((size_t)(a)) - 1))

struct xtc_lrlock {
	char                *name;
	size_t               data_size;
	xtc_lrlock_apply_fn  apply_fn;
	xtc_lrlock_sync_fn   sync_fn;

	/* Two copies of the protected data.  In COW mode data[1] may
	 * be NULL until first write_begin. */
	void                *data[2];
	size_t               data_alloc[2];   /* mmap rounded sizes */

	_Atomic uint32_t     read_idx;        /* 0 or 1 */

	/* Per-slot epoch counters (cache-line padded). */
	epoch_entry_t       *epochs;
	int                  max_readers;

	/* Active-reader bitmask: ceil(max_readers/64) words. */
	_Atomic uint64_t    *active_mask;
	int                  nbitmask_words;

	/* Writer's snapshot of epochs taken at the start of each publish. */
	uint32_t            *last_seen_epochs;

	/* Operation log. */
	uint8_t             *oplog;
	size_t               oplog_used;
	size_t               oplog_capacity;
	int                  oplog_count;
	int oplog_lost; /* an op is not logged: full sync */

	xtc_amutex_t        *writer;           /* held from write_begin to
	                                        * write_end: __writer_enter */
	int                  writer_owned;     /* debug aid */
	int                  first_publish_done;
	unsigned             flags;             /* XTC_LRLOCK_COW etc. */
};

/* ---- helpers: mmap-backed data buffer ---- */

static void *
__mmap_data(size_t bytes, size_t *out_alloc)
{
#if defined(_WIN32)
	size_t pg = 4096;
#else
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
#endif
	size_t alloc;
	void  *p;
	if (pg == 0) pg = 4096;
	alloc = XTC_ALIGN(bytes, pg);
	p = mmap(NULL, alloc, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) return NULL;
	/* Zero the region.  POSIX mmap MAP_ANONYMOUS returns zeroed
	 * pages; Windows shims to malloc which doesn't.  Doing it
	 * unconditionally costs little on first-touch and harmonises
	 * the contract. */
#if defined(_WIN32)
	memset(p, 0, alloc);
#endif
	*out_alloc = alloc;
	return p;
}

static void
__munmap_data(void *p, size_t alloc)
{
	if (p != NULL && alloc > 0) (void)munmap(p, alloc);
}

/* ---- oplog growth ---- */

static int
__oplog_grow(xtc_lrlock_t *lr, size_t needed)
{
	size_t new_cap = lr->oplog_capacity;
	void  *p = NULL;
	if (new_cap == 0) new_cap = XTC_LRLOCK_OPLOG_INITIAL;
	while (new_cap < lr->oplog_used + needed) new_cap *= 2;
	/* test_sim_lrlock fails the grow this way (a failing allocator
	 * would fail the simulator too). */
	if (xtc_inject_check("lrlock.oplog.grow_fail"))
		return XTC_E_RESOURCE;
	if (__os_realloc(lr->oplog, new_cap, &p) != XTC_OK) return XTC_E_RESOURCE;
	lr->oplog = p;
	lr->oplog_capacity = new_cap;
	return XTC_OK;
}

/* ---- snapshot + wait ---- */

static void
__snapshot_epochs(xtc_lrlock_t *lr)
{
	int w;
	for (w = 0; w < lr->nbitmask_words; w++) {
		int base  = w * 64;
		int nbits = (lr->max_readers - base) > 64 ? 64
		           : lr->max_readers - base;
		uint64_t word;
		memset(&lr->last_seen_epochs[base], 0, (size_t)nbits * sizeof(uint32_t));
		word = atomic_load_explicit(&lr->active_mask[w], memory_order_acquire);
		while (word != 0) {
			int bit = XTC_CTZLL(word);
			int i   = base + bit;
			lr->last_seen_epochs[i] = atomic_load_explicit(
			    &lr->epochs[i].epoch, memory_order_acquire);
			word &= word - 1;
		}
	}
}

static void
__wait_for_readers(xtc_lrlock_t *lr)
{
	int spin = 0;
	for (;;) {
		int all_done = 1, i;
		for (i = 0; i < lr->max_readers; i++) {
			uint32_t last = lr->last_seen_epochs[i];
			uint32_t cur;
			if ((last & 1u) == 0) continue;        /* idle in snapshot */
			cur = atomic_load_explicit(&lr->epochs[i].epoch,
			    memory_order_acquire);
			if (XTC_UNLIKELY(cur == last)) { all_done = 0; break; }
		}
		if (XTC_LIKELY(all_done)) return;
		if (XTC_LIKELY(spin < XTC_LRLOCK_SPIN_LIMIT)) {
			spin++;
			__os_cpu_relax();      /* x86 PAUSE / ARM YIELD / barrier */
		} else if (__xtc_current_task() != NULL) {
			/* Fiber-aware publish wait (the xtc_alrlock contract):
			 * a writer running inside a fiber yields the FIBER back
			 * to its loop rather than the OS thread, so the reader
			 * fibers that must advance their epoch actually get to
			 * run and the loop keeps serving everyone else.  Purely
			 * additive and gated on fiber context; a writer on a
			 * plain OS thread keeps the sched_yield path below, so
			 * production (non-fiber) behavior is byte-identical. */
			xtc_yield();
		} else {
			(void)sched_yield();
		}
	}
}

/* ---- oplog replay ---- */

static void
__replay_oplog(xtc_lrlock_t *lr, void *target)
{
	size_t pos = 0;
	while (pos + sizeof(op_header_t) <= lr->oplog_used) {
		op_header_t hdr;
		memcpy(&hdr, lr->oplog + pos, sizeof hdr);
		pos += sizeof hdr;
		if (pos + hdr.op_size > lr->oplog_used) break;
		if (lr->apply_fn != NULL)
			lr->apply_fn(target, lr->oplog + pos, hdr.op_size);
		pos += XTC_ALIGN(hdr.op_size, XTC_MSG_ALIGN);
	}
}

/* Copy all of `src` to `dst`: the caller's sync_fn, else a memcpy. */
static void
__full_sync(xtc_lrlock_t *lr, void *dst, const void *src)
{
	if (lr->sync_fn != NULL)
		lr->sync_fn(dst, src, lr->data_size);
	else
		memcpy(dst, src, lr->data_size);
}

/*
 * The oplog could not grow, so an op cannot be logged for the replay
 * that brings the other copy up to date at publish.  Make the write
 * copy authoritative instead: the next publish copies all of it to the
 * stale copy (__publish_common), and later ops of this write are not
 * logged.  Before the first publish the write copy is not a base yet
 * (the first publish rebuilds it from the read copy plus the log), so
 * rebuild it here the same way, before the unlogged op is applied.
 */
static void
__oplog_lost(xtc_lrlock_t *lr, void *wr)
{
	int read_idx;

	if (!lr->first_publish_done) {
		read_idx = (int)atomic_load_explicit(&lr->read_idx,
		    memory_order_relaxed);
		__full_sync(lr, wr, lr->data[read_idx]);
		if (lr->oplog_used > 0)
			__replay_oplog(lr, wr);
		lr->first_publish_done = 1;
	}
	lr->oplog_lost = 1;
}

/* ---- COW: ensure data[1] exists and matches data[0] ---- */

static int
__cow_ensure_write_copy(xtc_lrlock_t *lr)
{
	int read_idx = (int)atomic_load_explicit(&lr->read_idx,
	    memory_order_acquire);
	int wr_idx   = 1 - read_idx;
	if (lr->data[wr_idx] == NULL) {
		size_t alloc;
		void *m = __mmap_data(lr->data_size, &alloc);
		if (m == NULL) return XTC_E_RESOURCE;
		memcpy(m, lr->data[read_idx], lr->data_size);
		lr->data[wr_idx]       = m;
		lr->data_alloc[wr_idx] = alloc;
	} else if (lr->flags & XTC_LRLOCK_COW) {
		/* Pages may have been MADV_FREE'd since last use; make sure
		 * the write copy reflects the current read copy. */
		memcpy(lr->data[wr_idx], lr->data[read_idx], lr->data_size);
	}
	return XTC_OK;
}

/* ---- creation / destruction ---- */

int
xtc_lrlock_create(size_t data_size, xtc_lrlock_apply_fn apply_fn,
                  xtc_lrlock_sync_fn sync_fn, const char *name,
                  xtc_lrlock_t **out)
{
	xtc_lrlock_opts_t o = { 0 };
	o.name           = name;
	o.data_size      = data_size;
	o.apply_fn       = apply_fn;
	o.sync_fn        = sync_fn;
	o.max_readers    = 64;
	o.oplog_capacity = XTC_LRLOCK_OPLOG_INITIAL;
	o.flags          = 0;
	return xtc_lrlock_create_ex(&o, out);
}

int
xtc_lrlock_create_ex(const xtc_lrlock_opts_t *opts, xtc_lrlock_t **out)
{
	xtc_lrlock_t *lr;
	int rc, max_readers, nb;
	size_t oplog_cap;

	if (out == NULL || opts == NULL || opts->data_size == 0)
		return XTC_E_INVAL;

	max_readers = opts->max_readers > 0 ? opts->max_readers : 64;
	if (max_readers > XTC_LRLOCK_MAX_GLOBAL_SLOTS)
		max_readers = XTC_LRLOCK_MAX_GLOBAL_SLOTS;
	nb = (max_readers + 63) / 64;
	oplog_cap = opts->oplog_capacity > 0
	    ? opts->oplog_capacity : XTC_LRLOCK_OPLOG_INITIAL;

	if ((rc = __os_calloc(1, sizeof *lr, (void **)&lr)) != XTC_OK) return rc;
	if ((rc = xtc_amutex_create(&lr->writer)) != XTC_OK) goto fail;
	if (opts->name != NULL &&
	    (rc = __os_strdup(opts->name, &lr->name)) != XTC_OK) goto fail;
	lr->data_size      = opts->data_size;
	lr->apply_fn       = opts->apply_fn;
	lr->sync_fn        = opts->sync_fn;
	lr->max_readers    = max_readers;
	lr->nbitmask_words = nb;
	lr->oplog_capacity = oplog_cap;
	lr->flags          = opts->flags;

	/* Allocate the data copies.  In COW mode only data[0] is
	 * allocated up front; data[1] is created lazily. */
	lr->data[0] = __mmap_data(lr->data_size, &lr->data_alloc[0]);
	if (lr->data[0] == NULL) { rc = XTC_E_RESOURCE; goto fail; }
	if (!(lr->flags & XTC_LRLOCK_COW)) {
		lr->data[1] = __mmap_data(lr->data_size, &lr->data_alloc[1]);
		if (lr->data[1] == NULL) { rc = XTC_E_RESOURCE; goto fail; }
	}

	atomic_store_explicit(&lr->read_idx, 0u, memory_order_relaxed);

	if ((rc = __os_calloc((size_t)max_readers, sizeof(epoch_entry_t),
	    (void **)&lr->epochs)) != XTC_OK) goto fail;
	if ((rc = __os_calloc((size_t)nb, sizeof(_Atomic uint64_t),
	    (void **)&lr->active_mask)) != XTC_OK) goto fail;
	if ((rc = __os_calloc((size_t)max_readers, sizeof(uint32_t),
	    (void **)&lr->last_seen_epochs)) != XTC_OK) goto fail;
	if ((rc = __os_calloc(1, lr->oplog_capacity, (void **)&lr->oplog)) != XTC_OK)
		goto fail;

	*out = lr;
	return XTC_OK;

fail:
	if (lr->oplog) __os_free(lr->oplog);
	if (lr->last_seen_epochs) __os_free(lr->last_seen_epochs);
	if (lr->active_mask) __os_free((void *)lr->active_mask);
	if (lr->epochs) __os_free(lr->epochs);
	if (lr->data[1]) __munmap_data(lr->data[1], lr->data_alloc[1]);
	if (lr->data[0]) __munmap_data(lr->data[0], lr->data_alloc[0]);
	xtc_amutex_destroy(lr->writer);
	if (lr->name) __os_free(lr->name);
	__os_free(lr);
	return rc;
}

/* Fiber-aware aliases.  The left-right lock's only wait -- the writer's
 * publish -- is already fiber-aware (see __wait_for_readers), so these
 * are exact aliases that let a fiber-based consumer express intent. */
int
xtc_alrlock_create(size_t data_size, xtc_lrlock_apply_fn apply_fn,
                   xtc_lrlock_sync_fn sync_fn, const char *name,
                   xtc_lrlock_t **out)
{
	return xtc_lrlock_create(data_size, apply_fn, sync_fn, name, out);
}

int
xtc_alrlock_create_ex(const xtc_lrlock_opts_t *opts, xtc_lrlock_t **out)
{
	return xtc_lrlock_create_ex(opts, out);
}

void
xtc_lrlock_destroy(xtc_lrlock_t *lr)
{
	if (lr == NULL) return;
	__os_free(lr->oplog);
	__os_free(lr->last_seen_epochs);
	__os_free((void *)lr->active_mask);
	__os_free(lr->epochs);
	__munmap_data(lr->data[1], lr->data_alloc[1]);
	__munmap_data(lr->data[0], lr->data_alloc[0]);
	xtc_amutex_destroy(lr->writer);
	if (lr->name) __os_free(lr->name);
	__os_free(lr);
}

/* ---- reader API ---- */

/* XTC_NOALLOC_BEGIN: left-right reader fast path (PLAN.md 19.23) --
 * xtc_lrlock_read_begin/read_end are the wait-free reader hot path
 * (per PLAN.md: "reads are absolutely on the hot path"); they touch
 * only per-slot atomics and __slot_for's TLS-cached slot (itself
 * allocation-free -- its slot-recycling free list is a fixed static
 * array).  The writer API just below (write_begin / apply_op /
 * publish) is deliberately OUTSIDE this region: it legitimately
 * mmaps a COW write copy and grows the oplog. */
const void *
xtc_lrlock_read_begin(xtc_lrlock_t *lr)
{
	int slot;
	uint32_t idx, enters;
	if (lr == NULL) return NULL;
	slot = __slot_for(lr);
	if (slot < 0 || slot >= lr->max_readers) return NULL;

	enters = lr->epochs[slot].enters;
	if (enters != 0) {
		/* Nested read: epoch already odd; just acquire-load idx. */
		idx = atomic_load_explicit(&lr->read_idx, memory_order_acquire);
		lr->epochs[slot].enters = enters + 1;
		return lr->data[idx];
	}

	/* Step 1: announce activity in the bitmask. */
	atomic_fetch_or_explicit(&lr->active_mask[slot / 64],
	    (uint64_t)1 << (slot & 63u), memory_order_release);
	/* Step 2: bump our epoch to odd. */
	(void)atomic_fetch_add_explicit(&lr->epochs[slot].epoch, 1u,
	    memory_order_acq_rel);
	/* Step 3: SeqCst fence -- guarantees writer sees our odd epoch
	 * before we observe the current read_idx. */
	atomic_thread_fence(memory_order_seq_cst);
	/* Race window: our epoch is announced (odd) but we have not yet
	 * loaded read_idx.  A concurrent publish must observe our odd
	 * epoch and drain-wait for us.  A test pauses a reader here,
	 * runs a publish, then releases and asserts the reader still
	 * sees a consistent buffer. */
	XTC_INJECTION_POINT("lrlock.read.post_announce");
	/* Step 4: load read_idx. */
	idx = atomic_load_explicit(&lr->read_idx, memory_order_acquire);
	lr->epochs[slot].enters = 1;
	return lr->data[idx];
}

void
xtc_lrlock_read_end(xtc_lrlock_t *lr)
{
	int slot;
	uint32_t enters;
	if (lr == NULL) return;
	slot = __my_global_slot;
	if (slot < 0 || slot >= lr->max_readers) return;
	enters = lr->epochs[slot].enters;
	if (enters == 0) return;
	enters--;
	lr->epochs[slot].enters = enters;
	if (enters == 0) {
		/* Bump epoch to even. */
		(void)atomic_fetch_add_explicit(&lr->epochs[slot].epoch, 1u,
		    memory_order_acq_rel);
		/* Clear the active-reader bit. */
		atomic_fetch_and_explicit(&lr->active_mask[slot / 64],
		    ~((uint64_t)1 << (slot & 63u)), memory_order_release);
	}
}
/* XTC_NOALLOC_END */

/* ---- writer API ---- */

/*
 * Take the write side.  The writer waits in publish by yielding its fiber,
 * so the lock must be one a fiber may hold across a yield: with a
 * pthread_mutex_t a second writer on the loop blocked the thread the first
 * one needed, and a writer that migrated unlocked it on another thread.
 *
 * The fault guard and a kill know nothing of that lock, so the writer's
 * proc says both itself.  A fault in a critical section is not contained,
 * which would leave the lock held and the copies apart; a kill is masked
 * until write_end for the same reason, and from before the lock is taken,
 * so that none can land between the two.  Both belong to the proc, so the
 * other procs of its loop are not affected while it waits.
 */
static void
__writer_enter(xtc_lrlock_t *lr)
{
	(void)xtc_mask_enter();
	xtc_proc_critical_enter();
	(void)xtc_amutex_lock(lr->writer, -1);
	if (XTC_DST_BUG(XTC_DST_BUG_LRLOCK_YIELD_LOCKED))
		__xtc_unsafe_enter();
	lr->writer_owned = 1;
}

/* Release the write side.  A kill that came meanwhile is delivered here,
 * last, and then this does not return. */
static void
__writer_leave(xtc_lrlock_t *lr)
{
	lr->writer_owned = 0;
	if (XTC_DST_BUG(XTC_DST_BUG_LRLOCK_YIELD_LOCKED))
		__xtc_unsafe_leave();
	(void)xtc_amutex_unlock(lr->writer);
	xtc_proc_critical_leave();
	(void)xtc_mask_leave();
}

void *
xtc_lrlock_write_begin(xtc_lrlock_t *lr)
{
	int read_idx;
	if (lr == NULL) return NULL;
	__writer_enter(lr);
	if ((lr->flags & XTC_LRLOCK_COW) || lr->data[1] == NULL) {
		if (__cow_ensure_write_copy(lr) != XTC_OK) {
			__writer_leave(lr);
			return NULL;
		}
	}
	read_idx = (int)atomic_load_explicit(&lr->read_idx, memory_order_acquire);
	return lr->data[1 - read_idx];
}

void
xtc_lrlock_apply_op(xtc_lrlock_t *lr, const void *op, size_t op_size)
{
	op_header_t hdr;
	int read_idx;
	size_t entry;
	if (lr == NULL || !lr->writer_owned || op == NULL || op_size == 0) return;
	if (op_size > UINT32_MAX) return;
	memset(&hdr, 0, sizeof hdr);
	hdr.op_size = (uint32_t)op_size;

	read_idx =
	    (int)atomic_load_explicit(&lr->read_idx, memory_order_relaxed);
	entry = sizeof hdr + XTC_ALIGN(op_size, XTC_MSG_ALIGN);
	if (!lr->oplog_lost && lr->oplog_used + entry > lr->oplog_capacity &&
	    __oplog_grow(lr, entry) != XTC_OK) {
		if (XTC_DST_BUG(XTC_DST_BUG_LRLOCK_OPLOG_DROP))
			return;
		__oplog_lost(lr, lr->data[1 - read_idx]);
	}
	if (!lr->oplog_lost) {
		memcpy(lr->oplog + lr->oplog_used, &hdr, sizeof hdr);
		memcpy(lr->oplog + lr->oplog_used + sizeof hdr, op, op_size);
		lr->oplog_used += entry;
		lr->oplog_count++;
	}

	if (lr->apply_fn != NULL)
		lr->apply_fn(lr->data[1 - read_idx], op, op_size);
}

static void
__publish_common(xtc_lrlock_t *lr, int force_full_sync)
{
	int old_idx, new_idx;

	if (!lr->first_publish_done && !force_full_sync) {
		/* Bring the write copy in sync with the read copy before
		 * the very first swap, so apply_op'd state is replayed on
		 * top of a known-good base.  In force_full_sync mode the
		 * caller is treating the write copy as authoritative, so
		 * we skip this step -- the post-swap sync below will copy
		 * the writer's state to the now-stale buffer. */
		old_idx = (int)atomic_load_explicit(&lr->read_idx,
		    memory_order_relaxed);
		__full_sync(lr, lr->data[1 - old_idx], lr->data[old_idx]);
		if (lr->oplog_used > 0)
			__replay_oplog(lr, lr->data[1 - old_idx]);
	}
	lr->first_publish_done = 1;

	atomic_thread_fence(memory_order_seq_cst);

	old_idx = (int)atomic_load_explicit(&lr->read_idx, memory_order_relaxed);
	new_idx = 1 - old_idx;
	(void)atomic_exchange_explicit(&lr->read_idx, (uint32_t)new_idx,
	    memory_order_acq_rel);
	atomic_thread_fence(memory_order_seq_cst);

	/* Race window: read_idx now points at the new buffer, but a
	 * reader that loaded the old index before the swap is still on
	 * data[old_idx].  __wait_for_readers below must drain those
	 * readers before this buffer is reused.  A test can pause the
	 * writer here, start a reader on the old buffer, then release
	 * and assert the drain waited. */
	XTC_INJECTION_POINT("lrlock.publish.post_swap");

	__snapshot_epochs(lr);
	__wait_for_readers(lr);

	/* Bring the now-stale copy up to date.  An op the oplog could not
	 * hold is only in the new copy, so copy all of it then. */
	if (lr->oplog_lost) {
		__full_sync(lr, lr->data[old_idx], lr->data[new_idx]);
	} else if (force_full_sync) {
		__full_sync(lr, lr->data[old_idx], lr->data[new_idx]);
	} else if (lr->oplog_used > 0) {
		/* Hybrid: replay if oplog small, else full sync. */
		if ((size_t)lr->oplog_count * 256 <= lr->data_size) {
			__replay_oplog(lr, lr->data[old_idx]);
		} else if (lr->sync_fn != NULL) {
			lr->sync_fn(lr->data[old_idx], lr->data[new_idx],
			    lr->data_size);
		} else {
			__replay_oplog(lr, lr->data[old_idx]);
		}
	}

	lr->oplog_used  = 0;
	lr->oplog_count = 0;
	lr->oplog_lost = 0;

	/* COW: hint to the OS that the now-stale copy can be freed.
	 * Next write_begin will memcpy from the (current) read copy,
	 * so any reclaim is safe. */
	if (lr->flags & XTC_LRLOCK_COW) {
#if defined(MADV_FREE)
		(void)madvise(lr->data[old_idx], lr->data_alloc[old_idx],
		    MADV_FREE);
#elif defined(MADV_DONTNEED)
		(void)madvise(lr->data[old_idx], lr->data_alloc[old_idx],
		    MADV_DONTNEED);
#endif
	}
}

void
xtc_lrlock_publish(xtc_lrlock_t *lr)
{
	if (lr == NULL || !lr->writer_owned) return;
	__publish_common(lr, 0);
}

void
xtc_lrlock_publish_full_sync(xtc_lrlock_t *lr)
{
	if (lr == NULL || !lr->writer_owned) return;
	__publish_common(lr, 1);
}

void
xtc_lrlock_write_end(xtc_lrlock_t *lr)
{
	if (lr == NULL || !lr->writer_owned) return;
	__writer_leave(lr);
}

const void *
xtc_lrlock_read_data(xtc_lrlock_t *lr)
{
	int idx;
	if (lr == NULL) return NULL;
	idx = (int)atomic_load_explicit(&lr->read_idx, memory_order_acquire);
	return lr->data[idx];
}

void *
xtc_lrlock_write_data(xtc_lrlock_t *lr)
{
	int idx;
	if (lr == NULL) return NULL;
	idx = (int)atomic_load_explicit(&lr->read_idx, memory_order_acquire);
	return lr->data[1 - idx];
}

void
xtc_lrlock_mark_ready(xtc_lrlock_t *lr)
{
	if (lr == NULL) return;
	lr->first_publish_done = 1;
}
