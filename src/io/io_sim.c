/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/io_sim.c
 *	Deterministic-simulation (DST) I/O backend.
 *
 *	There is no kernel poller: readiness for registered fds and file-
 *	AIO completions come from a scripted, in-process event store the
 *	test/scheduler drives, and the cross-thread wakeup is an in-process
 *	flag rather than a self-pipe or PostQueuedCompletionStatus.  This
 *	makes every I/O outcome a function of the seed/schedule, hence
 *	reproducible under replay.
 *
 *	Phase 2 (this file) provides the backend surface and inline file-
 *	AIO completion so single-fiber aio works in sim; the deterministic
 *	scheduler (a later phase) drives readiness events against the
 *	virtual clock.
 */

#include "xtc_int.h"

#if defined(XTC_IO_BACKEND_SIM)

#include "io_int.h"
#include "aio_int.h"      /* __xtc_aio_done_set: cross-thread completion flag */
#include "xtc_aio.h"
#include <sys/uio.h>
#include "sim_int.h"
#include "xtc_inject.h"     /* sim.aio.wake_after_done: opt-in buggify */
#include "xtc_dst_inject.h" /* DST bug-injection harness (no-op in prod) */
#include "fs_int.h"         /* __xtc_fs_ns: the xtc_aio namespace ops */

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

/* Per-fd registration (tag map) for readiness simulation. */
struct __xtc_sim_reg {
	int       fd;
	uint32_t  interest;
	void     *tag;
};

/* A scripted, pending simulated event due at a virtual-time stamp.
 * Readiness on a registered fd or a file-AIO completion. */
struct __xtc_sim_ev {
	int64_t   due_ns;     /* virtual time at which it becomes ready */
	int       fd;         /* readiness fd, or -1 for an AIO completion */
	uint32_t  revents;    /* readiness flags (XTC_IO_*) */
	void     *tag;        /* event tag */
	xtc_aio_t *aio;       /* non-NULL for an AIO completion */
	int       aio_res;    /* the result to publish on the aio at due time */
	int aio_done; /* done already published; only the WAKE is left */
	int aio_gone; /* the submitter left its wait: aio is a dead frame */
	/* Generic deferred callback (non-NULL for a deferred cross-loop
	 * message delivery driven by xtc_sim_net_latency_enable): invoked
	 * when the event becomes due instead of publishing readiness / an
	 * AIO. */
	void    (*cb)(void *);
	void (*cb_drop)(void *); /* releases cb_arg if cb never runs */
	void     *cb_arg;
	struct __xtc_sim_ev *next;
};

struct __xtc_sim_io {
	struct __xtc_sim_reg *regs;
	int                   n_reg;
	int                   cap_reg;
	struct __xtc_sim_ev  *events;     /* due-ordered pending events */
	int                   wakeup;     /* in-process wakeup flag */
};

/* ---- lifecycle ---- */

/* PUBLIC: int __xtc_io_backend_init __P((xtc_io_t *)); */
int
__xtc_io_backend_init(xtc_io_t *io)
{
	struct __xtc_sim_io *s;
	if (__os_calloc(1, sizeof *s, (void **)&s) != XTC_OK)
		return XTC_E_NOMEM;
	io->sim = s;
	return XTC_OK;
}

/* PUBLIC: void __xtc_io_backend_fini __P((xtc_io_t *)); */
void
__xtc_io_backend_fini(xtc_io_t *io)
{
	struct __xtc_sim_io *s = io->sim;
	struct __xtc_sim_ev *e, *n;
	if (s == NULL)
		return;
	for (e = s->events; e != NULL; e = n) {
		n = e->next;
		if (e->cb_drop != NULL)
			e->cb_drop(e->cb_arg);
		__os_free(e);
	}
	if (s->regs != NULL) __os_free(s->regs);
	__os_free(s);
	io->sim = NULL;
}

/* ---- fd registration ---- */

static struct __xtc_sim_reg *
sim_find(struct __xtc_sim_io *s, int fd)
{
	int i;
	for (i = 0; i < s->n_reg; i++)
		if (s->regs[i].fd == fd)
			return &s->regs[i];
	return NULL;
}

