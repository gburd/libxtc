/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m12/test_dump.c -- xtc_dump runtime-state dump, XTC_ASSERT_F,
 * and the xtc_panic / XTC_PANIC abort-with-dump path.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_blocking.h"
#include "xtc_exec.h"
#include "xtc_lockmgr.h"
#include "xtc_loop.h"
#include "xtc_par.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"   /* xtc_runtime_get_stack_size */
#include "xtc_dump.h"
#include "os_alloc.h"      /* __os_alloc_set_hook: an allocator that faults */

/* ---------- /dump/basic: dump shows loops, procs, mailbox ---------- */

static xtc_pid_t g_sleeper;

static void
dump_sleeper(void *a)
{
	(void)a;
	(void)xtc_proc_sleep(300LL * 1000 * 1000);   /* park ~300ms */
}

static void
dump_driver(void *a)
{
	int fd = *(int *)a;
	const char *m = "x";

	/* Queue two messages at the parked sleeper so the dump shows a
	 * non-zero mailbox depth. */
	xtc_send(g_sleeper, m, 2);
	xtc_send(g_sleeper, m, 2);
	(void)xtc_proc_sleep(2LL * 1000 * 1000);     /* let sends land */

	xtc_dump(fd);
}

static MunitResult
test_dump_basic(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t o = XTC_PROC_OPTS_INIT;
	xtc_pid_t dpid;
	char tmpl[] = "/tmp/xtc_dump_XXXXXX";
	int fd, n;
	char buf[8192];
	(void)p; (void)d;

	fd = mkstemp(tmpl);
	munit_assert_int(fd, >=, 0);

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, dump_sleeper, NULL, &o,
	    &g_sleeper), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, dump_driver, &fd, &o, &dpid),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(lseek(fd, 0, SEEK_SET), ==, 0);
	n = (int)read(fd, buf, sizeof buf - 1);
	munit_assert_int(n, >, 0);
	buf[n] = '\0';
	close(fd);
	unlink(tmpl);

	/* Structure: header, loops section, procs section, footer. */
	munit_assert_not_null(strstr(buf, "=== xtc runtime dump ==="));
	munit_assert_not_null(strstr(buf, "loops:"));
	munit_assert_not_null(strstr(buf, "procs:"));
	munit_assert_not_null(strstr(buf, "=== end dump ==="));
	/* A proc line uses the <loop.local.gen> pid form + mbox= field. */
	munit_assert_not_null(strstr(buf, "mbox="));
	munit_assert_not_null(strstr(buf, "park="));
	/* The parked sleeper should show its two queued messages. */
	munit_assert_not_null(strstr(buf, "mbox=2/"));
	/* Backtrace line present (frames where supported, else the note). */
	munit_assert_not_null(strstr(buf, "backtrace"));
	return MUNIT_OK;
}

/* ---------- /assert/pass: a true assertion is a no-op ---------- */

static MunitResult
test_assert_pass(const MunitParameter p[], void *d)
{
	int x = 5;
	(void)p; (void)d;
	XTC_ASSERT(x == 5);
	XTC_ASSERT_F(x > 0, "x must be positive, got %d", x);
	munit_assert_int(x, ==, 5);
	return MUNIT_OK;
}

/* ---------- /crash_handler: install is idempotent, returns XTC_OK ---- */
static MunitResult
test_crash_handler(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* Installs SIGSEGV/SIGABRT/etc fault handlers; idempotent. */
	munit_assert_int(xtc_crash_handler_install(), ==, XTC_OK);
	munit_assert_int(xtc_crash_handler_install(), ==, XTC_OK);
	return MUNIT_OK;
}

/* ---------- /panic/aborts: XTC_PANIC dumps + aborts (forked) ---------- */

static MunitResult
test_panic_aborts(const MunitParameter p[], void *d)
{
	int pipefd[2];
	pid_t pid;
	int status;
	char buf[8192];
	ssize_t n;
	(void)p; (void)d;

	munit_assert_int(pipe(pipefd), ==, 0);

	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		/* Child: capture stderr, panic.  Should not return. */
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		XTC_PANIC("boom %d", 42);
		_exit(99);   /* unreachable */
	}

	/* Parent: drain the child's stderr to EOF, then reap.  Reading to
	 * EOF (rather than a single read) avoids killing the child with
	 * SIGPIPE if it is still writing the dump when we would otherwise
	 * close the pipe -- we must observe its abort(), not a broken pipe. */
	close(pipefd[1]);
	{
		size_t off = 0;
		for (;;) {
			ssize_t r = read(pipefd[0], buf + off,
			    sizeof buf - 1 - off);
			if (r <= 0)
				break;
			off += (size_t)r;
			if (off >= sizeof buf - 1)
				break;
		}
		n = (ssize_t)off;
	}
	close(pipefd[0]);
	munit_assert_int((int)n, >, 0);
	buf[n] = '\0';
	munit_assert_int(waitpid(pid, &status, 0), ==, pid);

	/* Child died via abort() (SIGABRT). */
	munit_assert_true(WIFSIGNALED(status));
	munit_assert_int(WTERMSIG(status), ==, SIGABRT);

	/* The panic banner carried the formatted message, and the dump ran. */
	munit_assert_not_null(strstr(buf, "xtc panic: boom 42"));
	munit_assert_not_null(strstr(buf, "=== xtc runtime dump ==="));
	return MUNIT_OK;
}

