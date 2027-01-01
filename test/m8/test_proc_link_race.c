/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m8/test_proc_link_race.c -- cross-loop link/monitor lifetime.
 *
 *	Regression guard for the cross-loop link/monitor race (1.x B3):
 *	xtc_link / xtc_monitor push an entry onto the PEER's list, and the
 *	peer may be exiting concurrently on another loop, where
 *	__notify_links_and_monitors walks/frees those lists and then frees
 *	the proc struct.  Before the fix the peer push was unlocked, so a
 *	link racing a peer exit could tear the list or use the freed
 *	struct.  This test runs many linker procs on several loops, each
 *	linking + monitoring short-lived children that exit immediately,
 *	so the push lands across the child's exit window (and, every other
 *	round, xtc_unlink's drop from the child's list does).  Run under
 *	AddressSanitizer (the CI sanitizer job) it would fault on the
 *	use-after-free if the locking regressed; correctness here is "no
 *	crash, no sanitizer report, every loop drains."
 *
 *	/monitor_reported and /link_reported check the other half: a call
 *	that returns XTC_OK is followed by the DOWN or the EXIT, when the
 *	target exits during the call too.  /link_refused checks that a
 *	refused link leaves nothing behind, and /link_ended that links whose
 *	other end has exited do not pile up on a proc that lives on.
 */

#define _GNU_SOURCE

#include <stdint.h>
#include <stdlib.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "os_alloc.h"     /* __os_alloc_set_hook: count allocations */

#define N_LOOPS   4
#define N_LINKERS 64        /* linker procs spread across the loops */
#define N_ROUNDS  40        /* children each linker races per run */

static int g_done; /* linkers that finished */
static xtc_exec_t *g_exec;

/* A child that exits the instant it runs -- so a cross-loop link/monitor
 * targeting it lands right around its exit + free. */
static void
child_proc(void *arg)
{
	(void)arg;
	/* exit immediately (normal) */
}

/* A linker: repeatedly spawn a child on the NEXT loop (forcing the
 * cross-loop path) and immediately link + monitor it.  Exit signals
 * arrive as ordinary messages (this runtime does not force-kill on a
 * linked peer's exit), so we simply drain them. */
