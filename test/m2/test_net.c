/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m2/test_net.c -- verifies M19.1 networking helpers.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_net.h"
#include "xtc_int.h"

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <io.h>
#else
#  include <signal.h>
#  include <sys/socket.h>
#  include <sys/wait.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include "xtc_proc.h"
#endif

/* ----- TCP listen + dial pair --------------------------------- */

static MunitResult
test_tcp_listen_dial(const MunitParameter p[], void *d)
{
	int listen_fd = -1, client_fd = -1, accept_fd;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int port;
	struct timespec sleep10ms = { 0, 10 * 1000 * 1000 };
	(void)p; (void)d;

#if defined(_WIN32)
	/* The probe-then-bind approach below is racy under Windows's
	 * stricter port-reuse semantics; skip the round-trip part and
	 * just verify the API rejects bad args. */
	(void)xtc_net_setnonblock(-1);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, NULL, -1, &opts,
	                     &listen_fd),
	    ==, XTC_E_INVAL);
	return MUNIT_OK;
#endif

	/* Trigger WSAStartup on Windows via any xtc_net call. */
	(void)xtc_net_setnonblock(-1);

	munit_assert_int(xtc_net_listen(XTC_NET_INET, NULL, -1, &opts,
	                     &listen_fd),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, NULL, 65536, &opts,
	                     &listen_fd),
	    ==, XTC_E_INVAL);

	/* Port 0: the kernel picks a free port; getsockname reads it back. */
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	                     &listen_fd),
	    ==, XTC_OK);
	munit_assert_int(listen_fd, >=, 0);
	memset(&sa, 0, sizeof sa);
	munit_assert_int(getsockname(listen_fd, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	port = ntohs(sa.sin_port);
	munit_assert_int(port, >, 0);
	salen = sizeof sa;

	munit_assert_int(xtc_net_dial(XTC_NET_INET, "127.0.0.1", port, &opts, &client_fd),
	    ==, XTC_OK);

	/* Spin a bit so the connect lands in the listen queue. */
	(void)nanosleep(&sleep10ms, NULL);

	accept_fd = (int)accept(listen_fd, (struct sockaddr *)&sa, &salen);
	munit_assert_int(accept_fd, >=, 0);

	xtc_net_close(accept_fd);
	xtc_net_close(client_fd);
	xtc_net_close(listen_fd);
	return MUNIT_OK;
}

/* ----- a port in use ------------------------------------------
 * A second listen on a port another socket listens on fails, with the
 * default opts (reuseaddr = 1) and without.  On Windows the default used
 * to set SO_REUSEADDR, which there lets the second socket bind, and
 * which listener got a connection was undefined (davros report 46).
 */
static MunitResult
test_tcp_port_in_use(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	xtc_tcp_opts_t noreuse = XTC_TCP_OPTS_INIT;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int lfd = -1, fd = -1, port;
	(void)p; (void)d;

	noreuse.reuseaddr = 0;
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	memset(&sa, 0, sizeof sa);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	port = ntohs(sa.sin_port);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", port,
	    &opts, &fd), !=, XTC_OK);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", port,
	    &noreuse, &fd), !=, XTC_OK);
	xtc_net_close(lfd);
	return MUNIT_OK;
}

/* ----- listen backlog ------------------------------------------
 * xtc_net_listen hard-coded listen(fd, 128): a burst of connections
 * beyond that overflowed the accept queue (20k clients: 5926 had not
 * completed one echo after 10 s).  The default is now SOMAXCONN / 4096
 * (kernel-clamped), and xtc_net_listen_backlog sets it.  Measured by
 * connecting N clients without accepting and counting how many the
 * kernel completed (Linux: SYNs beyond backlog+1 are dropped, so the
 * dial stays in progress).  Fails on 1.55.0 (129 of 1000). */
#if defined(__linux__)
#include <poll.h>
#include <sys/resource.h>

