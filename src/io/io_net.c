/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/io/io_net.c
 *	Networking helpers built on top of POSIX sockets + a thin
 *	platform fallback for Windows (Winsock).  See xtc_net.h.
 *
 *	Supported families: XTC_NET_INET (IPv4), XTC_NET_INET6 (IPv6).
 *	DNS resolution uses getaddrinfo for hostname lookup.
 *	TCP listen/dial with tunable options, UDS listen/dial (Unix),
 *	and credential passing (Linux SO_PEERCRED, BSD LOCAL_PEERCRED).
 */

#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE        /* SO_REUSEPORT, SCM_CREDENTIALS */
#endif
#define _GNU_SOURCE             /* struct ucred on Linux glibc */

#include "xtc_int.h"
#include "xtc_net.h"
#include "xtc_res.h"   /* XTC_LAYER_OK: optional XTC_RES_FDS metering (xtc_res_attach_net) */
#include "preempt_int.h"   /* __xtc_mtx_*: preemption-safe raw mutex */

#include <pthread.h>

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Per-syscall I/O chunk cap.  A frame length is a size_t (up to ~4 GiB
 * from the 4-byte wire prefix), but recv(2)/send(2) take an `int`
 * length, so passing (int)(len - off) directly would sign-overflow to a
 * negative value for any single outstanding span above INT_MAX -- a
 * possible short/failed I/O or, worse, an implementation-defined length
 * handed to the kernel.  Cap each individual syscall's byte count to a
 * value that always fits a positive int; the surrounding loop makes
 * progress across as many chunks as the full frame needs.  Root-cause
 * guard shared by both recv_frame and send_frame's payload loops. */
#define XTC_NET_IO_CHUNK (1 << 30)   /* 1 GiB, comfortably < INT_MAX */

static inline int
__net_io_chunk(size_t remaining)
{
	return remaining > (size_t)XTC_NET_IO_CHUNK
	    ? XTC_NET_IO_CHUNK : (int)remaining;
}

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <afunix.h>      /* AF_UNIX / struct sockaddr_un (Windows 10+) */
#  include <io.h>
   /* Map errno-style codes to WSA. */
#  define ssize_t intptr_t
#  define close(fd)        closesocket(fd)
#  define SHUT_RDWR        SD_BOTH
#else
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <fcntl.h>
#  include <signal.h>     /* xtc_net_close: kTLS SIGPIPE bracket */
#  include <time.h>
#  include <unistd.h>
#  if defined(__FreeBSD__) || defined(__APPLE__)
#    include <sys/ucred.h> /* struct xucred: LOCAL_PEERCRED */
#  endif
#endif

#ifndef SO_REUSEPORT
#  define SO_REUSEPORT 0
#endif

/*
 * SIGPIPE: a send on a stream socket whose peer has gone raises SIGPIPE,
 * whose DEFAULT action kills the whole process -- a library must never
 * do that to its host.  Every send() here passes __NET_NOSIG (Linux,
 * FreeBSD, NetBSD, OpenBSD: MSG_NOSIGNAL), so a dead peer is EPIPE and
 * the call's ordinary failure code.  Where MSG_NOSIGNAL does not exist
 * (macOS), __net_nosigpipe sets SO_NOSIGPIPE on every stream socket
 * this file creates.  Windows has no SIGPIPE.  A descriptor the caller
 * made itself (a raw accept(2)) and passes to xtc_net_send_frame is
 * covered by MSG_NOSIGNAL, but on macOS only if the caller set
 * SO_NOSIGPIPE on it.
 */
#if defined(MSG_NOSIGNAL)
#  define __NET_NOSIG MSG_NOSIGNAL
#else
#  define __NET_NOSIG 0
#endif

static void
__net_nosigpipe(int fd)
{
#if defined(SO_NOSIGPIPE)
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
	(void)fd;
#endif
}

/* ----- nonblock / cloexec --------------------------------- */

#if defined(_WIN32)
/* Initialize Winsock on first call.  Idempotent. */
static void
__win_wsa_init(void)
{
	static _Atomic int done = 0;
	int expect = 0;
	if (atomic_compare_exchange_strong(&done, &expect, 1)) {
		WSADATA wsa;
		(void)WSAStartup(MAKEWORD(2, 2), &wsa);
		/* No WSACleanup paired -- process-wide one-shot. */
	}
}
#  define WSA_INIT_ONCE() __win_wsa_init()
#else
#  define WSA_INIT_ONCE() ((void)0)
#endif

/*
 * ----- handle inheritance: the Windows FD_CLOEXEC -----
 *
 * A Windows socket handle made by socket(2) is INHERITABLE, so any
 * CreateProcess with bInheritHandles TRUE hands the child every socket
 * this process holds.  A listening socket so captured stays alive for
 * the child's whole lifetime: the server that exits cannot rebind its
 * port, and a client's connect is completed by the kernel and then hangs
 * with nobody to accept it.  POSIX never had this because
 * xtc_net_setnonblock sets FD_CLOEXEC, so the two sides differed
 * (davros, whose update check runs curl.exe, hit the hang).
 *
 * __net_socket is the only place this file creates a socket.  On Windows
 * it is WSASocketW with WSA_FLAG_NO_HANDLE_INHERIT, which clears
 * inheritance as part of the creating call, leaving no window in which a
 * concurrent CreateProcess on another thread could capture the handle --
 * the window a socket() followed by SetHandleInformation would have.
 * WSA_FLAG_OVERLAPPED is what plain socket() implies, and the IOCP
 * backend's AFD poll needs it, so passing it keeps every socket here
 * registrable.
 *
 * accept(2) takes no flags and returns a fresh inheritable handle
 * (inheritance belongs to the handle, not to the listener's options), so
 * an accepted socket needs __net_noinherit and does carry that small
 * race.  AcceptEx would close it, but it fills a socket the caller
 * created and belongs to a different I/O model than this file's.
 */
