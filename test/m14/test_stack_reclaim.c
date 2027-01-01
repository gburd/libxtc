/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/m14/test_stack_reclaim.c
 *	Lever S1 -- stack-memory reclamation on park (M_PREEMPTION 8).
 *
 *	Proves:
 *	  (a) OFF by default: no madvise happens with reclaim disabled;
 *	  (b) ENABLED: a fiber that uses a deep stack frame then parks
 *	      returns its unused tail to the OS (reclaim count rises);
 *	  (c) CORRECTNESS: a fiber that writes a sentinel into a deep
 *	      stack buffer, parks (its tail is MADV_DONTNEED'd), resumes,
 *	      and reads/rewrites that buffer sees consistent behavior --
 *	      the reclaim never crosses the live frame, and the faulted-
 *	      back tail is usable again (zero-fill on refault).  A bug in
 *	      the reclaim boundary would corrupt the resumed fiber (caught
 *	      by the post-resume assertions here, and by ASan).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_async.h"
#include "xtc_int.h"
#include "xtc_inspect.h"  /* xtc_proc_info: the per-proc stack size */
#include "xtc_runtime.h"
#include "loop_int.h"     /* free-list / spare counts for the N2 case */

/* Detect AddressSanitizer portably (nested #if -- a bare
 * __has_feature(...) breaks on gcc where __has_feature is undefined). */
#if defined(__SANITIZE_ADDRESS__)
# define XTC_UNDER_ASAN 1
#elif defined(__has_feature)
# if __has_feature(address_sanitizer)
#  define XTC_UNDER_ASAN 1
# endif
#endif

#define DEEP_BYTES 16384    /* a frame well above one page, so parking it
                             * leaves a clearly-reclaimable tail */

static int g_ok; /* fibers that round-tripped their sentinel */
static int g_done;

/* Force the compiler not to optimize the deep buffer away. */
static void
touch(volatile unsigned char *p, size_t n, unsigned char v)
{
	size_t i;
	for (i = 0; i < n; i += 512)   /* touch each page-ish */
		p[i] = v;
}

static unsigned char
sum_probe(volatile unsigned char *p, size_t n)
{
	unsigned char s = 0;
	size_t i;
	for (i = 0; i < n; i += 512)
		s = (unsigned char)(s + p[i]);
	return s;
}

/*
 * A worker: build a deep frame, stamp it, PARK (yield) -- at which point
 * S1 may reclaim the unused tail below our current SP -- then resume and
 * verify the LIVE frame survived and is still writable.  Repeats so many
 * park/reclaim/resume cycles run.
 */
static void
worker(void *arg)
{
	int rounds = (int)(intptr_t)arg;
	int r;
	int good = 1;

	for (r = 0; r < rounds; r++) {
		volatile unsigned char deep[DEEP_BYTES];
		unsigned char want = (unsigned char)(0xA0 + (r & 0x0f));

		/* Stamp the deep live frame, then park.  The live frame is
		 * BELOW our SP after the call chain, so the reclaim (which
		 * only touches the tail above SP minus a margin) must not
		 * disturb `deep`. */
		touch(deep, sizeof deep, want);
		xtc_yield();
		/* Resumed: the live frame must be intact. */
		if (sum_probe(deep, sizeof deep) !=
		    (unsigned char)(want * (unsigned char)(DEEP_BYTES / 512)))
			good = 0;
		/* Re-stamp with a new value and park again -- exercises the
		 * refaulted tail on a subsequent deeper/shallower call. */
		touch(deep, sizeof deep, (unsigned char)(want ^ 0x5a));
		xtc_yield();
		if (sum_probe(deep, sizeof deep) !=
		    (unsigned char)((unsigned char)(want ^ 0x5a) *
		        (unsigned char)(DEEP_BYTES / 512)))
			good = 0;
	}
	if (good)
		xtc_atomic_fetch_add_i32(&g_ok, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_seq_cst);
}

/* A driver that keeps the loop busy so the workers actually park+resume
 * against each other (their yields hand off). */
static void
driver(void *arg)
{
	int n = (int)(intptr_t)arg;
	while (xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst) < n)
		xtc_yield();
}

