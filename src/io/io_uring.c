/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/io_uring.c
 *	The Linux io_uring backend.  Maps the readiness-style xtc_io
 *	contract onto io_uring's completion model using IORING_OP_POLL_ADD
 *	with POLL_MULTISHOT so a single SQE delivers many CQEs as the fd
 *	repeatedly becomes ready.
 *
 *	M6 ships this as the preferred Linux backend when liburing is
 *	available at configure time.  The internal data structures
 *	parallel the epoll backend; tags travel via the SQE's user_data.
 */

#define _GNU_SOURCE

#include "xtc_int.h"

#if defined(XTC_IO_BACKEND_URING)

#include "io_int.h"
#include "xtc_runtime.h"
#include "xtc_tail.h"    /* xtc_pid_t, XTC_TAIL_REAP */
#include "tail_int.h"   /* XTC_TAIL_REAP: the CQE-consumed event */
#include "aio_int.h"      /* __xtc_aio_done_set: cross-thread completion flag */
#include "xtc_inject.h"   /* io.uring.sq_full / sqe_reserved test hooks */
#include "preempt_int.h"  /* __xtc_unsafe_*, __xtc_mtx_* (preemption) */
#include "fs_int.h"       /* __xtc_fs_ns: the xtc_aio namespace ops */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <liburing.h>
#include <poll.h>
#include <sys/mman.h>

#define WAKEUP_INTEREST  POLLIN

/*
 * io-wq worker cap.  Each io_uring ring has a kernel io-wq worker pool
 * (bounded + unbounded); with flags=0 and no cap the BOUNDED pool
 * defaults to ~max(nr_online_cpus, 4) workers PER RING.  A libxtc
 * executor creates one ring per carrier loop, so on a big box
 * (N carriers x M cores) the process accumulates N*M kernel io-wq
 * threads -- thousands on a 192-core host -- which sit idle but still
 * cost the CFS load balancer (update_sg_lb_stats) real CPU walking
 * their runqueues.  A carrier ring does socket poll + a bounded amount
 * of file AIO; it does not need per-cpu io-wq breadth.  Cap it.
 *
 * values[0] = bounded max, values[1] = unbounded max (0 = leave the
 * kernel default for that class).  Process-global, read once per ring
 * at init; settable before the executor starts via
 * xtc_runtime_set_iowq_workers.  0 for a field means "leave kernel
 * default"; the shipped default caps the BOUNDED pool (the one that
 * scales with nr_cpus) to a small value and leaves unbounded alone.
 * On kernels without the register op (< 5.15) the call returns ENOSYS
 * and we silently keep the old behavior.
 */
#define XTC_IOWQ_BOUND_DEFAULT   4u   /* per-ring bounded io-wq cap */
static unsigned __xtc_iowq_bound = XTC_IOWQ_BOUND_DEFAULT;
static unsigned __xtc_iowq_unbound = 0u; /* 0 = kernel default */

/*
 * PUBLIC: void xtc_runtime_set_iowq_workers __P((unsigned, unsigned));
 *
 * Set the per-ring io_uring io-wq worker caps applied to every ring
 * created afterward: bound = bounded-work workers (the ones that scale
 * with nr_cpus and cause the thread explosion on big boxes), unbound =
 * unbounded-work workers.  0 for either leaves the kernel default for
 * that class.  Must be called before xtc_exec_run / xtc_loop_run
 * creates the rings.  A no-op effect on kernels lacking the register
 * operation.
 */
XTC_API void
xtc_runtime_set_iowq_workers(unsigned bound, unsigned unbound)
{
	xtc_atomic_store_u32(&__xtc_iowq_bound, bound, xtc_mo_relaxed);
	xtc_atomic_store_u32(&__xtc_iowq_unbound, unbound, xtc_mo_relaxed);
}

/* PUBLIC: void xtc_runtime_get_iowq_workers __P((unsigned *, unsigned *)); */
XTC_API void
xtc_runtime_get_iowq_workers(unsigned *out_bound, unsigned *out_unbound)
{
	if (out_bound != NULL)
		*out_bound =
		    xtc_atomic_load_u32(&__xtc_iowq_bound, xtc_mo_relaxed);
	if (out_unbound != NULL)
		*out_unbound =
		    xtc_atomic_load_u32(&__xtc_iowq_unbound, xtc_mo_relaxed);
}

extern int __xtc_io_drain_wakeup(xtc_io_t *io);

/*
 * Registrations are indexed by fd (io->tab), so reg/mod/del are O(1).
 * They were a linked list walked on every call, and xtc_proc_wait_fd
 * does a reg and a del per park: with 30k idle connections an echo
 * server fell from 133k to 3.3k round trips/s, with the conn fiber in
 * this lookup in 12 of 12 gdb samples.
 */
static struct __xtc_uring_fd *
__find_fd(xtc_io_t *io, int fd)
{
	return (fd >= 0 && fd < io->tab_cap) ? io->tab[fd] : NULL;
}

/* Make io->tab[fd] addressable.  Grows by doubling; new slots are NULL. */
static int
__tab_reserve(xtc_io_t *io, int fd)
{
	struct __xtc_uring_fd **nt, **nl;
	unsigned char *ni;
	int ncap, rc;

	if (fd < io->tab_cap)
		return XTC_OK;
	ncap = io->tab_cap > 0 ? io->tab_cap : 64;
	while (ncap <= fd) {
		if (ncap > INT_MAX / 2)
			return XTC_E_RESOURCE;
		ncap *= 2;
	}
	/* ltab and idle first: a failure then leaves tab (and tab_cap) as
	 * they were, and a grown side table is harmless. */
	if ((rc = __os_realloc(io->ltab, (size_t)ncap * sizeof *nl,
	    (void **)&nl)) != XTC_OK)
		return rc;
	memset(nl + io->tab_cap, 0,
	    (size_t)(ncap - io->tab_cap) * sizeof *nl);
	io->ltab = nl;
	if ((rc = __os_realloc(io->idle, (size_t)ncap, (void **)&ni)) != XTC_OK)
		return rc;
	memset(ni + io->tab_cap, 0, (size_t)(ncap - io->tab_cap));
	io->idle = ni;
	if ((rc = __os_realloc(io->tab, (size_t)ncap * sizeof *nt,
	    (void **)&nt)) != XTC_OK)
		return rc;
	memset(nt + io->tab_cap, 0,
	    (size_t)(ncap - io->tab_cap) * sizeof *nt);
	io->tab = nt;
	io->tab_cap = ncap;
	return XTC_OK;
}

/*
 * Lingering nodes (see linger in io_int.h): deleted while their one-shot
 * poll was still armed, kept so that a re-registration of the same
 * socket can adopt the poll instead of cancelling it and arming a new
 * one.  Linked on io->lingers and indexed by fd in io->ltab.
 */
static void
__linger_link(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	uf->linger = 1;
	uf->lprev = NULL;
	uf->lnext = io->lingers;
	if (io->lingers != NULL)
		io->lingers->lprev = uf;
	io->lingers = uf;
	io->ltab[uf->fd] = uf;
	io->n_lingers++;
}

static void
__linger_unlink(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	if (uf->lprev != NULL)
		uf->lprev->lnext = uf->lnext;
	else
		io->lingers = uf->lnext;
	if (uf->lnext != NULL)
		uf->lnext->lprev = uf->lprev;
	if (io->ltab[uf->fd] == uf)
		io->ltab[uf->fd] = NULL;
	uf->lnext = uf->lprev = NULL;
	uf->linger = 0;
	io->n_lingers--;
}

static void __zombie_link(xtc_io_t *, struct __xtc_uring_fd *);
static void __node_kick(xtc_io_t *, struct __xtc_uring_fd *);
static void __fd_identity(int, uint64_t *, uint64_t *);

/*
 * Cancel every lingering node nobody adopted.  Called at the top of each
 * poll, so a linger lives at most until its loop polls again: a fiber
 * that re-parks on its socket does so within the same run (del and reg
 * with no poll between), and anything else -- the connection is being
 * closed -- must not keep the socket's file pinned by our poll for long.
 */
static void
__linger_cancel_all(xtc_io_t *io)
{
	struct __xtc_uring_fd *uf;

	while ((uf = io->lingers) != NULL) {
		__linger_unlink(io, uf);
		__zombie_link(io, uf);
		__node_kick(io, uf);   /* sends, or queues, the cancel */
	}
}

/* Drop every lingering node without a cancel (their ring is gone). */
static void
__linger_free_all(xtc_io_t *io)
{
	struct __xtc_uring_fd *uf;

	while ((uf = io->lingers) != NULL) {
		__linger_unlink(io, uf);
		uf->armed = 0;
		if (!uf->pending)
			__os_free(uf);
	}
}

static void
__zombie_link(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	uf->prev = NULL;
	uf->next = io->zombies;
	if (io->zombies != NULL)
		io->zombies->prev = uf;
	io->zombies = uf;
	io->n_zombies++;
}

static void
__zombie_unlink(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	if (uf->prev != NULL)
		uf->prev->next = uf->next;
	else
		io->zombies = uf->next;
	if (uf->next != NULL)
		uf->next->prev = uf->prev;
	uf->next = uf->prev = NULL;
	io->n_zombies--;
}

static short
__interest_to_pollmask(uint32_t interest)
{
	short m = 0;
	if (interest & XTC_IO_READABLE) m |= POLLIN;
	if (interest & XTC_IO_WRITABLE) m |= POLLOUT;
	return m;
}

static uint32_t
__pollres_to_flags(uint32_t res)
{
	uint32_t f = 0;
	if (res & POLLIN)  f |= XTC_IO_READABLE;
	if (res & POLLOUT) f |= XTC_IO_WRITABLE;
	if (res & POLLHUP) f |= XTC_IO_HUP;
	if (res & POLLERR) f |= XTC_IO_ERR;
	if (res & POLLNVAL) f |= XTC_IO_ERR;
	return f;
}

#include <stdio.h>     /* the single-issuer / io_fini reports below */
#include <stdlib.h>    /* abort */

/*
 * Every SQ submit goes through here so the DIAGNOSTIC single-issuer
 * check lives in exactly ONE place instead of nine.
 *
 * The invariant: a ring is created on one thread (xtc_loop_create's
 * caller, which for an executor is the exec-init thread) and submitted
 * to only by its owner, the thread that polls it (__own makes the caller
 * the owner on every entry point, so this holds by construction).  The
 * creator submits nothing: the wakeup POLL_ADD is queued at init and
 * armed by the first poll (see __xtc_io_register_wakeup).  A submit from
 * any other thread would be a data race on the single-producer SQ, the
 * same shape as the eight fixed cross-loop defects.
 *
 * Zero cost in a normal build; XTC_DIAGNOSTIC turns it into an immediate,
 * located abort.
 */
static uint64_t __self_tok(void);

static void
__owner_check(xtc_io_t *io)
{
#if defined(XTC_DIAGNOSTIC)
	if (xtc_atomic_load_u64(&io->owner_tok, xtc_mo_acquire) !=
	    __self_tok()) {
		fprintf(stderr, "XTC DIAGNOSTIC: io_uring SQ submit from a "
		    "non-owner thread (io=%p): the submission queue is "
		    "single-producer and this ring already has an owner. "
		    "A cross-thread submit corrupts the SQ.\n", (void *)io);
		abort();
	}
#else
	(void)io;
#endif
}

static void __submit_note(xtc_io_t *, int, unsigned);
static void __aio_queued_trim(xtc_io_t *);

static int
__ring_submit(xtc_io_t *io)
{
	int rc;
	unsigned queued;

	__owner_check(io);
	queued = io_uring_sq_ready(&io->ring);
	if (queued > 0)
		io->n_enter_submit++;
	rc = io_uring_submit(&io->ring);
	__aio_queued_trim(io);
	__submit_note(io, rc, queued);
	return rc;
}

/* After a submit: whatever left the SQ is in the kernel.  The SQ is
 * FIFO, so the AIO still queued is at most what is still in the SQ. */
static void
__aio_queued_trim(xtc_io_t *io)
{
	unsigned left = io_uring_sq_ready(&io->ring);

	if ((unsigned)io->n_aio_queued > left)
		io->n_aio_queued = (int)left;
}

/* Record a submit of `queued` SQEs that returned rc, if it fell short. */
static void
__submit_note(xtc_io_t *io, int rc, unsigned queued)
{
	/*
	 * A submit that does not reach the kernel leaves any fiber parked on
	 * one of these SQEs waiting for a completion that will never be
	 * posted -- indistinguishable, from the reap side, from a completion
	 * that vanished.  Every caller here historically discarded this rc.
	 * Record the failure so the absence has an explanation.
	 *
	 * BOTH failure shapes count, and the second is the subtle one:
	 * io_uring_submit returns a NEGATIVE errno, or the NUMBER of SQEs it
	 * consumed -- which can be FEWER than were queued.  A short submit is
	 * a positive return, so a `rc < 0` test alone reports success while
	 * some SQE never reached the kernel.  That is precisely the state a
	 * consumer is looking at (SUBMIT recorded, no completion, no
	 * SUBMIT_FAIL), so leaving it invisible would let this instrument
	 * exonerate the very path under suspicion.
	 */
	if (__xtc_tail_on(XTC_TAIL_SCHED) &&
	    (rc < 0 || (unsigned)rc < queued)) {
		xtc_pid_t lp;
		memset(&lp, 0, sizeof lp);
		lp.loop_id = io->tail_loop_id;
		/*
		 * detail: the negated errno for an error, or -- for a short
		 * submit, which has no errno -- the count left behind, offset
		 * by XTC_TAIL_SHORT_SUBMIT_BASE so the two cannot be
		 * confused with each other.
		 */
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_SUBMIT_FAIL, lp,
		    rc < 0 ? (uint64_t)(unsigned int)-rc :
		    (uint64_t)XTC_TAIL_SHORT_SUBMIT_BASE +
		    (uint64_t)(queued - (unsigned)rc));
	}
}

/*
 * Submission is DEFERRED.  A producer (xtc_io_reg_fd / _mod_fd / _del_fd,
 * xtc_io_aio_submit) prepares its SQE and leaves it in the SQ; the next
 * xtc_io_poll hands everything queued to the kernel in the same
 * io_uring_enter that waits for completions (__submit_wait).  N fibers
 * that each park on an fd or an aio in one loop turn cost one enter, not
 * N + 1: uringscope measured ~1 SQE per enter on every workload when each
 * producer submitted its own (scripts/uring-gate.sh).
 *
 * Nothing waits on an SQE that is still queued, because every poll
 * submits before it waits or reaps: a completion can only be reaped by a
 * poll, and the poll that reaps it is preceded by the submit.  The cost
 * would be start latency for file AIO, so a producer submits at once
 * when none of this ring's AIO is in flight (the device would otherwise
 * idle: a lone read, a WAL fdatasync), and only an op queued behind
 * others in flight waits for the poll or for __xtc_io_flush, which the
 * loop calls after a fiber yields and every IO_SUBMIT_QUANTUM runs.  A
 * full SQ is submitted by __get_sqe.  Readiness (POLL_ADD / POLL_REMOVE)
 * loses nothing by waiting: a poll is level-checked when it is armed.
 *
 * liburing before 2.4 waits the timeout a second time after a submit
 * that consumed every SQE (its io_uring_submit_and_wait_timeout loops
 * without the has_ts check), so there the poll submits and then waits:
 * the producers still batch, the poll costs two enters.
 */
