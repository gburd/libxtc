/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_gcidx.c
 *	DST: the version GC (xstore_gc) never touches secondary-index
 *	entries, whatever their length.
 *
 *	xs_gc walks the tree's version keys (20 bytes: table, rowid,
 *	inverted commit ts).  An index entry key is [0xFE][index id:4]
 *	[elements][rowid:8], and with 7 bytes of elements -- one 4-character
 *	TEXT value, or one integer of 2^39..2^47 -- it is 20 bytes too.  Read
 *	as a version, its "commit ts" is 2^63 - 1 - rowid: below the GC
 *	horizon for a rowid near INT64_MAX, so two rows with the same value
 *	looked like two versions of one row and the GC deleted one entry:
 *	the index lost a row.  test_sim_sqlxtc_gc cannot make that shape
 *	(small sequential rowids, 15-byte keys on its plain index), so no
 *	number of its seeds finds it.
 *
 *	Per seed, inside xtc_sim_exec_run: a table with an index on a
 *	4-character TEXT column and one on a 2^40-scale integer, NROW rows
 *	at seed-chosen rowids in the top 2^56 of the id space with values
 *	from a small set (so most values repeat), random UPDATEs and
 *	DELETEs, xstore_gc_run between rounds; after each GC every value's
 *	count through each index must equal its count by a table scan, and
 *	xstore_index_check must report 0 missing entries.  The same seed
 *	run twice must give the same result text (and the run must return
 *	XTC_OK: no determinism guard tripped).
 *	After each round's check the tree is closed cleanly and reopened in
 *	place, and the row count and the check must come out the same: the
 *	reopen reads every row's newest version from the tree, so a version
 *	GC left behind that should be gone shows up as a live row there.
 *	Before the restart, a snapshot S is pinned after the GC and every
 *	rowid deleted at S is inserted again; the count at S must not move
 *	(as_of_check): a version the GC left under a removed tombstone is
 *	read there as a live row.
 *	The GC runs in seed-chosen batches of 2-17 keys, so a batch often
 *	ends right after a deleted row's tombstone with its older versions
 *	in the next one (a GC that forgot the row there resurrected it, its
 *	index entries gone: the clean-close GC lost index rows that way).
 *	usage: test_sim_sqlxtc_gcidx [base [count]]   (default 1 8)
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
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"
#include "sim_int.h"

#include "bufmgr.h"
#include "btnode.h"
#include "btree.h"
#include "wal.h"
#include "engine.h"
#include "xstore.h"

#define N_LOOPS 2
#define NROW    120
#define NVAL    6                /* distinct values per indexed column */
#define ROUNDS  4
#define OUTCAP  4096

static bt_t  *g_bt;
static char   g_out[OUTCAP];
static int    g_ok;
static char   g_why[256];
static int64_t g_rid[NROW];

static int64_t
q1(sx_db *h, const char *sql)
{
	sx_stmt *st = NULL;
	int64_t v = -1;
	if (sx_prepare(h, sql, -1, &st, NULL) != SX_OK)
		return -1;
	if (sx_step(st) == SX_ROW)
		v = sx_column_int64(st, 0);
	sx_finalize(st);
	return v;
}

/* Every value's count through the index equals its count by a scan
 * (k + 0 defeats the index), and no entry is missing. */
static int
check(sx_db *h, int round)
{
	char sql[160];
	int v;
	int64_t a, b;
	uint64_t miss = 0, stale = 0;
	size_t l;
	for (v = 0; v < NVAL; v++) {
		snprintf(sql, sizeof sql,
		    "SELECT count(*) FROM t WHERE s = 'v%03d'", v);
		a = q1(h, sql);
		snprintf(sql, sizeof sql,
		    "SELECT count(*) FROM t WHERE s || '' = 'v%03d'", v);
		b = q1(h, sql);
		if (a != b) {
			snprintf(g_why, sizeof g_why, "round %d: s='v%03d' "
			    "index %lld, scan %lld", round, v, (long long)a,
			    (long long)b);
			return -1;
		}
		snprintf(sql, sizeof sql,
		    "SELECT count(*) FROM t WHERE n = %lld", (1LL << 40) + v);
		a = q1(h, sql);
		snprintf(sql, sizeof sql,
		    "SELECT count(*) FROM t WHERE n + 0 = %lld", (1LL << 40) + v);
		b = q1(h, sql);
		if (a != b) {
			snprintf(g_why, sizeof g_why, "round %d: n=2^40+%d "
			    "index %lld, scan %lld", round, v, (long long)a,
			    (long long)b);
			return -1;
		}
		l = strlen(g_out);
		snprintf(g_out + l, OUTCAP - l, "%lld,", (long long)a);
	}
	(void)xstore_index_check(g_bt, &miss, &stale);
	if (miss != 0) {
		snprintf(g_why, sizeof g_why, "round %d: xstore_index_check: "
		    "%llu entries missing", round, (unsigned long long)miss);
		return -1;
	}
	return 0;
}

