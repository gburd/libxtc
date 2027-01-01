/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/preempt.c
 *	Per-worker preemption timer seam (M_PREEMPTION Phase 0).
 *
 *	A per-thread interval timer (POSIX timer_create + SIGVTALRM,
 *	counting CPU time so a busy fiber is timed, not wall time) that a
 *	worker thread arms.  In Phase 0 the handler does the MINIMUM: it
 *	increments a per-thread tick counter and sets a per-thread
 *	"tick pending" flag.  No preemption happens yet -- later phases
 *	(cooperative-assisted, then signal-context involuntary yield)
 *	build on this seam.
 *
 *	OFF BY DEFAULT: nothing arms the timer unless xtc_preempt_arm is
 *	called (the executor opts in via config), so the cooperative fast
 *	path is byte-unchanged in a normal build/run.
 *
 *	Portability: POSIX timers (Linux/BSD/illumos).  On a platform
 *	without them (Windows) the arm/disarm are no-ops and
 *	xtc_preempt_supported() returns 0.
 *
 *	macOS (__APPLE__): there is no per-thread CPU-time timer_create, so
 *	Phase 1 (the tick source) is instead driven by a dedicated kqueue
 *	EVFILT_TIMER on a private per-thread kqueue (see
 *	XTC_HAVE_KQUEUE_TIMER below): xtc_preempt_arm spins up one small
 *	helper thread that blocks in kevent() and, on every timer fire,
 *	pthread_kill()s the ARMING thread with XTC_PREEMPT_SIGNAL -- so the
 *	EXISTING preempt_handler below (unchanged, already fully portable
 *	POSIX signal-handler code) runs on the arming thread exactly as it
 *	does on Linux, updating the same g_pt.ticks / g_pt.pending state.
 *	Every consumer above this file (exec.c's xtc_yield_check,
 *	xtc_preempt_ticks/tick_pending) therefore needs zero macOS-specific
 *	code.  One real, documented behavior difference: kqueue has no
 *	CPU-time filter, so the macOS tick source is WALL-CLOCK, not
 *	CPU-time -- an idle macOS worker still ticks, where an idle
 *	Linux/BSD worker does not (see xtc_preempt.3).  Phase 2 (the
 *	signal-context involuntary yield) stays Linux-only: it is gated
 *	inside the coroutine substrate (coro_uctx.c's __xtc_coro_preempt,
 *	owned by a different layer than this file), which already declines
 *	on __APPLE__, so a tick delivered this way on macOS always falls
 *	back to Phase 1 cooperative-assisted preemption -- correct, and no
 *	new gating needed here.
 */

/* Define the Darwin feature macro before any system header (including
 * xtc_int.h, which transitively pulls in stddef.h/stdint.h and thus
 * <sys/cdefs.h> -- the macOS feature-macro gate only takes effect if
 * set before THAT first inclusion) so the full BSD <sys/event.h>
 * surface (NOTE_NSECONDS et al.) is visible later in this file.  Same
 * pattern, same rationale, as src/io/io_kqueue.c. */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

/* Linux: the SIGEV_THREAD_ID target LWP id (used below to deliver the
 * preemption signal to the exact arming worker thread) is the sigevent
 * union member _sigev_un._tid, a glibc extension gated behind
 * _GNU_SOURCE, which must be set before the first system header. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "xtc_int.h"
#include "xtc_preempt.h"
#include "xtc_preempt_involuntary.h"
#include "xtc_log.h"
#include "preempt_int.h"
#include "xtc_probes.h"
#include "xtc_runtime.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include <sys/syscall.h>   /* SYS_gettid for SIGEV_THREAD_ID targeting */
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/auxv.h>      /* getauxval: the SME probe, the vDSO base */
#endif

#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__) || defined(__sun) || \
    defined(_AIX)
# define XTC_HAVE_POSIX_TIMERS 1
#endif

#if defined(__linux__) && defined(SIGEV_THREAD_ID)
# define XTC_HAVE_SIGEV_THREAD_ID 1
/* The public POSIX-ish accessor sigev_notify_thread_id exists on musl
 * and newer glibc; older glibc (e.g. 2.40) omits the macro but exposes
 * the same field as the union member _sigev_un._tid.  Prefer the macro,
 * fall back to the glibc-internal spelling. */
# ifdef sigev_notify_thread_id
#  define XTC_SIGEV_SET_TID(sev, tid) ((sev).sigev_notify_thread_id = (tid))
# else
#  define XTC_SIGEV_SET_TID(sev, tid) ((sev)._sigev_un._tid = (tid))
# endif
#endif

/* macOS: no per-thread CPU-time timer_create.  The tick source is a
 * kqueue EVFILT_TIMER on a private per-thread kqueue instead (see the
 * big block comment above and the XTC_HAVE_KQUEUE_TIMER branch below).
 * kqueue is already the L1 io backend on macOS/BSD (src/io/io_kqueue.c)
 * -- this reuses that same OS facility rather than introducing GCD or
 * any other second event mechanism.  Deliberately Apple-only: the
 * other kqueue platforms (FreeBSD/NetBSD/OpenBSD/DragonFly) already
 * have real per-thread CPU-time POSIX timers via XTC_HAVE_POSIX_TIMERS
 * above, so they never need this fallback.  (_DARWIN_C_SOURCE, which
 * exposes NOTE_NSECONDS and the rest of the BSD <sys/event.h> surface
 * on the macOS SDK headers, is defined above -- before xtc_int.h's
 * transitive first system-header pull -- exactly as io_kqueue.c does
 * it.) */
#if defined(__APPLE__)
# define XTC_HAVE_KQUEUE_TIMER 1
# include <sys/event.h>
# include <sys/time.h>
# include <errno.h>
# include <unistd.h>
#endif

