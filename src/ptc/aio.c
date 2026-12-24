/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/aio.c
 *	Async file I/O for fibers (xtc_aio_pread/pwrite/fsync).  See
 *	src/inc/xtc_aio.h.
 *
 *	On a loop with the io_uring backend, the op is submitted natively
 *	(IORING_OP_READ/WRITE/FSYNC); the fiber parks (park_requested +
 *	yield) and the completion event re-enqueues it.  The xtc_aio_t
 *	lives on the parked fiber's stack and is read after it wakes; the
 *	park loop only ever wakes on this op's completion (it arms no
 *	other waker), so the struct is never referenced after the frame
 *	unwinds.  On a readiness-only backend xtc_io_aio_submit returns
 *	XTC_E_NOSYS and the op is offloaded to the blocking pool instead.
 */

/* glibc declares fallocate() and sync_file_range() only under
 * _GNU_SOURCE, which must precede every system header (os_file.c does the
 * same for O_DIRECT). */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "xtc_int.h"
#include "xtc_aio.h"
#include "aio_int.h"     /* __xtc_aio_force_offload; __xtc_aio_done_get */
#include "proc_int.h"    /* __xtc_proc_kill_poll: the kill point after an op */
#include "xtc_io.h"
#include "io_int.h"     /* __xtc_io_aio_submit_ns */
#include "xtc_fs.h"
#include "fs_int.h"      /* __xtc_fs_ns: the namespace ops */
#include "xtc_blocking.h"
#include "loop_int.h"    /* struct xtc_loop: aio_offload */
#include "coro_int.h"
#include "xtc_tail.h"     /* SCHED source: the aio park/resume pair */
#include "tail_int.h"     /* __xtc_tail_emit / __xtc_tail_on (internal) */
#include "xtc_probes.h"
#include "os_sharp.h" /* __os_env_get */
#include "sim_int.h"  /* __xtc_sim_active */
#include "xtc_dst_inject.h" /* planted bug 107 (no-op in prod) */
#include "xtc_inject.h"   /* aio.preadn.submit_hard_fail (tests) */

#include <errno.h>
#include <string.h>
#if defined(XTC_DIAGNOSTIC)
#  include <stdio.h>
#  include <stdlib.h>
#  include <stdint.h>
extern int __xtc_dio_is_direct(int fd);
#endif
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__sun) || defined(_AIX)
#  include <fcntl.h>       /* fallocate, sync_file_range, posix_fallocate */
#  define AIO_HAVE_POSIX_FALLOCATE 1
#endif
#if defined(_WIN32)
#  include <windows.h>     /* ReadFile/WriteFile, OVERLAPPED */
#  include <io.h>          /* _get_osfhandle/_commit */
#else
#  include <unistd.h>
#  include <sys/uio.h>     /* preadv/pwritev, struct iovec */
#  include <limits.h>      /* IOV_MAX */
#endif

#ifndef IOV_MAX
#  define IOV_MAX 1024
#endif

/*
 * Force the blocking-pool offload path even where a native completion
 * engine (io_uring / IOCP) exists.  This exists so the portable
 * fallback can be exercised and proven byte-for-byte identical to the
 * native path on a host that also has the native one (e.g. CI on Linux
 * with io_uring): a consumer's "write once, runs as AIO everywhere"
 * expectation is only credible if the non-native path is actually
 * tested where the tests run.  0 = auto (native where available),
 * 1 = always offload.  __xtc_aio_force_offload() sets it; until then it
 * comes from XTC_AIO_FORCE_OFFLOAD, read on first use, but never inside
 * a simulation run: the environment is host state the seed does not
 * decide, so there it is 0 unless the test set it.
 */
static int g_force_offload = -1; /* -1 = not set: use the environment */
static int g_force_env = -1;     /* XTC_AIO_FORCE_OFFLOAD; -1 = unread */

static int aio_offload_forced(void);

/* PUBLIC (internal): set by tests / tuning to force the offload path. */
void
__xtc_aio_force_offload(int on)
{
	xtc_atomic_store_i32(&g_force_offload, on ? 1 : 0, xtc_mo_relaxed);
}

/*
 * Whether this op takes the blocking pool: the process-wide force switch
 * (below) or the submitting loop's own policy
 * (xtc_loop_set_aio_offload).  The loop's value is a property of the
 * WORKLOAD on it, which is why it is read here, per op, rather than
 * decided once per fd: a loop whose reads miss the page cache wants the
 * pool, and the same process's socket and cached-read loops do not.
 *
 * NULL loop (off a loop) is not a case: the caller has already taken the
 * off-loop inline path by then.
 */
static int
aio_pool_wanted(const xtc_loop_t *loop)
{
	if (aio_offload_forced())
		return 1;
	return loop != NULL &&
	    xtc_atomic_load_i32((int *)&loop->aio_offload, xtc_mo_acquire);
}

static int
aio_offload_forced(void)
{
	/*
	 * Resolve once, atomically.  This is read and written by concurrent
	 * fibers on different loop threads (a migratable aio caller runs on
	 * whatever loop stole it), so a plain int here is a data race -- TSan
	 * caught exactly that on the migratable-aio path.  The value is
	 * process-global and idempotent (every thread resolves it to the same
	 * thing), so a relaxed CAS-free resolve is sufficient: a race between
	 * two first-callers has both compute the same result and the later
	 * store is harmless.  Relaxed suffices -- there is no other state to
	 * order against, only this flag's own visibility.
	 */
	char e[2];
	int v = xtc_atomic_load_i32(&g_force_offload, xtc_mo_relaxed);
	if (v >= 0)
		return v;
	if (__xtc_sim_active())
		return 0;
	v = xtc_atomic_load_i32(&g_force_env, xtc_mo_relaxed);
	if (v < 0) {
		v = 0;
		if (__os_env_get("XTC_AIO_FORCE_OFFLOAD", e, sizeof e) ==
		        XTC_OK &&
		    e[0] == '1')
			v = 1;
		xtc_atomic_store_i32(&g_force_env, v, xtc_mo_relaxed);
	}
	return v;
}

/* Blocking-pool fallback: run the op on a worker thread.  Portable
 * across the platforms libxtc builds on -- the native (non-blocking)
 * path is io_uring-only anyway, so this is purely the offload case. */
struct aio_blk { int fd; int op; void *buf; uint32_t len; int64_t off;
                 const void *iov; int iovcnt; };

#if !defined(_WIN32)
/* The bytes an iovec array covers. */
static uint64_t
aio_iov_len(const void *iov, int iovcnt)
{
	const struct iovec *v = iov;
	uint64_t n = 0;
	int i;

	for (i = 0; i < iovcnt; i++)
		n += (uint64_t)v[i].iov_len;
	return n;
}
#endif

#if defined(_WIN32)
/*
 * A pread or pwrite of b on the calling pool thread, on Windows: the
 * byte count, or a negative errno.
 *
 * The CRT has no positional read or write, and a seek followed by a
 * _read moves the one file pointer every pool job on the descriptor
 * shares, so two jobs at once read or write at each other's offsets.
 * ReadFile and WriteFile take the offset in the OVERLAPPED instead, per
 * call.  On a handle opened with FILE_FLAG_OVERLAPPED the call may
 * answer ERROR_IO_PENDING, so the OVERLAPPED carries an event of its
 * own to wait on; its low bit is set, which tells Windows to queue no
 * completion packet to a port the handle is associated with (the IOCP
 * backend associates a file on its first native op), where nothing
 * would take it.  FILE_SKIP_COMPLETION_PORT_ON_SUCCESS does not cover
 * that case: it skips only a call that succeeds at once.
 */
static int
aio_win_rw(const struct aio_blk *b)
{
	OVERLAPPED ov;
	HANDLE fh, ev;
	DWORD n = 0, err = 0;
	BOOL ok;

	fh = (HANDLE)_get_osfhandle(b->fd);
	if (fh == INVALID_HANDLE_VALUE)
		return -EBADF;
	if ((ev = CreateEventW(NULL, TRUE, FALSE, NULL)) == NULL)
		return -ENOMEM;
	memset(&ov, 0, sizeof ov);
	ov.Offset = (DWORD)((uint64_t)b->off & 0xFFFFFFFFu);
	ov.OffsetHigh = (DWORD)((uint64_t)b->off >> 32);
	ov.hEvent = (HANDLE)((uintptr_t)ev | 1);
	if (b->op == XTC_AIO_PWRITE)
		ok = WriteFile(fh, b->buf, b->len, NULL, &ov);
	else
		ok = ReadFile(fh, b->buf, b->len, NULL, &ov);
	if (ok || GetLastError() == ERROR_IO_PENDING)
		ok = GetOverlappedResult(fh, &ov, &n, TRUE);
	if (!ok)
		err = GetLastError();
	(void)CloseHandle(ev);
	if (ok)
		return (int)n;
	/* A read that starts at or past the end of the file. */
	return err == ERROR_HANDLE_EOF ? 0 : -EIO;
}
#endif

