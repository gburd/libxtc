/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/test_crash_dump.c
 *	xtc_crash_handler_install on Windows (davros report 64): a crash
 *	the fault guard does not contain writes the banner, the backtrace,
 *	and the loop and proc listing to standard error, and the process
 *	still ends with the exception's own exit status, which is what
 *	xtc_xproc reports as a child's signal.  Through v2026.12.21 the call
 *	returned XTC_E_NOSYS and such a crash printed nothing.  The Windows
 *	form of test/m12/test_dump.c's crash cases.
 *
 *	Standalone (no munit, which needs <sys/wait.h>): exit 0 pass,
 *	nonzero fail.  Each case runs this program again with the case's
 *	name and checks the child's exit code and standard error.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "xtc.h"
#include "xtc_dump.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_recovery.h"
#include "xtc_thread.h"

/* ---- the child: install, then crash as argv[1] says ---- */

static volatile int g_zero;
static volatile LONG g_in;

static void
fault_segv(void)
{
	*(volatile int *)(ULONG_PTR)16 = 1;
}

static DWORD WINAPI
segv_thread(LPVOID arg)
{
	(void)arg;
	fault_segv();
	return 0;
}

/* Run fn on a plain thread, outside any proc, and wait for it. */
static void
on_plain_thread(LPTHREAD_START_ROUTINE fn)
{
	HANDLE h = CreateThread(NULL, 0, fn, NULL, 0, NULL);

	if (h != NULL)
		(void)WaitForSingleObject(h, INFINITE);
}

/*
 * Every one of these threads faults at once, as a bad index in a
 * data-parallel kernel does: each checks in and spins until all have,
 * so the faults land within microseconds of each other.
 */
#define ALL_THREADS 4

static DWORD WINAPI
all_thread(LPVOID arg)
{
	(void)arg;
	(void)InterlockedIncrement(&g_in);
	while (g_in < ALL_THREADS)
		;
	fault_segv();
	return 0;
}

static void
fault_all(void)
{
	HANDLE h[ALL_THREADS];
	int i;

	for (i = 0; i < ALL_THREADS; i++)
		h[i] = CreateThread(NULL, 0, all_thread, NULL, 0, NULL);
	(void)WaitForMultipleObjects(ALL_THREADS, h, TRUE, INFINITE);
}

/* As all_thread, but each thread calls abort(). */
static DWORD WINAPI
abort_thread(LPVOID arg)
{
	(void)arg;
	(void)InterlockedIncrement(&g_in);
	while (g_in < ALL_THREADS)
		;
	abort();
	return 0;
}

/*
 * An application's own unhandled-exception filter, set between two
 * installs of the crash handler, that passes on to the filter it
 * displaced, as a well-behaved one does.  It says each time it runs.
 */
static LPTOP_LEVEL_EXCEPTION_FILTER g_app_prev;

static LONG WINAPI
app_filter(EXCEPTION_POINTERS *ep)
{
	static const char line[] = "app filter called\n";
	DWORD w;

	(void)WriteFile(GetStdHandle(STD_ERROR_HANDLE), line,
	    sizeof line - 1, &w, NULL);
	return g_app_prev != NULL ? g_app_prev(ep) : EXCEPTION_CONTINUE_SEARCH;
}

/*
 * The stall case's standard error: a pipe this program reads itself,
 * passing on what it reads to the parent until the banner has gone by,
 * and then nothing more, so the rest of the dump fills the pipe and the
 * thread writing it blocks for good.
 */
static HANDLE g_stall_rd;
static HANDLE g_stall_to;

static DWORD WINAPI
stall_reader(LPVOID arg)
{
	static char seen[4096];
	DWORD got, w, n = 0;

	(void)arg;
	while (n < sizeof seen - 1 &&
	    ReadFile(g_stall_rd, seen + n, 1, &got, NULL) && got == 1) {
		n++;
		seen[n] = '\0';
		if (strstr(seen, "fatal signal") != NULL && seen[n - 1] == '\n')
			break;
	}
	(void)WriteFile(g_stall_to, seen, n, &w, NULL);
	Sleep(INFINITE);
	return 0;
}

