/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/tnt/test_tnt_stop.c
 *	xtc_tnt_stop before the system runs, and while it starts, stops it;
 *	a call from outside that is using the system when it ends is waited
 *	for.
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
 *	  - END: xtc_tnt_spawn_on, xtc_tnt_send_from, and xtc_tnt_stop read
 *	    the running system from any thread, and xtc_tnt_run frees it
 *	    when it returns.  A thread makes an xtc_tnt_spawn_on, and at
 *	    the allocation that call makes, which is after it has found
 *	    the system and before it uses the shard, stops the system and
 *	    holds the call for END_HOLD_MS.  xtc_tnt_run must not return
 *	    while it is held: it used to, and the call then went on in
 *	    freed memory.  An xtc_tnt_stop allocates nothing, so one on
 *	    such a thread is held at the first write(2) it makes, which
 *	    wakes a shard of the system it has found: xtc_tnt_run must
 *	    not return then either.  The test defines its own write for
 *	    that, on Linux only; where the library's write is not the
 *	    test's, this check prints SKIP.  xtc_tnt_send_from allocates
 *	    nothing and writes only if the shard sleeps, so there is no
 *	    sure point to hold it at; instead END_THREADS threads that
 *	    share one CPU call it in a loop across END_RUNS short runs.
 *	    All but one of them are off the CPU at any moment, most of them
 *	    inside the call, for milliseconds: an xtc_tnt_run that does not
 *	    wait frees the system under one of them (the test crashes, or
 *	    AddressSanitizer reports it; 12 of 12 tries on the old code).
 *	A lost stop leaves the run up; a watchdog stops it after
 *	LOST_MS and the test fails.
 *
 *	Plain main(), exit 0 = pass, 77 = tnt unsupported (Windows).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_thread.h"
#include "xtc_tnt.h"
#include "os_alloc.h"

#if defined(_WIN32)
int main(void) { return 77; }
#else
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#define LOST_MS 5000
#define MAX_K   4096
#define END_HOLD_MS 100
#define END_THREADS 4
#define END_RUNS    30
#define EXT_SPAWN   1         /* tl_ext: an xtc_tnt_spawn_on to hold */
#define EXT_STOP    2         /* tl_ext: an xtc_tnt_stop to hold */

static struct __os_alloc_hook g_down;
static pthread_t g_main;
static int g_hook_on;         /* count allocations (the run's thread only) */
static long g_allocs, g_stop_at;
static int g_fired;           /* the hook made its stop */
static int g_published;       /* ... with a runtime already published */
static int g_booted;          /* the boot Isolate's init ran */
static int g_returned;        /* xtc_tnt_run returned */
static int g_lost;            /* the watchdog had to stop the run */
static int g_late;            /* END: the boot Isolate leaves the run up */
static int g_held;            /* END: the outside call was held */
static int g_ext_stop;        /* END: the outside call is an xtc_tnt_stop */
static int g_hammer_quit;     /* END: the xtc_tnt_send_from threads end */
static _Thread_local int tl_ext; /* END: the call this thread is in */

/* END: the allocation xtc_tnt_spawn_on makes on the outside thread, or
 * the first write xtc_tnt_stop makes there.  Stop the system from here
 * and hold the call: xtc_tnt_run may not return until the call has. */
static void
ext_hold(const char *call)
{
	int ms;

	tl_ext = 0;
	xtc_atomic_store_i32(&g_held, 1, xtc_mo_seq_cst);
	xtc_tnt_stop();
	for (ms = 0; ms < END_HOLD_MS; ms++) {
		if (xtc_atomic_load_i32(&g_returned, xtc_mo_seq_cst)) {
			/* The call would go on in freed memory: end here. */
			printf("FAIL: END: xtc_tnt_run returned while an "
			    "%s on another thread was using the system\n",
			    call);
			(void)fflush(stdout);
			_exit(1);
		}
		xtc_thrd_sleep_ns(1000 * 1000);
	}
}

#if defined(__linux__)
/* END: the write(2) the library calls: the program's own definition is
 * found before libc's.  The first one an xtc_tnt_stop makes wakes a
 * shard, once it has found the system; the outside thread's is held
 * there.  Every other write of the process passes straight through. */
ssize_t
write(int fd, const void *buf, size_t n)
{
	if (tl_ext == EXT_STOP)
		ext_hold("xtc_tnt_stop");
	return (ssize_t)syscall(SYS_write, fd, buf, n);
}
#endif

/* The k-th allocation of the run's thread calls xtc_tnt_stop.  It takes
 * no lock and allocates nothing, so it may run here.  Whether a runtime
 * is published by then is read off xtc_tnt_send_from, which answers
 * XTC_TNT_SEND_STALE_HANDLE at once while there is none, and otherwise
 * queues the message for the shard (which drops it: the probe names a
 * type the spec lacks). */