#if defined(IO_URING_VERSION_MAJOR) && (IO_URING_VERSION_MAJOR > 2 || \
    (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 4))
#define XTC_URING_SUBMIT_AND_WAIT 1
#endif

/*
 * Submit what is queued and wait for one CQE (or the timeout), in one
 * enter.  Returns what io_uring_wait_cqe_timeout would: 0 (with *cqe
 * NULL if nothing completed in time) or -errno.  A zero timeout with
 * nothing queued and no file AIO in flight does not enter at all: the
 * reap loop's peek enters only when the kernel holds completions it has
 * not posted (IORING_SQ_TASKRUN on a COOP or DEFER ring, CQ overflow); a
 * plain ring's completions are posted by task work that interrupts the
 * thread.
 */
static int
__submit_wait(xtc_io_t *io, struct io_uring_cqe **cqe,
    struct __kernel_timespec *tsp)
{
	unsigned queued = io_uring_sq_ready(&io->ring);
	int zero = tsp != NULL && tsp->tv_sec == 0 && tsp->tv_nsec == 0;
#if defined(XTC_URING_SUBMIT_AND_WAIT)
	unsigned left;
	int rc;
#endif

	*cqe = NULL;
	if (queued == 0) {
		/* No enter: nothing to submit, and no file AIO in flight whose
		 * completion an enter would post (readiness CQEs are flagged
		 * IORING_SQ_TASKRUN, so the reap loop's peek enters for them).
		 * With AIO in flight the zero-timeout enter stays, as in 1.59:
		 * skipping it too made 16 loops x 1 fdatasync each slower,
		 * p50 10.4 -> 15.6 us, p99 ~80 -> ~300 us (XFS, Linux 6.12). */
		if (zero && io->n_aio == 0)
			return 0;
		if (io_uring_cq_ready(&io->ring) == 0)
			io->n_enter_wait++;   /* liburing enters only then */
		return io_uring_wait_cqe_timeout(&io->ring, cqe, tsp);
	}
#if defined(XTC_URING_SUBMIT_AND_WAIT)
	__owner_check(io);
	io->n_enter_submit++;
	if (zero)   /* submit, and run completions (GETEVENTS): no wait */
		rc = io_uring_submit_and_get_events(&io->ring);
	else
		rc = io_uring_submit_and_wait_timeout(&io->ring, cqe, 1, tsp,
		    NULL);
	/*
	 * What the kernel consumed is what left the SQ.  rc does not say:
	 * liburing returns 0, not the count, when a CQE was already
	 * waiting, and the kernel drops the wait's -ETIME / -EINTR once it
	 * consumed any SQE.  A short submit skipped the wait.
	 */
	left = io_uring_sq_ready(&io->ring);
	__aio_queued_trim(io);
	if (left > 0)
		__submit_note(io, rc < 0 ? rc : (int)(queued - left), queued);
	if (zero || *cqe != NULL || (rc >= 0 && left == 0))
		return 0;
	if (rc == -ETIME || rc == -EINTR)
		return rc;   /* nothing consumed and the wait ran: do not repeat it */
#else
	(void)__ring_submit(io);
	if (zero)
		return 0;
#endif
	/* As before deferral: a refused submit is recorded, then we wait. */
	if (io_uring_cq_ready(&io->ring) == 0)
		io->n_enter_wait++;
	return io_uring_wait_cqe_timeout(&io->ring, cqe, tsp);
}

/*
 * Submit a POLL_ADD SQE for the given uring_fd.  POLL_MULTISHOT means
 * the kernel will keep firing CQEs as the fd becomes ready, until we
 * cancel.  user_data is the uring_fd pointer.
 */
/*
 * An SQE, flushing the SQ once if it is full.  NULL if still none.
 * "io.uring.sq_full" forces the NULL (tests drive the pending queue).
 *
 * The caller MUST hold the preemption-unsafe bracket (__xtc_unsafe_enter)
 * from here until the SQE is prepared and submitted.  io_uring_get_sqe
 * advances the userspace sqe_tail BEFORE the slot is written, and the SQ
 * is single-producer with no lock: an involuntary preemption tick landing
 * between the reserve and the prep runs other fibers on this same thread,
 * and the first of them to submit publishes the reserved slot with its
 * STALE contents (the op that used the slot SQ-size submits ago: an old
 * write to an old offset, its user_data naming a dead stack frame).  The
 * preempted fiber then fills a slot the kernel already consumed and its
 * own submit finds nothing to send, so its completion never comes (the
 * test_wal_kill preempt-nokill hang).  "io.uring.sqe_reserved" fires
 * inside that window so a test can raise the preemption signal there.
 */
static struct io_uring_sqe *
__get_sqe(xtc_io_t *io)
{
	struct io_uring_sqe *sqe;
	if (xtc_inject_check("io.uring.sq_full"))
		return NULL;
	sqe = io_uring_get_sqe(&io->ring);
	if (sqe == NULL) {
		(void)__ring_submit(io);
		sqe = io_uring_get_sqe(&io->ring);
	}
	if (sqe != NULL)
		XTC_INJECTION_POINT("io.uring.sqe_reserved");
	return sqe;
}

static int
__submit_poll_add(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	struct io_uring_sqe *sqe = __get_sqe(io);
	if (sqe == NULL)
		return XTC_E_AGAIN;
	/*
	 * ONE-SHOT for every fd.  The kernel ends a one-shot poll when it
	 * fires, so the common shape -- a fiber parks on an fd, the fd
	 * becomes ready, the dispatcher deletes the registration -- needs no
	 * POLL_REMOVE (it used to: the poll was multishot, 0.80 cancels per
	 * rexis request), and the kernel's poll-cancel hash, which a
	 * POLL_REMOVE walks in O(armed polls / buckets), is not touched.  A
	 * registration that stays (a raw xtc_io_reg_fd user) is re-armed by
	 * the next poll, so it keeps reporting while the fd is ready: level-
	 * triggered, as the epoll backend is.
	 *
	 * The wakeup pipe's re-arm is immediate, BEFORE draining (the lost-
	 * wakeup window of drain-then-rearm), see the wakeup branch of
	 * xtc_io_poll; a drained pipe then reports no stale wakeup on the
	 * next poll (the W3 coalesce contract).
	 */
	io_uring_prep_poll_add(sqe, uf->fd,
	    __interest_to_pollmask(uf->interest));
	io_uring_sqe_set_data(sqe, uf);
	/* The fd-readiness ASK, keyed by the parked task (uf->tag).  The
	 * wakeup pipe has no task and reports 0; a re-arm of an existing
	 * multishot emits again, which is correct -- it is a fresh ask. */
	if (__xtc_tail_on(XTC_TAIL_SCHED)) {
		xtc_pid_t lp;
		memset(&lp, 0, sizeof lp);
		lp.loop_id = io->tail_loop_id;
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_SUBMIT, lp,
		    uf->is_wakeup ? 0 : (uint64_t)(uintptr_t)uf->tag);
	}
	return XTC_OK;
}

static int
__submit_poll_remove(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	struct io_uring_sqe *sqe = __get_sqe(io);
	if (sqe == NULL)
		return XTC_E_AGAIN;
	io_uring_prep_poll_remove(sqe, (__u64)(uintptr_t)uf);
	io_uring_sqe_set_data(sqe, NULL);   /* discard the cancel CQE */
	io->n_cancels++;
	return XTC_OK;
}

/*
 * Node lifecycle.  Every SQE a node needs goes through __node_kick, and
 * an SQE that cannot be had (SQ full even after a flush) is never
 * dropped: the node is queued on io->pending and retried at the top of
 * the next xtc_io_poll, before it can block.  Dropping one was a leak
 * (a cancel never sent leaves a multishot armed against a dead node
 * forever) or a lost wakeup (a wakeup re-arm never sent).
 *
 *   live, !armed  -> POLL_ADD (first arm, or re-arm after the kernel
 *                    ended the poll)
 *   dead,  armed  -> POLL_REMOVE (wait on zombies for the terminal CQE)
 *   dead, !armed  -> nothing in flight: free
 */
static void
__node_free(struct __xtc_uring_fd *uf)
{
	__os_free(uf);
}

/* Queue a node for the next xtc_io_poll's __flush_pending. */
static void
__node_defer(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	if (!uf->pending) {
		uf->pending = 1;
		uf->pnext = io->pending;
		io->pending = uf;
	}
}

static void
__node_kick(xtc_io_t *io, struct __xtc_uring_fd *uf)
{
	int rc = XTC_OK;

	if (!uf->dead && !uf->armed) {
		if ((rc = __submit_poll_add(io, uf)) == XTC_OK)
			uf->armed = 1;
	} else if (uf->dead && uf->armed) {
		rc = __submit_poll_remove(io, uf);
	}
	if (rc != XTC_OK)
		__node_defer(io, uf);
}

/*
 * Retry every queued node (owner thread, top of xtc_io_poll).  Kept out
 * of the XTC_NOALLOC region below because it can free: a node retired
 * while it sat on the queue is released here, once.
 */
static void
__flush_pending(xtc_io_t *io)
{
	struct __xtc_uring_fd *list = io->pending, *uf;

	io->pending = NULL;
	while ((uf = list) != NULL) {
		list = uf->pnext;
		uf->pnext = NULL;
		uf->pending = 0;
		if (uf->dead && !uf->armed)
			__node_free(uf);
		else
			__node_kick(io, uf);
	}
	/* The caller's __submit_wait submits these. */
}

/*
 * Every xtc_io of the process, for __xtc_io_forked.  __rings_lock guards
 * the list and is held while a ring is mapped or unmapped, which happens
 * in the xtc_io itself and never in a local, and across every fork (the
 * handlers below).  So a child's list names every ring mapped in it, and
 * a child of any fork can create and destroy loops of its own.  NB: it is
 * a leaf lock, so nothing that can take another one runs under it, the
 * allocator included.
 */
static pthread_mutex_t __rings_lock = PTHREAD_MUTEX_INITIALIZER;
struct ring_io {
	xtc_io_t *io;
	struct ring_io *next;
};
static struct ring_io *__rings;
static int __rings_atfork_rc; /* written by the constructor only */

static void
__rings_atfork_prepare(void)
{
	(void)__xtc_mtx_lock(&__rings_lock);
}

static void
__rings_atfork_done(void)
{
	(void)__xtc_mtx_unlock(&__rings_lock);
}

__attribute__((constructor)) static void
__rings_atfork_register(void)
{
	__rings_atfork_rc = pthread_atfork(__rings_atfork_prepare,
	    __rings_atfork_done, __rings_atfork_done);
}

static int
__rings_link(xtc_io_t *io)
{
	struct ring_io *r;
	int rc;

	if ((rc = __os_calloc(1, sizeof *r, (void **)&r)) != XTC_OK)
		return rc;
	r->io = io;
	(void)__xtc_mtx_lock(&__rings_lock);
	r->next = __rings;
	__rings = r;
	(void)__xtc_mtx_unlock(&__rings_lock);
	return XTC_OK;
}

static void
__rings_unlink(const xtc_io_t *io)
{
	struct ring_io **pp, *r;

	(void)__xtc_mtx_lock(&__rings_lock);
	for (pp = &__rings; (r = *pp) != NULL && r->io != io; pp = &r->next)
		;
	if (r != NULL)
		*pp = r->next;
	(void)__xtc_mtx_unlock(&__rings_lock);
	__os_free(r);
}

/* io_uring_queue_init_params for a ring of a linked xtc_io; a ring that
 * is not mapped is all zero. */
static int
__ring_map(struct io_uring *ring, unsigned entries, struct io_uring_params *prm)
{
	int rc;

	(void)__xtc_mtx_lock(&__rings_lock);
	rc = io_uring_queue_init_params(entries, ring, prm);
	if (rc < 0)
		memset(ring, 0, sizeof *ring);
	(void)__xtc_mtx_unlock(&__rings_lock);
	return rc;
}

static void
__ring_unmap(struct io_uring *ring)
{
	(void)__xtc_mtx_lock(&__rings_lock);
	io_uring_queue_exit(ring);
	memset(ring, 0, sizeof *ring);
	(void)__xtc_mtx_unlock(&__rings_lock);
}