/* PUBLIC: int xtc_io_reg_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_reg_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	struct __xtc_sim_io *s;
	if (io == NULL || io->sim == NULL || fd < 0)
		return XTC_E_INVAL;
	s = io->sim;
	if (sim_find(s, fd) != NULL)
		return XTC_E_INVAL;            /* duplicate */
	if (s->n_reg == s->cap_reg) {
		int nc = s->cap_reg ? s->cap_reg * 2 : 16;
		void *p = NULL;
		if (__os_realloc(s->regs, sizeof(*s->regs) * (size_t)nc, &p)
		    != XTC_OK)
			return XTC_E_NOMEM;
		s->regs = p;
		s->cap_reg = nc;
	}
	s->regs[s->n_reg].fd = fd;
	s->regs[s->n_reg].interest = interest;
	s->regs[s->n_reg].tag = tag;
	s->n_reg++;
	return XTC_OK;
}

/* PUBLIC: int xtc_io_mod_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_mod_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	struct __xtc_sim_reg *r;
	if (io == NULL || io->sim == NULL)
		return XTC_E_INVAL;
	r = sim_find(io->sim, fd);
	if (r == NULL)
		return XTC_E_NOTFOUND;
	r->interest = interest;
	r->tag = tag;
	return XTC_OK;
}

/* PUBLIC: int xtc_io_del_fd __P((xtc_io_t *, int)); */
int
xtc_io_del_fd(xtc_io_t *io, int fd)
{
	struct __xtc_sim_io *s;
	int i;
	if (io == NULL || io->sim == NULL)
		return XTC_E_INVAL;
	s = io->sim;
	for (i = 0; i < s->n_reg; i++) {
		if (s->regs[i].fd == fd) {
			s->regs[i] = s->regs[--s->n_reg];   /* swap-remove */
			return XTC_OK;
		}
	}
	return XTC_E_NOTFOUND;
}

/* Non-io_uring backends: reg/del are kernel-synchronized (epoll) or
 * this backend keeps its own registry; the cross-loop deferred-
 * unregister that io_uring needs is a no-op passthrough here (the
 * caller is xtc_proc_wait_fd cleanup after a migration).  Provided so
 * the single caller links on every backend. */
/* No-op: only io_uring has a single-owner fds list + SQ ring that needs
 * an eagerly-recorded owner thread; this backend is kernel-synchronized
 * or keeps its own registry.  Provided so every backend links. */
void
__xtc_io_set_owner(xtc_io_t *io)
{
	(void)io;
}

int
__xtc_io_defer_del_fd(xtc_io_t *io, int fd)
{
	return xtc_io_del_fd(io, fd);
}

/*
 * Does a scheduled readiness (xtc_sim_fd_ready_at) apply to registration
 * r?  1 and its due time when one is scheduled for r's fd with a bit r's
 * interest asks for (HUP and ERR always count, as on every backend).
 */
static int
sim_fd_ready_match(const struct __xtc_sim_reg *r, int64_t *out_due)
{
	uint32_t rev = 0;
	if (!__xtc_sim_fd_ready(r->fd, out_due, &rev))
		return 0;
	return (rev & (r->interest | XTC_IO_HUP | XTC_IO_ERR)) != 0;
}

/* ---- wakeup (in-process flag) ---- */

int
__xtc_io_sim_wakeup_post(xtc_io_t *io)
{
	if (io == NULL || io->sim == NULL)
		return XTC_E_INVAL;
	io->sim->wakeup = 1;
	return XTC_OK;
}

/* PUBLIC: int64_t __xtc_io_sim_next_due __P((xtc_io_t *)); */
/*
 * The virtual-time stamp of the earliest pending sim event (readiness
 * or a deferred AIO completion), or -1 if none.  The deterministic
 * scheduler consults this so a loop whose only pending work is an
 * in-flight (deferred) AIO completion is not mistaken for deadlocked:
 * when no loop is otherwise runnable, the scheduler advances the
 * virtual clock to this stamp, making the completion due.  A pending
 * wakeup counts as due-now (0). */