static int
aio_blk_fn(void *arg)
{
	struct aio_blk *b = arg;
#if defined(_WIN32)
	if (b->op == XTC_AIO_FSYNC || b->op == XTC_AIO_FDATASYNC)
		return _commit(b->fd) == 0 ? 0 : -EIO;  /* Windows: one durability level */
	return aio_win_rw(b);
#else
	ssize_t n;
	switch (b->op) {
	case XTC_AIO_PREAD:
		n = pread(b->fd, b->buf, b->len, (off_t)b->off);  /* XTC_BLOCKING_OK: offloaded to the blocking pool */
		return n < 0 ? -errno : (int)n;
	case XTC_AIO_PWRITE:
		__xtc_sim_io_sect_before(b->fd, (uint64_t)b->off, b->len);
		n = pwrite(b->fd, b->buf, b->len, (off_t)b->off); /* XTC_BLOCKING_OK: offloaded to the blocking pool */
		if (n > 0)
			__xtc_sim_io_dsync_wrote(b->fd, (uint64_t)b->off,
			    (uint64_t)n);
		return n < 0 ? -errno : (int)n;
	case XTC_AIO_PREADV:
		n = preadv(b->fd, (const struct iovec *)b->iov, b->iovcnt,
		    (off_t)b->off);                               /* XTC_BLOCKING_OK: offloaded */
		return n < 0 ? -errno : (int)n;
	case XTC_AIO_PWRITEV:
		__xtc_sim_io_sect_before(b->fd, (uint64_t)b->off,
		    aio_iov_len(b->iov, b->iovcnt));
		n = pwritev(b->fd, (const struct iovec *)b->iov, b->iovcnt,
		    (off_t)b->off);                               /* XTC_BLOCKING_OK: offloaded */
		if (n > 0)
			__xtc_sim_io_dsync_wrote(b->fd, (uint64_t)b->off,
			    (uint64_t)n);
		return n < 0 ? -errno : (int)n;
	case XTC_AIO_FSYNC:
	case XTC_AIO_FDATASYNC:
		/* The sector crash model must see a sync made off a loop too,
		 * or its crash reverts bytes this sync made durable. */
#if defined(__APPLE__)
		n = fsync(b->fd);                         /* macOS has no fdatasync */
#else
		n = b->op == XTC_AIO_FSYNC ? fsync(b->fd) : fdatasync(b->fd);
#endif
		if (n != 0)
			return -errno;
		__xtc_sim_io_sect_synced(b->fd);
		return 0;
	default:
		return -EINVAL;
	}
#endif
}

/*
 * The xtc_aio_* result for an op's raw result: the byte count (or 0)
 * unchanged, and a negative errno (what the kernel, the offload syscall
 * and every completion backend produce) moved into the system-error
 * band, so it can never be mistaken for an XTC_E_* code (-EIO is
 * XTC_E_AGAIN).  xtc_aio_t.res itself keeps the raw negative errno.
 */
static int
aio_result(int res)
{
	return res < 0 ? xtc_err_from_errno(res) : res;
}

/*
 * xtc_blocking_run already runs the work synchronously off a loop (and
 * under the simulator) and returns XTC_OK, so a non-OK result means the
 * pool REFUSED the work on a loop: its queue is full (XTC_E_AGAIN) or
 * no pool thread could be started (XTC_E_RESOURCE).  Running the
 * syscall inline here would block every fiber on the loop -- the stall
 * the pool exists to prevent -- so report it to the aio caller as a
 * negative errno instead, the convention of every raw op result
 * (aio_result moves it into the system-error band).  Leaves *rc (the
 * syscall's result) alone when the work ran.
 */
static void
aio_blk_refused(int brc, int *rc)
{
	if (brc == XTC_OK)
		return;
	*rc = (brc == XTC_E_AGAIN) ? -EAGAIN
	    : (brc == XTC_E_INVAL) ? -EINVAL : -ENOMEM;
}

/* The op's RAW result (a byte count, or a negative errno), run on the
 * pool (or inline where xtc_blocking_run runs it inline: off a loop and
 * under the simulator).  aio_offload wraps it for a caller that returns
 * the xtc_* form; xtc_aio_preadn keeps the raw value, because its
 * per-request publication applies aio_result itself. */
static int
aio_offload_raw(int op, int fd, void *buf, uint32_t len, int64_t off)
{
	struct aio_blk b;
	int rc;
	memset(&b, 0, sizeof b);
	b.fd = fd; b.op = op; b.buf = buf; b.len = len; b.off = off;
	aio_blk_refused(xtc_blocking_run(aio_blk_fn, &b, &rc), &rc);
	return rc;
}

static int
aio_offload(int op, int fd, void *buf, uint32_t len, int64_t off)
{
	return aio_result(aio_offload_raw(op, fd, buf, len, off));
}

#if !defined(_WIN32)
static int
aio_offload_v(int op, int fd, const struct iovec *iov, int iovcnt,
              int64_t off)
{
	struct aio_blk b;
	int rc;
	memset(&b, 0, sizeof b);
	b.fd = fd; b.op = op; b.off = off; b.iov = iov; b.iovcnt = iovcnt;
	aio_blk_refused(xtc_blocking_run(aio_blk_fn, &b, &rc), &rc);
	return aio_result(rc);
}
#endif

/*
 * The kill point of a native op: the kernel owned `a` (on this frame) and
 * the caller's buffer until the completion, so an xtc_exit_pid that woke
 * the park could not unwind there (the park loop re-parks until done).
 * Now the frame is ours again: deliver the kill (does not return), or
 * latch it under a mask.  Without this a proc doing back-to-back aio was
 * never killed at all: the resume hook skips a park, and the next op
 * parked again.  The op's result is dropped with the frame.  The offload
 * path delivers in xtc_blocking_run's mask leave instead.
 */
#define AIO_KILL_POINT() __xtc_proc_kill_poll()

/*
 * The loop's aio counters (xtc_exec_loop_stats).  The submitting fiber
 * runs on `loop`'s thread, so the per-path counts are owner stores;
 * aio_inflight is ended by the fiber after its park, which may have
 * moved it to another loop's thread, so it takes an add and a subtract.
 */
static void
aio_owner_inc(uint64_t *ctr, uint64_t n)
{
	xtc_atomic_store_u64(ctr, xtc_atomic_load_u64(ctr, xtc_mo_relaxed) + n,
	    xtc_mo_relaxed);
}

static void
aio_started(xtc_loop_t *loop, int64_t n)
{
	(void)xtc_atomic_fetch_add_i64(&loop->aio_inflight, n, xtc_mo_relaxed);
}

static void
aio_ended(xtc_loop_t *loop, int64_t n)
{
	(void)xtc_atomic_fetch_sub_i64(&loop->aio_inflight, n, xtc_mo_relaxed);
}

/* n ops of a fiber on `loop` go to the pool; sq_full says the ring
 * refused them for want of a slot.  The caller ends them with
 * aio_ended. */
static void
aio_offload_begin(xtc_loop_t *loop, int sq_full, int64_t n)
{
	aio_owner_inc(&loop->aio_offloaded, (uint64_t)n);
	if (sq_full)
		aio_owner_inc(&loop->aio_sq_full, (uint64_t)n);
	aio_started(loop, n);
}

/* One op of a fiber on `loop`, on the pool. */
static int
aio_offload_counted(xtc_loop_t *loop, int sq_full, int op, int fd,
    void *buf, uint32_t len, int64_t off)
{
	int rc;

	aio_offload_begin(loop, sq_full, 1);
	rc = aio_offload(op, fd, buf, len, off);
	aio_ended(loop, 1);
	return rc;
}

/*
 * The wait is over and `a` dies with this frame.  Under DST, tell the
 * sim backend, so a reaper that still reads `a` (it may: the wake can
 * trail the done store) is caught as the use-after-return it is.
 */
#if defined(XTC_IO_BACKEND_SIM)
extern void __xtc_io_sim_aio_release(xtc_io_t *io, const xtc_aio_t *a);
#define AIO_SIM_RELEASE(l, ap) __xtc_io_sim_aio_release((l)->io, (ap))
#else
#define AIO_SIM_RELEASE(l, ap) ((void)0)
#endif

static int
aio_do(int op, int fd, void *buf, uint32_t len, int64_t off)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    a;
	int          rc;

	/* POSIX reports EBADF for a negative fd; the Windows CRT calls for
	 * one (_get_osfhandle, _commit, _read) end the process instead. */
	if (fd < 0)
		return XTC_E_SYS(EBADF);

#if defined(XTC_DIAGNOSTIC)
	/* Direct I/O requires the buffer address, file offset and transfer
	 * length to meet the device's alignment.  In a DIAGNOSTIC build,
	 * abort loudly on a violation rather than letting the kernel return
	 * a confusing EINVAL at runtime. */
	if ((op == XTC_AIO_PREAD || op == XTC_AIO_PWRITE) &&
	    __xtc_dio_is_direct(fd)) {
		size_t ma = 4096, oa = 4096, la = 4096;
		(void)xtc_fs_dio_align(fd, &ma, &oa, &la);
		if ((ma && ((uintptr_t)buf & (ma - 1))) ||
		    (oa && ((uint64_t)off & (oa - 1))) ||
		    (la && ((uint64_t)len & (la - 1)))) {
			fprintf(stderr,
			    "XTC DIAGNOSTIC: unaligned direct I/O on fd %d: "
			    "buf=%p off=%lld len=%u "
			    "(require mem%%%zu off%%%zu len%%%zu)\n",
			    fd, buf, (long long)off, (unsigned)len, ma, oa, la);
			abort();
		}
	}
