/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m13/test_rcu.c -- verifies M13a epoch reclamation.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pthread_setaffinity_np, cpu_set_t */
#endif
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <sys/wait.h>
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"
#include "xtc_rcu.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_tail.h"
#include "xtc_inject.h"
#include "xtc_log.h"
#include "coro_int.h" /* __xtc_current_task (test-internal) */

/* Counter incremented by the free function. */
static int g_freed_count;
static void
my_free(void *p)
{
	xtc_atomic_fetch_add_i32(&g_freed_count, 1, xtc_mo_relaxed);
	free(p);
}

static MunitResult
test_basic(const MunitParameter p[], void *d)
{
	void *a, *b;
	(void)p; (void)d;
	xtc_atomic_store_i32(&g_freed_count, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);

	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();

	a = malloc(64);
	b = malloc(64);
	munit_assert_not_null(a);
	munit_assert_not_null(b);

	xtc_rcu_retire(a, my_free);
	xtc_rcu_retire(b, my_free);
	munit_assert_int(xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst),
	    ==, 0);

	/* Two grace periods to push past the bucket lag. */
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();

	munit_assert_int(xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst),
	    ==, 2);

	xtc_rcu_fini();
	return MUNIT_OK;
}

/* Reader holding a read-side blocks reclamation until they leave. */
static int g_phase;
static int g_reader_started;

static void *
slow_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_reader_started, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 1) {
		struct timespec ts = { 0, 1 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	xtc_rcu_read_unlock();
	return NULL;
}

static MunitResult
test_blocks_reclaim(const MunitParameter p[], void *d)
{
	pthread_t th;
	void *p1;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_freed_count, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_phase, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_reader_started, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);

	pthread_create(&th, NULL, slow_reader, NULL);
	while (!xtc_atomic_load_i32(&g_reader_started, xtc_mo_seq_cst)) {
		struct timespec ts = { 0, 100 * 1000 };
		nanosleep(&ts, NULL);
	}

	p1 = malloc(64);
	xtc_rcu_retire(p1, my_free);

	/* Synchronise will start a new epoch but block waiting for
	 * the reader to leave the old one.  Run synchronize on a
	 * helper thread to avoid deadlocking the test. */
	{
		pthread_t sync_th;
		struct timespec ts = { 0, 50 * 1000 * 1000 };  /* 50ms */
		pthread_create(&sync_th, NULL,
		    (void *(*)(void *))(uintptr_t)xtc_rcu_synchronize, NULL);

		nanosleep(&ts, NULL);
		/* Reader still alive; nothing reclaimed yet (the bucket
		 * is two epochs old once we eventually advance). */
		xtc_atomic_store_i32(&g_phase, 1, xtc_mo_seq_cst);
		pthread_join(sync_th, NULL);
		pthread_join(th, NULL);
	}

	/* A couple more synchronizes to flush. */
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	munit_assert_int(xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst),
	    ==, 1);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A reader that enters before the first synchronize must still hold off
 * reclamation.  The global epoch used to start at 0 (and xtc_rcu_fini
 * reset it to 0), but 0 is also the "not in a read side" mark, so such a
 * reader published "inactive" and synchronize freed its object under it.
 */
static int g_e0_inside;
static int g_e0_freed_inside;
static int g_e0_syncs;

static void
e0_free(void *p)
{
	if (xtc_atomic_load_i32(&g_e0_inside, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&g_e0_freed_inside, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_freed_count, 1, xtc_mo_relaxed);
	free(p);
}

static void *
e0_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_e0_inside, 1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_reader_started, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 1) {
		struct timespec ts = { 0, 1 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	xtc_atomic_store_i32(&g_e0_inside, 0, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	return NULL;
}

static void *
e0_writer(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 3; i++) {
		xtc_rcu_synchronize();
		xtc_atomic_fetch_add_i32(&g_e0_syncs, 1, xtc_mo_seq_cst);
	}
	return NULL;
}

static MunitResult
test_reader_before_first_sync(const MunitParameter p[], void *d)
{
	pthread_t rd, wr;
	struct timespec ts = { 0, 50 * 1000 * 1000 };   /* 50 ms */
	(void)p; (void)d;

	xtc_rcu_fini();                 /* a fresh epoch, as at process start */
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_freed_count, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_phase, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_reader_started, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_e0_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_e0_freed_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_e0_syncs, 0, xtc_mo_seq_cst);

	munit_assert_int(pthread_create(&rd, NULL, e0_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_reader_started, xtc_mo_seq_cst)) {
		struct timespec w = { 0, 100 * 1000 };
		nanosleep(&w, NULL);
	}
	xtc_rcu_retire(malloc(64), e0_free);
	munit_assert_int(pthread_create(&wr, NULL, e0_writer, NULL), ==, 0);
	nanosleep(&ts, NULL);
	/* The reader is still inside: nothing may have been freed, and the
	 * writer's first synchronize must still be waiting for it. */
	munit_assert_int(xtc_atomic_load_i32(&g_e0_freed_inside,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_e0_syncs, xtc_mo_seq_cst), ==,
	    0);
	xtc_atomic_store_i32(&g_phase, 1, xtc_mo_seq_cst);
	pthread_join(rd, NULL);
	pthread_join(wr, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_e0_freed_inside,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_uint64(xtc_rcu_current_epoch(), !=, 0);
	xtc_rcu_fini();
	munit_assert_uint64(xtc_rcu_current_epoch(), !=, 0);
	return MUNIT_OK;
}

/*
 * A thread that registered before an xtc_rcu_fini + xtc_rcu_init (taken
 * while it was between read-sides) must still hold off reclamation in a
 * read-side after them.  fini freed the thread's slot and cleared only
 * the calling thread's pointer, so the reader kept writing a freed slot
 * that synchronize no longer scanned, and the object was freed under it.
 */
static int g_fi_inside;
static int g_fi_freed_inside;

static void
fi_free(void *p)
{
	if (xtc_atomic_load_i32(&g_fi_inside, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&g_fi_freed_inside, 1, xtc_mo_seq_cst);
	free(p);
}

static void *
fi_reader(void *arg)
{
	struct timespec ts = { 0, 100 * 1000 };
	(void)arg;
	xtc_rcu_read_lock(); /* register this thread's slot */
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_phase, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 2)
		nanosleep(&ts, NULL);
	xtc_rcu_read_lock(); /* after fini + init */
	xtc_atomic_store_i32(&g_fi_inside, 1, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_phase, 3, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 4)
		nanosleep(&ts, NULL);
	xtc_atomic_store_i32(&g_fi_inside, 0, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	return NULL;
}

static void *
fi_writer(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 3; i++)
		xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_thread_reader_after_fini(const MunitParameter p[], void *d)
{
	struct timespec ts = { 0, 100 * 1000 };
	struct timespec hold = { 0, 50 * 1000 * 1000 }; /* 50 ms */
	pthread_t rd, wr;
	(void)p;
	(void)d;

	xtc_atomic_store_i32(&g_phase, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fi_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fi_freed_inside, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(pthread_create(&rd, NULL, fi_reader, NULL), ==, 0);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 1)
		nanosleep(&ts, NULL);
	xtc_rcu_fini();
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_phase, 2, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_phase, xtc_mo_seq_cst) < 3)
		nanosleep(&ts, NULL);
	xtc_rcu_retire(malloc(64), fi_free);
	munit_assert_int(pthread_create(&wr, NULL, fi_writer, NULL), ==, 0);
	nanosleep(&hold, NULL);
	xtc_atomic_store_i32(&g_phase, 4, xtc_mo_seq_cst);
	pthread_join(wr, NULL);
	pthread_join(rd, NULL);
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	munit_assert_int(xtc_atomic_load_i32(&g_fi_freed_inside,
	                     xtc_mo_seq_cst),
	    ==, 0);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Migratable reader fibers on a 4-loop executor hold read-sides across
 * yields (so a read-side can end on another loop's thread) while a
 * writer fiber swaps, retires and synchronizes.  A reader must never see
 * a freed node, and every node must be reclaimed.  The reader slot of a
 * fiber is per fiber, not per thread: a per-thread slot would be
 * incremented on one thread and decremented on another.
 */
#define MIG_LOOPS 4
#define MIG_READERS 8
#define MIG_ITERS 2000
#define MIG_SWAPS 400
#define MIG_LIVE 0x11FE11FE11FE11FEULL

struct mig_node {
	uint64_t sentinel;
	long gen;
};
static struct mig_node *g_mig_ptr;
static int g_mig_bad;
static int g_mig_alloc;
static int g_mig_freed;
static int g_mig_readers_left;

static void
mig_free(void *p)
{
	struct mig_node *n = p;
	xtc_atomic_store_u64(&n->sentinel, 0, xtc_mo_release);
	xtc_atomic_fetch_add_i32(&g_mig_freed, 1, xtc_mo_relaxed);
	free(n);
}

static struct mig_node *
mig_new(long gen)
{
	struct mig_node *n = malloc(sizeof *n);
	munit_assert_not_null(n);
	xtc_atomic_store_u64(&n->sentinel, MIG_LIVE, xtc_mo_relaxed);
	n->gen = gen;
	xtc_atomic_fetch_add_i32(&g_mig_alloc, 1, xtc_mo_relaxed);
	return n;
}

static void
mig_reader(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < MIG_ITERS; i++) {
		struct mig_node *n;
		xtc_rcu_read_lock();
		n = xtc_atomic_load_ptr(&g_mig_ptr, xtc_mo_acquire);
		if ((i & 3) == 0)
			xtc_yield(); /* the read-side may resume elsewhere */
		if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
		    MIG_LIVE)
			xtc_atomic_fetch_add_i32(&g_mig_bad, 1, xtc_mo_relaxed);
		xtc_rcu_read_unlock();
	}
	xtc_atomic_fetch_sub_i32(&g_mig_readers_left, 1, xtc_mo_release);
}

static void
mig_writer(void *arg)
{
	int i;
	(void)arg;
	for (i = 1; i <= MIG_SWAPS; i++) {
		struct mig_node *old = xtc_atomic_exchange_ptr(&g_mig_ptr,
		    mig_new(i + 1), xtc_mo_acq_rel);
		xtc_rcu_retire(old, mig_free);
		xtc_rcu_synchronize();
	}
	while (xtc_atomic_load_i32(&g_mig_readers_left, xtc_mo_acquire) > 0)
		xtc_yield();
}

static MunitResult
test_fiber_readers_migrate(const MunitParameter p[], void *d)
{
	xtc_exec_t *ex = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	struct mig_node *old;
	int i;
	(void)p;
	(void)d;

	xtc_atomic_store_i32(&g_mig_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mig_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mig_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_mig_readers_left, MIG_READERS, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_ptr(&g_mig_ptr, mig_new(1), xtc_mo_release);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = MIG_LOOPS }, &ex), ==, XTC_OK);
	o.migratable = 1;
	for (i = 0; i < MIG_READERS; i++) {
		xtc_loop_t *l = xtc_exec_loop(ex, (unsigned)(i % MIG_LOOPS));
		munit_assert_int(xtc_proc_spawn(l, mig_reader, NULL, &o, NULL),
		    ==, XTC_OK);
	}
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(ex, 0), mig_writer, NULL,
	                     NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_exec_run(ex), ==, XTC_OK);
	xtc_exec_destroy(ex);

	old = xtc_atomic_exchange_ptr(&g_mig_ptr, NULL, xtc_mo_acq_rel);
	xtc_rcu_retire(old, mig_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_synchronize();
	munit_assert_int(xtc_atomic_load_i32(&g_mig_bad, xtc_mo_seq_cst), ==,
	    0);
	munit_assert_int(xtc_atomic_load_i32(&g_mig_freed, xtc_mo_seq_cst), ==,
	    xtc_atomic_load_i32(&g_mig_alloc, xtc_mo_seq_cst));
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Out of memory, xtc_rcu must never free under a reader.  A retirement
 * it cannot record in its slab goes on the heap; one it cannot record
 * at all is leaked and counted (it used to be freed at once, under the
 * readers).  A reader that cannot get a slot is still waited for (it
 * used to be invisible to synchronize).  The allocator hook fails
 * calloc (the slab cannot grow: a new chunk's header is a calloc) and
 * then malloc (no heap either), and the slabs are exhausted first.
 */
#define OOM_N 3000
static int g_oom_inside;
static int g_oom_freed_inside;
static int g_oom_freed;
static char g_oom_obj[2 * OOM_N];

static void *
oom_fail_calloc(size_t n, size_t sz)
{
	(void)n;
	(void)sz;
	return NULL;
}
static void *
oom_fail_malloc(size_t sz)
{
	(void)sz;
	return NULL;
}
static void *
oom_fail_aligned(size_t a, size_t sz)
{
	(void)a;
	(void)sz;
	return NULL;
}

static void
oom_free(void *p)
{
	(void)p;
	if (xtc_atomic_load_i32(&g_oom_inside, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&g_oom_freed_inside, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_oom_freed, 1, xtc_mo_seq_cst);
}

static int
oom_count_drops(const xtc_tail_rec_t *rec, void *user)
{
	if (rec->kind == XTC_TAIL_LIFECYCLE_DROP)
		++*(int *)user;
	return 0;
}

extern uint64_t __xtc_rcu_leaked(void);

static MunitResult
test_retire_oom(const MunitParameter p[], void *d)
{
	struct __os_alloc_hook saved, failing;
	uint64_t leaked0, leaked;
	int i, drops = 0;
	(void)p;
	(void)d;

	xtc_atomic_store_i32(&g_oom_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_oom_freed_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_oom_freed, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	(void)xtc_tail_reset();
	(void)xtc_tail_enable(XTC_TAIL_SCHED);
	leaked0 = __xtc_rcu_leaked();
	munit_assert_int(__os_alloc_get_hook(&saved), ==, XTC_OK);

	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_oom_inside, 1, xtc_mo_seq_cst);
	failing = saved;
	failing.calloc = oom_fail_calloc;
	munit_assert_int(__os_alloc_set_hook(&failing), ==, XTC_OK);
	for (i = 0; i < OOM_N; i++) /* exhaust the slab: heap records */
		xtc_rcu_retire(&g_oom_obj[i], oom_free);
	failing.malloc = oom_fail_malloc;
	munit_assert_int(__os_alloc_set_hook(&failing), ==, XTC_OK);
	for (i = OOM_N; i < 2 * OOM_N; i++) /* no record at all: leaked */
		xtc_rcu_retire(&g_oom_obj[i], oom_free);
	munit_assert_int(__os_alloc_set_hook(&saved), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed, xtc_mo_seq_cst), ==,
	    0);
	xtc_atomic_store_i32(&g_oom_inside, 0, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();

	for (i = 0; i < 3; i++)
		xtc_rcu_synchronize();
	leaked = __xtc_rcu_leaked() - leaked0;
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed_inside,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_uint64(leaked, >, 0);
	munit_assert_uint64((uint64_t)xtc_atomic_load_i32(&g_oom_freed,
	                        xtc_mo_seq_cst) +
	        leaked,
	    ==, 2 * OOM_N);
	(void)xtc_tail_read(oom_count_drops, &drops);
	munit_assert_uint64((uint64_t)drops, ==, leaked);
	xtc_tail_disable();
	xtc_rcu_fini();
	return MUNIT_OK;
}

static void
oom_inject(const char *name, void *user)
{
	(void)name;
	(void)user;
}

static void *
oom_syncer(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 3; i++)
		xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_reader_oom(const MunitParameter p[], void *d)
{
	struct __os_alloc_hook saved, failing;
	struct timespec hold = { 0, 50 * 1000 * 1000 }; /* 50 ms */
	pthread_t sy;
	(void)p;
	(void)d;

	xtc_atomic_store_i32(&g_oom_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_oom_freed_inside, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_oom_freed, 0, xtc_mo_seq_cst);
	munit_assert_int(__os_alloc_get_hook(&saved), ==, XTC_OK);
	failing = saved;
	failing.calloc = oom_fail_calloc;
	failing.malloc = oom_fail_malloc;
	failing.aligned = oom_fail_aligned;

	/* This thread's first read-side, with no memory for its slot: the
	 * allocator fails (the test runs in a fresh process, so the slot
	 * slab is not there yet either), and the injection point makes it
	 * fail without a fork too. */
	munit_assert_int(xtc_inject_attach("rcu.slot_oom", oom_inject, NULL),
	    ==, XTC_OK);
	munit_assert_int(__os_alloc_set_hook(&failing), ==, XTC_OK);
	xtc_rcu_read_lock();
	munit_assert_int(__os_alloc_set_hook(&saved), ==, XTC_OK);
	munit_assert_int(xtc_inject_detach("rcu.slot_oom"), ==, XTC_OK);
	xtc_atomic_store_i32(&g_oom_inside, 1, xtc_mo_seq_cst);
	xtc_rcu_read_lock(); /* nested, still without a slot */
	xtc_rcu_read_unlock();

	xtc_rcu_retire(&g_oom_obj[0], oom_free);
	munit_assert_int(pthread_create(&sy, NULL, oom_syncer, NULL), ==, 0);
	nanosleep(&hold, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed, xtc_mo_seq_cst), ==,
	    0);
	xtc_atomic_store_i32(&g_oom_inside, 0, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	pthread_join(sy, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed_inside,
	                     xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed, xtc_mo_seq_cst), ==,
	    1);

	/* With memory back, the next read-side gets a slot. */
	xtc_rcu_read_lock();
	xtc_rcu_retire(&g_oom_obj[1], oom_free);
	munit_assert_int(pthread_create(&sy, NULL, oom_syncer, NULL), ==, 0);
	nanosleep(&hold, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed, xtc_mo_seq_cst), ==,
	    1);
	xtc_rcu_read_unlock();
	pthread_join(sy, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oom_freed, xtc_mo_seq_cst), ==,
	    2);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Concurrent synchronize (davros report 22).  The epoch advanced with a
 * load then a store, so two callers at once could both store E+1, and
 * a caller preempted between the two moved the epoch backwards.
 */
#define CS_THREADS 8
#define CS_CALLS 20000

static void *
cs_syncer(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < CS_CALLS; i++)
		xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_concurrent_synchronize(const MunitParameter p[], void *d)
{
	pthread_t th[CS_THREADS];
	uint64_t e0, e1;
	int i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	e0 = xtc_rcu_current_epoch();
	for (i = 0; i < CS_THREADS; i++)
		munit_assert_int(pthread_create(&th[i], NULL, cs_syncer, NULL),
		    ==, 0);
	for (i = 0; i < CS_THREADS; i++)
		pthread_join(th[i], NULL);
	e1 = xtc_rcu_current_epoch();
	munit_assert_uint64(e1 - e0, ==, (uint64_t)CS_THREADS * CS_CALLS);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Readers and writers on OS threads at once.  Writers swap a published
 * node, retire the old one and synchronize; the free callback poisons
 * the node before it frees it.  A reader rechecks the node it holds
 * across its read-side, so a node freed under it reads as poisoned
 * (and is a heap-use-after-free under ASan).
 */
#define ST_READERS 6
#define ST_WRITERS 4
#define ST_SWAPS 3000
#define ST_LIVE 0x11FE1111FE111111ULL
#define ST_DEAD 0xDEADBEEFDEADBEEFULL

struct st_node {
	uint64_t sentinel;
};

static struct st_node *g_st_ptr;
static int g_st_bad;
static int g_st_writers_left;
static int g_st_alloc;
static int g_st_freed;

static void
st_free(void *p)
{
	struct st_node *n = p;
	xtc_atomic_store_u64(&n->sentinel, ST_DEAD, xtc_mo_release);
	xtc_atomic_fetch_add_i32(&g_st_freed, 1, xtc_mo_relaxed);
	free(n);
}

static struct st_node *
st_new(void)
{
	struct st_node *n = malloc(sizeof *n);
	munit_assert_not_null(n);
	xtc_atomic_store_u64(&n->sentinel, ST_LIVE, xtc_mo_relaxed);
	xtc_atomic_fetch_add_i32(&g_st_alloc, 1, xtc_mo_relaxed);
	return n;
}

static void *
st_reader(void *arg)
{
	struct st_node *n;
	int k;
	(void)arg;
	while (xtc_atomic_load_i32(&g_st_writers_left, xtc_mo_acquire) > 0) {
		xtc_rcu_read_lock();
		n = xtc_atomic_load_ptr(&g_st_ptr, xtc_mo_acquire);
		for (k = 0; k < 64; k++) {
			if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
			    ST_LIVE)
				xtc_atomic_fetch_add_i32(&g_st_bad, 1,
				    xtc_mo_relaxed);
			if ((k & 15) == 0)
				sched_yield();
		}
		xtc_rcu_read_unlock();
	}
	return NULL;
}

static void *
st_writer(void *arg)
{
	struct st_node *old;
	int i;
	(void)arg;
	for (i = 0; i < ST_SWAPS; i++) {
		old = xtc_atomic_exchange_ptr(&g_st_ptr, st_new(),
		    xtc_mo_acq_rel);
		xtc_rcu_retire(old, st_free);
		xtc_rcu_synchronize();
	}
	xtc_atomic_fetch_sub_i32(&g_st_writers_left, 1, xtc_mo_release);
	return NULL;
}

static MunitResult
test_concurrent_stress(const MunitParameter p[], void *d)
{
	pthread_t rd[ST_READERS], wr[ST_WRITERS];
	int i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_st_bad, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_st_alloc, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_st_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_st_writers_left, ST_WRITERS, xtc_mo_seq_cst);
	xtc_atomic_store_ptr(&g_st_ptr, st_new(), xtc_mo_seq_cst);
	for (i = 0; i < ST_READERS; i++)
		munit_assert_int(pthread_create(&rd[i], NULL, st_reader, NULL),
		    ==, 0);
	for (i = 0; i < ST_WRITERS; i++)
		munit_assert_int(pthread_create(&wr[i], NULL, st_writer, NULL),
		    ==, 0);
	for (i = 0; i < ST_WRITERS; i++)
		pthread_join(wr[i], NULL);
	for (i = 0; i < ST_READERS; i++)
		pthread_join(rd[i], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_st_bad, xtc_mo_seq_cst), ==, 0);
	xtc_rcu_retire(xtc_atomic_exchange_ptr(&g_st_ptr, NULL, xtc_mo_acq_rel),
	    st_free);
	for (i = 0; i < 3; i++)
		xtc_rcu_synchronize();
	munit_assert_int(xtc_atomic_load_i32(&g_st_freed, xtc_mo_seq_cst), ==,
	    xtc_atomic_load_i32(&g_st_alloc, xtc_mo_seq_cst));
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * The store-buffer case.  Round k: the writer stores g_po_flag = k, then
 * synchronizes, then stores g_po_done = k.  The reader enters a read
 * side and loads g_po_flag.  If it saw an older value it is a reader the
 * writer's grace period must wait for, so it must never see
 * g_po_done == k before it leaves.  Without a full fence between a
 * reader's epoch publish and its loads (and between the writer's advance
 * and its scan), the publish can sit in the reader's store buffer while
 * its load runs, the scan misses it, and synchronize returns under it.
 * With the fence after the publish removed, 10 of 20 runs failed on a
 * 48-core x86-64 host (1 to 13 violations each; the raw litmus failed
 * 1 in 20 to 9 in 10 runs, by core pair and load, and never on two
 * hyperthreads of one core, which is why the test pins the threads to
 * two cores).  It does not catch a missing fence on aarch64 (ARMv8
 * orders a release store before a later acquire load) and rarely on
 * riscv64 (1 run in 20 with a 100x longer reader window).  So it
 * catches a regression only some of the time, on x86 alone; the
 * argument above xtc_rcu_synchronize is the guarantee.
 */