/* ---------- fault guard + crash handler compose ----------
 *
 * Each case runs in a forked child (it ends in a fatal signal) and
 * returns the child's stderr and wait status.  Through 2.2 the two
 * installers overwrote each other's handlers: with the crash handler
 * installed last a proc fault was not contained, and with the guard
 * last a fault off any proc died with no dump. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define DUMP_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define DUMP_SANITIZER 1
#endif
#endif

static void
gc_fault(void)
{
	volatile uintptr_t addr = 0x10;
	*(volatile int *)addr = 1;
}

static void *
gc_thread_fault(void *arg)
{
	(void)arg;
	gc_fault();
	return NULL;
}

static int gc_down;

static void
gc_victim(void *arg)
{
	(void)arg;
	gc_fault();
}

static void
gc_watcher(void *arg)
{
	xtc_pid_t v;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;
	if (xtc_proc_spawn_monitor(arg, gc_victim, NULL, NULL, &v, &ref) !=
	    XTC_OK)
		return;
	if (xtc_recv(&m, &n, 5LL * 1000 * 1000 * 1000) == XTC_OK) {
		gc_down = 1;
		xtc_free(m);
	}
}

/*
 * A stack overflow after a contained fault.  The first fault is
 * contained on the proc's own frame.  The proc arms the frame again, so
 * that what refuses the second fault is that it is an overflow, and
 * recurses off the end of its stack.  The frames are smaller than a
 * page, so the fault is on the guard page.  It cannot be contained, and
 * its dump is written on the thread's alternate signal stack, the
 * fiber's own being used up.
 */
static int gc_recovered;
static volatile int gc_sink;
static void (*volatile gc_recurse_fn)(int);

/* Through a volatile pointer, and with a use after the call, so that it
 * is neither inlined nor made a loop. */
static void
gc_recurse(int depth)
{
	volatile char pad[512];

	pad[0] = (char)depth;
	gc_recurse_fn(depth + 1);
	gc_sink = pad[0];
}

static void
gc_fault_then_overflow(void *arg)
{
	(void)arg;
	if (xtc_proc_recovery_arm() != 0)
		gc_recovered = 1;
	if (!gc_recovered)
		gc_fault();
	if (xtc_proc_recovery_arm() != 0)
		_exit(93);   /* the overflow was contained: wrong */
	gc_recurse_fn = gc_recurse;
	gc_recurse(0);
	_exit(94);   /* unreached: the guard page faults first */
}

/*
 * Faults on an executor's loop thread, which the program did nothing to
 * prepare: only the crash handler is installed, by the main thread.
 * gc_exec_overflow uses up a proc's stack, which takes an alternate signal
 * stack on that thread to report; the other two fault with no fiber ever
 * having run there.
 */
static void
gc_overflow(void *arg)
{
	(void)arg;
	gc_recurse_fn = gc_recurse;
	gc_recurse(0);
}

static int gc_task_fault(xtc_task_t *, void *);

static void
gc_timer_fault(void *arg)
{
	(void)arg;
	gc_fault();
}