static bm_opts_t g_bo;
static bm_t     *g_bm;

/*
 * A clean close and a trusted reopen of the tree, inside the run: flush
 * every page, write the superblock, close, and reopen the page file in
 * place.  The reopen loads the row log from the tree (the newest version
 * of each row), so versions the GC should have reclaimed, and did not,
 * come back as current rows: plant 23 (the GC forgets its row state at
 * a batch boundary) resurrects a deleted row's older version here, and
 * the check after the reopen counts it.  0, or -1 with g_why set.
 */
static int
reopen(sx_db **h)
{
	uint64_t tag;

	sx_close(*h);
	*h = NULL;
	tag = xstore_index_trust_tag(g_bt);
	(void)xstore_index_close(g_bt);
	bt_set_meta(g_bt, 1, xstore_clock());
	if (bm_checkpoint(g_bm) != XTC_OK || bt_write_super(g_bt) != XTC_OK ||
	    bm_sync(g_bm) != XTC_OK) {
		snprintf(g_why, sizeof g_why, "clean close failed");
		return -1;
	}
	bt_close(g_bt);
	g_bt = NULL;
	bm_destroy(g_bm);
	g_bm = NULL;
	g_bo.reopen = 1;
	if (bm_create(&g_bo, &g_bm) != XTC_OK ||
	    bt_reopen(g_bm, &g_bt) != XTC_OK ||
	    xstore_index_open(g_bt, tag, 0, 0, 1) < 0 ||
	    sx_open_bt(g_bt, h) != SX_OK) {
		snprintf(g_why, sizeof g_why, "trusted reopen failed");
		return -1;
	}
	(void)xstore_autovacuum_set((struct xsql *)*h, 0);
	(void)sx_exec(*h, "CREATE TABLE t(k INTEGER PRIMARY KEY, s TEXT, "
	    "n INTEGER)", NULL);
	return 0;
}

/*
 * The pinned-snapshot check of a round, after its GC.  Pin a snapshot S
 * (xstore_as_of) and count the rows at S, then INSERT every rowid of
 * g_rid that is absent (deleted) at S, and count again at S: it must
 * not change.  A re-inserted row has a version newer than S, so the
 * read at S goes below it, to the versions the GC left; a deleted row's
 * older version that the GC kept while removing its tombstone (plant 23)
 * is then read as live at S.  Without a pin no reader goes there.  The
 * re-inserted rows stay for the next round.  0, or -1 with g_why set.
 */
static int
as_of_check(sx_db *h, int round)
{
	char sql[200];
	int64_t s, before, after;
	int i, n = 0;

	s = xstore_clock_now();
	(void)xstore_as_of((struct xsql *)h, s);
	before = q1(h, "SELECT count(*) FROM t");
	(void)xstore_as_of((struct xsql *)h, 0);
	for (i = 0; i < NROW; i++) {
		snprintf(sql, sizeof sql, "SELECT count(*) FROM t WHERE k = %lld",
		    (long long)g_rid[i]);
		if (q1(h, sql) != 0)
			continue;
		snprintf(sql, sizeof sql, "INSERT INTO t VALUES(%lld, 'v000', "
		    "%lld)", (long long)g_rid[i], 1LL << 40);
		if (sx_exec(h, sql, NULL) != SX_OK) {
			snprintf(g_why, sizeof g_why, "round %d: re-insert failed",
			    round);
			return -1;
		}
		n++;
	}
	(void)xstore_as_of((struct xsql *)h, s);
	after = q1(h, "SELECT count(*) FROM t");
	(void)xstore_as_of((struct xsql *)h, 0);
	if (after != before) {
		snprintf(g_why, sizeof g_why, "round %d: AS OF a snapshot after "
		    "GC: %lld rows, %lld once %d deleted rows were inserted again",
		    round, (long long)before, (long long)after, n);
		return -1;
	}
	return 0;
}

