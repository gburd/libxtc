/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * test/msvc/smoke.c
 *
 *	A dependency-free smoke test for the MSVC build.  The munit
 *	harness uses GCC-isms (VLA array parameters via
 *	MUNIT_ARRAY_PARAM, GCC pragmas) that MSVC rejects, so this
 *	standalone test links xtc.lib and exercises a representative
 *	slice of the library that does not need the harness:
 *
 *	  - version + strerror (pure functions)
 *	  - the monotonic / realtime clocks (the Win32 os_time path)
 *	  - a slab cache alloc/free round-trip (Win32 TLS magazines)
 *	  - an lwlock acquire/release (the lock fast path)
 *
 *	Exit code 0 = pass, nonzero = the first failed check.
 */

#include <stdio.h>
#include <string.h>
/* winsock2.h must precede windows.h; WIN32_LEAN_AND_MEAN (set in the
 * build CFLAGS) keeps windows.h from pulling in the older winsock.h,
 * so there is no redefinition clash. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>

#include "xtc.h"
#include "xtc_slab.h"
#include "xtc_lwlock.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_aio.h"
#include "xtc_net.h"
#include "xtc_io.h"
#include "xtc_fs.h"
#include "xtc_xproc.h"
#include "xtc_log.h"
#include "xtc_inject.h"
#include "os_time.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		return 1; \
	} \
} while (0)

/* xtc_logf under cl /std:c11 (_Generic, the conforming preprocessor):
 * the drained record must be exactly this text. */
static char s_logf_rec[256];
static int
smoke_logf_sink(void *user, xtc_log_level_t lvl, const char *buf, size_t len)
{
	const char *body = (const char *)memchr(buf, ']', len);

	(void)user;
	(void)lvl;
	if (body == NULL || len - (size_t)(body - buf) < 9 ||
	    len - (size_t)(body - buf) - 9 >= sizeof s_logf_rec)
		return -1;
	body += 8;
	len -= (size_t)(body - buf) + 1;
	memcpy(s_logf_rec, body, len);
	s_logf_rec[len] = '\0';
	return 0;
}

/* Fault containment: a proc arms a recovery frame, then dereferences a
 * wild pointer.  On Windows the access violation is caught by the
 * Vectored Exception Handler installed by xtc_fault_guard_install,
 * which longjmps back here so xtc_proc_recovery_arm returns nonzero --
 * the proc recovers instead of the process crashing. */
static volatile int s_fault_recovered;
static void
smoke_faulty_proc(void *arg)
{
	volatile int *wild = (volatile int *)0;
	(void)arg;
	if (xtc_proc_recovery_arm() != 0) {
		s_fault_recovered = 1;          /* came back from the fault */
		(void)xtc_exit_self(7);         /* clean contained-fault exit */
		return;
	}
	*wild = 42;                             /* access violation */
}

/* Native IOCP file AIO: a proc writes then reads back a marker through
 * xtc_aio on an OVERLAPPED file handle.  pwrite/pread complete via
 * overlapped ReadFile/WriteFile whose events the loop waits on; fsync
 * has no async form on Windows and is offloaded.  Proves the
 * xtc_io_aio_submit IOCP path end to end. */
static volatile int s_aio_ok;
static int s_aio_fd;
static void
smoke_aio_proc(void *arg)
{
	static const char msg[] = "xtc-iocp-aio-native";
	char buf[64];
	size_t n = 0;
	(void)arg;
	memset(buf, 0, sizeof buf);
	if (xtc_aio_pwrite(s_aio_fd, msg, sizeof msg, 0, &n) != XTC_OK ||
	    n != sizeof msg) { (void)xtc_exit_self(1); return; }
	if (xtc_aio_pread(s_aio_fd, buf, sizeof msg, 0, &n) != XTC_OK ||
	    n != sizeof msg) { (void)xtc_exit_self(2); return; }
	if (memcmp(buf, msg, sizeof msg) != 0) { (void)xtc_exit_self(3); return; }
	(void)xtc_aio_fdatasync(s_aio_fd);   /* offloaded on Windows */
	s_aio_ok = 1;
	(void)xtc_exit_self(0);
}

static const int s_sel_sent[5] = { 1, 2, 42, 3, 4 };
static int s_sel_seen[5];
static int s_sel_n;
static int
smoke_match_42(const xtc_msg_info_t *msg, void *user)
{
	const void *data = msg->data;
	(void)user;
	return *(const int *)data == 42;
}
static int
smoke_match_any(const xtc_msg_info_t *msg, void *user)
{
	(void)msg;
	(void)user;
	return 1;
}
static void
smoke_selective_proc(void *arg)
{
	void *msg; size_t sz; int rc;
	(void)arg;
	/* Pick 42 specifically first, even though it is third in the
	 * mailbox, then drain the rest in arrival order. */
	rc = xtc_recv_match(0, smoke_match_42, NULL, &msg, &sz, NULL,
	    1000LL * 1000 * 1000);
	if (rc != XTC_OK) { (void)xtc_exit_self(1); return; }
	s_sel_seen[s_sel_n++] = *(int *)msg;
	xtc_free(msg);
	while (s_sel_n < 5) {
		rc = xtc_recv_match(0, smoke_match_any, NULL, &msg, &sz, NULL,
		    100LL * 1000 * 1000);
		if (rc != XTC_OK) break;
		s_sel_seen[s_sel_n++] = *(int *)msg;
		xtc_free(msg);
	}
}