#if defined(_WIN32)
static int
__net_socket(int af, int type, int proto)
{
	SOCKET s;

	s = WSASocketW(af, type, proto, NULL, 0,
	    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	return s == INVALID_SOCKET ? -1 : (int)s;
}

static void
__net_noinherit(int fd)
{
	(void)SetHandleInformation((HANDLE)(uintptr_t)fd,
	    HANDLE_FLAG_INHERIT, 0);
}
#else
#  define __net_socket(af, type, proto)  socket((af), (type), (proto))
#  define __net_noinherit(fd)            ((void)(fd))
#endif

int
xtc_net_setnonblock(int fd)
{
	WSA_INIT_ONCE();
#if defined(_WIN32)
	u_long mode = 1;
	if (ioctlsocket(fd, FIONBIO, &mode) != 0) return XTC_E_INTERNAL;
	return XTC_OK;
#else
	int fl = fcntl(fd, F_GETFL);
	if (fl < 0) return XTC_E_INTERNAL;
	if (fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return XTC_E_INTERNAL;
	fl = fcntl(fd, F_GETFD);
	if (fl < 0) return XTC_E_INTERNAL;
	if (fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0) return XTC_E_INTERNAL;
	return XTC_OK;
#endif
}

/* ----- XTC_RES_FDS metering (xtc_res_attach_net, see xtc_res.h) -----
 *
 * OFF unless an accountant is attached: then every fd one of the
 * creating calls below hands out is charged one XTC_RES_FDS unit
 * BEFORE the socket exists (a refused dial sends nothing), and
 * xtc_net_close gives it back.  __net_fd_res[fd] remembers WHICH
 * accountant an fd was charged to, so closing a descriptor xtc_net did
 * not create (a raw accept(2)'d fd) releases nothing, and a detach or
 * re-attach does not unbalance the fds already out. */
static _Atomic(xtc_res_t *) __net_res;
static pthread_mutex_t __net_fd_lock = PTHREAD_MUTEX_INITIALIZER;
/* Direct-indexed by fd -- dense and RLIMIT_NOFILE-bounded on
 * POSIX; a Windows SOCKET is a handle value, still small in practice.
 * Switch to a hash if a sparse-handle platform makes this large. */
static xtc_res_t   **__net_fd_res;      /* indexed by fd; NULL = uncharged */
static size_t        __net_fd_cap;

int
xtc_res_attach_net(xtc_res_t *r)
{
	atomic_store_explicit(&__net_res, r, memory_order_release);
	return XTC_OK;
}

/* Charge one fd to the attached accountant (if any); *out gets it. */
static int
__net_charge(xtc_res_t **out)
{
	xtc_res_t *r = atomic_load_explicit(&__net_res, memory_order_acquire);
	*out = r;
	return r == NULL ? XTC_OK : xtc_res_acquire(r, XTC_RES_FDS, 1);
}

/* Finish a creating call: on failure refund the charge; on success
 * record fd -> accountant so xtc_net_close can refund it later. */
static int
__net_settle(xtc_res_t *r, int rc, const int *out_fd)
{
	xtc_res_t *stale = NULL;
	size_t fd, ncap;
	void *nt;

	if (r == NULL) return rc;
	if (rc != XTC_OK) {
		xtc_res_release(r, XTC_RES_FDS, 1);
		return rc;
	}
	fd = (size_t)*out_fd;
	(void)__xtc_mtx_lock(&__net_fd_lock);
	if (fd >= __net_fd_cap) {
		ncap = __net_fd_cap == 0 ? 64 : __net_fd_cap;
		while (ncap <= fd) ncap *= 2;
		if (__os_realloc(__net_fd_res, ncap * sizeof *__net_fd_res,
		    &nt) != XTC_OK) {
			/* Cannot record it, so could never refund it: give the
			 * fd back rather than let the cap drift. */
			(void)__xtc_mtx_unlock(&__net_fd_lock);
			(void)close((int)fd);
			xtc_res_release(r, XTC_RES_FDS, 1);
			return XTC_E_NOMEM;
		}
		__net_fd_res = nt;
		memset(__net_fd_res + __net_fd_cap, 0,
		    (ncap - __net_fd_cap) * sizeof *__net_fd_res);
		__net_fd_cap = ncap;
	}
	/* A live entry here means the fd was closed behind xtc_net's back
	 * (raw close(2)) and the kernel reused the number: refund that
	 * stale charge now rather than leak it. */
	stale = __net_fd_res[fd];
	__net_fd_res[fd] = r;
	(void)__xtc_mtx_unlock(&__net_fd_lock);
	if (stale != NULL)
		xtc_res_release(stale, XTC_RES_FDS, 1);
	return XTC_OK;
}

/*
 * kTLS close.  close(2) of a socket carrying the kernel TLS ULP flushes
 * any record still queued with the flags of the send that queued it --
 * no MSG_NOSIGNAL for OpenSSL's socket BIO -- so when the peer has gone
 * the CLOSING thread gets SIGPIPE (Linux 6.12, reproduced: exit 141 in
 * test_tls_ktls no_sigpipe).  xtc_net_close holds SIGPIPE off for the
 * close of such a socket and consumes the one it raised.  Off unless a
 * connection ever called xtc_tls_enable_ktls (__xtc_net_ktls_seen), so
 * a process without kTLS pays nothing; with it, one getsockopt(TCP_ULP)
 * per close.
 */
static _Atomic int __net_ktls_seen;

/* PUBLIC: void __xtc_net_ktls_seen __P((void)); */
void
__xtc_net_ktls_seen(void)
{
	atomic_store_explicit(&__net_ktls_seen, 1, memory_order_relaxed);
}

static void
__net_close_raw(int fd)
{
#if defined(TCP_ULP) && !defined(_WIN32)
	sigset_t pipe, old, pend;
	struct timespec zero = { 0, 0 };
	char ulp[16];
	socklen_t ul = sizeof ulp;

	if (atomic_load_explicit(&__net_ktls_seen, memory_order_relaxed) &&
	    getsockopt(fd, IPPROTO_TCP, TCP_ULP, ulp, &ul) == 0 && ul >= 3 &&
	    memcmp(ulp, "tls", 3) == 0) {
		__xtc_unsafe_enter();    /* the mask is this OS thread's */
		(void)sigemptyset(&pipe);
		(void)sigaddset(&pipe, SIGPIPE);
		(void)pthread_sigmask(SIG_BLOCK, &pipe, &old);
		(void)close(fd);
		if (sigismember(&old, SIGPIPE) == 0 &&
		    sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1)
			(void)sigtimedwait(&pipe, NULL, &zero);
		(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
		__xtc_unsafe_leave();
		return;
	}
#endif
	(void)close(fd);
}

void
xtc_net_close(int fd)
{
	xtc_res_t *r = NULL;
	if (fd < 0) return;
	/* Forget the charge BEFORE close: once closed, the number may be
	 * handed to another thread's new socket and recorded afresh. */
	(void)__xtc_mtx_lock(&__net_fd_lock);
	if ((size_t)fd < __net_fd_cap) {
		r = __net_fd_res[fd];
		__net_fd_res[fd] = NULL;
	}
	(void)__xtc_mtx_unlock(&__net_fd_lock);
	if (r != NULL)
		xtc_res_release(r, XTC_RES_FDS, 1);
	__net_close_raw(fd);
}

/*
 * PUBLIC: int __xtc_net_close_charged __P((int));
 *
 * The proc recovery registry's close: when xtc_net charged fd to an
 * accountant, close it as xtc_net_close does (refund the XTC_RES_FDS
 * unit, kTLS bracket, closesocket on Windows) and return 1.  Otherwise
 * return 0 and leave fd open for the caller's own close.
 */
int
__xtc_net_close_charged(int fd)
{
	int charged = 0;

	if (fd < 0)
		return 0;
	(void)__xtc_mtx_lock(&__net_fd_lock);
	charged = (size_t)fd < __net_fd_cap && __net_fd_res[fd] != NULL;
	(void)__xtc_mtx_unlock(&__net_fd_lock);
	if (charged)
		xtc_net_close(fd);
	return charged;
}

/* ----- TCP knobs ----------------------------------------- */

int
xtc_net_apply_tcp_opts(int fd, const xtc_tcp_opts_t *uopts)
{
	xtc_tcp_opts_t full;
	const xtc_tcp_opts_t *opts = &full;
	int v, rc;
	if (uopts == NULL) return XTC_OK;
	/* Fields past the caller's .size are 0: that knob is left alone. */
	if ((rc = __xtc_sized_in(&full, NULL, sizeof full, uopts, 0)) != XTC_OK)
		return rc;

#if !defined(_WIN32)
	if (opts->nodelay) {
		v = 1;
		(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
		    (const char *)&v, sizeof v);
	}
	if (opts->reuseaddr) {
		v = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
		    (const char *)&v, sizeof v);
	}
#  if SO_REUSEPORT
	if (opts->reuseport) {
		v = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT,
		    (const char *)&v, sizeof v);
	}
#  endif
	if (opts->keepalive) {
		v = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE,
		    (const char *)&v, sizeof v);
#    ifdef TCP_KEEPIDLE
		if (opts->keepidle_s > 0) {
			v = opts->keepidle_s;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,
			    &v, sizeof v);
		}
#    endif
#    ifdef TCP_KEEPINTVL
		if (opts->keepintvl_s > 0) {
			v = opts->keepintvl_s;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL,
			    &v, sizeof v);
		}
