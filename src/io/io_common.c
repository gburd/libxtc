/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/io_common.c
 *	Lifecycle code shared by every L1 backend: alloc the io struct,
 *	create the cross-thread wakeup self-pipe, register the read end
 *	with the backend, expose the backend name.
 */

#define _POSIX_C_SOURCE 200809L

#include "xtc_int.h"
#include "io_int.h"
#include "preempt_int.h" /* __xtc_mtx_* */
#include "xtc_inject.h"

#include <errno.h>

#if defined(_WIN32)
# include <winsock2.h>
# include <ws2tcpip.h>
#else
# include <fcntl.h>
# include <unistd.h>
#endif

/* Set FD_CLOEXEC and O_NONBLOCK on a file descriptor.  Used only by
 * the self-pipe path (POSIX backends other than kqueue and sim); the
 * Windows path uses ioctlsocket(FIONBIO), kqueue EVFILT_USER, sim a
 * flag.  Same condition as the self-pipe block in xtc_io_init. */
#if !defined(_WIN32) && !defined(XTC_IO_BACKEND_KQUEUE) && \
    !defined(XTC_IO_BACKEND_SIM)
static int
__set_cloexec_nonblock(int fd)
{
	int flags = fcntl(fd, F_GETFD);
	if (flags == -1) return XTC_E_INTERNAL;
	if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1) return XTC_E_INTERNAL;

	flags = fcntl(fd, F_GETFL);
	if (flags == -1) return XTC_E_INTERNAL;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) return XTC_E_INTERNAL;
	return XTC_OK;
}
#endif

/* Forward-declared; each backend file provides one. */
int  __xtc_io_backend_init(xtc_io_t *io);
void __xtc_io_backend_fini(xtc_io_t *io);
int  __xtc_io_register_wakeup(xtc_io_t *io, int fd);

#if !defined(_WIN32)
/*
 * Every xtc_io of the process, for __xtc_io_forked.  __xtc_ios_lock
 * guards the list, is held while io_uring.c maps or unmaps a ring, and is
 * held across every fork (the handlers below).  So a child's list names
 * every io that it has, and a child of any fork can create and destroy
 * loops of its own.  NB: it is a leaf lock, so nothing that can take
 * another one runs under it, the allocator included.
 */
pthread_mutex_t __xtc_ios_lock = PTHREAD_MUTEX_INITIALIZER;
struct io_node {
	xtc_io_t *io;
	struct io_node *next;
};
static struct io_node *__ios;
static int __ios_atfork_rc; /* written by the constructor only */

static void
__ios_atfork_prepare(void)
{
	(void)__xtc_mtx_lock(&__xtc_ios_lock);
}

static void
__ios_atfork_done(void)
{
	(void)__xtc_mtx_unlock(&__xtc_ios_lock);
}

__attribute__((constructor)) static void
__ios_atfork_register(void)
{
	__ios_atfork_rc = pthread_atfork(__ios_atfork_prepare,
	    __ios_atfork_done, __ios_atfork_done);
}

static int
__ios_link(xtc_io_t *io)
{
	struct io_node *r;
	int rc;

	if ((rc = __os_calloc(1, sizeof *r, (void **)&r)) != XTC_OK)
		return rc;
	r->io = io;
	(void)__xtc_mtx_lock(&__xtc_ios_lock);
	r->next = __ios;
	__ios = r;
	(void)__xtc_mtx_unlock(&__xtc_ios_lock);
	return XTC_OK;
}

static void
__ios_unlink(const xtc_io_t *io)
{
	struct io_node **pp, *r;

	(void)__xtc_mtx_lock(&__xtc_ios_lock);
	for (pp = &__ios; (r = *pp) != NULL && r->io != io; pp = &r->next)
		;
	if (r != NULL)
		*pp = r->next;
	(void)__xtc_mtx_unlock(&__xtc_ios_lock);
	__os_free(r);
}

