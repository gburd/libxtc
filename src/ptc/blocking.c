/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/blocking.c
 *	Blocking-work thread pool (see xtc_blocking.h).
 *
 *	A small fixed pool of worker threads drains a FIFO queue of
 *	work items.  xtc_blocking_run enqueues one, then parks the
 *	calling fiber on its task waker; the worker runs the function,
 *	stores the result, and fires the waker, which reschedules the
 *	fiber on its own loop.  The pool threads are the only ones that
 *	ever block in the user's call, so the loop threads stay free to
 *	run other work.
 *
 *	There is no per-call file descriptor.  Each call used to open a
 *	pipe (2 fds) for its wakeup: 1000 concurrent offloads held 2000
 *	fds, and when pipe() hit EMFILE the call silently ran fn ON THE
 *	LOOP THREAD (153 of 200 calls at ulimit -n 100), stalling every
 *	other fiber on the loop exactly when the process was already
 *	under fd pressure.  It also carried a close-vs-write race on the
 *	pipe that TSan reported and that had to be suppressed.
 *
 *	Completion handshake.  The work item lives on the caller's stack.
 *	The worker sets w->done and fires the waker while holding
 *	g_done_lock, and the caller only reads w->done under that lock,
 *	so the caller cannot see completion -- and return, freeing w --
 *	until the worker has released the lock and stopped touching w.
 *	An off-loop caller waits on g_done_cv under the same lock.
 *
 *	Loop teardown.  A fiber caller's work item is on g_fly from enqueue
 *	until the worker publishes completion.  xtc_loop_destroy frees the
 *	tasks and stacks of fibers still parked here, so it first waits
 *	(__xtc_blocking_loop_fini) until no item on g_fly belongs to the
 *	loop: the worker would otherwise write w and wake a freed task, and
 *	fn's argument usually lives in the same freed frame.
 *
 *	fork.  Only the forking thread survives in the child, so a child
 *	has none of the pool's threads, and one of them may have held
 *	g_lock or g_done_lock at the fork.  A child-only fork handler,
 *	registered when the library is loaded, re-initializes both locks
 *	and both condition variables and gives the child an empty pool:
 *	nothing started, nothing queued, nothing on g_fly, and the user's
 *	thread count kept.  The child's next offload starts its own
 *	threads.  The items the child drops are never run or completed
 *	there: a queued or in-flight fiber item belongs to a fiber of the
 *	parent's loops, so the child's copy of that fiber stays parked (and
 *	its loop destroy no longer waits for it), and a queued
 *	xtc_blocking_submit item is leaked.
 *
 *	There is deliberately no prepare handler.  One that took g_lock
 *	would deadlock the parent inside fork(): prepare handlers run
 *	newest first, so an allocator that registers its own after libxtc
 *	(a preloaded scudo does) takes its lock first and then waits for
 *	g_lock, while a thread holding g_lock waits for the allocator's
 *	lock, because the pool allocates under g_lock (blk_start_locked,
 *	blk_grow_locked).  Re-initializing the locks in the child needs no
 *	lock in the parent, and the child handler calls nothing at all (see
 *	blk_atfork_child).
 */

#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_blocking.h"
#include "xtc_proc.h"
#include "xtc_loop.h"   /* xtc_task_waker / xtc_waker_wake */
#include "xtc_async.h"  /* xtc_yield */
#include "xtc_runtime.h"
#include "xtc_thread.h" /* xtc_topology, xtc_thread_set_cpus: placement */
#include "xtc_log.h"    /* a pool thread that could not pin */
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore */
#include "loop_int.h"   /* struct xtc_task: park_requested */
#include "coro_int.h"   /* __xtc_current_task */
#include "sim_int.h"    /* __xtc_sim_active: run inline under simulation */
#include "xtc_probes.h"

#include "os_thread.h"
#include "os_cpu.h"
#include "os_time.h"    /* __os_sleep_ns */

#include <pthread.h>
#include <errno.h>

struct blk_work {
	int            (*fn)(void *);
	void            *arg;
	int              result;       /* written before done, under g_done_lock */
	int              done;         /* g_done_lock */
	xtc_waker_t      waker;        /* g_done_lock; fiber caller only */
	int              fiber;        /* 1: fiber caller (wake waker), 0: thread */
	int              detached;     /* 1: fire-and-forget; worker frees it */
	int64_t          enq_ns;       /* enqueue time, 0 under the simulator; g_lock */
	struct blk_work *next;
	struct blk_work *fly_prev; /* g_fly links; g_done_lock */
	struct blk_work *fly_next;
};

