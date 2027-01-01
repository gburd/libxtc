/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/dump.c
 *	Runtime-state dump, panic, and a fatal-signal handler.  See
 *	src/inc/xtc_dump.h for the contract and signal-safety notes.
 *
 *	Everything here writes through a fixed stack buffer with
 *	raw writes -- no malloc, no stdio buffering -- so the dump path is
 *	usable from a crash handler and never perturbs the heap it may be
 *	trying to diagnose.
 */

#include "xtc_int.h"
#include "xtc_dump.h"
#include "xtc_inspect.h"
#include "preempt_int.h" /* __xtc_unsafe_depth */
#include "xtc_par.h"

/* par.c: the dump's allocation-free walk of the compute pools. */
void __xtc_par_walk_locked(xtc_inspect_par_fn cb, void *user);
#include "xtc_trace.h"
#include "os_backtrace.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>   /* abort */
#include <string.h>
#include <signal.h>
#include <unistd.h>   /* read/write/close + ssize_t; the MSVC build maps
                      * these to the CRT via src/inc/compat/unistd.h */

#ifndef STDERR_FILENO
#  define STDERR_FILENO 2
#endif

/* ---- raw fd writers (no stdio, no malloc) ---- */

static void
dump_write(int fd, const char *s, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, s, n);  /* XTC_BLOCKING_OK: diagnostic dump to a caller-chosen fd (stderr/file); blocking is intended and acceptable on the crash path */
		if (w <= 0)
			break;
		s += (size_t)w;
		n -= (size_t)w;
	}
}

static void
dump_str(int fd, const char *s)
{
	dump_write(fd, s, strlen(s));
}

/* snprintf into a stack buffer, then one write. */
static void
dump_fmt(int fd, const char *fmt, ...)
{
	char buf[256];
	int n;
	va_list ap;
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof buf)
		n = (int)sizeof buf - 1;
	dump_write(fd, buf, (size_t)n);
}

/* ---- label tables (match tools/gdb/xtc-gdb.py) ---- */

static const char *
run_state_name(int s)
{
	switch (s) {
	case XTC_PROC_SCHEDULED: return "scheduled";
	case XTC_PROC_RUNNING:   return "running";
	case XTC_PROC_PARKED:    return "parked";
	case XTC_PROC_DONE:      return "done";
	default:                 return "?";
	}
}

static const char *
park_name(int p)
{
	switch (p) {
	case XTC_PROC_PARK_NONE:    return "-";
	case XTC_PROC_PARK_FD:      return "fd";
	case XTC_PROC_PARK_TIMER:   return "timer";
	case XTC_PROC_PARK_MAILBOX: return "mailbox";
	default:               return "?";
	}
}

/* A3 causal-trace boundary labels (match enum xtc_causal_kind). */
static const char *
causal_kind_name(int k)
{
	switch (k) {
	case XTC_CAUSAL_PARK_MAILBOX: return "park:mailbox";
	case XTC_CAUSAL_PARK_TIMER:   return "park:timer";
	case XTC_CAUSAL_PARK_FD:      return "park:fd";
	case XTC_CAUSAL_RESUME:       return "resume";
	default:                      return "?";
	}
}

/* ---- inspect callbacks: format one line per loop / proc ---- */

static void dump_causal(int fd, xtc_pid_t pid);

static int
dump_loop_cb(const xtc_loop_info_t *li, void *user)
{
	int fd = *(int *)user;
	dump_fmt(fd,
	    "  loop %d  procs=%d alive=%d tasks_run=%llu steals=%llu\n",
	    li->loop_id, li->n_procs, li->n_alive,
	    (unsigned long long)li->tasks_run,
	    (unsigned long long)li->steals);
	return 0;
}

static int
dump_par_cb(const xtc_par_info_t *pi, void *user)
{
	static const char *const st[] = { "idle", "parked", "running" };
	int fd = *(int *)user;
	dump_fmt(fd,
	    "  par %s#%llu worker %d/%d cpu=%d %s chunks=%llu steals=%llu "
	    "parks=%llu\n",
	    pi->name, (unsigned long long)pi->pool_id, pi->worker,
	    pi->n_workers, pi->cpu,
	    pi->state >= 0 && pi->state <= 2 ? st[pi->state] : "?",
	    (unsigned long long)pi->chunks, (unsigned long long)pi->steals,
	    (unsigned long long)pi->parks);
	return 0;
}

