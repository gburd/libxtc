/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/thread.c
 *	xtc_thread_spawn and xtc_thread_join: a plain OS thread started the
 *	way the library starts its own pool threads.  See xtc_thread(3).
 *
 *	The thread sets itself up (name, registration, fault signals, pin,
 *	policy, class) before it runs the caller's fn, because every one of
 *	those calls acts on the CALLING thread.  The spawner waits for that
 *	set-up on the handle's state word, so a placement the thread cannot
 *	take comes back as the spawn's own error and fn never runs.
 *
 *	Lifetime.  The handle is freed only by xtc_thread_join (or by a
 *	refused spawn), and only after the OS join, so the thread's last
 *	touch of the handle (the wake after it stores DONE) is over before
 *	the memory goes.
 */

#include "xtc_int.h"
#include "xtc_thread.h"
#include "xtc_proc.h"   /* xtc_thread_register */
#include "sim_int.h"    /* __xtc_sim_thread, __xtc_sim_offloop_wait */
#include "coro_int.h"   /* __xtc_current_task */
#include "os_thread.h"
#include "os_time.h"    /* __os_clock_host */

#include <limits.h>
#include <string.h>

/* The handle's state word, a futex. */
#define TH_STARTING 0u  /* the thread has not finished its set-up */
#define TH_RUNNING  1u  /* fn is running */
#define TH_DONE     2u  /* fn returned, or the set-up failed */

#define TH_NAME_MAX 32
#define TH_MAX_CPUS 1024

struct xtc_thread {
	__os_thread_t  thr;
	xtc_thread_fn  fn;
	void          *user;
	char           name[TH_NAME_MAX];
	int           *cpus;     /* n_cpus entries, owned; NULL: not pinned */
	int            n_cpus;
	int            sched;
	int            qos;
	int            start_rc; /* the set-up's result, before RUNNING/DONE */
	uint32_t       state;    /* TH_*; atomic */
};

/* The handle of the thread running this, for the self-join check. */
static XTC_THREAD_LOCAL struct xtc_thread *g_self;

static void
th_free(struct xtc_thread *t)
{
	__os_free(t->cpus);
	__os_free(t);
}

static void
th_publish(struct xtc_thread *t, uint32_t state)
{
	xtc_atomic_store_u32(&t->state, state, xtc_mo_release);
	__os_futex_wake(&t->state, INT_MAX);
}

/*
 * The thread: its own set-up, in the order the pools use, then fn.  The
 * fault signals first, so a fault even in the set-up reaches the crash
 * handler; then the name, so the registration and any log carry it.
 */
static void *
th_body(void *arg)
{
	struct xtc_thread *t = arg;
	int rc = XTC_OK;

	g_self = t;
	__os_thread_open_fault_signals(0);
	(void)__os_thread_setname(t->name);
	(void)xtc_thread_register(t->name, NULL);
	if (t->n_cpus > 0)
		rc = xtc_thread_set_cpus(t->cpus, t->n_cpus);
	if (rc == XTC_OK && t->sched != XTC_THREAD_SCHED_NORMAL)
		rc = xtc_thread_set_sched(t->sched);
	/* A class is a request the platform may not have (Linux): ignored,
	 * as xtc_exec_opts_t.qos and xtc_par_opts_t.qos are. */
	if (rc == XTC_OK && t->qos != XTC_QOS_DEFAULT)
		(void)xtc_thread_set_qos(t->qos);
	t->start_rc = rc;
	if (rc != XTC_OK) {
		th_publish(t, TH_DONE);
		return NULL;
	}
	th_publish(t, TH_RUNNING);
	t->fn(t->user);
	th_publish(t, TH_DONE);
	return NULL;
}

/*
 * Wait on t's state word while it reads `from`, for at most timeout_ns
 * (< 0: no bound).  XTC_OK once it moved, XTC_E_TIMEDOUT when the bound
 * passed.  The bound is on the host clock: the caller is a plain thread
 * (the simulator's own thread is refused before this), and the virtual
 * clock does not move for a thread outside the seed.
 */