int64_t
__xtc_io_sim_next_due(xtc_io_t *io)
{
	struct __xtc_sim_io *s;
	struct __xtc_sim_ev *e;
	int64_t best = -1;
	int i;
	if (io == NULL || io->sim == NULL)
		return -1;
	s = io->sim;
	/*
	 * Note: a bare wakeup flag is NOT reported as pending work.  In
	 * production a wakeup breaks a blocking io_poll; the DST sim
	 * scheduler never blocks in poll, and a cross-loop wake also pushes
	 * an XTC_INB_WAKE inbox message (which __sim_loop_runnable already
	 * sees), so the wakeup flag is redundant here.  Counting it would
	 * keep a loop perpetually "runnable" after its work drained -- the
	 * scheduler would never reach quiescence.  Only real pending events
	 * (readiness, deferred AIO completions) count. */
	for (e = s->events; e != NULL; e = e->next)
		if (best < 0 || e->due_ns < best)
			best = e->due_ns;
	/* A registration that a scheduled readiness (xtc_sim_fd_ready_at)
	 * matches is pending work at its due time.  Once due, poll delivers
	 * it, and the dispatch deletes the registration; a due readiness
	 * with no matching registration is not work. */
	for (i = 0; i < s->n_reg; i++) {
		int64_t due;
		if (sim_fd_ready_match(&s->regs[i], &due) &&
		    (best < 0 || due < best))
			best = due;
	}
	return best;
}

/*
 * Insert `ev` into the loop's due-ordered event list.  Normally this is
 * a stable insert at the due-order position.  Under swizzle
 * (xtc_sim_swizzle_enable), on a seeded XTC_SIM_RNG_IO coin the event is
 * placed one slot LATER than due order -- a legal reordering (the waiter
 * simply wakes after a sibling completion it would otherwise have
 * preceded) that explicitly explores completion/message-order
 * interleavings.  Deterministic: the coin is a seeded draw, so replay
 * holds.  A no-op (plain due-order insert) when swizzle is off.
 */
static void
sim_events_insert(struct __xtc_sim_io *s, struct __xtc_sim_ev *ev)
{
	struct __xtc_sim_ev **pp;
	for (pp = &s->events;
	    *pp != NULL && (*pp)->due_ns <= ev->due_ns;
	    pp = &(*pp)->next)
		;
	/* pp now points at the due-order slot.  Swizzle: if there is a
	 * following event, step one past it so `ev` is delivered after a
	 * peer it would otherwise precede. */
	{
		int sw = __xtc_sim_swizzle_pct();
		if (sw > 0 && *pp != NULL &&
		    (int)__xtc_sim_rng_range(XTC_SIM_RNG_IO, 1000) < sw)
			pp = &(*pp)->next;
	}
	ev->next = *pp;
	*pp = ev;
}

/* PUBLIC: int __xtc_io_sim_defer_cb __P((xtc_io_t *, int64_t, void (*)(void *), void (*)(void *), void *)); */
/*
 * Enqueue a generic callback to run at virtual time `due_ns` on this
 * loop's poll drain (in due order).  Used by the cross-loop message-
 * latency path (proc.c __mbox_deliver under xtc_sim_net_latency_enable): the
 * callback pushes the deferred envelope into the target mailbox and
 * fires the receiver's waker when it becomes due.  Because the event
 * sits on the target loop's event store, __xtc_io_sim_next_due reports
 * it, so the sim scheduler advances the clock to it and never mistakes
 * an in-flight delayed message for a deadlock.  drop(arg), if non-NULL,
 * runs instead of fn when the io is finalized with fn still pending (a
 * deferred envelope must be freed, and xtc_sim_external_begin's token
 * released, either way).
 */
int
__xtc_io_sim_defer_cb(xtc_io_t *io, int64_t due_ns, void (*fn)(void *),
    void (*drop)(void *), void *arg)
{
	struct __xtc_sim_io *s;
	struct __xtc_sim_ev *ev;
	if (io == NULL || io->sim == NULL || fn == NULL)
		return XTC_E_INVAL;
	s = io->sim;
	if (__os_calloc(1, sizeof *ev, (void **)&ev) != XTC_OK)
		return XTC_E_NOMEM;
	ev->due_ns = due_ns;
	ev->fd = -1;
	ev->cb = fn;
	ev->cb_drop = drop;
	ev->cb_arg = arg;
	sim_events_insert(s, ev);
	return XTC_OK;
}

