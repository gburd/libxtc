/* Bounded batching contract tests. No timing oracle or per-request allocation.
 */
#include "xtc_int.h"
#include "xtc_batch.h"
#include "xtc_proc.h"
#include "xtc_exec.h"
#include "xtc_accel.h"
#include "xtc_inspect.h"
#include "xtc_preempt.h"
#include "xtc_preempt_involuntary.h"
#include "preempt_int.h"
#include "xtc_async.h"
#include "xtc_blocking.h"
#include "xtc_future.h"
#include "xtc_inject.h"
#include "xtc_runtime.h"
#include "loop_int.h"
#include "proc_int.h" /* XTC_HAVE_PROC_KILL_WAKE */
#include <assert.h>
#include <inttypes.h>
#include <sched.h>
#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
/* The FENCE-kind tests stand an eventfd in for a device's completion
 * fence; eventfd exists on the three platforms that build accel support
 * (Linux, FreeBSD, illumos). */
#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun)
#include <sys/eventfd.h>
#define HAVE_FENCE_EVENTFD 1
#endif

#ifdef XTC_ENABLE_SCHED_POLICY
struct request {
	int left, calls, outcome, completions, block;
};
struct context {
	xtc_loop_t *loop;
	xtc_batch_t *batch;
	struct request a, b, c;
	uint64_t ha, hb, hc, last_done;
	int mode, calls, vector2, peer, in_callback, hook_entered, hook_done;
	volatile int preempt_peer;
	xtc_pid_t driver;
};

static void
parking_hook(void *arg)
{
	struct context *c = arg;
	c->hook_entered = 1;
	xtc_yield();
	c->hook_done = 1;
}

XTC_PREEMPTIBLE static int
step(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
     void *arg)
{
	struct context *c = arg;
	xtc_batch_stats_t stats = { .size = sizeof(stats), .version = 1 };
	uint64_t h;
	size_t i;
	uint64_t k;
	volatile uint64_t acc = 0;
	assert(__xtc_unsafe_depth() == 0);
	c->calls++;
	c->driver = xtc_self();
	if (c->mode == 9) {
		assert(xtc_proc_at_exit(parking_hook, c) == XTC_OK);
		assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL)
		       == XTC_E_DEADLK);
	}
	if (c->mode == 10) {
		(void)xtc_exit_self(1);
		assert(0);
	}
	if (c->mode == 11) {
		results[0].state = XTC_BATCH_ERROR;
		results[0].error = 123; /* not an existing error */
		return XTC_OK;
	}
	if (n == 2)
		c->vector2++;
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_E_DEADLK);
	assert(xtc_batch_submit(c->batch, NULL, 1, &h) == XTC_E_DEADLK);
	assert(xtc_batch_get_stats(c->batch, &stats) == XTC_OK);
	if (c->mode == 14) {
		c->in_callback = 1;
		for (k = 0; k < 400000000 && !c->preempt_peer; k++)
			acc += (k ^ (k << 1)) + (acc >> 3);
		assert(c->preempt_peer);
		c->in_callback = 0;
	}
	if (c->mode == 4)
		return XTC_E_IO;
	if (c->mode == 5)
		return XTC_OK; /* UNSET must fail, never retry. */
	if (c->mode == 6 && c->calls == 1) {
		c->in_callback = 1;
		xtc_yield();
		assert(c->peer);
		c->in_callback = 0;
	}
	for (i = 0; i < n; i++) {
		if (i != 0)
			assert(items[i - 1].handle < items[i].handle);
		struct request *r = items[i].request;
		r->calls++;
		results[i].state =
		    r->block ?
		        XTC_BATCH_BLOCKED :
		        (--r->left == 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE);
	}
	return XTC_OK;
}

static void
complete(uint64_t handle, void *request, int outcome, void *arg)
{
	struct context *c = arg;
	struct request *r = request;
	assert(__xtc_unsafe_depth() == 0);
	assert(handle != 0);
	assert(xtc_batch_destroy(c->batch) == XTC_E_DEADLK);
	r->completions++;
	assert(c->mode == 20 || r->completions == 1);
	r->outcome = outcome;
	c->last_done = handle;
	if (c->mode == 12) {
		(void)xtc_exit_self(1);
		assert(0);
	}
	/* Continuous refill must finish the late short member before A. */
	if (c->mode == 1 && r == &c->c)
		assert(c->a.completions == 0);
}

static xtc_batch_opts_t
options(struct context *c)
{
	xtc_batch_opts_t o = { .size = sizeof(o),
		               .version = 1,
		               .capacity = 4,
		               .max_active = 2,
		               .resource_capacity = 5,
		               .step = step,
		               .complete = complete,
		               .user = c };
	return o;
}

static void
peer(void *arg)
{
	struct context *c = arg;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	uint64_t h;
	if (c->mode == 6 || c->mode == 14) {
		assert(c->in_callback);
		assert(xtc_batch_cancel(c->batch, c->ha) == XTC_E_DEADLK);
		assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL)
		       == XTC_E_DEADLK);
		assert(xtc_batch_destroy(c->batch) == XTC_E_DEADLK);
		c->peer = 1;
		c->preempt_peer = 1;
		xtc_yield();
	}
	if (c->mode == 1 || c->mode == 13) {
		assert((c->mode == 1 ? c->b.completions : c->a.completions)
		       == 1);
		assert(xtc_batch_submit(c->batch, &c->c, 2, &c->hc) == XTC_OK);
		assert(xtc_batch_cancel(c->batch, c->mode == 1 ? c->hb : c->ha)
		       == XTC_E_INVAL);
		assert(c->hc > c->hb);
	}
	if (c->mode == 2) {
		assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
		assert(s.queued == 2 && s.blocked == 1
		       && s.reserved_units == 3);
		assert(c->b.calls == 0 && c->c.calls == 0); /* no FCFS bypass */
		assert(xtc_batch_resume(c->batch, c->hb) == XTC_E_INVAL);
		c->a.block = 0;
		assert(xtc_batch_resume(c->batch, c->ha) == XTC_OK);
		assert(xtc_batch_resume(c->batch, c->ha) == XTC_OK);
	}
	if (c->mode == 3) {
		assert(c->a.calls == 1);
		assert(xtc_batch_cancel(c->batch, c->ha) == XTC_OK);
	}
	if (c->mode == 7) { /* first submission after empty driver parked */
		assert(xtc_batch_submit(c->batch, &c->a, 1, &h) == XTC_OK);
	}
	assert(xtc_batch_shutdown(c->batch, c->mode == 8 ? XTC_BATCH_CANCEL :
	                                                XTC_BATCH_DRAIN)
	       == XTC_OK);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
	if (c->mode == 10 || c->mode == 12)
		return; /* unexpected driver exit already completed cleanup */
	assert(xtc_batch_destroy(c->batch) == XTC_E_AGAIN);
	if (c->mode == 9) {
		while (!c->hook_entered)
			xtc_yield();
		assert(!c->hook_done);
		assert(xtc_batch_destroy(c->batch) == XTC_E_AGAIN);
	}
}

static void
scenario(int mode)
{
	struct context c = { 0 };
	xtc_batch_opts_t o;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	xtc_pid_t pid;
	uint64_t h = 99;
	c.mode = mode;
	c.a.left = mode == 1 ? 4 : 1;
	c.b.left = mode == 13 ? 4 : 1;
	c.c.left = 1;
	c.a.block = mode == 2 || mode == 3 || mode == 8;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	o.version = 2;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_E_VERSION);
	o.version = 1;
	o.max_active = 0;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_E_INVAL);
	o.max_active = 2;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.a, 6, &h) == XTC_E_RANGE
	       && h == 99);
	assert(xtc_batch_submit(c.batch, &c.a, 1, NULL) == XTC_E_INVAL);
	if (mode != 7)
		assert(xtc_batch_submit(c.batch, &c.a, 3, &c.ha) == XTC_OK);
	if (mode == 1 || mode == 2 || mode == 13) {
		assert(xtc_batch_submit(c.batch, &c.b, mode == 2 ? 3 : 2, &c.hb)
		       == XTC_OK);
		if (mode == 2)
			assert(xtc_batch_submit(c.batch, &c.c, 2, &c.hc)
			       == XTC_OK);
	}
	assert(xtc_batch_destroy(c.batch) == XTC_E_AGAIN);
	assert(xtc_proc_spawn(c.loop, peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.a.completions == 1);
	assert(c.a.outcome
	       == (mode == 4                             ? XTC_E_IO :
	           mode == 5 || mode == 10 || mode == 11 ? XTC_E_INTERNAL :
	           mode == 3 || mode == 8                ? XTC_E_ABORTED :
	                                                   XTC_OK));
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.queued == 0 && s.ready == 0 && s.blocked == 0
	       && s.reserved_units == 0);
	if (mode == 1)
		assert(c.vector2 >= 2 && c.c.completions == 1);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}
/* These detect missing size/version checks, wrong-loop permission and treating
 * close/stop as reaping. All cleanup is completed before loop finalization. */
static void
lifecycle(void)
{
	struct context c = { 0 };
	xtc_loop_t *other;
	xtc_batch_t *unused = NULL;
	xtc_batch_opts_t o;
	xtc_batch_stats_t stats = { .size = sizeof(stats), .version = 2 };
	uint64_t h[5];
	int i;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	assert(xtc_loop_create(&other) == XTC_OK);
	o = options(&c);
	c.mode = 20;
	assert(xtc_exec_class_create(other, 100, 0, &o.sched_class) == XTC_OK);
	assert(xtc_batch_create(c.loop, &o, &unused) == XTC_E_INVAL);
	assert(xtc_exec_class_create(c.loop, 100, 0, &o.sched_class) == XTC_OK);
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_create(c.loop, &o, &unused) == XTC_E_INVAL);
	assert(xtc_batch_get_stats(c.batch, &stats) == XTC_E_VERSION);
	stats.version = 1;
	stats.size--;
	assert(xtc_batch_get_stats(c.batch, &stats) == XTC_E_INVAL);
	__xtc_current_loop = other;
	assert(xtc_batch_submit(c.batch, &c.a, 1, &h[0]) == XTC_E_INVAL);
	assert(xtc_batch_destroy(c.batch) == XTC_E_INVAL);
	__xtc_current_loop = NULL;
	for (i = 0; i < 4; i++) {
		assert(xtc_batch_submit(c.batch, &c.a, 1, &h[i]) == XTC_OK);
		assert(xtc_batch_cancel(c.batch, h[i]) == XTC_OK);
	}
	assert(xtc_batch_submit(c.batch, &c.a, 1, &h[4]) == XTC_E_AGAIN);
	/* Distinct requests for the exactly-once callback assertion. */
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_E_AGAIN);
	/* Complete tracks per request, so this fixture uses another callback.
	 */
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.a.calls == 0 && c.a.completions == 4);
	/* After a run, only code on the loop may create (rt_tests below). */
	assert(xtc_batch_create(c.loop, &o, &unused) == XTC_E_AGAIN);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	xtc_loop_destroy(other);
	c = (struct context) { 0 };
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_E_AGAIN);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}

static void
independent_loop_teardown(void)
{
	struct context a = {0}, b = {0};
	xtc_batch_opts_t o;

	assert(xtc_loop_create(&a.loop) == XTC_OK);
	assert(xtc_loop_create(&b.loop) == XTC_OK);
	o = options(&a);
	assert(xtc_batch_create(a.loop, &o, &a.batch) == XTC_OK);
	o = options(&b);
	assert(xtc_batch_create(b.loop, &o, &b.batch) == XTC_OK);
	assert(xtc_batch_shutdown(a.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_loop_run(a.loop) == XTC_OK);
	/* Equal PID values on standalone loops must not join another driver. */
	assert(xtc_batch_destroy(a.batch) == XTC_OK);
	assert(xtc_batch_destroy(b.batch) == XTC_E_AGAIN);
	assert(xtc_batch_shutdown(b.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_loop_run(b.loop) == XTC_OK);
	assert(xtc_batch_destroy(b.batch) == XTC_OK);
	xtc_loop_destroy(a.loop);
	xtc_loop_destroy(b.loop);
}

#ifndef __has_feature
#define __has_feature(x) 0
#endif
static void
involuntary_callback(void)
{
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)            \
    && !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
	extern int __xtc_coro_preempt_effective(void);
	if (__xtc_coro_preempt_effective() && xtc_preempt_supported()) {
		xtc_runtime_set_preempt_involuntary(1);
		assert(xtc_preempt_arm(1000000) == XTC_OK);
		scenario(14);
		assert(xtc_preempt_disarm() == XTC_OK);
		xtc_runtime_set_preempt_involuntary(0);
	} else
		puts("batch: involuntary callback test skipped (substrate)");
#else
	puts("batch: involuntary callback test skipped (sanitizer)");
#endif
}

static void
stop_peer(void *arg)
{
	struct context *c = arg;
	assert(xtc_loop_stop(c->loop) == XTC_OK);
}
static void
close_peer(void *arg)
{
	struct context *c = arg;
	assert(xtc_batch_destroy(c->batch) == XTC_E_AGAIN);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}
static void
stop_is_not_drain(void)
{
	struct context c = { 0 };
	xtc_batch_opts_t o;
	xtc_pid_t pid;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_proc_spawn(c.loop, stop_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_E_AGAIN);
	assert(xtc_proc_spawn(c.loop, close_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}

static void
kill_peer(void *arg)
{
	struct context *c = arg;
	int i;
	/* The first vector blocked, and two driver turns consume the stored
	 * submission signal then park on the indefinite notify waiter. */
	for (i = 0; i < 4; i++)
		xtc_yield();
	assert(c->a.calls == 1 && c->a.completions == 0);
	assert(xtc_exit_pid(c->driver, 1) == XTC_OK);
	for (i = 0; i < 4; i++)
		xtc_yield();
	assert(c->a.completions == 0); /* kill alone does not wake notify */
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}
static void
masked_wait_kill(void)
{
	struct context c = { 0 };
	xtc_batch_opts_t o;
	xtc_pid_t pid;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	c.a.block = 1;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.a, 1, &c.ha) == XTC_OK);
	assert(xtc_proc_spawn(c.loop, kill_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.a.completions == 1 && c.a.outcome == XTC_E_ABORTED);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}

extern void __xtc_batch_set_last_handle(xtc_batch_t *, uint64_t);

/* The last identity is UINT64_MAX; exhaustion never wraps onto a live one. */
static void
exhaust_peer(void *arg)
{
	struct context *c = arg;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	uint64_t h = 99;
	while (c->a.completions == 0)
		xtc_yield();
	/* Open group, free slots, retired last handle: still exhausted. */
	assert(xtc_batch_submit(c->batch, &c->b, 1, &h) == XTC_E_RANGE
	       && h == 99);
	assert(xtc_batch_cancel(c->batch, UINT64_MAX) == XTC_E_INVAL);
	assert(xtc_batch_cancel(c->batch, 1) == XTC_E_INVAL);
	assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
	assert(s.completed == 1 && s.rejections == 2 && s.queued == 0);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
handle_exhaustion(void)
{
	struct context c = { 0 };
	xtc_batch_opts_t o;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	xtc_pid_t pid;
	uint64_t h = 99;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	c.a.left = 1;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	__xtc_batch_set_last_handle(c.batch, UINT64_MAX - 1);
	assert(xtc_batch_submit(c.batch, &c.a, 1, &c.ha) == XTC_OK
	       && c.ha == UINT64_MAX);
	assert(xtc_batch_submit(c.batch, &c.b, 1, &h) == XTC_E_RANGE
	       && h == 99);
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.rejections == 1 && s.queued == 1); /* no slot taken */
	assert(xtc_batch_cancel(c.batch, 1) == XTC_E_INVAL); /* no alias */
	assert(xtc_proc_spawn(c.loop, exhaust_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.a.completions == 1 && c.a.outcome == XTC_OK
	       && c.last_done == UINT64_MAX);
	assert(c.b.calls == 0 && c.b.completions == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}

/* resource_capacity == UINT64_MAX: a sum that would wrap is a refusal, and
 * the refused head blocks a younger member that would fit (strict FCFS). */
static int
charge_step(const xtc_batch_item_t *items, xtc_batch_result_t *results,
            size_t n, void *arg)
{
	struct context *c = arg;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	size_t i;
	assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
	switch (c->calls++) {
	case 0:
		assert(n == 1 && items[0].handle == c->ha);
		assert(s.reserved_units == UINT64_MAX - 1 && s.queued == 3);
		break;
	case 1:
		assert(n == 2 && items[0].handle == c->hb
		       && items[1].handle == c->hc);
		assert(s.reserved_units == 3 && s.queued == 1);
		break;
	default:
		assert(n == 1 && items[0].handle > c->hc);
		assert(s.reserved_units == UINT64_MAX && s.queued == 0);
	}
	for (i = 0; i < n; i++)
		results[i].state = XTC_BATCH_DONE;
	return XTC_OK;
}

static void
charge_limits(void)
{
	struct context c = { 0 };
	struct request d = { 0 };
	xtc_batch_opts_t o;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = 1 };
	uint64_t h;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	o.max_active = 3;
	o.resource_capacity = UINT64_MAX;
	o.step = charge_step;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.a, UINT64_MAX - 1, &c.ha)
	       == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.b, 2, &c.hb) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.c, 1, &c.hc) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &d, UINT64_MAX, &h) == XTC_OK);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.calls == 3 && c.a.completions == 1 && c.b.completions == 1
	       && c.c.completions == 1 && d.completions == 1);
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.reserved_units == 0 && s.completed == 4 && s.rejections == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
}

static struct __os_alloc_hook saved_hook;
static size_t alloc_attempt, fail_at, alloc_live, alloc_cap;
static int alloc_deny;

static int
alloc_fail(void)
{
	alloc_attempt++;
	return alloc_deny || (fail_at != 0 && alloc_attempt == fail_at);
}
static void *
test_malloc(size_t size)
{
	void *p;
	if (alloc_fail())
		return NULL;
	p = saved_hook.malloc(size);
	if (p != NULL)
		alloc_live++;
	return p;
}
static void *
test_calloc(size_t n, size_t size)
{
	void *p;
	if (alloc_fail()
	    || (alloc_cap != 0 && size != 0 && n > alloc_cap / size))
		return NULL;
	p = saved_hook.calloc(n, size);
	if (p != NULL)
		alloc_live++;
	return p;
}
static void *
test_realloc(void *old, size_t size)
{
	void *p;
	if (alloc_fail())
		return NULL;
	p = saved_hook.realloc(old, size);
	if (p != NULL && old == NULL)
		alloc_live++;
	return p;
}
static void
test_free(void *p)
{
	if (p != NULL) {
		assert(alloc_live > 0);
		alloc_live--;
	}
	saved_hook.free(p);
}
static void *
test_aligned(size_t align, size_t size)
{
	void *p;
	if (alloc_fail())
		return NULL;
	p = saved_hook.aligned(align, size);
	if (p != NULL)
		alloc_live++;
	return p;
}
static void
test_aligned_free(void *p)
{
	if (p != NULL) {
		assert(alloc_live > 0);
		alloc_live--;
	}
	saved_hook.aligned_free(p);
}

static void
allocation_failures(void)
{
	struct __os_alloc_hook h = { test_malloc,  test_calloc,
		                     test_realloc, test_free,
		                     test_aligned, test_aligned_free };
	struct context c;
	xtc_batch_opts_t o;
	size_t nth, attempts;
	int rc;
	assert(__os_alloc_get_hook(&saved_hook) == XTC_OK);
	assert(__os_alloc_set_hook(&h) == XTC_OK);
	for (nth = 1; nth < 100; nth++) {
		c = (struct context) { 0 };
		assert(xtc_loop_create(&c.loop) == XTC_OK);
		o = options(&c);
		alloc_attempt = 0;
		fail_at = nth;
		rc = xtc_batch_create(c.loop, &o, &c.batch);
		attempts = alloc_attempt;
		fail_at = 0;
		if (rc == XTC_OK) {
			assert(xtc_batch_shutdown(c.batch, XTC_BATCH_CANCEL)
			       == XTC_OK);
			assert(xtc_loop_run(c.loop) == XTC_OK);
			assert(xtc_batch_destroy(c.batch) == XTC_OK);
		} else {
			assert(rc == XTC_E_NOMEM);
			assert(c.batch == NULL);
		}
		/* Lazy proc-table registration belongs to the loop, not the
		 * group. */
		xtc_loop_destroy(c.loop);
		assert(alloc_live == 0);
		if (nth > attempts)
			break;
	}
	assert(nth < 100 && nth > 6);
	assert(__os_alloc_set_hook(&saved_hook) == XTC_OK);
}

/* UINT32_MAX slots overflow size_t on ILP32 => RANGE before any allocation.
 * LP64 cannot overflow; the hook stands in for a refusing allocator. */
