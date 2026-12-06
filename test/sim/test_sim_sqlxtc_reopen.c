/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_reopen.c
 *	DST: the sqlxtc storage engine's OPEN / CLOSE paths -- clean close
 *	followed by a TRUSTED reopen (no replay, indexes trusted), and crash
 *	recovery (rebuild from the log) -- interleaved, under the
 *	deterministic scheduler, judged against an oracle the test keeps.
 *
 *	The structure is test_sim_crash_recover's (fork-isolated runs, a
 *	seeded crash that halts the run with xtc_exec_stop, the log cut at
 *	the durable frontier), extended to many rounds over ONE store.  Per
 *	seed, the parent runs ROUNDS rounds; each round is a fresh child
 *	process (a process that crashes is gone, as in production) that
 *	runs 1-2 segments:
 *
 *	  open    sx_storage_open: a trusted reopen when the last segment
 *	          closed cleanly, else crash recovery from the log;
 *	  verify  every row against the oracle (exact columns), every
 *	          in-flight-at-crash op resolved all-or-nothing, the
 *	          per-value row count through the index equal to the
 *	          oracle's, and xstore_index_check: 0 rows missing from any
 *	          index;
 *	  run     NW lane fibers over N_LOOPS loops with the background
 *	          storage procs (WAL writer, checkpoint proc, page provider,
 *	          trickler: sx_storage_run) commit a seeded number of ops
 *	          (INSERT; BEGIN INSERT, UPDATE, UPDATE, UPDATE COMMIT, which
 *	          writes each of its two rows twice; UPDATE; DELETE; and
 *	          under SIM_GC a re-INSERT of the deleted row) under
 *	          xtc_sim_exec_run with seeded I/O latency;
 *	  end     clean: the in-run index check, then sx_storage_close (must
 *	          succeed); the next segment reopens in-process.  Crash (the
 *	          last segment, on a seeded coin): a lane stops the executor
 *	          at a seeded op count, the log is cut at its durable LSN and
 *	          the child exits without closing.
 *
 *	A last child verifies the final state.  The oracle (rows, op status)
 *	lives in shared memory the children update as ops are attempted and
 *	acknowledged.  Invariants, each a "FAIL:" line naming seed, round,
 *	segment and the open kind:
 *	  DURABILITY  every acked op's effect is present;
 *	  ATOMICITY   an op in flight at the crash is all or nothing;
 *	  EXACTNESS   no row the oracle does not hold, every column right;
 *	  INDEX       0 rows missing from an index, index counts = oracle;
 *	  IDREUSE     each open creates a scratch table with an index, gives
 *	              it a row and drops it, runs GC (which forgets the drop's
 *	              tombstones from the row log's nursery) and creates and
 *	              drops it again, then runs GC and a flush, so the next
 *	              open starts from a catalog without the drop's tombstone
 *	              and creates it once more.  Each new table and index must
 *	              take ids past every one handed out, and the table must
 *	              be empty (plant 79, in one process and across a restart);
 *	  REAPCUR     (SIM_GC) after each open, a scratch table's row goes
 *	              c = 10 -> 20 -> 10 under a pinned snapshot; once the pin
 *	              ends the reap of the 10 entry must see the current
 *	              version (in the row log only) uses it again: a duplicate
 *	              10 is refused and the index finds the row (plant 118);
 *	  DROPGAP     the final child crashes a DROP TABLE and a DROP INDEX
 *	              between the high-water mark and the tombstone (buggify
 *	              sites xstore.drop.*_gap): the table, its row and the
 *	              index must survive recovery, and a new table must take
 *	              a fresh id;
 *	  RENAMEGAP   the final child crashes an ALTER TABLE RENAME of a table
 *	              with an index before its commit (buggify site
 *	              xstore.rename.gap): after recovery the table and its
 *	              index both have the old name, or both the new one;
 *	  LIVENESS    every run quiesces (no deadlock / step budget);
 *	  REPLAY      the same seed yields the identical fingerprint: the
 *	              final rows and statuses, the counters, and every commit
 *	              stamp the run minted (a stamp that took real time
 *	              differs even when the tree it built does not).
 *
 *	usage: test_sim_sqlxtc_reopen [base [count [sleep]]]   (default 1 6)
 *	"sleep" lets 50 ms of real time pass before each run of a seed, so a
 *	real-time input to a run fails the replay every time.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"
#include "sim_int.h"
#ifdef SIM_SECTOR
#include <dlfcn.h>
#endif

#include "bufmgr.h"
#include "btree.h"
#include "wal.h"
#include "engine.h"
#include "xstore.h"
#ifdef SIM_FLUSH2
#include "manifest.h"   /* MF_STEP_FROZEN */
#endif

#define N_LOOPS   3
#define NW        4               /* lanes (one fiber each) */
#define ROUNDS    4               /* child processes per seed (+ a final verify) */
#define OPS_MIN   12              /* ops per lane per segment: MIN + rnd % SPAN */
#define OPS_SPAN  12
#define MAXSEQ    256             /* lane sequence numbers per seed */
#define MAXID     (MAXSEQ * NW)
#define NG        7               /* distinct g values (the indexed column) */
/* A wrapper (test_sim_sqlxtc_evict.c) includes this file with a pool far
 * smaller than the store and padded rows, so pages are evicted, written
 * back and reloaded between the opens. */
#ifndef SIM_FRAMES
#define SIM_FRAMES 512            /* the whole store stays resident */
#endif
#ifndef SIM_SEG_BYTES
#define SIM_SEG_BYTES (64u << 10) /* WAL segment size */
#endif
#ifndef SIM_PAD
#define SIM_PAD    0              /* bytes of padding per row (column p) */
#endif
#ifndef SIM_NAME
#define SIM_NAME   "open/close"
#endif
#ifndef SIM_TEST
#define SIM_TEST   "test_sim_sqlxtc_reopen"
#endif
/* SIM_CKPT (test_sim_sqlxtc_ckpt.c): a checkpointer fiber runs online log
 * checkpoints back to back while the lanes commit.  SIM_GC
 * (test_sim_sqlxtc_gc.c): a reader fiber holds snapshot transactions open
 * across the lanes' commits and a collector fiber runs xstore_gc. */
#ifdef SIM_GC
#define N_EXTRA   2               /* reader + collector */
#else
#define N_EXTRA   0
#endif
#define N_SITES   32
#define N_IDX     2               /* u UNIQUE + t_g */
#define MAX_STEPS 20000000L

enum { K_INS, K_TXN, K_UPD, K_DEL, K_REINS };
enum { S_NONE, S_ACKED, S_UNKNOWN, S_APPLIED, S_GONE, S_FAILED };

struct mrow { uint8_t present; int32_t g, w; };

/* The oracle, shared by the parent and every child of one seed. */
struct shared {
	int64_t     next_s[NW];
	uint8_t     st[MAXID];
	uint8_t     kind[MAXID];
	int32_t     tgt[MAXID];
	struct mrow row[MAXID];
	int         created;
	uint32_t    max_tid, max_iid; /* the largest table / index ids handed out */
	int         last_clean;       /* the last segment closed cleanly */
	uint64_t    acked, crashes, cleans, trusted_opens, recover_opens;
	uint64_t    idx_trusted;      /* trusted opens that kept the indexes */
	uint64_t    evicted, loads;   /* buffer pool, summed over segments */
	uint64_t    ckpts, ckpt_again, crash_after_ckpt;
	uint64_t    snaps, snaps_spanning, gc_runs, gc_reclaimed, prunes;
	uint64_t    ikeys;            /* hash of every open's index SipHash keys */
#ifdef SIM_SECTOR
	char        sect_rep[2048];   /* the last crash: files it reverted */
	uint64_t    sect_dirty, sect_reverted, sect_crashes, raw_syncs;
#endif
#ifdef SIM_ROT
	char        rot_rep[256];     /* the last flip */
	int         rotted;           /* a flip since the last open */
	int         stop;             /* an open refused the store: seed done */
	uint64_t    rot_zero, rot_zero_last, rot_other, rot_refused, rot_ok;
	uint64_t    rot_none;         /* crashes with no durable frame on disk */
	uint64_t    rot_hash;
#endif
	int         failed;
};

/* Buggify sites reached over the whole sweep (yardstick 3). */
struct cover {
	struct { char name[48]; uint64_t reached, active; } site[N_SITES];
	int         nsite;
};

static struct shared *g_sh;
static struct cover *g_cov;
static char       g_path[512];
static xtc_exec_t *g_exec;
static uint64_t   g_seed;
static int        g_round, g_seg;
static long g_step, g_crash_at;
static int g_crashed, g_left, g_lanes;
static int        g_ops;

/* Replay trace: one record per engine-visible event of a seed (each op
 * the lanes run, with its result and the commit clock after it, and each
 * segment's end with the buffer pool's counters), in the order the
 * simulator ran them.  Two runs of one seed must produce the same trace;
 * when their fingerprints differ, both traces are written to files and
 * the first differing record is printed: it names the first input that
 * was not replayed (an op scheduled differently, a different commit
 * stamp, a different eviction count). */
#define TR_MAX 16384
struct trec {
	int16_t  round, seg, lane, kind;
	int32_t  id, rc;
	uint64_t clock, a, b;
};
struct trace {
	int         n;
	struct trec r[TR_MAX];
};
static struct trace *g_tr, *g_tr1;

static void
tr_add(int lane, int kind, int64_t id, int rc, uint64_t a, uint64_t b)
{
	struct trec *t;

	if (g_tr == NULL || g_tr->n >= TR_MAX)
		return;
	t = &g_tr->r[g_tr->n++];
	t->round = (int16_t)g_round;
	t->seg = (int16_t)g_seg;
	t->lane = (int16_t)lane;
	t->kind = (int16_t)kind;
	t->id = (int32_t)id;
	t->rc = rc;
	t->clock = xstore_clock();
	t->a = a;
	t->b = b;
}


static uint64_t
mix(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

static int64_t
id_of(int64_t s, int l)
{
	return s * NW + l;
}

/* Op kind for lane sequence s, and its target's sequence.  SIM_GC adds
 * a sixth op, a re-INSERT of the row the lane's previous op deleted: the
 * apply then copies a current tombstone into the tree, the window plant
 * 117 needs (a held snapshot between the DELETE and the re-INSERT must
 * still read the row as absent while the GC runs). */
#ifdef SIM_GC
#define OP_CYCLE 6
#else
#define OP_CYCLE 5
#endif
static int
op_of(int64_t s, int64_t *ts)
{
	switch (s % OP_CYCLE) {
	case 0: case 1: *ts = -1; return K_INS;
	case 2: *ts = s - 2; return K_TXN;   /* s-2 is an insert (s%c == 0) */
	case 3: *ts = s - 3; return K_UPD;   /* s-3 is an insert (s%c == 0) */
	case 4: *ts = s - 3; return K_DEL;   /* s-3 is an insert (s%c == 1) */
	default: *ts = s - 4; return K_REINS; /* s-4 was deleted by s-1 */
	}
}

#define FAILF(...) do { fprintf(stderr, "FAIL: seed=%llu round=%d seg=%d ", \
	(unsigned long long)g_seed, g_round, g_seg); fprintf(stderr, __VA_ARGS__); \
	fprintf(stderr, "\n"); g_sh->failed = 1; } while (0)