#    endif
#    ifdef TCP_KEEPCNT
		if (opts->keepcnt > 0) {
			v = opts->keepcnt;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,
			    &v, sizeof v);
		}
#    endif
	}
#    ifdef TCP_USER_TIMEOUT
	if (opts->user_timeout_ms > 0) {
		v = opts->user_timeout_ms;
		(void)setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT,
		    &v, sizeof v);
	}
#    endif
#else
	/* Windows: BSD-style with CHAR* casts; SO_REUSEPORT not portable. */
	if (opts->nodelay) {
		v = 1;
		(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
		    (const char *)&v, sizeof v);
	}
	if (opts->reuseaddr) {
		v = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
		    (const char *)&v, sizeof v);
	}
	if (opts->keepalive) {
		v = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE,
		    (const char *)&v, sizeof v);
	}
#endif
	return XTC_OK;
}

/* ----- TCP listen / dial ---------------------------------- */

/* Resolve hostname/port to sockaddr using getaddrinfo.
 * Returns the first matching address for the requested family.
 * For listen, host=NULL binds to all interfaces. */
static int
__resolve_addr(xtc_net_family_t fam, const char *host, int port,
               struct sockaddr_storage *out, socklen_t *outlen)
{
	struct addrinfo hints, *res, *rp;
	char portbuf[8];
	int rc;

	memset(&hints, 0, sizeof hints);
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;  /* for listen with NULL host */

	if (fam == XTC_NET_INET)
		hints.ai_family = AF_INET;
	else if (fam == XTC_NET_INET6)
		hints.ai_family = AF_INET6;
	else
		return XTC_E_INVAL;

	snprintf(portbuf, sizeof portbuf, "%d", port);
	rc = getaddrinfo(host, portbuf, &hints, &res);
	if (rc != 0 || res == NULL)
		return XTC_E_INVAL;

	/* Use first result that matches. */
	for (rp = res; rp != NULL; rp = rp->ai_next) {
		if ((fam == XTC_NET_INET && rp->ai_family == AF_INET) ||
		    (fam == XTC_NET_INET6 && rp->ai_family == AF_INET6)) {
			memcpy(out, rp->ai_addr, rp->ai_addrlen);
			*outlen = (socklen_t)rp->ai_addrlen;
			freeaddrinfo(res);
			return XTC_OK;
		}
	}
	freeaddrinfo(res);
	return XTC_E_INVAL;
}

/*
 * Default listen backlog.  It was a hard-coded 128 (64 for UNIX sockets)
 * with no way to change it: 20k clients connecting to an
 * xtc_net_listen server overflowed the accept queue (TcpExtListenOverflows
 * rising) and 5926 of them had not completed one echo after 10 s.  Ask
 * for SOMAXCONN, or 4096 where the header's SOMAXCONN is smaller; the
 * kernel clamps the request to its own limit (net.core.somaxconn on
 * Linux, kern.ipc.somaxconn on the BSDs), so this means "as deep as the
 * host allows".
 */
#if defined(SOMAXCONN) && SOMAXCONN > 4096
#define XTC_NET_BACKLOG_DEFAULT SOMAXCONN
#else
#define XTC_NET_BACKLOG_DEFAULT 4096
#endif

