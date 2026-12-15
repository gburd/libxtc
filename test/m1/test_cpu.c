/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m1/test_cpu.c
 *	CPU topology probes: total / performance / efficiency core
 *	counts, the reactor QoS hint, and the CPU-affinity hint
 *	(including an enforcement check that fails on a host that
 *	claims to pin but does not).
 */

#if defined(__linux__)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE
#  endif
#  include <sched.h>
#  include <pthread.h>
#  include <unistd.h>
#endif

#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_thread.h"
#include "xtc_exec.h"
#include "xtc_par.h"

/* ncpus is always at least 1. */
static MunitResult
test_ncpus(const MunitParameter p[], void *d)
{
	int n, quota;

	(void)p; (void)d;
	munit_assert_int(__os_ncpus(), >=, 1);
	/*
	 * xtc_ncpus counts the usable CPUs and xtc_topology lists them, so
	 * the two must AGREE.  Both directions matter and each caught a real
	 * defect: an OVERCOUNT breaks a caller outright, since it sizes a
	 * pool by the count and then pins the threads onto the list (report
	 * 35: FreeBSD inside a cpuset and illumos inside or outside a
	 * processor set counted every online CPU), and an UNDERCOUNT loses
	 * parallelism silently (the illumos count walked p_online() under a
	 * bound taken from the ONLINE count while counting offline CPUs
	 * against it, so it reported 17 where the list held 18).  A
	 * one-sided assertion would have missed the second, which is why
	 * this is equality.
	 *
	 * The one legitimate difference is a cgroup v2 CPU QUOTA, which is a
	 * share of TIME over whatever CPUs the process may run on and not a
	 * set of its own: it caps xtc_ncpus while xtc_topology still lists
	 * every CPU the threads run on, because there is no shorter list to
	 * give.  Measured on a 48-CPU host under `systemd-run --user --scope
	 * -p CPUQuota=200%`: xtc_ncpus 2, xtc_topology 48, both right.  Any
	 * container with a CPU limit is in that state, CI included.  So
	 * under a quota the assertion is that xtc_ncpus equals the QUOTA's
	 * count (clamped by the list, since the quota may exceed it), which
	 * is still an equality and still catches a drift in either
	 * direction.  __os_cpu_quota_ncpus is the same code xtc_ncpus asks,
	 * not a second reading of cpu.max.
	 */
	n = xtc_topology(NULL, 0);
	if (n != XTC_E_NOSYS) {               /* macOS has no topology */
		if (xtc_cpu_quota(&quota) != XTC_OK)
			quota = 0;                    /* no quota mechanism */
		munit_assert_int(quota, ==, __os_cpu_quota_ncpus() > 0 ?
		    __os_cpu_quota_ncpus() : 0);
		if (quota > 0)
			munit_assert_int(xtc_ncpus(), ==,
			    quota < n ? quota : n);
		else
			munit_assert_int(n, ==, xtc_ncpus());
	}
	return MUNIT_OK;
}

/*
 * Perf/efficiency split is internally consistent:
 *   1 <= perf <= total
 *   effic == 0  (symmetric hardware), or
 *   perf + effic == total  (asymmetric: P + E partition the CPUs).
 */
static MunitResult
test_perf_effic(const MunitParameter p[], void *d)
{
	int total, perf, effic;
	(void)p; (void)d;

	total = __os_ncpus();
	perf  = __os_ncpus_perf();
	effic = __os_ncpus_effic();

	munit_assert_int(perf, >=, 1);
	munit_assert_int(perf, <=, total);
	munit_assert_int(effic, >=, 0);

	if (effic == 0)
		munit_assert_int(perf, ==, total);
	else
		munit_assert_int(perf + effic, ==, total);

	return MUNIT_OK;
}

/* The reactor QoS hint is best-effort and must never fault or fail;
 * it is a no-op on platforms without a QoS API. */
static MunitResult
test_qos_hint(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	__os_thread_apply_default_qos();
	__os_thread_apply_default_qos();   /* idempotent */
	return MUNIT_OK;
}

