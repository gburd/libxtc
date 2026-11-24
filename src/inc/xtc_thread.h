/*-
 * Copyright (c) 2026, The XTC Project
 * @stability experimental
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_thread.h
 *	Plain OS threads: where they run (xtc_thread_set_cpus), what the
 *	CPUs are (xtc_topology).
 *	See xtc_thread(3).
 */

#ifndef XTC_THREAD_H
#define XTC_THREAD_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

/*
 * One logical CPU, as xtc_topology reports it.  Every group id names
 * the group by its lowest-numbered CPU, so two CPUs share a core, an L2
 * or an L3 exactly when the ids match.  -1 is "the platform does not
 * say"; nothing is guessed.
 */
typedef struct xtc_topo_cpu {
	size_t size;    /* sizeof(xtc_topo_cpu_t): XTC_TOPO_CPU_INIT */
	int cpu;        /* logical CPU id (what xtc_thread_set_cpus takes) */
	int core;       /* lowest CPU of its SMT sibling set */
	int package;    /* socket / package id */
	int l2;         /* lowest CPU sharing its L2 */
	int l3;         /* lowest CPU sharing its last-level cache */
	int node;       /* NUMA node */
	int capacity;   /* speed vs the fastest CPU, 1..1024; 0 unknown */
	int perf_class; /* 0 the fastest class (P-cores), 1 the next */
} xtc_topo_cpu_t;

#define XTC_TOPO_CPU_INIT { .size = sizeof(xtc_topo_cpu_t) }

/*
 * xtc_topology --
 *	Describe the online CPUs into out[0..max), striding by out[0].size
 *	(set .size in out[0]; the library writes every element's .size).
 *	Returns the number of online CPUs, which may be larger than max
 *	(call with max 0 and out NULL to size the array), XTC_E_NOSYS where
 *	the platform has no per-CPU topology (macOS), or XTC_E_INVAL.
 *	The answer is a property of the host: cheap enough to call at
 *	start-up, not meant for a hot path.
 *
 * PUBLIC: int xtc_topology __P((xtc_topo_cpu_t *, int));
 */
XTC_API int xtc_topology(xtc_topo_cpu_t *out, int max);

/*
 * xtc_thread_set_cpus --
 *	Let the CALLING OS thread run only on cpus[0..n).  XTC_OK;
 *	XTC_E_INVAL for an empty or negative list, or a set the kernel
 *	refuses (a CPU offline or outside the process's cpuset);
 *	XTC_E_NOSYS where the platform cannot pin to that set (macOS: no
 *	hard affinity; illumos: one CPU only).  On a loop thread this moves
 *	every fiber of the loop.  Windows: processor group 0 (CPUs 0-63).
 *
 * PUBLIC: int xtc_thread_set_cpus __P((const int *, int));
 */
XTC_API int xtc_thread_set_cpus(const int *cpus, int n);

#ifdef __cplusplus
}
#endif

#endif /* XTC_THREAD_H */
