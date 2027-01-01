/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_thread.c
 *	pthread implementation of the thread surface.
 */

#if defined(__linux__)
#define _GNU_SOURCE  /* for the 2-arg pthread_setname_np on glibc */
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE  /* expose pthread_setname_np (1-arg) on macOS */
#endif

#include "xtc_int.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>         /* sscanf: __os_thread_run_delay */
#include <string.h>
#if defined(__linux__)
#include <fcntl.h>         /* open: __os_thread_run_delay_open */
#endif
#if !defined(_WIN32)
#include <signal.h>        /* pthread_sigmask -- block signals on spawned threads */
#include <sys/mman.h>      /* the alternate signal stack */
#include <unistd.h>
#else
#include <windows.h>       /* SetThreadAffinityMask: MinGW's winpthreads
                            * <pthread.h> does not pull it in */
#endif
#if defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/param.h>
#include <sys/cpuset.h>
#include <pthread_np.h>     /* pthread_setaffinity_np + cpuset_t */
#endif
#if defined(__sun) || defined(__illumos__)
#include <sys/processor.h>  /* processor_bind, P_LWPID, P_MYID */
#include <sys/procset.h>
#endif

#if defined(__APPLE__)
#include <sys/qos.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#endif

#include "os_thread.h"

/* The DST determinism guard (no-op in production).  See os_time.c. */
void __xtc_sim_nondeterminism(const char *what);
int __xtc_sim_thread(void);

#include <stdlib.h>

/* Heap-allocated descriptor so the pthread_t outlives the call frame. */
struct __os_thread_state {
	pthread_t pth;
};

/*
 * PUBLIC: int __os_thread_create __P((__os_thread_t *, __os_thread_fn, void *));
 */
int
__os_thread_create(__os_thread_t *thr, __os_thread_fn fn, void *arg)
{
	struct __os_thread_state *st;
	int rc, cr;

	if (thr == NULL || fn == NULL)
		return XTC_E_INVAL;
	if ((rc = __os_malloc(sizeof(*st), (void **)&st)) != XTC_OK)
		return rc;
	cr = __os_pthread_create_masked(&st->pth, fn, arg);
	if (cr != 0) {
		__os_free(st);
		return XTC_E_INTERNAL;
	}
	thr->opaque = st;
	return XTC_OK;
}

#if !defined(_WIN32)
/* Ample for a handler that writes a crash dump.  A fixed size, because
 * recent glibc's SIGSTKSZ is not a compile-time constant. */
#define ALTSTACK_SIZE ((size_t)64 * 1024)

/* A smaller stack the thread already has is replaced: one of MINSIGSTKSZ's
 * class does not hold the handlers the fault guard may chain to. */
#define ALTSTACK_MIN  ((size_t)16 * 1024)

static size_t
altstack_guard(void)
{
	long pg = sysconf(_SC_PAGESIZE);

	return pg > 0 ? (size_t)pg : 4096u;
}

/* A key of its own, not __os_thread_atexit: that allocates, and a loop's
 * thread would leave an embedder's allocator with a block in use. */
static pthread_key_t altstack_key;
static __os_once_t altstack_once = XTC_OS_ONCE_INIT;
static int altstack_key_ok;

/*
 * Thread exit: the stack must be out of use before it is unmapped.  Any
 * other stack in its place is somebody else's to remove.  Where a signal
 * handler ended the thread and the C library runs this on the handler's
 * stack (musl, whose pthread_cancel can do that too), this is that stack:
 * the system refuses to take it out of use, and it stays mapped.
 */
static void
altstack_free(void *base)
{
	size_t guard = altstack_guard();
	stack_t ss;

	if (sigaltstack(NULL, &ss) == 0 &&
	    (char *)ss.ss_sp == (char *)base + guard) {
		ss.ss_flags = SS_DISABLE;
		if (sigaltstack(&ss, NULL) != 0)
			return;
	}
	(void)munmap(base, guard + ALTSTACK_SIZE);
}

static void
altstack_key_init(void)
{
	altstack_key_ok = pthread_key_create(&altstack_key, altstack_free) == 0;
}
#endif