static void
linker_proc(void *arg)
{
	int r;
	int my = (int)(intptr_t)arg;
	for (r = 0; r < N_ROUNDS; r++) {
		xtc_loop_t *target;
		xtc_pid_t   child;
		uint64_t    ref;
		int next = (my + 1) % N_LOOPS;
		target = xtc_exec_loop(g_exec, next);
		if (target == NULL) continue;
		if (xtc_proc_spawn(target, child_proc, NULL, NULL, &child) != XTC_OK)
			continue;
		/* Race the child's exit + free with the peer-side push, and
		 * every other round the peer-side drop of xtc_unlink. */
		(void)xtc_link(child);
		if (r % 2 == 1)
			(void)xtc_unlink(child);
		(void)xtc_monitor(child, &ref);
		/* Yield so the child (possibly already done) is reaped, then
		 * drain any EXIT/DOWN we were sent. */
		xtc_yield();
		for (;;) {
			void *m = NULL; size_t n = 0;
			if (xtc_recv(&m, &n, 0) != XTC_OK) break;
			free(m);
		}
	}
	xtc_atomic_fetch_add_i32(&g_done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_link_race(const MunitParameter p[], void *d)
{
	int i;
	(void)p; (void)d;

	xtc_atomic_store_i32(&g_done, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &g_exec), ==, XTC_OK);
	for (i = 0; i < N_LINKERS; i++) {
		xtc_loop_t *l = xtc_exec_loop(g_exec, i % N_LOOPS);
		munit_assert_ptr_not_null(l);
		munit_assert_int(
		    xtc_proc_spawn(l, linker_proc, (void *)(intptr_t)(i % N_LOOPS),
		                   NULL, NULL), ==, XTC_OK);
	}
	munit_assert_int(xtc_exec_run(g_exec), ==, XTC_OK);
	xtc_exec_destroy(g_exec);

	/* Every linker ran to completion (the run drained without a crash
	 * or a sanitizer abort on the freed peer struct). */
	munit_assert_int(xtc_atomic_load_i32(&g_done, xtc_mo_seq_cst), ==,
	    N_LINKERS);
	return MUNIT_OK;
}

/*
 * A target on loop 1 exits while a watcher on loop 0 monitors or links
 * it, each after a pseudo-random spin, so that in many rounds the exit
 * falls inside the call.
 */
#define MAX_RACES 20000
#define RACE_NS   (2000LL * 1000 * 1000)   /* enough on one CPU */
#define LOST_NS   (10000LL * 1000 * 1000)  /* no DOWN by then: lost */

static int g_go;          /* the target runs */
static int g_races, g_lost, g_refused, g_wrong, g_spawn_rc;

static void
spin(unsigned n)
{
	volatile unsigned i;
	for (i = 0; i < n; i++)
		;
}

static void
race_target(void *arg)
{
	xtc_atomic_store_i32(&g_go, 1, xtc_mo_release);
	spin((unsigned)(uintptr_t)arg);
}

static void
race_watcher(void *arg)
{
	int link = arg != NULL, rc;
	unsigned rnd = 7;
	int64_t t0 = xtc_clock_mono();
	xtc_pid_t t;
	uint64_t ref = 0;
	xtc_down_info_t di;
	void *m;
	size_t n;

	(void)xtc_proc_trap_exit(1);   /* a linked exit arrives as 'E' */
	while (g_races < MAX_RACES && g_lost == 0 &&
	    xtc_clock_mono() - t0 < RACE_NS) {
		rnd = rnd * 1103515245u + 12345u;
		xtc_atomic_store_i32(&g_go, 0, xtc_mo_relaxed);
		g_spawn_rc = xtc_proc_spawn(xtc_exec_loop(g_exec, 1),
		    race_target, (void *)(uintptr_t)((rnd >> 8) % 200), NULL,
		    &t);
		if (g_spawn_rc != XTC_OK)
			break;
		while (!xtc_atomic_load_i32(&g_go, xtc_mo_acquire))
			;
		spin((rnd >> 16) % 400);
		g_races++;
		rc = link ? xtc_link(t) : xtc_monitor(t, &ref);
		if (rc != XTC_OK) {
			g_refused++;
		} else if (xtc_recv(&m, &n, LOST_NS) == XTC_OK) {
			/* It names the target, and the monitor (a link: 0). */
			di = (xtc_down_info_t)XTC_DOWN_INFO_INIT;
			if (xtc_down_info(m, n, &di) != XTC_OK ||
			    !xtc_pid_eq(di.pid, t) ||
			    di.ref != (link ? 0 : ref))
				g_wrong++;
			xtc_free(m);
		} else {
			g_lost++;
		}
	}
	(void)xtc_exec_stop(g_exec);
}

static void
run_races(int link)
{
	g_races = g_lost = g_refused = g_wrong = 0;
	munit_assert_int(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &g_exec), ==,
	    XTC_OK);
	xtc_exec_set_service_mode(g_exec, 1);
	munit_assert_int(xtc_proc_spawn(xtc_exec_loop(g_exec, 0), race_watcher,
	    (void *)(intptr_t)link, NULL, NULL), ==, XTC_OK);
	munit_assert_int(xtc_exec_run(g_exec), ==, XTC_OK);
	xtc_exec_destroy(g_exec);
	munit_logf(MUNIT_LOG_INFO, "%d races, %d refused, %d lost, %d wrong",
	    g_races, g_refused, g_lost, g_wrong);
	munit_assert_int(g_spawn_rc, ==, XTC_OK);
	munit_assert_int(g_lost, ==, 0);
	munit_assert_int(g_wrong, ==, 0);
}

static MunitResult
test_monitor_reported(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	run_races(0);
	munit_assert_int(g_refused, ==, 0); /* a dead target is no error */
	return MUNIT_OK;
}

static MunitResult
test_link_reported(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	run_races(1);
	return MUNIT_OK;
}

/*
 * A proc that is refused links to dead ones, again and again, keeps no
 * entry for them.  The entries come from a cache that asks the allocator
 * for more only when it has none free.
 */
#define REFUSED_N 50000
static struct __os_alloc_hook g_real;
static int g_allocs;

static void *
count_malloc(size_t n)
{
	xtc_atomic_fetch_add_i32(&g_allocs, 1, xtc_mo_relaxed);
	return g_real.malloc(n);
}