int
__xtc_io_sim_wakeup_drain(xtc_io_t *io)
{
	if (io != NULL && io->sim != NULL)
		io->sim->wakeup = 0;
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_register_wakeup __P((xtc_io_t *, int)); */
int
__xtc_io_register_wakeup(xtc_io_t *io, int fd)
{
	(void)io; (void)fd;
	return XTC_OK;       /* no fd-based wakeup in sim */
}

/*
 * Read a deferred AIO completion's tag into e->tag: the reaper's one
 * read of the caller's xtc_aio_t besides the result and done stores.
 * A read of a frame whose submitter already left its wait (aio_gone,
 * see __xtc_io_sim_aio_release) is the use-after-return the native
 * reapers had (the tag read after the done store): report it and fail
 * the poll, which fails the sim run.  Returns 0, or -1 on that read.
 */
static int
sim_aio_tag(struct __xtc_sim_ev *e)
{
	if (e->aio_gone) {
		fprintf(stderr,
		    "xtc DST: aio reaper read a released "
		    "xtc_aio_t (its fiber had already left the wait)\n");
		return -1;
	}
	e->tag = e->aio->tag;
	return 0;
}

/* PUBLIC: void __xtc_io_sim_aio_release __P((xtc_io_t *, const xtc_aio_t *));
 */
/*
 * aio.c, when a native wait ends (done seen): the xtc_aio_t on that
 * fiber's stack dies with the return.  Mark every completion still
 * queued for it so a later read of it is caught (sim_aio_tag).  Only
 * the buggified "wake after done" leaves one queued.
 */
void
__xtc_io_sim_aio_release(xtc_io_t *io, const xtc_aio_t *a)
{
	struct __xtc_sim_ev *e;
	if (io == NULL || io->sim == NULL)
		return;
	for (e = io->sim->events; e != NULL; e = e->next)
		if (e->aio == a)
			e->aio_gone = 1;
}

/* ---- poll ---- */

/* Pop every event due at or before the current virtual time into the
 * caller's array; emit the wakeup if pending.  Never blocks: in sim the
 * scheduler (not poll) owns advancing the clock when nothing is ready. */
/* PUBLIC: int xtc_io_poll __P((xtc_io_t *, xtc_io_event_t *, int, int64_t, int *)); */
int
xtc_io_poll(xtc_io_t *io, xtc_io_event_t *events, int max,
            int64_t timeout_ns, int *n_out)
{
	struct __xtc_sim_io *s;
	int64_t now = 0;
	int idx = 0, i;
	struct __xtc_sim_ev **pp;

	(void)timeout_ns;   /* sim never blocks on a timeout */
	if (n_out != NULL)
		*n_out = 0;
	if (io == NULL || io->sim == NULL || events == NULL || max <= 0)
		return XTC_E_INVAL;
	s = io->sim;
	(void)__xtc_sim_vclock(&now);

	/* Wakeup first (coalesced, like the other backends). */
	if (s->wakeup && idx < max) {
		s->wakeup = 0;
		events[idx].tag = NULL;
		events[idx].flags = XTC_IO_WAKEUP;
		events[idx].fd = -1;
		idx++;
	}

	/* Scheduled readiness (xtc_sim_fd_ready_at) that is due: one event
	 * per matching registration, in registration order (a function of
	 * the run, so it replays).  The dispatch deletes the registration,
	 * so a waiter is reported once per park, like a one-shot poll. */
	for (i = 0; i < s->n_reg && idx < max; i++) {
		int64_t due;
		uint32_t rev = 0;
		if (!sim_fd_ready_match(&s->regs[i], &due) || due > now)
			continue;
		(void)__xtc_sim_fd_ready(s->regs[i].fd, &due, &rev);
#if !XTC_DST_BUG(XTC_DST_BUG_FDREADY_EDGE)
		events[idx].flags =
		    rev & (s->regs[i].interest | XTC_IO_HUP | XTC_IO_ERR);
#else
		/* planted bug: the readiness fires once, then is gone */
		events[idx].flags =
		    rev & (s->regs[i].interest | XTC_IO_HUP | XTC_IO_ERR);
		(void)xtc_sim_fd_ready_at(s->regs[i].fd, 0, 0);
#endif
		events[idx].tag = s->regs[i].tag;
		events[idx].fd = s->regs[i].fd;
		idx++;
	}

	/* Drain due events in due order. */
	pp = &s->events;
	while (*pp != NULL && idx < max) {
		struct __xtc_sim_ev *e = *pp;
		if (e->due_ns > now) {
			pp = &e->next;        /* not yet due; keep scanning */
			continue;
		}
		if (e->aio != NULL) {
			/* A deferred AIO completion: publish the (possibly
			 * fault-injected) result computed at submit time and
			 * wake the parked op.  Same order as the native
			 * reapers: copy the tag, then the done store is the
			 * LAST touch of e->aio (its frame dies once its fiber
			 * sees done). */
			if (!e->aio_done) {
#if XTC_DST_BUG(XTC_DST_BUG_AIO_TAG_AFTER_DONE)
				e->aio->res = e->aio_res;
				__xtc_aio_done_set(e->aio);
				e->aio_done = 1;
#else
				if (sim_aio_tag(e) < 0)
					return XTC_E_INTERNAL;
				e->aio->res = e->aio_res;
				/* Release: res before the flag, as the
				 * native reapers do. */
				__xtc_aio_done_set(e->aio);
				e->aio_done = 1;
#endif
				/*
				 * Buggify: the reaper stalls between the done
				 * store and the wake (a native reaper preempted
				 * there while the fiber, woken another way,
				 * runs on another thread).  Re-queue the event
				 * 1-50 us out: the WAKE goes out then, and the
				 * fiber may have seen done and left its wait
				 * meanwhile.  Opt-in by inject point so no
				 * other test's BUGGIFY stream moves.
				 */
				if (xtc_inject_has_attachment(
				        "sim.aio.wake_after_done") &&
				    XTC_SIM_BUGGIFY("io.aio.wake_after_done") &&
				    xtc_sim_buggify_fault(500)) {
					*pp = e->next;
					e->due_ns = now + 1000 +
					    (int64_t)__xtc_sim_rng_range(
					        XTC_SIM_RNG_BUGGIFY, 49000);
					sim_events_insert(s, e);
					continue;
				}
			}
#if XTC_DST_BUG(XTC_DST_BUG_AIO_TAG_AFTER_DONE)
			if (sim_aio_tag(e) < 0)
				return XTC_E_INTERNAL;
#endif
			events[idx].tag = e->tag;
			events[idx].flags = XTC_IO_AIO;
			events[idx].fd = -1;
			idx++;
		} else if (e->cb != NULL) {
			/* A deferred cross-loop message delivery (net latency):
			 * run the callback now (it pushes the envelope into the
			 * target mailbox and fires the recv waker).  It does not
			 * occupy a caller event slot -- the waker it fires enqueues
			 * the parked receiver directly. */
			void (*cb)(void *) = e->cb;
			void *cb_arg = e->cb_arg;
			*pp = e->next;
			__os_free(e);
			cb(cb_arg);
			continue;
		} else {
			events[idx].tag = e->tag;
			events[idx].flags = e->revents;
			events[idx].fd = e->fd;
			idx++;
		}
		*pp = e->next;
		__os_free(e);
	}

	if (n_out != NULL)
		*n_out = idx;
	return XTC_OK;
}

/* ---- file AIO ---- */

/* sim_aio_perform's answer for an op the backend does not have. */
#define SIM_AIO_BADOP INT32_MIN
static int sim_aio_perform(xtc_aio_t *a);
static void sim_aio_finish(xtc_io_t *io, xtc_aio_t *a, int res);

/* PUBLIC: int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *)); */
int
xtc_io_aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	int res;

	if (io == NULL || !__XTC_AIO_OK(a))
		return XTC_E_INVAL;
	if ((res = sim_aio_perform(a)) == SIM_AIO_BADOP)
		return XTC_E_INVAL;
	sim_aio_finish(io, a, res);
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_aio_submit_chain __P((xtc_io_t *, xtc_aio_t *, int, int)); */
/*
 * A linked chain (xtc_aio_submitn): the ops run in order now, as the
 * device would run them, each only after the one before it moved all its
 * bytes (or synced); once one falls short, fails or draws a seeded
 * fault, the rest complete with -ECANCELED without touching the file,
 * which is what IOSQE_IO_LINK does.  Each completion is then delivered
 * as a scalar op's is, deferred by a seeded latency when faults are on.
 */
int
__xtc_io_aio_submit_chain(xtc_io_t *io, xtc_aio_t *as, int n, int flush)
{
	int i, res, broken = 0;

	(void)flush;   /* every op runs at submit here */
	if (io == NULL || as == NULL || n < 1)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++)
		if (!__XTC_AIO_OK(&as[i]) || as[i].op < XTC_AIO_PREAD ||
		    as[i].op > XTC_AIO_FDATASYNC)
			return XTC_E_INVAL;
	for (i = 0; i < n; i++) {
		res = broken ? -ECANCELED : sim_aio_perform(&as[i]);
#if XTC_DST_BUG(XTC_DST_BUG_AIO_LINK_IGNORED)
		res = sim_aio_perform(&as[i]);   /* planted: no chain */
#endif
		if (res < 0 || ((as[i].op == XTC_AIO_PREAD ||
		    as[i].op == XTC_AIO_PWRITE) && (uint32_t)res < as[i].len))
			broken = 1;
		sim_aio_finish(io, &as[i], res);
	}
	return XTC_OK;
}