/*
 * Per-thread preemption state.  Thread-local because each worker owns
 * its own timer and its own tick bookkeeping; a signal delivered to a
 * worker thread reads/writes only that thread's state.
 */
typedef struct {
	int              armed;        /* 1 if this thread has a live timer */
#if defined(XTC_HAVE_POSIX_TIMERS)
	timer_t          timer;        /* the per-thread timer */
	int              have_timer;   /* 1 if `timer` is created */
#endif
	uint64_t ticks; /* total timer ticks observed */
	int pending;    /* a tick fired, not yet consumed */
} preempt_tls_t;

static XTC_THREAD_LOCAL preempt_tls_t g_pt;

/* The timer signal.  SIGVTALRM pairs with ITIMER_VIRTUAL / a
 * CLOCK_THREAD_CPUTIME timer: it fires on CPU time consumed by THIS
 * thread, so a busy fiber accrues ticks and an idle worker does not.
 * Distinct from the fault signals (SIGSEGV/BUS/FPE/ILL) so the two
 * handlers never collide. */
#define XTC_PREEMPT_SIGNAL SIGVTALRM

/* Phase 2 (signal-context involuntary yield) opt-in.  When 0 (the
 * default, and Phase 1) the handler only records a tick and the yield
 * happens cooperatively at the next xtc_yield_if_due.  When 1, the
 * handler ALSO performs a resumable involuntary yield when it is safe.
 * A separate flag so Phase 1 users are never exposed to signal-context
 * stack redirection. */
static int g_involuntary_on;

/* Provided by the active coroutine substrate (coro_uctx.c does the real
 * resumable redirect; coro_fctx.c / coro_winfiber.c decline and return
 * 0) and by proc.c.  Forward-declared to keep preempt.c (L3) from
 * pulling the substrate headers. */
extern int __xtc_coro_preempt(void *uctx);
extern int __xtc_proc_crit_depth(void);

/*
 * Per-thread async-signal-unsafe-region nesting depth (see the
 * __xtc_unsafe_* section below).  Declared here because the timer
 * handler reads it.  volatile so the handler's read is not hoisted;
 * plain int because only this thread writes it and the handler runs on
 * this same thread (a transient value only ever errs toward "defer"). */
static XTC_THREAD_LOCAL volatile int g_unsafe_depth;

#if !defined(_WIN32)
/*
 * The x86-64 preemption trampoline's interrupted-PC slot (written by
 * __xtc_coro_preempt in coro_uctx.c, read back by the trampoline through
 * __xtc_preempt_take_pc).  Defined HERE, in a file every build links,
 * not beside its only writer: the trampoline .S is assembled on every
 * x86-64 ELF platform and coro substrate, but the writer exists only
 * where the redirect is implemented (Linux + ucontext).  Defined there
 * alone, FreeBSD's libxtc.so (and a Linux fctx build's) carried an
 * undefined reference to __xtc_preempt_take_pc, so nothing could link
 * against it.  test/dist/test_lib_closure.sh keeps it that way.
 */
#if defined(__ELF__)
#define XTC_PREEMPT_HIDDEN __attribute__((visibility("hidden")))
#else
#define XTC_PREEMPT_HIDDEN
#endif
XTC_PREEMPT_HIDDEN XTC_THREAD_LOCAL uintptr_t __xtc_preempt_pc;
XTC_PREEMPT_HIDDEN uintptr_t __xtc_preempt_take_pc(void);

uintptr_t
__xtc_preempt_take_pc(void)
{
	return __xtc_preempt_pc;
}

/*
 * errno across an involuntary yield (the x86-64 trampoline calls these
 * around its xtc_yield).  errno is per THREAD: the fibers the scheduler
 * runs in the slice may set it, and a migratable fiber may resume on
 * another thread, so the interrupted code would see a foreign errno
 * between, say, a failed read() and its errno test.  Functions, not an
 * inline TLS access, because errno's TLS layout is the libc's.
 */
XTC_PREEMPT_HIDDEN int __xtc_preempt_errno_get(void);
XTC_PREEMPT_HIDDEN void __xtc_preempt_errno_set(int e);

int
__xtc_preempt_errno_get(void)
{
	return errno;
}

void
__xtc_preempt_errno_set(int e)
{
	errno = e;
}

#if defined(__aarch64__) && defined(__linux__)
/* 1 when the CPU has SME: the aarch64 trampoline then leaves streaming
 * mode, turns ZA off and clears TPIDR2_EL0 before its xtc_yield.  Set by
 * xtc_runtime_set_preempt_involuntary before the first redirect can happen. */
XTC_PREEMPT_HIDDEN int __xtc_preempt_a64_sme;
#endif
#endif

/*
 * SAFE POINTS.  An involuntary yield may land on any instruction the
 * redirect accepts, and the code there must tolerate another fiber of the
 * same thread running before its next instruction.  Code compiled for a
 * thread does not: glibc's malloc tcache, stdio's per-FILE recursive lock
 * (owned by the THREAD, so a loop-mate walks straight in), any libc or
 * third-party per-thread state.  libxtc brackets its own such regions,
 * but cannot bracket libc's.  So the redirect accepts only a PC inside a
 * PREEMPTIBLE range:
 *   - the main executable's executable segments, but only when neither
 *     libxtc nor libc lies inside them (both are shared objects);
 *   - the xtc_preemptible section of the object that links libxtc
 *     (functions marked XTC_PREEMPTIBLE);
 *   - ranges added with xtc_preempt_region_add.
 * A static libxtc or a static libc cannot be told apart from the
 * program's own code by segment, so then the main executable is not
 * trusted and only marked code and added ranges are: a static build must
 * mark its preemptible code, and enabling with none fails.  Elsewhere the
 * tick stays pending and the fiber yields cooperatively at its next yield
 * point.
 *
 * The table only grows (an entry, once published, never changes), so the
 * handler reads it lock-free: acquire the count, then scan.
 */