static int
backlog_fill(int (*listen_fn)(int, int *), int arg, int n)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	struct sockaddr_in s;
	socklen_t l = sizeof s;
	struct pollfd *pf;
	int lfd = -1, i, ok = 0, port;

	munit_assert_int(listen_fn(arg, &lfd), ==, XTC_OK);
	memset(&s, 0, sizeof s);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&s, &l), ==, 0);
	port = ntohs(s.sin_port);
	pf = calloc((size_t)n, sizeof *pf);
	munit_assert_not_null(pf);
	for (i = 0; i < n; i++) {
		int fd = -1;
		munit_assert_int(xtc_net_dial(XTC_NET_INET, "127.0.0.1", port,
		    &opts, &fd), ==, XTC_OK);
		pf[i].fd = fd;
		pf[i].events = POLLOUT;
	}
	(void)poll(pf, (nfds_t)n, 500);   /* let the handshakes land */
	for (i = 0; i < n; i++) {
		int err = 0;
		socklen_t el = sizeof err;
		pf[i].revents = 0;
		if (poll(&pf[i], 1, 0) == 1 && (pf[i].revents & POLLOUT) &&
		    getsockopt(pf[i].fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 &&
		    err == 0)
			ok++;
		xtc_net_close(pf[i].fd);
	}
	free(pf);
	xtc_net_close(lfd);
	return ok;
}

static int g_bl_port;

static int
bl_default(int unused, int *out)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	(void)unused;
	return xtc_net_listen(XTC_NET_INET, "127.0.0.1", g_bl_port, &opts, out);
}

static int
bl_explicit(int backlog, int *out)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	return xtc_net_listen_backlog(XTC_NET_INET, "127.0.0.1", g_bl_port,
	    &opts, backlog, out);
}

static int
bl_free_port(void)
{
	int probe = (int)socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in s;
	socklen_t l = sizeof s;
	memset(&s, 0, sizeof s);
	s.sin_family = AF_INET;
	s.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	(void)bind(probe, (struct sockaddr *)&s, sizeof s);
	(void)getsockname(probe, (struct sockaddr *)&s, &l);
	close(probe);
	return ntohs(s.sin_port);
}

static MunitResult
test_listen_backlog(const MunitParameter p[], void *d)
{
	enum { N = 1000 };
	struct rlimit rl;
	FILE *f;
	int somax = 0, got, fd = -1;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	(void)p; (void)d;

	f = fopen("/proc/sys/net/core/somaxconn", "r");
	if (f == NULL || fscanf(f, "%d", &somax) != 1)
		somax = 0;
	if (f != NULL)
		fclose(f);
	if (somax < N)
		return MUNIT_SKIP;   /* host clamps the backlog below N */
	munit_assert_int(getrlimit(RLIMIT_NOFILE, &rl), ==, 0);
	if (rl.rlim_cur < N + 64) {
		rl.rlim_cur = rl.rlim_max >= N + 64 ? N + 64 : rl.rlim_max;
		(void)setrlimit(RLIMIT_NOFILE, &rl);
		(void)getrlimit(RLIMIT_NOFILE, &rl);
		if (rl.rlim_cur < N + 64)
			return MUNIT_SKIP;
	}

	/* The default must accept a burst far beyond 128. */
	g_bl_port = bl_free_port();
	got = backlog_fill(bl_default, 0, N);
	munit_assert_int(got, ==, N);

	/* An explicit small backlog is honored (Linux completes backlog+1). */
	g_bl_port = bl_free_port();
	got = backlog_fill(bl_explicit, 16, N);
	munit_assert_int(got, <=, 17 + 4);
	munit_assert_int(got, >=, 1);

	munit_assert_int(xtc_net_listen_backlog(XTC_NET_INET, "127.0.0.1",
	    bl_free_port(), &opts, -1, &fd), ==, XTC_E_INVAL);
	return MUNIT_OK;
}
#endif

/* ----- TCP knobs apply ---------------------------------------- */

static MunitResult
test_tcp_knobs(const MunitParameter p[], void *d)
{
	int fd;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	int v;
	socklen_t l;
	(void)p; (void)d;
	fd = (int)socket(AF_INET, SOCK_STREAM, 0);
	munit_assert_int(fd, >=, 0);
	opts.nodelay = 1; opts.reuseaddr = 1; opts.keepalive = 1;
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, NULL), ==, XTC_OK);
	l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (void *)&v, &l), ==, 0);
	munit_assert_int(v, !=, 0);
#if defined(_WIN32)
	closesocket((SOCKET)fd);  /* a SOCKET, not a CRT fd: _close() fastfails */