static void
storage_overflow(void)
{
	struct __os_alloc_hook h = { test_malloc,  test_calloc,
	                             test_realloc, test_free,
	                             test_aligned, test_aligned_free };
	struct context c = { 0 };
	xtc_batch_opts_t o;
	int want = SIZE_MAX <= UINT32_MAX ? XTC_E_RANGE : XTC_E_NOMEM;
	assert(__os_alloc_get_hook(&saved_hook) == XTC_OK);
	assert(__os_alloc_set_hook(&h) == XTC_OK);
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	o.capacity = UINT32_MAX;
	o.max_active = 1;
	alloc_cap = (size_t)1 << 30;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == want);
	alloc_cap = 0;
	assert(c.batch == NULL);
	xtc_loop_destroy(c.loop);
	assert(alloc_live == 0);
	assert(__os_alloc_set_hook(&saved_hook) == XTC_OK);
	printf("batch: storage overflow => %s\n",
	       want == XTC_E_RANGE ? "RANGE" : "NOMEM (LP64)");
}

static void
noalloc_peer(void *arg)
{
	struct context *c = arg;
	/* Driver ran empty and parked. Owner submission/wake must not allocate.
	 */
	alloc_deny = 1;
	alloc_attempt = 0;
	assert(xtc_batch_submit(c->batch, &c->a, 1, &c->ha) == XTC_OK);
	xtc_yield();
	assert(c->a.calls == 1);
	assert(xtc_batch_resume(c->batch, c->ha) == XTC_OK);
	assert(xtc_batch_cancel(c->batch, c->ha) == XTC_OK);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}

static void
noalloc(void)
{
	struct __os_alloc_hook h = { test_malloc,  test_calloc,
		                     test_realloc, test_free,
		                     test_aligned, test_aligned_free };
	struct context c = { 0 };
	xtc_batch_opts_t o;
	xtc_pid_t pid;
	assert(__os_alloc_get_hook(&saved_hook) == XTC_OK);
	assert(__os_alloc_set_hook(&h) == XTC_OK);
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = options(&c);
	c.a.block = 1;
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_proc_spawn(c.loop, noalloc_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(alloc_attempt == 0);
	alloc_deny = 0;
	assert(c.a.completions == 1 && c.a.outcome == XTC_E_ABORTED);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	assert(alloc_live == 0);
	assert(__os_alloc_set_hook(&saved_hook) == XTC_OK);
}

/* --------------------------------------------------------------------------
 * Async-offload group tests (S1): submit/collect split, SYNC/FUTURE/BLOCKING
 * exec kinds, cancel-in-flight, teardown-while-parked, timeout, exactly-once
 * conservation. FENCE is native-only and awaited through xtc_accel_wait_fence;
 * it has no device on CI so the behavioral coverage uses FUTURE/SYNC/BLOCKING.
 * -------------------------------------------------------------------------- */
struct areq {
	int id, left, done_result, completions, outcome;
};
struct actx {
	xtc_loop_t *loop;
	xtc_batch_t *batch;
	struct areq req[4];
	enum xtc_batch_exec_kind kind;
	int submit_calls, collect_calls, cancel_hints;
	int64_t timeout_ns;
	xtc_pid_t driver;
	/* FUTURE path: submit stashes the promise so a peer resolves it on
	 * command (controls completion timing). */
	xtc_promise_t *pending_prom;
	xtc_future_t *pending_fut;
	int want_cancel; /* peer cancels this handle index while in flight */
	uint64_t handles[4];
	int accepted, completed, cancelled, failed, last_exec_status;
	int fence_fd; /* FENCE kind: eventfd signalled by a peer */
};

static int
blocking_kernel(void *arg)
{
	struct actx *c = arg;
	assert(xtc_pid_is_none(xtc_self())); /* a pool thread, not the driver loop */
	c->req[0].done_result = 1;
	return 0;
}

static int
asub(const xtc_batch_item_t *items, size_t n, void *user,
     xtc_batch_exec_t *exec)
{
	struct actx *c = user;
	struct areq *r;
	size_t i;
	c->submit_calls++;
	c->driver = xtc_self();
	exec->kind = c->kind;
	switch (c->kind) {
	case XTC_BATCH_EXEC_SYNC:
		for (i = 0; i < n; ++i) {
			r = items[i].request;
			r->done_result = (--r->left == 0);
		}
		break;
	case XTC_BATCH_EXEC_BLOCKING:
		exec->run = blocking_kernel;
		exec->arg = c;
		break;
	case XTC_BATCH_EXEC_FUTURE:
		if (xtc_future_create(&c->pending_prom, &c->pending_fut)
		    != XTC_OK)
			return XTC_E_NOMEM;
		exec->future = c->pending_fut;
		for (i = 0; i < n; ++i) {
			r = items[i].request;
			r->done_result = (--r->left == 0);
		}
		break;
#if defined(HAVE_FENCE_EVENTFD)
	case XTC_BATCH_EXEC_FENCE:
		exec->fence_fd = c->fence_fd; /* app owns it; engine never closes */
		for (i = 0; i < n; ++i) {
			r = items[i].request;
			r->done_result = (--r->left == 0);
		}
		break;
#endif
	default:
		return XTC_E_INVAL;
	}
	return XTC_OK;
}

static int
acol(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
     int exec_status, void *user)
{
	struct actx *c = user;
	struct areq *r;
	size_t i;
	c->collect_calls++;
	c->last_exec_status = exec_status;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		if (exec_status == XTC_BATCH_EXEC_TIMEOUT) {
			results[i].state = XTC_BATCH_ERROR;
			results[i].error = XTC_E_IO;
		} else if (r->done_result)
			results[i].state = XTC_BATCH_DONE;
		else
			results[i].state = XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
acomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct actx *c = user;
	struct areq *r = request;
	assert(handle != 0);
	r->completions++;
	assert(r->completions == 1); /* EXACTLY ONCE */
	r->outcome = outcome;
	if (outcome == XTC_OK)
		c->completed++;
	else if (outcome == XTC_E_ABORTED)
		c->cancelled++;
	else
		c->failed++;
}

static void
acancel_hint(uint64_t handle, void *user)
{
	struct actx *c = user;
	assert(handle != 0);
	c->cancel_hints++;
}

static xtc_batch_async_opts_t
aopts(struct actx *c)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		                     .version = XTC_BATCH_VERSION,
		                     .capacity = 4,
		                     .max_active = 2,
		                     .resource_capacity = 5,
		                     .exec_timeout_ns = c->timeout_ns,
		                     .submit = asub,
		                     .collect = acol,
		                     .complete = acomplete,
		                     .cancel_hint = acancel_hint,
		                     .user = c };
	return o;
}

/* FUTURE peer: resolve each outstanding promise as it appears, optionally
 * cancelling a member first; then close drain once all have terminated. */
static void
future_peer(void *arg)
{
	struct actx *c = arg;
	int guard = 0;
	while (c->completed + c->cancelled + c->failed < c->accepted) {
		assert(++guard < 100000);
		if (c->pending_fut != NULL && c->pending_prom != NULL) {
			if (c->want_cancel >= 0) {
				assert(xtc_batch_cancel(c->batch,
				    c->handles[c->want_cancel]) == XTC_OK);
				c->want_cancel = -1;
			}
			xtc_promise_set(c->pending_prom, 0, XTC_OK);
			c->pending_prom = NULL;
			c->pending_fut = NULL;
		}
		xtc_yield();
	}
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
drain_peer(void *arg)
{
	struct actx *c = arg;
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
async_submit(struct actx *c, int id, uint64_t charge)
{
	assert(xtc_batch_submit(c->batch, &c->req[id], charge, &c->handles[id])
	       == XTC_OK);
	c->accepted++;
}

static void
async_finish(struct actx *c, int accepted)
{
	xtc_batch_stats_t s = { .size = sizeof(s), .version = XTC_BATCH_VERSION };
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		                       .version = XTC_BATCH_VERSION };
	assert(xtc_loop_run(c->loop) == XTC_OK);
	assert(c->completed + c->cancelled + c->failed == accepted);
	assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
	assert(s.reserved_units == 0);
	assert(s.queued == 0 && s.ready == 0 && s.blocked == 0);
	assert(xtc_batch_get_async_stats(c->batch, &as) == XTC_OK);
	/* Every successful submit is one offload; timeouts/errors are a subset. */
	assert(as.offloads == (uint64_t)c->submit_calls);
	assert(as.offload_timeouts + as.offload_errors <= as.offloads);
	assert(xtc_batch_destroy(c->batch) == XTC_OK);
	xtc_loop_destroy(c->loop);
}

static void
async_sync_kind(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	int i;
	c.kind = XTC_BATCH_EXEC_SYNC;
	c.want_cancel = -1;
	for (i = 0; i < 3; ++i)
		c.req[i].left = i + 1; /* variable length: 1,2,3 iterations */
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	/* version 2 is unknown, max_active 0 is malformed, submit NULL rejected. */
	o.version = XTC_BATCH_VERSION + 1;
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_E_VERSION);
	o.version = XTC_BATCH_VERSION;
	o.max_active = 0;
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_E_INVAL);
	o.max_active = 2;
	o.submit = NULL;
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_E_INVAL);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	{
		xtc_batch_async_stats_t as = { .size = sizeof(as),
			                       .version = XTC_BATCH_VERSION + 1 };
		assert(xtc_batch_get_async_stats(c.batch, &as) == XTC_E_VERSION);
		as.version = XTC_BATCH_VERSION;
		as.size -= 1;
		assert(xtc_batch_get_async_stats(c.batch, &as) == XTC_E_INVAL);
	}
	for (i = 0; i < 3; ++i)
		async_submit(&c, i, 1);
	assert(xtc_proc_spawn(c.loop, drain_peer, &c, NULL, &pid) == XTC_OK);
	async_finish(&c, 3);
	for (i = 0; i < 3; ++i)
		assert(c.req[i].completions == 1 && c.req[i].outcome == XTC_OK);
	assert(c.submit_calls == c.collect_calls && c.submit_calls > 0);
	puts("batch-async: SYNC variable-length exactly-once OK");
}

static void
async_blocking_kind(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_BLOCKING;
	c.want_cancel = -1;
	c.req[0].left = 1;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, drain_peer, &c, NULL, &pid) == XTC_OK);
	async_finish(&c, 1);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_OK);
	assert(c.req[0].done_result); /* the pool closure ran off-loop */
	xtc_blocking_shutdown();
	puts("batch-async: BLOCKING ran off-loop, fiber resumed OK");
}

static void
async_future_kind(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	int i;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = -1;
	for (i = 0; i < 2; ++i)
		c.req[i].left = i + 1;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	for (i = 0; i < 2; ++i)
		async_submit(&c, i, 1);
	assert(xtc_proc_spawn(c.loop, future_peer, &c, NULL, &pid) == XTC_OK);
	async_finish(&c, 2);
	for (i = 0; i < 2; ++i)
		assert(c.req[i].completions == 1 && c.req[i].outcome == XTC_OK);
	puts("batch-async: FUTURE await+collect OK");
}

static void
async_cancel_inflight(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = 0; /* cancel member 0 while its future is outstanding */
	c.req[0].left = 3; /* multi-iteration so it is still live when cancelled */
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, future_peer, &c, NULL, &pid) == XTC_OK);
	async_finish(&c, 1);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_ABORTED);
	assert(c.collect_calls >= 1 && c.cancel_hints == 1);
	puts("batch-async: cancel-in-flight -> collect+ABORTED once, hint OK");
}

static void
async_timeout(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = -1;
	c.timeout_ns = 1000000; /* 1ms; the future is never resolved */
	c.req[0].left = 1;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	async_finish(&c, 1);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_IO);
	assert(c.last_exec_status == XTC_BATCH_EXEC_TIMEOUT);
	if (c.pending_prom != NULL)
		xtc_promise_destroy(c.pending_prom);
	puts("batch-async: timeout -> collect sees TIMEOUT, member failed OK");
}

/* Teardown-while-parked (the B1 regression): the driver parks on a FUTURE that
 * never resolves; xtc_batch_shutdown(CANCEL) signals the group notify, which the
 * engine's FUTURE await also waits on, so the await wakes, observes the cancel,
 * and batch_collect_inflight finalizes the in-flight member exactly once
 * (collect still runs so the app can free its device buffer) with no leak/UAF.
 * The engine owns and discards the future read half; the test owns the
 * promise. */
static void
teardown_peer(void *arg)
{
	struct actx *c = arg;
	int i;
	for (i = 0; i < 8; ++i)
		xtc_yield();
	assert(c->submit_calls == 1 && c->collect_calls == 0);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}

static void
async_teardown_while_parked(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = -1;
	c.req[0].left = 5; /* never resolved; stays in flight until the cancel */
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, teardown_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	/* exactly-once ABORTED, collect ran, hint fired, no leak. */
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_ABORTED);
	assert(c.collect_calls == 1 && c.submit_calls == 1);
	assert(c.cancel_hints == 1);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	/* The engine consumed (discarded) the future; the test keeps the
	 * promise and drops it. Dropping after discard is a safe refcount
	 * no-op on the cell (ASan proves no UAF/leak either ordering). */
	if (c.pending_prom != NULL)
		xtc_promise_destroy(c.pending_prom);
	xtc_loop_destroy(c.loop);
	puts("batch-async: teardown-while-parked finalized exactly-once OK");
}

/* The other ordering: promise ALREADY set (future resolved) but the group is
 * cancel-closed in the same turn. Exactly-once holds; the engine discards the
 * resolved future exactly once; the promise handle was consumed by set. */
static void
teardown_resolved_peer(void *arg)
{
	struct actx *c = arg;
	int i;
	for (i = 0; i < 8; ++i)
		xtc_yield();
	if (c->pending_prom != NULL) {
		xtc_promise_set(c->pending_prom, 0, XTC_OK);
		c->pending_prom = NULL;
		c->pending_fut = NULL;
	}
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}

static void
async_teardown_resolved(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = -1;
	c.req[0].left = 5;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, teardown_resolved_peer, &c, NULL, &pid)
	       == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	/* Exactly once; cancel overrides a ready result to ABORTED, or the
	 * await observed ready first (OK) -- either way once, no leak. */
	assert(c.req[0].completions == 1);
	assert(c.req[0].outcome == XTC_E_ABORTED || c.req[0].outcome == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	puts("batch-async: teardown with resolved future finalized once OK");
}

/* Edge-triggered cancel: the driver parks on a FUTURE that is NEVER resolved
 * (no device completion, no timeout). close(CANCEL) resolves the engine-owned
 * cancel promise, which wakes the when_any wait so the member finalizes as
 * ABORTED exactly once -- collect still runs, the hint fires, no leak. The
 * DETERMINISTIC proof that the wake is edge-triggered (not the old 1ms slice)
 * lives in the sim test (test_sim_batch.c aproducer): there the virtual clock
 * only advances on xtc_proc_sleep, so a slice timer could never fire under the
 * bare-yield cancel path, yet the member still terminates. Here we assert the
 * finalize is correct and prompt (bounded by loop turns, no timeout). */
static void
cancel_wake_peer(void *arg)
{
	struct actx *c = arg;
	int i;
	for (i = 0; i < 8; ++i)
		xtc_yield();
	assert(c->submit_calls == 1 && c->collect_calls == 0);
	/* No sleep, no promise resolution: the cancel promise is the only wake
	 * source for the never-resolving device future. */
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}

static void
async_cancel_wakes_immediately(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_FUTURE;
	c.want_cancel = -1;
	c.req[0].left = 5; /* never resolved; only close(CANCEL) ends it */
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, cancel_wake_peer, &c, NULL, &pid) == XTC_OK);
	/* The loop returns only once the group drains; with no completion and no
	 * timeout, the ONLY path to drain is the cancel-promise edge wake. */
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_ABORTED);
	assert(c.collect_calls == 1 && c.cancel_hints == 1);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	if (c.pending_prom != NULL)
		xtc_promise_destroy(c.pending_prom);
	xtc_loop_destroy(c.loop);
	puts("batch-async: cancel-close edge-wakes the await (no slice) OK");
}

/* FENCE kind (native only): submit hands the engine an eventfd; a peer signals
 * it to complete the op. Proves the FENCE await (xtc_accel_wait_fence) wires
 * end-to-end. The app owns the fd; the engine never closes it. */
#if defined(HAVE_FENCE_EVENTFD) && defined(XTC_HAVE_ACCEL)
static void
fence_peer(void *arg)
{
	struct actx *c = arg;
	uint64_t one = 1;
	int i;
	for (i = 0; i < 6; ++i)
		xtc_yield();
	/* Signal the fence: the eventfd becomes readable, waking the await. */
	assert(write(c->fence_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
async_fence_kind(void)
{
	struct actx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	c.kind = XTC_BATCH_EXEC_FENCE;
	c.want_cancel = -1;
	c.req[0].left = 1;
	c.fence_fd = eventfd(0, EFD_NONBLOCK);
	if (c.fence_fd < 0) {
		puts("batch-async: FENCE test skipped (no eventfd)");
		return;
	}
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	o = aopts(&c);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	async_submit(&c, 0, 1);
	assert(xtc_proc_spawn(c.loop, fence_peer, &c, NULL, &pid) == XTC_OK);
	async_finish(&c, 1);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_OK);
	(void)close(c.fence_fd); /* the engine never closed it (app owns it) */
	puts("batch-async: FENCE await via eventfd OK");
}
#else
static void
async_fence_kind(void)
{
	puts(
	    "batch-async: FENCE test skipped (no accel support or no eventfd)");
}
#endif

/* --------------------------------------------------------------------------
 * Cross-loop admission tests (S2): xtc_batch_post/post_cancel/post_resume from
 * producer fibers on sibling loops into a group on the model loop. The group
 * uses the SYNC exec kind (step runs inline in submit) so correctness is
 * deterministic and no device model is needed. Each request carries a reply
 * future the complete callback resolves, demonstrating the cross-loop result
 * pattern the engine does NOT provide itself.
 * -------------------------------------------------------------------------- */

struct mt_req {
	int id, left, outcome, completions, ran;
	xtc_promise_t *reply;
	xtc_future_t *reply_fut;
};
struct mt_ctx {
	xtc_exec_t *exec;
	xtc_batch_t *batch;
	struct mt_req req[8];
	int n_req;
	int completed; /* complete cb fired (driver loop) */
	int producers_done;
	int n_producers;
	int submit_rejections; /* producer-observed XTC_E_AGAIN */
};

/* SYNC step: do the member's work inline, mark DONE after `left` iterations. */
static int
mt_submit(const xtc_batch_item_t *items, size_t n, void *user,
          xtc_batch_exec_t *exec)
{
	struct mt_req *r;
	size_t i;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		r->ran++;
		if (r->left > 0)
			r->left--;
	}
	return XTC_OK;
}

static int
mt_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
           int exec_status, void *user)
{
	struct mt_req *r;
	size_t i;
	(void)exec_status;
	(void)user;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		results[i].state = r->left == 0 ? XTC_BATCH_DONE :
		                                 XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
mt_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct mt_ctx *c = user;
	struct mt_req *r = request;
	assert(handle != 0);
	r->completions++;
	assert(r->completions == 1); /* EXACTLY ONCE */
	r->outcome = outcome;
	(void)xtc_atomic_fetch_add_i32(&c->completed, 1, xtc_mo_relaxed);
	/* Resolve the submitter's reply future (cross-loop result routing). */
	if (r->reply != NULL) {
		(void)xtc_promise_set(r->reply, (intptr_t)outcome, XTC_OK);
		r->reply = NULL;
	}
}

static xtc_batch_async_opts_t
mt_opts(struct mt_ctx *c, uint32_t cap, uint32_t mt_queue_cap)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		                     .version = XTC_BATCH_VERSION,
		                     .capacity = cap,
		                     .max_active = cap,
		                     .resource_capacity = cap,
		                     .mt_queue_cap = mt_queue_cap,
		                     .submit = mt_submit,
		                     .collect = mt_collect,
		                     .complete = mt_complete,
		                     .user = c };
	return o;
}

/* Producer fiber on a sibling loop: submit each assigned request via
 * xtc_batch_post, then await its reply future -- proving admission AND
 * completion cross loops. */
struct mt_producer {
	struct mt_ctx *c;
	int first, count;
};

static void
mt_producer_fn(void *arg)
{
	struct mt_producer *p = arg;
	struct mt_ctx *c = p->c;
	int i;
	for (i = p->first; i < p->first + p->count; ++i) {
		uint64_t h = 0;
		intptr_t val = 0;
		int rc;
		/* The reply pair is created on the producer; the driver's
		 * complete cb resolves it. */
		assert(xtc_future_create(&c->req[i].reply, &c->req[i].reply_fut)
		       == XTC_OK);
		for (;;) {
			rc = xtc_batch_post(c->batch, &c->req[i], 1, &h);
			if (rc == XTC_OK)
				break;
			assert(rc == XTC_E_AGAIN); /* ring briefly full */
			xtc_yield();
		}
		assert(h != 0);
		/* Await the result on THIS loop. */
		assert(xtc_future_wait(c->req[i].reply_fut, &val, -1) == XTC_OK);
		c->req[i].reply_fut = NULL;
		assert(val == XTC_OK);
	}
	(void)xtc_atomic_fetch_add_i32(&c->producers_done, 1, xtc_mo_relaxed);
}