/* Apply op `id` to the oracle. */
static void
model_apply(int64_t id)
{
	struct mrow *r = &g_sh->row[id];
	int32_t t = g_sh->tgt[id];
	switch (g_sh->kind[id]) {
	case K_INS:
		r->present = 1; r->g = (int32_t)(id % NG); r->w = 0;
		break;
	case K_TXN:
		r->present = 1; r->g = (int32_t)((id + 1) % NG); r->w = 0;
		if (g_sh->row[t].present)
			g_sh->row[t].w = (int32_t)id;
		break;
	case K_UPD:
		if (g_sh->row[t].present) {
			g_sh->row[t].g = (g_sh->row[t].g + 3) % NG;
			g_sh->row[t].w = (int32_t)id;
		}
		break;
	case K_REINS:
		g_sh->row[t].present = 1;
		g_sh->row[t].g = (int32_t)((t + 1) % NG);
		g_sh->row[t].w = (int32_t)id;
		break;
	default:
		g_sh->row[t].present = 0;
		break;
	}
}

static char g_pad[SIM_PAD + 1];

/*
 * Row id's p column as an SQL literal: g_pad quoted, or under SIM_SECTOR
 * a SIM_PAD-byte BLOB, all zeros for an even id and an 8-byte number then
 * zeros (a zero-padded fixed-width record) for an odd one: the payloads
 * whose log frames hold an all-zero 512-byte sector.
 */
static const char *
pad_lit(int64_t id)
{
	static char lit[2 * SIM_PAD + 8];
#ifdef SIM_SECTOR
	int i, n = 0;
	lit[n++] = 'x';
	lit[n++] = '\'';
	for (i = 0; i < SIM_PAD; i++, n += 2)
		snprintf(lit + n, 3, "%02x", (id & 1) && i < 8 ?
		    (unsigned)((uint64_t)id >> (8 * i)) & 0xffu : 0u);
	lit[n++] = '\'';
	lit[n] = '\0';
#else
	(void)id;
	snprintf(lit, sizeof lit, "'%s'", g_pad);
#endif
	return lit;
}

static int
run_op(sx_db *h, int kind, int64_t id, int64_t tgt)
{
	char sql[200 + 2 * SIM_PAD + 8];
	int rc;
	switch (kind) {
	case K_INS:
		snprintf(sql, sizeof sql, "INSERT INTO t(k, u, g, w, p) VALUES(%lld, "
		    "'u%lld', %lld, 0, %s)", (long long)id, (long long)id,
		    (long long)(id % NG), pad_lit(id));
		return sx_exec(h, sql, NULL);
	case K_TXN:
		/* Each of its two rows written twice, interleaved: the new
		 * row's INSERT and then its g, the older row's w to -1 and
		 * then to id.  The commit applies each row's last write, and
		 * the open after it must find that one (plant 238). */
		if ((rc = sx_exec(h, "BEGIN", NULL)) != SX_OK)
			return rc;
		snprintf(sql, sizeof sql, "INSERT INTO t(k, u, g, w, p) VALUES(%lld, "
		    "'u%lld', %lld, 0, %s)", (long long)id, (long long)id,
		    (long long)(id % NG), pad_lit(id));
		if ((rc = sx_exec(h, sql, NULL)) == SX_OK) {
			snprintf(sql, sizeof sql, "UPDATE t SET w = -1 WHERE k = %lld",
			    (long long)tgt);
			rc = sx_exec(h, sql, NULL);
		}
		if (rc == SX_OK) {
			snprintf(sql, sizeof sql, "UPDATE t SET g = %lld WHERE k = %lld",
			    (long long)((id + 1) % NG), (long long)id);
			rc = sx_exec(h, sql, NULL);
		}
		if (rc == SX_OK) {
			snprintf(sql, sizeof sql, "UPDATE t SET w = %lld WHERE k = %lld",
			    (long long)id, (long long)tgt);
			rc = sx_exec(h, sql, NULL);
		}
		if (rc == SX_OK)
			rc = sx_exec(h, "COMMIT", NULL);
		if (rc != SX_OK)
			(void)sx_exec(h, "ROLLBACK", NULL);
		return rc;
	case K_UPD:
		snprintf(sql, sizeof sql, "UPDATE t SET g = (g + 3) %% %d, w = %lld "
		    "WHERE k = %lld", NG, (long long)id, (long long)tgt);
		return sx_exec(h, sql, NULL);
	case K_REINS:
		snprintf(sql, sizeof sql, "INSERT INTO t(k, u, g, w, p) VALUES(%lld, "
		    "'u%lld', %lld, %lld, %s)", (long long)tgt, (long long)tgt,
		    (long long)((tgt + 1) % NG), (long long)id, pad_lit(tgt));
		return sx_exec(h, sql, NULL);
	default:
		snprintf(sql, sizeof sql, "DELETE FROM t WHERE k = %lld",
		    (long long)tgt);
		return sx_exec(h, sql, NULL);
	}
}

static void
lane_proc(void *arg)
{
	int l = (int)(intptr_t)arg, k;
	sx_db *h = NULL;
	if (sx_open(":memory:", &h) != SX_OK) {
		FAILF("lane %d: sx_open failed", l);
		goto out;
	}
	for (k = 0; k < g_ops; k++) {
		int64_t s = g_sh->next_s[l], ts, id, tgt;
		long step;
		int kind, rc;
		if (s >= MAXSEQ)
			break;
		step = xtc_atomic_fetch_add_long(&g_step, 1, xtc_mo_seq_cst);
		if (step >= xtc_atomic_load_long(&g_crash_at, xtc_mo_seq_cst) &&
		    xtc_atomic_load_long(&g_crash_at, xtc_mo_seq_cst) >= 0) {
			int z = 0;
			if (xtc_atomic_cas_i32(&g_crashed, &z, 1,
			        xtc_mo_seq_cst, xtc_mo_seq_cst))
				(void)xtc_exec_stop(g_exec);
			break;                  /* the crash: this op never starts */
		}
		kind = op_of(s, &ts);
		id = id_of(s, l);
		tgt = ts < 0 ? -1 : id_of(ts, l);
		if (kind == K_REINS && g_sh->row[tgt].present) {
			/* A crash undid the DELETE before it: nothing to do. */
			g_sh->next_s[l] = s + 1;
			continue;
		}
		g_sh->kind[id] = (uint8_t)kind;
		g_sh->tgt[id] = (int32_t)tgt;
		g_sh->st[id] = S_UNKNOWN;
		g_sh->next_s[l] = s + 1;
		rc = run_op(h, kind, id, tgt);
		tr_add(l, kind, id, rc, (uint64_t)tgt, (uint64_t)step);
		if (rc == SX_OK) {
			g_sh->st[id] = S_ACKED;
			g_sh->acked++;
			model_apply(id);
		} else {
			g_sh->st[id] = S_FAILED;
			FAILF("op %lld (kind %d) refused by the engine (rc %d: %s)",
			    (long long)id, kind, rc, sx_errmsg(h));
		}
		if ((k & 3) == 0)
			xtc_yield();
	}
	sx_close(h);
out:
	xtc_atomic_fetch_sub_i32(&g_lanes, 1, xtc_mo_seq_cst);
	if (xtc_atomic_fetch_sub_i32(&g_left, 1, xtc_mo_seq_cst) == 1 &&
	    !xtc_atomic_load_i32(&g_crashed, xtc_mo_seq_cst))
		sx_storage_quiesce();
}

#ifdef SIM_CKPT
static uint64_t g_seg_ckpts;      /* nursery flushes done this segment */
#endif
#ifdef SIM_FLUSH2
/* The flush's step hook: once the delta is frozen (MF_STEP_FROZEN), on
 * a seeded coin, park the flusher for 2-10 ms of virtual time.  Commits
 * then land after the freeze (their frames past the boundary, their rows
 * in the new delta), the log rolls under them, and the other flusher may
 * ask for a flush meanwhile: the windows plants 112 (release raised past
 * the boundary) and 113 (no flush lock) need. */
static void
frz_hold(int step)
{
	if (step != MF_STEP_FROZEN || xtc_pid_is_none(xtc_self()) ||
	    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 2) != 0)
		return;
	(void)xtc_proc_sleep((int64_t)(2000 +
	    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 8000)) * 1000);
}
#endif

#ifdef SIM_CKPT
/* Nursery flushes back to back until the lanes are done: each moves the
 * rows committed since the last one into a run (sx_storage_checkpoint),
 * and the WAL segments below its boundary go at the next roll.  Under
 * SIM_FLUSH2 two of these run, on different loops, and a flush that
 * fails is a violation: this tier injects no I/O fault, so nothing but
 * a bug (two flushes on one frozen delta) can fail one. */
static void
ckpt_proc(void *arg)
{
	(void)arg;
	while (xtc_atomic_load_i32(&g_left, xtc_mo_seq_cst) > 0) {
		uint64_t n0 = sx_storage_checkpoints();
		int ckrc = sx_storage_checkpoint();
		if (ckrc == SX_OK &&
		    sx_storage_checkpoints() > n0) {
			g_sh->ckpts++;
			g_seg_ckpts++;
		} else
			g_sh->ckpt_again++;
#ifdef SIM_FLUSH2
		if (ckrc != SX_OK && !xtc_atomic_load_i32(&g_crashed,
		    xtc_mo_seq_cst))
			FAILF("FLUSH: sx_storage_checkpoint failed (rc %d) with "
			    "no fault injected", ckrc);
#endif
		(void)xtc_proc_sleep((int64_t)(100 +
		    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 2000)) * 1000);
	}
}
#endif

#ifdef SIM_GC
/* One read of the table in the reader's snapshot: a hash of every (k, g,
 * w), the row count, and the per-g counts -- by the scan, or through the
 * t_g index (via_index).  0, or -1 if a statement failed. */
static int
snap_read(sx_db *h, int via_index, uint64_t *hash, int64_t *n, int64_t gc[NG])
{
	sx_stmt *st = NULL;
	int g;
	*hash = 0xCBF29CE484222325ull;
	*n = 0;
	for (g = 0; g < NG; g++)
		gc[g] = 0;
	if (via_index) {
		for (g = 0; g < NG; g++) {
			if (sx_prepare(h, "SELECT count(*) FROM t WHERE g = ?", -1,
			    &st, NULL) != SX_OK)
				return -1;
			sx_bind_int64(st, 1, g);
			if (sx_step(st) == SX_ROW)
				gc[g] = sx_column_int64(st, 0);
			sx_finalize(st);
			*n += gc[g];
		}
		return 0;
	}
	if (sx_prepare(h, "SELECT k, g, w FROM t ORDER BY k", -1, &st,
	    NULL) != SX_OK)
		return -1;
	while (sx_step(st) == SX_ROW) {
		int64_t gg = sx_column_int64(st, 1);
		*hash = (*hash ^ (uint64_t)sx_column_int64(st, 0)) * 0x100000001B3ull;
		*hash = (*hash ^ (uint64_t)gg) * 0x100000001B3ull;
		*hash = (*hash ^ (uint64_t)sx_column_int64(st, 2)) * 0x100000001B3ull;
		if (gg >= 0 && gg < NG)
			gc[gg]++;
		(*n)++;
	}
	sx_finalize(st);
	return 0;
}

/*
 * Snapshot reader: BEGIN, read the table, sleep while the lanes commit
 * (updates and deletes make new versions, pruned on write and by the
 * collector), read it again by scan and through the index, COMMIT.  A
 * snapshot must read exactly its versions: any difference is a version
 * reclaimed while a snapshot still needed it.
 */
