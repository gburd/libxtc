/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m11/test_slab.c -- verifies M11.5 xtc_slab.
 */

/*
 * Expose MAP_ANONYMOUS (a BSD/SVID extension) from <sys/mman.h> under
 * strict -std=c11: glibc gates it behind _DEFAULT_SOURCE, which the
 * ISO C dialect does not set on its own.  Without this the test fails
 * to COMPILE on a stock glibc toolchain (e.g. Debian), which is what
 * the container-based CI runners use.  Must precede every include.
 */
#ifndef _DEFAULT_SOURCE
#  define _DEFAULT_SOURCE 1
#endif

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
/* No mmap on Windows: back MAP_ANONYMOUS with a zero-filled,
 * page-aligned block, matching mmap(MAP_ANONYMOUS)'s contract.  The slab
 * shm-create path detects a fresh region by its zeroed header, so a
 * plain (uninitialized) malloc here made a reused heap block look like
 * a stale slab and create returned XTC_E_VERSION -- caught by
 * shm_reclaim_single_process on the real Windows host.  And it refuses
 * a base off the slot alignment, which a calloc'd block can be. */
#  include <malloc.h>
#  include <string.h>
static void *
win_mmap_anon(size_t sz)
{
	void *p = _aligned_malloc(sz, 4096);

	if (p != NULL)
		memset(p, 0, sz);
	return p;
}
#  define MAP_FAILED ((void *)-1)
#  define PROT_READ 0
#  define PROT_WRITE 0
#  define MAP_PRIVATE   0
#  define MAP_ANONYMOUS 0
#  define mmap(addr, sz, prot, flags, fd, off) \
     ((void)(addr),(void)(prot),(void)(flags),(void)(fd),(void)(off), \
      win_mmap_anon(sz))
#  define munmap(p, sz)  ((void)(sz), _aligned_free(p), 0)
#else
#  include <sched.h>
#  include <sys/mman.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_slab.h"
#include "xtc_mem.h"        /* /placed: whether the kernel places a node */
#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_depth (internal) */

#ifndef __has_feature
#  define __has_feature(x) 0     /* gcc: sanitizers via __SANITIZE_* */
#endif

/* ----- Basic alloc/free ----------------------------------------- */

/* Overflow guard: obj_size near SIZE_MAX must be rejected, not wrapped
 * into a tiny slot_size (which would hand out overlapping slots).  Also
 * the documented obj_size==0 rejection.  Fails if the guard in
 * xtc_slab_create() is removed. */
static MunitResult
test_reject_bad_obj_size(const MunitParameter p[], void *d)
{
	xtc_slab_t *s = NULL;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	(void)p; (void)d;

	opts.name = "bad"; opts.obj_size = 0;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);

	opts.obj_size = SIZE_MAX;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);

	opts.obj_size = SIZE_MAX - 32;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);

	opts.obj_size = ((size_t)1 << 30) + 1;   /* just past the ceiling */
	opts.flags = XTC_SLAB_REDZONE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);

	/* An align that is not a power of two: the stride is rounded with
	 * a mask, which gave slots at odd offsets. */
	opts.obj_size = 17;
	opts.flags = 0;
	opts.align = 24;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);

	return MUNIT_OK;
}

static MunitResult
test_basic_alloc_free(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *objs[100];
	int i;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)p; (void)d;
	opts.name = "basic"; opts.obj_size = 64;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	for (i = 0; i < 100; i++) {
		objs[i] = xtc_slab_alloc(s);
		munit_assert_not_null(objs[i]);
		memset(objs[i], (uint8_t)i, 64);     /* write through */
	}
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.n_inuse, ==, 100);

	for (i = 0; i < 100; i++)
		xtc_slab_free(s, objs[i]);

	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.n_inuse, ==, 0);

	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- Placed chunks (XTC_SLAB_NODE, XTC_SLAB_HUGE) ------------ */

#if defined(__linux__)
#  include <sys/syscall.h>
/* The node page p is on (move_pages query), -1 when unknown. */
static int
slab_node_of(void *p)
{
	void *pages[1];
	int st[1] = { -1 };

	pages[0] = p;
	if (syscall(SYS_move_pages, 0, 1UL, pages, NULL, st, 0) != 0)
		return -1;
	return st[0];
}
#endif

/*
 * A cache created with XTC_SLAB_NODE takes every chunk from that node:
 * objects from several chunks, written, sit on the node (Linux, read
 * back with move_pages), on every node of the host.  XTC_SLAB_HUGE
 * with a 4 MiB chunk hands out objects from huge-page-aligned chunks.
 * A node the host does not have and a shared-memory cache with a node
 * are refused at create; a zeroed node field without the flag is not
 * read.
 */
static MunitResult
test_placed(const MunitParameter p[], void *d)
{
	xtc_slab_t *s = NULL;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *objs[64];
	void *probe = NULL;
	int node, i, n = xtc_numa_nnodes();
	(void)p; (void)d;

	opts.name = "placed";
	opts.obj_size = 4096;
	opts.chunk_size = 16 * 4096;
	/* A kernel that refuses mbind (a container's seccomp profile)
	 * places no node: xtc_mem(3) says so. */
	if (xtc_mem_map(4096, 0, 0, &probe) == XTC_E_NOSYS)
		n = 0;
	else if (probe != NULL)
		xtc_mem_unmap(probe, 4096);
#if !defined(__linux__) && !defined(_WIN32)
	/* No placement call here: a node number is refused at create. */
	opts.flags = XTC_SLAB_NODE;
	opts.node = 0;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_NOSYS);
	munit_assert_null(s);
	n = 0;
#endif
	for (node = 0; node < n; node++) {
		opts.flags = XTC_SLAB_NODE;
		opts.node = node;
		munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
		for (i = 0; i < 64; i++) {
			objs[i] = xtc_slab_alloc(s);
			munit_assert_not_null(objs[i]);
			memset(objs[i], 0x33, 4096);
		}
#if defined(__linux__)
		for (i = 0; i < 64; i += 7) {
			int got = slab_node_of(objs[i]);
			if (got < 0 && n == 1)
				break;   /* a kernel without NUMA */
			munit_assert_int(got, ==, node);
		}
#endif
		for (i = 0; i < 64; i++)
			xtc_slab_free(s, objs[i]);
		(void)xtc_slab_reap(s);
		xtc_slab_destroy(s);
		s = NULL;
	}

	opts.flags = XTC_SLAB_HUGE;
	opts.chunk_size = (size_t)4 << 20;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	objs[0] = xtc_slab_alloc(s);
	munit_assert_not_null(objs[0]);
#if defined(__linux__)
	munit_assert_size((uintptr_t)objs[0] % ((size_t)2 << 20), ==, 0);
#endif
	xtc_slab_free(s, objs[0]);
	xtc_slab_destroy(s);
	s = NULL;

#if defined(__linux__) || defined(_WIN32)
	opts.flags = XTC_SLAB_NODE;
	opts.node = 4096;
	opts.chunk_size = 16 * 4096;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);
#endif
	opts.node = 0;
	opts.mode = XTC_SLAB_SHARED_MEMORY;
	opts.shm_base = objs;
	opts.shm_size = sizeof objs;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	munit_assert_null(s);
	return MUNIT_OK;
}

/* ----- Magazine fast path is hit ------------------------------- */

static MunitResult
test_magazine_fastpath(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *objs[32];
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	int i;
	(void)p; (void)d;
	opts.name = "mag"; opts.obj_size = 64; opts.magazine_size = 16;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	/* First wave: cold magazine, all slow. */
	for (i = 0; i < 32; i++) objs[i] = xtc_slab_alloc(s);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.alloc_slow, >=, 32);
	munit_assert_uint64(st.alloc_fast, ==, 0);

	/* Free into magazine. */
	for (i = 0; i < 32; i++) xtc_slab_free(s, objs[i]);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.free_fast, >, 0);    /* mag holds 16, rest spill */

	/* Re-alloc: first 16 hit magazine. */
	for (i = 0; i < 16; i++) objs[i] = xtc_slab_alloc(s);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.alloc_fast, >=, 16);

	for (i = 0; i < 16; i++) xtc_slab_free(s, objs[i]);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- Constructor/destructor --------------------------------- */

static int g_ctor_count;
static int g_dtor_count;

static int
my_ctor(void *obj, void *user) {
	(void)user;
	*(int *)obj = 0xdeadbeef;
	xtc_atomic_fetch_add_i32(&g_ctor_count, 1, xtc_mo_seq_cst);
	return XTC_OK;
}
static void
my_dtor(void *obj, void *user) {
	(void)user;
	*(int *)obj = 0;
	xtc_atomic_fetch_add_i32(&g_dtor_count, 1, xtc_mo_seq_cst);
}