#if defined(__ELF__) && defined(__linux__)
/* The bounds of the xtc_preemptible section in the object that links
 * this file (the executable, for a static libxtc).  Weak: NULL when no
 * function there carries XTC_PREEMPTIBLE. */
extern char __start_xtc_preemptible[]
    __attribute__((weak, visibility("hidden")));
extern char __stop_xtc_preemptible[]
    __attribute__((weak, visibility("hidden")));
#endif

#define XTC_PREEMPT_REGIONS 32
struct preempt_region {
	uintptr_t lo, hi;
};
static struct preempt_region g_regions[XTC_PREEMPT_REGIONS];
static int g_nregions;
static pthread_mutex_t g_regions_mu = PTHREAD_MUTEX_INITIALIZER;
static int          g_regions_init;   /* under g_regions_mu */
static int          g_regions_rc;     /* the init's verdict */
static int          g_regions_norange;   /* refused only for want of a range */
/* A libc PC a region must never cover (preempt_libc_pc). */
static uintptr_t    g_guard_libc;

/* A PC inside libc, wherever libc is linked: the return address of a
 * qsort comparator.  (Not &qsort: in a non-PIE executable a function's
 * address can be a canonical PLT stub inside the executable.) */
#if defined(__GNUC__) || defined(__clang__)
static uintptr_t g_libc_pc_probe;

__attribute__((noinline)) static int
preempt_libc_cmp(const void *a, const void *b)
{
	g_libc_pc_probe = (uintptr_t)__builtin_return_address(0);
	return *(const int *)a - *(const int *)b;
}

static uintptr_t
preempt_libc_pc(void)
{
	int v[2] = { 2, 1 };
	qsort(v, 2, sizeof v[0], preempt_libc_cmp);
	return g_libc_pc_probe;
}
#else
static uintptr_t
preempt_libc_pc(void)
{
	return 0;   /* no redirect on these compilers' targets anyway */
}
#endif

static int
region_push(uintptr_t lo, uintptr_t hi)
{
	int n = xtc_atomic_load_i32(&g_nregions, xtc_mo_relaxed);
	if (n >= XTC_PREEMPT_REGIONS)
		return XTC_E_RESOURCE;
	g_regions[n].lo = lo;
	g_regions[n].hi = hi;
	xtc_atomic_store_i32(&g_nregions, n + 1, xtc_mo_release);
	return XTC_OK;
}

#if defined(__ELF__) && defined(__linux__)
#include <link.h>

struct preempt_scan {
	int       seen;          /* objects visited */
	uintptr_t libc_pc;       /* a PC inside libc (preempt_libc_pc) */
	uintptr_t lo[4], hi[4];  /* the main executable's PF_X segments */
	int       nx;
};

/*
 * The first object dl_iterate_phdr reports is the main executable.  (The
 * question is dladdr's -- which object holds libxtc, which holds libc --
 * asked without dladdr, which needs -ldl before glibc 2.34.)
 */
__attribute__((noinline)) static int
preempt_scan_cb(struct dl_phdr_info *i, size_t sz, void *arg)
{
	struct preempt_scan *s = arg;
	int k;
	(void)sz;
	if (s->seen++ != 0)
		return 1;   /* only the main executable is needed */
	for (k = 0; k < i->dlpi_phnum && s->nx < 4; k++) {
		if (i->dlpi_phdr[k].p_type != PT_LOAD ||
		    (i->dlpi_phdr[k].p_flags & PF_X) == 0)
			continue;
		s->lo[s->nx] = i->dlpi_addr + i->dlpi_phdr[k].p_vaddr;
		s->hi[s->nx] = s->lo[s->nx] + i->dlpi_phdr[k].p_memsz;
		s->nx++;
	}
	return 1;
}

static int
preempt_in_main(const struct preempt_scan *s, uintptr_t pc)
{
	int k;
	for (k = 0; k < s->nx; k++)
		if (pc >= s->lo[k] && pc < s->hi[k])
			return 1;
	return 0;
}

/* Fill the table once.  XTC_OK, or XTC_E_NOSYS when no range can be
 * trusted (the caller logs why). */
static int
preempt_regions_init(const char **why)
{
	struct preempt_scan s;
	int k, self_in_main, libc_in_main;

	memset(&s, 0, sizeof s);
	(void)dl_iterate_phdr(preempt_scan_cb, &s);
	s.libc_pc = g_guard_libc = preempt_libc_pc();
	/* A static (non-inlinable) function of this file stands for libxtc
	 * (dladdr's question: is libxtc in the main executable?); its
	 * address is never a PLT stub. */
	self_in_main = preempt_in_main(&s, (uintptr_t)&preempt_scan_cb);
	libc_in_main = s.libc_pc == 0 || preempt_in_main(&s, s.libc_pc);
	if (!self_in_main && !libc_in_main)
		for (k = 0; k < s.nx; k++)
			(void)region_push(s.lo[k], s.hi[k]);
	if (__start_xtc_preemptible != NULL &&
	    (uintptr_t)__stop_xtc_preemptible >
	    (uintptr_t)__start_xtc_preemptible)
		(void)region_push((uintptr_t)__start_xtc_preemptible,
		    (uintptr_t)__stop_xtc_preemptible);
	if (xtc_atomic_load_i32(&g_nregions, xtc_mo_relaxed) == 0) {
		g_regions_norange = 1;
		*why = self_in_main ?
		    "libxtc is linked statically into the executable, which "
		    "is then not preemptible by default: mark preemptible "
		    "code XTC_PREEMPTIBLE or add it with "
		    "xtc_preempt_region_add" :
		    "libc is linked statically into the executable, which "
		    "is then not preemptible by default: mark preemptible "
		    "code XTC_PREEMPTIBLE or add it with "
		    "xtc_preempt_region_add";
		return XTC_E_NOSYS;
	}
	return XTC_OK;
}
#else
static int
preempt_regions_init(const char **why)
{
	*why = "no involuntary redirect on this platform";
	return XTC_E_NOSYS;
}
#endif