#define PO_ROUNDS 10000000L
static long g_po_flag, g_po_done, g_po_go, g_po_bad;

static void *
po_reader(void *arg)
{
	long k, f;
	int i;
	(void)arg;
	for (k = 1; k <= PO_ROUNDS; k++) {
		while (xtc_atomic_load_long(&g_po_go, xtc_mo_acquire) < k)
			;
		xtc_rcu_read_lock();
		f = xtc_atomic_load_long(&g_po_flag, xtc_mo_acquire);
		for (i = 0; f < k && i < 200; i++)
			if (xtc_atomic_load_long(&g_po_done, xtc_mo_acquire) >=
			    k) {
				xtc_atomic_fetch_add_long(&g_po_bad, 1,
				    xtc_mo_relaxed);
				break;
			}
		xtc_rcu_read_unlock();
	}
	return NULL;
}

/*
 * Put the writer (the calling thread) and the reader on two different
 * cores, never two hyperthreads of one core: siblings see each other's
 * buffered stores sooner and the window never opened between them.  Best
 * effort, Linux only: cpu 0 and the first cpu that is not its sibling.
 */
static void
po_pin_cores(pthread_t reader)
{
#if defined(__linux__)
	FILE *f = fopen("/sys/devices/system/cpu/cpu0/topology/"
	                "thread_siblings_list",
	    "r");
	int a = 0, b = 0, other;
	cpu_set_t set;

	if (f == NULL)
		return;
	if (fscanf(f, "%d%*[,-]%d", &a, &b) < 1)
		b = a;
	fclose(f);
	other = (a == 0 && b == 1) ? 2 : 1;
	if (other == b)
		other++;
	if (sysconf(_SC_NPROCESSORS_ONLN) <= other)
		return;
	CPU_ZERO(&set);
	CPU_SET(0, &set);
	(void)pthread_setaffinity_np(pthread_self(), sizeof set, &set);
	CPU_ZERO(&set);
	CPU_SET(other, &set);
	(void)pthread_setaffinity_np(reader, sizeof set, &set);
#else
	(void)reader;
#endif
}

static MunitResult
test_publish_order(const MunitParameter p[], void *d)
{
	pthread_t th;
	long k;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_long(&g_po_flag, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_po_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_po_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_po_bad, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, po_reader, NULL), ==, 0);
	po_pin_cores(th);
	for (k = 1; k <= PO_ROUNDS; k++) {
		xtc_atomic_store_long(&g_po_go, k, xtc_mo_release);
		xtc_atomic_store_long(&g_po_flag, k, xtc_mo_seq_cst);
		xtc_rcu_synchronize();
		xtc_atomic_store_long(&g_po_done, k, xtc_mo_release);
		/* A no-op (this thread wrote g_po_flag), but it changes the
		 * timing: without it the planted reorder was caught in 0 of
		 * 20 runs, with it in 10 of 20. */
		while (xtc_atomic_load_long(&g_po_flag, xtc_mo_relaxed) != k)
			;
	}
	pthread_join(th, NULL);
	munit_assert_long(xtc_atomic_load_long(&g_po_bad, xtc_mo_seq_cst), ==,
	    0);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A thread's synchronize behind a long reader parks instead of spinning:
 * the reader holds its read side 100 ms, and the writer's thread must use
 * under a tenth of a core meanwhile (it used the whole core before 2.4)
 * and return soon after the reader leaves (the reader's unlock wakes it;
 * the 1 ms timed park bounds a missed wake).  Up to PK_CHURN more threads
 * run short read sides back to back all the while: those enter after the
 * writer's advance, so it does not wait for them, and their unlocks must
 * not wake it.  When every unlock woke it, it used 54-55 ms of CPU in
 * 100 ms; it uses about 0.4 ms (48-core x86-64 host).
 *
 * The churners leave two CPUs free (one for the writer, one for the
 * rest of the host), and never fewer than one churner.  On a host with
 * every CPU busy, a writer the reader has woken waits for a churner's
 * time slice before it runs (FreeBSD's ULE lets a running timeshare
 * thread finish its slice before a woken one of like priority): that
 * wait is a scheduler quantum, 86 to 94 ms on an 8-CPU FreeBSD 15.1
 * host, and says nothing about the wake.  The 50 ms bound is then 50
 * times the 1 ms park, room for host noise and nothing else; the writer
 * returns 6 to 20 us after the reader leaves.
 */
#define PK_CHURN 8
static int g_pk_in, g_pk_go, g_pk_stop;
static int64_t g_pk_left;

/* The calling thread's CPU time, in ns (0 on Windows; see the check). */
static int64_t
pk_thread_cpu_ns(void)
{
#if defined(_WIN32)
	return 0;
#else
	struct timespec c;
	munit_assert_int(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c), ==, 0);
	return (int64_t)c.tv_sec * 1000000000 + c.tv_nsec;
#endif
}

static void *
pk_churner(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_pk_stop, xtc_mo_acquire)) {
		xtc_rcu_read_lock();
		xtc_rcu_read_unlock();
	}
	return NULL;
}

static void *
pk_reader(void *arg)
{
	struct timespec hold = { 0, 100 * 1000 * 1000 };
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_pk_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_pk_go, xtc_mo_seq_cst))
		sched_yield();
	nanosleep(&hold, NULL);
	xtc_atomic_store_i64(&g_pk_left, xtc_clock_mono(), xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	return NULL;
}

static MunitResult
test_synchronize_parks(const MunitParameter p[], void *d)
{
	pthread_t th, ch[PK_CHURN];
	int64_t t0, t1, cpu0, cpu1;
	int i, nch;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_pk_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pk_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_pk_stop, 0, xtc_mo_seq_cst);
	nch = xtc_ncpus() - 2;
	if (nch < 1)
		nch = 1;
	if (nch > PK_CHURN)
		nch = PK_CHURN;
	for (i = 0; i < nch; i++)
		munit_assert_int(pthread_create(&ch[i], NULL, pk_churner, NULL),
		    ==, 0);
	munit_assert_int(pthread_create(&th, NULL, pk_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_pk_in, xtc_mo_seq_cst))
		sched_yield();
	cpu0 = pk_thread_cpu_ns();
	t0 = xtc_clock_mono();
	xtc_atomic_store_i32(&g_pk_go, 1, xtc_mo_seq_cst);
	xtc_rcu_synchronize();
	t1 = xtc_clock_mono();
	cpu1 = pk_thread_cpu_ns();
	pthread_join(th, NULL);
	xtc_atomic_store_i32(&g_pk_stop, 1, xtc_mo_release);
	for (i = 0; i < nch; i++)
		pthread_join(ch[i], NULL);
	munit_assert_int64(t1 - t0, >=, 100 * 1000 * 1000);
	/* Windows charges thread time by sampling at the scheduler tick
	 * (15.6 ms), which says nothing at this scale: an emulated x64 run
	 * was charged two ticks.  The bound is checked on the other hosts. */
#if !defined(_WIN32)
	munit_assert_int64(cpu1 - cpu0, <, (t1 - t0) / 10);
#else
	(void)cpu0;
	(void)cpu1;
#endif
	munit_assert_int64(t1 - xtc_atomic_load_i64(&g_pk_left, xtc_mo_seq_cst),
	    <, 50 * 1000 * 1000);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * xtc_rcu_retire_async (2.4).  Reader threads hold read sides on and off
 * and retire nodes asynchronously; the free function records the thread
 * it ran on and whether that thread was inside a read side.  Every
 * callback must run on one libxtc thread that is none of the readers,
 * none may run while the node's reader holds it, a callback that calls
 * retire_async and synchronize itself must work, and xtc_rcu_fini must
 * free whatever is still pending before it returns.
 */
#define RA_READERS 4
#define RA_EACH 2000
static int g_ra_freed, g_ra_bad_thread, g_ra_held_bad, g_ra_nested;
static pthread_t g_ra_readers[RA_READERS];
static pthread_t g_ra_cb_thread;
static int g_ra_cb_set, g_ra_cb_varies;
static XTC_THREAD_LOCAL int g_ra_in_read;
/* Set by each reader for itself.  The callback tests this rather than
 * pthread_equal against g_ra_readers, because most callbacks run after
 * the readers are joined, and a joined thread's id may be reused (the
 * Windows shim also frees the pthread_t at join). */
static XTC_THREAD_LOCAL int g_ra_is_reader;

struct ra_node {
	uint64_t sentinel;
	int nested; /* the callback retires one more node */
};

static void
ra_free(void *p)
{
	struct ra_node *n = p;
	pthread_t self = pthread_self();

	if (g_ra_is_reader)
		xtc_atomic_fetch_add_i32(&g_ra_bad_thread, 1, xtc_mo_relaxed);
	if (g_ra_in_read)
		xtc_atomic_fetch_add_i32(&g_ra_bad_thread, 1, xtc_mo_relaxed);
	if (!xtc_atomic_load_i32(&g_ra_cb_set, xtc_mo_acquire)) {
		g_ra_cb_thread = self;
		xtc_atomic_store_i32(&g_ra_cb_set, 1, xtc_mo_release);
	} else if (!pthread_equal(self, g_ra_cb_thread)) {
		xtc_atomic_fetch_add_i32(&g_ra_cb_varies, 1, xtc_mo_relaxed);
	}
	if (n->nested) {
		struct ra_node *m = malloc(sizeof *m);
		munit_assert_not_null(m);
		m->sentinel = ST_LIVE;
		m->nested = 0;
		xtc_rcu_synchronize(); /* allowed from a callback */
		munit_assert_int(xtc_rcu_retire_async(m, ra_free), ==, XTC_OK);
		xtc_atomic_fetch_add_i32(&g_ra_nested, 1, xtc_mo_relaxed);
	}
	xtc_atomic_store_u64(&n->sentinel, ST_DEAD, xtc_mo_release);
	xtc_atomic_fetch_add_i32(&g_ra_freed, 1, xtc_mo_relaxed);
	free(n);
}

static void *
ra_reader(void *arg)
{
	struct ra_node *n;
	int i, k;
	(void)arg;
	g_ra_is_reader = 1;
	for (i = 0; i < RA_EACH; i++) {
		n = malloc(sizeof *n);
		munit_assert_not_null(n);
		n->sentinel = ST_LIVE;
		n->nested = (i % 500) == 0;
		xtc_rcu_read_lock();
		g_ra_in_read = 1;
		/* Retire it while still holding it: it must outlive this
		 * read side. */
		munit_assert_int(xtc_rcu_retire_async(n, ra_free), ==, XTC_OK);
		for (k = 0; k < 32; k++)
			if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
			    ST_LIVE)
				xtc_atomic_fetch_add_i32(&g_ra_held_bad, 1,
				    xtc_mo_relaxed);
		g_ra_in_read = 0;
		xtc_rcu_read_unlock();
		/* A reader thread's own synchronize must not run the
		 * asynchronous retirements' free functions either. */
		if ((i & 63) == 0)
			xtc_rcu_synchronize();
	}
	return NULL;
}

static MunitResult
test_retire_async(const MunitParameter p[], void *d)
{
	int i, total = RA_READERS * RA_EACH + RA_READERS * (RA_EACH / 500);
	int64_t deadline;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_retire_async(NULL, ra_free), ==, XTC_E_INVAL);
	xtc_atomic_store_i32(&g_ra_freed, 0, xtc_mo_seq_cst);
	for (i = 0; i < RA_READERS; i++)
		munit_assert_int(pthread_create(&g_ra_readers[i], NULL,
		                     ra_reader, NULL),
		    ==, 0);
	for (i = 0; i < RA_READERS; i++)
		pthread_join(g_ra_readers[i], NULL);
	/* No synchronize from here: the reclaimer frees them on its own. */
	deadline = xtc_clock_mono() + 5LL * 1000 * 1000 * 1000;
	while (xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst) < total &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst), ==,
	    total);
	munit_assert_int(xtc_atomic_load_i32(&g_ra_bad_thread, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_ra_cb_varies, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_ra_held_bad, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_ra_nested, xtc_mo_seq_cst), ==,
	    RA_READERS * (RA_EACH / 500));
	munit_assert_true(xtc_atomic_load_i32(&g_ra_cb_set, xtc_mo_acquire));
	munit_assert_false(pthread_equal(g_ra_cb_thread, pthread_self()));

	/* fini with records pending (a reader holds them back until fini's
	 * own contract says no reader is left): all freed when it returns. */
	xtc_atomic_store_i32(&g_ra_freed, 0, xtc_mo_seq_cst);
	for (i = 0; i < 100; i++) {
		struct ra_node *n = malloc(sizeof *n);
		munit_assert_not_null(n);
		n->sentinel = ST_LIVE;
		n->nested = 0;
		munit_assert_int(xtc_rcu_retire_async(n, ra_free), ==, XTC_OK);
	}
	xtc_rcu_fini();
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst), ==,
	    100);
	return MUNIT_OK;
}

/*
 * The reclaimer must wait out a grace period of its own.  Other threads'
 * synchronizes advance the epoch before they drain, so the epoch reads
 * two past a record while both of them still wait for the reader that
 * holds it.  Sequenced with flags: a first record's free function holds
 * the reclaimer between passes; a reader enters and holds X; X is
 * retired; two threads synchronize (the epoch goes up two, both wait
 * for the reader); then the first free function returns, and the next
 * pass must not free X while the reader is inside.
 */
static int g_oa_y_in, g_oa_y_go, g_oa_r_in, g_oa_r_go, g_oa_x_freed;
static int g_oa_bad;
static struct ra_node *g_oa_ptr;

static void
oa_y_free(void *p)
{
	xtc_atomic_store_i32(&g_oa_y_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_oa_y_go, xtc_mo_seq_cst))
		sched_yield();
	free(p);
}

/* Poison, do not free: the reader's late check stays defined. */
static void
oa_x_free(void *p)
{
	struct ra_node *n = p;
	xtc_atomic_store_u64(&n->sentinel, ST_DEAD, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_oa_x_freed, 1, xtc_mo_seq_cst);
}

static void *
oa_reader(void *arg)
{
	struct ra_node *n;
	(void)arg;
	xtc_rcu_read_lock();
	n = xtc_atomic_load_ptr(&g_oa_ptr, xtc_mo_acquire);
	xtc_atomic_store_i32(&g_oa_r_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_oa_r_go, xtc_mo_seq_cst))
		sched_yield();
	if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) != ST_LIVE)
		xtc_atomic_store_i32(&g_oa_bad, 1, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	return NULL;
}

static void *
oa_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_retire_async_others_advance(const MunitParameter p[], void *d)
{
	struct timespec ms = { 0, 1000 * 1000 };
	pthread_t r, t1, t2;
	struct ra_node *x, *y;
	uint64_t e;
	int i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_oa_y_in = g_oa_y_go = g_oa_r_in = g_oa_r_go = 0;
	g_oa_x_freed = g_oa_bad = 0;
	x = malloc(sizeof *x);
	y = malloc(sizeof *y);
	munit_assert_not_null(x);
	munit_assert_not_null(y);
	x->sentinel = ST_LIVE;
	y->sentinel = ST_LIVE;
	xtc_atomic_store_ptr(&g_oa_ptr, x, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_retire_async(y, oa_y_free), ==, XTC_OK);
	while (!xtc_atomic_load_i32(&g_oa_y_in, xtc_mo_seq_cst))
		sched_yield();
	munit_assert_int(pthread_create(&r, NULL, oa_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_oa_r_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_atomic_store_ptr(&g_oa_ptr, NULL, xtc_mo_seq_cst);
	e = xtc_rcu_current_epoch();
	munit_assert_int(xtc_rcu_retire_async(x, oa_x_free), ==, XTC_OK);
	munit_assert_int(pthread_create(&t1, NULL, oa_syncer, NULL), ==, 0);
	munit_assert_int(pthread_create(&t2, NULL, oa_syncer, NULL), ==, 0);
	while (xtc_rcu_current_epoch() < e + 2)
		sched_yield();
	xtc_atomic_store_i32(&g_oa_y_go, 1, xtc_mo_seq_cst);
	/* Long enough for a pass that does not wait to free X. */
	for (i = 0;
	     i < 100 && !xtc_atomic_load_i32(&g_oa_x_freed, xtc_mo_seq_cst);
	     i++)
		nanosleep(&ms, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oa_x_freed, xtc_mo_seq_cst), ==,
	    0);
	xtc_atomic_store_i32(&g_oa_r_go, 1, xtc_mo_seq_cst);
	pthread_join(r, NULL);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_oa_bad, xtc_mo_seq_cst), ==, 0);
	xtc_rcu_fini();
	munit_assert_int(xtc_atomic_load_i32(&g_oa_x_freed, xtc_mo_seq_cst), ==,
	    1);
	free(x);
	return MUNIT_OK;
}