/* Put blank private pages where the n bytes at p are mapped. */
static int
__blank(void *p, size_t n)
{
	if (mmap(p, n, PROT_READ | PROT_WRITE,
	        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

/* Take a ring from a forked child: its memory, and the descriptor with
 * which the child could map that again. */
static int
__ring_take(struct io_uring *ring)
{
	int rc;

	if (ring->sq.sqes == NULL)
		return XTC_OK; /* not mapped */
	rc = __blank(ring->sq.sqes,
	    ring->sq.ring_entries * sizeof(struct io_uring_sqe));
	if (rc == XTC_OK)
		rc = __blank(ring->sq.ring_ptr, ring->sq.ring_sz);
	if (rc == XTC_OK && ring->cq.ring_ptr != ring->sq.ring_ptr)
		rc = __blank(ring->cq.ring_ptr, ring->cq.ring_sz);
	(void)close(ring->ring_fd);
	ring->ring_fd = ring->enter_ring_fd = -1;
	return rc;
}

/*
 * In a child that xtc_osproc_spawn forked to run a callback: take away
 * the parent's rings.  They are shared mappings, so a fork does not copy
 * them, and a child that writes there forges the parent's completions,
 * whose user_data the parent follows as a pointer.  Anything but XTC_OK:
 * a ring may still be shared, and the callback must not run.  Takes no
 * lock and makes system calls only.
 *
 * NB: for the library's own fork only.  A program that forks by itself
 * keeps the rings shared, as it always had them.
 *
 * PUBLIC: int __xtc_io_forked __P((void));
 */
int
__xtc_io_forked(void)
{
	struct ring_io *r;
	int rc = __rings_atfork_rc == 0 ? XTC_OK : XTC_E_RESOURCE;

	for (r = __rings; r != NULL && rc == XTC_OK; r = r->next) {
		rc = __ring_take(&r->io->ring);
		if (rc == XTC_OK)
			rc = __ring_take(&r->io->preempt_ring);
	}
	return rc;
}

/*
 * Ring geometry.  When the CQ fills, the kernel ENDS each multishot poll
 * whose CQE it cannot post (its final CQE goes to the overflow list
 * without IORING_CQE_F_MORE).  The reap path re-arms such a poll, so
 * overflow costs a round trip, not readiness.  A larger CQ would make it
 * rarer but costs per-user locked memory; see __xtc_io_backend_init.
 */
#define XTC_URING_SQ_ENTRIES   256u
#define XTC_URING_CQ_ENTRIES   0u     /* 0 = kernel default (2 x SQ) */

/*
 * io_uring_queue_exit releases a ring's memory ASYNCHRONOUSLY (the kernel
 * tears it down on a workqueue), so a process that creates and destroys
 * rings back to back can transiently see -ENOMEM from the next setup
 * while earlier rings are still being freed -- measured on Linux 7.2: a
 * tight create/exit loop fails within 14-200 iterations, and every
 * failure clears within 4 ms.  1.55.0 hit it too, just less often (its
 * rings were smaller).  Retry ENOMEM briefly; anything else, or ENOMEM
 * that persists, is a real error.  Ring setup is not a hot path.
 */
#define XTC_URING_INIT_RETRIES 200    /* x 1 ms */

/*
 * Setup tiers, best first.  An unknown flag fails the whole setup with
 * -EINVAL, so on EINVAL the next tier is tried; the ring keeps the first
 * tier the kernel accepts.
 *
 * DEFER_TASKRUN + SINGLE_ISSUER (Linux 6.1; the paper's recommended
 * mode, "High-Performance DBMSs with io_uring", PVLDB 19(9) 2026, sec.
 * 2/5.1): completion task_work is queued on the ring and run only when
 * the issuer enters the kernel to wait for completions -- never by an
 * interrupt, never on an unrelated system call.  A loop polls its ring
 * from one thread, so it IS a single issuer; but SINGLE_ISSUER binds the
 * ring to one task, and a loop's thread can change (xtc_exec_run starts
 * new workers on every call; xtc_loop_create and xtc_loop_run may run on
 * different threads).  So a DEFER ring is created ON the thread that
 * runs the loop, and rebuilt for a new one (__own, __ring_rebind).
 *
 * COOP_TASKRUN (5.19): task_work no longer IPIs a submitter running in
 * user mode; it runs at that thread's next kernel entry, or wakes it if
 * it sleeps.  No binding.
 *
 * TASKRUN_FLAG (both): the kernel raises IORING_SQ_TASKRUN while such
 * work is pending, which is what makes the non-blocking peek in the reap
 * loop (io_uring_peek_cqe -> cq_ring_needs_flush) enter and run it
 * instead of reporting an empty CQ.
 *
 * Measured, rexis one loop, memtier 4x16 10:1 (64-vCPU x86-64, Linux
 * 6.12): COOP +10.4% pipe 1 / +7.0% pipe 16 over flags 0; DEFER a further
 * +5.5% / +2.7%.  Same SQE mix and syscall count: it is all completion
 * signalling (task_work_add per request 1.84 -> 0.007).
 *
 * WHEN each tier is used.  xtc_io_create builds the ring at the best NON-
 * binding tier (COOP, else plain).  The DEFER tier is taken only when a
 * thread starts RUNNING the loop (__xtc_io_set_owner -> __own): the ring
 * is rebuilt then, with nothing on it yet.  Two reasons.  First, a DEFER
 * ring must be bound to its one thread anyway.  Second, freeing a DEFER
 * ring costs a full RCU grace period in the kernel's ring-exit worker
 * (io_ring_exit_work -> synchronize_rcu, Linux 6.1-6.12 at least), and
 * those frees queue up: 8 threads creating and destroying loops in a
 * tight loop (test_xproc /entry_mt_parent) left 64 exit workers blocked
 * and 25 GB of kernel memory unreclaimable until the OOM killer ran.  A
 * loop that is created and destroyed without running -- and every bare
 * xtc_io_t -- never becomes DEFER, so it never pays that.
 *
 * NOT applied to the preempt ring: its timeout CQE is read with no
 * kernel entry at all (__xtc_io_uring_preempt_due), so it depends on the
 * IPI to post it while a fiber computes.
 *
 * "io.uring.setup_einval" makes every optional tier fail as an older
 * kernel would, "io.uring.no_defer" only the DEFER tier.
 */
#define XTC_URING_DEFER \
	(IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | \
	 IORING_SETUP_TASKRUN_FLAG)
#define XTC_URING_COOP \
	(IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG)

/* What xtc_io_create asks for, best first. */
static const unsigned __xtc_uring_init_tiers[] = { XTC_URING_COOP, 0u };
#define XTC_URING_N_INIT_TIERS \
	((int)(sizeof __xtc_uring_init_tiers / sizeof __xtc_uring_init_tiers[0]))

/* The DEFER tier, once refused by this kernel, is not tried again. */
static int __xtc_uring_no_defer;

/* Is this optional flag set refused by a test injection? */
static int
__tier_injected(unsigned fl)
{
	if (fl == 0u)
		return 0;
	if (xtc_inject_check("io.uring.setup_einval"))
		return 1;
	return (fl & IORING_SETUP_DEFER_TASKRUN) != 0 &&
	    xtc_inject_check("io.uring.no_defer");
}

/*
 * Create *ring with the first of tiers[0..n-1] the kernel accepts
 * (EINVAL = an unknown flag: try the next); *got returns the set used.
 */
static int
__ring_setup(struct io_uring *ring, unsigned cq_entries, int retries,
    const unsigned *tiers, int n, unsigned *got)
{
	struct io_uring_params prm;
	int rc, k, t = 0;

	for (k = 0; ; k++) {
		memset(&prm, 0, sizeof prm);
		prm.flags = tiers[t];
		if (cq_entries != 0) {
			prm.flags |= IORING_SETUP_CQSIZE;
			prm.cq_entries = cq_entries;
		}
		if (__tier_injected(tiers[t]))
			rc = -EINVAL;
		else
			rc = __ring_map(ring, XTC_URING_SQ_ENTRIES, &prm);
		if (rc == -EINVAL && t + 1 < n) {
			t++;          /* older kernel: next tier */
			k--;
			continue;
		}
		if (rc == 0)
			*got = tiers[t];
		if (rc != -ENOMEM || k >= retries)
			return rc;
		(void)__os_sleep_ns(1000LL * 1000);   /* XTC_BLOCKING_OK: ring setup, once per loop */
	}
}

/*
 * This io's io-wq caps: its own (xtc_loop_set_iowq_workers) when it has
 * them, else the process default.  A per-io override of 0 is meaningful
 * ("leave the kernel's default for that class"), which is why iowq_set
 * exists rather than treating 0 as unset.
 */
static void
__iowq_vals(const xtc_io_t *io, unsigned vals[2])
{
	if (io != NULL &&
	    xtc_atomic_load_i32((int *)&io->iowq_set, xtc_mo_acquire)) {
		vals[0] = xtc_atomic_load_u32((unsigned *)&io->iowq_bound,
		    xtc_mo_relaxed);
		vals[1] = xtc_atomic_load_u32((unsigned *)&io->iowq_unbound,
		    xtc_mo_relaxed);
		return;
	}
	vals[0] = xtc_atomic_load_u32(&__xtc_iowq_bound, xtc_mo_relaxed);
	vals[1] = xtc_atomic_load_u32(&__xtc_iowq_unbound, xtc_mo_relaxed);
}

/* Cap a ring's io-wq pool; see XTC_IOWQ_BOUND_DEFAULT.  Best-effort: a
 * kernel without the register op (< 5.15) returns -ENOSYS. */
static void
__ring_cap_iowq(const xtc_io_t *io, struct io_uring *ring)
{
	unsigned vals[2];

	__iowq_vals(io, vals);
	if (vals[0] != 0u || vals[1] != 0u)
		(void)io_uring_register_iowq_max_workers(ring, vals);
}


/*
 * A per-thread owner token: unique for the life of the process, so a
 * thread that reuses a dead thread's pthread_t still reads as new.
 */
static uint64_t __xtc_uring_tok_next = 1;
static XTC_THREAD_LOCAL uint64_t __xtc_uring_tok;

static uint64_t
__self_tok(void)
{
	if (__xtc_uring_tok == 0)
		__xtc_uring_tok =
		    xtc_atomic_fetch_add_u64(&__xtc_uring_tok_next, 1,
		        xtc_mo_relaxed);
	return __xtc_uring_tok;
}

static int __ring_rebind(xtc_io_t *, int);
static int __poll(xtc_io_t *, xtc_io_event_t *, int, int64_t, int *);

/*
 * Make the calling thread this io's owner before it touches the ring.
 * Every ring entry point (poll, reg/mod/del, aio submit) calls it with
 * run == 0; __xtc_io_set_owner, at the start of a loop run, with run ==
 * 1.
 *
 * Fast path: the caller already owns the ring (a relaxed load and a TLS
 * read).  Otherwise the caller takes the io over, which is legal only
 * when no other thread is running its loop: the io is single-owner, and
 * a foreign thread reaches it only through xtc_io_wakeup and
 * __xtc_io_defer_del_fd.  owner_active says whether one is (set by
 * __xtc_io_set_owner, cleared by __xtc_io_owner_leave); a takeover while
 * it is set is refused, which is what a DIAGNOSTIC build used to abort
 * on.
 *
 * The ring follows the owner.  A SINGLE_ISSUER (DEFER) ring is bound to
 * the thread that created it, so a new owner gets a new ring
 * (__ring_rebind).  A loop run (run == 1) also upgrades a COOP ring to
 * DEFER the same way, on the kernels that have it (see
 * __xtc_uring_tiers' comment for why that waits until the loop runs).
 */
static int
__own(xtc_io_t *io, int run)
{
	uint64_t me = __self_tok(), cur;
	int rc, defer;

	cur = xtc_atomic_load_u64(&io->owner_tok, xtc_mo_relaxed);
	defer = run && !io->ring_single && io->ring_try_defer &&
	    !xtc_atomic_load_i32(&__xtc_uring_no_defer, xtc_mo_relaxed);
	if (cur == me && !defer)
		return XTC_OK;
	if (io->ring_dead)
		return XTC_E_NOMEM;
	if (cur != me && cur != 0 &&
	    xtc_atomic_load_i32(&io->owner_active, xtc_mo_acquire)) {
#if defined(XTC_DIAGNOSTIC)
		fprintf(stderr, "XTC DIAGNOSTIC: io_uring ring touched by a "
		    "non-owner thread (io=%p) while its owner runs the loop: "
		    "the ring is single-producer.\n", (void *)io);
		abort();
#endif
		return XTC_E_INTERNAL;
	}
	if ((io->ring_single || defer) &&
	    (rc = __ring_rebind(io, defer)) != XTC_OK)
		return rc;
	io->owner_tid = pthread_self();
	xtc_atomic_store_i32(&io->owner_set, 1, xtc_mo_relaxed);
	xtc_atomic_store_u64(&io->owner_tok, me, xtc_mo_release);
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_iowq_kernel __P((xtc_io_t *, unsigned *, unsigned *)); */
int
__xtc_io_iowq_kernel(xtc_io_t *io, unsigned *bound, unsigned *unbound)
{
	unsigned vals[2];
	int rc;

	if (io == NULL)
		return XTC_E_INVAL;
	/* A register with 0 for a class leaves that class alone and fills in
	 * its current value, so {0, 0} is a pure query. */
	vals[0] = vals[1] = 0u;
	__xtc_unsafe_enter();
	rc = __own(io, 0);
	if (rc == XTC_OK) {
		rc = io_uring_register_iowq_max_workers(&io->ring, vals);
		rc = (rc == -ENOSYS || rc == -EINVAL) ? XTC_E_NOSYS
		    : rc < 0 ? XTC_E_SYS(-rc) : XTC_OK;
	}
	__xtc_unsafe_leave();
	if (rc == XTC_OK) {
		if (bound != NULL)
			*bound = vals[0];
		if (unbound != NULL)
			*unbound = vals[1];
	}
	return rc;
}

/* PUBLIC: int __xtc_io_apply_iowq __P((xtc_io_t *)); */
/*
 * Register this io's caps on its ring and report what the kernel said.
 * Unlike __ring_cap_iowq (best-effort at ring setup) the result matters:
 * a caller that asked for a specific cap wants to know it did not take.
 * The ring is single-producer, so the caller must own it -- which is why
 * xtc_loop_set_iowq_workers only calls this while the loop is not
 * running, leaving this thread free to take the io over (__own).
 */
int
__xtc_io_apply_iowq(xtc_io_t *io)
{
	unsigned vals[2];
	int rc;

	if (io == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	rc = __own(io, 0);
	if (rc == XTC_OK) {
		__iowq_vals(io, vals);
		rc = io_uring_register_iowq_max_workers(&io->ring, vals);
		rc = (rc == -ENOSYS || rc == -EINVAL) ? XTC_E_NOSYS
		    : rc < 0 ? XTC_E_SYS(-rc) : XTC_OK;
	}
	__xtc_unsafe_leave();
	return rc;
}

/*
 * Rebuild the ring on the calling thread (see __own): as DEFER if
 * want_defer (falling back to the current flags if the kernel refuses
 * DEFER), else with the current flags.
 *
 * Polls are moved, not lost: every live registration is re-armed on the
 * new ring, and a poll is level-checked when armed, so readiness that
 * arrived while the old ring was idle -- or that a leaving owner reaped
 * but could not deliver -- is reported by the new one.  Retired nodes
 * waiting for a terminal CQE are freed: io_uring_queue_exit cancels
 * their polls, and no CQE of the old ring can be reaped any more.
 *
 * File AIO cannot move: a read or write in flight belongs to the old
 * ring.  The previous owner reaps it before leaving
 * (__xtc_io_owner_leave), so n_aio is 0 here on every path the library
 * drives; if it is not, the rebuild is refused rather than strand the
 * parked fiber's completion.  A ring whose only submit so far is to be
 * re-sent (the wakeup poll, queued at init) loses nothing.
 *
 * Out of memory for the new ring leaves the io without one (ring_dead):
 * every later entry point reports XTC_E_NOMEM.
 */
static int
__ring_rebind(xtc_io_t *io, int want_defer)
{
	struct __xtc_uring_fd *p, *n;
	unsigned tiers[2], got = 0;
	int i, rc, nt = 0;

	if (io->n_aio != 0)
		return XTC_E_INTERNAL;
	if (want_defer)
		tiers[nt++] = XTC_URING_DEFER;
	tiers[nt++] = io->ring_flags;
	/* Old ring first: the memlock budget may not fit two. */
	__ring_unmap(&io->ring);
	rc = __ring_setup(&io->ring, XTC_URING_CQ_ENTRIES,
	    XTC_URING_INIT_RETRIES, tiers, nt, &got);
	if (rc < 0) {
		io->ring_dead = 1;
		return rc == -ENOMEM ? XTC_E_NOMEM : XTC_E_INTERNAL;
	}
	/* A pre-6.1 kernel: stop asking (but not for a test's refusal). */
	if (want_defer && got != XTC_URING_DEFER &&
	    !__tier_injected(XTC_URING_DEFER))
		xtc_atomic_store_i32(&__xtc_uring_no_defer, 1, xtc_mo_relaxed);
	__ring_cap_iowq(io, &io->ring);
	io->ring_flags = got;
	io->ring_single = (got & IORING_SETUP_SINGLE_ISSUER) != 0;
	io->n_rebinds++;
	__linger_free_all(io);
	for (p = io->zombies; p != NULL; p = n) {
		n = p->next;
		p->armed = 0;
		__zombie_unlink(io, p);
		if (!p->pending)
			__node_free(p);
	}
	for (i = 0; i < io->tab_cap; i++) {
		if ((p = io->tab[i]) == NULL)
			continue;
		p->armed = 0;
		__node_defer(io, p);
	}
	return XTC_OK;
}

/* POLL_REMOVEs submitted and re-registrations served by a lingering
 * poll, since xtc_io_create (tests). */
int
__xtc_io_uring_poll_stats(xtc_io_t *io, unsigned long *cancels,
    unsigned long *adopted)
{
	if (io == NULL)
		return XTC_E_INVAL;
	if (cancels != NULL)
		*cancels = io->n_cancels;
	if (adopted != NULL)
		*adopted = io->n_adopted;
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_aio_submits __P((xtc_io_t *, unsigned long *)); */
int
__xtc_io_aio_submits(xtc_io_t *io, unsigned long *out)
{
	if (io == NULL || out == NULL)
		return XTC_E_INVAL;
	*out = io->n_aio_total;
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_cq_overflows __P((xtc_io_t *, uint64_t *)); */
int
__xtc_io_cq_overflows(xtc_io_t *io, uint64_t *out)
{
	if (io == NULL || out == NULL)
		return XTC_E_INVAL;
	*out = xtc_atomic_load_u64(&io->n_cq_overflow, xtc_mo_relaxed);
	return XTC_OK;
}

/* io_uring_enter calls that submitted, and that only waited (tests). */
int
__xtc_io_uring_enter_stats(xtc_io_t *io, unsigned long *submits,
    unsigned long *waits, unsigned *queued)
{
	if (io == NULL)
		return XTC_E_INVAL;
	if (submits != NULL)
		*submits = io->n_enter_submit;
	if (waits != NULL)
		*waits = io->n_enter_wait;
	if (queued != NULL)
		*queued = io->ring_dead ? 0u : io_uring_sq_ready(&io->ring);
	return XTC_OK;
}

/* Main-ring setup flags and SQEs the kernel has consumed (tests). */
int
__xtc_io_uring_info(xtc_io_t *io, unsigned *flags, unsigned *sq_consumed,
    unsigned *rebinds)
{
	if (io == NULL)
		return XTC_E_INVAL;
	if (flags != NULL)
		*flags = io->ring_dead ? 0u : io->ring.flags;
	if (sq_consumed != NULL)
		*sq_consumed = io->ring_dead ? 0u :
		    io_uring_smp_load_acquire(io->ring.sq.khead);
	if (rebinds != NULL)
		*rebinds = io->n_rebinds;
	return XTC_OK;
}

int
__xtc_io_backend_init(xtc_io_t *io)
{
	int rc;

	if ((rc = __rings_link(io)) != XTC_OK)
		return rc;

	/* Ring memory comes from a per-user budget (RLIMIT_MEMLOCK, commonly
	 * 8 MiB).  The default geometry (CQ = 2 x SQ) fits ~200 rings; a
	 * 4096-entry CQ fits only ~67 and, once the budget fragments, a
	 * smaller fallback ring does not fit either (measured on Linux 7.2).
	 * So the CQ stays at the default size: an executor with one ring per
	 * loop must start on a 96-core host.  CQ overflow is not lossy (the
	 * reap path re-arms a poll the kernel ended), only slower. */
	rc = __ring_setup(&io->ring, XTC_URING_CQ_ENTRIES,
	    XTC_URING_INIT_RETRIES, __xtc_uring_init_tiers,
	    XTC_URING_N_INIT_TIERS, &io->ring_flags);
	if (rc < 0) {
		__rings_unlink(io);
		errno = -rc;
		return rc == -ENOMEM ? XTC_E_NOMEM : XTC_E_INTERNAL;
	}
	io->ring_single = 0;
	/* DEFER is 6.1+, COOP 5.19+: a kernel that refused COOP lacks it. */
	io->ring_try_defer = io->ring_flags != 0;
	/*
	 * Cap this ring's kernel io-wq worker pool so N carriers on an
	 * M-core box do not accumulate N*M idle io-wq threads (see the
	 * XTC_IOWQ_BOUND_DEFAULT comment).  The register op works on a
	 * disabled ring (no submitter bound yet).
	 */
	__ring_cap_iowq(io, &io->ring);
	io->tab = NULL;
	io->ltab = NULL;
	io->idle = NULL;
	io->tab_cap = 0;
	io->zombies = NULL;
	io->pending = NULL;
	io->n_zombies = 0;
	io->lingers = NULL;
	io->n_lingers = 0;
	io->n_adopted = io->n_cancels = 0;
	io->n_aio = io->n_aio_queued = io->n_aio_rd = 0;
	io->n_aio_total = 0;
	io->n_cq_overflow = 0;
	io->ring_dead = 0;
	io->carry = NULL;
	io->n_carry = io->cap_carry = 0;
	io->n_rebinds = 0;
	io->n_enter_submit = io->n_enter_wait = 0;
	xtc_atomic_store_u64(&io->owner_tok, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&io->owner_active, 0, xtc_mo_relaxed);
	io->pending_del = NULL;
	io->n_pending_del = 0;
	io->cap_pending_del = 0;
	xtc_atomic_store_i32(&io->has_pending_del, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&io->owner_set, 0, xtc_mo_relaxed);
	io->tail_loop_id = XTC_TAIL_LOOP_NONE; /* label; the loop sets it */
	if (pthread_mutex_init(&io->del_lock, NULL) != 0) {
		__ring_unmap(&io->ring);
		__rings_unlink(io);
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
}

void
__xtc_io_backend_fini(xtc_io_t *io)
{
	struct __xtc_uring_fd *p, *n;
	int i;
	/* Freeing with file AIO in flight would hand the kernel freed memory
	 * (the caller's xtc_aio_t and buffer): reap it, and refuse to go on
	 * if that failed. */
	__xtc_io_aio_drain(io);
	if (io->n_aio != 0) {
		fprintf(stderr,
		    "xtc: xtc_io_destroy: %d file AIO op(s) still in "
		    "the kernel (io=%p); aborting rather than free memory the "
		    "kernel will write\n",
		    io->n_aio, (void *)io);
		abort();
	}
	/* A queued node is also live (in tab) or a zombie, except a retired
	 * one with nothing in flight: only those are freed from here. */
	for (p = io->pending; p != NULL; p = n) {
		n = p->pnext;
		if (p->dead && !p->armed)
			__node_free(p);
	}
	io->pending = NULL;
	__linger_free_all(io);
	for (i = 0; i < io->tab_cap; i++)
		if (io->tab[i] != NULL)
			__node_free(io->tab[i]);
	__os_free(io->tab);
	__os_free(io->ltab);
	__os_free(io->idle);
	io->tab = NULL;
	io->ltab = NULL;
	io->idle = NULL;
	io->tab_cap = 0;
	/* Free any zombies whose terminal CQE never arrived; the ring is
	 * being torn down so no CQE can reference them after this. */
	for (p = io->zombies; p != NULL; p = n) {
		n = p->next;
		__node_free(p);
	}
	io->zombies = NULL;
	io->n_zombies = 0;
	if (io->pending_del != NULL) {
		__os_free(io->pending_del);
		io->pending_del = NULL;
	}
	io->n_pending_del = 0;
	io->cap_pending_del = 0;
	__os_free(io->carry);
	io->carry = NULL;
	io->n_carry = io->cap_carry = 0;
	(void)pthread_mutex_destroy(&io->del_lock);
	if (!io->ring_dead)
		__ring_unmap(&io->ring);
	__rings_unlink(io);
}

/*
 * Allocate, link and arm a fresh registration node for fd.
 *
 * The node pointer IS the user_data of at most ONE poll in flight, and
 * that invariant is what reclamation depends on: the reap path frees a
 * zombie when it sees a CQE without IORING_CQE_F_MORE, which only means
 * "the last completion for this node" if no SECOND poll is in flight
 * under the same pointer.  A caller changing a registration must
 * therefore retire the old node and add a new one (see xtc_io_mod_fd)
 * -- never re-arm in place while armed.  Re-arming after the terminal
 * CQE (armed == 0, see xtc_io_poll) keeps the invariant: the old poll
 * is already gone.
 *
 * Does not flush the SQ; the caller does, so it can batch the add with
 * the matching retire.
 */
static int
__add_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag, int is_wakeup)
{
	struct __xtc_uring_fd *uf;
	int rc;
	if ((rc = __tab_reserve(io, fd)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof *uf, (void **)&uf)) != XTC_OK)
		return rc;
	uf->fd = fd;
	uf->interest = interest;
	uf->tag = tag;
	uf->is_wakeup = is_wakeup;
	/* Only an fd that went idle last time (its waiter woke without
	 * readiness) may linger, so only it pays the fstat: a busy socket,
	 * woken by readiness every time, never does. */
	if (!is_wakeup && io->idle[fd])
		__fd_identity(fd, &uf->ino, &uf->dev);
	io->tab[fd] = uf;
	if (is_wakeup)
		__node_defer(io, uf);  /* the first poll arms it */
	else
		__node_kick(io, uf);   /* arms now, or queues the arm */
	return XTC_OK;
}

/*
 * Retire a live registration: drop it from the table and, if its poll
 * is still in the kernel, cancel it and park the node on the zombie list
 * until the terminal CQE drains.
 *
 * Do not free an armed node: the multishot poll submitted with
 * user_data == uf may still have CQEs in flight (an already-ready
 * notification, plus the -ECANCELED terminal CQE the poll_remove
 * triggers).  Freeing now and then draining those CQEs is a
 * use-after-free.  An UNARMED node has nothing in flight -- the kernel
 * already ended its poll -- and waiting for a terminal CQE that has come
 * and gone is how nodes leaked (4488 of 5000 per cycle in the CQ
 * overflow reproducer), so it is freed now.
 *
 * Clears the table slot only if it still names THIS node, so it retires
 * exactly this node even while a replacement for the same fd is already
 * installed (the xtc_io_mod_fd sequence).  Does not flush the SQ.
 */
static void
__retire_fd(xtc_io_t *io, struct __xtc_uring_fd *uf, int may_linger)
{
	if (io->tab[uf->fd] == uf)
		io->tab[uf->fd] = NULL;
	uf->dead = 1;
	if (uf->armed && may_linger && uf->ino != 0 && !uf->pending &&
	    io->ltab[uf->fd] == NULL) {
		__linger_link(io, uf);   /* see __adopt_linger */
	} else if (uf->armed) {
		__zombie_link(io, uf);
		__node_kick(io, uf);   /* sends, or queues, the cancel */
	} else if (!uf->pending) {
		__node_free(uf);
	}
	/* else: unarmed and queued; __flush_pending frees it. */
}

/*
 * A socket's identity, for adopting a lingering poll: the fd number
 * alone is not one, because a closed number is reused by the next open.
 * A lingering poll holds a reference to its file, so while it lingers
 * the inode it watches stays allocated and cannot be handed to another
 * socket: same (dev, ino) now means the same socket.  Only sockets
 * linger -- pipes and eventfds can share an inode (an eventfd's is the
 * one anonymous inode), so they always take the cancel path.  0 = not
 * a socket (or fstat failed).
 */
static void
__fd_identity(int fd, uint64_t *ino, uint64_t *dev)
{
	struct stat st;

	*ino = *dev = 0;
	if (fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode)) {
		*ino = (uint64_t)st.st_ino;
		*dev = (uint64_t)st.st_dev;
	}
}

/*
 * Re-register fd by adopting its lingering poll, if it has one with the
 * same interest on the same socket: no SQE at all -- the poll the last
 * waiter left armed is simply the new registration's.  This is the
 * re-park of a connection that timed out (an idle connection waking once
 * a second to check its idle clock), which used to cost a POLL_REMOVE
 * plus a POLL_ADD, and the POLL_REMOVE walks the kernel's poll-cancel
 * hash: O(armed polls / 16) per cancel on the default ring, the
 * io_poll_find collapse of an idle-connection server (96% of the loop's
 * CPU at 30k idle connections, Linux 6.12).
 *
 * Returns 1 if adopted, 0 if not (the linger, if any, is cancelled).
 */
static int
__adopt_linger(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	struct __xtc_uring_fd *uf;
	uint64_t ino, dev;

	if (fd >= io->tab_cap || (uf = io->ltab[fd]) == NULL)
		return 0;   /* (an fd past the table was never registered) */
	__fd_identity(fd, &ino, &dev);
	__linger_unlink(io, uf);
	if (uf->interest != interest || ino == 0 || ino != uf->ino ||
	    dev != uf->dev) {
		__zombie_link(io, uf);
		__node_kick(io, uf);
		return 0;
	}
	uf->dead = 0;
	uf->tag = tag;
	io->tab[fd] = uf;
	io->n_adopted++;
	return 1;
}

/*
 * The wakeup poll is NOT submitted here, on the creating thread: it is
 * queued, and the first xtc_io_poll -- run by the thread that owns the
 * loop -- arms it.  A poll's completion task_work runs on the task that
 * SUBMITTED it, so a creator-submitted wakeup poll made the first
 * cross-thread wake of every loop depend on the creator: under
 * COOP_TASKRUN a creator computing in user mode held the owner's wake
 * until its next tick or system call.  A byte written before the arm is
 * not lost: the poll is level-checked when armed.
 */
int
__xtc_io_register_wakeup(xtc_io_t *io, int fd)
{
	return __add_fd(io, fd, XTC_IO_READABLE, NULL, 1);
}

/*
 * Apply a QUEUED deferred delete for `fd` now, if one is pending.
 *
 * Why this exists.  __xtc_io_defer_del_fd queues a cross-thread
 * unregister and relies on the OWNING loop draining it at the top of its
 * next xtc_io_poll.  Until that drain runs the node is still in io->tab,
 * so it is indistinguishable from a live registration -- and a
 * re-register of the SAME fd is rejected as a duplicate.
 *
 * That turns into a deadlock rather than a transient error, because the
 * only thread that can drain the queue is the same thread that is now
 * being told XTC_E_INVAL: a consumer whose wait fails and retries never
 * returns to its poll, so the pending delete is never applied and every
 * retry fails identically.  Reported from a PostgreSQL fiber workload
 * (fd 447 rejected with a matching pending_del[0] == 447 on the same io),
 * and reproducible in ~60 lines: register, have a foreign thread
 * defer-delete, then re-register the same fd.
 *
 * Draining just this fd here is safe precisely BECAUSE reg_fd runs on the
 * owner: both this and __drain_pending_del perform the real
 * xtc_io_del_fd on the owner thread, so the fd table and the
 * single-producer SQ ring keep their single-owner discipline.  We remove
 * the fd from the queue under del_lock before acting on it, so the later
 * drain cannot delete it a second time -- and a second delete would be
 * the dangerous case, since by then the number could name a DIFFERENT
 * live registration.
 *
 * Keyed on the fd NUMBER because that is all the deferred queue carries.
 * That is sound HERE and only here: we are about to register this exact
 * fd on this exact io, so consuming a delete queued for it is the caller's
 * own intent, not a guess about somebody else's registration.
 */
static void
__apply_pending_del_for(xtc_io_t *io, int fd)
{
	int found = 0, i, j;

	if (xtc_atomic_load_i32(&io->has_pending_del, xtc_mo_acquire) == 0)
		return;
	(void)__xtc_mtx_lock(&io->del_lock);
	for (i = 0; i < io->n_pending_del; i++) {
		if (io->pending_del[i] != fd)
			continue;
		found = 1;
		for (j = i; j < io->n_pending_del - 1; j++)
			io->pending_del[j] = io->pending_del[j + 1];
		io->n_pending_del--;
		i--;                     /* re-test this slot: fd may repeat */
	}
	if (io->n_pending_del == 0)
		xtc_atomic_store_i32(&io->has_pending_del, 0, xtc_mo_relaxed);
	(void)__xtc_mtx_unlock(&io->del_lock);
	if (found)
		(void)xtc_io_del_fd(io, fd);
}

/*
 * The fiber-reachable SQ producers (reg/mod/del fd, aio submit) and the
 * poll/reap path all mutate state that only this io's owner thread may
 * touch and that has no lock: the SQ ring (liburing's sqe_tail/sqe_head
 * bookkeeping and the slot being filled), io->tab, io->pending and the
 * zombie list.  Under involuntary preemption a fiber can be redirected
 * to the scheduler at ANY instruction, and the scheduler then runs other
 * fibers -- and its own xtc_io_poll -- on this same thread, interleaving
 * with the half-done update.  So each public entry point holds the
 * preemption-unsafe bracket for its whole body: a tick that lands inside
 * defers to the next cooperative yield-check instead of redirecting.
 * None of these bodies yields, so the bracket never spans a park.
 */
static int __reg_fd(xtc_io_t *, int, uint32_t, void *);
static int __aio_submit(xtc_io_t *, xtc_aio_t *);
static int __mod_fd(xtc_io_t *, int, uint32_t, void *);
static int __del_fd(xtc_io_t *, int);

/* PUBLIC: int xtc_io_reg_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_reg_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	int rc;
	if (io == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __reg_fd(io, fd, interest, tag);
	__xtc_unsafe_leave();
	return rc;
}

/* PUBLIC: int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *)); */
int
xtc_io_aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	int rc;
	if (io == NULL || !__XTC_AIO_OK(a))
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __aio_submit(io, a);
	__xtc_unsafe_leave();
	return rc;
}

/* PUBLIC: int xtc_io_mod_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_mod_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	int rc;
	if (io == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __mod_fd(io, fd, interest, tag);
	__xtc_unsafe_leave();
	return rc;
}

/* PUBLIC: int xtc_io_del_fd __P((xtc_io_t *, int)); */
int
xtc_io_del_fd(xtc_io_t *io, int fd)
{
	int rc;
	if (io == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __del_fd(io, fd);
	__xtc_unsafe_leave();
	return rc;
}

static int
__reg_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	if (io == NULL || fd < 0 || interest == 0)
		return XTC_E_INVAL;
	/* A delete for this fd may be QUEUED but not yet drained (a
	 * cross-loop unregister whose owner has not polled since).  The node
	 * is still linked, so without this it reads as a live duplicate and
	 * the caller is told XTC_E_INVAL for a registration it is entitled
	 * to make -- and only this thread could have drained it, so the
	 * error never clears.  See __apply_pending_del_for. */
	__apply_pending_del_for(io, fd);
	if (__find_fd(io, fd) != NULL)
		return XTC_E_INVAL;        /* duplicate: genuinely live */
	if (__adopt_linger(io, fd, interest, tag))
		return XTC_OK;             /* its poll is still armed */
	/* The POLL_ADD stays queued for the next poll (see __submit_wait). */
	return __add_fd(io, fd, interest, tag, 0);
}

/*
 * Large cached reads: run them on io-wq when the ring is busy.
 *
 * A buffered read of page-cached data completes INLINE in io_uring_enter,
 * on the submitting thread: the kernel copies the bytes to the caller's
 * buffer there, and a loop's copies run one after another on the loop
 * thread.  Measured (32-vCPU x86-64 host, Linux 6.12, XFS): 32 fibers on
 * one loop each reading 1 MiB of cached data moved 15 GiB/s, p50 1.9 ms,
 * while the blocking pool moved 54 GiB/s, and a 1 ms timer on that loop
 * fired 1 ms late at p99.  IOSQE_ASYNC hands such a read to the ring's
 * io-wq workers, which copy in parallel: 56 GiB/s, p50 0.50 ms, the timer
 * 0.26 ms late at p99.
 *
 * Three conditions, each measured:
 *
 *   - A buffered read of at least ASYNC_READ_MIN bytes.  Below 64 KiB the
 *     hand-off costs more than the copy (4 KiB reads lost 2x).  A direct
 *     read never completes inline, so there is nothing to gain.
 *   - At least ASYNC_READ_BUSY other reads in flight on this ring: a
 *     lone read is faster inline (0.03 ms against 0.05 for 1 MiB), and
 *     with 1 or 2 others the hand-off still lost (2 or 3 readers: down to
 *     half the throughput with 64 KiB reads).  With 3 or more it never
 *     lost by more than the run-to-run spread.  Only reads count (and
 *     n_aio_rd counts only them): an fsync always runs on io-wq, so a
 *     cached read sent there next to 8 fsyncs queued behind them, p50
 *     0.056 ms inline against 3.05 ms.
 *   - Every page of the range in the page cache, asked with cachestat(2)
 *     (Linux 6.5; ~0.4 us for 256 KiB, ~1.2 us for 1 MiB).  An uncached
 *     buffered read inline is already asynchronous: the kernel starts the
 *     device read and completes the request from the page-unlock wait,
 *     with no worker.  Under IOSQE_ASYNC it blocks an io-wq worker on the
 *     device instead, and with the 4 workers a ring has (see
 *     XTC_IOWQ_BOUND_DEFAULT) 32 cold 1 MiB reads took 37-40 ms against
 *     6-32 ms inline.  Note that cachestat counts a page that readahead
 *     is still reading as cached, so a sequential cold reader whose
 *     readahead runs ahead of it still goes to io-wq and waits there: 8
 *     readers streaming 64 KiB reads lost 17%; 256 KiB reads did not.
 *     The kernel offers no count of pages whose read has finished.
 *
 * Where cachestat is missing (ENOSYS: an older kernel or a seccomp
 * filter) or refused (EPERM: Linux 6.12.12 and later answer only for a
 * file the caller may write), the read stays inline, as before.  The
 * ring's io-wq cap is unchanged: at 4 workers the 32-reader case matches
 * the pool, and a loop that serves only large reads can raise its own
 * (xtc_loop_set_iowq_workers).
 */
#define ASYNC_READ_MIN   (64u * 1024u)
#define ASYNC_READ_BUSY  3

#if defined(SYS_cachestat)
/* What cachestat(2) takes and fills (<linux/mman.h>, Linux 6.5), spelled
 * out so a build against older kernel headers still compiles. */
struct __xtc_cs_range {
	uint64_t off;
	uint64_t len;
};
struct __xtc_cs {
	uint64_t nr_cache;
	uint64_t nr_dirty;
	uint64_t nr_writeback;
	uint64_t nr_evicted;
	uint64_t nr_recently_evicted;
};

/* Set once the kernel answered ENOSYS: it is not asked again. */
static int __xtc_no_cachestat;

/* Whether every page of [off, off + len) is in fd's page cache.  len > 0. */
static int
__range_cached(int fd, int64_t off, uint32_t len)
{
	struct __xtc_cs_range r;
	struct __xtc_cs cs;
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t first, last;

	if (xtc_atomic_load_i32(&__xtc_no_cachestat, xtc_mo_relaxed) ||
	    pg <= 0)
		return 0;
	r.off = (uint64_t)off;
	r.len = len;
	memset(&cs, 0, sizeof cs);
	if (syscall(SYS_cachestat, (unsigned)fd, &r, &cs, 0u) != 0) {
		if (errno == ENOSYS)
			xtc_atomic_store_i32(&__xtc_no_cachestat, 1,
			    xtc_mo_relaxed);
		return 0;
	}
	first = (uint64_t)off / (uint64_t)pg;
	last = ((uint64_t)off + len - 1) / (uint64_t)pg;
	return cs.nr_cache >= last - first + 1;
}
#else
static int
__range_cached(int fd, int64_t off, uint32_t len)
{
	(void)fd; (void)off; (void)len;
	return 0;
}
#endif

/* Should this read go to io-wq rather than complete inline?  See above. */
static int
__read_wants_async(const xtc_io_t *io, const xtc_aio_t *a)
{
	int fl;

	if (a->op != XTC_AIO_PREAD || a->len < ASYNC_READ_MIN ||
	    io->n_aio_rd < ASYNC_READ_BUSY)
		return 0;
	fl = fcntl(a->fd, F_GETFL);
	if (fl < 0 || (fl & O_DIRECT) != 0)
		return 0;
	return __range_cached(a->fd, a->off, a->len);
}

/* Fill sqe for a (an op __aio_submit's range check admitted) and count
 * it in flight.  async: the read goes to io-wq (__read_wants_async). */
static void
__aio_prep(xtc_io_t *io, struct io_uring_sqe *sqe, xtc_aio_t *a, int async)
{
	switch (a->op) {
	case XTC_AIO_PREAD:
		io_uring_prep_read(sqe, a->fd, a->buf, a->len,
		    (unsigned long long)a->off);
		if (async)
			io_uring_sqe_set_flags(sqe, IOSQE_ASYNC);
		break;
	case XTC_AIO_PWRITE:
		io_uring_prep_write(sqe, a->fd, a->buf, a->len,
		    (unsigned long long)a->off);
		break;
	case XTC_AIO_PREADV:
		io_uring_prep_readv(sqe, a->fd,
		    (const struct iovec *)a->iov, (unsigned)a->iovcnt,
		    (unsigned long long)a->off);
		break;
	case XTC_AIO_PWRITEV:
		io_uring_prep_writev(sqe, a->fd,
		    (const struct iovec *)a->iov, (unsigned)a->iovcnt,
		    (unsigned long long)a->off);
		break;
	case XTC_AIO_FSYNC:
		io_uring_prep_fsync(sqe, a->fd, 0);
		break;
	case XTC_AIO_FDATASYNC:
	default:   /* the callers' range check leaves only this */
		io_uring_prep_fsync(sqe, a->fd, IORING_FSYNC_DATASYNC);
		break;
	}
	a->done = 0;   /* plain: our own thread, before the SQE is visible */
	a->res = 0;
	io->n_aio++;   /* until its CQE is reaped; see __ring_rebind */
	io->n_aio_queued++;   /* until a submit hands it over */
	io->n_aio_total++;
	if (a->op == XTC_AIO_PREAD || a->op == XTC_AIO_PREADV)
		io->n_aio_rd++;
	/* Low-bit tag distinguishes this completion from a poll-add CQE. */
	io_uring_sqe_set_data(sqe, (void *)((uintptr_t)a | 1u));
	/* Record the ASK, keyed by the task, so a later "no REAP" can be told
	 * apart from "never submitted".  Emitted before the submit: if the
	 * submit then fails, SUBMIT_FAIL follows and the pair reads correctly. */
	if (__xtc_tail_on(XTC_TAIL_SCHED)) {
		xtc_pid_t lp;
		memset(&lp, 0, sizeof lp);
		lp.loop_id = io->tail_loop_id;
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_SUBMIT, lp,
		    (uint64_t)(uintptr_t)a->tag);
	}
}

static int
__aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	struct io_uring_sqe *sqe;
	int async;

	if (io == NULL || a == NULL || a->fd < 0)
		return XTC_E_INVAL;
	/* Reject an unknown op BEFORE reserving a slot: io_uring_get_sqe
	 * cannot be undone, so a reserved-then-abandoned slot would be
	 * published, with its stale contents, by the next submit. */
	if (a->op < XTC_AIO_PREAD || a->op > XTC_AIO_PWRITEV)
		return XTC_E_INVAL;
	/* Decided before the slot is reserved, so the reserve-to-fill window
	 * (see __get_sqe) holds no system call. */
	async = __read_wants_async(io, a);
	if ((sqe = __get_sqe(io)) == NULL)
		return XTC_E_AGAIN;
	__aio_prep(io, sqe, a, async);
	/* None of this ring's AIO in flight: the device is idle, start it
	 * now (and whatever is queued with it).  Otherwise it waits for the
	 * next poll or flush (see __submit_wait). */
	if (io->n_aio == io->n_aio_queued)
		(void)__ring_submit(io);
	return XTC_OK;
}

/*
 * A chain: n ops linked with IOSQE_IO_LINK, so each starts after the one
 * before it succeeded in full and the kernel ends the rest with -ECANCELED
 * when one fails or moves fewer bytes.  All or nothing: the SQ must have
 * n free slots after a flush, or nothing is reserved (XTC_E_AGAIN), since
 * a reserved slot cannot be given back and a chain cut short would link
 * its last op to whatever SQE comes next.  With flush set, everything
 * queued goes to the kernel now; xtc_aio_submitn sets it on a batch's
 * last chain, so the batch is one submit.  Unflushed, the loop's next
 * poll submits it.
 */
static int
__aio_submit_chain(xtc_io_t *io, xtc_aio_t *as, int n, int flush)
{
	struct io_uring_sqe *sqe;
	int i;

	if (n < 1 || (unsigned)n > XTC_URING_SQ_ENTRIES)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++)
		if (as[i].fd < 0 || as[i].op < XTC_AIO_PREAD ||
		    as[i].op > XTC_AIO_FDATASYNC)
			return XTC_E_INVAL;
	if (io_uring_sq_space_left(&io->ring) < (unsigned)n)
		(void)__ring_submit(io);
	if (io_uring_sq_space_left(&io->ring) < (unsigned)n ||
	    xtc_inject_check("io.uring.sq_full"))
		return XTC_E_AGAIN;
	for (i = 0; i < n; i++) {
		sqe = io_uring_get_sqe(&io->ring);   /* space checked above */
		__aio_prep(io, sqe, &as[i], 0);
		if (i < n - 1)
			io_uring_sqe_set_flags(sqe, IOSQE_IO_LINK);
	}
	if (flush)
		(void)__ring_submit(io);
	return XTC_OK;
}

/* PUBLIC: int __xtc_io_aio_submit_chain __P((xtc_io_t *, xtc_aio_t *, int, int)); */
int
__xtc_io_aio_submit_chain(xtc_io_t *io, xtc_aio_t *as, int n, int flush)
{
	int rc;
	if (io == NULL || as == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __aio_submit_chain(io, as, n, flush);
	__xtc_unsafe_leave();
	return rc;
}

/*
 * Whether this kernel runs IORING_OP_OPENAT, STATX, RENAMEAT and
 * UNLINKAT (5.6, 5.6, 5.11, 5.11): probed once per process, since every
 * ring runs on the same kernel.  0 = unknown, 1 = all four, -1 = not.
 */
static int __uring_ns_ok;

static int
__uring_ns_supported(xtc_io_t *io)
{
	struct io_uring_probe *pr;
	int v = xtc_atomic_load_i32(&__uring_ns_ok, xtc_mo_relaxed);

	if (v != 0)
		return v > 0;
	v = -1;
	if ((pr = io_uring_get_probe_ring(&io->ring)) != NULL) {
		if (io_uring_opcode_supported(pr, IORING_OP_OPENAT) &&
		    io_uring_opcode_supported(pr, IORING_OP_STATX) &&
		    io_uring_opcode_supported(pr, IORING_OP_RENAMEAT) &&
		    io_uring_opcode_supported(pr, IORING_OP_UNLINKAT))
			v = 1;
		io_uring_free_probe(pr);
	}
	xtc_atomic_store_i32(&__uring_ns_ok, v, xtc_mo_relaxed);
	return v > 0;
}

/*
 * A native namespace op.  The kernel runs these on its io-wq threads (a
 * path walk can block), so they cost a punt each, as the blocking pool
 * costs a hand-off; what they save is the pool's thread and its queue.
 * Stat and open need work after the CQE (the statx -> xtc_fs_stat_t
 * conversion, xtc_fs_open's post-open fixups), which the waking fiber
 * does: its __xtc_fs_ns carries the statx buffer.
 */
static int
__aio_submit_ns(xtc_io_t *io, xtc_aio_t *a)
{
	struct __xtc_fs_ns *ns = a->buf;
	struct io_uring_sqe *sqe;

	if (ns == NULL || ns->op == __XTC_FS_NS_DIRREAD ||
	    ns->op == __XTC_FS_NS_SYNCDIR || !__uring_ns_supported(io))
		return XTC_E_NOSYS;
	if ((sqe = __get_sqe(io)) == NULL)
		return XTC_E_AGAIN;
	switch (ns->op) {
	case __XTC_FS_NS_OPEN:
		io_uring_prep_openat(sqe, AT_FDCWD, ns->path,
		    __xtc_fs_oflags(ns->flags), 0644);
		break;
	case __XTC_FS_NS_STAT:
		io_uring_prep_statx(sqe, AT_FDCWD, ns->path,
		    (ns->flags & XTC_FS_NOFOLLOW) != 0 ?
		        AT_SYMLINK_NOFOLLOW : 0,
		    STATX_TYPE | STATX_MODE | STATX_SIZE | STATX_MTIME,
		    (struct statx *)ns->stx);
		break;
	case __XTC_FS_NS_RENAME:
		io_uring_prep_renameat(sqe, AT_FDCWD, ns->path, AT_FDCWD,
		    ns->path2, 0);
		break;
	default:   /* __XTC_FS_NS_UNLINK */
		io_uring_prep_unlinkat(sqe, AT_FDCWD, ns->path, 0);
		break;
	}
	a->done = 0;
	a->res = 0;
	io->n_aio++;
	io->n_aio_queued++;
	io->n_aio_total++;
	io_uring_sqe_set_data(sqe, (void *)((uintptr_t)a | 1u));
	if (io->n_aio == io->n_aio_queued)
		(void)__ring_submit(io);
	return XTC_OK;
}

/*
 * The reaper's half of a native namespace op, before it publishes done:
 * a stat's statx becomes the caller's xtc_fs_stat_t, an opened fd gets
 * xtc_fs_open's post-open fixups.  The fiber is parked until done, so
 * its __xtc_fs_ns and *out are ours to write.
 */
static void
__aio_ns_complete(xtc_aio_t *a, int res)
{
	struct __xtc_fs_ns *ns = a->buf;
	const struct statx *x = (const struct statx *)ns->stx;
	xtc_fs_stat_t full;
	unsigned m;

	if (res < 0)
		return;
	if (ns->op == __XTC_FS_NS_OPEN) {
		__xtc_fs_opened(res, ns->flags);
		return;
	}
	if (ns->op != __XTC_FS_NS_STAT)
		return;
	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.bytes = (int64_t)x->stx_size;
	full.mtime_ns = (int64_t)x->stx_mtime.tv_sec * 1000000000LL +
	    x->stx_mtime.tv_nsec;
	m = x->stx_mode;
	full.is_dir = S_ISDIR(m) ? 1 : 0;
	full.kind = S_ISREG(m) ? XTC_FS_KIND_REGULAR :
	    S_ISDIR(m)         ? XTC_FS_KIND_DIR :
	    S_ISLNK(m)         ? XTC_FS_KIND_SYMLINK :
	                         XTC_FS_KIND_OTHER;
	(void)__xtc_sized_out(ns->out, &full, sizeof full);
}

/*
 * Zero-copy send (xtc_net_send_zc).  IORING_OP_SEND_ZC (Linux 6.0) posts
 * two CQEs for one SQE: the send's result, flagged IORING_CQE_F_MORE when
 * a notification follows, and then the notification (IORING_CQE_F_NOTIF),
 * once the kernel holds no reference to the pages.  The reaper keeps the
 * first one's result and publishes done at the second, so the fiber
 * wakes only when the caller may touch the buffer again.  A send that
 * fails before it pins anything posts one CQE, without F_MORE.
 *
 * MSG_WAITALL makes the kernel retry a short send inside the request, so
 * one SQE carries the whole buffer on a stream socket; MSG_NOSIGNAL as
 * every send here.  Probed once per process, as the namespace ops are.
 */
#if defined(IORING_CQE_F_NOTIF)
#define __XTC_CQE_F_NOTIF IORING_CQE_F_NOTIF
static int __uring_zc_ok;

static int
__uring_zc_supported(xtc_io_t *io)
{
	struct io_uring_probe *pr;
	int v = xtc_atomic_load_i32(&__uring_zc_ok, xtc_mo_relaxed);

	if (v != 0)
		return v > 0;
	v = -1;
	if ((pr = io_uring_get_probe_ring(&io->ring)) != NULL) {
		if (io_uring_opcode_supported(pr, IORING_OP_SEND_ZC))
			v = 1;
		io_uring_free_probe(pr);
	}
	xtc_atomic_store_i32(&__uring_zc_ok, v, xtc_mo_relaxed);
	return v > 0;
}
#else
#define __XTC_CQE_F_NOTIF 0u
#endif

static int
__aio_submit_zc(xtc_io_t *io, xtc_aio_t *a)
{
	struct io_uring_sqe *sqe;

	if (a->fd < 0 || a->op != __XTC_AIO_SENDZC)
		return XTC_E_INVAL;
#if !defined(IORING_CQE_F_NOTIF)
	(void)sqe;
	return XTC_E_NOSYS;   /* liburing before 2.3: no SEND_ZC */
#else
	if (!__uring_zc_supported(io))
		return XTC_E_NOSYS;
	if ((sqe = __get_sqe(io)) == NULL)
		return XTC_E_AGAIN;
	io_uring_prep_send_zc(sqe, a->fd, a->buf, a->len,
	    MSG_WAITALL | MSG_NOSIGNAL, 0);
	a->done = 0;
	a->res = 0;
	a->iovcnt = 0;   /* 1 once the send's own CQE is in (see the reaper) */
	io->n_aio++;
	io->n_aio_queued++;
	io->n_aio_total++;
	io_uring_sqe_set_data(sqe, (void *)((uintptr_t)a | 1u));
	if (io->n_aio == io->n_aio_queued)
		(void)__ring_submit(io);
	return XTC_OK;
#endif
}

/* PUBLIC: int __xtc_io_send_zc __P((xtc_io_t *, xtc_aio_t *)); */
int
__xtc_io_send_zc(xtc_io_t *io, xtc_aio_t *a)
{
	int rc;
	if (io == NULL || a == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __aio_submit_zc(io, a);
	__xtc_unsafe_leave();
	return rc;
}

/* PUBLIC: int __xtc_io_aio_submit_ns __P((xtc_io_t *, xtc_aio_t *)); */
int
__xtc_io_aio_submit_ns(xtc_io_t *io, xtc_aio_t *a)
{
	int rc;
	if (io == NULL || a == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK)
		rc = __aio_submit_ns(io, a);
	__xtc_unsafe_leave();
	return rc;
}

static int
__mod_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	struct __xtc_uring_fd *uf;
	int rc;
	if (io == NULL || fd < 0 || interest == 0)
		return XTC_E_INVAL;
	uf = __find_fd(io, fd);
	if (uf == NULL || uf->is_wakeup)
		return XTC_E_INVAL;
	/*
	 * Retire the old node and arm a FRESH one; do NOT cancel and
	 * re-arm in place under the same user_data.  Re-arming left two
	 * poll generations sharing one node, and then a single
	 * xtc_io_del_fd plus the reap path's "terminal CQE means the last
	 * completion" rule freed the node on the FIRST generation's
	 * terminal CQE while the second could still deliver against it --
	 * an invalid read plus a double free (reg -> mod -> del -> poll).
	 * One node, one poll, so the rule holds by construction.
	 *
	 * Add BEFORE retire: the new node replaces the old in io->tab, so a
	 * failed add leaves the old registration as the only one and fully
	 * intact, and the fd is never left unwatched in between.  The
	 * poll_remove names the OLD node's user_data, so it cannot cancel
	 * the replacement.
	 */
	if ((rc = __add_fd(io, fd, interest, tag, 0)) != XTC_OK)
		return rc;
	__retire_fd(io, uf, 0);
	return XTC_OK;
}

static int
__del_fd(xtc_io_t *io, int fd)
{
	struct __xtc_uring_fd *uf;
	if (io == NULL || fd < 0) return XTC_E_INVAL;
	uf = __find_fd(io, fd);
	if (uf == NULL || uf->is_wakeup) return XTC_E_INVAL;
	/* An armed socket poll lingers instead of being cancelled: the
	 * caller is usually a fiber that will park on it again before the
	 * loop polls (see __adopt_linger).  Nothing to submit then.  An
	 * armed node without an identity (the fd was busy before) is
	 * cancelled, and its next registration takes one. */
	io->idle[fd] = (unsigned char)(uf->armed != 0);
	__retire_fd(io, uf, 1);   /* a cancel stays queued for the poll */
	return XTC_OK;
}

/*
 * Submit everything queued, now, without waiting (see __submit_wait).
 * The loop calls it after a fiber yields (a yielder stays runnable, so
 * the run queue does not drain and the loop's poll does not come) and
 * every IO_SUBMIT_QUANTUM runs, so neither queued AIO nor a parked
 * fiber's POLL_ADD waits for the 64-run fairness poll on a busy loop.
 * Only the owner submits.
 */
void
__xtc_io_flush(xtc_io_t *io)
{
	if (io == NULL || io->ring_dead ||
	    xtc_atomic_load_u64(&io->owner_tok, xtc_mo_relaxed) !=
	        __self_tok() ||
	    io_uring_sq_ready(&io->ring) == 0)
		return;
	__xtc_unsafe_enter();
	(void)__ring_submit(io);
	__xtc_unsafe_leave();
}

/*
 * Registration accounting for tests and diagnostics: live registrations
 * (excluding the wakeup fd), retired nodes still awaiting their terminal
 * CQE, and nodes queued for an SQE.  After every registration is deleted
 * and the CQ drained, zombies and pending must both reach 0.
 */
int
__xtc_io_reg_stats(xtc_io_t *io, int *live, int *zombies, int *pending)
{
	struct __xtc_uring_fd *p;
	int i, n = 0;
	if (io == NULL)
		return XTC_E_INVAL;
	for (i = 0; i < io->tab_cap; i++)
		if (io->tab[i] != NULL && !io->tab[i]->is_wakeup)
			n++;
	if (live != NULL)
		*live = n;
	if (zombies != NULL)   /* retired with a poll still in the kernel */
		*zombies = io->n_zombies + io->n_lingers;
	n = 0;
	for (p = io->pending; p != NULL; p = p->pnext)
		if (!p->is_wakeup)
			n++;
	if (pending != NULL)
		*pending = n;
	return XTC_OK;
}

/*
 * Cross-loop deferred unregister.  Called when a fiber that parked on
 * THIS io's loop was woken via a non-fd path and work-stolen, so its
 * xtc_proc_wait_fd cleanup runs on a DIFFERENT OS thread than this io's
 * owner.  Calling xtc_io_del_fd directly from that foreign thread would
 * race the single-owner fd table AND the single-producer SQ ring.
 * Instead, queue the fd under del_lock and nudge the owning loop; it
 * drains this queue at the top of its next xtc_io_poll and performs the
 * real unregister on its own thread.  Internal (declared in io_int.h).
 */
/*
 * The calling thread starts running this io's loop (an executor worker at
 * startup, xtc_loop_run on entry): it becomes the owner now, before any
 * fiber runs, so a cross-loop cleanup on a peer thread always defers its
 * unregister to it (a home loop whose fibers were all work-stolen can
 * run its own queue for a long window without polling).  On a
 * SINGLE_ISSUER ring this is also where the ring is bound to the thread,
 * or rebuilt for it if a previous run's thread owned it (see __own).  A
 * failure is reported by the loop's next poll.
 */
void
__xtc_io_set_owner(xtc_io_t *io)
{
	if (io == NULL)
		return;
	__xtc_unsafe_enter();
	if (__own(io, 1) == XTC_OK)
		xtc_atomic_store_i32(&io->owner_active, 1, xtc_mo_release);
	__xtc_unsafe_leave();
}

/*
 * Reap until none of this io's file AIO is in the kernel, keeping what
 * the reap returns -- the AIO completions and any readiness reaped
 * alongside -- in io->carry for the next poll.  This waits for the I/O
 * itself (a read or fsync in flight when the loop was stopped).  Owner
 * only.
 *
 * bounded (teardown only): an op still in flight after
 * XTC_URING_AIO_DRAIN_NS (at once under the "io.uring.aio_drain_cancel"
 * test injection) is cancelled, since a read on an empty pipe would
 * never end (xtc_aio_* is for files).  IORING_ASYNC_CANCEL_ANY | _ALL cancels
 * every request of the ring, polls included.  That is safe only because the
 * bounded drain runs at teardown, where io_uring_queue_exit is about to cancel
 * those polls anyway, and the reap path already eats a poll's -ECANCELED.  A
 * cancelled op completes with -ECANCELED.  An op the kernel has already
 * started (-EALREADY: a file read, an fsync) cannot be cancelled and is
 * waited for.
 *
 * shortcut: before Linux 5.19 (no CANCEL_ANY) the cancel fails with
 * -EINVAL and an op that never completes still holds the exit; cancel
 * by user_data needs a list of the in-flight xtc_aio_t if that matters.
 */
#define XTC_URING_AIO_DRAIN_NS (5000LL * 1000 * 1000)

static void
__aio_drain(xtc_io_t *io, int bounded)
{
	xtc_io_event_t ev[64];
	xtc_io_event_t *nc;
	struct io_uring_sqe *sqe;
	int64_t t0 = 0, now = 0;
	int n, cancelled = !bounded;

	(void)__os_clock_mono(&t0);
	while (io->n_aio > 0 && !io->ring_dead) {
		if (!cancelled && __os_clock_mono(&now) == XTC_OK &&
		    (now - t0 >= XTC_URING_AIO_DRAIN_NS ||
		        xtc_inject_check("io.uring.aio_drain_cancel"))) {
			cancelled = 1;
#if defined(IORING_ASYNC_CANCEL_ANY)
			if ((sqe = __get_sqe(io)) != NULL) {
				io_uring_prep_rw(IORING_OP_ASYNC_CANCEL, sqe,
				    -1, NULL, 0, 0);
				sqe->cancel_flags = IORING_ASYNC_CANCEL_ANY |
				    IORING_ASYNC_CANCEL_ALL;
				io_uring_sqe_set_data(sqe, NULL);
			}
#else
			(void)sqe;
#endif
		}
		n = 0;
		if (__poll(io, ev, (int)(sizeof ev / sizeof ev[0]),
		    100LL * 1000 * 1000, &n) != XTC_OK)
			break;
		if (n == 0)
			continue;
		if (io->n_carry + n > io->cap_carry) {
			int nc_cap = (io->n_carry + n) * 2;
			if (__os_realloc(io->carry, (size_t)nc_cap * sizeof *nc,
			    (void **)&nc) != XTC_OK)
				break;   /* shortcut: no memory loses these wakes; a parked fiber stays parked */
			io->carry = nc;
			io->cap_carry = nc_cap;
		}
		memcpy(io->carry + io->n_carry, ev, (size_t)n * sizeof *ev);
		io->n_carry += n;
	}
}

/*
 * The calling thread stops running this io's loop.  See io_int.h.
 *
 * File AIO still in the kernel is reaped here (__aio_drain), on every
 * ring type.  A SINGLE_ISSUER ring posts completions only when its
 * issuer waits for them, and the next owner gets a NEW ring
 * (__ring_rebind), so an op left in flight would never complete for the
 * fiber parked on it.  A COOP or plain ring (every kernel before 6.1, or
 * DEFER refused) used to skip the drain, and a loop stopped and finied
 * with an op in flight freed the fiber's stack and buffer while the
 * kernel still owned them.  The wait is unbounded, as it always was on
 * a DEFER ring: the op is a file op the fiber will resume from, so it
 * is not cancelled here.  A loop that ran to idle has nothing in
 * flight: the common case is one comparison.  The io stays owned by this
 * thread, so a peer's cleanup still queues to it, and a later run on
 * this same thread keeps the ring.
 */
void
__xtc_io_owner_leave(xtc_io_t *io)
{
	if (io == NULL ||
	    xtc_atomic_load_u64(&io->owner_tok, xtc_mo_relaxed) != __self_tok())
		return;
	__xtc_unsafe_enter();
	if (io->n_aio > 0)
		__aio_drain(io, 0);
	/* SQEs still queued (submission is deferred, see __submit_wait) stay
	 * for the next owner's poll.  Queued AIO is in n_aio, so the drain
	 * above submitted it; a rebuild re-arms every live poll and frees
	 * the retired nodes.  On a COOP ring the next owner submits them:
	 * from here they would belong to a thread that may be about to
	 * exit, and the kernel cancels an exiting task's requests. */
	xtc_atomic_store_i32(&io->owner_active, 0, xtc_mo_release);
	__xtc_unsafe_leave();
}

/* Reap every file AIO still in the kernel before the io's memory goes
 * (xtc_loop_destroy, before any fiber stack is freed).  See io_int.h. */
void
__xtc_io_aio_drain(xtc_io_t *io)
{
	if (io == NULL || io->n_aio == 0)
		return;
	__xtc_unsafe_enter();
	if (__own(io, 0) == XTC_OK)
		__aio_drain(io, 1);
	__xtc_unsafe_leave();
}

int
__xtc_io_defer_del_fd(xtc_io_t *io, int fd)
{
	uint64_t cur;

	if (io == NULL || fd < 0) return XTC_E_INVAL;
	/*
	 * If we ARE the io's owner, unregister inline -- this is the common
	 * case (a fiber re-parking on the same fd on its own loop) and MUST
	 * be synchronous: deferring it would leave the old registration in
	 * io->tab so the immediate re-register in the next xtc_proc_wait_fd
	 * sees a duplicate and fails, stranding the fiber.  Only a genuinely
	 * different thread defers.  An io nobody has touched has no fd
	 * registered (registering makes the caller the owner), so there is
	 * nothing to delete: answer as __del_fd would, without binding the
	 * ring to this thread.
	 */
	cur = xtc_atomic_load_u64(&io->owner_tok, xtc_mo_acquire);
	if (cur == 0)
		return XTC_E_INVAL;
	if (cur == __self_tok())
		return xtc_io_del_fd(io, fd);
	(void)__xtc_mtx_lock(&io->del_lock);
	if (io->n_pending_del >= io->cap_pending_del) {
		int newcap = io->cap_pending_del ? io->cap_pending_del * 2 : 16;
		int *np = NULL;
		if (__os_realloc(io->pending_del,
		    (size_t)newcap * sizeof(int), (void **)&np) != XTC_OK) {
			(void)__xtc_mtx_unlock(&io->del_lock);
			return XTC_E_NOMEM;
		}
		io->pending_del = np;
		io->cap_pending_del = newcap;
	}
	io->pending_del[io->n_pending_del++] = fd;
	xtc_atomic_store_i32(&io->has_pending_del, 1, xtc_mo_release);
	(void)__xtc_mtx_unlock(&io->del_lock);
	/* Nudge the owner out of its I/O wait so it drains promptly. */
	return xtc_io_wakeup(io);
}

/*
 * Drain the deferred-unregister queue on the OWNING loop thread (called
 * from xtc_io_poll only).  Performs the real xtc_io_del_fd for each
 * queued fd on this thread, so the fd table + SQ ring stay
 * single-owner.
 */
static void
__drain_pending_del(xtc_io_t *io)
{
	int local[32];
	int n = 0, i;
	if (xtc_atomic_load_i32(&io->has_pending_del, xtc_mo_acquire) == 0)
		return;
	for (;;) {
		(void)__xtc_mtx_lock(&io->del_lock);
		n = io->n_pending_del;
		if (n > (int)(sizeof local / sizeof local[0]))
			n = (int)(sizeof local / sizeof local[0]);
		for (i = 0; i < n; i++)
			local[i] = io->pending_del[i];
		/* shift the remainder down */
		if (n < io->n_pending_del) {
			int r = io->n_pending_del - n, j;
			for (j = 0; j < r; j++)
				io->pending_del[j] = io->pending_del[n + j];
			io->n_pending_del = r;
		} else {
			io->n_pending_del = 0;
			xtc_atomic_store_i32(&io->has_pending_del, 0,
			    xtc_mo_relaxed);
		}
		(void)__xtc_mtx_unlock(&io->del_lock);
		for (i = 0; i < n; i++)
			(void)xtc_io_del_fd(io, local[i]);
		if (n < (int)(sizeof local / sizeof local[0]))
			break;   /* fewer than a full batch remained -> done */
	}
}

/* XTC_NOALLOC_BEGIN: io_uring per-poll CQE reap path (PLAN.md 19.23).
 * KNOWN GAP (flagged in the s_noalloc rollout report, not silenced):
 * the zombie-reap branch a few lines below (the `if (uf != NULL &&
 * uf->dead)` block) calls __os_free(uf) to release a deregistered
 * fd's node once its terminal CQE drains.  That call is bounded to
 * once per xtc_io_del_fd (not once per steady-state poll), so it is
 * carved OUT of this marked region below rather than hidden behind an
 * XTC_NOALLOC_OK -- the region resumes immediately after it.  The
 * steady-state dispatch of a ready fd, an AIO completion, or the
 * wakeup event never allocates. */
/*
 * Record that a CQE's life ended here, and what tag it resolved to.
 *
 * tag == NULL means the completion was consumed and NOT handed to dispatch.
 * That is correct for the wakeup pipe and for a poll_remove cancel, and it is
 * also the signature of a completion dropped because its registration was
 * already torn down -- a timeline that cannot see the discard cannot tell a
 * deliberate one from a bug, which is the whole reason this exists.
 */
static void
__tail_reap(xtc_io_t *io, void *tag)
{
	xtc_pid_t lp;
	if (!__xtc_tail_on(XTC_TAIL_SCHED))
		return;
	memset(&lp, 0, sizeof lp);
	lp.loop_id = io->tail_loop_id;
	__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_REAP, lp,
	    (uint64_t)(uintptr_t)tag);
}

static int
__poll(xtc_io_t *io, xtc_io_event_t *events, int max,
       int64_t timeout_ns, int *n_out)
{
	struct __kernel_timespec ts, *tsp;
	int got = 0;
	unsigned spent = 0, cap;
	struct io_uring_cqe *cqe;
	int rc;

	/* Owner-thread drain of any cross-loop deferred unregisters queued
	 * by foreign threads (see __xtc_io_defer_del_fd).  Done here so the
	 * fd table + SQ ring are only ever mutated by this io's own loop. */
	__drain_pending_del(io);
	/* Lingering polls nobody re-registered since the last poll: cancel
	 * them (see __linger_cancel_all).  */
	if (io->lingers != NULL)
		__linger_cancel_all(io);
	/* Any arm/re-arm/cancel the SQ had no room for goes in now, before
	 * this poll can block on its outcome. */
	if (io->pending != NULL)
		__flush_pending(io);   /* may free a retired node: bounded per del */

	if (timeout_ns < 0) {
		tsp = NULL;
	} else {
		ts.tv_sec  = timeout_ns / 1000000000LL;
		ts.tv_nsec = timeout_ns % 1000000000LL;
		tsp = &ts;
	}

	/* Submit everything queued and wait for at least one CQE (or the
	 * timeout), in one enter. */
	rc = __submit_wait(io, &cqe, tsp);
	if (rc == -ETIME || rc == -EINTR) return XTC_OK;
	if (rc < 0) {
		errno = -rc;
		return XTC_E_INTERNAL;
	}
	/* The kernel sets this flag while completions it could not fit in
	 * the CQ wait on its overflow list; the drain below flushes them.
	 * One shared-memory load per poll; counted for xtc_exec_loop_stats
	 * because a CQ that overflows is sized too small for the load. */
	if (IO_URING_READ_ONCE(*io->ring.sq.kflags) & IORING_SQ_CQ_OVERFLOW)
		xtc_atomic_store_u64(&io->n_cq_overflow,
		    io->n_cq_overflow + 1, xtc_mo_relaxed);

	/* Drain the available CQEs until max events are DELIVERED.  The
	 * budget counts only what is handed back: CQEs that are consumed and
	 * dropped (cancel results, completions for retired nodes) are cheap,
	 * and counting them let a CQ full of such leftovers -- the state CQ
	 * overflow leaves behind -- return n == 0 again and again while real
	 * readiness waited behind it.
	 *
	 * CQ overflow needs no separate handling here: when the CQ ring is
	 * empty and the kernel holds overflowed CQEs (IORING_SQ_CQ_OVERFLOW),
	 * io_uring_peek_cqe enters the kernel with GETEVENTS, which flushes
	 * them into the ring, so this loop drains the overflow list too.
	 *
	 * We coalesce all wakeup CQEs into a single XTC_IO_WAKEUP event per
	 * poll, matching the M2 W3 coalesce contract. */
	int wakeup_emitted = 0, rearmed = 0, drop;
	/* Hard bound on CQEs consumed per call, so a steady stream that
	 * delivers nothing (repeated wakeups after the first is coalesced)
	 * cannot keep us here: one full CQ beyond the event budget. */
	cap = (unsigned)max + io->ring.cq.ring_entries;
	while (got < max && spent++ < cap) {
		struct __xtc_uring_fd *uf;
		void *data;
		if (cqe == NULL) {
			if (io_uring_peek_cqe(&io->ring, &cqe) != 0) break;
		}
		data = io_uring_cqe_get_data(cqe);
		/* Low bit tags an async file-I/O completion (xtc_aio_t *);
		 * __xtc_uring_fd pointers are calloc-aligned, so bit 0 is 0. */
		if (((uintptr_t)data & 1u) != 0) {
			xtc_aio_t *a = (xtc_aio_t *)((uintptr_t)data & ~(uintptr_t)1);
			/* Copy the tag first: a lives on the parked fiber's
			 * stack, and once done is set that fiber may run on
			 * another thread, return and reuse the frame.  The done
			 * store is the last access to a. */
			void *tag = a->tag;
			/* A zero-copy send's first CQE, with a notification to
			 * come: keep its result, and wait for the
			 * notification (__aio_submit_zc). */
			if (a->op == __XTC_AIO_SENDZC &&
			    (cqe->flags & __XTC_CQE_F_NOTIF) == 0 &&
			    (cqe->flags & IORING_CQE_F_MORE) != 0) {
				a->res = cqe->res;
				a->iovcnt = 1;
				io_uring_cqe_seen(&io->ring, cqe);
				cqe = NULL;
				continue;
			}
			io->n_aio--;
			if (a->op == XTC_AIO_PREAD || a->op == XTC_AIO_PREADV)
				io->n_aio_rd--;
			if (a->op >= __XTC_FS_NS_OPEN &&
			    a->op != __XTC_AIO_SENDZC)
				__aio_ns_complete(a, cqe->res);
			if (a->op != __XTC_AIO_SENDZC || a->iovcnt == 0)
				a->res = cqe->res;
			/* Release: publish res BEFORE the done flag the parked
			 * fiber acquires, so a fiber that sees done sees res.
			 * We are the REAPING thread; the fiber is another. */
			__xtc_aio_done_set(a);
			if (got < max) {
				events[got].fd = -1;
				events[got].tag = tag;
				events[got].flags = XTC_IO_AIO;
				got++;
			}
			__tail_reap(io, tag);
			io_uring_cqe_seen(&io->ring, cqe);
			cqe = NULL;
			continue;
		}
		uf = (struct __xtc_uring_fd *)data;
		if (uf != NULL && uf->dead) {
/* XTC_NOALLOC_END -- see the KNOWN GAP note above xtc_io_poll: the
 * next block's __os_free(uf) is a real, bounded (per-deregistration,
 * not per-poll) allocator touch left OUT of the marked region rather
 * than hidden behind an exception marker. */
			/* Registration was deleted.  Do not dispatch to it.
			 * Once its poll delivers the terminal CQE (no
			 * IORING_CQE_F_MORE: the -ECANCELED from poll_remove,
			 * or a lingering poll that fired with nobody parked),
			 * no further CQE can reference uf, so it is safe to
			 * free (or, if it is still queued for a cancel the SQ
			 * had no room for, __flush_pending frees it).  A
			 * lingering socket's readiness is not lost: the next
			 * registration's poll is level-checked when armed. */
			if (!(cqe->flags & IORING_CQE_F_MORE)) {
				uf->armed = 0;
				if (uf->linger)
					__linger_unlink(io, uf);
				else
					__zombie_unlink(io, uf);
				if (!uf->pending)
					__node_free(uf);
			}
			/* Consumed and deliberately NOT dispatched: the
			 * registration was deleted.  Recorded with tag 0 so
			 * the discard is VISIBLE -- an invisible drop here is
			 * exactly the shape of a lost wake. */
			__tail_reap(io, NULL);
			io_uring_cqe_seen(&io->ring, cqe);
			cqe = NULL;
			continue;
/* XTC_NOALLOC_BEGIN: resuming the steady-state dispatch path (ready fd
 * / wakeup) after the zombie-reap carve-out above. */
		}
		/*
		 * A terminal CQE for a LIVE node means the kernel ended its
		 * poll: always for the single-shot wakeup poll, and for a
		 * multishot when the CQ was full at the moment it fired (the
		 * kernel then ends the poll and queues its final CQE on the
		 * overflow list).  Nothing is watching the fd any more, so
		 * re-arm it -- before, a registration that hit CQ overflow
		 * stayed in the table but never reported readiness again, and
		 * its eventual del parked the node on the zombie list waiting
		 * for a terminal CQE that had already come: 4488 of 5000 nodes
		 * leaked per cycle in the overflow reproducer.  -ECANCELED
		 * (the submitting thread exited) and -EOVERFLOW are re-armed
		 * too; any other error (e.g. -EBADF) is reported and NOT
		 * re-armed, since it would fail the same way on every poll.
		 */
		drop = 0;
		if (uf != NULL && !(cqe->flags & IORING_CQE_F_MORE)) {
			uf->armed = 0;
			/* The kernel ended the poll without an fd error:
			 * re-arm silently, nothing to report. */
			drop = !uf->is_wakeup && (cqe->res == -ECANCELED ||
			    cqe->res == -EOVERFLOW);
			if (uf->is_wakeup) {
				__node_kick(io, uf);
				rearmed = 1;
			} else if (cqe->res >= 0 || drop) {
				/* One-shot: re-arm at the NEXT poll, after the
				 * caller has handled (and normally deleted)
				 * this one -- re-armed now, a still-ready fd
				 * would complete again inside this reap. */
				__node_defer(io, uf);
			}
		}
		if (uf != NULL && !drop) {
			if (uf->is_wakeup) {
				/* Re-arm the single-shot wakeup poll BEFORE draining
				 * the pipe.  Ordering is the fix for the cross-thread
				 * idle-loop wake miss (carrier report 2026-07-06): if
				 * we drained first and re-armed after, a foreign
				 * xtc_io_wakeup write landing in that window would
				 * find no armed poll and be missed, hanging the idle
				 * loop forever.  Re-arming first means the poll is
				 * always armed across the drain, so any write -- before
				 * or after the drain -- surfaces a CQE and breaks the
				 * next io_uring_wait.  (A write between re-arm and
				 * drain is caught by the already-armed poll; a byte
				 * still present at re-arm fires the poll immediately
				 * -- level-triggered -- which the next poll coalesces.)
				 * The re-arm was prepared just above (__node_kick);
				 * submit it now.  If the SQ had no room it is queued
				 * on io->pending, which the next poll flushes before
				 * it can block -- it is never dropped.
				 *
				 * Only the FIRST wakeup CQE of a poll is submitted
				 * inline (its drain follows).  A later one finds the
				 * pipe already drained by this call, so its re-arm
				 * waits for the end-of-poll submit: submitted here, a
				 * still-readable pipe completes it at once and the
				 * next peek finds another wakeup CQE -- a self-feeding
				 * io_uring_enter chain bounded only by the reap cap
				 * (max + CQ size, ~528 enters on the default ring). */
				if (!wakeup_emitted) {
					int drc;
					(void)__ring_submit(io);
					rearmed = 0;
					drc = __xtc_io_drain_wakeup(io);
					if (drc != XTC_OK) {
						__tail_reap(io, NULL);
						io_uring_cqe_seen(&io->ring, cqe);
						return drc;
					}
					if (got < max) {
						events[got].tag = NULL;
						events[got].flags = XTC_IO_WAKEUP;
						events[got].fd = -1;
						got++;
					}
					wakeup_emitted = 1;
				}
			} else {
				if (cqe->res < 0) {
					if (got < max) {
						events[got].tag = uf->tag;
						events[got].flags = XTC_IO_ERR;
						events[got].fd = uf->fd;
						got++;
					}
				} else {
					if (got < max) {
						events[got].tag = uf->tag;
						events[got].fd = uf->fd;
						events[got].flags =
						    __pollres_to_flags((uint32_t)cqe->res);
						got++;
					}
				}
			}
		}
		/* uf==NULL is a poll_remove cancel CQE (user_data NULL by
		 * design); the wakeup pipe has no task either.  Both report
		 * tag 0, which is why REAP alone is not a bug signal -- it is
		 * the JOIN that matters. */
		__tail_reap(io, (uf != NULL && !uf->is_wakeup) ? uf->tag : NULL);
		io_uring_cqe_seen(&io->ring, cqe);
		cqe = NULL;
	}
	if (rearmed)
		(void)__ring_submit(io);
	*n_out = got;
	/*
	 * We filled the budget, so there may be more in the CQ than we took.
	 * Recorded because LOOP_POLL only covers IDLE polls, leaving "polled
	 * and left some behind" -- the state that explains a pinned backlog on
	 * a live loop -- with no event at all.
	 */
	if (got >= max && __xtc_tail_on(XTC_TAIL_SCHED)) {
		xtc_pid_t lp;
		memset(&lp, 0, sizeof lp);
		lp.loop_id = io->tail_loop_id;
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_POLL_FULL, lp,
		    (uint64_t)max);
	}
	return XTC_OK;
}
/* XTC_NOALLOC_END */