#define BLK_MAX_THREADS 64

static pthread_mutex_t   g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t   g_done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_done_cv = PTHREAD_COND_INITIALIZER;
static struct blk_work *g_fly; /* fiber items not yet done; g_done_lock */
static int g_fly_waiters;      /* loop finis waiting on g_fly; g_done_lock */
static struct blk_work  *g_head;          /* queue head (dequeue) */
static struct blk_work  *g_tail;          /* queue tail (enqueue) */
static __os_thread_t     g_threads[BLK_MAX_THREADS];
static int               g_nthreads;      /* user-configured size, 0 = auto */
static int               g_nstarted;      /* threads actually running */
static int               g_started;       /* pool up? */
static int               g_stopping;      /* shutdown in progress */
static int               g_max_threads;   /* growth cap (auto or configured) */
static int               g_idle;          /* workers parked in cond_wait */
static int               g_qlen;          /* items waiting in the queue */
/* xtc_blocking_stat.  g_taken and g_wait_ns: g_lock.  g_busy and
 * g_refused are atomics: a worker drops g_lock to run the job, and a
 * refusal can come before g_lock is taken. */
static uint64_t          g_taken;         /* items a worker has dequeued */
static int64_t           g_wait_ns;       /* their enqueue-to-dequeue time */
static int               g_busy;          /* workers inside w->fn */
static uint64_t          g_refused;       /* enqueues refused */
/* xtc_runtime_set_blocking_cpus: the set every pool thread pins itself
 * to as it starts; g_ncpus 0 is unpinned.  g_lock, and fixed while the
 * pool is up (the setter refuses then). */
#define BLK_MAX_CPUS 1024
static int               g_cpus[BLK_MAX_CPUS];
static int               g_ncpus;
/* xtc_runtime_set_blocking_sched: the xtc_thread_sched_t every pool
 * thread applies to itself as it starts.  g_lock, fixed while up. */
static int               g_sched;

/*
 * Auto pool size: scale with the host's CPU count so the offload path
 * is not an artificial bottleneck on a large machine, with a floor so a
 * small one still has a few workers.  Blocking-I/O threads are mostly
 * parked in the kernel rather than CPU-bound, so a count near the core
 * count is a reasonable steady-state floor; the pool also grows on
 * demand up to BLK_MAX_THREADS when work queues up (see blk_grow).
 */
static int
blk_auto_size(void)
{
	int n = __os_ncpus();
	if (n < 4) n = 4;                 /* floor */
	if (n > BLK_MAX_THREADS) n = BLK_MAX_THREADS;
	return n;
}

/* XTC_E_RESOURCE when the fork handlers could not be registered at load;
 * the pool then refuses every offload.  Written only by the constructor. */
static int g_atfork_rc = XTC_OK;

#if !defined(_WIN32)
/*
 * fork child (see the file comment): the pool's threads are gone, and
 * any of them may have held g_lock or g_done_lock at the fork; give the
 * child fresh locks and an empty pool.
 *
 * NB: this handler must make no call that can allocate or take a lock
 * that another fork handler owns.  FreeBSD runs child handlers in
 * registration order, so this one, registered at load, runs before the
 * child handler of anything registered later, such as a preloaded
 * allocator whose prepare handler still holds its lock; and there
 * pthread_cond_init allocates with the public calloc.  So the locks and
 * condition variables are re-initialized by assigning the static
 * initializers, which calls nothing.  On FreeBSD those are NULL, and
 * the objects are built again on first use, outside fork().
 */
static void
blk_atfork_child(void)
{
	static const pthread_mutex_t mtx0 = PTHREAD_MUTEX_INITIALIZER;
	static const pthread_cond_t cv0 = PTHREAD_COND_INITIALIZER;

	g_lock = mtx0;
	g_done_lock = mtx0;
	g_cv = cv0;
	g_done_cv = cv0;
	g_started = 0;
	g_nstarted = 0;
	g_idle = 0;
	g_stopping = 0;
	g_head = NULL;
	g_tail = NULL;
	g_qlen = 0;
	g_busy = 0;
	g_fly = NULL;
	g_fly_waiters = 0;
}

