/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_cpu.c
 *	CPU and NUMA topology probes.  Linux uses /sys/devices/system/cpu
 *	and /sys/devices/system/node; other platforms get a single-node
 *	answer until M5.5+ ports them.
 *
 *	Container/cgroup awareness (PLAN.md 19.15): on Linux, __os_ncpus
 *	and __os_mem_max first consult cgroup v2's cpu.max / memory.max so
 *	a process confined by Kubernetes/Docker/systemd sees the cap it is
 *	actually limited to, not the raw host's hardware -- the number a
 *	default reactor/memory-cap sizing decision needs.  Each limit is
 *	the MINIMUM over the chain from the process's own cgroup (named by
 *	/proc/self/cgroup) up to the root, which is what the kernel
 *	enforces; see "the cgroup v2 chain" below for why the root's own
 *	files are not the answer.  Falls back to
 *	the uncapped host probe (/proc/cpuinfo via sysconf, or
 *	sysconf(_SC_PHYS_PAGES)) when cgroup v2 is absent, unreadable, or
 *	reports "max" (unlimited) at every level.  The file paths and the
 *	chain itself are overridable via a
 *	test-only seam (__xtc_os_cgroup_cpu_path_override /
 *	__xtc_os_cgroup_mem_path_override / __xtc_os_cgroup_self_override)
 *	so a unit test can point them
 *	at a fixture file or a fake tree instead of the real /sys -- no root
 *	or real
 *	cgroup required.  This is a one-time host probe, not a hot path
 *	and not called from any DST sim-reachable code path (every
 *	xtc_res_init / xtc_exec_init / xtc_loop_init call site runs before
 *	xtc_sim_activate; see src/evt/sim.c), so no sim guard is needed.
 */

#define _GNU_SOURCE

#include "xtc_int.h"

#include <limits.h>   /* PATH_MAX: the cgroup chain's directory names */
#include <errno.h>    /* ERANGE: a cpuset wider than cpuset_t (FreeBSD) */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#if defined(_WIN32)
# include <windows.h>
#else
# include <unistd.h>
# if defined(__linux__)
#  include <sched.h>
# endif
# if defined(__FreeBSD__)
#  include <sys/param.h>
#  include <sys/cpuset.h>     /* cpuset_getaffinity: the usable CPU count */
# endif
# if defined(__sun) || defined(__illumos__)
#  include <sys/processor.h>   /* processorid_t */
#  include <sys/procset.h>
#  include <sys/pset.h>       /* pset_info: the usable CPUs */
# endif
#endif

#if defined(__APPLE__)
# include <sys/sysctl.h>

/* Read an integer hw.* sysctl by name; returns -1 if unavailable. */
static int
__darwin_sysctl_int(const char *name)
{
	int64_t val = 0;
	size_t len = sizeof val;
	if (sysctlbyname(name, &val, &len, NULL, 0) != 0)
		return -1;
	return (int)val;
}
#endif

#if defined(__linux__)
/* Test-only override for the cgroup v2 file paths (see os_cpu.h): a
 * unit test points these at a fixture file so the parsing logic is
 * exercised without root or a real cgroup.  NULL (the default) means
 * "use the real /sys/fs/cgroup path". */
static const char *__cgroup_cpu_path_override;
static const char *__cgroup_mem_path_override;
static const char *__cgroup_self_path_override;
static const char *__cgroup_root_override;

void
__xtc_os_cgroup_cpu_path_override(const char *path)
{
	__cgroup_cpu_path_override = path;
}

void
__xtc_os_cgroup_mem_path_override(const char *path)
{
	__cgroup_mem_path_override = path;
}

void
__xtc_os_cgroup_self_override(const char *self_path, const char *root)
{
	__cgroup_self_path_override = self_path;
	__cgroup_root_override = root;
}

/* Read the first line of "path" into buf (NUL-terminated, trailing
 * newline stripped).  Returns 0 on success, -1 if the file cannot be
 * opened or read. */