static void
gc_on_exec(int how)
{
	xtc_exec_t *e = NULL;
	xtc_loop_t *l;
	int rc;

	(void)xtc_crash_handler_install();
	if (xtc_exec_create(&(xtc_exec_opts_t){
	        .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &e) != XTC_OK)
		_exit(97);
	l = xtc_exec_loop(e, 1);
	if (how == 0)
		rc = xtc_proc_spawn(l, gc_overflow, NULL, NULL, NULL);
	else if (how == 1)
		rc = xtc_task_spawn(l, gc_task_fault, NULL, NULL);
	else
		rc = xtc_timer_set(l, 1000000, gc_timer_fault, NULL, NULL);
	if (rc != XTC_OK)
		_exit(97);
	(void)xtc_exec_run(e);
	_exit(95);   /* unreached */
}

/* The same overflow on a loop that a thread of the program's runs. */
static void *
gc_loop_thread(void *arg)
{
	(void)xtc_loop_run(arg);
	return NULL;
}

/*
 * An overflow by one array larger than the stack, whose low end is the only
 * part used: the fault is near the far end of the guard, and is an overflow
 * there as much as on the guard's first page.
 */
static void
gc_big_array(void *arg)
{
	size_t n = xtc_runtime_get_stack_size() + 60 * 1024;

	(void)arg;
	if (xtc_proc_recovery_arm() != 0)
		_exit(93);   /* contained: wrong */
	{
		volatile char big[n];
		big[0] = 1;
		(void)big[0];
	}
	_exit(94);   /* no fault at all: it wrote past the guard */
}

/*
 * A fault taken with a stack pointer that points nowhere, in a proc that
 * armed a frame.  It is contained like any other: the recovery never
 * runs at the faulting stack pointer.
 */
static void
gc_wild_sp(void *arg)
{
	(void)arg;
	if (xtc_proc_recovery_arm() != 0)
		_exit(42);   /* contained: the recovery path ran */
#if defined(__aarch64__)
	__asm__ volatile("mov x9, #0x1000\n\tmov sp, x9\n\tstr xzr, [sp]\n");
#elif defined(__x86_64__)
	__asm__ volatile("movq $0x1000, %rsp\n\tmovq $0, (%rsp)\n");
#endif
	_exit(94);   /* unreached where the store above exists */
}

/*
 * A frame armed with almost no stack under it.  gc_low_arm recurses
 * until less than gc_low_want bytes of the fiber's stack are left, arms
 * there, and faults.  The recovery path makes no call down there: it
 * sets a flag and returns to a frame that has stack to call from.  (A
 * call with so little left can overflow by itself: the first call of a
 * libc function goes through the dynamic linker's resolver.)
 */
static size_t gc_low_want;
static char *gc_low_end;      /* about the low end of the fiber's stack */
static void (*volatile gc_low_fn)(void);
static volatile int gc_low_contained;

static void
gc_low_arm(void)
{
	volatile char pad[256];
	char here;

	pad[0] = 1;
	if ((size_t)(&here - gc_low_end) > gc_low_want) {
		gc_low_fn();
		gc_sink = pad[0];
		return;
	}
	if (xtc_proc_recovery_arm() != 0) {
		gc_low_contained = 1;
		return;
	}
	gc_fault();
	gc_sink = pad[0];
}

static void
gc_low_stack(void *arg)
{
	char here;

	(void)arg;
	gc_low_end = &here - xtc_runtime_get_stack_size() + 1024;
	gc_low_fn = gc_low_arm;
	gc_low_arm();
	_exit(gc_low_contained ? 42 : 94);
}

/*
 * A second fault in the recovery path of the first.  The frame fires
 * once: the second fault is not contained, whatever armed the frame.
 */
static void
gc_fault_in_recovery(void *arg)
{
	(void)arg;
	if (xtc_proc_recovery_arm() != 0) {
		if (gc_recovered++ > 0)
			_exit(93);   /* the frame fired twice: wrong */
		gc_fault();
		_exit(94);   /* unreached */
	}
	gc_fault();
}

static void
gc_neighbour(void *arg)
{
	(void)arg;
}

/* One loop with fn on a proc, under the guard and the crash handler. */
static void
gc_one_proc(void (*fn)(void *))
{
	xtc_loop_t *loop = NULL;

	(void)xtc_fault_guard_install();
	(void)xtc_crash_handler_install();
	if (xtc_loop_create(&loop) != XTC_OK)
		_exit(97);
	/* The second proc's stack is mapped next to fn's: see gc_big_array. */
	if (xtc_proc_spawn(loop, fn, NULL, NULL, NULL) != XTC_OK ||
	    xtc_proc_spawn(loop, gc_neighbour, NULL, NULL, NULL) != XTC_OK)
		_exit(97);
	(void)xtc_loop_run(loop);
	_exit(95);   /* unreached: every body exits or dies */
}

/* A fault in a plain task on a loop: a loop thread, but no fiber and no
 * proc, so nothing to contain it. */
static int
gc_task_fault(xtc_task_t *t, void *user)
{
	(void)t;
	(void)user;
	gc_fault();
	return XTC_TASK_DONE;
}

static void
gc_app_handler(int sig)
{
	static const char msg[] = "app handler ran\n";
	ssize_t w = write(STDERR_FILENO, msg, sizeof msg - 1);
	(void)w;
	(void)sig;
}

/*
 * The compute pools.  libxtc creates every thread with all signals
 * blocked, and a blocked synchronous fault is force-delivered with the
 * DEFAULT action, so through 2.5 a fault in a caller's xtc_par or
 * xtc_blocking fn killed the process with no dump at all (davros, report
 * 34): most of a davros forward pass's kernel work runs on those
 * threads.  Both bodies below must reach the crash handler.
 */
static void
gc_par_fn(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)start;
	(void)end;
	if (worker == 1)
		gc_fault();
	else
		(void)usleep(200000);
}

/*
 * Every worker of the pool faults at once, which is what a bad index in
 * a data-parallel kernel does (davros, report 37).  Each worker checks
 * in and spins until all have, so the faults land within microseconds
 * of each other, as they do in a real kernel; then the first one claims
 * the dump and the rest arrive while it writes.
 */
#define GC_ALL_WORKERS 8

static int gc_all_in;