static void
reader_proc(void *arg)
{
	sx_db *h = NULL;
	uint64_t h1, h2, h3, a0;
	int64_t n1, n2, n3, c1[NG], c2[NG], c3[NG];
	int g;
	(void)arg;
	if (sx_open(":memory:", &h) != SX_OK) {
		FAILF("reader: sx_open failed");
		goto out;
	}
	while (xtc_atomic_load_i32(&g_lanes, xtc_mo_seq_cst) > 0) {
		if (sx_exec(h, "BEGIN", NULL) != SX_OK) {
			FAILF("reader: BEGIN failed");
			break;
		}
		a0 = g_sh->acked;
		if (snap_read(h, 0, &h1, &n1, c1) != 0) {
			FAILF("reader: first read failed");
			break;
		}
		/* Read it again a few times while the lanes commit, so a
		 * window that closes again (the GC between a copy and its
		 * install) is seen too, not just one that stays open. */
		for (g = 0; g < 3 && !g_sh->failed; g++) {
			(void)xtc_proc_sleep((int64_t)(100 +
			    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 1000)) * 1000);
			if (snap_read(h, 0, &h2, &n2, c2) != 0) {
				FAILF("reader: a middle read failed");
				break;
			}
			if (h1 != h2 || n1 != n2)
				FAILF("SNAPSHOT: a snapshot read %lld rows (hash "
				    "%016llx), then %lld (hash %016llx)",
				    (long long)n1, (unsigned long long)h1,
				    (long long)n2, (unsigned long long)h2);
		}
		(void)xtc_proc_sleep((int64_t)(200 +
		    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 3000)) * 1000);
		if (snap_read(h, 0, &h2, &n2, c2) != 0 ||
		    snap_read(h, 1, &h3, &n3, c3) != 0) {
			FAILF("reader: second read failed");
			break;
		}
		if (h1 != h2 || n1 != n2)
			FAILF("SNAPSHOT: a snapshot read %lld rows (hash %016llx), "
			    "then %lld (hash %016llx)", (long long)n1,
			    (unsigned long long)h1, (long long)n2,
			    (unsigned long long)h2);
		for (g = 0; g < NG; g++)
			if (c1[g] != c3[g])
				FAILF("SNAPSHOT: g=%d: %lld rows by the scan, then %lld "
				    "through the index", g, (long long)c1[g],
				    (long long)c3[g]);
		(void)sx_exec(h, "COMMIT", NULL);
		g_sh->snaps++;
		if (g_sh->acked != a0)
			g_sh->snaps_spanning++;
		if (g_sh->failed)
			break;
	}
	sx_close(h);
out:
	if (xtc_atomic_fetch_sub_i32(&g_left, 1, xtc_mo_seq_cst) == 1 &&
	    !xtc_atomic_load_i32(&g_crashed, xtc_mo_seq_cst))
		sx_storage_quiesce();
}

/* Collector: xstore_gc (below the snapshot horizon) now and then. */
static void
gc_proc(void *arg)
{
	sx_db *h = NULL;
	int r;
	(void)arg;
	if (sx_open(":memory:", &h) != SX_OK) {
		FAILF("gc: sx_open failed");
		goto out;
	}
	while (xtc_atomic_load_i32(&g_lanes, xtc_mo_seq_cst) > 0) {
		(void)xtc_proc_sleep((int64_t)(300 +
		    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 3000)) * 1000);
		if ((r = xstore_gc_run(h)) < 0) {
			FAILF("gc: xstore_gc_run failed");
			break;
		}
		g_sh->gc_runs++;
		g_sh->gc_reclaimed += (uint64_t)r;
	}
	sx_close(h);
out:
	if (xtc_atomic_fetch_sub_i32(&g_left, 1, xtc_mo_seq_cst) == 1 &&
	    !xtc_atomic_load_i32(&g_crashed, xtc_mo_seq_cst))
		sx_storage_quiesce();
}
#endif

/* Fold this run's buggify sites into the sweep's coverage table. */
static void
sites_note(void)
{
	char nm[48];
	int i, j, act, n = xtc_sim_buggify_reached_count();
	for (i = 0; i < n; i++) {
		act = 0;
		if (xtc_sim_buggify_site(i, nm, sizeof nm, &act) != XTC_OK)
			continue;
		for (j = 0; j < g_cov->nsite; j++)
			if (strcmp(g_cov->site[j].name, nm) == 0)
				break;
		if (j == g_cov->nsite) {
			if (j == N_SITES)
				continue;
			snprintf(g_cov->site[j].name, sizeof g_cov->site[j].name,
			    "%s", nm);
			g_cov->nsite++;
		}
		g_cov->site[j].reached++;
		g_cov->site[j].active += act ? 1 : 0;
	}
}

/* Observed table state (child-local). */
static struct mrow g_obs[MAXID];

static int64_t
count_g(sx_db *h, int g)
{
	sx_stmt *st = NULL;
	int64_t c = -1;
	if (sx_prepare(h, "SELECT count(*) FROM t WHERE g = ?", -1, &st,
	    NULL) != SX_OK)
		return -1;
	sx_bind_int64(st, 1, g);
	if (sx_step(st) == SX_ROW)
		c = sx_column_int64(st, 0);
	sx_finalize(st);
	return c;
}

/*
 * Verify the open store against the oracle; resolve every op left
 * UNKNOWN by a crash first (all or nothing).  `kind` names the open.
 * Returns 0, or -1 after printing FAIL lines.
 */
static int
verify(const char *kind)
{
	sx_db *h = NULL;
	sx_stmt *st = NULL;
	uint64_t miss = 0, stale = 0;
	int64_t id, gc[NG];
	int n, g;

	memset(g_obs, 0, sizeof g_obs);
	memset(gc, 0, sizeof gc);
	if (sx_open(":memory:", &h) != SX_OK) {
		FAILF("%s: sx_open failed", kind);
		return -1;
	}
	if (sx_prepare(h, "SELECT k, u, g, w, length(p) FROM t ORDER BY k", -1, &st,
	    NULL) != SX_OK) {
		FAILF("%s: table t is gone", kind);
		sx_close(h);
		return -1;
	}
	while (sx_step(st) == SX_ROW) {
		char want[32];
		const char *u = (const char *)sx_column_text(st, 1);
		id = sx_column_int64(st, 0);
		if (id < 0 || id >= MAXID || g_sh->st[id] == S_NONE) {
			FAILF("%s: row k=%lld was never attempted", kind,
			    (long long)id);
			continue;
		}
		if (g_obs[id].present)
			FAILF("%s: row k=%lld twice", kind, (long long)id);
		snprintf(want, sizeof want, "u%lld", (long long)id);
		if (u == NULL || strcmp(u, want) != 0)
			FAILF("%s: row k=%lld has u=%s", kind, (long long)id,
			    u ? u : "NULL");
		if (sx_column_int64(st, 4) != SIM_PAD)
			FAILF("%s: row k=%lld has a %lld-byte pad, want %d", kind,
			    (long long)id, (long long)sx_column_int64(st, 4), SIM_PAD);
		g_obs[id].present = 1;
		g_obs[id].g = (int32_t)sx_column_int64(st, 2);
		g_obs[id].w = (int32_t)sx_column_int64(st, 3);
	}
	sx_finalize(st);

	/* Resolve the ops a crash left in flight (one per lane at most). */
	for (id = 0; id < MAXID; id++) {
		int32_t t = g_sh->tgt[id];
		int app = 0;
		if (g_sh->st[id] != S_UNKNOWN)
			continue;
		switch (g_sh->kind[id]) {
		case K_INS:
			app = g_obs[id].present;
			break;
		case K_TXN:
			app = g_obs[id].present;
			if (g_sh->row[t].present &&
			    app != (g_obs[t].present && g_obs[t].w == id))
				FAILF("%s: ATOMICITY: txn %lld torn (insert %s, "
				    "update of %d %s)", kind, (long long)id,
				    app ? "present" : "absent", t,
				    app ? "missing" : "present");
			break;
		case K_UPD:
			app = g_sh->row[t].present && g_obs[t].present &&
			    g_obs[t].w == id;
			break;
		case K_REINS:
			app = !g_sh->row[t].present && g_obs[t].present &&
			    g_obs[t].w == id;
			break;
		default:
			app = g_sh->row[t].present && !g_obs[t].present;
			break;
		}
		g_sh->st[id] = app ? S_APPLIED : S_GONE;
		if (app)
			model_apply(id);
	}

	for (id = 0; id < MAXID; id++) {
		struct mrow *m = &g_sh->row[id], *o = &g_obs[id];
		if (m->present && !o->present)
			FAILF("%s: DURABILITY: row %lld lost (op status %d)", kind,
			    (long long)id, g_sh->st[id]);
		else if (!m->present && o->present)
			FAILF("%s: row %lld present, oracle says absent (status %d)",
			    kind, (long long)id, g_sh->st[id]);
		else if (m->present && (m->g != o->g || m->w != o->w))
			FAILF("%s: row %lld is (g %d, w %d), want (g %d, w %d)",
			    kind, (long long)id, o->g, o->w, m->g, m->w);
		if (m->present)
			gc[m->g]++;
	}
	for (g = 0; g < NG; g++) {
		int64_t c = count_g(h, g);
		if (c != gc[g])
			FAILF("%s: INDEX: count(g=%d) is %lld, oracle %lld", kind,
			    g, (long long)c, (long long)gc[g]);
	}
	sx_close(h);
	n = xstore_index_check(sx_storage_bt(), &miss, &stale);
	if (n != N_IDX || miss != 0)
		FAILF("%s: INDEX: %llu rows missing from an index (%d indexes "
		    "checked, want %d)", kind, (unsigned long long)miss, n, N_IDX);
	return g_sh->failed ? -1 : 0;
}

/*
 * The crash cut: keep the log's frames up to the durable LSN (what the
 * group-commit writer fsync-confirmed), as test_sim_crash_recover does.
 * The sim writes bytes at submit time, so frames past the frontier are
 * physically there; a real crash may lose them.  The log is a directory
 * of segments (wal-<n>.log, WAL_SEG_HDR bytes of header each, then
 * stamped frames: wal.h, WAL_SEG_BODY_AT): every
 * segment is cut after its last frame at or below the frontier, so the
 * segments past it keep only their headers, which a crash after a roll
 * leaves as well.  Zero-filled preallocation past the end reads as lsn
 * 0 and ends a segment.
 */