#endif

	/* Off a loop fiber: there is nothing to park, so run it inline
	 * (the blocking-pool path, which itself runs inline with no loop). */
	if (t == NULL || loop == NULL || loop->io == NULL)
		return aio_offload(op, fd, buf, len, off);

	/* The pool instead of the native engine: either the process-wide test
	 * switch or this loop's own policy.  Still parks the fiber and keeps
	 * the loop live -- same observable behavior as native AIO. */
	if (aio_pool_wanted(loop))
		return aio_offload_counted(loop, 0, op, fd, buf, len, off);

	memset(&a, 0, sizeof a);
	a.size = sizeof a;
	a.fd = fd; a.op = op; a.buf = buf; a.len = len; a.off = off;
	a.tag = t;
	rc = xtc_io_aio_submit(loop->io, &a);
	if (rc != XTC_OK)   /* NOSYS/AGAIN: offload */
		return aio_offload_counted(loop, rc == XTC_E_AGAIN, op, fd,
		    buf, len, off);
	XTC_PROBE_AIO_SUBMIT((uintptr_t)&a, op, fd, len);
	aio_owner_inc(&loop->aio_native, 1);
	aio_started(loop, 1);

	/* Park until THIS op completes.  The completion is the only thing
	 * targeting this task (no other waker is armed), so the loop is
	 * bounded and the on-stack `a` is never touched after we return. */
	{
		/*
		 * xtc_tail SCHED: record the park and, on resume, the
		 * park->run latency.  This is the ONLY off-CPU window in the
		 * native aio path, and it is exactly where a lost completion
		 * wake shows up: a PARK with no matching RUN is a fiber that
		 * went to sleep on an I/O completion and was never resumed.
		 *
		 * Without this hook, xtc_tail could not see the aio path at
		 * all -- PARK/RUN were emitted only from the mailbox recv in
		 * proc.c, so a consumer debugging a strand in
		 * xtc_aio_fdatasync got no events for the very park they were
		 * chasing.
		 *
		 * Gated on the source being enabled, so a disabled tail is one
		 * branch and reads no clock (the sim path stays
		 * side-effect-free by default, which matters because an
		 * unconditional clock read here would be a determinism-guard
		 * violation).
		 */
		int tail_on = __xtc_tail_on(XTC_TAIL_SCHED);
		int64_t park_ns = 0;
		xtc_pid_t self_pid = xtc_self();

		if (tail_on && !__xtc_aio_done_get(&a)) {
			/*
			 * PARK_TASK first, then PARK.  PARK's detail is the OP
			 * (a consumer uses it to tell an fdatasync park from a
			 * read park), so the task pointer -- the key that makes
			 * XTC_TAIL_WAKE joinable -- needs its own event rather
			 * than displacing the op.  Same fiber, adjacent, so the
			 * pairing is unambiguous.
			 */
			__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_PARK_TASK,
			    self_pid, (uint64_t)(uintptr_t)t);
			__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_PARK,
			    self_pid, (uint64_t)op);
			(void)__os_clock_mono(&park_ns);
		}
		/* Acquire on done pairs with the reaper's release store, so
		 * a->res below is guaranteed visible once done is set. */
		while (!__xtc_aio_done_get(&a)) {
			t->park_requested = 1;
			xtc_atomic_store_u32(&t->wake_revents, 0,
			    xtc_mo_relaxed);
			XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
			    (uintptr_t)&a);
			xtc_yield();
			XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
			    (uintptr_t)&a);
			/*
			 * Nudge the loop that OWNS this completion.
			 *
			 * The completion lands on the ring of the loop we
			 * submitted on (`loop`), and only that loop can reap it.
			 * A migratable fiber, though, is resumed by WHICHEVER
			 * loop work-steals it -- which, after this yield, may not
			 * be `loop` at all.  When they differ, nothing is
			 * guaranteed to make the submitting loop poll its own
			 * ring: if that loop is busy running its own homed
			 * fibers it only polls on an I/O-fairness quantum, and if
			 * it later sleeps it sleeps on a wait that a completion
			 * already sitting in its CQ does not re-trigger.  The
			 * completion can then sit unreaped indefinitely while
			 * this fiber re-parks forever (the cross-loop
			 * fdatasync-strand a consumer named end to end, 2026-09:
			 * a res=0 CQE on loop 0's ring, its fiber homed on loop
			 * 31, no REAP).
			 *
			 * xtc_loop_wake is lost-wake-free by construction (it
			 * writes the loop's always-armed wakeup fd), so it breaks
			 * the submitting loop out of any blocking wait and makes
			 * it re-poll -- reaping this completion.  Only issued on
			 * the migration case (running loop != submit loop) and
			 * only while still unfinished, so the common same-loop
			 * aio path pays nothing.
			 */
			if (!__xtc_aio_done_get(&a) &&
			    __xtc_current_loop_get() != loop)
				(void)xtc_loop_wake(loop);
		}
		XTC_PROBE_AIO_DONE((uintptr_t)&a, op, a.res);
		AIO_SIM_RELEASE(loop, &a);
		aio_ended(loop, 1);
		if (tail_on && park_ns != 0) {
			int64_t run_ns = 0;
			(void)__os_clock_mono(&run_ns);
			__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_RUN,
			    self_pid, (uint64_t)(run_ns > park_ns
			    ? run_ns - park_ns : 0));
		}
	}
	AIO_KILL_POINT();
	return aio_result(a.res);
}

/*
 * The xtc_aio_pread / _pwrite result for an op's xtc_* result: XTC_OK with
 * the byte count in *out_n, or the failure unchanged (*out_n untouched).
 */
static int
aio_count(int rc, size_t *out_n)
{
	if (rc < 0)
		return rc;
	*out_n = (size_t)rc;
	return XTC_OK;
}

/* One op moves at most XTC_AIO_MAX_LEN bytes, so its count fits the int
 * every backend reports it in (io_uring's res is 32 bits); the rest is a
 * short transfer, as Linux's read(2) makes it. */
static uint32_t
aio_len(size_t len)
{
	return len > XTC_AIO_MAX_LEN ? (uint32_t)XTC_AIO_MAX_LEN
	    : (uint32_t)len;
}

/* PUBLIC: int xtc_aio_pread __P((int, void *, size_t, int64_t, size_t *)); */
int
xtc_aio_pread(int fd, void *buf, size_t len, int64_t off, size_t *out_n)
{
	if (out_n == NULL)
		return XTC_E_INVAL;
	return aio_count(aio_do(XTC_AIO_PREAD, fd, buf, aio_len(len), off),
	    out_n);
}

/* PUBLIC: int xtc_aio_pwrite __P((int, const void *, size_t, int64_t, size_t *)); */
int
xtc_aio_pwrite(int fd, const void *buf, size_t len, int64_t off,
    size_t *out_n)
{
	if (out_n == NULL)
		return XTC_E_INVAL;
	return aio_count(aio_do(XTC_AIO_PWRITE, fd, (void *)(uintptr_t)buf,
	    aio_len(len), off), out_n);
}

/* PUBLIC: int xtc_aio_fsync __P((int)); */
int
xtc_aio_fsync(int fd)
{
#if XTC_DST_BUG(XTC_DST_BUG_AIO_FSYNC_FILE_SKIP)
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	if (xtc_fs_fstat(fd, &st) == XTC_OK && st.kind == XTC_FS_KIND_REGULAR)
		return 0;   /* planted: acked, never synced */
#endif
#if XTC_DST_BUG(XTC_DST_BUG_AIO_FSYNC_EIO_LOST)
	int prc = aio_do(XTC_AIO_FSYNC, fd, NULL, 0, 0);
	return prc == XTC_E_SYS(EIO) ? 0 : prc;   /* planted: EIO as done */
#endif
	return aio_do(XTC_AIO_FSYNC, fd, NULL, 0, 0);
}

/* PUBLIC: int xtc_aio_fdatasync __P((int)); */
int
xtc_aio_fdatasync(int fd)
{
	return aio_do(XTC_AIO_FDATASYNC, fd, NULL, 0, 0);
}

/*
 * xtc_aio_fallocate and xtc_aio_sync_range: one call each, made on the
 * blocking pool.  io_uring has IORING_OP_FALLOCATE and SYNC_FILE_RANGE,
 * but the kernel runs both on an io-wq worker, so the native op would
 * trade the pool's hand-off for io-wq's and add a ring op no other
 * backend has.
 */
struct aio_space { int fd; int op; unsigned bits; int64_t off, len; };
#define AIO_SPACE_FALLOC 0
#define AIO_SPACE_RANGE  1