/*
 * Register the fork handler when the library is loaded: before main for
 * a program linked with it, before dlopen returns for a plugin, so every
 * later fork runs it.  Registering at first use left a window: a fork
 * that raced it (or any lock taken before it, such as
 * xtc_runtime_set_blocking_threads or a loop destroy) could copy a lock
 * held, and the child had nothing to reset it.
 */
__attribute__((constructor)) static void
blk_atfork_register(void)
{
	if (pthread_atfork(NULL, NULL, blk_atfork_child) != 0)
		g_atfork_rc = XTC_E_RESOURCE;
}
#endif

/* Link / unlink a fiber caller's item on g_fly.  g_done_lock held. */
static void
blk_fly_link(struct blk_work *w)
{
	w->fly_prev = NULL;
	w->fly_next = g_fly;
	if (g_fly != NULL)
		g_fly->fly_prev = w;
	g_fly = w;
}

static void
blk_fly_unlink(struct blk_work *w)
{
	if (w->fly_prev != NULL)
		w->fly_prev->fly_next = w->fly_next;
	else
		g_fly = w->fly_next;
	if (w->fly_next != NULL)
		w->fly_next->fly_prev = w->fly_prev;
	if (g_fly_waiters > 0)
		(void)pthread_cond_broadcast(&g_done_cv);
}

/* Publish w's result and wake its caller.  Last touch of w: once
 * g_done_lock is released the caller may return and free it. */
static void
blk_complete(struct blk_work *w, int r)
{
	(void)__xtc_mtx_lock(&g_done_lock);
	w->result = r;
	w->done = 1;
	if (w->fiber) {
		blk_fly_unlink(w);
		/* A cross-thread wake posts to the loop's inbox, which
		 * allocates; a dropped wake would park the caller forever,
		 * so wait out an allocation failure instead. */
		while (xtc_waker_wake(&w->waker) == XTC_E_NOMEM)
			(void)__os_sleep_ns(1000000);
	} else {
		(void)pthread_cond_broadcast(&g_done_cv);
	}
	(void)__xtc_mtx_unlock(&g_done_lock);
}

/* A worker took w off the queue: count it and its wait.  g_lock held. */
static void
blk_taken_locked(struct blk_work *w)
{
	int64_t now = 0;

	g_taken++;
	if (w->enq_ns != 0 && __os_clock_mono(&now) == XTC_OK &&
	    now > w->enq_ns)
		g_wait_ns += now - w->enq_ns;
}

/*
 * Pin the calling pool thread to the configured set, if there is one.
 * The set was checked against xtc_topology when it was configured; a pin
 * that fails now (the process's mask changed since) leaves the thread
 * unpinned and says so, since the offload it is about to run must still
 * run somewhere.
 */
static void
blk_place_self(void)
{
	int n, sched, rc;

	/* g_cpus cannot change while this thread exists: the setters refuse
	 * once the pool has started, and the pool stops only after joining
	 * every thread.  The lock orders this read after the setter's. */
	(void)__xtc_mtx_lock(&g_lock);
	n = g_ncpus;
	sched = g_sched;
	(void)__xtc_mtx_unlock(&g_lock);
	if (n > 0 && (rc = xtc_thread_set_cpus(g_cpus, n)) != XTC_OK)
		XTC_LOG_WARN_F("xtc_blocking: a pool thread could not pin to "
		    "its %d CPUs (rc %d); it runs unpinned", n, rc);
	if (sched != XTC_THREAD_SCHED_NORMAL &&
	    (rc = xtc_thread_set_sched(sched)) != XTC_OK)
		XTC_LOG_WARN_F("xtc_blocking: a pool thread could not take "
		    "scheduling policy %d (rc %d)", sched, rc);
}