static MunitResult
run_workers(int n, int rounds)
{
	xtc_exec_t *e = NULL;
	xtc_loop_t *l;
	int i;

	xtc_atomic_store_i32(&g_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &e), ==, XTC_OK);
	l = xtc_exec_loop(e, 0);
	for (i = 0; i < n; i++)
		(void)xtc_proc_spawn(l, worker, (void *)(intptr_t)rounds,
		    NULL, NULL);
	(void)xtc_proc_spawn(l, driver, (void *)(intptr_t)n, NULL, NULL);
	munit_assert_int(xtc_exec_run(e), ==, XTC_OK);

	munit_assert_int(xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst), ==, n);
	munit_assert_int(xtc_atomic_load_i32(&g_ok, xtc_mo_seq_cst), ==,
	    n); /* all sentinels survived */
	xtc_exec_destroy(e);
	return MUNIT_OK;
}

/* (a) OFF by default: no reclaim happens. */
static MunitResult
test_off_by_default(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_size(xtc_runtime_get_stack_reclaim(), ==, 0);
	munit_assert_uint64(xtc_stack_reclaim_count(), ==, 0);
	/* Run a workload with reclaim off; count must stay 0. */
	if (run_workers(4, 8) != MUNIT_OK)
		return MUNIT_FAIL;
	munit_assert_uint64(xtc_stack_reclaim_count(), ==, 0);
	return MUNIT_OK;
}

/* (b)+(c) ENABLED: reclaim fires AND every fiber round-trips correctly. */
static MunitResult
test_reclaim_correct(const MunitParameter p[], void *d)
{
	uint64_t before, after;
	(void)p; (void)d;

	if (xtc_runtime_set_stack_reclaim(4096) != XTC_OK) {
		/* No MADV_DONTNEED on this platform: the API declines and the
		 * feature is a documented no-op.  Nothing to prove. */
		munit_assert_size(xtc_runtime_get_stack_reclaim(), ==, 0);
		return MUNIT_OK;
	}
	munit_assert_size(xtc_runtime_get_stack_reclaim(), ==, 4096);

	before = xtc_stack_reclaim_count();
	if (run_workers(4, 16) != MUNIT_OK) {
		xtc_runtime_set_stack_reclaim(0);
		return MUNIT_FAIL;
	}
	after = xtc_stack_reclaim_count();

	/* Deep frames (16 KiB) parked many times -> the tail above SP is
	 * well over a page, so reclaim must have fired at least once.  Also
	 * under AddressSanitizer with detect_stack_use_after_return: its
	 * fake stack moves locals to the heap, so the park must take SP
	 * from its frame, not from a local (through 2.2 it did not, and
	 * the count stayed 0). */
	munit_assert_uint64(after, >, before);

	xtc_runtime_set_stack_reclaim(0);
	munit_assert_size(xtc_runtime_get_stack_reclaim(), ==, 0);
	return MUNIT_OK;
}


/* ---- B3: completed proc fibers are reclaimed before loop teardown ----
 *
 * Every proc used to keep its fiber stack (two VMAs: stack + guard) and
 * its coro until xtc_loop_destroy, so a server spawning one proc per
 * connection grew without bound and, on a stock kernel
 * (vm.max_map_count 65530), failed every spawn after ~32K lifetime
 * spawns.  These cases spawn many short-lived procs with a bounded number
 * live and assert that address-space mappings and RSS track the LIVE
 * count, not the history.  Linux only (they read /proc/self). */
#if defined(__linux__)
#include <stdio.h>

#define LIFE_LIVE   256

/* ASan's allocator quarantine (256 MB by default) and TSan's per-fiber
 * state show up in RSS and /proc/self/maps.  Under a sanitizer, check
 * mappings with a bound that still catches the regression (two per
 * HISTORICAL spawn, i.e. +200000) and skip the RSS bound; the release
 * build checks both tightly. */
#if defined(__SANITIZE_THREAD__)
# define XTC_UNDER_TSAN 1
#elif defined(__has_feature)
# if __has_feature(thread_sanitizer)
#  define XTC_UNDER_TSAN 1
# endif
#endif
#if defined(XTC_UNDER_ASAN) || defined(XTC_UNDER_TSAN)
# define LIFE_MAPS_SLACK  8192
# define LIFE_CHECK_RSS   0
#else
# define LIFE_MAPS_SLACK  64
# define LIFE_CHECK_RSS   1
#endif

static long
life_status_kb(const char *key)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	long v = -1;
	size_t kl = strlen(key);
	if (f == NULL) return -1;
	while (fgets(line, sizeof line, f) != NULL)
		if (strncmp(line, key, kl) == 0) {
			v = atol(line + kl);
			break;
		}
	fclose(f);
	return v;
}

