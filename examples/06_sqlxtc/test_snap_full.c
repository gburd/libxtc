/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * SPDX-License-Identifier: ISC
 *
 * examples/06_sqlxtc/test_snap_full.c
 *	A connection that finds the snapshot registry full still protects
 *	the snapshot it reads at.  The registry has SNAP_MAX slots and a
 *	connection keeps its slot for its lifetime, so once SNAP_MAX
 *	connections have run a statement the next one gets no slot.  It
 *	used to read unpinned, and the version GC, which sees only pinned
 *	snapshots, reclaimed versions under it: a SELECT missed rows.
 *
 *	SNAP_MAX idle connections each run one SELECT and stay open, so
 *	every slot is claimed.  Then 2 autocommit UPDATE threads (inline
 *	autovacuum on), 2 autocommit SELECT threads, and 1 GC thread run
 *	for SFULL_SECS, all on connections with no slot (their pins go on
 *	the overflow list): every SELECT must see all NROW rows and every
 *	UPDATE must change its one row.  Then one idle connection closes,
 *	and the same run has one connection in the freed slot and the rest
 *	on the list.  Every list entry is gone once its connection closes.
 *	#includes xstore.c for SNAP_MAX, the slots, and the list count.
 */

#include "xstore.c"

#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#include "engine.h"
#include "t_tmp.h"

#define NROW       64
#define SFULL_SECS 2

static int g_fail;
static char g_path[256];
static atomic_int g_stop;
static atomic_long g_short, g_zero, g_ok;
static sx_db *g_idle[SNAP_MAX];

#undef CK
#define CK(x) do { if (!(x)) { \
	fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
	g_fail = 1; } } while (0)

static int64_t
one(sx_db *h, const char *sql)
{
	sx_stmt *st = NULL;
	int64_t v = -1;
	if (sx_prepare(h, sql, -1, &st, NULL) != SX_OK) return -2;
	if (sx_step(st) == SX_ROW) v = sx_column_int64(st, 0);
	sx_finalize(st);
	return v;
}

/* Slots in use (claimed or pinned). */
static int
slots_used(void)
{
	int i, n = 0;
	for (i = 0; i < SNAP_MAX; i++)
		if (atomic_load_explicit(&g_holds[i], memory_order_seq_cst) != SNAP_FREE)
			n++;
	return n;
}

static void *
updater(void *arg)
{
	sx_db *h = NULL;
	sx_stmt *u = NULL;
	(void)arg;
	if (sx_open(g_path, &h) != SX_OK) { g_fail = 1; return NULL; }
	(void)xstore_autovacuum_set((struct xsql *)h, 1);
	if (sx_prepare(h, "UPDATE t SET v = v + 1 WHERE k = 1", -1, &u, NULL) != SX_OK) { g_fail = 1; return NULL; }
	while (!atomic_load(&g_stop)) {
		int rc = sx_step(u);
		if (rc == SX_DONE && sx_stmt_changes(u) == 1)
			atomic_fetch_add(&g_ok, 1);
		else if (rc == SX_DONE)
			atomic_fetch_add(&g_zero, 1);
		sx_reset(u);                   /* else: a bounded-restart conflict */
	}
	sx_finalize(u);
	sx_close(h);
	return NULL;
}

static void *
reader(void *arg)
{
	sx_db *h = NULL;
	sx_stmt *q = NULL;
	(void)arg;
	if (sx_open(g_path, &h) != SX_OK) { g_fail = 1; return NULL; }
	if (sx_prepare(h, "SELECT k FROM t", -1, &q, NULL) != SX_OK) { g_fail = 1; return NULL; }
	while (!atomic_load(&g_stop)) {
		int n = 0;
		while (sx_step(q) == SX_ROW) n++;
		sx_reset(q);
		if (n != NROW)
			atomic_fetch_add(&g_short, 1);
	}
	sx_finalize(q);
	sx_close(h);
	return NULL;
}

static void *
gcer(void *arg)
{
	sx_db *h = NULL;
	(void)arg;
	if (sx_open(g_path, &h) != SX_OK) { g_fail = 1; return NULL; }
	while (!atomic_load(&g_stop))
		(void)xstore_gc_run((struct xsql *)h);
	sx_close(h);
	return NULL;
}

