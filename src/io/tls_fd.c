/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/io/tls_fd.c
 *	The TLS session of a connection fd, and a fiber handshake with a
 *	deadline.  Backend-independent: compiled with every TLS backend
 *	(none included), on top of the seam each one implements
 *	(xtc_tls_handshake, the wants accessors, and __xtc_tls_fd).
 *
 *	The fd table is direct-indexed by fd, like io_net.c's XTC_RES_FDS
 *	table: fds are small and dense on POSIX, and a Windows SOCKET is a
 *	handle value that is small in practice.  It holds one session per
 *	fd; xtc_tls_create binds it and xtc_tls_destroy unbinds it.
 */

#include "xtc_int.h"
#include "xtc_tls.h"
#define XTC_TLS_NO_STRUCT   /* no backend struct here */
#include "tls_common.h"     /* __xtc_tls_fd and the bind seam */
#include "xtc_io.h"
#include "preempt_int.h"   /* __xtc_mtx_*: the preemption-safe lock */
#include "os_time.h"       /* __os_clock_mono */
#include "xtc_proc.h"      /* XTC_LAYER_OK: the fiber wait of the handshake; poll(2) off a proc */

#include <errno.h>
#include <pthread.h>
#include <string.h>
#if !defined(_WIN32)
#include <poll.h>
#endif

static pthread_mutex_t __tls_fd_lock = PTHREAD_MUTEX_INITIALIZER;
static xtc_tls_t **__tls_fd_tab;   /* indexed by fd; NULL = none */
static size_t __tls_fd_cap;

/*
 * PUBLIC: int  __xtc_tls_fd_bind __P((int, xtc_tls_t *));
 *
 * xtc_tls_create, once its session is built: fd now names tls.  A
 * second bind of the same fd replaces the first (the earlier session's
 * fd was closed and reused without an xtc_tls_destroy, a caller bug the
 * lookup should not keep answering with a stale session).  XTC_OK or
 * XTC_E_NOMEM.
 */
int
__xtc_tls_fd_bind(int fd, xtc_tls_t *tls)
{
	size_t ncap;
	void *nt;

	if (fd < 0)
		return XTC_E_INVAL;
	(void)__xtc_mtx_lock(&__tls_fd_lock);
	if ((size_t)fd >= __tls_fd_cap) {
		ncap = __tls_fd_cap == 0 ? 64 : __tls_fd_cap;
		while (ncap <= (size_t)fd)
			ncap *= 2;
		if (__os_realloc(__tls_fd_tab, ncap * sizeof *__tls_fd_tab,
		        &nt) != XTC_OK) {
			(void)__xtc_mtx_unlock(&__tls_fd_lock);
			return XTC_E_NOMEM;
		}
		__tls_fd_tab = nt;
		memset(__tls_fd_tab + __tls_fd_cap, 0,
		    (ncap - __tls_fd_cap) * sizeof *__tls_fd_tab);
		__tls_fd_cap = ncap;
	}
	__tls_fd_tab[fd] = tls;
	(void)__xtc_mtx_unlock(&__tls_fd_lock);
	return XTC_OK;
}

/*
 * PUBLIC: void __xtc_tls_fd_unbind __P((int, const xtc_tls_t *));
 *
 * xtc_tls_destroy: forget fd, if it still names tls (a later session on
 * a reused fd number keeps its binding).
 */
void
__xtc_tls_fd_unbind(int fd, const xtc_tls_t *tls)
{
	if (fd < 0)
		return;
	(void)__xtc_mtx_lock(&__tls_fd_lock);
	if ((size_t)fd < __tls_fd_cap && __tls_fd_tab[fd] == tls)
		__tls_fd_tab[fd] = NULL;
	(void)__xtc_mtx_unlock(&__tls_fd_lock);
}

/* PUBLIC: xtc_tls_t *xtc_tls_by_fd __P((int)); */
xtc_tls_t *
xtc_tls_by_fd(int fd)
{
	xtc_tls_t *t = NULL;

	if (fd < 0)
		return NULL;
	(void)__xtc_mtx_lock(&__tls_fd_lock);
	if ((size_t)fd < __tls_fd_cap)
		t = __tls_fd_tab[fd];
	(void)__xtc_mtx_unlock(&__tls_fd_lock);
	return t;
}

/*
 * Wait for fd to be ready in direction `interest` until deadline_ns
 * (absolute, xtc_clock_mono; < 0 = none).  Parked on a proc (mail-blind:
 * the caller's queued messages are its own), poll(2) off one.  XTC_OK
 * when ready, XTC_E_AGAIN at the deadline, or the wait's error.
 */
static int
tls_wait_fd(int fd, uint32_t interest, int64_t deadline_ns)
{
	int64_t now = 0, to = -1;
	uint32_t rev = 0;
	int rc;

	if (deadline_ns >= 0) {
		(void)__os_clock_mono(&now);
		if ((to = deadline_ns - now) <= 0)
			return XTC_E_AGAIN;
	}
	if (!xtc_pid_is_none(xtc_self())) {
		rc = xtc_proc_wait_fd(fd, interest | XTC_WAIT_FD_ONLY, to, &rev);
		return rc;
	}
#if !defined(_WIN32)
	{
		struct pollfd p;
		int ms = to < 0 ? -1 : (int)((to + 999999) / 1000000);
		p.fd = fd;
		p.events = (interest & XTC_IO_READABLE) ? POLLIN : POLLOUT;
		do {
			rc = poll(&p, 1, ms); /* XTC_BLOCKING_OK: off a proc */
		} while (rc < 0 && errno == EINTR);
		if (rc < 0)
			return XTC_E_IO;
		return rc == 0 ? XTC_E_AGAIN : XTC_OK;
	}
#else
	return XTC_E_NOSYS; /* off a proc on Windows: drive it yourself */
#endif
}

/* PUBLIC: int xtc_tls_handshake_deadline __P((xtc_tls_t *, int64_t)); */
int
xtc_tls_handshake_deadline(xtc_tls_t *tls, int64_t deadline_ns)
{
	int rc, fd;

	if (tls == NULL)
		return XTC_E_INVAL;
	for (;;) {
		rc = xtc_tls_handshake(tls);
		if (rc != XTC_E_AGAIN)
			return rc;
		/* A custom transport has no fd to wait on: its callbacks do
		 * their own waiting, so AGAIN from it is final here. */
		if ((fd = __xtc_tls_fd(tls)) < 0)
			return XTC_E_NOSYS;
		rc = tls_wait_fd(fd,
		    xtc_tls_wants_write(tls) ? XTC_IO_WRITABLE : XTC_IO_READABLE,
		    deadline_ns);
		if (rc != XTC_OK)
			return rc;
	}
}