static void
worker(void *arg)
{
	xtc_exec_t *e = arg;
	sx_db *h = NULL;
	char sql[200];
	int64_t before, after;
	int i, r, k, rc;
	if (sx_open_bt(g_bt, &h) != SX_OK) {
		snprintf(g_why, sizeof g_why, "open failed");
		goto out;
	}
	(void)xstore_autovacuum_set((struct xsql *)h, 0);
	if (sx_exec(h, "CREATE TABLE t(k INTEGER PRIMARY KEY, s TEXT, n INTEGER)",
	    NULL) != SX_OK ||
	    sx_exec(h, "CREATE INDEX t_s ON t(s)", NULL) != SX_OK ||
	    sx_exec(h, "CREATE INDEX t_n ON t(n)", NULL) != SX_OK) {
		snprintf(g_why, sizeof g_why, "create failed");
		goto out;
	}
	for (i = 0; i < NROW; i++) {
		/* the top 2^56 of the id space: the fake ts is below 2^56;
		 * a repeated id (p ~ 1e-13) just draws again */
		do {
			g_rid[i] = INT64_MAX - (int64_t)__xtc_sim_rng_range(
			    XTC_SIM_RNG_APP, (uint64_t)1 << 56);
			k = (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, NVAL);
			snprintf(sql, sizeof sql, "INSERT INTO t VALUES(%lld, "
			    "'v%03d', %lld)", (long long)g_rid[i], k,
			    (1LL << 40) + k);
			rc = sx_exec(h, sql, NULL);
		} while (rc == SX_CONSTRAINT);
		if (rc != SX_OK) {
			snprintf(g_why, sizeof g_why, "insert failed");
			goto out;
		}
	}
	for (r = 0; r < ROUNDS; r++) {
		for (i = 0; i < NROW / 4; i++) {
			int64_t id = g_rid[__xtc_sim_rng_range(XTC_SIM_RNG_APP, NROW)];
			k = (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, NVAL);
			if (__xtc_sim_rng_range(XTC_SIM_RNG_APP, 5) == 0)
				snprintf(sql, sizeof sql, "DELETE FROM t WHERE k = %lld",
				    (long long)id);
			else
				snprintf(sql, sizeof sql, "UPDATE t SET s = 'v%03d', "
				    "n = %lld WHERE k = %lld", k, (1LL << 40) + k,
				    (long long)id);
			if (sx_exec(h, sql, NULL) != SX_OK) {
				snprintf(g_why, sizeof g_why, "write failed");
				goto out;
			}
			(void)xtc_proc_sleep((int64_t)(1 +
			    __xtc_sim_rng_range(XTC_SIM_RNG_APP, 500)) * 1000);
		}
		(void)xtc_proc_sleep(2LL * 1000 * 1000);   /* the horizon moves */
		xstore_gc_set_batch(2 + (int)__xtc_sim_rng_range(XTC_SIM_RNG_APP, 16));
		rc = xstore_gc_run((struct xsql *)h);
		xstore_gc_set_batch(0);
		if (rc < 0) {
			snprintf(g_why, sizeof g_why, "xstore_gc_run failed");
			goto out;
		}
		if (check(h, r) != 0 || as_of_check(h, r) != 0)
			goto out;
		/* The same counts after a restart (the live rows, from the
		 * tree's newest versions). */
		before = q1(h, "SELECT count(*) FROM t");
		if (reopen(&h) != 0)
			goto out;
		after = q1(h, "SELECT count(*) FROM t");
		if (after != before) {
			snprintf(g_why, sizeof g_why, "round %d: %lld rows before a "
			    "clean restart, %lld after", r, (long long)before,
			    (long long)after);
			goto out;
		}
		if (check(h, r) != 0)
			goto out;
	}
	g_ok = 1;
out:
	if (h != NULL) {
		(void)sx_exec(h, "DROP TABLE IF EXISTS t", NULL);
		sx_close(h);
	}
	(void)xtc_exec_stop(e);
}

