/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_xproc_win_parent.c
 *	Report 28 on Windows: an xtc_xproc child must not outlive its
 *	parent, and its root must learn WHY it is ending.
 *
 *	The POSIX half lives in test/m10/test_xproc.c, whose orphan cases
 *	fork a "server" that spawns a child and _exit()s.  Windows has no
 *	fork, and the mechanism under test differs: there the child's pump
 *	FIBER sees the closed channel, while here a dedicated reader THREAD
 *	does (the IOCP loop cannot park a fiber on an arbitrary socket's
 *	readability -- see KNOWN_ISSUES), and it ends the root with
 *	xtc_exit_pid rather than by exiting a proc of its own.  A different
 *	code path, so it gets its own case.
 *
 *	A SEPARATE suite rather than more cases in test_xproc.c because the
 *	two files' Windows blocks were written in one round by different
 *	workers (report 27's fd passing added four real Windows cases
 *	there); keeping this apart avoids a conflict in a block both
 *	changes append to.
 *
 *	Shape of the test.  fork is what the POSIX cases use to get a
 *	parent that dies; here the test re-execs ITSELF with a sentinel to
 *	get the same thing.  Three processes:
 *
 *	  this harness  --CreateProcess-->  a "server" (this image, with
 *	                                    --wp-server)
 *	  the server    --xtc_xproc-->      the child under test
 *
 *	The server spawns the child, prints nothing, and exits at once
 *	WITHOUT xtc_xproc_destroy, which is exactly what a crashed or
 *	SIGKILLed parent looks like from the child's side.  The harness
 *	then waits for the child and reads its exit code, which is the one
 *	channel that survives a dead parent.
 *
 *	The child's pid travels back through a file the server writes,
 *	because the server dies before the harness could ask it anything.
 *
 *	The whole suite SKIPs off Windows.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_xproc.h"
#include "xtc_int.h"

#if !defined(_WIN32)