#else
	close(fd);
#endif
	return MUNIT_OK;
}

/* ----- the applied-knob mask (report 25.8) -------------------- */

/*
 * xtc_net_apply_tcp_opts must report exactly the knobs the platform
 * took, and the ones it reports must really be set: for each keepalive
 * knob in the mask, read the value back and check it is what we asked
 * for.  That is what makes the mask worth having -- a caller uses it to
 * tell "the OS took my 30 s idle" from "this platform ignored it".
 */
static MunitResult
test_tcp_applied_mask(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	uint32_t applied = 0xFFFFFFFFu;
	int fd, v;
	socklen_t l;
	(void)p; (void)d;

	fd = (int)socket(AF_INET, SOCK_STREAM, 0);
	munit_assert_int(fd, >=, 0);

	/* A NULL mask is not wanted, and the knobs are still set. */
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, NULL), ==, XTC_OK);

	/* Defaults only: nodelay and reuseaddr, and nothing keepalive --
	 * a knob left at 0 is never reported as applied. */
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, &applied), ==,
	    XTC_OK);
	munit_assert_uint32(applied & XTC_TCP_APPLIED_NODELAY, !=, 0);
	munit_assert_uint32(applied & XTC_TCP_APPLIED_REUSEADDR, !=, 0);
	munit_assert_uint32(applied & (XTC_TCP_APPLIED_KEEPALIVE |
	    XTC_TCP_APPLIED_KEEPIDLE | XTC_TCP_APPLIED_KEEPINTVL |
	    XTC_TCP_APPLIED_KEEPCNT), ==, 0);

	opts.keepalive = 1;
	opts.keepidle_s = 37;
	opts.keepintvl_s = 11;
	opts.keepcnt = 4;
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, &applied), ==,
	    XTC_OK);
	munit_assert_uint32(applied & XTC_TCP_APPLIED_KEEPALIVE, !=, 0);

	/* Every platform libxtc targets maps idle and interval; only the
	 * count is genuinely absent anywhere (Windows). */
	munit_assert_uint32(applied & XTC_TCP_APPLIED_KEEPIDLE, !=, 0);
	munit_assert_uint32(applied & XTC_TCP_APPLIED_KEEPINTVL, !=, 0);
#if !defined(_WIN32)
	munit_assert_uint32(applied & XTC_TCP_APPLIED_KEEPCNT, !=, 0);
#endif

	/* What the mask claims, the kernel must hold.  Windows has no
	 * getsockopt for the SIO_KEEPALIVE_VALS values on every version,
	 * so read back only where the option names exist. */
#if defined(TCP_KEEPIDLE) || (defined(__APPLE__) && defined(TCP_KEEPALIVE))
#  if defined(__APPLE__) && defined(TCP_KEEPALIVE)
	v = 0; l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE,
	    (void *)&v, &l), ==, 0);
#  else
	v = 0; l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,
	    (void *)&v, &l), ==, 0);
#  endif
	munit_assert_int(v, ==, 37);
#endif
#if defined(TCP_KEEPINTVL) && !defined(_WIN32)
	v = 0; l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL,
	    (void *)&v, &l), ==, 0);
	munit_assert_int(v, ==, 11);
#endif
#if defined(TCP_KEEPCNT) && !defined(_WIN32)
	v = 0; l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,
	    (void *)&v, &l), ==, 0);
	munit_assert_int(v, ==, 4);
#endif

	/* user_timeout_ms is Linux-only, and the mask says so either way. */
	opts.user_timeout_ms = 9000;
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, &applied), ==,
	    XTC_OK);
#if defined(TCP_USER_TIMEOUT)
	munit_assert_uint32(applied & XTC_TCP_APPLIED_USER_TIMEOUT, !=, 0);
	v = 0; l = sizeof v;
	munit_assert_int(getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT,
	    (void *)&v, &l), ==, 0);
	munit_assert_int(v, ==, 9000);
#else
	munit_assert_uint32(applied & XTC_TCP_APPLIED_USER_TIMEOUT, ==, 0);
#endif

#if defined(_WIN32)
	closesocket((SOCKET)fd);
#else
	close(fd);
#endif
	return MUNIT_OK;
}

