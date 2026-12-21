/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_preadn.c
 *	Deterministic Simulation Testing of the batched positioned read,
 *	xtc_aio_preadn (2.5), under the seeded single-thread simulator with
 *	the sim I/O backend.
 *
 *	Each worker owns a region of the file, writes every block of it
 *	with a byte naming that block, fdatasyncs, then reads the whole
 *	region back in ONE xtc_aio_preadn whose requests are in a
 *	scrambled order, and checks that each request got its own block's
 *	bytes and its own byte count.  With seeded I/O faults armed, the
 *	sim backend defers each completion by a seeded latency, so the
 *	completions of one batch land in a replayable order rather than
 *	inline -- which is the state the batch's park loop has to survive.
 *
 *	Invariants (per seed):
 *	  (a) BYTES:  every request's buffer holds the bytes of ITS block,
 *	              so a result or a buffer that went to the wrong
 *	              request is caught (plant 205).
 *	  (b) DONE:   no request is left unfinished when the call returns,
 *	              so a park loop that stops early is caught (plant
 *	              204): an unfinished request still holds the sentinel
 *	              the worker put in res, and its buffer the sentinel it
 *	              put there.
 *	  (c) the run reaches clean quiescence (no deferred completion of a
 *	      batch lost its wakeup).
 *	  (d) REPLAY: the same seed reproduces the result hash and the
 *	      scheduler state hash.
 *	  (e) INLINE: one more run with the faults off, where every read
 *	      completes at submit and posts no wake (as IOCP does for a
 *	      cached read), passes (a) to (c) too (davros report 45).
 *
 *	A short read is legal here (the seeded fault model reports one), so
 *	(a) checks the bytes a request actually got, and (b) is about the
 *	sentinel, not about the length.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define N_LOOPS   3
#define N_WORKERS 5
#define BLK       512
#define NREQ      8                     /* requests per batch */
#define REGION    (BLK * NREQ)

#define BUF_SENTINEL  0xA5

static int  g_fd;
static int  g_ok;       /* workers whose whole batch was correct */
static int  g_done;
static int  g_early;    /* requests that reported 0 bytes */
static int  g_wrong;    /* requests whose bytes were not their own */
static long g_hash;     /* fold of byte counts (replay check) */
static int  g_faults = 1; /* 0: every completion inline, for (e) */

static void
fold(long v)
{
	long h;
	do {
		h = xtc_atomic_load_long(&g_hash, xtc_mo_relaxed);
	} while (!xtc_atomic_cas_weak_long(&g_hash, &h,
	    (long)((unsigned long)h * 1000003UL + (unsigned long)(v + 11)),
	    xtc_mo_relaxed, xtc_mo_relaxed));
}

/* The byte filling block b of worker id's region. */
static unsigned char
blk_byte(long id, int b)
{
	return (unsigned char)((id * 31 + b * 17 + 5) & 0xff);
}

/* Which block of its own region request i reads: a fixed scramble, so a
 * result published on the wrong request shows up as wrong bytes. */
static int
req_block(int i)
{
	return (i * 5 + 3) % NREQ;
}

/* How many bytes request i asks for.  Distinct per request, so a result
 * published on the wrong request is a wrong NUMBER and not just wrong
 * bytes -- the only way plant 205 is observable. */
static uint32_t
req_len(int i)
{
	return (uint32_t)(BLK - i * 16);
}

static void
preadn_worker(void *arg)
{
	long id = (long)(intptr_t)arg;
	int64_t base = id * REGION;
	unsigned char w[REGION], r[REGION];
	xtc_aio_req_t req[NREQ];
	size_t n = 0;
	int b, i, bad = 0;

	/* Lay down the region, one block at a time, each naming itself. */
	for (b = 0; b < NREQ; b++) {
		memset(w + (size_t)b * BLK, blk_byte(id, b), BLK);
		(void)xtc_aio_pwrite(g_fd, w + (size_t)b * BLK, BLK,
		    base + (int64_t)b * BLK, &n);
	}
	(void)xtc_aio_fdatasync(g_fd);

	/* Read it back as one batch, in the scrambled order. */
	memset(r, BUF_SENTINEL, sizeof r);
	for (i = 0; i < NREQ; i++) {
		memset(&req[i], 0, sizeof req[i]);
		req[i].size = sizeof req[i];
		req[i].fd = g_fd;
		req[i].buf = r + (size_t)i * BLK;
		req[i].len = req_len(i);
		req[i].off = base + (int64_t)req_block(i) * BLK;
	}
	if (xtc_aio_preadn(req, NREQ) != XTC_OK) {
		xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_seq_cst);
		return;
	}

	for (i = 0; i < NREQ; i++) {
		unsigned char want = blk_byte(id, req_block(i));
		const unsigned char *got = r + (size_t)i * BLK;
		int64_t n = req[i].res;
		int64_t k;

		fold((long)n);
		/* (b) DONE: a read of a non-zero length inside the file
		 * moves at least one byte or fails, so 0 means the call
		 * returned before this request's completion landed. */
		if (n == 0) {
			xtc_atomic_fetch_add_i32(&g_early, 1, xtc_mo_seq_cst);
			bad = 1;
			continue;
		}
		if (n < 0)
			continue;        /* a seeded failure: legal, no bytes */
		/* (a) BYTES: whatever this request reports must be ITS
		 * block's bytes, all the way to the reported count.  A short
		 * read is legal; a wrong byte is not, and neither is the
		 * buffer sentinel inside the reported span -- which is how a
		 * result longer than the read shows up. */
		for (k = 0; k < n; k++)
			if (got[k] != want) {
				xtc_atomic_fetch_add_i32(&g_wrong, 1,
				    xtc_mo_seq_cst);
				bad = 1;
				break;
			}
	}
	if (!bad)
		xtc_atomic_fetch_add_i32(&g_ok, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_seq_cst);
}

