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
/*
 * Layering note.  These three headers belong to layers above src/io,
 * and this file uses them deliberately (the s_layer exception marker on
 * each include says so).  The net module is where a consumer looks for
 * these calls, so the API lives here, but three things it must do are
 * implemented a layer up: the cooperative wait the frame helpers and the
 * dial deadline use (off a loop they fall back to poll(2)), the blocking
 * pool the host lookup offloads to, and the notify that lookup waits on.
 * See "the host lookup" before __net_getaddrinfo, and the frame helpers
 * near the end of the file.
 */
#include "xtc_proc.h"       /* XTC_LAYER_OK: cooperative waits; poll(2) off-loop */
#include "proc_int.h"       /* XTC_LAYER_OK: __xtc_fiber_wait_fd, any fiber's fd wait */
#include "xtc_blocking.h"   /* XTC_LAYER_OK: the host lookup runs on the blocking pool */
#include "xtc_sync.h"       /* XTC_LAYER_OK: the lookup's completion notify */
#include "xtc_inject.h"
#include "sim_int.h"        /* __xtc_sim_active: the sim runs the copies */
#include "xtc_dst_inject.h" /* planted bugs 266, 267 (no-op in prod) */
#include "xtc_aio.h"      /* xtc_net_sendfile's copying path reads the file */
#include "aio_int.h"      /* __xtc_aio_send_zc: io_uring SEND_ZC */
#include "os_sharp.h"       /* __os_strlcpy */
#include "os_time.h"


#include <pthread.h>

#include <errno.h>
#include <limits.h>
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

/* ---- frames that carry a file descriptor (2.5, report 27) ----------
 *
 * The xtc_xproc channel's frame is the 4-byte big-endian length prefix
 * above.  A frame that carries a descriptor sets BIT 31 of that length
 * word, which no ordinary frame can: xtc_xproc_send and
 * xtc_xproc_parent_send refuse anything past XTC_XPROC_MSG_MAX (1 MiB),
 * so the length never approaches 2^31.  An old reader that does not know
 * the marker sees a length of about 2 GiB and, because both xproc
 * readers pass max_len = XTC_XPROC_MSG_MAX, answers XTC_E_RANGE -- which
 * they already treat as "the peer is out of step" -- rather than
 * mis-parsing the payload.  (In practice the two ends of a channel are
 * always the same binary, so that case does not arise; the marker is
 * chosen this way so that if it ever did, it fails loudly.)
 *
 * What follows the header differs by platform.  On POSIX the descriptor
 * travels in SCM_RIGHTS ancillary data attached to the sendmsg that
 * carries the HEADER, so a receiver that has read the header has the
 * descriptor and a short read cannot separate them.  Winsock has no
 * ancillary data, so there the handle (or a socket's WSAPROTOCOL_INFOW)
 * is marshalled into the payload by src/orc/xproc.c and this layer only
 * sets and reports the marker.
 */