/*
 * One op against the real fd, with the seeded faults applied: the raw
 * result (a byte count, or a negative errno), or SIM_AIO_BADOP for an
 * op the backend does not have.
 */
static int
sim_aio_perform(xtc_aio_t *a)
{
	ssize_t n = 0;
	int res;

	/*
	 * Perform the real I/O against the real fd now (a sim run still
	 * operates on real files), computing the result.  Then either
	 * complete INLINE (the default -- single-fiber sim AIO works with
	 * no scheduler), or, when sim I/O faults are enabled, DEFER the
	 * completion to now + a seeded latency and optionally fault the
	 * result -- so the completion ORDER across concurrent ops becomes
	 * part of the replayable schedule and the fiber genuinely parks.
	 */
	switch (a->op) {
	case XTC_AIO_PREAD:
		n = pread(a->fd, a->buf, a->len, (off_t)a->off);  /* XTC_BLOCKING_OK: sim inline file op */
		res = n < 0 ? -errno : (int)n;
		/* Stale read: on a seeded coin, replace the just-read bytes
		 * with a PRIOR durable version of this exact (fd,off) -- the
		 * bytes are well-formed but out of date, so recovery/cache
		 * code that skips a version/LSN check accepts stale data. */
		if (res > 0)
			(void)__xtc_sim_io_stale_read(a->fd, a->off, a->buf, res);
		/* Corrupt read: silently bit-flip one returned byte.  The
		 * bytes on disk are fine; the caller receives one bad byte a
		 * checksum must catch -- FDB's corrupt-read fault class. */
		if (res > 0) {
			int fb = __xtc_sim_io_flip_byte(res);
			if (fb >= 0)
				((unsigned char *)a->buf)[fb] ^= 0x40;
		}
		break;
	case XTC_AIO_PWRITE: {
		/* Disk-full: on a seeded coin the whole write fails ENOSPC
		 * (nothing persists), before the torn-write model -- a hard
		 * error the caller must degrade on, not a silent short tail. */
		if (__xtc_sim_io_enospc()) {
			res = -ENOSPC;
			break;
		}
		/* Stale-data model: before overwriting, snapshot the CURRENT
		 * (about-to-be-superseded) bytes at this offset into the ring,
		 * so a later seeded stale read can return this now-prior
		 * version.  Cheap no-op unless stale injection is armed. */
		__xtc_sim_io_stale_record(a->fd, a->off, (int)a->len);
		/* Torn write: persist only a seeded prefix of the buffer but
		 * still report FULL success -- exactly a torn page.  Untorn
		 * (the default) writes the whole buffer.  Reporting a->len
		 * keeps the caller believing the write succeeded, leaving the
		 * missing tail bytes as whatever was on disk (latent bad data
		 * a checksum on read-back must catch). */
		int persist = __xtc_sim_io_torn_prefix((int)a->len);
		__xtc_sim_io_sect_before(a->fd, a->off, (uint64_t)persist);
		n = pwrite(a->fd, a->buf, (size_t)persist, (off_t)a->off); /* XTC_BLOCKING_OK: sim inline file op */
		if (n > 0)
			__xtc_sim_io_wb_wrote(a->fd, a->off + (uint64_t)n);
		if (n > 0)
			__xtc_sim_io_file_wrote(a->fd, a->off + (uint64_t)n);
		if (n > 0)
			__xtc_sim_io_dsync_wrote(a->fd, a->off, (uint64_t)n);
		if (n < 0)
			res = -errno;
		else if (persist < (int)a->len)
			res = (int)a->len;   /* torn: report full despite short persist */
		else
			res = (int)n;
		break;
	}
	case XTC_AIO_FSYNC:
	case XTC_AIO_FDATASYNC:
		/* The seeded EIO is drawn before the sync, and a failed sync
		 * makes nothing durable: on Linux a failed fsync can drop the
		 * dirty pages, so a caller that ignores the EIO must lose the
		 * data in the crash models (the write-back extents, the per-file
		 * extents and the namespace journal all stay as they were). */
		if (__xtc_sim_io_should_fault()) {
			res = -EIO;
			break;
		}
#if defined(__APPLE__)
		res = fsync(a->fd) == 0 ? 0 : -errno;
#else
		res = (a->op == XTC_AIO_FSYNC ? fsync(a->fd) :
		    fdatasync(a->fd)) == 0 ? 0 : -errno;
#endif
		if (res == 0) {
			__xtc_sim_io_wb_synced(a->fd);
			__xtc_sim_io_file_synced(a->fd);
			__xtc_sim_io_ns_synced(a->fd);
			__xtc_sim_io_sect_synced(a->fd);
		}
		break;
	case XTC_AIO_PREADV:
		n = preadv(a->fd, (const struct iovec *)a->iov, a->iovcnt,
		    (off_t)a->off);  /* XTC_BLOCKING_OK: sim inline file op */
		res = n < 0 ? -errno : (int)n;
		break;
	case XTC_AIO_PWRITEV: {
		const struct iovec *v = (const struct iovec *)a->iov;
		uint64_t tot = 0;
		int i;
		for (i = 0; i < a->iovcnt; i++)
			tot += (uint64_t)v[i].iov_len;
		__xtc_sim_io_sect_before(a->fd, a->off, tot);
		n = pwritev(a->fd, (const struct iovec *)a->iov, a->iovcnt,
		    (off_t)a->off); /* XTC_BLOCKING_OK: sim inline file op */
		res = n < 0 ? -errno : (int)n;
		if (n > 0)
			__xtc_sim_io_file_wrote(a->fd, a->off + (uint64_t)n);
		if (n > 0)
			__xtc_sim_io_dsync_wrote(a->fd, a->off, (uint64_t)n);
		break;
	}
	default:
		return SIM_AIO_BADOP;
	}

	/*
	 * Seeded fault (only when I/O faults are enabled).  A read/write
	 * that transferred >1 byte may be reported SHORT (a partial
	 * transfer the caller must handle by re-issuing the remainder).
	 * Real bytes already moved; the fault is in what we REPORT, which
	 * is exactly how a short read presents to a caller.  (The
	 * fsync/fdatasync EIO is drawn above, before the sync.)
	 */
	if (res > 0 && (a->op == XTC_AIO_PREAD || a->op == XTC_AIO_PWRITE) &&
	    __xtc_sim_io_should_fault()) {
		res = 1 + (int)__xtc_sim_rng_range(XTC_SIM_RNG_IO, (uint64_t)res);
	}
	return res;
}

