/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_thread.h
 *	Plain OS threads: where they run (xtc_thread_set_cpus), what the
 *	CPUs are (xtc_topology), and how a thread that is not a loop
 *	waits for fds and xtc_notify signals together (xtc_thrd_wait).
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

/* The notify of xtc_sync.h, named here so this header stands alone. */
typedef struct xtc_notify xtc_notify_t;

/*
 * One logical CPU, as xtc_topology reports it.  Every group id names
 * the group by its lowest-numbered CPU, so two CPUs share a core, an L2
 * or an L3 exactly when the ids match.  -1 is "the platform does not
 * say"; nothing is guessed.
 */
typedef struct xtc_topology_cpu {
	size_t size;    /* sizeof(xtc_topology_cpu_t): XTC_TOPOLOGY_CPU_INIT */
	int cpu;        /* logical CPU id (what xtc_thread_set_cpus takes) */
	int core;       /* lowest CPU of its SMT sibling set */
	int package;    /* socket / package id */
	int l2;         /* lowest CPU sharing its L2 */
	int l3;         /* lowest CPU sharing its last-level cache */
	int node;       /* NUMA node */
	int capacity;   /* speed vs the fastest CPU, 1..1024; 0 unknown */
	int perf_class; /* 0 the fastest class (P-cores), 1 the next */
} xtc_topology_cpu_t;

#define XTC_TOPOLOGY_CPU_INIT { .size = sizeof(xtc_topology_cpu_t) }

/*
 * xtc_topology --
 *	Describe the usable CPUs into out[0..max), striding by out[0].size
 *	(set .size in out[0]; the library writes every element's .size):
 *	the online CPUs minus the ones this process may not run on -- the
 *	thread's affinity mask on Linux, the process's cpuset on FreeBSD,
 *	its processor set on illumos (both since 2.6), every online CPU
 *	elsewhere; on FreeBSD only CPUs below 1024 (CPU_SETSIZE), the ones
 *	a pin can name.  That is the set xtc_ncpus counts, except that a
 *	cgroup CPU quota caps xtc_ncpus and leaves this list whole (a quota
 *	is time over these CPUs, not fewer of them; xtc_cpu_quota reads
 *	it).  Every CPU it reports
 *	is one xtc_thread_set_cpus accepts, so a plan built over this list
 *	can be pinned.  Returns that count, which may be larger than max
 *	(call with max 0 and out NULL to size the array), XTC_E_NOSYS where
 *	the platform has no per-CPU topology (macOS), or XTC_E_INVAL.
 *	The answer can change while the process runs (CPU hotplug, turbo,
 *	ITMT), and a call costs milliseconds (about 2.7 ms for 48 CPUs on
 *	Linux): call it at start-up and cache the result.  Under the
 *	simulator it is a fixed synthetic 8-CPU host (xtc_thread(3)).
 *
 * PUBLIC: int xtc_topology __P((xtc_topology_cpu_t *, int));
 *
 * @context ANY
 */
XTC_API int xtc_topology(xtc_topology_cpu_t *out, int max);

/*
 * xtc_thread_set_cpus --
 *	Let the CALLING OS thread run only on cpus[0..n).  XTC_OK;
 *	XTC_E_INVAL for an empty or negative list, or any CPU of the set
 *	the thread cannot run on (offline, outside the process's cpuset,
 *	or >= 1024), and the thread's mask is then left as it was;
 *	XTC_E_NOSYS where the platform cannot pin to that set (macOS: no
 *	hard affinity; illumos: one CPU only).  On a loop thread this moves
 *	every fiber of the loop.  Windows: processor group 0 (CPUs 0-63).
 *	Under the simulator it checks the set against the synthetic host
 *	(CPUs 0-7) and pins nothing.
 *
 * PUBLIC: int xtc_thread_set_cpus __P((const int *, int));
 *
 * @context ANY
 */
XTC_API int xtc_thread_set_cpus(const int *cpus, int n);

/*
 * A thread's power/performance class, for xtc_thread_set_qos and the
 * opts fields that apply one to the threads libxtc starts.
 */