#define XTC_NET_FRAME_FD_BIT  0x80000000u

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <mstcpip.h>     /* SIO_KEEPALIVE_VALS, struct tcp_keepalive */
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
	static int done = 0;
	int expect = 0;
	if (xtc_atomic_cas_i32(&done, &expect, 1, xtc_mo_seq_cst,
	        xtc_mo_seq_cst)) {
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
static xtc_res_t *__net_res;
static pthread_mutex_t __net_fd_lock = PTHREAD_MUTEX_INITIALIZER;
/* Direct-indexed by fd -- dense and RLIMIT_NOFILE-bounded on
 * POSIX; a Windows SOCKET is a handle value, still small in practice.
 * Switch to a hash if a sparse-handle platform makes this large. */
static xtc_res_t   **__net_fd_res;      /* indexed by fd; NULL = uncharged */
static size_t        __net_fd_cap;

int
xtc_res_attach_net(xtc_res_t *r)
{
	xtc_atomic_store_ptr(&__net_res, r, xtc_mo_release);
	return XTC_OK;
}

/* Charge one fd to the attached accountant (if any); *out gets it. */
static int
__net_charge(xtc_res_t **out)
{
	xtc_res_t *r = xtc_atomic_load_ptr(&__net_res, xtc_mo_acquire);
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
static int __net_ktls_seen;

/* PUBLIC: void __xtc_net_ktls_seen __P((void)); */
void
__xtc_net_ktls_seen(void)
{
	xtc_atomic_store_i32(&__net_ktls_seen, 1, xtc_mo_relaxed);
}

static void
__net_close_raw(int fd)
{
#if defined(TCP_ULP) && !defined(_WIN32)
	sigset_t pipe, old, pend;
	struct timespec zero = { 0, 0 };
	char ulp[16];
	socklen_t ul = sizeof ulp;

	if (xtc_atomic_load_i32(&__net_ktls_seen, xtc_mo_relaxed) &&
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

/*
 * The keepalive and timeout knobs are spelled differently on every
 * platform, and through 2.3 io_net.c set them only under the LINUX
 * names, so on macOS, Windows and (for user_timeout_ms) the BSDs the
 * fields were silently ignored: a peer that vanished without a FIN was
 * found after the OS default, about two hours, instead of the tens of
 * seconds the caller asked for (davros sets them on every accepted HTTP
 * connection and on its RPC-worker connection, report 25.8).
 *
 * What each platform has:
 *   Linux, illumos  TCP_KEEPIDLE, TCP_KEEPINTVL, TCP_KEEPCNT.  illumos
 *                   carries those Linux-compatible aliases (and its own
 *                   older TCP_KEEPALIVE_THRESHOLD / _ABORT_THRESHOLD in
 *                   milliseconds, which the aliases cover).
 *   FreeBSD etc.    the same three, no TCP_USER_TIMEOUT.
 *   macOS           idle is TCP_KEEPALIVE, not TCP_KEEPIDLE; it has
 *                   TCP_KEEPINTVL and TCP_KEEPCNT under their own names.
 *                   NB: all three sit behind _DARWIN_C_SOURCE, which
 *                   xtc_int.h defines.
 *   Windows         SIO_KEEPALIVE_VALS sets idle and interval TOGETHER,
 *                   in milliseconds, and has no count (the stack uses
 *                   its own); 1709 and later also accept TCP_KEEPIDLE,
 *                   TCP_KEEPINTVL and TCP_KEEPCNT in seconds.  We take
 *                   the ioctl, which every supported Windows has, and
 *                   fill whichever of idle and interval the caller gave
 *                   from the socket's current values for the other.
 *
 * __net_apply_opts reports what it actually set through a bitmask of
 * XTC_TCP_APPLIED_*, so a caller can tell a set option from a silent
 * no-op (xtc_net_apply_tcp_opts).  A knob the caller left at 0 is
 * never counted as applied; a knob the platform lacks, or whose
 * setsockopt failed, is left out of the mask.
 */

/* Set one int-valued socket option, and record it in *mask on success. */
static void
__net_set_int(int fd, int level, int optname, int value, uint32_t bit,
    uint32_t *mask)
{
	if (setsockopt(fd, level, optname, (const char *)&value,
	    sizeof value) == 0)
		*mask |= bit;
}

#if defined(_WIN32)
/*
 * Windows idle/interval through SIO_KEEPALIVE_VALS, which is all-or-
 * nothing: it takes both values at once, so a caller who set only one of
 * them needs a value for the other.  Read the live ones where the SDK
 * exposes them (TCP_KEEPIDLE / TCP_KEEPINTVL, Windows 10 1709), else use
 * the stack's documented defaults, 2 h and 1 s.
 */
static void
__net_win_keepalive(int fd, int idle_s, int intvl_s, uint32_t *mask)
{
	struct tcp_keepalive ka;
	DWORD out = 0;
	int cur, len;

	ka.onoff = 1;
	ka.keepalivetime = 2 * 60 * 60 * 1000;
	ka.keepaliveinterval = 1000;
#  if defined(TCP_KEEPIDLE)
	len = sizeof cur;
	if (getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, (char *)&cur, &len) == 0
	    && cur > 0)
		ka.keepalivetime = (ULONG)cur * 1000;
#  endif
#  if defined(TCP_KEEPINTVL)
	len = sizeof cur;
	if (getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, (char *)&cur, &len) == 0
	    && cur > 0)
		ka.keepaliveinterval = (ULONG)cur * 1000;
#  endif
	if (idle_s > 0)
		ka.keepalivetime = (ULONG)idle_s * 1000;
	if (intvl_s > 0)
		ka.keepaliveinterval = (ULONG)intvl_s * 1000;
	if (WSAIoctl((SOCKET)fd, SIO_KEEPALIVE_VALS, &ka, sizeof ka, NULL, 0,
	    &out, NULL, NULL) != 0)
		return;
	if (idle_s > 0)
		*mask |= XTC_TCP_APPLIED_KEEPIDLE;
	if (intvl_s > 0)
		*mask |= XTC_TCP_APPLIED_KEEPINTVL;
}
#endif /* _WIN32 */

/* The keepalive family, once SO_KEEPALIVE itself is on. */
static void
__net_apply_keepalive(int fd, const xtc_tcp_opts_t *opts, uint32_t *mask)
{
#if defined(_WIN32)
	if (opts->keepidle_s > 0 || opts->keepintvl_s > 0)
		__net_win_keepalive(fd, opts->keepidle_s, opts->keepintvl_s,
		    mask);
	/* No count: the Windows stack uses its own (10 probes). */
#else
	/* macOS spells the idle knob TCP_KEEPALIVE; everyone else
	 * TCP_KEEPIDLE. */
#  if defined(__APPLE__) && defined(TCP_KEEPALIVE)
#    define __NET_KEEPIDLE_OPT TCP_KEEPALIVE
#  elif defined(TCP_KEEPIDLE)
#    define __NET_KEEPIDLE_OPT TCP_KEEPIDLE
#  endif
#  if defined(__NET_KEEPIDLE_OPT)
	if (opts->keepidle_s > 0)
		__net_set_int(fd, IPPROTO_TCP, __NET_KEEPIDLE_OPT,
		    opts->keepidle_s, XTC_TCP_APPLIED_KEEPIDLE, mask);
#  endif
#  if defined(TCP_KEEPINTVL)
	if (opts->keepintvl_s > 0)
		__net_set_int(fd, IPPROTO_TCP, TCP_KEEPINTVL,
		    opts->keepintvl_s, XTC_TCP_APPLIED_KEEPINTVL, mask);
#  endif
#  if defined(TCP_KEEPCNT)
	if (opts->keepcnt > 0)
		__net_set_int(fd, IPPROTO_TCP, TCP_KEEPCNT, opts->keepcnt,
		    XTC_TCP_APPLIED_KEEPCNT, mask);
#  endif
#endif
}

static int
__net_apply_opts(int fd, const xtc_tcp_opts_t *uopts, uint32_t *out_applied)
{
	xtc_tcp_opts_t full;
	const xtc_tcp_opts_t *opts = &full;
	uint32_t mask = 0;
	int rc;

	if (out_applied != NULL)
		*out_applied = 0;
	if (uopts == NULL)
		return XTC_OK;
	/* Fields past the caller's .size are 0: that knob is left alone. */
	if ((rc = __xtc_sized_in(&full, NULL, sizeof full, uopts, 0)) != XTC_OK)
		return rc;

	if (opts->nodelay)
		__net_set_int(fd, IPPROTO_TCP, TCP_NODELAY, 1,
		    XTC_TCP_APPLIED_NODELAY, &mask);
#if defined(_WIN32)
	/* Windows SO_REUSEADDR lets a second socket bind a port that one
	 * is listening on, and Windows already rebinds a port held only by
	 * TIME_WAIT connections, so the POSIX meaning is
	 * SO_EXCLUSIVEADDRUSE. */
	if (opts->reuseaddr)
		__net_set_int(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1,
		    XTC_TCP_APPLIED_REUSEADDR, &mask);
#else
	if (opts->reuseaddr)
		__net_set_int(fd, SOL_SOCKET, SO_REUSEADDR, 1,
		    XTC_TCP_APPLIED_REUSEADDR, &mask);
#endif
#if SO_REUSEPORT
	if (opts->reuseport)
		__net_set_int(fd, SOL_SOCKET, SO_REUSEPORT, 1,
		    XTC_TCP_APPLIED_REUSEPORT, &mask);
#endif
	if (opts->keepalive) {
		__net_set_int(fd, SOL_SOCKET, SO_KEEPALIVE, 1,
		    XTC_TCP_APPLIED_KEEPALIVE, &mask);
		__net_apply_keepalive(fd, opts, &mask);
	}
	/* Linux only: the BSDs, macOS, illumos and Windows have no
	 * equivalent of "drop the connection after N ms of unacknowledged
	 * data".  A caller that needs the bound elsewhere sets the
	 * keepalive triple, whose product is the comparable guarantee. */
#if defined(TCP_USER_TIMEOUT)
	if (opts->user_timeout_ms > 0)
		__net_set_int(fd, IPPROTO_TCP, TCP_USER_TIMEOUT,
		    opts->user_timeout_ms, XTC_TCP_APPLIED_USER_TIMEOUT,
		    &mask);
#endif
	if (out_applied != NULL)
		*out_applied = mask;
	return XTC_OK;
}

int
xtc_net_apply_tcp_opts(int fd, const xtc_tcp_opts_t *opts,
    uint32_t *out_applied)
{
	return __net_apply_opts(fd, opts, out_applied);
}

/* ----- the host lookup ------------------------------------------
 *
 * getaddrinfo(3) blocks, cannot be cancelled, and on a misconfigured
 * resolver takes seconds: a name whose nameserver was unreachable took
 * 3.9 s to reject, which stalled the whole loop thread of the consumer
 * that reported it, once per exported batch (davros, report 29.1).  So
 * every lookup in this file goes through __net_getaddrinfo, which picks
 * one of four paths:
 *
 *   numeric host    the lookup is pure parsing, so run it inline.  This
 *                   is the common case (a dial to an address, a listen
 *                   with a NULL or wildcard host) and it pays nothing.
 *   a deadline      run it on the blocking pool as a job the POOL owns
 *                   and wait on the job's notify until the deadline.  A
 *                   caller whose deadline passes first returns
 *                   XTC_E_AGAIN and drops its reference; the pool
 *                   thread runs its getaddrinfo to completion and the
 *                   last reference frees the job AND its addrinfo.  So
 *                   nothing the pool owns points into the caller's
 *                   frame after the caller moved on.
 *   on a fiber,     xtc_blocking_run: the fiber parks and the loop keeps
 *   no deadline     running other work, which is the whole point.
 *   off a fiber,    inline, as before.  A plain thread blocking in its
 *   no deadline     own lookup stalls nothing else.
 *
 * A deadline is bounded on a fiber AND on a plain thread, because the
 * notify waits on both.  The pool refusing the work (its queue is full,
 * or no thread could start) falls back to the inline lookup rather than
 * failing the call: a lookup that runs is better than one that does not,
 * and the refusal is itself a sign the process is past its limits.
 */

/* 1 if `host` needs no resolver: NULL/empty (the wildcard), or a numeric
 * address literal.  AI_NUMERICHOST would answer the same question inside
 * getaddrinfo, but only after the call, and the point is not to make the
 * call. */
static int
__net_host_numeric(const char *host)
{
	struct in_addr a4;
	struct in6_addr a6;

	if (host == NULL || host[0] == '\0')
		return 1;
	return inet_pton(AF_INET, host, &a4) == 1 ||
	    inet_pton(AF_INET6, host, &a6) == 1;
}

/*
 * One offloaded lookup.  Reference-counted because the caller and the
 * pool thread release it independently: refs starts at 2 and whoever
 * drops the last one frees the job and the addrinfo nobody took.
 */
struct net_lookup {
	char             host[256];     /* NI_MAXHOST; copied, so the caller's may go */
	char             serv[16];
	struct addrinfo  hints;
	struct addrinfo *res;           /* the pool thread's result */
	int              rc;            /* getaddrinfo's return */
	int              named;         /* 1: a name, so the resolver is involved */
	int              refs;
	xtc_notify_t    *done;
};

static void
__net_lookup_release(struct net_lookup *j)
{
	if (xtc_atomic_fetch_sub_i32(&j->refs, 1, xtc_mo_acq_rel) != 1)
		return;
	/* Last out: the result is nobody's, so it is ours to free. */
	if (j->res != NULL)
		freeaddrinfo(j->res);
	xtc_notify_destroy(j->done);
	__os_free(j);
}

/* The lookup itself, on whichever thread runs it.  The injection point
 * is how a test makes the resolver slow without a nameserver: it sits
 * where a real getaddrinfo's latency is, so a test that pauses here
 * reproduces exactly the stall report 29.1 measured, in CI, with no
 * network.  Only a NAME can be paused: a numeric host does not reach
 * the resolver, and a test needs that case to keep working with the
 * pause armed. */
static void
__net_lookup_do(struct net_lookup *j)
{
	if (j->named)
		XTC_INJECTION_POINT("net.lookup.getaddrinfo");
	j->rc = getaddrinfo(j->host[0] != '\0' ? j->host : NULL, j->serv,
	    &j->hints, &j->res); /* XTC_BLOCKING_OK: a pool thread, or an off-loop caller */
}

/* The POOL thread's body for the deadline path: resolve, signal, let go.
 * Only this path's job is heap-owned and refcounted, so only this path
 * releases. */
static int
__net_lookup_fn(void *arg)
{
	struct net_lookup *j = arg;

	__net_lookup_do(j);
	/* The signal must precede the release: after it this thread must not
	 * touch j, and the waiter frees it when it is the last reference. */
	(void)xtc_notify_signal(j->done);
	__net_lookup_release(j);
	return 0;
}

/* The pool thread's body for the UNBOUNDED fiber path: the job is the
 * caller's frame and xtc_blocking_run does not return until this has,
 * so there is nothing to signal and nothing to free. */
static int
__net_lookup_sync_fn(void *arg)
{
	__net_lookup_do(arg);
	return 0;
}

/*
 * The deadline path.  XTC_OK with *out set, XTC_E_TIMEDOUT at the deadline,
 * XTC_E_INVAL for a lookup that failed, or XTC_E_NOSYS when the pool
 * could not take the work (the caller then resolves inline).
 */
static int
__net_getaddrinfo_pool(const char *host, const char *serv,
    const struct addrinfo *hints, int64_t deadline_ns,
    struct addrinfo **out)
{
	struct net_lookup *j;
	int64_t now = 0;
	int rc;

	if ((rc = __os_calloc(1, sizeof *j, (void **)&j)) != XTC_OK)
		return XTC_E_NOSYS;        /* resolve inline instead */
	if (host != NULL)
		(void)__os_strlcpy(j->host, host, sizeof j->host);
	(void)__os_strlcpy(j->serv, serv, sizeof j->serv);
	j->hints = *hints;
	j->named = 1;
	j->refs = 2;                       /* this frame + the pool thread */
	if ((rc = xtc_notify_create(NULL, &j->done)) != XTC_OK) {
		__os_free(j);
		return XTC_E_NOSYS;
	}
	if ((rc = xtc_blocking_submit(__net_lookup_fn, j)) != XTC_OK) {
		/* fn never ran, so its reference is ours to drop too. */
		j->refs = 1;
		__net_lookup_release(j);
		return XTC_E_NOSYS;
	}
	(void)__os_clock_mono(&now);
	/*
	 * A deadline that has ALREADY passed must poll, not block: a
	 * negative timeout means "forever" to xtc_notify_wait, so passing
	 * deadline_ns - now straight through would wait out the whole lookup
	 * for a caller whose deadline was already spent.  Clamp to 0, which
	 * returns XTC_E_TIMEDOUT at once unless the pool thread has somehow
	 * already finished.
	 */
	rc = xtc_notify_wait(j->done,
	    deadline_ns > now ? deadline_ns - now : 0);
	if (rc != XTC_OK) {
		/* The deadline won.  The pool thread still owns j and its
		 * result; dropping our reference hands both to it. */
		__net_lookup_release(j);
		return XTC_E_TIMEDOUT;
	}
	if (j->rc != 0 || j->res == NULL) {
		__net_lookup_release(j);
		return XTC_E_INVAL;
	}
	*out = j->res;
	j->res = NULL;                     /* the caller frees it now */
	__net_lookup_release(j);
	return XTC_OK;
}

/*
 * Resolve host:serv under the hints, bounded by deadline_ns when it is
 * not negative.  XTC_OK (the caller freeaddrinfo's *out), XTC_E_TIMEDOUT
 * when the deadline passed before the lookup finished, XTC_E_INVAL when
 * the lookup failed or answered nothing.
 */
static int
__net_getaddrinfo(const char *host, const char *serv,
    const struct addrinfo *hints, int64_t deadline_ns,
    struct addrinfo **out)
{
	struct net_lookup j;
	int named, rc;

	*out = NULL;
	named = !__net_host_numeric(host);
	if (!named)
		goto inline_lookup;
	if (deadline_ns >= 0) {
		rc = __net_getaddrinfo_pool(host, serv, hints, deadline_ns,
		    out);
		if (rc != XTC_E_NOSYS)
			return rc;
		goto inline_lookup;        /* the pool refused the work */
	}
	/*
	 * No deadline: the job is THIS frame.  On a fiber xtc_blocking_run
	 * masks cancellation from enqueue to completion, so the pool thread
	 * is done with the frame before this returns; off one (a plain
	 * thread) it runs the lookup on the caller.  No notify, no refcount,
	 * nothing to free.  A pool refusal falls through to the inline
	 * lookup.
	 */
	memset(&j, 0, sizeof j);
	(void)__os_strlcpy(j.host, host, sizeof j.host);
	(void)__os_strlcpy(j.serv, serv, sizeof j.serv);
	j.hints = *hints;
	j.named = 1;
	if (xtc_blocking_run(__net_lookup_sync_fn, &j, NULL) == XTC_OK) {
		*out = j.res;
		return (j.rc != 0 || j.res == NULL) ? XTC_E_INVAL : XTC_OK;
	}

inline_lookup:
	memset(&j, 0, sizeof j);
	if (host != NULL)
		(void)__os_strlcpy(j.host, host, sizeof j.host);
	(void)__os_strlcpy(j.serv, serv, sizeof j.serv);
	j.hints = *hints;
	j.named = named;
	__net_lookup_do(&j);
	*out = j.res;
	return (j.rc != 0 || j.res == NULL) ? XTC_E_INVAL : XTC_OK;
}

/* ----- TCP listen / dial ---------------------------------- */

/* Resolve hostname/port to sockaddr through __net_getaddrinfo above.
 * Returns the first matching address for the requested family.
 * For listen, host=NULL binds to all interfaces.  deadline_ns bounds the
 * lookup (< 0 = unbounded); see "the host lookup". */
static int
__resolve_addr(xtc_net_family_t fam, const char *host, int port,
               int64_t deadline_ns, struct sockaddr_storage *out,
               socklen_t *outlen)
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
	if ((rc = __net_getaddrinfo(host, portbuf, &hints, deadline_ns,
	    &res)) != XTC_OK)
		return rc;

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
	(void)xtc_net_apply_tcp_opts(fd, opts, NULL);

	/* For IPv6 sockets, set IPV6_V6ONLY to avoid dual-stack issues.
	 * Cast to const char * for portability: Winsock requires a char *
	 * argument, BSD/Linux accept void *. */
	if (fam == XTC_NET_INET6) {
		v = 1;
		(void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY,
		    (const char *)&v, sizeof v);
	}

	if ((rc = __resolve_addr(fam, host, port, -1, &sa, &salen)) !=
	    XTC_OK) {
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

/*
 * The raw dial.  out_errno (may be NULL) receives the connect's error
 * when the connect failed SYNCHRONOUSLY, which is not the usual case but
 * is what illumos does for a loopback connect to a closed port
 * (ECONNREFUSED at once, where Linux defers the refusal to the poll).
 * The value is an errno on POSIX and a Winsock code on Windows, the two
 * things __net_connect_err takes; this function does not map it, so a
 * caller must not put it in the system-error band itself.
 * xtc_net_dial_deadline promises to report the connect's own error, so
 * it needs this rather than the flattened XTC_E_INTERNAL below;
 * xtc_net_dial keeps returning XTC_E_INTERNAL, as it has since 0.1.
 *
 * deadline_ns bounds the host lookup as well as nothing else here (the
 * connect itself is non-blocking); < 0 leaves it unbounded.
 */
static int
__net_dial_raw(xtc_net_family_t fam, const char *host, int port,
             const xtc_tcp_opts_t *opts, int64_t deadline_ns, int *out_fd,
             int *out_errno)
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

	if ((rc = __resolve_addr(fam, host, port, deadline_ns, &sa,
	    &salen)) != XTC_OK)
		return rc;

	af = (fam == XTC_NET_INET6) ? AF_INET6 : AF_INET;
	fd = __net_socket(af, SOCK_STREAM, 0);
	if (fd < 0) return XTC_E_INTERNAL;
	__net_nosigpipe(fd);
	if ((rc = xtc_net_setnonblock(fd)) != XTC_OK) {
		(void)close(fd); return rc;
	}
	(void)xtc_net_apply_tcp_opts(fd, opts, NULL);

	if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
#if defined(_WIN32)
		int we = WSAGetLastError();
		if (we != WSAEWOULDBLOCK && we != WSAEINPROGRESS) {
			(void)close(fd);
			/* A Winsock code, which __net_connect_err maps; the
			 * caller passes NULL when it does not want it. */
			if (out_errno != NULL)
				*out_errno = we;
			return XTC_E_INTERNAL;
		}
#else
		if (errno != EINPROGRESS && errno != EAGAIN) {
			int ce = errno;
			(void)close(fd);
			if (out_errno != NULL)
				*out_errno = ce;
			return XTC_E_INTERNAL;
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
	(void)__os_strlcpy(sa.sun_path, path, sizeof sa.sun_path);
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
	(void)__os_strlcpy(sa.sun_path, path, sizeof sa.sun_path);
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
 *	may be NULL), or an error with both left alone: XTC_E_SYS(errno)
 *	when the kernel refuses, XTC_E_SYS(ENOTCONN) when fd has no UNIX
 *	peer it can name (a UDP or TCP socket, an unconnected one), and
 *	XTC_E_NOSYS where the platform has no way to ask.
 */
static int
__net_peer_creds(int fd, uint32_t *out_uid, uint32_t *out_gid)
{
#if defined(__linux__) && defined(SO_PEERCRED)
	struct ucred uc;
	socklen_t ulen = sizeof uc;

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) != 0)
		return XTC_E_SYS(errno);
	/* Linux answers for any socket; one with no UNIX peer reads as -1. */
	if (ulen != sizeof uc || uc.uid == (uid_t)-1)
		return XTC_E_SYS(ENOTCONN);
	if (out_uid) *out_uid = (uint32_t)uc.uid;
	if (out_gid) *out_gid = (uint32_t)uc.gid;
	return XTC_OK;
#elif defined(LOCAL_PEERCRED) && (defined(__FreeBSD__) || defined(__APPLE__))
	struct xucred uc;
	socklen_t ulen = sizeof uc;

	if (getsockopt(fd, 0, LOCAL_PEERCRED, &uc, &ulen) != 0)
		return XTC_E_SYS(errno);
	/*
	 * Level 0 is also IPPROTO_IP, and on an IP socket the same option
	 * number reads IP_OPTIONS: zero bytes and success.
	 */
	if (ulen != sizeof uc || uc.cr_version != XUCRED_VERSION)
		return XTC_E_SYS(ENOTCONN);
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
	(void)__os_strlcpy(sa.sun_path, path, sizeof sa.sun_path);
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
	(void)__os_strlcpy(sa.sun_path, path, sizeof sa.sun_path);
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
	/* Unbounded: this call takes no deadline, so on a fiber the lookup
	 * parks instead of blocking the loop, and off one it is synchronous
	 * as before (see "the host lookup"). */
	if ((rc = __net_getaddrinfo(host, portbuf, &hints, -1, &res)) !=
	    XTC_OK)
		return rc;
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
	    __net_dial_raw(fam, host, port, opts, -1, out_fd, NULL), out_fd);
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

/*
 * PUBLIC: int xtc_dns_resolve_deadline __P((const char *, int, xtc_net_family_t, int64_t, char *, size_t));
 *
 * xtc_dns_resolve with a bound on the lookup.  See xtc_net(3).
 */
int
xtc_dns_resolve_deadline(const char *hostname, int port,
                xtc_net_family_t fam, int64_t deadline_ns,
                char *out_addr, size_t out_addr_size)
{
	struct addrinfo hints, *res = NULL;
	char portbuf[16];
	int rc;
	int af;
	/* The one public entry here that takes no fd, so it can be a
	 * process's FIRST network call.  Without this, Windows answered the
	 * lookup below with WSANOTINITIALISED, which arrived as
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
	if ((rc = __net_getaddrinfo(hostname, portbuf, &hints, deadline_ns,
	    &res)) != XTC_OK)
		return rc;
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

int
xtc_dns_resolve(const char *hostname, int port,
                xtc_net_family_t fam,
                char *out_addr, size_t out_addr_size)
{
	return xtc_dns_resolve_deadline(hostname, port, fam, -1, out_addr,
	    out_addr_size);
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
 * but call up into the proc layer for the cooperative wait (the include
 * is at the top of the file).  Off a loop they fall back to poll(2)
 * (POSIX).
 */
#include "xtc_io.h"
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
	if (r != XTC_E_STATE)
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
	{
		WSAPOLLFD p;
		int ms = (to < 0) ? -1 : (int)(to / 1000000);
		p.fd = (SOCKET)fd;
		p.events = (short)(((interest & XTC_IO_READABLE) ? POLLIN : 0) |
		           ((interest & XTC_IO_WRITABLE) ? POLLOUT : 0));
		p.revents = 0;
		do {
			r = WSAPoll(&p, 1, ms); /* XTC_BLOCKING_OK: off a fiber */
		} while (r < 0 && WSAGetLastError() == WSAEINTR);
		return r > 0 ? 0 : -1;
	}
#endif
}

/*
 * Wait for fd to become ready for interest (XTC_IO_READABLE or
 * XTC_IO_WRITABLE), until the absolute deadline deadline_ns
 * (xtc_clock_mono; < 0 = forever).  XTC_OK when it is, XTC_E_TIMEDOUT at
 * the deadline, XTC_E_IO if the wait itself failed.
 *
 * Separate from __net_wait_fd above, which folds the deadline and a
 * failed wait into one -1: a connect caller must tell "your deadline
 * passed" from "the wait broke", because the first is the answer it
 * asked for and the second is a bug.
 */
static int
__net_wait_ready(int fd, uint32_t interest, int64_t deadline_ns)
{
	int64_t now = 0, to = -1;
	int r;

	if (deadline_ns >= 0) {
		(void)__os_clock_mono(&now);
		if ((to = deadline_ns - now) <= 0)
			return XTC_E_TIMEDOUT;
	}
	/* On a fiber, park it (see __net_wait_fd); off one, poll(2). */
	r = __xtc_fiber_wait_fd(fd, interest, to);
	if (r == XTC_E_TIMEDOUT)
		return XTC_E_TIMEDOUT;
	if (r != XTC_E_STATE)
		return r == XTC_OK ? XTC_OK : XTC_E_IO;
	{
		struct pollfd p;
		/* Round the timeout UP to whole milliseconds, so a sub-ms
		 * remainder waits a tick instead of returning at once, and
		 * clamp it to int (poll's type). */
		int64_t ms = to < 0 ? -1 : (to + 999999) / 1000000;

		if (ms > 0x7fffffff)
			ms = 0x7fffffff;
		p.fd = fd;
		p.events = (short)(((interest & XTC_IO_READABLE) != 0 ? POLLIN : 0) |
		    ((interest & XTC_IO_WRITABLE) != 0 ? POLLOUT : 0));
		p.revents = 0;
#if defined(_WIN32)
		do {
			r = WSAPoll(&p, 1, (int)ms);
		} while (r < 0 && WSAGetLastError() == WSAEINTR);
#else
		do {
			r = poll(&p, 1, (int)ms); /* XTC_BLOCKING_OK: off a proc */
		} while (r < 0 && errno == EINTR);
#endif
		if (r < 0)
			return XTC_E_IO;
		return r == 0 ? XTC_E_TIMEDOUT : XTC_OK;
	}
}

/*
 * The connect verdict as an xtc error.
 *
 * On POSIX SO_ERROR holds an errno and goes straight into the
 * system-error band.  Winsock keeps its own numbering, in which
 * WSAECONNREFUSED is 10061 while the CRT's ECONNREFUSED is 107, so
 * handing that value to xtc_err_from_errno would put a number in the
 * band that means something else on every other platform -- the one
 * thing the band must not do.  Map the codes a connect can actually
 * report, and fold anything else to XTC_E_IO rather than invent an
 * errno for it.
 */
static int
__net_connect_err(int err)
{
#if defined(_WIN32)
	switch (err) {
	case WSAECONNREFUSED: return XTC_E_SYS(ECONNREFUSED);
	case WSAETIMEDOUT:    return XTC_E_SYS(ETIMEDOUT);
	case WSAEHOSTUNREACH: return XTC_E_SYS(EHOSTUNREACH);
	case WSAENETUNREACH:  return XTC_E_SYS(ENETUNREACH);
	case WSAENETDOWN:     return XTC_E_SYS(ENETDOWN);
	case WSAECONNRESET:   return XTC_E_SYS(ECONNRESET);
	case WSAECONNABORTED: return XTC_E_SYS(ECONNABORTED);
	case WSAEACCES:       return XTC_E_SYS(EACCES);
	case WSAEADDRINUSE:   return XTC_E_SYS(EADDRINUSE);
	default:              return XTC_E_IO;
	}
#else
	return xtc_err_from_errno(err);
#endif
}

/*
 * PUBLIC: int xtc_net_dial_deadline __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int64_t, int *));
 *
 * Connect to host:port and wait for the connect to finish, or for the
 * absolute deadline to pass.  See xtc_net(3).
 *
 * It lives beside the wait helpers rather than with the other creating
 * calls because it is the only one of them that waits.
 */
int
xtc_net_dial_deadline(xtc_net_family_t fam, const char *host, int port,
    const xtc_tcp_opts_t *opts, int64_t deadline_ns, int *out_fd)
{
	int fd = -1, rc, err = 0, cerr = 0;
	socklen_t elen = sizeof err;
	xtc_res_t *r;

	if (out_fd == NULL)
		return XTC_E_INVAL;
	*out_fd = -1;
	/* xtc_net_dial's own body, so a synchronous connect failure keeps
	 * its errno (see __net_dial_raw) instead of arriving as a flat
	 * XTC_E_INTERNAL; the XTC_RES_FDS charge works the same way. */
	if ((rc = __net_charge(&r)) != XTC_OK)
		return rc;
	rc = __net_settle(r, __net_dial_raw(fam, host, port, opts,
	    deadline_ns, &fd, &cerr), &fd);
	if (rc != XTC_OK)
		return cerr != 0 ? __net_connect_err(cerr) : rc;
	/*
	 * A non-blocking connect reports completion, success or failure,
	 * by making the socket writable; SO_ERROR then holds the verdict.
	 * The kernel's own connect timeout arrives the same way, as
	 * ETIMEDOUT in SO_ERROR, so a caller can tell it from this
	 * function's deadline (XTC_E_TIMEDOUT).
	 */
	if ((rc = __net_wait_ready(fd, XTC_IO_WRITABLE, deadline_ns)) !=
	    XTC_OK) {
		xtc_net_close(fd);
		return rc;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&err, &elen) != 0) {
		xtc_net_close(fd);
		return XTC_E_IO;
	}
	if (err != 0) {
		xtc_net_close(fd);
		return __net_connect_err(err);
	}
	*out_fd = fd;
	return XTC_OK;
}