static void
coordinator(void *arg)
{
	xtc_exec_t *e = arg;
	int tries;

	for (tries = 0; tries < 8000; tries++) {
		if (xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst) >= N_WORKERS)
			break;
		(void)xtc_proc_sleep(1000 * 1000LL);
	}
	(void)xtc_proc_sleep(2 * 1000 * 1000LL);
	(void)xtc_exec_stop(e);
}

static int
run_one(uint64_t seed, int *out_ok, int *out_early, int *out_wrong,
    long *out_hash, uint64_t *out_state)
{
	xtc_exec_t *e = NULL;
	char path[512];
	const char *td = getenv("TMPDIR");
	int i, rc;

	xtc_atomic_store_i32(&g_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_early, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_wrong, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_hash, 0, xtc_mo_seq_cst);

	/* Honor TMPDIR (the swarm convention); never a hardcoded path. */
	(void)snprintf(path, sizeof path, "%s/sim_preadn_XXXXXX",
	    td != NULL && *td != '\0' ? td : "/tmp");
	g_fd = mkstemp(path);
	if (g_fd < 0) {
		char p2[] = "sim_preadn_XXXXXX";
		g_fd = mkstemp(p2);
		if (g_fd < 0)
			return -1;
		(void)unlink(p2);
	} else
		(void)unlink(path);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) !=
	    XTC_OK) {
		close(g_fd);
		return -1;
	}
	xtc_exec_set_service_mode(e, 1);
	/* Seeded completion latency, so a batch's completions land in a
	 * replayable order instead of inline -- the state the park loop has
	 * to survive.  A small error share, so a short read and an EIO are
	 * both reached. */
	if (g_faults)
		xtc_sim_io_faults_enable(50 * 1000LL, 500 * 1000LL, 20);

	for (i = 0; i < N_WORKERS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, i % N_LOOPS),
		    preadn_worker, (void *)(intptr_t)i, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), coordinator, e, NULL, NULL);

	rc = xtc_sim_exec_run(e, seed, 20000000);

	if (out_ok)
		*out_ok = xtc_atomic_load_i32(&g_ok, xtc_mo_seq_cst);
	if (out_early)
		*out_early = xtc_atomic_load_i32(&g_early, xtc_mo_seq_cst);
	if (out_wrong)
		*out_wrong = xtc_atomic_load_i32(&g_wrong, xtc_mo_seq_cst);
	if (out_hash)
		*out_hash = xtc_atomic_load_long(&g_hash, xtc_mo_seq_cst);
	if (out_state)
		*out_state = xtc_sim_state_hash(e);

	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);
	close(g_fd);
	return rc;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0x70726e; /* "prn" */
	int n = 16, i, fails = 0, in_ok = 0, in_early = 0, in_wrong = 0;
	int in_rc;
	long in_h = 0;
	uint64_t in_st = 0;

	if (argc > 1)
		base = strtoull(argv[1], NULL, 0);
	if (argc > 2)
		n = atoi(argv[2]);

	printf("== batched-preadn DST: %d seeds from base 0x%llx ==\n", n,
	    (unsigned long long)base);

	for (i = 0; i < n; i++) {
		uint64_t seed = base + (uint64_t)i * 0x9E3779B97F4A7C15ull;
		int ok = 0, ok2 = 0, early = 0, wrong = 0, rc, rc2, pass = 1;
		long h = 0, h2 = 0;
		uint64_t st = 0, st2 = 0;

		rc = run_one(seed, &ok, &early, &wrong, &h, &st);
		if (rc != XTC_OK)
			pass = 0;
		if (early != 0) {
			printf("  seed 0x%016llx: FAIL DONE: %d request(s) "
			    "of a returned xtc_aio_preadn were still "
			    "unfinished\n", (unsigned long long)seed, early);
			pass = 0;
		}
		if (wrong != 0) {
			printf("  seed 0x%016llx: FAIL BYTES: %d request(s) "
			    "hold the bytes of another request's block\n",
			    (unsigned long long)seed, wrong);
			pass = 0;
		}
		if (pass && ok != N_WORKERS)
			pass = 0;
		if (pass) {
			rc2 = run_one(seed, &ok2, NULL, NULL, &h2, &st2);
			if (rc2 != rc || ok2 != ok || h2 != h || st2 != st) {
				printf("  seed 0x%016llx: FAIL REPLAY\n",
				    (unsigned long long)seed);
				pass = 0;
			}
		}
		if (!pass) {
			printf("  seed 0x%016llx: FAIL (ok=%d/%d rc=%d)\n",
			    (unsigned long long)seed, ok, N_WORKERS, rc);
			fails++;
		}
	}

	/* (e) INLINE: the faults off, so every read completes at submit. */
	g_faults = 0;
	in_rc = run_one(base, &in_ok, &in_early, &in_wrong, &in_h, &in_st);
	if (in_rc != XTC_OK || in_early != 0 || in_wrong != 0 ||
	    in_ok != N_WORKERS) {
		printf("  FAIL INLINE: batches whose reads all completed at "
		    "submit: rc=%d ok=%d/%d early=%d wrong=%d\n", in_rc,
		    in_ok, N_WORKERS, in_early, in_wrong);
		in_ok = -1;
	}

	if (fails == 0 && in_ok == N_WORKERS) {
		printf("OK: batched-preadn DST -- %d seeds, every request's "
		    "own bytes and own result under seeded completion order, "
		    "all replay, and under inline completion\n", n);
		return 0;
	}
	if (fails != 0)
		printf("FAIL: %d/%d batched-preadn seeds failed\n", fails, n);
	return 1;
}