static MunitResult
test_ctor_dtor(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *o1, *o2;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_ctor_count, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dtor_count, 0, xtc_mo_seq_cst);
	opts.name = "ctor_dtor"; opts.obj_size = sizeof(int);
	opts.ctor = my_ctor; opts.dtor = my_dtor;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	o1 = xtc_slab_alloc(s); munit_assert_not_null(o1);
	o2 = xtc_slab_alloc(s); munit_assert_not_null(o2);
	munit_assert_int(*(int *)o1, ==, (int)0xdeadbeef);
	munit_assert_int(*(int *)o2, ==, (int)0xdeadbeef);
	munit_assert_int(xtc_atomic_load_i32(&g_ctor_count, xtc_mo_seq_cst), ==,
	    2);

	xtc_slab_free(s, o1);
	xtc_slab_free(s, o2);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    2);
	/*
	 * Destroy must NOT re-run the destructor on objects the caller
	 * already freed.  xtc_slab_free runs the dtor before caching the
	 * slot in the per-thread magazine, and destroy used to drop the
	 * magazine array WITHOUT returning its slots to the chunk free
	 * lists -- so its "not on a free list => still live" scan saw those
	 * slots as live and ran the dtor a SECOND time.  A dtor that closes
	 * an fd or drops a refcount double-released it.  Fails (count 4)
	 * without the magazine drain in xtc_slab_destroy.
	 */
	xtc_slab_destroy(s);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    2);
	return MUNIT_OK;
}

/*
 * A one-WORD slot must not let destroy's live/free marker pass corrupt
 * the chunk free list.  slot_size had a one-pointer floor, but destroy
 * marks each slot by writing its SECOND word -- with obj_size 8 and
 * align 8 that write landed in the NEXT slot's free-list link, so the
 * marker walk mis-classified freed slots as live and ran destructors on
 * garbage: measured 515 dtor calls for 4 objects.  Fails without the
 * two-word slot floor in xtc_slab_create.
 */
static MunitResult
test_word_slot_destroy(const MunitParameter p[], void *d)
{
	static const size_t sizes[] = { 1, 4, 8, 17 };
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *o[4];
	size_t si;
	int i;
	(void)p; (void)d;

	for (si = 0; si < 2 * (sizeof sizes / sizeof sizes[0]); si++) {
		xtc_atomic_store_i32(&g_dtor_count, 0, xtc_mo_seq_cst);
		opts = (xtc_slab_opts_t)XTC_SLAB_OPTS_INIT;
		opts.name = "word_slot";
		opts.obj_size = sizes[si % 4];
		/* 8 is the smallest stride.  A smaller align (the second
		 * pass) is raised to 8: below it the free-list links were
		 * misaligned pointer stores (2.8). */
		opts.align = si < 4 ? 8 : 1;
		opts.chunk_size = 4096;
		opts.dtor = my_dtor;
		munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
		for (i = 0; i < 4; i++) {
			munit_assert_not_null((o[i] = xtc_slab_alloc(s)));
			munit_assert_size((uintptr_t)o[i] % 8, ==, 0);
		}
		for (i = 0; i < 4; i++)
			xtc_slab_free(s, o[i]);
		munit_assert_int(xtc_atomic_load_i32(&g_dtor_count,
		                     xtc_mo_seq_cst),
		    ==, 4);
		/* Destroy must add nothing: everything was already freed. */
		xtc_slab_destroy(s);
		munit_assert_int(xtc_atomic_load_i32(&g_dtor_count,
		                     xtc_mo_seq_cst),
		    ==, 4);
	}
	return MUNIT_OK;
}
/*
 * Same double-destructor defect, exercised through the SLOW free path
 * too (NO_MAGAZINE), which must keep behaving: a freed object's dtor
 * runs exactly once, and a STILL-LIVE object's dtor runs exactly once
 * at destroy.
 */
static MunitResult
test_destroy_dtor_once(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *o[4];
	int i;
	(void)p; (void)d;

	/* Magazine path: free everything, destroy, dtor count stays == n. */
	xtc_atomic_store_i32(&g_dtor_count, 0, xtc_mo_seq_cst);
	opts.name = "dtor_once_mag"; opts.obj_size = sizeof(int);
	opts.dtor = my_dtor;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	for (i = 0; i < 4; i++) {
		o[i] = xtc_slab_alloc(s);
		munit_assert_not_null(o[i]);
	}
	for (i = 0; i < 4; i++)
		xtc_slab_free(s, o[i]);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    4);
	xtc_slab_destroy(s);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    4);

	/* Same with the magazine disabled (slot goes straight back to the
	 * chunk free list): still exactly once each. */
	xtc_atomic_store_i32(&g_dtor_count, 0, xtc_mo_seq_cst);
	opts.name = "dtor_once_nomag";
	opts.flags = XTC_SLAB_NO_MAGAZINE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	for (i = 0; i < 4; i++)
		munit_assert_not_null((o[i] = xtc_slab_alloc(s)));
	for (i = 0; i < 4; i++)
		xtc_slab_free(s, o[i]);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    4);
	xtc_slab_destroy(s);
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    4);

	/* A genuinely LIVE object at destroy time still gets its one dtor
	 * call -- the drain must not suppress that. */
	xtc_atomic_store_i32(&g_dtor_count, 0, xtc_mo_seq_cst);
	opts.name = "dtor_live"; opts.flags = 0;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	munit_assert_not_null((o[0] = xtc_slab_alloc(s)));
	munit_assert_not_null((o[1] = xtc_slab_alloc(s)));
	xtc_slab_free(s, o[0]);            /* one dtor here */
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    1);
	xtc_slab_destroy(s);               /* one dtor for the live o[1] */
	munit_assert_int(xtc_atomic_load_i32(&g_dtor_count, xtc_mo_seq_cst), ==,
	    2);
	return MUNIT_OK;
}

/* ----- OOM_FAIL policy ---------------------------------------- */

static MunitResult
test_oom_fail(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_res_t res;
	xtc_res_caps_t caps = XTC_RES_CAPS_INIT;
	void *o;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)p; (void)d;

	caps.mem_bytes = 64 * 1024;            /* one chunk worth */
	munit_assert_int(xtc_res_init(&res, &caps), ==, XTC_OK);

	opts.name = "oom"; opts.obj_size = 4096;
	opts.chunk_size = 64 * 1024;
	opts.res = &res;
	opts.oom_policy = XTC_SLAB_OOM_FAIL;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	/* First chunk fills budget; objects come out fine. */
	o = xtc_slab_alloc(s);
	munit_assert_not_null(o);
	/* Drain remaining 15 slots in this chunk. */
	{ int i; for (i = 1; i < 16; i++) (void)xtc_slab_alloc(s); }
	/* Next alloc would need a new chunk -> res.acquire fails -> OOM. */
	o = xtc_slab_alloc(s);
	munit_assert_null(o);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.oom_fails, >=, 1);

	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- The cache lock is a preemption-safe hold -------------------
 *
 * A fiber involuntarily preempted while holding a slab's cache lock,
 * and a loop-mate on the same OS thread then taking the slow path of
 * the same slab, deadlock that thread: the holder can only release by
 * being rescheduled on it (test_wal_kill preempt-nokill hung this way,
 * two fibers in xtc_slab_alloc's slow path, the mutex owned by the
 * blocked thread).  The preemption timer declines while the thread's
 * unsafe depth is > 0, so every hold of the cache lock must raise it.
 * Observed from inside the lock: a res high-water alert fires in
 * __chunk_new, which the alloc slow path runs holding the cache lock;
 * the ctor runs after the lock is dropped (the control: depth 0). */
static int g_depth_in_alert = -1, g_depth_in_ctor = -1;

static void
depth_alert(xtc_res_kind_t k, int64_t used, int64_t cap, void *user)
{
	(void)k; (void)used; (void)cap; (void)user;
	g_depth_in_alert = __xtc_unsafe_depth();
}

static int
depth_ctor(void *obj, void *user)
{
	(void)obj; (void)user;
	g_depth_in_ctor = __xtc_unsafe_depth();
	return XTC_OK;
}