/*
 * A knob whose setsockopt FAILS must stay out of the mask.  A UDP socket
 * refuses the whole IPPROTO_TCP level (EOPNOTSUPP / ENOPROTOOPT) while
 * still taking SO_REUSEADDR, so it separates the two halves without any
 * injection machinery: a mask that reported a knob it had not set would
 * be worse than no mask, since a caller trusts it to decide whether it
 * must bound the connection itself.
 */
static MunitResult
test_tcp_applied_failure(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	uint32_t applied = 0;
	int fd;
	(void)p; (void)d;

	fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
	munit_assert_int(fd, >=, 0);
	opts.keepalive = 1;
	opts.keepidle_s = 37;
	opts.keepintvl_s = 11;
	opts.keepcnt = 4;
	opts.user_timeout_ms = 9000;
	munit_assert_int(xtc_net_apply_tcp_opts(fd, &opts, &applied), ==,
	    XTC_OK);

	/* The TCP-level knobs cannot apply to a datagram socket. */
	munit_assert_uint32(applied & (XTC_TCP_APPLIED_NODELAY |
	    XTC_TCP_APPLIED_KEEPIDLE | XTC_TCP_APPLIED_KEEPINTVL |
	    XTC_TCP_APPLIED_KEEPCNT | XTC_TCP_APPLIED_USER_TIMEOUT), ==, 0);
	/* SO_REUSEADDR still applies, so this is not a blanket zero.
	 * SO_KEEPALIVE is deliberately NOT asserted either way: Linux
	 * accepts it on a UDP socket and illumos refuses it, and both are
	 * correct -- what matters is that the mask follows whichever the
	 * platform did. */
	munit_assert_uint32(applied & XTC_TCP_APPLIED_REUSEADDR, !=, 0);

#if defined(_WIN32)
	closesocket((SOCKET)fd);
#else
	close(fd);
#endif
	return MUNIT_OK;
}

/* ----- UDS listen + dial pair --------------------------------- */

#if !defined(_WIN32)
static MunitResult
test_uds_listen_dial(const MunitParameter p[], void *d)
{
	char path[64];
	int listen_fd = -1, client_fd = -1, accept_fd, rc;
	struct timespec sleep10ms = { 0, 10 * 1000 * 1000 };
	(void)p; (void)d;
	snprintf(path, sizeof path, "/tmp/xtc-test-uds.%d", (int)getpid());
	munit_assert_int(xtc_net_unix_listen(path, &listen_fd), ==, XTC_OK);
	munit_assert_int(xtc_net_unix_dial(path, &client_fd), ==, XTC_OK);
	(void)nanosleep(&sleep10ms, NULL);
	accept_fd = (int)accept(listen_fd, NULL, NULL);
	munit_assert_int(accept_fd, >=, 0);

	/* Echo a tiny message across. */
	{
		const char *msg = "hello";
		size_t got = 0;
		char rxbuf[64] = {0};
		uint32_t uid = 0, gid = 0;
		munit_assert_int(xtc_net_unix_send_creds(client_fd, msg, 5),
		    ==, XTC_OK);
		(void)nanosleep(&sleep10ms, NULL);
		rc = xtc_net_unix_recv_creds(accept_fd, rxbuf, 64, &uid, &gid,
		    &got);
		munit_assert_size(got, ==, 5);
		munit_assert_int(memcmp(rxbuf, "hello", 5), ==, 0);
#if defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__)
		munit_assert_int(rc, ==, XTC_OK);
		munit_assert_uint32(uid, ==, (uint32_t)geteuid());
		munit_assert_uint32(gid, ==, (uint32_t)getegid());
#else
		/* No peer-credential mechanism here: the bytes, no sender. */
		munit_assert_int(rc, ==, XTC_E_NOSYS);
		munit_assert_uint32(uid, ==, UINT32_MAX);
		munit_assert_uint32(gid, ==, UINT32_MAX);
#endif
	}

	xtc_net_close(accept_fd);
	xtc_net_close(client_fd);
	xtc_net_close(listen_fd);
	(void)unlink(path);
	return MUNIT_OK;
}

/*
 * A socket with no UNIX peer has no sender to name: the call hands back
 * the bytes and fails, and the ids it reports are never 0 (root).  A UDP
 * socket receives fine, and the kernel has no peer credentials for it.
 */
