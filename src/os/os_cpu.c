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
 *	xtc_res_init / xtc_exec_create / xtc_loop_create call site runs before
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
# if defined(__FreeBSD__) || defined(__DragonFly__)
#  include <sys/sysctl.h>     /* sysctlbyname: the vm.stats page counts */
# endif
# if defined(__FreeBSD__)
#  include <sys/param.h>
#  include <sys/cpuset.h>     /* cpuset_getaffinity: the usable CPU count */
# endif
# if defined(__sun) || defined(__illumos__)
#  include <kstat.h>           /* freemem, via unix:0:system_pages */
#  include <sys/processor.h>    /* processorid_t */
#  include <sys/procset.h>
#  include <sys/pset.h>        /* pset_info: the usable CPUs */
# endif
#endif

#if defined(__APPLE__)
# include <mach/mach.h>
# include <mach/mach_host.h>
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
 * __cgroup_self_dir writes the process's own cgroup directory into
 * b->dir (b->line holds /proc/self/cgroup's line) and returns 0, or
 * returns -1 when there is no cgroup v2 path to walk (a v1 line, an
 * unreadable /proc/self/cgroup, a path that does not fit).  cgroup v1
 * keeps its limits elsewhere and is not handled.
 *
 * The walk's path buffers live in one heap block: three PATH_MAX arrays
 * on the stack made each walk's frame 8 KiB, and xtc_ncpus, xtc_mem_max
 * and xtc_mem_avail are called from fibers.
 */
struct cgroup_bufs {
	char dir[PATH_MAX];    /* the level being read */
	char f[PATH_MAX];      /* <dir>/<file> */
	char line[PATH_MAX];   /* /proc/self/cgroup's line, a limit file's */
};

static int
__cgroup_self_dir(struct cgroup_bufs *b)
{
	const char *self = __cgroup_self_path_override != NULL ?
	    __cgroup_self_path_override : "/proc/self/cgroup";
	const char *root = __cgroup_root_override != NULL ?
	    __cgroup_root_override : "/sys/fs/cgroup";
	char *out = b->dir;
	size_t cap = sizeof b->dir;

	if (__read_first_line(self, b->line, sizeof b->line) != 0)
		return -1;
	/* A cgroup v2 line is "0::<path>"; a v1 line names controllers. */
	if (strncmp(b->line, "0::", 3) != 0 || b->line[3] != '/')
		return -1;
	if ((size_t)snprintf(out, cap, "%s%s", root, b->line + 3) >= cap)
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
	const char *root = __cgroup_root_override != NULL ?
	    __cgroup_root_override : "/sys/fs/cgroup";
	size_t rootlen = strlen(root);
	struct cgroup_bufs *b;
	char line[128];
	int found = 0;
	char *slash;

	if (override != NULL)
		return __read_first_line(override, line, sizeof line) == 0 &&
		    fn(line, acc) ? 1 : 0;
	if (__os_malloc(sizeof *b, (void **)&b) != XTC_OK)
		return 0;
	if (__cgroup_self_dir(b) != 0) {
		__os_free(b);
		return 0;
	}
	for (;;) {
		if ((size_t)snprintf(b->f, sizeof b->f, "%s/%s", b->dir,
		    file) < sizeof b->f &&
		    __read_first_line(b->f, line, sizeof line) == 0 &&
		    fn(line, acc))
			found++;
		/* Up one level, stopping once `dir` IS the root (whose own
		 * directory holds no limit file anyway). */
		if (strlen(b->dir) <= rootlen ||
		    (slash = strrchr(b->dir + rootlen, '/')) == NULL)
			break;
		*slash = '\0';
	}
	__os_free(b);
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
 * One level's memory.current, folded into a running MAXIMUM.
 *
 * Headroom at a level is that level's memory.max minus its
 * memory.current, and the binding level is whichever leaves the least.
 * Pairing a max with its own current means walking the two files
 * together, which __cgroup_walk does not do (it reads one named file per
 * level), so __cgroup_headroom below walks the chain itself.
 */

/* The chain's tightest headroom: min over levels of (max - current).
 * Returns -1 when no level in the chain sets a limit. */
static int64_t
__cgroup_headroom(void)
{
	const char *root = __cgroup_root_override != NULL ?
	    __cgroup_root_override : "/sys/fs/cgroup";
	size_t rootlen = strlen(root);
	struct cgroup_bufs *b;
	int64_t best = -1, lim, used;
	char line[128];
	char *end, *slash;

	if (__os_malloc(sizeof *b, (void **)&b) != XTC_OK)
		return -1;
	if (__cgroup_self_dir(b) != 0) {
		__os_free(b);
		return -1;
	}
	for (;;) {
		lim = -1;
		used = 0;
		if ((size_t)snprintf(b->f, sizeof b->f, "%s/memory.max",
		    b->dir) < sizeof b->f &&
		    __read_first_line(b->f, line, sizeof line) == 0 &&
		    strncmp(line, "max", 3) != 0) {
			lim = strtoll(line, &end, 10);
			if (end == line || lim <= 0)
				lim = -1;
		}
		if (lim > 0) {
			if ((size_t)snprintf(b->f, sizeof b->f,
			    "%s/memory.current", b->dir) < sizeof b->f &&
			    __read_first_line(b->f, line, sizeof line) == 0) {
				used = strtoll(line, &end, 10);
				if (end == line || used < 0)
					used = 0;
			}
			/* A cgroup over its own limit (reclaim pending) has no
			 * headroom, not negative headroom. */
			lim = lim > used ? lim - used : 0;
			if (best < 0 || lim < best)
				best = lim;
		}
		if (strlen(b->dir) <= rootlen ||
		    (slash = strrchr(b->dir + rootlen, '/')) == NULL)
			break;
		*slash = '\0';
	}
	__os_free(b);
	return best;
}

/*
 * /proc/meminfo's MemAvailable in bytes, or -1.  It is the kernel's own
 * estimate of what a new allocation can get without swapping, which is
 * the number this question wants; summing free and cached would
 * overcount, since much of the page cache cannot be dropped cheaply.
 */
static int64_t
__linux_mem_available(void)
{
	char line[256];
	FILE *f;
	long long kb;

	f = fopen("/proc/meminfo", "r"); /* XTC_BLOCKING_OK: one-shot probe */
	if (f == NULL)
		return -1;
	while (fgets(line, (int)sizeof line, f) != NULL) { /* XTC_BLOCKING_OK: one-shot probe */
		if (strncmp(line, "MemAvailable:", 13) != 0)
			continue;
		if (sscanf(line + 13, "%lld", &kb) == 1 && kb >= 0) {
			(void)fclose(f);
			return (int64_t)kb * 1024;
		}
		break;
	}
	(void)fclose(f);
	return -1;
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
 * an id list, so __os_ncpus and xtc_topology cannot disagree about which
 * CPUs those are.  Returns the count and writes the ids (ascending) into
 * ids[0..min(count, max)) when ids is non-NULL, so a caller that uses
 * the list must clamp its loop to max.  Returns -1 where the platform
 * has no such mechanism, which means "keep your own answer".
 *
 * One definition, two callers, because two derivations of "usable"
 * drifted: the illumos count walked p_online() and bounded the walk by
 * the ONLINE cpu count while counting offline CPUs against it, so one
 * offline CPU cost one usable CPU and the count came out below the list
 * (measured on a 20-CPU illumos host: 17 against 18).  A count the
 * caller sizes a pool by and a list it pins the threads onto have to
 * come from the same place.
 *
 * Linux and Windows are not here and keep their own derivations: Linux
 * intersects the kernel's online list with the thread's affinity mask
 * (which an offline CPU stays in, so the mask alone is not the answer)
 * and then applies the cgroup quota, and Windows asks
 * GetActiveProcessorCount.  This function exists for the two platforms
 * whose count and list were computed in different files.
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
	 * illumos, where processor_bind refuses one); the LTS test that
	 * compares the two says so where it asserts.
	 *
	 * cpuset_getaffinity fails ERANGE when the set does not fit the
	 * size passed, which happens when the kernel's MAXCPU exceeds the
	 * CPU_SETSIZE this was compiled against, so the buffer grows
	 * instead of silently reporting the whole machine.  No host here
	 * has a kernel MAXCPU above CPU_SETSIZE (both 1024 on the FreeBSD
	 * host measured); the growth was exercised with a preloaded
	 * cpuset_getaffinity that fails ERANGE below a fake CPU 2047.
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
	/* Only CPUs a pin can name: xtc_thread_set_cpus takes a cpuset_t,
	 * which holds CPU_SETSIZE (1024), so a CPU above it in a grown
	 * mask is neither listed nor counted, as on Linux, where the mask
	 * read is a cpu_set_t of the same size.  The growth above is still
	 * needed to read the set at all. */
	lim = (int)(sz * 8) < CPU_SETSIZE ? (int)(sz * 8) : CPU_SETSIZE;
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
 * the process may run on, so it caps __os_ncpus while leaving
 * xtc_topology's list the full set, and the two legitimately differ by
 * it.  Exposed so a caller that compares the pair (test_cpu does) asks
 * the same code __os_ncpus asks instead of reading cpu.max a second
 * time, which is how two derivations drift apart -- the illumos defect
 * this release fixes.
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
		 * process is in, counted exactly as xtc_topology lists it:
		 * sysconf counts every ONLINE CPU, so a confined process
		 * planned threads onto CPUs it may not use and
		 * xtc_thread_set_cpus rightly refused them (davros, report
		 * 35).  The count can exceed the online count on neither
		 * platform, so it replaces hw outright rather than clamping:
		 * a clamp would hide a disagreement instead of showing it. */
		int usable = __os_cpu_usable(NULL, 0);
		if (usable > 0)
			hw = usable;
	}
# endif
	return hw;
#endif
}

