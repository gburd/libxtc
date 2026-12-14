#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_slab.h"
#include "xtc_async.h"     /* xtc_yield */
#include "xtc_sim.h"

/*
 * DST coverage of the slab allocator (src/ptc/slab.c): a
 * libumem-style slab + per-loop magazine cache over a shared cache
 * mutex.  NON-blocking (the fast path is a lock-free magazine pop; the
 * slow path takes the cache mutex over a short section, no yield), so
 * it is sim-safe as-is -- NO shim.  Under the single-thread sim all
 * fibers share one TLS magazine per cache, but that only caches FREED
 * pointers; a LIVE object is owned by its allocator across yields, and
 * alloc/free never yield internally, so no two fibers can ever hold the
 * same live object.  The seeded scheduler owns the alloc/free
 * interleaving.
 *
 * Each fiber runs ITERS rounds: alloc an object, stamp it with a
 * pointer-unique tag {id, iter, magic}, yield (so the free-list /
 * magazine churns under other fibers), verify the tag is UNCHANGED
 * (a double-alloc handing this address to another fiber would corrupt
 * it), then free.
 *
 * INVARIANTS: (a) quiescence (rc == XTC_OK); (b) NO DOUBLE-ALLOC (every
 * verify sees its own tag), NO leak (n_inuse == 0 after the run), and
 * alloc/free counts balance; (c) byte-identical REPLAY (an
 * order-sensitive fold + sim state hash); (d) a different seed reorders
 * but stays consistent.  A slab.alloc.magazine_miss buggify forces the
 * magazine-miss (cache-lock) slow path so the shared free-list is
 * exercised even when the fast path would hit.  Footprint tiny + per-run
 * free (ASan-clean).
 */

#define N_LOOPS  4
#define WORKERS  8
#define ITERS    6
#define OBJ_SIZE 48
#define MAGIC    0x5A1Bu

struct obj {
	uint32_t magic;
	uint16_t id;
	uint16_t iter;
	uint8_t  pad[OBJ_SIZE - 8];
};

static xtc_slab_t *g_slab;
static unsigned g_place;  /* XTC_SLAB_NODE | XTC_SLAB_HUGE for the placed pass */
static int g_dbl;  /* a live object was corrupted (double-alloc) */
static int g_null; /* alloc returned NULL (OOM -- bug here) */
static int g_done;
static long g_hash;

static void
fold(long v)
{
	long h = xtc_atomic_load_long(&g_hash, xtc_mo_relaxed);
	h = (long)((unsigned long)h * 1000003UL +
		    (unsigned long)(v + 1));
	xtc_atomic_store_long(&g_hash, h, xtc_mo_relaxed);
}

static void
slab_worker(void *arg)
{
	int id = (int)(intptr_t)arg;
	int it;

	for (it = 0; it < ITERS; it++) {
		struct obj *o = xtc_slab_alloc(g_slab);
		if (o == NULL) {
			xtc_atomic_fetch_add_i32(&g_null, 1, xtc_mo_relaxed);
			continue;
		}
		o->magic = MAGIC;
		o->id = (uint16_t)id;
		o->iter = (uint16_t)it;
		xtc_yield();            /* churn the allocator under peers */
		/* Verify our tag survived: a double-alloc that gave this
		 * address to another fiber would have overwritten it. */
		if (o->magic != MAGIC || o->id != (uint16_t)id ||
		    o->iter != (uint16_t)it)
			xtc_atomic_fetch_add_i32(&g_dbl, 1, xtc_mo_relaxed);
		fold((long)id * 131 + it);
		xtc_slab_free(g_slab, o);
		xtc_yield();
	}
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_relaxed);
}