static void
gc_par_all_fn(void *arg, int worker, int start, int end)
{
	(void)arg;
	(void)worker;
	(void)start;
	(void)end;
	xtc_atomic_fetch_add_i32(&gc_all_in, 1, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&gc_all_in, xtc_mo_seq_cst) <
	    GC_ALL_WORKERS)
		;
	gc_fault();
}

static void
gc_par_all(void)
{
	xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
	xtc_par_t *par;

	o.n_workers = GC_ALL_WORKERS;
	o.spin_ns = 0;
	o.name = "gcall";
	if (xtc_par_create(&o, &par) != XTC_OK)
		_exit(97);
	(void)xtc_par_run(par, gc_par_all_fn, NULL, GC_ALL_WORKERS, 1);
	_exit(95);   /* unreached: the fault kills the process */
}

/*
 * Make the dump's first write block for good: point stderr at a fresh
 * pipe that nobody reads, and fill it before the fault.  (Not the
 * harness's pipe: gc_run's parent drains that one.)  The thread that
 * owns the dump then never finishes it, so how the process ends shows
 * what the OTHER faulting threads do.
 */
static void
gc_fill_stderr(void)
{
	static const char junk[512] = { 0 };
	int q[2], fl;

	if (pipe(q) != 0 || dup2(q[1], STDERR_FILENO) < 0)
		_exit(97);
	fl = fcntl(STDERR_FILENO, F_GETFL);
	(void)fcntl(STDERR_FILENO, F_SETFL, fl | O_NONBLOCK);
	while (write(STDERR_FILENO, junk, sizeof junk) > 0)
		;
	(void)fcntl(STDERR_FILENO, F_SETFL, fl);
}

static void *
gc_abort_later(void *arg)
{
	(void)usleep(300000);
	(void)pthread_kill(*(pthread_t *)arg, SIGABRT);
	return NULL;
}

static int
gc_blk_fn(void *arg)
{
	(void)arg;
	gc_fault();
	return 0;
}

/*
 * The lock manager's deadlock detector.  In the DEFAULT detect mode the
 * detector thread is itself the caller of xtc_lockmgr_check_deadlocks,
 * so a consumer's victim_pick_fn runs THERE and not on any thread the
 * consumer made -- and through 2.5 that thread had every signal blocked
 * too (rv-fix, p172 round 2).  gc_pick faults on the detector thread;
 * gc_deadlock builds the three-way cycle that calls it.
 */
static int
gc_pick(const uint64_t *cand, int n, void *user)
{
	(void)cand;
	(void)user;
	gc_fault();
	return n > 0 ? 0 : -1;
}

/* An allocator behind one lock, as an embedder's arena is, whose free
 * faults while it holds that lock. */
static pthread_mutex_t gc_heap_lock = PTHREAD_MUTEX_INITIALIZER;
static struct __os_alloc_hook gc_heap;

static void *
gc_heap_malloc(size_t n)
{
	void *m;

	(void)pthread_mutex_lock(&gc_heap_lock);
	m = gc_heap.malloc(n);
	(void)pthread_mutex_unlock(&gc_heap_lock);
	return m;
}

static void *
gc_heap_realloc(void *o, size_t n)
{
	void *m;

	(void)pthread_mutex_lock(&gc_heap_lock);
	m = gc_heap.realloc(o, n);
	(void)pthread_mutex_unlock(&gc_heap_lock);
	return m;
}

static void
gc_heap_free(void *m)
{
	(void)m;
	(void)pthread_mutex_lock(&gc_heap_lock);
	gc_fault();
}

static void
gc_fault_in_free(void *arg)
{
	struct __os_alloc_hook h;
	void *m = xtc_malloc(64);

	(void)arg;
	(void)__os_alloc_get_hook(&gc_heap);
	h = gc_heap;
	h.malloc = gc_heap_malloc;
	h.realloc = gc_heap_realloc;
	h.free = gc_heap_free;
	(void)__os_alloc_set_hook(&h);
	xtc_free(m);
	_exit(99);   /* unreached */
}

static xtc_lockmgr_t *gc_mgr;
static xtc_locker_t   gc_locker[3];

static void *
gc_lock_waiter(void *vp)
{
	static const char *want[3] = { "b", "c", "a" };
	int i = *(int *)vp;

	(void)xtc_lock_get(gc_mgr, gc_locker[i], want[i], 1, XTC_LOCK_X, -1);
	return NULL;
}

static void
gc_deadlock(void)
{
	static const char *hold[3] = { "a", "b", "c" };
	static int idx[3] = { 0, 1, 2 };
	xtc_lockmgr_opts_t o = XTC_LOCKMGR_OPTS_INIT;
	pthread_t th[3];
	int i;

	/* The defaults, with only the picker and the period changed. */
	o.victim = XTC_LOCK_VICTIM_CUSTOM;
	o.victim_pick_fn = gc_pick;
	o.detect_interval_ns = 20LL * 1000 * 1000;
	if (xtc_lockmgr_create(&o, &gc_mgr) != XTC_OK)
		_exit(97);
	for (i = 0; i < 3; i++) {
		if (xtc_lockmgr_id(gc_mgr, &gc_locker[i]) != XTC_OK)
			_exit(97);
		if (xtc_lock_get(gc_mgr, gc_locker[i], hold[i], 1, XTC_LOCK_X,
		        0) != XTC_OK)
			_exit(97);
	}
	for (i = 0; i < 3; i++)
		(void)pthread_create(&th[i], NULL, gc_lock_waiter, &idx[i]);
	(void)usleep(3000000);   /* the fault kills the process first */
}