#ifndef SIM_SECTOR
static int
wal_cut_seg(const char *path, uint64_t durable_lsn)
{
	int fd;
	off_t off = WAL_SEG_HDR, keep = WAL_SEG_HDR;
	uint8_t hdr[WAL_SEG_BODY_AT];
	uint64_t prev = 0;
	struct stat sb;

	if ((fd = open(path, O_RDWR)) < 0)
		return -1;
	if (fstat(fd, &sb) != 0) {
		close(fd);
		return -1;
	}
	for (;;) {
		uint64_t lsn;
		uint32_t len;
		off_t end;
		if (pread(fd, hdr, sizeof hdr, off) != (ssize_t)sizeof hdr)
			break;
		memcpy(&lsn, hdr + 1, 8);              /* after a stamp */
		memcpy(&len, hdr + WAL_SEG_LEN_AT, 4);
		end = off + (off_t)wal_seg_frame_bytes(len);
		if (lsn == 0 || lsn <= prev || sb.st_size < end ||
		    lsn > durable_lsn)
			break;
		prev = lsn;
		off = end;
		keep = off;
	}
	if (sb.st_size > keep && ftruncate(fd, keep) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int
wal_cut_durable(const char *dir, uint64_t durable_lsn)
{
	char p[1400];
	struct dirent *e;
	DIR *dh;
	int rc = 0;

	if ((dh = opendir(dir)) == NULL)
		return -1;
	while (rc == 0 && (e = readdir(dh)) != NULL) {
		if (strncmp(e->d_name, "wal-", 4) != 0)
			continue;
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		rc = wal_cut_seg(p, durable_lsn);
	}
	closedir(dh);
	return rc;
}
#endif

#ifdef SIM_SECTOR
/*
 * The engine makes some writes durable with a raw fsync or fdatasync
 * (the WAL segment header, the compaction file), which the sector model
 * cannot see; a raw sync of a file the model holds sectors of would let
 * the crash revert bytes a device kept, a violation no device produces.
 * So this tier defines both calls: the executable's definition is the
 * one every object linked into it calls, the real call runs through
 * dlsym(RTLD_NEXT), and a successful sync is reported to the model.
 * g_sh->raw_syncs counts the syncs of regular files made while a
 * segment is armed (libxtc's own calls pass through here too).
 */
static int g_sect_armed;

static void
raw_sync_note(int fd)
{
	struct stat sb;

	if (!g_sect_armed || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode))
		return;
	g_sh->raw_syncs++;
	__xtc_sim_io_sect_synced(fd);
}

int
fsync(int fd)
{
	static int (*real)(int);
	int rc;

	if (real == NULL)
		*(void **)&real = dlsym(RTLD_NEXT, "fsync");
	if ((rc = real(fd)) == 0)
		raw_sync_note(fd);
	return rc;
}

int
fdatasync(int fd)
{
	static int (*real)(int);
	int rc;

	if (real == NULL)
		*(void **)&real = dlsym(RTLD_NEXT, "fdatasync");
	if ((rc = real(fd)) == 0)
		raw_sync_note(fd);
	return rc;
}

/*
 * The out-of-order sector crash (xtc_sim_io_sector_crash_enable) in place
 * of wal_cut_durable's prefix cut.  Armed for one segment, after the open
 * and its checks, with a survival rate drawn from the segment's seed; at
 * the crash xtc_sim_io_ns_crash keeps a seeded subset of the 512-byte
 * sectors each file was written since its last fsync and reverts the
 * rest.  The namespace model stays off: the engine names its files with
 * plain open, rename and unlink, so its journal would be empty.
 */
static int
sect_arm(uint64_t rs)
{
	unsigned pct = (unsigned)(mix(rs ^ 0x736563ull) % 1001);

	xtc_sim_io_wb_enable(1);
	if (xtc_sim_io_sector_crash_enable(1, pct) != XTC_OK) {
		FAILF("cannot arm the sector crash model");
		return -1;
	}
	g_sect_armed = 1;
	return 0;
}

static void
sect_disarm(void)
{
	g_sect_armed = 0;
	(void)xtc_sim_io_sector_crash_enable(0, 0);
	xtc_sim_io_wb_enable(0);
}

/* Append path's line to the crash report if the crash touched it. */
static void
sect_rep_file(const char *path, const char *name)
{
	unsigned dirty = 0;
	int rev = xtc_sim_io_sector_reverted(path, &dirty);
	size_t n = strlen(g_sh->sect_rep);

	if (dirty == 0)
		return;
	g_sh->sect_dirty += dirty;
	g_sh->sect_reverted += (uint64_t)rev;
	if (n + 64 < sizeof g_sh->sect_rep)
		snprintf(g_sh->sect_rep + n, sizeof g_sh->sect_rep - n,
		    " %s %d/%u", name, rev, dirty);
}

/* The crash; the report names each file the model decided sectors of,
 * with how many it reverted of how many were dirty. */
static int
sect_crash(void)
{
	char d[1100], p[1400];
	struct dirent *e;
	DIR *dh;
	int rc = xtc_sim_io_ns_crash();

	snprintf(g_sh->sect_rep, sizeof g_sh->sect_rep, "round %d seg %d:",
	    g_round, g_seg);
	sect_rep_file(g_path, "pages");
	snprintf(d, sizeof d, "%s-wal", g_path);
	if ((dh = opendir(d)) != NULL) {
		while ((e = readdir(dh)) != NULL) {
			if (e->d_name[0] == '.')
				continue;
			snprintf(p, sizeof p, "%s/%s", d, e->d_name);
			sect_rep_file(p, e->d_name);
		}
		closedir(dh);
	}
	sect_disarm();
	g_sh->sect_crashes++;
	if (rc != XTC_OK) {
		FAILF("the sector crash model returned %d", rc);
		return -1;
	}
	return 0;
}
#endif

#ifdef SIM_ROT
/*
 * Damage at rest (test_sim_sqlxtc_rot.c): after the crash, one bit of one
 * DURABLE log frame (its LSN at or below the durable LSN the writer had
 * fsync-confirmed, so every commit in it may have been acknowledged)
 * flips, as a bad block or a bit flip on the medium does.  The open must
 * then either serve every acknowledged row or refuse the store; a log
 * that ends silently at the damaged frame, dropping acknowledged commits,
 * is the failure.
 *
 * The log reader ends the newest segment at a frame that does not check
 * when the bytes from that frame's start to the next frame hold a 512-byte
 * sector of the file that is all zero (wal_gap_has_zero_sector): that is
 * how a torn write looks.  A frame that legitimately holds such a sector
 * (the zero BLOBs this tier writes) is read as torn however it was
 * damaged.  So the frame is drawn, from the IO stream, from those frames
 * of the newest segment three times in four when there are any, and from
 * every durable frame otherwise; the bit is drawn outside the frame's
 * all-zero sectors for the former (a flip inside one would remove the
 * zero sector and take the checksum-refusal path instead).
 *
 * The frames are parsed by the segment header's version, as the engine
 * reads them: version 1 (examples 8484024 and earlier) [lsn][len][body]
 * [trailer]; versions 2 and 3 (wal.h, WAL_SEG_BODY_AT) a stamp byte at
 * every 512th byte of the frame and the same fields between (in version
 * 3 a frame's first stamp may mark a flush boundary).  In a stamped
 * frame no sector of the extent is all zero (that is what the stamp is
 * for), so "an all-zero sector" here means one whose share is zero apart
 * from its stamp bytes, whatever their value: the frames that version 1
 * read as torn.  The
 * parser must find every durable frame the writer left on disk, counted
 * from the segment headers' first LSNs; a format it cannot read fails
 * the seed instead of flipping nothing.
 */
#define ROT_MAX 8192
struct rot_frame {
	uint32_t seg;
	off_t    start, end;
	int      stamped;          /* a version 2 or 3 frame */
	int      zero;             /* the extent holds a sector zero by content */
	int      succ;             /* the next LSN's durable frame follows */
};
static struct rot_frame g_rf[ROT_MAX];

/* 1 if the part of at's 512-byte file sector inside [off, next) is all
 * zero, apart from the stamp bytes of a stamped frame starting at off
 * (wal_gap_has_zero_sector's test, for one sector, by content). */
static int
rot_portion_zero(int fd, off_t off, off_t next, off_t at, int stamped)
{
	uint8_t buf[512];
	off_t s = at - at % 512, a = s > off ? s : off;
	off_t b = s + 512 < next ? s + 512 : next;
	ssize_t i, n = pread(fd, buf, (size_t)(b - a), a);

	if (n != b - a)
		return 0;
	for (i = 0; i < n; i++)
		if (buf[i] != 0 && !(stamped && (a + i - off) % 512 == 0))
			return 0;
	return 1;
}

static int
rot_gap_zero(int fd, off_t off, off_t next, int stamped)
{
	off_t s;

	for (s = off - off % 512; s < next; s += 512)
		if (rot_portion_zero(fd, off, next, s > off ? s : off, stamped))
			return 1;
	return 0;
}

/* The lsn, len and extent end of the frame at off: 1, or 0 past EOF. */
static int
rot_frame_at(int fd, off_t off, int stamped, uint64_t *lsn, uint32_t *len,
    off_t *end)
{
	uint8_t hdr[WAL_SEG_BODY_AT];
	size_t hl = stamped ? WAL_SEG_BODY_AT : 12u;

	if (pread(fd, hdr, hl, off) != (ssize_t)hl)
		return 0;
	memcpy(lsn, hdr + (stamped ? 1 : 0), 8);
	memcpy(len, hdr + (stamped ? WAL_SEG_LEN_AT : 8), 4);
	*end = off + (off_t)(stamped ? wal_seg_frame_bytes(*len) :
	    12u + (uint64_t)*len + 8u);
	return 1;
}

/* Segment header (wal.c): "SXWALSEG", version, number, first LSN. */
struct rot_seg {
	uint32_t seg;
	int      ok;               /* a header version 1 to 3 */
	uint32_t ver;
	int      stamped;
	uint64_t first;
};

static void
rot_seg_hdr(const char *path, struct rot_seg *g)
{
	uint8_t b[24];
	uint32_t v;
	int fd = open(path, O_RDONLY);

	g->ok = 0;
	if (fd < 0)
		return;
	if (pread(fd, b, sizeof b, 0) == (ssize_t)sizeof b &&
	    memcmp(b, "SXWALSEG", 8) == 0) {
		memcpy(&v, b + 8, 4);
		memcpy(&g->first, b + 16, 8);
		g->ok = v >= 1 && v <= 3 && g->first != 0;
		g->ver = v;
		g->stamped = v >= 2;
	}
	close(fd);
}

/* The durable frames of segment g's file, appended to g_rf[*n]; the
 * number found. */
static int
rot_scan(const char *path, const struct rot_seg *g, uint64_t dlsn, int *n)
{
	uint64_t lsn, prev = 0, nl;
	uint32_t len, nlen;
	off_t off = WAL_SEG_HDR, end, nend;
	struct stat sb;
	int fd = open(path, O_RDONLY), found = 0;

	if (fd < 0)
		return 0;
	if (fstat(fd, &sb) != 0) {
		close(fd);
		return 0;
	}
	while (*n < ROT_MAX &&
	    rot_frame_at(fd, off, g->stamped, &lsn, &len, &end)) {
		if (lsn == 0 || lsn <= prev || end > sb.st_size || lsn > dlsn)
			break;
		g_rf[*n].seg = g->seg;
		g_rf[*n].start = off;
		g_rf[*n].end = end;
		g_rf[*n].stamped = g->stamped;
		g_rf[*n].zero = rot_gap_zero(fd, off, end, g->stamped);
		/* A DURABLE frame follows (an unacknowledged one the crash
		 * may have torn does not count). */
		g_rf[*n].succ = rot_frame_at(fd, end, g->stamped, &nl, &nlen,
		    &nend) && nl == lsn + 1 && nl <= dlsn && nend <= sb.st_size;
		(*n)++;
		found++;
		prev = lsn;
		off = end;
	}
	close(fd);
	return found;
}

static int
u32_cmp(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

/* Bit flips this seed made so far. */
static uint64_t
rot_flips(void)
{
	return g_sh->rot_zero + g_sh->rot_zero_last + g_sh->rot_other;
}

/* Flip one bit of one durable frame.  0, or -1 with a FAIL. */
static int
rot_flip(uint64_t dlsn)
{
	char d[1100], p[1400];
	uint32_t segs[256], newest;
	static struct rot_seg hs[256];
	uint64_t want, last;
	struct rot_frame *f;
	struct dirent *e;
	DIR *dh;
	int nseg = 0, n = 0, nz = 0, i, j, k, fd, zero, got;
	uint8_t byte;
	off_t at;
	unsigned bit;

	snprintf(d, sizeof d, "%s-wal", g_path);
	if ((dh = opendir(d)) == NULL)
		return 0;
	while ((e = readdir(dh)) != NULL && nseg < 256)
		if (sscanf(e->d_name, "wal-%8u.log", &segs[nseg]) == 1)
			nseg++;
	closedir(dh);
	if (nseg == 0)
		return 0;
	/* Segment order, not directory order: the draw must replay. */
	qsort(segs, (size_t)nseg, sizeof segs[0], u32_cmp);
	for (i = 0; i < nseg; i++) {
		snprintf(p, sizeof p, "%s/wal-%08u.log", d, segs[i]);
		hs[i].seg = segs[i];
		rot_seg_hdr(p, &hs[i]);
	}
	/* The newest segment with a header: the log ends there, not in a
	 * blank segment made ahead of its roll (examples wal_pre_create). */
	for (i = nseg - 1; i > 0 && !hs[i].ok; i--)
		;
	newest = segs[i];
	for (i = 0; i < nseg; i++) {
		if (!hs[i].ok)
			continue;              /* a blank (made-ahead) segment */
		/* Durable frames it holds: from its first LSN to the next
		 * header's, or to dlsn. */
		for (j = i + 1; j < nseg && !hs[j].ok; j++)
			;
		last = j < nseg ? hs[j].first - 1 : UINT64_MAX;
		if (last > dlsn)
			last = dlsn;
		want = last >= hs[i].first ? last - hs[i].first + 1 : 0;
		snprintf(p, sizeof p, "%s/wal-%08u.log", d, segs[i]);
		got = rot_scan(p, &hs[i], dlsn, &n);
		/* Until this seed's first flip nothing on disk is damaged, so
		 * the parser must find every frame (after one, a flipped
		 * length can end the parse early in a segment the open does
		 * not read). */
		if (rot_flips() == 0 && n < ROT_MAX && (uint64_t)got != want) {
			FAILF("ROT: segment %u (version %d) holds %llu durable "
			    "frames, the tier's parser found %d", segs[i],
			    (int)hs[i].ver, (unsigned long long)want, got);
			return -1;
		}
	}
	for (i = 0; i < n; i++)
		nz += g_rf[i].zero && g_rf[i].seg == newest;
	if (n == 0) {
		g_sh->rot_none++;      /* nothing durable is left on disk */
		return 0;
	}
	if (nz > 0 && __xtc_sim_rng_range(XTC_SIM_RNG_IO, 4) != 0) {
		k = (int)__xtc_sim_rng_range(XTC_SIM_RNG_IO, (uint64_t)nz);
		for (i = 0; i < n; i++)
			if (g_rf[i].zero && g_rf[i].seg == newest && k-- == 0)
				break;
	} else
		i = (int)__xtc_sim_rng_range(XTC_SIM_RNG_IO, (uint64_t)n);
	f = &g_rf[i];
	snprintf(p, sizeof p, "%s/wal-%08u.log", d, f->seg);
	if ((fd = open(p, O_RDWR)) < 0) {
		FAILF("ROT: cannot open %s", p);
		return -1;
	}
	at = f->start + (off_t)__xtc_sim_rng_range(XTC_SIM_RNG_IO,
	    (uint64_t)(f->end - f->start));
	if (f->zero && f->seg == newest &&
	    rot_portion_zero(fd, f->start, f->end, at, f->stamped))
		at = f->end - 8 + (off_t)__xtc_sim_rng_range(XTC_SIM_RNG_IO, 8);
	bit = (unsigned)__xtc_sim_rng_range(XTC_SIM_RNG_IO, 8);
	if (pread(fd, &byte, 1, at) != 1) {
		close(fd);
		FAILF("ROT: cannot read %s at %lld", p, (long long)at);
		return -1;
	}
	byte ^= (uint8_t)(1u << bit);
	if (pwrite(fd, &byte, 1, at) != 1 || fsync(fd) != 0) {
		close(fd);
		FAILF("ROT: cannot write %s at %lld", p, (long long)at);
		return -1;
	}
	zero = f->seg == newest &&
	    rot_gap_zero(fd, f->start, f->end, f->stamped);
	close(fd);
	if (zero && f->succ)
		g_sh->rot_zero++;
	else if (zero)
		g_sh->rot_zero_last++;
	else
		g_sh->rot_other++;
	g_sh->rotted = 1;
	g_sh->rot_hash = (g_sh->rot_hash ^ (uint64_t)at ^
	    ((uint64_t)f->seg << 40) ^ ((uint64_t)bit << 56)) *
	    0x100000001B3ull;
	snprintf(g_sh->rot_rep, sizeof g_sh->rot_rep, "round %d: flipped bit "
	    "%u at %lld of segment %u (frame %lld..%lld of %d durable, %s, %s)",
	    g_round, bit, (long long)at, f->seg, (long long)f->start,
	    (long long)f->end, n, zero ? "an all-zero sector in its extent" :
	    f->seg == newest ? "no all-zero sector" : "an older segment",
	    f->succ ? "the next frame follows" : "the last durable frame");
	return 0;
}
#endif

/* Remove the store at `path`: the page file, the WAL directory and what
 * it holds, and the files older formats left beside them. */
static void
store_rm(const char *path)
{
	static const char *const sfx[] = { "", ".dwb", "-wal.compact",
		"-wal.ocompact" };
	char d[1100], p[1400];
	struct dirent *e;
	DIR *dh;
	size_t i;

	for (i = 0; i < sizeof sfx / sizeof sfx[0]; i++) {
		snprintf(p, sizeof p, "%s%s", path, sfx[i]);
		(void)unlink(p);
	}
	snprintf(d, sizeof d, "%s-wal", path);
	if ((dh = opendir(d)) == NULL)
		return;
	while ((e = readdir(dh)) != NULL) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		snprintf(p, sizeof p, "%s/%s", d, e->d_name);
		(void)unlink(p);
	}
	closedir(dh);
	(void)rmdir(d);
}

/* One workload segment on the open store.  Returns 1 if it crashed,
 * 0 after a clean close, -1 on failure. */
static int
segment(uint64_t rs, int crash)
{
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	uint64_t miss = 0, stale = 0, rderr;
	struct bm_stats bs;
	int l, rc, n;
#ifdef SIM_GC
	int64_t p0;
#endif

	g_ops = OPS_MIN + (int)(mix(rs ^ 0x6F7073ull) % OPS_SPAN);
	xtc_atomic_store_long(&g_step, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_crashed, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_left, NW + N_EXTRA, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_lanes, NW, xtc_mo_seq_cst);
	xtc_atomic_store_long(&g_crash_at,
	    crash ? (long)(mix(rs ^ 0x637574ull) % (uint64_t)(NW * g_ops + 1)) :
	            -1L,
	    xtc_mo_seq_cst);
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &g_exec) != XTC_OK) {
		FAILF("xtc_exec_create failed");
		return -1;
	}
	if (sx_storage_run(xtc_exec_loop(g_exec, 0)) != SX_OK) {
		FAILF("sx_storage_run failed");
		return -1;
	}
	po.name = "lane";
	for (l = 0; l < NW; l++)
		if (xtc_proc_spawn(xtc_exec_loop(g_exec, l % N_LOOPS), lane_proc,
		    (void *)(intptr_t)l, &po, &pid) != XTC_OK) {
			FAILF("spawn lane %d failed", l);
			return -1;
		}