static MunitResult
test_lock_hold_preempt_safe(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_res_t res;
	xtc_res_caps_t caps = XTC_RES_CAPS_INIT;
	void *o;
	(void)p; (void)d;

	munit_assert_int(xtc_res_init(&res, &caps), ==, XTC_OK);
	munit_assert_int(xtc_res_set_alert(&res, XTC_RES_MEM_BYTES, 1e-9), ==,
	    XTC_OK);
	munit_assert_int(xtc_res_set_alert_fn(&res, depth_alert, NULL), ==,
	    XTC_OK);
	opts.name = "preempt-safe"; opts.obj_size = 64;
	opts.res = &res;
	opts.flags |= XTC_SLAB_NO_MAGAZINE;   /* every alloc: the slow path */
	opts.ctor = depth_ctor;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	o = xtc_slab_alloc(s);                /* first chunk: alert fires */
	munit_assert_not_null(o);
	munit_assert_int(g_depth_in_alert, >=, 1);   /* lock held: no preempt */
	munit_assert_int(g_depth_in_ctor, ==, 0);    /* lock dropped */
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	xtc_slab_free(s, o);
	(void)xtc_slab_reap(s);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);   /* balanced */
	xtc_slab_destroy(s);
	munit_assert_int(__xtc_unsafe_depth(), ==, 0);
	return MUNIT_OK;
}

/* ----- Reap drops empty chunks --------------------------------- */

static MunitResult
test_reap(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *objs[200];
	int i;
	xtc_slab_stat_t st_before = XTC_SLAB_STAT_INIT;
	xtc_slab_stat_t st_after = XTC_SLAB_STAT_INIT;
	(void)p; (void)d;
	opts.name = "reap"; opts.obj_size = 64;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	for (i = 0; i < 200; i++) objs[i] = xtc_slab_alloc(s);
	for (i = 0; i < 200; i++) xtc_slab_free(s, objs[i]);
	(void)xtc_slab_stat(s, &st_before);

	/* Reap every registered slab (this one included); returns the
	 * total chunks reclaimed across the registry (>= 0). */
	munit_assert_int(xtc_slab_reap_all(), >=, 0);

	(void)xtc_slab_reap(s);

	(void)xtc_slab_stat(s, &st_after);
	munit_assert_uint64(st_after.n_chunks, <=, st_before.n_chunks);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/*
 * A reap of every cache walks the registry, so a cache being destroyed
 * on another thread must be out of it before its chunks are freed.
 * Before, destroy freed the chunks and the lock first and left the
 * registry last, and the walk released the chunks a second time.
 */
static int g_ra_stop;

static void *
ra_reaper(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_ra_stop, xtc_mo_seq_cst))
		(void)xtc_slab_reap_all();
	return NULL;
}

static MunitResult
test_destroy_vs_reap_all(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	pthread_t th;
	void *o;
	int i;
	(void)p; (void)d;
	opts.name = "destroy-vs-reap"; opts.obj_size = 64;
	xtc_atomic_store_i32(&g_ra_stop, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, ra_reaper, NULL), ==, 0);
	for (i = 0; i < 5000; i++) {
		munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
		munit_assert_not_null((o = xtc_slab_alloc(s)));
		xtc_slab_free(s, o);
		xtc_slab_destroy(s);
	}
	xtc_atomic_store_i32(&g_ra_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	return MUNIT_OK;
}

/* ----- Redzone catches overrun -------------------------------- */

static MunitResult
test_redzone(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	uint8_t *o;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)p; (void)d;
	opts.name = "rz"; opts.obj_size = 16; opts.flags = XTC_SLAB_REDZONE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	o = xtc_slab_alloc(s);
	munit_assert_not_null(o);
	/* Write exactly within bounds: fine. */
	memset(o, 'x', 16);
	xtc_slab_free(s, o);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.redzone_violations, ==, 0);

	/* Overwrite beyond bounds (clobbers back redzone). */
	o = xtc_slab_alloc(s);
	memset(o, 'y', 24);            /* 8 bytes past the end */
	xtc_slab_free(s, o);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.redzone_violations, >=, 1);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/*
 * REDZONE must not break the requested object alignment.  The slot base
 * is aligned to opts.align, but the returned object pointer was the slot
 * plus a FIXED 16-byte front guard, so a default 64-byte alignment came
 * back 16 mod 64 -- the over-alignment case AGENTS.md calls out (UBSan
 * alignment trap, and a fault on stricter targets).  Enabling a
 * DIAGNOSTIC must not weaken a guarantee.  Fails without the rz_front
 * round-up in xtc_slab_create.
 */
static MunitResult
test_redzone_alignment(const MunitParameter p[], void *d)
{
	static const size_t aligns[] = { 8, 16, 32, 64, 128, 256 };
	static const size_t sizes[] = { 1, 8, 17, 64, 100 };
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	uint8_t *o[3];
	size_t ai, si;
	int i;
	(void)p; (void)d;

	for (ai = 0; ai < sizeof aligns / sizeof aligns[0]; ai++) {
		for (si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
			opts = (xtc_slab_opts_t)XTC_SLAB_OPTS_INIT;
			opts.name = "rz_align";
			opts.obj_size = sizes[si];
			opts.align = aligns[ai];
			opts.flags = XTC_SLAB_REDZONE;
			munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
			/* Several objects: every one, not just the first, must be
			 * aligned (the slot stride has to stay a multiple too). */
			for (i = 0; i < 3; i++) {
				o[i] = xtc_slab_alloc(s);
				munit_assert_not_null(o[i]);
				munit_assert_size((size_t)((uintptr_t)o[i] %
				    aligns[ai]), ==, 0);
				/* In-bounds write must stay clean. */
				memset(o[i], 'z', sizes[si]);
			}
			for (i = 0; i < 3; i++)
				xtc_slab_free(s, o[i]);
			(void)xtc_slab_stat(s, &st);
			munit_assert_uint64(st.redzone_violations, ==, 0);
			xtc_slab_destroy(s);
		}
	}

	/* The guards still catch an overrun AND an underrun once the front
	 * guard carries alignment padding -- the magic words must sit
	 * immediately before the object, not at the slot base. */
	opts = (xtc_slab_opts_t)XTC_SLAB_OPTS_INIT;
	opts.name = "rz_align_detect"; opts.obj_size = 16; opts.align = 64;
	opts.flags = XTC_SLAB_REDZONE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	o[0] = xtc_slab_alloc(s);
	munit_assert_not_null(o[0]);
	munit_assert_size((size_t)((uintptr_t)o[0] % 64), ==, 0);
	memset(o[0] - 8, 'u', 8);          /* clobber the front magic */
	xtc_slab_free(s, o[0]);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.redzone_violations, >=, 1);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- Audit ring records events ------------------------------ */

