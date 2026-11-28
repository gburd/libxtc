/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m2/test_net_inherit.c -- a socket xtc_net creates or accepts must
 * NOT reach a spawned child.
 *
 *	POSIX gets this from FD_CLOEXEC (xtc_net_setnonblock); Windows did
 *	not, because socket(2) there returns an INHERITABLE handle and
 *	nothing cleared it.  A child that inherits a listening socket holds
 *	the port for its own lifetime: the server that exits cannot rebind,
 *	and a client's connect completes with nobody to accept it (davros,
 *	whose update check runs curl.exe).
 *
 *	The probe is the same shape on both: spawn THIS binary with
 *	"inherit-child <handle>" and a child that inherits everything it
 *	can, and have the child report whether the handle still names a
 *	socket.  POSIX forks and execs (so the exec, not the fork, is what
 *	the CLOEXEC bit answers); Windows calls CreateProcessA directly
 *	with bInheritHandles TRUE -- xtc_osproc is XTC_E_NOSYS there until
 *	report 25.6 lands, and this test must not wait for it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_net.h"

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

/* What the child reports, as its exit status. */
#define CH_GONE     0    /* the handle does not name a socket: correct */
#define CH_USABLE  20    /* the child could use it: the leak */
#define CH_SETUP   21    /* the child could not run its own probe */

/* The absolute path of this binary, for the child's command line. */
static const char *g_self;

/*
 * The child half: does `handle` still name a socket we can query?
 * getsockname is the cheapest call that needs the handle to be a live
 * socket in THIS process, and it touches no shared state.
 */
static int
child_probe(const char *handle)
{
	struct sockaddr_storage ss;
	char *end;
	unsigned long long v;
#if defined(_WIN32)
	WSADATA wsa;
	int len = (int)sizeof ss;

	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return CH_SETUP;
#else
	socklen_t len = sizeof ss;
#endif
	v = strtoull(handle, &end, 10);
	if (end == handle || *end != '\0')
		return CH_SETUP;
#if defined(_WIN32)
	return getsockname((SOCKET)(uintptr_t)v, (struct sockaddr *)&ss, &len)
	    == 0 ? CH_USABLE : CH_GONE;
#else
	return getsockname((int)v, (struct sockaddr *)&ss, &len) == 0 ?
	    CH_USABLE : CH_GONE;
#endif
}

/*
 * Spawn the child on `fd` with inheritance turned ON, and return its exit
 * status (one of CH_*), or -1 if it could not be spawned at all.
 */
static int
spawn_child(int fd)
{
	char num[32];

	snprintf(num, sizeof num, "%llu", (unsigned long long)(unsigned)fd);
#if defined(_WIN32)
	{
		STARTUPINFOA si;
		PROCESS_INFORMATION pi;
		char cmd[1024];
		DWORD st = CH_SETUP;

		/* CreateProcess parses one command line, so the program path
		 * is quoted: the test binary's path holds no spaces today, but
		 * a build directory's may. */
		snprintf(cmd, sizeof cmd, "\"%s\" inherit-child %s", g_self,
		    num);
		memset(&si, 0, sizeof si);
		si.cb = sizeof si;
		memset(&pi, 0, sizeof pi);
		/* bInheritHandles TRUE is the point: this is the shape of
		 * CreateProcess call that captured the socket. */
		if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL,
		    NULL, &si, &pi))
			return -1;
		(void)WaitForSingleObject(pi.hProcess, 30000);
		(void)GetExitCodeProcess(pi.hProcess, &st);
		(void)CloseHandle(pi.hProcess);
		(void)CloseHandle(pi.hThread);
		return (int)st;
	}
#else
	{
		pid_t pid;
		int st = 0;

		if ((pid = fork()) < 0)
			return -1;
		if (pid == 0) {
			(void)execl(g_self, g_self, "inherit-child", num,
			    (char *)NULL);
			_exit(CH_SETUP);
		}
		if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
			return -1;
		return WEXITSTATUS(st);
	}
#endif
}

/* A listening socket must not reach the child. */
static MunitResult
test_listen_not_inherited(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_DEFAULT;
	int fd = -1, st;
	(void)p; (void)d;

	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &fd), ==, XTC_OK);
	st = spawn_child(fd);
	xtc_net_close(fd);
	if (st < 0)
		return MUNIT_SKIP;         /* could not spawn at all */
	munit_assert_int(st, ==, CH_GONE);
	return MUNIT_OK;
}

/* Nor an accepted connection, which is a second creating path. */
static MunitResult
test_accept_not_inherited(const MunitParameter p[], void *d)
{
	xtc_tcp_opts_t opts = XTC_TCP_OPTS_DEFAULT;
	int lfd = -1, cfd = -1, afd = -1, st, i;
	struct sockaddr_in sa;
	socklen_t salen = sizeof sa;
	(void)p; (void)d;

	munit_assert_int(xtc_net_listen(XTC_NET_INET, "127.0.0.1", 0, &opts,
	    &lfd), ==, XTC_OK);
	munit_assert_int(getsockname(lfd, (struct sockaddr *)&sa, &salen),
	    ==, 0);
	munit_assert_int(xtc_net_dial(XTC_NET_INET, "127.0.0.1",
	    ntohs(sa.sin_port), &opts, &cfd), ==, XTC_OK);
	/* The dial is non-blocking, so the connection may not be queued
	 * yet; both fds are ours, so a bounded retry is deterministic. */
	for (i = 0; i < 200 && afd < 0; i++) {
		if (xtc_net_accept(lfd, &afd) == XTC_OK)
			break;
		afd = -1;
		munit_assert_int(xtc_sleep_ns(5 * 1000 * 1000), ==,
		    XTC_OK);
	}
	munit_assert_int(afd, >=, 0);

	st = spawn_child(afd);
	xtc_net_close(afd);
	xtc_net_close(cfd);
	xtc_net_close(lfd);
	if (st < 0)
		return MUNIT_SKIP;
	munit_assert_int(st, ==, CH_GONE);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/listen_not_inherited", test_listen_not_inherited, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ "/accept_not_inherited", test_accept_not_inherited, NULL, NULL,
	  MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m2/net_inherit", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };

int
main(int argc, char *argv[])
{
	if (argc == 3 && strcmp(argv[1], "inherit-child") == 0)
		return child_probe(argv[2]);
	g_self = argv[0];
	return munit_suite_main(&suite, NULL, argc, argv);
}
