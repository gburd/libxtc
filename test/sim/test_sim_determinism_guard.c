/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_determinism_guard.c
 *	Meta-test: are the determinism guard's HOOKS actually in place?
 *
 *	test_sim_determinism (sibling) proves the guard MECHANISM works --
 *	it injects a violation by calling __xtc_sim_nondeterminism()
 *	directly and shows the count rises and xtc_sim_exec_run then
 *	refuses XTC_OK.  What it cannot show is whether the REAL
 *	nondeterministic primitives call the guard at all.
 *
 *	That distinction mattered: an audit (2026-09) found the guard
 *	wired into ONE of the four classes AGENTS.md claims, with
 *	__os_clock_real unguarded despite three live callers -- so the
 *	suite was green while wall-clock reads silently broke seed replay
 *	in the native-engine composition tests.  A synthetic injection
 *	test cannot catch that; this one does.
 *
 *	For EACH guarded class, call the actual primitive while a sim is
 *	active and assert the violation counter advanced.  The RNG is no
 *	longer a guarded class (2.0): under the simulator an un-seeded
 *	draw takes the run's own stream, so assert it does NOT trip and
 *	replays, and that a SEEDED draw does not trip either.  A draw with
 *	the virtual clock on but outside a run (a harness's setup) must not
 *	depend on the thread's TLS address either: two fresh threads, whose
 *	state cells sit at different addresses, must draw the same value.
 *
 *	The CPU topology is not a guarded class either: it changes at
 *	runtime (hotplug, turbo, ITMT) and differs between hosts, so under
 *	the simulator xtc_topology answers with a fixed synthetic host and
 *	xtc_thread_set_cpus checks its set against that host and pins
 *	nothing.  Assert the documented host comes back, that pinning
 *	leaves the thread's mask alone, and that neither trips the guard.
 *
 *	The host clock (__os_clock_host) is not virtualized: it is for
 *	threads outside the seed.  Assert that it is trapped on the
 *	simulator's own thread (in every build), is not trapped on another
 *	thread, and that xtc_thrd_wait refuses the simulator's thread
 *	before it reads a clock.  A thread's run delay (the kernel's, for
 *	an xtc_par pool thread's contended lease) is the same kind of
 *	value: assert it is trapped on the simulator's thread.
 *
 *	A spin that sizes its budget once, at create time (an xtc_barrier
 *	with an own spin_ns), may have sized it before xtc_sim_activate.
 *	Waited on by the simulator's thread it must not spin, since its
 *	spin reads the host clock: assert a barrier and a notify made
 *	before activation trip nothing there.  A plain thread's spin that
 *	was running when the simulator was activated goes on, outside the
 *	seed: assert it reads only the host clock.
 *
 *	Count mode (xtc_sim_strict(0)) is used deliberately: the guard's
 *	behavior under a real sim run is to abort, which a test cannot
 *	observe.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <pthread.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "xtc.h"
#include "xtc_atomic.h"
#include "xtc_sync.h"
#include "xtc_thread.h"
#include "sim_int.h"
#include "os_thread.h"   /* __os_thread_t, __os_thread_self */

/*
 * The primitives under test.  This test deliberately reaches past the
 * public API: the guard is an INTERNAL contract between the os layer and
 * the simulator, so the hooks can only be observed from inside.
 */
int      __os_clock_real(int64_t *out);
uint64_t __os_rand_u64(void);
void     __os_rand_seed(uint64_t seed);
int      __os_env_get(const char *name, char *buf, size_t bufsize);
int      __os_clock_host(int64_t *out);
int      __os_clock_mono_coarse(int64_t *out);

static int g_failures;

/*
 * A two-thread rendezvous, built from a mutex and a condition variable.
 *
 * Not pthread_barrier_*: barriers are an OPTIONAL POSIX feature
 * (_POSIX_BARRIERS) and macOS implements none of them, so a barrier made
 * this test fail to COMPILE on Darwin -- which meant the whole check-dst
 * tier, and with it yardstick 1's enforcement, had never run there.  Not
 * xtc_barrier either: this test guards the library, so it must not depend
 * on it.  This is the same code on every platform, so macOS runs exactly
 * what Linux runs.
 *
 * rv_wait blocks until `need` threads have called it, then releases them
 * all.  Single-use, which is all the caller needs.
 */
struct rendezvous {
	pthread_mutex_t mu;
	pthread_cond_t  cv;
	int             arrived;
	int             need;
};

/* 0, or -1 when either object could not be created. */
static int
rv_init(struct rendezvous *r, int need)
{
	r->arrived = 0;
	r->need = need;
	if (pthread_mutex_init(&r->mu, NULL) != 0)
		return -1;
	if (pthread_cond_init(&r->cv, NULL) != 0) {
		(void)pthread_mutex_destroy(&r->mu);
		return -1;
	}
	return 0;
}

static void
rv_wait(struct rendezvous *r)
{
	(void)pthread_mutex_lock(&r->mu);
	if (++r->arrived >= r->need)
		(void)pthread_cond_broadcast(&r->cv);
	else
		while (r->arrived < r->need)
			(void)pthread_cond_wait(&r->cv, &r->mu);
	(void)pthread_mutex_unlock(&r->mu);
}

static void
rv_fini(struct rendezvous *r)
{
	(void)pthread_cond_destroy(&r->cv);
	(void)pthread_mutex_destroy(&r->mu);
}

/* Two threads alive at once, so their TLS state cells sit at different
 * addresses (a joined thread's stack and TLS are reused by the next). */
struct draw_pair {
	struct rendezvous rv;      /* both drawn before either exits */
	uint64_t r[2];
	const void *cell[2];       /* each thread's stack, for the check */
	int i;
};

/* One thread's first un-seeded draw. */
static void *
first_draw(void *arg)
{
	struct draw_pair *d = arg;
	int me = xtc_atomic_fetch_add_i32(&d->i, 1, xtc_mo_seq_cst);
	int tls_probe;

	d->r[me] = __os_rand_u64();
	d->cell[me] = &tls_probe;
	rv_wait(&d->rv);
	return NULL;
}

/* The first un-seeded draws of two fresh, concurrent threads, with the
 * virtual clock at `vns` and no run active.  -1 if the two did not run
 * on distinct stacks; a thread that cannot start ends the test. */
static int
vclock_draws(int64_t vns, uint64_t r[2])
{
	struct draw_pair d;
	pthread_t th[2];
	int k, rc = 0;

	memset(&d, 0, sizeof d);
	r[0] = r[1] = 0;
	xtc_sim_clock_set(vns);
	if (rv_init(&d.rv, 2) != 0)
		return -1;
	for (k = 0; k < 2; k++)
		if (pthread_create(&th[k], NULL, first_draw, &d) != 0)
			abort();   /* the other thread would wait on the rendezvous */
	for (k = 0; k < 2; k++)
		(void)pthread_join(th[k], NULL);
	rv_fini(&d.rv);
	if (d.cell[0] == d.cell[1])
		rc = -1;
	r[0] = d.r[0];
	r[1] = d.r[1];
	return rc;
}

static int
topo_fail(const char *what)
{
	printf("  [guard] FAIL: %s\n", what);
	return -1;
}

#if defined(__linux__)
/* The calling thread's policy.  Not sched_getscheduler(0): musl answers
 * that with -1 (POSIX makes the call per process), where
 * pthread_getschedparam reads the thread's own. */
static int
thread_policy(void)
{
	struct sched_param sp;
	int pol = -1;

	return pthread_getschedparam(pthread_self(), &pol, &sp) == 0 ? pol : -1;
}
#endif

/*
 * The simulator's host (xtc_thread(3), xtc_sim(3)): 8 CPUs; 0-3 two
 * SMT P-cores (class 0, capacity 1024, an L2 each), 4-7 four E-cores
 * (class 1, capacity 512, one L2); one package, node and L3.  0 when
 * xtc_topology and xtc_thread_set_cpus answer with it, untrapped.
 */
static int
check_sim_topology(void)
{
	xtc_topo_cpu_t t[16];
	int i, before, cpus[2] = { 0, 1 }, big = 8;
#if defined(__linux__)
	cpu_set_t m0, m1;
#endif

	memset(t, 0, sizeof t);
	t[0].size = sizeof t[0];
	before = xtc_sim_nondeterminism_count();
	if (xtc_topology(t, 16) != 8 || xtc_topology(NULL, 0) != 8)
		return topo_fail("xtc_topology does not give the simulator's "
		    "8 CPUs");
	for (i = 0; i < 8; i++) {
		int p = i < 4;
		if (t[i].cpu != i || t[i].core != (p ? (i & ~1) : i) ||
		    t[i].l2 != (p ? (i & ~1) : 4) || t[i].l3 != 0 ||
		    t[i].package != 0 || t[i].node != 0 ||
		    t[i].capacity != (p ? 1024 : 512) ||
		    t[i].perf_class != (p ? 0 : 1))
			return topo_fail("an xtc_topology CPU is not the "
			    "simulator's host");
	}
#if defined(__linux__)
	CPU_ZERO(&m0);
	CPU_ZERO(&m1);
	(void)sched_getaffinity(0, sizeof m0, &m0);
#endif
	if (xtc_thread_set_cpus(cpus, 2) != XTC_OK ||
	    xtc_thread_set_cpus(&big, 1) != XTC_E_INVAL)
		return topo_fail("xtc_thread_set_cpus does not check "
		    "against the simulator's host");
#if defined(__linux__)
	(void)sched_getaffinity(0, sizeof m1, &m1);
	if (!CPU_EQUAL(&m0, &m1))
		return topo_fail("xtc_thread_set_cpus pinned the thread "
		    "under the simulator");
#endif
	if (xtc_cpu_quota(&i) != XTC_OK || i != 0)
		return topo_fail("xtc_cpu_quota is not the simulator's host "
		    "(no quota)");
#if defined(__linux__)
	i = thread_policy();
#endif
	if (xtc_thread_set_sched(XTC_SCHED_IDLE) != XTC_OK ||
	    xtc_thread_set_sched(9) != XTC_E_INVAL)
		return topo_fail("xtc_thread_set_sched does not validate "
		    "under the simulator");
#if defined(__linux__)
	if (thread_policy() != i)
		return topo_fail("xtc_thread_set_sched changed the thread's "
		    "policy under the simulator");
#endif
	if (xtc_sim_nondeterminism_count() != before)
		return topo_fail("the synthetic topology tripped the guard");
	return 0;
}

/* A plain thread's host-clock read, and the guard count after it. */
static void *
host_clock_read(void *arg)
{
	int64_t ns = 0;

	(void)__os_clock_host(&ns);
	*(int *)arg = xtc_sim_nondeterminism_count();
	return NULL;
}

/*
 * The host clock (__os_clock_host) is never virtualized: it is for
 * threads outside the seed (a device thread's xtc_thrd_wait, a pool
 * thread's poll).  On the simulator's own thread it trips the guard;
 * on another thread it does not; and xtc_thrd_wait on the simulator's
 * thread is refused before it reads any clock.  Count mode, and a
 * simulation active on this thread, on entry.  0 or -1.
 */
static int
check_host_clock(void)
{
	xtc_wait_item_t it;
	xtc_notify_t *n = NULL;
	pthread_t th;
	int64_t ns = 0;
	int before, other = -1, rc;

	before = xtc_sim_nondeterminism_count();
	(void)__os_clock_host(&ns);
	if (xtc_sim_nondeterminism_count() == before)
		return topo_fail("host clock (__os_clock_host) on the "
		    "simulator's thread NOT trapped");
	before = xtc_sim_nondeterminism_count();
	if (pthread_create(&th, NULL, host_clock_read, &other) != 0)
		return topo_fail("pthread_create failed");
	(void)pthread_join(th, NULL);
	if (other != before)
		return topo_fail("host clock on a plain thread tripped the "
		    "guard (a false positive)");
	if (xtc_notify_create(&n) != XTC_OK)
		return topo_fail("xtc_notify_create failed");
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = n;
	before = xtc_sim_nondeterminism_count();
	rc = xtc_thrd_wait(&it, 1, 1000 * 1000, NULL);
	xtc_notify_destroy(n);
	if (rc != XTC_E_STATE)
		return topo_fail("xtc_thrd_wait on the simulator's thread "
		    "was not refused");
	if (xtc_sim_nondeterminism_count() != before)
		return topo_fail("xtc_thrd_wait on the simulator's thread "
		    "read a clock before refusing");
	return 0;
}

/* Waits main has finished in check_sim_thread_spin's notify phase. */
static int g_spin_taken;

/*
 * The plain side of check_sim_thread_spin: 50 barrier rounds, then 50
 * signals, each after a short sleep so the simulator's thread waits.
 * A signal is sent only once main has taken the one before it: a notify
 * stores one signal with no waiter and collapses the rest, so a main
 * thread descheduled across two signals would wait for a 51st that
 * never comes, as it did under a loaded host.
 */
static void *
spin_peer(void *arg)
{
	struct timespec ts = { 0, 300 * 1000 };
	void **o = arg;
	int i;

	for (i = 0; i < 50; i++) {
		nanosleep(&ts, NULL);
		(void)xtc_barrier_wait(o[0]);
	}
	for (i = 0; i < 50; i++) {
		while (xtc_atomic_load_i32(&g_spin_taken, xtc_mo_acquire) < i)
			sched_yield();
		nanosleep(&ts, NULL);
		xtc_notify_signal(o[1]);
	}
	return NULL;
}

/*
 * A barrier and a notify with own spin budgets, made BEFORE the
 * simulator was activated (so the barrier's budget was sized off it),
 * waited on by the simulator's own thread while it is active.  The spin
 * must not start there: its clock, the host's, trips on that thread.
 * Count mode is on (the caller's).  0 or -1.
 */
static int
check_sim_thread_spin(void)
{
	xtc_barrier_opts_t bo = XTC_BARRIER_OPTS_INIT;
	xtc_notify_opts_t no = XTC_NOTIFY_OPTS_INIT;
	void *o[2] = { NULL, NULL };
	pthread_t th;
	int i, n;

	xtc_sim_deactivate();
	bo.parties = 2;
	bo.spin_ns = no.spin_ns = 1000 * 1000;
	if (xtc_barrier_create_opts(&bo, (xtc_barrier_t **)&o[0]) != XTC_OK ||
	    xtc_notify_create_opts(&no, (xtc_notify_t **)&o[1]) != XTC_OK)
		return topo_fail("xtc_barrier/notify_create_opts failed");
	xtc_sim_activate(0xD371E511u);
	xtc_sim_strict(0);
	xtc_atomic_store_i32(&g_spin_taken, 0, xtc_mo_release);
	if (pthread_create(&th, NULL, spin_peer, o) != 0)
		abort(); /* this thread would wait forever */
	for (i = 0; i < 50; i++)
		(void)xtc_barrier_wait(o[0]);
	for (i = 0; i < 50; i++) {
		(void)xtc_notify_wait(o[1], -1);
		xtc_atomic_store_i32(&g_spin_taken, i + 1, xtc_mo_release);
	}
	(void)pthread_join(th, NULL);
	n = xtc_sim_nondeterminism_count();
	xtc_barrier_destroy(o[0]);
	xtc_notify_destroy(o[1]);
	if (n != 0) {
		printf("  [guard] FAIL: an own spin on the simulator's thread "
		    "read the clock %d times\n", n);
		return -1;
	}
	return 0;
}

static void *
across_notify(void *arg)
{
	(void)xtc_notify_wait(arg, -1);
	return NULL;
}

static void *
across_barrier(void *arg)
{
	(void)xtc_barrier_wait(arg);
	return NULL;
}

/*
 * Plain threads already spinning on own budgets (a notify and a barrier,
 * 200 ms each) when the simulator is activated keep spinning under it.
 * Their spins are outside the seed and read the host clock, which does
 * not trip off the simulator's thread: 0 trips.  0 or -1.
 */
static int
check_spin_across_activate(void)
{
	xtc_barrier_opts_t bo = XTC_BARRIER_OPTS_INIT;
	xtc_notify_opts_t no = XTC_NOTIFY_OPTS_INIT;
	struct timespec ts = { 0, 20 * 1000 * 1000 };
	xtc_barrier_t *b = NULL;
	xtc_notify_t *n = NULL;
	pthread_t t1, t2;
	int c;

	xtc_sim_deactivate();
	bo.parties = 2;
	bo.spin_ns = no.spin_ns = 200 * 1000 * 1000;
	if (xtc_barrier_create_opts(&bo, &b) != XTC_OK ||
	    xtc_notify_create_opts(&no, &n) != XTC_OK)
		return topo_fail("xtc_barrier/notify_create_opts failed");
	if (pthread_create(&t1, NULL, across_notify, n) != 0 ||
	    pthread_create(&t2, NULL, across_barrier, b) != 0)
		abort(); /* the joins below would wait forever */
	nanosleep(&ts, NULL); /* both are spinning now */
	xtc_sim_activate(0xD371E511u);
	xtc_sim_strict(0);
	nanosleep(&ts, NULL); /* and keep spinning under it */
	c = xtc_sim_nondeterminism_count();
	xtc_sim_deactivate();
	xtc_notify_signal(n);
	(void)xtc_barrier_wait(b);
	(void)pthread_join(t1, NULL);
	(void)pthread_join(t2, NULL);
	xtc_barrier_destroy(b);
	xtc_notify_destroy(n);
	xtc_sim_activate(0xD371E511u);
	xtc_sim_strict(0);
	if (c != 0) {
		printf("  [guard] FAIL: spins started before xtc_sim_activate "
		    "read a guarded clock %d times under it\n", c);
		return -1;
	}
	return 0;
}

static void
expect_trapped(const char *what, int before, int after)
{
	if (after > before) {
		printf("  [guard] OK: %s trapped (%d -> %d)\n",
		    what, before, after);
		return;
	}
	printf("  [guard] FAIL: %s NOT trapped (count stayed %d) -- the "
	    "determinism guard has a hole, so seed replay is NOT enforced "
	    "for this class\n", what, before);
	g_failures++;
}

int
main(void)
{
	int before, after;

	/*
	 * Arm the guard: every call site is gated on __xtc_sim_active().
	 * Count mode, so a trapped violation is observable instead of
	 * aborting the process.
	 */
	xtc_sim_activate(0xD371E511u);
	xtc_sim_strict(0);

	if (!__xtc_sim_active()) {
		printf("FAIL: sim did not activate; the guard is dormant and "
		    "this test would vacuously pass\n");
		return 1;
	}

	/* --- 1. real (WALL) clock -- never virtualized by the sim --- */
	{
		int64_t ns = 0;
		before = xtc_sim_nondeterminism_count();
		(void)__os_clock_real(&ns);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("real clock (__os_clock_real)", before, after);

		/* No virtual clock is on here, so the coarse monotonic clock
		 * would read the host's. */
		before = xtc_sim_nondeterminism_count();
		(void)__os_clock_mono_coarse(&ns);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("coarse clock (__os_clock_mono_coarse)", before,
		    after);
	}

	/*
	 * --- 2. un-seeded RNG -- replays from the run's stream ---
	 * Off the simulator an un-seeded thread seeds from the clock and an
	 * ASLR-dependent address, which no seed reproduces.  Under it the
	 * draw takes the run's XTC_SIM_RNG_RAND stream instead, so it must
	 * NOT trip the guard, and re-activating with the same seed must
	 * draw the same value (xtc_sim_activate also zeroes the count).
	 */
	{
		uint64_t r1, r2;
		xtc_sim_activate(0xD371E511u);
		r1 = __os_rand_u64();
		xtc_sim_activate(0xD371E511u);
		r2 = __os_rand_u64();
		after = xtc_sim_nondeterminism_count();
		if (after != 0 || r1 != r2) {
			printf("  [guard] FAIL: an un-seeded __os_rand_u64 draw "
			    "under sim %s\n", after != 0 ? "tripped the guard" :
			    "did not replay from the run's seed");
			g_failures++;
		} else {
			printf("  [guard] OK: un-seeded RNG draw replays from the "
			    "run's seed (not trapped)\n");
		}
	}

	/*
	 * Setup-time draws: the virtual clock on, no run active (the window
	 * between xtc_sim_clock_enable and xtc_sim_exec_run).  An un-seeded
	 * thread seeds itself there, and its seed must be a function of the
	 * virtual clock alone: mixing in the state cell's TLS address made
	 * a DST harness's CREATE INDEX key, and so its tree, differ from one
	 * process to the next under ASLR.  Two fresh threads have their
	 * cells at different addresses, so they must still agree.
	 */
	{
		uint64_t r[2] = { 0, 0 };
		int rc;
		xtc_sim_deactivate();
		xtc_sim_clock_enable(0);
		rc = vclock_draws(123456789, r);
		xtc_sim_clock_disable();
		xtc_sim_activate(0xD371E511u);
		xtc_sim_strict(0);
		if (rc != 0 || r[0] != r[1]) {
			printf("  [guard] FAIL: an un-seeded __os_rand_u64 draw "
			    "under the virtual clock outside a run depends on "
			    "the thread (%s%016llx vs %016llx)\n",
			    rc != 0 ? "threads not concurrent: " : "",
			    (unsigned long long)r[0], (unsigned long long)r[1]);
			g_failures++;
		} else {
			printf("  [guard] OK: an un-seeded RNG draw under the "
			    "virtual clock outside a run is the same on every "
			    "thread\n");
		}
	}

	/* A SEEDED stream is deterministic and must NOT trip the guard,
	 * or it would fire on every legitimate draw. */
	{
		__os_rand_seed(0x2545F4914F6CDD1DULL);
		before = xtc_sim_nondeterminism_count();
		(void)__os_rand_u64();
		(void)__os_rand_u64();
		after = xtc_sim_nondeterminism_count();
		if (after != before) {
			printf("  [guard] FAIL: a SEEDED __os_rand_u64 draw "
			    "tripped the guard (%d -> %d) -- false positive\n",
			    before, after);
			g_failures++;
		} else {
			printf("  [guard] OK: seeded RNG draw not trapped "
			    "(no false positive)\n");
		}
	}

	/* --- 3. environment read -- ambient host state --- */
	{
		char buf[64];
		before = xtc_sim_nondeterminism_count();
		(void)__os_env_get("PATH", buf, sizeof buf);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("environment read (__os_env_get)",
		    before, after);
	}

	/* --- 4. raw OS thread id -- host-assigned, varies per run --- */
	{
		__os_thread_t self;
		memset(&self, 0, sizeof self);
		before = xtc_sim_nondeterminism_count();
		(void)__os_thread_self(&self);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("raw OS thread id (__os_thread_self)",
		    before, after);
	}

	/* --- 4b. a thread's run delay -- the host scheduler's --- */
	{
		int64_t rd = 0;
		int fd = -1;
		before = xtc_sim_nondeterminism_count();
		(void)__os_thread_run_delay_open(&fd);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("run delay (__os_thread_run_delay_open)",
		    before, after);
		before = xtc_sim_nondeterminism_count();
		(void)__os_thread_run_delay(fd, &rd);
		after = xtc_sim_nondeterminism_count();
		expect_trapped("run delay (__os_thread_run_delay)", before,
		    after);
		__os_thread_run_delay_close(fd);
	}

	/* --- 5. CPU topology -- a fixed synthetic host, not trapped --- */
	if (check_sim_topology() != 0)
		g_failures++;
	else
		printf("  [guard] OK: xtc_topology and xtc_thread_set_cpus "
		    "answer with the simulator's 8-CPU host (not trapped)\n");

	/* --- 6. host clock: trapped on the sim thread only --- */
	if (check_host_clock() != 0)
		g_failures++;
	else
		printf("  [guard] OK: host clock (__os_clock_host) trapped on "
		    "the simulator's thread, not on another; xtc_thrd_wait "
		    "refused there without a read\n");

	/* --- 7. an own spin on the simulator's thread: no spin --- */
	if (check_sim_thread_spin() != 0)
		g_failures++;
	else
		printf("  [guard] OK: an own-budget barrier and notify do not "
		    "spin on the simulator's thread\n");

	/* --- 8. spins already running at activation: host clock --- */
	if (check_spin_across_activate() != 0)
		g_failures++;
	else
		printf("  [guard] OK: own spins started before "
		    "xtc_sim_activate read only the host clock under it\n");

	if (g_failures != 0) {
		printf("FAIL: %d determinism-guard hole(s) -- AGENTS.md "
		    "yardstick #1 claims these classes are trapped\n",
		    g_failures);
		return 1;
	}
	printf("OK: determinism guard traps the real clock, the host clock "
	    "on the simulator's thread, env reads and raw thread ids; an "
	    "un-seeded RNG draw replays from the run's seed, "
	    "does not depend on the thread under the virtual clock, and a "
	    "seeded one is not trapped; the topology is the simulator's\n");
	return 0;
}