static int
aio_space_fn(void *arg)
{
	struct aio_space *j = arg;
#if defined(__linux__)
	int mode = 0;
	unsigned fl = SYNC_FILE_RANGE_WRITE;

	if (j->op == AIO_SPACE_RANGE) {
		if ((j->bits & XTC_AIO_RANGE_WAIT) != 0)
			fl = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
			    SYNC_FILE_RANGE_WAIT_AFTER;
		return sync_file_range(j->fd, (off_t)j->off, (off_t)j->len,
		    fl) == 0 ? 0 : -errno;   /* XTC_BLOCKING_OK: on the pool */
	}
	if ((j->bits & XTC_AIO_FALLOC_KEEP_SIZE) != 0)
		mode |= FALLOC_FL_KEEP_SIZE;
	if ((j->bits & XTC_AIO_FALLOC_PUNCH_HOLE) != 0)
		mode |= FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
	return fallocate(j->fd, mode, (off_t)j->off, (off_t)j->len) == 0 ?
	    0 : -errno;                      /* XTC_BLOCKING_OK: on the pool */
#elif defined(AIO_HAVE_POSIX_FALLOCATE)
	if (j->op == AIO_SPACE_RANGE || j->bits != 0)
		return -ENOSYS;
	/* posix_fallocate returns the error number; it sets no errno. */
	return -posix_fallocate(j->fd, (off_t)j->off, (off_t)j->len);
#else
	(void)j;
	return -ENOSYS;
#endif
}

/* Validate, then run the call on the pool (inline off a loop and under
 * the simulator, as xtc_blocking_run runs it). */
static int
aio_space(struct aio_space *j)
{
	int rc = 0;

	if (j->fd < 0 || j->off < 0 || j->len < 0 ||
	    (j->op == AIO_SPACE_FALLOC && (j->len == 0 || (j->bits &
	    ~(XTC_AIO_FALLOC_KEEP_SIZE | XTC_AIO_FALLOC_PUNCH_HOLE)) != 0)) ||
	    (j->op == AIO_SPACE_RANGE && (j->bits & ~XTC_AIO_RANGE_WAIT) != 0))
		return XTC_E_SYS(EINVAL);
	if (__xtc_sim_active()) {
		/* The crash models count syncs, not write-back, and the host's
		 * allocation is not part of a seeded run: a hole reads back as
		 * zeros either way.  A seeded disk-full refuses an allocation
		 * as it refuses a write. */
		if (j->op == AIO_SPACE_RANGE)
			return 0;
		if ((j->bits & XTC_AIO_FALLOC_PUNCH_HOLE) == 0 &&
		    __xtc_sim_io_enospc())
			return XTC_E_SYS(ENOSPC);
	}
	aio_blk_refused(xtc_blocking_run(aio_space_fn, j, &rc), &rc);
	if (rc == -ENOSYS)
		return XTC_E_NOSYS;
	return aio_result(rc);
}

/* PUBLIC: int xtc_aio_fallocate __P((int, int64_t, int64_t, unsigned)); */
int
xtc_aio_fallocate(int fd, int64_t off, int64_t len, unsigned mode)
{
	struct aio_space j = { fd, AIO_SPACE_FALLOC, mode, off, len };

	return aio_space(&j);
}

/* PUBLIC: int xtc_aio_sync_range __P((int, int64_t, int64_t, unsigned)); */
int
xtc_aio_sync_range(int fd, int64_t off, int64_t len, unsigned flags)
{
	struct aio_space j = { fd, AIO_SPACE_RANGE, flags, off, len };

	return aio_space(&j);
}

#if !defined(_WIN32)
/*
 * Vectored submit path: parallels aio_do but carries an iovec array.
 * Native io_uring (IORING_OP_READV/WRITEV) when on a loop with the
 * uring backend; otherwise the blocking-pool preadv/pwritev fallback.
 */
static int
aio_do_v(int op, int fd, const struct iovec *iov, int iovcnt, int64_t off)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    a;
	int          rc;

	if (iov == NULL || iovcnt < 1 || iovcnt > IOV_MAX)
		return XTC_E_SYS(EINVAL); /* bounded submission */

#if defined(XTC_DIAGNOSTIC)
	/* Direct I/O: every iovec base must meet the memory alignment, the
	 * offset the offset alignment, and the TOTAL length the length
	 * alignment -- else the kernel returns a confusing EINVAL. */
	if (__xtc_dio_is_direct(fd)) {
		size_t ma = 4096, oa = 4096, la = 4096;
		uint64_t total = 0;
		int i;
		(void)xtc_fs_dio_align(fd, &ma, &oa, &la);
		for (i = 0; i < iovcnt; i++) {
			if (ma && ((uintptr_t)iov[i].iov_base & (ma - 1))) {
				fprintf(stderr, "XTC DIAGNOSTIC: unaligned "
				    "direct vectored I/O on fd %d: iov[%d].base"
				    "=%p (require mem%%%zu)\n", fd, i,
				    iov[i].iov_base, ma);
				abort();
			}
			total += (uint64_t)iov[i].iov_len;
		}
		if ((oa && ((uint64_t)off & (oa - 1))) ||
		    (la && (total & (la - 1)))) {
			fprintf(stderr, "XTC DIAGNOSTIC: unaligned direct "
			    "vectored I/O on fd %d: off=%lld total=%llu "
			    "(require off%%%zu len%%%zu)\n", fd,
			    (long long)off, (unsigned long long)total, oa, la);
			abort();
		}
	}
#endif

	if (t == NULL || loop == NULL || loop->io == NULL)
		return aio_offload_v(op, fd, iov, iovcnt, off);
	rc = aio_pool_wanted(loop) ? XTC_E_NOSYS : XTC_OK;
	if (rc == XTC_OK) {
		memset(&a, 0, sizeof a);
		a.size = sizeof a;
		a.fd = fd; a.op = op; a.off = off;
		a.iov = (void *)(uintptr_t)iov; a.iovcnt = iovcnt;
		a.tag = t;
		rc = xtc_io_aio_submit(loop->io, &a);
	}
	if (rc != XTC_OK) {
		aio_offload_begin(loop, rc == XTC_E_AGAIN, 1);
		rc = aio_offload_v(op, fd, iov, iovcnt, off);
		aio_ended(loop, 1);
		return rc;
	}
	XTC_PROBE_AIO_SUBMIT((uintptr_t)&a, op, fd, 0);
	aio_owner_inc(&loop->aio_native, 1);
	aio_started(loop, 1);

	/* Acquire on done pairs with the reaper's release store (see
	 * __xtc_aio_done_get), so a.res below is visible once done is set. */
	while (!__xtc_aio_done_get(&a)) {
		t->park_requested = 1;
		xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		/* Nudge the submitting loop so a migrated fiber's completion
		 * is reaped -- see the identical guard in aio_do. */
		if (!__xtc_aio_done_get(&a) && __xtc_current_loop_get() != loop)
			(void)xtc_loop_wake(loop);
	}
	XTC_PROBE_AIO_DONE((uintptr_t)&a, op, a.res);
	AIO_SIM_RELEASE(loop, &a);
	aio_ended(loop, 1);
	AIO_KILL_POINT();
	return aio_result(a.res);
}

/* PUBLIC: int xtc_aio_preadv __P((int, const struct iovec *, int, int64_t, size_t *)); */
int
xtc_aio_preadv(int fd, const struct iovec *iov, int iovcnt, int64_t off,
    size_t *out_n)
{
	if (out_n == NULL)
		return XTC_E_INVAL;
	return aio_count(aio_do_v(XTC_AIO_PREADV, fd, iov, iovcnt, off),
	    out_n);
}

/* PUBLIC: int xtc_aio_pwritev __P((int, const struct iovec *, int, int64_t, size_t *)); */
int
xtc_aio_pwritev(int fd, const struct iovec *iov, int iovcnt, int64_t off,
    size_t *out_n)
{
	if (out_n == NULL)
		return XTC_E_INVAL;
	return aio_count(aio_do_v(XTC_AIO_PWRITEV, fd, iov, iovcnt, off),
	    out_n);
}
#endif /* !_WIN32 */

/* ---- namespace ops: open, stat, rename, unlink, directory read ---- */

/*
 * One namespace op, run on the blocking pool (or inline off a loop and
 * under the simulator, which is how xtc_blocking_run itself behaves).
 */
static int
aio_ns_blk_fn(void *arg)
{
	return __xtc_fs_ns_exec(arg);
}

static int
aio_ns_offload(struct __xtc_fs_ns *ns)
{
	int rc = 0;
	aio_blk_refused(xtc_blocking_run(aio_ns_blk_fn, ns, &rc), &rc);
	return rc;
}

/*
 * Run ns, natively when the loop's backend takes it (io_uring, the sim
 * backend), else on the blocking pool, and return the raw result (a
 * negative errno on failure).  A kill that arrives while the op is in
 * flight is held (the cancellation mask) and delivered by the caller
 * after it has released what the op produced: an open's fd, a
 * directory read's names.  The caller brackets it with xtc_mask_enter /
 * xtc_mask_leave for that reason; here it only parks.
 */