/*
 * The same, unscripted: reader threads check the node they hold
 * throughout each read side, a writer swaps it every 20 us and hands
 * the old one to retire_async, and syncer threads loop
 * xtc_rcu_synchronize.  The free function poisons the node (they are
 * freed at the end), so a node freed under a reader reads as poisoned.
 * Runs 2 s.  With the reclaimer trusting the epoch's value, 20 of 20
 * runs of 2 s read a poisoned node on a 48-core x86-64 host (8 of 10 at
 * 1 s).
 */
#define AS_READERS 6
#define AS_SYNCERS 4
#define AS_SWAPS 40000
static struct ra_node *g_as_ptr;
static struct ra_node *g_as_nodes; /* AS_SWAPS + 1, freed at the end */
static int g_as_stop, g_as_bad;

static void
as_poison(void *p)
{
	struct ra_node *n = p;
	xtc_atomic_store_u64(&n->sentinel, ST_DEAD, xtc_mo_release);
}

static void *
as_reader(void *arg)
{
	struct ra_node *n;
	int k;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_as_stop, xtc_mo_acquire)) {
		xtc_rcu_read_lock();
		n = xtc_atomic_load_ptr(&g_as_ptr, xtc_mo_acquire);
		for (k = 0; k < 64; k++)
			if (xtc_atomic_load_u64(&n->sentinel, xtc_mo_acquire) !=
			    ST_LIVE) {
				xtc_atomic_fetch_add_i32(&g_as_bad, 1,
				    xtc_mo_relaxed);
				break;
			}
		xtc_rcu_read_unlock();
	}
	return NULL;
}

static void *
as_syncer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_as_stop, xtc_mo_acquire))
		xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_retire_async_stress(const MunitParameter p[], void *d)
{
	struct timespec gap = { 0, 20 * 1000 };
	pthread_t rd[AS_READERS], sy[AS_SYNCERS];
	struct ra_node *old;
	int64_t deadline;
	int i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_as_nodes = calloc(AS_SWAPS + 1, sizeof *g_as_nodes);
	munit_assert_not_null(g_as_nodes);
	for (i = 0; i <= AS_SWAPS; i++)
		g_as_nodes[i].sentinel = ST_LIVE;
	g_as_stop = g_as_bad = 0;
	xtc_atomic_store_ptr(&g_as_ptr, &g_as_nodes[0], xtc_mo_seq_cst);
	for (i = 0; i < AS_READERS; i++)
		munit_assert_int(pthread_create(&rd[i], NULL, as_reader, NULL),
		    ==, 0);
	for (i = 0; i < AS_SYNCERS; i++)
		munit_assert_int(pthread_create(&sy[i], NULL, as_syncer, NULL),
		    ==, 0);
	deadline = xtc_clock_mono() + 2LL * 1000 * 1000 * 1000;
	for (i = 1; i <= AS_SWAPS && xtc_clock_mono() < deadline &&
	     xtc_atomic_load_i32(&g_as_bad, xtc_mo_relaxed) == 0;
	     i++) {
		old = xtc_atomic_exchange_ptr(&g_as_ptr, &g_as_nodes[i],
		    xtc_mo_acq_rel);
		munit_assert_int(xtc_rcu_retire_async(old, as_poison), ==,
		    XTC_OK);
		nanosleep(&gap, NULL);
	}
	xtc_atomic_store_i32(&g_as_stop, 1, xtc_mo_release);
	for (i = 0; i < AS_READERS; i++)
		pthread_join(rd[i], NULL);
	for (i = 0; i < AS_SYNCERS; i++)
		pthread_join(sy[i], NULL);
	munit_assert_int(xtc_atomic_load_i32(&g_as_bad, xtc_mo_seq_cst), ==, 0);
	xtc_rcu_fini();
	free(g_as_nodes);
	return MUNIT_OK;
}

/*
 * A fiber that can never run again must not hold a grace period open.
 * Each route leaves a fiber inside a read side for good: it calls
 * xtc_exit_self there, it is killed parked there, its loop is destroyed
 * with it parked there, or it exits there and a new fiber reuses its
 * task struct for a balanced lock and unlock.  A kill or an exit unwinds
 * past read_unlock, and the loop's destroy freed a parked fiber without
 * its slot, so every later xtc_rcu_synchronize in the process waited
 * forever.  The synchronize runs on a helper thread with a 2 s deadline,
 * so a hang is a failure rather than a stuck test.  * The destroy route
 * also checks the case that is NOT released: a loop that has stopped but
 * still exists could run the parked fiber again, so a synchronize waits
 * for it until the loop is destroyed.
 *
 * The recycle route checks the struct really is reused (a spawn from the
 * loop's own thread takes it off the owner-only free list), then that
 * the new fiber's read side is visible: a synchronize must WAIT while it
 * is inside.  A struct that kept the dead fiber's nest > 0 would hide
 * the new reader from synchronize, because its read_lock would not be
 * the outermost and would publish no epoch, and the object it is reading
 * would be freed under it.
 */
static xtc_pid_t g_dg_victim;
static int g_dg_in, g_dg_synced, g_dg_reading, g_dg_release;
static xtc_task_t *g_dg_dead_task, *g_dg_new_task;

static void
dg_exit_inside(void *arg)
{
	(void)arg;
	g_dg_dead_task = __xtc_current_task();
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_dg_in, 1, xtc_mo_release);
	(void)xtc_exit_self(0);
}

static void
dg_park_inside(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_dg_in, 1, xtc_mo_release);
	for (;;)
		(void)xtc_proc_sleep(1000LL * 1000 * 1000);
}

static void
dg_killer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_dg_in, xtc_mo_acquire))
		xtc_yield();
	(void)xtc_exit_pid(g_dg_victim, 9);
}

static void
dg_stopper(void *arg)
{
	while (!xtc_atomic_load_i32(&g_dg_in, xtc_mo_acquire))
		xtc_yield();
	(void)xtc_loop_stop(arg);
}

/* Inside a read side until the test releases it. */
static void
dg_recycled_reader(void *arg)
{
	(void)arg;
	g_dg_new_task = __xtc_current_task();
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_dg_reading, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_dg_release, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000LL * 1000);
	xtc_rcu_read_unlock();
}

/*
 * On the loop: let a fiber exit inside a read side, then spawn a reader
 * once its struct is back on the free list.  Both spawns run on the
 * loop's own thread, so the second takes the first's struct off the
 * owner-only free list, which is what makes this a real recycle.  A
 * failed spawn sets g_dg_reading to -1, so the test fails instead of
 * waiting for a reader that never starts.
 */
static void
dg_recycle_parent(void *arg)
{
	int i;

	if (xtc_proc_spawn(arg, dg_exit_inside, NULL, NULL, NULL) != XTC_OK) {
		xtc_atomic_store_i32(&g_dg_reading, -1, xtc_mo_release);
		return;
	}
	while (!xtc_atomic_load_i32(&g_dg_in, xtc_mo_acquire))
		xtc_yield();
	for (i = 0; i < 10; i++)
		xtc_yield();
	if (xtc_proc_spawn(arg, dg_recycled_reader, NULL, NULL, NULL) != XTC_OK)
		xtc_atomic_store_i32(&g_dg_reading, -1, xtc_mo_release);
}

static void *
dg_loop_runner(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}

static void *
dg_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	xtc_atomic_store_i32(&g_dg_synced, 1, xtc_mo_release);
	return NULL;
}

/* Start a synchronize on a helper thread. */
static pthread_t
dg_sync_start(void)
{
	pthread_t th;

	xtc_atomic_store_i32(&g_dg_synced, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dg_syncer, NULL), ==, 0);
	return th;
}

/* 1 (and the helper joined) if its synchronize returns within ms. */
static int
dg_sync_wait(pthread_t th, int64_t ms)
{
	int64_t deadline = xtc_clock_mono() + ms * 1000 * 1000;

	while (!xtc_atomic_load_i32(&g_dg_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_dg_synced, xtc_mo_acquire))
		return 0;
	pthread_join(th, NULL);
	return 1;
}

static MunitResult
dg_route(const MunitParameter p[], void *d)
{
	const char *route = munit_parameters_get(p, "route");
	xtc_loop_t *l = NULL;
	pthread_t th, lt;
	int started = 0, hidden;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_dg_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dg_reading, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_dg_release, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	if (strcmp(route, "exit") == 0) {
		munit_assert_int(xtc_proc_spawn(l, dg_exit_inside, NULL, NULL,
		                     NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	} else if (strcmp(route, "recycle") == 0) {
		/*
		 * The loop runs on its own thread here, so the reader can
		 * sit inside its read side while this thread synchronizes.
		 */
		munit_assert_int(xtc_proc_spawn(l, dg_recycle_parent, l, NULL,
		                     NULL),
		    ==, XTC_OK);
		munit_assert_int(pthread_create(&lt, NULL, dg_loop_runner, l),
		    ==, 0);
		while (!xtc_atomic_load_i32(&g_dg_reading, xtc_mo_acquire))
			sched_yield();
		munit_assert_int(xtc_atomic_load_i32(&g_dg_reading,
		                     xtc_mo_acquire),
		    ==, 1);
		munit_assert_ptr_equal(g_dg_new_task, g_dg_dead_task);
		th = dg_sync_start();
		hidden = dg_sync_wait(th, 200);
		xtc_atomic_store_i32(&g_dg_release, 1, xtc_mo_release);
		munit_assert_int(pthread_join(lt, NULL), ==, 0);
		if (hidden)
			munit_error("route recycle: synchronize returned while "
			            "the reader on a recycled task was inside");
		started = 1;
	} else if (strcmp(route, "kill") == 0) {
		munit_assert_int(xtc_proc_spawn(l, dg_park_inside, NULL, NULL,
		                     &g_dg_victim),
		    ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(l, dg_killer, NULL, NULL, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	} else {
		munit_assert_int(xtc_proc_spawn(l, dg_park_inside, NULL, NULL,
		                     NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(l, dg_stopper, l, NULL, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
		/* Halted, not destroyed: the loop could run the fiber again,
		 * so its read side stands.  The caller must end its readers
		 * before it synchronizes. */
		th = dg_sync_start();
		munit_assert_false(dg_sync_wait(th, 200));
		xtc_loop_destroy(l);
		l = NULL;
		started = 1;
	}
	munit_assert_true(xtc_atomic_load_i32(&g_dg_in, xtc_mo_acquire));
	if (!started)
		th = dg_sync_start();
	if (!dg_sync_wait(th, 2000)) {
		(void)pthread_detach(th);
		munit_errorf("route %s: a dead fiber's read side held off "
		             "xtc_rcu_synchronize for 2 s",
		    route);
	}
	if (l != NULL)
		xtc_loop_destroy(l);
	xtc_rcu_fini();
	return MUNIT_OK;
}

static char *dg_routes[] = { "exit", "kill", "destroy", "recycle", NULL };
static MunitParameterEnum dg_params[] = { { "route", dg_routes },
	{ NULL, NULL } };

/*
 * xtc_rcu_retire_async keeps at most 65,536 records pending, and above
 * that returns XTC_E_AGAIN at once, never waiting for a grace period.
 * The shape that a waiting call would deadlock: the retiring thread
 * holds lock L, a reader inside its read side waits for L, and the list
 * is at the mark (the reader holds every grace period off).  The call
 * must return XTC_E_AGAIN promptly and leave p with the caller; once the
 * retirer drops L and the reader leaves, everything retired is freed and
 * retire_async accepts again.  A version that reclaimed inline above
 * the mark hung here.
 */
#define RB_MARK (64 * 1024)
static pthread_mutex_t g_rb_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_rb_in, g_rb_freed, g_rb_done, g_rb_again;
static int64_t g_rb_again_ns;

static void
rb_free(void *p)
{
	(void)p;
	xtc_atomic_fetch_add_i32(&g_rb_freed, 1, xtc_mo_relaxed);
}

static void *
rb_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_rb_in, 1, xtc_mo_seq_cst);
	(void)pthread_mutex_lock(&g_rb_lock);
	(void)pthread_mutex_unlock(&g_rb_lock);
	xtc_rcu_read_unlock();
	return NULL;
}

static void *
rb_retirer(void *arg)
{
	static char objs[RB_MARK + 1];
	int64_t t0;
	int i;
	(void)arg;
	for (i = 0; i < RB_MARK; i++)
		if (xtc_rcu_retire_async(&objs[i], rb_free) != XTC_OK)
			break;
	t0 = xtc_clock_mono();
	g_rb_again = xtc_rcu_retire_async(&objs[RB_MARK], rb_free);
	g_rb_again_ns = xtc_clock_mono() - t0;
	xtc_atomic_store_i32(&g_rb_done, i, xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_retire_async_bound(const MunitParameter p[], void *d)
{
	static char extra;
	int64_t deadline;
	pthread_t rd, rt;
	int rc;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_rb_in = g_rb_freed = g_rb_done = 0;
	(void)pthread_mutex_lock(&g_rb_lock); /* the retirer's L, held */
	munit_assert_int(pthread_create(&rd, NULL, rb_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_rb_in, xtc_mo_seq_cst))
		sched_yield();
	munit_assert_int(pthread_create(&rt, NULL, rb_retirer, NULL), ==, 0);
	deadline = xtc_clock_mono() + 5LL * 1000 * 1000 * 1000;
	while (xtc_atomic_load_i32(&g_rb_done, xtc_mo_seq_cst) == 0 &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_rb_done, xtc_mo_seq_cst) == 0) {
		(void)pthread_detach(rt);
		munit_error(
		    "retire_async above the mark waited for a grace "
		    "period behind a reader blocked on the caller's lock");
	}
	pthread_join(rt, NULL);
	munit_assert_int(g_rb_done, ==, RB_MARK);
	munit_assert_int(g_rb_again, ==, XTC_E_AGAIN);
	munit_assert_int64(g_rb_again_ns, <, 100 * 1000 * 1000);
	munit_assert_int(xtc_atomic_load_i32(&g_rb_freed, xtc_mo_seq_cst), ==,
	    0);
	(void)pthread_mutex_unlock(&g_rb_lock);
	pthread_join(rd, NULL);
	/* The reader is gone: the reclaimer frees the backlog, and then the
	 * list takes records again. */
	deadline = xtc_clock_mono() + 5LL * 1000 * 1000 * 1000;
	while (xtc_atomic_load_i32(&g_rb_freed, xtc_mo_seq_cst) < RB_MARK &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	munit_assert_int(xtc_atomic_load_i32(&g_rb_freed, xtc_mo_seq_cst), ==,
	    RB_MARK);
	rc = xtc_rcu_retire_async(&extra, rb_free);
	munit_assert_int(rc, ==, XTC_OK);
	xtc_rcu_fini();
	munit_assert_int(xtc_atomic_load_i32(&g_rb_freed, xtc_mo_seq_cst), ==,
	    RB_MARK + 1);
	return MUNIT_OK;
}

/*
 * Domains (davros report 21.8 point 3).  Each of these fails on a build
 * where the epoch, the registry or the retire buckets are shared: the
 * isolation case hangs instead of returning, the retire case frees on the
 * wrong domain's grace period, and the slot case corrupts the two read
 * sides' nesting.
 */

static int g_dom_freed;
static void
dom_free(void *p)
{
	(void)p;
	xtc_atomic_fetch_add_i32(&g_dom_freed, 1, xtc_mo_relaxed);
}

/* A thread that synchronizes one domain once, and says when it returned. */
struct dom_sync {
	xtc_rcu_domain_t *d;
	int done;
};

static void *
dom_syncer(void *arg)
{
	struct dom_sync *s = arg;
	xtc_rcu_domain_synchronize(s->d);
	xtc_atomic_store_i32(&s->done, 1, xtc_mo_release);
	return NULL;
}

/* Wait up to ns for s->done; returns what it ended up as. */
static int
dom_wait_done(struct dom_sync *s, int64_t ns)
{
	int64_t deadline = xtc_clock_mono() + ns;
	while (!xtc_atomic_load_i32(&s->done, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	return xtc_atomic_load_i32(&s->done, xtc_mo_acquire);
}

/*
 * THE FEATURE: a reader of domain B does not hold up a grace period of
 * domain A, and A's own reader does.  Both halves matter -- the first is
 * what davros asked for, and the second is what makes the first safe.
 */
static MunitResult
test_domain_isolation(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	struct dom_sync s;
	pthread_t th;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);
	munit_assert_not_null(a);
	munit_assert_not_null(b);
	munit_assert_ptr_not_equal(a, b);

	/* A long read side on B.  A's grace period must not wait for it. */
	xtc_rcu_domain_read_lock(b);
	s.d = a;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	/* And A's grace period DOES wait for A's own reader. */
	xtc_rcu_domain_read_lock(a);
	s.d = a;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 200LL * 1000 * 1000));
	xtc_rcu_domain_read_unlock(a);
	munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	xtc_rcu_domain_read_unlock(b);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A record retired on A is freed by A's grace periods, and a reader of B
 * does not hold it; a record retired on B is not freed by A's.
 */
static MunitResult
test_domain_retire(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	static int obj_a, obj_b;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);
	xtc_atomic_store_i32(&g_dom_freed, 0, xtc_mo_seq_cst);

	xtc_rcu_domain_retire(a, &obj_a, dom_free);
	xtc_rcu_domain_retire(b, &obj_b, dom_free);
	/* A's grace periods free A's record and leave B's alone. */
	for (i = 0; i < 4; i++)
		xtc_rcu_domain_synchronize(a);
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 1);
	for (i = 0; i < 4; i++)
		xtc_rcu_domain_synchronize(b);
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 2);

	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Two read sides on two domains OVERLAP on one thread, which is the case
 * the per-(reader, domain) slot exists for.  With one slot shared between
 * the domains, the inner read_lock finds the outer's slot -- which is on
 * the OUTER domain's registry and carries the outer domain's epoch -- so
 * the inner domain's grace period never sees a reader at all and returns
 * while that read side is open.  That is a use-after-free, so the test
 * asserts BOTH domains hold their own period while their own read side is
 * open, with the inner one checked first.
 */
static MunitResult
test_domain_overlap(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	struct dom_sync s;
	pthread_t th;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);

	xtc_rcu_domain_read_lock(a);  /* outer */
	xtc_rcu_domain_read_lock(b);  /* inner, on the other domain */

	/* The INNER domain's period must wait: this is the one a shared
	 * slot loses, because the slot it would find is on A's registry. */
	s.d = b;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 200LL * 1000 * 1000));
	xtc_rcu_domain_read_unlock(b);
	munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	/* And the outer one still does, after the inner read side ended:
	 * a shared slot's nesting would have been cleared by that unlock. */
	s.d = a;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 200LL * 1000 * 1000));
	xtc_rcu_domain_read_unlock(a);
	munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);

	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * One thread reading many domains at once: more than the 4 the design
 * keeps inline, so the slot lookup walks the thread's own list.  Every
 * domain's grace period must wait for its own read side and no other's.
 */
