/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_lrlock.h
 *	Left-Right concurrency primitive: wait-free reads, single-writer
 *	with cooperative replay -- see Pedro Ramalhete &
 *	Andreia Correia, "Left-Right: A Concurrency Control Technique
 *	with Wait-Free Population Oblivious Reads" (2014).
 *
 *	Two copies of the protected data live side-by-side.  An atomic
 *	read_idx says which is currently the "read" copy.
 *
 *	Reader path (wait-free):
 *	  1. set bit[me] in active_readers_mask          (fetch_or)
 *	  2. epochs[me].epoch += 1                       (becomes odd)
 *	  3. SeqCst fence
 *	  4. idx = atomic_read(read_idx)
 *	  5. read data[idx]
 *	  6. epochs[me].epoch += 1                       (becomes even)
 *	  7. clear bit[me]
 *
 *	Writer path:
 *	  - acquire writer mutex
 *	  - mutate data[1 - read_idx] either directly or via apply_op
 *	  - publish:
 *	      atomic_exchange(read_idx, 1 - read_idx)
 *	      SeqCst fence
 *	      snapshot epochs (skipping bits=0 in the active mask)
 *	      wait until each snapshotted reader has advanced
 *	      hybrid sync the now-stale copy:
 *	        if oplog_count*256 <= data_size: replay oplog
 *	        else:                            full sync
 *	  - release writer mutex
 *
 *	Trade-offs vs an RCU pointer:
 *	  + No allocation in the publish path (the two copies are
 *	    pre-allocated).
 *	  + Deterministic reclamation (a single pointer swap).
 *	  + Cache-locality preserved across mutations.
 *	  - Two copies of the data; ~2x memory by default.
 *	  - Writes are slower (applied twice; replay must be
 *	    deterministic).
 *	  - Single writer.
 *
 *	xtc-specific extensions:
 *	  - XTC_LRLOCK_COW: lazy second-copy allocation + MADV_FREE
 *	    after publish.  Idle steady state ~= 1x memory; first write
 *	    after idle pays an mmap+memcpy.
 */

/*
 * The algorithm above is that of src/backend/storage/lmgr/lrlock.c in a patch
 * to PostgreSQL by the author of this file.  That file's notice:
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

#ifndef XTC_LRLOCK_H
#define XTC_LRLOCK_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_lrlock xtc_lrlock_t;

/* Apply a single operation to one copy.  Must be deterministic.  A
 * replayed op comes from the lock's log, aligned for any fundamental type
 * on a 64-bit target (2.8): a typed read from `op` is safe whenever the
 * caller's own op pointer was aligned for it.  Through 2.7 a replayed op
 * sat at 4 (mod 8). */
typedef void (*xtc_lrlock_apply_fn)(void *data, const void *op, size_t op_size);

/* Synchronize destination from source -- used during first publish
 * and during full-sync publishes.  Optional: a lock without one copies
 * with memcpy.  xtc_lrlock_publish replays the ops apply_op logged and
 * copies nothing else, so a writer that changes the data directly
 * publishes with xtc_lrlock_publish_full_sync. */
typedef void (*xtc_lrlock_sync_fn)(void *dst, const void *src, size_t data_size);

/* Flags for xtc_lrlock_create_ex(). */
#define XTC_LRLOCK_COW            (1u << 0)   /* lazy data[1], MADV_FREE after publish */

typedef struct xtc_lrlock_opts {
	const char           *name;
	size_t                data_size;
	xtc_lrlock_apply_fn   apply_fn;
	xtc_lrlock_sync_fn    sync_fn;
	int                   max_readers;     /* slot count; 0 -> 64 default */
	size_t                oplog_capacity;  /* initial oplog bytes; 0 -> 4096 */
	unsigned              flags;
} xtc_lrlock_opts_t;

/*
 * PUBLIC: int   xtc_lrlock_create __P((size_t, xtc_lrlock_apply_fn, xtc_lrlock_sync_fn, const char *, xtc_lrlock_t **));
 * PUBLIC: int   xtc_lrlock_create_ex __P((const xtc_lrlock_opts_t *, xtc_lrlock_t **));
 * PUBLIC: void  xtc_lrlock_destroy __P((xtc_lrlock_t *));
 *
 * PUBLIC: const void *xtc_lrlock_read_begin __P((xtc_lrlock_t *));
 * PUBLIC: void        xtc_lrlock_read_end __P((xtc_lrlock_t *));
 *
 * PUBLIC: void *xtc_lrlock_write_begin __P((xtc_lrlock_t *));
 * PUBLIC: void  xtc_lrlock_apply_op __P((xtc_lrlock_t *, const void *, size_t));
 * PUBLIC: void  xtc_lrlock_publish __P((xtc_lrlock_t *));
 * PUBLIC: void  xtc_lrlock_publish_full_sync __P((xtc_lrlock_t *));
 * PUBLIC: void  xtc_lrlock_write_end __P((xtc_lrlock_t *));
 *
 * PUBLIC: const void *xtc_lrlock_read_data __P((xtc_lrlock_t *));
 * PUBLIC: void       *xtc_lrlock_write_data __P((xtc_lrlock_t *));
 * PUBLIC: void        xtc_lrlock_mark_ready __P((xtc_lrlock_t *));
 */