static void *
blk_worker(void *unused)
{
	(void)unused;
	/*
	 * The caller's blocking fn runs HERE, on a thread that starts with
	 * every signal blocked, and a blocked synchronous fault is
	 * force-delivered with the default action: the process died without
	 * xtc_crash_handler_install's dump (davros, report 34).  Not the
	 * preemption signal: a pool worker runs no fibers.
	 */
	__os_thread_open_fault_signals(0);
	blk_place_self();
	for (;;) {
		struct blk_work *w;
		int r;

		(void)__xtc_mtx_lock(&g_lock);
		g_idle++;
		while (g_head == NULL && !g_stopping)
			(void)pthread_cond_wait(&g_cv, &g_lock);
		g_idle--;
		if (g_stopping && g_head == NULL) {
			(void)__xtc_mtx_unlock(&g_lock);
			return NULL;
		}
		w = g_head;
		g_head = w->next;
		if (g_head == NULL)
			g_tail = NULL;
		g_qlen--;
		blk_taken_locked(w);
		(void)__xtc_mtx_unlock(&g_lock);

		/* Run the user's blocking call on this pool thread. */
		XTC_PROBE_BLOCKING_START((uintptr_t)w);
		(void)xtc_atomic_fetch_add_i32(&g_busy, 1, xtc_mo_relaxed);
		r = w->fn(w->arg);
		(void)xtc_atomic_fetch_sub_i32(&g_busy, 1, xtc_mo_relaxed);
		XTC_PROBE_BLOCKING_DONE((uintptr_t)w, r);
		if (w->detached) {
			/* Fire-and-forget: the submitter never waits and does
			 * not own w, so we free the heap work item here and
			 * discard the result. */
			__os_free(w);
			continue;
		}
		blk_complete(w, r);
	}
}

/* Start the pool on first use.  Returns 0 on success.  Called with
 * g_lock held. */
static int
blk_start_locked(void)
{
	int i, n;

	if (g_started)
		return 0;
	/* Initial size: the user's explicit setting, or the CPU-scaled auto
	 * default.  Either way the pool may grow on demand up to the cap. */
	n = (g_nthreads > 0) ? g_nthreads : blk_auto_size();
	if (n < 1) n = 1;
	if (n > BLK_MAX_THREADS) n = BLK_MAX_THREADS;
	g_max_threads = (g_nthreads > 0) ? n : BLK_MAX_THREADS;
	g_stopping = 0;
	g_nstarted = 0;
	g_idle = 0;
	for (i = 0; i < n; i++) {
		if (__os_thread_create(&g_threads[i], blk_worker, NULL)
		    != XTC_OK)
			break;
		g_nstarted++;
	}
	if (g_nstarted == 0)
		return -1;
	g_started = 1;
	return 0;
}

/*
 * Grow the pool by one worker when work is queued and no idle thread is
 * waiting to take it, up to the cap.  Called with g_lock held, after an
 * item has been enqueued.  A spawn failure is harmless -- the item just
 * waits for an existing worker.  An explicitly configured pool
 * (g_nthreads > 0, g_max_threads == that size) does not grow past its
 * configured size.
 */
static void
blk_grow_locked(void)
{
	if (g_stopping || g_nstarted >= g_max_threads)
		return;
	/* Only add a thread if every started worker is (or is about to be)
	 * busy: more queued items than idle waiters. */
	if (g_qlen <= g_idle)
		return;
	if (__os_thread_create(&g_threads[g_nstarted], blk_worker, NULL)
	    == XTC_OK)
		g_nstarted++;
}

/* PUBLIC: int xtc_runtime_set_blocking_threads __P((int)); */
int
xtc_runtime_set_blocking_threads(int nthreads)
{
	int rc = XTC_OK;
	(void)__xtc_mtx_lock(&g_lock);
	if (g_started)
		rc = XTC_E_STATE; /* too late: the pool is up */
	else if (nthreads >= 1 && nthreads <= BLK_MAX_THREADS)
		g_nthreads = nthreads;
	else
		rc = XTC_E_INVAL;
	(void)__xtc_mtx_unlock(&g_lock);
	return rc;
}

/*
 * Is every one of cpus[0..n) a CPU the calling thread may run on?
 * xtc_topology lists exactly those (the synthetic host under the
 * simulator).  XTC_OK, XTC_E_INVAL, or the topology's own error.
 */
