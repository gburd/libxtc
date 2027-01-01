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
 *	The fd table is indexed by fd, like io_net.c's XTC_RES_FDS table:
 *	fds are small and dense on POSIX, and a Windows SOCKET is a handle
 *	value that is small in practice.  It holds one session per fd;
 *	xtc_tls_create binds it and xtc_tls_destroy unbinds it.
 */

#include "xtc_int.h"
#include "xtc_tls.h"
#define XTC_TLS_NO_STRUCT   /* no backend struct here */
#include "tls_common.h"     /* __xtc_tls_fd and the bind seam */
#include "xtc_io.h"
#include "preempt_int.h"   /* __xtc_mtx_*: the preemption-safe lock */
#include "os_time.h"       /* __os_clock_mono */
#include "proc_int.h"      /* XTC_LAYER_OK: __xtc_fiber_wait_fd, the handshake's fiber wait; poll(2) off one */

#include <errno.h>
#include <pthread.h>
#include <string.h>
#if !defined(_WIN32)
#include <poll.h>
#endif

/*
 * Two levels, so the lookup takes no lock: a fixed directory of chunk
 * pointers, each chunk TLS_FD_CHUNK slots.  A chunk is allocated under
 * the lock the first time a bind needs it and is never moved or freed
 * (the process keeps it, as it keeps the fd numbers), so a reader that
 * loaded a chunk pointer can always read it.  Slots are read with an
 * acquire load and written with a release store: a lookup that finds a
 * session sees it built.  The lock only orders the writers (bind,
 * unbind, chunk allocation).  TLS_FD_CHUNKS * TLS_FD_CHUNK fds
 * (16 Mi, past any default RLIMIT_NOFILE; the directory is 32 KiB of
 * static pointers); a bind past that is XTC_E_RANGE.
 */
#define TLS_FD_CHUNK  4096
#define TLS_FD_CHUNKS 4096

static pthread_mutex_t __tls_fd_lock = PTHREAD_MUTEX_INITIALIZER;
static xtc_tls_t **__tls_fd_dir[TLS_FD_CHUNKS];   /* NULL = no chunk yet */

/* The slot of fd, or NULL when its chunk is not there (lock-free). */
static xtc_tls_t **
tls_fd_slot(int fd)
{
	xtc_tls_t **chunk;

	if ((size_t)fd >= (size_t)TLS_FD_CHUNKS * TLS_FD_CHUNK)
		return NULL;
	chunk = xtc_atomic_load_ptr(&__tls_fd_dir[fd / TLS_FD_CHUNK],
	    xtc_mo_acquire);
	return chunk == NULL ? NULL : &chunk[fd % TLS_FD_CHUNK];
}

/*
 * PUBLIC: int  __xtc_tls_fd_bind __P((int, xtc_tls_t *));
 *
 * xtc_tls_create, once its session is built: fd now names tls.  A
 * second bind of the same fd replaces the first (the earlier session's
 * fd was closed and reused without an xtc_tls_destroy, a caller bug the
 * lookup should not keep answering with a stale session).  XTC_OK,
 * XTC_E_NOMEM, or XTC_E_RANGE for an fd past the table.
 */