/*
 * A proc's state line, and its name and label under it.  An mbox_cap of
 * 0 means the crash walk could not read the mailbox (a live
 * proc's cap is never 0), so its counters print as "mbox=?", and so does
 * a park whose reason only the mailbox can tell.
 */
static void
dump_proc_line(int fd, const xtc_proc_info_t *pi)
{
	int mbox = pi->mbox_cap != 0;
	const char *park = "-";

	if (pi->run_state == XTC_PROC_PARKED)
		park = !mbox && pi->park_reason == XTC_PROC_PARK_NONE ? "?" :
		    park_name(pi->park_reason);
	dump_fmt(fd, "  <%u.%u.%llu> %-9s park=%-7s ",
	    (unsigned)pi->pid.loop_id, (unsigned)pi->pid.local_id,
	    (unsigned long long)pi->pid.gen,
	    run_state_name(pi->run_state), park);
	if (mbox)
		dump_fmt(fd, "mbox=%zu/%zu peak=%zu recv=%llu drop=%llu",
		    pi->mbox_len, pi->mbox_cap, pi->mbox_peak,
		    (unsigned long long)pi->mbox_recv_total,
		    (unsigned long long)pi->mbox_drop_total);
	else
		dump_str(fd, "mbox=?");
	dump_fmt(fd, "%s%s%s\n",
	    pi->kill_pending ? " KILL" : "",
	    /* A2 mask state.  MASKED alone is a fiber inside
	     * xtc_uncancelable(); WEDGED is the one that matters -- masked
	     * with a kill already latched, i.e. it observed the kill and
	     * cannot act on it.  A supervisor seeing WEDGED should escalate,
	     * not send another kill (the second is a no-op). */
	    pi->mask_deferred ? " WEDGED(kill-deferred)" :
	        (pi->mask_depth ? " MASKED" : ""),
	    pi->alive ? "" : " DEAD");
	/* 2.2: the critical-section depth, the spawn name and the label on
	 * an indented line under it, only when one is set, so the state line
	 * (which tools parse) reads as it did. */
	if (pi->crit_depth != 0)
		dump_fmt(fd, "    crit=%u", pi->crit_depth);
	if (pi->name[0] != '\0')
		dump_fmt(fd, "    name=%s", pi->name);
	if (pi->label[0] != '\0')
		dump_fmt(fd, "    label=%s", pi->label);
	if (pi->crit_depth != 0 || pi->name[0] != '\0' || pi->label[0] != '\0')
		dump_str(fd, "\n");
}

static int
dump_proc_cb(const xtc_proc_info_t *pi, void *user)
{
	int fd = *(int *)user;

	dump_proc_line(fd, pi);

	/* A3 async causal trace: splice "how did this fiber get here" --
	 * the recent park/resume chain -- onto the state line above, when
	 * the causal trace is enabled.  When off, xtc_trace_causal_dump
	 * visits nothing (an empty ring) and this prints no extra line, so
	 * a default build's dump is byte-for-byte unchanged. */
	dump_causal(fd, pi->pid);
	return 0;
}

/* Emit one causal record onto the proc's trace line (comma-separated,
 * oldest-first).  cb state rides in a small struct so we can print the
 * "    causal: " prefix only on the first record. */
struct causal_ctx { int fd; int printed; };

static int
dump_causal_cb(const xtc_causal_rec_t *rec, void *user)
{
	struct causal_ctx *c = user;
	if (!c->printed) {
		dump_str(c->fd, "    causal: ");
		c->printed = 1;
	} else {
		dump_str(c->fd, " -> ");
	}
	dump_fmt(c->fd, "%s@%s", causal_kind_name(rec->kind),
	    rec->site != NULL ? rec->site : "?");
	return 0;
}

static void
dump_causal(int fd, xtc_pid_t pid)
{
	struct causal_ctx c;
	c.fd = fd;
	c.printed = 0;
	(void)xtc_trace_causal_dump(pid, dump_causal_cb, &c);
	if (c.printed)
		dump_str(fd, "\n");
}