/* ---- UDP batches (2.9) ------------------------------------------ */

#if defined(__linux__) || defined(__FreeBSD__)
#  define __NET_HAVE_MMSG 1
#else
#  define __NET_HAVE_MMSG 0
#endif

/* Datagrams per system call: the mmsghdr and iovec arrays of one chunk
 * (2.5 KiB) stay on the stack, under the 4 KiB frame gate. */
#define __NET_DG_CHUNK 32

#define __NET_DG(d, stride, i) \
	((xtc_net_dgram_t *)(void *)((char *)(d) + (size_t)(i) * (stride)))

/*
 * The 128 bytes of an xtc_net_addr_t's sa are the contract: any AF_INET,
 * AF_INET6, or AF_UNIX address, on every platform.  A sockaddr_storage
 * is not the measure (illumos's and OpenBSD's are 256 bytes), so every
 * use below is sized by sizeof sa.  A received sender gets that much
 * room and the kernel writes no more; Linux and illumos then report a
 * longer address's full length, so xtc_net_addr_get and a send refuse
 * a len past sa as XTC_E_INVAL rather than read past it.
 */
_Static_assert(sizeof(struct sockaddr_in6) <=
    sizeof(((xtc_net_addr_t *)0)->sa) && sizeof(struct sockaddr_un) <=
    sizeof(((xtc_net_addr_t *)0)->sa),
    "xtc_net_addr_t holds an AF_INET6 or AF_UNIX address");