static void *
count_calloc(size_t n, size_t sz)
{
	xtc_atomic_fetch_add_i32(&g_allocs, 1, xtc_mo_relaxed);
	return g_real.calloc(n, sz);
}

static void
refused_proc(void *loop)
{
	struct __os_alloc_hook h;
	xtc_pid_t dead;
	int i;

	munit_assert_int(xtc_proc_spawn(loop, child_proc, NULL, NULL, &dead),
	    ==, XTC_OK);
	(void)xtc_proc_sleep(1000 * 1000);
	munit_assert_int(__os_alloc_get_hook(&g_real), ==, XTC_OK);
	h = g_real;
	h.malloc = count_malloc;
	h.calloc = count_calloc;
	munit_assert_int(xtc_link(dead), ==, XTC_E_INVAL);
	(void)__os_alloc_set_hook(&h);
	for (i = 0; i < REFUSED_N; i++)
		if (xtc_link(dead) != XTC_E_INVAL)
			break;
	(void)__os_alloc_set_hook(&g_real);
	munit_assert_int(i, ==, REFUSED_N);
}

static MunitResult
test_link_refused(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p; (void)d;

	g_allocs = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, refused_proc, loop, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_allocs, ==, 0);
	return MUNIT_OK;
}

/*
 * A proc that lives on while ENDED_N others link it or are linked by it,
 * one after another, and exit.  The allocator's blocks in use are counted
 * from half way; the entries come from a cache that takes a block when it
 * has none free.
 */
#define ENDED_N 100000
static int g_live, g_grown;
static xtc_pid_t g_hub;

static void *
live_malloc(size_t n)
{
	xtc_atomic_fetch_add_i32(&g_live, 1, xtc_mo_relaxed);
	return g_real.malloc(n);
}

static void *
live_calloc(size_t n, size_t sz)
{
	xtc_atomic_fetch_add_i32(&g_live, 1, xtc_mo_relaxed);
	return g_real.calloc(n, sz);
}

static void
live_free(void *p)
{
	if (p != NULL)
		xtc_atomic_fetch_sub_i32(&g_live, 1, xtc_mo_relaxed);
	g_real.free(p);
}

static void
link_hub(void *arg)
{
	(void)arg;
	munit_assert_int(xtc_link(g_hub), ==, XTC_OK);
}

static void
hub_proc(void *loop)
{
	void *m;
	size_t n;
	int i, half = 0;

	g_hub = xtc_self();
	(void)xtc_proc_trap_exit(1);
	for (i = 0; i < ENDED_N; i++) {
		if (i == ENDED_N / 2)
			half = xtc_atomic_load_i32(&g_live, xtc_mo_relaxed);
		munit_assert_int(i % 2 == 0 ?
		    xtc_proc_spawn_link(loop, child_proc, NULL, NULL, NULL) :
		    xtc_proc_spawn(loop, link_hub, NULL, NULL, NULL), ==,
		    XTC_OK);
		munit_assert_int(xtc_recv(&m, &n, LOST_NS), ==, XTC_OK);
		xtc_free(m);
	}
	g_grown = xtc_atomic_load_i32(&g_live, xtc_mo_relaxed) - half;
}

static MunitResult
test_link_ended(const MunitParameter p[], void *d)
{
	struct __os_alloc_hook h;
	xtc_loop_t *loop;
	(void)p; (void)d;

	g_live = g_grown = 0;
	munit_assert_int(__os_alloc_get_hook(&g_real), ==, XTC_OK);
	h = g_real;
	h.malloc = live_malloc;
	h.calloc = live_calloc;
	h.free = live_free;
	(void)__os_alloc_set_hook(&h);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, hub_proc, loop, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)__os_alloc_set_hook(&g_real);
	munit_logf(MUNIT_LOG_INFO, "%d blocks more", g_grown);
	munit_assert_int(g_grown, <=, 2);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/cross_loop", test_link_race, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/monitor_reported", test_monitor_reported, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link_reported", test_link_reported, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link_refused", test_link_refused, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link_ended", test_link_ended, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = {
	"/proc_link_race", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};
int main(int argc, char **argv) { return munit_suite_main(&suite, NULL, argc, argv); }