/* Controller on the model loop: once every member has completed and every
 * producer has finished awaiting, close the group (owner-loop call) so the
 * driver exits and the executor idle-stops. */
static void
mt_controller_fn(void *arg)
{
	struct mt_ctx *c = arg;
	while (xtc_atomic_load_i32(&c->completed, xtc_mo_relaxed) < c->n_req ||
	    xtc_atomic_load_i32(&c->producers_done, xtc_mo_relaxed) <
	        c->n_producers)
		xtc_yield();
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
mt_conservation(struct mt_ctx *c)
{
	xtc_batch_stats_t s = { .size = sizeof(s), .version = XTC_BATCH_VERSION };
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		                       .version = XTC_BATCH_VERSION };
	assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
	/* accepted == completed+cancelled+failed, reserved back to 0. */
	assert(s.reserved_units == 0);
	assert(s.queued == 0 && s.ready == 0 && s.blocked == 0);
	assert(s.completed + s.cancelled + s.failed ==
	    (uint64_t)xtc_atomic_load_i32(&c->completed, xtc_mo_relaxed));
	assert(xtc_batch_get_async_stats(c->batch, &as) == XTC_OK);
	(void)as;
}

static void
mt_multiproducer(void)
{
	struct mt_ctx c = { 0 };
	struct mt_producer p[2];
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	int i;
	c.n_req = 6;
	c.n_producers = 2;
	for (i = 0; i < c.n_req; ++i)
		c.req[i].left = (i % 3) + 1; /* variable length 1..3 */
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 8, 8);
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	p[0] = (struct mt_producer){ &c, 0, 3 };
	p[1] = (struct mt_producer){ &c, 3, 3 };
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 1), mt_producer_fn, &p[0],
	    NULL, &pid) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 2), mt_producer_fn, &p[1],
	    NULL, &pid) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_controller_fn, &c,
	    NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	for (i = 0; i < c.n_req; ++i) {
		assert(c.req[i].completions == 1 && c.req[i].outcome == XTC_OK);
		assert(c.req[i].ran >= 1);
	}
	mt_conservation(&c);
	{
		xtc_batch_async_stats_t as = { .size = sizeof(as),
			                       .version = XTC_BATCH_VERSION };
		assert(xtc_batch_get_async_stats(c.batch, &as) == XTC_OK);
		assert(as.mt_queued >= (uint64_t)c.n_req);
		assert(as.mt_rejections == 0);
	}
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: 2 producer loops, reply-future completion, exactly-once OK");
}

/* Overflow: a tiny ring/pool with no draining (driver never runs the boundary
 * because we hold off the controller) forces xtc_batch_post to return
 * XTC_E_AGAIN and count mt_rejections, with no handle issued and no leak. Done
 * single- threaded, pre-run, so the driver has not yet drained anything. */
static void
mt_overflow(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	uint64_t h;
	int i, rejects = 0;
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		                       .version = XTC_BATCH_VERSION };
	c.n_req = 0;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	/* mt_queue_cap 2 (rounds to 2); the free-pool holds 2 records. The
	 * driver proc exists but the executor is NOT running, so nothing drains
	 * the ring: the 3rd claim finds the pool empty -> AGAIN. */
	o = mt_opts(&c, 4, 2);
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	for (i = 0; i < 5; ++i) {
		int rc = xtc_batch_post(c.batch, &c.req[i], 1, &h);
		if (rc == XTC_E_AGAIN)
			rejects++;
		else
			assert(rc == XTC_OK && h != 0);
	}
	assert(rejects >= 1); /* at least one over-cap submit was rejected */
	assert(xtc_batch_get_async_stats(c.batch, &as) == XTC_OK);
	assert(as.mt_rejections == (uint64_t)rejects);
	/* charge out of range and mt-disabled paths. */
	assert(xtc_batch_post(c.batch, &c.req[0], 0, &h) == XTC_E_RANGE);
	assert(xtc_batch_post(c.batch, &c.req[0], 999, &h) == XTC_E_RANGE);
	/* Close + run: every accepted hand-in still completes exactly once
	 * (ABORTED by the cancel-close), then the driver exits. */
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(
	    xtc_atomic_load_i32(&c.completed, xtc_mo_seq_cst) == 5 - rejects);
	for (i = 0; i < 5 - rejects; ++i)
		assert(c.req[i].completions == 1
		       && c.req[i].outcome == XTC_E_ABORTED);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: ring overflow -> AGAIN, rejections counted, no leak OK");
}

/* mt-disabled group (mt_queue_cap == 0): xtc_batch_post returns XTC_E_NOSYS. */
static void
mt_disabled(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	uint64_t h;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 0); /* mt_queue_cap 0 */
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(xtc_batch_post(c.batch, &c.req[0], 1, &h) == XTC_E_NOSYS);
	assert(xtc_batch_post_cancel(c.batch, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_resume(c.batch, 1) == XTC_E_NOSYS);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: mt_queue_cap 0 -> xtc_batch_post NOSYS OK");
}

extern int __xtc_batch_mt_inject(xtc_batch_t *, int, uint64_t, void *, uint64_t);

/* MAJOR 3 regression: "a cancel is never lost" decayed after mt_queue_cap
 * stale cancels. A post_cancel for a handle that already completed (the
 * client-disconnect race) used to be parked forever in a bounded early-
 * control set; once mt_queue_cap of them had accumulated, a later cancel
 * that needed remembering was silently dropped. Here 3 * mt_queue_cap
 * stale cancels are issued, then a post_cancel from a DIFFERENT producer
 * loop races its target while that target is HELD behind a full group: the
 * target must still end ABORTED without ever running, and nothing may have
 * been retained for the stale cancels (they are discarded on drain). */
struct stale_ctx {
	struct mt_ctx *c;
	uint64_t victim;
	int phase;
};
static struct stale_ctx g_stale;

static int
mt_block_submit(const xtc_batch_item_t *items, size_t n, void *user,
                xtc_batch_exec_t *exec)
{
	size_t i;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	for (i = 0; i < n; ++i)
		((struct mt_req *)items[i].request)->ran++;
	return XTC_OK;
}

/* req[0] blocks (holding the only slot) until phase 2; every other
 * request finishes in one step. */
static int
mt_block_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results,
                 size_t n, int exec_status, void *user)
{
	struct mt_ctx *c = user;
	size_t i;
	(void)exec_status;
	for (i = 0; i < n; ++i)
		results[i].state = items[i].request == &c->req[0] &&
		        xtc_atomic_load_i32(&g_stale.phase, xtc_mo_seq_cst) <
		            2 ?
		    XTC_BATCH_BLOCKED :
		    XTC_BATCH_DONE;
	return XTC_OK;
}

static void
mt_stale_canceller(void *arg)
{
	struct mt_ctx *c = arg;
	int i;
	while (xtc_atomic_load_i32(&g_stale.phase, xtc_mo_seq_cst) < 1)
		xtc_yield();
	/* Different producer than the submitter: cancel the held victim. */
	while (xtc_batch_post_cancel(c->batch, g_stale.victim) != XTC_OK)
		xtc_yield();
	for (i = 0; i < 8; ++i)
		xtc_yield();
	xtc_atomic_store_i32(&g_stale.phase, 2, xtc_mo_seq_cst);
}

static void
mt_stale_owner(void *arg)
{
	struct mt_ctx *c = arg;
	uint64_t h;
	int i, k;
	/* 3 * mt_queue_cap stale cancels: each names a request that has
	 * already completed. */
	for (k = 0; k < 12; ++k) {
		while (xtc_batch_post(c->batch, &c->req[7], 1, &h)
		       != XTC_OK)
			xtc_yield();
		while (c->req[7].completions == 0)
			xtc_yield();
		c->req[7].completions = 0;
		while (xtc_batch_post_cancel(c->batch, h) != XTC_OK)
			xtc_yield();
		for (i = 0; i < 4; ++i)
			xtc_yield();
	}
	/* req[0] takes the only slot and blocks; the victim (req[1]) is then
	 * held behind it. */
	while (xtc_batch_post(c->batch, &c->req[0], 1, &h) != XTC_OK)
		xtc_yield();
	while (c->req[0].ran == 0)
		xtc_yield();
	while (xtc_batch_post(c->batch, &c->req[1], 1, &g_stale.victim)
	       != XTC_OK)
		xtc_yield();
	xtc_atomic_store_i32(&g_stale.phase, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_stale.phase, xtc_mo_seq_cst) < 2)
		xtc_yield();
	assert(xtc_batch_post_resume(c->batch, h) == XTC_OK);
	while (c->req[0].completions == 0 || c->req[1].completions == 0)
		xtc_yield();
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
mt_stale_cancels(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = XTC_BATCH_VERSION };
	xtc_pid_t pid;
	memset(&g_stale, 0, sizeof g_stale);
	g_stale.c = &c;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 1, 4); /* one slot, mt_queue_cap 4 */
	o.submit = mt_block_submit;
	o.collect = mt_block_collect;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_stale_owner, &c,
	    NULL, &pid) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 1), mt_stale_canceller,
	    &c, NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_OK);
	assert(c.req[1].completions == 1);
	assert(c.req[1].outcome == XTC_E_ABORTED); /* the cancel was kept */
	assert(c.req[1].ran == 0);                 /* and it never ran */
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.completed == 13 && s.cancelled == 1 && s.rejections == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: stale cancels discarded; a later cancel is never lost OK");
}

/* post_cancel/post_resume for a handle STILL IN THE RING (not yet drained) is
 * applied correctly at the boundary. Inject SUBMIT(H) then CANCEL(H) in ring
 * order (same producer order); both drain in the same boundary and the member
 * ends ABORTED, never having run. */
static void
mt_cancel_in_ring(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	uint64_t H = 1;
	c.n_req = 1;
	c.n_producers = 0;
	c.req[0].left = 2;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 4);
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(__xtc_batch_mt_inject(c.batch, 0 /*MT_SUBMIT*/, H, &c.req[0], 1)
	       == XTC_OK);
	assert(__xtc_batch_mt_inject(c.batch, 1 /*MT_CANCEL*/, H, NULL, 0)
	       == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_controller_fn, &c,
	    NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_ABORTED);
	assert(c.req[0].ran == 0);
	mt_conservation(&c);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: cancel of a handle still in the ring applied at boundary OK");
}

/* B2 CONTENTION: force genuinely concurrent pool claims. Several producer
 * fibers on sibling loops (one OS thread per loop) hammer xtc_batch_post back
 * to back -- no await between calls -- so their batch_mt_claim /
 * batch_mt_release on the shared free-pool overlap in real time. A
 * single-consumer pool would hand the same record to two racers here
 * (double-claim/double-release); the mpmc pool serialises consumers so each
 * claim pops a distinct record. The driver drains and completes every admitted
 * hand-in; conservation at the end (completed+cancelled+failed == admitted,
 * reserved back to 0) is the invariant a double-claim would violate, and TSan
 * sees the concurrent try_recv/try_send. */
struct mt_hammer {
	struct mt_ctx *c;
	int count;
};

static void
mt_hammer_fn(void *arg)
{
	struct mt_hammer *h = arg;
	struct mt_ctx *c = h->c;
	int i;
	for (i = 0; i < h->count; ++i) {
		uint64_t handle = 0;
		int rc;
		for (;;) {
			/* request==NULL: the complete cb only counts here. */
			rc = xtc_batch_post(c->batch, NULL, 1, &handle);
			if (rc == XTC_OK)
				break;
			assert(rc == XTC_E_AGAIN);
			xtc_yield();
		}
		assert(handle != 0);
	}
	(void)xtc_atomic_fetch_add_i32(&c->producers_done, 1, xtc_mo_relaxed);
}

/* Count-only complete cb (no per-request reply future). */
static void
mt_count_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct mt_ctx *c = user;
	(void)request;
	(void)outcome;
	assert(handle != 0);
	(void)xtc_atomic_fetch_add_i32(&c->completed, 1, xtc_mo_relaxed);
}

/* SYNC step that marks every member DONE in one pass (NULL requests). */
static int
mt_count_submit(const xtc_batch_item_t *items, size_t n, void *user,
                xtc_batch_exec_t *exec)
{
	(void)items;
	(void)n;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	return XTC_OK;
}

static int
mt_count_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results,
                 size_t n, int exec_status, void *user)
{
	size_t i;
	(void)items;
	(void)exec_status;
	(void)user;
	for (i = 0; i < n; ++i)
		results[i].state = XTC_BATCH_DONE;
	return XTC_OK;
}

static void
mt_contended_pool(void)
{
	struct mt_ctx c = { 0 };
	struct mt_hammer hm[3];
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	int i, admitted;
	const int per = 64, nprod = 3;
	c.n_req = per * nprod;
	c.n_producers = nprod;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 4 }, &c.exec) == XTC_OK);
	/* Small pool/ring (4) relative to the hand-in count forces repeated
	 * claim/release recycling, so claims from the 3 producer threads
	 * overlap on the SAME few records -- the exact window B2 lives in. */
	o = mt_opts(&c, 16, 4);
	o.submit = mt_count_submit;
	o.collect = mt_count_collect;
	o.complete = mt_count_complete;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	for (i = 0; i < nprod; ++i) {
		hm[i] = (struct mt_hammer){ &c, per };
		assert(xtc_proc_spawn(xtc_exec_loop(c.exec, i + 1), mt_hammer_fn,
		    &hm[i], NULL, &pid) == XTC_OK);
	}
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_controller_fn, &c,
	    NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	/* Every admitted hand-in completes exactly once. mt_queued counts the
	 * ring pushes (== admitted + any that lost a full ring); completed is
	 * the driver's exactly-once count. A double-claim would corrupt the
	 * pool and either strand a record (completed < admitted) or complete
	 * one twice (completed > admitted). */
	admitted = xtc_atomic_load_i32(&c.completed, xtc_mo_relaxed);
	assert(admitted == c.n_req);
	mt_conservation(&c);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: contended free-pool, concurrent claims, exactly-once OK");
}

/* BLOCKER 1 regression: a hand-in drained while every slot is taken was
 * dropped (no completion, counted as a rejection) although xtc_batch_post had
 * already returned XTC_OK and its handle. Six hand-ins into a 2-slot group,
 * queued before the first boundary, must all complete exactly once, in
 * submission order, with zero rejections. The bounded controller turns the
 * old hang into an assertion. */
struct hold_ctx {
	struct mt_ctx *c;
	uint64_t order[8];
	int n_order;
};
static struct hold_ctx *g_hold;

static void
mt_hold_complete(uint64_t handle, void *request, int outcome, void *user)
{
	int i;
	(void)request;
	assert(outcome == XTC_OK);
	i = xtc_atomic_fetch_add_i32(&g_hold->n_order, 1, xtc_mo_relaxed);
	if (i < 8)
		g_hold->order[i] = handle;
	mt_count_complete(handle, request, outcome, user);
}

static void
mt_bounded_controller_fn(void *arg)
{
	struct mt_ctx *c = arg;
	long guard = 0;
	while (xtc_atomic_load_i32(&c->completed, xtc_mo_relaxed) < c->n_req &&
	    ++guard < 200000)
		xtc_yield();
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
mt_full_hold(void)
{
	struct mt_ctx c = { 0 };
	struct hold_ctx hc = { 0 };
	xtc_batch_async_opts_t o;
	xtc_batch_stats_t s = { .size = sizeof(s), .version = XTC_BATCH_VERSION };
	xtc_pid_t pid;
	uint64_t h[6];
	int i;
	hc.c = &c;
	g_hold = &hc;
	c.n_req = 6;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 2, 8);
	o.submit = mt_count_submit;
	o.collect = mt_count_collect;
	o.complete = mt_hold_complete;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	for (i = 0; i < 6; ++i)
		assert(xtc_batch_post(c.batch, NULL, 1, &h[i]) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0),
	    mt_bounded_controller_fn, &c, NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(xtc_atomic_load_i32(&c.completed, xtc_mo_seq_cst) == 6);
	for (i = 0; i < 6; ++i)
		assert(hc.order[i] == h[i]); /* admission order preserved */
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.rejections == 0 && s.completed == 6 && s.queued == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: hand-ins beyond capacity held, all completed in order OK");
}

/* MAJOR 2 regression: xtc_batch_post into a closed or closing group returned
 * XTC_OK and a handle that never completed. Now (a) after close every
 * xtc_batch_post returns XTC_E_AGAIN without touching *out, before and after
 * the driver has gone; (b) with plain-thread producers racing close(DRAIN),
 * every XTC_OK handle completes exactly once. */
struct close_ctx {
	struct mt_ctx *c;
	int closed, ok;
	int done[4096];
};
static struct close_ctx g_close;

static void
mt_close_complete(uint64_t handle, void *request, int outcome, void *user)
{
	(void)request;
	(void)user;
	assert(outcome == XTC_OK);
	assert(handle < 4096);
	assert(xtc_atomic_fetch_add_i32(&g_close.done[handle], 1,
	           xtc_mo_seq_cst) == 0);
	(void)xtc_atomic_fetch_add_i32(&g_close.c->completed, 1,
	    xtc_mo_relaxed);
}

static void *
mt_close_producer(void *arg)
{
	struct mt_ctx *c = arg;
	uint64_t h;
	int rc;
	for (;;) {
		h = 0;
		rc = xtc_batch_post(c->batch, NULL, 1, &h);
		if (rc == XTC_OK) {
			assert(h != 0 && h < 4096);
			(void)xtc_atomic_fetch_add_i32(&g_close.ok, 1,
			    xtc_mo_seq_cst);
		} else {
			assert(rc == XTC_E_AGAIN && h == 0);
			if (xtc_atomic_load_i32(&g_close.closed,
			        xtc_mo_seq_cst))
				break;
		}
		if (xtc_atomic_load_i32(&g_close.ok, xtc_mo_seq_cst) >= 3000)
			break;
	}
	return NULL;
}

static void
mt_close_owner(void *arg)
{
	struct mt_ctx *c = arg;
	while (xtc_atomic_load_i32(&g_close.ok, xtc_mo_seq_cst) < 200)
		xtc_yield();
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
	xtc_atomic_store_i32(&g_close.closed, 1, xtc_mo_seq_cst);
}

static void
mt_closed(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	pthread_t th[2];
	uint64_t h = 77;
	int i;
	/* (a) closed pre-run, then after the driver has exited. */
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 4);
	o.submit = mt_count_submit;
	o.collect = mt_count_collect;
	o.complete = mt_count_complete;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_batch_post(c.batch, NULL, 1, &h) == XTC_E_AGAIN);
	assert(h == 77);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	for (i = 0; i < 8; ++i)
		assert(xtc_batch_post(c.batch, NULL, 1, &h) == XTC_E_AGAIN);
	assert(
	    h == 77 && xtc_atomic_load_i32(&c.completed, xtc_mo_seq_cst) == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	/* (b) producers racing close(DRAIN). */
	memset(&c, 0, sizeof c);
	memset(&g_close, 0, sizeof g_close);
	g_close.c = &c;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 8);
	o.submit = mt_count_submit;
	o.collect = mt_count_collect;
	o.complete = mt_close_complete;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_close_owner, &c,
	    NULL, &pid) == XTC_OK);
	for (i = 0; i < 2; ++i)
		assert(pthread_create(&th[i], NULL, mt_close_producer, &c) == 0);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	for (i = 0; i < 2; ++i)
		assert(pthread_join(th[i], NULL) == 0);
	assert(xtc_atomic_load_i32(&c.completed, xtc_mo_seq_cst) ==
	    xtc_atomic_load_i32(&g_close.ok, xtc_mo_seq_cst));
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	printf("batch-mt: closed group refuses xtc_batch_post; %d hand-ins "
	       "racing close all completed once OK\n",
	    xtc_atomic_load_i32(&g_close.ok, xtc_mo_seq_cst));
}

/* NIT: handle exhaustion under concurrency. With fetch-add + restore, a
 * producer racing another at UINT64_MAX could stamp a wrapped handle (1)
 * between the wrap and the restore. 4 threads hammer xtc_batch_post after the
 * last 8 handles: exactly 8 succeed, all in range, and every later call
 * is XTC_E_RANGE. */
struct exh_ctx {
	xtc_batch_t *batch;
	int ok, bad;
};

static void *
mt_exhaust_thread(void *arg)
{
	struct exh_ctx *e = arg;
	uint64_t h;
	int i, rc;
	for (i = 0; i < 200000; ++i) {
		rc = xtc_batch_post(e->batch, NULL, 1, &h);
		if (rc == XTC_OK) {
			xtc_atomic_fetch_add_i32(&e->ok, 1, xtc_mo_seq_cst);
			if (h <= UINT64_MAX - 8)
				xtc_atomic_fetch_add_i32(&e->bad, 1,
				    xtc_mo_seq_cst);
		} else if (rc != XTC_E_RANGE && rc != XTC_E_AGAIN)
			xtc_atomic_fetch_add_i32(&e->bad, 1, xtc_mo_seq_cst);
	}
	return NULL;
}

