/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/app.c
 *	The application container: glue between loop + supervisor +
 *	registry.  Thin by design.
 */

#include "xtc_int.h"
#include "xtc_app.h"
#include "xtc_exec.h"
#include "proc_int.h"      /* owner-qualified presence/kill/send */
#include "preempt_int.h"   /* __xtc_mtx_lock */
#include "xtc_io.h"        /* XTC_IO_READABLE */
#include "xtc_proc.h"
#include "os_tuning.h"
#include "xtc_dst_inject.h"
#include "loop_int.h" /* loop->running: xtc_app_destroy */

/* sup.c, internal: stop the root supervisor's child-cleanup wait, start
 * it with an exit callback, free it once its loop is destroyed, and
 * take over the drain of its give-up. */
void __xtc_sup_loop_gone(xtc_supervisor_t *sup);
void __xtc_sup_keep_draining(xtc_supervisor_t *sup);
int __xtc_sup_abandon_wait(xtc_supervisor_t *sup);
int __xtc_sup_start_rc(const xtc_supervisor_t *sup);
int __xtc_sup_start_ex(xtc_loop_t *loop, const xtc_sup_opts_t *opts,
    const xtc_child_spec_t *children, int n_children, void (*exit_fn)(void *),
    void *exit_arg, xtc_supervisor_t **out_sup);
/* reg.c, internal: publish a reaper pid before the reaper first runs. */
void __xtc_reg_reaper_set(xtc_reg_t *r, xtc_pid_t pid);

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

/*
 * One static child's drain bookkeeping.  xtc_app_start wraps each child
 * spec's fn in __kid_trampoline so the app knows every child's CURRENT
 * pid (restarts included) and whether its body returned.  Slots live in
 * a separate allocation from the app so a survivor on a borrowed loop
 * that runs after xtc_app_destroy touches leaked memory, not freed.
 */
struct app_kid {
	xtc_proc_fn          fn;
	void                *arg;
	xtc_restart_policy_t policy;
	xtc_child_spec_t spec;          /* the caller's spec, for the hook */
	xtc_atomic_pid_t     pid;       /* XTC_PID_NONE = not yet run */
	/* pid's OWNER loop, stored before pid (constant per child index).
	 * Through 2.1 PIDs were executor-relative, so pid alone could name
	 * another standalone loop's proc -- shutdown killed one that way. */
	xtc_loop_t *owner;
	int returned; /* body returned during the drain */
	struct app_kids     *kids;
};
struct app_kids {
	int draining; /* shutdown message sent */
	int                  n;
	struct app_kid       k[];
};

struct xtc_app {
	char              *name;
	xtc_loop_t        *loop;       /* loop 0 (the supervisor's loop) */
	xtc_exec_t        *exec;       /* non-NULL for a multi-loop app */
	int                owns_loop;
	xtc_reg_t         *reg;
	xtc_pid_t reaper; /* reg's reaper, on loop (0) */
	xtc_supervisor_t  *root;
	xtc_sup_opts_t     sup_opts;
	xtc_sup_down_fn user_down; /* the caller's on_child_down */
	void *user_down_arg;
	int                no_tuning_check;   /* PLAN.md 19.21 */
	struct app_kids   *kids;              /* static children (19.27.10) */
	xtc_child_spec_t  *specs;             /* wrapped copies handed to sup */
	int shutting_down;                    /* xtc_app_shutdown entered */
	int running;                          /* inside xtc_app_run */
	int                leak_kids;         /* a survivor may still run */
	/* xtc_app_drain_on_signal parameters (the watcher reads them). */
	int64_t            sig_drain_ns, sig_force_ns;
	xtc_app_drain_report_t *sig_report;
	int                sig_armed;
	__os_thread_t      sig_thr;           /* the signal-driven drain */
	int sig_thr_started;
};

static void __kid_trampoline(void *arg);

/* PUBLIC: xtc_proc_fn __xtc_app_kid_fn __P((xtc_proc_fn, void *)); */
/* The body a child spec runs: the caller's fn behind the app's
 * trampoline (sup.c asks whether a child acknowledges its start). */
xtc_proc_fn
__xtc_app_kid_fn(xtc_proc_fn fn, void *arg)
{
	if (fn == __kid_trampoline)
		return ((const struct app_kid *)arg)->fn;
	return fn;
}

/*
 * The root supervisor's on_child_down, when the caller set one.  The
 * supervisor holds the app's copies of the static specs, whose fn and arg
 * are __kid_trampoline and the app's slot: hand the caller's hook the
 * caller's own spec instead, so spec->arg is the identity the caller gave
 * the child.  A dynamic child (xtc_sup_add_child) is not wrapped.
 */
static void
__app_child_down(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	xtc_app_t *a = user;
	if (spec->fn == __kid_trampoline)
		spec = &((const struct app_kid *)spec->arg)->spec;
	a->user_down(sup, spec, info, a->user_down_arg);
}

