/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/thrd_wait.c
 *	xtc_thrd_wait: a plain OS thread (one that runs no loop) waits for
 *	any of a set of fds and xtc_notify signals, with a timeout.  See
 *	xtc_thread(3).
 *
 *	Each waiting thread owns a wake channel, made on its first wait and
 *	closed when it exits (__os_thread_atexit): an eventfd on Linux, a
 *	non-blocking pipe elsewhere on POSIX, a loopback UDP socket pair
 *	on Windows (so WSAPoll can watch it with the sockets).  The wait:
 *
 *	  1. registers a waiter record on every notify of the set (under
 *	     the notify's lock), taking a stored signal at once if one is
 *	     there;
 *	  2. polls the fds plus the wake channel (poll(2), WSAPoll);
 *	  3. unregisters from every notify and drains the channel.
 *
 *	xtc_notify_signal (sync.c) hands a signal it cannot give a parked
 *	fiber to the oldest registered thread waiter: it marks the record
 *	granted and writes the waiter's channel, so the signal is consumed
 *	by exactly one wait, as xtc_notify_wait's would be.  A record
 *	granted between the poll and the unregister counts for this wait
 *	(the signal is not lost and not given twice).  A fiber waiter still
 *	comes first, as before.
 *
 *	poll(2) is used on every POSIX backend: the set is small, the
 *	thread is not a loop, and one code path is the same under epoll,
 *	io_uring, kqueue, event ports and the poll fallback.  ppoll where
 *	the platform has it, so a timeout keeps its nanoseconds.
 */

/* ppoll: glibc's _GNU_SOURCE, illumos's __EXTENSIONS__, and on
 * FreeBSD POSIX 2024 (xtc_int.h's _XOPEN_SOURCE 700 is 2008). */
#if defined(__linux__)
#define _GNU_SOURCE
#elif (defined(__sun) || defined(__illumos__)) && !defined(__EXTENSIONS__)
#define __EXTENSIONS__
#elif defined(__FreeBSD__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 800
#endif

#include "xtc_int.h"
#include "preempt_int.h"
#include "sim_int.h"
#include "xtc_io.h"
#include "xtc_sync.h"
#include "xtc_thread.h"
#include "sync_int.h"
#include "coro_int.h" /* __xtc_current_task */

#include <errno.h>
#include <limits.h>
#include <time.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/eventfd.h>
#endif
#endif


/* The calling thread's wake channel. */
struct wake_chan {
#if defined(_WIN32)
	SOCKET rd, wr;
#else
	int rd, wr; /* rd == wr for an eventfd */
#endif
};

static XTC_THREAD_LOCAL struct wake_chan *g_chan;

#define TW_MAX 1024 /* items per wait */

static void
chan_close(void *arg)
{
	struct wake_chan *c = arg;

#if defined(_WIN32)
	(void)closesocket(c->rd);
	(void)closesocket(c->wr);
#else
	(void)close(c->rd);
	if (c->wr != c->rd)
		(void)close(c->wr);
#endif
	__os_free(c);
}

#if defined(_WIN32)
/* Winsock, once per process and never cleaned up (as io_net.c).  A
 * call_once, so a second waiter blocks until the first's WSAStartup has
 * returned, and no waiter thread adds a reference of its own. */
static __os_once_t g_wsa_once = XTC_OS_ONCE_INIT;

static void
chan_wsa_init(void)
{
	WSADATA wsa;

	(void)WSAStartup(MAKEWORD(2, 2), &wsa);
}

/* Two connected loopback UDP sockets: a datagram on wr makes rd
 * readable for WSAPoll.  WSASocketW, not socket(), for
 * WSA_FLAG_NO_HANDLE_INHERIT: the POSIX side of this function sets
 * CLOEXEC on both ends (EFD_CLOEXEC, FD_CLOEXEC), and a child that
 * inherited a thread's wake channel would hold it open past the thread's
 * exit.  WSA_FLAG_OVERLAPPED is what plain socket() implies. */
static int
chan_open_os(struct wake_chan *c)
{
	struct sockaddr_in a;
	int len = sizeof a;
	u_long nb = 1;

	(void)__os_call_once(&g_wsa_once, chan_wsa_init);
	c->rd = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0,
	    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	c->wr = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0,
	    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
	if (c->rd == INVALID_SOCKET || c->wr == INVALID_SOCKET)
		goto fail;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(c->rd, (struct sockaddr *)&a, sizeof a) != 0 ||
	    getsockname(c->rd, (struct sockaddr *)&a, &len) != 0 ||
	    connect(c->wr, (struct sockaddr *)&a, sizeof a) != 0 ||
	    ioctlsocket(c->rd, FIONBIO, &nb) != 0 ||
	    ioctlsocket(c->wr, FIONBIO, &nb) != 0)
		goto fail;
	return XTC_OK;
fail:
	if (c->rd != INVALID_SOCKET)
		(void)closesocket(c->rd);
	if (c->wr != INVALID_SOCKET)
		(void)closesocket(c->wr);
	return XTC_E_IO;
}
#else
static int
chan_open_os(struct wake_chan *c)
{
#if defined(__linux__)
	c->rd = c->wr = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	return c->rd >= 0 ? XTC_OK : XTC_E_SYS(errno);
#else
	int p[2], i;

	if (pipe(p) != 0)
		return XTC_E_SYS(errno);
	for (i = 0; i < 2; i++)
		if (fcntl(p[i], F_SETFL, fcntl(p[i], F_GETFL) | O_NONBLOCK) ||
		    fcntl(p[i], F_SETFD, FD_CLOEXEC)) {
			(void)close(p[0]);
			(void)close(p[1]);
			return XTC_E_SYS(errno);
		}
	c->rd = p[0];
	c->wr = p[1];
	return XTC_OK;
#endif
}
#endif

