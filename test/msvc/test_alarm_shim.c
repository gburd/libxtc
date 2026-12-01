/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/test_alarm_shim.c
 *	The MSVC alarm() shim (src/inc/compat/unistd.h) must behave like
 *	the POSIX hang guard the tests use it as: alarm(0) cancels, a
 *	second alarm(n) resets the deadline rather than leaving the first
 *	one armed, and an armed guard that is never disarmed still ends
 *	the process.  Before 2.1.9 on this line (2.4 on main) the shim
 *	started a thread per call that _exit(3)d after its own sleep, so
 *	a test that armed a guard, finished the guarded part and disarmed
 *	it died anyway.
 *
 *	Standalone (no munit, which needs <sys/wait.h>): exit 0 pass,
 *	nonzero fail.  Run with the argument "fire" it is the child of
 *	the last case below and ends with code 3.
 */

#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "unistd.h"   /* the shim under test */

/* Run this program again with "fire" and report its exit code, or -1 if
 * it could not be run or did not finish in 30 s. */
static int
child_exit_code(void)
{
	PROCESS_INFORMATION pi;
	STARTUPINFOA si;
	char cmd[MAX_PATH + 32];
	DWORD code = 0;

	if (GetModuleFileNameA(NULL, cmd, MAX_PATH) == 0)
		return -1;
	strcat(cmd, " fire");
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	memset(&pi, 0, sizeof pi);
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si,
	    &pi))
		return -1;
	if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0 ||
	    !GetExitCodeProcess(pi.hProcess, &code))
		code = (DWORD)-1;
	(void)CloseHandle(pi.hThread);
	(void)CloseHandle(pi.hProcess);
	return (int)code;
}

int
main(int argc, char **argv)
{
	int code;

	if (argc > 1 && strcmp(argv[1], "fire") == 0) {
		alarm(1);
		Sleep(60000);   /* the guard must end this */
		return 0;       /* reached only if the guard never fired */
	}

	/* alarm(0) cancels.  Arm a one-second guard, disarm it, then
	 * outlive it; the old shim's thread fires here. */
	alarm(1);
	alarm(0);
	Sleep(2500);
	printf("cancel OK\n");

	/* A second alarm resets the deadline.  The first guard would fire
	 * one second from now; the second moves it to 30, so this sleep
	 * must finish.  The old shim left the first thread sleeping and
	 * added a second one. */
	alarm(1);
	alarm(30);
	Sleep(2500);
	alarm(0);
	printf("rearm OK\n");

	/* An armed guard that is never disarmed still ends the process,
	 * which is what every caller arms it for. */
	code = child_exit_code();
	if (code != 3) {
		printf("FAIL: an armed guard exited %d, want 3\n", code);
		return 1;
	}
	printf("fire OK\n");
	return 0;
}
