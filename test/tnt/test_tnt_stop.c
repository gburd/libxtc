/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/tnt/test_tnt_stop.c
 *	xtc_tnt_stop before the system runs, and while it starts, stops it.
 *
 *	A program installs its signal handler before it calls xtc_tnt_run,
 *	which blocks, so a stop can arrive at any point from then on.  Two
 *	stretches used to lose it, and the run then never returned:
 *	  - until xtc_tnt_run had published its runtime, xtc_tnt_stop found
 *	    none and returned;
 *	  - from there until the executor ran, the stop reached the
 *	    executor, whose run begins by clearing its stop flag.
 *	The request is now kept until a run honors it.
 *
 *	Checked:
 *	  - BEFORE: a stop made from a signal handler before xtc_tnt_run
 *	    makes that run return XTC_OK without starting (it allocates
 *	    nothing and the boot Isolate never runs), and the run after it
 *	    starts normally;
 *	  - DURING: for k = 1, 2, ... a stop made at the k-th allocation
 *	    xtc_tnt_run's thread makes (the allocator hook calls it) ends
 *	    that run.  The allocations cover the start from the runtime's
 *	    own block, before it is published, to the executor's threads.
 *	    A stop made before the publication also keeps the boot Isolate
 *	    from starting; a later one may find shard 0 already running it
 *	    (the last allocations are made while the loop threads start),
 *	    so that is checked for the earlier ones only.  The sweep ends
 *	    at the first k the start does not reach: the boot Isolate then
 *	    finds no stop was made and stops the run.
 *	A lost stop leaves the run up; a watchdog stops it after
 *	LOST_MS and the test fails.
 *
 *	Plain main(), exit 0 = pass, 77 = tnt unsupported (Windows).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_tnt.h"
#include "os_alloc.h"

#if defined(_WIN32)
int main(void) { return 77; }
#else
#include <pthread.h>
#include <signal.h>

#define LOST_MS 5000
#define MAX_K   4096

static struct __os_alloc_hook g_down;
static pthread_t g_main;
static int g_hook_on;         /* count allocations (the run's thread only) */
static long g_allocs, g_stop_at;
static int g_fired;           /* the hook made its stop */
static int g_published;       /* ... with a runtime already published */
static int g_booted;          /* the boot Isolate's init ran */
static int g_returned;        /* xtc_tnt_run returned */
static int g_lost;            /* the watchdog had to stop the run */

/* The k-th allocation of the run's thread calls xtc_tnt_stop.  It takes
 * no lock and allocates nothing, so it may run here.  Whether a runtime
 * is published by then is read off xtc_tnt_send_from, which answers
 * XTC_TNT_SEND_STALE_HANDLE at once while there is none, and otherwise
 * queues the message for the shard (which drops it: the probe names a
 * type the spec lacks). */
static void
on_alloc(void)
{
	if (!pthread_equal(pthread_self(), g_main) || !g_hook_on)
		return;
	/* The start is over once the boot Isolate has run: an allocation
	 * the run's thread makes after that (while it tears the system
	 * down) is not a point of the start. */
	if (xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst))
		return;
	if (++g_allocs == g_stop_at) {
		xtc_atomic_store_i32(&g_fired, 1, xtc_mo_seq_cst);
		g_published = xtc_tnt_send_from(XTC_TNT_HANDLE_NONE,
		    xtc_tnt_handle_make(0, 9, 0, 1), XTC_TNT_USER_TAG_BASE,
		    NULL, 0) != XTC_TNT_SEND_STALE_HANDLE;
		xtc_tnt_stop();
	}
}

static void *c_malloc(size_t n) { on_alloc(); return g_down.malloc(n); }
static void *c_calloc(size_t k, size_t n)
{ on_alloc(); return g_down.calloc(k, n); }
static void *c_realloc(void *q, size_t n)
{ on_alloc(); return g_down.realloc(q, n); }
static void c_free(void *q) { g_down.free(q); }
static void *c_aligned(size_t a, size_t n)
{ on_alloc(); return g_down.aligned(a, n); }
static void c_aligned_free(void *q) { g_down.aligned_free(q); }

/* The boot Isolate: if no stop was made by the time the system runs,
 * the start is over; stop it from here. */
static xtc_tnt_transition_t
boot_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	xtc_atomic_store_i32(&g_booted, 1, xtc_mo_seq_cst);
	if (!xtc_atomic_load_i32(&g_fired, xtc_mo_seq_cst))
		xtc_tnt_stop();
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
boot_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self; (void)msg;
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static const xtc_tnt_type_t types[] = {
	{ 0, "boot", 1, 8, 0, 4, 1, boot_init, boot_handler },
};