/* Deliver an op's result: inline, or at a seeded due time when faults
 * are on (see xtc_io_aio_submit). */
static void
sim_aio_finish(xtc_io_t *io, xtc_aio_t *a, int res)
{
	if (__xtc_sim_io_faults_active() && a->tag != NULL && io->sim != NULL) {
		/* Defer: enqueue a completion at now + seeded latency, in due
		 * order, and leave a->done == 0 so the fiber parks.  The drain
		 * path publishes a->res = aio_res and wakes a->tag. */
		struct __xtc_sim_io *s = io->sim;
		struct __xtc_sim_ev *ev;
		int64_t now = 0;
		if (__os_calloc(1, sizeof *ev, (void **)&ev) == XTC_OK) {
			int64_t extra = 0;
			(void)__xtc_sim_vclock(&now);
			/* Buggify: under DST, DEFER this AIO completion an
			 * EXTRA tick beyond its seeded latency.  A later
			 * completion is always legal (the fiber is parked
			 * awaiting it and simply wakes later), so this widens
			 * the completion-order interleaving deterministically
			 * -- FDB's "slow disk" pessimal path.  Per-call
			 * BUGGIFY-stream coin, so it never perturbs unrelated
			 * tests.  A no-op in production. */
			if (XTC_SIM_BUGGIFY("io.aio.slow_completion") &&
			    xtc_sim_buggify_fault(250))
				extra = 5000;   /* +5us */
			ev->due_ns = now + __xtc_sim_io_latency() + extra;
			ev->fd = -1;
			ev->aio = a;
			ev->aio_res = res;
			sim_events_insert(s, ev);
			return;
		}
		/* calloc failed -- fall through to inline completion. */
	}

	a->res = res;
	__xtc_aio_done_set(a);
}