static int
aio_ns_run(struct __xtc_fs_ns *ns)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    a;
	int          rc;

	if (t == NULL || loop == NULL || loop->io == NULL)
		return aio_ns_offload(ns);
	rc = ns->op == __XTC_FS_NS_DIRREAD || aio_pool_wanted(loop)
	    ? XTC_E_NOSYS : XTC_OK;
	if (rc == XTC_OK) {
		memset(&a, 0, sizeof a);
		a.size = sizeof a;
		a.fd = -1;
		a.op = ns->op;
		a.buf = ns;
		a.tag = t;
		rc = __xtc_io_aio_submit_ns(loop->io, &a);
	}
	if (rc != XTC_OK) {
		aio_offload_begin(loop, rc == XTC_E_AGAIN, 1);
		rc = aio_ns_offload(ns);
		aio_ended(loop, 1);
		return rc;
	}
	XTC_PROBE_AIO_SUBMIT((uintptr_t)&a, ns->op, -1, 0);
	aio_owner_inc(&loop->aio_native, 1);
	aio_started(loop, 1);
	/* As aio_do: park until this op completes, nudging the submitting
	 * loop when a migratable fiber resumes elsewhere. */
	while (!__xtc_aio_done_get(&a)) {
		t->park_requested = 1;
		xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		if (!__xtc_aio_done_get(&a) && __xtc_current_loop_get() != loop)
			(void)xtc_loop_wake(loop);
	}
	XTC_PROBE_AIO_DONE((uintptr_t)&a, ns->op, a.res);
	AIO_SIM_RELEASE(loop, &a);
	aio_ended(loop, 1);
	return a.res;
}

/*
 * See aio_int.h.  As aio_ns_run: park until the completion, nudging the
 * submitting loop when a migratable fiber resumes elsewhere.  The kernel
 * writes `a` (on this frame) until the notification, so the park cannot
 * unwind before it; the kill point follows.  Not counted with the file
 * AIO in the loop's stats: it is socket I/O.
 */
int
__xtc_aio_send_zc(int fd, const void *buf, uint32_t len, int *out_res)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    a;
	int          rc;

	if (t == NULL || loop == NULL || loop->io == NULL)
		return XTC_E_NOSYS;
	memset(&a, 0, sizeof a);
	a.size = sizeof a;
	a.fd = fd;
	a.op = __XTC_AIO_SENDZC;
	a.buf = (void *)(uintptr_t)buf;
	a.len = len;
	a.tag = t;
	if ((rc = __xtc_io_send_zc(loop->io, &a)) != XTC_OK)
		return rc;
	while (!__xtc_aio_done_get(&a)) {
		t->park_requested = 1;
		xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)&a);
		if (!__xtc_aio_done_get(&a) && __xtc_current_loop_get() != loop)
			(void)xtc_loop_wake(loop);
	}
	*out_res = a.res;
	AIO_KILL_POINT();
	return XTC_OK;
}

/*
 * Run ns with cancellation masked and return its raw result.  A kill
 * that arrived during the op is NOT delivered here: the caller asks
 * __xtc_mask_will_unwind, releases what the op produced only if the call
 * is not going to return, and then calls aio_ns_leave.
 */
static int
aio_ns_enter(struct __xtc_fs_ns *ns)
{
	(void)xtc_mask_enter();
	return aio_ns_run(ns);
}

/*
 * Drop the op's mask.  With killed set (the caller saw
 * __xtc_mask_will_unwind and released the op's result) deliver the kill:
 * the leave unwinds a kill the resume hook latched, and the poll one
 * that arrived from another thread after the last park, which nothing
 * latched.  Either way it does not return then.
 */
static void
aio_ns_leave(int killed)
{
	(void)xtc_mask_leave();
	if (killed)
		__xtc_proc_kill_poll();
}

/* PUBLIC: int xtc_aio_open_fd __P((const char *, uint32_t, int *)); */
int
xtc_aio_open_fd(const char *path, uint32_t flags, int *out_fd)
{
	struct __xtc_fs_ns ns;
	int rc, killed;

	if (out_fd == NULL)
		return XTC_E_INVAL;
	if (path == NULL)
		return XTC_E_SYS(EINVAL);   /* as xtc_aio_open always did */
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_OPEN;
	ns.path = path;
	/* Always open non-blocking (cleared on the fd afterwards), as
	 * io_uring's first OPENAT attempt does: a FIFO with no writer must
	 * not hold a pool thread, and an unkillable proc, forever. */
	ns.flags = flags | XTC_FS_NONBLOCK;
	rc = aio_ns_enter(&ns);
	/* A file under a conflicting lease (F_SETLEASE) fails the
	 * non-blocking open with EAGAIN; without the caller's NONBLOCK,
	 * wait for the lease break on the pool, as io_uring's io-wq does
	 * for a blocking OPENAT.  A FIFO's open never fails EAGAIN. */
	if (rc == -EAGAIN && (flags & XTC_FS_NONBLOCK) == 0) {
		ns.flags = flags;
		rc = aio_ns_offload(&ns);
	}
	/* The fd is the caller's only if the call returns.  Close it when
	 * the kill will unwind us at the leave; inside an enclosing mask
	 * the kill waits for that mask, and the fd is returned as usual. */
	killed = rc >= 0 && __xtc_mask_will_unwind();
#if !XTC_DST_BUG(XTC_DST_BUG_AIO_OPEN_KILL_LEAK)
	if (killed)
		(void)xtc_fs_close(rc);
#endif
	aio_ns_leave(killed);
	if (rc < 0)
		return aio_result(rc);
	*out_fd = rc;
	return XTC_OK;
}

/* PUBLIC: int xtc_aio_stat __P((const char *, uint32_t, xtc_fs_stat_t *)); */
int
xtc_aio_stat(const char *path, uint32_t flags, xtc_fs_stat_t *out)
{
	struct __xtc_fs_ns ns;
	int rc;

	if (path == NULL || out == NULL || out->size < sizeof(size_t) ||
	    (flags & ~XTC_FS_NOFOLLOW) != 0)
		return XTC_E_SYS(EINVAL);
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_STAT;
	ns.path = path;
	ns.flags = flags;
	ns.out = out;
	rc = aio_ns_enter(&ns);
	aio_ns_leave(__xtc_mask_will_unwind());
	return aio_result(rc);
}

/* PUBLIC: int xtc_aio_rename __P((const char *, const char *)); */
int
xtc_aio_rename(const char *from, const char *to)
{
	struct __xtc_fs_ns ns;
	int rc;

	if (from == NULL || to == NULL)
		return XTC_E_SYS(EINVAL);
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_RENAME;
	ns.path = from;
	ns.path2 = to;
	rc = aio_ns_enter(&ns);
#if XTC_DST_BUG(XTC_DST_BUG_AIO_RENAME_EIO_LOST)
	if (rc == -EIO)
		rc = 0;   /* planted: the failure never reaches the caller */
#endif
	aio_ns_leave(__xtc_mask_will_unwind());
	return aio_result(rc);
}

/* PUBLIC: int xtc_aio_unlink __P((const char *)); */
int
xtc_aio_unlink(const char *path)
{
	struct __xtc_fs_ns ns;
	int rc;

	if (path == NULL)
		return XTC_E_SYS(EINVAL);
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_UNLINK;
	ns.path = path;
	rc = aio_ns_enter(&ns);
	aio_ns_leave(__xtc_mask_will_unwind());
	return aio_result(rc);
}

/*
 * PUBLIC: int xtc_aio_sync_dir __P((const char *));
 *
 * The directory's open and fsync on the blocking pool (io_uring's FSYNC
 * would need the directory open first, and an OPENAT, FSYNC and CLOSE
 * chain is three ops where the pool's job is one), natively under the
 * simulator, which seeds its EIO and latency and keeps what it made
 * durable in the namespace crash model.
 */
int
xtc_aio_sync_dir(const char *path)
{
	struct __xtc_fs_ns ns;
	int rc;

	if (path == NULL)
		return XTC_E_SYS(EINVAL);
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_SYNCDIR;
	ns.path = path;
	rc = aio_ns_enter(&ns);
	aio_ns_leave(__xtc_mask_will_unwind());
	return aio_result(rc);
}

/* PUBLIC: int xtc_aio_dir_read __P((const char *, char **, int *)); */
int
xtc_aio_dir_read(const char *path, char **out_names, int *out_n)
{
	struct __xtc_fs_ns ns;
	int rc, killed;

	if (path == NULL || out_names == NULL || out_n == NULL)
		return XTC_E_SYS(EINVAL);
	*out_names = NULL;
	*out_n = 0;
	memset(&ns, 0, sizeof ns);
	ns.op = __XTC_FS_NS_DIRREAD;
	ns.path = path;
	rc = aio_ns_enter(&ns);
	/* The names are the caller's only if the call returns (as the fd
	 * in xtc_aio_open_fd). */
	killed = rc >= 0 && __xtc_mask_will_unwind();
	if (killed && ns.names != NULL) {
		__os_free(ns.names);
		ns.names = NULL;
	}
	aio_ns_leave(killed);
	if (rc < 0)
		return aio_result(rc);
	*out_names = ns.names;
	*out_n = ns.n_names;
	return XTC_OK;
}

/* ---- batched positioned reads: xtc_aio_preadn ---- */

/*
 * Reject the whole batch before anything is submitted.  The caller's
 * buffers and the reqs array are written by the kernel until every
 * request completes, so a half-submitted batch whose call returned an
 * error would leave the caller no way to know which frames are still
 * live -- hence validate-all-then-submit rather than per request.
 */