/* Convenience wrapper: max_readers=64, oplog_capacity=4096, no flags.
 *
 * @context ANY
 */
XTC_API int   xtc_lrlock_create(size_t data_size,
                                xtc_lrlock_apply_fn apply_fn,
                                xtc_lrlock_sync_fn  sync_fn,
                                const char *name,
                                xtc_lrlock_t **out);

/* The create that takes opts.  The lock layer is frozen, so the name
 * stays until 3.0 makes it xtc_lrlock_create (docs/deprecations.md).
 *
 * @context ANY
 */
XTC_API int   xtc_lrlock_create_ex(const xtc_lrlock_opts_t *opts,
                                   xtc_lrlock_t **out);

/* @context ANY */
XTC_API void  xtc_lrlock_destroy(xtc_lrlock_t *lr);

/* ---- reader (wait-free) ----
 *
 * read_begin returns the read-side data snapshot for the calling
 * thread, registering a reader slot on first use.  Reader slots are a
 * fixed per-lock pool (max_readers, default 64; a global cap of 4096
 * slots backs the registry).  If the pool is exhausted -- more distinct
 * reader threads than slots -- read_begin returns NULL; the caller must
 * treat NULL as "retry later" (a thread that cannot get a slot should
 * back off, not dereference).  In practice size max_readers to the
 * expected concurrent-reader-thread count.
 *
 * @context ANY
 */
XTC_API const void *xtc_lrlock_read_begin(xtc_lrlock_t *lr);
XTC_API void        xtc_lrlock_read_end(xtc_lrlock_t *lr);

/* ---- writer (mutex-serialized) ----
 *
 * On a fiber write_begin parks while another writer is in, and publish
 * yields while readers are.  From write_begin to write_end a proc is in a
 * critical section (a fault is not contained), and a kill of it is
 * deferred; write_end delivers one that came while the writer waited, and
 * then does not return.  The proc that began must be the one that ends.
 *
 * @context FIBER
 * @context ANY xtc_lrlock_apply_op
 */
XTC_API void *xtc_lrlock_write_begin(xtc_lrlock_t *lr);
XTC_API void  xtc_lrlock_apply_op(xtc_lrlock_t *lr, const void *op, size_t op_size);
XTC_API void  xtc_lrlock_publish(xtc_lrlock_t *lr);

/* Like publish, but unconditionally full-syncs (use when the writer
 * mutated data directly, bypassing apply_op).
 *
 * @context FIBER
 */
XTC_API void  xtc_lrlock_publish_full_sync(xtc_lrlock_t *lr);

/* @context ANY */
XTC_API void  xtc_lrlock_write_end(xtc_lrlock_t *lr);

/* Direct accessors (only safe during writer ownership).
 *
 * @context ANY
 */
XTC_API const void *xtc_lrlock_read_data(xtc_lrlock_t *lr);
XTC_API void       *xtc_lrlock_write_data(xtc_lrlock_t *lr);

/* Tell the lock both copies are pre-initialized to the same state.
 * Skips the first-publish full-sync.
 *
 * @context ANY
 */
XTC_API void  xtc_lrlock_mark_ready(xtc_lrlock_t *lr);

/* ---- fiber-aware (async) left-right lock ------------------------------
 *
 * xtc_alrlock_* is the same left-right lock, named to make the
 * fiber-awareness explicit at the call site.  Reads are wait-free and
 * never block, so there is nothing to make async on the read side; the
 * ONE place a left-right lock waits is the WRITER's publish, which must
 * wait for in-flight readers to advance past the version swap.  When the
 * writer runs inside a fiber (on an xtc loop), that wait yields the
 * FIBER back to its loop instead of spinning the OS thread -- so the
 * reader fibers get to run and the loop keeps serving other work.
 *
 * This behavior is automatic in xtc_lrlock_publish already; the
 * xtc_alrlock_* names exist so a consumer building on fibers can express
 * intent ("I want the fiber-aware left-right lock") and read back the
 * guarantee.  They are exact aliases -- an object created with either
 * create function works with either family's calls.
 *
 * PUBLIC: int   xtc_alrlock_create __P((size_t, xtc_lrlock_apply_fn, xtc_lrlock_sync_fn, const char *, xtc_lrlock_t **));
 * PUBLIC: int   xtc_alrlock_create_ex __P((const xtc_lrlock_opts_t *, xtc_lrlock_t **));
 *
 * @context ANY
 */
XTC_API int   xtc_alrlock_create(size_t data_size,
                                 xtc_lrlock_apply_fn apply_fn,
                                 xtc_lrlock_sync_fn  sync_fn,
                                 const char *name,
                                 xtc_lrlock_t **out);
XTC_API int   xtc_alrlock_create_ex(const xtc_lrlock_opts_t *opts,
                                    xtc_lrlock_t **out);

#ifdef __cplusplus
}
#endif

#endif /* XTC_LRLOCK_H */