/* Child bodies, chosen by `which`. */
static void
gc_child(int which)
{
	xtc_loop_t *loop = NULL;
	pthread_t t;

	switch (which) {
	case 0:
		/* davros's order, with a second app's install repeated: the
		 * crash handler again after the guard must not take SIGSEGV
		 * back. */
		(void)xtc_crash_handler_install();
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		if (xtc_loop_create(&loop) != XTC_OK)
			_exit(97);
		if (xtc_proc_spawn(loop, gc_watcher, loop, NULL, NULL) != XTC_OK)
			_exit(97);
		(void)xtc_loop_run(loop);
		_exit(gc_down ? 0 : 98);
		break;
	case 1:
		/* Guard first, crash handler second: a fault on a plain
		 * thread is not containable and must still dump. */
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		break;
	default:
		/* An application handler the guard displaces still runs. */
		(void)signal(SIGSEGV, gc_app_handler);
		(void)xtc_fault_guard_install();
		break;
	case 3: {
		/* A fault in an xtc_par fn, on a pool thread. */
		xtc_par_opts_t o = XTC_PAR_OPTS_INIT;
		xtc_par_t *par;

		(void)xtc_crash_handler_install();
		o.n_workers = 2;
		o.spin_ns = 0;
		o.name = "gcpar";
		if (xtc_par_create(&o, &par) != XTC_OK)
			_exit(97);
		(void)xtc_par_run(par, gc_par_fn, NULL, 2, 1);
		_exit(95);   /* unreached: the fault kills the process */
	}
	case 4:
		/* A fault in an xtc_blocking fn, on a pool thread. */
		(void)xtc_crash_handler_install();
		(void)xtc_blocking_run_off_loop(gc_blk_fn, NULL, NULL);
		_exit(95);   /* unreached */
	case 5:
		/* A fault in a victim_pick_fn, on the detector thread. */
		(void)xtc_crash_handler_install();
		gc_deadlock();
		_exit(95);   /* unreached */
	case 6:
		/* Every xtc_par worker faults at once. */
		(void)xtc_crash_handler_install();
		gc_par_all();
		break;
	case 7:
		/* The same, reaching the crash handler through the fault
		 * guard's escalation. */
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		gc_par_all();
		break;
	case 8:
		/* Every worker faults and the dump cannot be written: the
		 * waiters' bound must end the process. */
		(void)xtc_crash_handler_install();
		gc_fill_stderr();
		gc_par_all();
		break;
	case 10:
		/* A contained fault, then a stack overflow in the same
		 * proc: the second must dump and end the process. */
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		if (xtc_loop_create(&loop) != XTC_OK)
			_exit(97);
		if (xtc_proc_spawn(loop, gc_fault_then_overflow, NULL, NULL,
		        NULL) != XTC_OK)
			_exit(97);
		(void)xtc_loop_run(loop);
		_exit(95);   /* unreached */
	case 11:
		/* A fault on a loop thread that is not on a fiber. */
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		if (xtc_loop_create(&loop) != XTC_OK)
			_exit(97);
		if (xtc_task_spawn(loop, gc_task_fault, NULL, NULL) != XTC_OK)
			_exit(97);
		(void)xtc_loop_run(loop);
		_exit(95);   /* unreached */
	case 12:
		/* A fault with a wild stack pointer is contained. */
		gc_one_proc(gc_wild_sp);
		break;
	case 13:
		/* A frame armed with 6000 bytes of stack left is honoured. */
		gc_low_want = 6000;
		gc_one_proc(gc_low_stack);
		break;
	case 14:
		/* The same with 1500 bytes left. */
		gc_low_want = 1500;
		gc_one_proc(gc_low_stack);
		break;
	case 15:
		/* A fault in the recovery path of another is not contained. */
		gc_one_proc(gc_fault_in_recovery);
		break;
	case 16:
		/* A fault in a proc with the allocator's lock held, which the
		 * guard does not contain: the dump must not wait for it. */
		gc_one_proc(gc_fault_in_free);
		break;
	case 17:
		/* A stack overflow in one step, deep into the guard. */
		gc_one_proc(gc_big_array);
		break;
	case 18:
	case 19:
	case 20:
		gc_on_exec(which - 18);
		break;
	case 21:
		(void)xtc_crash_handler_install();
		if (xtc_loop_create(&loop) != XTC_OK ||
		    xtc_proc_spawn(loop, gc_overflow, NULL, NULL, NULL) !=
		        XTC_OK ||
		    pthread_create(&t, NULL, gc_loop_thread, loop) != 0)
			_exit(97);
		(void)pthread_join(t, NULL);
		_exit(95);   /* unreached */
	case 9: {
		/* One thread faults, its dump blocks, and then it gets a
		 * SIGABRT: a signal on the thread that owns the dump must end
		 * the process at once, not wait for its own dump. */
		pthread_t self = pthread_self();

		(void)xtc_crash_handler_install();
		gc_fill_stderr();
		(void)pthread_create(&t, NULL, gc_abort_later, &self);
		gc_fault();
		_exit(95);   /* unreached */
	}
	}
	(void)pthread_create(&t, NULL, gc_thread_fault, NULL);
	(void)pthread_join(t, NULL);
	_exit(96);
}

