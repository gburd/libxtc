/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_topo.c
 *	The CPU topology query (xtc_topology) and CPU-set pinning of the
 *	calling thread (xtc_thread_set_cpus).  See xtc_thread(3).
 *
 *	Every group id (core, l2, l3) is the lowest-numbered CPU of the
 *	group, so ids are unique, comparable across fields, and the same
 *	shape on every platform.  A field the platform does not report is
 *	-1 (capacity: 0); nothing is guessed from a CPU model string.
 *
 *	Sources:
 *	  Linux    /sys/devices/system/cpu: online, topology/, cache/, node*,
 *	           cpu_capacity, cpufreq/cpuinfo_max_freq; the hybrid PMU
 *	           lists /sys/devices/cpu_core/cpus and cpu_atom/cpus.
 *	  FreeBSD  kern.sched.topology_spec (SMT and cache groups),
 *	           dev.cpu.N.freq_levels, vm.ndomains.
 *	  illumos  kstat cpu_info (chip_id, core_id, cache_id,
 *	           supported_frequencies_Hz); liblgrp for NUMA.
 *	  Windows  GetLogicalProcessorInformationEx (cores with their
 *	           EfficiencyClass, caches, NUMA nodes), processor group 0.
 *	  macOS    XTC_E_NOSYS: the kernel names neither a CPU's core nor
 *	           its perf level per logical CPU, and does not pin.
 *
 *	The answer is not static: the online list changes with CPU
 *	hotplug, intel_pstate rewrites cpuinfo_max_freq when turbo is
 *	toggled, and cpu_capacity is rewritten at runtime on ITMT and
 *	hybrid systems.  It also differs between hosts.  So under the
 *	simulator (a sim build, or a native build while the simulator is
 *	active) xtc_topology answers with the fixed synthetic host below,
 *	and xtc_thread_set_cpus checks its set against that host and pins
 *	nothing: a consumer that sizes a pool or picks CPUs from the
 *	answer replays from the seed on any host (AGENTS.md rule 1).
 *	test_sim_determinism_guard asserts both.
 *
 *	A probe reads several sysfs files per CPU (about 2.7 ms for 48
 *	CPUs), so callers should cache the answer, not call it per use.
 */

#if defined(__linux__)
#define _GNU_SOURCE
#elif (defined(__sun) || defined(__illumos__)) && !defined(__EXTENSIONS__)
#define __EXTENSIONS__
#endif

#include "xtc_int.h"
#include "xtc_thread.h"
#include "sim_int.h"
#include "xtc_dst_inject.h"

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#elif defined(__FreeBSD__)
#include <sys/param.h>
#include <sys/cpuset.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <unistd.h>
#elif defined(__sun) || defined(__illumos__)
#include <sys/types.h>
#include <sys/processor.h>
#include <sys/procset.h>
#include <sys/pset.h>     /* pset_bind, pset_assign: the usable CPUs */
#include <kstat.h>
#include <sys/lgrp_user.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif
#if defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>       /* pthread_set_qos_class_self_np */
#include <unistd.h>
#endif

/* The library's full view of one CPU (the public struct, all fields). */
typedef xtc_topology_cpu_t topo_cpu;

#define TOPO_MAX_CPUS 4096

/*
 * The probes' working arrays, one TOPO_MAX_CPUS entry per CPU.  They
 * are 80 KiB and more, so xtc_topology allocates them on the heap: a
 * fiber's default stack is 64 KiB, and a consumer may size its pool
 * from inside a proc.
 */
struct topo_scratch {
	int ids[TOPO_MAX_CPUS];
	long long a[TOPO_MAX_CPUS];
	long long b[TOPO_MAX_CPUS];
#if defined(__sun) || defined(__illumos__)
	processorid_t cpus[TOPO_MAX_CPUS];
#endif
};

/* Mark every field of t[0..n) unknown and number the CPUs. */
static void
topo_unknown(topo_cpu *t, int n, const int *ids)
{
	int i;

	for (i = 0; i < n; i++) {
		memset(&t[i], 0, sizeof t[i]);
		t[i].size = sizeof t[i];
		t[i].cpu = ids != NULL ? ids[i] : i;
		t[i].core = -1;
		t[i].package = -1;
		t[i].l2 = -1;
		t[i].l3 = -1;
		t[i].node = -1;
		t[i].capacity = 0;
		t[i].perf_class = -1;
	}
}

/* The helpers below serve only the platforms with a probe of their own. */
#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun) || \
    defined(__illumos__) || defined(_WIN32)
/* Index of logical CPU `cpu` in t[0..n), or -1. */
static int
topo_find(const topo_cpu *t, int n, int cpu)
{
	int i;

	for (i = 0; i < n; i++)
		if (t[i].cpu == cpu)
			return i;
	return -1;
}
#endif

#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun) || \
    defined(__illumos__)
/*
 * Scale each CPU's raw speed (max frequency) to a capacity of at most
 * 1024, the fastest CPU's.  raw[i] <= 0 leaves the CPU unknown.
 */
static void
topo_scale_capacity(topo_cpu *t, int n, const long long *raw)
{
	long long top = 0;
	int i;

	for (i = 0; i < n; i++)
		if (raw[i] > top)
			top = raw[i];
	if (top <= 0)
		return;
	for (i = 0; i < n; i++)
		if (raw[i] > 0)
			t[i].capacity = (int)((raw[i] * 1024 + top / 2) / top);
}
#endif