static int
blk_cpus_valid(const int *cpus, int n)
{
	xtc_topology_cpu_t *t;
	int nt, i, j, rc = XTC_OK;

	if ((nt = xtc_topology(NULL, 0)) < 0)
		return nt;
	if ((rc = __os_calloc((size_t)nt + 1, sizeof *t, (void **)&t)) !=
	    XTC_OK)
		return rc;
	t[0].size = sizeof *t;
	if ((nt = xtc_topology(t, nt)) < 0) {
		__os_free(t);
		return nt;
	}
	for (i = 0; i < n && rc == XTC_OK; i++) {
		for (j = 0; j < nt && t[j].cpu != cpus[i]; j++)
			;
		if (j == nt)
			rc = XTC_E_INVAL;
	}
	__os_free(t);
	return rc;
}

/* PUBLIC: int xtc_runtime_set_blocking_cpus __P((const int *, int)); */
int
xtc_runtime_set_blocking_cpus(const int *cpus, int n)
{
	int rc = XTC_OK;

	if (n < 0 || n > BLK_MAX_CPUS || (n > 0 && cpus == NULL))
		return XTC_E_INVAL;
	if (n > 0 && (rc = blk_cpus_valid(cpus, n)) != XTC_OK)
		return rc;
	(void)__xtc_mtx_lock(&g_lock);
	if (g_started) {
		rc = XTC_E_STATE; /* too late: the threads are placed */
	} else {
		if (n > 0)
			memcpy(g_cpus, cpus, (size_t)n * sizeof cpus[0]);
		g_ncpus = n;
	}
	(void)__xtc_mtx_unlock(&g_lock);
	return rc;
}

/* PUBLIC: int xtc_runtime_get_blocking_cpus __P((int *, int, int *)); */
int
xtc_runtime_get_blocking_cpus(int *out, int max, int *out_n)
{
	int n;

	if (out_n == NULL || max < 0 || (max > 0 && out == NULL))
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&g_lock);
	n = g_ncpus;
	if (max > 0)
		memcpy(out, g_cpus, (size_t)(n < max ? n : max) * sizeof *out);
	(void)__xtc_mtx_unlock(&g_lock);
	*out_n = n;
	return XTC_OK;
}

/* PUBLIC: int xtc_runtime_set_blocking_sched __P((int)); */
int
xtc_runtime_set_blocking_sched(int policy)
{
	int rc;

	if ((rc = __os_thread_sched_check(policy)) != XTC_OK)
		return rc;
	(void)__xtc_mtx_lock(&g_lock);
	if (g_started)
		rc = XTC_E_STATE; /* too late: the threads have their policy */
	else
		g_sched = policy;
	(void)__xtc_mtx_unlock(&g_lock);
	return rc;
}

/* PUBLIC: int xtc_runtime_get_blocking_sched __P((int *)); */
int
xtc_runtime_get_blocking_sched(int *out_policy)
{
	if (out_policy == NULL)
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&g_lock);
	*out_policy = g_sched;
	(void)__xtc_mtx_unlock(&g_lock);
	return XTC_OK;
}

/* PUBLIC: int xtc_runtime_get_blocking_threads __P((void)); */
int
xtc_runtime_get_blocking_threads(void)
{
	int n;

	(void)__xtc_mtx_lock(&g_lock);
	n = g_nthreads;
	(void)__xtc_mtx_unlock(&g_lock);
	return n;
}

/*
 * Queue bound.  The queue was unbounded: a burst of offloads faster than
 * the pool drains them grew it without limit.  A queued item is a caller
 * that waits (a parked fiber, a blocked thread) or a fire-and-forget
 * closure, so the bound is generous -- it exists to turn runaway backlog
 * into an error the caller can see, not to throttle normal use.
 */
#define BLK_QUEUE_MAX 65536

/*
 * Append w to the queue, starting the pool on first use.  XTC_E_AGAIN if
 * the queue is at BLK_QUEUE_MAX, XTC_E_RESOURCE if no pool thread could
 * be started.
 */