static int
gc_run(int which, char *buf, size_t cap)
{
	int pipefd[2], status = 0;
	size_t off = 0;
	ssize_t r;
	pid_t pid;

	munit_assert_int(pipe(pipefd), ==, 0);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		/* Every child dies by a signal: no core files.  And none may
		 * hang the suite: SIGALRM ends one that would. */
		struct rlimit nocore = { 0, 0 };
		(void)setrlimit(RLIMIT_CORE, &nocore);
		(void)alarm(60);
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		gc_child(which);
	}
	close(pipefd[1]);
	while ((r = read(pipefd[0], buf + off, cap - 1 - off)) > 0 &&
	    off + (size_t)r < cap - 1)
		off += (size_t)r;
	if (r > 0)
		off += (size_t)r;
	buf[off] = '\0';
	close(pipefd[0]);
	munit_assert_int(waitpid(pid, &status, 0), ==, pid);
	return status;
}

static MunitResult
test_guard_and_crash_handler(const MunitParameter p[], void *d)
{
	char buf[16384];
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	st = gc_run(0, buf, sizeof buf);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0); /* contained, DOWN seen */

	st = gc_run(1, buf, sizeof buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal 11 ***"));

	st = gc_run(2, buf, sizeof buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "app handler ran"));
	return MUNIT_OK;
#endif
}

/*
 * What the fault guard cannot contain still dumps after it has contained
 * something.  A contained fault leaves its signal handler without
 * returning from it on most platforms, and on macOS a jump that restores
 * no signal mask leaves the kernel treating the thread as still on its
 * alternate signal stack: the next handler then runs on the faulting
 * stack, and for a stack overflow that stack is gone, so the process
 * dies of a second fault with no dump (measured: SIGILL, nothing
 * written).  macOS therefore returns from the handler and resumes the
 * fiber in a landing.  The second child is a fault on a loop thread that
 * is not on a fiber at all: nothing contains it, and it must dump.
 */
static MunitResult
test_uncontained_after_contained(const MunitParameter p[], void *d)
{
	char buf[16384];
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	(void)buf;
	(void)st;
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	st = gc_run(10, buf, sizeof buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));

	st = gc_run(17, buf, sizeof buf);
	munit_logf(MUNIT_LOG_INFO, "one-step overflow: status %#x", st);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));

	st = gc_run(11, buf, sizeof buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));
	return MUNIT_OK;
#endif
}

/*
 * Where a contained fault is recovered, and when it is not.
 *
 * A fault taken with a wild stack pointer is contained: nothing of the
 * recovery may run at the stack pointer the fault had.  On macOS the
 * fiber resumes in a landing below the frame that armed recovery, never
 * at the faulting stack pointer.
 *
 * A frame armed with 6000 bytes of stack under it is honoured.  One
 * armed with 1500 is honoured too, except on macOS, where the landing
 * wants 4 KiB under the frame and refuses: there the fault ends the
 * process, with a dump.
 *
 * A fault in the recovery path of another one is never contained: the
 * frame fires once.
 */
static MunitResult
test_contained_fault_landing(const MunitParameter p[], void *d)
{
	char buf[16384];
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	(void)buf;
	(void)st;
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
#if defined(__aarch64__) || defined(__x86_64__)
	st = gc_run(12, buf, sizeof buf);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 42);
#endif

	st = gc_run(13, buf, sizeof buf);
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 42);

	st = gc_run(14, buf, sizeof buf);
#if defined(__APPLE__)
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));
#else
	munit_assert_true(WIFEXITED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 42);
#endif

	st = gc_run(15, buf, sizeof buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_true(WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));
	return MUNIT_OK;
#endif
}

/*
 * A fault on a compute-pool thread reaches the crash handler too.  Its
 * own case, because it is about the POOL THREADS' signal mask rather
 * than about which installer ran last.  The third child covers the lock
 * manager's detector thread, which runs the consumer's victim_pick_fn.
 */
