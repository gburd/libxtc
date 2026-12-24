/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/m2/test_net_udp.c -- UDP + DNS resolution tests.
 */

#include "munit.h"
#include "xtc.h"
#include "xtc_net.h"
#include "xtc_int.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#endif

/* The contract of xtc_net_addr_t (davros report 62): its 128 bytes hold
 * any AF_INET6 or AF_UNIX address on every platform, whatever the size
 * of the platform's sockaddr_storage. */
_Static_assert(sizeof(((xtc_net_addr_t *)0)->sa) == 128 &&
    sizeof(struct sockaddr_in6) <= sizeof(((xtc_net_addr_t *)0)->sa) &&
    sizeof(struct sockaddr_un) <= sizeof(((xtc_net_addr_t *)0)->sa),
    "xtc_net_addr_t holds an AF_INET6 or AF_UNIX address");

/* Portable 1ms-granularity sleep for the UDP receive retry loop.
 * nanosleep is POSIX-only (absent under the Clang64/MinGW runtime). */
#if defined(_WIN32)
# include <windows.h>
static void test_msleep(int ms) { Sleep((DWORD)ms); }
#else
static void test_msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
	(void)nanosleep(&ts, NULL);
}
#endif

static MunitResult
test_udp_send_recv(const MunitParameter p[], void *d)
{
	int srv, cli;
	int port;
	char host[64];
	size_t n;
	char buf[64] = {0};
	(void)p; (void)d;

	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0,
	    &srv), ==, XTC_OK);
	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, NULL, 0, &cli),
	    ==, XTC_OK);

	{
		struct sockaddr_in sa;
		socklen_t slen = sizeof sa;
		munit_assert_int(getsockname(srv, (struct sockaddr *)&sa,
		    &slen), ==, 0);
		port = ntohs(sa.sin_port);
	}

	munit_assert_int(xtc_net_udp_sendto(cli, "hello", 5, "127.0.0.1",
	    port), ==, XTC_OK);

	/* Brief retry loop -- UDP can occasionally re-order. */
	{
		int attempts;
		for (attempts = 0; attempts < 50; attempts++) {
			int rc = xtc_net_udp_recvfrom(srv, buf, sizeof buf,
			    host, sizeof host, NULL, &n);
			if (rc == XTC_OK) break;
			if (rc != XTC_E_AGAIN) {
				munit_errorf("recv unexpected rc=%d", rc);
			}
			{ test_msleep(1); }
		}
	}
	munit_assert_size(n, ==, 5);
	munit_assert_int(memcmp(buf, "hello", 5), ==, 0);
	munit_assert_string_equal(host, "127.0.0.1");

	xtc_net_close(srv);
	xtc_net_close(cli);
	return MUNIT_OK;
}

static MunitResult
test_dns_resolve_localhost(const MunitParameter p[], void *d)
{
	char addr[64];
	(void)p; (void)d;
	munit_assert_int(xtc_dns_resolve("localhost", 80, XTC_NET_INET,
	    addr, sizeof addr), ==, XTC_OK);
	/* "localhost" usually resolves to 127.0.0.1; some systems map
	 * it to ::1 first.  Accept either. */
	munit_assert_true(strcmp(addr, "127.0.0.1") == 0 ||
	                  strcmp(addr, "::1") == 0 ||
	                  /* Some hosts have IPv4-mapped or alternate
	                   * loopback variants in /etc/hosts. */
	                  strncmp(addr, "127.", 4) == 0);
	return MUNIT_OK;
}