/* ---- scenario 1b: multi-op native IOCP file AIO ---------------------
 *
 * The existing smoke_aio_proc proves a single overlapped pwrite+pread
 * at offset 0.  This variant issues SEVERAL positioned pwrites at
 * distinct offsets and reads each back, so more than one overlapped
 * ReadFile/WriteFile completion is reaped from the port within one
 * loop run -- exercising the AIO reap loop, not just a single
 * completion.  Same IOCP overlapped path as smoke_aio_proc; the point
 * is repetition and non-zero offsets. */
#define SMOKE_AIO_BLK   256
#define SMOKE_AIO_N     8
static volatile int s_aio_multi_ok;
static int s_aio_multi_fd;
static void
smoke_aio_multi_proc(void *arg)
{
	char wbuf[SMOKE_AIO_BLK];
	char rbuf[SMOKE_AIO_BLK];
	size_t n = 0;
	int i;
	int64_t off;
	(void)arg;
	for (i = 0; i < SMOKE_AIO_N; i++) {
		off = (int64_t)i * SMOKE_AIO_BLK;
		memset(wbuf, (int)(0x41 + i), sizeof wbuf);
		if (xtc_aio_pwrite(s_aio_multi_fd, wbuf, sizeof wbuf, off,
		    &n) != XTC_OK || n != sizeof wbuf) {
			(void)xtc_exit_self(1); return;
		}
	}
	(void)xtc_aio_fdatasync(s_aio_multi_fd);   /* offloaded on Windows */
	for (i = 0; i < SMOKE_AIO_N; i++) {
		off = (int64_t)i * SMOKE_AIO_BLK;
		memset(rbuf, 0, sizeof rbuf);
		if (xtc_aio_pread(s_aio_multi_fd, rbuf, sizeof rbuf, off,
		    &n) != XTC_OK || n != sizeof rbuf) {
			(void)xtc_exit_self(2); return;
		}
		memset(wbuf, (int)(0x41 + i), sizeof wbuf);
		if (memcmp(rbuf, wbuf, sizeof rbuf) != 0) {
			(void)xtc_exit_self(3); return;
		}
	}
	s_aio_multi_ok = 1;
	(void)xtc_exit_self(0);
}

/* ---- scenario 1c: batched positioned reads (xtc_aio_preadn) ---------
 *
 * xtc_aio_preadn is declared on every platform, so it must work here
 * too: on Windows it takes the blocking-pool path (the IOCP backend's
 * native submit is per op), and that path is the one this checks.  One
 * call reads SMOKE_AIO_N blocks written at distinct offsets, in a
 * scrambled request order and with a distinct length per request, so a
 * result landing on the wrong request shows as a wrong count and wrong
 * bytes rather than passing silently. */
static volatile int s_preadn_ok;
static int s_preadn_fd;
static void
smoke_preadn_proc(void *arg)
{
	xtc_aio_req_t req[SMOKE_AIO_N];
	char bufs[SMOKE_AIO_N][SMOKE_AIO_BLK];
	char want[SMOKE_AIO_BLK];
	size_t wn = 0;
	int i, b;
	(void)arg;

	for (i = 0; i < SMOKE_AIO_N; i++) {
		memset(want, (int)(0x61 + i), sizeof want);
		if (xtc_aio_pwrite(s_preadn_fd, want, sizeof want,
		    (int64_t)i * SMOKE_AIO_BLK, &wn) != XTC_OK ||
		    wn != sizeof want) { (void)xtc_exit_self(1); return; }
	}
	(void)xtc_aio_fdatasync(s_preadn_fd);

	for (i = 0; i < SMOKE_AIO_N; i++) {
		b = (i * 3 + 1) % SMOKE_AIO_N;
		memset(&req[i], 0, sizeof req[i]);
		req[i].size = sizeof req[i];
		req[i].fd = s_preadn_fd;
		req[i].buf = bufs[i];
		req[i].len = (uint32_t)(SMOKE_AIO_BLK - i * 8);
		req[i].off = (int64_t)b * SMOKE_AIO_BLK;
		memset(bufs[i], 0, sizeof bufs[i]);
	}
	if (xtc_aio_preadn(req, SMOKE_AIO_N) != XTC_OK) {
		(void)xtc_exit_self(2);
		return;
	}
	for (i = 0; i < SMOKE_AIO_N; i++) {
		b = (i * 3 + 1) % SMOKE_AIO_N;
		if (req[i].res != (int64_t)req[i].len) {
			(void)xtc_exit_self(3);
			return;
		}
		memset(want, (int)(0x61 + b), sizeof want);
		if (memcmp(bufs[i], want, (size_t)req[i].len) != 0) {
			(void)xtc_exit_self(4);
			return;
		}
	}
	/* An invalid request must fail the whole call with nothing
	 * submitted, which the untouched res of a good one shows. */
	req[2].fd = -1;
	req[0].res = -4242;
	if (xtc_aio_preadn(req, SMOKE_AIO_N) != XTC_E_INVAL ||
	    req[0].res != -4242) {
		(void)xtc_exit_self(5);
		return;
	}
	s_preadn_ok = 1;
	(void)xtc_exit_self(0);
}