int
xtc_app_create(const xtc_app_opts_t *opts, xtc_app_t **out)
{
	xtc_app_t *a;
	xtc_app_opts_t defaults = XTC_APP_OPTS_INIT, o = defaults;
	xtc_sup_opts_t sdef = XTC_SUP_OPTS_INIT, so = sdef;
	int rc;
	if (out == NULL) return XTC_E_INVAL;
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, &defaults, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	if (o.sup != NULL &&
	    (rc = __xtc_sized_in(&so, &sdef, sizeof so, o.sup, 0)) != XTC_OK)
		return rc;
	opts = &o;
	if ((rc = __os_calloc(1, sizeof *a, (void **)&a)) != XTC_OK) return rc;

	if (opts->name != NULL &&
	    (rc = __os_strdup(opts->name, &a->name)) != XTC_OK)
		goto fail;

	if (opts->loop != NULL) {
		a->loop = opts->loop;
		a->owns_loop = 0;
	} else if (opts->n_loops > 1) {
		/* Multi-loop app: own an executor; the root supervisor runs on
		 * loop 0 and (via sup_opts.exec) places children across loops
		 * and stops the executor when it exits. */
		if ((rc = xtc_exec_create(&(xtc_exec_opts_t){
		    .size = sizeof(xtc_exec_opts_t), .n_loops = opts->n_loops }, &a->exec)) != XTC_OK)
			goto fail;
		/* A supervised app is a long-running service: run until the
		 * supervisor stops the executor, never idle-auto-stop. */
		xtc_exec_set_service_mode(a->exec, 1);
		a->loop = xtc_exec_loop(a->exec, 0);
		a->owns_loop = 0;   /* the executor owns its loops */
	} else {
		if ((rc = xtc_loop_create(&a->loop)) != XTC_OK) goto fail;
		a->owns_loop = 1;
	}

	if ((rc = xtc_reg_create(&a->reg)) != XTC_OK) goto fail;

	a->sup_opts = so;
	a->sup_opts.exec = a->exec;   /* NULL for single-loop; drives stop */
	a->sup_opts.registry = a->reg; /* child specs' reg_name */
	if (so.on_child_down != NULL) {
		a->user_down = so.on_child_down;
		a->user_down_arg = so.on_child_down_user;
		a->sup_opts.on_child_down = __app_child_down;
		a->sup_opts.on_child_down_user = a;
	}
	a->no_tuning_check = opts->no_tuning_check;
	*out = a;
	return XTC_OK;

fail:
	if (a->reg) xtc_reg_destroy(a->reg);
	if (a->exec) xtc_exec_destroy(a->exec);
	if (a->loop && a->owns_loop) xtc_loop_destroy(a->loop);
	if (a->name) __os_free(a->name);
	__os_free(a);
	return rc;
}

/* ---- graceful drain (PLAN.md 19.20 / 19.27.10) ---- */

/* Cleanup-complete: the pid has LEFT the proc table.  Not `!alive` and
 * not XTC_KILL_DELIVERED -- both are reported before the at-exit hooks
 * and scope finalizers have run (see xtc_exit_pid_timeout).  A child
 * that has not run yet (pid 0) is not gone. */
static int
__kid_gone(struct app_kid *k)
{
	xtc_pid_t v = xtc_atomic_pid_load(&k->pid);
	return !xtc_pid_is_none(v) &&
	    !__xtc_proc_loop_contains(xtc_atomic_load_ptr(&k->owner,
	                                  xtc_mo_seq_cst),
	        v);
}

/*
 * Every static child runs through here.  Records the current pid; a
 * replacement spawned after the drain began skips its body.  When the
 * body RETURNS during a drain, a PERMANENT child parks instead of
 * exiting: an exit would make the still-running supervisor restart it
 * (burning restart intensity, possibly giving up and killing the slower
 * drainers early).  It parks in xtc_recv so the force phase's
 * xtc_exit_pid wakes it at once; the parked shell holds nothing.
 * TRANSIENT/TEMPORARY children simply exit (reason 0 is not restarted).
 */
static void
__kid_trampoline(void *arg)
{
	struct app_kid *k = arg;
	void *m;
	size_t sz;

	/* seq_cst pid-store / draining-load pairs with the shutdown's
	 * draining-store / pid-load: either we see draining, or it sees
	 * our pid and messages us. */
	xtc_atomic_store_ptr(&k->owner, __xtc_proc_self_loop(NULL),
	    xtc_mo_seq_cst);
	xtc_atomic_pid_store(&k->pid, xtc_self());
	if (!xtc_atomic_load_i32(&k->kids->draining, xtc_mo_seq_cst))
		k->fn(k->arg);
	if (!xtc_atomic_load_i32(&k->kids->draining, xtc_mo_seq_cst))
		return;                        /* ordinary exit */
	xtc_atomic_store_i32(&k->returned, 1, xtc_mo_seq_cst);
	if (k->policy != XTC_RESTART_PERMANENT)
		return;
	for (;;) {
		if (xtc_recv(&m, &sz, -1) == XTC_OK)
			__os_free(m);
		else
			(void)xtc_proc_sleep(10LL * 1000 * 1000);
	}
}

/* Stop what xtc_app_run is running. */
static void
__app_halt(xtc_app_t *a)
{
	if (a->exec != NULL)
		(void)xtc_exec_stop(a->exec);
	else
		(void)xtc_loop_stop(a->loop);
}