/* The calling thread's channel, made on first use. */
static int
chan_get(struct wake_chan **out)
{
	struct wake_chan *c = g_chan;
	int rc;

	if (c == NULL) {
		if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK)
			return rc;
		if ((rc = chan_open_os(c)) != XTC_OK) {
			__os_free(c);
			return rc;
		}
		if ((rc = __os_thread_atexit(chan_close, c)) != XTC_OK) {
			chan_close(c);
			return rc;
		}
		g_chan = c;
	}
	*out = c;
	return XTC_OK;
}

#if !defined(_WIN32)
/*
 * In a forked child that closes its parent's descriptors: the channel
 * goes with them, and the child reuses its number, which a later wait
 * would poll and read.  The next wait makes another.
 *
 * PUBLIC: void __xtc_thrd_wait_forked __P((void));
 */
void
__xtc_thrd_wait_forked(void)
{
	if (g_chan != NULL) {
		g_chan->rd = g_chan->wr = -1; /* for chan_close */
		g_chan = NULL;
	}
}
#endif

/* Make the channel readable (any thread). */
static void
chan_kick(struct wake_chan *c)
{
#if defined(_WIN32)
	char b = 1;
	(void)send(c->wr, &b, 1, 0);
#elif defined(__linux__)
	uint64_t one = 1;
	ssize_t r;
	do {
		r = write(c->wr, &one, sizeof one);
	} while (r < 0 && errno == EINTR);
#else
	char b = 1;
	ssize_t r;
	do {
		r = write(c->wr, &b, 1);
	} while (r < 0 && errno == EINTR);
#endif
}

/* Empty the channel (the owning thread). */
static void
chan_drain(struct wake_chan *c)
{
	char buf[64];

#if defined(_WIN32)
	while (recv(c->rd, buf, sizeof buf, 0) > 0)
		;
#else
	while (read(c->rd, buf, sizeof buf) > 0)
		;
#endif
}

/* A waiter record; its first member is the link sync.c keeps on a
 * notify (sync_int.h), so sync.c's pointer is the record's. */