static void
mt_handle_exhaustion(void)
{
	struct mt_ctx c = { 0 };
	struct exh_ctx e = { 0 };
	xtc_batch_async_opts_t o;
	pthread_t th[4];
	int i;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 32);
	o.submit = mt_count_submit;
	o.collect = mt_count_collect;
	o.complete = mt_count_complete;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	__xtc_batch_set_last_handle(c.batch, UINT64_MAX - 8);
	e.batch = c.batch;
	for (i = 0; i < 4; ++i)
		assert(pthread_create(&th[i], NULL, mt_exhaust_thread, &e) == 0);
	for (i = 0; i < 4; ++i)
		assert(pthread_join(th[i], NULL) == 0);
	assert(xtc_atomic_load_i32(&e.bad, xtc_mo_seq_cst) == 0 &&
	    xtc_atomic_load_i32(&e.ok, xtc_mo_seq_cst) == 8);
	assert(xtc_batch_shutdown(c.batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(xtc_atomic_load_i32(&c.completed, xtc_mo_seq_cst) == 8);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: concurrent handle exhaustion never wraps OK");
}

/* NEW-MAJOR-1 regression (re-review of the B1 fix): held hand-ins keep their
 * records, and post_cancel/post_resume used to claim from the SAME pool. With
 * capacity 1 filled by a BLOCKED (or long in-flight) member and
 * mt_queue_cap hand-ins held behind it, every cross-loop control got
 * XTC_E_AGAIN forever: a post_resume that would unblock the group was never
 * accepted (the group wedged), and a post_cancel of the in-flight op could not
 * reach cancel_hint. Controls now have their own records.
 * mode 0: post_resume of the BLOCKED member must be accepted and the group
 *         must drain with no owner-loop help.
 * mode 1: post_cancel of the in-flight FUTURE member must be accepted and fire
 *         cancel_hint while the op still runs; the member ends ABORTED.
 * mode 2 (NIT): owner-loop xtc_batch_cancel of a HELD mt handle cancels it
 *         (XTC_OK, never runs, ABORTED) instead of returning XTC_E_INVAL. */
static double oc_now(void);
struct starve {
	xtc_batch_t *batch;
	int mode;
	struct mt_req req[5];
	uint64_t h0, h1;
	xtc_promise_t *prom;
	int phase, completed, unblocked, hints, hint_in_flight;
	int op_done, r0_ran; /* r0_ran: req[0] reached submit */
	int ctl_rc, ctl_tries, self_drained, owner_rc;
};
static struct starve g_sv;

static int
sv_submit(const xtc_batch_item_t *items, size_t n, void *user,
          xtc_batch_exec_t *exec)
{
	struct mt_req *r;
	xtc_future_t *f;
	size_t i;
	(void)user;
	for (i = 0; i < n; ++i)
		((struct mt_req *)items[i].request)->ran++;
	r = items[0].request;
	if (r == &g_sv.req[0])
		xtc_atomic_store_i32(&g_sv.r0_ran, 1, xtc_mo_seq_cst);
	if (g_sv.mode == 1 && n == 1 && r == &g_sv.req[0] && r->ran == 1) {
		assert(xtc_future_create(&g_sv.prom, &f) == XTC_OK);
		exec->kind = XTC_BATCH_EXEC_FUTURE;
		exec->future = f;
		return XTC_OK;
	}
	exec->kind = XTC_BATCH_EXEC_SYNC;
	return XTC_OK;
}

static int
sv_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results,
           size_t n, int exec_status, void *user)
{
	size_t i;
	(void)exec_status;
	(void)user;
	for (i = 0; i < n; ++i)
		results[i].state = g_sv.mode != 1 &&
		        items[i].request == &g_sv.req[0] &&
		        !xtc_atomic_load_i32(&g_sv.unblocked, xtc_mo_seq_cst) ?
		    XTC_BATCH_BLOCKED :
		    XTC_BATCH_DONE;
	return XTC_OK;
}

static void
sv_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct mt_req *r = request;
	(void)handle;
	(void)user;
	r->completions++;
	assert(r->completions == 1);
	r->outcome = outcome;
	(void)xtc_atomic_fetch_add_i32(&g_sv.completed, 1, xtc_mo_seq_cst);
}

static void
sv_hint(uint64_t handle, void *user)
{
	(void)user;
	(void)xtc_atomic_fetch_add_i32(&g_sv.hints, 1, xtc_mo_seq_cst);
	if (handle == g_sv.h0 &&
	    !xtc_atomic_load_i32(&g_sv.op_done, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&g_sv.hint_in_flight, 1, xtc_mo_seq_cst);
}

static void *
sv_producer(void *arg)
{
	struct starve *v = arg;
	uint64_t h;
	double t0;
	int i, rc, tries;
	(void)arg;
	while (xtc_batch_post(v->batch, &v->req[0], 1, &v->h0) != XTC_OK)
		usleep(100);
	while (!xtc_atomic_load_i32(&v->r0_ran, xtc_mo_seq_cst))
		usleep(100);
	usleep(20000);
	/* mt_queue_cap more: every one is held (the only slot is taken). */
	for (i = 1; i <= 4; ++i) {
		tries = 0;
		while (xtc_batch_post(v->batch, &v->req[i], 1, &h)
		       != XTC_OK) {
			assert(++tries < 20000);
			usleep(100);
		}
		if (i == 1)
			v->h1 = h;
	}
	usleep(50000); /* let the driver drain them into the held FIFO */
	if (v->mode == 2) {
		xtc_atomic_store_i32(&v->phase, 1, xtc_mo_seq_cst);
		return NULL;
	}
	if (v->mode == 0)
		xtc_atomic_store_i32(&v->unblocked, 1, xtc_mo_seq_cst);
	t0 = oc_now();
	for (;;) {
		rc = v->mode == 0 ? xtc_batch_post_resume(v->batch, v->h0) :
		                    xtc_batch_post_cancel(v->batch, v->h0);
		if (rc == XTC_OK || oc_now() - t0 > 2.0)
			break;
		v->ctl_tries++;
		usleep(50);
	}
	v->ctl_rc = rc;
	xtc_atomic_store_i32(&v->phase, 1, xtc_mo_seq_cst);
	return NULL;
}

/* Owner loop: observe, then (only if the control never landed) unwedge so
 * the failure is reported instead of hanging, and close. */
static void
sv_owner(void *arg)
{
	struct starve *v = arg;
	int rc, i;
	while (xtc_atomic_load_i32(&v->phase, xtc_mo_seq_cst) == 0)
		(void)xtc_proc_sleep(1000000);
	if (v->mode == 2) {
		v->owner_rc = xtc_batch_cancel(v->batch, v->h1);
		xtc_atomic_store_i32(&v->unblocked, 1, xtc_mo_seq_cst);
		while ((rc = xtc_batch_resume(v->batch, v->h0)) == XTC_E_DEADLK)
			xtc_yield();
	}
	if (v->mode == 1) {
		for (i = 0;
		     i < 200 && !xtc_atomic_load_i32(&v->hints, xtc_mo_seq_cst);
		     ++i)
			(void)xtc_proc_sleep(1000000);
		xtc_atomic_store_i32(&v->op_done, 1, xtc_mo_seq_cst);
		(void)xtc_promise_set(v->prom, 0, XTC_OK);
	}
	for (i = 0;
	     i < 2000 && xtc_atomic_load_i32(&v->completed, xtc_mo_seq_cst) < 5;
	     ++i)
		(void)xtc_proc_sleep(1000000);
	v->self_drained =
	    xtc_atomic_load_i32(&v->completed, xtc_mo_seq_cst) == 5;
	if (!v->self_drained && v->mode == 0) {
		xtc_atomic_store_i32(&v->unblocked, 1, xtc_mo_seq_cst);
		while ((rc = xtc_batch_resume(v->batch, v->h0)) == XTC_E_DEADLK)
			xtc_yield();
	}
	while ((rc = xtc_batch_shutdown(v->batch, XTC_BATCH_DRAIN))
	       == XTC_E_DEADLK)
		xtc_yield();
	assert(rc == XTC_OK);
}

static void
mt_control_starvation(int mode)
{
	struct starve *v = &g_sv;
	xtc_exec_t *ex;
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		                     .version = XTC_BATCH_VERSION,
		                     .capacity = 1,
		                     .max_active = 1,
		                     .resource_capacity = 1,
		                     .mt_queue_cap = 4,
		                     .submit = sv_submit,
		                     .collect = sv_collect,
		                     .complete = sv_complete,
		                     .cancel_hint = sv_hint };
	pthread_t t;
	xtc_pid_t pid;
	int i;
	memset(v, 0, sizeof *v);
	v->mode = mode;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &ex) == XTC_OK);
	assert(xtc_batch_create_async(xtc_exec_loop(ex, 0), &o, &v->batch)
	       == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(ex, 0), sv_owner, v, NULL, &pid)
	       == XTC_OK);
	assert(pthread_create(&t, NULL, sv_producer, v) == 0);
	assert(xtc_exec_run(ex) == XTC_OK);
	assert(pthread_join(t, NULL) == 0);
	printf("batch-mt: control starvation mode %d: ctl_rc=%d after %d "
	       "AGAIN retries, self_drained=%d hints=%d in_flight=%d "
	       "owner_rc=%d completed=%d\n",
	    mode, v->ctl_rc, v->ctl_tries, v->self_drained,
	    xtc_atomic_load_i32(&v->hints, xtc_mo_seq_cst),
	    xtc_atomic_load_i32(&v->hint_in_flight, xtc_mo_seq_cst),
	    v->owner_rc, xtc_atomic_load_i32(&v->completed, xtc_mo_seq_cst));
	assert(xtc_atomic_load_i32(&v->completed, xtc_mo_seq_cst) == 5);
	for (i = 0; i < 5; ++i)
		assert(v->req[i].completions == 1);
	if (mode == 0) {
		assert(v->ctl_rc == XTC_OK);
		assert(v->self_drained);
		for (i = 0; i < 5; ++i)
			assert(v->req[i].outcome == XTC_OK);
	} else if (mode == 1) {
		assert(v->ctl_rc == XTC_OK);
		assert(xtc_atomic_load_i32(&v->hints, xtc_mo_seq_cst) == 1);
		assert(xtc_atomic_load_i32(&v->hint_in_flight,
		           xtc_mo_seq_cst) == 1);
		assert(v->req[0].outcome == XTC_E_ABORTED);
		for (i = 1; i < 5; ++i)
			assert(v->req[i].outcome == XTC_OK);
	} else {
		assert(v->owner_rc == XTC_OK);
		assert(v->req[1].ran == 0);
		assert(v->req[1].outcome == XTC_E_ABORTED);
		assert(v->req[0].outcome == XTC_OK);
	}
	assert(xtc_batch_destroy(v->batch) == XTC_OK);
	xtc_exec_destroy(ex);
}

/* NIT companion: an owner-loop cancel of an mt handle still in the ring
 * (not yet drained) is applied, not rejected as stale. Pre-run setup is
 * externally serialized, so the owner calls are made from here. */
static void
mt_owner_cancel_in_ring(void)
{
	struct mt_ctx c = { 0 };
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	uint64_t h;
	c.n_req = 1;
	c.req[0].left = 1;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 1 }, &c.exec) == XTC_OK);
	o = mt_opts(&c, 4, 4);
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.batch)
	       == XTC_OK);
	assert(xtc_batch_post(c.batch, &c.req[0], 1, &h) == XTC_OK);
	assert(xtc_batch_cancel(c.batch, h) == XTC_OK);
	assert(xtc_batch_cancel(c.batch, h + 100) == XTC_E_INVAL);
	assert(xtc_proc_spawn(xtc_exec_loop(c.exec, 0), mt_controller_fn, &c,
	    NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	assert(c.req[0].completions == 1 && c.req[0].outcome == XTC_E_ABORTED);
	assert(c.req[0].ran == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_exec_destroy(c.exec);
	puts("batch-mt: owner cancel of an undrained mt handle applied OK");
}

/* ----- 2.4: xtc_batch_post_change / post_recharge / post_preempt ---------- *
 *
 * One async group on one loop, FUTURE ops that the test proc resolves, so
 * every change is pushed at a known point: while op `during_op` is in
 * flight (the driver applies it at the drain before that op's collect).
 * Pool 4 units, 4 slots, 2 active, mt_queue_cap 4, every member submitted
 * at charge 1, so r[0] and r[1] run first.  collect marks a member DONE
 * when its `left` reaches 0 and records the reservation it saw. */
#define CM_N 6
struct cm_req {
	uint64_t h, want, kept, res_seen;
	int left, runs, outcome, completions, refusals;
};
struct cm {
	xtc_exec_t *exec;
	xtc_batch_t *g;
	struct cm_req r[CM_N];
	xtc_promise_t *prom;
	int ops, total, completed, during_op, cancel_first;
	void (*during)(struct cm *);
	void (*in_collect)(struct cm *); /* at op during_op's collect */
	void (*after)(struct cm *);      /* while op during_op + 1 runs */
	void (*on_complete)(struct cm *); /* in each complete callback */
	uint64_t res_at_during; /* reserved_units at op during_op's collect */
};

static uint64_t
cm_reserved(struct cm *c)
{
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	assert(xtc_batch_get_stats(c->g, &s) == XTC_OK);
	return s.reserved_units;
}

static int
cm_submit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct cm *c = user;
	xtc_future_t *f = NULL;
	size_t i;
	for (i = 0; i < n; ++i)
		((struct cm_req *)items[i].request)->runs++;
	assert(xtc_future_create(&c->prom, &f) == XTC_OK);
	exec->kind = XTC_BATCH_EXEC_FUTURE;
	exec->future = f;
	c->ops++;
	return XTC_OK;
}

static int
cm_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct cm *c = user;
	struct cm_req *q;
	uint64_t held = cm_reserved(c);
	size_t i;
	assert(exec_status == XTC_BATCH_EXEC_OK);
	if (c->ops == c->during_op) {
		c->res_at_during = held;
		if (c->in_collect != NULL)
			c->in_collect(c);
	}
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		if (held > q->res_seen)
			q->res_seen = held;
		results[i].state =
		    --q->left <= 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
cm_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct cm *c = user;
	struct cm_req *q = request;
	assert(handle == q->h);
	assert(++q->completions == 1);
	q->outcome = outcome;
	c->completed++;
	if (c->on_complete != NULL)
		c->on_complete(c);
}

static void
cm_refused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	struct cm_req *q = request;
	(void)user;
	assert(handle == q->h);
	q->refusals++;
	q->want = want;
	q->kept = kept;
}

/* The test's proc on the group's loop: resolve each op in turn, running
 * c->during while op c->during_op is in flight, then close. */
static void
cm_resolver(void *arg)
{
	struct cm *c = arg;
	long guard = 0;
	while (c->completed < c->total) {
		assert(++guard < 1000000);
		if (c->prom == NULL) {
			xtc_yield();
			continue;
		}
		if (c->during != NULL && c->ops == c->during_op)
			c->during(c);
		if (c->after != NULL && c->ops == c->during_op + 1)
			c->after(c);
		assert(xtc_promise_set(c->prom, 0, XTC_OK) == XTC_OK);
		c->prom = NULL;
	}
	assert(xtc_batch_shutdown(c->g, XTC_BATCH_DRAIN) == XTC_OK);
}

static xtc_batch_async_opts_t
cm_opts(struct cm *c)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 4,
		.max_active = 2,
		.resource_capacity = 4,
		.mt_queue_cap = 4,
		.submit = cm_submit,
		.collect = cm_collect,
		.complete = cm_complete,
		.charge_refused = cm_refused,
		.user = c };
	return o;
}

/* Create the group and submit r[0..3] at charge 1 with the given lengths;
 * cm_go runs it to the end. */
static void
cm_setup(struct cm *c, const int *left)
{
	xtc_batch_async_opts_t o = cm_opts(c);
	int i;
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &c->exec) == XTC_OK);
	assert(xtc_batch_create_async(xtc_exec_loop(c->exec, 0), &o, &c->g) ==
	    XTC_OK);
	for (i = 0; i < 4; ++i) {
		c->r[i].left = left[i];
		assert(
		    xtc_batch_submit(c->g, &c->r[i], 1, &c->r[i].h) == XTC_OK);
	}
	c->total = 4;
	c->during_op = 1;
}

static void
cm_go(struct cm *c)
{
	xtc_pid_t pid;
	assert(xtc_proc_spawn(xtc_exec_loop(c->exec, 0), cm_resolver, c, NULL,
	           &pid) == XTC_OK);
	assert(xtc_exec_run(c->exec) == XTC_OK);
	assert(c->completed == c->total);
	assert(cm_reserved(c) == 0);
}

static void
cm_end(struct cm *c)
{
	assert(xtc_batch_destroy(c->g) == XTC_OK);
	xtc_exec_destroy(c->exec);
}

/* (a) A growth that fits is applied at the drain, so collect already sees
 * it; one that does not fit is reported once to charge_refused, and the
 * member keeps its charge. */
static void
cm_grow_during(struct cm *c)
{
	uint64_t room = 99;
	/* Two members at charge 1 of a 4-unit pool: 2 units free, read from
	 * the group's own loop as from any thread. */
	assert(xtc_batch_get_free_units(c->g, &room) == XTC_OK);
	assert(room == 2);
	assert(xtc_batch_post_recharge(c->g, c->r[0].h, 3) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[1].h, 2) == XTC_OK);
}

static void
cm_fit_and_refuse(void)
{
	static const int left[4] = { 3, 3, 1, 1 };
	struct cm c = { 0 };
	uint64_t room = 99;
	cm_setup(&c, left);
	assert(xtc_batch_get_free_units(NULL, &room) == XTC_E_INVAL);
	assert(xtc_batch_get_free_units(c.g, NULL) == XTC_E_INVAL);
	assert(xtc_batch_get_free_units(c.g, &room) == XTC_OK && room == 4);
	c.during = cm_grow_during;
	cm_go(&c);
	assert(xtc_batch_get_free_units(c.g, &room) == XTC_OK && room == 4);
	assert(c.res_at_during == 4);
	assert(c.r[0].refusals == 0);
	assert(c.r[1].refusals == 1 && c.r[1].want == 2 && c.r[1].kept == 1);
	assert(c.r[0].outcome == XTC_OK && c.r[1].outcome == XTC_OK);
	cm_end(&c);
	puts("batch-cm: post_recharge applied at the drain; a refusal reported "
	     "once OK");
}

/* (b) V grows to 2 (the pool then holds 3 of 4), a growth of A to 4 is
 * refused, then "preempt V, recharge A to 3" in one vector while V's op
 * is still in flight: A's growth fits only in V's released units, so only
 * the vector's order makes it fit; the later applied recharge supersedes
 * the refusal (none is reported), and V waits again after its collect and
 * comes back first. */
static void
cm_preempt_then_grow(struct cm *c)
{
	xtc_batch_change_t v[2] = {
		{ XTC_BATCH_CHANGE_PREEMPT, c->r[1].h, 0 },
		{ XTC_BATCH_CHANGE_RECHARGE, c->r[0].h, 3 },
	};
	assert(xtc_batch_post_recharge(c->g, c->r[1].h, 2) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[0].h, 4) == XTC_OK);
	assert(xtc_batch_post_change(c->g, v, 2) == XTC_OK);
}

static void
cm_vector_order(void)
{
	static const int left[4] = { 2, 3, 1, 1 };
	struct cm c = { 0 };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	cm_setup(&c, left);
	c.during = cm_preempt_then_grow;
	cm_go(&c);
	assert(c.res_at_during == 3); /* r[0] at 3, r[1] released */
	assert(c.r[0].refusals == 0 && c.r[1].refusals == 0);
	/* r[1] ran in ops 1, 2 and 3: readmitted ahead of r[2] and r[3]. */
	assert(c.r[1].runs == 3 && c.r[1].outcome == XTC_OK);
	assert(xtc_batch_get_stats(c.g, &s) == XTC_OK);
	assert(s.preemptions == 1);
	cm_end(&c);
	puts("batch-cm: preempt then recharge in one vector grows into the "
	     "freed units OK");
}

/* (c) A post_preempt lands while the member's op runs, and its collect says
 * DONE: DONE wins, the member ends once, and its unit, released by the
 * preempt, is not released again.  A fifth request then takes the freed
 * slot and must hold and release its unit like any other (the slot keeps
 * nothing of the preempt). */
static void
cm_preempt_inflight(struct cm *c)
{
	assert(xtc_batch_post_preempt(c->g, c->r[0].h) == XTC_OK);
}

static void
cm_reuse_slot(struct cm *c)
{
	assert(c->r[0].completions == 1);
	c->r[4].left = 1;
	assert(xtc_batch_submit(c->g, &c->r[4], 1, &c->r[4].h) == XTC_OK);
}