/*
 * Events a leaving owner reaped (__xtc_io_owner_leave) come first, and
 * alone: they are already consumed from the ring.  Rare.
 */
static int
__poll_carry(xtc_io_t *io, xtc_io_event_t *events, int max, int *n_out)
{
	int got = io->n_carry < max ? io->n_carry : max;

	memcpy(events, io->carry, (size_t)got * sizeof *events);
	memmove(io->carry, io->carry + got,
	    (size_t)(io->n_carry - got) * sizeof *events);
	io->n_carry -= got;
	*n_out = got;
	return XTC_OK;
}

/* PUBLIC: int xtc_io_poll __P((xtc_io_t *, xtc_io_event_t *, int, int64_t, int *)); */
/*
 * The reap path is an SQ producer too (wakeup / multishot re-arms, the
 * pending flush, zombie frees), so it holds the same bracket as the
 * fiber-side producers above.  The loop polls from the scheduler, where
 * no fiber is current and a tick cannot redirect anyway; the bracket is
 * for a fiber that polls directly.  It spans the blocking wait, which is
 * harmless: the tick source is per-thread CPU time, idle while blocked.
 */
int
xtc_io_poll(xtc_io_t *io, xtc_io_event_t *events, int max,
            int64_t timeout_ns, int *n_out)
{
	int rc;
	if (io == NULL || events == NULL || max <= 0 || n_out == NULL)
		return XTC_E_INVAL;
	*n_out = 0;
	__xtc_unsafe_enter();
	if ((rc = __own(io, 0)) == XTC_OK) {
		if (io->n_carry > 0)
			rc = __poll_carry(io, events, max, n_out);
		else
			rc = __poll(io, events, max, timeout_ns, n_out);
	}
	__xtc_unsafe_leave();
	return rc;
}