static int
preadn_check(const xtc_aio_req_t *reqs, int n)
{
	int i;

	if (reqs == NULL || n < 1 || n > XTC_AIO_PREADN_MAX)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++) {
		if (reqs[i].size < sizeof(xtc_aio_req_t) ||
		    reqs[i].fd < 0 || reqs[i].off < 0 ||
		    (reqs[i].buf == NULL && reqs[i].len != 0))
			return XTC_E_INVAL;
	}
	return XTC_OK;
}

/*
 * One request's read on the blocking pool, run as its own pool job so
 * the n reads of a batch are in flight together.  The job's memory is
 * the batch's slot for it, on the parked fiber's frame or in the call's
 * allocation (xtc_aio_preadn); the fiber does not leave the frame or
 * free the block until every job has published its result, as
 * xtc_blocking_run guarantees for the scalar path.
 */
struct preadn_job {
	struct aio_blk blk;
	int            rc;     /* the syscall's raw result */
	int            done;   /* published under the pool's completion lock */
};

/*
 * The offload path: n pool jobs, all queued before the first wait.  A
 * pool job that the pool REFUSES (its queue is full, no thread could
 * start) is reported on that request, as the scalar path does, and the
 * rest still run.
 *
 * xtc_blocking_run parks the caller for ONE job, so n of them would
 * serialize.  xtc_blocking_submit is the fire-and-forget form, which is
 * what lets all n run at once -- at the cost of doing the completion
 * handshake here: each job stores its result and then its done flag with
 * release, and the fiber yields until every flag is set, which is the
 * same shape as the native park below.
 */
static int
preadn_job_fn(void *arg)
{
	struct preadn_job *j = arg;

	j->rc = aio_blk_fn(&j->blk);
	/* Release: the result must be visible to the fiber that sees done. */
	xtc_atomic_store_i32(&j->done, 1, xtc_mo_release);
	return 0;
}

static int
preadn_offload(xtc_aio_req_t *reqs, int from, int n, struct preadn_job *jobs)
{
	int i, left = 0;

	/*
	 * Under deterministic simulation there is no pool to submit to (a
	 * worker runs on a real OS thread outside the sim's control), so run
	 * the reads in turn on this fiber -- the same thing xtc_blocking_run
	 * does there, and a pure function of the seed.  xtc_blocking_submit,
	 * which the production path below uses, has no such gate of its own.
	 */
	if (__xtc_sim_active()) {
		for (i = from; i < n; i++)
			jobs[i].rc = aio_offload_raw(XTC_AIO_PREAD, reqs[i].fd,
			    reqs[i].buf, aio_len(reqs[i].len), reqs[i].off);
		goto publish;
	}
	for (i = from; i < n; i++) {
		memset(&jobs[i], 0, sizeof jobs[i]);
		jobs[i].blk.fd = reqs[i].fd;
		jobs[i].blk.op = XTC_AIO_PREAD;
		jobs[i].blk.buf = reqs[i].buf;
		jobs[i].blk.len = aio_len(reqs[i].len);
		jobs[i].blk.off = reqs[i].off;
	}
	for (i = from; i < n; i++) {
		int brc = xtc_blocking_submit(preadn_job_fn, &jobs[i]);
		if (brc != XTC_OK) {
			aio_blk_refused(brc, &jobs[i].rc);
			xtc_atomic_store_i32(&jobs[i].done, 1, xtc_mo_release);
		} else
			left++;
	}
	/*
	 * Wait for every job.  The pool writes jobs[i] until it sets done,
	 * so this loop must not exit while one is outstanding even under a
	 * kill -- the caller holds the mask around it.
	 */
	while (left > 0) {
		left = 0;
		for (i = from; i < n; i++)
			if (!xtc_atomic_load_i32(&jobs[i].done, xtc_mo_acquire))
				left++;
		if (left > 0)
			xtc_yield();
	}
publish:
#if XTC_DST_BUG(XTC_DST_BUG_AIO_PREADN_EARLY)
	/* Planted: publish before the last request's read has produced its
	 * result, which is what a park loop that stops on the first
	 * completion leaves behind -- the untouched slot's zero. */
	jobs[n - 1].rc = 0;
#endif
	for (i = from; i < n; i++)
#if XTC_DST_BUG(XTC_DST_BUG_AIO_PREADN_RES_SHIFT)
		reqs[i].res = aio_result(jobs[from + (i + 1 - from) %
		    (n - from)].rc);                             /* planted */
#else
		reqs[i].res = aio_result(jobs[i].rc);
#endif
	return XTC_OK;
}

/*
 * The native path: submit as many of the n as the ring takes, then park
 * until all of them are done, submitting the rest as slots free up.  The
 * SQ holds 256 entries and shares them with this loop's polls, so a
 * batch at XTC_AIO_PREADN_MAX can genuinely not fit at once; chunking
 * keeps that one park rather than failing the call.
 *
 * Returns the number of requests it SUBMITTED and published a result
 * for; the caller finishes any remainder on the pool.  0 means the ring
 * took nothing at all (XTC_E_NOSYS: no native file AIO here), so the
 * whole batch goes to the pool and a caller never sees a partial result.
 *
 * NB: the remainder is not only the no-native case.  A ring that refuses
 * a submit for a reason OTHER than a full SQ, part way through a batch
 * and with nothing in flight to free a slot, cannot make progress on the
 * rest -- and the first version of this function broke out of the loop
 * there, leaving those requests' res at 0.  A zero-byte read of a
 * non-zero length is exactly the "the call returned before I finished"
 * signal plant 204 models, so the batch must not produce one.  The
 * remainder is handed to the pool instead.
 */
static int
preadn_native(xtc_aio_req_t *reqs, int n, xtc_aio_t *as, xtc_loop_t *loop,
    xtc_task_t *t)
{
	int i, next = 0, live = 0, rc;

	for (i = 0; i < n; i++) {
		memset(&as[i], 0, sizeof as[i]);
		as[i].size = sizeof as[i];
		as[i].fd = reqs[i].fd;
		as[i].op = XTC_AIO_PREAD;
		as[i].buf = reqs[i].buf;
		as[i].len = aio_len(reqs[i].len);
		as[i].off = reqs[i].off;
		as[i].tag = t;
		as[i].done = 1;   /* not submitted yet: see the wait below */
	}
	while (next < n || live > 0) {
		/* Fill the ring with whatever is left.  A full SQ
		 * (XTC_E_AGAIN) just means the rest wait for a free slot. */
		while (next < n) {
			as[next].done = 0;
			/* aio.preadn.submit_hard_fail: a mid-batch refusal the
			 * ring cannot recover from, which no native backend
			 * produces on demand.  It is the only way to reach the
			 * remainder-to-the-pool path from a test. */
			if (next > 0 && xtc_inject_has_attachment(
			    "aio.preadn.submit_hard_fail"))
				rc = XTC_E_INVAL;
			else
				rc = xtc_io_aio_submit(loop->io, &as[next]);
			if (rc == XTC_OK) {
				XTC_PROBE_AIO_SUBMIT((uintptr_t)&as[next],
				    XTC_AIO_PREAD, as[next].fd, as[next].len);
				aio_owner_inc(&loop->aio_native, 1);
				aio_started(loop, 1);
				next++;
				continue;
			}
			if (rc == XTC_E_AGAIN)
				aio_owner_inc(&loop->aio_sq_full, 1);
			/*
			 * A full SQ (XTC_E_AGAIN) is temporary: an in-flight
			 * completion frees a slot, so stop filling and go wait
			 * for one.  Any other refusal is not, and with nothing
			 * in flight nothing will free a slot either -- so the
			 * `live == 0` exit below ends the loop and `next` names
			 * the remainder the caller finishes on the pool.
			 */
			as[next].done = 1;
			break;
		}
		/* A submit may finish inline and post no completion (IOCP on
		 * a read the file cache satisfies), so park only on what is
		 * still in flight. */
		live = 0;
		for (i = 0; i < next; i++)
			if (!__xtc_aio_done_get(&as[i]))
				live++;
		if (live == 0)
			break;
		/*
		 * Park until something completes.  Each completion sets its
		 * own done; count them rather than tracking which, since the
		 * array is small and the loop runs once per wake.
		 */
		t->park_requested = 1;
		xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)as);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)as);
		live = 0;
		for (i = 0; i < next; i++)
			if (!__xtc_aio_done_get(&as[i]))
				live++;
#if XTC_DST_BUG(XTC_DST_BUG_AIO_PREADN_EARLY)
		live = 0;   /* planted: one wake is taken for all done */
		next = n;
#endif
		/* Nudge the loop that owns these completions when a migratable
		 * fiber resumed elsewhere -- see the identical guard in
		 * aio_do, and the same reason: only that loop can reap them. */
		if (live > 0 && __xtc_current_loop_get() != loop)
			(void)xtc_loop_wake(loop);
	}
	aio_ended(loop, next);
	for (i = 0; i < next; i++) {
		XTC_PROBE_AIO_DONE((uintptr_t)&as[i], XTC_AIO_PREAD,
		    as[i].res);
		AIO_SIM_RELEASE(loop, &as[i]);
#if XTC_DST_BUG(XTC_DST_BUG_AIO_PREADN_RES_SHIFT)
		reqs[i].res = aio_result(as[(i + 1) % next].res); /* planted */
#else
		reqs[i].res = aio_result(as[i].res);
#endif
	}
	return next;
}

