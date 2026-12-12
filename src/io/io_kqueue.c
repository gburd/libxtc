/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/io_kqueue.c
 *	The BSD/macOS kqueue backend.  Code complete; runtime tested
 *	on a *BSD VM (M6.5 task).  Tags travel via the kevent's udata
 *	field, mirroring the epoll backend's epoll_data.ptr trick.
 *
 *	The wakeup pipe registration uses a sentinel udata == io.
 */

/* Define the Darwin feature macro before any system header so the full
 * BSD <sys/event.h> / sigevent surface is visible on macOS SDKs.  The
 * native-file-AIO path below is FreeBSD/DragonFly-only, so this is not
 * strictly required for it anymore, but it keeps the BSD-superset
 * declarations available and has no effect on the other BSDs. */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "xtc_int.h"

#if defined(XTC_IO_BACKEND_KQUEUE)

#include "io_int.h"
#include "aio_int.h"      /* __xtc_aio_done_set: cross-thread completion flag */

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <signal.h>       /* SIGEV_KEVENT: must be visible to the AIO gate below */
#include <unistd.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>

/*
 * Native file AIO on the kqueue backend uses POSIX AIO (<aio.h>) with
 * completion delivered to THIS kqueue via SIGEV_KEVENT, reaped as an
 * EVFILT_AIO event.  This is the FreeBSD model.  The gate below is
 * FreeBSD/DragonFly-only (see XTC_KQ_HAVE_AIO); every other kqueue
 * platform -- macOS included -- offloads the op to the blocking pool
 * (the XTC_E_NOSYS path below), which never blocks the loop.
 */
/*
 * Native file AIO via POSIX AIO (<aio.h>) with completion delivered to
 * THIS kqueue via SIGEV_KEVENT, reaped as an EVFILT_AIO event -- the
 * FreeBSD model.  This is restricted to FreeBSD (and DragonFly): they
 * define the BSD `struct sigevent` member `sigev_notify_kqueue` and
 * their POSIX AIO honors SIGEV_KEVENT for regular files.  Apple is
 * deliberately EXCLUDED: macOS 26's SDK no longer exposes
 * `sigev_notify_kqueue` even under _DARWIN_C_SOURCE, and Darwin's
 * POSIX AIO does not reliably support SIGEV_KEVENT completion on
 * regular files anyway -- so macOS (and any other kqueue platform
 * without the member) falls through to the blocking-pool offload (the
 * XTC_E_NOSYS path below), which is correct and never blocks the loop.
 */
#if defined(EVFILT_AIO) && defined(SIGEV_KEVENT) && \
    (defined(__FreeBSD__) || defined(__DragonFly__))
#  include <aio.h>
#  include <fcntl.h>
#  include <string.h>
#  define XTC_KQ_HAVE_AIO 1
#endif

extern int __xtc_io_drain_wakeup(xtc_io_t *io);

/*
 * The cross-thread wakeup uses an EVFILT_USER event rather than a
 * self-pipe: no file descriptors, no read()/write() syscalls, and the
 * trigger is a single kevent() call.  The (EVFILT_USER, ident)
 * namespace is disjoint from the (EVFILT_READ/WRITE, fd) namespace, so
 * a fixed sentinel ident is safe alongside any registered fd.  udata
 * is set to `io` so xtc_io_poll recognizes the wakeup the same way it
 * did the pipe's read end.
 */
#define XTC_KQ_WAKEUP_IDENT  ((uintptr_t)0)

/* ----- registered-fd tracker (kqueue-only) ----------------------- */

/*
 * fd-indexed membership table: reg_fds[fd] != 0 iff fd is registered;
 * cap_reg is the table size, n_reg the count.  O(1) per reg/mod/del, like
 * the poll/select slot_of index.  It was a linear list, and every
 * xtc_proc_wait_fd park does one reg + one del, so a loop holding K idle
 * connections paid O(K) twice per wake (25 us per pair at K=30k).
 */
static int
__find_reg(xtc_io_t *io, int fd)
{
	return (fd < io->cap_reg && io->reg_fds[fd] != 0) ? fd : -1;
}