static void
on_alloc(void)
{
	if (tl_ext == EXT_SPAWN) {
		ext_hold("xtc_tnt_spawn_on");
		return;
	}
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
	if (!g_late && !xtc_atomic_load_i32(&g_fired, xtc_mo_seq_cst))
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

/* END: once the system is up, one xtc_tnt_spawn_on from this thread.
 * The type does not exist, so nothing is spawned; the call still takes
 * the system and allocates its request, which is where it is held.  With
 * g_ext_stop the call is an xtc_tnt_stop instead, held at its first
 * write. */
static void *
ext_thread(void *arg)
{
	int ms;

	(void)arg;
	for (ms = 0; !xtc_atomic_load_i32(&g_booted, xtc_mo_seq_cst); ms++) {
		if (ms == LOST_MS)
			return NULL;
		xtc_thrd_sleep_ns(1000 * 1000);
	}
	if (g_ext_stop) {
		tl_ext = EXT_STOP;
		xtc_tnt_stop();
	} else {
		tl_ext = EXT_SPAWN;
		(void)xtc_tnt_spawn_on(0, 9, NULL, 0);
	}
	tl_ext = 0;
	return NULL;
}

/* END: xtc_tnt_send_from in a loop, on the one CPU these threads share
 * (the first this process may run on; where a thread cannot be pinned
 * the loop still runs, and proves less).  The handle names a type the
 * spec lacks, so the shard drops what it is sent. */
static void *
hammer(void *arg)
{
	xtc_topology_cpu_t cpu = XTC_TOPOLOGY_CPU_INIT;
	xtc_tnt_handle_t h = xtc_tnt_handle_make(0, 9, 0, 1);

	(void)arg;
	if (xtc_topology(&cpu, 1) >= 1)
		(void)xtc_thread_set_cpus(&cpu.cpu, 1);
	while (!xtc_atomic_load_i32(&g_hammer_quit, xtc_mo_seq_cst))
		(void)xtc_tnt_send_from(XTC_TNT_HANDLE_NONE, h,
		    XTC_TNT_USER_TAG_BASE, NULL, 0);
	return NULL;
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
	pthread_t ext, ham[END_THREADS];
	long k, early = 0;
	int rc, i;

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
	if (k < 8 || k > MAX_K || early < 4 || early == k - 1) {
		printf("FAIL: DURING: the sweep made %ld stops, %ld before "
		    "the runtime was published\n", k - 1, early);
		return 1;
	}

	/* END. */
	g_late = 1;
	xtc_atomic_store_i32(&g_booted, 0, xtc_mo_seq_cst);
	if (pthread_create(&ext, NULL, ext_thread, NULL) != 0)
		return 1;
	rc = run_once(0);
	(void)pthread_join(ext, NULL);
	(void)__os_alloc_set_hook(&g_down);
	if (rc != XTC_OK || xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst) ||
	    !xtc_atomic_load_i32(&g_held, xtc_mo_seq_cst)) {
		printf("FAIL: END: rc=%d, the outside call was held: %d\n", rc,
		    xtc_atomic_load_i32(&g_held, xtc_mo_seq_cst));
		return 1;
	}
	/* The same with an xtc_tnt_stop as the outside call.  Where it is
	 * not held, it only ends the run. */
	g_ext_stop = 1;
	xtc_atomic_store_i32(&g_held, 0, xtc_mo_seq_cst);
	xtc_atomic_store_i32(&g_booted, 0, xtc_mo_seq_cst);
	if (pthread_create(&ext, NULL, ext_thread, NULL) != 0)
		return 1;
	rc = run_once(0);
	(void)pthread_join(ext, NULL);
	if (rc != XTC_OK || xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst)) {
		printf("FAIL: END: the run beside an xtc_tnt_stop on another "
		    "thread returned %d\n", rc);
		return 1;
	}
	if (!xtc_atomic_load_i32(&g_held, xtc_mo_seq_cst))
		printf("SKIP: END: an xtc_tnt_stop on another thread cannot "
		    "be held at its write(2) in this build, so that "
		    "xtc_tnt_run waits for it is not checked\n");
	/* The boot Isolate stops each of these runs as soon as it is up. */
	g_late = 0;
	for (i = 0; i < END_THREADS; i++)
		if (pthread_create(&ham[i], NULL, hammer, NULL) != 0)
			return 1;
	for (i = 0; i < END_RUNS; i++) {
		rc = run_once(0);
		if (rc != XTC_OK ||
		    xtc_atomic_load_i32(&g_lost, xtc_mo_seq_cst)) {
			printf("FAIL: END: run %d beside xtc_tnt_send_from "
			    "callers returned %d\n", i, rc);
			return 1;
		}
	}
	xtc_atomic_store_i32(&g_hammer_quit, 1, xtc_mo_seq_cst);
	for (i = 0; i < END_THREADS; i++)
		(void)pthread_join(ham[i], NULL);
	printf("PASS: a stop before xtc_tnt_run and at each of %ld points "
	    "of its start (%ld before the runtime was published) stopped "
	    "the run; calls in progress at a run's end were waited for\n",
	    k - 1, early);
	return 0;
}
#endif