/* One contended run on connections that find the registry as it is now.
 * Returns the UPDATEs that changed their row. */
static long
run(const char *tag)
{
	pthread_t th[5];
	sx_db *h = NULL;
	int64_t v0, v1;
	long ok;
	int i;

	g_short = g_zero = g_ok = 0;
	CK(sx_open(g_path, &h) == SX_OK);
	v0 = one(h, "SELECT v FROM t WHERE k = 1");
	atomic_store(&g_stop, 0);
	for (i = 0; i < 2; i++) pthread_create(&th[i], NULL, updater, NULL);
	for (i = 2; i < 4; i++) pthread_create(&th[i], NULL, reader, NULL);
	pthread_create(&th[4], NULL, gcer, NULL);
	usleep(SFULL_SECS * 1000 * 1000);
	atomic_store(&g_stop, 1);
	for (i = 0; i < 5; i++) pthread_join(th[i], NULL);
	v1 = one(h, "SELECT v FROM t WHERE k = 1");
	sx_close(h);
	ok = atomic_load(&g_ok);
	printf("  %s: %ld updates, %ld changed nothing, v advanced %lld; "
	    "%ld short SELECTs\n", tag, ok,
	    atomic_load(&g_zero), (long long)(v1 - v0),
	    atomic_load(&g_short));
	CK(atomic_load(&g_zero) == 0);
	CK(v1 - v0 == ok);
	CK(atomic_load(&g_short) == 0);
	return ok;
}

int
main(void)
{
	char side[320];
	const char *sfx[] = { "", "-wal", ".dwb" };
	sx_db *h = NULL;
	long min_ops = getenv("XTC_UNDER_VALGRIND") != NULL ? 0 : 100;
	int fd, i;

	t_tmpl(g_path, sizeof g_path, "sqlxtc-snapfull");
	if ((fd = mkstemp(g_path)) < 0) return 1;
	close(fd);
	unlink(g_path);
	CK(sx_init() == SX_OK);
	CK(sx_storage_open(g_path, 1024) == SX_OK);
	CK(sx_open(g_path, &h) == SX_OK);
	CK(sx_exec(h, "CREATE TABLE t(k INTEGER PRIMARY KEY, v INTEGER)", NULL) == SX_OK);
	for (i = 1; i <= NROW; i++) {
		char sql[64];
		snprintf(sql, sizeof sql, "INSERT INTO t VALUES(%d, 0)", i);
		CK(sx_exec(h, sql, NULL) == SX_OK);
	}
	sx_close(h);

	/* Every slot claimed by an idle connection. */
	for (i = 0; i < SNAP_MAX; i++) {
		CK(sx_open(g_path, &g_idle[i]) == SX_OK);
		CK(one(g_idle[i], "SELECT count(*) FROM t") == NROW);
	}
	CK(slots_used() == SNAP_MAX);
	CK(atomic_load(&g_snap_ovf_n) == 0);
	CK(run("registry full") > min_ops);
	CK(atomic_load(&g_snap_ovf_n) == 0);

	/* A freed slot goes to the next connection that needs one. */
	sx_close(g_idle[0]);
	g_idle[0] = NULL;
	CK(slots_used() == SNAP_MAX - 1);
	CK(run("one slot free") > min_ops);
	CK(slots_used() == SNAP_MAX - 1);
	CK(atomic_load(&g_snap_ovf_n) == 0);

	for (i = 0; i < SNAP_MAX; i++)
		if (g_idle[i] != NULL) sx_close(g_idle[i]);
	CK(slots_used() == 0);
	(void)sx_storage_close();
	(void)sx_shutdown();
	for (i = 0; i < 3; i++) { snprintf(side, sizeof side, "%s%s", g_path, sfx[i]); unlink(side); }
	if (g_fail) { fprintf(stderr, "FAIL: test_snap_full\n"); return 1; }
	printf("  ok   a connection with no registry slot still protects its snapshot\n");
	return 0;
}