/* Enough parked procs that their listing overfills the pipe. */
#define STALL_PROCS 200

/* Each frame keeps 512 bytes live across the call, so the recursion is
 * neither a loop nor a tail call.  Unbounded on purpose (C4717). */
#pragma warning(push)
#pragma warning(disable : 4717)
static int
overflow(int n)
{
	volatile char buf[512];

	buf[0] = (char)n;
	return overflow(n + 1) + buf[0];
}
#pragma warning(pop)

static void
overflow_fn(void *arg)
{
	(void)arg;
	(void)overflow(0);
}

/* A proc that sleeps, so the loop has a parked proc to list. */
static void
sleeper(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(60LL * 1000 * 1000 * 1000);
}

/* A proc that faults on a plain thread while the loop runs. */
static void
starter(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(100LL * 1000 * 1000);
	on_plain_thread(segv_thread);
}

/* A proc that has every thread fault at once while the loop runs. */
static void
all_starter(void *arg)
{
	(void)arg;
	(void)xtc_proc_sleep(100LL * 1000 * 1000);
	fault_all();
}

/* A proc that faults itself: the guard contains it. */
static void
victim(void *arg)
{
	(void)arg;
	fault_segv();
}

static int g_down;

static void
watcher(void *arg)
{
	xtc_pid_t v;
	uint64_t ref;
	void *m = NULL;
	size_t n = 0;

	if (xtc_proc_spawn_monitor(arg, victim, NULL, NULL, &v, &ref) !=
	    XTC_OK)
		return;
	if (xtc_recv(&m, &n, 5LL * 1000 * 1000 * 1000) == XTC_OK) {
		g_down = 1;
		xtc_free(m);
	}
}

static int
child(const char *how)
{
	xtc_loop_t *loop = NULL;
	xtc_thread_t *t = NULL;

	/* No error-reporting dialog for the crash; the exit status is the
	 * same either way. */
	(void)SetErrorMode(GetErrorMode() | SEM_NOGPFAULTERRORBOX);
	if (strcmp(how, "guard_first") == 0) {
		(void)xtc_fault_guard_install();
		(void)xtc_crash_handler_install();
		on_plain_thread(segv_thread);
		return 96;
	}
	if (strcmp(how, "cycle") == 0) {
		fprintf(stderr, "install rc %d\n", xtc_crash_handler_install());
		g_app_prev = SetUnhandledExceptionFilter(app_filter);
		fprintf(stderr, "install rc %d\n", xtc_crash_handler_install());
		fflush(stderr);
		on_plain_thread(segv_thread);
		return 96;
	}
	if (strcmp(how, "stall") == 0) {
		HANDLE wr;
		int i;

		(void)xtc_crash_handler_install();
		g_stall_to = GetStdHandle(STD_ERROR_HANDLE);
		if (!CreatePipe(&g_stall_rd, &wr, NULL, 4096) ||
		    !SetStdHandle(STD_ERROR_HANDLE, wr) ||
		    CreateThread(NULL, 0, stall_reader, NULL, 0, NULL) == NULL ||
		    xtc_loop_create(&loop) != XTC_OK)
			return 97;
		for (i = 0; i < STALL_PROCS; i++)
			(void)xtc_proc_spawn(loop, sleeper, NULL, NULL, NULL);
		(void)xtc_proc_spawn(loop, all_starter, NULL, NULL, NULL);
		(void)xtc_loop_run(loop);
		return 96;
	}
	/* davros's order, with a second install, which must not chain the
	 * handler to itself.  The result goes to the parent, which checks
	 * it, and the crash goes ahead either way, so that a library with
	 * no handler is seen to print nothing. */
	fprintf(stderr, "install rc %d\n", xtc_crash_handler_install());
	(void)xtc_fault_guard_install();
	fprintf(stderr, "install rc %d\n", xtc_crash_handler_install());
	fflush(stderr);
	if (strcmp(how, "segv") == 0) {
		on_plain_thread(segv_thread);
	} else if (strcmp(how, "abort") == 0) {
		abort();
	} else if (strcmp(how, "div") == 0) {
		volatile int x = 1 / g_zero;
		(void)x;
	} else if (strcmp(how, "all") == 0) {
		fault_all();
	} else if (strcmp(how, "abort_all") == 0) {
		HANDLE h[ALL_THREADS];
		int i;

		for (i = 0; i < ALL_THREADS; i++)
			h[i] = CreateThread(NULL, 0, abort_thread, NULL, 0, NULL);
		(void)WaitForMultipleObjects(ALL_THREADS, h, TRUE, INFINITE);
	} else if (strcmp(how, "overflow") == 0) {
		if (xtc_thread_spawn(NULL, overflow_fn, NULL, &t) == XTC_OK)
			(void)xtc_thread_join(t, XTC_FOREVER);
	} else if (strcmp(how, "loop") == 0 || strcmp(how, "contain") == 0) {
		if (xtc_loop_create(&loop) != XTC_OK)
			return 97;
		if (how[0] == 'l') {
			(void)xtc_proc_spawn(loop, sleeper, NULL, NULL, NULL);
			(void)xtc_proc_spawn(loop, starter, NULL, NULL, NULL);
		} else {
			(void)xtc_proc_spawn(loop, watcher, loop, NULL, NULL);
		}
		(void)xtc_loop_run(loop);
		return g_down ? 0 : 98;
	}
	return 96;   /* the crash did not end the process */
}