static int
__net_listen_raw(xtc_net_family_t fam, const char *host, int port,
               const xtc_tcp_opts_t *opts, int backlog, int *out_fd)
{
	int fd, rc, v;
	struct sockaddr_storage sa;
	socklen_t salen;
	int af;

	WSA_INIT_ONCE();
	/* Port 0 asks the kernel for a free port, as bind(2) does; the
	 * caller reads it back with getsockname(2). */
	if (out_fd == NULL || port < 0 || port > 65535 || backlog < 0 ||
	    (opts != NULL && opts->size < sizeof(size_t)))
		return XTC_E_INVAL;
	if (backlog == 0)
		backlog = XTC_NET_BACKLOG_DEFAULT;
	if (fam != XTC_NET_INET && fam != XTC_NET_INET6)
		return XTC_E_INVAL;

	af = (fam == XTC_NET_INET6) ? AF_INET6 : AF_INET;
	fd = __net_socket(af, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	__net_nosigpipe(fd);

	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	(void)xtc_net_apply_tcp_opts(fd, opts);

	/* For IPv6 sockets, set IPV6_V6ONLY to avoid dual-stack issues.
	 * Cast to const char * for portability: Winsock requires a char *
	 * argument, BSD/Linux accept void *. */
	if (fam == XTC_NET_INET6) {
		v = 1;
		(void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY,
		    (const char *)&v, sizeof v);
	}

	if ((rc = __resolve_addr(fam, host, port, &sa, &salen)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	if (bind(fd, (struct sockaddr *)&sa, salen) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	if (listen(fd, backlog) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	*out_fd = fd;
	return XTC_OK;
}

static int
__net_dial_raw(xtc_net_family_t fam, const char *host, int port,
             const xtc_tcp_opts_t *opts, int *out_fd)
{
	int fd, rc;
	struct sockaddr_storage sa;
	socklen_t salen;
	int af;

	WSA_INIT_ONCE();
	if (out_fd == NULL || host == NULL || port <= 0 || port > 65535 ||
	    (opts != NULL && opts->size < sizeof(size_t)))
		return XTC_E_INVAL;
	if (fam != XTC_NET_INET && fam != XTC_NET_INET6)
		return XTC_E_INVAL;

	if ((rc = __resolve_addr(fam, host, port, &sa, &salen)) != XTC_OK)
		return rc;

	af = (fam == XTC_NET_INET6) ? AF_INET6 : AF_INET;
	fd = __net_socket(af, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	__net_nosigpipe(fd);
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	(void)xtc_net_apply_tcp_opts(fd, opts);

	if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
#if defined(_WIN32)
		int we = WSAGetLastError();
		if (we != WSAEWOULDBLOCK && we != WSAEINPROGRESS) {
			(void)close(fd); return XTC_E_INTERNAL;
		}
#else
		if (errno != EINPROGRESS && errno != EAGAIN) {
			(void)close(fd); return XTC_E_INTERNAL;
		}
#endif
	}
	*out_fd = fd;
	return XTC_OK;
}

/* ----- Unix domain sockets ------------------------------- */

#if !defined(_WIN32)
static int
__net_unix_listen_raw(const char *path, int *out_fd)
{
	int fd, rc;
	struct sockaddr_un sa;
	if (out_fd == NULL || path == NULL) return XTC_E_INVAL;
	if (strlen(path) >= sizeof sa.sun_path) return XTC_E_INVAL;

	fd = __net_socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	__net_nosigpipe(fd);
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
	(void)unlink(path);
	if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	if (listen(fd, XTC_NET_BACKLOG_DEFAULT) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	*out_fd = fd;
	return XTC_OK;
}

static int
__net_unix_dial_raw(const char *path, int *out_fd)
{
	int fd, rc;
	struct sockaddr_un sa;
	if (out_fd == NULL || path == NULL) return XTC_E_INVAL;
	if (strlen(path) >= sizeof sa.sun_path) return XTC_E_INVAL;
	fd = __net_socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	__net_nosigpipe(fd);
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
		if (errno != EINPROGRESS && errno != EAGAIN) {
			(void)close(fd); return XTC_E_INTERNAL;
		}
	}
	*out_fd = fd;
	return XTC_OK;
}

/*
 * Credential passing.  send_creds is a plain send: the receiver asks the
 * kernel who holds the other end of the connection (SO_PEERCRED on
 * Linux, LOCAL_PEERCRED on FreeBSD and macOS), which names the process
 * that connected, as of the connect.
 */

int
xtc_net_unix_send_creds(int fd, const void *buf, size_t buflen)
{
	ssize_t n = send(fd, buf, buflen, __NET_NOSIG);
	if (n < 0) return XTC_E_INTERNAL;
	if ((size_t)n != buflen) return XTC_E_AGAIN;
	return XTC_OK;
}

/*
 * __net_peer_creds --
 *	The uid and gid of fd's UNIX peer into *out_uid and *out_gid (each
 *	may be NULL), or an error with both left alone: XTC_E_INTERNAL when
 *	the kernel refuses or fd has no UNIX peer it can name (a UDP or TCP
 *	socket, an unconnected one), XTC_E_NOSYS where the platform has no
 *	way to ask.
 */
static int
__net_peer_creds(int fd, uint32_t *out_uid, uint32_t *out_gid)
{
#if defined(__linux__) && defined(SO_PEERCRED)
	struct ucred uc;
	socklen_t ulen = sizeof uc;

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) != 0)
		return XTC_E_INTERNAL;
	/* Linux answers for any socket; one with no UNIX peer reads as -1. */
	if (ulen != sizeof uc || uc.uid == (uid_t)-1)
		return XTC_E_INTERNAL;
	if (out_uid) *out_uid = (uint32_t)uc.uid;
	if (out_gid) *out_gid = (uint32_t)uc.gid;
	return XTC_OK;
#elif defined(LOCAL_PEERCRED) && (defined(__FreeBSD__) || defined(__APPLE__))
	struct xucred uc;
	socklen_t ulen = sizeof uc;

	if (getsockopt(fd, 0, LOCAL_PEERCRED, &uc, &ulen) != 0)
		return XTC_E_INTERNAL;
	/*
	 * Level 0 is also IPPROTO_IP, and on an IP socket the same option
	 * number reads IP_OPTIONS: zero bytes and success.
	 */
	if (ulen != sizeof uc || uc.cr_version != XUCRED_VERSION)
		return XTC_E_INTERNAL;
	if (out_uid) *out_uid = (uint32_t)uc.cr_uid;
	if (out_gid) *out_gid = (uint32_t)uc.cr_groups[0];
	return XTC_OK;
#else
	(void)fd; (void)out_uid; (void)out_gid;
	return XTC_E_NOSYS;
#endif
}

int
xtc_net_unix_recv_creds(int fd, void *buf, size_t buflen,
                        uint32_t *out_uid, uint32_t *out_gid,
                        size_t *out_n)
{
	ssize_t n;
	if (out_n == NULL) return XTC_E_INVAL;
	/* Never 0 on a failure: 0 is root, and a caller may test for it. */
	if (out_uid) *out_uid = UINT32_MAX;
	if (out_gid) *out_gid = UINT32_MAX;
	n = recv(fd, buf, buflen, 0);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) return XTC_E_AGAIN;
		return XTC_E_INTERNAL;
	}
	*out_n = (size_t)n;
	return __net_peer_creds(fd, out_uid, out_gid);
}
#else /* _WIN32 -- AF_UNIX is supported on Windows 10 (build 17063+) */
/*
 * Windows AF_UNIX (\Device\Afd-backed) sockets.  Listen/dial mirror
 * the POSIX path with three differences:
 *   - the socket path is a filesystem path that bind(2) refuses to
 *     reuse, so we DeleteFileA it first (the POSIX unlink analogue);
 *   - WSA must be initialised (WSA_INIT_ONCE);
 *   - Windows AF_UNIX carries NO peer credentials (there is no
 *     SO_PEERCRED/LOCAL_PEERCRED analogue), so recv_creds returns the
 *     received bytes and XTC_E_NOSYS.
 *
 * COMPILED-NOT-RUNTIME-VERIFIED: cross-compiles with mingw-w64 against
 * <afunix.h>; not yet exercised on a Windows host.
 */
static int
__net_unix_listen_raw(const char *path, int *out_fd)
{
	int fd, rc;
	struct sockaddr_un sa;
	WSA_INIT_ONCE();
	if (out_fd == NULL || path == NULL) return XTC_E_INVAL;
	if (strlen(path) >= sizeof sa.sun_path) return XTC_E_INVAL;

	fd = __net_socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
	(void)DeleteFileA(path);            /* bind refuses to reuse a path */
	if (bind(fd, (struct sockaddr *)&sa, (int)sizeof sa) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	if (listen(fd, XTC_NET_BACKLOG_DEFAULT) != 0) {
		(void)close(fd); return XTC_E_INTERNAL;
	}
	*out_fd = fd;
	return XTC_OK;
}

static int
__net_unix_dial_raw(const char *path, int *out_fd)
{
	int fd, rc;
	struct sockaddr_un sa;
	WSA_INIT_ONCE();
	if (out_fd == NULL || path == NULL) return XTC_E_INVAL;
	if (strlen(path) >= sizeof sa.sun_path) return XTC_E_INVAL;
	fd = __net_socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
	if (connect(fd, (struct sockaddr *)&sa, (int)sizeof sa) != 0) {
		int we = WSAGetLastError();
		if (we != WSAEWOULDBLOCK && we != WSAEINPROGRESS) {
			(void)close(fd); return XTC_E_INTERNAL;
		}
	}
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_net_unix_send_creds(int fd, const void *buf, size_t buflen)
{
	/* Windows AF_UNIX has no ancillary credential channel; this is a
	 * plain send, identical to the POSIX byte path. */
	int n = send((SOCKET)fd, (const char *)buf, (int)buflen, 0);
	if (n < 0) return XTC_E_INTERNAL;
	if ((size_t)n != buflen) return XTC_E_AGAIN;
	return XTC_OK;
}

int
xtc_net_unix_recv_creds(int fd, void *buf, size_t buflen,
                        uint32_t *out_uid, uint32_t *out_gid,
                        size_t *out_n)
{
	int n;
	if (out_n == NULL) return XTC_E_INVAL;
	/* Never 0 on a failure: 0 is root, and a caller may test for it. */
	if (out_uid) *out_uid = UINT32_MAX;
	if (out_gid) *out_gid = UINT32_MAX;
	n = recv((SOCKET)fd, (char *)buf, (int)buflen, 0);
	if (n < 0) {
		int we = WSAGetLastError();
		if (we == WSAEWOULDBLOCK) return XTC_E_AGAIN;
		return XTC_E_INTERNAL;
	}
	*out_n = (size_t)n;
	/* No peer-credential mechanism on Windows AF_UNIX. */
	return XTC_E_NOSYS;
}
#endif

/* ---- UDP -------------------------------------------------------- */

static int
__net_udp_socket_raw(xtc_net_family_t fam, const char *host, int port,
                   int *out_fd)
{
	int fd, rc;
	int af;
	WSA_INIT_ONCE();
	if (out_fd == NULL) return XTC_E_INVAL;

	switch (fam) {
	case XTC_NET_INET:  af = AF_INET;  break;
	case XTC_NET_INET6: af = AF_INET6; break;
	default:            return XTC_E_NOSYS;
	}
	fd = __net_socket(af, SOCK_DGRAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	if (host != NULL || port != 0) {
		struct sockaddr_storage ss;
		socklen_t slen = 0;
		memset(&ss, 0, sizeof ss);
		if (af == AF_INET) {
			struct sockaddr_in *sa = (struct sockaddr_in *)&ss;
			sa->sin_family = AF_INET;
			sa->sin_port = htons((uint16_t)port);
			if (host == NULL || host[0] == '\0' ||
			    strcmp(host, "0.0.0.0") == 0)
				sa->sin_addr.s_addr = htonl(INADDR_ANY);
			else if (inet_pton(AF_INET, host, &sa->sin_addr) != 1) {
				(void)close(fd); return XTC_E_INVAL;
			}
			slen = sizeof *sa;
		} else {
			struct sockaddr_in6 *sa = (struct sockaddr_in6 *)&ss;
			sa->sin6_family = AF_INET6;
			sa->sin6_port = htons((uint16_t)port);
			if (host == NULL || host[0] == '\0' ||
			    strcmp(host, "::") == 0)
				sa->sin6_addr = in6addr_any;
			else if (inet_pton(AF_INET6, host, &sa->sin6_addr) != 1) {
				(void)close(fd); return XTC_E_INVAL;
			}
			slen = sizeof *sa;
		}
		if (bind(fd, (struct sockaddr *)&ss, slen) != 0) {
			(void)close(fd); return XTC_E_INTERNAL;
		}
	}
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_net_udp_sendto(int fd, const void *buf, size_t len,
                   const char *host, int port)
{
	struct addrinfo hints, *res = NULL;
	char portbuf[16];
	int rc;
	ssize_t n;
	/* fd came from a creating call, so Winsock is up by the time a
	 * caller can reach this; the macro is here for symmetry so the
	 * lookup below never depends on that (report 29.2). */
	WSA_INIT_ONCE();
	if (buf == NULL || host == NULL) return XTC_E_INVAL;
	memset(&hints, 0, sizeof hints);
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_family   = AF_UNSPEC;
	snprintf(portbuf, sizeof portbuf, "%d", port);
	rc = getaddrinfo(host, portbuf, &hints, &res);
	if (rc != 0 || res == NULL) return XTC_E_INVAL;
	n = sendto(fd, buf, (int)len, __NET_NOSIG, res->ai_addr,
	    (int)res->ai_addrlen);
	freeaddrinfo(res);
	if (n < 0) {
#if defined(_WIN32)
		int we = WSAGetLastError();
		if (we == WSAEWOULDBLOCK) return XTC_E_AGAIN;
#else
		if (errno == EAGAIN || errno == EWOULDBLOCK) return XTC_E_AGAIN;
#endif
		return XTC_E_INTERNAL;
	}
	return ((size_t)n == len) ? XTC_OK : XTC_E_AGAIN;
}

int
xtc_net_udp_recvfrom(int fd, void *buf, size_t buflen,
                     char *out_host, size_t out_host_size,
                     int *out_port, size_t *out_n)
{
	struct sockaddr_storage ss;
	socklen_t slen = sizeof ss;
	ssize_t n;
	if (buf == NULL || out_n == NULL) return XTC_E_INVAL;
	n = recvfrom(fd, buf, (int)buflen, 0, (struct sockaddr *)&ss, &slen);
	if (n < 0) {
#if defined(_WIN32)
		int we = WSAGetLastError();
		if (we == WSAEWOULDBLOCK) return XTC_E_AGAIN;
#else
		if (errno == EAGAIN || errno == EWOULDBLOCK) return XTC_E_AGAIN;
#endif
		return XTC_E_INTERNAL;
	}
	*out_n = (size_t)n;
	if (out_host != NULL && out_host_size > 0) {
		out_host[0] = '\0';
		if (ss.ss_family == AF_INET) {
			struct sockaddr_in *sa = (struct sockaddr_in *)&ss;
			(void)inet_ntop(AF_INET, &sa->sin_addr, out_host,
			    (socklen_t)out_host_size);
			if (out_port) *out_port = ntohs(sa->sin_port);
		} else if (ss.ss_family == AF_INET6) {
			struct sockaddr_in6 *sa = (struct sockaddr_in6 *)&ss;
			(void)inet_ntop(AF_INET6, &sa->sin6_addr, out_host,
			    (socklen_t)out_host_size);
			if (out_port) *out_port = ntohs(sa->sin6_port);
		}
	}
	return XTC_OK;
}

/* ---- metered public creators (see XTC_RES_FDS metering above) ---- */

int
xtc_net_listen(xtc_net_family_t fam, const char *host, int port,
               const xtc_tcp_opts_t *opts, int *out_fd)
{
	return xtc_net_listen_backlog(fam, host, port, opts, 0, out_fd);
}

/*
 * PUBLIC: int xtc_net_listen_backlog __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int, int *));
 *
 * xtc_net_listen with an explicit accept-queue depth.  backlog 0 is the
 * default (see XTC_NET_BACKLOG_DEFAULT); a negative backlog is
 * XTC_E_INVAL.  The kernel clamps the value to its own limit.
 */
int
xtc_net_listen_backlog(xtc_net_family_t fam, const char *host, int port,
                       const xtc_tcp_opts_t *opts, int backlog, int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	if (backlog < 0) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r,
	    __net_listen_raw(fam, host, port, opts, backlog, out_fd), out_fd);
}

/* Raw accept: one non-blocking, CLOEXEC connection off listen_fd. */
static int
__net_accept_raw(int listen_fd, int *out_fd)
{
	int fd;
#if defined(_WIN32)
	SOCKET s = accept((SOCKET)listen_fd, NULL, NULL);
	if (s == INVALID_SOCKET) {
		int e = WSAGetLastError();
		return (e == WSAEWOULDBLOCK) ? XTC_E_AGAIN : XTC_E_IO;
	}
	fd = (int)s;
#else
	do {
		fd = accept(listen_fd, NULL, NULL);
	} while (fd < 0 && errno == EINTR);
	if (fd < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK ||
		    errno == ECONNABORTED)
			return XTC_E_AGAIN;
		if (errno == EBADF || errno == ENOTSOCK || errno == EINVAL)
			return XTC_E_INVAL;
		if (errno == EMFILE || errno == ENFILE)
			return XTC_E_RESOURCE;
		if (errno == ENOMEM || errno == ENOBUFS)
			return XTC_E_NOMEM;
		return XTC_E_IO;
	}
#endif
	if (xtc_net_setnonblock(fd) != XTC_OK) {
#if defined(_WIN32)
		(void)closesocket((SOCKET)fd);
#else
		(void)close(fd);
#endif
		return XTC_E_INTERNAL;
	}
	/* accept(2) hands back an inheritable handle on Windows whatever the
	 * listener's flags; clear it here (see __net_noinherit). */
	__net_noinherit(fd);
	__net_nosigpipe(fd);
	*out_fd = fd;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_net_accept __P((int, int *));
 *
 * Accept one pending connection on a listening socket, as a non-blocking,
 * CLOEXEC fd.  XTC_E_AGAIN when none is pending (park on XTC_IO_READABLE
 * of listen_fd and retry).  The new fd is charged against XTC_RES_FDS
 * when xtc_res_attach_net is in effect, BEFORE the accept -- so at the cap
 * the connection stays queued in the kernel backlog (XTC_E_RESOURCE)
 * instead of being accepted and dropped -- and refunded by xtc_net_close.
 * Before 1.51 there was no accept here, so inbound connections, the main
 * source of fd growth in a server, could not be metered at all.
 */
int
xtc_net_accept(int listen_fd, int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	*out_fd = -1;
	if (listen_fd < 0) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r, __net_accept_raw(listen_fd, out_fd), out_fd);
}

int
xtc_net_dial(xtc_net_family_t fam, const char *host, int port,
             const xtc_tcp_opts_t *opts, int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r,
	    __net_dial_raw(fam, host, port, opts, out_fd), out_fd);
}

int
xtc_net_unix_listen(const char *path, int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r, __net_unix_listen_raw(path, out_fd), out_fd);
}

int
xtc_net_unix_dial(const char *path, int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r, __net_unix_dial_raw(path, out_fd), out_fd);
}