static MunitResult
test_audit(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *o;
	(void)p; (void)d;
	opts.name = "audit"; opts.obj_size = 32; opts.flags = XTC_SLAB_AUDIT;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	/* Just exercise the path; audit ring is internal. */
	o = xtc_slab_alloc(s);
	xtc_slab_free(s, o);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- Single-process shm mode + offset/resolve ----------------- */
/*
 * NOTE: This test uses MAP_PRIVATE | MAP_ANONYMOUS, which is NOT actual
 * shared memory.  It only verifies offset/resolve work within a single
 * process.  For real cross-process tests, see test_slab_shm.c.
 */

static MunitResult
test_shm_offset_resolve_single_process(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	size_t shm_size = 1024 * 1024;
	void *shm_base;
	void *obj;
	xtc_slab_off_t off;
	void *resolved;
	(void)p; (void)d;

	shm_base = mmap(NULL, shm_size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munit_assert_not_null(shm_base);

	opts.name = "shm"; opts.obj_size = 128;
	opts.mode = XTC_SLAB_SHARED_MEMORY;
	/* A base off the slot alignment would misalign the header's
	 * atomics and every slot (2.8: refused). */
	opts.shm_base = (char *)shm_base + 4;
	opts.shm_size = shm_size - 4;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_E_INVAL);
	opts.shm_base = shm_base;
	opts.shm_size = shm_size;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	obj = xtc_slab_alloc(s);
	munit_assert_not_null(obj);

	off = xtc_slab_offset(s, obj);
	munit_assert_int64(off, !=, XTC_SLAB_OFF_NONE);

	resolved = xtc_slab_resolve(s, off);
	munit_assert_ptr_equal(resolved, obj);

	xtc_slab_free(s, obj);
	xtc_slab_destroy(s);
	(void)munmap(shm_base, shm_size);
	return MUNIT_OK;
}

/*
 * A process-local offset names its object for the life of the object:
 * the cache growing by new chunks, or reaping an empty one, must not
 * make an offset taken earlier resolve to a different object.
 */
static MunitResult
test_offset_stable_across_growth(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_t *s;
	void *first, *objs[200];
	xtc_slab_off_t off;
	int i;
	(void)p; (void)d;

	opts.name = "offgrow"; opts.obj_size = 256; opts.chunk_size = 4096;
	opts.flags = XTC_SLAB_NO_MAGAZINE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	first = xtc_slab_alloc(s);
	munit_assert_not_null(first);
	off = xtc_slab_offset(s, first);
	munit_assert_int64(off, !=, XTC_SLAB_OFF_NONE);
	munit_assert_ptr_equal(xtc_slab_resolve(s, off), first);

	/* Grow the cache by many chunks. */
	for (i = 0; i < 200; i++) {
		objs[i] = xtc_slab_alloc(s);
		munit_assert_not_null(objs[i]);
	}
	munit_assert_ptr_equal(xtc_slab_resolve(s, off), first);

	/* Empty every chunk but the first object's, and reap them. */
	for (i = 0; i < 200; i++)
		xtc_slab_free(s, objs[i]);
	(void)xtc_slab_reap(s);
	munit_assert_ptr_equal(xtc_slab_resolve(s, off), first);
	munit_assert_int64(xtc_slab_offset(s, first), ==, off);

	xtc_slab_free(s, first);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/* ----- Concurrent alloc/free across threads ------------------- */

#define TC_THREADS 4
#define TC_OPS     5000

static xtc_slab_t *g_slab;

static void *
tc_worker(void *arg)
{
	int i;
	void *objs[16];
	(void)arg;
	for (i = 0; i < TC_OPS; i++) {
		int j = i & 15;
		objs[j] = xtc_slab_alloc(g_slab);
		if (objs[j] == NULL) continue;
		if (j == 15) {
			int k;
			for (k = 0; k < 16; k++)
				xtc_slab_free(g_slab, objs[k]);
		}
	}
	return NULL;
}

static MunitResult
test_concurrent(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	pthread_t th[TC_THREADS];
	int i;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)p; (void)d;
	opts.name = "conc"; opts.obj_size = 96;
	munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);

	for (i = 0; i < TC_THREADS; i++)
		pthread_create(&th[i], NULL, tc_worker, NULL);
	for (i = 0; i < TC_THREADS; i++) pthread_join(th[i], NULL);

	(void)xtc_slab_stat(g_slab, &st);
	/* Total ops did happen. */
	munit_assert_uint64(st.alloc_fast + st.alloc_slow, >, 0);
	xtc_slab_destroy(g_slab);
	return MUNIT_OK;
}

/*
 * A thread that outlives the caches it uses.  Its magazine for a cache
 * that another thread destroyed must not serve the next cache, even one
 * the allocator put at the same address: the slots in it point into
 * unmapped chunks.  The hook gives every cache the same address, so the
 * test does not rest on what malloc reuses.  And the magazines of dead
 * caches must not use up the thread's table: the last of more caches
 * than it has entries is still served from a magazine.
 */
#define SR_ROUNDS 12   /* over slab.c's TLS_MAGS, 8 */
static _Alignas(128) unsigned char g_sr_mem[16384];
static int g_sr_turn;      /* even: main's turn, odd: the worker's */
static int g_sr_foreign;   /* objects outside the cache that gave them */

static void
sr_wait_turn(int t)
{
	while (xtc_atomic_load_i32(&g_sr_turn, xtc_mo_seq_cst) != t)
		(void)xtc_thrd_sleep_ns(20000);
}

static void *
sr_aligned(size_t align, size_t sz)
{
	(void)align;
	munit_assert_size(sz, <=, sizeof g_sr_mem);
	return g_sr_mem;
}

static void
sr_aligned_free(void *p)
{
	munit_assert_ptr_equal(p, g_sr_mem);
}

static void *
sr_worker(void *arg)
{
	void *o[4];
	int r, i;
	(void)arg;
	for (r = 0; r < SR_ROUNDS; r++) {
		sr_wait_turn(2 * r + 1);
		for (i = 0; i < 4; i++) {
			o[i] = xtc_slab_alloc(g_slab);
			if (xtc_slab_offset(g_slab, o[i]) == XTC_SLAB_OFF_NONE)
				g_sr_foreign++;
		}
		for (i = 0; i < 4; i++)
			xtc_slab_free(g_slab, o[i]);
		xtc_slab_free(g_slab, xtc_slab_alloc(g_slab));
		xtc_atomic_store_i32(&g_sr_turn, 2 * r + 2, xtc_mo_seq_cst);
	}
	return NULL;
}

static MunitResult
test_magazine_outlives_cache(const MunitParameter p[], void *d)
{
	struct __os_alloc_hook prev, hook;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	pthread_t th;
	int r;
	(void)p; (void)d;
	opts.name = "outlived"; opts.obj_size = 128;
	g_sr_foreign = 0;
	munit_assert_int(__os_alloc_get_hook(&prev), ==, XTC_OK);
	hook = prev;
	hook.aligned = sr_aligned;
	hook.aligned_free = sr_aligned_free;
	munit_assert_int(__os_alloc_set_hook(&hook), ==, XTC_OK);
	xtc_atomic_store_i32(&g_sr_turn, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, sr_worker, NULL), ==, 0);
	for (r = 0; r < SR_ROUNDS; r++) {
		munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
		xtc_atomic_store_i32(&g_sr_turn, 2 * r + 1, xtc_mo_seq_cst);
		sr_wait_turn(2 * r + 2);
		munit_assert_int(g_sr_foreign, ==, 0);
		(void)xtc_slab_stat(g_slab, &st);
		munit_assert_uint64(st.alloc_fast, ==, 1);
		xtc_slab_destroy(g_slab);
	}
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(__os_alloc_set_hook(&prev), ==, XTC_OK);
	return MUNIT_OK;
}

/*
 * Destroy runs the destructor on the objects still allocated and on no
 * others: not on one that sits free in the magazine of another live
 * thread, and not on a slot whose constructor refused.  The destructor
 * sees the object as the program left it; destroy used to clear the
 * second word of every slot first.
 */
struct ld_obj {
	void *tag;
	void *second;
};
static int g_ld_live, g_ld_bad, g_ld_refuse;

static int
ld_ctor(void *obj, void *user)
{
	(void)obj; (void)user;
	return g_ld_refuse ? XTC_E_INVAL : XTC_OK;
}

static void
ld_dtor(void *obj, void *user)
{
	struct ld_obj *o = obj;
	(void)user;
	if (o->tag == &g_ld_live && o->second == &g_ld_bad)
		g_ld_live++;
	else
		g_ld_bad++;
	o->tag = o->second = NULL;
}

static void *
ld_worker(void *arg)
{
	struct ld_obj *o;
	(void)arg;
	o = xtc_slab_alloc(g_slab);
	o->tag = &g_ld_live;
	o->second = &g_ld_bad;
	xtc_slab_free(g_slab, o);
	xtc_atomic_store_i32(&g_sr_turn, 1, xtc_mo_seq_cst);
	sr_wait_turn(2);           /* alive while main destroys the cache */
	return NULL;
}

static MunitResult
test_destroy_live_objects(const MunitParameter p[], void *d)
{
	static const size_t aligns[] = { 8, 64 };
	static const unsigned flags[] = { 0, XTC_SLAB_REDZONE,
		XTC_SLAB_NO_MAGAZINE };
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	struct ld_obj *o;
	pthread_t th;
	int i;
	(void)p; (void)d;
	opts.name = "live-objects"; opts.obj_size = sizeof *o;
	opts.ctor = ld_ctor; opts.dtor = ld_dtor;
	for (i = 0; i < 6; i++) {
		opts.align = aligns[i % 2];
		opts.flags = flags[i / 2];
		g_ld_live = g_ld_bad = g_ld_refuse = 0;
		xtc_atomic_store_i32(&g_sr_turn, 0, xtc_mo_seq_cst);
		munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
		munit_assert_int(pthread_create(&th, NULL, ld_worker, NULL), ==,
		    0);
		sr_wait_turn(1);
		munit_assert_int(g_ld_live, ==, 1);      /* the worker's free */
		g_ld_refuse = 1;
		munit_assert_null(xtc_slab_alloc(g_slab));
		g_ld_refuse = 0;
		munit_assert_not_null((o = xtc_slab_alloc(g_slab)));
		o->tag = &g_ld_live;
		o->second = &g_ld_bad;
		xtc_slab_destroy(g_slab);
		munit_assert_int(g_ld_live, ==, 2);      /* and the live one */
		munit_assert_int(g_ld_bad, ==, 0);
		xtc_atomic_store_i32(&g_sr_turn, 2, xtc_mo_seq_cst);
		munit_assert_int(pthread_join(th, NULL), ==, 0);
	}
	return MUNIT_OK;
}