/* Forget the descriptors of an inherited io that this child does not
 * have: it reuses the numbers, and destroying the io would close those. */
static void
__forget_fds(xtc_io_t *io, int closed)
{
#if defined(XTC_IO_BACKEND_KQUEUE)
	io->epfd = -1; /* a fork never passes a kqueue on */
#endif
	if (!closed)
		return;
	io->wakeup_rfd = io->wakeup_wfd = -1;
#if defined(XTC_IO_BACKEND_EPOLL) || defined(XTC_IO_BACKEND_SOLARIS)
	io->epfd = -1;
#endif
}

/*
 * In a child that xtc_osproc_spawn forked to run a callback: take the
 * parent's io_uring rings from every io it inherited and, if `closed`
 * (the child closes the parent's descriptors), forget their descriptors.
 * Anything but XTC_OK: a ring may still be shared, and the callback must
 * not run.  Takes no lock and makes system calls only.
 *
 * NB: for the library's own fork only.  A program that forks by itself
 * keeps the rings shared and the descriptors open, as it always did.
 *
 * PUBLIC: int __xtc_io_forked __P((int));
 */
int
__xtc_io_forked(int closed)
{
	struct io_node *r;
	int rc = __ios_atfork_rc == 0 ? XTC_OK : XTC_E_RESOURCE;

	for (r = __ios; r != NULL && rc == XTC_OK; r = r->next) {
#if defined(XTC_IO_BACKEND_URING)
		rc = __xtc_io_rings_take(r->io);
#endif
		__forget_fds(r->io, closed);
	}
	return rc;
}
#else
#define __ios_link(io) ((void)(io), XTC_OK)
#define __ios_unlink(io) ((void)(io))
#endif

/*
 * PUBLIC: int xtc_io_init __P((xtc_io_t **));
 */