int
__xtc_tls_fd_bind(int fd, xtc_tls_t *tls)
{
	xtc_tls_t **chunk, **slot;
	int rc;

	if (fd < 0)
		return XTC_E_INVAL;
	if ((size_t)fd >= (size_t)TLS_FD_CHUNKS * TLS_FD_CHUNK)
		return XTC_E_RANGE;
	(void)__xtc_mtx_lock(&__tls_fd_lock);
	if ((slot = tls_fd_slot(fd)) == NULL) {
		if ((rc = __os_calloc(TLS_FD_CHUNK, sizeof *chunk,
		        (void **)&chunk)) != XTC_OK) {
			(void)__xtc_mtx_unlock(&__tls_fd_lock);
			return rc;
		}
		xtc_atomic_store_ptr(&__tls_fd_dir[fd / TLS_FD_CHUNK], chunk,
		    xtc_mo_release);
		slot = &chunk[fd % TLS_FD_CHUNK];
	}
	xtc_atomic_store_ptr(slot, tls, xtc_mo_release);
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
	xtc_tls_t **slot;

	if (fd < 0)
		return;
	(void)__xtc_mtx_lock(&__tls_fd_lock);
	if ((slot = tls_fd_slot(fd)) != NULL &&
	    xtc_atomic_load_ptr(slot, xtc_mo_relaxed) == tls)
		xtc_atomic_store_ptr(slot, (xtc_tls_t *)NULL, xtc_mo_release);
	(void)__xtc_mtx_unlock(&__tls_fd_lock);
}

/*
 * PUBLIC: void __xtc_tls_fd_forked __P((unsigned, unsigned));
 *
 * In a forked child that has closed the descriptors lo to hi: they name
 * no session any more, and the child's next open may reuse the numbers.
 * The sessions are left as they are.  Async-signal-safe; takes no lock,
 * which another thread of the parent may have held at the fork.
 */
void
__xtc_tls_fd_forked(unsigned lo, unsigned hi)
{
	xtc_tls_t **slot;
	unsigned fd = lo;

	if (hi >= (unsigned)TLS_FD_CHUNKS * TLS_FD_CHUNK)
		hi = (unsigned)TLS_FD_CHUNKS * TLS_FD_CHUNK - 1;
	while (fd <= hi) {
		if ((slot = tls_fd_slot((int)fd)) == NULL) {
			fd = (fd / TLS_FD_CHUNK + 1) * TLS_FD_CHUNK;
			continue;
		}
		if (xtc_atomic_load_ptr(slot, xtc_mo_relaxed) != NULL)
			xtc_atomic_store_ptr(slot, (xtc_tls_t *)NULL,
			    xtc_mo_relaxed);
		fd++;
	}
}

/* PUBLIC: xtc_tls_t *xtc_tls_by_fd __P((int)); */
xtc_tls_t *
xtc_tls_by_fd(int fd)
{
	xtc_tls_t **slot;

	if (fd < 0 || (slot = tls_fd_slot(fd)) == NULL)
		return NULL;
	return xtc_atomic_load_ptr(slot, xtc_mo_acquire);
}

/*
 * Wait for fd to be ready in direction `interest` until deadline_ns
 * (absolute, xtc_clock_mono; < 0 = none).  Parked on a fiber (a proc
 * mail-blind: the caller's queued messages are its own), poll(2) off
 * one.  XTC_OK when ready, XTC_E_TIMEDOUT at the deadline, or the wait's
 * error.
 */
static int
tls_wait_fd(int fd, uint32_t interest, int64_t deadline_ns)
{
	int64_t now = 0, to = -1;
	int rc;

	if (deadline_ns >= 0) {
		(void)__os_clock_mono(&now);
		if ((to = deadline_ns - now) <= 0)
			return XTC_E_TIMEDOUT;
	}
	if ((rc = __xtc_fiber_wait_fd(fd, interest, to)) != XTC_E_STATE)
		return rc;
#if !defined(_WIN32)
	{
		struct pollfd p;
		int ms = to < 0 ? -1 :
		    to / 1000000 >= 0x7fffffff ? 0x7fffffff :
		                                 (int)((to + 999999) / 1000000);
		p.fd = fd;
		p.events = (interest & XTC_IO_READABLE) ? POLLIN : POLLOUT;
		do {
			rc = poll(&p, 1, ms); /* XTC_BLOCKING_OK: off a proc */
		} while (rc < 0 && errno == EINTR);
		if (rc < 0)
			return XTC_E_IO;
		return rc == 0 ? XTC_E_TIMEDOUT : XTC_OK;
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