#define DOM_MANY 8
static MunitResult
test_domain_many_per_reader(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *dm[DOM_MANY];
	struct dom_sync s;
	pthread_t th;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	for (i = 0; i < DOM_MANY; i++) {
		dm[i] = NULL;
		munit_assert_int(xtc_rcu_domain_create(&dm[i]), ==, XTC_OK);
	}
	for (i = 0; i < DOM_MANY; i++)
		xtc_rcu_domain_read_lock(dm[i]);
	/* Release them one at a time; each release lets exactly that
	 * domain's grace period through, and no earlier one's. */
	for (i = 0; i < DOM_MANY; i++) {
		s.d = dm[i];
		xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
		munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s),
		    ==, 0);
		munit_assert_false(dom_wait_done(&s, 100LL * 1000 * 1000));
		xtc_rcu_domain_read_unlock(dm[i]);
		munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
		munit_assert_int(pthread_join(th, NULL), ==, 0);
	}
	for (i = 0; i < DOM_MANY; i++)
		munit_assert_int(xtc_rcu_domain_destroy(dm[i]), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* The cap: XTC_E_AGAIN at 64 (the default domain included), and a slot
 * reused after a destroy. */
static MunitResult
test_domain_cap(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *dm[64], *extra = NULL;
	int i, n = 0;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(NULL), ==, XTC_E_INVAL);
	for (i = 0; i < 64; i++) {
		dm[i] = NULL;
		if (xtc_rcu_domain_create(&dm[i]) != XTC_OK)
			break;
		n++;
	}
	/* 64 elements, one of them the default domain. */
	munit_assert_int(n, ==, 63);
	munit_assert_int(xtc_rcu_domain_create(&extra), ==, XTC_E_AGAIN);
	munit_assert_null(extra);
	/* Give one back; the next create takes that element. */
	munit_assert_int(xtc_rcu_domain_destroy(dm[7]), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&extra), ==, XTC_OK);
	munit_assert_ptr_equal(extra, dm[7]);
	dm[7] = extra;
	/* A second destroy of the same handle is refused, as is the
	 * default domain's. */
	munit_assert_int(xtc_rcu_domain_destroy(dm[3]), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(dm[3]), ==, XTC_E_INVAL);
	munit_assert_int(xtc_rcu_domain_destroy(NULL), ==, XTC_E_INVAL);
	for (i = 0; i < n; i++)
		if (i != 3)
			munit_assert_int(xtc_rcu_domain_destroy(dm[i]), ==,
			    XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A recycled element must not free a record of the domain that held it
 * before.  The epoch therefore carries over rather than restarting:
 * retire on A, destroy A without draining that record (which destroy does
 * drain, so the record is gone), then create B on A's element and check
 * that B's first grace periods free nothing of A's.  What this really
 * pins is the carry-over, by retiring on A, letting destroy drain it, and
 * asserting the new domain's epoch did not go back to the start.
 */
static MunitResult
test_domain_recycle_epoch(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	static int obj;
	uint64_t e_a, e_b;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	xtc_atomic_store_i32(&g_dom_freed, 0, xtc_mo_seq_cst);
	for (i = 0; i < 8; i++)
		xtc_rcu_domain_synchronize(a);
	xtc_rcu_domain_retire(a, &obj, dom_free);
	e_a = xtc_rcu_domain_current_epoch(a);
	munit_assert_uint64(e_a, >, 8);
	/* destroy drains it, so the record is freed by A's own period. */
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 1);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);
	munit_assert_ptr_equal(b, a); /* the same element */
	e_b = xtc_rcu_domain_current_epoch(b);
	munit_assert_uint64(e_b, >=, e_a);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* destroy DRAINS a retirement rather than refusing: the free function has
 * run by the time it returns. */
static MunitResult
test_domain_destroy_drains(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL;
	static int obj1, obj2;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	xtc_atomic_store_i32(&g_dom_freed, 0, xtc_mo_seq_cst);
	xtc_rcu_domain_retire(a, &obj1, dom_free);
	xtc_rcu_domain_retire(a, &obj2, dom_free);
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 0);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 2);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* The one thing destroy refuses: a read side still open on the domain.
 * It must not wait for a reader it cannot reach. */
static MunitResult
test_domain_destroy_reader(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	xtc_rcu_domain_read_lock(a);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_E_STATE);
	/* The handle is still valid and the domain still works. */
	xtc_rcu_domain_read_unlock(a);
	xtc_rcu_domain_synchronize(a);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* A NULL domain is the default domain, so the domain calls and the global
 * ones are interchangeable on it. */
static MunitResult
test_domain_null_is_default(const MunitParameter p[], void *d)
{
	static int obj;
	uint64_t e;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	e = xtc_rcu_current_epoch();
	munit_assert_uint64(xtc_rcu_domain_current_epoch(NULL), ==, e);
	/* Lock with one spelling, unlock with the other. */
	xtc_rcu_domain_read_lock(NULL);
	xtc_rcu_read_unlock();
	xtc_rcu_read_lock();
	xtc_rcu_domain_read_unlock(NULL);
	/* Retire through the domain call on NULL, reclaim with the global
	 * synchronize. */
	xtc_atomic_store_i32(&g_dom_freed, 0, xtc_mo_seq_cst);
	xtc_rcu_domain_retire(NULL, &obj, dom_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_synchronize();
	munit_assert_int(xtc_atomic_load_i32(&g_dom_freed, xtc_mo_seq_cst),
	    ==, 1);
	xtc_rcu_domain_synchronize(NULL);
	munit_assert_uint64(xtc_rcu_current_epoch(), >, e);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * RECYCLING, against a reader that cached the OLD domain's (domain, slot)
 * pair.  This is the one thing a fixed array of reused structs has to get
 * right.  Thread T reads domain A, so its cache names A's element; A is
 * destroyed; a create hands the SAME element back as A'; T reads A' again.
 * The cache hits, because the element address and the registry generation
 * both match, and that is correct: the slot is still on this element's
 * registry with active_epoch 0.  So A' must honour T's read side exactly as
 * A did.
 *
 * Three arms: a plain thread; a thread with xtc_rcu_fini between the two
 * reads, which frees every slot and bumps the generation, so the cache MUST
 * miss rather than reuse a freed record (a use-after-free under ASan); and
 * a fiber, whose cache lives on its task struct rather than in a
 * thread-local, and whose task struct is recycled too.
 */
static int g_rc_reading, g_rc_release, g_rc_fiber_done;
static xtc_rcu_domain_t *g_rc_dom;

/* Hold a read side on g_rc_dom until the test releases it. */
static void
rc_fiber_reader(void *arg)
{
	(void)arg;
	xtc_rcu_domain_read_lock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_reading, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_rc_release, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000LL * 1000);
	xtc_rcu_domain_read_unlock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_fiber_done, 1, xtc_mo_release);
}

/* Warm the fiber's cache on g_rc_dom's element, then stop the loop. */
static void
rc_fiber_warm(void *arg)
{
	xtc_rcu_domain_read_lock(g_rc_dom);
	xtc_rcu_domain_read_unlock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_reading, 1, xtc_mo_release);
	(void)xtc_loop_stop(arg);
}

/* One (create, read, destroy, create, read-while-a-writer-waits) cycle on
 * the calling thread. */
static void
rc_thread_arm(void)
{
	xtc_rcu_domain_t *a = NULL, *a2 = NULL;
	struct dom_sync s;
	pthread_t th;

	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	xtc_rcu_domain_read_lock(a);   /* caches (a, slot) on this thread */
	xtc_rcu_domain_read_unlock(a);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a2), ==, XTC_OK);
	munit_assert_ptr_equal(a2, a); /* the same element, recycled */
	/* The cached pair now names A', and A' must honour the read side. */
	xtc_rcu_domain_read_lock(a2);
	s.d = a2;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 200LL * 1000 * 1000));
	xtc_rcu_domain_read_unlock(a2);
	munit_assert_true(dom_wait_done(&s, 2000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(xtc_rcu_domain_destroy(a2), ==, XTC_OK);
}

/*
 * The generation arm's reader thread: read the domain g_rc_dom names, so
 * this thread's cache holds that element's slot; wait for the main thread
 * to run xtc_rcu_fini and recycle the domain; then read again and hold it.
 *
 * It has to be ANOTHER thread, and that is the point of this arm.  fini
 * clears __rcu_self.slot on ITS OWN thread, so a same-thread sequence is
 * caught by the NULL check and never reaches the generation compare.  Here
 * the slot pointer in this thread's cache survives the fini that FREED the
 * record, so the registry generation is the only thing standing between the
 * cache and a freed slot.
 */
static void *
rc_gen_reader(void *arg)
{
	(void)arg;
	xtc_rcu_domain_read_lock(g_rc_dom);          /* caches (dom, slot) */
	xtc_rcu_domain_read_unlock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_reading, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_rc_release, xtc_mo_acquire))
		sched_yield();
	/* g_rc_dom now names the RECYCLED element, and this thread's cached
	 * slot pointer names a record fini freed. */
	xtc_rcu_domain_read_lock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_reading, 2, xtc_mo_release);
	while (xtc_atomic_load_i32(&g_rc_release, xtc_mo_acquire) < 2)
		sched_yield();
	xtc_rcu_domain_read_unlock(g_rc_dom);
	xtc_atomic_store_i32(&g_rc_fiber_done, 1, xtc_mo_release);
	return NULL;
}

static MunitResult
test_domain_recycle_cached_slot(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *a2 = NULL;
	struct dom_sync s;
	pthread_t th, lt, rt;
	xtc_loop_t *l = NULL;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	rc_thread_arm();

	/*
	 * The generation arm: xtc_rcu_fini on ANOTHER thread between the
	 * reader's two reads.  fini frees every slot and bumps the registry
	 * generation, so the reader's cached pair names a FREED record; the
	 * generation compare is what makes the fast path miss it and
	 * register afresh.  If it did not, the reader's read side would sit
	 * in a record that is on no registry, so the recycled domain's
	 * writer would not wait for it -- which is what this arm checks,
	 * behaviourally, rather than relying on a sanitizer seeing into the
	 * rcu slab.
	 */
	a = NULL;
	a2 = NULL;
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	g_rc_dom = a;
	xtc_atomic_store_i32(&g_rc_reading, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rc_release, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rc_fiber_done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&rt, NULL, rc_gen_reader, NULL), ==, 0);
	while (xtc_atomic_load_i32(&g_rc_reading, xtc_mo_acquire) < 1)
		sched_yield();
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	xtc_rcu_fini();           /* frees the reader's slot, bumps the gen */
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a2), ==, XTC_OK);
	munit_assert_ptr_equal(a2, a);
	g_rc_dom = a2;
	xtc_atomic_store_i32(&g_rc_release, 1, xtc_mo_release);
	while (xtc_atomic_load_i32(&g_rc_reading, xtc_mo_acquire) < 2)
		sched_yield();
	/* The reader holds a read side on A'.  A' 's writer must wait. */
	s.d = a2;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 300LL * 1000 * 1000));
	xtc_atomic_store_i32(&g_rc_release, 2, xtc_mo_release);
	munit_assert_true(dom_wait_done(&s, 3000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(pthread_join(rt, NULL), ==, 0);
	munit_assert_int(xtc_rcu_domain_destroy(a2), ==, XTC_OK);

	/*
	 * The fiber arm, whose cache lives on its task struct rather than in
	 * a thread-local.  One loop run warms the cache on the domain, the
	 * domain is recycled between the runs, and the second run's fiber
	 * holds a read side on the recycled element while a writer waits.
	 * The task struct is recycled too, so the second fiber may well be
	 * handed the first one's.
	 */
	a = NULL;
	a2 = NULL;
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	g_rc_dom = a;
	xtc_atomic_store_i32(&g_rc_reading, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, rc_fiber_warm, l, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	munit_assert_true(xtc_atomic_load_i32(&g_rc_reading, xtc_mo_acquire));
	xtc_loop_destroy(l);

	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a2), ==, XTC_OK);
	munit_assert_ptr_equal(a2, a);
	g_rc_dom = a2;
	xtc_atomic_store_i32(&g_rc_reading, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rc_release, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rc_fiber_done, 0, xtc_mo_seq_cst);
	l = NULL;
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, rc_fiber_reader, NULL, NULL, NULL),
	    ==, XTC_OK);
	/* The reader fiber sleeps inside its read side, so the loop run
	 * returns only once the test releases it: drive the loop from one
	 * thread while this one checks that A' 's writer waits. */
	munit_assert_int(pthread_create(&lt, NULL, dg_loop_runner, l), ==, 0);
	while (!xtc_atomic_load_i32(&g_rc_reading, xtc_mo_acquire))
		sched_yield();
	s.d = a2;
	xtc_atomic_store_i32(&s.done, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&th, NULL, dom_syncer, &s), ==, 0);
	munit_assert_false(dom_wait_done(&s, 200LL * 1000 * 1000));
	xtc_atomic_store_i32(&g_rc_release, 1, xtc_mo_release);
	munit_assert_true(dom_wait_done(&s, 3000LL * 1000 * 1000));
	munit_assert_int(pthread_join(th, NULL), ==, 0);
	munit_assert_int(pthread_join(lt, NULL), ==, 0);
	munit_assert_true(xtc_atomic_load_i32(&g_rc_fiber_done,
	    xtc_mo_acquire));
	xtc_loop_destroy(l);
	munit_assert_int(xtc_rcu_domain_destroy(a2), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * The reclaimer, per domain.  Three properties, each its own case:
 * a batch is freed on its OWN domain's grace period; a domain whose reader
 * never leaves does not starve another domain's reclamation; and the
 * records of several domains all get freed.
 */
static int g_ra_freed_a, g_ra_freed_b;
static void
ra_free_a(void *p)
{
	(void)p;
	xtc_atomic_fetch_add_i32(&g_ra_freed_a, 1, xtc_mo_relaxed);
}
static void
ra_free_b(void *p)
{
	(void)p;
	xtc_atomic_fetch_add_i32(&g_ra_freed_b, 1, xtc_mo_relaxed);
}

/* Wait up to ns for *flag to reach want; returns what it reached. */
static int
ra_wait_count(int *flag, int want, int64_t ns)
{
	int64_t deadline = xtc_clock_mono() + ns;
	while (xtc_atomic_load_i32(flag, xtc_mo_seq_cst) < want &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	return xtc_atomic_load_i32(flag, xtc_mo_seq_cst);
}

/*
 * THE STARVATION PROPERTY, which is what the rotation and the bounded
 * drain exist for.  A read side on domain A is held open for the whole
 * test, with a record retired on A behind it; a record retired on B must
 * still be freed.  Without the rotation the reclaimer blocks in A's drain
 * for ever and B's record leaks; with it, B's reclamation is independent.
 *
 * It also checks the other half: A's record is NOT freed while A's reader
 * is inside (that would be the use-after-free), and IS freed once it
 * leaves.
 */
static MunitResult
test_domain_async_no_starve(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	static int obj_a, obj_b, obj_b2;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed_a, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ra_freed_b, 0, xtc_mo_seq_cst);

	/* A's reader, held open: this is the domain that cannot drain. */
	xtc_rcu_domain_read_lock(a);
	munit_assert_int(xtc_rcu_domain_retire_async(a, &obj_a, ra_free_a), ==,
	    XTC_OK);
	/* B's records must be freed anyway, and more than once, so a single
	 * lucky pass before A's reader arrived cannot explain it. */
	munit_assert_int(xtc_rcu_domain_retire_async(b, &obj_b, ra_free_b), ==,
	    XTC_OK);
	munit_assert_int(ra_wait_count(&g_ra_freed_b, 1,
	    5000LL * 1000 * 1000), ==, 1);
	munit_assert_int(xtc_rcu_domain_retire_async(b, &obj_b2, ra_free_b), ==,
	    XTC_OK);
	munit_assert_int(ra_wait_count(&g_ra_freed_b, 2,
	    5000LL * 1000 * 1000), ==, 2);
	/* And A's record is still held, because A's reader is inside. */
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed_a, xtc_mo_seq_cst),
	    ==, 0);

	/* Let A's reader go: A's record is freed too. */
	xtc_rcu_domain_read_unlock(a);
	munit_assert_int(ra_wait_count(&g_ra_freed_a, 1,
	    5000LL * 1000 * 1000), ==, 1);

	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A batch retired on A must be freed by a grace period of A.  The shape
 * that catches the wrong domain: a reader of A is inside when the record
 * is retired, so a reclaimer that proved its batch safe on ANY other
 * domain's period would free it under that reader.  Here B's periods are
 * made to run (a retire on B, repeatedly) while A's reader holds on.
 */
static MunitResult
test_domain_async_own_period(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL, *b = NULL;
	static int obj_a, obj_b[8];
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&b), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed_a, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ra_freed_b, 0, xtc_mo_seq_cst);

	xtc_rcu_domain_read_lock(a);
	munit_assert_int(xtc_rcu_domain_retire_async(a, &obj_a, ra_free_a), ==,
	    XTC_OK);
	/* Drive B hard: its grace periods come and go, and A's record must
	 * not ride on any of them. */
	for (i = 0; i < 8; i++) {
		munit_assert_int(xtc_rcu_domain_retire_async(b, &obj_b[i],
		    ra_free_b), ==, XTC_OK);
		xtc_rcu_domain_synchronize(b);
		xtc_rcu_domain_synchronize(b);
	}
	munit_assert_int(ra_wait_count(&g_ra_freed_b, 8,
	    5000LL * 1000 * 1000), ==, 8);
	/* B's eight are gone; A's one is not, because A's reader is in. */
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed_a, xtc_mo_seq_cst),
	    ==, 0);
	xtc_rcu_domain_read_unlock(a);
	munit_assert_int(ra_wait_count(&g_ra_freed_a, 1,
	    5000LL * 1000 * 1000), ==, 1);

	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(b), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* Records spread over many domains are all reclaimed: the rotation reaches
 * every domain, not just the first few. */
static MunitResult
test_domain_async_many(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *dm[DOM_MANY];
	static int obj[DOM_MANY];
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed_a, 0, xtc_mo_seq_cst);
	for (i = 0; i < DOM_MANY; i++) {
		dm[i] = NULL;
		munit_assert_int(xtc_rcu_domain_create(&dm[i]), ==, XTC_OK);
	}
	for (i = 0; i < DOM_MANY; i++)
		munit_assert_int(xtc_rcu_domain_retire_async(dm[i], &obj[i],
		    ra_free_a), ==, XTC_OK);
	munit_assert_int(ra_wait_count(&g_ra_freed_a, DOM_MANY,
	    10000LL * 1000 * 1000), ==, DOM_MANY);
	for (i = 0; i < DOM_MANY; i++)
		munit_assert_int(xtc_rcu_domain_destroy(dm[i]), ==, XTC_OK);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* destroy drains what retire_async left pending on that domain, so the
 * memory is gone when it returns (the davros sequence: unload, destroy). */
static MunitResult
test_domain_async_destroy_drains(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL;
	static int obj1, obj2;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed_a, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_domain_retire_async(a, &obj1, ra_free_a), ==,
	    XTC_OK);
	munit_assert_int(xtc_rcu_domain_retire_async(a, &obj2, ra_free_a), ==,
	    XTC_OK);
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	/* Not "eventually": by the time destroy returned. */
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed_a, xtc_mo_seq_cst),
	    ==, 2);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/* A NULL domain is the default domain here too, and the global
 * xtc_rcu_retire_async is the same list. */
static MunitResult
test_domain_async_null_is_default(const MunitParameter p[], void *d)
{
	static int obj1, obj2;
	(void)p; (void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed_a, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_domain_retire_async(NULL, &obj1, ra_free_a), ==,
	    XTC_OK);
	munit_assert_int(xtc_rcu_retire_async(&obj2, ra_free_a), ==, XTC_OK);
	munit_assert_int(ra_wait_count(&g_ra_freed_a, 2,
	    5000LL * 1000 * 1000), ==, 2);
	munit_assert_int(xtc_rcu_domain_retire_async(NULL, NULL, ra_free_a), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_rcu_domain_retire_async(NULL, &obj1, NULL), ==,
	    XTC_E_INVAL);
	xtc_rcu_fini();
	return MUNIT_OK;
}

#if !defined(_WIN32)
/* After fork() the child's retire_async starts its own reclaimer, which
 * also frees what was pending in the parent's copy. */