#if defined(__linux__)
/*
 * The number of CPUs in a kernel CPU list ("0-3,8,10-11"), or -1 if
 * the text is not one.
 */
static long
cpulist_count(const char *s)
{
	long a, b, n = 0;
	char *end;

	while (*s != '\0') {
		a = strtol(s, &end, 10);
		if (end == s || a < 0)
			return -1;
		b = a;
		s = end;
		if (*s == '-') {
			b = strtol(s + 1, &end, 10);
			if (end == s + 1 || b < a)
				return -1;
			s = end;
		}
		n += b - a + 1;
		if (*s == ',')
			s++;
		else if (*s != '\0')
			return -1;
	}
	return n;
}
#endif

/*
 * The host's online CPUs, at least 1: not clamped to the calling
 * thread's affinity mask or a cgroup quota, as __os_ncpus is.  Linux
 * reads the kernel's online list first, because musl's
 * sysconf(_SC_NPROCESSORS_ONLN) counts the calling thread's affinity
 * mask, so a pinned caller would read 1 there.
 */
int
__os_ncpus_online(void)
{
#if defined(_WIN32)
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	return (int)si.dwNumberOfProcessors;
#else
	long n;
# if defined(__linux__)
	char buf[1024];

	if (__read_first_line("/sys/devices/system/cpu/online", buf,
	    sizeof buf) == 0) {
		n = cpulist_count(buf);
		if (n > 0)
			return n > INT_MAX ? INT_MAX : (int)n;
	}
# endif
	n = sysconf(_SC_NPROCESSORS_ONLN);
	return n < 1 ? 1 : (int)n;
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
 * PUBLIC: int64_t __os_mem_avail __P((int64_t *));
 *
 * How much more memory the process can take, in bytes, written to *out.
 * XTC_OK, XTC_E_INVAL for a NULL out, or XTC_E_NOSYS where the platform
 * has no answer -- never a guess, since a caller sizes a cache from this
 * and a wrong number is worse than no number (a consumer that took the
 * host's total RAM for "available" allocated into swap on FreeBSD and
 * macOS; report 25.10).
 *
 * Distinct from __os_mem_max, which is a CEILING: this one subtracts
 * what is already in use.  Both are one-shot probes, not hot paths, and
 * neither is sim-reachable (see the file header).
 *
 * Linux: /proc/meminfo's MemAvailable, the kernel's own estimate of what
 * an allocation can get without swapping, capped by the tightest
 * (memory.max - memory.current) along the process's cgroup chain -- the
 * same chain __os_mem_max walks, since an ancestor's limit binds a
 * descendant.  Inside a container both halves matter: the host may have
 * memory the cgroup may not use, and the cgroup may have headroom the
 * host cannot supply.
 */
int64_t
__os_mem_avail(int64_t *out)
{
	if (out == NULL)
		return XTC_E_INVAL;
	*out = 0;
#if defined(_WIN32)
	{
		MEMORYSTATUSEX st;
		st.dwLength = sizeof st;
		if (!GlobalMemoryStatusEx(&st))
			return XTC_E_NOSYS;
		*out = (int64_t)st.ullAvailPhys;
		return XTC_OK;
	}
#elif defined(__linux__)
	{
		int64_t avail = __linux_mem_available();
		int64_t room = __cgroup_headroom();

		if (avail < 0 && room < 0)
			return XTC_E_NOSYS;
		if (avail < 0)
			avail = room;
		else if (room >= 0 && room < avail)
			avail = room;
		*out = avail;
		return XTC_OK;
	}
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	{
		/* Free plus the pages the pager can take back without
		 * writing anything out: inactive (clean, reclaimable) and
		 * laundry (dirty but queued for laundering).  v_cache_count
		 * is folded into free on FreeBSD 12 and later, and reads 0,
		 * so adding it is harmless and keeps older kernels right. */
		static const char *const names[] = {
			"vm.stats.vm.v_free_count",
			"vm.stats.vm.v_inactive_count",
			"vm.stats.vm.v_laundry_count",
			"vm.stats.vm.v_cache_count"
		};
		int64_t pages = 0, pagesize = sysconf(_SC_PAGESIZE);
		unsigned int v;
		size_t len, i;
		int got = 0;

		if (pagesize <= 0)
			return XTC_E_NOSYS;
		for (i = 0; i < sizeof names / sizeof names[0]; i++) {
			len = sizeof v;
			if (sysctlbyname(names[i], &v, &len, NULL, 0) == 0) {
				pages += (int64_t)v;
				got = 1;
			}
		}
		if (!got)
			return XTC_E_NOSYS;
		*out = pages * (int64_t)pagesize;
		return XTC_OK;
	}
#elif defined(__APPLE__)
	{
		/* Free, inactive and purgeable, the three the kernel can
		 * hand over without swapping.  Speculative pages are already
		 * counted inside free_count (vm_statistics.h), so they are
		 * NOT added again. */
		vm_statistics64_data_t vm;
		mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
		vm_size_t pagesize = 0;

		if (host_page_size(mach_host_self(), &pagesize) != KERN_SUCCESS)
			return XTC_E_NOSYS;
		if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
		    (host_info64_t)&vm, &cnt) != KERN_SUCCESS)
			return XTC_E_NOSYS;
		*out = ((int64_t)vm.free_count + (int64_t)vm.inactive_count +
		    (int64_t)vm.purgeable_count) * (int64_t)pagesize;
		return XTC_OK;
	}
#elif defined(__sun) || defined(__illumos__)
	{
		/* kstat unix:0:system_pages:freemem, in pages. */
		kstat_ctl_t *kc;
		kstat_t *ks;
		kstat_named_t *kn;
		long pagesize = sysconf(_SC_PAGESIZE);
		int rc = XTC_E_NOSYS;

		if (pagesize <= 0 || (kc = kstat_open()) == NULL)
			return XTC_E_NOSYS;
		if ((ks = kstat_lookup(kc, "unix", 0, "system_pages")) != NULL &&
		    kstat_read(kc, ks, NULL) != -1 &&
		    (kn = kstat_data_lookup(ks, "freemem")) != NULL) {
			*out = (int64_t)kn->value.ui64 * (int64_t)pagesize;
			rc = XTC_OK;
		}
		(void)kstat_close(kc);
		return rc;
	}
#else
	return XTC_E_NOSYS;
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