static int
__add_reg(xtc_io_t *io, int fd)
{
	if (fd >= io->cap_reg) {
		int new_cap = io->cap_reg > 0 ? io->cap_reg : 64;
		void *p = NULL;
		int rc;
		while (new_cap <= fd) {
			if (new_cap > INT_MAX / 2) return XTC_E_RESOURCE;
			new_cap *= 2;
		}
		rc = __os_realloc(io->reg_fds,
		    sizeof(int) * (size_t)new_cap, &p);
		if (rc != XTC_OK) return rc;
		memset((int *)p + io->cap_reg, 0,
		    sizeof(int) * (size_t)(new_cap - io->cap_reg));
		io->reg_fds = p;
		io->cap_reg = new_cap;
	}
	io->reg_fds[fd] = 1;
	io->n_reg++;
	return XTC_OK;
}

static void
__del_reg(xtc_io_t *io, int fd)
{
	if (__find_reg(io, fd) < 0) return;
	io->reg_fds[fd] = 0;
	io->n_reg--;
}

int
__xtc_io_backend_init(xtc_io_t *io)
{
	io->epfd = kqueue();
	if (io->epfd < 0) return XTC_E_INTERNAL;
	io->reg_fds = NULL;
	io->n_reg = io->cap_reg = 0;
	return XTC_OK;
}

void
__xtc_io_backend_fini(xtc_io_t *io)
{
	if (io->epfd >= 0) (void)close(io->epfd);
	io->epfd = -1;
	__os_free(io->reg_fds);
	io->reg_fds = NULL;
	io->n_reg = io->cap_reg = 0;
}