static MunitResult
test_retire_async_fork(const MunitParameter p[], void *d)
{
	struct timespec hold = { 0, 20 * 1000 * 1000 };
	struct ra_node *n;
	int status = -1;
	pid_t pid;
	(void)p;
	(void)d;

	/* TSan refuses to start a thread in the child of a multi-threaded
	 * fork (die_after_fork), which is what this tests. */
#if defined(__SANITIZE_THREAD__)
	return MUNIT_SKIP;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
	return MUNIT_SKIP;
#endif
#endif
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ra_freed, 0, xtc_mo_seq_cst);
	/* Start the parent's reclaimer, and leave one record pending behind
	 * a reader so the child inherits it. */
	xtc_rcu_read_lock();
	n = malloc(sizeof *n);
	munit_assert_not_null(n);
	n->sentinel = ST_LIVE;
	n->nested = 0;
	munit_assert_int(xtc_rcu_retire_async(n, ra_free), ==, XTC_OK);
	nanosleep(&hold, NULL); /* the reclaimer takes it and waits */
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		int64_t deadline = xtc_clock_mono() + 2LL * 1000 * 1000 * 1000;
		n = malloc(sizeof *n);
		xtc_rcu_read_unlock();
		if (n == NULL)
			_exit(2);
		n->sentinel = ST_LIVE;
		n->nested = 0;
		if (xtc_rcu_retire_async(n, ra_free) != XTC_OK)
			_exit(3);
		while (xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst) < 1 &&
		    xtc_clock_mono() < deadline)
			sched_yield();
		_exit(xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst) >= 1 ?
		        0 :
		        4);
	}
	xtc_rcu_read_unlock();
	munit_assert_int(waitpid(pid, &status, 0), ==, pid);
	munit_assert_true(WIFEXITED(status));
	munit_assert_int(WEXITSTATUS(status), ==, 0);
	xtc_rcu_fini();
	munit_assert_int(xtc_atomic_load_i32(&g_ra_freed, xtc_mo_seq_cst), ==,
	    1);
	return MUNIT_OK;
}

/*
 * S4b: the owner table's only concurrent write, under TSan.
 *
 * __rcu_owner_claim publishes a thread's entry as self and gen, then a
 * seq_cst fence, then the key, because the fork handler finds an entry
 * BY its key and so must never see one carrying a key before it names
 * the right rcu_self.  Every other thread's first registration scans
 * the same table under __rcu.lock at the same time.  That ordering is
 * exactly what TSan is for, it needs no fork at all -- and TSan saw
 * none of it, because it skips every fork case and no other case made
 * enough first registrations overlap.
 *
 * So: N threads whose FIRST rcu call is a read side, released from a
 * rendezvous so the claims collide, repeated so the window is hit more
 * than once.  Each round also forces a fresh claim by taking the
 * threads away and bringing new ones (a thread's entry is cleared at
 * exit, and the claim is once per thread).  No fork, so TSan runs it.
 *
 * It asserts behaviour too, not just the absence of a report: every
 * thread must come away with a working read side, and a synchronize
 * taken while they are all inside must wait for all of them.
 */
#define CR_THREADS 16
#define CR_ROUNDS 8
static int g_cr_at_gate, g_cr_open, g_cr_in, g_cr_go, g_cr_bad, g_cr_synced;

/* A rendezvous for CR_THREADS, spelled out rather than taken from
 * pthread_barrier_t, which is an optional POSIX feature macOS does not
 * have.  Each arrival counts itself in and spins until the last one
 * opens the gate, so every thread's first rcu call lands in the same
 * window. */
static void
cr_gate_wait(void)
{
	if (xtc_atomic_fetch_add_i32(&g_cr_at_gate, 1, xtc_mo_seq_cst) ==
	    CR_THREADS - 1)
		xtc_atomic_store_i32(&g_cr_open, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_cr_open, xtc_mo_seq_cst))
		sched_yield();
}

static void *
cr_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	xtc_atomic_store_i32(&g_cr_synced, 1, xtc_mo_release);
	return NULL;
}

static void *
cr_reader(void *arg)
{
	(void)arg;
	cr_gate_wait();
	xtc_rcu_read_lock(); /* this thread's first rcu call: claims */
	(void)xtc_atomic_fetch_add_i32(&g_cr_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_cr_go, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_unlock();
	/* A second bracket, so a slot left unusable by a torn claim shows
	 * up here rather than in the next round's noise. */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	return NULL;
}

static MunitResult
test_concurrent_registration(const MunitParameter p[], void *d)
{
	pthread_t th[CR_THREADS], sy;
	int64_t deadline;
	int r, i;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	for (r = 0; r < CR_ROUNDS; r++) {
		xtc_atomic_store_i32(&g_cr_at_gate, 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_cr_open, 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_cr_in, 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&g_cr_go, 0, xtc_mo_seq_cst);
		for (i = 0; i < CR_THREADS; i++)
			munit_assert_int(pthread_create(&th[i], NULL, cr_reader,
			                     NULL),
			    ==, 0);
		while (xtc_atomic_load_i32(&g_cr_in, xtc_mo_seq_cst) <
		    CR_THREADS)
			sched_yield();
		/* All CR_THREADS are inside a read side: a grace period must
		 * wait for every one of them, so a claim that lost a slot
		 * (or published a slot nobody scans) fails here. */
		xtc_atomic_store_i32(&g_cr_synced, 0, xtc_mo_seq_cst);
		munit_assert_int(pthread_create(&sy, NULL, cr_syncer, NULL),
		    ==, 0);
		deadline = xtc_clock_mono() + 150LL * 1000 * 1000;
		while (!xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire) &&
		    xtc_clock_mono() < deadline)
			sched_yield();
		if (xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire))
			g_cr_bad = 1;
		xtc_atomic_store_i32(&g_cr_go, 1, xtc_mo_seq_cst);
		for (i = 0; i < CR_THREADS; i++)
			munit_assert_int(pthread_join(th[i], NULL), ==, 0);
		munit_assert_int(pthread_join(sy, NULL), ==, 0);
		munit_assert_true(xtc_atomic_load_i32(&g_cr_synced,
		    xtc_mo_acquire));
	}
	if (g_cr_bad)
		munit_error("a grace period completed while 16 concurrently "
		            "registered readers were inside their read sides");
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * fork() and rcu's locks and slots.  Each child runs its part under a
 * 3 s alarm, so a child that hangs dies of SIGALRM and the parent sees
 * it.  fk_wait_child returns the child's exit code, or 100 + the signal
 * that killed it.
 */
static int
fk_wait_child(pid_t pid)
{
	int st = 0;

	munit_assert_int(waitpid(pid, &st, 0), ==, pid);
	if (WIFSIGNALED(st))
		return 100 + WTERMSIG(st);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

/* TSan cannot start a thread in the child of a multi-threaded fork
 * (die_after_fork); the tests whose child does skip under it. */
static int
fk_tsan(void)
{
#if defined(__SANITIZE_THREAD__)
	return 1;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
	return 1;
#else
	return 0;
#endif
#else
	return 0;
#endif
}

/* ASan cannot survive a fork taken while other threads allocate or
 * start: its quarantine and thread-registry locks are inherited held,
 * so the child wedges in them.  It reproduces with no libxtc at all
 * (REVIEW-rcufork 4c and its p8_asan_control.c), so a case whose parent
 * churns threads across the fork skips under ASan rather than chasing
 * it.  The B1 write such a case guards against is caught on the plain
 * build (see /fork_freed_task). */
static int
fk_asan(void)
{
#if defined(__SANITIZE_ADDRESS__)
	return 1;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
	return 1;
#else
	return 0;
#endif
#else
	return 0;
#endif
}

/*
 * Finding 13 (found by the case above): the owner-table entry's release
 * at thread exit raced every other thread's claim.
 *
 * __rcu_owner_release runs from the pthread key's destructor and wrote
 * the entry's key and self with no lock, while __rcu_owner_claim scans
 * the whole table under __rcu.lock.  TSan reports the race; the damage
 * it does is to lose an entry.  The release clears the key first, so a
 * claim can take that index as free and publish its own self, gen and
 * key into it, and then the release's second store wipes the NEW
 * owner's self.  The entry keeps a key and has no self, so a fork
 * handler skips it (that thread's child keeps nothing where it should
 * have kept its read sides) and the claim-time duplicate check reads it
 * as a dead thread's leftover rather than as a live duplicate.
 *
 * This forks while threads are exiting and claiming at once, so the
 * window is open at the instant of each fork, and asserts what a child
 * taken there must still do: keep the forking thread's read side (so a
 * grace period waits until it unlocks, and then completes).  The race
 * itself is what TSan sees on the probe; this is the behaviour.  It
 * runs on the plain build, where a lost entry costs the child its read
 * side and this case fails; ASan cannot run it (fk_asan above).
 */
#define FC_THREADS 12
#define FC_FORKS 12
static int g_fc_stop;

static void *
fc_churn(void *arg)
{
	(void)arg;
	/* One bracket then exit, so the claim and the destructor's release
	 * are most of what this thread does. */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	return NULL;
}

/* Keep FC_THREADS short-lived registering threads in flight until the
 * forks are done, each detached so its exit overlaps the next claim. */
static void *
fc_feeder(void *arg)
{
	pthread_t t;
	(void)arg;

	while (!xtc_atomic_load_i32(&g_fc_stop, xtc_mo_acquire)) {
		if (pthread_create(&t, NULL, fc_churn, NULL) != 0)
			break;
		(void)pthread_detach(t);
		sched_yield();
	}
	return NULL;
}

/* 0 when the child kept the read side it inherited. */
static int
fc_child(void)
{
	int64_t deadline;
	pthread_t s;

	alarm(20);
	xtc_atomic_store_i32(&g_cr_synced, 0, xtc_mo_seq_cst);
	if (pthread_create(&s, NULL, cr_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 200LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire))
		return 3; /* the inherited read side was dropped */
	xtc_rcu_read_unlock();
	deadline = xtc_clock_mono() + 5LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_cr_synced, xtc_mo_acquire))
		return 4; /* nothing released it */
	pthread_join(s, NULL);
	return 0;
}

static MunitResult
test_fork_during_churn(const MunitParameter p[], void *d)
{
	pthread_t fd[FC_THREADS];
	pid_t pid;
	int i;
	(void)p;
	(void)d;

	if (fk_tsan() || fk_asan())
		return MUNIT_SKIP;
#if defined(__linux__) && !defined(__GLIBC__)
	/* musl 1.2.5's fork() deadlocks against threads that are being
	 * created and exiting at the same moment (its thread-list lock),
	 * with no libxtc in the process: a plain-pthreads reproducer of this
	 * case's shape hangs every run.  Nothing here is the library's. */
	return MUNIT_SKIP;
#endif
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fc_stop, 0, xtc_mo_seq_cst);
	for (i = 0; i < FC_THREADS; i++)
		munit_assert_int(pthread_create(&fd[i], NULL, fc_feeder, NULL),
		    ==, 0);
	for (i = 0; i < FC_FORKS; i++) {
		xtc_rcu_read_lock(); /* the read side the child must keep */
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0)
			_exit(fc_child());
		munit_assert_int(fk_wait_child(pid), ==, 0);
		xtc_rcu_read_unlock();
	}
	xtc_atomic_store_i32(&g_fc_stop, 1, xtc_mo_release);
	for (i = 0; i < FC_THREADS; i++)
		munit_assert_int(pthread_join(fd[i], NULL), ==, 0);
	xtc_rcu_fini();
	return MUNIT_OK;
}


/*
 * A process that never calls xtc_rcu_retire_async forks while a writer
 * is parked behind a long reader and other threads churn short read
 * sides (REVIEW-rcusup2 B-S1).  The handlers used to be registered only
 * by retire_async, so the child could inherit the park lock or
 * __rcu.lock held, and hang in its first read side or unlock (42-48 of
 * 100 children then; 2 of 100 after the A-B2 fix cut the traffic).
 */
#define FK_CHURN 16
#define FK_FORKS 100
static int g_fk_stop;

static void *
fk_churner(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_fk_stop, xtc_mo_acquire)) {
		xtc_rcu_read_lock();
		xtc_rcu_read_unlock();
	}
	return NULL;
}

static void *
fk_long_reader(void *arg)
{
	struct timespec hold = { 0, 5 * 1000 * 1000 }, gap = { 0, 200 * 1000 };
	(void)arg;
	while (!xtc_atomic_load_i32(&g_fk_stop, xtc_mo_acquire)) {
		xtc_rcu_read_lock();
		nanosleep(&hold, NULL);
		xtc_rcu_read_unlock();
		nanosleep(&gap, NULL);
	}
	return NULL;
}

static void *
fk_writer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_fk_stop, xtc_mo_acquire))
		xtc_rcu_synchronize();
	return NULL;
}

static MunitResult
test_fork_parked_writer(const MunitParameter p[], void *d)
{
	pthread_t ch[FK_CHURN], lr, wr;
	struct timespec settle = { 0, 50 * 1000 * 1000 };
	int i, k, hung = 0;
	pid_t pid;
	(void)p;
	(void)d;

	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fk_stop, 0, xtc_mo_seq_cst);
	for (i = 0; i < FK_CHURN; i++)
		munit_assert_int(pthread_create(&ch[i], NULL, fk_churner, NULL),
		    ==, 0);
	munit_assert_int(pthread_create(&lr, NULL, fk_long_reader, NULL), ==,
	    0);
	munit_assert_int(pthread_create(&wr, NULL, fk_writer, NULL), ==, 0);
	nanosleep(&settle, NULL);
	for (i = 0; i < FK_FORKS; i++) {
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0) {
			alarm(3);
			for (k = 0; k < 1000; k++) {
				xtc_rcu_read_lock();
				xtc_rcu_read_unlock();
			}
			xtc_rcu_synchronize();
			_exit(0);
		}
		if (fk_wait_child(pid) != 0)
			hung++;
	}
	xtc_atomic_store_i32(&g_fk_stop, 1, xtc_mo_release);
	for (i = 0; i < FK_CHURN; i++)
		pthread_join(ch[i], NULL);
	pthread_join(lr, NULL);
	pthread_join(wr, NULL);
	xtc_rcu_fini();
	munit_assert_int(hung, ==, 0);
	return MUNIT_OK;
}

/*
 * Another thread is inside a read side when the process forks
 * (REVIEW-rcusup2 B-S2).  That thread does not exist in the child, so
 * its slot is no reader there: the child's synchronize must return, and
 * its retire_async must be freed.  Both used to wait forever.  The
 * forking thread's own read side, by contrast, stands in the child
 * until the child unlocks it.
 */
static int g_fs_in, g_fs_go, g_fs_freed;

static void *
fs_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_fs_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_fs_go, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_unlock();
	return NULL;
}

static void
fs_free(void *p)
{
	free(p);
	xtc_atomic_store_i32(&g_fs_freed, 1, xtc_mo_seq_cst);
}

/* The child's part: 0 when it passes. */
static int
fs_child(void)
{
	int64_t deadline;
	void *p;

	alarm(3);
	xtc_rcu_synchronize(); /* the parent's reader is no reader here */
	xtc_rcu_read_lock();   /* the forking thread's own read side */
	if ((p = malloc(16)) == NULL ||
	    xtc_rcu_retire_async(p, fs_free) != XTC_OK)
		return 2;
	deadline = xtc_clock_mono() + 300LL * 1000 * 1000;
	while (xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_fs_freed, xtc_mo_seq_cst))
		return 3; /* freed under the child's own reader */
	xtc_rcu_read_unlock();
	deadline = xtc_clock_mono() + 2LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_fs_freed, xtc_mo_seq_cst) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	return xtc_atomic_load_i32(&g_fs_freed, xtc_mo_seq_cst) ? 0 : 4;
}

static MunitResult
test_fork_other_reader(const MunitParameter p[], void *d)
{
	pthread_t th;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_fs_in = g_fs_go = g_fs_freed = 0;
	munit_assert_int(pthread_create(&th, NULL, fs_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fs_in, xtc_mo_seq_cst))
		sched_yield();
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(fs_child());
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_fs_go, 1, xtc_mo_seq_cst);
	pthread_join(th, NULL);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A free function that forks, run by xtc_rcu_fini (REVIEW-rcusup2
 * B-S6).  fini ran bucket free functions with __rcu.lock held, so once
 * the fork handlers existed the prepare handler blocked on that lock,
 * held by its own thread: fini never returned.  Also a free function
 * that retires again (B-N2: it deadlocked on the same lock) and one that
 * calls retire_async (B-S5: fini returned with a reclaimer running and
 * the record pending).
 */
static int g_ff_freed, g_ff_forked;

static void
ff_plain(void *p)
{
	free(p);
	xtc_atomic_fetch_add_i32(&g_ff_freed, 1, xtc_mo_seq_cst);
}

static void
ff_forker(void *p)
{
	pid_t c = fork();

	if (c == 0)
		_exit(0);
	if (c > 0 && waitpid(c, NULL, 0) == c)
		xtc_atomic_store_i32(&g_ff_forked, 1, xtc_mo_seq_cst);
	ff_plain(p);
}

static void
ff_retires(void *p)
{
	void *q = malloc(8), *r = malloc(8);

	if (q != NULL)
		xtc_rcu_retire(q, ff_plain);
	if (r != NULL && xtc_rcu_retire_async(r, ff_plain) != XTC_OK)
		free(r);
	ff_plain(p);
}

static MunitResult
test_fini_free_fn_calls_back(const MunitParameter p[], void *d)
{
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		int i;
		alarm(3);
		g_ff_freed = g_ff_forked = 0;
		if (xtc_rcu_init() != XTC_OK)
			_exit(2);
		for (i = 0; i < 4; i++)
			xtc_rcu_retire(malloc(8), ff_forker);
		for (i = 0; i < 4; i++)
			xtc_rcu_retire(malloc(8), ff_retires);
		xtc_rcu_fini();
		/* 4 forkers + 4 retirers + their 8 records, all freed by
		 * the time fini returns. */
		if (xtc_atomic_load_i32(&g_ff_freed, xtc_mo_seq_cst) != 16 ||
		    !g_ff_forked)
			_exit(3);
		_exit(0);
	}
	munit_assert_int(fk_wait_child(pid), ==, 0);
	return MUNIT_OK;
}

/*
 * A child's retire_async while parent threads retire (REVIEW-rcusup2
 * B-S7): the child could inherit the retired-record slab's chunk lock
 * held and hang in its first retire_async (12-42 of 100 children).  The
 * child does not call xtc_rcu_fini: it would free the parent's whole
 * backlog, inherited, which takes seconds and tests nothing here.
 */
#define FR_RETIRERS 2
static void *
fr_retirer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_fk_stop, xtc_mo_acquire)) {
		void *q = malloc(32);
		if (q != NULL && xtc_rcu_retire_async(q, free) != XTC_OK)
			free(q);
	}
	return NULL;
}

static MunitResult
test_fork_retiring(const MunitParameter p[], void *d)
{
	pthread_t th[FR_RETIRERS];
	struct timespec settle = { 0, 50 * 1000 * 1000 };
	int i, rc, bad = 0;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fk_stop, 0, xtc_mo_seq_cst);
	for (i = 0; i < FR_RETIRERS; i++)
		munit_assert_int(pthread_create(&th[i], NULL, fr_retirer, NULL),
		    ==, 0);
	nanosleep(&settle, NULL);
	for (i = 0; i < FK_FORKS; i++) {
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0) {
			void *q = malloc(32);
			alarm(3);
			/* The child inherits the parent's list, which may be
			 * at the bound: XTC_E_AGAIN is an answer, a hang is
			 * not. */
			rc = q == NULL ? XTC_E_NOMEM :
			                 xtc_rcu_retire_async(q, free);
			if (rc == XTC_E_AGAIN)
				free(q);
			else if (rc != XTC_OK)
				_exit(2);
			xtc_rcu_retire(malloc(32), free);
			xtc_rcu_synchronize();
			_exit(0);
		}
		if (fk_wait_child(pid) != 0)
			bad++;
	}
	xtc_atomic_store_i32(&g_fk_stop, 1, xtc_mo_release);
	for (i = 0; i < FR_RETIRERS; i++)
		pthread_join(th[i], NULL);
	xtc_rcu_fini();
	munit_assert_int(bad, ==, 0);
	return MUNIT_OK;
}

/*
 * The fork child's discard-and-rebuild (rcu.c's fork section).  A child
 * keeps the read sides of the forking thread and of the fibers whose
 * slots were first registered on it, drops every other slot, and leaks
 * what the parent had retired without running one free function.  These
 * five tests cover the cases that make that correct, and each one is a
 * case an earlier design got wrong.
 *
 * Each child runs under its own alarm, so a child that hangs dies and
 * the parent reports it rather than the test sitting there.
 */