#if !defined(__linux__)
/*
 * The lowest (which == 0) or highest (which == 1) CPU this process may
 * run on, or -1 where the platform reports no topology (macOS).
 * xtc_topology lists exactly the usable CPUs -- every one is a CPU
 * xtc_thread_set_cpus accepts -- so this is what the cases below pin
 * to: CPU 0 is not usable inside a FreeBSD cpuset of {1,3,5,7} or an
 * illumos processor set of {1,3}, and hardcoding it made three cases
 * fail there for the platform's reason rather than the code's.  Linux
 * reads the thread's affinity mask directly instead, which is the same
 * set and needs no topology call.
 */
static int
usable_cpu(int which)
{
	xtc_topology_cpu_t t[256];
	int n, i;

	n = xtc_topology(NULL, 0);
	if (n < 1)
		return -1;
	if (n > 256)
		n = 256;
	for (i = 0; i < n; i++)
		t[i].size = sizeof t[i];
	if (xtc_topology(t, n) < 1)
		return -1;
	return which == 0 ? t[0].cpu : t[n - 1].cpu;
}
#endif

/*
 * The CPU-affinity hint: a negative CPU is rejected; a valid CPU on the
 * calling thread returns OK (Linux pin, macOS advisory tag) or NOSYS on
 * an unported platform.  Either way it must not fault.
 */
static MunitResult
test_affinity_hint(const MunitParameter p[], void *d)
{
	int rc;
	(void)p; (void)d;

	munit_assert_int(__os_thread_set_affinity(-1), ==, XTC_E_INVAL);

#if defined(__linux__)
	{
		/* Only CPUs this thread may use: a cpuset can leave out CPU 0
		 * and the last CPU (a pin outside it is refused, by design). */
		cpu_set_t allowed;
		int i, lo = -1, hi = -1;
		CPU_ZERO(&allowed);
		munit_assert_int(pthread_getaffinity_np(pthread_self(),
		    sizeof allowed, &allowed), ==, 0);
		for (i = 0; i < CPU_SETSIZE; i++)
			if (CPU_ISSET(i, &allowed)) {
				if (lo < 0) lo = i;
				hi = i;
			}
		munit_assert_int(lo, >=, 0);
		munit_assert_int(__os_thread_set_affinity(lo), ==, XTC_OK);
		munit_assert_int(__os_thread_set_affinity(hi), ==, XTC_OK);
		(void)pthread_setaffinity_np(pthread_self(), sizeof allowed,
		    &allowed);
		(void)rc;
	}
#else
	{
		int lo = usable_cpu(0), hi = usable_cpu(1);

		/* Where there is no topology nothing is enforced either, so
		 * CPU 0 is as good a probe as any. */
		if (lo < 0) {
			lo = 0;
			hi = 0;
		}
		rc = __os_thread_set_affinity(lo);
		munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);

		rc = __os_thread_set_affinity(hi);
		munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
	}
#endif
	return MUNIT_OK;
}

/*
 * Enforcement check: this FAILS when a host that promises to pin does
 * not actually do so.  "Properly supporting the CPU-pin hint" is
 * platform-specific:
 *   - Linux: __os_thread_set_affinity is a hard pin, so we verify the
 *     thread's effective affinity mask is exactly {cpu} AND that it is
 *     actually running on that CPU.  A restrictive cpuset/seccomp that
 *     silently refuses the pin makes this fail -- which is the intent.
 *   - Apple Silicon: the kernel accepts the affinity tag but ignores
 *     it (no enforcement is promised), so physical placement is
 *     unverifiable; we assert the API is accepted and SKIP the
 *     enforcement assertion rather than fail on a guarantee the
 *     platform never makes.
 *   - Other platforms: SKIP until an enforcement check is ported.
 */