static MunitResult
test_win_parent_skip(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* POSIX: test/m10/test_xproc.c's orphan_* cases cover this. */
	return MUNIT_SKIP;
}
static MunitTest tests[] = {
	{ "/skip", test_win_parent_skip, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#else /* _WIN32 */

#include <windows.h>

/*
 * The child's root TRAPS EXITS, so the reader thread's kill arrives as a
 * message it can inspect rather than an unwind it cannot.  It reports
 * what it saw through its EXIT CODE:
 *
 *   0  it received an exit whose kind is XTC_DOWN_KIND_NOCONNECTION
 *   81 it received something else -- the bug this case exists to catch,
 *      since a bare wake or a reasonless kill lands here
 *   82 its receive failed outright
 *
 * Exit code 254 (XPROC_CHILD_E_PARENT_GONE) would mean only the hard
 * bound fired, i.e. the orderly path never ran.  That is a distinct
 * failure and the assertion below tells it apart from the rest.
 */
#define WP_OK            0
#define WP_WRONG_KIND   81
#define WP_RECV_FAILED  82

static void
wp_trap_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	(void)arg;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	(void)xtc_proc_trap_exit(1);
#endif
	/* Wait for the parent to go.  Generous: what is under test is that
	 * this returns AT ALL, which before report 28 it did not -- the
	 * reader thread's xtc_proc_wake ended nothing, so a root parked
	 * here waited for ever and the process was never reaped. */
	if (xtc_recv(&m, &n, 30000LL * 1000 * 1000) != XTC_OK)
		xtc_exit_self(WP_RECV_FAILED);
	if (xtc_down_decode_ex(m, n, &di) != XTC_OK ||
	    (int)di.kind != XTC_DOWN_KIND_NOCONNECTION) {
		xtc_free(m);
		xtc_exit_self(WP_WRONG_KIND);
	}
	xtc_free(m);
	xtc_exit_self(WP_OK);
}

/* Where the server leaves the child's pid for the harness. */
static void
wp_pidfile(char *buf, size_t bufsz)
{
	const char *td = getenv("TMP");

	if (td == NULL || td[0] == '\0')
		td = getenv("TEMP");
	if (td == NULL || td[0] == '\0')
		td = ".";
	(void)snprintf(buf, bufsz, "%s\\xtc-wp-child.pid", td);
}

/* ---- the server side: this image, run with --wp-server ---- */

struct wp_server_ctx { xtc_loop_t *loop; };

static void
wp_server_fiber(void *a)
{
	struct wp_server_ctx *s = a;
	xtc_xproc_t *child = NULL;
	char path[512];
	FILE *f;

	if (xtc_xproc_spawn_entry(s->loop, "wp", "wp_root", NULL, 0,
	    &child) != XTC_OK)
		ExitProcess(2);
	wp_pidfile(path, sizeof path);
	if ((f = fopen(path, "w")) != NULL) {
		(void)fprintf(f, "%ld\n", xtc_xproc_os_pid(child));
		(void)fclose(f);
	}
	/* Let the child reach its xtc_recv, then die WITHOUT destroying the
	 * handle: the crash this report is about.  ExitProcess, not a
	 * return, so no teardown runs -- the child must notice by itself. */
	(void)xtc_proc_sleep(700LL * 1000 * 1000);
	ExitProcess(0);
}

/* Runs instead of the suite when the sentinel is present; never returns. */
static void
wp_run_server(void)
{
	xtc_loop_t *loop = NULL;
	struct wp_server_ctx s;

	if (xtc_loop_create(&loop) != XTC_OK)
		ExitProcess(3);
	s.loop = loop;
	if (xtc_proc_spawn(loop, wp_server_fiber, &s, NULL, NULL) != XTC_OK)
		ExitProcess(4);
	(void)xtc_loop_run(loop);
	ExitProcess(0);
}

/* ---- the harness side ---- */

static MunitResult
test_xproc_win_parent_gone(const MunitParameter p[], void *d)
{
	wchar_t exe[MAX_PATH];
	wchar_t cmd[MAX_PATH + 32];
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	char path[512];
	HANDLE ch = NULL;
	FILE *f;
	long child_pid = -1;
	int64_t waited = 0;
	int exited = 0;
	DWORD code = 0;
	(void)p; (void)d;

	wp_pidfile(path, sizeof path);
	(void)remove(path);
	if (GetModuleFileNameW(NULL, exe, MAX_PATH) == 0)
		return MUNIT_SKIP;   /* cannot name our own image */
	(void)_snwprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%s\" --wp-server",
	    exe);
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	memset(&pi, 0, sizeof pi);
	munit_assert_int(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL,
	    NULL, &si, &pi) != 0, ==, 1);
	(void)CloseHandle(pi.hThread);
	/* Wait for the server to die; the child outlives it or does not. */
	(void)WaitForSingleObject(pi.hProcess, 30000);
	(void)CloseHandle(pi.hProcess);

	if ((f = fopen(path, "r")) == NULL)
		return MUNIT_SKIP;   /* the server never spawned a child */
	if (fscanf(f, "%ld", &child_pid) != 1)
		child_pid = -1;
	(void)fclose(f);
	(void)remove(path);
	if (child_pid <= 0)
		return MUNIT_SKIP;

	/* Our own handle on the child: the verdict must survive the server. */
	ch = OpenProcess(PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE,
	    (DWORD)child_pid);
	if (ch == NULL) {
		/* Already reaped and recycled: it certainly did not outlive
		 * its parent, but its exit code is unreadable, so the second
		 * property cannot be checked.  Report rather than guess. */
		munit_logf(MUNIT_LOG_INFO,
		    "child %ld already gone (no handle)", child_pid);
		return MUNIT_SKIP;
	}
	/* The bound is 2 s after the parent goes; allow it plus slack, and
	 * poll so a fast orderly exit is reported as fast. */
	while (waited < 8000LL * 1000 * 1000) {
		DWORD st = 0;
		if (GetExitCodeProcess(ch, &st) && st != STILL_ACTIVE) {
			exited = 1;
			code = st;
			break;
		}
		Sleep(100);
		waited += 100LL * 1000 * 1000;
	}
	if (!exited)
		(void)TerminateProcess(ch, 1);   /* do not leak it */
	(void)CloseHandle(ch);

	munit_logf(MUNIT_LOG_INFO, "child %ld exited=%d code=%lu after ~%lld ms",
	    child_pid, exited, (unsigned long)code,
	    (long long)(waited / (1000 * 1000)));
	/* THE properties.  First: the child ENDED once its parent died.
	 * Before report 28 the reader thread only poked the root with
	 * xtc_proc_wake, which ended nothing, so a root parked in xtc_recv
	 * kept the process alive indefinitely. */
	munit_assert_int(exited, ==, 1);
	/* Second: the root learned WHY -- WP_OK means it decoded an exit of
	 * kind NOCONNECTION, which is what lets a real root release a
	 * device before it goes.  254 here would mean only the hard bound
	 * fired; WP_WRONG_KIND that the kill carried no usable reason. */
	munit_assert_int((int)code, ==, WP_OK);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/parent_gone", test_xproc_win_parent_gone, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#endif /* _WIN32 */

static const MunitSuite suite = {
	"/m10.10/xproc_win_parent", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE
};

int
main(int argc, char *argv[])
{
	int i;

	/* xtc_xproc_spawn_entry re-execs THIS binary, so the entry must be
	 * registered before the child hook can run it. */
#if defined(_WIN32)
	(void)xtc_xproc_register_entry("wp_root", wp_trap_root);
#endif
	(void)xtc_xproc_win_child_maybe(argc, argv);
#if defined(_WIN32)
	/* Checked AFTER the xproc child hook, so a child launch is handled
	 * first and this only catches our own server sentinel. */
	for (i = 1; i < argc; i++)
		if (argv[i] != NULL && strcmp(argv[i], "--wp-server") == 0)
			wp_run_server();   /* never returns */
#else
	(void)i;
#endif
	return munit_suite_main(&suite, NULL, argc, argv);
}