/*
 * ---- L2: io_uring ring-pointer preempt ---------------------------
 *
 * INSPIRED BY Glommio (Glauber Costa / ScyllaDB): its need_preempt()
 * (glommio src/reactor.rs) is just `*cq.khead != *cq.ktail` on a
 * dedicated "latency" ring whose only traffic is a TIMEOUT SQE
 * (glommio src/sys/uring.rs: preempt_pointers / the LatencyRing).  Two
 * relaxed/acquire loads of the ring's own head/tail -- NO syscall, NO
 * signal, NO async-signal-safety worry, and NO wrong-thread signal-
 * delivery bug (the class libxtc fought in v1.34.1).
 *
 * libxtc keeps the per-thread CPU-time POSIX timer + SIGVTALRM path
 * (src/ptc/preempt.c) as the PORTABLE fallback for epoll/kqueue/iocp/
 * select, where there is no ring to read; this is an io_uring-backend
 * OPTIMISATION, not a replacement.  On the uring backend the executor
 * arms THIS instead of the signal timer, so a long compute fiber gets
 * sliced with no signal delivered.
 *
 * We use a SEPARATE small ring (io->preempt_ring), not io->ring,
 * deliberately: the main ring's CQ head/tail move with every I/O
 * completion, so a pointer test there could not isolate "the timeout
 * fired".  The preempt ring sees only the rearmed timeout, so
 * io_uring_cq_ready(&preempt_ring) != 0 means exactly "a preempt tick
 * is due".
 */