/*
 * H1: a parked fiber's read side in a STOPPED loop must survive the
 * fork.
 *
 * A fiber takes a read side and parks; the loop is stopped, so it is
 * halted but alive, and xtc_rcu(3) promises the child may run it again.
 * Then the process forks.  The child synchronizes from a plain thread
 * (NOT from the loop), which is the ordering that broke the first
 * design: a rebuild that only looked at the loop current on the
 * rebuilding thread found no loop at all, dropped the parked fiber's
 * slot, let the synchronize return, and freed the object the fiber
 * dereferences when the child runs the loop.  Under ASan that free is
 * the use-after-free this test is here to catch.
 *
 * So the child's synchronize must NOT complete while the fiber is
 * parked, and must complete once the child runs the loop and the fiber
 * unlocks.  The fiber is kept because the forking thread is the one
 * that registered its slot, which is what the owner list records.
 */
static int g_h1_parked, g_h1_release, g_h1_synced, g_h1_saw;
static void *g_h1_obj;

static void
h1_free(void *p)
{
	free(p);
	xtc_atomic_store_i32(&g_h1_saw, 1, xtc_mo_seq_cst);
}

/* Parks inside a read side; reads the object after it resumes, so ASan
 * sees a free that happened under it. */
static void
h1_parked_reader(void *arg)
{
	volatile char *o;
	(void)arg;

	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_h1_parked, 1, xtc_mo_release);
	while (!xtc_atomic_load_i32(&g_h1_release, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000LL * 1000);
	o = xtc_atomic_load_ptr(&g_h1_obj, xtc_mo_acquire);
	if (o != NULL)
		(void)o[0];
	xtc_rcu_read_unlock();
}

static void
h1_stopper(void *arg)
{
	while (!xtc_atomic_load_i32(&g_h1_parked, xtc_mo_acquire))
		xtc_yield();
	(void)xtc_loop_stop(arg);
}

static void *
h1_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	xtc_atomic_store_i32(&g_h1_synced, 1, xtc_mo_release);
	return NULL;
}

/*
 * The child's part: 0 when it passes.  It retires the object, then
 * synchronizes on a plain thread with a 400 ms budget.  That must not
 * finish while the fiber holds its read side; running the loop lets the
 * fiber unlock, and then it must finish.
 */
static int
h1_child(xtc_loop_t *l)
{
	int64_t deadline;
	pthread_t th;
	void *p;

	alarm(10);
	if ((p = malloc(16)) == NULL)
		return 2;
	memset(p, 0x5a, 16);
	xtc_atomic_store_ptr(&g_h1_obj, p, xtc_mo_release);
	xtc_atomic_store_i32(&g_h1_saw, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	xtc_rcu_retire(p, h1_free);
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 3;
	deadline = xtc_clock_mono() + 400LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 4; /* the parked fiber's read side was dropped */
	if (xtc_atomic_load_i32(&g_h1_saw, xtc_mo_seq_cst))
		return 5; /* freed under the fiber */

	/* Run the loop: the fiber resumes, reads the object, unlocks. */
	xtc_atomic_store_i32(&g_h1_release, 1, xtc_mo_release);
	if (xtc_loop_run(l) != XTC_OK)
		return 6;
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 7; /* the read side ended but synchronize never woke */
	pthread_join(th, NULL);
	return 0;
}

static MunitResult
test_fork_parked_fiber(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_h1_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_h1_release, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_parked_reader, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_stopper, l, NULL, NULL), ==,
	    XTC_OK);
	/* Returns with the loop halted and the reader parked inside its
	 * read side, on this thread: the fork's forking thread. */
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	munit_assert_true(xtc_atomic_load_i32(&g_h1_parked, xtc_mo_acquire));

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(h1_child(l));
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_h1_release, 1, xtc_mo_release);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * The loop_fini route out of a kept read side.  A child that keeps a
 * parked fiber's read side but never runs its loop again would hold
 * every grace period off for good, so destroying the loop must end it,
 * exactly as it does in a process that never forked
 * (__xtc_rcu_task_gone from xtc_loop_destroy's walk).
 */
static int
lf_child(xtc_loop_t *l)
{
	int64_t deadline;
	pthread_t th;

	alarm(10);
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 200LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 3; /* the kept read side did not hold it off */
	xtc_loop_destroy(l);
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 4; /* destroying the loop did not release it */
	pthread_join(th, NULL);
	return 0;
}

static MunitResult
test_fork_kept_loop_fini(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_h1_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_h1_release, 0, xtc_mo_seq_cst);
	xtc_atomic_store_ptr(&g_h1_obj, NULL, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_parked_reader, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_stopper, l, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(lf_child(l));
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_h1_release, 1, xtc_mo_release);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * H1b: an unlock that lands on a freshly refreshed slot must not hide
 * the reader for good.
 *
 * A thread other than the forking one is inside a read side at the
 * fork.  In the child that thread does not exist, so its slot is
 * dropped; the forking thread then calls read_unlock for the read side
 * IT entered before the fork on a slot the rebuild also replaced.  Its
 * refreshed slot is at nest 0, and decrementing that to -1 would make
 * every later read_lock skip the publish (read_lock publishes only on
 * the outermost), so this thread would be an invisible reader from then
 * on and a synchronize would free objects under it.
 *
 * The child therefore unlocks, then takes a fresh read side and checks
 * a synchronize on another thread WAITS for it.  That is only true if
 * the publish still happens, so it fails if the guard is gone.
 */
static int
h1b_child(void)
{
	int64_t deadline;
	pthread_t th;

	alarm(10);
	/* The read side this thread entered before the fork, on a slot the
	 * rebuild replaced. */
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	xtc_rcu_read_lock();
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 300LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 3; /* the new read side published nothing */
	xtc_rcu_read_unlock();
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 4;
	pthread_join(th, NULL);
	return 0;
}

static MunitResult
test_fork_unlock_after_refresh(const MunitParameter p[], void *d)
{
	pthread_t th;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_fs_in = g_fs_go = 0;
	/* Another thread inside a read side at the fork, so the child has a
	 * slot it must drop. */
	munit_assert_int(pthread_create(&th, NULL, fs_reader, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fs_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_lock(); /* the forking thread's own read side */
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(h1b_child());
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_fs_go, 1, xtc_mo_seq_cst);
	pthread_join(th, NULL);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * An inherited retirement's free function never runs in the child, and
 * the child's own rcu works from there.
 *
 * The callbacks may need threads, loops or locks the child does not
 * have, so the child leaks what it inherited rather than calling it
 * (documented, as the blocking pool leaks its inherited queue).  The
 * flag the free function would set lives in shared memory, so the
 * parent can tell whether the child ran it: a plain global would be
 * copied and the child's store invisible here.
 */
static int *g_in_ran; /* MAP_SHARED, so a child's store is visible */

static void
in_free(void *p)
{
	free(p);
	if (g_in_ran != NULL)
		*g_in_ran = 1;
}

/*
 * 0 when the child passes: no inherited callback ran, and a retire plus
 * synchronize of its own frees its own object.  The child inherits the
 * forking thread's read side, so it unlocks before expecting its own
 * retirement to be reclaimed.
 */
static int
in_child(void)
{
	void *q;

	alarm(10);
	xtc_rcu_read_unlock(); /* the read side inherited from the parent */
	xtc_rcu_synchronize(); /* a full grace period in the child */
	if (*g_in_ran)
		return 2;
	g_freed_count = 0;
	if ((q = malloc(16)) == NULL)
		return 3;
	xtc_rcu_retire(q, my_free);
	xtc_rcu_synchronize();
	xtc_rcu_synchronize(); /* a record retired at e is freed at e + 2 */
	if (xtc_atomic_load_i32(&g_freed_count, xtc_mo_seq_cst) != 1)
		return 4; /* the child's own rcu does not reclaim */
	if (*g_in_ran)
		return 5;
	return 0;
}

static MunitResult
test_fork_inherited_callback(const MunitParameter p[], void *d)
{
	void *p1, *p2;
	pid_t pid;
	int i;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	g_in_ran = mmap(NULL, sizeof *g_in_ran, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	munit_assert_ptr_not_equal(g_in_ran, MAP_FAILED);
	*g_in_ran = 0;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	/*
	 * Retirements in several buckets, and one on the async list, so the
	 * child inherits both kinds, and all of them still PENDING at the
	 * fork: this thread holds a read side, which holds every grace
	 * period off, so nothing is freed here before the child runs.
	 * (Without that, the parent's own synchronize frees them first and
	 * the child's check of the flag proves nothing.)
	 */
	xtc_rcu_read_lock();
	for (i = 0; i < 4; i++) {
		munit_assert_not_null((p1 = malloc(16)));
		xtc_rcu_retire(p1, in_free);
	}
	munit_assert_not_null((p2 = malloc(16)));
	munit_assert_int(xtc_rcu_retire_async(p2, in_free), ==, XTC_OK);
	munit_assert_int(*g_in_ran, ==, 0);

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(in_child());
	munit_assert_int(fk_wait_child(pid), ==, 0);
	/* The parent still frees its own records normally. */
	xtc_rcu_read_unlock();
	xtc_rcu_fini();
	munit_assert_int(*g_in_ran, ==, 1);
	munit_assert_int(munmap(g_in_ran, sizeof *g_in_ran), ==, 0);
	g_in_ran = NULL;
	return MUNIT_OK;
}

/* Test-only: the owner-table key (see rcu.c), NULL where there is none. */
extern void *__xtc_rcu_tp_key(void);

/*
 * H3: the child's first rcu call on a thread the CHILD created must not
 * cost the forking thread its read side (hole2.c, made a test).
 *
 * This is why the rebuild happens eagerly in the handler rather than on
 * the child's first rcu call.  A lazy rebuild read the owner list of
 * whatever thread ran it, so a child that called rcu from a new thread
 * first found an empty list, kept nothing, and dropped the forking
 * thread's own open read side, which the contract says survives the
 * fork.
 *
 * Both orderings of the child's FIRST rcu call are checked, since that
 * is the whole variable: on the forking thread, and on a thread the
 * child started.  The forking-thread call cannot be a synchronize (a
 * thread inside its own read side that synchronizes waits for itself,
 * in this or any other epoch reclaimer), so it is a retire, which takes
 * __rcu.lock and walks the buckets just the same.
 */
static int
h3_child(int on_new_thread)
{
	int64_t deadline;
	pthread_t th;
	void *q;

	alarm(10);
	if (!on_new_thread) {
		/* First rcu call in the child, on the forking thread. */
		if ((q = malloc(16)) == NULL)
			return 5;
		xtc_rcu_retire(q, free);
	}
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 300LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	/* The forking thread still holds a read side, so it must wait. */
	if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 3;
	xtc_rcu_read_unlock();
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 4;
	pthread_join(th, NULL);
	return 0;
}

static MunitResult
test_fork_child_thread_first(const MunitParameter p[], void *d)
{
	pid_t pid;
	int v;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	for (v = 0; v < 2; v++) {
		xtc_rcu_read_lock(); /* the forking thread's read side */
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0)
			_exit(h3_child(v));
		munit_assert_int(fk_wait_child(pid), ==, 0);
		xtc_rcu_read_unlock();
	}
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A thread pointer is reused after a thread exits, so the owner table's
 * entry must not be.
 *
 * Thread A registers a reader slot and exits; thread B is then handed
 * A's exact thread pointer (measured on glibc), and the fork happens on
 * B.  If A's entry were still in the table under that key, the child
 * would keep A's slots: A is dead, its slot's read side can never end,
 * and every grace period in the child would hang on it.  B's own slots
 * are what must be kept.  The check: in the child, B unlocks the read
 * side it holds, and then a synchronize must COMPLETE.  It cannot if a
 * dead thread's slot was kept at nest > 0.
 */
static void *g_ru_a_tp, *g_ru_b_tp;
static int g_ru_ready;

/* Thread A: register a slot (first read side does it), then exit while
 * its entry is in the table. */
static void *
ru_thread_a(void *arg)
{
	(void)arg;
	g_ru_a_tp = __xtc_rcu_tp_key();
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	return NULL;
}

static int
ru_child(void)
{
	int64_t deadline;
	pthread_t th;

	alarm(10);
	xtc_rcu_read_unlock(); /* the read side this thread (B) held */
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 3; /* a dead thread's slot was kept */
	pthread_join(th, NULL);
	return 0;
}

/* Thread B: forks, with a read side of its own open. */
static void *
ru_thread_b(void *arg)
{
	pid_t pid;
	(void)arg;

	g_ru_b_tp = __xtc_rcu_tp_key();
	xtc_rcu_read_lock();
	pid = fork();
	if (pid == 0)
		_exit(ru_child());
	xtc_atomic_store_i32(&g_ru_ready, pid > 0 ? fk_wait_child(pid) + 1 : -1,
	    xtc_mo_release);
	xtc_rcu_read_unlock();
	return NULL;
}

static MunitResult
test_fork_thread_pointer_reuse(const MunitParameter p[], void *d)
{
	pthread_t a, b;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	if (__xtc_rcu_tp_key() == NULL)
		return MUNIT_SKIP; /* conservative target: no table */
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_ru_ready, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&a, NULL, ru_thread_a, NULL), ==, 0);
	munit_assert_int(pthread_join(a, NULL), ==, 0);
	munit_assert_int(pthread_create(&b, NULL, ru_thread_b, NULL), ==, 0);
	munit_assert_int(pthread_join(b, NULL), ==, 0);
	/*
	 * The reuse is what makes this interesting, and it is the platform's
	 * choice, not ours: say so rather than failing when B happens to
	 * get a different pointer.
	 */
	if (g_ru_a_tp != g_ru_b_tp)
		munit_logf(MUNIT_LOG_INFO,
		    "thread pointer not reused (%p then %p): the stale-entry "
		    "path was not exercised",
		    g_ru_a_tp, g_ru_b_tp);
	munit_assert_int(xtc_atomic_load_i32(&g_ru_ready, xtc_mo_acquire), ==,
	    1);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * A fork from inside a fiber.  The forking context is a fiber, so the
 * slot the child must keep is the one keyed on the current task, not
 * the thread's; the child then synchronizes from a plain thread, which
 * must wait until the fiber unlocks.
 */
static int g_ff_rc;

static void
ff_fiber(void *arg)
{
	pthread_t th;
	int64_t deadline;
	pid_t pid;
	(void)arg;

	xtc_rcu_read_lock();
	pid = fork();
	if (pid == 0) {
		/* In the child, on the forking thread, inside the fiber. */
		alarm(10);
		xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
		if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
			_exit(2);
		deadline = xtc_clock_mono() + 300LL * 1000 * 1000;
		while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
		    xtc_clock_mono() < deadline)
			sched_yield();
		if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
			_exit(3); /* the fiber's read side was dropped */
		xtc_rcu_read_unlock();
		deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
		while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
		    xtc_clock_mono() < deadline)
			sched_yield();
		_exit(xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) ? 0 : 4);
	}
	g_ff_rc = pid > 0 ? fk_wait_child(pid) : -1;
	xtc_rcu_read_unlock();
}

static MunitResult
test_fork_from_fiber(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	g_ff_rc = -1;
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, ff_fiber, NULL, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	munit_assert_int(g_ff_rc, ==, 0);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * Eight threads in the child synchronize at once while the forking
 * thread's parked fiber holds X.  None of them may free X before that
 * fiber unlocks; under ASan a free that happens anyway is reported when
 * the fiber reads X after it resumes.  The point is that the kept slot
 * holds off EVERY writer, not just the first.
 */
#define MS_SYNCERS 8
static int g_ms_done;

static void *
ms_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	(void)xtc_atomic_fetch_add_i32(&g_ms_done, 1, xtc_mo_seq_cst);
	return NULL;
}

static int
ms_child(xtc_loop_t *l)
{
	pthread_t th[MS_SYNCERS];
	int64_t deadline;
	void *p;
	int i;

	alarm(20);
	if ((p = malloc(16)) == NULL)
		return 2;
	memset(p, 0x5a, 16);
	xtc_atomic_store_ptr(&g_h1_obj, p, xtc_mo_release);
	xtc_atomic_store_i32(&g_h1_saw, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_ms_done, 0, xtc_mo_seq_cst);
	xtc_rcu_retire(p, h1_free);
	for (i = 0; i < MS_SYNCERS; i++)
		if (pthread_create(&th[i], NULL, ms_syncer, NULL) != 0)
			return 3;
	/* Let them all pile up on the parked fiber's read side. */
	deadline = xtc_clock_mono() + 400LL * 1000 * 1000;
	while (xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_ms_done, xtc_mo_seq_cst) != 0)
		return 4; /* a writer got through the kept read side */
	if (xtc_atomic_load_i32(&g_h1_saw, xtc_mo_seq_cst))
		return 5; /* X freed under the fiber */
	/* Run the loop: the fiber resumes, READS X (ASan checks), unlocks. */
	xtc_atomic_store_i32(&g_h1_release, 1, xtc_mo_release);
	if (xtc_loop_run(l) != XTC_OK)
		return 6;
	deadline = xtc_clock_mono() + 5LL * 1000 * 1000 * 1000;
	while (xtc_atomic_load_i32(&g_ms_done, xtc_mo_seq_cst) < MS_SYNCERS &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_ms_done, xtc_mo_seq_cst) != MS_SYNCERS)
		return 7; /* a writer never woke after the unlock */
	for (i = 0; i < MS_SYNCERS; i++)
		pthread_join(th[i], NULL);
	return 0;
}