#if defined(__linux__)
/* Read a file's first line into buf; 0 on success. */
static int
sys_line(const char *path, char *buf, size_t cap)
{
	FILE *f = fopen(path, "r");
	size_t len;

	if (f == NULL)
		return -1;
	if (fgets(buf, (int)cap, f) == NULL) {
		(void)fclose(f);
		return -1;
	}
	(void)fclose(f);
	len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == ' '))
		buf[--len] = '\0';
	return 0;
}

static long long
sys_ll(const char *path)
{
	char buf[64];

	if (sys_line(path, buf, sizeof buf) != 0 || buf[0] == '\0')
		return -1;
	return strtoll(buf, NULL, 10);
}

/*
 * Parse a CPU list ("0-3,8,10-11").  With ids != NULL, store up to max
 * CPUs there; return the count, or -1 if the text is not a list.
 */
static int
cpulist_parse(const char *s, int *ids, int max)
{
	int n = 0;
	long a, b, c;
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
		for (c = a; c <= b; c++) {
			if (ids != NULL && n < max)
				ids[n] = (int)c;
			n++;
		}
		if (*s == ',')
			s++;
		else if (*s != '\0')
			return -1;
	}
	return n;
}

/* The lowest CPU in the list file at path, or -1. */
static int
cpulist_min(const char *path)
{
	char buf[1024];
	int first = -1;

	if (sys_line(path, buf, sizeof buf) != 0)
		return -1;
	if (cpulist_parse(buf, &first, 1) < 1)
		return -1;
	return first;
}

/* The lowest CPU sharing cpu's cache of `level` (unified or data). */
static int
linux_cache_min(int cpu, int level)
{
	char path[160], buf[32];
	int i;

	for (i = 0; i < 8; i++) {
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu,
		    i);
		if (sys_line(path, buf, sizeof buf) != 0)
			break;
		if (atoi(buf) != level)
			continue;
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpu, i);
		if (sys_line(path, buf, sizeof buf) == 0 &&
		    strcmp(buf, "Instruction") == 0)
			continue;
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/"
		    "cpu%d/cache/index%d/shared_cpu_list",
		    cpu, i);
		return cpulist_min(path);
	}
	return -1;
}

static int
linux_node(int cpu)
{
	char path[96];
	int i;

	for (i = 0; i < 1024; i++) {
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/cpu%d/node%d", cpu, i);
		if (access(path, F_OK) == 0)
			return i;
	}
	return -1;
}

/*
 * Performance classes.  An x86 hybrid kernel lists its core types as
 * PMUs (cpu_core for the P-cores, cpu_atom for the E-cores): that is the
 * core type itself.  Otherwise, distinct cpu_capacity values (set from
 * the device tree or ACPI CPPC on ARM big.LITTLE) rank the classes; one
 * value for all CPUs is one class.  Frequency alone does not rank: cores
 * of one type are binned a little apart (4.7 and 4.8 GHz P-cores on an
 * i7-12800H), so without either source the class stays unknown.
 */
static void
linux_perf_class(topo_cpu *t, int n, const long long *cap, int *ids)
{
	static const char *const pmu[] = { "/sys/devices/cpu_core/cpus",
		"/sys/devices/cpu_atom/cpus" };
	char buf[1024];
	int k, m, j, i, have_pmu = 0, cls;
	long long cur, nxt;

	for (k = 0; k < 2; k++) {
		if (sys_line(pmu[k], buf, sizeof buf) != 0)
			continue;
		m = cpulist_parse(buf, ids, TOPO_MAX_CPUS);
		for (j = 0; j < m && j < TOPO_MAX_CPUS; j++)
			if ((i = topo_find(t, n, ids[j])) >= 0)
				t[i].perf_class = k;
		have_pmu = 1;
	}
	if (have_pmu || cap == NULL)
		return;
	/* Rank the distinct capacities, highest first. */
	cur = LLONG_MAX;
	for (cls = 0;; cls++) {
		nxt = -1;
		for (i = 0; i < n; i++)
			if (cap[i] > 0 && cap[i] < cur && cap[i] > nxt)
				nxt = cap[i];
		if (nxt < 0)
			break;
		for (i = 0; i < n; i++)
			if (cap[i] == nxt)
				t[i].perf_class = cls;
		cur = nxt;
	}
}

/*
 * Keep the CPUs of ids[0..n) the calling thread may run on, as
 * xtc_ncpus counts them (sched_getaffinity): an online CPU outside the
 * mask (a cpuset, taskset, or a SoC whose extra cores no process may
 * use) cannot take a thread.  Returns the new count; all of them when
 * the mask cannot be read.
 */
static int
linux_usable(int *ids, int n)
{
	cpu_set_t set;
	int i, k = 0;

	if (sched_getaffinity(0, sizeof set, &set) != 0)
		return n;
	for (i = 0; i < n; i++)
		if (ids[i] < CPU_SETSIZE && CPU_ISSET(ids[i], &set))
			ids[k++] = ids[i];
	return k > 0 ? k : n;
}