static int
run_slab(uint64_t seed, int *out_done, int *out_dbl,
    int *out_null, uint64_t *out_inuse, long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	xtc_slab_opts_t opts = XTC_SLAB_OPTS_INIT;
	xtc_slab_stats_t st;
	int i, rc;

	xtc_atomic_store_i32(&g_dbl, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_null, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	opts.name = "slab.dst";
	opts.obj_size = sizeof(struct obj);
	opts.align = 8;
	opts.chunk_size = 4096;      /* small chunks -> exercise slow path */
	opts.magazine_size = 4;      /* small magazine -> more misses */
	/* Placed chunks: a node the synthetic host does not have, which
	 * the simulator ignores (plain memory), so the run is the same. */
	opts.flags |= g_place;
	opts.node = 5;

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK) return -1;
	if (xtc_slab_create(&opts, &g_slab) != XTC_OK) {
		xtc_exec_destroy(e); return -1;
	}
	for (i = 0; i < WORKERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, (unsigned)(i % N_LOOPS)),
		    slab_worker, (void *)(intptr_t)i, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 5000000);

	*out_done = xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst);
	*out_dbl = xtc_atomic_load_i32(&g_dbl, xtc_mo_seq_cst);
	*out_null = xtc_atomic_load_i32(&g_null, xtc_mo_seq_cst);
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	(void)xtc_slab_stat(g_slab, &st);
	*out_inuse = st.n_inuse;
	*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	if (out_state) *out_state = xtc_sim_state_hash(e);
	xtc_slab_destroy(g_slab);
	g_slab = NULL;
	xtc_exec_destroy(e);
	return rc;
}

static int
check(const char *tag, uint64_t seed_a, uint64_t seed_b)
{
	int d1 = 0, x1 = 0, n1 = 0, d2 = 0, x2 = 0, n2 = 0;
	int d3 = 0, x3 = 0, n3 = 0;
	uint64_t iu1 = 1, iu2 = 1, iu3 = 1, s1 = 0, s2 = 0, s3 = 0;
	long h1 = 0, h2 = 0, h3 = 0;
	int rc;

	rc = run_slab(seed_a, &d1, &x1, &n1, &iu1, &h1, &s1);
	if (rc != XTC_OK) {
		printf("FAIL: slab %s rc=%d (hang?)\n", tag, rc);
		return 1;
	}
	(void)run_slab(seed_a, &d2, &x2, &n2, &iu2, &h2, &s2);
	rc = run_slab(seed_b, &d3, &x3, &n3, &iu3, &h3, &s3);
	if (rc != XTC_OK) {
		printf("FAIL: slab %s diff-seed rc=%d\n", tag, rc);
		return 1;
	}
	printf("slab %-8s run1: done=%d double-alloc=%d null=%d "
	    "inuse=%llu hash=%ld state=%016llx\n", tag, d1, x1, n1,
	    (unsigned long long)iu1, h1, (unsigned long long)s1);
	if (d1 != WORKERS) {
		printf("FAIL: not all slab workers finished (done=%d "
		    "want %d)\n", d1, WORKERS); return 1;
	}
	if (x1 != 0) {
		printf("FAIL: DOUBLE-ALLOC -- %d live objects corrupted\n",
		    x1); return 1;
	}
	if (n1 != 0) {
		printf("FAIL: %d allocs returned NULL (unexpected OOM)\n", n1);
		return 1;
	}
	if (iu1 != 0) {
		printf("FAIL: slab leak -- %llu objects still in use after "
		    "run\n", (unsigned long long)iu1); return 1;
	}
	if (d1 != d2 || x1 != x2 || n1 != n2 || iu1 != iu2 || h1 != h2 ||
	    s1 != s2) {
		printf("FAIL: slab %s did not replay (hash %ld/%ld state "
		    "%016llx/%016llx)\n", tag, h1, h2,
		    (unsigned long long)s1, (unsigned long long)s2);
		return 1;
	}
	if (d3 != WORKERS || x3 != 0 || n3 != 0 || iu3 != 0) {
		printf("FAIL: slab %s diff-seed inconsistent (done=%d "
		    "double=%d null=%d inuse=%llu)\n", tag, d3, x3, n3,
		    (unsigned long long)iu3); return 1;
	}
	return 0;
}

int
main(void)
{
	if (check("seedA", 0x51AB1, 0x62BC2) != 0) return 1;
	if (check("seedC", 0x73CD3, 0x84DE4) != 0) return 1;
	g_place = XTC_SLAB_NODE | XTC_SLAB_HUGE;
	if (check("placed", 0x51AB1, 0x62BC2) != 0) return 1;
	g_place = 0;

	printf("OK: slab no double-alloc + no leak (inuse 0) + balanced "
	    "alloc/free, replayed; different seed reorders and stays "
	    "consistent\n");
	return 0;
}