static int
__read_first_line(const char *path, char *buf, size_t bufsize)
{
	FILE *f;
	size_t n;

	f = fopen(path, "r");  /* XTC_BLOCKING_OK: one-shot host probe */
	if (f == NULL)
		return -1;
	if (fgets(buf, (int)bufsize, f) == NULL) {  /* XTC_BLOCKING_OK: one-shot host probe */
		(void)fclose(f);
		return -1;
	}
	(void)fclose(f);
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

/*
 * ---- the cgroup v2 chain ----
 *
 * A process's effective limit is NOT at /sys/fs/cgroup/<file>.  That is
 * the cgroup v2 ROOT, which has neither memory.max nor cpu.max (the
 * root cannot be limited), so reading only that path reports "no limit"
 * on every ordinary host: under `systemd-run --scope -p MemoryMax=64M`
 * the scope's own memory.max holds 67108864 while
 * /sys/fs/cgroup/memory.max does not exist at all.  Reading the root
 * happened to work inside a container because the cgroup NAMESPACE makes
 * the container's own cgroup appear as the root, and /proc/self/cgroup
 * then reads "0::/" -- which the walk below handles as the one-level
 * case, so containers see exactly what they saw before.
 *
 * The kernel enforces the MINIMUM over the chain from the process's own
 * cgroup up to the root: an ancestor's cap binds a descendant that sets
 * a larger one.  So each limit is the minimum of what every level sets,
 * and a level that says "max" (or has no file) simply contributes
 * nothing.
 *
 * __cgroup_self_dir writes the process's own cgroup directory into `out`
 * and returns 0, or returns -1 when there is no cgroup v2 path to walk
 * (a v1 line, an unreadable /proc/self/cgroup, a path that does not
 * fit).  cgroup v1 keeps its limits elsewhere and is not handled.
 */
static int
__cgroup_self_dir(char *out, size_t cap)
{
	const char *self = __cgroup_self_path_override != NULL ?
	    __cgroup_self_path_override : "/proc/self/cgroup";
	const char *root = __cgroup_root_override != NULL ?
	    __cgroup_root_override : "/sys/fs/cgroup";
	char line[PATH_MAX];

	if (__read_first_line(self, line, sizeof line) != 0)
		return -1;
	/* A cgroup v2 line is "0::<path>"; a v1 line names controllers. */
	if (strncmp(line, "0::", 3) != 0 || line[3] != '/')
		return -1;
	if ((size_t)snprintf(out, cap, "%s%s", root, line + 3) >= cap)
		return -1;
	/* "0::/" leaves a trailing slash, which would make the walk's first
	 * candidate "<root>//<file>": harmless, but trim it so the loop's
	 * stop test below is the only place that knows about the root. */
	if (out[0] != '\0' && out[strlen(out) - 1] == '/')
		out[strlen(out) - 1] = '\0';
	return 0;
}

/*
 * Call `fn` with the contents of `file` in each cgroup of this process's
 * chain, deepest first, and return the number of levels at which `fn`
 * reported a limit.  `fn` returns 0 when the line sets no limit ("max",
 * unparseable) and non-zero when it does, having folded it into `acc`.
 *
 * The per-file test override means "read exactly this one file and
 * nothing else", so an existing fixture test still exercises the parsing
 * with no cgroup at all.
 */
static int
__cgroup_walk(const char *file, const char *override,
    int (*fn)(const char *line, void *acc), void *acc)
{
	char dir[PATH_MAX], f[PATH_MAX], line[128];
	const char *root = __cgroup_root_override != NULL ?
	    __cgroup_root_override : "/sys/fs/cgroup";
	size_t rootlen = strlen(root);
	int found = 0;
	char *slash;

	if (override != NULL)
		return __read_first_line(override, line, sizeof line) == 0 &&
		    fn(line, acc) ? 1 : 0;
	if (__cgroup_self_dir(dir, sizeof dir) != 0)
		return 0;
	for (;;) {
		if ((size_t)snprintf(f, sizeof f, "%s/%s", dir, file) <
		    sizeof f &&
		    __read_first_line(f, line, sizeof line) == 0 &&
		    fn(line, acc))
			found++;
		/* Up one level, stopping once `dir` IS the root (whose own
		 * directory holds no limit file anyway). */
		if (strlen(dir) <= rootlen ||
		    (slash = strrchr(dir + rootlen, '/')) == NULL)
			break;
		*slash = '\0';
	}
	return found;
}

/* One level's memory.max, folded into a running minimum. */
static int
__cgroup_mem_fold(const char *line, void *acc)
{
	int64_t *best = acc;
	long long lim;
	char *end;

	if (strncmp(line, "max", 3) == 0)
		return 0;
	lim = strtoll(line, &end, 10);
	if (end == line || lim <= 0)
		return 0;
	if (*best < 0 || (int64_t)lim < *best)
		*best = (int64_t)lim;
	return 1;
}

/*
 * cgroup v2 cpu.max: "<quota> <period>" in microseconds, or
 * "max <period>" for no limit.  Effective CPU count is
 * ceil(quota/period), clamped to [1, hw_ncpus].  Returns -1 if no
 * cgroup in the chain limits this process, so the caller falls back to
 * the hardware count.
 */
struct cpu_fold {
	int hw;        /* the hardware count, the clamp's ceiling */
	int best;      /* the smallest count any level allows; -1 none yet */
};

static int
__cgroup_cpu_fold(const char *line, void *acc)
{
	struct cpu_fold *c = acc;
	long long quota, period, q;
	char *end;
	int n;

	if (strncmp(line, "max", 3) == 0)
		return 0;   /* unlimited at this level */
	quota = strtoll(line, &end, 10);
	if (end == line || quota <= 0)
		return 0;
	while (*end == ' ') end++;
	period = strtoll(end, &end, 10);
	if (period <= 0)
		return 0;

	/* ceil(quota / period) by division alone, so a maliciously-huge
	 * quota (a local user who can write the cgroup file) cannot
	 * overflow it: quota + period - 1 can, and signed overflow is UB.
	 * The quotient is compared before it is narrowed to an int, because
	 * the ceiling c->hw may be INT_MAX (__os_cpu_quota_ncpus asks for
	 * the quota unclamped). */
	q = quota / period + (quota % period != 0 ? 1 : 0);
	if (q > (long long)c->hw)
		q = c->hw;
	n = q < 1 ? 1 : (int)q;
	if (c->best < 0 || n < c->best)
		c->best = n;
	return 1;
}

static int
__cgroup_cpu_quota_ncpus(int hw_ncpus)
{
	struct cpu_fold c;

	c.hw = hw_ncpus;
	c.best = -1;
	(void)__cgroup_walk("cpu.max", __cgroup_cpu_path_override,
	    __cgroup_cpu_fold, &c);
	return c.best;
}
#endif /* __linux__ */

#if defined(__sun) || defined(__illumos__)
/* qsort order for processor ids: ascending. */
static int
cpu_id_cmp(const void *a, const void *b)
{
	processorid_t x = *(const processorid_t *)a;
	processorid_t y = *(const processorid_t *)b;

	return (x > y) - (x < y);
}
#endif

/*
 * PUBLIC: int __os_cpu_usable __P((int *, int));
 *
 * The CPUs the calling process may actually run on, as both a COUNT and
 * an id list.  Returns the count and writes the ids (ascending) into
 * ids[0..min(count, max)) when ids is non-NULL, so a caller that uses
 * the list must clamp its loop to max.  Returns -1 where the platform
 * has no such mechanism, which means "keep your own answer".
 *
 * 2.1 has no xtc_topology, so there is only one caller here; the list
 * half exists so the backport stays identical in behaviour to 2.6's,
 * where both __os_ncpus and xtc_topology go through this and two
 * separate derivations of "usable" had drifted apart (2.6's illumos
 * count walked p_online() and bounded the walk by the ONLINE cpu count
 * while counting offline CPUs against it, so one offline CPU cost one
 * usable CPU).  2.1 had the same undercount in __os_ncpus.
 *
 * Linux and Windows are not here and keep their own derivations: Linux
 * intersects the thread's affinity mask with a cgroup quota, and
 * Windows asks GetSystemInfo.
 */
int
__os_cpu_usable(int *ids, int max)
{
#if defined(__FreeBSD__)
	/*
	 * CPU_LEVEL_WHICH is the level that answers "what may run now",
	 * measured on FreeBSD 15.1 against what the kernel actually accepts
	 * for a pin: under `cpuset -c -l 1,3,5,7` all of CPU_LEVEL_CPUSET,
	 * CPU_LEVEL_WHICH and a pin agree on {1,3,5,7}, but under a plain
	 * `cpuset -l 1,3,5,7` (a THREAD mask, which the kernel re-expands
	 * inside the process's set, so a pin outside it still succeeds)
	 * CPU_LEVEL_CPUSET reports all 8 and CPU_LEVEL_WHICH reports 4.
	 * Reporting 4 there matches Linux, where sched_getaffinity under
	 * taskset reports the 4 of the thread mask while a
	 * sched_setaffinity outside it also succeeds: both platforms
	 * describe where the caller's threads WILL run, not the widest set
	 * the kernel would tolerate.  CPU_LEVEL_ROOT is the whole machine
	 * and is never it.  CPU_WHICH_PID with id -1 is this process.
	 *
	 * NB a pin outside a THREAD mask succeeding is why a pin sweep is
	 * not ground truth for this count on FreeBSD or Linux (it is on
	 * illumos, where processor_bind refuses one); test_ncpus_usable,
	 * which compares the two, says so where it asserts.
	 *
	 * cpuset_getaffinity fails ERANGE when the set does not fit the
	 * size passed, which happens when the kernel's MAXCPU exceeds the
	 * CPU_SETSIZE this was compiled against, so the buffer grows
	 * instead of silently reporting the whole machine.  No host here
	 * can produce that (CPU_SETSIZE and kern.smp.maxcpus are both 1024
	 * on the FreeBSD host measured), so the growth path is reasoned
	 * from cpuset_getaffinity(2), not measured.
	 */
	cpuset_t one;
	void *buf = NULL;
	size_t sz = sizeof one;
	cpuset_t *set = &one;
	int i, lim, n = 0;

	CPU_ZERO(&one);
	while (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, sz,
	    set) != 0) {
		if (buf != NULL)
			__os_free(buf);
		/* 1 MiB of mask is 8,388,608 CPUs: a kernel that needs more
		 * is not a host this answer is for. */
		if (errno != ERANGE || sz >= (1u << 20))
			return -1;
		sz *= 2;
		if (__os_malloc(sz, &buf) != XTC_OK)
			return -1;
		memset(buf, 0, sz);
		set = buf;
	}
	lim = (int)(sz * 8);
	for (i = 0; i < lim; i++)
		if (CPU_ISSET_S(i, sz, set)) {
			if (ids != NULL && n < max)
				ids[n] = i;
			n++;
		}
	if (buf != NULL)
		__os_free(buf);
	return n > 0 ? n : -1;
#elif defined(__sun) || defined(__illumos__)
	/*
	 * A CPU is usable when it is ONLINE and in the processor set this
	 * process is in.  A processor set takes its CPUs out of the default
	 * set, so the restriction cuts both ways and neither direction was
	 * handled before (davros, report 35 guessed one of them):
	 *
	 *   a process bound into a set (psrset -e) may use only that set's
	 *   CPUs, yet every online CPU was reported, and
	 *
	 *   a process NOT in any set may not use a CPU that belongs to
	 *   someone ELSE's set, which no count over the online CPUs sees.
	 *
	 * That is exactly the kernel's CPU partition of the calling thread,
	 * which pset_info(PS_MYID) reports in one call: the CPUs of the set
	 * the thread is bound to, or of the default partition (every CPU in
	 * no set) when it is bound to none.  The kernel takes a CPU out of
	 * its partition's list when it goes offline (cpu_remove_active), so
	 * the list holds only online and no-intr CPUs.  The calling
	 * thread's partition is the one its new threads inherit and the
	 * one processor_bind checks a pin against.
	 *
	 * The other way to ask, p_online and pset_assign for every id up to
	 * _SC_CPUID_MAX, is two system calls per id: 256 ids and about
	 * 130 us a call on a 20-CPU host.  The count here is one call,
	 * about 0.3 us.  Both answers match what processor_bind accepts
	 * over every id, measured on that host in each state a set and an
	 * offline CPU can put a process in: no set, a CPU offline, a
	 * foreign set, bound into a set, and an offline CPU inside it.
	 *
	 * The list comes in the partition's own order, not by id, so it is
	 * sorted for the caller.
	 */
	processorid_t *list = NULL;
	uint_t n = 0, cap;
	int i;

	if (pset_info(PS_MYID, NULL, &n, NULL) != 0 || n < 1)
		return -1;
	if (ids == NULL)
		return (int)n;
	/* A CPU can join the set between the two calls: the second one
	 * reports the larger count, so grow and ask again. */
	do {
		cap = n;
		if (list != NULL)
			__os_free(list);
		if (__os_calloc(cap, sizeof *list, (void **)&list) != XTC_OK)
			return -1;
		if (pset_info(PS_MYID, NULL, &n, list) != 0) {
			__os_free(list);
			return -1;
		}
	} while (n > cap);
	qsort(list, n, sizeof *list, cpu_id_cmp);
	for (i = 0; i < (int)n && i < max; i++)
		ids[i] = (int)list[i];
	__os_free(list);
	return n > 0 ? (int)n : -1;
#else
	(void)ids;
	(void)max;
	return -1;
#endif
}