/* 1 when running under qemu-user (/proc/cpuinfo reports "uarch : qemu"
 * on riscv64; QEMU also exposes it as the CPU model elsewhere). */
static int
life_under_qemu(void)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	char line[256];
	int q = 0;
	if (f == NULL) return 0;
	while (!q && fgets(line, sizeof line, f) != NULL)
		q = strstr(line, "qemu") != NULL || strstr(line, "QEMU") != NULL;
	fclose(f);
	return q;
}

static long
life_maps(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	long n = 0;
	int c;
	if (f == NULL) return -1;
	while ((c = fgetc(f)) != EOF)
		n += (c == '\n');
	fclose(f);
	return n;
}

static long          life_n;          /* procs to spawn in total */
static long life_live;                /* spawned and not yet exited */
static long life_started;
static long life_exited;
static long          life_spawn_fail; /* first failing index, or -1 */
static int           life_mode;       /* 0 return, 1 exit_self,
                                       * 2 killed parked, 3 killed running */
static long          life_maps_peak, life_rss_peak;

/* Runs on every exit path: return, xtc_exit_self, and a kill unwind. */
static void
life_on_exit(void *arg)
{
	(void)arg;
	xtc_atomic_fetch_sub_long(&life_live, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_long(&life_exited, 1, xtc_mo_seq_cst);
}

static void
life_child(void *arg)
{
	int i;
	(void)arg;
	(void)xtc_proc_at_exit(life_on_exit, NULL);
	xtc_atomic_fetch_add_long(&life_started, 1, xtc_mo_seq_cst);
	switch (life_mode) {
	case 1:
		xtc_yield();
		(void)xtc_exit_self(3);
		break;
	case 2:
		(void)xtc_proc_sleep((int64_t)60 * 1000000000);
		break;
	case 3:
		for (i = 0; i < 1000000; i++)
			xtc_yield();
		break;
	default:
		xtc_yield();
		break;
	}
}

static void
life_sample(void)
{
	long m = life_maps(), r = life_status_kb("VmRSS:");
	if (m > life_maps_peak) life_maps_peak = m;
	if (r > life_rss_peak) life_rss_peak = r;
}

static void
life_spawner(void *arg)
{
	xtc_loop_t *l = arg;
	xtc_pid_t pids[LIFE_LIVE];
	long i = 0;
	int k, j;

	while (i < life_n) {
		if (life_mode < 2) {
			/* Steady state: keep up to LIFE_LIVE alive. */
			while (xtc_atomic_load_long(&life_live,
			           xtc_mo_seq_cst) >= LIFE_LIVE)
				xtc_yield();
			xtc_atomic_fetch_add_long(&life_live, 1,
			    xtc_mo_seq_cst);
			if (xtc_proc_spawn(l, life_child, NULL, NULL,
			    NULL) != XTC_OK) {
				xtc_atomic_fetch_sub_long(&life_live, 1,
				    xtc_mo_seq_cst);
				life_spawn_fail = i;
				return;
			}
			if ((i & 1023) == 0)
				life_sample();
			i++;
			continue;
		}
		/* Kill modes: a batch of LIFE_LIVE parked (2) or runnable (3)
		 * procs, all started, then all killed. */
		for (k = 0; k < LIFE_LIVE && i < life_n; k++, i++) {
			xtc_atomic_fetch_add_long(&life_live, 1,
			    xtc_mo_seq_cst);
			if (xtc_proc_spawn(l, life_child, NULL, NULL,
			    &pids[k]) != XTC_OK) {
				xtc_atomic_fetch_sub_long(&life_live, 1,
				    xtc_mo_seq_cst);
				life_spawn_fail = i;
				return;
			}
		}
		while (xtc_atomic_load_long(&life_started, xtc_mo_seq_cst) < i)
			xtc_yield();
		life_sample();
		for (j = 0; j < k; j++)
			(void)xtc_exit_pid(pids[j], 9);
		while (xtc_atomic_load_long(&life_exited, xtc_mo_seq_cst) < i)
			xtc_yield();
	}
}

static MunitResult
life_run(long n, int mode)
{
	xtc_loop_t *l = NULL;
	long m0, r0, m1, r1;
	long maps_grow, rss_grow;

	life_n = n;
	life_mode = mode;
	life_spawn_fail = -1;
	xtc_atomic_store_long(&life_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&life_started, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&life_exited, 0, xtc_mo_seq_cst);

	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	m0 = life_maps();
	r0 = life_status_kb("VmRSS:");
	life_maps_peak = m0;
	life_rss_peak = r0;
	munit_assert_int(xtc_proc_spawn(l, life_spawner, l, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	life_sample();
	m1 = life_maps();
	r1 = life_status_kb("VmRSS:");
	maps_grow = life_maps_peak - m0;
	rss_grow = life_rss_peak - r0;
	/* stdout, so the numbers show on a passing run too. */
	printf("  mode %d: %ld spawned, %ld exited, maps +%ld (peak), "
	       "rss +%ld kB (peak); at end maps +%ld rss +%ld kB\n",
	    mode, n, (long)xtc_atomic_load_long(&life_exited, xtc_mo_seq_cst),
	    maps_grow, rss_grow, m1 - m0, r1 - r0);
	fflush(stdout);
	xtc_loop_destroy(l);

	munit_assert_long(life_spawn_fail, ==, -1);
	munit_assert_long(xtc_atomic_load_long(&life_exited, xtc_mo_seq_cst),
	    ==, n);
	/* Two VMAs per live fiber stack, plus the bounded stack pool and
	 * allocator slack -- not two per historical spawn. */
	munit_assert_long(maps_grow, <, 2 * LIFE_LIVE + LIFE_MAPS_SLACK);
	if (LIFE_CHECK_RSS)
		munit_assert_long(rss_grow, <, 32 * 1024);
	return MUNIT_OK;
}

/*
 * Migratable procs on a 4-loop executor: children are stolen and many
 * finish on a thief loop, so their task structs go back to the home loop
 * through its dead stack.  Each carrier thread keeps up to
 * XTC_STACK_POOL_MAX (64) stacks pooled, and since 1.57 each loop up to
 * XTC_LOOP_STACK_SPARE (64) more in its cross-loop spare, two mappings
 * per stack; the pools go when the carriers exit, the spares at
 * loop_fini.  The bound once left the spares out: a Codeberg musl run
 * peaked at +1093 against 1088 (other runs: +572 to +838).
 */
#define LIFE_LOOPS  4
#define LIFE_RETAIN (LIFE_LOOPS * 2 * (64 + 64)) /* pools + spares */
/* Loose mapping bound under qemu-user: well above its own churn (<5000)
 * and far below the per-spawn regression (+200000). */
#define LIFE_QEMU_MAPS 51200L

static xtc_exec_t   *life_exec;
static long life_mig_done;

static void
life_mig_child(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 4; i++)
		xtc_yield();
	xtc_atomic_fetch_sub_long(&life_live, 1, xtc_mo_seq_cst);
	xtc_atomic_fetch_add_long(&life_mig_done, 1, xtc_mo_seq_cst);
}

static void
life_mig_spawner(void *arg)
{
	xtc_loop_t *l = arg;
	xtc_proc_opts_t o;
	long i;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.migratable = 1;
	for (i = 0; i < life_n; i++) {
		while (xtc_atomic_load_long(&life_live, xtc_mo_seq_cst) >=
		    LIFE_LIVE)
			xtc_yield();
		xtc_atomic_fetch_add_long(&life_live, 1, xtc_mo_seq_cst);
		if (xtc_proc_spawn(l, life_mig_child, NULL, &o, NULL) !=
		    XTC_OK) {
			xtc_atomic_fetch_sub_long(&life_live, 1,
			    xtc_mo_seq_cst);
			life_spawn_fail = i;
			break;
		}
		if ((i & 1023) == 0)
			life_sample();
	}
	while (xtc_atomic_load_long(&life_live, xtc_mo_seq_cst) > 0)
		xtc_yield();
	life_sample();
	(void)xtc_exec_stop(life_exec);
}

static MunitResult
test_reclaim_migratable(const MunitParameter p[], void *d)
{
	long m0, r0, m1, maps_grow, rss_grow;
	int64_t steals = 0;
	int i;
	(void)p; (void)d;

	life_n = 100000;
	life_spawn_fail = -1;
	xtc_atomic_store_long(&life_live, 0, xtc_mo_seq_cst);
	xtc_atomic_store_long(&life_mig_done, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = LIFE_LOOPS }, &life_exec), ==, XTC_OK);
	xtc_exec_set_service_mode(life_exec, 1);
	m0 = life_maps();
	r0 = life_status_kb("VmRSS:");
	life_maps_peak = m0;
	life_rss_peak = r0;
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(life_exec, 0),
	    life_mig_spawner, xtc_exec_loop(life_exec, 0), NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_exec_run(life_exec), ==, XTC_OK);
	for (i = 0; i < LIFE_LOOPS; i++) {
		xtc_loop_stats_t st = XTC_LOOP_STATS_INIT;
		if (xtc_exec_loop_stats(life_exec, i, &st) == XTC_OK)
			steals += (int64_t)st.steals;
	}
	xtc_exec_destroy(life_exec);
	m1 = life_maps();
	maps_grow = life_maps_peak - m0;
	rss_grow = life_rss_peak - r0;
	printf("  migratable: %ld done, %lld steals, maps +%ld (peak), "
	       "rss +%ld kB (peak); after exec_fini maps %+ld\n",
	    (long)xtc_atomic_load_long(&life_mig_done, xtc_mo_seq_cst),
	    (long long)steals, maps_grow, rss_grow, m1 - m0);
	fflush(stdout);

	munit_assert_long(life_spawn_fail, ==, -1);
	munit_assert_long(xtc_atomic_load_long(&life_mig_done, xtc_mo_seq_cst),
	    ==, life_n);
	/* qemu-user (CI's riscv64 job) maps translation buffers and per-thread
	 * state of its own into the guest's /proc/self/maps and grows them with
	 * the 4-thread steal churn: +2000-4900 there, flat ~+900 on native
	 * riscv64 and x86-64.  The regression this guards against is two
	 * mappings per HISTORICAL spawn (+200000), which the loose bound still
	 * catches. */
	if (life_under_qemu())
		munit_assert_long(maps_grow, <, LIFE_QEMU_MAPS);
	else
		munit_assert_long(maps_grow, <,
		    2 * LIFE_LIVE + LIFE_RETAIN + LIFE_MAPS_SLACK);
	if (LIFE_CHECK_RSS)
		munit_assert_long(rss_grow, <, 32 * 1024);
	/* Carrier threads have exited: their stack pools are unmapped.  (Not
	 * under qemu-user: its own mappings from the run stay behind.) */
	if (!life_under_qemu())
		munit_assert_long(m1 - m0, <, LIFE_MAPS_SLACK);
	return MUNIT_OK;
}