/*
 * The root supervisor is exiting (stop, restart-intensity give-up, a
 * kill), on its own fiber, with its children stopped.  Stop the app's
 * registry reaper, and end xtc_app_run on an owned single loop the way
 * the supervisor's executor stop ends it on a multi-loop app.  Through
 * 2.2 a single-loop xtc_app_run waited for the loop to drain, so any
 * other parked proc (a registry reaper, spawned as xtc_reg.h said) kept
 * it running forever after the supervisor gave up.
 *
 * Not stopped: a loop xtc_app_run is not driving (`running` is clear;
 * the supervisor runs on this loop, so then someone else runs it), a
 * BORROWED loop (the embedder's; it runs on until it drains, and the
 * reaper leaves now), and a loop an xtc_app_shutdown is draining (it
 * stops the loop itself at its end, after the report is written).
 */
static void
__app_root_exited(void *arg)
{
	xtc_app_t *a = arg;
	if (!xtc_pid_is_none(a->reaper))
		(void)__xtc_exit_pid_on(a->loop, a->reaper, 0);
	if (a->owns_loop && xtc_atomic_load_i32(&a->running, xtc_mo_acquire) &&
	    !xtc_atomic_load_i32(&a->shutting_down, xtc_mo_acquire))
		(void)xtc_loop_stop(a->loop);
}

int
xtc_app_start(xtc_app_t *a, const xtc_child_spec_t *children, int n)
{
	int i, rc;
	size_t stride;
	if (a == NULL || n < 0 || (n > 0 && children == NULL))
		return XTC_E_INVAL;
	if (a->root != NULL) return XTC_E_INVAL;     /* already started */
	stride = n > 0 ? children[0].size : 0;
	if (n > 0 && stride < sizeof(size_t))
		return XTC_E_INVAL;
	if (!a->no_tuning_check)
		__os_tuning_check();   /* PLAN.md 19.21: advisory NOTICE(s) */
	if ((rc = __os_calloc(1, sizeof *a->kids +
	    (size_t)n * sizeof a->kids->k[0], (void **)&a->kids)) != XTC_OK)
		return rc;
	a->kids->n = n;
	if (n > 0 && (rc = __os_calloc((size_t)n, sizeof *a->specs,
	    (void **)&a->specs)) != XTC_OK)
		goto fail;
	for (i = 0; i < n; i++) {
		const xtc_child_spec_t *c = (const xtc_child_spec_t *)
		    (const void *)((const char *)children + (size_t)i * stride);
		/* Every element carries the same size (see xtc_sup_start). */
		if (c->size != stride) {
			rc = XTC_E_INVAL;
			goto fail;
		}
		if ((rc = __xtc_sized_in(&a->specs[i], NULL,
		    sizeof a->specs[i], c, 0)) != XTC_OK)
			goto fail;
		a->kids->k[i].fn = a->specs[i].fn;
		a->kids->k[i].arg = a->specs[i].arg;
		a->kids->k[i].policy = a->specs[i].policy;
		a->kids->k[i].spec = a->specs[i];
		a->kids->k[i].kids = a->kids;
		a->specs[i].fn = __kid_trampoline;
		a->specs[i].arg = &a->kids->k[i];
	}
	/* The registry's reaper, so xtc_reg_put on
	 * xtc_app_registry(app) drops a dead pid's names with no setup.
	 * Published now, not when it first runs: a child on another loop may
	 * register before loop 0 runs the reaper, and its enrollment then
	 * waits in the reaper's mailbox instead of going unmonitored.
	 * Spawned before the supervisor, so on a single loop it runs first. */
	if ((rc = xtc_proc_spawn(a->loop, xtc_reg_reaper, a->reg, NULL,
	         &a->reaper)) != XTC_OK)
		goto fail;
	/* Planted bug 44 (APP_REAPER_LATE): the reaper publishes itself only
	 * when it first runs, the shape of a hand-spawned reaper. */
	if (!XTC_DST_BUG(XTC_DST_BUG_APP_REAPER_LATE))
		__xtc_reg_reaper_set(a->reg, a->reaper);
	if ((rc = __xtc_sup_start_ex(a->loop, &a->sup_opts, a->specs, n,
	         __app_root_exited, a, &a->root)) == XTC_OK)
		return XTC_OK;
	/* The reaper has not run (it runs on this loop's next step) and
	 * returns at once with the kill pending, never touching the
	 * registry. */
	__xtc_reg_reaper_set(a->reg, XTC_PID_NONE);
	(void)__xtc_exit_pid_on(a->loop, a->reaper, 0);
	a->reaper = XTC_PID_NONE;
fail:
	if (a->specs) __os_free(a->specs);
	__os_free(a->kids);
	a->specs = NULL;
	a->kids = NULL;
	return rc;
}