static int
topo_probe(topo_cpu *t, int max, struct topo_scratch *s)
{
	char buf[1024], path[160];
	int *ids = s->ids;
	long long *cap = s->a, *freq = s->b;
	int n, i, c, have_cap = 1, have_freq = 1;

	if (sys_line("/sys/devices/system/cpu/online", buf, sizeof buf) != 0)
		return XTC_E_NOSYS;
	n = cpulist_parse(buf, ids, TOPO_MAX_CPUS);
	if (n < 1)
		return XTC_E_NOSYS;
	if (n > TOPO_MAX_CPUS)
		n = TOPO_MAX_CPUS;
	n = linux_usable(ids, n);
	if (n > max)
		n = max;
	topo_unknown(t, n, ids);
	for (i = 0; i < n; i++) {
		c = t[i].cpu;
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/"
		    "cpu%d/topology/thread_siblings_list",
		    c);
		t[i].core = cpulist_min(path);
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/"
		    "cpu%d/topology/physical_package_id",
		    c);
		t[i].package = (int)sys_ll(path);
		t[i].l2 = linux_cache_min(c, 2);
		t[i].l3 = linux_cache_min(c, 3);
		t[i].node = linux_node(c);
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
		cap[i] = sys_ll(path);
		(void)snprintf(path, sizeof path,
		    "/sys/devices/system/cpu/"
		    "cpu%d/cpufreq/cpuinfo_max_freq",
		    c);
		freq[i] = sys_ll(path);
		if (cap[i] <= 0)
			have_cap = 0;
		if (freq[i] <= 0)
			have_freq = 0;
	}
	/* A kernel without NUMA support has no node links: one node. */
	if (access("/sys/devices/system/node", F_OK) != 0)
		for (i = 0; i < n; i++)
			t[i].node = 0;
	/* Capacity: the scheduler's cpu_capacity where it differs between
	 * CPUs (ARM big.LITTLE), else the maximum frequency (x86 hybrid
	 * leaves cpu_capacity at 1024 on every CPU). */
	for (i = 1; have_cap && i < n; i++)
		if (cap[i] != cap[0])
			break;
	if (have_cap && (i < n || !have_freq))
		topo_scale_capacity(t, n, cap);
	else if (have_freq)
		topo_scale_capacity(t, n, freq);
	linux_perf_class(t, n, have_cap ? cap : NULL, ids);
	return n;
}

#elif defined(__FreeBSD__)

/* Parse "0, 1, 2" (a topology_spec <cpu> body); return the count. */
static int
fbsd_cpus(const char *s, const char *end, int *ids, int max)
{
	int n = 0;
	char *e;
	long v;

	while (s < end) {
		while (s < end && (*s == ' ' || *s == ','))
			s++;
		if (s >= end)
			break;
		v = strtol(s, &e, 10);
		if (e == s)
			break;
		if (n < max)
			ids[n] = (int)v;
		n++;
		s = e;
	}
	return n < max ? n : max;
}

/*
 * Walk kern.sched.topology_spec.  Each <group> carries a cache-level
 * and lists its CPUs; an SMT group has a THREAD flag in a <flags>
 * element after the list.  The innermost SMT group names the core,
 * cache-level 2 and 3 groups the L2 and L3 domains.
 */
static void
fbsd_groups(topo_cpu *t, int n, const char *xml, int *ids)
{
	const char *g = xml, *cl, *cpu, *body, *close, *nextg, *fl;
	int m, j, i, lvl, lo, smt;

	while ((g = strstr(g, "<group")) != NULL) {
		cl = strstr(g, "cache-level=\"");
		cpu = strstr(g, "<cpu ");
		if (cl == NULL || cpu == NULL)
			break;
		lvl = atoi(cl + 13);
		body = strchr(cpu, '>');
		close = body != NULL ? strstr(body, "</cpu>") : NULL;
		if (close == NULL)
			break;
		m = fbsd_cpus(body + 1, close, ids, TOPO_MAX_CPUS);
		nextg = strstr(close, "<group");
		fl = strstr(close, "THREAD group");
		smt = fl != NULL && (nextg == NULL || fl < nextg);
		lo = INT_MAX;
		for (j = 0; j < m; j++)
			if (ids[j] < lo)
				lo = ids[j];
		for (j = 0; j < m; j++) {
			if ((i = topo_find(t, n, ids[j])) < 0)
				continue;
			if (smt)
				t[i].core = lo;
			if (lvl == 2)
				t[i].l2 = lo;
			if (lvl == 3)
				t[i].l3 = lo;
		}
		g = close;
	}
}

/*
 * The CPUs this process may run on, by id.  __os_cpu_usable is the one
 * derivation of that, shared with __os_ncpus so the count and the list
 * cannot disagree (os_cpu.c has the cpuset level, the ERANGE growth and
 * the measurement).  Returns the count, or -1 when the mask cannot be
 * read, in which case the caller falls back to the online count.
 */
static int
fbsd_usable(int *ids, int max)
{
	int n = __os_cpu_usable(ids, max);

	return n > max ? max : n;
}