/*
 * Up to this many requests keep their bookkeeping (an xtc_aio_t and a
 * pool job each, about 120 bytes) on the caller's stack; a larger batch takes
 * one allocation for the call.  Sizing the arrays for XTC_AIO_PREADN_MAX
 * on every call made this frame 30 KB, which a 64 KiB fiber stack only
 * just held, and on macOS x86-64 the stack probe for a frame that large
 * reaches about twice its size below the stack pointer and faulted in
 * the fiber's guard page on every call.
 */
#define PREADN_INLINE 8
_Static_assert(_Alignof(xtc_aio_t) >= _Alignof(struct preadn_job),
    "jobs[] follows as[] in one allocation");

/* xtc_aio_preadn on an array of this library's xtc_aio_req_t. */
static int
preadn_run(xtc_aio_req_t *reqs, int n, unsigned flags)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    as_inline[PREADN_INLINE];
	struct preadn_job jobs_inline[PREADN_INLINE];
	xtc_aio_t   *as = as_inline;
	struct preadn_job *jobs = jobs_inline;
	void        *heap = NULL;
	int          rc, i, done, killed;

	(void)flags;   /* none: xtc_aio_preadn has no flags */
	if ((rc = preadn_check(reqs, n)) != XTC_OK)
		return rc;

#if defined(XTC_DIAGNOSTIC)
	for (i = 0; i < n; i++)
		if (__xtc_dio_is_direct(reqs[i].fd)) {
			size_t ma = 4096, oa = 4096, la = 4096;
			(void)xtc_fs_dio_align(reqs[i].fd, &ma, &oa, &la);
			if ((ma && ((uintptr_t)reqs[i].buf & (ma - 1))) ||
			    (oa && ((uint64_t)reqs[i].off & (oa - 1))) ||
			    (la && ((uint64_t)reqs[i].len & (la - 1)))) {
				fprintf(stderr, "XTC DIAGNOSTIC: unaligned "
				    "direct I/O in xtc_aio_preadn request %d: "
				    "fd %d buf=%p off=%lld len=%zu "
				    "(require mem%%%zu off%%%zu len%%%zu)\n",
				    i, reqs[i].fd, reqs[i].buf,
				    (long long)reqs[i].off,
				    reqs[i].len, ma, oa, la);
				abort();
			}
		}
#endif

	/* Off a loop there is nothing to park: run them in turn, as the
	 * scalar calls do there. */
	if (t == NULL || loop == NULL || loop->io == NULL) {
		for (i = 0; i < n; i++)
			reqs[i].res = aio_offload(XTC_AIO_PREAD,
			    reqs[i].fd, reqs[i].buf, aio_len(reqs[i].len),
			    reqs[i].off);
		return XTC_OK;
	}

	/* Allocated before anything is submitted, so a failure leaves no
	 * request in flight.  Both arrays in one block, jobs[] after as[]. */
	if (n > PREADN_INLINE) {
		if ((rc = __os_malloc((size_t)n * (sizeof *as + sizeof *jobs),
		    &heap)) != XTC_OK)
			return rc;
		as = heap;
		jobs = (struct preadn_job *)(void *)(as + n);
	}

	/*
	 * CANCELLATION: the whole flight is masked, for the reason the
	 * scalar path masks its offload -- the kernel (or a pool thread)
	 * writes the caller's buffers AND as[]/jobs[] until every request
	 * completes, so an unmasked kill delivered during the park would
	 * unwind a frame that is still being written, or free the block
	 * under it.  A kill that arrives is latched and delivered at the
	 * leave, which is the first moment the memory is ours again: the
	 * block is freed before it, because the leave may not return.
	 */
	(void)xtc_mask_enter();
	done = aio_pool_wanted(loop) ? 0 : preadn_native(reqs, n, as, loop, t);
	rc = XTC_OK;
	if (done < n) {
		aio_offload_begin(loop, 0, n - done);
		rc = preadn_offload(reqs, done, n, jobs);
		aio_ended(loop, n - done);
	}
	if (heap != NULL)
		__os_free(heap);
	killed = __xtc_mask_will_unwind();
	(void)xtc_mask_leave();
	if (killed)
		__xtc_proc_kill_poll();   /* does not return */
	return rc;
}

/*
 * xtc_aio_submitn: reads, writes and syncs, with XTC_AIO_LINK chains.
 *
 * A chain is the run reqs[c .. e] where every request but the last has
 * XTC_AIO_LINK.  The native path hands each chain to the backend's
 * linked submit (io_uring IOSQE_IO_LINK, or the sim backend's model of
 * it) and parks once for the whole batch, as preadn_native does for its
 * reads.  The pool path runs each chain as one job that performs its
 * requests in turn and stops at the first that falls short; the chains
 * run at once.  Either way a request after a broken link gets
 * -ECANCELED, the value io_uring produces, so the result does not depend
 * on the path.
 */

/* 1 if raw result r means req q succeeded in full (a chain goes on). */
static int
submitn_whole(const xtc_aio_req_t *q, int r)
{
	if (r < 0)
		return 0;
	return (q->op != XTC_AIO_OP_READ && q->op != XTC_AIO_OP_WRITE) ||
	    (size_t)r >= q->len;
}

static int
submitn_check(const xtc_aio_req_t *reqs, int n, unsigned flags)
{
	int i;

	if (reqs == NULL || n < 1 || n > XTC_AIO_PREADN_MAX || flags != 0)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++) {
		const xtc_aio_req_t *q = &reqs[i];
		if (q->size < offsetof(xtc_aio_req_t, flags) +
		    sizeof(q->flags) || q->fd < 0 ||
		    q->op < XTC_AIO_OP_READ || q->op > XTC_AIO_OP_FDATASYNC ||
		    (q->flags & ~XTC_AIO_LINK) != 0 ||
		    (i == n - 1 && (q->flags & XTC_AIO_LINK) != 0))
			return XTC_E_INVAL;
		/* A linked read or write past XTC_AIO_MAX_LEN could never
		 * move len bytes, so its link could never be followed; the
		 * native backends would judge it on the capped length. */
		if ((q->op == XTC_AIO_OP_READ || q->op == XTC_AIO_OP_WRITE) &&
		    (q->off < 0 || (q->buf == NULL && q->len != 0) ||
		    ((q->flags & XTC_AIO_LINK) != 0 &&
		    q->len > XTC_AIO_MAX_LEN)))
			return XTC_E_INVAL;
	}
	return XTC_OK;
}

/* The end (exclusive) of the chain that starts at c. */
static int
submitn_chain_end(const xtc_aio_req_t *reqs, int c, int n)
{
	int e = c;

	while (e < n - 1 && (reqs[e].flags & XTC_AIO_LINK) != 0)
		e++;
	return e + 1;
}

/* One chain, in turn, on this thread or a pool thread: the raw results
 * into jobs[c .. e). */
struct submitn_chain {
	xtc_aio_req_t     *reqs;
	struct preadn_job *jobs;
	int                c, e;
	int                done;   /* released when every result is set */
};

static int
submitn_chain_fn(void *arg)
{
	struct submitn_chain *ch = arg;
	int i, broken = 0;

	for (i = ch->c; i < ch->e; i++) {
		xtc_aio_req_t *q = &ch->reqs[i];
		struct aio_blk b;

		if (broken) {
			ch->jobs[i].rc = -ECANCELED;
			continue;
		}
		memset(&b, 0, sizeof b);
		b.fd = q->fd; b.op = q->op; b.buf = q->buf;
		b.len = aio_len(q->len);
		b.off = q->off;
		ch->jobs[i].rc = aio_blk_fn(&b);
		broken = !submitn_whole(q, ch->jobs[i].rc);
	}
	xtc_atomic_store_i32(&ch->done, 1, xtc_mo_release);
	return 0;
}

/*
 * The pool path for reqs[from ..), chain by chain: every chain one job,
 * all queued before the first wait.  Under the simulator (no pool) and
 * off a fiber they run in turn here.  chains[] has a slot per request.
 */
static void
submitn_offload(xtc_aio_req_t *reqs, int from, int n,
    struct preadn_job *jobs, struct submitn_chain *chains, int inline_only)
{
	int c, k, nch = 0, left = 0, brc;

	for (c = from; c < n; c = chains[nch++].e) {
		chains[nch].reqs = reqs;
		chains[nch].jobs = jobs;
		chains[nch].c = c;
		chains[nch].e = submitn_chain_end(reqs, c, n);
		chains[nch].done = 0;
	}
	for (k = 0; k < nch; k++) {
		if (inline_only || __xtc_sim_active() ||
		    (brc = xtc_blocking_submit(submitn_chain_fn,
		    &chains[k])) != XTC_OK) {
			/* No pool here, or the pool refused: run it here.  A
			 * refused chain blocks this thread, as a full pool
			 * makes xtc_blocking_run's caller wait too. */
			(void)submitn_chain_fn(&chains[k]);
			continue;
		}
		left++;
	}
	while (left > 0) {
		left = 0;
		for (k = 0; k < nch; k++)
			if (!xtc_atomic_load_i32(&chains[k].done,
			    xtc_mo_acquire))
				left++;
		if (left > 0)
			xtc_yield();
	}
}