/*
 * A thread that exits gives the slots in its magazines back, so a reap
 * can release every chunk once nothing is in use.  So does an object
 * that a key destructor of the program's own frees after libxtc's has
 * emptied the magazines (libxtc's key is the older one, which glibc
 * runs first), and one it frees in each later round of destructors, by
 * when the thread's magazine table is gone.  macOS still has the table in
 * the second round only, and Windows runs each destructor once.  The
 * fourth round is the last, so a table made in it would never be freed;
 * ThreadSanitizer's own runtime faults on a lock taken there.
 */
#if defined(_WIN32)
#  define TE_LATE 0
#elif defined(__APPLE__)
#  define TE_LATE 1
#elif defined(__SANITIZE_THREAD__) || __has_feature(thread_sanitizer)
#  define TE_LATE 3
#else
#  define TE_LATE 4
#endif
static pthread_key_t g_te_key;

static void
te_free_late(void *o)
{
	int left = *(int *)o;

	xtc_slab_free(g_slab, o);
	if (left > 1 && (o = xtc_slab_alloc(g_slab)) != NULL) {
		*(int *)o = left - 1;
		(void)pthread_setspecific(g_te_key, o);
	}
}

static void *
te_worker(void *arg)
{
	void *o[16];
	int i;
	(void)arg;
	for (i = 0; i < 16; i++)
		o[i] = xtc_slab_alloc(g_slab);
	for (i = TE_LATE > 0; i < 16; i++)
		xtc_slab_free(g_slab, o[i]);
	if (TE_LATE > 0) {
		*(int *)o[0] = TE_LATE;
		(void)pthread_setspecific(g_te_key, o[0]);
	}
	return NULL;
}

static MunitResult
test_thread_exit_returns_slots(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	pthread_t th;
	int i;
	(void)p; (void)d;
	opts.name = "thread-exit"; opts.obj_size = 1024;
	munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
	xtc_slab_free(g_slab, xtc_slab_alloc(g_slab));
	munit_assert_int(pthread_key_create(&g_te_key, te_free_late), ==, 0);
	for (i = 0; i < 50; i++) {
		munit_assert_int(pthread_create(&th, NULL, te_worker, NULL), ==,
		    0);
		munit_assert_int(pthread_join(th, NULL), ==, 0);
	}
	(void)xtc_slab_reap(g_slab);
	(void)xtc_slab_stat(g_slab, &st);
	munit_assert_uint64(st.n_inuse, ==, 0);
	munit_assert_uint64(st.n_free, ==, 0);
	munit_assert_uint64(st.n_chunks, ==, 0);
	(void)pthread_key_delete(g_te_key);
	xtc_slab_destroy(g_slab);
	return MUNIT_OK;
}

/*
 * Threads that exit while the cache they used is destroyed.  The exit
 * gives slots back to the cache, so the two must not overlap, in either
 * order.  The rounds differ in how long each side waits first.  They end
 * after half a second: a busy host makes each one slow.
 */
#define XD_ROUNDS 600
static int g_xd_here;

static void
xd_meet(void)
{
	(void)xtc_atomic_fetch_add_i32(&g_xd_here, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_xd_here, xtc_mo_seq_cst) < 5)
		(void)sched_yield();
}

static void *
xd_worker(void *arg)
{
	void *o[8];
	volatile int spin;
	int i;
	for (i = 0; i < 8; i++)
		o[i] = xtc_slab_alloc(g_slab);
	for (i = 0; i < 8; i++)
		xtc_slab_free(g_slab, o[i]);
	xd_meet();
	for (spin = 0; spin < (int)(intptr_t)arg; spin++)
		;
	return NULL;
}

static MunitResult
test_exit_vs_destroy(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	pthread_t th[4];
	volatile int spin;
	int64_t end = xtc_clock_mono() + 500 * 1000 * 1000;
	int i, r;
	(void)p; (void)d;
	opts.name = "exit-vs-destroy"; opts.obj_size = 64;
	for (r = 0; r < XD_ROUNDS && xtc_clock_mono() < end; r++) {
		xtc_atomic_store_i32(&g_xd_here, 0, xtc_mo_seq_cst);
		munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
		for (i = 0; i < 4; i++)
			munit_assert_int(pthread_create(&th[i], NULL, xd_worker,
			    (void *)(intptr_t)(r * (i + 1) % 40 * 100)), ==, 0);
		xd_meet();
		for (spin = 0; spin < r % 41 * 100; spin++)
			;
		xtc_slab_destroy(g_slab);
		for (i = 0; i < 4; i++)
			munit_assert_int(pthread_join(th[i], NULL), ==, 0);
	}
	return MUNIT_OK;
}

/*
 * A full table gives up the entries of destroyed caches and no others: the
 * seven live caches still serve the worker from its magazines, and the
 * ninth, which found the table full before, has the entry of the eighth.
 * In a fork child the caches it inherited are not in its list of live
 * ones, and keep their entries all the same.
 */
#define KE_N 8                 /* slab.c's TLS_MAGS */
static xtc_slab_t *g_ke[KE_N + 1];

static int
ke_fast(int i)
{
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)xtc_slab_stat(g_ke[i], &st);
	return (int)st.alloc_fast;
}

static void *
ke_worker(void *arg)
{
	int i, r;
	(void)arg;
	for (i = 0; i <= KE_N; i++)
		xtc_slab_free(g_ke[i], xtc_slab_alloc(g_ke[i]));
	xtc_atomic_store_i32(&g_sr_turn, 1, xtc_mo_seq_cst);
	sr_wait_turn(2);
	/* The ninth first: it is the one that makes the sweep happen. */
	for (r = 0; r < 2; r++)
		xtc_slab_free(g_ke[KE_N], xtc_slab_alloc(g_ke[KE_N]));
	for (i = 1; i < KE_N; i++)
		xtc_slab_free(g_ke[i], xtc_slab_alloc(g_ke[i]));
	return NULL;
}

static MunitResult
test_sweep_keeps_live(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	pthread_t th;
	int i;
	(void)p; (void)d;
	opts.name = "sweep"; opts.obj_size = 64;
	for (i = 0; i <= KE_N; i++)
		munit_assert_int(xtc_slab_create(&opts, &g_ke[i]), ==, XTC_OK);
	xtc_atomic_store_i32(&g_sr_turn, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, ke_worker, NULL), ==, 0);
	sr_wait_turn(1);
	xtc_slab_destroy(g_ke[0]);
	xtc_atomic_store_i32(&g_sr_turn, 2, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	for (i = 1; i <= KE_N; i++) {
		munit_assert_int(ke_fast(i), ==, 1);
		xtc_slab_destroy(g_ke[i]);
	}
	return MUNIT_OK;
}

#if !defined(_WIN32)
static MunitResult
test_sweep_keeps_inherited(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_t *s;
	pid_t pid;
	int i, st, bad = 0;
	(void)p; (void)d;
	opts.name = "sweep-fork"; opts.obj_size = 64;
	for (i = 0; i < KE_N; i++) {
		munit_assert_int(xtc_slab_create(&opts, &g_ke[i]), ==, XTC_OK);
		xtc_slab_free(g_ke[i], xtc_slab_alloc(g_ke[i]));
	}
	munit_assert_int((int)(pid = fork()), >=, 0);
	if (pid == 0) {
		if (xtc_slab_create(&opts, &s) != XTC_OK)
			_exit(99);
		xtc_slab_destroy(s);         /* so that a full table is swept */
		if (xtc_slab_create(&opts, &s) != XTC_OK)
			_exit(99);
		xtc_slab_free(s, xtc_slab_alloc(s));
		for (i = 0; i < KE_N; i++) {
			xtc_slab_free(g_ke[i], xtc_slab_alloc(g_ke[i]));
			bad += ke_fast(i) != 1;
		}
		_exit(bad);
	}
	munit_assert_int((int)waitpid(pid, &st, 0), ==, (int)pid);
	munit_assert_int(st, ==, 0);
	for (i = 0; i < KE_N; i++)
		xtc_slab_destroy(g_ke[i]);
	return MUNIT_OK;
}

/*
 * A fork while another thread holds the lock of the list of caches, which
 * a reap of every cache does for its whole walk.  The child has no such
 * thread, and creating a cache, a thread's exit, and a destroy each take
 * that lock there.  A child that waits for it is killed by its alarm.
 */