typedef enum xtc_qos {
	XTC_QOS_DEFAULT     = 0,  /* let the system decide (the default) */
	XTC_QOS_EFFICIENT   = 1,  /* prefer efficiency over speed */
	XTC_QOS_PERFORMANCE = 2   /* ask not to be throttled or demoted */
} xtc_qos_t;

/*
 * xtc_thread_set_qos --
 *	Put the CALLING OS thread in power/performance class `cls`.
 *	XTC_OK; XTC_E_INVAL for an unknown class; XTC_E_NOSYS where the
 *	platform has no per-thread class, which is everywhere except
 *	Windows (SetThreadInformation(ThreadPowerThrottling)) and macOS
 *	(pthread_set_qos_class_self_np).
 *
 *	What it buys, on the two platforms that have it: Windows applies
 *	EcoQoS -- E-cores, clocked down -- to a process that is not in the
 *	foreground, which includes anything run over ssh, and a compute
 *	thread so throttled runs at a fraction of its speed (a davros
 *	decode loop measured 14.4 tok/s against 34.3 on a Core Ultra 7
 *	258V).  XTC_QOS_PERFORMANCE asks the system not to do that.  On
 *	Apple Silicon the QoS class is the ONLY placement lever, since
 *	macOS does not pin (xtc_thread_set_cpus is XTC_E_NOSYS there):
 *	PERFORMANCE biases onto the P-cores, EFFICIENT onto the E-cores.
 *
 *	This is per THREAD, deliberately: a server wants its compute
 *	threads fast and its housekeeping threads efficient, which a
 *	process-wide call cannot express.  For the threads libxtc itself
 *	starts, set the class in the owner's options (xtc_exec_opts_t.qos,
 *	xtc_par_opts_t.qos) rather than calling this from a fiber, which
 *	would class the loop thread the fiber happens to be running on.
 *
 *	XTC_QOS_EFFICIENT is a REQUEST, not a cap: nothing stops the
 *	scheduler from running the thread fast anyway, and nothing here
 *	bounds CPU time.  Under the simulator the class is validated and
 *	not applied, so a seeded run does not depend on the host's
 *	scheduler.  (2.4)
 *
 * PUBLIC: int xtc_thread_set_qos __P((int));
 *
 * @context ANY
 */
XTC_API int xtc_thread_set_qos(int cls);

/*
 * A thread's OS scheduling policy, for xtc_thread_set_sched and the
 * opts fields that apply one to the threads libxtc starts (2.9).
 */
typedef enum xtc_thread_sched {
	XTC_THREAD_SCHED_NORMAL = 0, /* the default time-sharing policy */
	XTC_THREAD_SCHED_BATCH  = 1, /* CPU-bound: no wake-up preemption */
	XTC_THREAD_SCHED_IDLE   = 2  /* runs only on CPU time nothing else wants */
} xtc_thread_sched_t;

/*
 * xtc_thread_set_sched --
 *	Put the CALLING OS thread under scheduling policy `policy`, the
 *	lever that says "this batch work yields to serving work" on a
 *	shared core.  XTC_OK; XTC_E_INVAL for an unknown policy;
 *	XTC_E_NOSYS where the platform has no such policy; XTC_E_SYS(errno)
 *	when the kernel refuses.
 *
 *	Linux: SCHED_OTHER, SCHED_BATCH and SCHED_IDLE (sched(7)).  An IDLE
 *	thread runs only on CPU time no NORMAL or BATCH thread wants, so a
 *	compute pool under IDLE cannot slow a loop on the same core by more
 *	than a context switch; a BATCH thread keeps its share but is not
 *	scheduled in ahead of a running thread on a wake-up.  Note that an
 *	unprivileged thread cannot leave IDLE again unless its RLIMIT_NICE
 *	allows its nice value (EPERM, as XTC_E_SYS(EPERM)): give a thread
 *	that must come back a BATCH policy instead.  Windows: NORMAL and
 *	IDLE (SetThreadPriority, THREAD_PRIORITY_NORMAL and _IDLE, a
 *	refusal there XTC_E_NOSYS as for xtc_thread_set_qos); BATCH has no
 *	equivalent and is XTC_E_NOSYS.  Elsewhere every policy but
 *	NORMAL is XTC_E_NOSYS (a NORMAL thread needs no change).
 *
 *	It is separate from xtc_thread_set_qos, which is a power class and
 *	XTC_E_NOSYS on Linux.  For the threads libxtc starts, set the
 *	policy in the owner's options (xtc_par_opts_t.sched,
 *	xtc_runtime_set_blocking_sched) rather than from a fiber, which
 *	would apply it to the loop thread the fiber runs on.  Under the
 *	simulator the policy is validated and not applied, as
 *	xtc_thread_set_qos is.  (2.9)
 *
 * PUBLIC: int xtc_thread_set_sched __P((int));
 *
 * @context ANY
 */