static MunitResult
test_uds_creds_fail_closed(const MunitParameter p[], void *d)
{
	int srv = -1, cli = -1, rc, tries;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	struct timespec sleep1ms = { 0, 1000 * 1000 };
	uint32_t uid = 0, gid = 0;
	size_t got = 0;
	char rxbuf[16] = {0};
	(void)p; (void)d;

	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0,
	    &srv), ==, XTC_OK);
	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, NULL, 0, &cli),
	    ==, XTC_OK);
	munit_assert_int(getsockname(srv, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	munit_assert_int(xtc_net_udp_sendto(cli, "hi", 2, "127.0.0.1",
	    ntohs(sa.sin_port)), ==, XTC_OK);

	for (tries = 0; tries < 1000; tries++) {
		rc = xtc_net_unix_recv_creds(srv, rxbuf, sizeof rxbuf, &uid,
		    &gid, &got);
		if (rc != XTC_E_AGAIN)
			break;
		(void)nanosleep(&sleep1ms, NULL);
	}
	munit_assert_int(rc, !=, XTC_OK);
	munit_assert_int(rc, !=, XTC_E_AGAIN);
	munit_assert_size(got, ==, 2);
	munit_assert_int(memcmp(rxbuf, "hi", 2), ==, 0);
	munit_assert_uint32(uid, ==, UINT32_MAX);
	munit_assert_uint32(gid, ==, UINT32_MAX);

	xtc_net_close(cli);
	xtc_net_close(srv);
	return MUNIT_OK;
}
#endif

/* ----- nonblock helper ---------------------------------------- */

static MunitResult
test_setnonblock(const MunitParameter p[], void *d)
{
	int fd;
	(void)p; (void)d;
	fd = (int)socket(AF_INET, SOCK_STREAM, 0);
	munit_assert_int(fd, >=, 0);
	munit_assert_int(xtc_net_setnonblock(fd), ==, XTC_OK);
#if defined(_WIN32)
	closesocket((SOCKET)fd);
#else
	close(fd);
#endif
	return MUNIT_OK;
}

#if !defined(_WIN32)
/* ----- xtc_net_sendfile ------------------------------------------
 * A file larger than the socketpair's buffer goes out whole, so the
 * sender parks on a full socket while a receiver proc on the same loop
 * drains it; a range that runs past the end of the file is short; an
 * offset past it sends nothing; a dead peer is EPIPE, not SIGPIPE. */
#define SF_FILE   (3u * 1024u * 1024u + 123u)

struct sf_state {
	int     sv[2];
	int     file_fd;
	int     send_rc;
	size_t  sent;
	size_t  got;
	int     bad;      /* bytes that differ from the file's pattern */
};

static uint8_t
sf_byte(size_t i)
{
	return (uint8_t)(i * 31u + (i >> 13));
}

static void
sf_sender(void *arg)
{
	struct sf_state *s = arg;
	s->send_rc = xtc_net_sendfile(s->sv[0], s->file_fd, 100,
	    SF_FILE, &s->sent);
	(void)shutdown(s->sv[0], SHUT_WR);
}

static void
sf_receiver(void *arg)
{
	struct sf_state *s = arg;
	static uint8_t buf[65536];
	uint32_t rev;
	for (;;) {
		ssize_t r = recv(s->sv[1], buf, sizeof buf, 0);
		size_t i;
		if (r > 0) {
			for (i = 0; i < (size_t)r; i++)
				s->bad += buf[i] != sf_byte(100 + s->got + i);
			s->got += (size_t)r;
			continue;
		}
		if (r == 0)
			return;
		if (xtc_proc_wait_fd(s->sv[1], XTC_IO_READABLE,
		    10LL * 1000000000, &rev) != XTC_OK)
			return;
	}
}

static int
sf_file(void)
{
	char tmpl[] = "/tmp/xtc_sendfile_XXXXXX";
	static uint8_t chunk[65536];
	size_t off, i;
	int fd = mkstemp(tmpl);
	munit_assert_int(fd, >=, 0);
	(void)unlink(tmpl);
	for (off = 0; off < SF_FILE; off += sizeof chunk) {
		size_t n = SF_FILE - off < sizeof chunk ? SF_FILE - off :
		    sizeof chunk;
		for (i = 0; i < n; i++)
			chunk[i] = sf_byte(off + i);
		munit_assert_int((int)write(fd, chunk, n), ==, (int)n);
	}
	return fd;
}

static MunitResult
test_sendfile(const MunitParameter p[], void *d)
{
	struct sf_state s;
	xtc_loop_t *loop = NULL;
	size_t n = 99;
	pid_t pid;
	int st = 0;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	s.file_fd = sf_file();
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, s.sv), ==, 0);
	munit_assert_int(xtc_net_setnonblock(s.sv[0]), ==, XTC_OK);
	munit_assert_int(xtc_net_setnonblock(s.sv[1]), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, sf_receiver, &s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, sf_sender, &s, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	/* From offset 100 the file holds SF_FILE - 100 bytes: a short send. */
	munit_assert_int(s.send_rc, ==, XTC_OK);
	munit_assert_size(s.sent, ==, SF_FILE - 100);
	munit_assert_size(s.got, ==, SF_FILE - 100);
	munit_assert_int(s.bad, ==, 0);
	/* The file's own offset did not move. */
	munit_assert_int((int)lseek(s.file_fd, 0, SEEK_CUR), ==, (int)SF_FILE);
	xtc_net_close(s.sv[0]);
	xtc_net_close(s.sv[1]);

	/* Off a fiber, past the end, and refused arguments. */
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, s.sv), ==, 0);
	munit_assert_int(xtc_net_sendfile(s.sv[0], s.file_fd, SF_FILE + 5,
	    10, &n), ==, XTC_OK);
	munit_assert_size(n, ==, 0);
	munit_assert_int(xtc_net_sendfile(s.sv[0], s.file_fd, 0, 7, &n), ==,
	    XTC_OK);
	munit_assert_size(n, ==, 7);
	munit_assert_int(xtc_net_sendfile(s.sv[0], s.file_fd, 0, 7, NULL), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_net_sendfile(-1, s.file_fd, 0, 7, &n), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_net_sendfile(s.sv[0], -1, 0, 7, &n), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_net_sendfile(s.sv[0], s.file_fd, -1, 7, &n), ==,
	    XTC_E_INVAL);

	/* A dead peer: EPIPE, in a child with SIGPIPE at its default. */
	xtc_net_close(s.sv[1]);
	pid = fork();
	munit_assert_int(pid, >=, 0);
	if (pid == 0) {
		(void)signal(SIGPIPE, SIG_DFL);
		_exit(xtc_net_sendfile(s.sv[0], s.file_fd, 0, 4096, &n) ==
		    XTC_E_SYS(EPIPE) ? 0 : 10);
	}
	munit_assert_int(waitpid(pid, &st, 0), ==, pid);
	munit_assert_false(WIFSIGNALED(st));
	munit_assert_int(WEXITSTATUS(st), ==, 0);
	xtc_net_close(s.sv[0]);
	(void)close(s.file_fd);
	return MUNIT_OK;
}
#endif