static void *
fk_user(void *arg)
{
	xtc_slab_free(arg, xtc_slab_alloc(arg));
	return NULL;
}

static MunitResult
test_fork_while_reaping(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_t *s[100], *c;
	pthread_t th;
	pid_t pid;
	int i, st;
	(void)p; (void)d;
	/* ThreadSanitizer allows no new thread after such a fork, and
	 * AddressSanitizer may leave its allocator's lock held in the child. */
#if defined(__SANITIZE_THREAD__) || __has_feature(thread_sanitizer) || \
    defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
	return MUNIT_SKIP;
#endif
	opts.name = "fork-reaping"; opts.obj_size = 64;
	for (i = 0; i < 100; i++)
		munit_assert_int(xtc_slab_create(&opts, &s[i]), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_stop, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, ra_reaper, NULL), ==, 0);
	for (i = 0; i < 20; i++) {
		(void)xtc_thrd_sleep_ns(200000);
		munit_assert_int((int)(pid = fork()), >=, 0);
		if (pid == 0) {
			(void)alarm(10);
			if (xtc_slab_create(&opts, &c) != XTC_OK ||
			    pthread_create(&th, NULL, fk_user, c) != 0 ||
			    pthread_join(th, NULL) != 0)
				_exit(1);
			xtc_slab_destroy(c);
			_exit(0);
		}
		munit_assert_int((int)waitpid(pid, &st, 0), ==, (int)pid);
		munit_assert_int(st, ==, 0);
	}
	xtc_atomic_store_i32(&g_ra_stop, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	for (i = 0; i < 100; i++)
		xtc_slab_destroy(s[i]);
	return MUNIT_OK;
}
#endif

/* ----- Magazine fast path vs involuntary preemption ---------- */

/*
 * The magazine is per THREAD, not per fiber.  An involuntary preemption
 * between the magazine pop and its completion hands the thread to
 * another fiber that pops from the same magazine: one slot, two owners
 * (seen as a corrupted free list, a SEGV in __pop_slot_locked, and an
 * underflowed mailbox counter under test_wal_kill preempt -- every
 * message envelope is a slab object).  The "slab.magazine_window"
 * injection point fires inside the window; its callback raises the REAL
 * preemption signal on the fiber's own thread, so the handler takes the
 * decision a timer tick there would.  Control: the same raise from
 * plain fiber code does preempt (the peer runs before raise returns),
 * so a declined raise inside the window is not vacuous.  Skipped where
 * the involuntary redirect is not implemented and under sanitizers.
 */
#include <signal.h>
#include "xtc_exec.h"
#include "xtc.h"
#include "xtc_preempt_involuntary.h"   /* XTC_PREEMPTIBLE */
/* No preemption signal on Windows (the preemption tests skip there).
 * The tick must land in preemptible code: the safe-point check declines a
 * tick whose PC is in libc (raise) or libxtc, and this binary links
 * libxtc.a, so only XTC_PREEMPTIBLE code is preemptible.  So on Linux
 * x86-64 and aarch64 it is a raw tgkill from inline asm in a marked
 * function; the signal is delivered on the syscall's return, at its next
 * instruction. */
#if defined(__linux__) && defined(__x86_64__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <sys/syscall.h>
#include <unistd.h>
XTC_PREEMPTIBLE static void
preempt_tick_raw(void)
{
	long pid = getpid(), tid = syscall(SYS_gettid), rc;
	__asm__ volatile("syscall" : "=a"(rc)
	    : "0"(234L), "D"(pid), "S"(tid), "d"((long)SIGVTALRM)
	    : "rcx", "r11", "memory");
	(void)rc;
}
#define PREEMPT_TICK() preempt_tick_raw()
#elif defined(__linux__) && defined(__aarch64__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <sys/syscall.h>
#include <unistd.h>
XTC_PREEMPTIBLE static void
preempt_tick_raw(void)
{
	long pid = getpid(), tid = syscall(SYS_gettid);
	/* Load the register variables only after the calls: a call may
	 * clobber them. */
	register long x0 __asm__("x0") = pid;
	register long x1 __asm__("x1") = tid;
	register long x2 __asm__("x2") = SIGVTALRM;
	register long x8 __asm__("x8") = 131;   /* __NR_tgkill */
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8)
	    : "memory");
}
#define PREEMPT_TICK() preempt_tick_raw()
#elif defined(SIGVTALRM)
#define PREEMPT_TICK() ((void)raise(SIGVTALRM))
#else
#define PREEMPT_TICK() ((void)0)
#endif
#include "xtc_inject.h"
#include "xtc_preempt.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"

static long g_mp_peer_runs;
static int g_mp_arm, g_mp_hits, g_mp_stop;
static int g_mp_ctrl_preempted, g_mp_win_preempted;
static void       *g_mp_obj;

static void
mp_raise_in_window(const char *name, void *user)
{
	long before;
	(void)name; (void)user;
	if (!xtc_atomic_exchange_i32(&g_mp_arm, 0, xtc_mo_seq_cst))
		return;
	xtc_atomic_fetch_add_i32(&g_mp_hits, 1, xtc_mo_seq_cst);
	before = xtc_atomic_load_long(&g_mp_peer_runs, xtc_mo_seq_cst);
	PREEMPT_TICK();              /* a preemption tick, here */
	if (xtc_atomic_load_long(&g_mp_peer_runs, xtc_mo_seq_cst) != before)
		xtc_atomic_store_i32(&g_mp_win_preempted, 1, xtc_mo_seq_cst);
}

static void
mp_peer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_mp_stop, xtc_mo_seq_cst)) {
		xtc_atomic_fetch_add_long(&g_mp_peer_runs, 1, xtc_mo_seq_cst);
		xtc_yield();
	}
}

static void
mp_owner(void *arg)
{
	long before;
	void *o;
	(void)arg;
	xtc_yield();                          /* let the peer start */
	before = xtc_atomic_load_long(&g_mp_peer_runs, xtc_mo_seq_cst);
	PREEMPT_TICK();               /* control: plain fiber code */
	if (xtc_atomic_load_long(&g_mp_peer_runs, xtc_mo_seq_cst) != before)
		xtc_atomic_store_i32(&g_mp_ctrl_preempted, 1, xtc_mo_seq_cst);
	o = xtc_slab_alloc(g_slab);           /* fill this thread's magazine */
	xtc_slab_free(g_slab, o);
	xtc_atomic_store_i32(&g_mp_arm, 1, xtc_mo_seq_cst);
	g_mp_obj = xtc_slab_alloc(g_slab);    /* magazine hit: the window */
	xtc_slab_free(g_slab, g_mp_obj);
	xtc_atomic_store_i32(&g_mp_stop, 1, xtc_mo_seq_cst);
}

static MunitResult
test_magazine_preempt(const MunitParameter p[], void *d)
{
	extern int __xtc_coro_preempt_effective(void);
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_exec_t *e = NULL;
	xtc_loop_t *l;
	(void)p; (void)d;
	if (!xtc_preempt_supported() || !__xtc_coro_preempt_effective())
		return MUNIT_SKIP;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;   /* see test/m14/test_preempt_p2.c */
#endif
	opts.name = "mag-preempt"; opts.obj_size = 64;
	munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
	xtc_atomic_store_long(&g_mp_peer_runs, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mp_arm, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mp_hits, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mp_stop, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mp_ctrl_preempted, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mp_win_preempted, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_inject_attach("slab.magazine_window",
	    mp_raise_in_window, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &e), ==, XTC_OK);
	l = xtc_exec_loop(e, 0);
	/* Arms the handler + unblocks the signal on the worker; the 10 s
	 * CPU-time interval never elapses, so every tick is our raise. */
	munit_assert_int(xtc_exec_set_preempt(e, 10LL * 1000 * 1000 * 1000),
	    ==, XTC_OK);
	xtc_runtime_set_preempt_involuntary(1);
	munit_assert_int(xtc_runtime_get_preempt_involuntary(), ==, 1);
	munit_assert_int(xtc_proc_spawn(l, mp_owner, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, mp_peer, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);
	xtc_runtime_set_preempt_involuntary(0);
	munit_assert_int(xtc_runtime_get_preempt_involuntary(), ==, 0);
	xtc_exec_destroy(e);
	(void)xtc_inject_detach("slab.magazine_window");
	xtc_slab_destroy(g_slab);
	if (xtc_atomic_load_i32(&g_mp_hits, xtc_mo_seq_cst) == 0)
		return MUNIT_SKIP;   /* injection points compiled out */
	munit_assert_int(xtc_atomic_load_i32(&g_mp_ctrl_preempted,
	                     xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_atomic_load_i32(&g_mp_win_preempted,
	                     xtc_mo_seq_cst),
	    ==, 0);
	return MUNIT_OK;
}

/* ----- Striped statistics ------------------------------------ */

/*
 * The hot-path counters are per-thread stripes summed on read, and
 * n_inuse is derived (allocs - ctor refusals - frees).  An object
 * allocated on one thread and freed on another lands its +1 and -1 in
 * DIFFERENT stripes; the sums must still be exact once both threads
 * are quiescent.
 */
#define XS_N 1000
static void *g_xs_objs[XS_N];

static void *
xs_alloc_worker(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < XS_N; i++)
		g_xs_objs[i] = xtc_slab_alloc(g_slab);
	return NULL;
}

static void *
xs_free_worker(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < XS_N / 2; i++)
		xtc_slab_free(g_slab, g_xs_objs[i]);
	return NULL;
}