/*
 * PUBLIC: int __os_thread_altstack __P((void));
 *
 * See os_thread.h.  The stack is a mapping of its own, over a page that
 * nobody may touch, and not thread-local storage: that is part of every
 * thread of the process, whether or not the thread runs anything of
 * libxtc's.
 */
int
__os_thread_altstack(void)
{
#if defined(_WIN32)
	return XTC_E_NOSYS;
#else
	size_t guard = altstack_guard();
	stack_t ss;
	char *base;

	if (sigaltstack(NULL, &ss) == 0 && (ss.ss_flags & SS_DISABLE) == 0 &&
	    ss.ss_size >= ALTSTACK_MIN)
		return XTC_OK;
	(void)__os_call_once(&altstack_once, altstack_key_init);
	if (!altstack_key_ok)
		return XTC_E_INTERNAL;
	/* One mapping for a thread: it is here already if something took the
	 * stack out of use since. */
	base = pthread_getspecific(altstack_key);
	if (base == NULL) {
		base = mmap(NULL, guard + ALTSTACK_SIZE, PROT_NONE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (base == MAP_FAILED)
			return XTC_E_NOMEM;
		if (mprotect(base + guard, ALTSTACK_SIZE,
		        PROT_READ | PROT_WRITE) != 0 ||
		    pthread_setspecific(altstack_key, base) != 0) {
			(void)munmap(base, guard + ALTSTACK_SIZE);
			return XTC_E_NOMEM;
		}
	}
	memset(&ss, 0, sizeof ss);
	ss.ss_sp = base + guard;
	ss.ss_size = ALTSTACK_SIZE;
	return sigaltstack(&ss, NULL) == 0 ? XTC_OK : XTC_E_INTERNAL;
#endif
}

/*
 * PUBLIC: void __os_thread_open_fault_signals __P((int));
 *
 * Unblock the SYNCHRONOUS fault signals on the calling thread, which a
 * runtime thread starts with blocked (__os_pthread_create_masked blocks
 * every signal).  A fault raised while its signal is blocked is
 * force-delivered with the DEFAULT action, so the process dies without
 * xtc_crash_handler_install's handler ever running and without a fault
 * guard getting the chance to contain it.  Any thread that runs the
 * caller's code must therefore open these; process-directed signals stay
 * blocked, which is the point of the full mask.
 *
 * with_preempt also opens the preemption signal (SIGVTALRM).  Only a
 * thread that RUNS FIBERS wants it: the handler redirects the
 * interrupted fiber's context, so a tick delivered to a thread with no
 * fiber on it is at best wasted and at worst a redirect of the wrong
 * stack.  The scheduler threads pass 1; the compute pools pass 0.
 *
 * It also gives the thread the stack the crash handler needs to report a
 * stack overflow on it, without which the process ends with no dump: an
 * alternate signal stack, or on Windows, which has no signal mask, a
 * reserve at the end of the thread's own.  A thread that cannot have one
 * runs all the same.
 *
 * Idempotent and cheap (a few system calls), so a caller may invoke it
 * unconditionally at the top of a thread body.
 */
void
__os_thread_open_fault_signals(int with_preempt)
{
#if defined(_WIN32)
	ULONG guarantee = 32 * 1024;

	(void)with_preempt;
	(void)SetThreadStackGuarantee(&guarantee);
#else
	sigset_t s;

	(void)sigemptyset(&s);
	(void)sigaddset(&s, SIGSEGV);
	(void)sigaddset(&s, SIGBUS);
	(void)sigaddset(&s, SIGFPE);
	(void)sigaddset(&s, SIGILL);
	(void)sigaddset(&s, SIGABRT);
	if (with_preempt)
		(void)sigaddset(&s, SIGVTALRM);
	(void)pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	(void)__os_thread_altstack();
#endif
}

/*
 * PUBLIC: int __os_pthread_create_masked __P((pthread_t *, void *(*)(void *), void *));
 *
 * Create a pthread with ALL signals blocked, restoring the caller's mask
 * afterward.  Returns the pthread_create errno (0 on success), so raw
 * pthread_t call sites (the PSI slab thread, the deadlock detector) can
 * use it directly.  See the rationale in __os_thread_create: a runtime
 * thread must never inherit a permissive mask, or a process-directed
 * signal can land on it instead of the embedder's designated handler
 * thread (the carrier SIGCHLD-to-scheduler bug).  POSIX blocks; on
 * Windows (no signal mask) this is a plain pthread_create.
 */
int
__os_pthread_create_masked(pthread_t *out, void *(*fn)(void *), void *arg)
{
	int cr;
#if !defined(_WIN32)
	sigset_t all, prev;
	sigfillset(&all);
	(void)pthread_sigmask(SIG_SETMASK, &all, &prev);
#endif
	cr = pthread_create(out, NULL, fn, arg);
#if !defined(_WIN32)
	(void)pthread_sigmask(SIG_SETMASK, &prev, NULL);
#endif
	return cr;
}

/*
 * PUBLIC: int __os_thread_join __P((__os_thread_t *, void **));
 */
int
__os_thread_join(__os_thread_t *thr, void **retval)
{
	struct __os_thread_state *st;
	void *r;
	if (thr == NULL || thr->opaque == NULL)
		return XTC_E_INVAL;
	st = thr->opaque;
	if (pthread_join(st->pth, &r) != 0)
		return XTC_E_INTERNAL;
	if (retval != NULL)
		*retval = r;
	__os_free(st);
	thr->opaque = NULL;
	return XTC_OK;
}

/*
 * PUBLIC: int __os_thread_detach __P((__os_thread_t *));
 */
int
__os_thread_detach(__os_thread_t *thr)
{
	struct __os_thread_state *st;
	if (thr == NULL || thr->opaque == NULL)
		return XTC_E_INVAL;
	st = thr->opaque;
	if (pthread_detach(st->pth) != 0)
		return XTC_E_INTERNAL;
	__os_free(st);
	thr->opaque = NULL;
	return XTC_OK;
}

/*
 * Self handles do not own a state struct; the opaque pointer holds
 * the pthread_t directly via a small static cell so the comparison
 * "this is me" works.
 *
 * PUBLIC: int __os_thread_self __P((__os_thread_t *));
 */
int
__os_thread_self(__os_thread_t *out)
{
	pthread_t *me;
	int rc;
	if (out == NULL)
		return XTC_E_INVAL;
	/* DETERMINISM GUARD: a RAW OS thread id is assigned by the host
	 * scheduler and varies run to run, so branching on it (or ordering
	 * by it) breaks seed replay.  Sim-reachable code that needs a
	 * stable identity must use the loop/proc identity (xtc_exec_loop_id,
	 * xtc_self) instead. */
	__xtc_sim_nondeterminism("raw OS thread id (__os_thread_self)");
	if ((rc = __os_malloc(sizeof(*me), (void **)&me)) != XTC_OK)
		return rc;
	*me = pthread_self();
	out->opaque = me;
	return XTC_OK;
}

/*
 * A thread's RUN DELAY: the total time, in nanoseconds, it has spent
 * runnable but waiting for a CPU since it started.  Two reads a known
 * time apart say what share of that time the thread wanted its core and
 * did not get it, which is the definition of a shared core.  On Linux it
 * is the second field of /proc/thread-self/schedstat (CONFIG_SCHED_INFO,
 * set by every distribution kernel); everywhere else the kernel does not
 * report it, and neither does a Linux without the file (the option
 * off, /proc not mounted, a container that hides it).
 *
 * __os_thread_run_delay_open opens the CALLING thread's counter into
 * *fd: XTC_OK, or XTC_E_NOSYS where there is none (*fd is then -1).
 * The descriptor names that thread, whichever thread later reads it.
 * __os_thread_run_delay reads it: XTC_OK and *out, or XTC_E_NOSYS.  A
 * read costs a pread of a procfs file, about 240 ns on a 32-vCPU x86-64
 * host, where an open, read and close each time costs about 2 us; so a
 * caller that samples more than once keeps the descriptor.
 * __os_thread_run_delay_close closes it (a no-op on -1).
 *
 * Note that the value is the host scheduler's: on the simulator's own
 * thread opening or reading one trips the determinism guard, on every
 * platform, whether or not the kernel reports one.  The callers are
 * xtc_par pool threads, which are never that thread.
 *
 * PUBLIC: int  __os_thread_run_delay_open __P((int *));
 * PUBLIC: int  __os_thread_run_delay __P((int, int64_t *));
 * PUBLIC: void __os_thread_run_delay_close __P((int));
 */
int
__os_thread_run_delay_open(int *fd)
{
	if (fd == NULL)
		return XTC_E_INVAL;
	*fd = -1;
	if (__xtc_sim_thread())
		__xtc_sim_nondeterminism("run delay (the host scheduler's, "
		    "opened on the simulator's thread)");
#if defined(__linux__)
	*fd = open("/proc/thread-self/schedstat", /* XTC_BLOCKING_OK: procfs */
	    O_RDONLY | O_CLOEXEC);
	if (*fd >= 0)
		return XTC_OK;
	*fd = -1;
#endif
	return XTC_E_NOSYS;
}

int
__os_thread_run_delay(int fd, int64_t *out)
{
#if defined(__linux__)
	char buf[96];
	unsigned long long run, delay;
	ssize_t n;
#endif

	if (out == NULL)
		return XTC_E_INVAL;
	if (__xtc_sim_thread())
		__xtc_sim_nondeterminism("run delay (the host scheduler's, "
		    "read on the simulator's thread)");
	if (fd < 0)
		return XTC_E_NOSYS;
#if defined(__linux__)
	n = pread(fd, buf, sizeof buf - 1, 0); /* XTC_BLOCKING_OK: procfs */
	if (n <= 0)
		return XTC_E_NOSYS;
	buf[n] = '\0';
	if (sscanf(buf, "%llu %llu", &run, &delay) != 2 ||
	    delay > (unsigned long long)INT64_MAX)
		return XTC_E_NOSYS;
	*out = (int64_t)delay;
	return XTC_OK;
#else
	return XTC_E_NOSYS;
#endif
}

void
__os_thread_run_delay_close(int fd)
{
#if defined(__linux__)
	if (fd >= 0)
		(void)close(fd);
#else
	(void)fd;
#endif
}

/*
 * PUBLIC: void __os_thread_yield __P((void));
 */
void
__os_thread_yield(void)
{
	(void)sched_yield();
}

/*
 * PUBLIC: int __os_thread_setname __P((const char *));
 */
int
__os_thread_setname(const char *name)
{
	if (name == NULL)
		return XTC_E_INVAL;
#if defined(__linux__)
	{
		char buf[16];   /* glibc truncates at 15 + NUL. */
		strncpy(buf, name, sizeof buf - 1);
		buf[sizeof buf - 1] = '\0';
		(void)pthread_setname_np(pthread_self(), buf);
	}
#elif defined(__APPLE__)
	(void)pthread_setname_np(name);
#else
	/* No-op on platforms without a portable name API. */
	(void)name;
#endif
	return XTC_OK;
}

/*
 * Apply the default QoS class for a runtime reactor/worker thread to
 * the CALLING thread.  On macOS this is QOS_CLASS_USER_INITIATED:
 * latency-sensitive work that the user is actively waiting on, which
 * tells the Apple Silicon scheduler to prefer the performance (P)
 * cores and avoid demoting these threads onto the efficiency (E)
 * cores.  macOS does not permit hard CPU affinity, so a QoS hint is
 * the supported, idiomatic mechanism for P-core bias.  A no-op on
 * every other platform (where thread placement is governed by the
 * scheduler or explicit affinity elsewhere).
 *
 * PUBLIC: void __os_thread_apply_default_qos __P((void));
 */
void
__os_thread_apply_default_qos(void)
{
#if defined(__APPLE__)
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
}

/*
 * Apply a CPU-affinity hint for the CALLING thread to logical CPU
 * `cpu` (>= 0) -- the "pin this reactor to a core" lever for a
 * thread-per-core runtime.
 *
 * Platform reality differs sharply, so this is a *hint*:
 *   - Linux: a hard pin via pthread_setaffinity_np to the single CPU.
 *   - macOS: there is NO hard CPU pinning.  The supported mechanism is
 *     the Mach THREAD_AFFINITY_POLICY "affinity tag": threads sharing a
 *     tag are hinted to run on a common L2 cache.  It is advisory, the
 *     scheduler may ignore it, and Apple Silicon ignores it outright --
 *     there the QoS class (__os_thread_apply_default_qos) is the only
 *     effective placement lever.  The tag is still set so Intel Macs
 *     (and any future arm64 scheduler that honours it) benefit; the
 *     call is reported XTC_OK even where the kernel makes it a no-op.
 *   - Other platforms: XTC_E_NOSYS until ported.
 *
 * PUBLIC: int __os_thread_set_affinity __P((int));
 */
int
__os_thread_set_affinity(int cpu)
{
	if (cpu < 0)
		return XTC_E_INVAL;
#if defined(__linux__)
	{
		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET((unsigned)cpu, &set);
		if (pthread_setaffinity_np(pthread_self(), sizeof set, &set)
		    != 0)
			return XTC_E_INTERNAL;
		return XTC_OK;
	}
#elif defined(__FreeBSD__) || defined(__DragonFly__)
	{
		/* FreeBSD/DragonFly: pthread_setaffinity_np takes a cpuset_t
		 * (from <sys/cpuset.h>), the BSD analogue of Linux's
		 * cpu_set_t.  CPU_ZERO/CPU_SET operate on it the same way. */
		cpuset_t set;
		CPU_ZERO(&set);
		CPU_SET((unsigned)cpu, &set);
		if (pthread_setaffinity_np(pthread_self(), sizeof set, &set)
		    != 0)
			return XTC_E_INTERNAL;
		return XTC_OK;
	}
#elif defined(__sun) || defined(__illumos__)
	{
		/* illumos/Solaris: bind the calling LWP to a processor with
		 * processor_bind (there is no pthread affinity API).  P_MYID
		 * with P_LWPID is the running LWP. */
		if (processor_bind(P_LWPID, P_MYID, (processorid_t)cpu, NULL)
		    != 0)
			return XTC_E_INTERNAL;
		return XTC_OK;
	}
#elif defined(__APPLE__)
	{
		thread_affinity_policy_data_t pol;
		mach_port_t mt = pthread_mach_thread_np(pthread_self());
		/* Tag 0 means "no affinity"; map cpu N -> tag N+1 so distinct
		 * CPUs receive distinct, non-zero tags. */
		pol.affinity_tag = cpu + 1;
		(void)thread_policy_set(mt, THREAD_AFFINITY_POLICY,
		    (thread_policy_t)&pol, THREAD_AFFINITY_POLICY_COUNT);
		return XTC_OK;   /* advisory; ignored on Apple Silicon */
	}
#elif defined(_WIN32)
	{
		/* Windows: SetThreadAffinityMask pins the calling thread to
		 * the single logical CPU (a hard pin, like Linux).  The mask
		 * is a KAFFINITY bit per processor within the caller's
		 * processor group; cpu >= 64 would need group-affinity APIs,
		 * out of scope here -- reject it rather than silently wrap. */
		if (cpu >= 64)
			return XTC_E_INVAL;
		if (SetThreadAffinityMask(GetCurrentThread(),
		    (DWORD_PTR)1 << cpu) == 0)
			return XTC_E_INTERNAL;
		return XTC_OK;
	}
#else
	(void)cpu;
	return XTC_E_NOSYS;
#endif
}

/*
 * Run fn exactly once across all threads racing on *once.  pthread_once
 * is the POSIX mechanism (InitOnceExecuteOnce on the coming Win32
 * backing, via the same __os_once_t shape).  Replaces hand-rolled
 * set-once guards with one race-free primitive.
 *
 * PUBLIC: int __os_call_once __P((__os_once_t *, void (*)(void)));
 */
int
__os_call_once(__os_once_t *once, void (*fn)(void))
{
	if (once == NULL || fn == NULL)
		return XTC_E_INVAL;
#if defined(_WIN32)
	/* __os_once_t is a pointer-sized slot (void *) layout-compatible
	 * with INIT_ONCE (whose sole member is a void *Ptr) and its
	 * all-zero INIT_ONCE_STATIC_INIT == XTC_OS_ONCE_INIT (NULL); cast
	 * to the compat pthread_once_t (== INIT_ONCE) so the header need
	 * not pull <windows.h>. */
	return pthread_once((pthread_once_t *)once, fn) == 0
	    ? XTC_OK : XTC_E_INTERNAL;
#else
	return pthread_once(once, fn) == 0 ? XTC_OK : XTC_E_INTERNAL;
#endif
}
