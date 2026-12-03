/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/os_cpu.h
 *	CPU + NUMA topology surface.
 */

#ifndef XTC_OS_CPU_H
#define XTC_OS_CPU_H

#include "xtc_export.h"

#include <stdint.h>

/*
 * PUBLIC: int __os_ncpus __P((void));
 * PUBLIC: int __os_ncpus_perf __P((void));
 * PUBLIC: int __os_ncpus_effic __P((void));
 * PUBLIC: int __os_ncpus_online __P((void));
 * PUBLIC: int __os_cpu_usable __P((int *, int));
 * PUBLIC: int __os_cpu_quota_ncpus __P((void));
 * PUBLIC: int __os_numa_nnodes __P((void));
 * PUBLIC: int __os_numa_node_of_cpu __P((int));
 * PUBLIC: int __os_numa_current_node __P((void));
 * PUBLIC: int64_t __os_mem_max __P((void));
 * PUBLIC: int64_t __os_mem_avail __P((int64_t *));
 */
XTC_API int __os_ncpus(void);
XTC_API int __os_ncpus_perf(void);
XTC_API int __os_ncpus_effic(void);
XTC_API int __os_ncpus_online(void);
XTC_API int __os_cpu_usable(int *ids, int max);
XTC_API int __os_cpu_quota_ncpus(void);
XTC_API int __os_numa_nnodes(void);
XTC_API int __os_numa_node_of_cpu(int cpu);
XTC_API int __os_numa_current_node(void);
XTC_API int64_t __os_mem_max(void);
XTC_API int64_t __os_mem_avail(int64_t *out);

/*
 * Internal / test hooks (Linux only), so cgroup v2 handling is
 * unit-testable without root or a real cgroup.  Not part of the stable
 * API.  Linux-only: there is no cgroup path to override elsewhere.
 *
 * __xtc_os_cgroup_cpu_path_override / _mem_path_override point
 * __os_ncpus / __os_mem_max at ONE fixture file, read instead of the
 * cgroup chain, which exercises the parsing of a cpu.max or memory.max
 * line.  NULL restores the real chain.
 *
 * __xtc_os_cgroup_self_override redirects the CHAIN itself: `self_path`
 * stands in for /proc/self/cgroup and `root` for the /sys/fs/cgroup
 * mount, so a test builds a fake tree of cgroup directories and checks
 * that the effective limit is the minimum along it.  Either may be NULL
 * to restore the real one.  A per-file override takes precedence (it
 * means "this file and nothing else").
 */
#if defined(__linux__)
void __xtc_os_cgroup_cpu_path_override(const char *path);
void __xtc_os_cgroup_mem_path_override(const char *path);
void __xtc_os_cgroup_self_override(const char *self_path, const char *root);
#endif

/*
 * Spin-loop relaxation hint: tells the CPU we are in a busy-wait so it
 * can save power and yield pipeline/SMT resources to the lock holder
 * (x86 PAUSE, ARM YIELD).  A no-op where unavailable.  Header-only and
 * always inlined -- it must be zero-cost in a tight CAS retry loop.
 */
static inline void
__os_cpu_relax(void)
{
#if defined(__GNUC__) || defined(__clang__)
# if defined(__i386__) || defined(__x86_64__)
	__asm__ __volatile__("pause" ::: "memory");
# elif defined(__aarch64__) || defined(__arm__)
	__asm__ __volatile__("yield" ::: "memory");
# else
	__asm__ __volatile__("" ::: "memory");   /* compiler barrier only */
# endif
#else
	/* MSVC / unknown compiler: no portable hint without <intrin.h>. */
#endif
}

#endif /* XTC_OS_CPU_H */