/*
 * PUBLIC: int __os_cpu_quota_ncpus __P((void));
 *
 * The CPU count a cgroup v2 CPU QUOTA caps this process to -- the
 * ceil(quota/period) of cpu.max, minimised over the cgroup chain -- or
 * -1 where no quota applies (every level says "max", there is no cgroup
 * v2, or the platform has no such mechanism).
 *
 * A quota is NOT a CPU set: it is a share of time over whatever CPUs
 * the process may run on, so it caps __os_ncpus while leaving the set of
 * CPUs the threads run on unchanged, and the two legitimately differ by
 * it.  Exposed so a caller that compares the pair (test_cpu does) asks
 * the same code __os_ncpus asks instead of reading cpu.max a second
 * time, which is how two derivations drift apart -- the defect this
 * release fixes on illumos.
 */
int
__os_cpu_quota_ncpus(void)
{
#if defined(__linux__)
	/* INT_MAX as the ceiling: the quota alone, unclamped by the CPU
	 * count, so __os_ncpus can take the minimum itself and a caller
	 * comparing the pair sees the quota and not an already-folded
	 * number. */
	return __cgroup_cpu_quota_ncpus(INT_MAX);
#else
	return -1;
#endif
}

/*
 * PUBLIC: int __os_ncpus __P((void));
 */