/* PUBLIC: int xtc_net_addr_set __P((xtc_net_addr_t *, const char *, int)); */
int
xtc_net_addr_set(xtc_net_addr_t *addr, const char *host, int port)
{
	struct sockaddr_in a4;
	struct sockaddr_in6 a6;

	WSA_INIT_ONCE();
	if (addr == NULL || host == NULL || port < 0 || port > 65535)
		return XTC_E_INVAL;
	memset(addr, 0, sizeof *addr);
	memset(&a4, 0, sizeof a4);
	memset(&a6, 0, sizeof a6);
	if (inet_pton(AF_INET, host, &a4.sin_addr) == 1) {
		a4.sin_family = AF_INET;
		a4.sin_port = htons((uint16_t)port);
		memcpy(addr->sa, &a4, sizeof a4);
		addr->len = (uint32_t)sizeof a4;
		return XTC_OK;
	}
	if (inet_pton(AF_INET6, host, &a6.sin6_addr) == 1) {
		a6.sin6_family = AF_INET6;
		a6.sin6_port = htons((uint16_t)port);
		memcpy(addr->sa, &a6, sizeof a6);
		addr->len = (uint32_t)sizeof a6;
		return XTC_OK;
	}
	return XTC_E_INVAL;
}

/* PUBLIC: int xtc_net_addr_get __P((const xtc_net_addr_t *, char *, size_t, int *)); */
int
xtc_net_addr_get(const xtc_net_addr_t *addr, char *out_host,
    size_t out_host_size, int *out_port)
{
	struct sockaddr_storage ss;
	const void *ip;
	int af, port;

	WSA_INIT_ONCE();
	if (addr == NULL || addr->len > sizeof addr->sa)
		return XTC_E_INVAL;
	memset(&ss, 0, sizeof ss);
	memcpy(&ss, addr->sa, addr->len);
	if (ss.ss_family == AF_INET && addr->len >= sizeof(struct sockaddr_in)) {
		const struct sockaddr_in *a = (const struct sockaddr_in *)&ss;
		af = AF_INET;
		ip = &a->sin_addr;
		port = ntohs(a->sin_port);
	} else if (ss.ss_family == AF_INET6 &&
	    addr->len >= sizeof(struct sockaddr_in6)) {
		const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)&ss;
		af = AF_INET6;
		ip = &a->sin6_addr;
		port = ntohs(a->sin6_port);
	} else {
		return XTC_E_INVAL;
	}
	if (out_host != NULL && out_host_size > 0 &&
	    inet_ntop(af, ip, out_host, (socklen_t)out_host_size) == NULL)
		return XTC_E_INVAL;
	if (out_port != NULL)
		*out_port = port;
	return XTC_OK;
}

/*
 * Refuse a batch before anything moves: the count, the stride (d[0].size,
 * which covers every field and keeps every element aligned), and each
 * element's own size, buffer, and (send) address length.
 */
static int
__net_dg_check(int fd, xtc_net_dgram_t *d, int n, size_t *out_n, int send)
{
	size_t stride;
	int i;

	if (fd < 0 || d == NULL || out_n == NULL || n < 1 ||
	    n > XTC_NET_DGRAM_MAX)
		return XTC_E_INVAL;
	stride = d->size;
	if (stride < sizeof(xtc_net_dgram_t) ||
	    stride % _Alignof(xtc_net_dgram_t) != 0)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++) {
		const xtc_net_dgram_t *g = __NET_DG(d, stride, i);
		if (g->size != stride || (g->buf == NULL && g->len != 0) ||
		    g->len > (size_t)INT_MAX)
			return XTC_E_INVAL;
		if (send && g->addr.len > sizeof g->addr.sa)
			return XTC_E_INVAL;
	}
	return XTC_OK;
}

#if !defined(_WIN32)
/* The msghdr for one datagram: its buffer, and its peer (the
 * destination, or room for the sender). */
static void
__net_dg_hdr(xtc_net_dgram_t *g, struct msghdr *mh, struct iovec *v,
    int recv)
{
	memset(mh, 0, sizeof *mh);
	v->iov_base = g->buf;
	v->iov_len = g->len;
	mh->msg_iov = v;
	mh->msg_iovlen = 1;
	if (recv) {
		mh->msg_name = g->addr.sa;
		mh->msg_namelen = (socklen_t)sizeof g->addr.sa;
	} else if (g->addr.len > 0) {
		mh->msg_name = g->addr.sa;
		mh->msg_namelen = (socklen_t)g->addr.len;
	}
}

/* A received datagram's outputs, from its msghdr and byte count. */
static void
__net_dg_got(xtc_net_dgram_t *g, const struct msghdr *mh, size_t got)
{
	g->n = got;
	g->flags = (mh->msg_flags & MSG_TRUNC) != 0 ? XTC_NET_DGRAM_TRUNC : 0;
	g->addr.len = (uint32_t)mh->msg_namelen;
}

static int
__net_dg_errno(void)
{
	return errno == EAGAIN || errno == EWOULDBLOCK ? XTC_E_AGAIN :
	    XTC_E_SYS(errno);
}
#endif

/*
 * Move up to k (at most __NET_DG_CHUNK) datagrams of the batch, from
 * element at, without waiting.  The count moved (>= 1); XTC_E_AGAIN when
 * the socket could take or give none; XTC_E_SYS(errno) when the first
 * one failed (a failure after the first ends the run early, and the next
 * call meets it first).  sendmmsg/recvmmsg where the kernel has them,
 * one sendmsg/recvmsg per datagram elsewhere and under the simulator.
 */
static int
__net_dg_move(int fd, xtc_net_dgram_t *d, size_t stride, int at, int k,
    int recv)
{
#if __NET_HAVE_MMSG
	struct mmsghdr mm[__NET_DG_CHUNK];
	struct iovec v[__NET_DG_CHUNK];
#endif
	int i;

	if (k > __NET_DG_CHUNK)
		k = __NET_DG_CHUNK;
#if __NET_HAVE_MMSG
	if (!__xtc_sim_active()) {
		int r;
		for (i = 0; i < k; i++) {
			__net_dg_hdr(__NET_DG(d, stride, at + i), &mm[i].msg_hdr,
			    &v[i], recv);
			mm[i].msg_len = 0;
		}
		do {
			r = recv ? recvmmsg(fd, mm, (unsigned)k, MSG_DONTWAIT,
			    NULL) : sendmmsg(fd, mm, (unsigned)k, __NET_NOSIG);
		} while (r < 0 && errno == EINTR);
		if (r < 0)
			return __net_dg_errno();
		if (recv)
			for (i = 0; i < r; i++)
				__net_dg_got(__NET_DG(d, stride, at + i),
				    &mm[i].msg_hdr, (size_t)mm[i].msg_len);
		return r > 0 ? r : XTC_E_AGAIN;
	}
#endif
	for (i = 0; i < k; i++) {
		xtc_net_dgram_t *g = __NET_DG(d, stride, at + i);
#if defined(_WIN32)
		int r, we, alen = (int)sizeof g->addr.sa;

		if (recv) {
			g->flags = 0;
			r = recvfrom(fd, (char *)g->buf, (int)g->len, 0,
			    (struct sockaddr *)g->addr.sa, &alen);
			if (r < 0 && WSAGetLastError() == WSAEMSGSIZE) {
				r = (int)g->len;
				g->flags = XTC_NET_DGRAM_TRUNC;
			}
			if (r >= 0) {
				g->n = (size_t)r;
				g->addr.len = (uint32_t)alen;
			}
		} else {
			r = sendto(fd, (const char *)g->buf, (int)g->len, 0,
			    g->addr.len > 0 ? (const struct sockaddr *)g->addr.sa :
			    NULL, (int)g->addr.len);
		}
		if (r >= 0)
			continue;
		if (i > 0)
			return i;
		we = WSAGetLastError();
		return we == WSAEWOULDBLOCK ? XTC_E_AGAIN : XTC_E_IO;
#else
		struct msghdr mh;
		struct iovec v1;
		ssize_t r;

		__net_dg_hdr(g, &mh, &v1, recv);
		do {
			r = recv ? recvmsg(fd, &mh, MSG_DONTWAIT) :
			    sendmsg(fd, &mh, __NET_NOSIG);
		} while (r < 0 && errno == EINTR);
		if (r >= 0) {
			if (recv)
				__net_dg_got(g, &mh, (size_t)r);
			continue;
		}
#if XTC_DST_BUG(XTC_DST_BUG_RECVN_COUNT_ALL)
		if (recv && i > 0)
			return k;   /* planted bug 267: counts the whole chunk */
#endif
		return i > 0 ? i : __net_dg_errno();
#endif
	}
	return k;
}

/* PUBLIC: int xtc_net_udp_sendn __P((int, xtc_net_dgram_t *, int, size_t *)); */
int
xtc_net_udp_sendn(int fd, xtc_net_dgram_t *d, int n, size_t *out_n)
{
	int done = 0, r;

	if (__net_dg_check(fd, d, n, out_n, 1) != XTC_OK)
		return XTC_E_INVAL;
	while (done < n) {
		r = __net_dg_move(fd, d, d->size, done, n - done, 0);
		if (r > 0) {
			done += r;
			continue;
		}
		if (r == XTC_E_AGAIN &&
		    (r = __net_wait_ready(fd, XTC_IO_WRITABLE, -1)) == XTC_OK)
			continue;
		*out_n = (size_t)done;
		return r;
	}
	*out_n = (size_t)n;
	return XTC_OK;
}