#ifdef SIM_GC
	p0 = xstore_prune_count();
	if (xtc_proc_spawn(xtc_exec_loop(g_exec, 1), reader_proc, NULL, &po,
	    &pid) != XTC_OK ||
	    xtc_proc_spawn(xtc_exec_loop(g_exec, 2), gc_proc, NULL, &po,
	    &pid) != XTC_OK) {
		FAILF("spawn reader/collector failed");
		return -1;
	}
#endif
#ifdef SIM_CKPT
	g_seg_ckpts = 0;
	if (xtc_proc_spawn(xtc_exec_loop(g_exec, 0), ckpt_proc, NULL, &po,
	    &pid) != XTC_OK) {
		FAILF("spawn checkpointer failed");
		return -1;
	}
#ifdef SIM_FLUSH2
	/* A second flusher on another loop: the checkpoint proc and a
	 * committer the nursery bound stops can both ask, and one flush at
	 * a time (XS_LK_FLUSH) is what keeps them apart (plant 113). */
	if (xtc_proc_spawn(xtc_exec_loop(g_exec, 1), ckpt_proc, NULL, &po,
	    &pid) != XTC_OK) {
		FAILF("spawn second checkpointer failed");
		return -1;
	}
#endif
#endif
#ifdef SIM_SECTOR
	if (sect_arm(rs) != 0)
		return -1;
#endif
	xtc_sim_io_faults_enable(20 * 1000LL, 300 * 1000LL, 0);
	xtc_sim_buggify_enable(500);
#ifdef SIM_FLUSH2
	xstore_rowlog_flush_hook(frz_hold);
#endif
	rc = xtc_sim_exec_run(g_exec, rs, MAX_STEPS);
#ifdef SIM_FLUSH2
	xstore_rowlog_flush_hook(NULL);
#endif
	sites_note();
	xtc_sim_buggify_disable();
	xtc_sim_io_faults_disable();
#ifdef SIM_GC
	g_sh->prunes += (uint64_t)(xstore_prune_count() - p0);
#endif
	if (rc != XTC_OK) {
		FAILF("LIVENESS: sim run returned %d (%s)", rc,
		    rc == XTC_E_DEADLK ? "deadlock: every proc parked" :
		    rc == XTC_E_AGAIN ? "step budget exhausted" : "error");
		return -1;
	}
	if (xtc_atomic_load_i32(&g_crashed, xtc_mo_seq_cst)) {
#ifdef SIM_SECTOR
#ifdef SIM_ROT
		uint64_t dlsn = wal_durable_lsn(sx_storage_wal());
#endif
		if (sect_crash() != 0)
			return -1;
#ifdef SIM_ROT
		if (rot_flip(dlsn) != 0)
			return -1;
#endif
#else
		char wp[1100];
		uint64_t dlsn = wal_durable_lsn(sx_storage_wal());
		snprintf(wp, sizeof wp, "%s", sx_storage_wal_path());
		if (wal_cut_durable(wp, dlsn) != 0) {
			FAILF("cannot cut the log");
			return -1;
		}
#endif
		g_sh->crashes++;
#ifdef SIM_CKPT
		if (g_seg_ckpts > 0)
			g_sh->crash_after_ckpt++;
#endif
		g_sh->last_clean = 0;
		return 1;                  /* the process dies here: no close */
	}
	xtc_exec_destroy(g_exec);
	g_exec = NULL;
	sx_storage_bm_stats(&bs);
	g_sh->evicted += bs.evicted;
	g_sh->loads += bs.loads;
	tr_add(-1, 100, 0, 0, bs.evicted, bs.loads);
	n = xstore_index_check(sx_storage_bt(), &miss, &stale);
	if (n != N_IDX || miss != 0)
		FAILF("in run, before a clean close: INDEX: %llu rows missing "
		    "from an index (%d indexes checked)",
		    (unsigned long long)miss, n);
	rderr = xstore_read_errors();
	if (sx_storage_close() != SX_OK) {
		/* A close refuses to mark the store clean when its GC could not
		 * read the page file: name that cause, a damaged tree. */
		FAILF("sx_storage_close failed (%llu page-file read errors)",
		    (unsigned long long)(xstore_read_errors() - rderr));
		return -1;
	}