int
xtc_app_run(xtc_app_t *a)
{
	int rc;
	if (a == NULL || a->loop == NULL) return XTC_E_INVAL;
	/* A multi-loop app runs every loop until the supervisor exits and
	 * stops the executor; a single-loop app runs its one loop until the
	 * supervisor exits and the loop drains. */
	xtc_atomic_store_i32(&a->running, 1, xtc_mo_release);
	rc = a->exec != NULL ? xtc_exec_run(a->exec) : xtc_loop_run(a->loop);
	xtc_atomic_store_i32(&a->running, 0, xtc_mo_release);
	/* With wait_children, a child that failed to start stopped the
	 * supervisor: that failure is the run's result.  So is a give-up,
	 * with give_up_drain_ns. */
	if (rc == XTC_OK && a->root != NULL && !xtc_sup_alive(a->root))
		rc = __xtc_sup_start_rc(a->root);
	/* A signal-triggered drain runs on its own thread (so an executor
	 * stop cannot freeze it); its report is complete once joined. */
	if (xtc_atomic_load_i32(&a->sig_thr_started, xtc_mo_acquire)) {
		(void)__os_thread_join(&a->sig_thr, NULL);
		xtc_atomic_store_i32(&a->sig_thr_started, 0, xtc_mo_relaxed);
	}
	return rc;
}

int
xtc_app_stop(xtc_app_t *a)
{
	if (a == NULL) return XTC_E_INVAL;
	if (a->root == NULL) return XTC_OK;
	return xtc_sup_stop(a->root);
}

int
xtc_app_is_shutdown_msg(const void *msg, size_t len)
{
	return msg != NULL && len == sizeof XTC_APP_SHUTDOWN_MSG &&
	    memcmp(msg, XTC_APP_SHUTDOWN_MSG, sizeof XTC_APP_SHUTDOWN_MSG) == 0;
}

/*
 * Any proc of this process may ask another to drain, so the request has
 * no kind of its own.  A child process may not: what its parent relays
 * (XTC_MK_RELAYED) is a message like any other, even with these bytes.
 * Planted bug 312 (DRAIN_RELAYED) looks at the bytes alone.
 */
int
__xtc_app_is_drain(const void *msg, size_t len, int kind)
{
	return (kind != XTC_MK_RELAYED ||
	           XTC_DST_BUG(XTC_DST_BUG_DRAIN_RELAYED)) &&
	    xtc_app_is_shutdown_msg(msg, len);
}

/* Poll until every child is done or the deadline passes: drain phase
 * (force == 0) done = returned or gone; force phase done = gone, and the
 * supervisor has exited too (so xtc_app_destroy's join does not wait).
 * Yields on a proc, sleeps off one; 1 ms granularity. */
static void
__wait_kids(xtc_app_t *a, int64_t deadline, int force)
{
	struct app_kids *ks = a->kids;
	int i, pending;
	int64_t now;
	xtc_pid_t v;
	for (;;) {
		pending = (force && xtc_sup_alive(a->root)) ? 1 : 0;
		for (i = 0; i < ks->n; i++) {
			struct app_kid *k = &ks->k[i];
			if (__kid_gone(k))
				continue;
			if (!force &&
			    xtc_atomic_load_i32(&k->returned, xtc_mo_seq_cst))
				continue;
			pending++;
			/* Re-kill the CURRENT incarnation each pass: a restart
			 * racing the supervisor stop may have replaced it
			 * (xtc_exit_pid is idempotent per incarnation). */
			if (force && !xtc_pid_is_none(v =
			    xtc_atomic_pid_load(&k->pid)))
				(void)__xtc_exit_pid_on(
				    xtc_atomic_load_ptr(&k->owner,
				        xtc_mo_seq_cst),
				    v, XTC_APP_SHUTDOWN_REASON);
		}
		(void)__os_clock_mono(&now);
		if (pending == 0 || now >= deadline)
			return;
		(void)__xtc_fiber_sleep(1LL * 1000 * 1000);
	}
}