XTC_API int xtc_thread_set_sched(int policy);

/*
 * A plain OS thread the library starts for the caller (2.9), the way
 * its own pool threads start: named, registered as a plain thread
 * (xtc_thread_register, xtc_proc.h), with the synchronous fault signals
 * open so a fault reaches xtc_crash_handler_install's handler, and
 * placed (cpus, sched, qos) before fn runs.  A consumer that runs a
 * device waiter, a private loop, or a compute thread starts it here
 * instead of wrapping pthread_create itself.
 */
typedef struct xtc_thread xtc_thread_t;

/* The thread's body; `user` is xtc_thread_spawn's cookie.  The thread
 * exits when it returns. */
typedef void (*xtc_thread_fn)(void *user);

typedef struct xtc_thread_opts {
	size_t      size;    /* sizeof(xtc_thread_opts_t): XTC_THREAD_OPTS_INIT */
	const char *name;    /* the OS thread name (15 bytes kept on Linux) and
	                      * the xtc_thread_register name; NULL: "thread" */
	const int  *cpus;    /* the CPUs the thread may run on, n_cpus of them
	                      * (xtc_thread_set_cpus); NULL: not pinned */
	int         n_cpus;
	int         sched;   /* xtc_thread_sched_t; 0 (NORMAL) changes nothing */
	int         qos;     /* xtc_qos_t; 0 (DEFAULT) changes nothing */
	/* NB: a field appended here starts at offset 40, not 36: bytes 36
	 * to 39 are this struct's tail padding, which a caller need not
	 * have zeroed. */
} xtc_thread_opts_t;

#define XTC_THREAD_OPTS_INIT { .size = sizeof(xtc_thread_opts_t) }

/*
 * xtc_thread_spawn --
 *	Start an OS thread that runs fn(user), and hand its handle back in
 *	*out.  opts may be NULL (every default).  The thread names itself,
 *	registers, opens the fault signals, pins itself to opts->cpus and
 *	takes opts->sched and opts->qos before fn runs, and the call
 *	returns once it has: when the thread cannot take its placement
 *	(a CPU it may not run on, a policy the platform lacks) the call
 *	returns that error from xtc_thread_set_cpus or
 *	xtc_thread_set_sched, fn never runs, and nothing is left to join.
 *	A qos the platform has no class for is ignored, as the executor
 *	and the pools ignore it.  XTC_OK; XTC_E_INVAL for a NULL fn or out,
 *	a bad opts (size, a negative n_cpus, cpus NULL with n_cpus > 0, an
 *	unknown qos); XTC_E_VERSION for a newer header's field;
 *	XTC_E_NOMEM; XTC_E_RESOURCE when the OS has no thread to give.
 *	Under the simulator the thread is real and runs outside the seed,
 *	as a device thread does (xtc_sim_external_begin); its pin and
 *	policy are checked against the synthetic host and not applied.
 *
 * PUBLIC: int xtc_thread_spawn __P((const xtc_thread_opts_t *, xtc_thread_fn, void *, xtc_thread_t **));
 *
 * @context ANY
 */