/* PUBLIC: int xtc_net_udp_recvn __P((int, xtc_net_dgram_t *, int, int64_t, size_t *)); */
/*
 * Waits only while nothing has arrived; once a datagram is in, it takes
 * what the socket holds, chunk by chunk, and stops at the first chunk
 * that comes back short (the socket is drained) or at n.
 */
int
xtc_net_udp_recvn(int fd, xtc_net_dgram_t *d, int n, int64_t timeout_ns,
    size_t *out_n)
{
	int64_t deadline = -1;
	int got = 0, want, r;

	if (__net_dg_check(fd, d, n, out_n, 0) != XTC_OK)
		return XTC_E_INVAL;
	if (timeout_ns > 0) {
		(void)__os_clock_mono(&deadline);
		deadline += timeout_ns;
	}
	for (;;) {
		want = n - got < __NET_DG_CHUNK ? n - got : __NET_DG_CHUNK;
		r = __net_dg_move(fd, d, d->size, got, want, 1);
		if (r > 0) {
			got += r;
			if (r == want && got < n)
				continue;
			break;
		}
		if (got > 0)
			break;          /* an error waits for the next call */
		if (r != XTC_E_AGAIN || timeout_ns == 0)
			return r;
		r = __net_wait_ready(fd, XTC_IO_READABLE, deadline);
		if (r != XTC_OK)
			return r;
	}
	*out_n = (size_t)got;
	return XTC_OK;
}

/* ---- sendfile (2.9) ------------------------------------------- */

#if defined(__linux__)
#  include <sys/sendfile.h>
#  define __NET_HAVE_SENDFILE 1
#elif defined(__FreeBSD__)
#  include <sys/uio.h>    /* FreeBSD: sendfile(2) lives in <sys/socket.h> */
#  define __NET_HAVE_SENDFILE 1
#else
#  define __NET_HAVE_SENDFILE 0
#endif

/* The copying path's buffer: one heap block per call, big enough that a
 * large send costs few syscalls, small enough to keep off a fiber stack. */
#define __NET_SENDFILE_BUF  (64 * 1024)

/* The last socket error as XTC_E_SYS(errno), Winsock's numbering mapped
 * for the two a send reports in practice. */
static int
__net_send_err(void)
{
#if defined(_WIN32)
	int we = WSAGetLastError();
	if (we == WSAECONNRESET || we == WSAECONNABORTED)
		return XTC_E_SYS(EPIPE);
	return XTC_E_IO;
#else
	return XTC_E_SYS(errno);
#endif
}

/* Did the last socket call fail because it would block, or because a
 * signal interrupted it?  Winsock reports through WSAGetLastError() and
 * leaves errno alone, so a test of errno there is always false. */
static int
__net_would_block(void)
{
#if defined(_WIN32)
	return WSAGetLastError() == WSAEWOULDBLOCK;
#else
	return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

static int
__net_interrupted(void)
{
#if defined(_WIN32)
	return WSAGetLastError() == WSAEINTR;
#else
	return errno == EINTR;
#endif
}

/*
 * One sendfile(2) of at most len bytes of file_fd at off.  Returns the
 * bytes the kernel took (0 at end of file), XTC_E_AGAIN for a full socket
 * that took none, or XTC_E_SYS(errno).  The two signatures: Linux
 * returns the count and advances a private offset; FreeBSD returns 0 or
 * -1 and reports the count in *sbytes, which is meaningful on EAGAIN as
 * well (a partial send of a non-blocking socket).
 */
#if __NET_HAVE_SENDFILE
static int64_t
__net_sendfile_raw(int sock, int file_fd, int64_t off, size_t len)
{
#if defined(__linux__)
	off_t o = (off_t)off;
	ssize_t r;

	do {
		r = sendfile(sock, file_fd, &o, len);
	} while (r < 0 && errno == EINTR);
	if (r >= 0)
		return (int64_t)r;
	return errno == EAGAIN || errno == EWOULDBLOCK ? XTC_E_AGAIN :
	    XTC_E_SYS(errno);
#else
	off_t sb = 0;
	int r;

	r = sendfile(file_fd, sock, (off_t)off, len, NULL, &sb, 0);
	if (sb > 0)
		return (int64_t)sb;
	if (r == 0)
		return 0;
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return XTC_E_AGAIN;
	/* FreeBSD reports a stream peer that has closed as ENOTCONN, where
	 * send(2) and Linux's sendfile report EPIPE: the contract's code. */
	if (errno == ENOTCONN)
		return XTC_E_SYS(EPIPE);
	return XTC_E_SYS(errno);
#endif
}

/*
 * sendfile(2) takes no MSG_NOSIGNAL, so a send to a peer that has gone
 * raises SIGPIPE, whose default kills the process (measured on Linux
 * 7.3 with a plain socketpair: exit 141).  Hold SIGPIPE blocked for the
 * call and consume the one it raised, as xtc_net_close does for a kTLS
 * close.  The mask is this OS thread's, so the fiber must not move
 * inside: the preemption bracket.  Two rt_sigprocmask calls per
 * sendfile, and a sigpending only on EPIPE.
 */
static int64_t
__net_sendfile_once(int sock, int file_fd, int64_t off, size_t len)
{
	sigset_t pipe, old, pend;
	struct timespec zero = { 0, 0 };
	int64_t r;

	__xtc_unsafe_enter();
	(void)sigemptyset(&pipe);
	(void)sigaddset(&pipe, SIGPIPE);
	(void)pthread_sigmask(SIG_BLOCK, &pipe, &old);
	r = __net_sendfile_raw(sock, file_fd, off, len);
	if (r == XTC_E_SYS(EPIPE) && sigismember(&old, SIGPIPE) == 0 &&
	    sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE) == 1)
		(void)sigtimedwait(&pipe, NULL, &zero);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	__xtc_unsafe_leave();
	return r;
}
#endif

/*
 * Send len bytes of buf on the stream socket fd, parking on a full
 * socket: XTC_OK, or the send's error.  *out_sent is the bytes the
 * kernel took either way.
 */
static int
__net_send_all(int fd, const void *buf, size_t len, size_t *out_sent)
{
	size_t sent = 0;
	int rc = XTC_OK;

	while (sent < len) {
		ssize_t w = send(fd, (const char *)buf + sent,
		    __net_io_chunk(len - sent), __NET_NOSIG);
		if (w > 0) {
			sent += (size_t)w;
			continue;
		}
		if (w < 0 && __net_would_block()) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0) {
				rc = XTC_E_IO;
				break;
			}
			continue;
		}
#if !defined(_WIN32)
		if (w < 0 && errno == EINTR)
			continue;
#endif
		rc = __net_send_err();
		break;
	}
	*out_sent = sent;
	return rc;
}

/*
 * The copy: read a buffer of the file with xtc_aio_pread (the fiber parks
 * for it on a loop) and send it, parking on a full socket.  The platforms
 * without sendfile(2), and the simulator, whose file reads must go
 * through its own crash and fault models.
 */
static int
__net_sendfile_copy(int sock, int file_fd, int64_t off, size_t len,
    size_t *out_n)
{
	uint8_t *buf;
	size_t done = 0;
	int rc = XTC_OK;

	if ((rc = __os_malloc(__NET_SENDFILE_BUF, (void **)&buf)) != XTC_OK)
		return rc;
	while (done < len && rc == XTC_OK) {
		size_t want = len - done, got = 0, sent = 0;

		if (want > __NET_SENDFILE_BUF)
			want = __NET_SENDFILE_BUF;
		rc = xtc_aio_pread(file_fd, buf, want, off + (int64_t)done,
		    &got);
		if (rc != XTC_OK || got == 0)
			break;
		rc = __net_send_all(sock, buf, got, &sent);
		done += sent;
#if XTC_DST_BUG(XTC_DST_BUG_SENDFILE_SHORT_EOF)
		if (got < want)
			break;   /* planted bug 266: a short read taken for EOF */
#endif
	}
	__os_free(buf);
	if (rc == XTC_OK)
		*out_n = done;
	return rc;
}

/* ---- zero-copy send (2.9) ---------------------------------------- */

/*
 * MSG_ZEROCOPY with its error-queue notifications: Linux 4.14 and later,
 * on the backends whose wait reports POLLERR for a registration that
 * asks for no readiness (epoll, poll, and io_uring, whose poll always
 * includes it).  select(2) does not, so the select backend copies.
 */
#if defined(__linux__) && defined(MSG_ZEROCOPY) && defined(SO_ZEROCOPY) && \
    (defined(XTC_IO_BACKEND_EPOLL) || defined(XTC_IO_BACKEND_POLL) || \
     defined(XTC_IO_BACKEND_URING)) && defined(__has_include)
/* The notification struct is in the kernel's UAPI headers, which a musl
 * toolchain may not ship: without them the send copies. */
#  if __has_include(<linux/errqueue.h>)
#    include <linux/errqueue.h>
#    define __NET_HAVE_MSG_ZC 1
#  endif
#endif
#if !defined(__NET_HAVE_MSG_ZC)
#  define __NET_HAVE_MSG_ZC 0
#endif

/* The most one zero-copy send pins.  The kernel charges pinned pages to
 * RLIMIT_MEMLOCK (8 MiB by default, per user, shared by every socket), and
 * refuses past it (ENOMEM from SEND_ZC, ENOBUFS from MSG_ZEROCOPY). */
#define __NET_ZC_PIECE     (1u << 20)
#define __NET_ZC_POLL_NS   (100LL * 1000000)    /* a wait's safety bound */

/*
 * Through io_uring's SEND_ZC, one SQE per piece: the fiber parks until
 * the kernel has released the piece (__xtc_aio_send_zc).  A piece the
 * kernel will not pin (ENOMEM: the memlock limit) is copied instead.
 * XTC_E_NOSYS, with *out_sent the bytes already sent, when the loop
 * cannot (off a loop fiber, another backend, an old kernel, a full SQ, a
 * socket that does not do zero copy): the caller sends the rest another
 * way.
 */
static int
__net_zc_uring(int fd, const uint8_t *buf, size_t len, size_t *out_sent)
{
	size_t sent = 0, n = 0;
	int res = 0, rc = XTC_OK;

	while (sent < len) {
		uint32_t want = len - sent > __NET_ZC_PIECE ? __NET_ZC_PIECE :
		    (uint32_t)(len - sent);

		if (__xtc_aio_send_zc(fd, buf + sent, want, &res) != XTC_OK) {
			rc = XTC_E_NOSYS;
			break;
		}
		if (res > 0) {
			sent += (size_t)res;
			continue;
		}
		if (res == -ENOMEM || res == -ENOBUFS) {
			rc = __net_send_all(fd, buf + sent, want, &n);
			sent += n;
			if (rc != XTC_OK)
				break;
			continue;
		}
		if (res == -EAGAIN) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0) {
				rc = XTC_E_IO;
				break;
			}
			continue;
		}
		if (res == -EINTR)
			continue;
		rc = res == -EOPNOTSUPP || res == -EINVAL ? XTC_E_NOSYS :
		    res == 0 ? XTC_E_IO : XTC_E_SYS(-res);
		break;
	}
	*out_sent = sent;
	return rc;
}

#if __NET_HAVE_MSG_ZC
/*
 * Take every entry off fd's error queue without waiting: each zero-copy
 * notification covers a range of send ids [ee_info, ee_data], counted
 * into *got.  0, or the errno another kind of entry carried.
 */