int
xtc_app_shutdown(xtc_app_t *a, int64_t drain_ns, int64_t force_ns,
                 xtc_app_drain_report_t *out)
{
	struct app_kids *ks;
	xtc_app_drain_report_t r;
	xtc_pid_t self = xtc_self();
	xtc_loop_t *self_loop;
	int64_t t0, now;
	int i, rc, expected = 0, masked;
	uint64_t bit;
	unsigned char *forced;

	if (a == NULL || a->root == NULL || a->kids == NULL ||
	    drain_ns < 0 || force_ns < 0)
		return XTC_E_INVAL;
	if (out != NULL && out->size < sizeof r)
		return XTC_E_INVAL;
	/* Nothing can drain unless xtc_app_run is driving the loop.  On a
	 * multi-loop app the supervisor stops the executor when it exits,
	 * which would freeze a shutdown running on a proc: plain thread only. */
	if (!xtc_atomic_load_i32(&a->running, xtc_mo_acquire) ||
	    (a->exec != NULL && !xtc_pid_is_none(self)))
		return XTC_E_INVAL;
	ks = a->kids;
	/* A supervised child cannot drain its own app: step 3 would kill
	 * it before it could report or stop the loop.  (pid, owner) is the
	 * identity; an equal pid on another standalone loop is not a child. */
	self_loop = __xtc_proc_self_loop(&self);
	for (i = 0; i < ks->n; i++)
		if (!xtc_pid_is_none(self) &&
		    xtc_pid_eq(self, xtc_atomic_pid_load(&ks->k[i].pid)) &&
		    self_loop ==
		        xtc_atomic_load_ptr(&ks->k[i].owner, xtc_mo_seq_cst))
			return XTC_E_INVAL;
	if (!xtc_atomic_cas_i32(&a->shutting_down, &expected, 1, xtc_mo_acq_rel,
	        xtc_mo_acquire))
		return XTC_E_INVAL;              /* one shutdown per app */
	/* From here to the end a kill of the calling proc is deferred.  The
	 * waits below park, and a caller unwound out of one would never
	 * reach the xtc_sup_stop and the halt: no second shutdown is
	 * admitted, so the app would run on with its children half asked.
	 * A child that ends the procs it owns when it is asked does exactly
	 * that to a request proc that called this. */
	masked = !xtc_pid_is_none(self) && xtc_mask_enter() == XTC_OK;

	(void)__os_clock_mono(&t0);
	memset(&r, 0, sizeof r);
	r.size = sizeof r;
	r.n_children = ks->n;

	/* 1-2. Cooperative phase: ask, then wait for return or exit.  A
	 * child at its mailbox_cap must still be asked, so the request takes
	 * CONTROL admission: one per child, and the CAS above admits one
	 * shutdown per app.  Only a dead child refuses it.
	 *
	 * A root supervisor that gave up may be draining the same children
	 * with its own, shorter bound (give_up_drain_ns): this drain takes
	 * that one over first, so the children get drain_ns. */
	__xtc_sup_keep_draining(a->root);
	xtc_atomic_store_i32(&ks->draining, 1, xtc_mo_seq_cst);
	for (i = 0; i < ks->n; i++) {
		xtc_pid_t v = xtc_atomic_pid_load(&ks->k[i].pid);
		/* XTC_CONTROL_BOUND: one per child per shutdown.  A child
		 * gone since is skipped by the force phase too. */
		if (!xtc_pid_is_none(v))
			(void)__xtc_send_control(
			    xtc_atomic_load_ptr(&ks->k[i].owner,
			        xtc_mo_seq_cst),
			    v, XTC_APP_SHUTDOWN_MSG,
			    sizeof XTC_APP_SHUTDOWN_MSG, NULL, XTC_MK_APP);
	}
	__wait_kids(a, t0 + drain_ns, 0);
	if ((rc = __os_calloc((size_t)ks->n + 1, 1, (void **)&forced)) != XTC_OK)
		forced = NULL;          /* report degrades to counts-by-mask */
	for (i = 0; i < ks->n; i++)
		if (!xtc_atomic_load_i32(&ks->k[i].returned, xtc_mo_seq_cst) &&
		    !__kid_gone(&ks->k[i])) {
			if (forced != NULL) forced[i] = 1;
			if (i < 64) r.forced_mask |= 1ULL << i;
		}

	/* 3-4. Stop restarts, force-cancel, wait for cleanup-complete. */
	(void)xtc_sup_stop(a->root);
	(void)__os_clock_mono(&now);
	__wait_kids(a, now + force_ns, 1);

	/* Exclusive classes; children past bit 63 are counted, not masked. */
	for (i = 0; i < ks->n; i++) {
		bit = (i < 64) ? (1ULL << i) : 0;
		if (!__kid_gone(&ks->k[i])) {
			r.n_survivors++;
			r.survivor_mask |= bit;
			r.forced_mask &= ~bit;
		} else if (forced != NULL ? forced[i] : (r.forced_mask & bit) != 0) {
			r.n_forced++;
		} else {
			r.n_drained++;
		}
	}
	if (forced != NULL) __os_free(forced);
	/* The children that did not leave are now REPORTED as survivors, so
	 * the supervisor must not keep waiting for them in its own exit path
	 * (up to 5 s): tell it to finish, and give it a moment to do so --
	 * it polls every 1 ms -- so it signals `stopped` before the loop is
	 * halted below and xtc_app_destroy's join can succeed. */
	(void)__xtc_sup_abandon_wait(a->root);
	for (i = 0; i < 50 && xtc_sup_alive(a->root); i++) {
		/* Callable from a proc OR a plain thread (xtc_app.3). */
		(void)__xtc_fiber_sleep(1LL * 1000 * 1000);
	}
	/* A survivor on a BORROWED loop can still run (and read its slot)
	 * after destroy; an owned loop/exec is freed with it. */
	if (r.n_survivors > 0 && !a->owns_loop && a->exec == NULL)
		a->leak_kids = 1;

	/* 5. Let xtc_app_run return. */
	(void)__os_clock_mono(&now);
	r.elapsed_ns = now - t0;
	if (out != NULL)
		memcpy((char *)out + sizeof out->size, (char *)&r + sizeof r.size,
		    sizeof r - sizeof r.size);
	/* Stop the loop/executor so xtc_app_run returns even if a survivor
	 * or some unsupervised proc keeps it busy.  A BORROWED loop with no
	 * survivor is left alone: it is the embedder's to stop, and a stop
	 * landing after its run ended would stick to its next run. */
	if (r.n_survivors > 0 || a->owns_loop || a->exec != NULL)
		__app_halt(a);
	/* A kill latched meanwhile unwinds the caller here: the shutdown
	 * is complete and its report written, but the call does not
	 * return. */
	if (masked)
		(void)xtc_mask_leave();
	return r.n_survivors == 0 ? XTC_OK : XTC_E_AGAIN;
}