#ifdef SIM_SECTOR
	sect_disarm();      /* the close made everything durable */
#endif
	g_sh->cleans++;
	g_sh->last_clean = 1;
	return g_sh->failed ? -1 : 0;
}

/*
 * Every commit of a seed runs under the virtual clock -- the sim runs,
 * and the table's CREATE, which runs between them on a clock fixed at 0.
 * Under the virtual clock the commit stamp's physical half is the virtual
 * milliseconds alone (xstore.c hlc_phys_ms), so the store's clock, which
 * each open restores, is a function of the seed too.  (Until 2.0 each
 * child made a warm-up commit off the simulator, to sample the stamp's
 * wall-clock offset outside any run; that commit, and the offset added
 * to every stamp in the runs, carried real time into the run: two runs
 * of a seed minted different stamps.)
 */

/* The largest index id on `table`, or 0. */
static uint32_t
max_index_id(const char *table)
{
	xstore_index_info_t ix[8];
	uint32_t m = 0;
	int n = xstore_index_list(sx_storage_bt(), table, ix, 8), i;
	for (i = 0; i < n; i++)
		if (ix[i].idx_id > m)
			m = ix[i].idx_id;
	return m;
}

/*
 * After scratch_ddl's last DROP: GC forgets the tombstone from the row
 * log's nursery, then a flush writes a run without it and moves the
 * flush boundary past the DROP's frame.  The next open replays the WAL
 * only from that boundary, so it starts from a catalog that has lost
 * the tombstone (the case R12 was about).  0 or -1.
 */
static int
forget_drop(sx_db *h)
{
	(void)xstore_gc_run((struct xsql *)h);
	return sx_storage_checkpoint() == SX_OK ? 0 : -1;
}

/*
 * The IDREUSE check, off the run on a clock fixed at 0 like the table's
 * CREATE: a scratch table and index made now must take ids past every
 * one handed out and hold no row; then it gets a row and is dropped, so
 * the store this segment closes or crashes with holds the drop.
 */
static int
scratch_ddl(const char *kind)
{
	sx_db *h = NULL;
	uint32_t tid = 0, iid;
	int64_t n = -1;
	sx_stmt *st = NULL;
	int bad;

	xtc_sim_clock_enable(0);
	bad = sx_open(":memory:", &h) != SX_OK ||
	    sx_exec(h, "CREATE TABLE s(k INTEGER PRIMARY KEY, v TEXT)", NULL) != SX_OK ||
	    sx_exec(h, "CREATE INDEX s_v ON s(v)", NULL) != SX_OK ||
	    xstore_table_id(sx_storage_bt(), "s", &tid) != 1;
	if (!bad && sx_prepare(h, "SELECT count(*) FROM s", -1, &st, NULL) == SX_OK &&
	    sx_step(st) == SX_ROW)
		n = sx_column_int64(st, 0);
	sx_finalize(st);
	iid = bad ? 0 : max_index_id("s");
	if (!bad && (tid <= g_sh->max_tid || iid <= g_sh->max_iid || n != 0))
		FAILF("%s: IDREUSE: new table s has id %u and index id %u (ids "
		    "up to %u / %u handed out) and %lld rows", kind, tid, iid,
		    g_sh->max_tid, g_sh->max_iid, (long long)n);
	if (tid > g_sh->max_tid)
		g_sh->max_tid = tid;
	if (iid > g_sh->max_iid)
		g_sh->max_iid = iid;
	bad = bad || sx_exec(h, "INSERT INTO s VALUES(1, 'dropped')", NULL) != SX_OK ||
	    sx_exec(h, "DROP TABLE s", NULL) != SX_OK;
	/* The same in this process: GC forgets the drop's tombstone from the
	 * row log's nursery (an open replays it back from the WAL), so only
	 * the high-water mark keeps the id from coming back here. */
	if (!bad) {
		(void)xstore_gc_run((struct xsql *)h);
		bad = sx_exec(h, "CREATE TABLE s(k INTEGER PRIMARY KEY, v TEXT)",
		    NULL) != SX_OK ||
		    sx_exec(h, "CREATE INDEX s_v ON s(v)", NULL) != SX_OK ||
		    xstore_table_id(sx_storage_bt(), "s", &tid) != 1;
		iid = bad ? 0 : max_index_id("s");
		if (!bad && (tid <= g_sh->max_tid || iid <= g_sh->max_iid))
			FAILF("%s: IDREUSE: new table s has id %u and index id %u "
			    "after a GC in the same process (ids up to %u / %u "
			    "handed out)", kind, tid, iid, g_sh->max_tid,
			    g_sh->max_iid);
		if (tid > g_sh->max_tid)
			g_sh->max_tid = tid;
		if (iid > g_sh->max_iid)
			g_sh->max_iid = iid;
		bad = bad || sx_exec(h, "DROP TABLE s", NULL) != SX_OK;
	}
	/* Across a restart: the next open's catalog has lost this DROP's
	 * tombstone (forget_drop), so only the high-water mark keeps its
	 * CREATE from reusing the id (R12, plant 79). */
	if (!bad)
		bad = forget_drop(h) != 0;
	if (h != NULL)
		sx_close(h);
	xtc_sim_clock_disable();
	if (bad)
		FAILF("%s: scratch table DDL failed", kind);
	return g_sh->failed ? -1 : 0;
}

#ifdef SIM_GC
/* One int from `sql` on h, or -1. */
static int64_t
gc_one(sx_db *h, const char *sql)
{
	sx_stmt *st = NULL;
	int64_t v = -1;

	if (sx_prepare(h, sql, -1, &st, NULL) == SX_OK && sx_step(st) == SX_ROW)
		v = sx_column_int64(st, 0);
	sx_finalize(st);
	return v;
}

/*
 * REAPCUR, in SIM_GC after scratch_ddl, on a clock fixed at 0: on an
 * engine store a row's current version lives only in the row log.  Row
 * 1 of a scratch table q goes c = 10 -> 20 -> 10 while a snapshot pins
 * the first version, so the 10 entry of q's UNIQUE index is queued for
 * the reap; the pin ends, and the next commits reap it.  The reap must
 * see that the current version carries 10 again and keep the entry: a
 * duplicate 10 is refused, and the index finds row 1.  0 or -1.
 */
static int
reap_current(const char *kind)
{
	sx_db *h = NULL, *pin = NULL;
	int bad, rc = SX_OK, i;
	char sql[64];

	xtc_sim_clock_enable(0);
	bad = sx_open(":memory:", &h) != SX_OK ||
	    sx_open(":memory:", &pin) != SX_OK ||
	    sx_exec(h, "CREATE TABLE q(k INTEGER PRIMARY KEY, c INTEGER UNIQUE)",
	    NULL) != SX_OK ||
	    sx_exec(h, "INSERT INTO q VALUES(1, 10)", NULL) != SX_OK ||
	    sx_exec(pin, "BEGIN ISOLATION LEVEL REPEATABLE READ", NULL) != SX_OK ||
	    gc_one(pin, "SELECT c FROM q WHERE k = 1") != 10 ||
	    sx_exec(h, "UPDATE q SET c = 20 WHERE k = 1", NULL) != SX_OK ||
	    sx_exec(h, "UPDATE q SET c = 10 WHERE k = 1", NULL) != SX_OK ||
	    sx_exec(pin, "COMMIT", NULL) != SX_OK;
	for (i = 0; !bad && i < 4; i++) {
		snprintf(sql, sizeof sql, "INSERT INTO q VALUES(%d, %d)", 100 + i,
		    100 + i);
		bad = sx_exec(h, sql, NULL) != SX_OK;
	}
	if (!bad) {
		rc = sx_exec(h, "INSERT INTO q VALUES(2, 10)", NULL);
		if (rc == SX_OK || gc_one(h, "SELECT count(*) FROM q WHERE c = 10")
		    != 1)
			FAILF("%s: REAPCUR: the UNIQUE entry of a value row 1 went "
			    "back to was reaped (a duplicate %s, %lld found through "
			    "the index)", kind, rc == SX_OK ? "went in" : "refused",
			    (long long)gc_one(h, "SELECT count(*) FROM q WHERE c = 10"));
		else if (rc != SX_CONSTRAINT)
			bad = 1;
	}
	bad = bad || sx_exec(h, "DROP TABLE q", NULL) != SX_OK;
	if (pin != NULL)
		sx_close(pin);
	if (h != NULL)
		sx_close(h);
	xtc_sim_clock_disable();
	if (bad)
		FAILF("%s: REAPCUR: scratch table DDL or DML failed", kind);
	return g_sh->failed ? -1 : 0;
}
#endif

/* 1 if the store has table `name` with `rows` rows and index `idx`. */
static int
gap_intact(sx_db *h, const char *name, const char *idx, int64_t rows)
{
	char sql[64];
	sx_stmt *st = NULL;
	xstore_index_info_t ix[8];
	int64_t n = -1;
	int k, i, found = 0;

	snprintf(sql, sizeof sql, "SELECT count(*) FROM %s", name);
	if (sx_prepare(h, sql, -1, &st, NULL) == SX_OK && sx_step(st) == SX_ROW)
		n = sx_column_int64(st, 0);
	sx_finalize(st);
	k = xstore_index_list(sx_storage_bt(), name, ix, 8);
	for (i = 0; i < k; i++)
		if (strcmp(ix[i].name, idx) == 0)
			found = 1;
	return n == rows && found;
}

/*
 * DROPGAP, in the final child only (so no earlier segment's schedule
 * moves): a crash between a DROP's high-water mark and its tombstone.
 * Table g with a row and index gi; under the simulator with every
 * buggify site armed, DROP INDEX gi and DROP TABLE g stop at their gap
 * sites (xstore.drop.index_gap, xstore.drop.table_gap); the store
 * crashes and recovers.  The tombstone is the DROP's commit point, so g,
 * its row and gi must all be there, and a new table must take an id past
 * g's.  A DROP that wrote its tombstone first loses them here.
 */
static int
drop_gap(void)
{
	sx_db *h = NULL;
	uint32_t tg = 0, tn = 0;
	int bad;

	xtc_sim_clock_enable(0);
	bad = sx_open(":memory:", &h) != SX_OK ||
	    sx_exec(h, "CREATE TABLE g(k INTEGER PRIMARY KEY, v TEXT)", NULL) != SX_OK ||
	    sx_exec(h, "INSERT INTO g VALUES(1, 'kept')", NULL) != SX_OK ||
	    sx_exec(h, "CREATE INDEX gi ON g(v)", NULL) != SX_OK ||
	    xstore_table_id(sx_storage_bt(), "g", &tg) != 1;
	if (!bad) {
		xtc_sim_activate(g_seed);
		xtc_sim_buggify_enable(1000);
		(void)sx_exec(h, "DROP INDEX gi", NULL);
		(void)sx_exec(h, "DROP TABLE g", NULL);
		sites_note();
		xtc_sim_buggify_disable();
		xtc_sim_deactivate();
	}
	if (h != NULL)
		sx_close(h);
	h = NULL;
	sx_storage_abandon();
	if (!bad && (sx_storage_open(g_path, SIM_FRAMES) != SX_OK ||
	    sx_open(":memory:", &h) != SX_OK))
		bad = 1;
	if (!bad && !gap_intact(h, "g", "gi", 1))
		FAILF("final: DROPGAP: table g (id %u), its row or index gi lost "
		    "to a crash before the DROP's tombstone", tg);
	if (!bad && (sx_exec(h, "CREATE TABLE n(k INTEGER PRIMARY KEY)", NULL) != SX_OK ||
	    xstore_table_id(sx_storage_bt(), "n", &tn) != 1 || tn <= tg))
		FAILF("final: DROPGAP: new table n has id %u, g had %u", tn, tg);
	if (h != NULL)
		sx_close(h);
	xtc_sim_clock_disable();
	if (bad)
		FAILF("final: DROPGAP: DDL or reopen failed");
	return g_sh->failed ? -1 : 0;
}