static int
__kev_register(xtc_io_t *io, int fd, uint32_t interest, void *udata, int del)
{
	struct kevent kev[2];
	int n = 0;
	/* Level-triggered, as every other backend is (epoll's EPOLLIN, poll,
	 * select, io_uring's re-armed poll): an fd that is still readable is
	 * reported by the next xtc_io_poll whether or not the caller drained
	 * it.  EV_CLEAR made these edge-triggered, so a readiness event the
	 * caller deferred was never reported again and a registration held
	 * across polls (examples/32_relay) waited forever on FreeBSD and
	 * macOS.  The library's own fd waits re-register per park, so they
	 * never saw the difference. */
	if (interest & XTC_IO_READABLE) {
		EV_SET(&kev[n], fd, EVFILT_READ, del ? EV_DELETE : EV_ADD,
		    0, 0, udata);
		n++;
	}
	if (interest & XTC_IO_WRITABLE) {
		EV_SET(&kev[n], fd, EVFILT_WRITE, del ? EV_DELETE : EV_ADD,
		    0, 0, udata);
		n++;
	}
	if (n == 0) return XTC_OK;
	if (del) {
		/* kevent stops at the first failing change when it has no
		 * eventlist, so a WRITE-only registration's READ delete (ENOENT)
		 * skipped the WRITE delete and left that knote armed with a
		 * stale udata.  Apply every delete; ENOENT for a filter that was
		 * never added is expected and ignored. */
		int i;
#if defined(EV_RECEIPT)
		struct kevent res[2];
		for (i = 0; i < n; i++) kev[i].flags |= EV_RECEIPT;
		(void)kevent(io->epfd, kev, n, res, n, NULL);
#else
		for (i = 0; i < n; i++)
			(void)kevent(io->epfd, &kev[i], 1, NULL, 0, NULL);
#endif
		return XTC_OK;
	}
	if (kevent(io->epfd, kev, n, NULL, 0, NULL) < 0) {
		if (errno == ENOENT) return XTC_E_INVAL;
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
}

int
__xtc_io_register_wakeup(xtc_io_t *io, int fd)
{
	struct kevent kev;
	(void)fd;   /* no pipe fd; the wakeup is an EVFILT_USER event */
	EV_SET(&kev, XTC_KQ_WAKEUP_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR,
	    0, 0, io);
	if (kevent(io->epfd, &kev, 1, NULL, 0, NULL) < 0)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

/*
 * Trigger the wakeup from any thread.  NOTE_TRIGGER makes the
 * EVFILT_USER event active; EV_CLEAR (set at registration) means it
 * auto-resets after delivery, so repeated triggers coalesce exactly
 * like the old self-pipe did.  Called by xtc_io_wakeup in io_common.c.
 */
int
__xtc_io_kqueue_wakeup_post(xtc_io_t *io)
{
	struct kevent kev;
	if (io == NULL) return XTC_E_INVAL;
	EV_SET(&kev, XTC_KQ_WAKEUP_IDENT, EVFILT_USER, 0, NOTE_TRIGGER,
	    0, io);
	if (kevent(io->epfd, &kev, 1, NULL, 0, NULL) < 0)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

/* PUBLIC: int xtc_io_reg_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_reg_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	int rc;
	if (io == NULL || fd < 0 || interest == 0) return XTC_E_INVAL;
	if (__find_reg(io, fd) >= 0) return XTC_E_INVAL;   /* duplicate */
	if ((rc = __add_reg(io, fd)) != XTC_OK) return rc;
	rc = __kev_register(io, fd, interest, tag, 0);
	if (rc != XTC_OK) {
		/* A partial add (READ armed, then WRITE refused -- EPIPE on a
		 * reader-less pipe) must not leave the READ knote behind. */
		(void)__kev_register(io, fd, interest, NULL, 1);
		__del_reg(io, fd);
	}
	return rc;
}

/* PUBLIC: int xtc_io_mod_fd __P((xtc_io_t *, int, uint32_t, void *)); */
int
xtc_io_mod_fd(xtc_io_t *io, int fd, uint32_t interest, void *tag)
{
	if (io == NULL || fd < 0 || interest == 0) return XTC_E_INVAL;
	if (__find_reg(io, fd) < 0) return XTC_E_INVAL;
	/* Clear both filters first so a transition from R+W to just R
	 * doesn't leave a stale W subscription.  Then re-register with
	 * the requested interest. */
	(void)__kev_register(io, fd, XTC_IO_READABLE | XTC_IO_WRITABLE,
	                     NULL, 1);
	return __kev_register(io, fd, interest, tag, 0);
}

/* PUBLIC: int xtc_io_del_fd __P((xtc_io_t *, int)); */
int
xtc_io_del_fd(xtc_io_t *io, int fd)
{
	if (io == NULL || fd < 0) return XTC_E_INVAL;
	if (__find_reg(io, fd) < 0) return XTC_E_INVAL;
	(void)__kev_register(io, fd, XTC_IO_READABLE | XTC_IO_WRITABLE,
	                     NULL, 1);
	__del_reg(io, fd);
	return XTC_OK;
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

/* ----- native file AIO (POSIX AIO + EVFILT_AIO) ------------------- */

#if defined(XTC_KQ_HAVE_AIO)
/*
 * One in-flight async file op.  The struct aiocb must outlive the
 * submit call (the kernel reads it asynchronously), so it is heap-
 * allocated and freed when its EVFILT_AIO completion is reaped.  `a`
 * is the caller's xtc_aio_t (woken via a->tag); aio_sigevent carries a
 * pointer to THIS wrapper as the kevent udata.
 */
struct kq_aio {
	struct aiocb cb;
	xtc_aio_t   *a;
};

/* PUBLIC: int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *)); */
int
xtc_io_aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	struct kq_aio *w;
	int rc;

	if (io == NULL || !__XTC_AIO_OK(a) || a->fd < 0)
		return XTC_E_INVAL;
	if (__os_calloc(1, sizeof *w, (void **)&w) != XTC_OK)
		return XTC_E_AGAIN;          /* offload */
	w->a = a;
	w->cb.aio_fildes = a->fd;
	w->cb.aio_offset = (off_t)a->off;
	w->cb.aio_buf = a->buf;
	w->cb.aio_nbytes = a->len;
	/* Completion posts to THIS kqueue as an EVFILT_AIO event whose
	 * udata is the wrapper. */
	w->cb.aio_sigevent.sigev_notify = SIGEV_KEVENT;
	w->cb.aio_sigevent.sigev_notify_kqueue = io->epfd;
	w->cb.aio_sigevent.sigev_value.sival_ptr = w;

	a->done = 0;   /* plain: our own thread, before the op is submitted */
	a->res = 0;
	switch (a->op) {
	case XTC_AIO_PREAD:  rc = aio_read(&w->cb); break;
	case XTC_AIO_PWRITE: rc = aio_write(&w->cb); break;
	case XTC_AIO_FSYNC:  rc = aio_fsync(O_SYNC, &w->cb); break;
	case XTC_AIO_FDATASYNC:
#ifdef O_DSYNC
		rc = aio_fsync(O_DSYNC, &w->cb); break;
#else
		rc = aio_fsync(O_SYNC, &w->cb); break;   /* no data-only sync here */
#endif
	default: __os_free(w); return XTC_E_INVAL;
	}
	if (rc != 0) {
		/* Submission refused (e.g. EAGAIN at the AIO queue limit, or
		 * the fd does not support AIO).  No completion will arrive, so
		 * free the wrapper and let the caller offload to the pool. */
		__os_free(w);
		return XTC_E_AGAIN;
	}
	return XTC_OK;
}
#else  /* a kqueue platform without EVFILT_AIO */
/* PUBLIC: int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *)); */
int
xtc_io_aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	(void)io;
	if (!__XTC_AIO_OK(a))
		return XTC_E_INVAL;
	return XTC_E_NOSYS;          /* xtc_aio offloads to the blocking pool */
}
#endif

/* PUBLIC: int xtc_io_poll __P((xtc_io_t *, xtc_io_event_t *, int, int64_t, int *)); */
int
xtc_io_poll(xtc_io_t *io, xtc_io_event_t *events, int max,
            int64_t timeout_ns, int *n_out)
{
	/* 32 kevents (2 KiB; every caller asks for at most 16): 64 made this
	 * frame 4.2 KB, over the library's 4 KiB limit, on a loop thread
	 * that may be a fiber's. */
	struct kevent evs[32];
	struct timespec ts, *tsp;
	int batch, got, i, out_idx;

	if (io == NULL || events == NULL || max <= 0 || n_out == NULL)
		return XTC_E_INVAL;
	*n_out = 0;

	if (timeout_ns < 0) {
		tsp = NULL;
	} else {
		ts.tv_sec  = (time_t)(timeout_ns / 1000000000LL);
		ts.tv_nsec = (long)(timeout_ns % 1000000000LL);
		tsp = &ts;
	}
	batch = max < (int)(sizeof evs / sizeof evs[0])
	    ? max : (int)(sizeof evs / sizeof evs[0]);

	for (;;) {
		got = kevent(io->epfd, NULL, 0, evs, batch, tsp);
		if (got >= 0) break;
		if (errno == EINTR) return XTC_OK;   /* see xtc_io_poll in xtc_io.h */
		return XTC_E_INTERNAL;
	}
	if (got == 0) return XTC_OK;

	out_idx = 0;
	for (i = 0; i < got && out_idx < max; i++) {
		/* Default: not about a registered fd.  Set unconditionally so
		 * no fill path can leak the caller's uninitialised stack --
		 * the event arrays are plain locals (loop.c, exec.c) and a
		 * garbage 0 reads as a VALID fd to the dispatcher. */
		events[out_idx].fd = -1;
		if (evs[i].udata == io) {
			int rc = __xtc_io_drain_wakeup(io);
			if (rc != XTC_OK) return rc;
			events[out_idx].tag = NULL;
			events[out_idx].flags = XTC_IO_WAKEUP;
#if defined(XTC_KQ_HAVE_AIO)
		} else if (evs[i].filter == EVFILT_AIO) {
			/* Native file-AIO completion: udata is the kq_aio wrapper.
			 * aio_return collects the result (and clears the op); a
			 * negative aio_error becomes a -errno result. */
			struct kq_aio *w = (struct kq_aio *)evs[i].udata;
			xtc_aio_t *a = w->a;
			void *atag = a->tag; /* a may die after done */
			int err = aio_error(&w->cb);
			ssize_t n = aio_return(&w->cb);
			if (err != 0)
				a->res = -err;
			else
				a->res = (int32_t)n;   /* bytes (0 for fsync) */
			__xtc_aio_done_set(a);   /* release: res, then flag */
			events[out_idx].tag = atag;
			events[out_idx].flags = XTC_IO_AIO;
			__os_free(w);
#endif
		} else {
			uint32_t f = 0;
			if (evs[i].filter == EVFILT_READ)  f |= XTC_IO_READABLE;
			if (evs[i].filter == EVFILT_WRITE) f |= XTC_IO_WRITABLE;
			if (evs[i].flags & EV_EOF)         f |= XTC_IO_HUP;
			if (evs[i].flags & EV_ERROR)       f |= XTC_IO_ERR;
			events[out_idx].tag = evs[i].udata;
			events[out_idx].flags = f;
			/* kevent.ident IS the fd for EVFILT_READ/WRITE, so the
			 * dispatcher can unregister exactly the registration that
			 * fired instead of guessing from task->park_fd. */
			events[out_idx].fd = (int)evs[i].ident;
		}
		out_idx++;
	}
	*n_out = out_idx;
	return XTC_OK;
}

#endif /* XTC_IO_BACKEND_KQUEUE */

typedef int __xtc_io_kqueue_unused;