static int
__net_zc_drain(int fd, uint32_t *got)
{
	union {
		struct cmsghdr align;
		unsigned char buf[CMSG_SPACE(sizeof(struct sock_extended_err) +
		    sizeof(struct sockaddr_in6))];
	} cm;
	struct sock_extended_err ee;
	struct cmsghdr *c;
	struct msghdr mh;
	int err = 0;

	for (;;) {
		memset(&mh, 0, sizeof mh);
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof cm.buf;
		if (recvmsg(fd, &mh, MSG_ERRQUEUE | MSG_DONTWAIT) < 0)
			return err;
		for (c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c)) {
			if (!(c->cmsg_level == IPPROTO_IP &&
			    c->cmsg_type == IP_RECVERR) &&
			    !(c->cmsg_level == IPPROTO_IPV6 &&
			    c->cmsg_type == IPV6_RECVERR))
				continue;
			memcpy(&ee, CMSG_DATA(c), sizeof ee);
			if (ee.ee_origin == SO_EE_ORIGIN_ZEROCOPY)
				*got += ee.ee_data - ee.ee_info + 1u;
			else if (ee.ee_errno != 0)
				err = (int)ee.ee_errno;
		}
	}
}

/*
 * Park until the error queue (or a socket error) wants attention, with a
 * safety bound.  A wait the loop refused (another waiter holds the fd's
 * one registration) sleeps a millisecond instead of spinning.  Ready
 * with nothing queued means a socket error: read (and clear) it.
 */
static int
__net_zc_park(int fd, uint32_t *got)
{
	int64_t now = 0;
	uint32_t before = *got;
	int err, e = 0;
	socklen_t el = sizeof e;

	(void)__os_clock_mono(&now);
	if (__net_wait_ready(fd, XTC_IO_ERR, now + __NET_ZC_POLL_NS) ==
	    XTC_E_IO)
		(void)__xtc_fiber_sleep(1000000);
	if ((err = __net_zc_drain(fd, got)) != 0 || *got != before)
		return err;
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) != 0)
		return errno;
	return e;
}

/*
 * send(2) with MSG_ZEROCOPY, then wait until every send this call made
 * is notified: the kernel numbers each zero-copy send that took bytes,
 * and a notification names a range of those numbers.  A kill (or an
 * error) stops the sending, not the wait for what is already in flight:
 * returning earlier would hand the caller a buffer the card may still
 * read.  A connection that dies purges its queue, which notifies the
 * rest.  Masked so the kill unwinds only after the buffer is the
 * caller's again.
 */
static int
__net_zc_errq(int fd, const uint8_t *buf, size_t len, size_t *out_sent)
{
	uint32_t want = 0, got = 0;
	size_t sent = 0;
	int one = 1, err = 0;

	*out_sent = 0;
	if (setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof one) != 0)
		return XTC_E_NOSYS;
	(void)xtc_mask_enter();
	while (sent < len && err == 0 && !xtc_cancel_requested()) {
		size_t piece = len - sent > __NET_ZC_PIECE ? __NET_ZC_PIECE :
		    len - sent;
		ssize_t w = send(fd, buf + sent, piece,
		    MSG_ZEROCOPY | __NET_NOSIG);
		if (w > 0) {
			sent += (size_t)w;
			want++;
		} else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if ((err = __net_zc_drain(fd, &got)) == 0 &&
			    __net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0)
				err = EIO;
		} else if (w < 0 && errno == ENOBUFS && want != got) {
			err = __net_zc_park(fd, &got);   /* notifications free it */
		} else if (w < 0 && errno == ENOBUFS) {
			size_t n = 0;                    /* nothing to wait for: copy */
			if (__net_send_all(fd, buf + sent, piece, &n) != XTC_OK)
				err = errno != 0 ? errno : EIO;
			sent += n;
		} else if (w < 0 && errno != EINTR) {
			err = errno;
		}
	}
	if (err == 0 && sent < len)
		err = ECANCELED;
	while ((int32_t)(want - got) > 0) {
		int e = __net_zc_park(fd, &got);
		if (e != 0 && err == 0)
			err = e;
	}
	*out_sent = sent;
	(void)xtc_mask_leave();
	return err == 0 ? XTC_OK : XTC_E_SYS(err);
}
#endif

/* PUBLIC: int xtc_net_send_zc __P((int, const void *, size_t, size_t *)); */
/*
 * io_uring's SEND_ZC first, then MSG_ZEROCOPY, then a copying send: each
 * way that cannot take the socket answers XTC_E_NOSYS and leaves the rest
 * to the next.  Each finishes with its own bytes before the next starts,
 * so they can follow one another within a call.
 */
int
xtc_net_send_zc(int fd, const void *buf, size_t len, size_t *out_n)
{
	const uint8_t *p = buf;
	size_t done = 0, n = 0;
	int rc = XTC_E_NOSYS;

	if (out_n == NULL || fd < 0 || (buf == NULL && len > 0))
		return XTC_E_INVAL;
	if (!__xtc_sim_active()) {
		rc = __net_zc_uring(fd, p, len, &n);
		done += n;
#if __NET_HAVE_MSG_ZC
		if (rc == XTC_E_NOSYS) {
			rc = __net_zc_errq(fd, p + done, len - done, &n);
			done += n;
		}
#endif
	}
	if (rc == XTC_E_NOSYS) {
		rc = __net_send_all(fd, p + done, len - done, &n);
		done += n;
	}
	if (rc == XTC_OK)
		*out_n = done;
	return rc;
}

/* PUBLIC: int xtc_net_sendfile __P((int, int, int64_t, size_t, size_t *)); */
/*
 * The kernel path parks on EAGAIN and loops until len is sent or the
 * file ends.  Under the simulator it takes the copy, so the file read is
 * the sim's (its faults, its crash model) and no real socket wait leaks
 * into a seeded run beyond what xtc_net_send_frame already does.
 */
int
xtc_net_sendfile(int sock, int file_fd, int64_t off, size_t len,
    size_t *out_n)
{
#if __NET_HAVE_SENDFILE
	size_t done = 0;
#endif

	if (out_n == NULL || sock < 0 || file_fd < 0 || off < 0)
		return XTC_E_INVAL;
#if __NET_HAVE_SENDFILE
	if (__xtc_sim_active())
		return __net_sendfile_copy(sock, file_fd, off, len, out_n);
	while (done < len) {
		size_t want = len - done;
		int64_t r;

		/* Linux moves at most 0x7ffff000 bytes per call anyway. */
		if (want > (size_t)XTC_NET_IO_CHUNK)
			want = (size_t)XTC_NET_IO_CHUNK;
		r = __net_sendfile_once(sock, file_fd, off + (int64_t)done,
		    want);
		if (r > 0) {
			done += (size_t)r;
			continue;
		}
		if (r == 0)
			break;                      /* end of file */
		if (r != XTC_E_AGAIN)
			return (int)r;
		if (__net_wait_fd(sock, XTC_IO_WRITABLE, -1) != 0)
			return XTC_E_IO;
	}
	*out_n = done;
	return XTC_OK;
#else
	return __net_sendfile_copy(sock, file_fd, off, len, out_n);
#endif
}

/*
 * The deadline for finishing a frame already in flight, as against
 * waiting for a new one to start.  A caller's receive timeout answers
 * "how long do I wait for a message"; once part of a frame has been
 * read, abandoning the rest leaves the stream mid frame with no way to
 * put the bytes back, so the two need separate budgets.  One second is
 * far longer than any real socket needs for a frame of
 * XTC_XPROC_MSG_MAX, and only an error path asks for it.
 */
#define XTC_NET_DRAIN_NS  (1000LL * 1000 * 1000)

static int64_t
__net_frame_deadline(void)
{
	int64_t now = 0;

	(void)__os_clock_mono(&now);
	return now + XTC_NET_DRAIN_NS;
}

#if !defined(_WIN32)
#include <sys/uio.h>     /* struct iovec, sendmsg */
/* Payload pieces per frame: the prefix + 63 fit one 1 KiB on-stack
 * vector (fiber stacks are small), and every POSIX IOV_MAX is >= 16
 * (_XOPEN_IOV_MAX); Linux/BSD/macOS are 1024. */
#define __NET_FRAMEV_MAX  63

/* xtc_net_send_framev, until deadline_ns (xtc_clock_mono; < 0: none):
 * XTC_E_TIMEDOUT then, with part of the frame possibly sent. */