struct tw_rec {
	struct __xtc_thrd_waiter link; /* first: see above */
	struct wake_chan *chan;
	int granted; /* set by the signal that chose it */
};

/* sync_int.h: sync.c calls this, under the notify's lock. */
void
__xtc_thrd_waiter_grant(struct __xtc_thrd_waiter *l)
{
	struct tw_rec *w = (struct tw_rec *)(void *)l;

	xtc_atomic_store_i32(&w->granted, 1, xtc_mo_release);
	chan_kick(w->chan);
}

#if defined(_WIN32)
typedef WSAPOLLFD tw_pollfd;
#else
typedef struct pollfd tw_pollfd;
#endif

/*
 * The wait's clock.  The calling thread is a plain OS thread, never the
 * simulator's (xtc_thrd_wait refuses that one in every build, before
 * any read: a host-clock read there trips the guard), and its wait is
 * in the kernel, outside the seed.  So its timeout is real time, read
 * from the host's monotonic clock even while a simulation runs on
 * another thread and the virtual clock is on.  __os_clock_mono would
 * follow the frozen virtual time there and never let the deadline
 * pass.
 */
static int64_t
tw_now(void)
{
	int64_t now = 0;

	(void)__os_clock_host(&now);
	return now;
}

/* ns left until `deadline` (host mono ns): -1 none, 0 passed. */
static int64_t
tw_left(int64_t deadline)
{
	int64_t now;

	if (deadline < 0)
		return -1;
	now = tw_now();
	return now >= deadline ? 0 : deadline - now;
}

/*
 * poll the set for at most ns (-1: no limit).  ppoll keeps the ns where
 * the platform has it (Linux, FreeBSD; illumos's sleeps to the clock
 * tick); poll and WSAPoll round up to whole milliseconds.
 */
static int
tw_poll(tw_pollfd *pf, int n, int64_t ns)
{
#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun) || \
    defined(__illumos__)
	struct timespec ts;

	if (ns < 0)
		return ppoll(pf, (nfds_t)n, NULL, NULL);
	ts.tv_sec = (time_t)(ns / 1000000000LL);
	ts.tv_nsec = (long)(ns % 1000000000LL);
	return ppoll(pf, (nfds_t)n, &ts, NULL);
#else
	int64_t ms = ns < 0 ? -1 : (ns + 999999) / 1000000;

	if (ms > INT_MAX)
		ms = INT_MAX;
#if defined(_WIN32)
	return WSAPoll(pf, (ULONG)n, (int)ms);
#else
	return poll(pf, (nfds_t)n, (int)ms);
#endif
#endif
}

static int
tw_check(const xtc_wait_item_t *items, int n)
{
	int i;

	if (n < 1 || n > TW_MAX || items == NULL)
		return XTC_E_INVAL;
	for (i = 0; i < n; i++) {
		if (items[i].kind == XTC_WAIT_FD) {
			if (items[i].fd < 0 ||
			    (items[i].events &
			        ~(XTC_IO_READABLE | XTC_IO_WRITABLE)) != 0 ||
			    items[i].events == 0)
				return XTC_E_INVAL;
		} else if (items[i].kind != XTC_WAIT_NOTIFY ||
		    items[i].notify == NULL) {
			return XTC_E_INVAL;
		}
	}
	return XTC_OK;
}

/* Fill revents of the fd items from the poll result; count them. */
static int
tw_fd_results(xtc_wait_item_t *items, int n, const tw_pollfd *pf)
{
	int i, k = 0, ready = 0;

	for (i = 0; i < n; i++) {
		short r;
		if (items[i].kind != XTC_WAIT_FD)
			continue;
		r = pf[k++].revents;
		items[i].revents = 0;
		if (r & POLLIN)
			items[i].revents |= XTC_IO_READABLE;
		if (r & POLLOUT)
			items[i].revents |= XTC_IO_WRITABLE;
		if (r & POLLHUP)
			items[i].revents |= XTC_IO_HUP;
		if (r & (POLLERR | POLLNVAL))
			items[i].revents |= XTC_IO_ERR;
		ready += items[i].revents != 0;
	}
	return ready;
}