/* ---- opt-in SIGTERM/SIGINT trigger ---- */
/*
 * xtc_app_drain_on_signal: a trigger the platform fires (a POSIX signal,
 * a Windows console control event or the CRT's SIGTERM) records a drain
 * request; a watcher proc on the app's loop notices it and starts
 * __drain_thread, which runs xtc_app_shutdown off every loop.  The
 * trigger does no app work.  One app per process is armed at a time
 * (g_sig_app, under g_sig_lock).
 */
static xtc_app_t       *g_sig_app;
static pthread_mutex_t  g_sig_lock = PTHREAD_MUTEX_INITIALIZER;

#if defined(_WIN32)
/*
 * Windows.  The console control handler runs on a thread the system
 * creates for it, and the CRT's SIGTERM handler on whichever thread
 * called raise(), so both may take a lock: they set g_sig_req and send
 * the watcher a one-byte message (a send wakes a parked receiver from
 * any thread) under g_sig_lock, which xtc_app_destroy also takes, so a
 * handler never touches a destroyed app and destroy waits out a
 * handler that is in flight.  The watcher reads g_sig_req; the message
 * only ends its wait early.  NB: nothing may call a console function
 * while holding g_sig_lock (see __drain_arm).
 */
static int              g_sig_req;
static xtc_pid_t        g_sig_watcher;
static void (*g_sig_old_term)(int);
static int              g_sig_console;     /* console handler installed */

/* Request the drain.  1 if an app is armed, 0 if not (a handler call
 * that raced xtc_app_destroy). */
static int
__drain_request(void)
{
	int armed;
	(void)__xtc_mtx_lock(&g_sig_lock);
	armed = g_sig_app != NULL;
	if (armed) {
		xtc_atomic_store_i32(&g_sig_req, 1, xtc_mo_release);
		/* XTC_USER_SEND_OK: g_sig_req carries the request; a refused
		 * byte only leaves the watcher to its 50 ms poll. */
		(void)xtc_send(g_sig_watcher, "", 1);
	}
	(void)__xtc_mtx_unlock(&g_sig_lock);
	return armed;
}

/* raise(SIGTERM): the CRT resets the disposition to SIG_DFL before it
 * calls a handler, so re-install while armed, or a second raise would
 * end the process. */
static void
__drain_sigterm(int sig)
{
	(void)sig;
	(void)__drain_request();
	(void)__xtc_mtx_lock(&g_sig_lock);
	if (g_sig_app != NULL)
		(void)signal(SIGTERM, __drain_sigterm);
	(void)__xtc_mtx_unlock(&g_sig_lock);
}

/*
 * Ctrl-C and Ctrl-Break: request the drain and report the event handled,
 * so the default handler does not end the process.  A console close or
 * a system shutdown ends the process as soon as any handler RETURNS, or
 * at the system's timeout (5 s for a close, SPI_GETHUNGAPPTIMEOUT); so
 * for those this handler never returns: the drain and whatever the
 * caller does after xtc_app_run run meanwhile, and the process ends
 * when main returns or the timeout passes.  A logoff is not taken: only
 * a service receives one, and a service must outlive a user's session.
 * Not armed (destroy won the race): not handled, as if never installed.
 */
static BOOL WINAPI
__drain_console(DWORD type)
{
	switch (type) {
	case CTRL_C_EVENT:
	case CTRL_BREAK_EVENT:
		return __drain_request() ? TRUE : FALSE;
	case CTRL_CLOSE_EVENT:
	case CTRL_SHUTDOWN_EVENT:
		if (!__drain_request())
			return FALSE;
		for (;;)
			Sleep(INFINITE);
	default:
		return FALSE;
	}
}

/* 1 (and the request consumed) if a trigger fired. */
static int
__drain_requested(void)
{
	return xtc_atomic_exchange_i32(&g_sig_req, 0, xtc_mo_acq_rel) != 0;
}

/* Wait up to 50 ms for a trigger: any message ends it. */
static void
__drain_wait(void)
{
	void *m;
	size_t sz;
	if (xtc_recv(&m, &sz, 50LL * 1000 * 1000) == XTC_OK)
		__os_free(m);
}
#else
/* Process-wide self-pipe, created once and never closed, so a handler
 * that fires late can never write into a closed or reused fd. */
static int              g_sig_pipe[2] = { -1, -1 };
static struct sigaction g_sig_old_term, g_sig_old_int;

/* Async-signal-safe: one write(2), errno preserved, nothing else. */
static void
__drain_sig_handler(int sig)
{
	int saved = errno;
	char b = 1;
	(void)sig;
	/* A full pipe (EAGAIN) already holds a pending request. */
	if (write(g_sig_pipe[1], &b, 1) < 0) { /* XTC_BLOCKING_OK: O_NONBLOCK */
	}
	errno = saved;
}