static MunitResult
test_pool_thread_crash_handler(const MunitParameter p[], void *d)
{
	char buf[16384];
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	st = gc_run(3, buf, sizeof buf);          /* xtc_par worker */
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal 11 ***"));

	st = gc_run(4, buf, sizeof buf);          /* blocking-pool worker */
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal 11 ***"));

	st = gc_run(5, buf, sizeof buf);          /* lockmgr detector */
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal 11 ***"));
	return MUNIT_OK;
#endif
}

/*
 * A crash on a loop thread is dumped, whatever crashed there.  Through
 * 2026.12.31 an executor's thread had every signal blocked until a fiber
 * first ran on it, and no alternate signal stack at all, so a fault in a
 * task or a timer callback, and any stack overflow, ended the process with
 * nothing on standard error.
 */
static MunitResult
test_loop_thread_crash(const MunitParameter p[], void *d)
{
	char buf[16384];
	int which, st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	(void)buf;
	(void)which;
	(void)st;
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	for (which = 18; which <= 21; which++) {
		st = gc_run(which, buf, sizeof buf);
		munit_logf(MUNIT_LOG_INFO, "case %d: status %#x", which, st);
		munit_assert_true(WIFSIGNALED(st));
		munit_assert_true(WTERMSIG(st) == SIGSEGV ||
		    WTERMSIG(st) == SIGBUS);
		munit_assert_not_null(strstr(buf, "*** xtc fatal signal "));
	}
	return MUNIT_OK;
#endif
}

/* How many times `needle` occurs in `hay`. */
static int
gc_count(const char *hay, const char *needle)
{
	int n = 0;

	while ((hay = strstr(hay, needle)) != NULL) {
		n++;
		hay += strlen(needle);
	}
	return n;
}

static int64_t
gc_now_ms(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * When several threads fault at once, the first writes the whole dump
 * and the others wait for it.  Through 2.6 the guard against a fault
 * inside the dump was one process-wide flag, so the second faulting
 * thread re-raised with the default action while the first was still
 * in its backtrace, and the dump stopped after its banner (davros,
 * report 37).  Twenty runs each, without and with the fault guard (its
 * escalation had the same process-wide flag).
 */
static MunitResult
test_concurrent_faults(const MunitParameter p[], void *d)
{
	static char buf[65536];
	int st, run, which, counted = 0, gc_have_backtrace;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	/* Expect the frames only where a backend is compiled in: one fault
	 * on one thread (case 1) prints them when it is. */
	(void)gc_run(1, buf, sizeof buf);
	gc_have_backtrace = strstr(buf, "thread backtrace (") != NULL;
	for (which = 6; which <= 7; which++) {
		for (run = 0; run < 20; run++) {
			st = gc_run(which, buf, sizeof buf);
			if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV ||
			    gc_count(buf, "*** xtc fatal signal") != 1 ||
			    (gc_have_backtrace &&
			    strstr(buf, "thread backtrace (") == NULL) ||
			    strstr(buf, "procs:") == NULL)
				munit_errorf("case %d run %d: status %#x, dump:\n%s",
				    which, run, st, buf);
			if (strstr(buf, "more thread(s) faulted") != NULL)
				counted++;
		}
	}
	/* The rendezvous makes the faults overlap the dump, so the line
	 * naming the waiters shows up in some of the 40.  On one CPU the
	 * owner writes the whole dump before another thread runs. */
	if (xtc_ncpus() >= 2)
		munit_assert_int(counted, >, 0);
	else
		munit_logf(MUNIT_LOG_INFO, "1 CPU: %d of 40 runs counted "
		    "waiters (not asserted)", counted);
	return MUNIT_OK;
#endif
}

/*
 * The waiting is bounded.  A dump that cannot finish (a lock a faulted
 * thread holds, or here a stderr nobody reads) still ends in a core:
 * the waiters give up after 10 s and re-raise.  And a second fatal
 * signal on the thread that owns the dump ends the process at once, as
 * before: a thread never waits for its own dump.
 */
static MunitResult
test_stalled_dump(const MunitParameter p[], void *d)
{
	static char buf[16384];
	int64_t t0, ms;
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	t0 = gc_now_ms();
	st = gc_run(8, buf, sizeof buf);
	ms = gc_now_ms() - t0;
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_int64(ms, >=, 9000);
	munit_assert_int64(ms, <, 50000);

	t0 = gc_now_ms();
	st = gc_run(9, buf, sizeof buf);
	ms = gc_now_ms() - t0;
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGABRT);
	munit_assert_int64(ms, <, 5000);
	return MUNIT_OK;
#endif
}

/*
 * A crash with the allocator's lock held still prints its frames.
 * glibc's backtrace() loads libgcc_s with dlopen the first time a
 * process calls it, and dlopen allocates.  When that first call was the
 * crash handler's, on a thread that held the allocator's lock, the
 * handler waited for the lock for good and the dump ended at its
 * banner.  xtc_crash_handler_install now captures once itself, so the
 * handler's capture is never the first.
 *
 * The child has glibc abort with the lock held: free() takes the
 * arena's lock (once the process has a second thread) before it checks
 * a large chunk, and a chunk freed twice fails that check.  The dump
 * then goes on to its loop listing, which allocates and so never ends
 * here: the parent reads as far as the "loops:" line and kills the
 * child.  An allocator that lets the second free pass leaves the plain
 * abort(), whose dump must have its frames too.
 */