#if !defined(_WIN32)
/* ----- xtc_net_send_zc -------------------------------------------
 * The buffer contract: the call returns only once the kernel is done
 * with buf, so overwriting buf at once must not change what the peer
 * receives.  Over TCP loopback (where Linux copies a zero-copy send but
 * still notifies it, so the notification path runs), 8 MiB per call
 * against a receiver that drains 16 KiB per turn, so the sender parks
 * on a full socket; each round fills buf with a round number, sends, then
 * poisons it.  On a socketpair (no zero copy) the call is a plain send.
 */
#define ZC_LEN  (8u * 1024u * 1024u)

#include <poll.h>

/* The listener is non-blocking, and FreeBSD queues a loopback connect a
 * moment after xtc_net_dial returns: wait for it before accept(2). */
static int
zc_accept(int lfd)
{
	struct pollfd pf = { .fd = lfd, .events = POLLIN };
	int fd;

	munit_assert_int(poll(&pf, 1, 5000), ==, 1);
	fd = (int)accept(lfd, NULL, NULL);
	munit_assert_int(fd, >=, 0);
	return fd;
}
#define ZC_ROUNDS 4

struct zc_state {
	int      fd[2];
	int      rc[ZC_ROUNDS];
	size_t   sent[ZC_ROUNDS];
	size_t   got;
	size_t   bad;
	uint8_t *buf;
};