/*
 * A long-lived watcher that spawn_monitors many short-lived children (a
 * supervisor restarting a child) and consumes every DOWN.  The watcher's
 * own monitor entries used to be kept until the watcher exited, 64 bytes
 * per child ever monitored; they must track the live children.
 */
#define MON_N     200000
#define MON_LIVE  64

static long mon_rss_grow;
static long mon_fail;

static void
mon_child(void *arg)
{
	(void)arg;
}

static void
mon_watcher(void *arg)
{
	xtc_loop_t *l = arg;
	long i, live = 0, r0 = 0;
	void *m;
	size_t n;

	for (i = 0; i < MON_N; i++) {
		xtc_pid_t c;
		uint64_t ref;
		if (i == MON_N / 10)
			r0 = life_status_kb("VmRSS:");
		while (live >= MON_LIVE)
			if (xtc_recv(&m, &n, -1) == XTC_OK) {
				live--;
				xtc_free(m);
			}
		if (xtc_proc_spawn_monitor(l, mon_child, NULL, NULL, &c,
		    &ref) != XTC_OK) {
			mon_fail = i;
			return;
		}
		live++;
	}
	while (live > 0)
		if (xtc_recv(&m, &n, -1) == XTC_OK) {
			live--;
			xtc_free(m);
		}
	mon_rss_grow = life_status_kb("VmRSS:") - r0;
}