/* ---- public: the dump ---- */

/* PUBLIC: void xtc_dump __P((int)); */
void
xtc_dump(int fd)
{
	void *frames[64];
	int n, nloops, nprocs;

	dump_str(fd, "=== xtc runtime dump ===\n");

	/* 1. C backtrace of the calling (faulting) thread. */
	n = __os_backtrace(frames, (int)(sizeof frames / sizeof frames[0]));
	if (n > 0) {
		dump_fmt(fd, "thread backtrace (%d frames):\n", n);
		__os_backtrace_emit(fd, frames, n);
	} else {
		dump_str(fd, "thread backtrace: unavailable "
		    "(no backtrace backend; attach a debugger to a core)\n");
	}

	/* 2. Scheduler loops. */
	dump_str(fd, "loops:\n");
	nloops = xtc_inspect_loops(dump_loop_cb, &fd);
	if (nloops <= 0)
		dump_str(fd, "  (none registered)\n");

	/* 3. Live procs with mailbox state -- the message-passing view. */
	dump_str(fd, "procs:\n");
	nprocs = xtc_inspect_procs(dump_proc_cb, &fd);
	if (nprocs <= 0)
		dump_str(fd, "  (none)\n");

	/* 4. Compute pools (xtc_par), when there are any. */
	__xtc_par_walk_locked(dump_par_cb, &fd);

	dump_str(fd, "=== end dump ===\n");
}

#if !defined(_WIN32)
/* ---- the listing of a thread that may hold the library's locks ---- */

/* proc.c: the crash dump's allocation-free walk of the loops and procs. */
int __xtc_proc_crash_walk(xtc_inspect_loop_fn loop_cb,
    xtc_inspect_proc_fn proc_cb, void *user);

/* Where the walk's proc lines go, and how many procs it showed without
 * their mailbox counters. */
struct dump_walk {
	int fd;
	int no_mbox;
};

/* A proc line without the causal trace, which locks the proc's table
 * slot again while the crash walk holds it. */
static int
dump_walk_proc_cb(const xtc_proc_info_t *pi, void *user)
{
	struct dump_walk *w = user;

	dump_proc_line(w->fd, pi);
	if (pi->mbox_cap == 0)
		w->no_mbox++;
	return 0;
}

/* The loops and the procs, with no heap allocation and no waiting on a
 * lock: what a busy lock covers is left out, and counted. */
static void
dump_walk_nowait(int fd)
{
	struct dump_walk w = { fd, 0 };
	int skipped, walked;

	/* Each walk counts the busy loops it left out (-1: the registry
	 * itself was busy); the proc walk also counts the procs it showed
	 * without their mailbox, which the callback counts too. */
	dump_str(fd, "loops:\n");
	skipped = __xtc_proc_crash_walk(dump_loop_cb, NULL, &fd);
	dump_str(fd, "procs:\n");
	/* The callback counts w.no_mbox, so read it after the walk: C does
	 * not order the read against the call in one expression. */
	if (skipped >= 0) {
		walked = __xtc_proc_crash_walk(NULL, dump_walk_proc_cb, &w);
		skipped += walked - w.no_mbox;
	}
	if (skipped != 0)
		dump_str(fd, "*** some loops were busy and are not shown, "
		    "nor are their procs ***\n");
	if (w.no_mbox > 0)
		dump_fmt(fd, "*** %d proc(s) had a busy mailbox and are shown "
		    "without its counters (mbox=?) ***\n", w.no_mbox);
}
#endif /* !_WIN32 */

/* ---- public: panic ---- */

/* PUBLIC: void xtc_panic __P((const char *, int, const char *, ...)); */
void
xtc_panic(const char *file, int line, const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);

	dump_fmt(STDERR_FILENO, "\n*** xtc panic: %s\n*** at %s:%d\n",
	    msg, file ? file : "?", line);
	xtc_dump(STDERR_FILENO);
	abort();
}

/* ---- public: fatal-signal handler ---- */

#if !defined(_WIN32)

#include <poll.h>
#include <pthread.h>
#include <time.h>