static int
topo_probe(topo_cpu *t, int max, struct topo_scratch *s)
{
	char name[64], lv[256];
	char *xml;
	size_t len = 0;
	long long *raw = s->a;
	int *ids = s->ids;
	int n, i, nd = 0;
	size_t ndlen = sizeof nd;

	/*
	 * The cpuset's CPUs, by id.  Not 0..n-1: a cpuset of {1,3,5,7}
	 * made topo_unknown(t, n, NULL) report CPUs 0,1,2,3 -- the count
	 * AND the identities wrong -- and every id below feeds a
	 * dev.cpu.<i> sysctl and the topology XML's own numbering.
	 */
	n = fbsd_usable(ids, TOPO_MAX_CPUS < max ? TOPO_MAX_CPUS : max);
	if (n < 1) {
		n = (int)sysconf(_SC_NPROCESSORS_ONLN);
		if (n < 1)
			return XTC_E_NOSYS;
		if (n > max)
			n = max;
		if (n > TOPO_MAX_CPUS)
			n = TOPO_MAX_CPUS;
		for (i = 0; i < n; i++)
			ids[i] = i;
	}
	topo_unknown(t, n, ids);
	if (sysctlbyname("kern.sched.topology_spec", NULL, &len, NULL, 0) ==
	        0 &&
	    len > 0 && len < SIZE_MAX &&
	    __os_malloc(len + 1, (void **)&xml) == XTC_OK) {
		if (sysctlbyname("kern.sched.topology_spec", xml, &len, NULL,
		        0) == 0) {
			xml[len] = '\0';
			/* s->ids doubles as fbsd_groups' scratch, so every read
			 * of a CPU id below is t[i].cpu, not ids[i]. */
			fbsd_groups(t, n, xml, s->ids);
		}
		__os_free(xml);
	}
	for (i = 0; i < n; i++) {
		/* Not in an SMT group: a core of one. */
		if (t[i].core < 0)
			t[i].core = t[i].cpu;
		t[i].package = -1;
		raw[i] = -1;
		len = sizeof lv;
		(void)snprintf(name, sizeof name, "dev.cpu.%d.freq_levels",
		    t[i].cpu);
		if (sysctlbyname(name, lv, &len, NULL, 0) == 0)
			raw[i] = strtoll(lv, NULL, 10); /* "3100/-1 ..." */
	}
	topo_scale_capacity(t, n, raw);
	if (sysctlbyname("vm.ndomains", &nd, &ndlen, NULL, 0) == 0 && nd == 1)
		for (i = 0; i < n; i++)
			t[i].node = 0;
	return n;
}

#elif defined(__sun) || defined(__illumos__)

/*
 * The CPUs this process may run on, by id.  __os_cpu_usable is the one
 * derivation of that, shared with __os_ncpus so the count and the list
 * cannot disagree (os_cpu.c has the predicate, the walk's bound and the
 * measurement).  A cpu_info kstat exists for an OFFLINE CPU and a
 * processor_bind to one is refused, which is why the list cannot come
 * from the kstat chain alone.  Returns the count, or -1 where illumos
 * has no processor sets, in which case the caller keeps the chain's own
 * list.
 */
static int
solaris_usable(int *ids, int max)
{
	int n = __os_cpu_usable(ids, max);

	return n > max ? max : n;
}

static long long
ks_num(kstat_t *ks, const char *name)
{
	kstat_named_t *kn = kstat_data_lookup(ks, (char *)name);

	if (kn == NULL)
		return -1;
	switch (kn->data_type) {
	case KSTAT_DATA_INT32:
		return kn->value.i32;
	case KSTAT_DATA_UINT32:
		return kn->value.ui32;
	case KSTAT_DATA_INT64:
		return kn->value.i64;
	case KSTAT_DATA_UINT64:
		return (long long)kn->value.ui64;
	default:
		return -1;
	}
}

/* The last (highest) entry of supported_frequencies_Hz, a ':' list. */
static long long
ks_max_freq(kstat_t *ks)
{
	kstat_named_t *kn =
	    kstat_data_lookup(ks, (char *)"supported_frequencies_Hz");
	const char *s, *p;

	if (kn == NULL || kn->data_type != KSTAT_DATA_STRING)
		return -1;
	s = KSTAT_NAMED_STR_PTR(kn);
	if (s == NULL)
		return -1;
	p = strrchr(s, ':');
	return strtoll(p != NULL ? p + 1 : s, NULL, 10);
}

/* Number each leaf lgroup (a NUMA node) and give its CPUs that node. */
static void
lgrp_nodes(topo_cpu *t, int n, processorid_t *cpus)
{
	lgrp_cookie_t ck = lgrp_init(LGRP_VIEW_OS);
	lgrp_id_t stack[64], kids[64], lg;
	int sp = 0, node = 0, nk, nc, j, i;

	if (ck == LGRP_COOKIE_NONE)
		return;
	stack[sp++] = lgrp_root(ck);
	while (sp > 0) {
		lg = stack[--sp];
		nk = lgrp_children(ck, lg, kids, 64);
		if (nk > 0) {
			for (j = 0; j < nk && sp < 64; j++)
				stack[sp++] = kids[j];
			continue;
		}
		nc =
		    lgrp_cpus(ck, lg, cpus, TOPO_MAX_CPUS, LGRP_CONTENT_DIRECT);
		for (j = 0; j < nc; j++)
			if ((i = topo_find(t, n, (int)cpus[j])) >= 0)
				t[i].node = node;
		if (nc > 0)
			node++;
	}
	(void)lgrp_fini(ck);
}