/* 1 if a signal wrote the pipe; drains it. */
static int
__drain_requested(void)
{
	char buf[16];
	return read(g_sig_pipe[0], buf, sizeof buf) > 0;  /* XTC_BLOCKING_OK: O_NONBLOCK */
}

/* Wait up to 50 ms for the pipe (or a message, which is dropped). */
static void
__drain_wait(void)
{
	uint32_t rev = 0;
	void *m;
	size_t sz;
	if (xtc_proc_wait_fd(g_sig_pipe[0], XTC_IO_READABLE,
	    50LL * 1000 * 1000, &rev) != XTC_OK && rev == 0)
		(void)xtc_proc_sleep(50LL * 1000 * 1000);   /* not parked */
	if ((rev & XTC_WAIT_MAILBOX) && xtc_recv(&m, &sz, 0) == XTC_OK)
		__os_free(m);
}

static int
__nonblock_cloexec(int fd)
{
	int fl = fcntl(fd, F_GETFL);   /* XTC_BLOCKING_OK: flag query */
	if (fl == -1 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) == -1)   /* XTC_BLOCKING_OK */
		return XTC_E_INTERNAL;
	fl = fcntl(fd, F_GETFD);       /* XTC_BLOCKING_OK */
	if (fl == -1 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) == -1)   /* XTC_BLOCKING_OK */
		return XTC_E_INTERNAL;
	return XTC_OK;
}
#endif

/* Runs the drain off every loop; xtc_app_run joins it. */
static void *
__drain_thread(void *arg)
{
	xtc_app_t *a = arg;
	(void)xtc_app_shutdown(a, a->sig_drain_ns, a->sig_force_ns,
	    a->sig_report);
	return NULL;
}

static void
__drain_watcher(void *arg)
{
	xtc_app_t *a = arg;
	for (;;) {
		if (xtc_atomic_load_i32(&a->shutting_down, xtc_mo_acquire) ||
		    !xtc_sup_alive(a->root))
			return;                      /* app is ending some other way */
		__drain_wait();
		if (__drain_requested()) {
			if (__os_thread_create(&a->sig_thr, __drain_thread,
			    a) == XTC_OK)
				xtc_atomic_store_i32(&a->sig_thr_started, 1,
				    xtc_mo_release);
			return;
		}
	}
}

/*
 * Arm the platform's triggers for `a`, under g_sig_lock.  XTC_OK, or
 * XTC_E_INTERNAL (nothing armed).
 */
static int
__drain_arm(xtc_app_t *a)
{
#if defined(_WIN32)
	void (*old)(int);
	/*
	 * The console handler is installed by the first arm and never
	 * removed.  Unarmed it returns FALSE, which passes every event on
	 * as a removed handler would, and keeping it means destroy never
	 * calls SetConsoleCtrlHandler while a handler may be running (a
	 * close handler never returns, and the documentation does not say
	 * whether removal waits for a running handler; if it did, a removal
	 * under g_sig_lock would deadlock with a handler waiting for it).
	 * No handler call can be in flight before the first install, so
	 * installing under g_sig_lock is safe.
	 */
	if (!g_sig_console) {
		if (!SetConsoleCtrlHandler(__drain_console, TRUE))
			return XTC_E_INTERNAL;
		g_sig_console = 1;
	}
	if ((old = signal(SIGTERM, __drain_sigterm)) == SIG_ERR)
		return XTC_E_INTERNAL;
	g_sig_old_term = old;
	g_sig_app = a;
#else
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = __drain_sig_handler;
	(void)sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	(void)sigaction(SIGTERM, &sa, &g_sig_old_term);
	(void)sigaction(SIGINT, &sa, &g_sig_old_int);
	g_sig_app = a;
#endif
	return XTC_OK;
}

#if !defined(_WIN32)
/*
 * In a child that xtc_osproc_spawn forked: SIGTERM and SIGINT do again
 * what they did before the drain was armed.  The child inherits the
 * handler and the pipe, so a signal meant for it asked the PARENT's app
 * to drain and left the child running.  The caller has every signal
 * blocked.  Async-signal-safe; takes no lock, which another thread of
 * the parent may have held at the fork.
 *
 * PUBLIC: void __xtc_app_forked __P((void));
 */
void
__xtc_app_forked(void)
{
	if (g_sig_app != NULL) {
		(void)sigaction(SIGTERM, &g_sig_old_term, NULL);
		(void)sigaction(SIGINT, &g_sig_old_int, NULL);
		g_sig_app = NULL;
	}
	/* The pipe is the parent's, and its numbers are about to be free:
	 * an app of the child's makes its own. */
	g_sig_pipe[0] = g_sig_pipe[1] = -1;
}
#endif

/* Undo __drain_arm, under g_sig_lock. */
static void
__drain_disarm(void)
{
#if defined(_WIN32)
	(void)signal(SIGTERM, g_sig_old_term);
	xtc_atomic_store_i32(&g_sig_req, 0, xtc_mo_relaxed);
#else
	(void)sigaction(SIGTERM, &g_sig_old_term, NULL);
	(void)sigaction(SIGINT, &g_sig_old_int, NULL);
#endif
	g_sig_app = NULL;
}