/*
 * Who is in the handler, kept with no thread-local storage: in a shared
 * build a thread-local read goes through __tls_get_addr, which can call
 * realloc (glibc resizes a thread's DTV when TLS modules were dlopen'd
 * after the thread started), and a crash with the heap lock held would
 * then hang before the banner.  A thread marks itself instead by
 * claiming a slot of `dump_slot` with a compare-and-swap and storing its
 * pthread_self() there.  Slots are never freed: every way out of the
 * handler ends the process.  `dump_owner` is the slot of the thread that
 * writes the dump, claimed with one compare-and-swap; every other thread
 * that faults meanwhile counts itself in `dump_waiters` and waits for the
 * owner's re-raise to end the process.  A second fatal signal on the
 * owner (a fault inside the dump, an abort() under it) re-raises with
 * the default action at once, and on a waiter it waits again.  A full
 * table re-raises at once: 64 threads faulting together is a process
 * that is dying already.  Lock-free atomics are async-signal-safe.
 */
#define DUMP_NSLOTS 64
#define DUMP_SLOT_FREE 0
#define DUMP_SLOT_CLAIMED 1
#define DUMP_SLOT_SET 2
static struct {
	int state;	/* DUMP_SLOT_* */
	pthread_t tid;	/* valid once DUMP_SLOT_SET */
} dump_slot[DUMP_NSLOTS];
static int dump_owner = -1;
static int dump_waiters;

/*
 * The calling thread's slot, claiming a free one if it has none, or -1
 * if the table is full.  *again is 1 if the thread had a slot already.
 * The ids are compared with memcmp, which is on POSIX's async-signal-safe
 * list where pthread_equal is not: a thread's own pthread_self() is the
 * same value every time, and two live threads' values differ.
 */
static int
dump_slot_of(int *again)
{
	pthread_t self = pthread_self();
	int i, expect;

	*again = 0;
	for (i = 0; i < DUMP_NSLOTS; i++)
		if (xtc_atomic_load_i32(&dump_slot[i].state, xtc_mo_acquire) ==
		    DUMP_SLOT_SET &&
		    memcmp(&dump_slot[i].tid, &self, sizeof self) == 0) {
			*again = 1;
			return i;
		}
	for (i = 0; i < DUMP_NSLOTS; i++) {
		expect = DUMP_SLOT_FREE;
		if (xtc_atomic_cas_i32(&dump_slot[i].state, &expect,
		    DUMP_SLOT_CLAIMED, xtc_mo_acq_rel, xtc_mo_relaxed)) {
			dump_slot[i].tid = self;
			xtc_atomic_store_i32(&dump_slot[i].state, DUMP_SLOT_SET,
			    xtc_mo_release);
			return i;
		}
	}
	return -1;
}

/* How long a waiter waits for the owner before it re-raises its own
 * signal, so a dump that hangs (a loop lock a faulted thread holds, a
 * full stderr pipe) still ends in a core. */
#define DUMP_WAIT_NS (10LL * 1000 * 1000 * 1000)

/* The monotonic clock in ns, or -1 if it cannot be read. */
static int64_t
dump_now_ns(void)
{
	struct timespec ts;

	/* Not __os_clock_mono: that one calls into the simulator, and
	 * clock_gettime is on the async-signal-safe list. */
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)   /* XTC_RAW_OK: signal handler */
		return -1;
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/*
 * A thread that faulted while another writes the dump: sleep until that
 * thread's re-raise ends the process.  poll() with no descriptors is an
 * async-signal-safe sleep that does not spin a CPU, and the deadline is
 * read from the clock so that an EINTR cannot cut the wait short or
 * stretch it.  If the deadline passes, or the clock cannot be read,
 * re-raise this thread's own signal.  `count` is 0 when the thread waits
 * again after a second signal, so it is counted once.  The caller returns
 * from the handler only if that raise did (as crash_handler always has):
 * the faulting instruction then runs again under the default action.
 */