static MunitResult
test_stats_cross_thread(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	pthread_t th;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	int i;
	(void)p; (void)d;
	opts.name = "xs"; opts.obj_size = 48;
	munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, xs_alloc_worker, NULL), ==, 0);
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	for (i = 0; i < XS_N; i++)
		munit_assert_not_null(g_xs_objs[i]);
	munit_assert_int(pthread_create(&th, NULL, xs_free_worker, NULL), ==, 0);
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	(void)xtc_slab_stat(g_slab, &st);
	munit_assert_uint64(st.alloc_fast + st.alloc_slow, ==, XS_N);
	munit_assert_uint64(st.free_fast + st.free_slow, ==, XS_N / 2);
	munit_assert_uint64(st.n_inuse, ==, XS_N / 2);
	munit_assert_uint64(st.bytes_inuse, ==, (uint64_t)(XS_N / 2) * 48);

	/* This thread frees the rest: a third stripe. */
	for (i = XS_N / 2; i < XS_N; i++)
		xtc_slab_free(g_slab, g_xs_objs[i]);
	(void)xtc_slab_stat(g_slab, &st);
	munit_assert_uint64(st.n_inuse, ==, 0);
	munit_assert_uint64(st.free_fast + st.free_slow, ==, XS_N);
	xtc_slab_destroy(g_slab);
	return MUNIT_OK;
}

/* A refused constructor hands back no object, so it must not count as
 * in use (n_inuse is derived from the alloc counters, which the refusal
 * path backs out). */
static int g_refuse_every_other;

static int
refusing_ctor(void *obj, void *user)
{
	(void)obj; (void)user;
	return (g_refuse_every_other++ & 1) ? XTC_E_INVAL : XTC_OK;
}

static MunitResult
test_stats_ctor_refused(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	void *got[8];
	int i, n = 0;
	(void)p; (void)d;
	g_refuse_every_other = 0;
	opts.name = "refuse"; opts.obj_size = 32; opts.ctor = refusing_ctor;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	for (i = 0; i < 8; i++) {
		void *o = xtc_slab_alloc(s);
		if (o != NULL)
			got[n++] = o;
	}
	munit_assert_int(n, ==, 4);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.n_inuse, ==, 4);
	for (i = 0; i < n; i++)
		xtc_slab_free(s, got[i]);
	(void)xtc_slab_stat(s, &st);
	munit_assert_uint64(st.n_inuse, ==, 0);
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

/*
 * Threads allocating and freeing on ONE shared cache must scale.  With a
 * single shared set of stats counters every alloc/free was a locked RMW
 * on the same cache line, so 4 threads together did LESS than one thread
 * alone (measured on a 64-vCPU x86-64 host: aggregate 0.28x of a single
 * thread at 2, 4 and 8 threads); the magazine was per-thread but its
 * statistics were not.  Striped per thread: 3.98x at 4 threads.  The
 * bound (aggregate >= 1.5x single) leaves wide margin both ways.  Needs
 * 4 free CPUs; skipped under sanitizers, valgrind and coverage, whose
 * instrumentation swamps the line-bouncing being measured.
 */
#define SC_THREADS 4
#define SC_ROUNDS  200000
static int g_sc_go;

static void *
sc_worker(void *arg)
{
	void *o[8];
	long r;
	int j;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_sc_go, xtc_mo_seq_cst))
		;
	for (r = 0; r < SC_ROUNDS; r++) {
		for (j = 0; j < 8; j++)
			o[j] = xtc_slab_alloc(g_slab);
		for (j = 0; j < 8; j++)
			xtc_slab_free(g_slab, o[j]);
	}
	return NULL;
}

#if !defined(_WIN32)
/* Process CPU nanoseconds (all threads). */
static int64_t
sc_cpu_ns(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)  /* XTC_RAW_OK: test measurement */
		return 0;
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
#endif

/* Aggregate alloc+free ops per ns over n threads; *cpus gets the CPUs
 * the run actually had (process CPU time / wall time), or n where that
 * cannot be measured. */
static double
sc_run(int n, double *cpus)
{
	pthread_t th[SC_THREADS];
	int64_t t0, t1, c0 = 0, c1 = 0;
	int i;
	xtc_atomic_store_i32(&g_sc_go, 0, xtc_mo_seq_cst);
	for (i = 0; i < n; i++)
		munit_assert_int(pthread_create(&th[i], NULL, sc_worker, NULL),
		    ==, 0);
	t0 = xtc_clock_mono();
#if !defined(_WIN32)
	c0 = sc_cpu_ns();
#endif
	xtc_atomic_store_i32(&g_sc_go, 1, xtc_mo_seq_cst);
	for (i = 0; i < n; i++)
		(void)pthread_join(th[i], NULL);
	t1 = xtc_clock_mono();
#if !defined(_WIN32)
	c1 = sc_cpu_ns();
#endif
	if (cpus != NULL)
		*cpus = c1 > c0 && t1 > t0 ?
		    (double)(c1 - c0) / (double)(t1 - t0) : (double)n;
	return (double)n * SC_ROUNDS * 16 / (double)(t1 - t0 > 0 ? t1 - t0 : 1);
}

static MunitResult
test_stats_scale(const MunitParameter p[], void *d)
{
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	double one, all, cpus = SC_THREADS;
	(void)p; (void)d;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#endif
#if defined(XTC_BUILD_COVERAGE)
	/* Every instrumented arc bumps one process-wide gcov counter, a
	 * shared line that 4 threads bounce: 0.56x of one thread, against
	 * 4.0x with the alloc/free path built without --coverage. */
	return MUNIT_SKIP;
#endif
	if (getenv("XTC_UNDER_VALGRIND") != NULL || __os_ncpus() < SC_THREADS)
		return MUNIT_SKIP;
	opts.name = "scale"; opts.obj_size = 64;
	munit_assert_int(xtc_slab_create(&opts, &g_slab), ==, XTC_OK);
	(void)sc_run(1, NULL);            /* warm: magazines, chunks */
	one = sc_run(1, NULL);
	all = sc_run(SC_THREADS, &cpus);
	xtc_slab_destroy(g_slab);
	munit_logf(MUNIT_LOG_INFO, "1 thread %.1f M/s, %d threads %.1f M/s "
	    "(%.2fx) on %.2f CPUs", one * 1e3, SC_THREADS, all * 1e3,
	    all / one, cpus);
	/* The bound needs the 4 threads to run at once.  A CI runner with 4
	 * vCPUs and the rest of make -j2 check beside it gave them less:
	 * 0.88x once, a scheduling number, not a slab one.  Under 3 CPUs
	 * the scaling is not measurable here. */
	if (cpus < 3.0) {
		fprintf(stderr, "  skipped: %d threads got %.2f CPUs (a shared "
		    "host)\n", SC_THREADS, cpus);
		return MUNIT_SKIP;
	}
	munit_assert_double(all, >=, 1.5 * one);
	return MUNIT_OK;
}

/* ----- Backtrace + reaper ------------------------------------- */

static MunitResult
test_backtrace(const MunitParameter p[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	void *o;
	(void)p; (void)d;
	opts.name = "bt"; opts.obj_size = 32;
	opts.flags = XTC_SLAB_AUDIT | XTC_SLAB_BACKTRACE;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);
	o = xtc_slab_alloc(s);
	munit_assert_not_null(o);
	xtc_slab_free(s, o);
	/* No public accessor for bt frames; we just verify the path
	 * doesn't crash on Linux/glibc and is a no-op elsewhere. */
	xtc_slab_destroy(s);
	return MUNIT_OK;
}