#define XTC_URING_PREEMPT_UD  ((__u64)0x70726d7431ULL)   /* "prmt1" */

/* Submit (or resubmit) the single rearmed TIMEOUT SQE on the preempt
 * ring.  count=0, flags=0: a relative timeout that posts one CQE after
 * preempt_ts elapses.  We resubmit each time the CQE is reaped, so the
 * ring carries at most one timeout in flight. */
static int
__preempt_arm_timeout(xtc_io_t *io)
{
	struct io_uring_sqe *sqe = io_uring_get_sqe(&io->preempt_ring);
	if (sqe == NULL)
		return XTC_E_AGAIN;
	io_uring_prep_timeout(sqe, &io->preempt_ts, 0, 0);
	io_uring_sqe_set_data64(sqe, XTC_URING_PREEMPT_UD);
	if (io_uring_submit(&io->preempt_ring) < 0)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

/*
 * __xtc_io_uring_preempt_arm: create the dedicated preempt ring and arm
 * the first TIMEOUT SQE at `interval_ns`.  Called by the executor
 * worker (exec.c) on the uring backend when preemption is enabled,
 * INSTEAD of the SIGVTALRM timer.
 * Returns XTC_OK on success (the ring is now the preempt trigger),
 * XTC_E_* on failure (the caller then falls back to the signal timer).
 */
int
__xtc_io_uring_preempt_arm(xtc_io_t *io, int64_t interval_ns)
{
	int rc;
	if (io == NULL || interval_ns <= 0)
		return XTC_E_INVAL;
	if (io->preempt_armed)
		return XTC_OK;
	/* A tiny ring -- one timeout in flight -- so 8 entries is ample.
	 *
	 * Attach it to this loop's MAIN ring's io-wq via ATTACH_WQ so the
	 * kernel reuses that pool instead of creating a second one for this
	 * loop.  Today the preempt ring only ever carries TIMEOUT SQEs,
	 * which are handled inline and never dispatch to io-wq, so the
	 * current exposure is zero -- but that is an unenforced property of
	 * what we happen to submit, and a per-ring default-sized pool left
	 * unbounded is precisely the shape that produced the measured
	 * io-wq thread explosion the main ring's cap above exists to stop
	 * (the cap is registered on io->ring only; it never reached this
	 * ring).  Attaching makes "one io-wq pool per loop" structural.
	 *
	 * ATTACH_WQ shares only the worker pool, NOT the completion queue,
	 * so __xtc_io_uring_preempt_due's io_uring_cq_ready on this ring
	 * still sees timeout CQEs and nothing else.
	 *
	 * Best-effort: a kernel without ATTACH_WQ, or a main ring that is
	 * not attachable, fails the params init -- fall back to the plain
	 * unattached init so behavior is byte-for-byte what it was, and
	 * cap this ring directly in that case so it is bounded either way. */
	{
		struct io_uring_params p;
		memset(&p, 0, sizeof p);
		p.flags = IORING_SETUP_ATTACH_WQ;
		p.wq_fd = (__u32)io->ring.ring_fd;
		rc = __ring_map(&io->preempt_ring, 8, &p);
		if (rc < 0) {
			memset(&p, 0, sizeof p);
			rc = __ring_map(&io->preempt_ring, 8, &p);
			if (rc >= 0)
				__ring_cap_iowq(io, &io->preempt_ring);
		}
	}
	if (rc < 0) {
		errno = -rc;
		return XTC_E_INTERNAL;
	}
	io->preempt_ts.tv_sec  = interval_ns / 1000000000LL;
	io->preempt_ts.tv_nsec = interval_ns % 1000000000LL;
	if ((rc = __preempt_arm_timeout(io)) != XTC_OK) {
		__ring_unmap(&io->preempt_ring);
		return rc;
	}
	io->preempt_armed = 1;
	return XTC_OK;
}

/*
 * __xtc_io_uring_preempt_due: the Glommio need_preempt() check -- 1 if
 * the preempt interval elapsed since the last consult, else 0.  The
 * fast path is TWO relaxed/acquire loads (io_uring_cq_ready reads the
 * ring's own khead/ktail) -- no syscall.  When it IS due we reap the
 * timeout CQE and resubmit the next one, so the caller sees each
 * interval exactly once; that reap + resubmit is off the hot path
 * (only when a slice actually elapsed).
 */
int
__xtc_io_uring_preempt_due(xtc_io_t *io)
{
	struct io_uring_cqe *cqe;
	unsigned head, seen = 0;
	if (io == NULL || !io->preempt_armed)
		return 0;
	/* Two relaxed/acquire loads of the preempt ring's head/tail. */
	if (io_uring_cq_ready(&io->preempt_ring) == 0)
		return 0;
	/* Due: drain the timeout CQE(s) and rearm.  A timeout posts one
	 * CQE per interval; drain whatever is present (normally 1) so a
	 * caller that consulted late does not see a backlog of "due". */
	/* Fiber context (xtc_yield_check): the reap + re-arm is a
	 * preempt-ring producer, so bracket it like the main ring's. */
	__xtc_unsafe_enter();
	io_uring_for_each_cqe(&io->preempt_ring, head, cqe)
		seen++;
	if (seen > 0)
		io_uring_cq_advance(&io->preempt_ring, seen);
	(void)__preempt_arm_timeout(io);
	__xtc_unsafe_leave();
	return 1;
}

/*
 * __xtc_io_uring_preempt_disarm: tear down the preempt ring.  Safe if
 * never armed.
 */
void
__xtc_io_uring_preempt_disarm(xtc_io_t *io)
{
	if (io == NULL || !io->preempt_armed)
		return;
	io->preempt_armed = 0;
	__ring_unmap(&io->preempt_ring);
}

#endif /* XTC_IO_BACKEND_URING */

#if !defined(XTC_IO_BACKEND_URING)
#include "xtc_io.h"   /* xtc_io_t (io_int.h is guarded out on this backend) */
/*
 * Portable no-op stubs so loop.c (xtc_yield_check) and exec.c can call
 * the ring-preempt seam unconditionally.  On every non-uring backend
 * these report "no ring preempt available", so the SIGVTALRM/kqueue
 * signal timer stays the preemption trigger (the portable fallback).
 */
int
__xtc_io_uring_preempt_arm(xtc_io_t *io, int64_t interval_ns)
{
	(void)io;
	(void)interval_ns;
	return XTC_E_NOSYS;
}

int
__xtc_io_uring_preempt_due(xtc_io_t *io)
{
	(void)io;
	return 0;
}

void
__xtc_io_uring_preempt_disarm(xtc_io_t *io)
{
	(void)io;
}

int
__xtc_io_reg_stats(xtc_io_t *io, int *live, int *zombies, int *pending)
{
	(void)io; (void)live; (void)zombies; (void)pending;
	return XTC_E_NOSYS;
}

int
__xtc_io_uring_info(xtc_io_t *io, unsigned *flags, unsigned *sq_consumed,
    unsigned *rebinds)
{
	(void)io; (void)flags; (void)sq_consumed; (void)rebinds;
	return XTC_E_NOSYS;
}

void
__xtc_io_owner_leave(xtc_io_t *io)
{
	(void)io;
}

/* No ring: nothing a child shares with its parent. */
int
__xtc_io_forked(void)
{
	return XTC_OK;
}

void
__xtc_io_aio_drain(xtc_io_t *io)
{
	(void)io;
}

int
__xtc_io_uring_enter_stats(xtc_io_t *io, unsigned long *submits,
    unsigned long *waits, unsigned *queued)
{
	(void)io; (void)submits; (void)waits; (void)queued;
	return XTC_E_NOSYS;
}

int
__xtc_io_uring_poll_stats(xtc_io_t *io, unsigned long *cancels,
    unsigned long *adopted)
{
	(void)io; (void)cancels; (void)adopted;
	return XTC_E_NOSYS;
}
#endif /* !XTC_IO_BACKEND_URING */

typedef int __xtc_io_uring_unused;