int
__os_ncpus(void)
{
#if defined(_WIN32)
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	return (int)si.dwNumberOfProcessors;
#else
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	int hw = (n < 1) ? 1 : (int)n;
# if defined(__linux__)
	{
		/* Online is not schedulable: taskset/cpusets, or SoCs whose
		 * extra online cores no process may run on (SpacemiT: 16
		 * online, mask 0-7).  Clamp to the calling thread's mask. */
		cpu_set_t set;
		int capped;
		if (sched_getaffinity(0, sizeof set, &set) == 0 &&
		    CPU_COUNT(&set) > 0 && CPU_COUNT(&set) < hw)
			hw = CPU_COUNT(&set);
		/* A quota caps the count, so the answer is the smaller of
		 * the two: the quota is a share of time over the mask's CPUs,
		 * not a set of its own. */
		capped = __os_cpu_quota_ncpus();
		if (capped > 0 && capped < hw)
			hw = capped;
	}
# elif defined(__FreeBSD__) || defined(__sun) || defined(__illumos__)
	{
		/* The cpuset (FreeBSD) or processor set (illumos) this
		 * process is in: sysconf counts every ONLINE CPU, so a
		 * confined process sized a pool by a number larger than the
		 * CPUs it could use and pinning those threads failed (davros,
		 * report 35).  The count can exceed the online count on
		 * neither platform, so it replaces hw outright rather than
		 * clamping: a clamp would hide a disagreement. */
		int usable = __os_cpu_usable(NULL, 0);
		if (usable > 0)
			hw = usable;
	}
# endif
	return hw;
#endif
}