static MunitResult
test_reclaim_monitor_entries(const MunitParameter p[], void *d)
{
	xtc_loop_t *l = NULL;
	(void)p; (void)d;

	mon_fail = -1;
	mon_rss_grow = 0;
	munit_assert_int(xtc_loop_create(&l), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(l, mon_watcher, l, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(l), ==, XTC_OK);
	xtc_loop_destroy(l);
	printf("  monitor watcher: %d children, rss +%ld kB from 10%% to "
	    "the end (%.1f B per child)\n", MON_N, mon_rss_grow,
	    mon_rss_grow * 1024.0 / (MON_N * 0.9));
	fflush(stdout);
	munit_assert_long(mon_fail, ==, -1);
	/* Before: 64 B per child ever monitored (~11 MB here). */
	if (LIFE_CHECK_RSS)
		munit_assert_long(mon_rss_grow, <, 2 * 1024);
	return MUNIT_OK;
}

/*
 * Cross-loop spawns (the round-robin acceptor: accept on loop 0, spawn
 * each connection proc on loop 1).  The spawner is not on the target
 * loop's thread, so it could not reuse that loop's recycled task structs
 * and malloc'd a fresh one per spawn, while loop 1 kept every finished
 * one: ~185 B per spawn ever made, forever.  Retained structs must track
 * the peak live count.  mode 0: plain spawn, 1: spawn_monitor,
 * 2: migratable.
 */
#define XS_N     200000
#define XS_LIVE  64

static xtc_exec_t *xs_exec;
static xtc_pid_t   xs_acc;
static int         xs_mode;
static long        xs_rss_grow, xs_fail;

static void
xs_child(void *arg)
{
	char c = 'x';
	(void)arg;
	(void)xtc_send(xs_acc, &c, 1);
}

static void
xs_acceptor(void *arg)
{
	xtc_loop_t *l = xtc_exec_loop(xs_exec, 1);
	xtc_proc_opts_t o;
	long i, live = 0, r0 = 0;
	void *m;
	size_t n;
	(void)arg;

	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.migratable = (xs_mode == 2);
	xs_acc = xtc_self();
	for (i = 0; i < XS_N; i++) {
		xtc_pid_t c;
		uint64_t ref;
		int rc;
		if (i == XS_N / 10)
			r0 = life_status_kb("VmRSS:");
		while (live >= XS_LIVE)
			if (xtc_recv(&m, &n, -1) == XTC_OK) {
				if (n == 1)
					live--;
				xtc_free(m);
			}
		rc = xs_mode == 1
		    ? xtc_proc_spawn_monitor(l, xs_child, NULL, NULL, &c, &ref)
		    : xtc_proc_spawn(l, xs_child, NULL, &o, &c);
		if (rc != XTC_OK) {
			xs_fail = i;
			return;
		}
		live++;
	}
	while (live > 0)
		if (xtc_recv(&m, &n, -1) == XTC_OK) {
			if (n == 1)
				live--;
			xtc_free(m);
		}
	xs_rss_grow = life_status_kb("VmRSS:") - r0;
}

static long
xs_list_len(xtc_task_t *t)
{
	long n = 0;
	for (; t != NULL; t = t->q_next)
		n++;
	return n;
}

static MunitResult
xs_run(int mode)
{
	xtc_loop_t *l;
	long kept = 0, maps;
	int i;

	maps = life_maps();
	xs_mode = mode;
	xs_fail = -1;
	xs_rss_grow = 0;
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &xs_exec), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(xs_exec, 0),
	    xs_acceptor, NULL, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(xs_exec), ==, XTC_OK);
	/* Recycled structs still held by the loops (the workers have
	 * stopped; nothing else touches the lists now). */
	for (i = 0; i < 2; i++) {
		l = xtc_exec_loop(xs_exec, i);
		kept += xs_list_len(l->task_free) +
		    xs_list_len(l->task_free_mig) +
		    xs_list_len(l->task_spare[0]) +
		    xs_list_len(l->task_spare[1]);
	}
	xtc_exec_destroy(xs_exec);
	maps = life_maps() - maps;
	printf("  cross-loop mode %d: %d spawns, %ld task structs kept, "
	    "rss +%ld kB from 10%% to the end (%.1f B/spawn), maps %+ld "
	    "after\n", mode, XS_N,
	    kept, xs_rss_grow, xs_rss_grow * 1024.0 / (XS_N * 0.9), maps);
	fflush(stdout);
	munit_assert_long(xs_fail, ==, -1);
	/* Peak live per loop + the local free-list cap + slack; before
	 * the fix one per spawn (~XS_N). */
	munit_assert_long(kept, <, 2 * (XS_LIVE + 64) + 64);
	if (LIFE_CHECK_RSS)
		munit_assert_long(xs_rss_grow, <, 8 * 1024);
	/* The stacks the target loop kept for reuse, up to 64, are unmapped
	 * whole: a remainder would be a mapping for each.  About 10 are the
	 * allocator's. */
	if (!life_under_qemu())
		munit_assert_long(maps, <, LIFE_MAPS_SLACK / 2);
	return MUNIT_OK;
}

