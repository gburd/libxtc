/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/compat/unistd.h
 *
 *	The sliver of <unistd.h> libxtc reaches on Windows (read, write,
 *	close, and the ssize_t type), mapped to the MSVC CRT, for the
 *	MSVC build.  Platform-specific I/O backends that use the rest of
 *	<unistd.h> (io_epoll/io_kqueue/io_solaris) compile to empty
 *	translation units on Windows because IOCP is selected, so their
 *	unistd usage is never reached.
 */

#ifndef XTC_COMPAT_UNISTD_H
#define XTC_COMPAT_UNISTD_H

#if !defined(_MSC_VER)
#  error "compat/unistd.h is the MSVC-only shim"
#endif

#include <io.h>          /* _read, _write, _close, _pipe, _get_osfhandle */
#include <fcntl.h>       /* _O_BINARY for the pipe shim */
#include <stdio.h>       /* SEEK_SET, which POSIX unistd.h provides */
#include <errno.h>
#include <string.h>
#include <windows.h>     /* ReadFile/WriteFile for the pread/pwrite shim */
#include <sys/types.h>   /* off_t (UCRT provides it -- do not redefine) */
#include <BaseTsd.h>     /* SSIZE_T */

typedef SSIZE_T ssize_t;

static __inline ssize_t xtc__read(int fd, void *buf, size_t n)
{ return _read(fd, buf, (unsigned)n); }
static __inline ssize_t xtc__write(int fd, const void *buf, size_t n)
{ return _write(fd, buf, (unsigned)n); }

/* pread/pwrite: positional I/O over Win32.  The CRT has no positional
 * read or write, so ReadFile/WriteFile take the offset in an OVERLAPPED,
 * per call, and two threads at once each get their own offset.  On a
 * synchronous handle the call still moves the file pointer to the end
 * of the transfer, as xtc_fs_pread does; only a _read/_write on the
 * same descriptor sees that. */
static __inline ssize_t
xtc__prw(int fd, void *buf, size_t n, off_t off, int wr)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	OVERLAPPED ov;
	DWORD got = 0;
	BOOL ok;

	if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
	memset(&ov, 0, sizeof ov);
	ov.Offset = (DWORD)((unsigned __int64)off & 0xFFFFFFFFu);
	ov.OffsetHigh = (DWORD)((unsigned __int64)off >> 32);
	ok = wr ? WriteFile(h, buf, (DWORD)n, &got, &ov)
	    : ReadFile(h, buf, (DWORD)n, &got, &ov);
	if (ok) return (ssize_t)got;
	if (!wr && GetLastError() == ERROR_HANDLE_EOF) return 0;
	errno = EIO;
	return -1;
}
static __inline ssize_t xtc__pread(int fd, void *buf, size_t n, off_t off)
{ return xtc__prw(fd, buf, n, off, 0); }
static __inline ssize_t xtc__pwrite(int fd, const void *buf, size_t n, off_t off)
{ return xtc__prw(fd, (void *)buf, n, off, 1); }
/* POSIX pipe(fds) -> a binary CRT pipe; the blocking pool's wakeup
 * channel.  4 KiB is ample for the single wakeup byte it carries. */
static __inline int xtc__pipe(int fds[2])
{ return _pipe(fds, 4096, _O_BINARY); }

/* usleep: POSIX microsecond sleep over Win32.  Sleep()'s 1 ms floor
 * bounds the resolution; rounds up so a sub-ms request is not a no-op.
 * Test-thread pacing (the only reach here) tolerates the coarsening. */
#include <windows.h>
static __inline int xtc__usleep(unsigned usec)
{ Sleep((DWORD)((usec + 999) / 1000)); return 0; }

/* mkstemp: POSIX atomic temp-file create+open over Win32.  _mktemp_s
 * fills the trailing XXXXXX in place (mutating the caller's template,
 * as mkstemp does), then _open with _O_CREAT|_O_EXCL gives the same
 * create-if-not-exists semantics.  _O_NOINHERIT keeps the descriptor out
 * of a spawned child, as O_CLOEXEC does on POSIX.  Returns an open fd or
 * -1. */
#include <string.h>
#include <sys/stat.h>
#include <process.h>     /* _getpid */
static __inline int xtc__mkstemp(char *tmpl)
{
	if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0)
		return -1;
	return _open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY |
	    _O_NOINHERIT, _S_IREAD | _S_IWRITE);
}

