/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m3/test_timer.c -- verifies M3_CLAIMS.md Tm5-Tm10, and Tm11-Tm15.
 */

#include <stdint.h>
#include <unistd.h>

#include "io_pipe_compat.h"   /* Tm18: a pipe IOCP can poll */
#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "os_time.h"
#include "os_alloc.h"
#include "loop_int.h"   /* white-box: heap size, the loop's timer slab */
#include "xtc_slab.h"
#include "xtc_proc.h"
#include "xtc_future.h"
#include "xtc_inspect.h"   /* xtc_loop_info's timers_held (Tm17) */


/* [Tm5] basic */
static int basic_fired;
static int64_t basic_fire_time;
static void basic_cb(void *u) {
	(void)u; basic_fired++;
	(void)__os_clock_mono(&basic_fire_time);
}

static MunitResult
test_timer_basic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_timer_t *t;
	int64_t before;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	basic_fired = 0;
	munit_assert_int(__os_clock_mono(&before), ==, XTC_OK);
	munit_assert_int(xtc_timer_set(loop, 5 * XTC_NS_PER_MS,
	    basic_cb, NULL, &t), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(basic_fired, ==, 1);
	munit_assert_int64(basic_fire_time - before, >=, 5 * XTC_NS_PER_MS);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [Tm6] order */
static int order_log[5];
static int order_idx;
static void order_cb(void *u) { order_log[order_idx++] = *(int *)u; }

static MunitResult
test_order(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int ids[5] = { 1, 2, 3, 4, 5 };
	int delays[5] = { 30, 10, 50, 20, 40 };  /* in ms */
	int sorted[5] = { 2, 4, 1, 5, 3 };       /* expected fire order */
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	order_idx = 0;
	for (i = 0; i < 5; i++)
		munit_assert_int(xtc_timer_set(loop,
		    (int64_t)delays[i] * XTC_NS_PER_MS,
		    order_cb, &ids[i], NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(order_idx, ==, 5);
	for (i = 0; i < 5; i++)
		munit_assert_int(order_log[i], ==, sorted[i]);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [Tm7] cancel before fire */
static int cancel_fired;
static void cancel_cb(void *u) { (void)u; cancel_fired++; }

static MunitResult
test_cancel_before_fire(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_timer_t *t;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	cancel_fired = 0;
	munit_assert_int(xtc_timer_set(loop, 5 * XTC_NS_PER_MS,
	    cancel_cb, NULL, &t), ==, XTC_OK);
	munit_assert_int(xtc_timer_cancel(t), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(cancel_fired, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [Tm8] cancel after fire is a no-op */
static MunitResult
test_cancel_after_fire(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_timer_t *t;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_timer_set(loop, 1 * XTC_NS_PER_MS,
	    basic_cb, NULL, &t), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	/* Now t has fired; cancelling is a safe no-op. */
	munit_assert_int(xtc_timer_cancel(t), ==, XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [Tm9] many timers */
#define MANY 200
static int many_fired;
static int64_t many_last;
static int many_in_order;
static void many_cb(void *u) {
	int64_t now;
	int idx = *(int *)u;
	(void)idx;
	(void)__os_clock_mono(&now);
	if (many_fired > 0 && now < many_last) many_in_order = 0;
	many_last = now;
	many_fired++;
}

static MunitResult
test_many_timers(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int ids[MANY];
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	many_fired = 0; many_last = 0; many_in_order = 1;
	for (i = 0; i < MANY; i++) {
		ids[i] = i;
		/* Random-ish delays in [0, 20] ms */
		int delay_ms = (int)((unsigned)(i * 2654435761u) % 20);
		munit_assert_int(xtc_timer_set(loop,
		    (int64_t)delay_ms * XTC_NS_PER_MS,
		    many_cb, &ids[i], NULL), ==, XTC_OK);
	}
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(many_fired, ==, MANY);
	munit_assert_int(many_in_order, ==, 1);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* [Tm10] park_on_timer */
static int park_runs;
struct pt { int phase; };

static int park_task(xtc_task_t *self, void *u) {
	struct pt *c = u;
	park_runs++;
	if (c->phase == 0) {
		c->phase = 1;
		munit_assert_int(xtc_task_park_on_timer(self, 5 * XTC_NS_PER_MS),
		    ==, XTC_OK);
		return XTC_TASK_PENDING;
	}
	return XTC_TASK_DONE;
}

static MunitResult
test_park_on_timer(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	struct pt c = { 0 };
	int64_t before, after;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	park_runs = 0;
	munit_assert_int(__os_clock_mono(&before), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, park_task, &c, NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(__os_clock_mono(&after), ==, XTC_OK);
	munit_assert_int(park_runs, ==, 2);
	munit_assert_int64(after - before, >=, 5 * XTC_NS_PER_MS);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Tm11: a timer must fire even when the run queue NEVER empties.
 * A busy task that keeps returning XTC_TASK_RESCHED (the yield/spin
 * shape) used to starve the timer drain, because the loop only expired
 * timers once the run queue drained.  The scheduler now drains due
 * timers on the IO-fairness quantum under load too.
 *
 * The busy task stops ONLY when the timer fires -- there is no
 * self-draining escape (a spin cap that returns DONE would let the run
 * queue empty and the timer fire late, masking the bug).  A wall-clock
 * safety bound records failure + stops the loop if the timer is starved
 * far past its deadline, so the test FAILS (loudly) instead of hanging
 * forever when the fix is absent. */
static int busy_timer_fired;
static int busy_starved;             /* set if the timer was starved past the bound */
static int64_t busy_start_ns;
static void busy_timer_cb(void *u) { (void)u; busy_timer_fired = 1; }
static int busy_task(xtc_task_t *self, void *u) {
	xtc_loop_t *loop = u;   /* the loop, passed via user arg */
	int64_t now = 0;
	(void)self;
	if (busy_timer_fired)
		return XTC_TASK_DONE;              /* timer fired promptly -> stop */
	(void)__os_clock_mono(&now);
	/* The timer deadline is 5ms; if 2s of pure spinning has elapsed and
	 * it STILL has not fired, it is starved -- the bug.  Record it and
	 * stop the loop so the test fails cleanly rather than hangs. */
	if (now - busy_start_ns > 2LL * XTC_NS_PER_SEC) {
		busy_starved = 1;
		xtc_loop_stop(loop);
		return XTC_TASK_DONE;
	}
	return XTC_TASK_RESCHED;                  /* keep the run queue busy */
}

static MunitResult
test_timer_under_busy_runqueue(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	xtc_timer_t *t;
	int64_t before, after;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	busy_timer_fired = 0;
	busy_starved = 0;
	munit_assert_int(__os_clock_mono(&before), ==, XTC_OK);
	busy_start_ns = before;
	munit_assert_int(xtc_timer_set(loop, 5 * XTC_NS_PER_MS,
	    busy_timer_cb, NULL, &t), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, busy_task, loop, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(__os_clock_mono(&after), ==, XTC_OK);
	/* The timer fired despite the never-empty run queue, and was NOT
	 * starved to the 2s bound (before the fix it would spin the full 2s
	 * and set busy_starved). */
	munit_assert_int(busy_starved, ==, 0);
	munit_assert_int(busy_timer_fired, ==, 1);
	/* And it fired reasonably promptly -- well under the starvation
	 * bound (a loose 500ms ceiling; the deadline is 5ms). */
	munit_assert_int64(after - before, <, 500 * XTC_NS_PER_MS);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- Tm12: park timers are freed by loop_fini even when a timer slab
 * exists.
 *
 * xtc_timer_set allocates from the loop's timer slab; the park timers
 * behind xtc_task_park_on_timer come from __os_calloc.  Both sit on the
 * loop's all_timers list, and loop_fini used to free EVERY node with
 * xtc_slab_free once the slab existed -- so each calloc'd park timer was
 * pushed onto the slab's free list as a foreign pointer and lost when the
 * slab was destroyed.  Counted here through the allocator hook (no
 * sanitizer needed): every calloc/malloc the loop makes must be matched
 * by a free by the time xtc_loop_destroy returns.  Fails on the unfixed code
 * (one live allocation per park); passes with it. */
static long g_tm12_live;
static struct __os_alloc_hook g_tm12_saved;

static void *
tm12_malloc(size_t n)
{
	void *p = g_tm12_saved.malloc(n);
	if (p != NULL)
		xtc_atomic_fetch_add_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	return p;
}
static void *
tm12_calloc(size_t n, size_t sz)
{
	void *p = g_tm12_saved.calloc(n, sz);
	if (p != NULL)
		xtc_atomic_fetch_add_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	return p;
}
static void *
tm12_realloc(void *o, size_t sz)
{
	void *p = g_tm12_saved.realloc(o, sz);
	if (o == NULL && p != NULL)
		xtc_atomic_fetch_add_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	return p;
}
static void
tm12_free(void *p)
{
	if (p != NULL)
		xtc_atomic_fetch_sub_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	g_tm12_saved.free(p);
}
static void *
tm12_aligned(size_t a, size_t sz)
{
	void *p = g_tm12_saved.aligned(a, sz);
	if (p != NULL)
		xtc_atomic_fetch_add_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	return p;
}
static void
tm12_aligned_free(void *p)
{
	if (p != NULL)
		xtc_atomic_fetch_sub_long(&g_tm12_live, 1, xtc_mo_seq_cst);
	g_tm12_saved.aligned_free(p);
}

static void tm12_noop(void *u) { (void)u; }

#define TM12_PARKS 20

/* Parks on a 1us timer TM12_PARKS times (each park is a fresh calloc'd
 * node that stays on all_timers after it fires), then finishes. */
static int
tm12_task(xtc_task_t *self, void *u)
{
	int *n = u;
	if ((*n)++ < TM12_PARKS) {
		munit_assert_int(xtc_task_park_on_timer(self, 1000), ==, XTC_OK);
		return XTC_TASK_PENDING;
	}
	return XTC_TASK_DONE;
}

static MunitResult
test_park_timers_freed_with_slab(const MunitParameter p[], void *d)
{
	struct __os_alloc_hook h;
	xtc_loop_t *loop = NULL;
	long leaked;
	int parks = 0;
	(void)p; (void)d;

	munit_assert_int(__os_alloc_get_hook(&g_tm12_saved), ==, XTC_OK);
	h.malloc = tm12_malloc;   h.calloc = tm12_calloc;
	h.realloc = tm12_realloc; h.free = tm12_free;
	h.aligned = tm12_aligned; h.aligned_free = tm12_aligned_free;
	xtc_atomic_store_long(&g_tm12_live, 0, xtc_mo_seq_cst);
	munit_assert_int(__os_alloc_set_hook(&h), ==, XTC_OK);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	/* Creates the loop's timer slab -- the trigger.  1us, so the loop
	 * does not wait on it. */
	munit_assert_int(xtc_timer_set(loop, 1000, tm12_noop, NULL, NULL),
	    ==, XTC_OK);
	/* Park timers from __os_calloc, left on all_timers for loop_fini. */
	munit_assert_int(xtc_task_spawn(loop, tm12_task, &parks, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(parks, ==, TM12_PARKS + 1);   /* really parked */
	xtc_loop_destroy(loop);

	munit_assert_int(__os_alloc_set_hook(&g_tm12_saved), ==, XTC_OK);
	leaked = xtc_atomic_load_long(&g_tm12_live, xtc_mo_seq_cst);
	munit_logf(MUNIT_LOG_INFO, "live allocations after loop_fini: %ld",
	    leaked);
	munit_assert_long(leaked, ==, 0);
	return MUNIT_OK;
}


/* [Tm13] M6 (review155): a cancelled timer must leave the heap even when
 * an earlier-deadline live timer sits at the root.  v1.55.0 only dropped
 * cancelled entries when they reached the root, so one housekeeping timer
 * plus set/cancel churn (every timed recv woken by a message) grew the
 * heap without bound: TM13_N dead entries here.  Two paths: a cancel on
 * the loop's own thread (removed at once) and a cancel off the loop's
 * thread (marked; swept out before the heap would grow). */
#define TM13_N      100000
#define TM13_BOUND  1000
static xtc_loop_t *g_tm13_loop;
static int g_tm13_max;
static void tm13_noop(void *u) { (void)u; }

static void
tm13_churn(xtc_loop_t *loop)
{
	xtc_timer_t *root, *t;
	int i;
	g_tm13_max = 0;
	/* The live root: earlier than every churned timer. */
	munit_assert_int(xtc_timer_set(loop, 10 * XTC_NS_PER_SEC, tm13_noop,
	    NULL, &root), ==, XTC_OK);
	for (i = 0; i < TM13_N; i++) {
		munit_assert_int(xtc_timer_set(loop, 60 * XTC_NS_PER_SEC,
		    tm13_noop, NULL, &t), ==, XTC_OK);
		munit_assert_int(xtc_timer_cancel(t), ==, XTC_OK);
		if (loop->n_timers > g_tm13_max)
			g_tm13_max = loop->n_timers;
	}
	munit_logf(MUNIT_LOG_INFO, "%d set+cancel behind a live root: "
	    "max heap %d, final heap %d", TM13_N, g_tm13_max, loop->n_timers);
	munit_assert_int(g_tm13_max, <, TM13_BOUND);
	munit_assert_int(xtc_timer_cancel(root), ==, XTC_OK);
}

static int
tm13_task(xtc_task_t *self, void *u)
{
	(void)self; (void)u;
	tm13_churn(g_tm13_loop);   /* on the loop's thread */
	return XTC_TASK_DONE;
}

static MunitResult
test_cancel_removes_owner(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&g_tm13_loop), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(g_tm13_loop, tm13_task, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm13_loop), ==, XTC_OK);
	munit_assert_int(g_tm13_loop->n_timers, ==, 0);
	xtc_loop_destroy(g_tm13_loop);
	return MUNIT_OK;
}

static MunitResult
test_cancel_removes_offloop(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	tm13_churn(loop);          /* off the loop's thread (not running) */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);   /* nothing live */
	munit_assert_int(loop->n_timers, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* The review's reproducer shape (rt.c case E): one housekeeping proc that
 * sleeps in a loop keeps a live timer at the root, while a ping-pong pair
 * does xtc_recv with a 5 s timeout; every recv woken by a message cancels
 * its (refcounted) park timer.  v1.55.0 kept every one of them. */
#define TM13_ROUNDS 100000
static volatile int g_tm13_stop;
static xtc_pid_t g_tm13_ping, g_tm13_pong;
static void
tm13_ticker(void *a)
{
	(void)a;
	while (!g_tm13_stop)
		(void)xtc_proc_sleep(50 * XTC_NS_PER_MS);
}
static void
tm13_pong(void *a)
{
	void *m;
	size_t n;
	int done = 0, x = 0;
	(void)a;
	while (!done) {
		if (xtc_recv(&m, &n, 5 * XTC_NS_PER_SEC) != XTC_OK) return;
		done = *(int *)m;
		xtc_free(m);
		(void)xtc_send(g_tm13_ping, &x, sizeof x);
	}
}
static void
tm13_ping(void *a)
{
	void *m;
	size_t n;
	int i, d;
	(void)a;
	g_tm13_max = 0;
	for (i = 0; i < TM13_ROUNDS; i++) {
		d = (i == TM13_ROUNDS - 1);
		(void)xtc_send(g_tm13_pong, &d, sizeof d);
		if (xtc_recv(&m, &n, 5 * XTC_NS_PER_SEC) != XTC_OK) break;
		xtc_free(m);
		if (g_tm13_loop->n_timers > g_tm13_max)
			g_tm13_max = g_tm13_loop->n_timers;
	}
	g_tm13_stop = 1;
}

static MunitResult
test_cancel_removes_timed_recv(const MunitParameter p[], void *d)
{
	xtc_pid_t t;
	(void)p; (void)d;
	g_tm13_stop = 0;
	munit_assert_int(xtc_loop_create(&g_tm13_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm13_loop, tm13_ticker, NULL, NULL,
	    &t), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm13_loop, tm13_pong, NULL, NULL,
	    &g_tm13_pong), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm13_loop, tm13_ping, NULL, NULL,
	    &g_tm13_ping), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm13_loop), ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "%d timed-recv round trips behind a live "
	    "ticker: max heap %d", TM13_ROUNDS, g_tm13_max);
	munit_assert_int(g_tm13_max, <, TM13_BOUND);
	xtc_loop_destroy(g_tm13_loop);
	return MUNIT_OK;
}

/* [Tm14] M4 (review155): an xtc_timer_set timer must be reclaimable during
 * the run.  v1.55.0 kept every one on all_timers until xtc_loop_destroy
 * (+128 B per timer; rt.c case D: 1M timers, +125 MB), and every
 * xtc_future_with_timeout called xtc_timer_set.  Measured as the timers
 * still allocated from the loop's timer slab (white-box n_inuse) after
 * TM14_N have fired or been cancelled; a leak leaves all TM14_N. */
#define TM14_N      100000
#define TM14_BOUND  1000
static xtc_loop_t *g_tm14_loop;
static long g_tm14_fired;
static long g_tm14_inuse;
static void tm14_cb(void *u) { (void)u; g_tm14_fired++; }

static long
tm14_inuse(xtc_loop_t *loop)
{
	xtc_slab_stats_t st = XTC_SLAB_STATS_INIT;
	if (loop->timer_slab == NULL) return 0;
	munit_assert_int(xtc_slab_stat((const xtc_slab_t *)loop->timer_slab,
	    &st), ==, XTC_OK);
	return (long)st.n_inuse;
}

/* Set + release (fires later), set + cancel + release, and set with no
 * handle, TM14_N of each, sleeping so the fired ones are drained. */
static void
tm14_set_proc(void *a)
{
	xtc_timer_t *t;
	long i;
	(void)a;
	for (i = 0; i < TM14_N; i++) {
		munit_assert_int(xtc_timer_set(g_tm14_loop, 1000, tm14_cb, NULL,
		    &t), ==, XTC_OK);
		munit_assert_int(xtc_timer_detach(t), ==, XTC_OK);
		munit_assert_int(xtc_timer_set(g_tm14_loop, XTC_NS_PER_SEC,
		    tm14_cb, NULL, &t), ==, XTC_OK);
		munit_assert_int(xtc_timer_cancel(t), ==, XTC_OK);
		munit_assert_int(xtc_timer_detach(t), ==, XTC_OK);
		munit_assert_int(xtc_timer_set(g_tm14_loop, 1000, tm14_cb, NULL,
		    NULL), ==, XTC_OK);
		if (i % 1000 == 999)
			(void)xtc_proc_sleep(10 * 1000);
	}
	(void)xtc_proc_sleep(XTC_NS_PER_MS);
	g_tm14_inuse = tm14_inuse(g_tm14_loop);
}

static MunitResult
test_timer_set_reclaimed(const MunitParameter p[], void *d)
{
	xtc_pid_t pid;
	(void)p; (void)d;
	g_tm14_fired = 0;
	munit_assert_int(xtc_loop_create(&g_tm14_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm14_loop, tm14_set_proc, NULL,
	    NULL, &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm14_loop), ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "%d x3 xtc_timer_set: fired %ld, still "
	    "allocated %ld", TM14_N, g_tm14_fired, g_tm14_inuse);
	munit_assert_long(g_tm14_fired, ==, 2L * TM14_N);
	munit_assert_long(g_tm14_inuse, <, TM14_BOUND);
	xtc_loop_destroy(g_tm14_loop);
	return MUNIT_OK;
}

/* xtc_future_with_timeout, both outcomes: the source wins (set before the
 * timeout) and the timeout wins.  Each must reclaim its timer. */
static void
tm14_future_proc(void *a)
{
	xtc_promise_t *prom;
	xtc_future_t *fut, *tf;
	intptr_t out;
	long i;
	int rc;
	(void)a;
	for (i = 0; i < TM14_N; i++) {
		munit_assert_int(xtc_future_create(&prom, &fut), ==, XTC_OK);
		munit_assert_int(xtc_future_with_timeout(fut, XTC_NS_PER_SEC,
		    &tf), ==, XTC_OK);
		munit_assert_int(xtc_promise_set(prom, (intptr_t)i, XTC_OK),
		    ==, XTC_OK);
		munit_assert_int(xtc_future_await(tf, &out), ==, XTC_OK);
		munit_assert_long((long)out, ==, i);
		if (i % 100 == 0) {
			/* The timeout wins: a 1us timeout on a never-set
			 * source. */
			munit_assert_int(xtc_future_create(&prom, &fut), ==,
			    XTC_OK);
			munit_assert_int(xtc_future_with_timeout(fut, 1000,
			    &tf), ==, XTC_OK);
			rc = xtc_future_await(tf, &out);
			munit_assert_int(rc, ==, XTC_E_AGAIN);
			xtc_promise_destroy(prom);
		}
	}
	(void)xtc_proc_sleep(XTC_NS_PER_MS);
	g_tm14_inuse = tm14_inuse(g_tm14_loop);
}

static MunitResult
test_future_timeout_reclaimed(const MunitParameter p[], void *d)
{
	xtc_pid_t pid;
	(void)p; (void)d;
	munit_assert_int(xtc_loop_create(&g_tm14_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm14_loop, tm14_future_proc, NULL,
	    NULL, &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm14_loop), ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "%d xtc_future_with_timeout: timers still "
	    "allocated %ld", TM14_N, g_tm14_inuse);
	munit_assert_long(g_tm14_inuse, <, TM14_BOUND);
	xtc_loop_destroy(g_tm14_loop);
	return MUNIT_OK;
}

/* [Tm15] The heap array holds {deadline, node} slots: after churn (arms
 * with many equal deadlines, owner-thread cancels from the middle, fires)
 * every slot's key must equal its node's deadline, every node's heap_idx
 * must name its slot, and every parent must be <= its children.  A stale
 * slot key would fire a timer at the wrong time; a wrong heap_idx would
 * make a cancel remove the wrong node. */
#define TM15_N 4096
static xtc_loop_t *g_tm15_loop;
static xtc_timer_t *g_tm15_h[TM15_N];
static int g_tm15_fired;
static void tm15_cb(void *u) { (void)u; g_tm15_fired++; }

static void
tm15_check(xtc_loop_t *loop)
{
	int i;
	for (i = 0; i < loop->n_timers; i++) {
		munit_assert_int(loop->timers[i].t->heap_idx, ==, i);
		munit_assert_int64(loop->timers[i].deadline_ns, ==,
		    loop->timers[i].t->deadline_ns);
		if (i > 0)
			munit_assert_int64(loop->timers[(i - 1) / 2].deadline_ns,
			    <=, loop->timers[i].deadline_ns);
	}
}

static void
tm15_proc(void *a)
{
	int i, live = 0;
	(void)a;
	/* 64 distinct delays, so most deadlines tie with others; the first
	 * 256 are due almost at once. */
	for (i = 0; i < TM15_N; i++) {
		int64_t d = i < 256 ? 1000 :
		    XTC_NS_PER_SEC + (int64_t)((i * 7919) % 64) * XTC_NS_PER_MS;
		munit_assert_int(xtc_timer_set(g_tm15_loop, d, tm15_cb, NULL,
		    &g_tm15_h[i]), ==, XTC_OK);
	}
	tm15_check(g_tm15_loop);
	for (i = 256; i < TM15_N; i += 3)
		munit_assert_int(xtc_timer_cancel(g_tm15_h[i]), ==, XTC_OK);
	tm15_check(g_tm15_loop);
	(void)xtc_proc_sleep(XTC_NS_PER_MS);   /* the first 256 fire */
	munit_assert_int(g_tm15_fired, ==, 256);
	tm15_check(g_tm15_loop);
	for (i = 256; i < TM15_N; i++)
		if ((i - 256) % 3 != 0)
			live++;
	munit_assert_int(g_tm15_loop->n_timers, ==, live);
	for (i = 0; i < TM15_N; i++) {
		munit_assert_int(xtc_timer_cancel(g_tm15_h[i]), ==, XTC_OK);
		if (i % 512 == 0)
			tm15_check(g_tm15_loop);
		munit_assert_int(xtc_timer_detach(g_tm15_h[i]), ==, XTC_OK);
	}
	munit_assert_int(g_tm15_loop->n_timers, ==, 0);
}

static MunitResult
test_heap_slots_consistent(const MunitParameter p[], void *d)
{
	xtc_pid_t pid;
	(void)p; (void)d;
	g_tm15_fired = 0;
	munit_assert_int(xtc_loop_create(&g_tm15_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm15_loop, tm15_proc, NULL, NULL,
	    &pid), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm15_loop), ==, XTC_OK);
	munit_assert_int(g_tm15_fired, ==, 256);
	xtc_loop_destroy(g_tm15_loop);
	return MUNIT_OK;
}

/* ---- Tm16: a fired park timer clears only its own park slot.
 *
 * A migratable fiber F parks with timer A on loop L1.  A falls due and
 * L1's drain claims it (FIRED).  Before the drain reaches F's park_timer
 * slot, F -- woken and stolen by L2 -- cancels A (too late, it fired),
 * drops A's slot reference and re-arms B on L2.  The drain used to
 * exchange the slot to NULL unconditionally, so it took B's slot
 * reference: B was left in L2's heap with no slot owner (never cancelled,
 * a spurious wake later), and L1 read B's refcount with nothing ordering
 * it after B's calloc on L2's thread (TSan, timer.c refs load, m5 Blk4
 * 14/40 under load).
 *
 * The interleaving is made deterministic on one loop: A's callback runs
 * inside the drain after the claim and before the slot is touched (a park
 * timer has no callback in the library; the test adds one), and does
 * what F does on L2.  After the drain, B must still be F's, with both its
 * references.  Fails on the unconditional exchange (slot NULL, refs 1). */
static xtc_timer_t *g_tm16_b;
static xtc_timer_t *g_tm16_slot;
static int g_tm16_refs;

static void
tm16_rearm(void *u)
{
	xtc_task_t *self = u;
	__xtc_task_cancel_park_timer(self);
	munit_assert_int(xtc_task_park_on_timer(self, XTC_NS_PER_MS), ==,
	    XTC_OK);
	g_tm16_b = xtc_atomic_load_ptr(&self->park_timer, xtc_mo_seq_cst);
}

static int
tm16_task(xtc_task_t *self, void *u)
{
	int *phase = u;
	xtc_timer_t *a;
	if ((*phase)++ == 0) {
		munit_assert_int(xtc_task_park_on_timer(self, 1000), ==,
		    XTC_OK);
		a = xtc_atomic_load_ptr(&self->park_timer, xtc_mo_seq_cst);
		a->cb = tm16_rearm;
		a->user = self;
		return XTC_TASK_PENDING;
	}
	/* Woken by A's fire. */
	g_tm16_slot = xtc_atomic_load_ptr(&self->park_timer, xtc_mo_seq_cst);
	if (g_tm16_slot != NULL)
		g_tm16_refs =
		    xtc_atomic_load_i32(&g_tm16_slot->refs, xtc_mo_seq_cst);
	__xtc_task_cancel_park_timer(self);
	return XTC_TASK_DONE;
}

static MunitResult
test_fire_clears_own_slot(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int phase = 0;
	(void)p; (void)d;
	g_tm16_b = g_tm16_slot = NULL;
	g_tm16_refs = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_task_spawn(loop, tm16_task, &phase, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(phase, ==, 2);
	munit_assert_ptr_not_null(g_tm16_b);
	munit_assert_ptr_equal(g_tm16_slot, g_tm16_b);
	munit_assert_int(g_tm16_refs, ==, 2);   /* heap + slot */
	munit_assert_int(loop->n_timers, ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * [Tm17_held_handles_counted] An xtc_timer_set handle the caller never
 * detaches holds its timer's slab block until xtc_loop_destroy.  That is
 * the documented contract, not a bug, but it is invisible: nothing in a
 * clean run says a handle was left behind.  The loop now counts them,
 * reports a non-zero count from xtc_loop_destroy at debug level, and
 * publishes the live count as xtc_loop_info's timers_held.
 *
 * The body runs inside a proc, because xtc_inspect_loops enumerates the
 * loops the proc table knows and a loop with no proc on it is not one of
 * them.  It sets TM17_N timers keeping every handle and asserts the
 * count is exactly TM17_N through that public surface, then detaches
 * half and asserts it falls to exactly the other half, so the test pins
 * the number rather than merely "non-zero".  It then detaches one of
 * those handles a SECOND time: the count must not move, because a count
 * driven negative would silence the report for a loop that really is
 * leaking.  The remaining handles are
 * left un-detached on purpose: destroying the loop with them outstanding
 * is the case the report exists for, and it must stay leak-free (ASan
 * runs this suite).
 */
#define TM17_N 7
static int g_tm17_seen;
static int g_tm17_loop_id;
static int g_tm17_ran;
static xtc_loop_t *g_tm17_loop;

static void
tm17_cb(void *user)
{
	(void)user;
}

static int
tm17_visit(const xtc_loop_info_t *info, void *user)
{
	(void)user;
	if (info->loop_id != g_tm17_loop_id)
		return 0;
	if (XTC_FIELD_OK(info, timers_held))
		g_tm17_seen = info->timers_held;
	return 1;
}

static int
tm17_held(void)
{
	g_tm17_seen = -1;
	munit_assert_int(xtc_inspect_loops(tm17_visit, NULL), >, 0);
	return g_tm17_seen;
}

static void
tm17_proc(void *a)
{
	static xtc_timer_t *h[TM17_N];
	int i;
	(void)a;

	g_tm17_loop_id = (int)g_tm17_loop->id;
	munit_assert_int(tm17_held(), ==, 0);

	/* Far-future deadlines: none fires during the test, so the count
	 * reflects the handles alone. */
	for (i = 0; i < TM17_N; i++)
		munit_assert_int(xtc_timer_set(g_tm17_loop,
		    60 * XTC_NS_PER_SEC, tm17_cb, NULL, &h[i]), ==, XTC_OK);
	munit_assert_int(tm17_held(), ==, TM17_N);

	/* A timer set with no out_timer is not counted: nobody holds it.
	 * Zero delay so it fires at once rather than holding the loop. */
	munit_assert_int(xtc_timer_set(g_tm17_loop, 0, tm17_cb, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(tm17_held(), ==, TM17_N);

	/* Cancel every timer before returning, so the loop is not waiting on
	 * a 60 s deadline; cancelling does NOT release the handle, which is
	 * the point -- the count must still be the handles held. */
	for (i = 0; i < TM17_N; i++)
		(void)xtc_timer_cancel(h[i]);
	for (i = 0; i < TM17_N / 2; i++)
		munit_assert_int(xtc_timer_detach(h[i]), ==, XTC_OK);
	munit_assert_int(tm17_held(), ==, TM17_N - TM17_N / 2);

	/* A second detach of a handle already detached releases nothing, so
	 * it must not move the count either.  It reports XTC_E_INVAL: the
	 * handle is spent, which is the same answer a NULL or a park timer
	 * gets. */
	munit_assert_int(xtc_timer_detach(h[0]), ==, XTC_E_INVAL);
	munit_assert_int(tm17_held(), ==, TM17_N - TM17_N / 2);
	g_tm17_ran = 1;
}

static MunitResult
test_held_handles_counted(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	g_tm17_ran = 0;
	munit_assert_int(xtc_loop_create(&g_tm17_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_tm17_loop, tm17_proc, NULL, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(g_tm17_loop), ==, XTC_OK);
	munit_assert_int(g_tm17_ran, ==, 1);
	/* Destroy with the undetached handles outstanding -- the case the
	 * report is for.  It must stay leak-free: those blocks go with the
	 * timer slab, and ASan runs this suite. */
	xtc_loop_destroy(g_tm17_loop);
	g_tm17_loop = NULL;
	return MUNIT_OK;
}

/* Tm18: a plain task woken early from a park, by xtc_waker_wake, and then
 * finished must take its park with it.  Its struct is recycled at DONE,
 * and the next xtc_task_spawn gets it; the old park still named it, so the
 * timer's deadline (or the fd's readiness) woke the NEW task, and the loop
 * did not return until the old deadline.  A finishes, B gets A's struct
 * and parks on a long timer that the test never lets fire; the old timer
 * (20 ms) and the old pipe (written at once) must not wake B. */
#define TM18_OLD_NS  (20 * XTC_NS_PER_MS)
#define TM18_B_NS    (60 * XTC_NS_PER_SEC)
static xtc_waker_t g_tm18_aw, g_tm18_bw;
static int g_tm18_fd[2];
static int g_tm18_a, g_tm18_b;
static xtc_task_t *g_tm18_ta, *g_tm18_tb;

static int
tm18_a(xtc_task_t *self, void *u)
{
	int on_fd = *(int *)u;

	if (g_tm18_a++ > 0)
		return XTC_TASK_DONE;
	munit_assert_int(xtc_task_waker(self, &g_tm18_aw), ==, XTC_OK);
	if (on_fd)
		munit_assert_int(xtc_task_park_on_fd(self, g_tm18_fd[0],
		    XTC_IO_READABLE), ==, XTC_OK);
	else
		munit_assert_int(xtc_task_park_on_timer(self, TM18_OLD_NS), ==,
		    XTC_OK);
	return XTC_TASK_PENDING;
}

static int
tm18_b(xtc_task_t *self, void *u)
{
	(void)u;
	if (g_tm18_b++ > 0)
		return XTC_TASK_DONE;
	munit_assert_int(xtc_task_waker(self, &g_tm18_bw), ==, XTC_OK);
	munit_assert_int(xtc_task_park_on_timer(self, TM18_B_NS), ==, XTC_OK);
	return XTC_TASK_PENDING;
}

static int
tm18_driver(xtc_task_t *self, void *u)
{
	static int step;
	xtc_loop_t *loop = u;
	(void)self;
	switch (step++) {
	case 0:
		munit_assert_int(xtc_waker_wake(&g_tm18_aw), ==, XTC_OK);
		return XTC_TASK_RESCHED;
	case 1:
		munit_assert_int(g_tm18_a, ==, 2);       /* A is DONE */
		munit_assert_int(xtc_task_spawn(loop, tm18_b, NULL,
		    &g_tm18_tb), ==, XTC_OK);
		munit_assert_ptr_equal(g_tm18_tb, g_tm18_ta); /* the reuse */
		munit_assert_int(xtc_test_pipe_write(g_tm18_fd[1], "x", 1), ==, 1);
		return XTC_TASK_RESCHED;
	case 2:
		/* Sleep past A's old deadline, so a stale timer is due. */
		munit_assert_int(xtc_task_park_on_timer(self, 2 * TM18_OLD_NS),
		    ==, XTC_OK);
		return XTC_TASK_PENDING;
	default:
		/* B ran once (its park) and nothing woke it since. */
		munit_assert_int(g_tm18_b, ==, 1);
		munit_assert_int(xtc_waker_wake(&g_tm18_bw), ==, XTC_OK);
		step = 0;
		return XTC_TASK_DONE;
	}
}

static MunitResult
test_done_drops_park(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;
	int on_fd;
	(void)p; (void)d;
	for (on_fd = 0; on_fd <= 1; on_fd++) {
		g_tm18_a = g_tm18_b = 0;
		munit_assert_int(xtc_test_make_pipe(&g_tm18_fd[0], &g_tm18_fd[1]),
		    ==, 0);
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		munit_assert_int(xtc_task_spawn(loop, tm18_a, &on_fd,
		    &g_tm18_ta), ==, XTC_OK);
		munit_assert_int(xtc_task_spawn(loop, tm18_driver, loop, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		munit_assert_int(g_tm18_b, ==, 2);
		xtc_loop_destroy(loop);
		xtc_test_close_pipe(g_tm18_fd[0], g_tm18_fd[1]);
	}
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/Tm5_basic",            test_timer_basic,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm6_order",            test_order,              NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm7_cancel_before",    test_cancel_before_fire, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm8_cancel_after",     test_cancel_after_fire,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm9_many",             test_many_timers,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm10_park_on_timer",   test_park_on_timer,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm11_timer_under_busy_runqueue", test_timer_under_busy_runqueue, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm12_park_timers_freed_with_slab", test_park_timers_freed_with_slab, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm13_cancel_removes_owner",  test_cancel_removes_owner,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm13_cancel_removes_offloop", test_cancel_removes_offloop, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm13_cancel_removes_timed_recv", test_cancel_removes_timed_recv, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm14_timer_set_reclaimed",   test_timer_set_reclaimed,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm14_future_timeout_reclaimed", test_future_timeout_reclaimed, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm15_heap_slots_consistent", test_heap_slots_consistent, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm16_fire_clears_own_slot", test_fire_clears_own_slot, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm17_held_handles_counted", test_held_handles_counted, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/Tm18_done_drops_park", test_done_drops_park, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m3/timer", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