static int
topo_probe(topo_cpu *t, int max, struct topo_scratch *s)
{
	kstat_ctl_t *kc;
	kstat_t *ks;
	long long *raw = s->a, *core = s->b;
	int *ids = s->ids;
	int n = 0, i, j;

	if ((kc = kstat_open()) == NULL)
		return XTC_E_NOSYS;
	/*
	 * The usable CPUs, by id.  Not the cpu_info kstat chain: a kstat
	 * exists for an OFFLINE CPU and for a CPU in a processor set this
	 * process is not in, and a pin to either is refused -- which the
	 * header promises never happens for a CPU this reports.  The chain
	 * is the fallback, for an illumos without processor sets.
	 */
	n = solaris_usable(ids, TOPO_MAX_CPUS < max ? TOPO_MAX_CPUS : max);
	/* solaris_usable returns -1 when it cannot ask (no _SC_CPUID_MAX):
	 * start the fallback at 0, or ids[-1] is written. */
	if (n < 0)
		n = 0;
	if (n < 1) {
		for (ks = kc->kc_chain; ks != NULL; ks = ks->ks_next)
			if (strcmp(ks->ks_module, "cpu_info") == 0 && n < max &&
			    n < TOPO_MAX_CPUS)
				ids[n++] = ks->ks_instance;
		/* The chain is not sorted: order by CPU id. */
		for (i = 1; i < n; i++)
			for (j = i; j > 0 && ids[j - 1] > ids[j]; j--) {
				int x = ids[j];
				ids[j] = ids[j - 1];
				ids[j - 1] = x;
			}
	}
	topo_unknown(t, n, ids);
	for (i = 0; i < n; i++) {
		raw[i] = -1;
		core[i] = -1;
		ks = kstat_lookup(kc, (char *)"cpu_info", ids[i], NULL);
		if (ks == NULL || kstat_read(kc, ks, NULL) == -1)
			continue;
		t[i].package = (int)ks_num(ks, "chip_id");
		core[i] = ks_num(ks, "core_id");
		raw[i] = ks_max_freq(ks);
		/* cache_id names the last-level cache. */
		t[i].l3 = (int)ks_num(ks, "cache_id");
	}
	(void)kstat_close(kc);
	/* core_id and cache_id are kernel ids: map each to its lowest CPU. */
	for (i = 0; i < n; i++) {
		int lo3 = -1;
		for (j = 0; j < n; j++) {
			if (core[i] >= 0 && core[j] == core[i] &&
			    t[j].package == t[i].package && t[i].core < 0)
				t[i].core = t[j].cpu;
			if (t[i].l3 >= 0 && lo3 < 0 &&
			    t[j].package == t[i].package && t[j].l3 == t[i].l3)
				lo3 = t[j].cpu;
		}
		t[i].l3 = lo3;
	}
	topo_scale_capacity(t, n, raw);
	lgrp_nodes(t, n, s->cpus);
	return n > 0 ? n : XTC_E_NOSYS;
}

#elif defined(_WIN32)

/* Give every CPU of group-0 mask m the lowest one as `field`. */
static void
win_mask(topo_cpu *t, int n, KAFFINITY m, size_t off)
{
	int lo = -1, b, i;

	for (b = 0; b < 64; b++)
		if (m & ((KAFFINITY)1 << b)) {
			if (lo < 0)
				lo = b;
			if ((i = topo_find(t, n, b)) >= 0)
				*(int *)(void *)((char *)&t[i] + off) = lo;
		}
}

static int
topo_probe(topo_cpu *t, int max, struct topo_scratch *s)
{
	SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *buf, *p;
	DWORD len = 0;
	char *q, *end;
	long long *raw = s->a;
	int n, i, b, top = 0, cls;
	KAFFINITY m;

	n = (int)GetActiveProcessorCount(0);
	if (n < 1)
		return XTC_E_NOSYS;
	if (n > 64)
		n = 64;
	if (n > max)
		n = max;
	topo_unknown(t, n, NULL);
	(void)GetLogicalProcessorInformationEx(RelationAll, NULL, &len);
	if (len == 0 || __os_malloc(len, (void **)&buf) != XTC_OK)
		return n;
	if (!GetLogicalProcessorInformationEx(RelationAll, buf, &len)) {
		__os_free(buf);
		return n;
	}
	for (i = 0; i < 64; i++)
		raw[i] = -1;
	end = (char *)buf + len;
	for (q = (char *)buf; q < end; q += p->Size) {
		p = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(void *)q;
		if (p->Relationship == RelationProcessorCore &&
		    p->Processor.GroupMask[0].Group == 0) {
			m = p->Processor.GroupMask[0].Mask;
			win_mask(t, n, m, offsetof(topo_cpu, core));
			for (b = 0; b < 64; b++)
				if (m & ((KAFFINITY)1 << b))
					raw[b] = p->Processor.EfficiencyClass;
			if (p->Processor.EfficiencyClass > top)
				top = p->Processor.EfficiencyClass;
		} else if (p->Relationship == RelationCache &&
		    p->Cache.GroupMask.Group == 0 &&
		    (p->Cache.Type == CacheUnified ||
		        p->Cache.Type == CacheData)) {
			if (p->Cache.Level == 2)
				win_mask(t, n, p->Cache.GroupMask.Mask,
				    offsetof(topo_cpu, l2));
			else if (p->Cache.Level == 3)
				win_mask(t, n, p->Cache.GroupMask.Mask,
				    offsetof(topo_cpu, l3));
		} else if (p->Relationship == RelationNumaNode &&
		    p->NumaNode.GroupMask.Group == 0) {
			m = p->NumaNode.GroupMask.Mask;
			for (b = 0; b < 64; b++)
				if ((m & ((KAFFINITY)1 << b)) &&
				    (i = topo_find(t, n, b)) >= 0)
					t[i].node = (int)p->NumaNode.NodeNumber;
		} else if (p->Relationship == RelationProcessorPackage &&
		    p->Processor.GroupMask[0].Group == 0) {
			win_mask(t, n, p->Processor.GroupMask[0].Mask,
			    offsetof(topo_cpu, package));
		}
	}
	__os_free(buf);
	/* EfficiencyClass: higher is faster; class 0 here is the fastest.
	 * There is no frequency, so capacity stays unknown. */
	for (i = 0; i < n; i++) {
		cls = raw[t[i].cpu] < 0 ? -1 : top - (int)raw[t[i].cpu];
		t[i].perf_class = cls;
	}
	return n;
}