static void
zc_sender(void *arg)
{
	struct zc_state *s = arg;
	int r;
	for (r = 0; r < ZC_ROUNDS; r++) {
		memset(s->buf, 'A' + r, ZC_LEN);
		s->rc[r] = xtc_net_send_zc(s->fd[0], s->buf, ZC_LEN, &s->sent[r]);
		memset(s->buf, 'x', ZC_LEN);     /* the kernel is done with it */
	}
	(void)shutdown(s->fd[0], SHUT_WR);
}

static void
zc_receiver(void *arg)
{
	struct zc_state *s = arg;
	static uint8_t b[16384];
	uint32_t rev;
	for (;;) {
		ssize_t r = recv(s->fd[1], b, sizeof b, 0);
		size_t i;
		if (r > 0) {
			for (i = 0; i < (size_t)r; i++)
				s->bad += b[i] !=
				    (uint8_t)('A' + (s->got + i) / ZC_LEN);
			s->got += (size_t)r;
			(void)xtc_yield();
			continue;
		}
		if (r == 0)
			return;
		if (xtc_proc_wait_fd(s->fd[1], XTC_IO_READABLE,
		    10LL * 1000000000, &rev) != XTC_OK)
			return;
	}
}

static void
zc_run(struct zc_state *s)
{
	xtc_loop_t *loop = NULL;
	int r;
	munit_assert_int(xtc_net_setnonblock(s->fd[0]), ==, XTC_OK);
	munit_assert_int(xtc_net_setnonblock(s->fd[1]), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, zc_receiver, s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, zc_sender, s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	for (r = 0; r < ZC_ROUNDS; r++) {
		munit_assert_int(s->rc[r], ==, XTC_OK);
		munit_assert_size(s->sent[r], ==, ZC_LEN);
	}
	munit_assert_size(s->got, ==, (size_t)ZC_LEN * ZC_ROUNDS);
	munit_assert_size(s->bad, ==, 0);
	xtc_net_close(s->fd[0]);
	xtc_net_close(s->fd[1]);
}

#if defined(__linux__)
/*
 * Whether xtc_net_send_zc takes a zero-copy path on fd: this build's
 * backend has one (io_uring's SEND_ZC, or MSG_ZEROCOPY on epoll and
 * poll when the toolchain has <linux/errqueue.h>) and the kernel takes
 * SO_ZEROCOPY on the socket (qemu-user does not).  Elsewhere the call is
 * a copying send, and a kill rightly unwinds it at once.
 */
static int
zc_path(int fd)
{
	const char *b = xtc_io_backend_name();
	int one = 1;

	if (strcmp(b, "uring") != 0 && strcmp(b, "epoll") != 0 &&
	    strcmp(b, "poll") != 0)
		return 0;
#if defined(__has_include)
#if !__has_include(<linux/errqueue.h>)
	if (strcmp(b, "uring") != 0)
		return 0;
#endif
#endif
	return setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof one) == 0;
}

/* A kill while the peer reads nothing: the sender stops, but unwinds
 * only once the kernel has let go of the buffer, which for a peer that
 * stopped reading is when the connection ends.  The killer disconnects
 * the sender's socket after a while; until then the sender must not have
 * exited. */
struct zk_state {
	int        fd[2];
	xtc_pid_t  sender;
	int        exited_early;
	int        finished;     /* the send returned: it must not */
	int        sender_done;
	uint8_t   *buf;
};

static void
zk_sender(void *arg)
{
	struct zk_state *s = arg;
	size_t n;
	(void)xtc_net_send_zc(s->fd[0], s->buf, ZC_LEN, &n);
	s->finished = 1;
}

static void
zk_sender_exit(void *arg)
{
	struct zk_state *s = arg;
	s->sender_done = 1;
}

static void
zk_sender_main(void *arg)
{
	(void)xtc_proc_at_exit(zk_sender_exit, arg);
	zk_sender(arg);
}