int
xtc_net_udp_socket(xtc_net_family_t fam, const char *host, int port,
                   int *out_fd)
{
	xtc_res_t *r;
	int rc;
	if (out_fd == NULL) return XTC_E_INVAL;
	if ((rc = __net_charge(&r)) != XTC_OK) return rc;
	return __net_settle(r,
	    __net_udp_socket_raw(fam, host, port, out_fd), out_fd);
}

/* ---- DNS -------------------------------------------------------- */

int
xtc_dns_resolve(const char *hostname, int port,
                xtc_net_family_t fam,
                char *out_addr, size_t out_addr_size)
{
	struct addrinfo hints, *res = NULL;
	char portbuf[16];
	int rc;
	int af;
	/* The one public entry here that takes no fd, so it can be a
	 * process's FIRST network call.  Without this, Windows answered the
	 * getaddrinfo below with WSANOTINITIALISED, which arrived as
	 * XTC_E_INVAL -- the same code as an unknown name (report 29.2:
	 * davros resolves --host before it binds, so its check fell back to
	 * judging the text). */
	WSA_INIT_ONCE();
	if (hostname == NULL || out_addr == NULL || out_addr_size == 0)
		return XTC_E_INVAL;
	switch (fam) {
	case XTC_NET_INET:  af = AF_INET;  break;
	case XTC_NET_INET6: af = AF_INET6; break;
	default:            af = AF_UNSPEC; break;
	}
	memset(&hints, 0, sizeof hints);
	hints.ai_family   = af;
	hints.ai_socktype = SOCK_STREAM;
	snprintf(portbuf, sizeof portbuf, "%d", port);
	rc = getaddrinfo(hostname, portbuf, &hints, &res);
	if (rc != 0 || res == NULL) return XTC_E_INVAL;
	out_addr[0] = '\0';
	/* getaddrinfo's ai_addr points at a sockaddr of ai_family, which
	 * libc allocated for that type: the cast is aligned. */
	if (res->ai_family == AF_INET) {
		struct sockaddr_in *sa =
		    (struct sockaddr_in *)(void *)res->ai_addr;
		(void)inet_ntop(AF_INET, &sa->sin_addr, out_addr,
		    (socklen_t)out_addr_size);
	} else if (res->ai_family == AF_INET6) {
		struct sockaddr_in6 *sa =
		    (struct sockaddr_in6 *)(void *)res->ai_addr;
		(void)inet_ntop(AF_INET6, &sa->sin6_addr, out_addr,
		    (socklen_t)out_addr_size);
	}
	freeaddrinfo(res);
	return XTC_OK;
}