/* PUBLIC: int __xtc_io_send_zc __P((xtc_io_t *, xtc_aio_t *)); */
/*
 * No zero-copy send under the simulator: xtc_net_send_zc copies, so a
 * seeded run never depends on when a kernel notification arrives.
 */
int
__xtc_io_send_zc(xtc_io_t *io, xtc_aio_t *a)
{
	(void)io;
	(void)a;
	return XTC_E_NOSYS;
}

/* ---- namespace ops (xtc_aio_open_fd / stat / rename / unlink) ---- */

/* PUBLIC: int __xtc_io_aio_submit_ns __P((xtc_io_t *, xtc_aio_t *)); */
/*
 * The deterministic model of a namespace op.  It runs against the real
 * file system at submit time, as the data ops do, and the run's seeded
 * I/O fault model decides three things: whether the op fails with EIO,
 * whether a failed op took effect first (POSIX leaves the state after
 * an EIO from rename or unlink unspecified, and a journal write error
 * can leave the change made: xtc_sim_io_ns_eio_applied_enable sets that
 * share; otherwise a failed op changed nothing), and when the
 * completion arrives (a seeded latency, so several namespace ops in
 * flight complete in a replayable order).  A create, rename or unlink
 * that took effect goes into the namespace crash model
 * (xtc_sim_io_ns_enable), which undoes those no directory fsync made
 * durable.  With faults off the op completes inline.
 */