static MunitResult
test_affinity_enforced(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
#if defined(__linux__)
	{
		cpu_set_t mask, allowed;
		int cpu = -1;
		int i, set_count;

		/* The first CPU this thread may run on: CPU 0 is not in every
		 * cpuset (a container or CI runner given CPUs 2-3, say). */
		CPU_ZERO(&allowed);
		munit_assert_int(
		    pthread_getaffinity_np(pthread_self(), sizeof allowed, &allowed),
		    ==, 0);
		for (i = 0; i < CPU_SETSIZE && cpu < 0; i++)
			if (CPU_ISSET(i, &allowed))
				cpu = i;
		munit_assert_int(cpu, >=, 0);

		munit_assert_int(__os_thread_set_affinity(cpu), ==, XTC_OK);

		CPU_ZERO(&mask);
		munit_assert_int(
		    pthread_getaffinity_np(pthread_self(), sizeof mask, &mask),
		    ==, 0);
		munit_assert_true(CPU_ISSET(cpu, &mask));
		set_count = 0;
		for (i = 0; i < CPU_SETSIZE; i++)
			if (CPU_ISSET(i, &mask))
				set_count++;
		munit_assert_int(set_count, ==, 1);   /* exactly {cpu} */

		for (i = 0; i < 1000 && sched_getcpu() != cpu; i++)
			sched_yield();
		munit_assert_int(sched_getcpu(), ==, cpu);
		(void)pthread_setaffinity_np(pthread_self(), sizeof allowed,
		    &allowed);           /* leave the thread as it was */
		return MUNIT_OK;
	}
#elif defined(__APPLE__)
	munit_assert_int(__os_thread_set_affinity(0), ==, XTC_OK);
#  if defined(__aarch64__) || defined(__arm64__)
	/* Apple Silicon ignores affinity tags; enforcement unverifiable. */
	return MUNIT_SKIP;
#  else
	return MUNIT_OK;        /* Intel macOS: advisory tag accepted */
#  endif
#else
	{
		int cpu = usable_cpu(0);

		munit_assert_int(__os_thread_set_affinity(cpu < 0 ? 0 : cpu),
		    ==, XTC_OK);
	}
	return MUNIT_SKIP;
#endif
}

/*
 * xtc_topology: the count matches a sizing call, every group id names a
 * CPU of its own group (the lowest one), siblings agree, capacity is in
 * 0..1024 with the fastest at 1024, and a short array gets only its
 * prefix.  NOSYS is allowed only where no per-CPU source exists.
 */
static MunitResult
test_topology(const MunitParameter p[], void *d)
{
	xtc_topology_cpu_t t[256], one[2];
	int n, m, i, j, top = 0;

	(void)p;
	(void)d;
	n = xtc_topology(NULL, 0);
#if defined(__APPLE__)
	(void)t;
	(void)one;
	(void)m;
	(void)i;
	(void)j;
	(void)top;
	munit_assert_int(n, ==, XTC_E_NOSYS);
	return MUNIT_SKIP;
#else
	munit_assert_int(n, >=, 1);
	munit_assert_int(xtc_topology(NULL, 1), ==, XTC_E_INVAL);
	t[0].size = 0;
	munit_assert_int(xtc_topology(t, 1), ==, XTC_E_INVAL);
	t[0].size = sizeof t[0];
	m = xtc_topology(t, 256);
	munit_assert_int(m, ==, n);
	if (m > 256)
		m = 256;
	for (i = 0; i < m; i++) {
		munit_assert_size(t[i].size, ==, sizeof t[i]);
		munit_assert_int(t[i].cpu, >=, 0);
		munit_assert_int(t[i].capacity, >=, 0);
		munit_assert_int(t[i].capacity, <=, 1024);
		if (t[i].capacity > top)
			top = t[i].capacity;
		munit_assert_true(t[i].core == -1 || t[i].core <= t[i].cpu);
		munit_assert_true(t[i].l2 == -1 || t[i].l2 <= t[i].cpu);
		munit_assert_true(t[i].l3 == -1 || t[i].l3 <= t[i].cpu);
		for (j = 0; j < m; j++) {
			if (t[j].cpu == t[i].core) /* the core's own CPU */
				munit_assert_int(t[j].core, ==, t[i].core);
			if (t[i].core >= 0 && t[j].core == t[i].core) {
				/* SMT siblings share a package, L2 and node. */
				munit_assert_int(t[j].package, ==,
				    t[i].package);
				munit_assert_int(t[j].l2, ==, t[i].l2);
				munit_assert_int(t[j].node, ==, t[i].node);
			}
		}
	}
	munit_assert_true(top == 0 || top == 1024);
#if defined(__linux__)
	{
		/* Only the CPUs this thread may run on, as xtc_ncpus. */
		cpu_set_t mask;
		CPU_ZERO(&mask);
		munit_assert_int(sched_getaffinity(0, sizeof mask, &mask), ==,
		    0);
		munit_assert_int(n, ==, CPU_COUNT(&mask));
		for (i = 0; i < m; i++)
			munit_assert_true(CPU_ISSET(t[i].cpu, &mask));
	}
#endif
	/*
	 * The header promises "the usable CPUs", and what a caller does with
	 * the list is plan threads onto it (davros's --engines plan), so
	 * every CPU reported must be one the kernel accepts a pin to.  This
	 * is the invariant report 35 broke on FreeBSD, where the probe
	 * listed every online CPU and numbered them 0..n-1, and on illumos,
	 * where it listed every cpu_info kstat including CPUs in a processor
	 * set this process is not in.  Asserted on every platform, since the
	 * restriction can come from a cpuset, a taskset, a processor set or
	 * a jail, and no test can arrange all of those.
	 */
	for (i = 0; i < m; i++) {
		int one_cpu = t[i].cpu;
		int prc = xtc_thread_set_cpus(&one_cpu, 1);

		if (prc == XTC_E_NOSYS)
			break;          /* no pinning here: nothing to check */
		if (prc != XTC_OK)
			munit_errorf("xtc_topology reported CPU %d, which "
			    "xtc_thread_set_cpus refuses (%d)", t[i].cpu, prc);
	}
	/* Put the thread back on everything it was allowed, so a later case
	 * is not left pinned to one CPU. */
	{
		int all[256];
		int k = 0;
		for (i = 0; i < m && k < 256; i++)
			all[k++] = t[i].cpu;
		if (k > 0)
			(void)xtc_thread_set_cpus(all, k);
	}
	/* A two-element array strides by its own size and gets the prefix. */
	memset(one, 0x5a, sizeof one);
	one[0].size = sizeof one[0];
	munit_assert_int(xtc_topology(one, 1), ==, n);
	munit_assert_int(one[0].cpu, ==, t[0].cpu);
	munit_assert_int(one[1].cpu, ==, 0x5a5a5a5a); /* untouched */
	{
		/* An odd stride (an older, shorter view plus a byte) puts
		 * element 1 at an unaligned offset; it is written byte-wise
		 * (UBSan checks the alignment). */
		static unsigned char odd[4 * (sizeof(size_t) + 9)];
		size_t sz = sizeof(size_t) + 2 * sizeof(int) + 1, got;
		int cpu1;
		memset(odd, 0, sizeof odd);
		memcpy(odd, &sz, sizeof sz);
		munit_assert_int(xtc_topology(
		    (xtc_topology_cpu_t *)(void *)odd, 4), ==, n);
		if (n >= 2) {
			memcpy(&got, odd + sz, sizeof got);
			memcpy(&cpu1, odd + sz + sizeof(size_t), sizeof cpu1);
			munit_assert_size(got, ==, sz);
			munit_assert_int(cpu1, ==, t[1].cpu);
		}
	}
	return MUNIT_OK;
#endif
}