/*
 * RENAMEGAP, in the final child after DROPGAP: a crash in an ALTER TABLE
 * RENAME of table r, which has a row and index ri.  Under the simulator
 * with every buggify site armed the RENAME stops before its commit
 * (xstore.rename.gap); the store crashes and recovers.  The RENAME is one
 * commit of the table's catalog row and its index's, so r must come back
 * whole under one name with ri on it: the old name (the commit never
 * happened), never the table under the new name with ri left naming the
 * old one, where the next open neither maintains nor enforces it.
 */
static int
rename_gap(void)
{
	sx_db *h = NULL;
	int bad, as_old, as_new;

	xtc_sim_clock_enable(0);
	bad = sx_open(":memory:", &h) != SX_OK ||
	    sx_exec(h, "CREATE TABLE r(k INTEGER PRIMARY KEY, v TEXT)", NULL) != SX_OK ||
	    sx_exec(h, "INSERT INTO r VALUES(1, 'kept')", NULL) != SX_OK ||
	    sx_exec(h, "CREATE INDEX ri ON r(v)", NULL) != SX_OK;
	if (!bad) {
		xtc_sim_activate(g_seed);
		xtc_sim_buggify_enable(1000);
		(void)sx_exec(h, "ALTER TABLE r RENAME TO r2", NULL);
		sites_note();
		xtc_sim_buggify_disable();
		xtc_sim_deactivate();
	}
	if (h != NULL)
		sx_close(h);
	h = NULL;
	sx_storage_abandon();
	if (!bad && (sx_storage_open(g_path, SIM_FRAMES) != SX_OK ||
	    sx_open(":memory:", &h) != SX_OK))
		bad = 1;
	if (!bad) {
		as_old = gap_intact(h, "r", "ri", 1);
		as_new = gap_intact(h, "r2", "ri", 1);
		if (as_old == as_new)
			FAILF("final: RENAMEGAP: after a crash in ALTER TABLE r "
			    "RENAME TO r2, table r %s with index ri, r2 %s with "
			    "index ri", as_old ? "is whole" : "is not whole",
			    as_new ? "is whole" : "is not whole");
	}
	if (h != NULL)
		sx_close(h);
	xtc_sim_clock_disable();
	if (bad)
		FAILF("final: RENAMEGAP: DDL or reopen failed");
	return g_sh->failed ? -1 : 0;
}

/* Fold the SipHash keys of t's indexes into the fingerprint.  A key is
 * drawn at CREATE INDEX, before any run, and shapes the truncated keys
 * in the tree: a key that is not a function of the seed (one that took
 * the process's address layout) differs here in every fresh process,
 * even when no row happens to be truncated. */
static void
ikeys_note(void)
{
	xstore_index_info_t ix[8];
	int n = xstore_index_list(sx_storage_bt(), "t", ix, 8), i;

	for (i = 0; i < n; i++) {
		g_sh->ikeys = (g_sh->ikeys ^ ix[i].k0) * 0x100000001B3ull;
		g_sh->ikeys = (g_sh->ikeys ^ ix[i].k1) * 0x100000001B3ull;
	}
}

/* Open the store, recording which kind of open this is. */
static int
open_store(const char **kind)
{
	uint64_t rb = xstore_index_rebuild_count();
	*kind = g_sh->last_clean ? "after a clean reopen" : "after crash recovery";
	if (!g_sh->created)
		*kind = "after create";
	if (sx_storage_open(g_path, SIM_FRAMES) != SX_OK) {
#ifdef SIM_ROT
		/* The open refused a store with a damaged frame: allowed. */
		if (g_sh->rotted) {
			g_sh->rot_refused++;
			g_sh->stop = 1;
			return 1;
		}
#endif
		FAILF("%s: sx_storage_open failed", *kind);
		return -1;
	}
	if (g_sh->last_clean) {
		g_sh->trusted_opens++;
		if (xstore_index_rebuild_count() == rb)
			g_sh->idx_trusted++;
	} else
		g_sh->recover_opens++;
	if (!g_sh->created) {
		sx_db *h = NULL;
		int bad;
		xtc_sim_clock_enable(0);
		bad = sx_open(":memory:", &h) != SX_OK ||
		    sx_exec(h, "CREATE TABLE t(k INTEGER PRIMARY KEY, u TEXT UNIQUE, "
		    "g INTEGER, w INTEGER, p TEXT)", NULL) != SX_OK ||
		    sx_exec(h, "CREATE INDEX t_g ON t(g)", NULL) != SX_OK;
		if (!bad && xstore_table_id(sx_storage_bt(), "t", &g_sh->max_tid) != 1)
			bad = 1;
		g_sh->max_iid = max_index_id("t");
		if (h != NULL)
			sx_close(h);
		xtc_sim_clock_disable();
		if (bad) {
			FAILF("create failed");
			return -1;
		}
		g_sh->created = 1;
	}
	ikeys_note();
	return 0;
}

/* Child: one round of 1-2 segments; exit 0 / 3 (failed). */
static int
round_child(int last)
{
	uint64_t rs = mix(g_seed * 1000003ull + (uint64_t)g_round);
	int nseg = last ? 1 : 1 + (int)(mix(rs) % 2);
	int crash = !last && (mix(rs ^ 0x63ull) & 1);
	const char *kind;
	int r;

	if (xtc_runtime_set_stack_size(512u * 1024u) != XTC_OK || sx_init() != SX_OK)
		return 3;
	sx_storage_set_checkpoint(1ull << 40);   /* no periodic checkpoint proc */
	/* Small segments: the log rolls, and flushes let it delete some. */
	sx_storage_set_segment(SIM_SEG_BYTES);
	for (g_seg = 0; g_seg < nseg; g_seg++) {
		int orc = open_store(&kind);
		if (orc == 1)
			return 0;          /* refused a damaged store (SIM_ROT) */
		if (orc != 0 || verify(kind) != 0 || scratch_ddl(kind) != 0)
			return 3;
#ifdef SIM_ROT
		if (g_sh->rotted) {
			g_sh->rotted = 0;  /* served every acked row */
			g_sh->rot_ok++;
		}
#endif
#ifdef SIM_GC
		if (reap_current(kind) != 0)
			return 3;
#endif
		if (last) {
			if (drop_gap() != 0 || rename_gap() != 0)
				return 3;
			(void)sx_storage_close();
			return 0;
		}
		r = segment(mix(rs + (uint64_t)g_seg + 1),
		    crash && g_seg == nseg - 1);
		if (r < 0)
			return 3;
		if (r == 1)
			return 0;          /* crashed */
	}
	return 0;
}


/* Run one seed: ROUNDS rounds + a final verify.  0 ok, else 1; *fp is
 * the replay fingerprint. */
static int
run_seed(uint64_t seed, uint64_t *fp)
{
	const char *td = getenv("TMPDIR");
	int fd, r, st, ok = 1;
	pid_t p;
	uint64_t h = 0xCBF29CE484222325ull;
	int64_t id;
	size_t i;

	g_seed = seed;
	memset(g_sh, 0, sizeof *g_sh);
	g_tr->n = 0;
	snprintf(g_path, sizeof g_path, "%s/sim_reopen_XXXXXX",
	    td != NULL && td[0] != '\0' ? td : "/tmp");
	if ((fd = mkstemp(g_path)) < 0)
		return 1;
	close(fd);
	for (r = 0; r <= ROUNDS && ok; r++) {
#ifdef SIM_ROT
		if (g_sh->stop)
			break;
#endif
		g_round = r;
		fflush(stdout);
		fflush(stderr);
		p = fork();
		if (p == 0)
			_exit(round_child(r == ROUNDS));
		if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) ||
		    WEXITSTATUS(st) != 0 || g_sh->failed) {
			if (!g_sh->failed)
				fprintf(stderr, "FAIL: seed=%llu round=%d: child "
				    "died (status 0x%x)\n",
				    (unsigned long long)seed, r, st);
			ok = 0;
		}
	}
	store_rm(g_path);
	for (id = 0; id < MAXID; id++) {
		h = (h ^ (uint64_t)g_sh->row[id].present) * 0x100000001B3ull;
		h = (h ^ (uint64_t)(uint32_t)g_sh->row[id].g) * 0x100000001B3ull;
		h = (h ^ (uint64_t)(uint32_t)g_sh->row[id].w) * 0x100000001B3ull;
		h = (h ^ g_sh->st[id]) * 0x100000001B3ull;
	}
	/* The commit stamps themselves (every op's clock after it): a stamp
	 * that took real time, or any other input not of the seed, differs
	 * here even when the tree it built happens to come out the same. */
	for (i = 0; i < (size_t)g_tr->n; i++)
		h = (h ^ g_tr->r[i].clock) * 0x100000001B3ull;
	h = (h ^ g_sh->acked) * 0x100000001B3ull;
	h = (h ^ g_sh->crashes) * 0x100000001B3ull;
	h = (h ^ g_sh->ckpts) * 0x100000001B3ull;
	h = (h ^ g_sh->ikeys) * 0x100000001B3ull;
#ifdef SIM_ROT
	h = (h ^ g_sh->rot_hash) * 0x100000001B3ull;
	h = (h ^ g_sh->rot_refused) * 0x100000001B3ull;
#endif
	*fp = h;
	return ok ? 0 : 1;
}

static void
tr_write(const char *path, const struct trace *t)
{
	FILE *f = fopen(path, "w");
	int i;

	if (f == NULL)
		return;
	for (i = 0; i < t->n; i++) {
		const struct trec *r = &t->r[i];
		fprintf(f, "%d r%d s%d lane %d kind %d id %d rc %d clock %llu "
		    "a %llu b %llu\n", i, r->round, r->seg, r->lane, r->kind, r->id,
		    r->rc, (unsigned long long)r->clock, (unsigned long long)r->a,
		    (unsigned long long)r->b);
	}
	fclose(f);
}

/* Write both runs' traces next to the store and print the first record
 * where they differ. */
static void
tr_diverge(uint64_t seed, const struct trace *a, const struct trace *b)
{
	const char *td = getenv("TMPDIR");
	char p1[600], p2[600];
	int i, n = a->n < b->n ? a->n : b->n;

	snprintf(p1, sizeof p1, "%s/%s-seed%llu-run1.trace", td != NULL &&
	    td[0] != '\0' ? td : "/tmp", SIM_TEST, (unsigned long long)seed);
	snprintf(p2, sizeof p2, "%s/%s-seed%llu-run2.trace", td != NULL &&
	    td[0] != '\0' ? td : "/tmp", SIM_TEST, (unsigned long long)seed);
	tr_write(p1, a);
	tr_write(p2, b);
	for (i = 0; i < n; i++)
		if (memcmp(&a->r[i], &b->r[i], sizeof a->r[i]) != 0)
			break;
	if (i == n && a->n == b->n) {
		printf("  traces identical (%d records): the divergence is in "
		    "state the trace does not record (%s, %s)\n", a->n, p1, p2);
		return;
	}
	printf("  first divergence at trace record %d of %d / %d (%s, %s)\n",
	    i, a->n, b->n, p1, p2);
	if (i < a->n)
		printf("    run1: r%d s%d lane %d kind %d id %d rc %d clock %llu "
		    "a %llu b %llu\n", a->r[i].round, a->r[i].seg, a->r[i].lane,
		    a->r[i].kind, a->r[i].id, a->r[i].rc,
		    (unsigned long long)a->r[i].clock,
		    (unsigned long long)a->r[i].a, (unsigned long long)a->r[i].b);
	if (i < b->n)
		printf("    run2: r%d s%d lane %d kind %d id %d rc %d clock %llu "
		    "a %llu b %llu\n", b->r[i].round, b->r[i].seg, b->r[i].lane,
		    b->r[i].kind, b->r[i].id, b->r[i].rc,
		    (unsigned long long)b->r[i].clock,
		    (unsigned long long)b->r[i].a, (unsigned long long)b->r[i].b);
}