static int
blk_enqueue(struct blk_work *w)
{
	int rc = XTC_OK;

	/* The wait clock is read only off the simulator, where it is real
	 * time; a job that reaches the pool under it (xtc_blocking_submit)
	 * is counted without its wait. */
	w->enq_ns = 0;
	if (!__xtc_sim_active())
		(void)__os_clock_mono(&w->enq_ns);
	if (g_atfork_rc != XTC_OK)
		rc = XTC_E_RESOURCE;
	else {
		(void)__xtc_mtx_lock(&g_lock);
		if (blk_start_locked() != 0)
			rc = XTC_E_RESOURCE;
		else if (g_qlen >= BLK_QUEUE_MAX)
			rc = XTC_E_AGAIN;
		if (rc != XTC_OK)
			(void)__xtc_mtx_unlock(&g_lock);
	}
	if (rc != XTC_OK) {
		(void)xtc_atomic_fetch_add_u64(&g_refused, 1, xtc_mo_relaxed);
		return rc;
	}
	w->next = NULL;
	if (g_tail != NULL)
		g_tail->next = w;
	else
		g_head = w;
	g_tail = w;
	g_qlen++;
	XTC_PROBE_BLOCKING_ENQUEUE((uintptr_t)w, g_qlen);
	blk_grow_locked();
	(void)pthread_cond_signal(&g_cv);
	(void)__xtc_mtx_unlock(&g_lock);
	return XTC_OK;
}

static int
blk_run_sync(int (*fn)(void *), void *arg, int *out_result)
{
	int r = fn(arg);
	if (out_result != NULL)
		*out_result = r;
	return XTC_OK;
}

int
xtc_blocking_run(int (*fn)(void *), void *arg, int *out_result)
{
	struct blk_work w;
	xtc_task_t *cur;
	void *proc_ctx;
	int rc, done;

	if (fn == NULL)
		return XTC_E_INVAL;

	/* Under deterministic simulation there is no real thread pool to
	 * offload to (a pool worker runs on a real OS thread outside the
	 * sim's control, destroying determinism), so run the work
	 * synchronously on the calling fiber -- the same result the
	 * off-a-loop synchronous fallback already produces, and a pure
	 * function of the seed.  The production pool path below is
	 * unaffected. */
	if (__xtc_sim_active())
		return blk_run_sync(fn, arg, out_result);

	/* Not on a fiber: nothing to park, run on this thread (documented).
	 * A coroutine is a fiber with no pid, so the test is the task: the
	 * mask calls below are no-ops for it (nothing can kill it). */
	cur = __xtc_current_task();
	if (cur == NULL)
		return blk_run_sync(fn, arg, out_result);

	w.fn = fn;
	w.arg = arg;
	w.result = 0;
	w.done = 0;
	w.fiber = 1;
	w.detached = 0;        /* synchronous: the caller owns w and waits */
	(void)xtc_task_waker(cur, &w.waker);

	/*
	 * CANCELLATION: the whole window from enqueue to completion is
	 * MASKED.  `w` is STACK-OWNED by this frame and the pool worker reads
	 * and writes it until it drops g_done_lock in blk_complete.  An
	 * unmasked kill delivered during the park would unwind this frame
	 * while the worker still owned it.  MEASURED before (ASan, epoll,
	 * kill 50ms into a 400ms offload): the dead fiber's stack was reused,
	 * the worker read a garbage w->detached and called __os_free on a
	 * STACK address.
	 *
	 * A kill arriving during the wait is LATCHED and honored by
	 * xtc_mask_leave below, which does not return when one was latched
	 * -- so the fiber dies at the FIRST point where the worker no longer
	 * owns this frame.  That bound is the minimum achievable: the work
	 * runs on a pool thread that cannot be interrupted.  Masking does NOT
	 * hide a wedged offload from a supervisor: the latched kill sets
	 * mask_deferred while mask_depth is raised, which is the pair
	 * xtc_exit_pid_timeout reports as XTC_KILL_DEFERRED.
	 */
	(void)xtc_mask_enter();
	(void)__xtc_mtx_lock(&g_done_lock);
	blk_fly_link(&w);
	(void)__xtc_mtx_unlock(&g_done_lock);
	if ((rc = blk_enqueue(&w)) != XTC_OK) {
		(void)__xtc_mtx_lock(&g_done_lock);
		blk_fly_unlink(&w);
		(void)__xtc_mtx_unlock(&g_done_lock);
		(void)xtc_mask_leave();
		return rc;
	}
	/*
	 * Park until the worker publishes completion.  w.done, read under
	 * g_done_lock, is the completion token: a wake can also be spurious
	 * (a stray xtc_proc_wake, an eager rebalance), so re-park until it is
	 * set.  Requesting the park while holding the lock is lost-wake-free:
	 * a worker that completes after we drop it fires a waker that either
	 * finds us PARKED or latches wake_pending, which the PENDING verdict
	 * consumes instead of parking.
	 */
	for (;;) {
		(void)__xtc_mtx_lock(&g_done_lock);
		done = w.done;
		if (!done)
			cur->park_requested = 1;
		(void)__xtc_mtx_unlock(&g_done_lock);
		if (done)
			break;
		proc_ctx = __xtc_proc_ctx_save();
		XTC_PROBE_FIBER_PARK((uintptr_t)cur, XTC_PROBE_PARK_BLOCKING,
		    (uintptr_t)&w);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)cur, XTC_PROBE_PARK_BLOCKING,
		    (uintptr_t)&w);
		__xtc_proc_ctx_restore(proc_ctx);
		/* The fiber may have been work-stolen while parked; re-aim the
		 * waker at the loop it now runs on (under the lock the worker
		 * reads it under). */
		(void)__xtc_mtx_lock(&g_done_lock);
		(void)xtc_task_waker(cur, &w.waker);
		(void)__xtc_mtx_unlock(&g_done_lock);
	}
	if (out_result != NULL)
		*out_result = w.result;
	/* The worker is done with `w`, so the frame is ours again: drop the
	 * mask and honor a kill latched during the wait.  This may NOT
	 * return (it unwinds via xtc_exit_self), which is why it comes after
	 * the result store. */
	(void)xtc_mask_leave();
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_blocking_run_off_loop __P((int (*)(void *), void *, int *));
 *
 * Like xtc_blocking_run, but the CALLER is a plain OS thread that is not
 * a libxtc fiber (neither a process nor a coroutine): offload `fn(arg)` to
 * the pool and block THIS thread until it completes, rather than parking
 * a fiber (which a bare thread cannot do).  The pool worker runs the
 * blocking call, so `fn` no longer runs inline on the caller -- useful
 * for a consumer that multiplexes many logical tasks onto one OS thread
 * and wants the blocking syscall (an fsync, a getaddrinfo) to run OFF
 * that thread on a pool worker.
 *
 * Contract / caveats the caller must understand:
 *   - It STILL blocks the calling thread until the work completes (it is
 *     synchronous from the caller's view; it just does not run `fn`
 *     inline).  It does NOT let the caller do other work during the
 *     call -- only a fiber on a loop gets that (use xtc_blocking_run
 *     from a fiber for cooperative yielding).
 *   - It does NOT shorten any lock the caller holds across the call: an
 *     offloaded fsync under an exclusive lock holds that lock for the
 *     same wall time.  This primitive is a building block for a
 *     group-commit/batching design (submit once, wait once, wake many),
 *     not a fix for lock-hold-across-blocking-syscall coupling.
 *   - Callable ONLY off a loop.  If called from a fiber it returns
 *     XTC_E_INVAL (use xtc_blocking_run there, which yields).
 *
 * Returns XTC_OK (result via out_result) on success; XTC_E_INVAL (fn
 * NULL, or called on a loop); XTC_E_AGAIN (the offload queue is full)
 * or XTC_E_RESOURCE (no pool thread could be started) without running
 * fn.
 */