static MunitResult
test_pressure_listen_ex_stop(const MunitParameter p[], void *d)
{
	xtc_slab_pressure_t *h = NULL;
#if defined(__linux__)
	xtc_slab_pressure_t *h2 = NULL;
#endif
	int rc;
	(void)p; (void)d;

	/* NULL out-pointer is rejected. */
	munit_assert_int(xtc_slab_pressure_create(NULL, NULL, NULL, NULL),
	    ==, XTC_E_INVAL);
	/* Destroying a NULL handle is a no-op, not a crash. */
	xtc_slab_pressure_destroy(NULL);

	/* NOSYS only where there is no PSI.  Through 2.2 the default
	 * trigger used a 1 s window, which the kernel refuses to an
	 * unprivileged process, and every failure read as NOSYS. */
	rc = xtc_slab_pressure_create(NULL, NULL, NULL, &h);
#if defined(__linux__)
	if (rc == XTC_E_NOSYS)
		munit_assert_int(access("/proc/pressure/memory", F_OK), !=, 0);
	/* A file that exists but is not PSI fails, and not as NOSYS: a
	 * directory cannot be opened for writing. */
	munit_assert_int(xtc_slab_pressure_create("/proc", NULL, NULL, &h2),
	    ==, XTC_E_IO);
	munit_assert_ptr_null(h2);
#endif
	if (rc == XTC_E_NOSYS || rc == XTC_E_IO) {
		/* No PSI, or a kernel that keeps triggers to privileged
		 * processes and no writable cgroup file. */
		munit_assert_ptr_null(h);
		return MUNIT_SKIP;
	}
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_ptr_not_null(h);
	/* Clean destroy: joins the listener thread and frees the handle. */
	xtc_slab_pressure_destroy(h);
	return MUNIT_OK;
}

/*
 * The listener's check of a kernel event against the file's own stall
 * total (davros report 38).  An unprivileged trigger on a long-running
 * host fired with no stall at all; the listener now passes an event on
 * only when the "some" total grew by 150 ms since its reading before
 * (at create, or at the event before).  Totals are microseconds.
 */
extern int __xtc_slab_psi_replay(int64_t first_us, const int64_t *total_us,
    int n);
extern int64_t __xtc_slab_psi_parse_total(const char *buf);

static MunitResult
test_pressure_event_needs_stall(const MunitParameter p[], void *d)
{
	/* 81 s of stall since boot and none since: both events refused. */
	static const int64_t idle[] = { 81664270, 81664271 };
	/* 200 ms of stall since create: passed on. */
	static const int64_t stall[] = { 200500 };
	/* 100 ms before each of two events: never 150 ms, both refused. */
	static const int64_t slow[] = { 100000, 200000 };
	/* A refused event, then 160 ms more: the second is passed on. */
	static const int64_t late[] = { 0, 160000 };
	/* A file with no readable total: every event passed on. */
	static const int64_t unread[] = { -1, -1 };
	(void)p; (void)d;

	munit_assert_int(__xtc_slab_psi_replay(81664270, idle, 2), ==, 0);
	munit_assert_int(__xtc_slab_psi_replay(500, stall, 1), ==, 1);
	munit_assert_int(__xtc_slab_psi_replay(0, slow, 2), ==, 0);
	munit_assert_int(__xtc_slab_psi_replay(0, late, 2), ==, 1);
	munit_assert_int(__xtc_slab_psi_replay(-1, unread, 2), ==, 2);

	/* The "some" total, from a trigger descriptor's read-back. */
	munit_assert_int64(__xtc_slab_psi_parse_total(
	    "some avg10=0.00 avg60=0.00 avg300=0.00 total=81664270\n"
	    "full avg10=0.00 avg60=0.00 avg300=0.00 total=78810780\n"),
	    ==, 81664270);
	munit_assert_int64(__xtc_slab_psi_parse_total(
	    "full avg10=0.00 avg60=0.00 avg300=0.00 total=78810780\n"
	    "some avg10=0.00 avg60=0.00 avg300=0.00 total=12\n"), ==, 12);
	munit_assert_int64(__xtc_slab_psi_parse_total(
	    "full avg10=0.00 avg60=0.00 avg300=0.00 total=78810780\n"),
	    ==, -1);
	munit_assert_int64(__xtc_slab_psi_parse_total(
	    "some avg10=0.00\nfull total=5\n"), ==, -1);
	munit_assert_int64(__xtc_slab_psi_parse_total("some total=x\n"),
	    ==, -1);
	munit_assert_int64(__xtc_slab_psi_parse_total(
	    "some total=99999999999999999999\n"), ==, -1);
	munit_assert_int64(__xtc_slab_psi_parse_total(""), ==, -1);
	return MUNIT_OK;
}

/* ----- SHARED_MEMORY cross-process reclamation ----------------- *
 *
 * The shared region's free list is threaded through region-relative
 * offsets so a slot freed in any attached process is reusable by any
 * other.  These two tests prove (1) in-process reuse pops the freed
 * slot back, and (2) a fork()ed child reuses a slot the parent freed
 * (and vice versa) through a MAP_SHARED segment mapped -- in general
 * -- at a different address in each process.
 */
static MunitResult
test_shm_reclaim_single_process(const MunitParameter pa[], void *d)
{
	xtc_slab_t *s;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	size_t shm_size = 256 * 1024;
	void *shm_base, *a, *b, *c;
	xtc_slab_stat_t st = XTC_SLAB_STAT_INIT;
	(void)pa; (void)d;

	shm_base = mmap(NULL, shm_size, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munit_assert_not_null(shm_base);
	opts.name = "shm_reuse"; opts.obj_size = 128;
	opts.mode = XTC_SLAB_SHARED_MEMORY;
	opts.shm_base = shm_base; opts.shm_size = shm_size;
	munit_assert_int(xtc_slab_create(&opts, &s), ==, XTC_OK);

	a = xtc_slab_alloc(s);
	munit_assert_not_null(a);
	/* Freeing then re-allocating must hand the SAME slot back: the
	 * free list popped what we just pushed (LIFO). */
	xtc_slab_free(s, a);
	b = xtc_slab_alloc(s);
	munit_assert_ptr_equal(a, b);

	/* A second live alloc must be distinct (cursor advanced). */
	c = xtc_slab_alloc(s);
	munit_assert_not_null(c);
	munit_assert_ptr_not_equal(b, c);

	(void)xtc_slab_stat(s, &st);
	/* One slow free recorded (no magazine in shm mode). */
	munit_assert_uint64(st.free_slow, >=, 1);

	xtc_slab_free(s, b);
	xtc_slab_free(s, c);
	xtc_slab_destroy(s);
	(void)munmap(shm_base, shm_size);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/basic_alloc_free", test_basic_alloc_free, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reject_bad_obj_size", test_reject_bad_obj_size, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pressure_listen_ex_stop", test_pressure_listen_ex_stop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pressure_event_needs_stall", test_pressure_event_needs_stall, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/placed",           test_placed,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/magazine_fastpath", test_magazine_fastpath, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ctor_dtor",        test_ctor_dtor,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_dtor_once", test_destroy_dtor_once, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/word_slot_destroy", test_word_slot_destroy, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/oom_fail",         test_oom_fail,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/lock_hold_preempt_safe", test_lock_hold_preempt_safe, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reap",             test_reap,             NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_vs_reap_all", test_destroy_vs_reap_all, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/redzone",          test_redzone,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/redzone_alignment", test_redzone_alignment, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/audit",            test_audit,            NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shm_offset_single_process", test_shm_offset_resolve_single_process, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/offset_stable_across_growth", test_offset_stable_across_growth, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/shm_reclaim_single_process", test_shm_reclaim_single_process, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/concurrent",       test_concurrent,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/magazine_outlives_cache", test_magazine_outlives_cache, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_live_objects", test_destroy_live_objects, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/thread_exit_returns_slots", test_thread_exit_returns_slots, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_vs_destroy",  test_exit_vs_destroy,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sweep_keeps_live", test_sweep_keeps_live, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/sweep_keeps_inherited", test_sweep_keeps_inherited, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_while_reaping", test_fork_while_reaping, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/stats_cross_thread", test_stats_cross_thread, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/stats_ctor_refused", test_stats_ctor_refused, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/stats_scale",      test_stats_scale,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/magazine_preempt", test_magazine_preempt, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/backtrace",        test_backtrace,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m11/slab", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