/*
 * PUBLIC: int64_t __os_mem_max __P((void));
 *
 * Usable memory cap in bytes.  Linux: the effective cgroup v2
 * memory.max, the smallest one set anywhere between the process's own
 * cgroup and the root (see "the cgroup v2 chain" above); no limit at any
 * level falls back to sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE),
 * the host's total physical memory.  Other platforms always report the
 * host total (no cgroup concept).
 */
int64_t
__os_mem_max(void)
{
#if defined(_WIN32)
	MEMORYSTATUSEX st;
	st.dwLength = sizeof st;
	if (GlobalMemoryStatusEx(&st))
		return (int64_t)st.ullTotalPhys;
	return 0;
#else
	long pages = sysconf(_SC_PHYS_PAGES);
	long pagesize = sysconf(_SC_PAGESIZE);
	int64_t host_total = (pages > 0 && pagesize > 0) ?
	    (int64_t)pages * (int64_t)pagesize : 0;
# if defined(__linux__)
	int64_t best = -1;

	(void)__cgroup_walk("memory.max", __cgroup_mem_path_override,
	    __cgroup_mem_fold, &best);
	if (best > 0)
		return best;
# endif
	return host_total;
#endif
}

/*
 * Number of performance ("P") logical CPUs.  On Apple Silicon the
 * scheduler exposes asymmetric "perf levels": level 0 is the
 * highest-performance class (P-cores), higher indices are slower
 * efficiency classes (E-cores).  A latency-sensitive, thread-per-core
 * runtime wants to know how many P-cores exist so it can size or bias
 * its reactor pool toward them.  On hardware with a single perf level
 * (Intel Macs, and every non-Apple platform) every CPU is equivalent,
 * so this returns the full __os_ncpus() count.
 *
 * PUBLIC: int __os_ncpus_perf __P((void));
 */