int
xtc_thrd_wait(xtc_wait_item_t *items, int n, int64_t timeout_ns, int *out_ready)
{
	struct tw_rec *w = NULL;
	struct wake_chan *c;
	tw_pollfd *pf = NULL;
	int64_t deadline = -1, now = 0;
	int rc, i, k, nfd = 0, ready = 0, pr;

	if (out_ready != NULL)
		*out_ready = 0;
	if ((rc = tw_check(items, n)) != XTC_OK)
		return rc;
	if (__xtc_current_task() != NULL || __xtc_sim_offloop_wait() ||
	    __xtc_sim_thread())
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_thrd_wait",
		    "THREAD");
	if ((rc = chan_get(&c)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc((size_t)n + 1, sizeof *pf, (void **)&pf)) !=
	    XTC_OK)
		return rc;
	if ((rc = __os_calloc((size_t)n, sizeof *w, (void **)&w)) != XTC_OK) {
		__os_free(pf);
		return rc;
	}
	if (timeout_ns > 0) {
		now = tw_now();
		deadline =
		    timeout_ns > INT64_MAX - now ? INT64_MAX : now + timeout_ns;
	} else if (timeout_ns == 0) {
		deadline = 0;
	}

	/* 1. Register on the notifies; a stored signal is taken now. */
	for (i = 0; i < n; i++) {
		items[i].revents = 0;
		if (items[i].kind != XTC_WAIT_NOTIFY)
			continue;
		w[i].chan = c;
		if (__xtc_notify_thrd_add(items[i].notify, &w[i].link))
			items[i].revents = 1;
		ready += items[i].revents != 0;
	}

	/* 2. Poll the fds and the channel (at once if a notify fired). */
	for (i = 0; i < n; i++)
		if (items[i].kind == XTC_WAIT_FD) {
			pf[nfd].fd = items[i].fd;
			pf[nfd].events = (short)((items[i].events &
			                                     XTC_IO_READABLE ?
			                                 POLLIN :
			                                 0) |
			    (items[i].events & XTC_IO_WRITABLE ? POLLOUT : 0));
			nfd++;
		}
	pf[nfd].fd = c->rd;
	pf[nfd].events = POLLIN;
	for (;;) {
		pr = tw_poll(pf, nfd + 1, ready > 0 ? 0 : tw_left(deadline));
		if (pr < 0) {
#if defined(_WIN32)
			rc = XTC_E_IO;
#else
			if (errno == EINTR)
				continue;
			rc = XTC_E_SYS(errno);
#endif
			break;
		}
		ready += tw_fd_results(items, n, pf);
		/* A granted notify kicked the channel: check them. */
		for (i = 0; i < n; i++)
			if (items[i].kind == XTC_WAIT_NOTIFY &&
			    !items[i].revents &&
			    xtc_atomic_load_i32(&w[i].granted, xtc_mo_acquire)) {
				items[i].revents = 1;
				ready++;
			}
		if (ready > 0 || tw_left(deadline) == 0)
			break;
		chan_drain(c);
	}

	/* 3. Unregister.  A signal that granted us after we chose to return
	 * on something else is kept: it is one we consume now. */
	for (i = 0; i < n; i++) {
		if (items[i].kind != XTC_WAIT_NOTIFY)
			continue;
		k = __xtc_notify_thrd_del(items[i].notify, &w[i].link);
		if (k && !items[i].revents) {
			items[i].revents = 1;
			ready++;
		}
	}
	chan_drain(c);
	__os_free(w);
	__os_free(pf);
	if (out_ready != NULL)
		*out_ready = ready;
	if (rc != XTC_OK)
		return rc;
	if (ready > 0)
		return XTC_OK;
	return timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
}