/*
 * The native path: submit each chain whole (the backend's linked submit
 * takes it all or nothing), then park until every submitted request is
 * done, submitting the rest as the ring frees up.  Returns how many
 * requests from the front it submitted; the caller runs the rest on the
 * pool (0: no linked submit here).
 */
static int
submitn_native(xtc_aio_req_t *reqs, int n, xtc_aio_t *as, xtc_loop_t *loop,
    xtc_task_t *t)
{
	int i, e, next = 0, live = 0, rc;

	for (i = 0; i < n; i++) {
		memset(&as[i], 0, sizeof as[i]);
		as[i].size = sizeof as[i];
		as[i].fd = reqs[i].fd;
		as[i].op = reqs[i].op;
		as[i].buf = reqs[i].buf;
		as[i].len = aio_len(reqs[i].len);
		as[i].off = reqs[i].off;
		as[i].tag = t;
		as[i].done = 1;   /* not submitted yet */
	}
	while (next < n || live > 0) {
		while (next < n) {
			e = submitn_chain_end(reqs, next, n);
			for (i = next; i < e; i++)
				as[i].done = 0;
			rc = __xtc_io_aio_submit_chain(loop->io, &as[next],
			    e - next, e == n);
			if (rc != XTC_OK) {
				for (i = next; i < e; i++)
					as[i].done = 1;
				break;   /* AGAIN: wait for room; else the pool */
			}
			for (i = next; i < e; i++)
				XTC_PROBE_AIO_SUBMIT((uintptr_t)&as[i], as[i].op,
				    as[i].fd, as[i].len);
			next = e;
		}
		/* As in preadn_native: a request done at submit posts no
		 * wake. */
		live = 0;
		for (i = 0; i < next; i++)
			if (!__xtc_aio_done_get(&as[i]))
				live++;
		if (live == 0)
			break;
		t->park_requested = 1;
		xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)as);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_AIO,
		    (uintptr_t)as);
		live = 0;
		for (i = 0; i < next; i++)
			if (!__xtc_aio_done_get(&as[i]))
				live++;
		if (live > 0 && __xtc_current_loop_get() != loop)
			(void)xtc_loop_wake(loop);
	}
	for (i = 0; i < next; i++) {
		XTC_PROBE_AIO_DONE((uintptr_t)&as[i], as[i].op, as[i].res);
		AIO_SIM_RELEASE(loop, &as[i]);
	}
	return next;
}

/* xtc_aio_submitn on an array of this library's xtc_aio_req_t. */
static int
submitn_run(xtc_aio_req_t *reqs, int n, unsigned flags)
{
	xtc_task_t  *t = __xtc_current_task();
	xtc_loop_t  *loop = __xtc_current_loop;
	xtc_aio_t    as_inline[PREADN_INLINE];
	struct preadn_job jobs_inline[PREADN_INLINE];
	struct submitn_chain ch_inline[PREADN_INLINE];
	xtc_aio_t   *as = as_inline;
	struct preadn_job *jobs = jobs_inline;
	struct submitn_chain *chains = ch_inline;
	void        *heap = NULL;
	int          rc, i, done = 0, killed, onloop;

	if ((rc = submitn_check(reqs, n, flags)) != XTC_OK)
		return rc;
#if defined(XTC_DIAGNOSTIC)
	for (i = 0; i < n; i++)
		if ((reqs[i].op == XTC_AIO_OP_READ ||
		    reqs[i].op == XTC_AIO_OP_WRITE) &&
		    __xtc_dio_is_direct(reqs[i].fd)) {
			size_t ma = 4096, oa = 4096, la = 4096;
			(void)xtc_fs_dio_align(reqs[i].fd, &ma, &oa, &la);
			if ((ma && ((uintptr_t)reqs[i].buf & (ma - 1))) ||
			    (oa && ((uint64_t)reqs[i].off & (oa - 1))) ||
			    (la && ((uint64_t)reqs[i].len & (la - 1)))) {
				fprintf(stderr, "XTC DIAGNOSTIC: unaligned "
				    "direct I/O in xtc_aio_submitn request %d: "
				    "fd %d buf=%p off=%lld len=%zu\n", i,
				    reqs[i].fd, reqs[i].buf,
				    (long long)reqs[i].off,
				    reqs[i].len);
				abort();
			}
		}
#endif
	if (n > PREADN_INLINE) {
		if ((rc = __os_malloc((size_t)n * (sizeof *as + sizeof *jobs +
		    sizeof *chains), &heap)) != XTC_OK)
			return rc;
		as = heap;
		jobs = (struct preadn_job *)(void *)(as + n);
		chains = (struct submitn_chain *)(void *)(jobs + n);
	}
	for (i = 0; i < n; i++)
		jobs[i].rc = 0;
	onloop = t != NULL && loop != NULL && loop->io != NULL;
	/* Masked for preadn's reason: the kernel or a pool thread writes the
	 * caller's buffers and these arrays until every request is over. */
	(void)xtc_mask_enter();
	if (onloop && !aio_pool_wanted(loop))
		done = submitn_native(reqs, n, as, loop, t);
	for (i = 0; i < done; i++)
		jobs[i].rc = as[i].res;
	if (done < n)
		submitn_offload(reqs, done, n, jobs, chains, !onloop);
	for (i = 0; i < n; i++)
		reqs[i].res = aio_result(jobs[i].rc);
	if (heap != NULL)
		__os_free(heap);
	killed = __xtc_mask_will_unwind();
	(void)xtc_mask_leave();
	if (killed)
		__xtc_proc_kill_poll();   /* does not return */
	return XTC_OK;
}

/*
 * The batch calls read the caller's array at its own stride, reqs[0].size,
 * as the datagram batches do (xtc_net_udp_sendn): a later 3.x may append
 * a field to xtc_aio_req_t, and a caller built against an older or a
 * newer xtc_aio.h passes an array whose elements are that size, which
 * indexing at this library's size would misread.  An array
 * at this library's size runs in place.  Any other is copied into one
 * (a field the caller's request does not have reads as zero: a read, no
 * flags), run, and its results copied back; the library writes only res.
 * min is the least size the call accepts: the fields it reads.
 */
static int
aio_batch(xtc_aio_req_t *reqs, int n, unsigned flags, size_t min,
    int (*run)(xtc_aio_req_t *, int, unsigned))
{
	xtc_aio_req_t  tmp_inline[PREADN_INLINE];
	xtc_aio_req_t *tmp = tmp_inline;
	void          *heap = NULL;
	size_t         stride, part;
	int            rc, i, killed;

	if (reqs == NULL || n < 1 || n > XTC_AIO_PREADN_MAX)
		return XTC_E_INVAL;
	stride = reqs[0].size;
	if (stride == sizeof(xtc_aio_req_t))
		return run(reqs, n, flags);
	if (stride < min || stride % _Alignof(xtc_aio_req_t) != 0)
		return XTC_E_INVAL;
	if (n > PREADN_INLINE) {
		if ((rc = __os_malloc((size_t)n * sizeof *tmp, &heap)) != XTC_OK)
			return rc;
		tmp = heap;
	}
	part = stride < sizeof *tmp ? stride : sizeof *tmp;
	for (i = 0; i < n; i++) {
		memset(&tmp[i], 0, sizeof tmp[i]);
		memcpy(&tmp[i], (char *)reqs + (size_t)i * stride, part);
		if (tmp[i].size != stride) {
			rc = XTC_E_INVAL;   /* one array, one size */
			goto out;
		}
		tmp[i].size = sizeof tmp[i];
	}
	/* Held across the copy back: a kill latched while the requests were
	 * in flight is delivered once the caller has its results and tmp is
	 * freed, not inside run, which would skip both. */
	(void)xtc_mask_enter();
	rc = run(tmp, n, flags);
	for (i = 0; i < n && rc == XTC_OK; i++)
		memcpy((char *)reqs + (size_t)i * stride +
		    offsetof(xtc_aio_req_t, res), &tmp[i].res,
		    sizeof tmp[i].res);
	if (heap != NULL)
		__os_free(heap);
	killed = __xtc_mask_will_unwind();
	(void)xtc_mask_leave();
	if (killed)
		__xtc_proc_kill_poll();   /* does not return */
	return rc;
out:
	if (heap != NULL)
		__os_free(heap);
	return rc;
}

/* PUBLIC: int xtc_aio_preadn __P((xtc_aio_req_t *, int)); */
int
xtc_aio_preadn(xtc_aio_req_t *reqs, int n)
{
	return aio_batch(reqs, n, 0, offsetof(xtc_aio_req_t, res) +
	    sizeof(reqs->res), preadn_run);
}

/* PUBLIC: int xtc_aio_submitn __P((xtc_aio_req_t *, int, unsigned)); */
int
xtc_aio_submitn(xtc_aio_req_t *reqs, int n, unsigned flags)
{
	return aio_batch(reqs, n, flags, offsetof(xtc_aio_req_t, flags) +
	    sizeof(reqs->flags), submitn_run);
}