XTC_API int xtc_thread_spawn(const xtc_thread_opts_t *opts, xtc_thread_fn fn,
    void *user, xtc_thread_t **out);

/*
 * xtc_thread_join --
 *	Wait for t's thread to return from fn, then free t.
 *	timeout_ns: XTC_FOREVER waits until the thread exits, XTC_NOWAIT
 *	tries once, a positive value bounds the wait; a negative value
 *	other than XTC_FOREVER waits too.  The bound is real time even
 *	while a simulation runs on another thread.  XTC_OK, t freed;
 *	XTC_E_TIMEDOUT when the wait ran out, t still valid and joinable;
 *	XTC_E_INVAL for a NULL t; XTC_E_STATE from a fiber, from t's own
 *	thread, or from the simulator's own thread while a simulation is
 *	active (nothing there could end the wait in the seed), t still
 *	valid.
 *
 * PUBLIC: int xtc_thread_join __P((xtc_thread_t *, int64_t));
 *
 * @context THREAD
 */
XTC_API int xtc_thread_join(xtc_thread_t *t, int64_t timeout_ns);

/*
 * xtc_thrd_wait: block the calling OS thread until an fd is ready, an
 * xtc_notify is signalled, or the timeout passes.
 */
typedef enum xtc_wait_kind {
	XTC_WAIT_FD     = 1,    /* .fd, waiting for .events */
	XTC_WAIT_NOTIFY = 2     /* .notify */
} xtc_wait_kind_t;

typedef struct xtc_wait_item {
	int           kind;     /* xtc_wait_kind_t */
	int           fd;       /* XTC_WAIT_FD: the fd (a SOCKET on Windows;
	                         * one above INT_MAX is refused) */
	uint32_t      events;   /* XTC_WAIT_FD: XTC_IO_READABLE | WRITABLE */
	xtc_notify_t *notify;   /* XTC_WAIT_NOTIFY */
	uint32_t      revents;  /* out: XTC_IO_* for an fd, 1 for a notify */
} xtc_wait_item_t;

/*
 * xtc_thrd_wait --
 *	Wait on items[0..n): fds for readiness and notifies for a signal.
 *	timeout_ns: XTC_FOREVER waits until an item fires, XTC_NOWAIT
 *	tries once, a positive value bounds the wait; the bound keeps its
 *	nanoseconds on Linux and FreeBSD (ppoll), is tick-grained (1 ms) on
 *	illumos, and rounds up to whole milliseconds elsewhere; it is real
 *	time even while a
 *	simulation runs on another thread.  On return every item's
 *	revents says whether it fired, and *out_ready (may be NULL) counts
 *	the items that did.  A notify that fired had its signal CONSUMED,
 *	as xtc_notify_wait would; an fd is level-checked and left as is.
 *	Returns XTC_OK when at least one item fired, XTC_E_TIMEDOUT when
 *	the wait runs out, XTC_E_INVAL for a bad item, XTC_E_STATE from a fiber
 *	(use xtc_proc_wait_fd and xtc_notify_wait there) or from the
 *	simulator's own thread while a simulation is active, in any build
 *	(nothing could end the wait).
 *
 *	Each signal goes to one waiter: a parked fiber first (oldest
 *	first), then the oldest thread in xtc_thrd_wait, else it is stored
 *	for the next wait.  xtc_notify_signal from any thread or fiber wakes
 *	it.  POSIX: poll(2) over the fds plus a per-thread eventfd (a pipe
 *	off Linux), the same under every io backend; Windows: WSAPoll over
 *	SOCKETs plus a per-thread loopback socket pair, so .fd must be a
 *	SOCKET there.  The thread's channel is closed when it exits.
 *
 * PUBLIC: int xtc_thrd_wait __P((xtc_wait_item_t *, int, int64_t, int *));
 *
 * @context THREAD
 */
XTC_API int xtc_thrd_wait(xtc_wait_item_t *items, int n, int64_t timeout_ns,
    int *out_ready);

#ifdef __cplusplus
}
#endif

#endif /* XTC_THREAD_H */