/* ---- scenario 2: cross-thread wakeup coalescing ---------------------
 *
 * N worker procs each block in xtc_recv(-1) on their own mailbox; a
 * FOREIGN OS thread then bursts one xtc_send at every worker.  Each
 * cross-thread send that lands while the loop thread is blocked in
 * GetQueuedCompletionStatusEx wakes it through
 * __xtc_io_iocp_wakeup_post -> PostQueuedCompletionStatus, which
 * coalesces (at most one wakeup completion queued at a time).  When
 * every worker has received and exited, n_alive hits 0 and
 * xtc_loop_run returns.  Counts stay modest so it is fast on CI. */
#define SMOKE_XT_N   256
static xtc_pid_t s_xt_pids[SMOKE_XT_N];
static volatile LONG s_xt_recv_count;
static void
smoke_xt_worker(void *arg)
{
	void *msg = NULL;
	size_t sz = 0;
	(void)arg;
	if (xtc_recv(&msg, &sz, -1) == XTC_OK) {
		if (msg != NULL)
			xtc_free(msg);
		(void)InterlockedIncrement(&s_xt_recv_count);
	}
	(void)xtc_exit_self(0);
}
static DWORD WINAPI
smoke_xt_sender(LPVOID param)
{
	int i;
	(void)param;
	/* Fixed 20 ms nudge so the burst lands while the loop
	 * thread is parked in GQCS (the wakeup path we want to hit); the
	 * test is still correct if it lands earlier -- the message just
	 * waits in the mailbox -- so this only biases toward the wakeup
	 * path, it is not load-bearing for correctness. */
	Sleep(20);
	for (i = 0; i < SMOKE_XT_N; i++) {
		int v = i;
		/* Cross-thread send; retry on transient backpressure. */
		while (xtc_send(s_xt_pids[i], &v, sizeof v) != XTC_OK)
			Sleep(1);
	}
	return 0;
}

/* ---- scenario 3: loopback socket echo over the AFD poll path --------
 *
 * Server + client procs on one loop.  All readiness is waited on via
 * xtc_proc_wait_fd(raw Winsock fd, ...), which on Windows drives the
 * IOCP AFD poll and its level-triggered re-arm.  Send/recv is raw
 * Winsock so this test owns every error branch (no dependency on any
 * errno mapping in the library net helpers). */
static const char s_sock_msg[] = "xtc-afd-echo";
static int s_sock_listen_fd;
static int s_sock_client_fd;
static int s_sock_port;
static volatile int s_sock_srv_ok;
static volatile int s_sock_cli_ok;

/* Wait for readiness on a socket fd, then return XTC_OK; a non-OK
 * wait (timeout / error) aborts the caller.  10 s guards a hang. */
static int
smoke_sock_wait(int fd, uint32_t interest)
{
	uint32_t rev = 0;
	return xtc_proc_wait_fd(fd, interest, 10LL * 1000 * 1000 * 1000,
	    &rev);
}

static void
smoke_sock_server(void *arg)
{
	SOCKET conn = INVALID_SOCKET;
	char buf[64];
	int got, sent;
	(void)arg;
	/* Accept: wait for READABLE on the listener (AFD ACCEPT), then
	 * accept the pending connection (retry on WSAEWOULDBLOCK). */
	for (;;) {
		if (smoke_sock_wait(s_sock_listen_fd, XTC_IO_READABLE) != XTC_OK) {
			(void)xtc_exit_self(1); return;
		}
		conn = accept((SOCKET)s_sock_listen_fd, NULL, NULL);
		if (conn != INVALID_SOCKET)
			break;
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			(void)xtc_exit_self(2); return;
		}
	}
	/* Read the request (level-triggered re-arm on the accepted fd). */
	got = 0;
	for (;;) {
		int n = recv(conn, buf + got, (int)(sizeof buf - got), 0);
		if (n > 0) {
			got += n;
			if (got >= (int)sizeof s_sock_msg)
				break;
			continue;
		}
		if (n == 0) { (void)closesocket(conn); (void)xtc_exit_self(3); return; }
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			(void)closesocket(conn); (void)xtc_exit_self(4); return;
		}
		if (smoke_sock_wait((int)conn, XTC_IO_READABLE) != XTC_OK) {
			(void)closesocket(conn); (void)xtc_exit_self(5); return;
		}
	}
	/* Echo it back. */
	sent = 0;
	for (;;) {
		int n = send(conn, s_sock_msg + sent,
		    (int)(sizeof s_sock_msg - sent), 0);
		if (n > 0) {
			sent += n;
			if (sent >= (int)sizeof s_sock_msg)
				break;
			continue;
		}
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			(void)closesocket(conn); (void)xtc_exit_self(6); return;
		}
		if (smoke_sock_wait((int)conn, XTC_IO_WRITABLE) != XTC_OK) {
			(void)closesocket(conn); (void)xtc_exit_self(7); return;
		}
	}
	(void)closesocket(conn);
	s_sock_srv_ok = 1;
	(void)xtc_exit_self(0);
}