/* ---- length-framed transport (R2) -------------------------------
 *
 * A 4-byte big-endian length prefix + payload, loop-aware: on a
 * non-blocking fd these yield the calling fiber (via xtc_proc_wait_fd)
 * instead of blocking the loop, so several connections share one loop
 * cleanly.  recv_frame caps the claimed length so a peer cannot force
 * an unbounded allocation.  Three consumers (the PG satellite bridge,
 * kaka, sqlxtc) previously hand-rolled this.
 *
 * Layering note: these live in the net module for API discoverability
 * but call up into the proc layer for the cooperative wait.  Off a
 * loop they fall back to poll(2) (POSIX).
 */
#include "xtc_proc.h"   /* XTC_LAYER_OK: cooperative-wait frame helpers; poll(2) off-loop (see Layering note above) */
#include "proc_int.h"   /* XTC_LAYER_OK: __xtc_fiber_wait_fd, any fiber's fd wait */
#include "xtc_io.h"
#include "os_time.h"
#if !defined(_WIN32)
#include <poll.h>
#endif

static int
__net_wait_fd(int fd, uint32_t interest, int64_t deadline_ns)
{
	int64_t to = -1;
	int r;
	if (deadline_ns >= 0) {
		int64_t now = 0;
		(void)__os_clock_mono(&now);
		to = deadline_ns - now;
		if (to < 0) return -1;          /* timed out */
	}
	/* On a fiber, park it (mail-blind for a proc: the caller's queued
	 * messages are its own, and a mail wake here would retry the
	 * transfer without yielding); off one, poll(2). */
	r = __xtc_fiber_wait_fd(fd, interest, to);
	if (r != __XTC_NOT_FIBER)
		return r == XTC_OK ? 0 : -1;
#if !defined(_WIN32)
	{
		struct pollfd p;
		int ms = (to < 0) ? -1 : (int)(to / 1000000);
		int r;
		p.fd = fd;
		p.events = ((interest & XTC_IO_READABLE) ? POLLIN : 0) |
		           ((interest & XTC_IO_WRITABLE) ? POLLOUT : 0);
		do { r = poll(&p, 1, ms); } while (r < 0 && errno == EINTR);
		return r > 0 ? 0 : -1;
	}
#else
	return -1;   /* off-loop wait on a non-blocking fd: unsupported */
#endif
}