static void
cm_done_wins(void)
{
	static const int left[4] = { 1, 2, 1, 1 };
	struct cm c = { 0 };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	cm_setup(&c, left);
	c.during = cm_preempt_inflight;
	c.after = cm_reuse_slot;
	c.total = 5;
	cm_go(&c);
	assert(c.res_at_during == 1);
	assert(c.r[0].runs == 1 && c.r[0].outcome == XTC_OK);
	assert(c.r[4].runs == 1 && c.r[4].outcome == XTC_OK);
	assert(xtc_batch_get_stats(c.g, &s) == XTC_OK);
	assert(s.preemptions == 1 && s.completed == 5);
	cm_end(&c);
	puts("batch-cm: DONE wins over a post_preempt in flight; units "
	     "released once OK");
}

/* (d) A post_cancel, a post_preempt and a post_recharge for one in-flight
 * member, in the same drain, the cancel first or last: the cancel wins,
 * the member ends XTC_E_ABORTED once, no refusal is reported for it, and
 * its unit is released exactly once. */
static void
cm_cancel_mix(struct cm *c)
{
	if (c->cancel_first)
		assert(xtc_batch_post_cancel(c->g, c->r[1].h) == XTC_OK);
	assert(xtc_batch_post_preempt(c->g, c->r[1].h) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[1].h, 4) == XTC_OK);
	if (!c->cancel_first)
		assert(xtc_batch_post_cancel(c->g, c->r[1].h) == XTC_OK);
}

static void
cm_cancel_wins(int cancel_first)
{
	static const int left[4] = { 2, 3, 1, 1 };
	struct cm c = { 0 };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	int i;
	cm_setup(&c, left);
	c.cancel_first = cancel_first;
	c.during = cm_cancel_mix;
	cm_go(&c);
	assert(c.r[1].completions == 1 && c.r[1].outcome == XTC_E_ABORTED);
	assert(c.r[1].runs == 1 && c.r[1].refusals == 0);
	/* A preempt after the cancel is discarded, so it is not counted. */
	assert(xtc_batch_get_stats(c.g, &s) == XTC_OK);
	assert(s.preemptions == (cancel_first ? 0u : 1u));
	for (i = 0; i < 4; ++i)
		assert(i == 1 || c.r[i].outcome == XTC_OK);
	cm_end(&c);
	printf("batch-cm: post_cancel %s post_preempt + post_recharge in one "
	       "drain: the cancel wins OK\n",
	    cancel_first ? "before" : "after");
}

/* (d2) A post_preempt and then a post_cancel land while r[1]'s op runs, and
 * its collect owner-preempts it (allowed in collect): the preempt only
 * requeues the member post_preempt already took back, and the cancel must
 * still end it, ABORTED, without another run. */
static void
cm_preempt_cancel(struct cm *c)
{
	assert(xtc_batch_post_preempt(c->g, c->r[1].h) == XTC_OK);
	assert(xtc_batch_post_cancel(c->g, c->r[1].h) == XTC_OK);
}

static void
cm_owner_preempt(struct cm *c)
{
	assert(xtc_batch_preempt(c->g, c->r[1].h) == XTC_OK);
}

static void
cm_cancel_after_requeue(void)
{
	static const int left[4] = { 2, 3, 1, 1 };
	struct cm c = { 0 };
	int i;
	cm_setup(&c, left);
	c.during = cm_preempt_cancel;
	c.in_collect = cm_owner_preempt;
	cm_go(&c);
	assert(c.r[1].completions == 1 && c.r[1].outcome == XTC_E_ABORTED);
	assert(c.r[1].runs == 1);
	for (i = 0; i < 4; ++i)
		assert(i == 1 || c.r[i].outcome == XTC_OK);
	cm_end(&c);
	puts("batch-cm: a post_cancel survives an owner preempt in collect of "
	     "a member post_preempt took back OK");
}

/* (d3) A drain can meet a member that has ended but not yet been
 * delivered: r[0] and r[1] end DONE in one collect, which pushes a
 * post_recharge for each, and the first complete callback calls the owner
 * xtc_batch_recharge for a handle it does not know, which drains the ring
 * (as it would to find an xtc_batch_post handle).  The change for the member
 * still waiting for its complete is discarded: no refusal, no units.
 * Two new requests then take both freed slots, and neither may be told
 * of a refusal it never asked for. */
static void
cm_push_for_ended(struct cm *c)
{
	assert(xtc_batch_post_recharge(c->g, c->r[0].h, 4) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[1].h, 4) == XTC_OK);
}

static void
cm_drain_in_complete(struct cm *c)
{
	if (c->completed == 1)
		assert(xtc_batch_recharge(c->g, 1000, 1) == XTC_E_INVAL);
}

static void
cm_reuse_both(struct cm *c)
{
	int i;
	for (i = 4; i < 6; ++i) {
		c->r[i].left = 1;
		assert(
		    xtc_batch_submit(c->g, &c->r[i], 1, &c->r[i].h) == XTC_OK);
	}
}

static void
cm_ended_not_delivered(void)
{
	static const int left[4] = { 1, 1, 1, 1 };
	struct cm c = { 0 };
	int i;
	cm_setup(&c, left);
	c.in_collect = cm_push_for_ended;
	c.on_complete = cm_drain_in_complete;
	c.after = cm_reuse_both;
	c.total = 6;
	cm_go(&c);
	for (i = 0; i < 6; ++i)
		assert(c.r[i].refusals == 0 && c.r[i].outcome == XTC_OK);
	cm_end(&c);
	puts("batch-cm: a change for an ended, undelivered member is "
	     "discarded OK");
}

/* (e) A completion and a change in the same boundary, and a handle that
 * is gone: r[0] ends DONE in op 1; during op 2 a preempt and a recharge
 * for it (its complete already ran) and for a never-issued handle are
 * discarded, with no callback and no change to the pool.  A refused
 * growth whose member then ends is not reported. */
static void
cm_gone(struct cm *c)
{
	xtc_batch_change_t v[3] = {
		{ XTC_BATCH_CHANGE_PREEMPT, c->r[0].h, 0 },
		{ XTC_BATCH_CHANGE_RECHARGE, c->r[0].h, 4 },
		{ XTC_BATCH_CHANGE_RECHARGE, 1000, 1 },
	};
	assert(c->r[0].completions == 1);
	assert(xtc_batch_post_change(c->g, v, 3) == XTC_OK);
	/* r[1] (running its last step) asks for more than is free. */
	assert(xtc_batch_post_recharge(c->g, c->r[1].h, 4) == XTC_OK);
}

static void
cm_gone_handle(void)
{
	static const int left[4] = { 1, 2, 1, 1 };
	struct cm c = { 0 };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	int i;
	cm_setup(&c, left);
	c.during = cm_gone;
	c.during_op = 2;
	cm_go(&c);
	assert(c.res_at_during == 2); /* r[1] and r[2], at 1 each */
	for (i = 0; i < 4; ++i)
		assert(c.r[i].refusals == 0 && c.r[i].outcome == XTC_OK);
	assert(c.r[0].runs == 1);
	assert(xtc_batch_get_stats(c.g, &s) == XTC_OK);
	assert(s.preemptions == 0);
	cm_end(&c);
	puts("batch-cm: changes for a gone or never-issued handle discarded; "
	     "a refusal of a member that ended is dropped OK");
}

/* (f) Preempt and recharge of a WAITING member and of a hand-in held for
 * a slot: a preempt is a no-op, a recharge sets the charge it will be
 * admitted at (r[3] at 4 must wait until the pool is empty). */
static void
cm_waiting(struct cm *c)
{
	assert(xtc_batch_post_preempt(c->g, c->r[2].h) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[3].h, 4) == XTC_OK);
	assert(xtc_batch_post_recharge(c->g, c->r[4].h, 2) == XTC_OK);
}

static void
cm_waiting_and_held(void)
{
	static const int left[4] = { 2, 2, 1, 1 };
	struct cm c = { 0 };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	int i;
	cm_setup(&c, left);
	/* A fifth request, held: every slot is taken. */
	c.r[4].left = 1;
	assert(xtc_batch_post(c.g, &c.r[4], 1, &c.r[4].h) == XTC_OK);
	c.total = 5;
	c.during = cm_waiting;
	cm_go(&c);
	for (i = 0; i < CM_N; ++i)
		assert(c.r[i].refusals == 0 && c.r[i].outcome == XTC_OK);
	assert(c.r[2].runs == 1);
	/* r[3] at 4 units ran alone. */
	assert(c.r[3].res_seen == 4);
	assert(xtc_batch_get_stats(c.g, &s) == XTC_OK);
	assert(s.preemptions == 0);
	cm_end(&c);
	puts("batch-cm: post_preempt of a waiting member is a no-op; "
	     "post_recharge of a waiting or held member sets its admission "
	     "charge OK");
}

/* (g) The argument contract, the 2.3-sized options, and a finished
 * driver. */
static void
cm_contract(void)
{
	struct cm c = { 0 };
	xtc_batch_async_opts_t o = cm_opts(&c);
	xtc_batch_change_t v[3] = {
		{ XTC_BATCH_CHANGE_PREEMPT, 1, 0 },
		{ XTC_BATCH_CHANGE_PREEMPT, 2, 0 },
		{ XTC_BATCH_CHANGE_PREEMPT, 3, 0 },
	};
	xtc_batch_t *g0, *g1;
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &c.exec) == XTC_OK);
	/* A 2.3-sized struct (ending at user) is accepted, with no
	 * charge_refused: recharges are NOSYS, preempts work. */
	o.size = offsetof(xtc_batch_async_opts_t, charge_refused);
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &g0) ==
	    XTC_OK);
	assert(xtc_batch_post_recharge(g0, 1, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_preempt(g0, 1) == XTC_OK);
	o.size = sizeof(o) - 1;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &g1) ==
	    XTC_E_INVAL);
	o.size = sizeof(o);
	o.mt_queue_cap = 0;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &g1) ==
	    XTC_OK);
	assert(xtc_batch_post_change(g1, v, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_recharge(g1, 1, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_preempt(g1, 1) == XTC_E_NOSYS);
	o.mt_queue_cap = 2;
	assert(xtc_batch_create_async(xtc_exec_loop(c.exec, 0), &o, &c.g) ==
	    XTC_OK);
	assert(xtc_batch_post_change(NULL, v, 1) == XTC_E_INVAL);
	assert(xtc_batch_post_change(c.g, NULL, 1) == XTC_E_INVAL);
	assert(xtc_batch_post_change(c.g, NULL, 0) == XTC_OK);
	assert(xtc_batch_post_change(c.g, v, 3) == XTC_E_RANGE);
	assert(xtc_batch_post_recharge(c.g, 1, 0) == XTC_E_INVAL);
	assert(xtc_batch_post_recharge(c.g, 1, 5) == XTC_E_RANGE);
	assert(xtc_batch_post_recharge(c.g, 0, 1) == XTC_E_INVAL);
	assert(xtc_batch_post_preempt(c.g, 0) == XTC_E_INVAL);
	v[1].op = (enum xtc_batch_change_op)7;
	assert(xtc_batch_post_change(c.g, v, 2) == XTC_E_INVAL);
	v[1].op = XTC_BATCH_CHANGE_PREEMPT;
	/* Two records fill the control pool; a two-change vector then
	 * gets AGAIN and takes nothing (one-change calls still fit after
	 * the drain). */
	assert(xtc_batch_post_change(c.g, v, 2) == XTC_OK);
	assert(xtc_batch_post_preempt(c.g, 3) == XTC_E_AGAIN);
	assert(xtc_batch_shutdown(g0, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_batch_shutdown(g1, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_batch_shutdown(c.g, XTC_BATCH_CANCEL) == XTC_OK);
	assert(xtc_exec_run(c.exec) == XTC_OK);
	/* The driver has finished: every handle is stale. */
	assert(xtc_batch_post_recharge(c.g, 1, 1) == XTC_E_INVAL);
	assert(xtc_batch_post_preempt(c.g, 1) == XTC_E_INVAL);
	assert(xtc_batch_destroy(g0) == XTC_OK);
	assert(xtc_batch_destroy(g1) == XTC_OK);
	cm_end(&c);
	puts("batch-cm: post_change argument contract, 2.3-sized opts, "
	     "finished driver OK");
}

/* (h) Stress: 8 plain threads hammer post_recharge, post_preempt and
 * post_change at the members of a running group while a ninth resolves
 * nothing (SYNC ops), and read the free units the way a planner would
 * (xtc_batch_get_free_units, never above the pool).  Every member
 * completes once, the reservation never passes the pool, and it is 0 at
 * the end.  Run under TSan for the data race check. */
#define ST_MEMBERS 16
#define ST_THREADS 8
struct st_ctx {
	xtc_batch_t *g;
	uint64_t h[ST_MEMBERS];
	int left[ST_MEMBERS], completions[ST_MEMBERS];
	int completed, stop, refusals, over;
	int free_over; /* xtc_atomic: a free-units read above the pool */
	uint64_t pool;
};
static struct st_ctx g_st;

static int
st_submit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	(void)items;
	(void)n;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	return XTC_OK;
}

static int
st_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	size_t i;
	int *left;
	(void)exec_status;
	(void)user;
	assert(xtc_batch_get_stats(g_st.g, &s) == XTC_OK);
	if (s.reserved_units > g_st.pool)
		g_st.over++;
	for (i = 0; i < n; ++i) {
		left = items[i].request;
		results[i].state =
		    --*left <= 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
st_complete(uint64_t handle, void *request, int outcome, void *user)
{
	int k = (int)((int *)request - g_st.left);
	(void)handle;
	(void)user;
	assert(outcome == XTC_OK);
	assert(++g_st.completions[k] == 1);
	(void)xtc_atomic_fetch_add_i32(&g_st.completed, 1, xtc_mo_release);
}

static void
st_refused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	(void)handle;
	(void)request;
	(void)want;
	(void)kept;
	(void)user;
	g_st.refusals++;
}

static void *
st_thread(void *arg)
{
	uintptr_t t = (uintptr_t)arg;
	uint64_t x = 0x9E3779B97F4A7C15ull * (t + 1);
	xtc_batch_change_t v[2];
	uint64_t room;
	int rc;
	while (!xtc_atomic_load_i32(&g_st.stop, xtc_mo_acquire)) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		assert(xtc_batch_get_free_units(g_st.g, &room) == XTC_OK);
		if (room > g_st.pool)
			xtc_atomic_store_i32(&g_st.free_over, 1, xtc_mo_relaxed);
		v[0].handle = g_st.h[x % ST_MEMBERS];
		v[1].handle = g_st.h[(x >> 8) % ST_MEMBERS];
		v[0].op = XTC_BATCH_CHANGE_PREEMPT;
		v[0].charge = 0;
		v[1].op = XTC_BATCH_CHANGE_RECHARGE;
		v[1].charge = 1 + (x >> 16) % g_st.pool;
		switch ((x >> 24) % 3) {
		case 0:
			rc = xtc_batch_post_change(g_st.g, v, 2);
			break;
		case 1:
			rc = xtc_batch_post_preempt(g_st.g, v[0].handle);
			break;
		default:
			rc = xtc_batch_post_recharge(g_st.g, v[1].handle,
			    v[1].charge);
			break;
		}
		assert(rc == XTC_OK || rc == XTC_E_AGAIN || rc == XTC_E_INVAL);
		if (rc == XTC_E_AGAIN)
			sched_yield();
	}
	return NULL;
}

static void
st_closer(void *arg)
{
	(void)arg;
	while (
	    xtc_atomic_load_i32(&g_st.completed, xtc_mo_acquire) < ST_MEMBERS)
		xtc_yield();
	/* Stop the producers first: _mt changes are accepted until the
	 * driver ends, and it ends only once no producer is inside one. */
	xtc_atomic_store_i32(&g_st.stop, 1, xtc_mo_release);
	assert(xtc_batch_shutdown(g_st.g, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
cm_stress(void)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = ST_MEMBERS,
		.max_active = 4,
		.resource_capacity = 6,
		.mt_queue_cap = 32,
		.submit = st_submit,
		.collect = st_collect,
		.complete = st_complete,
		.charge_refused = st_refused };
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	xtc_exec_t *exec;
	pthread_t th[ST_THREADS];
	xtc_pid_t pid;
	uintptr_t t;
	int i;
	memset(&g_st, 0, sizeof g_st);
	g_st.pool = o.resource_capacity;
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &exec) == XTC_OK);
	assert(xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &g_st.g) ==
	    XTC_OK);
	for (i = 0; i < ST_MEMBERS; ++i) {
		g_st.left[i] = 200 + 13 * i;
		assert(xtc_batch_submit(g_st.g, &g_st.left[i], 1, &g_st.h[i]) ==
		    XTC_OK);
	}
	assert(xtc_proc_spawn(xtc_exec_loop(exec, 0), st_closer, NULL, NULL,
	           &pid) == XTC_OK);
	for (t = 0; t < ST_THREADS; ++t)
		assert(pthread_create(&th[t], NULL, st_thread, (void *)t) == 0);
	assert(xtc_exec_run(exec) == XTC_OK);
	for (t = 0; t < ST_THREADS; ++t)
		assert(pthread_join(th[t], NULL) == 0);
	assert(g_st.completed == ST_MEMBERS && g_st.over == 0);
	assert(g_st.free_over == 0);
	assert(xtc_batch_get_stats(g_st.g, &s) == XTC_OK);
	assert(s.reserved_units == 0 && s.completed == ST_MEMBERS);
	assert(xtc_batch_destroy(g_st.g) == XTC_OK);
	xtc_exec_destroy(exec);
	printf("batch-cm: %d threads x post_change: %" PRIu64
	       " preemptions, %d refusals, reservation within the pool OK\n",
	    ST_THREADS, s.preemptions, g_st.refusals);
}

/* (i) Liveness of XTC_E_AGAIN.  A change pushed while an op runs gives no
 * wake while half the control records are free, so records can be out
 * with nothing to bring them back before the op ends.  A planner on the
 * thread that completes the op, which backs off and retries on AGAIN,
 * must still get through before it completes the op: a refused call wakes
 * the driver to return them, and every wake reaches a FENCE await (it
 * parks in xtc_proc_wait_fd, which a notify does not end).  Pool 4, two
 * members at charge 1, mt_queue_cap 4, one op held open by a plain
 * thread T, which completes it only after its calls.  Modes:
 *   AG_SINGLES  41 post_preempt calls, each queued within AG_BOUND;
 *   AG_VECTOR   a post_preempt (3 records free: no wake), then a vector of
 *               all 4 records;
 *   AG_CANCEL   the singles, then a post_cancel of the other member;
 *   AG_COLLECT  one post_recharge (3 records free: no wake), then the op
 *               completes: on a FENCE op nothing but the drain before
 *               collect applies it, and collect must see it;
 *   AG_SLOTS    the loop's XTC_RES_CHAN_SLOTS capped one above its use,
 *               a post_preempt (no wake) takes that slot, and a second one,
 *               whose ring push the cap refuses, must get through: its
 *               refusal wakes the driver, whose drain frees the slot. */
enum { AG_SINGLES, AG_VECTOR, AG_CANCEL, AG_COLLECT, AG_SLOTS };
#define AG_BOUND 5.0 /* seconds a call may stay refused */
struct ag {
	xtc_batch_t *g;
	uint64_t h[2], seen;
	xtc_promise_t *prom;
	xtc_res_t *res;
	int efd, fence, mode, ops, collects, stop, outcome[2];
};
static struct ag g_ag;

static int
ag_submit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	xtc_future_t *f = NULL;
	(void)items;
	(void)n;
	(void)user;
	if (g_ag.fence) {
		exec->kind = XTC_BATCH_EXEC_FENCE;
		exec->fence_fd = g_ag.efd;
	} else {
		assert(xtc_future_create(&g_ag.prom, &f) == XTC_OK);
		exec->kind = XTC_BATCH_EXEC_FUTURE;
		exec->future = f;
	}
	/* The cap is plain data the loop reads, so it is set here and reset
	 * in ag_collect, on the driver's thread; T reads it only after the
	 * release below. */
	if (g_ag.mode == AG_SLOTS)
		xtc_res_set_cap(g_ag.res, XTC_RES_CHAN_SLOTS,
		    xtc_res_used(g_ag.res, XTC_RES_CHAN_SLOTS) + 1);
	xtc_atomic_fetch_add_i32(&g_ag.ops, 1, xtc_mo_release);
	return XTC_OK;
}

static int
ag_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	size_t i;
	(void)items;
	(void)user;
	assert(exec_status == XTC_BATCH_EXEC_OK);
	if (g_ag.mode == AG_SLOTS)
		xtc_res_set_cap(g_ag.res, XTC_RES_CHAN_SLOTS, 0);
	if (g_ag.collects++ == 0) {
		xtc_batch_stats_t s = { .size = sizeof(s),
			.version = XTC_BATCH_VERSION };
		assert(xtc_batch_get_stats(g_ag.g, &s) == XTC_OK);
		g_ag.seen = s.reserved_units;
	}
	for (i = 0; i < n; ++i)
		results[i].state = XTC_BATCH_DONE;
	return XTC_OK;
}