int
xtc_blocking_run_off_loop(int (*fn)(void *), void *arg, int *out_result)
{
	struct blk_work w;
	int rc;

	if (fn == NULL)
		return XTC_E_INVAL;
	/* This entry point is for NON-fiber callers; a fiber must use
	 * xtc_blocking_run so it yields the loop rather than blocking the
	 * carrier thread. */
	if (__xtc_current_task() != NULL)
		return __XTC_CTX_REFUSED(XTC_E_INVAL,
		    "xtc_blocking_run_off_loop", "THREAD");

	w.fn = fn;
	w.arg = arg;
	w.result = 0;
	w.done = 0;
	w.fiber = 0;
	w.detached = 0;        /* the caller owns w and waits */
	if ((rc = blk_enqueue(&w)) != XTC_OK)
		return rc;
	(void)__xtc_mtx_lock(&g_done_lock);
	while (!w.done)
		(void)pthread_cond_wait(&g_done_cv, &g_done_lock); /* XTC_BLOCKING_OK: off-loop by contract */
	if (out_result != NULL)
		*out_result = w.result;
	(void)__xtc_mtx_unlock(&g_done_lock);
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_blocking_submit __P((int (*)(void *), void *));
 *
 * Fire-and-forget: hand `fn(arg)` to the offload pool and return
 * immediately without waiting for, or collecting, its result.  Unlike
 * xtc_blocking_run this never parks, so it is callable from any context
 * (on or off a loop, or a bare thread) -- e.g. read-ahead/prefetch that
 * must not block the caller.  The caller owns `arg`'s lifetime and must
 * keep it valid until `fn` has run (or have `fn` free it); there is no
 * completion signal.  Returns XTC_E_INVAL (fn NULL), XTC_E_NOMEM,
 * XTC_E_AGAIN (the offload queue is full) or XTC_E_RESOURCE (no pool
 * thread could be started); fn has not run on any error.
 */
int
xtc_blocking_submit(int (*fn)(void *), void *arg)
{
	struct blk_work *w;
	int rc;

	if (fn == NULL)
		return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *w, (void **)&w)) != XTC_OK)
		return XTC_E_NOMEM;
	w->fn = fn;
	w->arg = arg;
	w->detached = 1;
	if ((rc = blk_enqueue(w)) != XTC_OK)
		__os_free(w);
	return rc;
}