#if !defined(_WIN32)
#include <sys/uio.h>     /* struct iovec, sendmsg */
/* Payload pieces per frame: the prefix + 63 fit one 1 KiB on-stack
 * vector (fiber stacks are small), and every POSIX IOV_MAX is >= 16
 * (_XOPEN_IOV_MAX); Linux/BSD/macOS are 1024. */
#define __NET_FRAMEV_MAX  63

/* xtc_net_send_framev, until deadline_ns (xtc_clock_mono; < 0: none).
 * With a deadline a wait that fails is XTC_E_AGAIN, as it is from
 * xtc_net_recv_frame, with part of the frame possibly sent. */
static int
__net_send_framev(int fd, const struct iovec *iov, int iovcnt,
    int64_t deadline_ns)
{
	struct iovec w[__NET_FRAMEV_MAX + 1];
	struct msghdr mh;
	uint8_t hdr[4];
	size_t len = 0, left;
	int i, n = 1, at = 0;

	if (fd < 0 || iovcnt < 0 || iovcnt > __NET_FRAMEV_MAX ||
	    (iovcnt > 0 && iov == NULL))
		return XTC_E_INVAL;
	for (i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len == 0)
			continue;
		if (iov[i].iov_base == NULL ||
		    iov[i].iov_len > 0xFFFFFFFFu - len)
			return XTC_E_INVAL;
		len += iov[i].iov_len;
		w[n++] = iov[i];
	}
	hdr[0] = (uint8_t)(len >> 24); hdr[1] = (uint8_t)(len >> 16);
	hdr[2] = (uint8_t)(len >> 8);  hdr[3] = (uint8_t)(len);
	w[0].iov_base = hdr;
	w[0].iov_len = 4;
	for (left = len + 4; left > 0; ) {
		ssize_t r;
		memset(&mh, 0, sizeof mh);
		mh.msg_iov = w + at;
		mh.msg_iovlen = (size_t)(n - at);
		r = sendmsg(fd, &mh, __NET_NOSIG);
		if (r > 0) {
			size_t done = (size_t)r;
			left -= done;
			while (done > 0) {
				if (done >= w[at].iov_len) {
					done -= w[at++].iov_len;
				} else {
					w[at].iov_base = (char *)w[at].iov_base +
					    done;
					w[at].iov_len -= done;
					done = 0;
				}
			}
			continue;
		}
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, deadline_ns) !=
			    0)
				return deadline_ns >= 0 ? XTC_E_AGAIN :
				                          XTC_E_INTERNAL;
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
}