static void
ag_complete(uint64_t handle, void *request, int outcome, void *user)
{
	(void)request;
	(void)user;
	g_ag.outcome[handle == g_ag.h[0] ? 0 : 1] = outcome;
	if (g_ag.outcome[0] != 1 && g_ag.outcome[1] != 1)
		xtc_atomic_store_i32(&g_ag.stop, 1, xtc_mo_release);
}

static void
ag_refused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	(void)handle;
	(void)request;
	(void)want;
	(void)kept;
	(void)user;
	assert(0); /* every growth here fits */
}

/* Retry fn's call until it is queued, backing off as a plain thread
 * should (yield the CPU), and fail if it stays refused for AG_BOUND. */
static void
ag_retry(int (*fn)(void), const char *what)
{
	double t0 = oc_now();
	int rc;
	while ((rc = fn()) == XTC_E_AGAIN && oc_now() - t0 < AG_BOUND)
		sched_yield();
	if (rc != XTC_OK)
		fprintf(stderr,
		    "batch-cm: %s stayed refused (rc %d) while the "
		    "op ran\n",
		    what, rc);
	assert(rc == XTC_OK);
}

static int
ag_preempt1(void)
{
	return xtc_batch_post_preempt(g_ag.g, g_ag.h[1]);
}

static int
ag_vector(void)
{
	xtc_batch_change_t v[4];
	int i;
	for (i = 0; i < 4; ++i)
		v[i] = (xtc_batch_change_t) { XTC_BATCH_CHANGE_PREEMPT,
			g_ag.h[1], 0 };
	return xtc_batch_post_change(g_ag.g, v, 4);
}

static int
ag_cancel0(void)
{
	return xtc_batch_post_cancel(g_ag.g, g_ag.h[0]);
}

/* T: wait for the op, let the driver park in its await, make the calls,
 * then complete the op. */
static void *
ag_thread(void *arg)
{
	uint64_t one = 1;
	int i;
	(void)arg;
	(void)one;
	while (xtc_atomic_load_i32(&g_ag.ops, xtc_mo_acquire) == 0)
		usleep(1000);
	usleep(50000);
	switch (g_ag.mode) {
	case AG_VECTOR:
		assert(ag_preempt1() == XTC_OK);
		ag_retry(ag_vector, "a 4-change vector");
		break;
	case AG_COLLECT:
		assert(xtc_batch_post_recharge(g_ag.g, g_ag.h[0], 3) == XTC_OK);
		usleep(50000);
		break;
	case AG_SLOTS:
		/* ag_submit capped the slots, on the driver's thread. */
		assert(ag_preempt1() == XTC_OK);
		ag_retry(ag_preempt1, "a post_preempt refused a channel slot");
		break;
	default:
		for (i = 0; i < 41; ++i)
			ag_retry(ag_preempt1, "a post_preempt");
		if (g_ag.mode == AG_CANCEL)
			ag_retry(ag_cancel0, "a post_cancel");
		break;
	}
#if defined(__linux__) && defined(XTC_HAVE_ACCEL)
	if (g_ag.fence)
		assert(
		    write(g_ag.efd, &one, sizeof one) == (ssize_t)sizeof one);
	else
#endif
		assert(xtc_promise_set(g_ag.prom, 0, XTC_OK) == XTC_OK);
	return NULL;
}

static void
ag_closer(void *arg)
{
	(void)arg;
	while (!xtc_atomic_load_i32(&g_ag.stop, xtc_mo_acquire))
		(void)xtc_proc_sleep(1000000);
	assert(xtc_batch_shutdown(g_ag.g, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
cm_again(int fence, int mode)
{
	static const char *names[] = { "41 single changes",
		"a full vector after a no-wake change", "then a post_cancel",
		"collect sees a no-wake change",
		"a push refused a channel slot" };
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 2,
		.max_active = 2,
		.resource_capacity = 4,
		.mt_queue_cap = 4,
		.submit = ag_submit,
		.collect = ag_collect,
		.complete = ag_complete,
		.charge_refused = ag_refused };
	xtc_exec_t *exec;
	pthread_t t;
	xtc_pid_t pid;
	memset(&g_ag, 0, sizeof g_ag);
	g_ag.fence = fence;
	g_ag.mode = mode;
	g_ag.outcome[0] = g_ag.outcome[1] = 1;
	g_ag.efd = -1;
#if defined(__linux__) && defined(XTC_HAVE_ACCEL)
	if (fence)
		assert((g_ag.efd = eventfd(0, EFD_NONBLOCK)) >= 0);
#else
	if (fence) {
		puts("batch-cm: AGAIN liveness, FENCE skipped (no eventfd)");
		return;
	}
#endif
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &exec) == XTC_OK);
	g_ag.res = xtc_loop_res(xtc_exec_loop(exec, 0));
	assert(xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &g_ag.g) ==
	    XTC_OK);
	assert(xtc_batch_submit(g_ag.g, NULL, 1, &g_ag.h[0]) == XTC_OK);
	assert(xtc_batch_submit(g_ag.g, NULL, 1, &g_ag.h[1]) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(exec, 0), ag_closer, NULL, NULL,
	           &pid) == XTC_OK);
	assert(pthread_create(&t, NULL, ag_thread, NULL) == 0);
	assert(xtc_exec_run(exec) == XTC_OK);
	assert(pthread_join(t, NULL) == 0);
	assert(g_ag.collects == 1);
	assert(g_ag.seen == (mode == AG_COLLECT ? 4u : 1u));
	assert(g_ag.outcome[0] == (mode == AG_CANCEL ? XTC_E_ABORTED : XTC_OK));
	assert(g_ag.outcome[1] == XTC_OK);
	assert(xtc_batch_destroy(g_ag.g) == XTC_OK);
	xtc_exec_destroy(exec);
#if defined(__linux__) && defined(XTC_HAVE_ACCEL)
	if (g_ag.efd >= 0)
		(void)close(g_ag.efd);
#endif
	printf("batch-cm: AGAIN liveness, %s: %s OK\n",
	    fence ? "FENCE" : "FUTURE", names[mode]);
}

/* (j) A drain takes only what was on the ring when it started.  A
 * callback at the injection point inside the drain pushes a new record
 * for every one the drain takes, as producers on other threads that
 * refill the ring as fast as it drains would.  The driver must still
 * reach each collect after a bounded number of records; an unbounded
 * drain stays in one drain until the callback stops at DB_PUSHES. */
#define DB_PUSHES 5000
static struct {
	xtc_batch_t *g;
	int pushes, since, max_since, collects, completed;
} g_db;

static void
db_take(const char *name, void *user)
{
	(void)name;
	(void)user;
	g_db.since++;
	/* A never-issued handle: the driver discards the change. */
	if (g_db.pushes < DB_PUSHES &&
	    xtc_batch_post_preempt(g_db.g, 1000000) == XTC_OK)
		g_db.pushes++;
}

static int
db_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	size_t i;
	int *left;
	(void)exec_status;
	(void)user;
	if (g_db.since > g_db.max_since)
		g_db.max_since = g_db.since;
	g_db.since = 0;
	g_db.collects++;
	for (i = 0; i < n; ++i) {
		left = items[i].request;
		results[i].state =
		    --*left <= 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
db_complete(uint64_t handle, void *request, int outcome, void *user)
{
	(void)handle;
	(void)request;
	(void)user;
	assert(outcome == XTC_OK);
	g_db.completed++;
}

static void
db_closer(void *arg)
{
	(void)arg;
	while (g_db.completed < 2)
		xtc_yield();
	assert(xtc_batch_shutdown(g_db.g, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
cm_drain_bound(void)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 2,
		.max_active = 2,
		.resource_capacity = 2,
		.mt_queue_cap = 4,
		.submit = st_submit,
		.collect = db_collect,
		.complete = db_complete,
		.charge_refused = st_refused };
	xtc_exec_t *exec;
	xtc_pid_t pid;
	int left[2] = { 50, 50 }, i;
	uint64_t h;
	memset(&g_db, 0, sizeof g_db);
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &exec) == XTC_OK);
	assert(xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &g_db.g) ==
	    XTC_OK);
	for (i = 0; i < 2; ++i)
		assert(xtc_batch_submit(g_db.g, &left[i], 1, &h) == XTC_OK);
	/* The first record; the callback keeps one on the ring from then
	 * on. */
	assert(xtc_batch_post_preempt(g_db.g, 1000000) == XTC_OK);
	assert(
	    xtc_inject_attach("batch.mt.drain.take", db_take, NULL) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(exec, 0), db_closer, NULL, NULL,
	           &pid) == XTC_OK);
	assert(xtc_exec_run(exec) == XTC_OK);
	assert(xtc_inject_detach("batch.mt.drain.take") == XTC_OK);
	if (g_db.max_since > 2 * (int)o.mt_queue_cap)
		fprintf(stderr,
		    "batch-cm: one drain took %d records while producers "
		    "refilled the ring\n",
		    g_db.max_since);
	assert(g_db.collects == 50 && g_db.pushes > 0);
	assert(g_db.max_since <= 2 * (int)o.mt_queue_cap);
	assert(xtc_batch_destroy(g_db.g) == XTC_OK);
	xtc_exec_destroy(exec);
	printf("batch-cm: a drain is bounded while the ring refills (at most "
	       "%d records between collects) OK\n",
	    g_db.max_since);
}

/* (k) A change wakes the driver out of a FENCE wait only.  A collect
 * callback parks in xtc_proc_wait_fd on a pipe nobody writes, as an
 * application callback may, while a plain thread pushes post_recharge
 * every few milliseconds.  No op is outstanding during collect, so each
 * change wakes the driver's loop, but none may end the callback's own
 * wait: every wait must last until its timeout. */
#define CQ_CHANGES 20
static struct {
	xtc_batch_t *g;
	uint64_t h;
	int fd[2], in_collect, stop, waits, stray;
} g_cq;

static int
cq_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	uint32_t rev = 0;
	int rc;
	(void)items;
	(void)exec_status;
	(void)user;
	(void)n;
	xtc_atomic_store_i32(&g_cq.in_collect, 1, xtc_mo_release);
	rc = xtc_proc_wait_fd(g_cq.fd[0], XTC_IO_READABLE | XTC_WAIT_FD_ONLY,
	    50000000, &rev);
	g_cq.waits++;
	if (rc == XTC_OK && rev == 0)
		g_cq.stray++;
	results[0].state = xtc_atomic_load_i32(&g_cq.stop, xtc_mo_acquire) ?
	    XTC_BATCH_DONE :
	    XTC_BATCH_CONTINUE;
	return XTC_OK;
}

static void
cq_complete(uint64_t handle, void *request, int outcome, void *user)
{
	(void)handle;
	(void)request;
	(void)user;
	assert(outcome == XTC_OK);
}

static void *
cq_thread(void *arg)
{
	struct timespec pace = { 0, 5000000 };
	int i;
	(void)arg;
	while (!xtc_atomic_load_i32(&g_cq.in_collect, xtc_mo_acquire))
		usleep(1000);
	for (i = 0; i < CQ_CHANGES; ++i) {
		assert(xtc_batch_post_recharge(g_cq.g, g_cq.h, 1 + (i & 1)) ==
		    XTC_OK);
		(void)nanosleep(&pace, NULL);
	}
	xtc_atomic_store_i32(&g_cq.stop, 1, xtc_mo_release);
	return NULL;
}

static void
cm_callback_wait_quiet(void)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 1,
		.max_active = 1,
		.resource_capacity = 4,
		.mt_queue_cap = 32, /* room for every change: no AGAIN */
		.submit = st_submit,
		.collect = cq_collect,
		.complete = cq_complete,
		.charge_refused = st_refused };
	xtc_exec_t *exec;
	pthread_t t;
	memset(&g_cq, 0, sizeof g_cq);
	assert(pipe(g_cq.fd) == 0);
	assert(xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                                sizeof(xtc_exec_opts_t),
	                           .n_loops = 1 },
	           &exec) == XTC_OK);
	assert(xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &g_cq.g) ==
	    XTC_OK);
	assert(xtc_batch_submit(g_cq.g, NULL, 1, &g_cq.h) == XTC_OK);
	assert(pthread_create(&t, NULL, cq_thread, NULL) == 0);
	assert(xtc_batch_shutdown(g_cq.g, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_exec_run(exec) == XTC_OK);
	assert(pthread_join(t, NULL) == 0);
	if (g_cq.stray != 0)
		fprintf(stderr,
		    "batch-cm: %d of %d callback waits ended by a change's "
		    "stray wake\n",
		    g_cq.stray, g_cq.waits);
	assert(g_cq.stray == 0);
	assert(xtc_batch_destroy(g_cq.g) == XTC_OK);
	xtc_exec_destroy(exec);
	(void)close(g_cq.fd[0]);
	(void)close(g_cq.fd[1]);
	printf("batch-cm: %d changes never end a callback's own wait (%d "
	       "waits) OK\n",
	    CQ_CHANGES, g_cq.waits);
}

static void
cm_tests(void)
{
	cm_fit_and_refuse();
	cm_vector_order();
	cm_done_wins();
	cm_cancel_wins(1);
	cm_cancel_wins(0);
	cm_cancel_after_requeue();
	cm_ended_not_delivered();
	cm_gone_handle();
	cm_waiting_and_held();
	cm_contract();
	cm_again(0, AG_SINGLES);
	cm_again(0, AG_VECTOR);
	cm_again(1, AG_SINGLES);
	cm_again(1, AG_CANCEL);
	cm_again(1, AG_COLLECT);
	cm_again(0, AG_SLOTS);
	cm_callback_wait_quiet();
	cm_drain_bound();
	cm_stress();
}

static void
mt_tests(void)
{
	mt_disabled();
	mt_overflow();
	mt_multiproducer();
	mt_full_hold();
	mt_closed();
	mt_handle_exhaustion();
	mt_contended_pool();
	mt_stale_cancels();
	mt_cancel_in_ring();
	mt_control_starvation(0);
	mt_control_starvation(1);
	mt_control_starvation(2);
	mt_owner_cancel_in_ring();
	cm_tests();
}

/* ----- placement helpers (S3) ---------------------------------------- */

/* loop_for_device: a probed device (or a synthesized renderD128 when the
 * host reports none) must map to a VALID loop index and XTC_OK, never a
 * garbage/out-of-range index. On every single-NUMA local host the device
 * numa_node reads -1 (or the host is single-node), so the documented
 * loop-0 fallback is the correct answer -- not a failure. NULL args give
 * XTC_E_INVAL. */
static void
placement_loop_for_device(void)
{
	xtc_exec_t *exec;
	xtc_accel_dev_t devs[8];
	xtc_accel_dev_t synth;
	int n_found = 0, n_loops, idx, i, rc;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &exec) == XTC_OK);
	n_loops = xtc_exec_n_loops(exec);
	assert(n_loops == 3);
	/* NULL-arg validation. */
	assert(xtc_batch_loop_for_device(NULL, &synth, &idx) == XTC_E_INVAL);
	assert(xtc_batch_loop_for_device(exec, NULL, &idx) == XTC_E_INVAL);
	assert(xtc_accel_probe(NULL, 0, &n_found) == XTC_OK);
	memset(devs, 0, sizeof devs);
	if (n_found > 0) {
		int got = n_found > 8 ? 8 : n_found;
		assert(xtc_accel_probe(devs, 8, &n_found) == XTC_OK);
		for (i = 0; i < got; ++i) {
			idx = -42;
			rc = xtc_batch_loop_for_device(exec, &devs[i], &idx);
			assert(rc == XTC_OK);
			assert(idx >= 0 && idx < n_loops);
		}
	}
	/* Always exercise the sysfs read + fallback with a synthesized
	 * device, so the path is covered even on a host with no GPU/NPU. */
	memset(&synth, 0, sizeof synth);
	synth.kind = XTC_ACCEL_KIND_GPU;
	snprintf(synth.name, sizeof synth.name, "renderD128");
	snprintf(synth.node, sizeof synth.node, "/dev/dri/renderD128");
	idx = -42;
	rc = xtc_batch_loop_for_device(exec, &synth, &idx);
	assert(rc == XTC_OK);
	assert(idx >= 0 && idx < n_loops); /* valid index, never garbage */
	/* A bogus device name is unknown topology -> loop 0 fallback, XTC_OK. */
	memset(&synth, 0, sizeof synth);
	snprintf(synth.name, sizeof synth.name, "nonsense");
	idx = -42;
	assert(xtc_batch_loop_for_device(exec, &synth, &idx) == XTC_OK);
	assert(idx == 0);
	xtc_exec_destroy(exec);
	puts("batch-place: loop_for_device valid index + loop-0 fallback OK");
}

/* loop_for_device on a host of two NUMA nodes whose device is on node 1
 * (both test-only seams: this host may have one node and no device).  A
 * loop whose node is unknown never matches, so an unplaced executor
 * answers loop 0 before its run; a loop the placement plan put on node 1
 * matches before the executor has run, which is when a group is
 * created; and at run time, code on a loop sees the node a started
 * carrier recorded, so a group created then is placed too. */
extern void __xtc_batch_place_host(int nodes, int dev_node);
extern void __xtc_exec_loop_node_set(xtc_exec_t *e, int idx, int node);

struct place_rt {
	xtc_exec_t *exec;
	int idx;
	int loop0_set; /* xtc_atomic */
};

/* On loop 0, after its carrier recorded its node: say it is node 0. */
static void
place_rt_loop0(void *arg)
{
	struct place_rt *p = arg;
	__xtc_exec_loop_node_set(p->exec, 0, 0);
	xtc_atomic_store_i32(&p->loop0_set, 1, xtc_mo_release);
}

/* On loop 1: say its carrier is on node 1, then ask, as code creating a
 * group at run time would. */
static void
place_rt_loop1(void *arg)
{
	struct place_rt *p = arg;
	xtc_accel_dev_t dev;
	memset(&dev, 0, sizeof dev);
	snprintf(dev.name, sizeof dev.name, "renderD128");
	while (!xtc_atomic_load_i32(&p->loop0_set, xtc_mo_acquire))
		(void)xtc_proc_sleep(100 * 1000);
	__xtc_exec_loop_node_set(p->exec, 1, 1);
	assert(xtc_batch_loop_for_device(p->exec, &dev, &p->idx) == XTC_OK);
}

static void
placement_numa(void)
{
	xtc_exec_t *exec;
	xtc_accel_dev_t dev;
	struct place_rt rt = { NULL, -42, 0 };
	int idx;
	memset(&dev, 0, sizeof dev);
	snprintf(dev.name, sizeof dev.name, "renderD128");
	__xtc_batch_place_host(2, 1);
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 3 }, &exec) == XTC_OK);
	idx = -42;
	assert(xtc_batch_loop_for_device(exec, &dev, &idx) == XTC_OK);
	assert(idx == 0); /* no loop's node is known yet */
	__xtc_exec_loop_node_set(exec, 2, 1);
	idx = -42;
	assert(xtc_batch_loop_for_device(exec, &dev, &idx) == XTC_OK);
	if (idx != 2) {
		fprintf(stderr,
		    "FAIL: a loop placed on the device's node before "
		    "the run was not chosen (loop %d, want 2)\n",
		    idx);
		exit(1);
	}
	xtc_exec_destroy(exec);
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &rt.exec) ==
	    XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(rt.exec, 0), place_rt_loop0, &rt,
	           NULL, NULL) == XTC_OK);
	assert(xtc_proc_spawn(xtc_exec_loop(rt.exec, 1), place_rt_loop1, &rt,
	           NULL, NULL) == XTC_OK);
	assert(xtc_exec_run(rt.exec) == XTC_OK);
	assert(rt.idx == 1);
	xtc_exec_destroy(rt.exec);
	__xtc_batch_place_host(0, 0);
	puts("batch-place: loop_for_device picks the device's node before and "
	     "during the run OK");
}

/* Controller that closes 4 real groups once each has drained, so the
 * executor stops and the groups can be destroyed. Used by the router
 * test to prove the groups stay usable after the router is destroyed. */
struct place_ctx {
	xtc_exec_t *exec;
	xtc_batch_t *g[4];
	struct mt_req req[4];
	struct mt_ctx *mc; /* shared completion counter (mt_complete user) */
	int n;
};

/* One closer fiber per shard loop: wait until every member has completed
 * (the shared atomic, bumped by mt_complete on each driver loop) then close
 * THIS loop's group. xtc_batch_shutdown is owner-loop-only, so each group must
 * be closed from a fiber on its own loop -- there is no cross-loop close_mt;
 * this is the documented create-on-chosen-loop discipline for teardown too. */