int
xtc_app_drain_on_signal(xtc_app_t *a, int64_t drain_ns, int64_t force_ns,
                        xtc_app_drain_report_t *report)
{
	xtc_pid_t wpid;
	int rc = XTC_OK;

	/* Owned loop/exec only: the watcher reads the app, and on a borrowed
	 * loop it could outlive xtc_app_destroy. */
	if (a == NULL || a->root == NULL || drain_ns < 0 || force_ns < 0 ||
	    (!a->owns_loop && a->exec == NULL) ||
	    (report != NULL && report->size < sizeof *report))
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&g_sig_lock);
	if (g_sig_app != NULL) { rc = XTC_E_INVAL; goto out; }
#if !defined(_WIN32)
	if (g_sig_pipe[0] < 0) {
		if (pipe(g_sig_pipe) != 0) { rc = XTC_E_INTERNAL; goto out; }
		if (__nonblock_cloexec(g_sig_pipe[0]) != XTC_OK ||
		    __nonblock_cloexec(g_sig_pipe[1]) != XTC_OK) {
			(void)close(g_sig_pipe[0]);
			(void)close(g_sig_pipe[1]);
			g_sig_pipe[0] = g_sig_pipe[1] = -1;
			rc = XTC_E_INTERNAL;
			goto out;
		}
	}
#endif
	while (__drain_requested())   /* drop a stale request */
		;
	a->sig_drain_ns = drain_ns;
	a->sig_force_ns = force_ns;
	a->sig_report = report;
	/* Arm, then spawn the watcher: a trigger in between waits for it (in
	 * the pipe, or in g_sig_req), and no watcher exists for an app whose
	 * arming failed, where it could take another app's request. */
	if ((rc = __drain_arm(a)) != XTC_OK)
		goto out;
	if ((rc = xtc_proc_spawn(a->loop, __drain_watcher, a, NULL,
	    &wpid)) != XTC_OK) {
		__drain_disarm();
		goto out;
	}
#if defined(_WIN32)
	g_sig_watcher = wpid;   /* the handlers wait for g_sig_lock */
#endif
	a->sig_armed = 1;
out:
	(void)__xtc_mtx_unlock(&g_sig_lock);
	return rc;
}

void
xtc_app_destroy(xtc_app_t *a)
{
	int joined = 1, idle;
	if (a == NULL) return;
	if (a->sig_armed) {
		(void)__xtc_mtx_lock(&g_sig_lock);
		__drain_disarm();
		(void)__xtc_mtx_unlock(&g_sig_lock);
	}
	/* The supervisor exits on its own fiber, so a join can end only
	 * while a thread runs its loop.  When none does and the loop is the
	 * app's own, nothing will run it again (the app was never run, or
	 * its loop was stopped under the supervisor): try once, and free
	 * the supervisor below, after its loop. */
	idle = (a->owns_loop || a->exec != NULL) &&
	    !xtc_atomic_load_i32(&a->loop->running, xtc_mo_acquire);
	/* Best-effort: if the supervisor is still alive we let the
	 * caller handle that.  Join with a generous timeout. */
	if (a->root != NULL &&
	    xtc_sup_join(a->root,
	        idle ? XTC_NOWAIT : 5LL * 1000 * 1000 * 1000) != XTC_OK)
		joined = 0;
	/* A supervisor that did not exit on a BORROWED loop can still run
	 * when the embedder next runs that loop, and its exit callback
	 * (__app_root_exited) and the reaper use the app and its registry:
	 * leak them rather than free them under it.  An owned loop or
	 * executor frees those procs below, unrun. */
	if (!joined && !a->owns_loop && a->exec == NULL)
		return;
	/* The registry outlives the loops: a proc freed with them (the
	 * reaper, frozen by the stop) holds it. */
	if (a->exec) xtc_exec_destroy(a->exec);
	if (a->loop && a->owns_loop) xtc_loop_destroy(a->loop);
	if (!joined && idle)
		__xtc_sup_loop_gone(a->root);
	if (a->reg)
		xtc_reg_destroy(a->reg);
	if (a->specs) __os_free(a->specs);
	/* A masked-forever survivor keeps a pointer into kids, so leak it in
	 * that case (bytes per child); free otherwise. */
	if (a->kids && !a->leak_kids) __os_free(a->kids);
	if (a->name) __os_free(a->name);
	__os_free(a);
}

xtc_loop_t *xtc_app_loop(const xtc_app_t *a)     { return a ? a->loop : NULL; }
xtc_exec_t *xtc_app_exec(const xtc_app_t *a)     { return a ? a->exec : NULL; }
xtc_reg_t  *xtc_app_registry(const xtc_app_t *a) { return a ? a->reg  : NULL; }

/* PUBLIC: xtc_supervisor_t *xtc_app_supervisor __P((const xtc_app_t *)); */
xtc_supervisor_t *
xtc_app_supervisor(const xtc_app_t *a)
{
	return a != NULL ? a->root : NULL;
}