/* PUBLIC: int xtc_net_send_framev __P((int, const struct iovec *, int)); */
/*
 * One frame whose payload is the concatenation of iov[0..iovcnt), sent
 * straight from the caller's buffers: the 4-byte prefix and the payload
 * go out in the same sendmsg(2) (one TCP segment for a small frame), a
 * short write advances a private copy of the vector, EAGAIN parks.
 */
int
xtc_net_send_framev(int fd, const struct iovec *iov, int iovcnt)
{
	return __net_send_framev(fd, iov, iovcnt, -1);
}
#endif /* !_WIN32 */

/* PUBLIC: int __xtc_net_send_frame_deadline __P((int, const void *, size_t, int64_t)); */
/*
 * xtc_net_send_frame that gives up at deadline_ns (xtc_clock_mono;
 * < 0: never) with XTC_E_AGAIN.  NB: part of the frame may have been
 * sent by then, so the stream can carry nothing more.
 */
int
__xtc_net_send_frame_deadline(int fd, const void *buf, size_t len,
    int64_t deadline_ns)
{
#if !defined(_WIN32)
	struct iovec v;
	if (fd < 0 || (len > 0 && buf == NULL) || len > 0xFFFFFFFFu)
		return XTC_E_INVAL;
	v.iov_base = (void *)(uintptr_t)buf;
	v.iov_len = len;
	return __net_send_framev(fd, &v, 1, deadline_ns);
#else
	uint8_t hdr[4];
	const uint8_t *p = (const uint8_t *)buf;
	size_t off;
	if (fd < 0 || (len > 0 && buf == NULL) || len > 0xFFFFFFFFu)
		return XTC_E_INVAL;
	hdr[0] = (uint8_t)(len >> 24); hdr[1] = (uint8_t)(len >> 16);
	hdr[2] = (uint8_t)(len >> 8);  hdr[3] = (uint8_t)(len);
	for (off = 0; off < 4; ) {
		ssize_t w = send(fd, (const char *)hdr + off, (int)(4 - off),
		    __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, deadline_ns) !=
			    0)
				return deadline_ns >= 0 ? XTC_E_AGAIN :
				                          XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && errno == EINTR) continue;
		return XTC_E_INTERNAL;
	}
	for (off = 0; off < len; ) {
		ssize_t w = send(fd, (const char *)p + off,
		    __net_io_chunk(len - off), __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, deadline_ns) !=
			    0)
				return deadline_ns >= 0 ? XTC_E_AGAIN :
				                          XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && errno == EINTR) continue;
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
#endif
}

/* PUBLIC: int xtc_net_send_frame __P((int, const void *, size_t)); */
int
xtc_net_send_frame(int fd, const void *buf, size_t len)
{
	return __xtc_net_send_frame_deadline(fd, buf, len, -1);
}

/* PUBLIC: int xtc_net_recv_frame __P((int, void **, size_t *, size_t, int64_t)); */
int
xtc_net_recv_frame(int fd, void **out, size_t *out_len, size_t max_len,
                   int64_t timeout_ns)
{
	uint8_t hdr[4];
	size_t off, len;
	uint8_t *frame;
	int64_t deadline = -1;
	if (fd < 0 || out == NULL || out_len == NULL) return XTC_E_INVAL;
	*out = NULL; *out_len = 0;
	if (timeout_ns >= 0) {
		int64_t now = 0;
		(void)__os_clock_mono(&now);
		deadline = now + timeout_ns;
	}
	for (off = 0; off < 4; ) {
		ssize_t r = recv(fd, (char *)hdr + off, (int)(4 - off), 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r == 0) return XTC_E_INVAL;        /* peer closed */
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_READABLE, deadline) != 0)
				return XTC_E_AGAIN;
			continue;
		}
		if (r < 0 && errno == EINTR) continue;
		return XTC_E_INTERNAL;
	}
	len = ((size_t)hdr[0] << 24) | ((size_t)hdr[1] << 16) |
	      ((size_t)hdr[2] << 8) | (size_t)hdr[3];
	/* OOM guard: a peer must not be able to claim an unbounded frame. */
	if (max_len > 0 && len > max_len) return XTC_E_RANGE;
	if (len == 0) return XTC_OK;               /* valid empty frame */
	if (__os_malloc(len, (void **)&frame) != XTC_OK) return XTC_E_NOMEM;
	for (off = 0; off < len; ) {
		ssize_t r = recv(fd, (char *)frame + off,
		    __net_io_chunk(len - off), 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r == 0) { __os_free(frame); return XTC_E_INVAL; }
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_READABLE, deadline) != 0) {
				__os_free(frame);
				return XTC_E_AGAIN;
			}
			continue;
		}
		if (r < 0 && errno == EINTR) continue;
		__os_free(frame);
		return XTC_E_INTERNAL;
	}
	*out = frame;
	*out_len = len;
	return XTC_OK;
}