static int
__net_send_framev(int fd, const struct iovec *iov, int iovcnt,
    int64_t deadline_ns)
{
	struct iovec w[__NET_FRAMEV_MAX + 1];
	struct msghdr mh;
	uint8_t hdr[4];
	size_t len = 0, left;
	int i, rc, n = 1, at = 0;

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
			rc = __net_wait_ready(fd, XTC_IO_WRITABLE, deadline_ns);
			if (rc != XTC_OK)
				return rc == XTC_E_TIMEDOUT ? rc :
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

/* ---- frames that carry a file descriptor (2.5, report 27) --------- */

/*
 * Receive a descriptor close-on-exec.
 *
 * MSG_CMSG_CLOEXEC does it in the kernel, which is the only race-free
 * way: between a plain recvmsg and an fcntl another thread can fork and
 * exec, and the child inherits the descriptor.  Linux, FreeBSD, NetBSD,
 * OpenBSD and illumos have the flag; macOS does not, so there the fcntl
 * below is the best available and the window is real but small (and the
 * xproc channel's readers -- the child pump and the parent shadow -- do
 * not themselves fork).  Stated plainly rather than papered over.
 */
#if defined(MSG_CMSG_CLOEXEC)
#  define __NET_CMSG_CLOEXEC MSG_CMSG_CLOEXEC
#else
#  define __NET_CMSG_CLOEXEC 0
#endif

/*
 * Did a recvmsg that failed because the kernel could not install a
 * passed descriptor consume the bytes it was asked for?
 *
 * The kernels differ, and the frame reader has to know which it runs on,
 * because the failed call returns -1 and so no byte count.  Measured with
 * a plain socketpair and no libxtc, a receiver at RLIMIT_NOFILE, one
 * descriptor on a 7-byte segment
 * (.agent/p173/upstream/freebsd-scm-rights-emfile/repro.c):
 *
 *   Linux 6.12: no failure at all.  recvmsg returns the bytes with
 *     MSG_CTRUNC set and drops the descriptor.
 *   FreeBSD 15.1-RELEASE-p8: -1 EMFILE, the descriptor disposed of and
 *     every byte left queued, so the next read sees the same bytes as
 *     plain data.  (Before FreeBSD-SA-26:57.unix, 15.1-RELEASE-p2 and
 *     15.0-RELEASE-p12, the same call never returned; see
 *     xtc_xproc(3).)  XNU's soreceive_ctl() fails the same way, EMSGSIZE
 *     or EMFILE before any data is copied.
 *   illumos: -1 EMFILE, the descriptor freed, but sockfs had already
 *     copied the data into the caller's buffer and consumed it from the
 *     socket.  Asked for 1 byte it consumes exactly 1.
 *
 * So on illumos the reader takes a frame's first header byte on its own,
 * which makes the count a failed call consumed known (one), and elsewhere
 * it reads the same bytes again.
 */
#if defined(__sun) || defined(__illumos__)
#  define __NET_RIGHTS_FAIL_CONSUMES 1
#else
#  define __NET_RIGHTS_FAIL_CONSUMES 0
#endif

static inline void
__net_fd_cloexec(int fd)
{
#if !defined(MSG_CMSG_CLOEXEC)
	int fl = fcntl(fd, F_GETFD);   /* XTC_RAW_OK: fd flag, no allocation */
	if (fl >= 0)
		(void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
#else
	(void)fd;   /* the kernel already did it */
#endif
}

/* PUBLIC: int __xtc_net_send_frame_fd __P((int, const void *, size_t, int)); */
/*
 * One fd-marked frame: `len` payload bytes with `fd` attached to the
 * header.  The caller keeps fd (the kernel duplicates it into the
 * receiver).  XTC_E_INVAL for a bad argument, XTC_E_INTERNAL on a socket
 * error, XTC_OK when the whole frame has gone out.
 *
 * NB: the first sendmsg carries the ancillary data and must transfer at
 * least one byte for the kernel to pass the fd; the loop then sends the
 * rest plainly.  SCM_RIGHTS is not re-sent on a continuation, or the
 * receiver would get the descriptor twice.
 */
int
__xtc_net_send_frame_fd(int fd, const void *buf, size_t len, int pass_fd)
{
	union {
		struct cmsghdr align;
		unsigned char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct msghdr mh;
	struct iovec v[2];
	uint8_t hdr[4];
	uint32_t word;
	size_t left, at = 0;
	int n = 1, sent_fd = 0;

	/* Bit 31 is the marker, so the length must fit the low 31. */
	if (fd < 0 || pass_fd < 0 || (len > 0 && buf == NULL) ||
	    len >= XTC_NET_FRAME_FD_BIT)
		return XTC_E_INVAL;
	word = XTC_NET_FRAME_FD_BIT | (uint32_t)len;
	hdr[0] = (uint8_t)(word >> 24); hdr[1] = (uint8_t)(word >> 16);
	hdr[2] = (uint8_t)(word >> 8);  hdr[3] = (uint8_t)(word);
	v[0].iov_base = hdr;
	v[0].iov_len = 4;
	if (len > 0) {
		v[1].iov_base = (void *)(uintptr_t)buf;
		v[1].iov_len = len;
		n = 2;
	}
	for (left = len + 4; left > 0; ) {
		ssize_t r;
		memset(&mh, 0, sizeof mh);
		mh.msg_iov = v + at;
		mh.msg_iovlen = (size_t)(n - (int)at);
		if (!sent_fd) {
			struct cmsghdr *c;
			memset(&cm, 0, sizeof cm);
			mh.msg_control = cm.buf;
			mh.msg_controllen = sizeof cm.buf;
			c = CMSG_FIRSTHDR(&mh);
			c->cmsg_level = SOL_SOCKET;
			c->cmsg_type = SCM_RIGHTS;
			c->cmsg_len = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
			mh.msg_controllen = c->cmsg_len;
		}
		r = sendmsg(fd, &mh, __NET_NOSIG);
		if (r > 0) {
			size_t done = (size_t)r;
			sent_fd = 1;   /* the descriptor has gone with it */
			left -= done;
			while (done > 0) {
				if (done >= v[at].iov_len) {
					done -= v[at++].iov_len;
				} else {
					v[at].iov_base =
					    (char *)v[at].iov_base + done;
					v[at].iov_len -= done;
					done = 0;
				}
			}
			continue;
		}
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			/*
			 * EAGAIN on an fd-carrying sendmsg, and why this does
			 * NOT wait for writability the way every other send
			 * loop in this file does.
			 *
			 * An AF_UNIX socket caps how many SCM_RIGHTS
			 * descriptors may be IN FLIGHT -- sent but not yet
			 * received -- separately from its byte buffer.
			 * Measured on Linux 6.12 with a plain socketpair and
			 * no libxtc: the 279th in-flight descriptor fails with
			 * EAGAIN WHILE THE SOCKET IS WRITABLE.  So waiting for
			 * writability answers a question that is already
			 * "yes": the wait returns at once, the send fails
			 * again, and only the receiver TAKING descriptors ever
			 * clears it.
			 *
			 * So report XTC_E_AGAIN and let the caller pace
			 * itself.  Safe only while NOTHING of the frame has
			 * gone out -- which is the case here, since the
			 * descriptor rides with the first byte, so an EAGAIN
			 * before any progress means the whole frame was
			 * refused.  Once bytes ARE on the wire, abandoning the
			 * frame would desync the stream, so from then on this
			 * waits for writability as the plain path does (and by
			 * then the fd is already across, so the in-flight cap
			 * is no longer the reason it would block).
			 */
			if (!sent_fd)
				return XTC_E_AGAIN;
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0)
				return XTC_E_INTERNAL;
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
}

/*
 * Read and discard the `len` payload bytes of a frame whose header has
 * already been taken, so the stream is left positioned at the NEXT
 * frame's header.  Returns 0 when the whole payload is gone, non-zero
 * when it is not, in which case the caller must report the channel as
 * out of step rather than claim it recovered.
 */
static int
__net_drain_frame(int fd, size_t len)
{
	char sink[512];
	int64_t deadline = __net_frame_deadline();

	while (len > 0) {
		ssize_t r = recv(fd, sink,
		    len > sizeof sink ? sizeof sink : len, 0);
		if (r > 0) { len -= (size_t)r; continue; }
		if (r == 0) return -1;                   /* peer closed */
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (__net_wait_fd(fd, XTC_IO_READABLE, deadline) != 0)
				return -1;
			continue;
		}
		if (r < 0 && errno == EINTR) continue;
		return -1;
	}
	return 0;
}

/*
 * Give up on one frame whose header has been taken, leaving the stream
 * at the next frame's header: close the descriptor nobody will receive,
 * drain the payload, and report `rc`.  A drain that cannot finish
 * downgrades the answer to XTC_E_RANGE, since the caller must then stop
 * reading rather than trust the next header.
 */
static int
__net_frame_lose(int fd, size_t len, int got, int rc)
{
	if (got >= 0) (void)close(got);
	if (len > 0 && __net_drain_frame(fd, len) != 0)
		return XTC_E_RANGE;
	return rc;
}

/* PUBLIC: int __xtc_net_recv_frame_fd __P((int, void **, size_t *, size_t, int64_t, int *)); */
/*
 * xtc_net_recv_frame that also collects an SCM_RIGHTS descriptor.
 * *out_fd is the received descriptor, or -1 for a plain frame; it is
 * close-on-exec.  Codes are xtc_net_recv_frame's, plus XTC_E_IO when the
 * ancillary data was truncated (MSG_CTRUNC: the descriptor is lost, and
 * whatever did arrive is closed before returning).
 *
 * Three protocol hazards, all handled here rather than by the callers:
 *   - a descriptor on a frame NOT marked as carrying one is a protocol
 *     violation; it is closed and the frame is refused (XTC_E_IO).
 *   - a marked frame with no descriptor is likewise refused, so a caller
 *     never sees a message whose fd silently became -1.
 *   - the header read may be short.  recvmsg collects the ancillary data
 *     with the FIRST segment, so the fd is kept across the rest of the
 *     header loop; the payload is read with plain recv, which cannot
 *     carry ancillary data at all.
 *
 * WHICH CODES LEAVE THE STREAM USABLE.  XTC_E_IO and XTC_E_NOMEM are
 * RECOVERABLE: the frame is lost but the channel is left at the next
 * frame's header, so a caller may go on reading.  That matters because
 * the header is consumed before either can be decided, and the kernel
 * does not take the payload with it: measured on Linux 6.12 against a
 * receiver at RLIMIT_NOFILE, recvmsg reports MSG_CTRUNC and still
 * returns the data segment it was asked for, leaving the rest of the
 * frame queued.  So both paths DRAIN the payload before returning, and
 * if the drain cannot finish they return XTC_E_RANGE instead -- the
 * channel really is out of step then, and XTC_E_RANGE is the code every
 * reader here treats as fatal.
 *
 * XTC_E_RANGE (a length past max_len) and XTC_E_INTERNAL are terminal
 * and drain nothing: an over-cap length came from a peer already out of
 * step, so reading that many bytes would be obeying it.
 *
 * A kernel that reports the descriptor it could not install as a FAILED
 * recvmsg (EMFILE, or macOS's EMSGSIZE) rather than as MSG_CTRUNC is the
 * same lost descriptor, and gets the same XTC_E_IO: the header read goes
 * on and the payload is drained.  See __NET_RIGHTS_FAIL_CONSUMES for what
 * each kernel leaves in the socket.
 */
int
__xtc_net_recv_frame_fd(int fd, void **out, size_t *out_len, size_t max_len,
                        int64_t timeout_ns, int *out_fd)
{
	union {
		struct cmsghdr align;
		unsigned char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct msghdr mh;
	struct iovec v;
	uint8_t hdr[4];
	uint8_t *frame;
	size_t off, len;
	uint32_t word;
	int64_t deadline = -1;
	int got = -1, marked, ctrunc = 0;

	if (fd < 0 || out == NULL || out_len == NULL || out_fd == NULL)
		return XTC_E_INVAL;
	*out = NULL; *out_len = 0; *out_fd = -1;
	if (timeout_ns >= 0) {
		int64_t now = 0;
		(void)__os_clock_mono(&now);
		deadline = now + timeout_ns;
	}
	for (off = 0; off < 4; ) {
		struct cmsghdr *c;
		ssize_t r;

		v.iov_base = hdr + off;
		/* A descriptor rides on a frame's first byte (the sender
		 * attaches it to the first segment), so that is the read
		 * whose failure must have a known count. */
		v.iov_len = (__NET_RIGHTS_FAIL_CONSUMES && off == 0) ? 1 : 4 - off;
		memset(&mh, 0, sizeof mh);
		mh.msg_iov = &v;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof cm.buf;
		r = recvmsg(fd, &mh, __NET_CMSG_CLOEXEC);
		if (r > 0) {
			if ((mh.msg_flags & MSG_CTRUNC) != 0) {
				/* The kernel dropped ancillary data (no room,
				 * or a descriptor it could not install).  The
				 * descriptor is gone, so this frame cannot be
				 * delivered -- but finish the header first, so
				 * its length is known and the payload can be
				 * drained below.  Ancillary data arrives with a
				 * datagram boundary of its own, so continuing
				 * the header read cannot pull in a later
				 * frame's descriptor unnoticed: the flag stays
				 * set and any further descriptor is closed. */
				if (got >= 0) (void)close(got);
				got = -1;
				ctrunc = 1;
			}
			for (c = CMSG_FIRSTHDR(&mh); c != NULL;
			     c = CMSG_NXTHDR(&mh, c)) {
				int extra;
				if (c->cmsg_level != SOL_SOCKET ||
				    c->cmsg_type != SCM_RIGHTS ||
				    c->cmsg_len != CMSG_LEN(sizeof(int)))
					continue;
				memcpy(&extra, CMSG_DATA(c), sizeof extra);
				/* One descriptor per message; a second is the
				 * peer out of step.  Keep the first. */
				if (got < 0 && !ctrunc) {
					got = extra;
					__net_fd_cloexec(got);
				} else if (extra >= 0) {
					(void)close(extra);
				}
			}
			off += (size_t)r;
			continue;
		}
		if (r == 0) {                          /* peer closed */
			if (got >= 0) (void)close(got);
			return XTC_E_INVAL;
		}
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			/* Nothing read yet: the caller's timeout governs, and
			 * XTC_E_AGAIN leaves the channel exactly as it was.
			 * Part way through the header there is no such
			 * position to return to, so finish it on the frame
			 * deadline instead of handing back a stream a retry
			 * would misparse. */
			if (__net_wait_fd(fd, XTC_IO_READABLE,
			    off == 0 ? deadline : __net_frame_deadline()) != 0) {
				if (got >= 0) (void)close(got);
				return off == 0 ? XTC_E_AGAIN : XTC_E_RANGE;
			}
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && (errno == EMFILE || errno == EMSGSIZE)) {
			/* The kernel could not install the descriptor and has
			 * disposed of it: MSG_CTRUNC by another name.  On
			 * illumos the one byte asked for was consumed into
			 * hdr[off]; elsewhere nothing was, and the next read
			 * returns the same bytes without the descriptor. */
			if (got >= 0) (void)close(got);
			got = -1;
			ctrunc = 1;
			off += __NET_RIGHTS_FAIL_CONSUMES;
			continue;
		}
		if (got >= 0) (void)close(got);
		return XTC_E_INTERNAL;
	}
	word = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
	       ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
	marked = (word & XTC_NET_FRAME_FD_BIT) != 0;
	len = (size_t)(word & ~XTC_NET_FRAME_FD_BIT);
	/* An over-cap length is terminal and drains nothing: it came from a
	 * peer already out of step, so reading that many bytes would be
	 * obeying it. */
	if (max_len > 0 && len > max_len) {
		if (got >= 0) (void)close(got);
		return XTC_E_RANGE;
	}
	if (ctrunc)
		return __net_frame_lose(fd, len, got, XTC_E_IO);
	/* A descriptor and the marker must agree: either both or neither. */
	if (marked != (got >= 0))
		return __net_frame_lose(fd, len, got, XTC_E_IO);
	if (len == 0) {
		*out_fd = got;
		return XTC_OK;                   /* a descriptor on its own */
	}
	if (__os_malloc(len, (void **)&frame) != XTC_OK)
		return __net_frame_lose(fd, len, got, XTC_E_NOMEM);
	for (off = 0; off < len; ) {
		ssize_t r = recv(fd, (char *)frame + off,
		    __net_io_chunk(len - off), 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r == 0) {
			__os_free(frame);
			if (got >= 0) (void)close(got);
			return XTC_E_INVAL;
		}
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			/* The header is already consumed, so the caller's
			 * timeout is no longer the right budget: giving up
			 * here would leave the stream mid frame.  Finish the
			 * payload on the frame deadline, and report the
			 * channel out of step if even that is not enough. */
			if (__net_wait_fd(fd, XTC_IO_READABLE,
			    __net_frame_deadline()) != 0) {
				__os_free(frame);
				if (got >= 0) (void)close(got);
				return XTC_E_RANGE;
			}
			continue;
		}
		if (r < 0 && errno == EINTR) continue;
		__os_free(frame);
		if (got >= 0) (void)close(got);
		return XTC_E_INTERNAL;
	}
	*out = frame;
	*out_len = len;
	*out_fd = got;
	return XTC_OK;
}
#endif /* !_WIN32 */

/* PUBLIC: int __xtc_net_send_frame_deadline __P((int, const void *, size_t, int64_t)); */
/*
 * xtc_net_send_frame that gives up at deadline_ns (xtc_clock_mono;
 * < 0: never) with XTC_E_TIMEDOUT.  NB: part of the frame may have been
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
	int rc;
	if (fd < 0 || (len > 0 && buf == NULL) || len > 0xFFFFFFFFu)
		return XTC_E_INVAL;
	hdr[0] = (uint8_t)(len >> 24); hdr[1] = (uint8_t)(len >> 16);
	hdr[2] = (uint8_t)(len >> 8);  hdr[3] = (uint8_t)(len);
	for (off = 0; off < 4; ) {
		ssize_t w = send(fd, (const char *)hdr + off, (int)(4 - off),
		    __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && __net_would_block()) {
			rc = __net_wait_ready(fd, XTC_IO_WRITABLE, deadline_ns);
			if (rc != XTC_OK)
				return rc == XTC_E_TIMEDOUT ? rc :
				                              XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && __net_interrupted()) continue;
		return XTC_E_INTERNAL;
	}
	for (off = 0; off < len; ) {
		ssize_t w = send(fd, (const char *)p + off,
		    __net_io_chunk(len - off), __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && __net_would_block()) {
			rc = __net_wait_ready(fd, XTC_IO_WRITABLE, deadline_ns);
			if (rc != XTC_OK)
				return rc == XTC_E_TIMEDOUT ? rc :
				                              XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && __net_interrupted()) continue;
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

/* PUBLIC: int __xtc_net_frame_marked __P((const uint8_t *, size_t *)); */
/*
 * Split a received 4-byte frame header into the marker and the length:
 * 1 if the frame carries a descriptor, 0 if it is an ordinary one.  The
 * one place the marker's position is decoded, so a reader that does its
 * own header read (the Windows control-socket reader thread, which must
 * block on recv rather than park) agrees with xtc_net_recv_frame by
 * construction rather than by a copied constant.
 */
int
__xtc_net_frame_marked(const uint8_t *hdr, size_t *out_len)
{
	uint32_t word = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
	                ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];

	*out_len = (size_t)(word & ~XTC_NET_FRAME_FD_BIT);
	return (word & XTC_NET_FRAME_FD_BIT) != 0;
}

