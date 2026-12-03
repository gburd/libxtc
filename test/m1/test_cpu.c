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
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"

/* ncpus is always at least 1. */
static MunitResult
test_ncpus(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(__os_ncpus(), >=, 1);
	return MUNIT_OK;
}

#if !defined(__linux__)
/*
 * The lowest (which == 0) or highest (which == 1) CPU this process may
 * run on, or -1 where the platform does not pin.  2.1 has no
 * xtc_topology to list the usable CPUs, so this asks the kernel one id
 * at a time, which is the same question.  The cases below pin to it
 * rather than to CPU 0: CPU 0 is not usable inside a FreeBSD cpuset of
 * {1,3,5,7} or an illumos processor set of {1,3}, and hardcoding it made
 * them fail there for the platform's reason rather than the code's.
 * Linux reads the thread's affinity mask directly instead.
 */
static int
usable_cpu(int which)
{
	int cpu, lo = -1, hi = -1, restore = -1;

	for (cpu = 0; cpu < 1024; cpu++) {
		int rc = __os_thread_set_affinity(cpu);

		if (rc == XTC_E_NOSYS)
			return -1;
		if (rc == XTC_OK) {
			if (lo < 0) {
				lo = cpu;
				restore = cpu;
			}
			hi = cpu;
		}
	}
	/* Leave the thread where it may run, not on the last id tried. */
	if (restore >= 0)
		(void)__os_thread_set_affinity(restore);
	return which == 0 ? lo : hi;
}
#endif

/*
 * xtc_ncpus counts the USABLE CPUs, so it must agree with the number the
 * kernel actually lets this thread run on.  Both directions are real
 * defects and each has happened:
 *
 *   an OVERCOUNT breaks a caller outright -- it sizes a pool by the
 *   count and then pins the threads, and the pin is refused.  That was
 *   report 35: FreeBSD inside a cpuset and illumos inside (or outside)
 *   a processor set counted every ONLINE CPU.
 *
 *   an UNDERCOUNT loses parallelism silently.  The first version of this
 *   case asserted only `n > usable` and so could not see it, and the
 *   illumos count did undercount: it walked p_online() under a bound
 *   taken from the ONLINE cpu count while counting offline CPUs against
 *   it (P_OFFLINE is 0x0001, a non-negative value, so a ">= 0" test
 *   passed for one), losing one CPU per offline CPU -- 17 where 18 were
 *   pinnable, measured on a 20-CPU illumos host with one CPU offline.
 *
 * How strong the assertion can be depends on whether a pin OUTSIDE the
 * process's set is refused, which differs by platform and was measured
 * rather than assumed:
 *
 *   illumos refuses it.  processor_bind to a CPU in a foreign processor
 *   set fails, so the pin probe below is exactly the usable set and the
 *   assertion is an EQUALITY.  That is also the platform the undercount
 *   was on, so the guard sits where the bug is.
 *
 *   FreeBSD and Linux refuse it only for a process cpuset, not for a
 *   thread mask.  Under `cpuset -l 1,3,5,7` (no -c) on FreeBSD 15.1 the
 *   kernel reports 4 CPUs at CPU_LEVEL_WHICH and still accepts a pin to
 *   all 8, and Linux does the same under taskset.  Both numbers are
 *   right -- the mask says where the threads WILL run, the pin says what
 *   the kernel TOLERATES -- so the probe is only an upper bound there
 *   and the assertion is `n <= pinnable`, the direction that breaks a
 *   caller.
 *
 * A cgroup v2 CPU QUOTA is the remaining wrinkle: it is a share of TIME
 * over whatever CPUs the process may run on, not a set, so it caps
 * xtc_ncpus while every CPU of the mask stays pinnable.  Measured on a
 * 48-CPU Linux host under `systemd-run --user --scope -p CPUQuota=200%`:
 * xtc_ncpus 2, pinnable 48, both right.  Every container with a CPU
 * limit is in that state, CI included.  __os_cpu_quota_ncpus is the same
 * code xtc_ncpus asks, not a second reading of cpu.max: two derivations
 * of one number drifting apart is the illumos defect above, and a test
 * that reimplements what it checks is blind to that whole class.
 *
 * The count is the assertion, not the identities: 2.1 has no
 * xtc_topology to list them.  Unconditional rather than per-platform,
 * since the restriction can come from a cpuset, a taskset, a processor
 * set or a jail and no one host can arrange them all; whichever host
 * runs under a restriction exercises it.
 */
static MunitResult
test_ncpus_usable(const MunitParameter p[], void *d)
{
	int n = xtc_ncpus(), usable = 0, nosys = 0, cpu;
	int restore = -1, quota, want;
	(void)p; (void)d;

	munit_assert_int(n, >=, 1);
	/*
	 * Every CPU id the kernel might have, not a multiple of the count:
	 * the count is what is under test, so bounding the probe by it
	 * would let an undercount shorten its own check.  1024 is
	 * CPU_SETSIZE, the widest mask the pin APIs take.
	 */
	for (cpu = 0; cpu < 1024; cpu++) {
		int rc = __os_thread_set_affinity(cpu);
		if (rc == XTC_E_NOSYS) {
			nosys = 1;
			break;
		}
		if (rc == XTC_OK) {
			usable++;
			if (restore < 0)
				restore = cpu;
		}
	}
	if (nosys)
		return MUNIT_SKIP;   /* no pinning here: nothing to compare */
	munit_assert_int(usable, >=, 1);
	/* Put the thread back before asserting, so a failure does not also
	 * leave it pinned to the last CPU the loop tried. */
	if (restore >= 0)
		(void)__os_thread_set_affinity(restore);
	quota = __os_cpu_quota_ncpus();
	want = usable;
	if (quota > 0 && quota < usable)
		want = quota;
#if defined(__sun) || defined(__illumos__)
	/* A pin outside the processor set is refused here, so the probe is
	 * the usable set exactly: both directions. */
	if (n != want)
		munit_errorf("xtc_ncpus reports %d CPUs but the kernel "
		    "accepts a pin to %d%s", n, usable,
		    quota > 0 ? " (and a cgroup quota caps it)" : "");
#else
	/* A thread mask still tolerates a pin outside it, so the probe is
	 * an upper bound: assert the direction that breaks a caller. */
	if (n > want)
		munit_errorf("xtc_ncpus reports %d CPUs but the kernel "
		    "accepts a pin to only %d%s", n, usable,
		    quota > 0 ? " (and a cgroup quota caps it)" : "");
#endif
	return MUNIT_OK;
}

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

		/* Where nothing pins, CPU 0 is as good a probe as any. */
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

static MunitTest tests[] = {
	{ "/ncpus",       test_ncpus,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ncpus_usable", test_ncpus_usable, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/perf_effic",  test_perf_effic,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/qos_hint",    test_qos_hint,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/affinity",    test_affinity_hint, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/affinity_enforced", test_affinity_enforced, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/cpu", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