#else

static int
topo_probe(topo_cpu *t, int max, struct topo_scratch *s)
{
	(void)t;
	(void)max;
	(void)s;
	return XTC_E_NOSYS;
}

#endif

/*
 * The simulator's host (xtc_sim(3)): 8 CPUs in one package, one node
 * and one L3.  CPUs 0-3 are two P-cores of two SMT siblings each
 * (class 0, capacity 1024, an L2 per core); CPUs 4-7 are four E-cores
 * of one CPU each (class 1, capacity 512, one shared L2).  Small enough
 * to keep a DST pool cheap, and it has siblings to skip and two classes
 * to choose between, so a consumer's placement logic runs its branches.
 */
#define TOPO_SIM_NCPUS 8

static int
topo_sim(topo_cpu *t)
{
	int i;

	topo_unknown(t, TOPO_SIM_NCPUS, NULL);
	for (i = 0; i < TOPO_SIM_NCPUS; i++) {
		t[i].package = 0;
		t[i].node = 0;
		t[i].l3 = 0;
		if (i < 4) {
			t[i].core = i & ~1;
			t[i].l2 = i & ~1;
			t[i].capacity = 1024;
			t[i].perf_class = 0;
		} else {
			t[i].core = i;
			t[i].l2 = 4;
			t[i].capacity = 512;
			t[i].perf_class = 1;
		}
	}
	return TOPO_SIM_NCPUS;
}

/* The topology is the simulator's synthetic host, not this one. */
static int
topo_simulated(void)
{
#if defined(XTC_IO_BACKEND_SIM)
	return 1;
#else
	return __xtc_sim_active();
#endif
}

/*
 * PUBLIC: int xtc_topology __P((xtc_topology_cpu_t *, int));
 */
int
xtc_topology(xtc_topology_cpu_t *out, int max)
{
	struct topo_scratch *s;
	topo_cpu *t;
	size_t stride;
	int n, i, rc;

	if (max < 0 || (max > 0 && out == NULL))
		return XTC_E_INVAL;
	if (max > 0 && !__XTC_SIZED_OUT_OK(&out[0]))
		return XTC_E_INVAL;
	if ((rc = __os_calloc(TOPO_MAX_CPUS, sizeof *t, (void **)&t)) != XTC_OK)
		return rc;
	if (topo_simulated()) {
		n = topo_sim(t);
	} else {
		if ((rc = __os_malloc(sizeof *s, (void **)&s)) != XTC_OK) {
			__os_free(t);
			return rc;
		}
		n = topo_probe(t, TOPO_MAX_CPUS, s);
		__os_free(s);
	}
	if (n < 0) {
		__os_free(t);
		return n;
	}
	/* Elements after the first may sit at any byte offset when the
	 * caller's size is not a multiple of size_t's alignment: write
	 * their size, and so the element, by memcpy, never through a
	 * typed pointer (__xtc_sized_out copies bytes too). */
	stride = max > 0 ? out[0].size : 0;
	for (i = 0; i < n && i < max; i++) {
		char *dst = (char *)out + (size_t)i * stride;
		memcpy(dst, &stride, sizeof stride);
		(void)__xtc_sized_out(dst, &t[i], sizeof t[i]);
	}
	__os_free(t);
	return n;
}

/*
 * The calling thread's NUMA-node slot, or NULL.  An executor's loop
 * thread registers its slot of the executor's per-loop node table, which
 * the steal pass and xtc_batch_loop_for_device read, so a pin made after
 * the loop started (xtc_thread_set_cpus from one of its fibers) moves
 * the recorded node with the thread instead of leaving it stale.
 */
static XTC_THREAD_LOCAL int *g_node_slot;

/*
 * Register (or, with NULL, drop) the calling thread's node slot.  The
 * slot is written relaxed: it is a placement hint read by other threads.
 *
 * PUBLIC: void __os_thread_set_node_slot __P((int *));
 */