/*
 * __xtc_preempt_pc_ok: 1 if an involuntary yield may land at `pc`.
 * Called by the arch redirects (coro_preempt.h) in the signal handler:
 * async-signal-safe (plain loads of a published, immutable table).
 * PUBLIC: int __xtc_preempt_pc_ok __P((uintptr_t));
 */
int
__xtc_preempt_pc_ok(uintptr_t pc)
{
	int n = xtc_atomic_load_i32(&g_nregions, xtc_mo_acquire), k;
	for (k = 0; k < n; k++)
		if (pc >= g_regions[k].lo && pc < g_regions[k].hi)
			return 1;
	return 0;
}

/* PUBLIC: int xtc_preempt_involuntary_supported __P((void)); */
int
xtc_preempt_involuntary_supported(void)
{
	extern int __xtc_coro_preempt_effective(void);
	return __xtc_coro_preempt_effective();
}

/* PUBLIC: int xtc_preempt_region_add __P((const void *, const void *)); */
int
xtc_preempt_region_add(const void *start, const void *end)
{
	uintptr_t lo = (uintptr_t)start, hi = (uintptr_t)end;
	int rc;
	if (start == NULL || hi <= lo)
		return XTC_E_INVAL;
	/* A cheap guard, not a proof: refuse a range that covers this file
	 * (a static function: its address is never a PLT stub) or a libc
	 * PC (the return address into qsort's caller-of-comparator). */
	if ((uintptr_t)&region_push >= lo && (uintptr_t)&region_push < hi)
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&g_regions_mu);
	if (g_guard_libc == 0)
		g_guard_libc = preempt_libc_pc();
	if (g_guard_libc != 0 && g_guard_libc >= lo && g_guard_libc < hi)
		rc = XTC_E_INVAL;
	else
		rc = region_push(lo, hi);
	(void)__xtc_mtx_unlock(&g_regions_mu);
	return rc;
}

#if defined(XTC_HAVE_POSIX_TIMERS) || defined(XTC_HAVE_KQUEUE_TIMER)

static int g_handler_installed;

/*
 * preempt_handler / ensure_handler_installed are SHARED by every tick
 * source (the POSIX per-thread CPU-time timer below, and the macOS
 * kqueue EVFILT_TIMER branch further down): whichever source delivers
 * XTC_PREEMPT_SIGNAL to this thread, it runs this same handler and
 * updates the same g_pt state.  Widening this guard to also compile
 * under XTC_HAVE_KQUEUE_TIMER (Apple-only) does not change what is
 * compiled on Linux/BSD/illumos/AIX at all -- XTC_HAVE_KQUEUE_TIMER is
 * never defined there, so the condition reduces to exactly
 * XTC_HAVE_POSIX_TIMERS, unchanged.
 */

/*
 * The timer handler.  Async-signal-safe: it only does relaxed atomic
 * stores to this thread's own state (atomics on lock-free types are on
 * the async-signal-safe list; no allocation, no non-reentrant libc).
 * Phase 0: record the tick.  Later phases consult crit_depth /
 * unsafe_depth here and either defer (set pending) or perform the
 * involuntary yield.
 */
static void
preempt_handler(int sig, siginfo_t *si, void *uctx)
{
	(void)sig;
	(void)si;
	xtc_atomic_fetch_add_u64(&g_pt.ticks, 1, xtc_mo_relaxed);
	/*
	 * Phase 2: a signal-context involuntary yield, but ONLY when it is
	 * safe -- not inside a critical section (crit_depth) and not inside
	 * an async-signal-unsafe region (unsafe_depth: the allocator, a
	 * latch's internal lock).  This is libas-safe's discipline realized
	 * via counters: we never redirect the stack out of malloc or a
	 * lock.  __xtc_coro_preempt does the resumable redirect on the
	 * ucontext substrate (Go's mechanism -- the kernel swaps context on
	 * sigreturn) and declines on fctx/winfiber, in which case we fall
	 * back to the cooperative pending flag.  g_unsafe_depth is read
	 * directly (this handler runs on the same thread that maintains
	 * it). */
	if (xtc_atomic_load_i32(&g_involuntary_on, xtc_mo_relaxed) &&
	    g_unsafe_depth == 0 && __xtc_proc_crit_depth() == 0 &&
	    __xtc_coro_preempt(uctx)) {
		/* The involuntary yield is armed: on sigreturn the scheduler
		 * resumes and re-queues this fiber.  No pending flag needed. */
		XTC_PROBE_PREEMPT_TICK(1);
		return;
	}
	XTC_PROBE_PREEMPT_TICK(0);
	/* Unsafe, disabled, or no fiber to preempt: defer to the next
	 * cooperative yield-check (Phase 1). */
	xtc_atomic_store_i32(&g_pt.pending, 1, xtc_mo_relaxed);
}

static void
ensure_handler_installed(void)
{
	struct sigaction sa;
	if (xtc_atomic_exchange_i32(&g_handler_installed, 1, xtc_mo_acq_rel))
		return;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = preempt_handler;
	/* No SA_ONSTACK: the involuntary-yield redirect only rewrites the
	 * kernel-saved *uctx and returns; it needs no altstack, and running
	 * the tiny handler on the interrupted fiber's stack is fine (its
	 * frame is below the resume point that c->ctx captured, and is
	 * abandoned when sigreturn restores the scheduler context). */
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(XTC_PREEMPT_SIGNAL, &sa, NULL);
}

#endif /* XTC_HAVE_POSIX_TIMERS || XTC_HAVE_KQUEUE_TIMER */

#if defined(XTC_HAVE_POSIX_TIMERS)