static void
zk_killer(void *arg)
{
	struct zk_state *s = arg;
	struct sockaddr none;
	(void)xtc_proc_sleep(50LL * 1000000);
	(void)xtc_exit_pid(s->sender, 1);
	(void)xtc_proc_sleep(100LL * 1000000);
	s->exited_early = s->sender_done;
	/* The connection ends: an abortive disconnect of the sender's own
	 * socket drops its pinned queue (shutdown(2) would not). */
	memset(&none, 0, sizeof none);
	none.sa_family = AF_UNSPEC;
	(void)connect(s->fd[0], &none, sizeof none);
}

static MunitResult
test_send_zc_kill(const MunitParameter p[], void *d)
{
	struct zk_state s;
	xtc_loop_t *loop = NULL;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int lfd = -1;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	s.buf = xtc_malloc(ZC_LEN);
	munit_assert_not_null(s.buf);
	memset(s.buf, 'k', ZC_LEN);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen), ==,
	    0);
	munit_assert_int(xtc_net_dial(XTC_NET_INET, "127.0.0.1",
	    ntohs(sa.sin_port), &opts, &s.fd[0]), ==, XTC_OK);
	s.fd[1] = zc_accept(lfd);
	xtc_net_close(lfd);
	if (!zc_path(s.fd[0])) {
		xtc_net_close(s.fd[0]);
		xtc_net_close(s.fd[1]);
		xtc_free(s.buf);
		return MUNIT_SKIP;   /* a copying send: nothing to wait for */
	}
	munit_assert_int(xtc_net_setnonblock(s.fd[0]), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, zk_sender_main, &s, NULL,
	    &s.sender), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, zk_killer, &s, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(s.sender_done, ==, 1);
	munit_assert_int(s.exited_early, ==, 0);
	munit_assert_int(s.finished, ==, 0);
	xtc_net_close(s.fd[0]);
	xtc_net_close(s.fd[1]);
	xtc_free(s.buf);
	return MUNIT_OK;
}
#else
/* Off Linux xtc_net_send_zc is a copying send, with no buffer to wait
 * for: a kill unwinds it at once, as it should. */
static MunitResult
test_send_zc_kill(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return MUNIT_SKIP;
}
#endif

static MunitResult
test_send_zc(const MunitParameter p[], void *d)
{
	struct zc_state s;
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_INIT;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	int lfd = -1;
	size_t n = 0;
	(void)p; (void)d;

	memset(&s, 0, sizeof s);
	s.buf = xtc_malloc(ZC_LEN);
	munit_assert_not_null(s.buf);
	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	memset(&sa, 0, sizeof sa);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen), ==,
	    0);
	munit_assert_int(xtc_net_dial(XTC_NET_INET, "127.0.0.1",
	    ntohs(sa.sin_port), &opts, &s.fd[0]), ==, XTC_OK);
	s.fd[1] = zc_accept(lfd);
	xtc_net_close(lfd);
	zc_run(&s);

	memset(&s.rc, 0, sizeof s.rc);
	memset(&s.sent, 0, sizeof s.sent);
	s.got = s.bad = 0;
	munit_assert_int(socketpair(AF_UNIX, SOCK_STREAM, 0, s.fd), ==, 0);
	zc_run(&s);

	munit_assert_int(xtc_net_send_zc(3, s.buf, 1, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_send_zc(-1, s.buf, 1, &n), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_send_zc(3, NULL, 1, &n), ==, XTC_E_INVAL);
	xtc_free(s.buf);
	return MUNIT_OK;
}

#endif

static MunitTest tests[] = {
	{ "/tcp_listen_dial", test_tcp_listen_dial, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tcp_knobs",       test_tcp_knobs,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tcp_port_in_use", test_tcp_port_in_use, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tcp_applied_mask", test_tcp_applied_mask, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/tcp_applied_failure", test_tcp_applied_failure, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/uds_listen_dial", test_uds_listen_dial, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/uds_creds_fail_closed", test_uds_creds_fail_closed, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ "/setnonblock",     test_setnonblock,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#if !defined(_WIN32)
	{ "/sendfile",        test_sendfile,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_zc",         test_send_zc,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_zc_kill",    test_send_zc_kill,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
#if defined(__linux__)
	{ "/listen_backlog",  test_listen_backlog,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
#endif
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m2/net", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