int
__xtc_io_aio_submit_ns(xtc_io_t *io, xtc_aio_t *a)
{
	struct __xtc_fs_ns *ns;
	struct __xtc_sim_ev *ev;
	int64_t now = 0;
	int res, kind, failed, applied;

	if (io == NULL || a == NULL || (ns = a->buf) == NULL ||
	    ns->op == __XTC_FS_NS_DIRREAD)
		return XTC_E_NOSYS;
	kind = ns->op == __XTC_FS_NS_RENAME ? XTC_SIM_NS_RENAME :
	    ns->op == __XTC_FS_NS_UNLINK    ? XTC_SIM_NS_UNLINK :
	    ns->op == __XTC_FS_NS_OPEN      ? XTC_SIM_NS_CREATE :
	                                      0;
	failed = __xtc_sim_io_faults_active() && __xtc_sim_io_should_fault();
	applied = !failed || __xtc_sim_io_ns_eio_applies();
	res = -EIO;
	if (applied) {
		if (kind != 0)
			__xtc_sim_io_ns_before(kind, ns->path, ns->path2);
		res = __xtc_fs_ns_exec(ns);
		if (res >= 0 && ns->op == __XTC_FS_NS_OPEN)
			__xtc_sim_io_file_open(res, ns->path, ns->created,
			    (ns->flags & XTC_FS_TRUNC) != 0);
		else if (res >= 0 && (ns->op == __XTC_FS_NS_RENAME ||
		    ns->op == __XTC_FS_NS_UNLINK))
			__xtc_sim_io_file_renamed(ns->path, ns->path2);
		if (res >= 0 && kind != 0 &&
		    (kind != XTC_SIM_NS_CREATE || ns->created))
			__xtc_sim_io_ns_done(kind, ns->path, ns->path2);
		/* Applied, then failed: an opened fd is not the caller's. */
		if (failed && res >= 0) {
			if (ns->op == __XTC_FS_NS_OPEN)
				(void)close(res);
			res = -EIO;
		}
	}
	if (__xtc_sim_io_faults_active() && a->tag != NULL &&
	    io->sim != NULL &&
	    __os_calloc(1, sizeof *ev, (void **)&ev) == XTC_OK) {
		(void)__xtc_sim_vclock(&now);
		ev->due_ns = now + __xtc_sim_io_latency();
		ev->fd = -1;
		ev->aio = a;
		ev->aio_res = res;
		a->done = 0;
		a->res = 0;
		sim_events_insert(io->sim, ev);
		return XTC_OK;
	}
	a->res = res;
	__xtc_aio_done_set(a);
	return XTC_OK;
}

#endif /* XTC_IO_BACKEND_SIM */