#if defined(_WIN32)
/*
 * The Windows half of the fd-carrying frame (2.5, report 27).
 *
 * Winsock has no ancillary data, so there is nothing to attach a
 * descriptor to: the handle (or the WSAPROTOCOL_INFOW a socket needs)
 * travels in the PAYLOAD, marshalled by src/orc/xproc.c, and all this
 * layer does is set and report the marker bit so the two frame kinds are
 * told apart before the payload is parsed.  Same marker as POSIX, so the
 * wire's shape is one rule on both platforms even though what follows the
 * header is not.
 */

/* PUBLIC: int __xtc_net_send_frame_marked __P((int, const void *, size_t)); */
int
__xtc_net_send_frame_marked(int fd, const void *buf, size_t len)
{
	uint8_t hdr[4];
	uint32_t word;
	const uint8_t *p = (const uint8_t *)buf;
	size_t off;

	if (fd < 0 || (len > 0 && buf == NULL) || len >= XTC_NET_FRAME_FD_BIT)
		return XTC_E_INVAL;
	word = XTC_NET_FRAME_FD_BIT | (uint32_t)len;
	hdr[0] = (uint8_t)(word >> 24); hdr[1] = (uint8_t)(word >> 16);
	hdr[2] = (uint8_t)(word >> 8);  hdr[3] = (uint8_t)(word);
	for (off = 0; off < 4; ) {
		ssize_t w = send(fd, (const char *)hdr + off, (int)(4 - off),
		    __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && __net_would_block()) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0)
				return XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && __net_interrupted()) continue;
		return XTC_E_INTERNAL;
	}
	for (off = 0; off < len; ) {
		ssize_t w = send(fd, (const char *)p + off,
		    __net_io_chunk(len - off), __NET_NOSIG);
		if (w > 0) { off += (size_t)w; continue; }
		if (w < 0 && __net_would_block()) {
			if (__net_wait_fd(fd, XTC_IO_WRITABLE, -1) != 0)
				return XTC_E_INTERNAL;
			continue;
		}
		if (w < 0 && __net_interrupted()) continue;
		return XTC_E_INTERNAL;
	}
	return XTC_OK;
}
#endif /* _WIN32 */

#if defined(_WIN32)
/* How often __net_win_wait_readable polls. */
#define __NET_WIN_POLL_STEP_NS  (1000LL * 1000)

/*
 * Wait until fd is readable or the absolute deadline_ns (xtc_clock_mono;
 * < 0: forever) passes: 0 when it is readable, -1 at the deadline or if
 * the poll failed.
 *
 * Unlike __net_wait_fd this never registers fd with the loop.  Its one
 * caller is the xproc parent's shadow proc, which reads the control
 * socket while another proc may be parked on the same socket's
 * writability in xtc_xproc_send, and the IOCP backend takes one
 * registration per socket.  So it polls with a zero timeout and sleeps
 * the fiber a step between polls (off a fiber, the thread).
 */
static int
__net_win_wait_readable(int fd, int64_t deadline_ns)
{
	WSAPOLLFD p;
	int64_t now = 0, step;
	int r;

	for (;;) {
		p.fd = (SOCKET)fd;
		p.events = POLLIN;
		p.revents = 0;
		r = WSAPoll(&p, 1, 0);
		if (r > 0)
			return 0;
		if (r < 0 && WSAGetLastError() != WSAEINTR)
			return -1;
		step = __NET_WIN_POLL_STEP_NS;
		if (deadline_ns >= 0) {
			(void)__os_clock_mono(&now);
			if (now >= deadline_ns)
				return -1;
			if (deadline_ns - now < step)
				step = deadline_ns - now;
		}
		(void)__xtc_fiber_sleep(step);
	}
}

/* PUBLIC: int __xtc_net_recv_frame_mark __P((int, void **, size_t *, size_t, int64_t, int *)); */
/*
 * xtc_net_recv_frame that also reports the marker: *out_marked is 1 when
 * the frame carried a descriptor's marshalling (the Windows shape -- see
 * the marker comment above).  Needed because xtc_net_recv_frame's own
 * length check would refuse a marked frame outright: the marker makes the
 * length word look like ~2 GiB, which is deliberate for a reader that
 * does NOT know about descriptors, and useless for one that does.
 *
 * Implemented as a header read here rather than a flag threaded through
 * xtc_net_recv_frame, so the plain path keeps the shape (and the
 * published behaviour) it has always had.
 */
int
__xtc_net_recv_frame_mark(int fd, void **out, size_t *out_len, size_t max_len,
                          int64_t timeout_ns, int *out_marked)
{
	uint8_t hdr[4];
	uint8_t *frame;
	size_t off, len;
	int64_t deadline = -1;

	if (fd < 0 || out == NULL || out_len == NULL || out_marked == NULL)
		return XTC_E_INVAL;
	*out = NULL; *out_len = 0; *out_marked = 0;
	if (timeout_ns >= 0) {
		int64_t now = 0;
		(void)__os_clock_mono(&now);
		deadline = now + timeout_ns;
	}
	for (off = 0; off < 4; ) {
		ssize_t r = recv(fd, (char *)hdr + off, (int)(4 - off), 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r == 0) return XTC_E_INVAL;        /* peer closed */
		if (r < 0 && __net_would_block()) {
			/* As __xtc_net_recv_frame_fd: the caller's timeout
			 * until the first byte, then the frame deadline. */
			if (__net_win_wait_readable(fd, off == 0 ? deadline :
			    __net_frame_deadline()) != 0)
				return off == 0 ? XTC_E_AGAIN : XTC_E_RANGE;
			continue;
		}
		if (r < 0 && __net_interrupted()) continue;
		return XTC_E_INTERNAL;
	}
	*out_marked = __xtc_net_frame_marked(hdr, &len);
	if (max_len > 0 && len > max_len) return XTC_E_RANGE;
	if (len == 0) return XTC_OK;
	if (__os_malloc(len, (void **)&frame) != XTC_OK) return XTC_E_NOMEM;
	for (off = 0; off < len; ) {
		ssize_t r = recv(fd, (char *)frame + off,
		    __net_io_chunk(len - off), 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r == 0) { __os_free(frame); return XTC_E_INVAL; }
		if (r < 0 && __net_would_block()) {
			if (__net_win_wait_readable(fd,
			    __net_frame_deadline()) != 0) {
				__os_free(frame);
				return XTC_E_RANGE;
			}
			continue;
		}
		if (r < 0 && __net_interrupted()) continue;
		__os_free(frame);
		return XTC_E_INTERNAL;
	}
	*out = frame;
	*out_len = len;
	return XTC_OK;
}
#endif /* _WIN32 */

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
		if (r < 0 && __net_would_block()) {
			if (__net_wait_fd(fd, XTC_IO_READABLE, deadline) != 0)
				return timeout_ns == 0 ? XTC_E_AGAIN :
				                         XTC_E_TIMEDOUT;
			continue;
		}
		if (r < 0 && __net_interrupted()) continue;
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
		if (r < 0 && __net_would_block()) {
			if (__net_wait_fd(fd, XTC_IO_READABLE, deadline) != 0) {
				__os_free(frame);
				return timeout_ns == 0 ? XTC_E_AGAIN :
				                         XTC_E_TIMEDOUT;
			}
			continue;
		}
		if (r < 0 && __net_interrupted()) continue;
		__os_free(frame);
		return XTC_E_INTERNAL;
	}
	*out = frame;
	*out_len = len;
	return XTC_OK;
}