/* A run that has not returned LOST_MS after it began lost its stop:
 * stop it, now that the system is up, so the test can report it. */
static void *
watchdog(void *arg)
{
	int ms;

	(void)arg;
	for (ms = 0; !xtc_atomic_load_i32(&g_returned, xtc_mo_seq_cst);
	     ms++) {
		if (ms >= LOST_MS) {
			xtc_atomic_store_i32(&g_lost, 1, xtc_mo_seq_cst);
			xtc_tnt_stop();
		}
		xtc_thrd_sleep_ns(1000 * 1000);
	}
	return NULL;
}

/* One run, with a stop at the run thread's stop_at-th allocation (0:
 * none).  Returns xtc_tnt_run's result. */
static int
run_once(long stop_at)
{
	xtc_tnt_spec_t spec = XTC_TNT_SPEC_INIT;
	pthread_t wd;
	int rc;

	spec.name = "stop";
	spec.types = types;
	spec.n_types = 1;
	spec.shard_count = 2;
	spec.boot_type = 0;
	g_allocs = 0;
	g_stop_at = stop_at;
	xtc_atomic_store_i32(&g_fired, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_booted, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_returned, 0, xtc_mo_seq_cst);
	if (pthread_create(&wd, NULL, watchdog, NULL) != 0)
		return XTC_E_INTERNAL;
	g_hook_on = 1;
	rc = xtc_tnt_run(&spec);
	g_hook_on = 0;
	xtc_atomic_store_i32(&g_returned, 1, xtc_mo_seq_cst);
	(void)pthread_join(wd, NULL);
	return rc;
}

static void
on_signal(int sig)
{
	(void)sig;
	xtc_tnt_stop();
}

int
main(void)
{
	struct __os_alloc_hook h;
	long k, early = 0;
	int rc;

	g_main = pthread_self();
	if (__os_alloc_get_hook(&g_down) != XTC_OK)
		return 1;
	h.malloc = c_malloc;
	h.calloc = c_calloc;
	h.realloc = c_realloc;
	h.free = c_free;
	h.aligned = c_aligned;
	h.aligned_free = c_aligned_free;
	(void)__os_alloc_set_hook(&h);

	/* BEFORE: the stop comes from a signal handler, with no system. */
	(void)signal(SIGUSR1, on_signal);
	(void)raise(SIGUSR1);
	rc = run_once(0);
	if (xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst)) {
		printf("FAIL: BEFORE: a stop made before xtc_tnt_run was "
		    "lost\n");
		return 1;
	}
	if (rc != XTC_OK || xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst) ||
	    g_allocs != 0) {
		printf("FAIL: BEFORE: a run stopped before it began "
		    "returned %d, boot Isolate ran: %d, allocations: %ld\n",
		    rc, xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst),
		    g_allocs);
		return 1;
	}
	/* That run used the request up: the next one starts. */
	rc = run_once(0);
	if (rc != XTC_OK || !xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst) ||
	    xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst)) {
		printf("FAIL: BEFORE: the run after a stopped one did not "
		    "start (rc=%d)\n", rc);
		return 1;
	}

	/* DURING. */
	for (k = 1; k <= MAX_K; k++) {
		rc = run_once(k);
		if (xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst)) {
			printf("FAIL: DURING: a stop made at allocation %ld "
			    "of xtc_tnt_run's start was lost\n", k);
			return 1;
		}
		if (rc != XTC_OK) {
			printf("FAIL: DURING: xtc_tnt_run stopped at "
			    "allocation %ld returned %d\n", k, rc);
			return 1;
		}
		if (!xtc_atomic_load_i32(&g_fired, xtc_mo_seq_cst))
			break;      /* the start makes fewer than k */
		if (g_published)
			continue;
		early++;
		if (xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst)) {
			printf("FAIL: DURING: the boot Isolate started after "
			    "a stop at allocation %ld, before the runtime "
			    "was published\n", k);
			return 1;
		}
	}
	(void)__os_alloc_set_hook(&g_down);
	if (k < 8 || k > MAX_K || early < 4 || early == k - 1) {
		printf("FAIL: DURING: the sweep made %ld stops, %ld before "
		    "the runtime was published\n", k - 1, early);
		return 1;
	}
	printf("PASS: a stop before xtc_tnt_run and at each of %ld points "
	    "of its start (%ld before the runtime was published) stopped "
	    "the run\n", k - 1, early);
	return 0;
}
#endif