static MunitResult
test_reclaim_cross_loop(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return xs_run(0);
}

static MunitResult
test_reclaim_cross_loop_monitor(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return xs_run(1);
}

static MunitResult
test_reclaim_cross_loop_migratable(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return xs_run(2);
}

static MunitResult
test_reclaim_spawn_exit(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return life_run(100000, 0);
}

static MunitResult
test_reclaim_exit_self(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return life_run(100000, 1);
}

static MunitResult
test_reclaim_kill_parked(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return life_run(100000, 2);
}

static MunitResult
test_reclaim_kill_running(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return life_run(100000, 3);
}
#endif /* __linux__ */

/* ---- xtc_proc_opts_t.stack_size: one proc's stack, not every proc's ----
 *
 * A proc spawned with a 1 MiB stack recurses through ~900 KiB of it,
 * while procs with the default (64 KiB) stack run next to it.  Each proc
 * reports its own size through xtc_proc_info and checks that the stack
 * it runs on has that size: the address of a local is between the stack
 * base and base + size, where the base is the end of the guard page
 * found in /proc/self/maps.  Rounds alternate which size finishes first,
 * each on a fresh thread, so each size is in turn the first stack the
 * thread's pool (which keeps one size) is offered: a pool that recycled
 * across sizes would put the next default proc on a 1 MiB stack, or the
 * next big proc on 64 KiB, where the recursion hits the guard page. */