/*
 * The fresh-process replay check.  Both runs of a seed in run_seed() fork
 * from this one process, so an input fixed per process (its ASLR layout,
 * an address-seeded RNG, state left by an earlier seed) is the same in
 * both and the in-process REPLAY check cannot see it.  So the sweep's
 * first seed also runs, alone, in a freshly exec'd copy of this program
 * ("fp" mode prints its fingerprint), which must match.  Returns 0 if it
 * matches, else 1 with a FAIL line.
 */
static int
fresh_replay(const char *self, uint64_t seed, uint64_t want)
{
	char sarg[32], line[256];
	int pfd[2], st;
	uint64_t got = 0;
	int seen = 0;
	FILE *f;
	pid_t p;

	snprintf(sarg, sizeof sarg, "%llu", (unsigned long long)seed);
	fflush(stdout);
	fflush(stderr);
	if (pipe(pfd) != 0)
		return 1;
	p = fork();
	if (p == 0) {
		(void)dup2(pfd[1], 1);
		close(pfd[0]);
		close(pfd[1]);
		execl(self, self, sarg, "1", "fp", (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	if (p < 0 || (f = fdopen(pfd[0], "r")) == NULL) {
		close(pfd[0]);
		printf("FAIL: seed=%s FRESH REPLAY: cannot start %s\n", sarg, self);
		return 1;
	}
	while (fgets(line, sizeof line, f) != NULL)
		if (sscanf(line, "fp %*s %" SCNx64, &got) == 1)
			seen = 1;
	fclose(f);
	if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0 ||
	    !seen) {
		printf("FAIL: seed=%s FRESH REPLAY: the fresh process failed "
		    "(status 0x%x)\n", sarg, st);
		return 1;
	}
	if (got != want) {
		printf("FAIL: seed=%s FRESH REPLAY: fingerprint %016llx here, "
		    "%016llx in a fresh process (an input fixed per process, "
		    "such as its address layout, reached the run)\n", sarg,
		    (unsigned long long)want, (unsigned long long)got);
		return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
	int count = argc > 2 ? atoi(argv[2]) : 6, k;
	/* argv[3] "sleep": real time passes before the first run and between
	 * the two runs of every seed (50 ms each), so any real-time input to
	 * a run -- a stamp offset sampled from the wall clock -- makes the
	 * replay differ every time, not one run in twenty. */
	int sleep_ms = argc > 3 && strcmp(argv[3], "sleep") == 0 ? 50 : 0;
	/* argv[3] "fp": run each seed once and print its fingerprint (the
	 * child side of fresh_replay). */
	int fp_mode = argc > 3 && strcmp(argv[3], "fp") == 0;
	uint64_t acked = 0, crashes = 0, cleans = 0, tr = 0, rec = 0, it = 0;
	uint64_t ev = 0, ld = 0, ck = 0, cka = 0, cac = 0;
	uint64_t sn = 0, sns = 0, gcr = 0, gcv = 0, pr = 0;
#ifdef SIM_SECTOR
	uint64_t sct = 0, sd = 0, sr = 0, rsy = 0;
#endif
#ifdef SIM_ROT
	uint64_t rz = 0, rzl = 0, ro = 0, rref = 0, rok = 0, rnone = 0;
#endif

	memset(g_pad, 'x', SIM_PAD);
	g_sh = mmap(NULL, sizeof *g_sh, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	g_cov = mmap(NULL, sizeof *g_cov, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	g_tr = mmap(NULL, sizeof *g_tr, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	g_tr1 = malloc(sizeof *g_tr1);
	if (g_sh == MAP_FAILED || g_cov == MAP_FAILED || g_tr == MAP_FAILED ||
	    g_tr1 == NULL)
		return 1;
	for (k = 0; k < count; k++) {
		uint64_t seed = base + (uint64_t)k, f1 = 0, f2 = 0;
		if (sleep_ms > 0)
			(void)usleep((useconds_t)sleep_ms * 1000u);
		if (run_seed(seed, &f1) != 0) {
#ifdef SIM_SECTOR
			printf("sector crash before the failing open (file "
			    "reverted/dirty):%s\n", g_sh->sect_rep);
#endif
#ifdef SIM_ROT
			printf("damage before the failing open: %s\n",
			    g_sh->rot_rep);
#endif
			printf("corpus row: %s %llu 1 <fixing commit>: <what failed>\n",
			    SIM_TEST, (unsigned long long)seed);
			return 1;
		}
		if (fp_mode) {
			printf("fp %llu %016llx\n", (unsigned long long)seed,
			    (unsigned long long)f1);
			continue;
		}
		acked += g_sh->acked;
		crashes += g_sh->crashes;
		cleans += g_sh->cleans;
		tr += g_sh->trusted_opens;
		rec += g_sh->recover_opens;
		it += g_sh->idx_trusted;
		ev += g_sh->evicted;
		ld += g_sh->loads;
		ck += g_sh->ckpts;
		cka += g_sh->ckpt_again;
		cac += g_sh->crash_after_ckpt;
		sn += g_sh->snaps;
		sns += g_sh->snaps_spanning;
		gcr += g_sh->gc_runs;
		gcv += g_sh->gc_reclaimed;
		pr += g_sh->prunes;
#ifdef SIM_SECTOR
		sct += g_sh->sect_crashes;
		sd += g_sh->sect_dirty;
		sr += g_sh->sect_reverted;
		rsy += g_sh->raw_syncs;
#endif
#ifdef SIM_ROT
		rz += g_sh->rot_zero;
		rzl += g_sh->rot_zero_last;
		ro += g_sh->rot_other;
		rref += g_sh->rot_refused;
		rok += g_sh->rot_ok;
		rnone += g_sh->rot_none;
#endif
		memcpy(g_tr1, g_tr, sizeof *g_tr1);
		if (sleep_ms > 0)
			(void)usleep((useconds_t)sleep_ms * 1000u);
		if (run_seed(seed, &f2) != 0)
			return 1;
		if (f1 != f2) {
			printf("FAIL: seed=%llu REPLAY: fingerprint %016llx vs "
			    "%016llx\n", (unsigned long long)seed,
			    (unsigned long long)f1, (unsigned long long)f2);
			tr_diverge(seed, g_tr1, g_tr);
			return 1;
		}
		if (k == 0 && fresh_replay(argv[0], seed, f1) != 0) {
			printf("corpus row: %s %llu 1 <fixing commit>: <what failed>\n",
			    SIM_TEST, (unsigned long long)seed);
			return 1;
		}
	}
	if (fp_mode)
		return 0;
	printf("sweep: %d seeds x2 (replayed): %llu acked ops, %llu crashes, "
	    "%llu clean closes, %llu trusted reopens (%llu kept the indexes), "
	    "%llu recoveries; pool %d frames: %llu evictions, %llu page loads\n",
	    count, (unsigned long long)acked, (unsigned long long)crashes,
	    (unsigned long long)cleans, (unsigned long long)tr,
	    (unsigned long long)it, (unsigned long long)rec, SIM_FRAMES,
	    (unsigned long long)ev, (unsigned long long)ld);
	for (k = 0; k < g_cov->nsite; k++)
		printf("buggify site %-28s reached in %llu runs, active in %llu"
		    "\n", g_cov->site[k].name,
		    (unsigned long long)g_cov->site[k].reached,
		    (unsigned long long)g_cov->site[k].active);
#ifdef SIM_GC
	printf("snapshots: %llu held (%llu across commits); xstore_gc: %llu "
	    "runs, %llu versions reclaimed; %llu prune-on-write passes\n",
	    (unsigned long long)sn, (unsigned long long)sns,
	    (unsigned long long)gcr, (unsigned long long)gcv,
	    (unsigned long long)pr);
	if (count >= 4 && (sns == 0 || gcr == 0 || pr == 0)) {
		printf("FAIL: the sweep held no snapshot across commits, or ran "
		    "no GC / prune\n");
		return 1;
	}
#endif
#ifdef SIM_SECTOR
	printf("sector crashes: %llu, %llu dirty sectors decided, %llu "
	    "reverted; %llu raw syncs reported to the model\n",
	    (unsigned long long)sct, (unsigned long long)sd,
	    (unsigned long long)sr, (unsigned long long)rsy);
	if (count >= 4 && (sct == 0 || sr == 0 || sr == sd)) {
		printf("FAIL: the sweep did not crash with sectors both kept "
		    "and reverted\n");
		return 1;
	}
#endif
#ifdef SIM_ROT
	printf("bit flips in durable frames: %llu in a frame whose extent "
	    "holds an all-zero sector (%llu more in the last durable frame), "
	    "%llu in other frames; %llu opens refused the store, %llu served "
	    "every acked row; %llu crashes left no durable frame\n",
	    (unsigned long long)rz, (unsigned long long)rzl,
	    (unsigned long long)ro, (unsigned long long)rref,
	    (unsigned long long)rok, (unsigned long long)rnone);
	/* Non-vacuity at any count: a run that crashed with durable frames
	 * on disk flipped a bit in one of them. */
	if (crashes > rnone && rz + rzl + ro == 0) {
		printf("FAIL: %llu crashes, no bit flipped in a durable frame\n",
		    (unsigned long long)crashes);
		return 1;
	}
	if (count >= 4 && (rz == 0 || ro == 0)) {
		printf("FAIL: the sweep flipped no bit in a frame with an "
		    "all-zero sector, or none elsewhere\n");
		return 1;
	}
#endif
#ifdef SIM_CKPT
	printf("nursery flushes: %llu done, %llu found nothing or failed; "
	    "%llu crashes after a flush in the same segment\n",
	    (unsigned long long)ck, (unsigned long long)cka,
	    (unsigned long long)cac);
	if (count >= 4 && (ck == 0 || cac == 0)) {
		printf("FAIL: the sweep did not checkpoint under commits and "
		    "crash after it\n");
		return 1;
	}
#endif
	/* Non-vacuity: the sweep must have exercised every open kind. */
	if (count >= 4 && (crashes == 0 || it == 0 || rec == 0 ||
	    (SIM_FRAMES < 128 && (ev == 0 || ld == 0)))) {
		printf("FAIL: the sweep did not exercise every open kind\n");
		return 1;
	}
	printf("OK: sqlxtc %s under DST -- clean close + trusted reopen "
	    "and crash recovery interleaved; every acked op durable, in-flight "
	    "ops all-or-nothing, rows exact, 0 index entries missing, replayed "
	    "(%d seeds from %llu)\n", SIM_NAME, count, (unsigned long long)base);
	return 0;
}