/* ---- the parent: run one case and check what it left ---- */

static char g_out[65536];

/*
 * Run this program with `how`, its standard error (and output) into
 * g_out, and return its exit code, or -1 if it could not be run or did
 * not end in 60 s.  The pipe is large enough for the whole dump, so the
 * child never blocks on it before it ends.
 */
static long long
run_child(const char *how)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	PROCESS_INFORMATION pi;
	STARTUPINFOA si;
	HANDLE rd, wr;
	char cmd[MAX_PATH + 32];
	DWORD code = 0, got, off = 0;

	if (GetModuleFileNameA(NULL, cmd, MAX_PATH) == 0)
		return -1;
	strcat(cmd, " ");
	strcat(cmd, how);
	if (!CreatePipe(&rd, &wr, &sa, 1 << 20))
		return -1;
	(void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	si.hStdOutput = wr;
	si.hStdError = wr;
	memset(&pi, 0, sizeof pi);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si,
	    &pi)) {
		(void)CloseHandle(rd);
		(void)CloseHandle(wr);
		return -1;
	}
	(void)CloseHandle(wr);
	if (WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0) {
		(void)TerminateProcess(pi.hProcess, 1);
		code = (DWORD)-1;
	} else if (!GetExitCodeProcess(pi.hProcess, &code)) {
		code = (DWORD)-1;
	}
	while (off < sizeof g_out - 1 &&
	    ReadFile(rd, g_out + off, (DWORD)(sizeof g_out - 1 - off), &got,
	    NULL) && got > 0)
		off += got;
	g_out[off] = '\0';
	(void)CloseHandle(pi.hThread);
	(void)CloseHandle(pi.hProcess);
	(void)CloseHandle(rd);
	return code == (DWORD)-1 ? -1 : (long long)code;
}

static int
count(const char *hay, const char *needle)
{
	int n = 0;

	while ((hay = strstr(hay, needle)) != NULL) {
		n++;
		hay += strlen(needle);
	}
	return n;
}

static int g_fail;

static void
expect(int ok, const char *how, const char *what)
{
	if (!ok) {
		printf("FAIL %s: %s; output:\n%s\n", how, what, g_out);
		g_fail = 1;
	}
}

/*
 * One crash case: the exit status is the exception's, there is exactly
 * one banner naming `sig`, and the backtrace starts at the faulting
 * frame in this program and lists the loops and procs.
 */
static void
crash_case(const char *how, DWORD status, const char *banner)
{
	long long code = run_child(how);

	expect(code == (long long)status, how, "exit status");
	expect(strcmp(how, "guard_first") == 0 ||
	    count(g_out, "install rc 0") == 2, how, "install XTC_OK");
	expect(count(g_out, "*** xtc fatal signal") == 1, how, "one banner");
	expect(strstr(g_out, banner) != NULL, how, "banner signal");
	expect(strstr(g_out, "thread backtrace (") != NULL, how, "backtrace");
	expect(strstr(g_out, "#0 0x") != NULL &&
	    strstr(g_out, "test_crash_dump.exe+0x") != NULL, how,
	    "frames in this program");
	expect(strstr(g_out, "loops:") != NULL &&
	    strstr(g_out, "procs:") != NULL, how, "loop and proc sections");
	if (!g_fail)
		printf("%s OK: exit 0x%08llx\n", how, code);
}