static MunitResult
test_fork_many_syncers(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_atomic_store_i32(&g_h1_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_h1_release, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_parked_reader, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, h1_stopper, l, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	munit_assert_true(xtc_atomic_load_i32(&g_h1_parked, xtc_mo_acquire));

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(ms_child(l));
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_h1_release, 1, xtc_mo_release);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * B1: the handler must not touch a kept slot whose task struct is gone.
 *
 * A fiber's reader slot carries its task pointer as the fiber-table key
 * for the life of the process, and the slot stays on the owner list of
 * the thread the fiber first read on.  The task struct, by contrast, is
 * freed as soon as the fiber is done with it: xtc_loop_destroy frees
 * every task still on all_tasks and drains the free lists,
 * __xtc_task_free frees one outright when its loop is gone or the free
 * list is at its cap, and __task_alloc hands a recycled one to the next
 * fiber.  A handler that dereferenced the pointer therefore read and
 * WROTE freed memory inside fork(), in the default build, after a
 * sequence an application does routinely: serve on a loop, tear the loop
 * down, fork a worker.
 *
 * The write is silent without a sanitizer, so this checks it two ways
 * and either one fails on its own.  Under ASan the dereference is a
 * heap-use-after-free report, which fails the run.  On any build, the
 * test reclaims the freed struct with plain mallocs of the same size,
 * takes a byte image of each WITHOUT writing to it (so the stale
 * rcu_slot field the handler compares against survives), forks, and has
 * the child prove no byte moved.  The child then synchronizes, which
 * must complete: the dead fiber's read side ended with the fiber, so
 * nothing holds the grace period.
 */
#define FT_BLOCKS 8
static unsigned char *g_ft_blk[FT_BLOCKS];
static unsigned char g_ft_img[FT_BLOCKS][sizeof(struct xtc_task)];

static intptr_t
ft_reader(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	return 0;
}

/* 0 when the child passes.  Runs under an alarm, so a hang is a failure. */
static int
ft_child(void)
{
	int i;

	alarm(10);
	for (i = 0; i < FT_BLOCKS; i++)
		if (memcmp(g_ft_blk[i], g_ft_img[i],
		        sizeof(struct xtc_task)) != 0)
			return 2; /* the handler wrote through a freed task */
	xtc_rcu_synchronize();
	return 0;
}

static MunitResult
test_fork_freed_task(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	pid_t pid;
	int i;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	/* This thread's own slot, so the owner list is not just the fiber's. */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_coro_spawn(l, ft_reader, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	/* Frees every task struct: the fiber's slot now names freed memory. */
	xtc_loop_destroy(l);

	for (i = 0; i < FT_BLOCKS; i++) {
		munit_assert_not_null(
		    (g_ft_blk[i] = malloc(sizeof(struct xtc_task))));
		memcpy(g_ft_img[i], g_ft_blk[i], sizeof(struct xtc_task));
	}
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(ft_child());
	munit_assert_int(fk_wait_child(pid), ==, 0);
	for (i = 0; i < FT_BLOCKS; i++)
		free(g_ft_blk[i]);
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * B1's other half: a fiber on a RECYCLED task struct, parked inside a
 * read side, forked over.  Its read side must be KEPT.
 *
 * /fork_freed_task above covers the SET side of the owner_gone mark: a
 * slot whose fiber is gone must be skipped, or the handler writes through
 * a freed task struct.  This is the CLEAR side, and getting it wrong is
 * the opposite failure and the worse one.  A dead fiber's task struct is
 * handed to the next fiber by design, slot and all (__rcu_fiber_slot's
 * fiber-table hit), so a mark left set would make the handler skip a
 * slot whose read side is OPEN: the child's grace period completes at
 * once and frees the object the parked fiber is reading, which is the
 * use-after-free the eager rebuild exists to close.
 *
 * The recycle has to be driven from INSIDE the loop, and that is the
 * trap this case documents.  __task_freelist_pop takes the loop's free
 * list only when the spawning thread is running that loop
 * (__xtc_current_loop == loop), so a spawn from off the loop always
 * mallocs a fresh struct: an instrumented run of the off-loop shape (the
 * reviewer's q1) got 64 fibers on 64 DISTINCT structs and the recycle
 * route was never entered, which is why /fork_parked_fiber and
 * /fork_kept_loop_fini do not reach it.  So each short fiber here spawns
 * the next from inside itself, on the loop's thread.
 *
 * And the case REFUSES rather than passes if the recycle did not happen:
 * it records every struct it saw and requires the parked fiber's to be
 * one a dead fiber used.  A setup that proves nothing must fail, not
 * pass.
 */
#define RS_ROUNDS 200
static xtc_task_t *g_rs_seen[RS_ROUNDS];
static int g_rs_nseen, g_rs_done, g_rs_spawn_failed;
static int g_rs_parked, g_rs_release;
static xtc_task_t *g_rs_parked_task;
static xtc_loop_t *g_rs_loop;

static void rs_short(void *arg);
static void rs_parked(void *arg);

/* A balanced read side, then the next spawn from this fiber's own
 * context, so the struct this one is about to give back is the one the
 * next takes. */
static void
rs_short(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	if (g_rs_nseen < RS_ROUNDS)
		g_rs_seen[g_rs_nseen++] = __xtc_current_task();
	if (++g_rs_done < RS_ROUNDS) {
		if (xtc_proc_spawn(g_rs_loop, rs_short, NULL, NULL, NULL) !=
		    XTC_OK)
			g_rs_spawn_failed = 1;
	} else if (xtc_proc_spawn(g_rs_loop, rs_parked, NULL, NULL, NULL) !=
	    XTC_OK) {
		g_rs_spawn_failed = 1;
	}
}

/* Parks inside a read side and halts the loop, so the fork is taken with
 * this fiber inside it on the forking thread. */
static void
rs_parked(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	g_rs_parked_task = __xtc_current_task();
	xtc_atomic_store_i32(&g_rs_parked, 1, xtc_mo_release);
	(void)xtc_loop_stop(g_rs_loop);
	while (!xtc_atomic_load_i32(&g_rs_release, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000LL * 1000);
	xtc_rcu_read_unlock();
}

/*
 * The child's part: 0 when the recycled fiber's read side was kept.
 * A synchronize on a plain thread must NOT finish inside the 400 ms
 * budget, because the parked fiber still holds the grace period.
 */
static int
rs_child(void)
{
	int64_t deadline;
	pthread_t th;

	alarm(10);
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	if (pthread_create(&th, NULL, h1_syncer, NULL) != 0)
		return 2;
	deadline = xtc_clock_mono() + 400LL * 1000 * 1000;
	while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire))
		return 3; /* a LIVE parked read side was DROPPED */
	return 0;
}

static MunitResult
test_fork_recycled_slot(const MunitParameter p[], void *d)
{
	pid_t pid;
	int i, j, uniq = 0, reuse_of_parked = 0;
	static xtc_task_t *u[RS_ROUNDS];
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	/* This thread's own slot, so the owner list is not just a fiber's. */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	g_rs_nseen = g_rs_done = g_rs_spawn_failed = 0;
	g_rs_parked_task = NULL;
	xtc_atomic_store_i32(&g_rs_parked, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_rs_release, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_loop_create(&g_rs_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_rs_loop, rs_short, NULL, NULL, NULL),
	    ==, XTC_OK);
	/* The chain spawns itself from inside, and rs_parked halts the loop
	 * once it is parked inside its read side. */
	munit_assert_int(xtc_loop_run(g_rs_loop), ==, XTC_OK);
	munit_assert_false(g_rs_spawn_failed);
	munit_assert_true(xtc_atomic_load_i32(&g_rs_parked, xtc_mo_acquire));

	for (i = 0; i < g_rs_nseen; i++) {
		int dup = 0;
		for (j = 0; j < uniq; j++)
			if (u[j] == g_rs_seen[i])
				dup = 1;
		if (!dup)
			u[uniq++] = g_rs_seen[i];
		if (g_rs_seen[i] == g_rs_parked_task)
			reuse_of_parked = 1;
	}
	/* No recycle, no test: refuse rather than pass. */
	munit_assert_int(uniq, <, g_rs_nseen);
	munit_assert_true(reuse_of_parked);

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(rs_child());
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_rs_release, 1, xtc_mo_release);
	munit_assert_int(xtc_loop_run(g_rs_loop), ==, XTC_OK);
	xtc_loop_destroy(g_rs_loop);
	g_rs_loop = NULL;
	xtc_rcu_fini();
	return MUNIT_OK;
}

/*
 * B2: the owner entry's generation must follow the owner list's, or
 * every fork after the first bump of the generation keeps nothing.
 *
 * A thread claims its owner-table entry once, and the handler trusts it
 * only when its generation AND the owner list's equal the current one.
 * The list's generation is reset on every registration, so the entry's
 * is the one that can fall behind, and three things bump the generation
 * without it: the handler itself, xtc_rcu_fini on this thread, and
 * xtc_rcu_fini on ANOTHER thread.  After any of them the child kept
 * nothing and dropped the forking thread's own open read side, which is
 * the use-after-free the eager rebuild exists to close.  It takes the
 * silent branch too (the eager path is still ON, so nothing warns).
 *
 * The three routes, as the three parameter values:
 *   "fini"   -- N xtc_rcu_init/read/fini cycles on this thread, then one
 *               fork.  The cheapest and the most important: one fork.
 *   "other"  -- another thread calls fini while this one is registered,
 *               then this one re-registers and forks.  fini's own
 *               re-stamp cannot cover this; only the registration's can.
 *   "grand"  -- fork, then fork again in the child: the handler's bump
 *               is the one that leaves the entry behind.
 *
 * Each child retires an object and runs grace periods ON ANOTHER THREAD
 * while still inside the read side it inherited (synchronizing on the
 * forking thread would be the documented self-deadlock).  The object
 * must not be freed until the inherited read side is unlocked.
 */
static int *g_fa_freed; /* MAP_SHARED: the grandchild's store must reach us */
static int g_fa_go, g_fa_other_in, g_fa_fini_done;

static void
fa_free(void *p)
{
	free(p);
	if (g_fa_freed != NULL)
		xtc_atomic_store_i32(g_fa_freed, 1, xtc_mo_seq_cst);
}

static void *
fa_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	xtc_rcu_synchronize();
	return NULL;
}

/* A second registered thread, so the parent's state is not one slot. */
static void *
fa_other(void *arg)
{
	(void)arg;
	xtc_rcu_read_lock();
	xtc_atomic_store_i32(&g_fa_other_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_fa_go, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_unlock();
	return NULL;
}

/*
 * The child's part, inside the read side it inherited: 0 when the read
 * side was kept, 9 when it was dropped (the object was freed under it),
 * 8 when no grace period ever completed.
 */
static int
fa_child(void)
{
	int64_t deadline;
	pthread_t s;
	void *q;

	alarm(10);
	if ((q = malloc(16)) == NULL)
		return 2;
	xtc_rcu_retire(q, fa_free);
	if (pthread_create(&s, NULL, fa_syncer, NULL) != 0)
		return 3;
	deadline = xtc_clock_mono() + 400LL * 1000 * 1000;
	while (xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(g_fa_freed, xtc_mo_seq_cst))
		return 9; /* freed under the inherited read side */
	xtc_rcu_read_unlock();
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(g_fa_freed, xtc_mo_seq_cst) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(g_fa_freed, xtc_mo_seq_cst))
		return 8;
	pthread_join(s, NULL);
	return 0;
}

/* The "other" route's forking thread: register, wait out main's fini on
 * another thread, register again in the new generation, then fork. */
static int g_fa_rc;

static void *
fa_forker(void *arg)
{
	pid_t pid;
	(void)arg;

	xtc_rcu_read_lock(); /* claims this thread's owner entry */
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_fa_other_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_fa_fini_done, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_lock(); /* registers again, in the new generation */
	pid = fork();
	if (pid == 0)
		_exit(fa_child());
	xtc_atomic_store_i32(&g_fa_rc, pid > 0 ? fk_wait_child(pid) : -1,
	    xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	return NULL;
}

static MunitResult
test_fork_after_gen_bump(const MunitParameter p[], void *d)
{
	const char *route = munit_parameters_get(p, "route");
	pthread_t other, fk;
	int cycles, i;
	pid_t pid;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	g_fa_freed = mmap(NULL, sizeof *g_fa_freed, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	munit_assert_ptr_not_equal(g_fa_freed, MAP_FAILED);
	xtc_atomic_store_i32(g_fa_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_other_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_fini_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_rc, -1, xtc_mo_seq_cst);

	if (strcmp(route, "other") == 0) {
		/*
		 * fini runs HERE, on main, while the forking thread sits
		 * registered: its entry is the one left behind.
		 */
		munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
		xtc_rcu_read_lock(); /* main claims an entry too */
		xtc_rcu_read_unlock();
		munit_assert_int(pthread_create(&fk, NULL, fa_forker, NULL),
		    ==, 0);
		while (!xtc_atomic_load_i32(&g_fa_other_in, xtc_mo_seq_cst))
			sched_yield();
		xtc_rcu_fini();
		munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
		xtc_atomic_store_i32(&g_fa_fini_done, 1, xtc_mo_seq_cst);
		munit_assert_int(pthread_join(fk, NULL), ==, 0);
		munit_assert_int(xtc_atomic_load_i32(&g_fa_rc, xtc_mo_seq_cst),
		    ==, 0);
		xtc_rcu_fini();
		munit_assert_int(munmap(g_fa_freed, sizeof *g_fa_freed), ==, 0);
		g_fa_freed = NULL;
		return MUNIT_OK;
	}

	/* The entry is claimed in the first cycle; each later fini bumps
	 * the generation past it.  0 cycles is the control: it passed
	 * before this fix too, so a run of all four values is an A/B. */
	cycles = strcmp(route, "grand") == 0 ? 0 : atoi(route);
	for (i = 0; i < cycles; i++) {
		munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
		xtc_rcu_read_lock();
		xtc_rcu_read_unlock();
		xtc_rcu_fini();
	}
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(pthread_create(&other, NULL, fa_other, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fa_other_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_lock(); /* held across every fork below */
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		if (strcmp(route, "grand") != 0)
			_exit(fa_child());
		/* The grandchild is what must still hold the read side; the
		 * child only forks again and reports what it got. */
		pid = fork();
		if (pid == 0)
			_exit(fa_child());
		_exit(pid > 0 ? fk_wait_child(pid) : 7);
	}
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_fa_go, 1, xtc_mo_seq_cst);
	xtc_rcu_read_unlock();
	munit_assert_int(pthread_join(other, NULL), ==, 0);
	xtc_rcu_fini();
	munit_assert_int(munmap(g_fa_freed, sizeof *g_fa_freed), ==, 0);
	g_fa_freed = NULL;
	return MUNIT_OK;
}

static char *fa_routes[] = { "0", "1", "2", "3", "other", "grand", NULL };
static MunitParameterEnum fa_params[] = { { "route", fa_routes },
	{ NULL, NULL } };

/*
 * S1: a fork child that keeps nothing says WHICH nothing it kept.
 *
 * The handler distinguishes three things and the warning used to cover
 * only two of them: the common case (the forking thread had registered
 * no slot at all, which is not worth a word), the conservative path (the
 * owner table is unusable for the process), and -- the one that was
 * silent -- an entry naming the forking thread that the handler found
 * and then REJECTED.  A rejection means the child kept nothing where
 * xtc_rcu(3) says it would have kept something, so it has to be
 * reportable; the missing generation re-stamp that cost every later fork
 * its read sides took exactly that branch, and nothing said so.
 *
 * Two halves, and the first is the one that would have caught B2:
 *   "quiet" -- a well-formed SECOND fork.  The child's own fork keeps
 *              the read side and must warn about nothing.
 *   "stale" -- the forking thread's last registration was before another
 *              thread's xtc_rcu_fini, so its entry is from an older
 *              generation and the handler rejects it.  Exactly one
 *              warning, and it names the stale entry rather than the
 *              table.
 * The warning goes to a sink the test installs as the process default,
 * so this also checks it reaches an embedder's logger at all.
 */
static int g_cw_n, g_cw_table;
static char g_cw_buf[512];

static int
cw_sink(void *user, xtc_log_level_t lvl, const char *buf, size_t len)
{
	(void)user;
	(void)lvl;
	/* Every xtc_rcu warning comes from __rcu_warn_cold_fork, one per
	 * process, so the prefix counts them all: the two fork lines and
	 * the key-moved one, which is not about a fork and so does not
	 * share their wording. */
	if (strstr(buf, "xtc_rcu: ") == NULL)
		return (int)len;
	g_cw_n++;
	if (strstr(buf, "owner table") != NULL)
		g_cw_table = 1;
	if (len >= sizeof g_cw_buf)
		len = sizeof g_cw_buf - 1;
	memcpy(g_cw_buf, buf, len);
	g_cw_buf[len] = '\0';
	return (int)len;
}

/*
 * The child's part: take the first rcu slow path after the fork, which
 * is where the warning is emitted, and drain.  The counters live in the
 * child's own copy of the globals, so it reports through its exit code:
 * 0 = the expected number of warnings, 2 = too few, 3 = too many,
 * 4 = the wrong text.
 */
static int
cw_child(xtc_log_t *log, int want, int want_table)
{
	alarm(10);
	g_cw_n = 0;
	g_cw_table = 0;
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(log);
	if (g_cw_n < want)
		return 2;
	if (g_cw_n > want)
		return 3;
	if (want > 0 && g_cw_table != want_table)
		return 4;
	return 0;
}

/* The "stale" route's forking thread: register, wait out main's fini,
 * and fork WITHOUT registering again, so its entry stays behind. */
static xtc_log_t *g_cw_log;

static void *
cw_staleforker(void *arg)
{
	pid_t pid;
	(void)arg;

	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_fa_other_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_fa_fini_done, xtc_mo_seq_cst))
		sched_yield();
	pid = fork();
	if (pid == 0)
		_exit(cw_child(g_cw_log, 1, 0));
	xtc_atomic_store_i32(&g_fa_rc, pid > 0 ? fk_wait_child(pid) : -1,
	    xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_fork_cold_warning(const MunitParameter p[], void *d)
{
	const char *route = munit_parameters_get(p, "route");
	xtc_log_opts_t opts = XTC_LOG_OPTS_INIT;
	xtc_log_t *saved;
	pthread_t fk;
	pid_t pid;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	if (__xtc_rcu_tp_key() == NULL)
		return MUNIT_SKIP; /* conservative target: always warns */
	saved = xtc_log_default();
	opts.sink = cw_sink;
	opts.sink_fd = -1;
	opts.floor = XTC_LOG_WARN;
	munit_assert_int(xtc_log_create(&opts, &g_cw_log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(g_cw_log), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fa_other_in, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_fini_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_rc, -1, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_rcu_read_lock(); /* main registers and claims its entry */
	xtc_rcu_read_unlock();

	if (strcmp(route, "quiet") == 0) {
		xtc_rcu_read_lock(); /* held across both forks */
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0) {
			/* The child forks again: the grandchild keeps the read
			 * side and must say nothing about it. */
			pid = fork();
			if (pid == 0)
				_exit(cw_child(g_cw_log, 0, 0));
			_exit(pid > 0 ? fk_wait_child(pid) : 7);
		}
		munit_assert_int(fk_wait_child(pid), ==, 0);
		xtc_rcu_read_unlock();
	} else {
		munit_assert_int(pthread_create(&fk, NULL, cw_staleforker,
		                     NULL),
		    ==, 0);
		while (!xtc_atomic_load_i32(&g_fa_other_in, xtc_mo_seq_cst))
			sched_yield();
		xtc_rcu_fini();
		munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
		xtc_atomic_store_i32(&g_fa_fini_done, 1, xtc_mo_seq_cst);
		munit_assert_int(pthread_join(fk, NULL), ==, 0);
		munit_assert_int(xtc_atomic_load_i32(&g_fa_rc, xtc_mo_seq_cst),
		    ==, 0);
	}
	xtc_rcu_fini();
	if (saved != NULL)
		munit_assert_int(xtc_log_set_default(saved), ==, XTC_OK);
	else
		(void)xtc_log_swap_default(g_cw_log, &saved);
	xtc_log_destroy(g_cw_log);
	g_cw_log = NULL;
	return MUNIT_OK;
}

static char *cw_routes[] = { "quiet", "stale", NULL };
static MunitParameterEnum cw_params[] = { { "route", cw_routes },
	{ NULL, NULL } };

/*
 * S2: two live owner entries under one key, seen by the HANDLER.
 *
 * The claim-time check catches a key that already collides when a
 * thread first registers, which is the arm64 Darwin
 * __builtin_thread_pointer trap.  It cannot catch a key that is
 * distinct at the claim and ambiguous later, because it runs once per
 * thread and no thread ever looks again; the handler then matched
 * whichever entry the drifted key reached and kept ANOTHER thread's
 * read sides.  That thread does not exist in the child, so nothing
 * there can unlock its slot and every grace period in the child hangs
 * forever -- the "worse than keeping none" outcome the check is
 * documented to prevent.
 *
 * So the handler counts the live entries under the key and keeps
 * nothing when there is more than one.  The test plants the second
 * entry through a test-only hook, because a real ambiguous key needs a
 * platform whose thread pointer is not per-thread and no host can be
 * asked to produce one.  The child must then complete a grace period at
 * once (it kept nothing, including its own read side) and report the
 * conservative path exactly once.
 */
#if !defined(_WIN32)
extern int __xtc_rcu_owner_collide(int on);
#endif

static int
kc_child(xtc_log_t *log)
{
	alarm(10);
	g_cw_n = 0;
	g_cw_table = 0;
	/* Kept nothing, so this completes even though the forking thread
	 * held a read side at the fork. */
	xtc_rcu_synchronize();
	/* The first registration after the fork: where the warning comes
	 * from.  It must name the table, not a stale entry. */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(log);
	if (g_cw_n != 1)
		return 2;
	if (!g_cw_table)
		return 3;
	return 0;
}

static MunitResult
test_fork_key_collision(const MunitParameter p[], void *d)
{
	xtc_log_opts_t opts = XTC_LOG_OPTS_INIT;
	xtc_log_t *saved;
	pthread_t other;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	if (__xtc_rcu_tp_key() == NULL)
		return MUNIT_SKIP; /* conservative target: no table at all */
	saved = xtc_log_default();
	opts.sink = cw_sink;
	opts.sink_fd = -1;
	opts.floor = XTC_LOG_WARN;
	munit_assert_int(xtc_log_create(&opts, &g_cw_log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(g_cw_log), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fa_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_other_in, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	/* A second registered thread, so the table is not one entry. */
	munit_assert_int(pthread_create(&other, NULL, fa_other, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fa_other_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_lock(); /* the read side the child must NOT keep */
	munit_assert_int(__xtc_rcu_owner_collide(1), ==, XTC_OK);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(kc_child(g_cw_log));
	munit_assert_int(fk_wait_child(pid), ==, 0);
	/*
	 * Only the CHILD went conservative: the handler runs there, so the
	 * parent's own table is untouched and its later forks are eager.
	 */
	munit_assert_int(__xtc_rcu_owner_collide(0), ==, XTC_OK);
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_fa_go, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(other, NULL), ==, 0);
	xtc_rcu_fini();
	if (saved != NULL)
		munit_assert_int(xtc_log_set_default(saved), ==, XTC_OK);
	else
		(void)xtc_log_swap_default(g_cw_log, &saved);
	xtc_log_destroy(g_cw_log);
	g_cw_log = NULL;
	return MUNIT_OK;
}

/*
 * RS1: a thread whose own key MOVED must say so at once, not at the next
 * fork.
 *
 * __rcu_owner_claim re-checks on every registration that this thread's
 * key still matches the one its owner entry carries, and turns the eager
 * path off for the process when it does not.  That is the right action,
 * and on its own it was SILENT: the warning reads __rcu_forked_cold,
 * which only the fork handler set, so a process whose key drifted and
 * never forked again reported nothing at all, and one that forked later
 * was told its "owner table" was unavailable -- blaming a collision or a
 * full table for a key that had moved.
 *
 * The drift cannot happen on any target libxtc has a key for (rcu.c's
 * key comment measures the relation to pthread_self() on each), which is
 * why the warning needs a planted condition: the test moves the key its
 * own entry stores (__xtc_rcu_owner_keymove), registers again, and
 * requires the warning in that very call, naming the key and not the
 * table.  Then it puts the key back and checks the next fork is eager
 * again, so the hook cannot leave the process wedged for later cases.
 */
#if !defined(_WIN32)
extern int __xtc_rcu_owner_keymove(int on);
#endif

static MunitResult
test_fork_key_moved(const MunitParameter p[], void *d)
{
	xtc_log_opts_t opts = XTC_LOG_OPTS_INIT;
	xtc_log_t *saved;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	if (__xtc_rcu_tp_key() == NULL)
		return MUNIT_SKIP; /* conservative target: no entry to move */
	saved = xtc_log_default();
	opts.sink = cw_sink;
	opts.sink_fd = -1;
	opts.floor = XTC_LOG_WARN;
	munit_assert_int(xtc_log_create(&opts, &g_cw_log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(g_cw_log), ==, XTC_OK);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_rcu_read_lock(); /* registers and claims this thread's entry */
	xtc_rcu_read_unlock();

	g_cw_n = 0;
	g_cw_table = 0;
	munit_assert_int(__xtc_rcu_owner_keymove(1), ==, XTC_OK);
	/*
	 * A registration slow path, which is where the re-check runs.  The
	 * generation bump makes this thread's cached slot stale, so the
	 * next read_lock takes it; without that the fast path would skip
	 * the claim entirely and prove nothing.
	 */
	xtc_rcu_fini();
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(g_cw_log);
	/* THE POINT: the warning fires HERE, with no fork in between. */
	munit_assert_int(g_cw_n, ==, 1);
	munit_assert_false(g_cw_table);
	munit_assert_not_null(strstr(g_cw_buf, "key changed"));
	/* And only once, however many registrations follow. */
	xtc_rcu_fini();
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(g_cw_log);
	munit_assert_int(g_cw_n, ==, 1);

	munit_assert_int(__xtc_rcu_owner_keymove(0), ==, XTC_OK);
	xtc_rcu_fini();
	if (saved != NULL)
		munit_assert_int(xtc_log_set_default(saved), ==, XTC_OK);
	else
		(void)xtc_log_swap_default(g_cw_log, &saved);
	xtc_log_destroy(g_cw_log);
	g_cw_log = NULL;
	return MUNIT_OK;
}

/*
 * S4a: the conservative path's documented behaviour, on a build that
 * takes it.
 *
 * A target with no verified thread-pointer key ships the conservative
 * path as its ONLY path -- 32-bit x86, arm32, POWER, s390x, riscv32 --
 * and nothing in make check exercised it, because every host the
 * project gates on has a key.  XTC_RCU_NO_TP_KEY forces it, and
 * test/dist/test_rcu_conservative.sh builds the library that way and
 * runs this case; on an ordinary build it skips.
 *
 * What xtc_rcu(3) promises there, and what this asserts: the child
 * keeps NO read sides, so a grace period in it completes at once even
 * though the forking thread held one at the fork; it is never unsafe,
 * only less live; and the child's first rcu call reports it exactly
 * once, naming the table.  The parent is unaffected, so its own grace
 * periods still wait for its readers.
 */
static int
nk_child(xtc_log_t *log)
{
	alarm(10);
	g_cw_n = 0;
	g_cw_table = 0;
	xtc_rcu_synchronize(); /* nothing was kept, so this returns */
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(log);
	if (g_cw_n != 1)
		return 2;
	if (!g_cw_table)
		return 3;
	/* And only once per process, however many slow paths follow. */
	xtc_rcu_synchronize();
	xtc_rcu_read_lock();
	xtc_rcu_read_unlock();
	(void)xtc_log_drain(log);
	if (g_cw_n != 1)
		return 4;
	return 0;
}

static MunitResult
test_fork_no_key(const MunitParameter p[], void *d)
{
	xtc_log_opts_t opts = XTC_LOG_OPTS_INIT;
	xtc_log_t *saved;
	pthread_t other, sy;
	pid_t pid;
	(void)p;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	if (__xtc_rcu_tp_key() != NULL)
		return MUNIT_SKIP; /* a build with a key: not this path */
	saved = xtc_log_default();
	opts.sink = cw_sink;
	opts.sink_fd = -1;
	opts.floor = XTC_LOG_WARN;
	munit_assert_int(xtc_log_create(&opts, &g_cw_log), ==, XTC_OK);
	munit_assert_int(xtc_log_set_default(g_cw_log), ==, XTC_OK);
	xtc_atomic_store_i32(&g_fa_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fa_other_in, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);
	munit_assert_int(pthread_create(&other, NULL, fa_other, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fa_other_in, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_read_lock(); /* the read side the child must NOT keep */
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0)
		_exit(nk_child(g_cw_log));
	munit_assert_int(fk_wait_child(pid), ==, 0);
	/* The parent still waits for its own readers: this thread's read
	 * side and the other thread's are both open. */
	xtc_atomic_store_i32(&g_h1_synced, 0, xtc_mo_seq_cst);
	munit_assert_int(pthread_create(&sy, NULL, h1_syncer, NULL), ==, 0);
	{
		int64_t deadline = xtc_clock_mono() + 200LL * 1000 * 1000;
		while (!xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire) &&
		    xtc_clock_mono() < deadline)
			sched_yield();
		munit_assert_false(xtc_atomic_load_i32(&g_h1_synced,
		    xtc_mo_acquire));
	}
	xtc_rcu_read_unlock();
	xtc_atomic_store_i32(&g_fa_go, 1, xtc_mo_seq_cst);
	munit_assert_int(pthread_join(other, NULL), ==, 0);
	munit_assert_int(pthread_join(sy, NULL), ==, 0);
	munit_assert_true(xtc_atomic_load_i32(&g_h1_synced, xtc_mo_acquire));
	xtc_rcu_fini();
	if (saved != NULL)
		munit_assert_int(xtc_log_set_default(saved), ==, XTC_OK);
	else
		(void)xtc_log_swap_default(g_cw_log, &saved);
	xtc_log_destroy(g_cw_log);
	g_cw_log = NULL;
	return MUNIT_OK;
}

/*
 * DOMAINS ACROSS fork().  The handler resets every element of the fixed
 * array, so a read side kept on a NON-DEFAULT domain must stand in the
 * child exactly as one on the default domain does, and the child's grace
 * periods on that domain must work.  These are the cases the fork half of
 * the design is answerable for, in the shapes p169's review history
 * settled on (REVIEW-rcufork B1 and B2).
 *
 * Each child retires on the domain and synchronizes it ON ANOTHER THREAD
 * while still inside the read side it inherited, because synchronizing on
 * the forking thread would be the documented self-deadlock.  The object
 * must not be freed until that inherited read side is unlocked.
 */
static int *g_fd_freed;    /* MAP_SHARED: a grandchild's store must reach us */
static xtc_rcu_domain_t *g_fd_dom;

static void
fd_free(void *p)
{
	free(p);
	if (g_fd_freed != NULL)
		xtc_atomic_store_i32(g_fd_freed, 1, xtc_mo_seq_cst);
}

static void *
fd_syncer(void *arg)
{
	(void)arg;
	xtc_rcu_domain_synchronize(g_fd_dom);
	xtc_rcu_domain_synchronize(g_fd_dom);
	xtc_rcu_domain_synchronize(g_fd_dom);
	return NULL;
}

/*
 * In the child: the inherited read side on g_fd_dom still holds off that
 * domain's grace period, and releasing it lets the retirement go.
 */
static int
fd_child(void)
{
	int64_t deadline;
	pthread_t s;
	void *q;

	alarm(10);
	if ((q = malloc(16)) == NULL)
		return 2;
	xtc_rcu_domain_retire(g_fd_dom, q, fd_free);
	if (pthread_create(&s, NULL, fd_syncer, NULL) != 0)
		return 3;
	deadline = xtc_clock_mono() + 400LL * 1000 * 1000;
	while (xtc_clock_mono() < deadline)
		sched_yield();
	if (xtc_atomic_load_i32(g_fd_freed, xtc_mo_seq_cst))
		return 9; /* freed under the inherited read side */
	xtc_rcu_domain_read_unlock(g_fd_dom);
	deadline = xtc_clock_mono() + 3LL * 1000 * 1000 * 1000;
	while (!xtc_atomic_load_i32(g_fd_freed, xtc_mo_seq_cst) &&
	    xtc_clock_mono() < deadline)
		sched_yield();
	if (!xtc_atomic_load_i32(g_fd_freed, xtc_mo_seq_cst))
		return 8; /* the read side ended but the period never completed */
	pthread_join(s, NULL);
	return 0;
}

/*
 * The routes:
 *   "plain" -- a read side on a non-default domain, kept across one fork.
 *              Plant 183's case: a handler that fixes up only domain 0
 *              leaves this domain's registry naming the parent's threads,
 *              so the child's first period there never returns.
 *   "grand" -- fork, then fork again (REVIEW-rcufork B2): the handler's
 *              own generation bump is the one that leaves the owner entry
 *              behind, and the GRANDCHILD is what must still hold the
 *              read side.
 *   "freed" -- B1's shape with a non-default domain: a fiber reads the
 *              domain, its loop is destroyed (so the slot names a freed
 *              task struct), and then the process forks.  The handler must
 *              neither dereference nor keep that slot.
 *   "after" -- a domain created AFTER a fork, in the child, works: the
 *              child's array is its own and a create there is ordinary.
 */
static int g_fd_go, g_fd_other_in;

/* Another thread, registered on the domain and inside a read side, so the
 * child has a slot it must DROP (its thread does not exist there). */
static void *
fd_other(void *arg)
{
	(void)arg;
	xtc_rcu_domain_read_lock(g_fd_dom);
	xtc_atomic_store_i32(&g_fd_other_in, 1, xtc_mo_seq_cst);
	while (!xtc_atomic_load_i32(&g_fd_go, xtc_mo_seq_cst))
		sched_yield();
	xtc_rcu_domain_read_unlock(g_fd_dom);
	return NULL;
}

/* A fiber that takes and releases a read side on g_fd_dom, so its slot
 * stays in the fiber table keyed on a task struct the loop then frees. */
static void
fd_fiber(void *arg)
{
	(void)arg;
	xtc_rcu_domain_read_lock(g_fd_dom);
	xtc_rcu_domain_read_unlock(g_fd_dom);
}

/* In a child forked before any domain existed: create one here and use it. */
static int
fd_after_child(void)
{
	xtc_rcu_domain_t *c = NULL;
	void *q;
	int i;

	alarm(10);
	if (xtc_rcu_domain_create(&c) != XTC_OK || c == NULL)
		return 2;
	g_fd_dom = c;
	if ((q = malloc(16)) == NULL)
		return 3;
	/* A full bracket and a retirement the child's own periods reclaim. */
	xtc_rcu_domain_read_lock(c);
	xtc_rcu_domain_read_unlock(c);
	xtc_rcu_domain_retire(c, q, fd_free);
	for (i = 0; i < 4; i++)
		xtc_rcu_domain_synchronize(c);
	if (!xtc_atomic_load_i32(g_fd_freed, xtc_mo_seq_cst))
		return 4;
	if (xtc_rcu_domain_destroy(c) != XTC_OK)
		return 5;
	return 0;
}

static MunitResult
test_fork_domain(const MunitParameter p[], void *d)
{
	const char *route = munit_parameters_get(p, "route");
	xtc_rcu_domain_t *dom = NULL;
	xtc_loop_t *l = NULL;
	pthread_t other;
	pid_t pid;
	(void)d;

	if (fk_tsan())
		return MUNIT_SKIP;
	g_fd_freed = mmap(NULL, sizeof *g_fd_freed, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	munit_assert_ptr_not_equal(g_fd_freed, MAP_FAILED);
	xtc_atomic_store_i32(g_fd_freed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fd_go, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_fd_other_in, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);

	/* A domain created after a fork: no domain exists before it. */
	if (strcmp(route, "after") == 0) {
		xtc_rcu_read_lock();   /* the default domain, kept as always */
		pid = fork();
		munit_assert_int(pid, >=, 0);
		if (pid == 0)
			_exit(fd_after_child());
		munit_assert_int(fk_wait_child(pid), ==, 0);
		xtc_rcu_read_unlock();
		xtc_rcu_fini();
		munit_assert_int(munmap(g_fd_freed, sizeof *g_fd_freed), ==, 0);
		g_fd_freed = NULL;
		return MUNIT_OK;
	}

	munit_assert_int(xtc_rcu_domain_create(&dom), ==, XTC_OK);
	g_fd_dom = dom;

	/*
	 * B1's shape: a fiber reads the domain and its loop is destroyed, so
	 * the slot in the fiber table names a task struct that is gone.  The
	 * handler must not touch it, and must not keep it.
	 */
	if (strcmp(route, "freed") == 0) {
		munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(l, fd_fiber, NULL, NULL, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
		xtc_loop_destroy(l); /* frees the task the slot names */
	}

	/* Another thread inside a read side on the domain: the child must
	 * drop its slot, or every period in the child would wait for it. */
	munit_assert_int(pthread_create(&other, NULL, fd_other, NULL), ==, 0);
	while (!xtc_atomic_load_i32(&g_fd_other_in, xtc_mo_seq_cst))
		sched_yield();

	xtc_rcu_domain_read_lock(dom); /* THE read side the child must keep */
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		if (strcmp(route, "grand") != 0)
			_exit(fd_child());
		/* The grandchild must still hold it; the child only forks
		 * again and reports what it got. */
		pid = fork();
		if (pid == 0)
			_exit(fd_child());
		_exit(pid > 0 ? fk_wait_child(pid) : 7);
	}
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_atomic_store_i32(&g_fd_go, 1, xtc_mo_seq_cst);
	xtc_rcu_domain_read_unlock(dom);
	munit_assert_int(pthread_join(other, NULL), ==, 0);
	munit_assert_int(xtc_rcu_domain_destroy(dom), ==, XTC_OK);
	xtc_rcu_fini();
	munit_assert_int(munmap(g_fd_freed, sizeof *g_fd_freed), ==, 0);
	g_fd_freed = NULL;
	return MUNIT_OK;
}

static char *fd_routes[] = { "plain", "grand", "freed", "after", NULL };
static MunitParameterEnum fd_params[] = { { "route", fd_routes },
	{ NULL, NULL } };

/*
 * xtc_rcu_fini REFUSES while a created domain is live, by panicking: it
 * frees every slot record in the process and resets every domain's epoch,
 * which a live domain cannot survive, and the function returns void so
 * there is no code to hand back (the same bargain xtc_par_destroy makes
 * for a pool destroyed mid-dispatch).
 *
 * A panic aborts, so the check runs in a forked child and the parent reads
 * the signal.  fk_wait_child reports 100 + the signal, so SIGABRT is 106.
 */
static MunitResult
test_domain_fini_refuses(const MunitParameter p[], void *d)
{
	xtc_rcu_domain_t *a = NULL;
	pid_t pid;
	int rc;
	(void)p; (void)d;

	if (fk_tsan())
		return MUNIT_SKIP; /* TSan refuses fork in a threaded process */
	munit_assert_int(xtc_rcu_init(), ==, XTC_OK);

	/* With a live domain: the child dies on the panic. */
	munit_assert_int(xtc_rcu_domain_create(&a), ==, XTC_OK);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		xtc_rcu_fini();  /* must not return */
		_exit(0);
	}
	rc = fk_wait_child(pid);
	munit_assert_int(rc, ==, 100 + SIGABRT);

	/* Destroyed first: fini is fine, in a child and then here. */
	munit_assert_int(xtc_rcu_domain_destroy(a), ==, XTC_OK);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		xtc_rcu_fini();
		_exit(0);
	}
	munit_assert_int(fk_wait_child(pid), ==, 0);
	xtc_rcu_fini();
	return MUNIT_OK;
}

#endif /* !_WIN32 */

static MunitTest tests[] = {
	{ "/basic",          test_basic,           NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/blocks_reclaim", test_blocks_reclaim,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reader_before_first_sync", test_reader_before_first_sync, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_readers_migrate", test_fiber_readers_migrate, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/thread_reader_after_fini", test_thread_reader_after_fini, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/retire_oom", test_retire_oom, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/reader_oom", test_reader_oom, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/concurrent_synchronize", test_concurrent_synchronize, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/concurrent_stress", test_concurrent_stress, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/publish_order", test_publish_order, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/synchronize_parks", test_synchronize_parks, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/retire_async", test_retire_async, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/retire_async_others_advance", test_retire_async_others_advance,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/retire_async_stress", test_retire_async_stress, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dead_fiber_read_side", dg_route, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    dg_params },
	{ "/retire_async_bound", test_retire_async_bound, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_isolation", test_domain_isolation, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_retire", test_domain_retire, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_overlap", test_domain_overlap, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_many_per_reader", test_domain_many_per_reader, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_cap", test_domain_cap, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_recycle_epoch", test_domain_recycle_epoch, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_destroy_drains", test_domain_destroy_drains, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_destroy_reader", test_domain_destroy_reader, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_null_is_default", test_domain_null_is_default, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_recycle_cached_slot", test_domain_recycle_cached_slot,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_async_no_starve", test_domain_async_no_starve, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_async_own_period", test_domain_async_own_period, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_async_many", test_domain_async_many, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_async_destroy_drains", test_domain_async_destroy_drains,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/domain_async_null_is_default", test_domain_async_null_is_default,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/domain_fini_refuses", test_domain_fini_refuses, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_domain", test_fork_domain, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, fd_params },
	{ "/retire_async_fork", test_retire_async_fork, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/concurrent_registration", test_concurrent_registration, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_during_churn", test_fork_during_churn, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_parked_writer", test_fork_parked_writer, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_other_reader", test_fork_other_reader, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fini_free_fn_calls_back", test_fini_free_fn_calls_back, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_retiring", test_fork_retiring, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_parked_fiber", test_fork_parked_fiber, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_kept_loop_fini", test_fork_kept_loop_fini, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_unlock_after_refresh", test_fork_unlock_after_refresh, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_inherited_callback", test_fork_inherited_callback, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_child_thread_first", test_fork_child_thread_first, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_thread_pointer_reuse", test_fork_thread_pointer_reuse, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_from_fiber", test_fork_from_fiber, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_many_syncers", test_fork_many_syncers, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_freed_task", test_fork_freed_task, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_recycled_slot", test_fork_recycled_slot, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_after_gen_bump", test_fork_after_gen_bump, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, fa_params },
	{ "/fork_cold_warning", test_fork_cold_warning, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, cw_params },
	{ "/fork_key_collision", test_fork_key_collision, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_key_moved", test_fork_key_moved, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fork_no_key", test_fork_no_key, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m13/rcu", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