void
__os_thread_set_node_slot(int *slot)
{
	g_node_slot = slot;
}

/*
 * PUBLIC: int xtc_thread_set_cpus __P((const int *, int));
 */
int
xtc_thread_set_cpus(const int *cpus, int n)
{
	int i, rc;

	if (!topo_simulated()) {
		rc = __os_thread_set_cpus(cpus, n);
		/* The kernel has moved the thread onto the new set by the time
		 * the pin returns, so the node it runs on now is the new one. */
		if (rc == XTC_OK && g_node_slot != NULL)
			xtc_atomic_store_i32(g_node_slot,
			    __os_numa_current_node(), xtc_mo_relaxed);
		return rc;
	}
	/* The synthetic host: check the set against it and pin nothing. */
	if (cpus == NULL || n < 1)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++)
		if (cpus[i] < 0 || cpus[i] >= TOPO_SIM_NCPUS)
			return XTC_E_INVAL;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_thread_set_qos __P((int));
 */
int
xtc_thread_set_qos(int cls)
{
	/* Under the simulator: validate and do nothing, as
	 * xtc_thread_set_cpus does.  A real class would make the host's
	 * scheduler part of a seeded run. */
	if (topo_simulated())
		return (cls == XTC_QOS_DEFAULT || cls == XTC_QOS_EFFICIENT ||
		    cls == XTC_QOS_PERFORMANCE) ? XTC_OK : XTC_E_INVAL;
	return __os_thread_set_qos(cls);
}

/*
 * Could xtc_thread_set_sched(policy) apply it here?  XTC_OK, XTC_E_INVAL
 * for an unknown policy, XTC_E_NOSYS where the platform has no such
 * policy.  Under the simulator every known policy is XTC_OK, since the
 * call applies nothing there.  The pools check their policy with it at
 * create, before any thread starts.
 *
 * PUBLIC: int __os_thread_sched_check __P((int));
 */
int
__os_thread_sched_check(int policy)
{
	if (policy != XTC_THREAD_SCHED_NORMAL &&
	    policy != XTC_THREAD_SCHED_BATCH &&
	    policy != XTC_THREAD_SCHED_IDLE)
		return XTC_E_INVAL;
	if (topo_simulated() || policy == XTC_THREAD_SCHED_NORMAL)
		return XTC_OK;
#if defined(__linux__)
	return XTC_OK;
#elif defined(_WIN32)
	return policy == XTC_THREAD_SCHED_IDLE ? XTC_OK : XTC_E_NOSYS;
#else
	return XTC_E_NOSYS;
#endif
}

/*
 * PUBLIC: int xtc_thread_set_sched __P((int));
 */
int
xtc_thread_set_sched(int policy)
{
#if defined(__linux__)
	struct sched_param sp;
	int pol, e;
#endif
	int rc;

	if ((rc = __os_thread_sched_check(policy)) != XTC_OK)
		return rc;
	/* Under the simulator: validated above, and nothing is applied, as
	 * xtc_thread_set_qos does. */
#if !XTC_DST_BUG(XTC_DST_BUG_SCHED_SIM_APPLIED)
	if (topo_simulated())
		return XTC_OK;
#endif
#if defined(__linux__)
	pol = policy == XTC_THREAD_SCHED_IDLE ? SCHED_IDLE :
	    policy == XTC_THREAD_SCHED_BATCH ? SCHED_BATCH : SCHED_OTHER;
	memset(&sp, 0, sizeof sp);   /* these policies take priority 0 */
	e = pthread_setschedparam(pthread_self(), pol, &sp);
	return e == 0 ? XTC_OK : XTC_E_SYS(e);
#elif defined(_WIN32)
	return SetThreadPriority(GetCurrentThread(),
	    policy == XTC_THREAD_SCHED_IDLE ? THREAD_PRIORITY_IDLE :
	    THREAD_PRIORITY_NORMAL) ? XTC_OK : XTC_E_NOSYS;
#else
	return XTC_OK;   /* NORMAL: the check refused the others */
#endif
}

#if defined(__linux__) || defined(__FreeBSD__)
#if defined(__linux__)
typedef cpu_set_t topo_cpuset;
#else
typedef cpuset_t topo_cpuset;
#endif

/*
 * Pin the calling thread to exactly cpus[0..n).  The kernel applies
 * the set intersected with the process's cpuset and refuses only when
 * nothing is left, so the mask is read back: a CPU it dropped (offline,
 * outside the cpuset) makes the call XTC_E_INVAL, and the thread's old
 * mask is put back.  CPUs at or above CPU_SETSIZE (1024) are
 * XTC_E_INVAL; a host that large needs CPU_ALLOC.
 */
static int
pthread_set_cpus(const int *cpus, int n)
{
	topo_cpuset set, old, got;
	int i;

	CPU_ZERO(&set);
	for (i = 0; i < n; i++) {
		if (cpus[i] >= CPU_SETSIZE)
			return XTC_E_INVAL;
		CPU_SET((unsigned)cpus[i], &set);
	}
	if (pthread_getaffinity_np(pthread_self(), sizeof old, &old) != 0)
		return XTC_E_INVAL;
	if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0)
		return XTC_E_INVAL;
	if (pthread_getaffinity_np(pthread_self(), sizeof got, &got) != 0)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++)
		if (!CPU_ISSET((unsigned)cpus[i], &got)) {
			(void)pthread_setaffinity_np(pthread_self(), sizeof old,
			    &old);
			return XTC_E_INVAL;
		}
	return XTC_OK;
}
#endif