int
xtc_io_init(xtc_io_t **out)
{
	xtc_io_t *io;
	int rc;

	if (out == NULL)
		return XTC_E_INVAL;
	if (xtc_inject_check("io.init.calloc_fail")) {
		xtc_inject_trigger("io.init.calloc_fail");
		return XTC_E_NOMEM;
	}
	if ((rc = __os_calloc(1, sizeof(*io), (void **)&io)) != XTC_OK)
		return rc;

	io->wakeup_rfd = -1;
	io->wakeup_wfd = -1;

#if defined(_WIN32) || defined(XTC_IO_BACKEND_KQUEUE) || \
    defined(XTC_IO_BACKEND_SIM)
	/* No self-pipe needed:
	 *   - Windows IOCP wakes via PostQueuedCompletionStatus.
	 *   - kqueue wakes via an EVFILT_USER event (see io_kqueue.c).
	 *   - the sim backend wakes via an in-process flag (io_sim.c).
	 * __xtc_io_register_wakeup is still called below for symmetry;
	 * wakeup_rfd/wfd stay -1. */
#else
	{
		int p[2];
		int pipe_rc;
		/* The wakeup self-pipe.  Reads on rfd, writes on wfd. */
		if (xtc_inject_check("io.init.pipe_fail")) {
			xtc_inject_trigger("io.init.pipe_fail");
			pipe_rc = -1;
		} else {
			pipe_rc = pipe(p);
		}
		if (pipe_rc != 0) {
			__os_free(io);
			return XTC_E_INTERNAL;
		}
		if (xtc_inject_check("io.init.fcntl_fail")) {
			xtc_inject_trigger("io.init.fcntl_fail");
			(void)close(p[0]); (void)close(p[1]);
			__os_free(io);
			return XTC_E_INTERNAL;
		}
		if ((rc = __set_cloexec_nonblock(p[0])) != XTC_OK ||
		    (rc = __set_cloexec_nonblock(p[1])) != XTC_OK) {
			(void)close(p[0]); (void)close(p[1]);
			__os_free(io);
			return rc;
		}
		io->wakeup_rfd = p[0];
		io->wakeup_wfd = p[1];
	}
#endif

	if ((rc = __ios_link(io)) != XTC_OK) {
#if !defined(_WIN32)
		if (io->wakeup_rfd >= 0)
			(void)close(io->wakeup_rfd);
		if (io->wakeup_wfd >= 0)
			(void)close(io->wakeup_wfd);
#endif
		__os_free(io);
		return rc;
	}
	if (xtc_inject_check("io.init.backend_fail")) {
		xtc_inject_trigger("io.init.backend_fail");
		rc = XTC_E_INTERNAL;
	} else {
		rc = __xtc_io_backend_init(io);
	}
	if (rc != XTC_OK) {
#if !defined(_WIN32)
		(void)close(io->wakeup_rfd);
		(void)close(io->wakeup_wfd);
#endif
		__ios_unlink(io);
		__os_free(io);
		return rc;
	}

	if ((rc = __xtc_io_register_wakeup(io, io->wakeup_rfd)) != XTC_OK) {
		__xtc_io_backend_fini(io);
#if !defined(_WIN32)
		(void)close(io->wakeup_rfd);
		(void)close(io->wakeup_wfd);
#endif
		__ios_unlink(io);
		__os_free(io);
		return rc;
	}

	*out = io;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_io_fini __P((xtc_io_t *));
 */
int
xtc_io_fini(xtc_io_t *io)
{
	if (io == NULL)
		return XTC_E_INVAL;
	__xtc_io_backend_fini(io);
#if !defined(_WIN32)
	if (io->wakeup_rfd >= 0) (void)close(io->wakeup_rfd);
	if (io->wakeup_wfd >= 0) (void)close(io->wakeup_wfd);
#endif
	__ios_unlink(io);
	__os_free(io);
	return XTC_OK;
}

#if defined(_WIN32)
/* Forward decl for the IOCP backend's wakeup post (defined in
 * io_iocp.c).  We can't include windows.h here cleanly without
 * include-order pain, so the actual PostQueuedCompletionStatus call
 * lives in the backend file. */
int __xtc_io_iocp_wakeup_post(xtc_io_t *io);
#endif
#if defined(XTC_IO_BACKEND_KQUEUE)
/* Forward decl for the kqueue backend's EVFILT_USER trigger. */
int __xtc_io_kqueue_wakeup_post(xtc_io_t *io);
#endif
#if defined(XTC_IO_BACKEND_SIM)
/* Forward decls for the simulation backend's in-process wakeup. */
int __xtc_io_sim_wakeup_post(xtc_io_t *io);
int __xtc_io_sim_wakeup_drain(xtc_io_t *io);
#endif

/*
 * PUBLIC: int xtc_io_wakeup __P((xtc_io_t *));
 */
int
xtc_io_wakeup(xtc_io_t *io)
{
	if (io == NULL)
		return XTC_E_INVAL;
#if defined(_WIN32)
	return __xtc_io_iocp_wakeup_post(io);
#elif defined(XTC_IO_BACKEND_KQUEUE)
	return __xtc_io_kqueue_wakeup_post(io);
#elif defined(XTC_IO_BACKEND_SIM)
	return __xtc_io_sim_wakeup_post(io);
#else
	{
		unsigned char b = 1;
		for (;;) {
			ssize_t n = write(io->wakeup_wfd, &b, 1);
			if (n == 1)
				return XTC_OK;
			if (n == -1 && errno == EINTR)
				continue;
			if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
				return XTC_OK;   /* already pending; coalesced */
			return XTC_E_INTERNAL;
		}
	}
#endif
}

/*
 * Drain the wakeup pipe.  Called by each backend when its poll
 * surfaces readiness on wakeup_rfd.
 */
int
__xtc_io_drain_wakeup(xtc_io_t *io)
{
#if defined(_WIN32) || defined(XTC_IO_BACKEND_KQUEUE)
	/* Nothing to drain:
	 *   - IOCP wakeup is consumed by GetQueuedCompletionStatusEx.
	 *   - kqueue's EVFILT_USER was registered EV_CLEAR, so it
	 *     auto-resets once xtc_io_poll reports it. */
	(void)io;
	return XTC_OK;
#elif defined(XTC_IO_BACKEND_SIM)
	return __xtc_io_sim_wakeup_drain(io);
#else
	unsigned char buf[64];
	for (;;) {
		ssize_t n = read(io->wakeup_rfd, buf, sizeof buf);
		if (n > 0) continue;
		if (n == -1 && errno == EINTR) continue;
		if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return XTC_OK;
		if (n == 0) return XTC_OK;          /* EOF: pipe closed */
		return XTC_E_INTERNAL;
	}
#endif
}

/*
 * PUBLIC: const char *xtc_io_backend_name __P((void));
 */
const char *
xtc_io_backend_name(void)
{
#if defined(XTC_IO_BACKEND_EPOLL)
	return "epoll";
#elif defined(XTC_IO_BACKEND_URING)
	return "uring";
#elif defined(XTC_IO_BACKEND_KQUEUE)
	return "kqueue";
#elif defined(XTC_IO_BACKEND_IOCP)
	return "iocp";
#elif defined(XTC_IO_BACKEND_SOLARIS)
	return "solaris";
#elif defined(XTC_IO_BACKEND_AIX)
	return "aix";
#elif defined(XTC_IO_BACKEND_SELECT)
	return "select";
#elif defined(XTC_IO_BACKEND_POLL)
	return "poll";
#elif defined(XTC_IO_BACKEND_SIM)
	return "sim";
#else
	return "unknown";
#endif
}

#if !defined(XTC_IO_BACKEND_URING) && !defined(XTC_IO_BACKEND_IOCP) && \
    !defined(XTC_IO_BACKEND_SIM) && \
    !defined(XTC_IO_BACKEND_KQUEUE) && \
    !defined(XTC_IO_BACKEND_SOLARIS)
/* PUBLIC: int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *)); */
/*
 * Backends other than io_uring / IOCP / kqueue / solaris (illumos event
 * ports) have no native file-completion engine (a regular file is not
 * pollable), so there is no async file op to submit -- the caller
 * (xtc_aio_*) offloads to the blocking pool instead.  io_uring, IOCP,
 * kqueue (POSIX AIO + EVFILT_AIO), and solaris (POSIX AIO + SIGEV_PORT)
 * provide the real implementations.
 */
int
xtc_io_aio_submit(xtc_io_t *io, xtc_aio_t *a)
{
	(void)io;
	if (!__XTC_AIO_OK(a))
		return XTC_E_INVAL;
	return XTC_E_NOSYS;
}
#endif

#if !defined(XTC_IO_BACKEND_URING)
/*
 * PUBLIC: void xtc_io_set_iowq_max_workers __P((unsigned, unsigned));
 *
 * io-wq worker caps are an io_uring-specific concept; on every other
 * backend this is a linkable no-op (there is no kernel io-wq pool to
 * cap).  The real implementation lives in io_uring.c.
 */
void
xtc_io_set_iowq_max_workers(unsigned bound, unsigned unbound)
{
	(void)bound;
	(void)unbound;
}
#endif

/*
 * Publish the owning loop's exec-relative id on its io, as a LABEL for
 * XTC_TAIL_REAP.  REAP is emitted inside xtc_io_poll, which can see the reap
 * outcome but not the loop, so the id has to be recorded on the io itself.
 *
 * Only the io_uring backend carries the field (and is the only backend that
 * reaps CQEs); everywhere else this is a no-op so callers need no #ifdef.
 */
void
__xtc_io_set_tail_loop_id(xtc_io_t *io, int id)
{
#if defined(XTC_IO_BACKEND_URING)
	if (io != NULL)
		io->tail_loop_id = id;
#else
	(void)io;
	(void)id;
#endif
}