static int
th_wait(struct xtc_thread *t, uint32_t from, int64_t timeout_ns)
{
	int64_t deadline = 0, now = 0;

	if (timeout_ns > 0) {
		(void)__os_clock_host(&now);
		deadline = now + timeout_ns;
	}
	while (xtc_atomic_load_u32(&t->state, xtc_mo_acquire) == from) {
		if (timeout_ns == 0)
			return XTC_E_TIMEDOUT;
		if (timeout_ns > 0) {
			(void)__os_clock_host(&now);
			if (now >= deadline)
				return XTC_E_TIMEDOUT;
		}
		(void)__os_futex_wait(&t->state, from,
		    timeout_ns > 0 ? deadline - now : -1);
	}
	return XTC_OK;
}

/* PUBLIC: int xtc_thread_spawn __P((const xtc_thread_opts_t *, xtc_thread_fn, void *, xtc_thread_t **)); */
int
xtc_thread_spawn(const xtc_thread_opts_t *opts, xtc_thread_fn fn, void *user,
    xtc_thread_t **out)
{
	xtc_thread_opts_t o;
	struct xtc_thread *t;
	int rc;

	if (fn == NULL || out == NULL)
		return XTC_E_INVAL;
	memset(&o, 0, sizeof o);
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, NULL, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	if (o.n_cpus < 0 || o.n_cpus > TH_MAX_CPUS ||
	    (o.n_cpus > 0 && o.cpus == NULL))
		return XTC_E_INVAL;
	if (o.qos != XTC_QOS_DEFAULT && o.qos != XTC_QOS_EFFICIENT &&
	    o.qos != XTC_QOS_PERFORMANCE)
		return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *t, (void **)&t)) != XTC_OK)
		return rc;
	if (o.n_cpus > 0) {
		if ((rc = __os_calloc((size_t)o.n_cpus, sizeof *t->cpus,
		         (void **)&t->cpus)) != XTC_OK) {
			__os_free(t);
			return rc;
		}
		memcpy(t->cpus, o.cpus, (size_t)o.n_cpus * sizeof *t->cpus);
	}
	t->fn = fn;
	t->user = user;
	t->n_cpus = o.n_cpus;
	t->sched = o.sched;
	t->qos = o.qos;
	(void)xtc_strlcpy(t->name, o.name != NULL ? o.name : "thread",
	    sizeof t->name);
	xtc_atomic_store_u32(&t->state, TH_STARTING, xtc_mo_relaxed);
	if (__os_thread_create(&t->thr, th_body, t) != XTC_OK) {
		th_free(t);
		return XTC_E_RESOURCE;
	}
	(void)th_wait(t, TH_STARTING, -1);
	if ((rc = t->start_rc) != XTC_OK) {
		(void)__os_thread_join(&t->thr, NULL);
		th_free(t);
		return rc;
	}
	*out = t;
	return XTC_OK;
}

/* PUBLIC: int xtc_thread_join __P((xtc_thread_t *, int64_t)); */
int
xtc_thread_join(xtc_thread_t *t, int64_t timeout_ns)
{
	int rc;

	if (t == NULL)
		return XTC_E_INVAL;
	if (t == g_self || __xtc_current_task() != NULL ||
	    __xtc_sim_offloop_wait() || __xtc_sim_thread())
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_thread_join",
		    "THREAD");
	/* Any negative timeout waits (xtc_base.h), not only XTC_FOREVER. */
	if ((rc = th_wait(t, TH_RUNNING, timeout_ns < 0 ? -1 : timeout_ns)) !=
	    XTC_OK)
		return rc;
	/* fn has returned; the OS join waits only for the thread's exit. */
	(void)__os_thread_join(&t->thr, NULL);
	th_free(t);
	return XTC_OK;
}