#define BIG_STACK (1024 * 1024)
#define BIG_DEPTH (900 * 1024)
#define SZ_ROUNDS 64

static int g_sz_ok, g_sz_bad;

/* Consume about `left` bytes of stack in 4 KiB frames. */
#if defined(_MSC_VER)
#define SZ_NOINLINE __declspec(noinline)
#else
#define SZ_NOINLINE __attribute__((noinline))
#endif
static SZ_NOINLINE unsigned
sz_recurse(size_t left)
{
	volatile unsigned char frame[4096];
	size_t i;
	for (i = 0; i < sizeof frame; i += 512)
		frame[i] = (unsigned char)left;
	if (left <= sizeof frame)
		return frame[0];
	return sz_recurse(left - sizeof frame) + frame[512];
}

/* The mapping check holds only where the fiber stack is its own
 * mapping: ASan's fake stack moves the local off it, and under TSan the
 * kernel merges the stack with neighbouring anonymous mappings. */
#if defined(__SANITIZE_THREAD__)
# define SZ_NO_MAPS 1
#elif defined(__has_feature)
# if __has_feature(thread_sanitizer)
#  define SZ_NO_MAPS 1
# endif
#endif
#if defined(XTC_UNDER_ASAN)
# define SZ_NO_MAPS 1
#endif

#if defined(__linux__) && !defined(SZ_NO_MAPS)
#include <stdio.h>
/* The usable size of the stack holding `addr`: the mapping just above a
 * PROT_NONE guard, which is the fiber stack's layout.  0 if not found. */
static size_t
sz_mapped_stack(uintptr_t addr)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char line[512], perm[8];
	unsigned long lo, hi, prev_hi = 0;
	int prev_guard = 0;
	size_t got = 0;
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof line, f) != NULL) {
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) != 3)
			continue;
		if (addr >= lo && addr < hi && prev_guard && prev_hi == lo) {
			got = (size_t)(hi - lo);
			break;
		}
		prev_guard = strncmp(perm, "---p", 4) == 0;
		prev_hi = hi;
	}
	fclose(f);
	return got;
}
#endif

static void
sz_proc(void *arg)
{
	size_t want = (size_t)(uintptr_t)arg;
	xtc_proc_info_t info = XTC_PROC_INFO_INIT;
	volatile char here = 0;
	int ok = 1;
#if defined(__linux__) && !defined(SZ_NO_MAPS)
	size_t mapped;
#endif

	if (xtc_proc_info(xtc_self(), &info) != XTC_OK ||
	    info.stack_size != want)
		ok = 0;
#if defined(__linux__) && !defined(SZ_NO_MAPS)
	/* At least `want`, not exactly: the kernel merges the stack with an
	 * anonymous mapping just above it, such as the ones musl's malloc
	 * makes for small blocks (a 64 KiB stack showed up as 76 KiB).  A
	 * default proc on a recycled big stack still fails. */
	mapped = sz_mapped_stack((uintptr_t)&here);
	if (mapped < want || (want != BIG_STACK && mapped >= BIG_STACK))
		ok = 0;
#endif
	(void)here;
	if (want == BIG_STACK)
		(void)sz_recurse(BIG_DEPTH);
	xtc_yield();
	if (ok)
		xtc_atomic_fetch_add_i32(&g_sz_ok, 1, xtc_mo_seq_cst);
	else
		xtc_atomic_fetch_add_i32(&g_sz_bad, 1, xtc_mo_seq_cst);
}