int
__os_ncpus_perf(void)
{
#if defined(__APPLE__)
	int nlevels = __darwin_sysctl_int("hw.nperflevels");
	if (nlevels > 1) {
		int p = __darwin_sysctl_int("hw.perflevel0.logicalcpu");
		if (p > 0) return p;
	}
#endif
	return __os_ncpus();
}

/*
 * Number of efficiency ("E") logical CPUs: the CPUs that are NOT in
 * the top perf level.  Returns 0 on symmetric hardware (no distinct
 * efficiency class).
 *
 * PUBLIC: int __os_ncpus_effic __P((void));
 */
int
__os_ncpus_effic(void)
{
#if defined(__APPLE__)
	int nlevels = __darwin_sysctl_int("hw.nperflevels");
	if (nlevels > 1) {
		int total = __os_ncpus();
		int perf  = __os_ncpus_perf();
		if (total > perf) return total - perf;
	}
#endif
	return 0;
}

/*
 * PUBLIC: int __os_numa_nnodes __P((void));
 */
int
__os_numa_nnodes(void)
{
#if defined(__linux__)
	/* Count subdirectories /sys/devices/system/node/nodeN. */
	int n = 0, i;
	char path[64];
	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof path,
		    "/sys/devices/system/node/node%d", i);
		if (access(path, F_OK) == 0) n++;
		else break;
	}
	return n > 0 ? n : 1;
#else
	return 1;
#endif
}

/*
 * Return the NUMA node a given CPU belongs to.  Linux: walks
 * /sys/devices/system/cpu/cpu<N>/node<M> symlinks.  Other platforms
 * collapse everything to node 0.
 *
 * PUBLIC: int __os_numa_node_of_cpu __P((int));
 */
int
__os_numa_node_of_cpu(int cpu)
{
#if defined(__linux__)
	char path[128], buf[256];
	int i, n;
	ssize_t r;
	int fd;
	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/cpu%d/node%d", cpu, i);
		if (access(path, F_OK) == 0) return i;
	}
	/* Fallback: read the link of cpu<N>'s node link if present. */
	(void)n; (void)r; (void)fd; (void)buf;
	return 0;
#else
	(void)cpu;
	return 0;
#endif
}

/*
 * Return the NUMA node the calling thread is currently running on.
 * Best-effort.
 *
 * PUBLIC: int __os_numa_current_node __P((void));
 */
int
__os_numa_current_node(void)
{
#if defined(__linux__)
	int cpu = sched_getcpu();
	if (cpu < 0) return 0;
	return __os_numa_node_of_cpu(cpu);
#else
	return 0;
#endif
}