int
main(int argc, char **argv)
{
	int run, counted = 0;
	long long code, ms;
	ULONGLONG t0;
	SYSTEM_INFO sys;

	if (argc > 1)
		return child(argv[1]);

	crash_case("segv", 0xC0000005, "*** xtc fatal signal 11 ***");
	expect(strstr(g_out, "exception 0xc0000005 at test_crash_dump.exe+")
	    != NULL, "segv", "exception line");
	crash_case("guard_first", 0xC0000005, "*** xtc fatal signal 11 ***");
	crash_case("abort", 0xC0000409, "*** xtc fatal signal 6 ***");
	crash_case("div", 0xC0000094, "*** xtc fatal signal 8 ***");
	crash_case("overflow", 0xC00000FD, "*** xtc fatal signal 11 ***");

	/* The loop with its two procs, one parked on its timer and one
	 * running (waiting for the faulting thread). */
	crash_case("loop", 0xC0000005, "*** xtc fatal signal 11 ***");
	expect(strstr(g_out, "procs=2") != NULL, "loop", "loop line");
	expect(count(g_out, "  <") == 2, "loop", "two proc lines");
	expect(strstr(g_out, "park=timer") != NULL, "loop", "parked sleeper");

	/* A fault in a proc is the guard's to contain: no dump, and the
	 * watcher gets its DOWN. */
	expect(run_child("contain") == 0, "contain", "exit 0");
	expect(strstr(g_out, "xtc fatal") == NULL, "contain", "no dump");

	/* Every thread faults at once: one dump, whole, each time.  The
	 * line counting the waiters shows that they waited for it. */
	for (run = 0; run < 10; run++) {
		crash_case("all", 0xC0000005, "*** xtc fatal signal 11 ***");
		if (strstr(g_out, "more thread(s) faulted") != NULL)
			counted++;
	}
	GetSystemInfo(&sys);
	if (sys.dwNumberOfProcessors >= 2)
		expect(counted > 0, "all", "waiters counted in some run");
	printf("all: %d of 10 runs counted waiters\n", counted);

	/* Every thread aborts at once: never two dumps, and one of the two
	 * ends the C runtime allows.  The dump itself is not checked: a
	 * thread that calls abort() while the runtime has SIGABRT at its
	 * default ends the process at once, under the dump and even before
	 * its banner, with 0xC0000409, or with exit code 3 when it finds
	 * the default inside raise() (see crash_abort in dump.c). */
	for (run = 0; run < 10; run++) {
		long long code = run_child("abort_all");

		expect(code == 0xC0000409LL || code == 3, "abort_all",
		    "exit status");
		expect(count(g_out, "*** xtc fatal signal") <= 1, "abort_all",
		    "at most one banner");
	}

	/* An application filter between two installs: the second install
	 * must not make the filters call each other.  One banner, and the
	 * application's filter runs once. */
	crash_case("cycle", 0xC0000005, "*** xtc fatal signal 11 ***");
	expect(count(g_out, "app filter called") == 1, "cycle",
	    "application filter called once");

	/* The thread writing the dump blocks on a full standard error; the
	 * threads waiting for it end the process after their 10 s, with the
	 * fault's status, and nothing else is printed. */
	t0 = GetTickCount64();
	code = run_child("stall");
	ms = (long long)(GetTickCount64() - t0);
	expect(code == 0xC0000005, "stall", "exit status");
	expect(count(g_out, "*** xtc fatal signal 11 ***") == 1, "stall",
	    "one banner");
	expect(ms >= 9000 && ms < 30000, "stall", "ends after the wait");
	printf("stall: exit 0x%08llx after %lld ms\n", code, ms);
	return g_fail;
}