/* One round on a fresh thread, whose stack pool starts empty: `first`
 * runs to completion (its stack is the first one the pool is offered),
 * then `second` and another `first` are spawned onto that pool. */
struct sz_round {
	size_t first, second;
	int rc;
};

static int
sz_spawn(xtc_loop_t *loop, size_t want, const xtc_proc_opts_t *big)
{
	return xtc_proc_spawn(loop, sz_proc, (void *)(uintptr_t)want,
	    want == BIG_STACK ? big : NULL, NULL);
}

static void *
sz_round_thread(void *arg)
{
	struct sz_round *r = arg;
	xtc_proc_opts_t big = XTC_PROC_OPTS_INIT;
	xtc_loop_t *loop = NULL;

	/* Not a page multiple: rounded up (1 MiB - 100 -> 1 MiB). */
	big.stack_size = BIG_STACK - 100;
	r->rc = xtc_loop_create(&loop);
	if (r->rc == XTC_OK)
		r->rc = sz_spawn(loop, r->first, &big);
	if (r->rc == XTC_OK)
		r->rc = xtc_loop_run(loop);
	if (r->rc == XTC_OK)
		r->rc = sz_spawn(loop, r->second, &big);
	if (r->rc == XTC_OK)
		r->rc = sz_spawn(loop, r->first, &big);
	if (r->rc == XTC_OK)
		r->rc = xtc_loop_run(loop);
	if (loop != NULL)
		xtc_loop_destroy(loop);
	return NULL;
}

static MunitResult
test_proc_stack_size(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t bad = XTC_PROC_OPTS_INIT;
	struct sz_round r;
	pthread_t t;
	int i;
	(void)p;
	(void)d;

	xtc_atomic_store_i32(&g_sz_ok, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_sz_bad, 0, xtc_mo_seq_cst);

	/* Below the minimum: refused, nothing spawned. */
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	bad.stack_size = 8 * 1024;
	munit_assert_int(xtc_proc_spawn(loop, sz_proc, NULL, &bad, NULL), ==,
	    XTC_E_INVAL);
	xtc_loop_destroy(loop);

	/* Alternate which size the empty pool is offered first. */
	for (i = 0; i < SZ_ROUNDS; i++) {
		r.first = (i & 1) ? xtc_runtime_get_stack_size() : BIG_STACK;
		r.second = (i & 1) ? BIG_STACK : xtc_runtime_get_stack_size();
		r.rc = XTC_E_INTERNAL;
		munit_assert_int(pthread_create(&t, NULL, sz_round_thread, &r),
		    ==, 0);
		munit_assert_int(pthread_join(t, NULL), ==, 0);
		munit_assert_int(r.rc, ==, XTC_OK);
	}
	munit_assert_int(xtc_atomic_load_i32(&g_sz_bad, xtc_mo_seq_cst), ==, 0);
	munit_assert_int(xtc_atomic_load_i32(&g_sz_ok, xtc_mo_seq_cst), ==,
	    3 * SZ_ROUNDS);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/off_by_default", test_off_by_default, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/proc_stack_size", test_proc_stack_size, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reclaim_correct", test_reclaim_correct, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
#if defined(__linux__)
	{ "/spawn_exit_100k", test_reclaim_spawn_exit, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_self_100k", test_reclaim_exit_self, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/kill_parked_100k", test_reclaim_kill_parked, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/kill_running_100k", test_reclaim_kill_running, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/migratable_100k", test_reclaim_migratable, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/monitor_entries_200k", test_reclaim_monitor_entries, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cross_loop_200k", test_reclaim_cross_loop, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cross_loop_monitor_200k", test_reclaim_cross_loop_monitor, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cross_loop_migratable_200k", test_reclaim_cross_loop_migratable,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/m14/stack_reclaim", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