static void
smoke_sock_client(void *arg)
{
	int fd = s_sock_client_fd;
	char buf[64];
	int so_err = 0, sent, got;
	int elen = (int)sizeof so_err;
	(void)arg;
	/* Connect completes when the socket is WRITABLE; verify SO_ERROR. */
	if (smoke_sock_wait(fd, XTC_IO_WRITABLE) != XTC_OK) {
		(void)xtc_exit_self(1); return;
	}
	if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR,
	    (char *)&so_err, &elen) != 0 || so_err != 0) {
		(void)xtc_exit_self(2); return;
	}
	/* Send the request. */
	sent = 0;
	for (;;) {
		int n = send((SOCKET)fd, s_sock_msg + sent,
		    (int)(sizeof s_sock_msg - sent), 0);
		if (n > 0) {
			sent += n;
			if (sent >= (int)sizeof s_sock_msg)
				break;
			continue;
		}
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			(void)xtc_exit_self(3); return;
		}
		if (smoke_sock_wait(fd, XTC_IO_WRITABLE) != XTC_OK) {
			(void)xtc_exit_self(4); return;
		}
	}
	/* Read the echo (re-arm READABLE until the full reply arrives). */
	got = 0;
	for (;;) {
		int n = recv((SOCKET)fd, buf + got,
		    (int)(sizeof buf - got), 0);
		if (n > 0) {
			got += n;
			if (got >= (int)sizeof s_sock_msg)
				break;
			continue;
		}
		if (n == 0) { (void)xtc_exit_self(5); return; }
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			(void)xtc_exit_self(6); return;
		}
		if (smoke_sock_wait(fd, XTC_IO_READABLE) != XTC_OK) {
			(void)xtc_exit_self(7); return;
		}
	}
	if (memcmp(buf, s_sock_msg, sizeof s_sock_msg) != 0) {
		(void)xtc_exit_self(8); return;
	}
	s_sock_cli_ok = 1;
	(void)xtc_exit_self(0);
}

/* xtc_xproc child entry: receive an exit code from the parent, exit
 * with it.  Registered under "smoke_xchild" so the re-exec'd smoke.exe
 * resolves it. */
static void
smoke_xchild(void *arg)
{
	int code = 3;
	void *m = NULL; size_t n = 0;
	(void)arg;
	if (xtc_recv(&m, &n, 2000LL * 1000 * 1000) == XTC_OK && n == sizeof(int))
		code = *(int *)m;
	if (m) xtc_free(m);
	(void)xtc_exit_self(code & 0x7f);
}

static void
smoke_inj_noop(const char *name, void *user)
{
	(void)name;
	(void)user;
}

static xtc_loop_t *s_xproc_loop;
static int         s_xproc_reason = -1;
static int         s_xproc_kind = -1;

/* Driver proc: xspawn_entry a child, xsend it 42, xmonitor, recv the
 * DOWN, record the decoded reason. */