static MunitResult
test_dns_resolve_bad(const MunitParameter p[], void *d)
{
	char addr[64];
	(void)p; (void)d;
	/* Bogus name should fail. */
	munit_assert_int(xtc_dns_resolve("xtc-no-such-host.example.invalid",
	    80, XTC_NET_INET, addr, sizeof addr), ==, XTC_E_INVAL);
	/* NULL args. */
	munit_assert_int(xtc_dns_resolve(NULL, 80, XTC_NET_INET, addr,
	    sizeof addr), ==, XTC_E_INVAL);
	munit_assert_int(xtc_dns_resolve("localhost", 80, XTC_NET_INET,
	    NULL, sizeof addr), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* ----- batches: xtc_net_udp_sendn / _recvn ------------------------
 * 100 datagrams of distinct lengths go out in one sendn and come back
 * through recvn calls of up to 40, each with its sender's address; a
 * short buffer reports TRUNC; an empty socket is XTC_E_AGAIN for NOWAIT
 * and XTC_E_TIMEDOUT for a bounded wait; a reply goes to a received
 * addr as it is; a bad stride or count is refused before anything moves.
 */
#define UB_N 100

static MunitResult
test_udp_batch(const MunitParameter p[], void *d)
{
	static char out[UB_N][64], in[UB_N][64];
	xtc_net_dgram_t sd[UB_N], rd[40];
	xtc_net_dgram_t init = XTC_NET_DGRAM_INIT;
	xtc_net_addr_t to;
	char host[64];
	int srv, cli, port, i, sport = 0;
	size_t n = 0, got = 0;
	(void)p; (void)d;

	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0,
	    &srv), ==, XTC_OK);
	munit_assert_int(xtc_net_udp_socket(XTC_NET_INET, "127.0.0.1", 0,
	    &cli), ==, XTC_OK);
	{
		struct sockaddr_in sa;
		socklen_t slen = sizeof sa;
		munit_assert_int(getsockname(srv, (struct sockaddr *)&sa,
		    &slen), ==, 0);
		port = ntohs(sa.sin_port);
	}
	munit_assert_int(xtc_net_addr_set(&to, "127.0.0.1", port), ==, XTC_OK);
	for (i = 0; i < UB_N; i++) {
		sd[i] = init;
		(void)snprintf(out[i], sizeof out[i], "dgram %d %.*s", i,
		    i % 40, "0123456789012345678901234567890123456789");
		sd[i].buf = out[i];
		sd[i].len = strlen(out[i]);
		sd[i].addr = to;
	}
	munit_assert_int(xtc_net_udp_sendn(cli, sd, UB_N, &n), ==, XTC_OK);
	munit_assert_size(n, ==, UB_N);

	while (got < UB_N) {
		for (i = 0; i < 40; i++) {
			rd[i] = init;
			rd[i].buf = in[(got + (size_t)i) % UB_N];
			rd[i].len = sizeof in[0];
		}
		munit_assert_int(xtc_net_udp_recvn(srv, rd, 40,
		    2LL * 1000000000, &n), ==, XTC_OK);
		munit_assert_size(n, >=, 1);
		munit_assert_size(n, <=, 40);
		for (i = 0; i < (int)n; i++) {
			size_t k = got + (size_t)i;
			munit_assert_size(rd[i].n, ==, sd[k].len);
			munit_assert_memory_equal(rd[i].n, rd[i].buf, out[k]);
			munit_assert_uint32(rd[i].flags, ==, 0);
			munit_assert_int(xtc_net_addr_get(&rd[i].addr, host,
			    sizeof host, &sport), ==, XTC_OK);
			munit_assert_string_equal(host, "127.0.0.1");
		}
		got += n;
	}

	/* Nothing queued: NOWAIT is AGAIN, a bounded wait TIMEDOUT. */
	munit_assert_int(xtc_net_udp_recvn(srv, rd, 1, XTC_NOWAIT, &n), ==,
	    XTC_E_AGAIN);
	munit_assert_int(xtc_net_udp_recvn(srv, rd, 1, 20LL * 1000000, &n),
	    ==, XTC_E_TIMEDOUT);

	/* A reply to the received address, and a truncated datagram. */
	rd[0].addr.len = 0;
	munit_assert_int(xtc_net_addr_set(&rd[0].addr, "127.0.0.1", sport),
	    ==, XTC_OK);
	sd[0].addr = rd[0].addr;
	sd[0].len = 20;
	munit_assert_int(xtc_net_udp_sendn(srv, sd, 1, &n), ==, XTC_OK);
	rd[0] = init;
	rd[0].buf = in[0];
	rd[0].len = 5;
	munit_assert_int(xtc_net_udp_recvn(cli, rd, 1, 2LL * 1000000000, &n),
	    ==, XTC_OK);
	munit_assert_size(n, ==, 1);
	munit_assert_size(rd[0].n, ==, 5);
	munit_assert_uint32(rd[0].flags, ==, XTC_NET_DGRAM_TRUNC);

	/* Refused before anything moves. */
	munit_assert_int(xtc_net_udp_sendn(cli, sd, 0, &n), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_udp_sendn(cli, sd, XTC_NET_DGRAM_MAX + 1, &n),
	    ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_udp_sendn(cli, sd, 1, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_udp_sendn(-1, sd, 1, &n), ==, XTC_E_INVAL);
	sd[1].size = sizeof sd[1] + 8;          /* elements disagree */
	munit_assert_int(xtc_net_udp_sendn(cli, sd, 2, &n), ==, XTC_E_INVAL);
	sd[0].size = 8;                         /* stride too small */
	munit_assert_int(xtc_net_udp_recvn(srv, sd, 1, XTC_NOWAIT, &n), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_net_addr_set(&to, "localhost", port), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_net_addr_set(&to, "::1", 70000), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_addr_set(&to, "::1", 9), ==, XTC_OK);
	munit_assert_int(xtc_net_addr_get(&to, host, sizeof host, &sport), ==,
	    XTC_OK);
	munit_assert_string_equal(host, "::1");
	munit_assert_int(sport, ==, 9);
	memset(&to, 0, sizeof to);
	munit_assert_int(xtc_net_addr_get(&to, host, sizeof host, NULL), ==,
	    XTC_E_INVAL);

	xtc_net_close(srv);
	xtc_net_close(cli);
	return MUNIT_OK;
}

/* ----- batches on an AF_UNIX datagram pair ------------------------
 * davros report 62.  The sender is bound to a path that fills sun_path,
 * the longest address a datagram can come from; the receiver must get
 * it whole in the datagram's addr, and a reply sent to that addr as it
 * is must reach the sender, whose recvn reports the receiver's path.  An
 * addr longer than its 128 bytes is refused, not read past.  (Windows
 * has no AF_UNIX datagrams.)
 */
#if !defined(_WIN32)
static void
ub_unix_bind(int *out_fd, struct sockaddr_un *out_sa, const char *dir,
    size_t fill)
{
	size_t at = strlen(dir) + 1;

	memset(out_sa, 0, sizeof *out_sa);
	out_sa->sun_family = AF_UNIX;
	munit_assert_size(at + fill, <, sizeof out_sa->sun_path);
	memcpy(out_sa->sun_path, dir, at - 1);
	out_sa->sun_path[at - 1] = '/';
	memset(out_sa->sun_path + at, 'u', fill);
	*out_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	munit_assert_int(*out_fd, >=, 0);
	munit_assert_int(bind(*out_fd, (struct sockaddr *)out_sa,
	    sizeof *out_sa), ==, 0);
}

/* d's sender, which must be the AF_UNIX address sa. */
static void
ub_unix_from(const xtc_net_dgram_t *d, const struct sockaddr_un *sa)
{
	struct sockaddr_un got;

	munit_assert_uint32(d->addr.len, >, offsetof(struct sockaddr_un,
	    sun_path));
	munit_assert_uint32(d->addr.len, <=, sizeof got);
	memset(&got, 0, sizeof got);
	memcpy(&got, d->addr.sa, d->addr.len);
	munit_assert_int(got.sun_family, ==, AF_UNIX);
	munit_assert_int(strncmp(got.sun_path, sa->sun_path,
	    sizeof got.sun_path), ==, 0);
}
#endif

static MunitResult
test_udp_batch_unix(const MunitParameter p[], void *d)
{
#if defined(_WIN32)
	(void)p; (void)d;
	return MUNIT_SKIP;
#else
	static char ping[] = "ping", pong[] = "pong";
	xtc_net_dgram_t sd = XTC_NET_DGRAM_INIT, rd = XTC_NET_DGRAM_INIT;
	struct sockaddr_un rsa, ssa;
	const char *td = getenv("TMPDIR");
	char dir[96], buf[16];
	int r, s;
	size_t n = 0;
	(void)p; (void)d;

	/* A short directory leaves room for a long name under it. */
	if (td == NULL || *td == '\0' || strlen(td) > 60)
		td = "/tmp";
	(void)snprintf(dir, sizeof dir, "%s/xtc_udpXXXXXX", td);
	munit_assert_not_null(mkdtemp(dir));
	ub_unix_bind(&r, &rsa, dir, 1);
	ub_unix_bind(&s, &ssa, dir,
	    sizeof ssa.sun_path - strlen(dir) - 2);

	/* The request, to the receiver's address. */
	memcpy(sd.addr.sa, &rsa, sizeof rsa);
	sd.addr.len = (uint32_t)sizeof rsa;
	sd.buf = ping;
	sd.len = 4;
	munit_assert_int(xtc_net_udp_sendn(s, &sd, 1, &n), ==, XTC_OK);
	rd.buf = buf;
	rd.len = sizeof buf;
	munit_assert_int(xtc_net_udp_recvn(r, &rd, 1, 2LL * 1000000000, &n),
	    ==, XTC_OK);
	munit_assert_size(rd.n, ==, 4);
	ub_unix_from(&rd, &ssa);

	/* The reply goes to the received address as it is. */
	sd.addr = rd.addr;
	sd.buf = pong;
	munit_assert_int(xtc_net_udp_sendn(r, &sd, 1, &n), ==, XTC_OK);
	rd.addr.len = 0;
	munit_assert_int(xtc_net_udp_recvn(s, &rd, 1, 2LL * 1000000000, &n),
	    ==, XTC_OK);
	munit_assert_size(rd.n, ==, 4);
	munit_assert_memory_equal(4, buf, "pong");
	ub_unix_from(&rd, &rsa);

	/* An address past the struct's 128 bytes is refused. */
	munit_assert_int(xtc_net_addr_set(&sd.addr, "127.0.0.1", 9), ==,
	    XTC_OK);
	sd.addr.len = (uint32_t)sizeof sd.addr.sa + 1;
	munit_assert_int(xtc_net_udp_sendn(r, &sd, 1, &n), ==, XTC_E_INVAL);
	munit_assert_int(xtc_net_addr_get(&sd.addr, NULL, 0, NULL), ==,
	    XTC_E_INVAL);

	xtc_net_close(r);
	xtc_net_close(s);
	(void)unlink(rsa.sun_path);
	(void)unlink(ssa.sun_path);
	(void)rmdir(dir);
	return MUNIT_OK;
#endif
}

static MunitTest tests[] = {
	{ "/udp_send_recv",          test_udp_send_recv,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/udp_batch",              test_udp_batch,              NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/udp_batch_unix",         test_udp_batch_unix,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dns_resolve_localhost",  test_dns_resolve_localhost,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/dns_resolve_bad",        test_dns_resolve_bad,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = {
	"/m2/net_udp", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