static void
place_closer_fn(void *arg)
{
	struct place_ctx *pc = arg;
	int id = xtc_exec_loop_id();
	while (xtc_atomic_load_i32(&pc->mc->completed, xtc_mo_acquire) < pc->n)
		xtc_yield();
	assert(xtc_batch_shutdown(pc->g[id], XTC_BATCH_DRAIN) == XTC_OK);
}

/* router: 4 real groups (one per loop), stable key->shard, destroy frees
 * ONLY the router (groups still usable), then destroy the groups normally.
 * NULL/n<=0 give XTC_E_INVAL. */
static void
placement_router(void)
{
	struct place_ctx pc = { 0 };
	struct mt_ctx mc = { 0 }; /* only to borrow mt_opts callbacks/user */
	xtc_batch_router_t *r = NULL;
	xtc_batch_async_opts_t o;
	xtc_pid_t pid;
	uint64_t key, h;
	int i, rc;
	pc.n = 4;
	pc.mc = &mc;
	mc.n_req = 0;
	assert(xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 4 }, &pc.exec) == XTC_OK);
	for (i = 0; i < pc.n; ++i) {
		o = mt_opts(&mc, 4, 0);
		assert(xtc_batch_create_async(xtc_exec_loop(pc.exec, i), &o,
		    &pc.g[i]) == XTC_OK);
	}
	/* NULL / n<=0 validation. */
	assert(xtc_batch_router_create(NULL, 4, &r) == XTC_E_INVAL);
	assert(xtc_batch_router_create(pc.g, 0, &r) == XTC_E_INVAL);
	assert(xtc_batch_router_create(pc.g, -1, &r) == XTC_E_INVAL);
	assert(xtc_batch_router_create(pc.g, 4, NULL) == XTC_E_INVAL);
	assert(xtc_batch_route(NULL, 0) == NULL);
	/* Create the real router over the 4 groups. */
	assert(xtc_batch_router_create(pc.g, pc.n, &r) == XTC_OK);
	/* Stable key->shard: groups[key % n], and the same key always the
	 * same group. */
	for (key = 0; key < 40; ++key) {
		xtc_batch_t *b = xtc_batch_route(r, key);
		assert(b == pc.g[key % (uint64_t)pc.n]);
		assert(xtc_batch_route(r, key) == b); /* stable */
	}
	/* Destroy the router: frees ONLY the router. The groups must still be
	 * usable afterward -- submit one request to each via an
	 * xtc_batch_post-free owner path is not available pre-run here, so
	 * prove usability by submitting through the live executor below
	 * instead. */
	xtc_batch_router_destroy(r);
	r = NULL;
	/* Groups still usable: submit one request to each (owner-loop submit
	 * is only valid pre-run or on the owner loop; do it pre-run here). */
	for (i = 0; i < pc.n; ++i) {
		pc.req[i].left = 1;
		rc = xtc_batch_submit(pc.g[i], &pc.req[i], 1, &h);
		assert(rc == XTC_OK && h != 0);
	}
	/* A closer on EACH shard loop closes its own group (owner-loop rule). */
	for (i = 0; i < pc.n; ++i)
		assert(xtc_proc_spawn(xtc_exec_loop(pc.exec, i), place_closer_fn,
		    &pc, NULL, &pid) == XTC_OK);
	assert(xtc_exec_run(pc.exec) == XTC_OK);
	for (i = 0; i < pc.n; ++i) {
		assert(pc.req[i].completions == 1);
		assert(pc.req[i].outcome == XTC_OK);
		assert(xtc_batch_destroy(pc.g[i]) == XTC_OK);
	}
	xtc_exec_destroy(pc.exec);
	puts("batch-place: router N groups + hash, destroy frees only router OK");
}

static void
placement_tests(void)
{
	placement_loop_for_device();
	placement_numa();
	placement_router();
}

/* --------------------------------------------------------------------------
 * Async-offload contract (review 1.55 MAJOR 1/4/5/6 + the BLOCKING rc).
 * One harness: a 1-member async group whose submit hands the engine a
 * token chosen per case, a peer on the same loop that acts at a set time,
 * and a watchdog thread that turns a hang into a failure. Times are wall
 * clock (native build).
 * -------------------------------------------------------------------------- */
struct oc {
	xtc_loop_t *loop;
	xtc_batch_t *batch;
	int kind, fence_fd, blocking_rc, cont_on_timeout;
	int64_t timeout_ns;
	xtc_promise_t *prom; /* handed to the "device" thread */
	int op_running, overlap, submits, collects, hints, completions;
	int hint_while_running, done, stage;
	int statuses[8], outcome;
	double t0, t_collect, t_hint;
	xtc_pid_t driver;
	const char *name;
};
static struct oc g_oc;

static double
oc_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int
oc_blocking_fn(void *arg)
{
	(void)arg;
	return 0;
}

static int
oc_submit(const xtc_batch_item_t *items, size_t n, void *user,
          xtc_batch_exec_t *exec)
{
	struct oc *c = user;
	xtc_future_t *f;
	(void)items;
	(void)n;
	if (xtc_atomic_load_i32(&c->op_running, xtc_mo_seq_cst))
		xtc_atomic_fetch_add_i32(&c->overlap, 1,
		    xtc_mo_seq_cst); /* resubmitted over a live op */
	xtc_atomic_fetch_add_i32(&c->submits, 1, xtc_mo_seq_cst);
	c->driver = xtc_self();
	exec->kind = c->kind;
	switch (c->kind) {
	case XTC_BATCH_EXEC_FUTURE: {
		xtc_promise_t *p;
		if (xtc_future_create(&p, &f) != XTC_OK)
			return XTC_E_NOMEM;
		exec->future = f;
		xtc_atomic_store_i32(&c->op_running, 1, xtc_mo_seq_cst);
		xtc_atomic_store_ptr(&c->prom, p, xtc_mo_seq_cst);
		break;
	}
	case XTC_BATCH_EXEC_FENCE:
		exec->fence_fd = c->fence_fd;
		xtc_atomic_store_i32(&c->op_running, 1, xtc_mo_seq_cst);
		break;
	case XTC_BATCH_EXEC_BLOCKING:
		exec->run = oc_blocking_fn;
		break;
	default:
		break;
	}
	return XTC_OK;
}

static int
oc_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results,
           size_t n, int exec_status, void *user)
{
	struct oc *c = user;
	size_t i;
	int k = xtc_atomic_fetch_add_i32(&c->collects, 1, xtc_mo_seq_cst);
	(void)items;
	if (k < 8)
		c->statuses[k] = exec_status;
	if (k == 0)
		c->t_collect = oc_now() - c->t0;
	for (i = 0; i < n; ++i)
		results[i].state = exec_status == XTC_BATCH_EXEC_OK ?
		    XTC_BATCH_DONE :
		    (c->cont_on_timeout ? XTC_BATCH_CONTINUE : XTC_BATCH_DONE);
	return XTC_OK;
}

static void
oc_hint(uint64_t handle, void *user)
{
	struct oc *c = user;
	(void)handle;
	if (xtc_atomic_fetch_add_i32(&c->hints, 1, xtc_mo_seq_cst) == 0)
		c->t_hint = oc_now() - c->t0;
	if (xtc_atomic_load_i32(&c->op_running, xtc_mo_seq_cst))
		xtc_atomic_fetch_add_i32(&c->hint_while_running, 1,
		    xtc_mo_seq_cst);
}

static void
oc_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct oc *c = user;
	(void)handle;
	(void)request;
	assert(xtc_atomic_fetch_add_i32(&c->completions, 1, xtc_mo_seq_cst) ==
	    0); /* exactly once */
	c->outcome = outcome;
}

static void *
oc_watchdog(void *arg)
{
	struct oc *c = arg;
	int i;
	for (i = 0; i < 500 && !xtc_atomic_load_i32(&c->done, xtc_mo_seq_cst);
	     i++)
		usleep(10000);
	if (!xtc_atomic_load_i32(&c->done, xtc_mo_seq_cst)) {
		fprintf(stderr,
		    "%s: hung (submits=%d collects=%d "
		    "completions=%d hints=%d)\n",
		    c->name, xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst),
		    xtc_atomic_load_i32(&c->collects, xtc_mo_seq_cst),
		    xtc_atomic_load_i32(&c->completions, xtc_mo_seq_cst),
		    xtc_atomic_load_i32(&c->hints, xtc_mo_seq_cst));
		_exit(3);
	}
	return NULL;
}

/* The "device": finishes the op at `ms`, from a plain thread. */
static int g_dev_ms;
static void *
oc_device(void *arg)
{
	struct oc *c = arg;
	uint64_t one = 1;
	xtc_promise_t *p;
	usleep((useconds_t)g_dev_ms * 1000);
	xtc_atomic_store_i32(&c->op_running, 0, xtc_mo_seq_cst);
	if (c->kind == XTC_BATCH_EXEC_FENCE && c->fence_fd >= 0)
		assert(write(c->fence_fd, &one, sizeof one) == sizeof one);
	else if ((p = xtc_atomic_exchange_ptr(&c->prom, NULL,
	              xtc_mo_seq_cst)) != NULL)
		(void)xtc_promise_set(p, 0, XTC_OK);
	return NULL;
}

static void
oc_setup(struct oc *c, const char *name, int kind, int64_t timeout_ns)
{
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		                     .version = XTC_BATCH_VERSION,
		                     .capacity = 2,
		                     .max_active = 2,
		                     .resource_capacity = 2,
		                     .mt_queue_cap = 4,
		                     .submit = oc_submit,
		                     .collect = oc_collect,
		                     .complete = oc_complete,
		                     .cancel_hint = oc_hint };
	uint64_t h;
	memset(c, 0, sizeof *c);
	c->name = name;
	c->kind = kind;
	c->fence_fd = -1;
	c->timeout_ns = timeout_ns;
	o.exec_timeout_ns = timeout_ns;
	o.user = c;
	assert(xtc_loop_create(&c->loop) == XTC_OK);
	assert(xtc_batch_create_async(c->loop, &o, &c->batch) == XTC_OK);
	assert(xtc_batch_submit(c->batch, NULL, 1, &h) == XTC_OK);
	c->t0 = oc_now();
}

static void
oc_run(struct oc *c, void (*peer)(void *), int device_ms)
{
	pthread_t wd, dev;
	xtc_pid_t pid;
	g_dev_ms = device_ms;
	assert(pthread_create(&wd, NULL, oc_watchdog, c) == 0);
	if (device_ms >= 0)
		assert(pthread_create(&dev, NULL, oc_device, c) == 0);
	assert(xtc_proc_spawn(c->loop, peer, c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c->loop) == XTC_OK);
	if (device_ms >= 0)
		assert(pthread_join(dev, NULL) == 0);
	xtc_atomic_store_i32(&c->done, 1, xtc_mo_seq_cst);
	assert(pthread_join(wd, NULL) == 0);
	assert(xtc_batch_destroy(c->batch) == XTC_OK);
	xtc_loop_destroy(c->loop);
	printf("batch-async: %s: collects=%d status0=%d outcome=%d hints=%d "
	       "t_collect=%.3f t_hint=%.3f\n",
	    c->name, xtc_atomic_load_i32(&c->collects, xtc_mo_seq_cst),
	    c->statuses[0], c->outcome,
	    xtc_atomic_load_i32(&c->hints, xtc_mo_seq_cst), c->t_collect,
	    c->t_hint);
}

static void
oc_peer_drain(void *arg)
{
	struct oc *c = arg;
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

/* MAJOR 1: FENCE wait errors used to reach collect as EXEC_OK. */
static void
async_fence_errors(void)
{
#if defined(HAVE_FENCE_EVENTFD) && defined(XTC_HAVE_ACCEL)
	struct oc *c = &g_oc;
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		                       .version = XTC_BATCH_VERSION };
	oc_setup(c, "fence fd=-1", XTC_BATCH_EXEC_FENCE, 0);
	c->fence_fd = -1;
	assert(xtc_batch_get_async_stats(c->batch, &as) == XTC_OK);
	oc_run(c, oc_peer_drain, -1);
	assert(c->statuses[0] == XTC_E_INVAL && c->outcome == XTC_E_INVAL);
	oc_setup(c, "fence closed fd", XTC_BATCH_EXEC_FENCE, 0);
	c->fence_fd = eventfd(0, 0);
	(void)close(c->fence_fd);
	oc_run(c, oc_peer_drain, -1);
	assert(c->statuses[0] == XTC_E_INVAL && c->outcome == XTC_E_INVAL);
#else
	puts("batch-async: fence error test skipped (no accel support)");
#endif
}

/* lead item: a blocking closure the pool refused (or never ran) must not
 * reach collect as EXEC_OK. exec->run == NULL makes xtc_blocking_run
 * return XTC_E_INVAL without running anything -- the same channel as the
 * pool's XTC_E_AGAIN / XTC_E_RESOURCE on the io branch. */
static int
oc_submit_norun(const xtc_batch_item_t *items, size_t n, void *user,
                xtc_batch_exec_t *exec)
{
	int rc = oc_submit(items, n, user, exec);
	exec->run = NULL;
	return rc;
}

static void
async_blocking_refused(void)
{
	struct oc *c = &g_oc;
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		                     .version = XTC_BATCH_VERSION,
		                     .capacity = 1,
		                     .max_active = 1,
		                     .resource_capacity = 1,
		                     .submit = oc_submit_norun,
		                     .collect = oc_collect,
		                     .complete = oc_complete };
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		                       .version = XTC_BATCH_VERSION };
	uint64_t h;
	memset(c, 0, sizeof *c);
	c->name = "blocking refused";
	c->kind = XTC_BATCH_EXEC_BLOCKING;
	o.user = c;
	assert(xtc_loop_create(&c->loop) == XTC_OK);
	assert(xtc_batch_create_async(c->loop, &o, &c->batch) == XTC_OK);
	assert(xtc_batch_submit(c->batch, NULL, 1, &h) == XTC_OK);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
	assert(xtc_loop_run(c->loop) == XTC_OK);
	assert(xtc_batch_get_async_stats(c->batch, &as) == XTC_OK);
	assert(c->statuses[0] == XTC_E_INVAL && c->outcome == XTC_E_INVAL);
	assert(as.offload_errors == 1);
	assert(xtc_batch_destroy(c->batch) == XTC_OK);
	xtc_loop_destroy(c->loop);
	puts("batch-async: blocking closure refused -> negative exec_status OK");
}

/* MAJOR 4: after TIMEOUT, collect's CONTINUE must not resubmit over the
 * live op; the member fails with XTC_E_AGAIN. FUTURE, 50 ms timeout, op
 * finishes at 300 ms. */
static void
async_timeout_no_resubmit(void)
{
	struct oc *c = &g_oc;
	oc_setup(c, "timeout+CONTINUE", XTC_BATCH_EXEC_FUTURE, 50000000);
	c->cont_on_timeout = 1;
	oc_run(c, oc_peer_drain, 300);
	assert(c->statuses[0] == XTC_BATCH_EXEC_TIMEOUT);
	assert(xtc_atomic_load_i32(&c->overlap, xtc_mo_seq_cst) == 0 &&
	    xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 1);
	assert(c->outcome == XTC_E_AGAIN);
}

/* MAJOR 4: a stray xtc_proc_wake must not cut a FENCE timeout. 2 s
 * budget, stray wake at 20 ms, fence at 300 ms: collect sees OK ~0.3 s. */
static void
oc_peer_stray(void *arg)
{
	struct oc *c = arg;
	while (xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 0)
		xtc_yield();
	(void)xtc_proc_sleep(20000000);
	(void)xtc_proc_wake(c->driver);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
async_fence_stray_wake(void)
{
#if defined(HAVE_FENCE_EVENTFD) && defined(XTC_HAVE_ACCEL)
	struct oc *c = &g_oc;
	oc_setup(c, "fence stray wake", XTC_BATCH_EXEC_FENCE, 2000000000LL);
	c->fence_fd = eventfd(0, EFD_NONBLOCK);
	oc_run(c, oc_peer_stray, 300);
	(void)close(c->fence_fd);
	assert(c->statuses[0] == XTC_BATCH_EXEC_OK && c->outcome == XTC_OK);
	assert(c->t_collect >= 0.29);
#endif
}

/* MAJOR 5: close(CANCEL) must end a FENCE that never fires. */
static void
oc_peer_cancel(void *arg)
{
	struct oc *c = arg;
	while (xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 0)
		xtc_yield();
	(void)xtc_proc_sleep(20000000);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL) == XTC_OK);
}

static void
async_fence_close_cancel(void)
{
#if defined(HAVE_FENCE_EVENTFD) && defined(XTC_HAVE_ACCEL)
	struct oc *c = &g_oc;
	oc_setup(c, "fence close(CANCEL)", XTC_BATCH_EXEC_FENCE, 0);
	c->fence_fd = eventfd(0, EFD_NONBLOCK);
	oc_run(c, oc_peer_cancel, -1);
	(void)close(c->fence_fd);
	assert(c->statuses[0] == XTC_BATCH_EXEC_ABORTED);
	assert(c->outcome == XTC_E_ABORTED && c->t_collect < 1.0);
	assert(xtc_atomic_load_i32(&c->hints, xtc_mo_seq_cst) == 1);
#endif
}

/* MAJOR 5: a kill must end a FUTURE that never resolves. Needs the
 * kill-wake proc layer (fix155/proc): before it, a kill cannot wake a
 * parked fiber at all. */
#ifdef XTC_HAVE_PROC_KILL_WAKE
static void
oc_peer_kill(void *arg)
{
	struct oc *c = arg;
	while (xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 0)
		xtc_yield();
	(void)xtc_proc_sleep(20000000);
	assert(xtc_exit_pid(c->driver, 1) == XTC_OK);
}
#endif

static void
async_future_kill(void)
{
#ifdef XTC_HAVE_PROC_KILL_WAKE
	struct oc *c = &g_oc;
	oc_setup(c, "future kill", XTC_BATCH_EXEC_FUTURE, 0);
	oc_run(c, oc_peer_kill, -1);
	assert(c->statuses[0] == XTC_BATCH_EXEC_ABORTED);
	assert(c->outcome == XTC_E_ABORTED && c->t_collect < 1.0);
	if (xtc_atomic_load_ptr(&c->prom, xtc_mo_seq_cst) != NULL)
		xtc_promise_destroy(
		    xtc_atomic_exchange_ptr(&c->prom, NULL, xtc_mo_seq_cst));
#else
	puts("batch-async: future kill test skipped (needs proc kill-wake)");
#endif
}

/* MAJOR 6: cancel_hint fires when the cancel lands on an in-flight member
 * (op still running), for owner cancel and for post_cancel from a plain
 * thread. Op finishes at 300 ms; the cancel lands at ~20 ms. */
static void
oc_peer_owner_cancel(void *arg)
{
	struct oc *c = arg;
	while (xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 0)
		xtc_yield();
	(void)xtc_proc_sleep(20000000);
	assert(xtc_batch_cancel(c->batch, 1) == XTC_OK);
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void *
oc_mt_canceller(void *arg)
{
	struct oc *c = arg;
	while (xtc_atomic_load_i32(&c->submits, xtc_mo_seq_cst) == 0)
		usleep(1000);
	usleep(20000);
	assert(xtc_batch_post_cancel(c->batch, 1) == XTC_OK);
	return NULL;
}

static void
async_hint_on_landing(void)
{
	struct oc *c = &g_oc;
	pthread_t t;
	int kind;
	for (kind = 0; kind < 2; ++kind) {
		oc_setup(c, kind ? "hint (FENCE, post_cancel)" :
		                   "hint (FUTURE, owner cancel)",
		    kind ? XTC_BATCH_EXEC_FENCE : XTC_BATCH_EXEC_FUTURE, 0);
#if !defined(HAVE_FENCE_EVENTFD) || !defined(XTC_HAVE_ACCEL)
		if (kind) {
			assert(xtc_batch_shutdown(c->batch, XTC_BATCH_CANCEL)
			       == XTC_OK);
			assert(xtc_loop_run(c->loop) == XTC_OK);
			assert(xtc_batch_destroy(c->batch) == XTC_OK);
			xtc_loop_destroy(c->loop);
			break;
		}
#else
		if (kind)
			c->fence_fd = eventfd(0, EFD_NONBLOCK);
#endif
		if (kind)
			assert(pthread_create(&t, NULL, oc_mt_canceller, c) == 0);
		oc_run(c, kind ? oc_peer_drain : oc_peer_owner_cancel, 300);
		if (kind) {
			assert(pthread_join(t, NULL) == 0);
			(void)close(c->fence_fd);
		}
		assert(xtc_atomic_load_i32(&c->hints, xtc_mo_seq_cst) == 1);
		assert(xtc_atomic_load_i32(&c->hint_while_running,
		           xtc_mo_seq_cst) == 1);
		assert(c->t_hint < 0.2);
		assert(c->outcome == XTC_E_ABORTED);
	}
}

/* ----- 2.2: run-time creation, owner death, variable charge ---------- */

/* A minimal SYNC group: every member CONTINUEs until its `left` runs
 * out.  rt->grow_hook, when set, runs inside step (the callback). */
struct rt_req {
	int left, completions, outcome, ran;
	uint64_t h;
};
struct rt {
	xtc_loop_t *loop;
	xtc_batch_t *batch;
	struct rt_req r[6];
	int steps, done;
	int (*grow_hook)(struct rt *, const xtc_batch_item_t *, size_t);
	int hook_rc[4];
	uint64_t order[16];
	int n_order;
	xtc_pid_t owner;
};

static int
rt_step(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    void *user)
{
	struct rt *c = user;
	struct rt_req *q;
	size_t i;
	c->steps++;
	if (c->grow_hook != NULL && c->grow_hook(c, items, n) != 0)
		c->grow_hook = NULL;
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		q->ran++;
		if (c->n_order < 16)
			c->order[c->n_order++] = items[i].handle;
		results[i].state =
		    --q->left <= 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
rt_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct rt_req *q = request;
	(void)handle;
	(void)user;
	q->completions++;
	assert(q->completions == 1);
	q->outcome = outcome;
}

static xtc_batch_opts_t
rt_opts(struct rt *c, uint32_t cap, uint32_t active, uint64_t units)
{
	xtc_batch_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = cap,
		.max_active = active,
		.resource_capacity = units,
		.step = rt_step,
		.complete = rt_complete,
		.user = c };
	return o;
}