#define read(fd, buf, n)   xtc__read((fd), (buf), (n))
#define write(fd, buf, n)  xtc__write((fd), (buf), (n))
#define pread(fd, buf, n, off)   xtc__pread((fd), (buf), (n), (off))
#define pwrite(fd, buf, n, off)  xtc__pwrite((fd), (buf), (n), (off))
#define close(fd)          _close(fd)
#define pipe(fds)          xtc__pipe(fds)
#define unlink(p)          _unlink((p))
#define fdopen(fd, mode)   _fdopen((fd), (mode))
#define usleep(usec)       xtc__usleep((usec))
#define mkstemp(tmpl)      xtc__mkstemp((tmpl))
#define getpid()           _getpid()

/* alarm(sec): POSIX arms SIGALRM for sec seconds from now, and sec == 0
 * cancels a pending one.  Win32 has no SIGALRM, but every caller that
 * reaches this shim uses alarm purely as a hang guard ("abort the
 * process if the guarded part runs longer than sec seconds") and then
 * disarms it, so emulate exactly that: ONE waitable timer, which
 * alarm(n) re-arms (SetWaitableTimer REPLACES the due time, so a second
 * call resets the guard rather than adding a second one) and alarm(0)
 * cancels, watched by one thread that terminates the process when it
 * fires.  A healthy guarded part disarms the timer and the thread goes
 * back to waiting; it dies with the process.
 *
 * NB: the timer is one per translation unit that calls alarm, the shim
 * being a header, and the return value is always 0 rather than POSIX's
 * "seconds left on the previous alarm".  Neither matters to a hang
 * guard, and no caller that reaches this shim arms it from two
 * translation units or reads the value. */
static HANDLE xtc__alarm_timer;   /* the one timer, valid once state == 2 */
static long   xtc__alarm_state;   /* 0 unstarted, 1 starting, 2 ready */
static long   xtc__alarm_armed;   /* 1 while a due time is set */

static __inline unsigned long __stdcall xtc__alarm_thread(void *arg)
{
	(void)arg;
	for (;;) {
		if (WaitForSingleObject(xtc__alarm_timer, INFINITE) !=
		    WAIT_OBJECT_0)
			return 0;
		/* The fire and a concurrent alarm(0) both take the armed
		 * flag, so exactly one of them acts: a timer cancelled after
		 * it signalled but before this ran does not kill the process,
		 * and the thread goes back to waiting for the next arm. */
		if (InterlockedExchange(&xtc__alarm_armed, 0) == 1)
			_exit(3);   /* SIGALRM's default action is terminate */
	}
}

/* Create the timer and its thread, once per process.  0 on success, -1
 * if either could not be created (the caller then arms nothing, as a
 * POSIX alarm that the kernel refused would). */
static __inline int xtc__alarm_start(void)
{
	HANDLE h;
	for (;;) {
		long st = InterlockedCompareExchange(&xtc__alarm_state, 1, 0);
		if (st == 2)
			return 0;
		if (st == 1) {
			Sleep(0);   /* another caller is creating them */
			continue;
		}
		xtc__alarm_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
		if (xtc__alarm_timer == NULL) {
			(void)InterlockedExchange(&xtc__alarm_state, 0);
			return -1;
		}
		h = CreateThread(NULL, 0,
		    (LPTHREAD_START_ROUTINE)xtc__alarm_thread, NULL, 0, NULL);
		if (h == NULL) {
			(void)CloseHandle(xtc__alarm_timer);
			xtc__alarm_timer = NULL;
			(void)InterlockedExchange(&xtc__alarm_state, 0);
			return -1;
		}
		(void)CloseHandle(h);   /* the thread runs to process exit */
		(void)InterlockedExchange(&xtc__alarm_state, 2);
		return 0;
	}
}

static __inline unsigned xtc__alarm(unsigned sec)
{
	LARGE_INTEGER due;

	if (sec == 0) {
		(void)InterlockedExchange(&xtc__alarm_armed, 0);
		if (InterlockedCompareExchange(&xtc__alarm_state, 2, 2) == 2)
			(void)CancelWaitableTimer(xtc__alarm_timer);
		return 0;
	}
	if (xtc__alarm_start() != 0)
		return 0;
	/* A negative due time is relative, in 100 ns ticks. */
	due.QuadPart = -((LONGLONG)sec * 10000000);
	(void)InterlockedExchange(&xtc__alarm_armed, 1);
	if (!SetWaitableTimer(xtc__alarm_timer, &due, 0, NULL, NULL, FALSE))
		(void)InterlockedExchange(&xtc__alarm_armed, 0);
	return 0;
}
#define alarm(sec)         xtc__alarm((sec))

#endif /* XTC_COMPAT_UNISTD_H */