static int
run_one(uint64_t seed, char *out)
{
	xtc_exec_t *e = NULL;
	int rc;
	g_out[0] = '\0';
	g_why[0] = '\0';
	g_ok = 0;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &e) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(e, 1), worker, e, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 20000000);
	xtc_exec_destroy(e);
	snprintf(out, OUTCAP, "%s", g_out);
	return (rc == XTC_OK && g_ok) ? 0 : -1;
}

/* A fresh, empty tree in the same page file, and the commit clock back
 * at its start (xstore_clock_reset: no store open, nothing in flight). */
static int
fresh(void)
{
	if (g_bt != NULL)
		bt_close(g_bt);
	if (g_bm != NULL)
		bm_destroy(g_bm);
	g_bt = NULL;
	g_bm = NULL;
	xstore_clock_reset();
	g_bo.reopen = 0;
	if (truncate(g_bo.path, 0) != 0 || bm_create(&g_bo, &g_bm) != XTC_OK ||
	    bt_open(g_bm, &g_bt) != XTC_OK)
		return -1;
	return 0;
}

int
main(int argc, char **argv)
{
	bm_opts_t bo = BM_OPTS_DEFAULT;
	char btf[] = "/tmp/xtc-gcidx-bt-XXXXXX";
	static char a[OUTCAP], b[OUTCAP];
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
	uint64_t count = argc > 2 ? strtoull(argv[2], NULL, 0) : 8, s;
	int fd, fails = 0;

	/* SQL on a fiber needs sqlxtc's 512 KiB stack (main.c): the 64 KiB
	 * default overflows in bt_insert_leaf on FreeBSD/clang. */
	if (xtc_runtime_set_stack_size(512u * 1024u) != XTC_OK)
		return 1;
	fd = mkstemp(btf);
	if (fd < 0)
		return 1;
	close(fd);
	bo.path = btf;
	bo.page_size = 4096;
	bo.n_frames = 512;
	/* Page checksums, as the engine opens it, so a reopen checks them. */
	bo.lsn_off = 0;
	bo.cksum_off = BTNODE_CKSUM_OFF;
	bo.cksum = wal_crc32c;
	g_bo = bo;
	for (s = base; s < base + count; s++) {
		uint64_t seed = 0x9E3779B97F4A7C15ull * (s + 1);
		int ra, rb;
		/* Each run on a fresh tree from the same commit clock: stamps
		 * are the run's virtual milliseconds (xstore.c hlc_phys_ms),
		 * and the clock never runs backwards, so a second run in this
		 * process would otherwise continue from the first one's last
		 * stamp (and its versions would sit under the older ones). */
		ra = fresh() != 0 ? -1 : run_one(seed, a);
		rb = ra != 0 || fresh() != 0 ? -1 : run_one(seed, b);
		if (ra != 0 || rb != 0) {
			printf("  FAIL: seed=%llu (0x%016llx): %s\n",
			    (unsigned long long)s, (unsigned long long)seed,
			    g_why[0] ? g_why : "run error or guard trip");
			printf("  corpus row: test_sim_sqlxtc_gcidx %llu 1 "
			    "<description, fixing commit>\n", (unsigned long long)s);
			fails++;
			continue;
		}
		if (strcmp(a, b) != 0) {
			printf("  FAIL: seed=%llu: two runs differ\n",
			    (unsigned long long)s);
			fails++;
		}
	}
	if (g_bt != NULL)
		bt_close(g_bt);
	if (g_bm != NULL)
		bm_destroy(g_bm);
	unlink(btf);
	if (fails) {
		printf("FAIL: %d of %llu seeds\n", fails, (unsigned long long)count);
		return 1;
	}
	printf("OK: xstore_gc keeps every index entry -- %llu seeds, %d rows at "
	    "rowids near INT64_MAX with repeated 7-byte index values, replay "
	    "clean\n", (unsigned long long)count, NROW);
	return 0;
}