/*
 * Apply a power/performance class to the CALLING thread.  XTC_OK,
 * XTC_E_INVAL for an unknown class, XTC_E_NOSYS where the platform has
 * no per-thread class to set.
 *
 * Two platforms have one, and they are not the same mechanism:
 *
 *   Windows  SetThreadInformation(ThreadPowerThrottling).  The default
 *            lets the system decide, which on a hybrid part means EcoQoS
 *            (parked on E-cores, clocked down) whenever the process is
 *            not in the foreground -- including every process run over
 *            ssh, which has no window at all.  EFFICIENT asks for
 *            throttling, PERFORMANCE asks the system not to throttle,
 *            and DEFAULT clears the override.
 *   macOS    pthread_set_qos_class_self_np.  USER_INITIATED is
 *            latency-sensitive work the user waits on, which biases the
 *            Apple Silicon scheduler onto the P-cores; BACKGROUND lands
 *            on the E-cores.  macOS does not pin, so the QoS class is
 *            the only placement lever there.
 *
 * Elsewhere XTC_E_NOSYS: Linux has no per-thread power class (its knobs,
 * nice and the schedutil governor, are a different thing with a
 * different scope), and inventing a mapping onto nice would make the
 * call mean something else on the platform most consumers run on.
 *
 * PUBLIC: int __os_thread_set_qos __P((int));
 */
int
__os_thread_set_qos(int cls)
{
	if (cls != XTC_QOS_DEFAULT && cls != XTC_QOS_EFFICIENT &&
	    cls != XTC_QOS_PERFORMANCE)
		return XTC_E_INVAL;
#if defined(_WIN32)
	{
		/* MinGW's headers predate these, so the struct and the enum
		 * value are spelled out rather than #ifdef'd away; the layout
		 * is fixed ABI (THREAD_POWER_THROTTLING_STATE, version 1). */
		struct {
			ULONG Version;
			ULONG ControlMask;
			ULONG StateMask;
		} st;
		const ULONG version = 1;             /* _V1 */
		const ULONG exec_speed = 0x1;        /* _EXECUTION_SPEED */

		st.Version = version;
		switch (cls) {
		case XTC_QOS_EFFICIENT:
			st.ControlMask = exec_speed;
			st.StateMask = exec_speed;   /* throttle me */
			break;
		case XTC_QOS_PERFORMANCE:
			st.ControlMask = exec_speed;
			st.StateMask = 0;            /* do not throttle me */
			break;
		default:
			/* Both masks clear: back to "the system decides". */
			st.ControlMask = 0;
			st.StateMask = 0;
			break;
		}
		return SetThreadInformation(GetCurrentThread(),
		    ThreadPowerThrottling, &st, (ULONG)sizeof st) ?
		    XTC_OK : XTC_E_NOSYS;
	}
#elif defined(__APPLE__)
	{
		qos_class_t q;

		switch (cls) {
		case XTC_QOS_EFFICIENT:   q = QOS_CLASS_BACKGROUND; break;
		case XTC_QOS_PERFORMANCE: q = QOS_CLASS_USER_INITIATED; break;
		default:                  q = QOS_CLASS_DEFAULT; break;
		}
		return pthread_set_qos_class_self_np(q, 0) == 0 ?
		    XTC_OK : XTC_E_NOSYS;
	}
#else
	return XTC_E_NOSYS;
#endif
}

/*
 * Pin the calling thread to cpus[0..n).  XTC_E_INVAL for a bad
 * argument or a CPU the kernel refuses (offline, outside the process's
 * cpuset), XTC_E_NOSYS where the platform cannot pin to that set.
 *
 * PUBLIC: int __os_thread_set_cpus __P((const int *, int));
 */
int
__os_thread_set_cpus(const int *cpus, int n)
{
	int i;

	if (cpus == NULL || n < 1)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++)
		if (cpus[i] < 0)
			return XTC_E_INVAL;
#if defined(__linux__) || defined(__FreeBSD__)
	return pthread_set_cpus(cpus, n);
#elif defined(__sun) || defined(__illumos__)
	/* processor_bind binds to one CPU; illumos has no set affinity. */
	if (n != 1)
		return XTC_E_NOSYS;
	return processor_bind(P_LWPID, P_MYID, (processorid_t)cpus[0], NULL) ==
	        0 ?
	    XTC_OK :
	    XTC_E_INVAL;
#elif defined(_WIN32)
	{
		DWORD_PTR mask = 0;
		for (i = 0; i < n; i++) {
			if (cpus[i] >= 64)
				return XTC_E_INVAL; /* processor group 0 only */
			mask |= (DWORD_PTR)1 << cpus[i];
		}
		return SetThreadAffinityMask(GetCurrentThread(), mask) != 0 ?
		    XTC_OK :
		    XTC_E_INVAL;
	}
#else
	return XTC_E_NOSYS;
#endif
}