static void
smoke_xdriver(void *arg)
{
	xtc_xproc_t *child = NULL;
	int init = 1, code = 42;
	void *m = NULL; size_t n = 0;
	(void)arg;
	if (xtc_xproc_spawn_entry(s_xproc_loop, "xc", "smoke_xchild",
	    &init, sizeof init, &child) != XTC_OK) {
		s_xproc_reason = -2;   /* spawn_entry failed */
		return;
	}
	if (xtc_xproc_monitor(child, NULL) != XTC_OK) {
		s_xproc_reason = -3;   /* monitor failed */
		xtc_xproc_destroy(child); return;
	}
	(void)xtc_xproc_send(child, &code, sizeof code);
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK) {
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			s_xproc_reason = di.reason;
			s_xproc_kind = (int)di.kind;
		} else
			s_xproc_reason = -4;   /* got a msg but not a DOWN */
	} else {
		s_xproc_reason = -5;   /* no DOWN within timeout */
	}
	if (m) xtc_free(m);
	xtc_xproc_destroy(child);
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: survive a crash */
	/* If this exe was re-exec'd as an xtc_xproc child, handle it and
	 * _exit -- must be the FIRST thing in main (before any output). */
	(void)xtc_xproc_register_entry("smoke_xchild", smoke_xchild);
	if (xtc_xproc_win_child_maybe(argc, argv) != 0)
		return 0;   /* unreached on the child path (it _exit()s) */
	/* --- version --- */
	{
		const char *v = xtc_version_string();
		CHECK(v != NULL && v[0] != '\0');
		printf("  ok   version = %s\n", v);
	}

	/* --- strerror --- */
	{
		const char *e = xtc_strerror(XTC_E_NOMEM);
		CHECK(e != NULL && e[0] != '\0');
		printf("  ok   strerror(XTC_E_NOMEM) = %s\n", e);
	}

	/* --- clocks (Win32 os_time path) --- */
	{
		int64_t a = 0, b = 0, r = 0;
		CHECK(__os_clock_mono(&a) == XTC_OK);
		CHECK(__os_clock_mono(&b) == XTC_OK);
		CHECK(b >= a);                 /* monotonic non-decreasing */
		CHECK(__os_clock_real(&r) == XTC_OK);
		CHECK(r > 0);
		printf("  ok   clocks: mono delta=%lld ns, real>0\n",
		    (long long)(b - a));
	}

	/* --- slab cache (Win32 TLS magazines) --- */
	{
		xtc_slab_t *s = NULL;
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		void *p, *q;
		o.obj_size = 64;
		CHECK(xtc_slab_create(&o, &s) == XTC_OK);
		p = xtc_slab_alloc(s);
		CHECK(p != NULL);
		memset(p, 0xab, 64);
		xtc_slab_free(s, p);
		q = xtc_slab_alloc(s);          /* should recycle */
		CHECK(q != NULL);
		xtc_slab_free(s, q);
		xtc_slab_destroy(s);
		printf("  ok   slab alloc/free round-trip\n");
	}

	/* --- lwlock fast path --- */
	{
		xtc_lwlock_t lw;
		CHECK(xtc_lwlock_init(&lw, 0) == XTC_OK);
		CHECK(xtc_lwlock_acquire(&lw, XTC_LWLOCK_EXCLUSIVE) == XTC_OK);
		xtc_lwlock_release(&lw);
		CHECK(xtc_lwlock_acquire(&lw, XTC_LWLOCK_SHARED) == XTC_OK);
		xtc_lwlock_release(&lw);
		xtc_lwlock_destroy(&lw);
		printf("  ok   lwlock acquire/release (X + S)\n");
	}

	/* --- fault containment (Windows SEH / VEH) --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		xtc_pid_t pid;
		s_fault_recovered = 0;
		CHECK(xtc_fault_guard_install() == XTC_OK);
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		po.name = "faulty";
		CHECK(xtc_proc_spawn(loop, smoke_faulty_proc, NULL, &po, &pid)
		    == XTC_OK);
		/* If the VEH did not contain the fault, this process would
		 * crash here instead of returning. */
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(s_fault_recovered == 1);
		xtc_loop_destroy(loop);
		printf("  ok   fault contained (wild write recovered via SEH)\n");
	}

	/* --- native IOCP file AIO (overlapped ReadFile/WriteFile) --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		xtc_pid_t pid;
		char path[MAX_PATH], dir[MAX_PATH];
		HANDLE fh;
		DWORD dn = GetTempPathA(sizeof dir, dir);
		CHECK(dn > 0 && dn < sizeof dir);
		CHECK(GetTempFileNameA(dir, "xtc", 0, path) != 0);
		/* OVERLAPPED handle so the read/write are truly asynchronous. */
		fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
		    CREATE_ALWAYS,
		    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED, NULL);
		CHECK(fh != INVALID_HANDLE_VALUE);
		s_aio_fd = _open_osfhandle((intptr_t)fh, _O_BINARY);
		CHECK(s_aio_fd >= 0);
		s_aio_ok = 0;
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		po.name = "aio";
		CHECK(xtc_proc_spawn(loop, smoke_aio_proc, NULL, &po, &pid)
		    == XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(s_aio_ok == 1);
		xtc_loop_destroy(loop);
		(void)_close(s_aio_fd);            /* closes fh */
		(void)DeleteFileA(path);
		printf("  ok   native IOCP file AIO: overlapped pwrite+pread"
		    " round-trip\n");
	}

	/* --- portable filesystem helpers (xtc_fs): tmpdir + mkstemp +
	 * pwrite/pread round-trip + fsize + stat + unlink on Win32 --- */
	{
		char dir[512], tmpl[600];
		int fd = -1;
		int64_t sz = -1;
		size_t done = 0;
		char buf[32];
		xtc_fs_stat_t st = XTC_FS_STAT_INIT;
		static const char msg[] = "xtc_fs-win";

		CHECK(xtc_fs_tmpdir(dir, sizeof dir) == XTC_OK);
		CHECK(dir[0] != '\0');
		_snprintf(tmpl, sizeof tmpl, "%s\\xtcfs-XXXXXX", dir);
		CHECK(xtc_fs_mkstemp(tmpl, &fd) == XTC_OK && fd >= 0);
		CHECK(xtc_fs_pwrite(fd, msg, sizeof msg, 0, &done) == XTC_OK);
		CHECK(done == sizeof msg);
		CHECK(xtc_fs_fsync(fd) == XTC_OK);
		CHECK(xtc_fs_fsize(fd, &sz) == XTC_OK && sz == (int64_t)sizeof msg);
		memset(buf, 0, sizeof buf);
		done = 0;
		CHECK(xtc_fs_pread(fd, buf, sizeof msg, 0, &done) == XTC_OK);
		CHECK(done == sizeof msg && strcmp(buf, msg) == 0);
		CHECK(xtc_fs_close(fd) == XTC_OK);
		CHECK(xtc_fs_stat(tmpl, &st) == XTC_OK && st.bytes == (int64_t)sizeof msg);
		CHECK(xtc_fs_exists(tmpl) == 1);
		CHECK(xtc_fs_unlink(tmpl) == XTC_OK);
		CHECK(xtc_fs_exists(tmpl) == 0);
		printf("  ok   xtc_fs: tmpdir + mkstemp + pwrite/pread + stat +"
		    " unlink round-trip\n");
	}

	/* Selective receive on the IOCP wakeup path (KNOWN_ISSUES: this
	 * flaked on Windows historically; confirm the round-2 IOCP rewrite
	 * fixed it).  Send 5 before running the loop; the proc pulls 42
	 * first via xtc_recv_match, then drains 1,2,3,4 in arrival order. */
	{
		xtc_loop_t *loop = NULL;
		xtc_pid_t pid;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		int i;
		s_sel_n = 0;
		memset(s_sel_seen, 0, sizeof s_sel_seen);
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		CHECK(xtc_proc_spawn(loop, smoke_selective_proc, NULL, &po,
		    &pid) == XTC_OK);
		for (i = 0; i < 5; i++)
			CHECK(xtc_send(pid, &s_sel_sent[i], sizeof(int))
			    == XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		xtc_loop_destroy(loop);
		CHECK(s_sel_n == 5);
		CHECK(s_sel_seen[0] == 42);
		CHECK(s_sel_seen[1] == 1);
		CHECK(s_sel_seen[2] == 2);
		CHECK(s_sel_seen[3] == 3);
		CHECK(s_sel_seen[4] == 4);
		printf("  ok   selective_receive: 42 first, then 1,2,3,4 in"
		    " order (IOCP wakeup path)\n");
	}

	/* --- multi-op native IOCP file AIO (several overlapped ops reaped
	 * from the port in one run, at distinct offsets) --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		xtc_pid_t pid;
		char path[MAX_PATH], dir[MAX_PATH];
		HANDLE fh;
		DWORD dn = GetTempPathA(sizeof dir, dir);
		CHECK(dn > 0 && dn < sizeof dir);
		CHECK(GetTempFileNameA(dir, "xtc", 0, path) != 0);
		fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
		    CREATE_ALWAYS,
		    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED, NULL);
		CHECK(fh != INVALID_HANDLE_VALUE);
		s_aio_multi_fd = _open_osfhandle((intptr_t)fh, _O_BINARY);
		CHECK(s_aio_multi_fd >= 0);
		s_aio_multi_ok = 0;
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		po.name = "aio-multi";
		CHECK(xtc_proc_spawn(loop, smoke_aio_multi_proc, NULL, &po, &pid)
		    == XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(s_aio_multi_ok == 1);
		xtc_loop_destroy(loop);
		(void)_close(s_aio_multi_fd);       /* closes fh */
		(void)DeleteFileA(path);
		printf("  ok   native IOCP file AIO: %d overlapped pwrite/pread"
		    " ops at distinct offsets\n", SMOKE_AIO_N);
	}

	/* --- xtc_aio_preadn: n positioned reads in one call.  On Windows
	 * this takes the blocking-pool path, which is what it checks. --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		xtc_pid_t pid;
		char path[MAX_PATH], dir[MAX_PATH];
		HANDLE fh;
		DWORD dn = GetTempPathA(sizeof dir, dir);
		CHECK(dn > 0 && dn < sizeof dir);
		CHECK(GetTempFileNameA(dir, "xtp", 0, path) != 0);
		fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
		    CREATE_ALWAYS,
		    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED, NULL);
		CHECK(fh != INVALID_HANDLE_VALUE);
		s_preadn_fd = _open_osfhandle((intptr_t)fh, _O_BINARY);
		CHECK(s_preadn_fd >= 0);
		s_preadn_ok = 0;
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		po.name = "preadn";
		CHECK(xtc_proc_spawn(loop, smoke_preadn_proc, NULL, &po, &pid)
		    == XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(s_preadn_ok == 1);
		xtc_loop_destroy(loop);
		(void)_close(s_preadn_fd);          /* closes fh */
		(void)DeleteFileA(path);
		printf("  ok   xtc_aio_preadn: %d positioned reads in one call,"
		    " each its own result; an invalid request submits nothing\n",
		    SMOKE_AIO_N);
	}

	/* --- cross-thread wakeup coalescing: a foreign thread bursts
	 * xtc_send at N parked worker procs (PostQueuedCompletionStatus
	 * wakeup path) --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		HANDLE thr;
		int i;
		s_xt_recv_count = 0;
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		po.name = "xt-worker";
		for (i = 0; i < SMOKE_XT_N; i++)
			CHECK(xtc_proc_spawn(loop, smoke_xt_worker, NULL, &po,
			    &s_xt_pids[i]) == XTC_OK);
		/* Launch the foreign sender only after the pids exist; it
		 * sleeps briefly so the loop is parked when the burst lands. */
		thr = CreateThread(NULL, 0, smoke_xt_sender, NULL, 0, NULL);
		CHECK(thr != NULL);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(WaitForSingleObject(thr, 10000) == WAIT_OBJECT_0);
		(void)CloseHandle(thr);
		xtc_loop_destroy(loop);
		CHECK(s_xt_recv_count == SMOKE_XT_N);
		printf("  ok   cross-thread wakeup: %d foreign xtc_send delivered"
		    " (PostQueuedCompletionStatus coalescing)\n", SMOKE_XT_N);
	}

	/* --- loopback socket echo over the AFD poll path -----------------
	 *
	 * A client and a server proc on one loop hand a few bytes around a
	 * 127.0.0.1 TCP connection, driven ENTIRELY by xtc_proc_wait_fd on
	 * the raw Winsock socket fds -- which on Windows routes through the
	 * IOCP AFD poll (IOCTL_AFD_POLL) and its level-triggered re-arm.
	 * We do the send/recv with raw Winsock here (not xtc_net_send_frame)
	 * so all readiness/error handling is under this test's control and
	 * does not depend on any errno mapping in the library net helpers.
	 *
	 * Readiness waited on: WRITABLE for connect completion, ACCEPT
	 * (READABLE on the listener), READABLE for the request, then
	 * READABLE again for the echo -- several distinct AFD arms/re-arms.
	 *
	 * If a listen port cannot be bound on the runner, the scenario is
	 * SKIPPED (not failed): a smoke test must not wedge on a busy port. */
	{
		static const int ports[3] = { 47654, 47655, 47656 };
		xtc_tcp_opts_t topts = XTC_TCP_OPTS_INIT;
		int listen_fd = -1;
		int pi, rc = XTC_E_INTERNAL;
		for (pi = 0; pi < 3; pi++) {
			rc = xtc_net_listen(XTC_NET_INET, "127.0.0.1",
			    ports[pi], &topts, &listen_fd);
			if (rc == XTC_OK)
				break;
		}
		if (rc != XTC_OK) {
			printf("  skip loopback socket echo: no free port on"
			    " 127.0.0.1 (rc=%d)\n", rc);
		} else {
			xtc_loop_t *loop = NULL;
			xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
			xtc_pid_t sp, cp;
			int client_fd = -1;
			s_sock_listen_fd = listen_fd;
			s_sock_port = ports[pi];
			s_sock_srv_ok = 0;
			s_sock_cli_ok = 0;
			CHECK(xtc_net_dial(XTC_NET_INET, "127.0.0.1",
			    s_sock_port, &topts, &client_fd) == XTC_OK);
			s_sock_client_fd = client_fd;
			CHECK(xtc_loop_create(&loop) == XTC_OK);
			po.name = "sock-srv";
			CHECK(xtc_proc_spawn(loop, smoke_sock_server, NULL, &po,
			    &sp) == XTC_OK);
			po.name = "sock-cli";
			CHECK(xtc_proc_spawn(loop, smoke_sock_client, NULL, &po,
			    &cp) == XTC_OK);
			CHECK(xtc_loop_run(loop) == XTC_OK);
			xtc_loop_destroy(loop);
			xtc_net_close(client_fd);
			xtc_net_close(listen_fd);
			/* The loopback socket echo scenario is now a HARD GATE
			 * (fixed 2026-07-13 via the AFD async-completion workaround
			 * in __xtc_iocp_repoll_sweep, io_iocp.c -- see
			 * docs/KNOWN_ISSUES.md).  Verified across 5+ consecutive
			 * clean runs plus an ASan build before promoting from SKIP
			 * to CHECK; a regression here means the workaround broke. */
			CHECK(s_sock_srv_ok == 1 && s_sock_cli_ok == 1);
			printf("  ok   loopback socket echo:"
			    " connect/accept/echo via AFD poll"
			    " (level-triggered re-arm)\n");
		}
	}

	/* --- AFD repoll-sweep scale regression -------------------------
	 *
	 * Guards the batched-probe design in __xtc_iocp_repoll_sweep
	 * (io_iocp.c): register many sockets that will NEVER become ready
	 * (idle, no data ever sent -- the exact case the AFD async-
	 * completion bug forces onto the repoll sweep) and poll for a
	 * short bounded window.  A per-socket (non-batched) cancel+rearm
	 * design measured 50-98% CPU at 1,000-5,000 such sockets; the
	 * batched design measures ~0%.  256 sockets / 1.5s keeps this fast
	 * in CI while still exercising several sweep passes across
	 * multiple XTC_IOCP_REPOLL_BATCH-sized batches (64 per batch). */
	{
		enum { N_IDLE = 256 };
		xtc_io_t *io = NULL;
		SOCKET idle_ls[N_IDLE], idle_cs[N_IDLE], idle_ss[N_IDLE];
		int i, ok_count = 0;
		FILETIME c0, e0, k0, u0, c1, e1, k1, u1;
		ULARGE_INTEGER ku0, uu0, ku1, uu1;
		LARGE_INTEGER freq, t0, t1;
		double wall_s, cpu_ms;

		CHECK(xtc_io_create(&io) == XTC_OK);
		for (i = 0; i < N_IDLE; i++) {
			struct sockaddr_in a;
			int alen = sizeof a;
			u_long nb = 1;

			idle_ls[i] = socket(AF_INET, SOCK_STREAM, 0);
			memset(&a, 0, sizeof a);
			a.sin_family = AF_INET;
			a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			a.sin_port = 0;
			(void)bind(idle_ls[i], (struct sockaddr *)&a, sizeof a);
			(void)listen(idle_ls[i], 1);
			(void)getsockname(idle_ls[i], (struct sockaddr *)&a, &alen);
			(void)ioctlsocket(idle_ls[i], FIONBIO, &nb);
			idle_cs[i] = socket(AF_INET, SOCK_STREAM, 0);
			(void)ioctlsocket(idle_cs[i], FIONBIO, &nb);
			(void)connect(idle_cs[i], (struct sockaddr *)&a, sizeof a);
		}
		Sleep(200);
		for (i = 0; i < N_IDLE; i++) {
			u_long nb = 1;
			idle_ss[i] = accept(idle_ls[i], NULL, NULL);
			(void)ioctlsocket(idle_ss[i], FIONBIO, &nb);
			if (xtc_io_reg_fd(io, (int)idle_ss[i], XTC_IO_READABLE,
			    (void *)(intptr_t)(i + 1)) == XTC_OK)
				ok_count++;
		}
		CHECK(ok_count == N_IDLE);

		GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&t0);
		do {
			xtc_io_event_t ev[64];
			int n_out = 0;
			(void)xtc_io_poll(io, ev, 64, 50LL * 1000 * 1000, &n_out);
			QueryPerformanceCounter(&t1);
		} while ((double)(t1.QuadPart - t0.QuadPart) / freq.QuadPart
		    < 1.5);
		GetProcessTimes(GetCurrentProcess(), &c1, &e1, &k1, &u1);

		memcpy(&ku0, &k0, sizeof ku0); memcpy(&uu0, &u0, sizeof uu0);
		memcpy(&ku1, &k1, sizeof ku1); memcpy(&uu1, &u1, sizeof uu1);
		wall_s = (double)(t1.QuadPart - t0.QuadPart) / freq.QuadPart;
		cpu_ms = (double)((ku1.QuadPart - ku0.QuadPart) +
		    (uu1.QuadPart - uu0.QuadPart)) / 10000.0;

		for (i = 0; i < N_IDLE; i++)
			(void)xtc_io_del_fd(io, (int)idle_ss[i]);
		xtc_io_destroy(io);
		for (i = 0; i < N_IDLE; i++) {
			(void)closesocket(idle_ls[i]);
			(void)closesocket(idle_cs[i]);
			(void)closesocket(idle_ss[i]);
		}

		/* Generous bound: the batched sweep measured ~0% CPU at this
		 * scale; a per-socket (non-batched) regression measured 50%+
		 * at 1000 sockets, so even a partial regression at N_IDLE=256
		 * would clear 25% of wall time easily.  25% keeps this robust
		 * to CI-runner noise while still catching a real regression. */
		CHECK(cpu_ms < wall_s * 1000.0 * 0.25);
		printf("  ok   AFD repoll-sweep scale: %d idle pending sockets, "
		    "%.0fms CPU / %.0fms wall (batched probe, not O(n) per "
		    "socket)\n", N_IDLE, cpu_ms, wall_s * 1000.0);
	}

	/* --- cross-process spawn/monitor (xtc_xproc on Windows) --- */
	{
		xtc_loop_t *loop = NULL;
		xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		s_xproc_loop = loop;
		s_xproc_reason = -1;
		CHECK(xtc_proc_spawn(loop, smoke_xdriver, NULL, &po, NULL)
		    == XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		/* The child (a re-exec of smoke.exe) exits with the 42 we
		 * sent; the parent's monitor delivers a DOWN decoding to it.
		 * The full path -- re-exec + sentinel + loopback control
		 * connect + dedicated reader thread + shadow-proc monitor +
		 * exit-latch loop wakeup -- works end to end on Windows as of
		 * the coro_winfiber stack-reserve fix + the slab Win32-fiber
		 * magazine fix, so this is now a HARD GATE, not a SKIP. */
		if (s_xproc_reason != 42)
			fprintf(stderr, "  xtc_xproc: DOWN reason %d, want 42\n",
			    s_xproc_reason);
		CHECK(s_xproc_reason == 42);
		printf("  ok   xtc_xproc: re-exec child spawn+send+monitor, "
		    "DOWN reason=42\n");
		xtc_loop_destroy(loop);
	}

	/* --- xtc_xproc: an unknowable child fate is NOCONNECTION --- */
	{
		xtc_loop_t *loop = NULL;
		CHECK(xtc_inject_attach("xproc.shadow.wait_fail",
		          smoke_inj_noop, NULL) == XTC_OK);
		CHECK(xtc_loop_create(&loop) == XTC_OK);
		s_xproc_loop = loop;
		s_xproc_kind = -1;
		CHECK(xtc_proc_spawn(loop, smoke_xdriver, NULL, NULL, NULL) ==
		    XTC_OK);
		CHECK(xtc_loop_run(loop) == XTC_OK);
		CHECK(xtc_inject_detach("xproc.shadow.wait_fail") == XTC_OK);
		CHECK(s_xproc_kind == XTC_DOWN_KIND_NOCONNECTION);
		printf("  ok   xtc_xproc: shadow wait failure, DOWN kind="
		       "NOCONNECTION\n");
		xtc_loop_destroy(loop);
	}

	/* --- xtc_logf --- */
	{
		xtc_log_opts_t lo = XTC_LOG_OPTS_INIT;
		xtc_log_t *lg = NULL;
		const char *want = "18446744073709551615 -9223372036854775808 "
		                   "42 0000beef <1.2.3> (null)";
		xtc_pid_t lp = { 1, 2, 3 };
		uint64_t big = UINT64_MAX;
		int64_t neg = INT64_MIN;
		size_t z = 42;

		lo.sink = smoke_logf_sink;
		lo.sink_fd = -1;
		CHECK(xtc_log_create(&lo, &lg) == XTC_OK);
		xtc_logf_to(lg, XTC_LOG_INFO, "{} {} {} {:08x} {} {}", big, neg,
		    z, 0xbeefu, lp, (const char *)NULL);
		CHECK(xtc_log_drain(lg) == 1);
		CHECK(strcmp(s_logf_rec, want) == 0);
		xtc_log_destroy(lg);
		printf("  ok   xtc_logf: %s\n", s_logf_rec);
	}

	printf("All MSVC smoke checks passed.\n");
	return 0;
}