static void
dump_wait_for_owner(int sig, int count)
{
	int64_t deadline, now;

	if (count)
		xtc_atomic_fetch_add_i32(&dump_waiters, 1, xtc_mo_relaxed);
	deadline = dump_now_ns() + DUMP_WAIT_NS;
	while ((now = dump_now_ns()) >= 0 && now < deadline)
		(void)poll(NULL, 0, 100);
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
crash_handler(int sig)
{
	void *frames[64];
	int n, waiters, me, again, owner = -1;

	/* Re-entrancy guard: a fault inside the dump must not loop. */
	me = dump_slot_of(&again);
	if (me < 0) {
		signal(sig, SIG_DFL);
		raise(sig);
		return;
	}
	if (!xtc_atomic_cas_i32(&dump_owner, &owner, me, xtc_mo_acq_rel,
	    xtc_mo_acquire)) {
		if (owner == me) {
			signal(sig, SIG_DFL);
			raise(sig);
			return;
		}
		dump_wait_for_owner(sig, !again);
		return;
	}

	/* The banner and the backtrace come first: async-signal-safe (the
	 * unwinder was loaded at install), so they are out before the
	 * listing below can block. */
	dump_fmt(STDERR_FILENO, "\n*** xtc fatal signal %d ***\n", sig);
	n = __os_backtrace(frames, (int)(sizeof frames / sizeof frames[0]));
	if (n > 0) {
		dump_fmt(STDERR_FILENO, "thread backtrace (%d frames):\n", n);
		__os_backtrace_emit(STDERR_FILENO, frames, n);
	}

	/*
	 * The full listing allocates and takes locks.  A thread that faulted
	 * inside one of the library's locks, or in the allocator through the
	 * library, may hold one of those, so it writes the listing that waits
	 * for nothing.  The library cannot tell when the application's own
	 * malloc faulted, and then the full listing blocks.  NB: blocked, it
	 * never reaches the re-raise below, so it leaves no core and the
	 * process stays until something else ends it.
	 */
	if (__xtc_unsafe_depth() > 0) {
		dump_walk_nowait(STDERR_FILENO);
	} else {
		int fd = STDERR_FILENO;
		dump_str(STDERR_FILENO, "loops:\n");
		(void)xtc_inspect_loops(dump_loop_cb, &fd);
		dump_str(STDERR_FILENO, "procs:\n");
		(void)xtc_inspect_procs(dump_proc_cb, &fd);
	}
	waiters = xtc_atomic_load_i32(&dump_waiters, xtc_mo_relaxed);
	if (waiters > 0)
		dump_fmt(STDERR_FILENO, "*** %d more thread(s) faulted while "
		    "this dump was written ***\n", waiters);

	/* Re-raise with the default disposition so a core is produced. */
	signal(sig, SIG_DFL);
	raise(sig);
}

/* proc.c: install under the fault guard when the guard owns sig. */
int __xtc_fault_sig_install(int sig, const struct sigaction *act);

/* PUBLIC: int xtc_crash_handler_install __P((void)); */
int
xtc_crash_handler_install(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL };
	struct sigaction sa;
	void *warm[4];
	size_t i;

	/*
	 * Capture once, so that the handler's capture is never the first in
	 * the process.  glibc's backtrace() loads libgcc_s with dlopen on
	 * its first call, and dlopen allocates: a handler that made that
	 * call on a thread holding the allocator's lock (a fault inside
	 * malloc, an abort from one of free's checks) waited for the lock
	 * for good and wrote no frame.
	 */
	(void)__os_backtrace(warm, (int)(sizeof warm / sizeof warm[0]));

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = crash_handler;
	sigemptyset(&sa.sa_mask);
	/* SA_NODEFER so a fault inside the handler hits the re-entrancy
	 * guard rather than being silently blocked. */
	sa.sa_flags = SA_NODEFER | SA_ONSTACK;
	/* Through the fault guard: for a signal the guard owns, the crash
	 * handler becomes what an uncontained fault escalates to, and the
	 * guard keeps containing proc faults, whichever was installed first
	 * and however often either is called. */
	for (i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		(void)__xtc_fault_sig_install(sigs[i], &sa);
	return XTC_OK;
}

#else /* _WIN32: no POSIX signals -- SEH would be the path, future work */

int
xtc_crash_handler_install(void)
{
	return XTC_E_NOSYS;
}

#endif