/* PUBLIC: int xtc_preempt_arm __P((int64_t)); */
int
xtc_preempt_arm(int64_t interval_ns)
{
	struct sigevent sev;
	struct itimerspec its;

	if (interval_ns <= 0)
		return XTC_E_INVAL;
	if (g_pt.armed)
		(void)xtc_preempt_disarm();

	ensure_handler_installed();

	/* Unblock the preemption signal on THIS thread.  Runtime threads are
	 * created with all signals blocked (__os_pthread_create_masked) so a
	 * process-directed signal never lands on them; but a thread that
	 * EXPLICITLY arms preemption wants its own per-thread timer signal
	 * delivered, so it opts back in here.  Without this the SIGVTALRM
	 * from the CPU-time timer would stay blocked and preemption never
	 * fires. */
#if !defined(_WIN32)
	{
		sigset_t s;
		sigemptyset(&s);
		sigaddset(&s, XTC_PREEMPT_SIGNAL);
		(void)pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	}
#endif

	/* A CPU-time (per-thread) timer measuring THIS thread's CPU time
	 * (CLOCK_THREAD_CPUTIME_ID).  On Linux, deliver via SIGEV_THREAD_ID
	 * so the signal is guaranteed to land on the ARMING worker thread --
	 * the one actually burning the CPU time -- not on an arbitrary
	 * thread the kernel picks for a process-directed SIGEV_SIGNAL.  The
	 * old SIGEV_SIGNAL form set the thread-local `pending` flag on
	 * whichever thread the kernel happened to deliver to, so on a busy
	 * single-loop run the compute thread's xtc_yield_if_due could never
	 * see "due" (observed as test_preempt_p1's g_yields==0 flaking on
	 * some VMs while passing on others -- a real thread-targeting bug,
	 * not merely an environment quirk).  SIGEV_THREAD_ID makes it
	 * deterministic.  Non-Linux keeps the portable SIGEV_SIGNAL form. */
	memset(&sev, 0, sizeof sev);
#if defined(XTC_HAVE_SIGEV_THREAD_ID)
	sev.sigev_notify = SIGEV_THREAD_ID;
	sev.sigev_signo = XTC_PREEMPT_SIGNAL;
	/* Deliver to the exact arming worker thread (its LWP id); the field
	 * spelling differs across libcs -- XTC_SIGEV_SET_TID bridges it. */
	XTC_SIGEV_SET_TID(sev, (int)syscall(SYS_gettid));
#else
	sev.sigev_notify = SIGEV_SIGNAL;
	sev.sigev_signo = XTC_PREEMPT_SIGNAL;
#endif
	if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &g_pt.timer) != 0)
		return XTC_E_NOSYS;
	g_pt.have_timer = 1;

	memset(&its, 0, sizeof its);
	its.it_interval.tv_sec = interval_ns / 1000000000LL;
	its.it_interval.tv_nsec = interval_ns % 1000000000LL;
	its.it_value = its.it_interval;   /* first fire after one interval */
	if (timer_settime(g_pt.timer, 0, &its, NULL) != 0) {
		(void)timer_delete(g_pt.timer);
		g_pt.have_timer = 0;
		return XTC_E_NOSYS;
	}
	g_pt.armed = 1;
	xtc_atomic_store_i32(&g_pt.pending, 0, xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int xtc_preempt_disarm __P((void)); */
int
xtc_preempt_disarm(void)
{
	if (g_pt.have_timer) {
		struct itimerspec its;
		memset(&its, 0, sizeof its);
		(void)timer_settime(g_pt.timer, 0, &its, NULL);  /* stop */
		(void)timer_delete(g_pt.timer);
		g_pt.have_timer = 0;
	}
	g_pt.armed = 0;
	xtc_atomic_store_i32(&g_pt.pending, 0, xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int xtc_preempt_supported __P((void)); */
int
xtc_preempt_supported(void)
{
	/* Runtime probe, cached: the POSIX-timer headers may be present
	 * (XTC_HAVE_POSIX_TIMERS) yet timer_create(CLOCK_THREAD_CPUTIME_ID)
	 * still fail on a given host -- e.g. some FreeBSD configurations do
	 * not back a per-thread CPU-time timer.  Probe once so
	 * xtc_preempt_supported() and xtc_preempt_arm() agree: a compile-
	 * time yes that arm() then refuses with NOSYS made a caller (and
	 * test_preempt) assert on the mismatch. */
	static int cached = -1; /* -1 unknown, 0 no, 1 yes */
	int c = xtc_atomic_load_i32(&cached, xtc_mo_relaxed);
	if (c < 0) {
		struct sigevent sev;
		timer_t t;
		memset(&sev, 0, sizeof sev);
#if defined(XTC_HAVE_SIGEV_THREAD_ID)
		sev.sigev_notify = SIGEV_THREAD_ID;
		sev.sigev_signo = XTC_PREEMPT_SIGNAL;
		XTC_SIGEV_SET_TID(sev, (int)syscall(SYS_gettid));
#else
		sev.sigev_notify = SIGEV_SIGNAL;
		sev.sigev_signo = XTC_PREEMPT_SIGNAL;
#endif
		if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &t) == 0) {
			(void)timer_delete(t);
			c = 1;
		} else {
			c = 0;
		}
		xtc_atomic_store_i32(&cached, c, xtc_mo_relaxed);
	}
	return c;
}

#elif defined(XTC_HAVE_KQUEUE_TIMER)  /* macOS: kqueue EVFILT_TIMER tick source */

/*
 * macOS has no per-thread CPU-time timer_create, so the Phase 1 tick
 * source is a kqueue EVFILT_TIMER instead (see the file-header comment
 * for the full rationale).  Design, spelled out:
 *
 *   - xtc_preempt_arm creates a PRIVATE kqueue (kqueue(2)) plus one
 *     periodic EVFILT_TIMER registered on it (NOTE_NSECONDS so the
 *     interval matches the ns-granularity public API exactly), then
 *     spawns one small helper pthread that just blocks in kevent() and
 *     pthread_kill()s the ARMING thread with XTC_PREEMPT_SIGNAL every
 *     time the timer fires.
 *   - The signal lands on the arming thread and runs the EXACT SAME
 *     preempt_handler() defined above (shared, unchanged): it bumps
 *     g_pt.ticks and (Phase 2, if enabled) tries __xtc_coro_preempt.
 *     coro_uctx.c's __xtc_coro_preempt already declines on __APPLE__
 *     (see its own #if), so this always falls back to the Phase 1
 *     pending flag on macOS -- correct, no new gating needed here.
 *   - A dedicated kqueue per armed thread (not the loop's own L1 io
 *     kqueue) keeps this seam decoupled from xtc_io_t's lifecycle: the
 *     timer thread outlives individual io-poll calls and is torn down
 *     independently by xtc_preempt_disarm.  This is the same choice
 *     the file already makes on Linux (its own timer_t, not tied to
 *     any io object).
 *
 *   Behavior difference from the POSIX-timer path (documented in the
 *   file header and xtc_preempt.3): EVFILT_TIMER counts WALL-CLOCK
 *   time, not this thread's CPU time (kqueue has no CPU-time filter).
 *   An idle macOS worker still ticks; ticks are therefore a weaker
 *   "time slice elapsed" signal there than on Linux/BSD's "CPU time
 *   consumed" signal.  Phase 1 (xtc_yield_check) treats a tick the
 *   same way regardless of source, so this is purely a documented
 *   fairness/telemetry nuance, not a correctness gap.
 */

/* Per-thread kqueue-timer state, alongside preempt_tls_t's `armed`
 * flag.  Kept in its own struct (not folded into preempt_tls_t) so the
 * POSIX-timer branch's layout above is completely untouched -- that
 * struct's #if defined(XTC_HAVE_POSIX_TIMERS) member is compiled out
 * here since XTC_HAVE_POSIX_TIMERS is never defined together with
 * XTC_HAVE_KQUEUE_TIMER. */
typedef struct {
	int        kq;          /* the private kqueue fd, or -1 */
	pthread_t  helper;      /* the timer-poll helper thread */
	int        have_helper; /* 1 if `helper` was created */
	pthread_t  target;      /* the arming thread: pthread_kill's target */
} kq_timer_tls_t;

static XTC_THREAD_LOCAL kq_timer_tls_t g_kqt = { -1, 0, 0, 0 };

/* Two disjoint EVFILT_TIMER/EVFILT_USER idents on the SAME private
 * kqueue -- the pattern io_kqueue.c also uses (a fixed EVFILT_USER
 * ident alongside per-fd EVFILT_READ/WRITE registrations) to fold a
 * cross-thread wakeup into one kevent() namespace: EVFILT_TIMER and
 * EVFILT_USER are separate filter namespaces in kqueue, so these two
 * idents never collide even though both equal small integers. */
#define XTC_KQ_TIMER_IDENT ((uintptr_t)1)
#define XTC_KQ_STOP_IDENT  ((uintptr_t)2)

/*
 * The helper thread: blocks in kevent() on the private kqueue for
 * EITHER the periodic EVFILT_TIMER or the EVFILT_USER stop event:
 *   - on a timer fire, pthread_kill()s the arming thread;
 *   - on the stop event (posted by xtc_preempt_disarm via NOTE_TRIGGER,
 *     the same live-kqueue wakeup idiom __xtc_io_kqueue_wakeup_post
 *     uses in io_kqueue.c), returns.
 * Waking via an EVFILT_USER NOTE_TRIGGER rather than closing the
 * kqueue out from under a blocked kevent() call avoids a close-vs-
 * blocked-syscall race: the fd stays open and valid for the helper's
 * entire lifetime, and disarm only closes it AFTER the join.
 */
static void *
kq_timer_helper(void *arg)
{
	kq_timer_tls_t *st = (kq_timer_tls_t *)arg;
	for (;;) {
		struct kevent ev;
		int n = kevent(st->kq, NULL, 0, &ev, 1, NULL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;              /* kqueue gone: exit defensively */
		}
		if (n == 0)
			continue;
		if (ev.filter == EVFILT_USER && ev.ident == XTC_KQ_STOP_IDENT)
			break;
		if (ev.filter == EVFILT_TIMER)
			(void)pthread_kill(st->target, XTC_PREEMPT_SIGNAL);
	}
	return NULL;
}

/* PUBLIC: int xtc_preempt_arm __P((int64_t)); */
int
xtc_preempt_arm(int64_t interval_ns)
{
	struct kevent kev[2];

	if (interval_ns <= 0)
		return XTC_E_INVAL;
	if (g_pt.armed)
		(void)xtc_preempt_disarm();

	ensure_handler_installed();

	/* Same rationale as the POSIX-timer branch: opt this thread's mask
	 * back in for XTC_PREEMPT_SIGNAL, since runtime threads start with
	 * every signal blocked. */
	{
		sigset_t s;
		sigemptyset(&s);
		sigaddset(&s, XTC_PREEMPT_SIGNAL);
		(void)pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	}

	g_kqt.kq = kqueue();
	if (g_kqt.kq < 0)
		return XTC_E_NOSYS;

	/* NOTE_NSECONDS: register the interval in the same ns unit the
	 * public API takes, no lossy us/ms rounding.  EV_ADD with no
	 * EV_ONESHOT/EV_DISPATCH -- the default kqueue timer is periodic,
	 * re-firing every `interval_ns` until EV_DELETE or the kqueue is
	 * closed.  The EVFILT_USER stop event is armed alongside it
	 * (EV_CLEAR: it auto-resets after delivery -- the same shape
	 * io_kqueue.c's own wakeup event uses). */
	EV_SET(&kev[0], XTC_KQ_TIMER_IDENT, EVFILT_TIMER, EV_ADD | EV_ENABLE,
	    NOTE_NSECONDS, (intptr_t)interval_ns, NULL);
	EV_SET(&kev[1], XTC_KQ_STOP_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR,
	    0, 0, NULL);
	if (kevent(g_kqt.kq, kev, 2, NULL, 0, NULL) < 0) {
		(void)close(g_kqt.kq);
		g_kqt.kq = -1;
		return XTC_E_NOSYS;
	}

	g_kqt.target = pthread_self();
	if (__os_pthread_create_masked(&g_kqt.helper, kq_timer_helper, &g_kqt)
	    != 0) {
		(void)close(g_kqt.kq);
		g_kqt.kq = -1;
		return XTC_E_NOSYS;
	}
	g_kqt.have_helper = 1;

	g_pt.armed = 1;
	xtc_atomic_store_i32(&g_pt.pending, 0, xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int xtc_preempt_disarm __P((void)); */
int
xtc_preempt_disarm(void)
{
	if (g_kqt.have_helper) {
		/* Wake the helper's blocked kevent() with the EVFILT_USER stop
		 * event (NOTE_TRIGGER) rather than closing the kqueue fd out from
		 * under it -- the same live-kqueue wakeup idiom
		 * __xtc_io_kqueue_wakeup_post uses in io_kqueue.c, and it avoids a
		 * close()-races-with-a-blocked-syscall hazard entirely. */
		struct kevent kev;
		EV_SET(&kev, XTC_KQ_STOP_IDENT, EVFILT_USER, 0, NOTE_TRIGGER,
		    0, NULL);
		(void)kevent(g_kqt.kq, &kev, 1, NULL, 0, NULL);
		(void)pthread_join(g_kqt.helper, NULL);  /* XTC_BLOCKING_OK: joining the kqueue timer helper thread on teardown, not on a loop */
		g_kqt.have_helper = 0;
	}
	if (g_kqt.kq >= 0) {
		(void)close(g_kqt.kq);
		g_kqt.kq = -1;
	}
	g_pt.armed = 0;
	xtc_atomic_store_i32(&g_pt.pending, 0, xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int xtc_preempt_supported __P((void)); */
int
xtc_preempt_supported(void)
{
	/* Runtime probe, cached, mirroring the POSIX-timer branch: kqueue()
	 * itself can fail (e.g. an fd-table limit), so probe once rather
	 * than assume the compile-time XTC_HAVE_KQUEUE_TIMER guarantees a
	 * live kqueue at runtime. */
	static int cached = -1;
	int c = xtc_atomic_load_i32(&cached, xtc_mo_relaxed);
	if (c < 0) {
		int kq = kqueue();
		if (kq >= 0) {
			(void)close(kq);
			c = 1;
		} else {
			c = 0;
		}
		xtc_atomic_store_i32(&cached, c, xtc_mo_relaxed);
	}
	return c;
}

#else  /* no POSIX timers and no kqueue timer: no-op seam */

/* PUBLIC: int xtc_preempt_arm __P((int64_t)); */
int
xtc_preempt_arm(int64_t interval_ns)
{
	(void)interval_ns;
	return XTC_E_NOSYS;
}

/* PUBLIC: int xtc_preempt_disarm __P((void)); */
int
xtc_preempt_disarm(void)
{
	g_pt.armed = 0;
	return XTC_OK;
}

/* PUBLIC: int xtc_preempt_supported __P((void)); */
int
xtc_preempt_supported(void)
{
	return 0;
}

#endif

/* PUBLIC: int xtc_runtime_set_preempt_involuntary __P((int)); */
/*
 * Enable (on != 0) or disable signal-context involuntary yield (Phase
 * 2).  When enabled AND a per-worker timer is armed, a tick preempts
 * the running fiber in the handler -- resumably, and only at a safe
 * point (crit_depth == 0, unsafe_depth == 0, and a PC in a preemptible
 * range; see SAFE POINTS above); elsewhere the tick falls back to Phase
 * 1 cooperative-assisted preemption.  Process-global (it flips the
 * shared handler's behavior).  Off by default.
 *
 * Enabling returns XTC_E_NOSYS, and leaves involuntary preemption off,
 * where this build has no redirect or no preemptible range can be
 * trusted (a static executable with neither an XTC_PREEMPTIBLE function
 * nor an xtc_preempt_region_add range); the reason goes to the default
 * log once.  Disabling always succeeds.
 */
int
xtc_runtime_set_preempt_involuntary(int on)
{
	extern int __xtc_coro_preempt_effective(void);
	const char *why = NULL;
	int rc;

	if (!on) {
		xtc_atomic_store_i32(&g_involuntary_on, 0, xtc_mo_relaxed);
		return XTC_OK;
	}
	(void)__xtc_mtx_lock(&g_regions_mu);
	if (!g_regions_init) {
		g_regions_init = 1;
		if (!__xtc_coro_preempt_effective()) {
			why = "no involuntary redirect on this platform and "
			    "substrate";
			g_regions_rc = XTC_E_NOSYS;
		} else {
			g_regions_rc = preempt_regions_init(&why);
		}
		if (g_regions_rc != XTC_OK) {
			/* The default logger may not be set: say it on
			 * stderr too, once (a refused opt-in must not be
			 * silent). */
			xtc_log_write(xtc_log_default(), XTC_LOG_ERROR,
			    "xtc_runtime_set_preempt_involuntary: involuntary "
			    "preemption stays off: %s", why);
			fprintf(stderr, "XTC DIAGNOSTIC: "
			    "xtc_runtime_set_preempt_involuntary: involuntary "
			    "preemption stays off: %s\n", why);
		}
	}
	/* A static executable refused for want of a range is accepted once
	 * xtc_preempt_region_add has supplied one. */
	if (g_regions_rc != XTC_OK && g_regions_norange &&
	    xtc_atomic_load_i32(&g_nregions, xtc_mo_relaxed) > 0) {
		g_regions_rc = XTC_OK;
		g_regions_norange = 0;
	}
	rc = g_regions_rc;
	(void)__xtc_mtx_unlock(&g_regions_mu);
	if (rc != XTC_OK)
		return rc;
#if defined(__aarch64__) && defined(__linux__)
	__xtc_preempt_a64_sme =
	    (getauxval(AT_HWCAP2) & (1UL << 23)) != 0;   /* HWCAP2_SME */
#endif
	xtc_atomic_store_i32(&g_involuntary_on, 1, xtc_mo_relaxed);
	return XTC_OK;
}

/* PUBLIC: int xtc_runtime_get_preempt_involuntary __P((void)); */
int
xtc_runtime_get_preempt_involuntary(void)
{
	return xtc_atomic_load_i32(&g_involuntary_on, xtc_mo_relaxed);
}

/*
 * __xtc_preempt_involuntary_enabled: 1 if signal-context involuntary
 * yield (Phase 2) is currently enabled.  Internal: the io_uring executor path (exec.c) consults it to decide
 * whether it STILL needs the SIGVTALRM/kqueue timer alongside the
 * ring-pointer preempt source -- the ring can drive the cooperative
 * (Phase 1) yield-check with no signal, but Phase 2 involuntarily
 * redirecting a fiber that never reaches a yield-check REQUIRES the
 * signal handler, so the timer must be armed when this is on.
 */
int
__xtc_preempt_involuntary_enabled(void)
{
	return xtc_atomic_load_i32(&g_involuntary_on, xtc_mo_relaxed);
}

/* PUBLIC: uint64_t xtc_preempt_ticks __P((void)); */
/* Total timer ticks this thread has observed since arming.  The Phase 0
 * signal-that-the-seam-works metric. */
uint64_t
xtc_preempt_ticks(void)
{
	return xtc_atomic_load_u64(&g_pt.ticks, xtc_mo_relaxed);
}

/* PUBLIC: int xtc_preempt_tick_pending __P((void)); */
/* 1 if a timer tick fired and has not been consumed; clears the flag.
 * Phase 1 will call this at safe points to decide whether to yield. */
int
xtc_preempt_tick_pending(void)
{
	return xtc_atomic_exchange_i32(&g_pt.pending, 0, xtc_mo_relaxed);
}

/* ---- async-signal-unsafe-region counter (Phase 2 prerequisite) ----
 *
 * A per-thread nesting depth that is > 0 while this thread is inside an
 * async-signal-UNSAFE region -- the allocator (malloc/free) and the
 * brief internal-lock windows of the latches.  The preemption timer
 * handler (Phase 2) MUST NOT perform a signal-context involuntary yield
 * while this depth is > 0, because jumping the stack out of malloc's
 * arena lock or a latch's pthread_mutex would corrupt state; it defers
 * (leaves the tick pending) instead.  This realizes libas-safe's
 * discipline via a counter rather than rewriting the unsafe code.
 *
 * g_unsafe_depth is declared near the top of the file (the handler
 * needs it).  It is a plain volatile int (not atomic): only THIS thread
 * writes it, and the timer signal handler -- which runs ON this same
 * thread -- reads it; enter increments BEFORE the unsafe op and leave
 * decrements AFTER, so the handler seeing a transient value only ever
 * errs toward "unsafe" (defer), never toward a wrongful yield.  The
 * fault handler (proc.c) consults it too: it contains no fault raised
 * while the depth is above 0, because the unwind would leave the lock held.
 * NB: a library mutex taken without the bracket is invisible to both.
 */

/* PUBLIC: void __xtc_unsafe_enter __P((void)); */
XTC_HOT
void
__xtc_unsafe_enter(void)
{
	g_unsafe_depth++;
}

/* PUBLIC: void __xtc_unsafe_leave __P((void)); */
XTC_HOT
void
__xtc_unsafe_leave(void)
{
	if (g_unsafe_depth > 0)
		g_unsafe_depth--;
}

/* PUBLIC: int __xtc_unsafe_depth __P((void)); */
int
__xtc_unsafe_depth(void)
{
	return g_unsafe_depth;
}

/*
 * __xtc_mtx_lock / __xtc_mtx_unlock (declared in xtc_preempt.h):
 *
 * Preemption-safe raw-pthread mutex acquire.  A fiber that holds a
 * mutex must not be involuntarily preempted (M_PREEMPTION Phase 2b): a
 * loop runs many fibers on one OS thread, so a holder preempted
 * mid-hold plus another same-loop fiber blocking on the same mutex
 * deadlocks the thread.  Bracketing with __xtc_unsafe_enter/leave
 * makes the preemption timer defer to the cooperative path while the
 * lock is held.  This is the raw-pthread counterpart of the
 * __os_mutex_* brackets, for the many internal subsystems that embed a
 * bare pthread_mutex_t in their structures.  It must ONLY be used for
 * short critical sections that never yield/park while the lock is held
 * (a yield inside the bracket would strand the elevated unsafe depth on
 * a different fiber).
 */
XTC_HOT
int
__xtc_mtx_lock(pthread_mutex_t *m)
{
	int e;
	__xtc_unsafe_enter();
	e = pthread_mutex_lock(m);
	if (e != 0)
		__xtc_unsafe_leave();   /* not held; balance the enter */
	return e;
}

/*
 * __xtc_mtx_unlock: preemption-safe raw-pthread mutex release; balances
 * __xtc_mtx_lock.
 */
XTC_HOT
int
__xtc_mtx_unlock(pthread_mutex_t *m)
{
	int e = pthread_mutex_unlock(m);
	__xtc_unsafe_leave();
	return e;
}