/* A proc on the running loop creates a group (2.2.0: XTC_E_AGAIN), runs
 * work through it, closes, waits for the driver, destroys it, and does
 * that 12 times: more than XTC_PROC_MAX_ATEXIT (8), so destroy must
 * give back the owner's at-exit slot. */
static void
rt_creator(void *arg)
{
	struct rt *c = arg;
	xtc_batch_opts_t o = rt_opts(c, 2, 2, 4);
	int round, i;
	for (round = 0; round < 12; ++round) {
		memset(c->r, 0, sizeof c->r);
		assert(xtc_batch_create(c->loop, &o, &c->batch) == XTC_OK);
		for (i = 0; i < 2; ++i) {
			c->r[i].left = 1 + i;
			assert(xtc_batch_submit(c->batch, &c->r[i], 1,
			           &c->r[i].h) == XTC_OK);
		}
		while (c->r[0].completions + c->r[1].completions < 2)
			xtc_yield();
		assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
		while (xtc_batch_destroy(c->batch) == XTC_E_AGAIN)
			xtc_yield();
		assert(c->r[0].outcome == XTC_OK && c->r[1].outcome == XTC_OK);
	}
	c->done = 1;
}

static void
rt_create_on_running_loop(void)
{
	struct rt c = { 0 };
	xtc_batch_opts_t o = rt_opts(&c, 2, 2, 4);
	xtc_batch_t *g = NULL;
	xtc_loop_t *other;
	xtc_pid_t pid;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	assert(xtc_loop_create(&other) == XTC_OK);
	assert(xtc_proc_spawn(c.loop, rt_creator, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.done);
	/* The loop has run: off it, creation is still refused. */
	assert(xtc_batch_create(c.loop, &o, &g) == XTC_E_AGAIN);
	/* From another loop's code, a foreign loop is XTC_E_INVAL. */
	__xtc_current_loop = other;
	assert(xtc_batch_create(c.loop, &o, &g) == XTC_E_INVAL);
	__xtc_current_loop = NULL;
	xtc_loop_destroy(c.loop);
	xtc_loop_destroy(other);
	puts("batch-rt: create/destroy on a running loop, 12 rounds OK");
}

/* The owner dies (kill, fault-free exit with a code, plain return) with a
 * member BLOCKED and one waiting: the group is cancel-closed, both end
 * XTC_E_ABORTED, the driver ends, and a successor proc destroys the
 * group and creates a new one on the same loop. */
struct rt_owner {
	struct rt c;
	int how; /* 0 return, 1 xtc_exit_self(7), 2 killed */
	xtc_batch_t *old;
	int recreated;
};

static int
rt_block_step(const xtc_batch_item_t *items, xtc_batch_result_t *results,
    size_t n, void *user)
{
	size_t i;
	(void)items;
	(void)user;
	for (i = 0; i < n; ++i)
		results[i].state = XTC_BATCH_BLOCKED;
	return XTC_OK;
}

static void
rt_owner_body(void *arg)
{
	struct rt_owner *w = arg;
	xtc_batch_opts_t o = rt_opts(&w->c, 4, 1, 4);
	o.step = rt_block_step;
	assert(xtc_batch_create(w->c.loop, &o, &w->old) == XTC_OK);
	assert(xtc_batch_submit(w->old, &w->c.r[0], 1, &w->c.r[0].h) == XTC_OK);
	assert(xtc_batch_submit(w->old, &w->c.r[1], 1, &w->c.r[1].h) == XTC_OK);
	xtc_yield();
	xtc_yield();
	if (w->how == 1)
		(void)xtc_exit_self(7);
	if (w->how == 2)
		for (;;)
			(void)xtc_proc_sleep(1000000);
}

static void
rt_successor(void *arg)
{
	struct rt_owner *w = arg;
	xtc_batch_opts_t o = rt_opts(&w->c, 2, 2, 4);
	xtc_batch_t *fresh = NULL;
	uint64_t h;
	int turns = 0;
	if (w->how == 2) {
		xtc_yield();
		xtc_yield();
		assert(xtc_exit_pid(w->c.owner, 9) == XTC_OK);
	}
	/* The old group belongs to the dead owner: wait for its driver.  A
	 * group the owner's death left open never finishes. */
	while (xtc_batch_destroy(w->old) == XTC_E_AGAIN) {
		if (++turns > 10000) {
			fprintf(stderr,
			    "FAIL: a dead owner's group was not "
			    "closed\n");
			exit(1);
		}
		xtc_yield();
	}
	assert(
	    w->c.r[0].completions == 1 && w->c.r[0].outcome == XTC_E_ABORTED);
	assert(
	    w->c.r[1].completions == 1 && w->c.r[1].outcome == XTC_E_ABORTED);
	/* The restarted incarnation's group, on the same running loop. */
	assert(xtc_batch_create(w->c.loop, &o, &fresh) == XTC_OK);
	w->c.r[2].left = 1;
	assert(xtc_batch_submit(fresh, &w->c.r[2], 1, &h) == XTC_OK);
	while (w->c.r[2].completions == 0)
		xtc_yield();
	assert(w->c.r[2].outcome == XTC_OK);
	assert(xtc_batch_shutdown(fresh, XTC_BATCH_DRAIN) == XTC_OK);
	while (xtc_batch_destroy(fresh) == XTC_E_AGAIN)
		xtc_yield();
	w->recreated = 1;
}

static void
rt_owner_death(void)
{
	struct rt_owner w;
	xtc_pid_t pid;
	for (w.how = 0; w.how < 3; ++w.how) {
		int how = w.how;
		memset(&w, 0, sizeof w);
		w.how = how;
		assert(xtc_loop_create(&w.c.loop) == XTC_OK);
		assert(xtc_proc_spawn(w.c.loop, rt_owner_body, &w, NULL,
		           &w.c.owner) == XTC_OK);
		assert(xtc_proc_spawn(w.c.loop, rt_successor, &w, NULL, &pid) ==
		    XTC_OK);
		assert(xtc_loop_run(w.c.loop) == XTC_OK);
		assert(w.recreated);
		xtc_loop_destroy(w.c.loop);
	}
	puts("batch-rt: owner return/exit/kill cancel-closes its group; "
	     "successor recreates OK");
}

/* Requirement scenario for preempt: pool of 4 units, A (2) and B (2)
 * admitted, C (1) waiting.  In one step A needs one more unit: recharge
 * fails (pool full), preempt B, recharge(A, 3) now succeeds -- all in
 * the same callback.  B goes to the head of the waiting list, ahead of
 * C, and is readmitted only once A's growth leaves room: never into the
 * unit A just took.  Planted bug 70 (preempt keeps B's units) fails the
 * second recharge. */
static int
rt_grow_once(struct rt *c, const xtc_batch_item_t *items, size_t n)
{
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	(void)items;
	if (n != 2)
		return 0;
	c->hook_rc[0] = xtc_batch_recharge(c->batch, c->r[0].h, 3);
	c->hook_rc[1] = xtc_batch_preempt(c->batch, c->r[1].h);
	c->hook_rc[2] = xtc_batch_recharge(c->batch, c->r[0].h, 3);
	assert(xtc_batch_get_stats(c->batch, &s) == XTC_OK);
	c->hook_rc[3] = (int)s.reserved_units;
	return 1;
}

static void
rt_drain_peer(void *arg)
{
	struct rt *c = arg;
	while (
	    c->r[0].completions + c->r[1].completions + c->r[2].completions < 3)
		xtc_yield();
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
rt_preempt_makes_room(void)
{
	struct rt c = { 0 };
	xtc_batch_opts_t o = rt_opts(&c, 3, 2, 4);
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	xtc_pid_t pid;
	int i, a_last = -1, b_first_after = -1;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	c.r[0].left = 3; /* A */
	c.r[1].left = 2; /* B */
	c.r[2].left = 1; /* C */
	assert(xtc_batch_submit(c.batch, &c.r[0], 2, &c.r[0].h) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.r[1], 2, &c.r[1].h) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.r[2], 1, &c.r[2].h) == XTC_OK);
	c.grow_hook = rt_grow_once;
	assert(xtc_proc_spawn(c.loop, rt_drain_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.hook_rc[0] == XTC_E_AGAIN); /* pool full */
	assert(c.hook_rc[1] == XTC_OK);
	assert(c.hook_rc[2] == XTC_OK); /* B's units free in the same step */
	assert(c.hook_rc[3] == 3);      /* A's 3, B's released */
	for (i = 0; i < 3; ++i)
		assert(c.r[i].completions == 1 && c.r[i].outcome == XTC_OK);
	/* B's result in the step that preempted it was ignored: it ran its
	 * full two rounds after readmission. */
	assert(c.r[1].ran == 3 || c.r[1].ran == 2);
	/* B was readmitted only after A finished (A holds 3 of 4, B needs
	 * 2), and before C (head of the waiting list). */
	for (i = 0; i < c.n_order; ++i)
		if (c.order[i] == c.r[0].h)
			a_last = i;
	for (i = 2; i < c.n_order; ++i)
		if (c.order[i] == c.r[1].h) {
			b_first_after = i;
			break;
		}
	assert(b_first_after > a_last);
	for (i = 0; i < c.n_order; ++i)
		if (c.order[i] == c.r[2].h)
			assert(i > b_first_after);
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.preemptions == 1 && s.reserved_units == 0);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	puts("batch-rt: preempt + recharge in one step makes room; preempted "
	     "member readmitted first, after the growth OK");
}

static void
rt_close_peer(void *arg)
{
	struct rt *c = arg;
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

/* Contract edges: owner-loop calls before the run, ranges, states. */
static void
rt_charge_contract(void)
{
	struct rt c = { 0 };
	xtc_batch_opts_t o = rt_opts(&c, 3, 1, 4);
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	struct {
		uint32_t size, version, queued, ready, blocked;
		uint64_t reserved_units, iterations, completed, cancelled,
		    failed, rejections, max_vector, total_members;
	} s21 = { .size = sizeof(s21), .version = XTC_BATCH_VERSION };
	xtc_pid_t pid;
	assert(sizeof(s21) == offsetof(xtc_batch_stats_t, preemptions));
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	assert(xtc_batch_create(c.loop, &o, &c.batch) == XTC_OK);
	c.r[0].left = 1;
	assert(xtc_batch_submit(c.batch, &c.r[0], 2, &c.r[0].h) == XTC_OK);
	assert(xtc_batch_recharge(c.batch, c.r[0].h, 0) == XTC_E_INVAL);
	assert(xtc_batch_recharge(c.batch, c.r[0].h, 5) == XTC_E_RANGE);
	assert(xtc_batch_recharge(c.batch, 999, 1) == XTC_E_INVAL);
	assert(xtc_batch_recharge(NULL, 1, 1) == XTC_E_INVAL);
	/* Waiting: the charge is only its admission size. */
	assert(xtc_batch_recharge(c.batch, c.r[0].h, 4) == XTC_OK);
	assert(xtc_batch_preempt(c.batch, c.r[0].h) == XTC_E_INVAL);
	assert(xtc_batch_preempt(c.batch, 999) == XTC_E_INVAL);
	assert(xtc_batch_preempt(NULL, 1) == XTC_E_INVAL);
	assert(xtc_batch_get_stats(c.batch, &s) == XTC_OK);
	assert(s.reserved_units == 0 && s.preemptions == 0);
	/* The 2.1-sized stats struct still works and gets the prefix. */
	assert(
	    xtc_batch_get_stats(c.batch, (xtc_batch_stats_t *)&s21) == XTC_OK);
	assert(s21.queued == 1 && s21.size == sizeof(s21));
	s21.size = sizeof(s21) + 4;
	assert(xtc_batch_get_stats(c.batch, (xtc_batch_stats_t *)&s21) ==
	    XTC_E_INVAL);
	assert(xtc_proc_spawn(c.loop, rt_close_peer, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(c.r[0].completions == 1 && c.r[0].outcome == XTC_OK);
	/* Terminal handle. */
	assert(xtc_batch_recharge(c.batch, c.r[0].h, 1) == XTC_E_INVAL);
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	puts("batch-rt: recharge/preempt contract edges, 2.1 stats size OK");
}

/* busy_ns / idle_with_work_ns.  A FUTURE group with A (1 round) and B
 * (2 rounds): the device (a peer) resolves each op 20 ms after submit;
 * A's complete callback takes 10 ms, inside the window between the
 * first collect and the second submit, while B is ready. */
struct bi {
	xtc_loop_t *loop;
	xtc_batch_t *batch;
	xtc_promise_t *prom;
	int left[2], done;
};

static int
bi_submit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct bi *c = user;
	xtc_future_t *f = NULL;
	(void)items;
	(void)n;
	if (xtc_future_create(&c->prom, &f) != XTC_OK)
		return XTC_E_NOMEM;
	exec->kind = XTC_BATCH_EXEC_FUTURE;
	exec->future = f;
	return XTC_OK;
}

static int
bi_collect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	size_t i;
	int *left;
	(void)user;
	assert(exec_status == XTC_BATCH_EXEC_OK);
	for (i = 0; i < n; ++i) {
		left = items[i].request;
		results[i].state =
		    --*left == 0 ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
bi_complete(uint64_t handle, void *request, int outcome, void *user)
{
	struct bi *c = user;
	(void)handle;
	assert(outcome == XTC_OK);
	if (request == &c->left[0])
		assert(xtc_proc_sleep(10 * 1000 * 1000) == XTC_OK);
	c->done++;
}

static void
bi_device(void *arg)
{
	struct bi *c = arg;
	xtc_promise_t *p;
	while (c->done < 2) {
		if ((p = c->prom) != NULL) {
			c->prom = NULL;
			assert(xtc_proc_sleep(20 * 1000 * 1000) == XTC_OK);
			xtc_promise_set(p, 0, XTC_OK);
		}
		xtc_yield();
	}
	assert(xtc_batch_shutdown(c->batch, XTC_BATCH_DRAIN) == XTC_OK);
}

static void
rt_busy_idle(void)
{
	struct bi c = { 0 };
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 2,
		.max_active = 2,
		.resource_capacity = 2,
		.submit = bi_submit,
		.collect = bi_collect,
		.complete = bi_complete,
		.user = &c };
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		.version = XTC_BATCH_VERSION };
	struct {
		uint32_t size, version;
		uint64_t offloads, offload_timeouts, offload_errors, mt_queued,
		    mt_rejections;
	} as21 = { .size = sizeof(as21), .version = XTC_BATCH_VERSION };
	xtc_pid_t pid;
	uint64_t h;
	assert(sizeof(as21) == offsetof(xtc_batch_async_stats_t, busy_ns));
	c.left[0] = 1;
	c.left[1] = 2;
	assert(xtc_loop_create(&c.loop) == XTC_OK);
	assert(xtc_batch_create_async(c.loop, &o, &c.batch) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.left[0], 1, &h) == XTC_OK);
	assert(xtc_batch_submit(c.batch, &c.left[1], 1, &h) == XTC_OK);
	assert(xtc_proc_spawn(c.loop, bi_device, &c, NULL, &pid) == XTC_OK);
	assert(xtc_loop_run(c.loop) == XTC_OK);
	assert(xtc_batch_get_async_stats(c.batch, &as) == XTC_OK);
	assert(as.offloads == 2);
	/* Two 20 ms device ops; one 10 ms completion with B ready.  The
	 * upper bounds only catch a timer that never stops. */
	assert(as.busy_ns >= 40 * 1000 * 1000 && as.busy_ns < 4000000000ull);
	assert(as.idle_with_work_ns >= 10 * 1000 * 1000 &&
	    as.idle_with_work_ns < as.busy_ns);
	assert(xtc_batch_get_async_stats(c.batch,
	           (xtc_batch_async_stats_t *)&as21) == XTC_OK);
	assert(as21.offloads == 2 && as21.size == sizeof(as21));
	assert(xtc_batch_destroy(c.batch) == XTC_OK);
	xtc_loop_destroy(c.loop);
	printf("batch-rt: busy %.1f ms, idle with work %.1f ms OK\n",
	    as.busy_ns / 1e6, as.idle_with_work_ns / 1e6);
}

static void
rt_tests(void)
{
	rt_create_on_running_loop();
	rt_owner_death();
	rt_preempt_makes_room();
	rt_charge_contract();
	rt_busy_idle();
}

static void
async_contract_tests(void)
{
	async_fence_errors();
	async_blocking_refused();
	async_timeout_no_resubmit();
	async_fence_stray_wake();
	async_fence_close_cancel();
	async_future_kill();
	async_hint_on_landing();
}

static void
async_tests(void)
{
	async_sync_kind();
	async_future_kind();
	async_blocking_kind();
	async_cancel_inflight();
	async_timeout();
	async_teardown_while_parked();
	async_teardown_resolved();
	async_cancel_wakes_immediately();
	async_fence_kind();
	async_contract_tests();
	mt_tests();
	placement_tests();
}

#endif

/* argv[1] == "--mt-only": run just the cross-loop (multi-threaded) cases,
 * which CI loops to catch timing-dependent regressions. */
int
main(int argc, char **argv)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int i;
	if (argc > 1 && strcmp(argv[1], "--mt-only") == 0) {
		mt_tests();
		puts("batch: mt OK");
		return 0;
	}
	handle_exhaustion();
	charge_limits();
	storage_overflow();
	for (i = 1; i <= 13; i++)
		scenario(i);
	lifecycle();
	independent_loop_teardown();
	allocation_failures();
	noalloc();
	stop_is_not_drain();
	masked_wait_kill();
	involuntary_callback();
	rt_tests();
	async_tests();
#else
	(void)argc;
	(void)argv;
	assert(xtc_batch_create(NULL, NULL, NULL) == XTC_E_NOSYS);
	assert(xtc_batch_submit(NULL, NULL, 0, NULL) == XTC_E_NOSYS);
	assert(xtc_batch_post(NULL, NULL, 0, NULL) == XTC_E_NOSYS);
	assert(xtc_batch_cancel(NULL, 0) == XTC_E_NOSYS);
	assert(xtc_batch_post_cancel(NULL, 0) == XTC_E_NOSYS);
	assert(xtc_batch_resume(NULL, 0) == XTC_E_NOSYS);
	assert(xtc_batch_post_resume(NULL, 0) == XTC_E_NOSYS);
	assert(xtc_batch_shutdown(NULL, XTC_BATCH_CANCEL) == XTC_E_NOSYS);
	assert(xtc_batch_destroy(NULL) == XTC_E_NOSYS);
	assert(xtc_batch_get_stats(NULL, NULL) == XTC_E_NOSYS);
	assert(xtc_batch_get_free_units(NULL, NULL) == XTC_E_NOSYS);
	assert(xtc_batch_recharge(NULL, 1, 1) == XTC_E_NOSYS);
	assert(xtc_batch_preempt(NULL, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_change(NULL, NULL, 0) == XTC_E_NOSYS);
	assert(xtc_batch_post_recharge(NULL, 1, 1) == XTC_E_NOSYS);
	assert(xtc_batch_post_preempt(NULL, 1) == XTC_E_NOSYS);
	{
		int idx = -42;
		xtc_accel_dev_t dev;
		memset(&dev, 0, sizeof dev);
		assert(xtc_batch_loop_for_device(NULL, &dev, &idx)
		    == XTC_E_NOSYS);
		assert(idx == 0); /* stub still writes the loop-0 fallback */
		assert(xtc_batch_router_create(NULL, 0, NULL) == XTC_E_NOSYS);
		xtc_batch_router_destroy(NULL); /* no-op, must not crash */
		assert(xtc_batch_route(NULL, 0) == NULL);
	}
#endif
	puts("batch: OK");
	return 0;
}