#if defined(__GLIBC__) && !defined(DUMP_SANITIZER)
static void *
al_park(void *arg)
{
	(void)arg;
	for (;;)
		(void)pause();
	return NULL;
}

static void
al_child(void)
{
	void *volatile chunk, *volatile next;
	pthread_t t;

	(void)xtc_crash_handler_install();
	(void)pthread_create(&t, NULL, al_park, NULL);
	chunk = malloc(4000);
	next = malloc(4000);   /* keeps `chunk` off the top of the heap */
	free(chunk);
	free(chunk);
	(void)next;
	abort();
}

static void
al_check(void)
{
	static char buf[16384];
	struct pollfd pfd;
	const char *bt, *loops = NULL, *s;
	int pipefd[2], status = 0, want = 0, got = 0;
	int64_t deadline, left;
	size_t off = 0;
	ssize_t r;
	pid_t pid;

	munit_assert_int(pipe(pipefd), ==, 0);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		struct rlimit nocore = { 0, 0 };
		(void)setrlimit(RLIMIT_CORE, &nocore);
		(void)alarm(60);
		close(pipefd[0]);
		dup2(pipefd[1], STDERR_FILENO);
		al_child();
	}
	close(pipefd[1]);
	buf[0] = '\0';
	pfd.fd = pipefd[0];
	pfd.events = POLLIN;
	deadline = gc_now_ms() + 10000;
	while ((loops = strstr(buf, "\nloops:")) == NULL &&
	    off < sizeof buf - 1 && (left = deadline - gc_now_ms()) > 0 &&
	    poll(&pfd, 1, (int)left) > 0 &&
	    (r = read(pipefd[0], buf + off, sizeof buf - 1 - off)) > 0) {
		off += (size_t)r;
		buf[off] = '\0';
	}
	(void)kill(pid, SIGKILL);
	munit_assert_int(waitpid(pid, &status, 0), ==, pid);
	close(pipefd[0]);

	/* One line for each frame the dump counted, before the listing. */
	bt = strstr(buf, "thread backtrace (");
	if (bt == NULL || loops == NULL ||
	    sscanf(bt, "thread backtrace (%d frames)", &want) != 1)
		munit_errorf("no backtrace within 10 s; the dump:\n%s", buf);
	for (s = strchr(bt, '\n'); s != NULL && s < loops;
	    s = strchr(s + 1, '\n'))
		got++;
	munit_assert_int(want, >, 0);
	munit_assert_int(got, ==, want);
}
#endif

static MunitResult
test_allocator_lock_held(const MunitParameter p[], void *d)
{
	(void)p;
	(void)d;
#if !defined(__GLIBC__) || defined(DUMP_SANITIZER)
	return MUNIT_SKIP; /* glibc's first capture; the sanitizer owns free */
#else
	al_check();
	return MUNIT_OK;
#endif
}

/*
 * A fault under a lock the dump's listing needs (here the allocator's,
 * taken through the library) still ends the process: the listing waits on
 * no lock then, and shows the loop and the proc all the same.
 */
static MunitResult
test_library_lock_held(const MunitParameter p[], void *d)
{
	char buf[16384];
	int st;
	(void)p;
	(void)d;
#if defined(DUMP_SANITIZER)
	(void)buf;
	(void)st;
	return MUNIT_SKIP; /* the sanitizer owns SIGSEGV */
#else
	st = gc_run(16, buf, sizeof buf);
	munit_logf(MUNIT_LOG_INFO, "status %#x, dump:\n%s", st, buf);
	munit_assert_true(WIFSIGNALED(st));
	munit_assert_int(WTERMSIG(st), ==, SIGSEGV);
	munit_assert_not_null(strstr(buf, "*** xtc fatal signal 11 ***"));
	munit_assert_not_null(strstr(buf, " procs=2 alive=2 "));
	munit_assert_not_null(strstr(buf, "> running"));
	return MUNIT_OK;
#endif
}

static MunitTest tests[] = {
	{ "/dump/basic",    test_dump_basic,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crash_handler", test_crash_handler, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/assert/pass",   test_assert_pass,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/panic/aborts",  test_panic_aborts, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/guard_and_crash_handler", test_guard_and_crash_handler, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/uncontained_after_contained", test_uncontained_after_contained, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/contained_fault_landing", test_contained_fault_landing, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/pool_thread_crash_handler", test_pool_thread_crash_handler, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/loop_thread_crash", test_loop_thread_crash, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/concurrent_faults", test_concurrent_faults, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/stalled_dump", test_stalled_dump, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/allocator_lock_held", test_allocator_lock_held, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/library_lock_held", test_library_lock_held, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

static const MunitSuite suite = {
	"/dump", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char **argv)
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