/* A proc on the default fiber stack: xtc_topology must fit in it. */
static int g_fiber_topo_rc;

static void
topo_in_fiber(void *arg)
{
	xtc_topology_cpu_t t[4];

	(void)arg;
	memset(t, 0, sizeof t);
	t[0].size = sizeof t[0];
	g_fiber_topo_rc = xtc_topology(t, 4);
}

static MunitResult
test_topology_fiber(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop;

	(void)p;
	(void)d;
	g_fiber_topo_rc = 0;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, topo_in_fiber, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(g_fiber_topo_rc, ==, xtc_topology(NULL, 0));
	return MUNIT_OK;
}

/*
 * xtc_thread_set_cpus: a bad list is XTC_E_INVAL; a two-CPU set pins
 * the thread to exactly those two where the platform pins to a set.
 */
static MunitResult
test_set_cpus(const MunitParameter p[], void *d)
{
	int bad = -1, rc;

	(void)p;
	(void)d;
	munit_assert_int(xtc_thread_set_cpus(NULL, 1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thread_set_cpus(&bad, 1), ==, XTC_E_INVAL);
#if defined(__linux__)
	{
		cpu_set_t allowed, mask;
		int pair[2], k = 0, i;
		CPU_ZERO(&allowed);
		munit_assert_int(pthread_getaffinity_np(pthread_self(),
		                     sizeof allowed, &allowed),
		    ==, 0);
		for (i = 0; i < CPU_SETSIZE && k < 2; i++)
			if (CPU_ISSET(i, &allowed))
				pair[k++] = i;
		if (k < 2)
			return MUNIT_SKIP;
		{
			/* A set with a CPU that does not exist is refused,
			 * and the thread's mask is left alone. */
			long conf = sysconf(_SC_NPROCESSORS_CONF);
			int with_bad[2] = { pair[0], (int)conf };
			if (conf > 0 && conf < CPU_SETSIZE) {
				munit_assert_int(xtc_thread_set_cpus(with_bad, 2),
				    ==, XTC_E_INVAL);
				munit_assert_int(pthread_getaffinity_np(
				                     pthread_self(), sizeof mask,
				                     &mask),
				    ==, 0);
				munit_assert_true(CPU_EQUAL(&mask, &allowed));
			}
		}
		munit_assert_int(xtc_thread_set_cpus(pair, 2), ==, XTC_OK);
		munit_assert_int(pthread_getaffinity_np(pthread_self(),
		                     sizeof mask, &mask),
		    ==, 0);
		munit_assert_int(CPU_COUNT(&mask), ==, 2);
		munit_assert_true(CPU_ISSET(pair[0], &mask));
		munit_assert_true(CPU_ISSET(pair[1], &mask));
		(void)pthread_setaffinity_np(pthread_self(), sizeof allowed,
		    &allowed);
	}
	(void)rc;
#else
	{
		int cpu = usable_cpu(0);

		if (cpu < 0)
			cpu = 0;
		rc = xtc_thread_set_cpus(&cpu, 1);
		munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
	}
#endif
	return MUNIT_OK;
}

/*
 * xtc_thread_set_qos: every defined class is accepted or reported
 * XTC_E_NOSYS, an undefined one is always XTC_E_INVAL, and the call
 * leaves the thread able to keep running.  The EFFECT (which core the
 * scheduler picks) is not assertable from inside the process on either
 * platform that has one, so this pins the CONTRACT; the measured effect
 * is in the notes for report 25.2.
 */
static MunitResult
test_set_qos(const MunitParameter p[], void *d)
{
	static const int classes[] = { XTC_QOS_DEFAULT, XTC_QOS_EFFICIENT,
		XTC_QOS_PERFORMANCE };
	size_t i;
	int rc, nosys = 0;

	(void)p;
	(void)d;
	/* An unknown class is refused BEFORE any platform call, so the
	 * answer is XTC_E_INVAL even where the platform has no classes --
	 * never XTC_E_NOSYS, which would hide a caller's typo. */
	munit_assert_int(xtc_thread_set_qos(-1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thread_set_qos(3), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thread_set_qos(1 << 20), ==, XTC_E_INVAL);

	for (i = 0; i < sizeof classes / sizeof classes[0]; i++) {
		rc = xtc_thread_set_qos(classes[i]);
		munit_assert_true(rc == XTC_OK || rc == XTC_E_NOSYS);
		if (rc == XTC_E_NOSYS)
			nosys++;
	}
	/* Whatever the platform does, it does consistently: all three
	 * classes work or none does. */
	munit_assert_true(nosys == 0 || nosys == 3);
#if defined(__linux__)
	/* Linux has no per-thread power class, and must say so rather than
	 * pretend by mapping onto nice. */
	munit_assert_int(nosys, ==, 3);
#endif
	/* Back to the default, and the thread still runs. */
	munit_assert_true(xtc_thread_set_qos(XTC_QOS_DEFAULT) == XTC_OK ||
	    nosys == 3);
	munit_assert_int(xtc_ncpus(), >=, 1);
	return MUNIT_OK;
}

/*
 * An executor and a par pool take the class in their options: a defined
 * one is accepted (the threads apply it to themselves, and a platform
 * without classes simply ignores it), an undefined one is refused
 * BEFORE any thread starts.
 */
static MunitResult
test_qos_opts(const MunitParameter p[], void *d)
{
	xtc_exec_opts_t eo = XTC_EXEC_OPTS_INIT;
	xtc_par_opts_t po = XTC_PAR_OPTS_INIT;
	xtc_exec_t *e = NULL;
	xtc_par_t *pl = NULL;

	(void)p;
	(void)d;
	eo.n_loops = 1;
	eo.qos = XTC_QOS_EFFICIENT;
	munit_assert_int(xtc_exec_create(&eo, &e), ==, XTC_OK);
	munit_assert_not_null(e);
	xtc_exec_destroy(e);

	eo.qos = 99;
	e = NULL;
	munit_assert_int(xtc_exec_create(&eo, &e), ==, XTC_E_INVAL);
	munit_assert_null(e);

	po.n_workers = 2;
	po.qos = XTC_QOS_PERFORMANCE;
	munit_assert_int(xtc_par_create(&po, &pl), ==, XTC_OK);
	munit_assert_not_null(pl);
	xtc_par_destroy(pl);

	po.qos = -7;
	pl = NULL;
	munit_assert_int(xtc_par_create(&po, &pl), ==, XTC_E_INVAL);
	munit_assert_null(pl);
	return MUNIT_OK;
}

/*
 * xtc_thread_set_sched: an unknown policy is XTC_E_INVAL; on Linux each
 * policy is the thread's afterwards, and a par pool's threads take the
 * one in its options.  The policy is tried on a thread of its own, since
 * an unprivileged thread cannot always leave SCHED_IDLE.
 */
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

static void *
sched_try(void *arg)
{
	int *io = arg;

	io[1] = xtc_thread_set_sched(io[0]);
	io[2] = thread_policy();
	return NULL;
}

static int g_par_policy[4];

static void
par_policy_fn(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)start;
	(void)end;
	if (worker >= 0 && worker < 4)
		g_par_policy[worker] = thread_policy();
	/* Long enough per item that the pool threads wake and take some. */
	(void)xtc_thrd_sleep_ns(2 * 1000 * 1000);
}
#endif

static MunitResult
test_set_sched(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
	munit_assert_int(xtc_thread_set_sched(-1), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thread_set_sched(3), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thread_set_sched(XTC_THREAD_SCHED_NORMAL), ==,
	    XTC_OK);
#if defined(__linux__)
	{
		static const int pol[3][2] = {
			{ XTC_THREAD_SCHED_NORMAL, SCHED_OTHER },
			{ XTC_THREAD_SCHED_BATCH, SCHED_BATCH },
			{ XTC_THREAD_SCHED_IDLE, SCHED_IDLE } };
		xtc_par_opts_t po = XTC_PAR_OPTS_INIT;
		xtc_par_t *pl = NULL;
		pthread_t th;
		int io[3], i;

		for (i = 0; i < 3; i++) {
			io[0] = pol[i][0];
			io[1] = io[2] = -99;
			munit_assert_int(pthread_create(&th, NULL, sched_try, io),
			    ==, 0);
			munit_assert_int(pthread_join(th, NULL), ==, 0);
			munit_assert_int(io[1], ==, XTC_OK);
			munit_assert_int(io[2], ==, pol[i][1]);
		}
		po.n_workers = 3;
		po.sched = 9;
		munit_assert_int(xtc_par_create(&po, &pl), ==, XTC_E_INVAL);
		po.sched = XTC_THREAD_SCHED_IDLE;
		po.spin_ns = 0;
		munit_assert_int(xtc_par_create(&po, &pl), ==, XTC_OK);
		for (i = 0; i < 4; i++)
			g_par_policy[i] = -99;
		/* 30 items of 2 ms; a worker that took none keeps -99, and at
		 * least one pool thread takes some. */
		munit_assert_int(xtc_par_run(pl, par_policy_fn, NULL, 30, 1),
		    ==, XTC_OK);
		xtc_par_destroy(pl);
		munit_assert_true(g_par_policy[1] == SCHED_IDLE ||
		    g_par_policy[2] == SCHED_IDLE);
		for (i = 1; i < 3; i++)
			munit_assert_true(g_par_policy[i] == SCHED_IDLE ||
			    g_par_policy[i] == -99);
		/* The caller, worker 0, keeps its own. */
		munit_assert_true(g_par_policy[0] == SCHED_OTHER ||
		    g_par_policy[0] == -99);
		munit_assert_int(thread_policy(), ==, SCHED_OTHER);
	}
#endif
	return MUNIT_OK;
}

static MunitTest tests[] = { { "/ncpus", test_ncpus, NULL, NULL,
	                         MUNIT_TEST_OPTION_NONE, NULL },
	{ "/perf_effic", test_perf_effic, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/qos_hint", test_qos_hint, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/affinity", test_affinity_hint, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/affinity_enforced", test_affinity_enforced, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/topology", test_topology, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/topology_fiber", test_topology_fiber, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/set_cpus", test_set_cpus, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/set_qos", test_set_qos, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/qos_opts", test_qos_opts, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/set_sched", test_set_sched, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL } };
static const MunitSuite suite = { "/m1/cpu", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