/* PUBLIC: int xtc_blocking_stat __P((xtc_blocking_stat_t *)); */
int
xtc_blocking_stat(xtc_blocking_stat_t *out)
{
	xtc_blocking_stat_t full = XTC_BLOCKING_STAT_INIT;
	int busy;

	if (!__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&g_lock);
	full.threads = g_started ? (uint64_t)g_nstarted : 0;
	full.queued = (uint64_t)g_qlen;
	full.started = g_taken;
	full.queue_wait_ns = g_wait_ns;
	(void)__xtc_mtx_unlock(&g_lock);
	busy = xtc_atomic_load_i32(&g_busy, xtc_mo_relaxed);
	full.busy = busy > 0 ? (uint64_t)busy : 0;
	full.refused = xtc_atomic_load_u64(&g_refused, xtc_mo_relaxed);
	return __xtc_sized_out(out, &full, sizeof full);
}

/*
 * PUBLIC: void __xtc_blocking_loop_fini __P((xtc_loop_t *));
 *
 * xtc_loop_destroy, before it frees any task: wait until no fiber of
 * `loop` is parked in xtc_blocking_run, so the pool never writes into
 * a freed fiber frame or wakes a freed task.  A fiber belongs to the
 * loop when it is its home loop or the loop its waker names (a stolen
 * fiber).  Waits as long as fn runs; a queued fn is run first.  In a
 * forked child g_fly holds only the child's own items (see fork, above).
 */
void
__xtc_blocking_loop_fini(xtc_loop_t *loop)
{
	struct blk_work *w;

	(void)__xtc_mtx_lock(&g_done_lock);
	for (;;) {
		for (w = g_fly; w != NULL; w = w->fly_next)
			if (w->waker.loop == loop ||
			    w->waker.task->loop == loop)
				break;
		if (w == NULL)
			break;
		g_fly_waiters++;
		/* Loop teardown runs off any loop. */
		(void)pthread_cond_wait(&g_done_cv,
		    &g_done_lock); /* XTC_BLOCKING_OK */
		g_fly_waiters--;
	}
	(void)__xtc_mtx_unlock(&g_done_lock);
}

void
xtc_blocking_shutdown(void)
{
	int i, n;
	__os_thread_t threads[BLK_MAX_THREADS];

	(void)__xtc_mtx_lock(&g_lock);
	if (!g_started) {
		(void)__xtc_mtx_unlock(&g_lock);
		return;
	}
	g_stopping = 1;
	n = g_nstarted;
	for (i = 0; i < n; i++)
		threads[i] = g_threads[i];
	(void)pthread_cond_broadcast(&g_cv);
	(void)__xtc_mtx_unlock(&g_lock);

	for (i = 0; i < n; i++)
		(void)__os_thread_join(&threads[i], NULL);

	(void)__xtc_mtx_lock(&g_lock);
	g_started = 0;
	g_nstarted = 0;
	g_stopping = 0;
	g_idle = 0;
	g_qlen = 0;
	/* g_nthreads (user-configured size) is intentionally preserved so a
	 * later restart honors it; g_max_threads is recomputed on restart. */
	(void)__xtc_mtx_unlock(&g_lock);
}
