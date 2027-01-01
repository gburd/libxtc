/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m10/test_xproc.c
 *	Cross-fork spawn / send / monitor (src/orc/xproc.c).  A parent
 *	forks a child running an xtc runtime, sends it a message, and
 *	monitors it so the child's exit surfaces as a normal xtc DOWN with
 *	the exit code decoded from the child's waitpid status.
 *
 *	POSIX only (fork); the whole suite SKIPs on Windows.
 */

#include <stdint.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_xproc.h"
#include "xtc_orc.h"   /* 21.5(b): xtc_xproc_child_body as a supervised child */
#include "xtc_osproc.h" /* review F7: a channel the test itself writes to */
#include "xtc_reg.h"   /* reports 26/28: the body's pid by its reg_name */
#include "xtc_svr.h"   /* a server a child tries to speak for */
#include "xtc_sync.h"  /* report 28: the notify a blocked-thread root waits on */
#include "xtc_inject.h"
#include "xtc_int.h"

#if defined(_WIN32)

/*
 * Windows.  Most of this suite exercises fork/socketpair behaviour that
 * has no Windows equivalent and SKIPs, as it always has.  Report 27's fd
 * passing is NOT in that class: the maintainer's decision is that it must
 * work here, by a different mechanism (DuplicateHandle, and
 * WSADuplicateSocketW for a socket), so the cases that prove a descriptor
 * crossed run on this platform too -- over xtc_xproc_spawn_entry, which
 * is the spawn Windows supports.
 *
 * As on POSIX each case proves the crossing by DATA: one side writes
 * through its end of the object and the other reads what was written, so
 * a value that named something else in the receiver's table could not
 * pass.  Two kinds are covered because the two take different code
 * paths: a PIPE (a plain handle, DuplicateHandle) and a SOCKET (the
 * WSAPROTOCOL_INFOW path, which exists because DuplicateHandle is not
 * documented to work for a layered provider).
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <malloc.h>   /* _msize: the poisoning free of /destroy_monitored */
#include "xtc_fs.h"

#define FD_MARK  "r27"
#define FD_MARK_N  3

/* Does this process still hold `fd` as a handle? */
static int
win_handle_live(int fd)
{
	DWORD flags = 0;
	return GetHandleInformation((HANDLE)(intptr_t)fd, &flags) != 0;
}

/* -- child to parent, an anonymous pipe. */
static void
wfp_child_root(void *arg)
{
	HANDLE rd = NULL, wr = NULL;
	void *m = NULL;
	size_t n = 0;
	DWORD done = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (!CreatePipe(&rd, &wr, NULL, 0))
		xtc_exit_self(91);
	/* Send the READ end and keep our own, as the contract says. */
	if (xtc_xproc_parent_send_fd(FD_MARK, FD_MARK_N,
	    (int)(intptr_t)rd) != XTC_OK)
		xtc_exit_self(92);
	(void)CloseHandle(rd);
	if (!WriteFile(wr, FD_MARK, FD_MARK_N, &done, NULL) ||
	    done != FD_MARK_N)
		xtc_exit_self(93);
	(void)CloseHandle(wr);
	xtc_exit_self(0);
}

/* -- child to parent, a connected TCP socket on loopback. */
static void
wfs_child_root(void *arg)
{
	SOCKET ls = INVALID_SOCKET, c = INVALID_SOCKET, a = INVALID_SOCKET;
	struct sockaddr_in sa;
	int slen = (int)sizeof sa;
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	/* A connected pair the short way: listen on an ephemeral loopback
	 * port, connect to it, accept.  Winsock has no socketpair. */
	memset(&sa, 0, sizeof sa);
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	ls = socket(AF_INET, SOCK_STREAM, 0);
	c = socket(AF_INET, SOCK_STREAM, 0);
	if (ls == INVALID_SOCKET || c == INVALID_SOCKET)
		xtc_exit_self(91);
	if (bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    listen(ls, 1) != 0 ||
	    getsockname(ls, (struct sockaddr *)&sa, &slen) != 0 ||
	    connect(c, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    (a = accept(ls, NULL, NULL)) == INVALID_SOCKET)
		xtc_exit_self(91);
	(void)closesocket(ls);
	/* Send the accepted end, keep the connected one and write to it. */
	if (xtc_xproc_parent_send_fd(NULL, 0, (int)a) != XTC_OK)
		xtc_exit_self(92);
	(void)closesocket(a);
	if (send(c, FD_MARK, FD_MARK_N, 0) != FD_MARK_N)
		xtc_exit_self(93);
	(void)closesocket(c);
	xtc_exit_self(0);
}

/* -- parent to child, an anonymous pipe: the child reads and reports in
 * its exit code, which is what makes the parent-to-child direction (a
 * DuplicateHandle INTO the child) observable. */
static void
wfc_child_root(void *arg)
{
	char buf[FD_MARK_N];
	DWORD off = 0;
	(void)arg;

	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    5000LL * 1000 * 1000) != XTC_OK)
			xtc_exit_self(90);
		if (m) xtc_free(m);
		if (mi.fd < 0)
			continue;
		while (off < FD_MARK_N) {
			DWORD got = 0;
			if (!ReadFile((HANDLE)(intptr_t)mi.fd, buf + off,
			    FD_MARK_N - off, &got, NULL) || got == 0)
				break;
			off += got;
		}
		(void)CloseHandle((HANDLE)(intptr_t)mi.fd);
		xtc_exit_self(off == FD_MARK_N &&
		    memcmp(buf, FD_MARK, FD_MARK_N) == 0 ? 0 : 94);
	}
}

/* The child-to-parent driver: spawn, arm the receiver, go, take the
 * message with an out_info that covers fd, and read through what came. */
typedef int (*win_read_fn)(int fd);

struct wf_ctx {
	xtc_loop_t *loop;
	const char *entry;
	win_read_fn reader;
	int rc;
	int got_fd;
	int read_ok;
	int child_code;
};

static void
wf_parent_fiber(void *a)
{
	struct wf_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1;

	c->child_code = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "wf", c->entry, NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    15000LL * 1000 * 1000) != XTC_OK)
			break;
		if (mi.fd >= 0) {
			c->got_fd = 1;
			c->read_ok = c->reader(mi.fd);
			if (m) xtc_free(m);
			continue;
		}
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->child_code = di.reason;
			if (m) xtc_free(m);
			break;
		}
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

/* Read the mark out of a received pipe handle, then close it (ours). */
static int
win_read_pipe(int fd)
{
	char buf[FD_MARK_N];
	DWORD off = 0;
	int ok;

	while (off < FD_MARK_N) {
		DWORD got = 0;
		if (!ReadFile((HANDLE)(intptr_t)fd, buf + off,
		    FD_MARK_N - off, &got, NULL) || got == 0)
			break;
		off += got;
	}
	ok = off == FD_MARK_N && memcmp(buf, FD_MARK, FD_MARK_N) == 0;
	(void)CloseHandle((HANDLE)(intptr_t)fd);
	return ok;
}

/* Likewise for a received socket -- closesocket, not CloseHandle. */
static int
win_read_socket(int fd)
{
	char buf[FD_MARK_N];
	int off = 0, ok;

	while (off < FD_MARK_N) {
		int r = recv((SOCKET)fd, buf + off, FD_MARK_N - off, 0);
		if (r <= 0) break;
		off += r;
	}
	ok = off == FD_MARK_N && memcmp(buf, FD_MARK, FD_MARK_N) == 0;
	(void)closesocket((SOCKET)fd);
	return ok;
}

static MunitResult
wf_run(const char *entry, win_read_fn reader)
{
	xtc_loop_t *loop = NULL;
	struct wf_ctx c;

	memset(&c, 0, sizeof c);
	c.entry = entry;
	c.reader = reader;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, wf_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	/* THE property: the descriptor crossed, and it names the child's
	 * object -- proved by reading the bytes the child wrote into it. */
	munit_assert_int(c.got_fd, ==, 1);
	munit_assert_int(c.read_ok, ==, 1);
	munit_assert_int(c.child_code, ==, 0);
	return MUNIT_OK;
}

static MunitResult
test_xproc_win_send_fd(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("wfp_root", wfp_child_root),
	    ==, XTC_OK);
	return wf_run("wfp_root", win_read_pipe);
}

static MunitResult
test_xproc_win_send_fd_socket(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("wfs_root", wfs_child_root),
	    ==, XTC_OK);
	return wf_run("wfs_root", win_read_socket);
}

/* The parent-to-child driver, separate because the parent writes rather
 * than reads and the verdict arrives as the child's exit code. */
static void
wfc_parent_fiber(void *a)
{
	struct wf_ctx *c = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	HANDLE rd = NULL, wr = NULL;
	DWORD done = 0;

	c->child_code = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "wfc", c->entry, NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (!CreatePipe(&rd, &wr, NULL, 0)) {
		c->rc = XTC_E_IO;
		xtc_xproc_destroy(child);
		return;
	}
	if (xtc_xproc_send_fd(child, FD_MARK, FD_MARK_N,
	    (int)(intptr_t)rd) != XTC_OK)
		c->rc = XTC_E_IO;
	/* The caller keeps its own handle: ours must still be live. */
	c->got_fd = win_handle_live((int)(intptr_t)rd);
	(void)CloseHandle(rd);
	if (!WriteFile(wr, FD_MARK, FD_MARK_N, &done, NULL))
		c->rc = XTC_E_IO;
	(void)CloseHandle(wr);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv(&m, &n, 15000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->child_code = di.reason;
			if (m) xtc_free(m);
			break;
		}
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_win_send_fd_to_child(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct wf_ctx c;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wfc_root", wfc_child_root),
	    ==, XTC_OK);
	memset(&c, 0, sizeof c);
	c.entry = "wfc_root";
	c.reader = NULL;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, wfc_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.got_fd, ==, 1);   /* our handle survived the send */
	/* The child exits 0 only if it read, through the handle we
	 * duplicated into it, the bytes we wrote after sending. */
	munit_assert_int(c.child_code, ==, 0);
	return MUNIT_OK;
}

/* A plain xtc_recv of an fd message closes the descriptor: the parent
 * takes the child's pipe handle with a receive that cannot be told about
 * it, and the handle must not be live afterwards.  The handle VALUE is
 * reported by the child so the parent can test it (a value, not a
 * descriptor: testing it is all the parent does with it). */
struct wfo_ctx {
	xtc_loop_t *loop;
	int rc;
	int msgs;
	int leaked;     /* the value still names a handle of ours: a leak */
};

static void
wfo_child_root(void *arg)
{
	HANDLE rd = NULL, wr = NULL;
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (!CreatePipe(&rd, &wr, NULL, 0))
		xtc_exit_self(91);
	/* The payload is what the parent will test: the value the handle
	 * will have in the PARENT's table is not knowable here, so the
	 * parent instead counts its own handles -- see the assertion. */
	if (xtc_xproc_parent_send_fd(FD_MARK, FD_MARK_N,
	    (int)(intptr_t)rd) != XTC_OK)
		xtc_exit_self(92);
	(void)CloseHandle(rd);
	(void)CloseHandle(wr);
	xtc_exit_self(0);
}

static void
wfo_parent_fiber(void *a)
{
	struct wfo_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1;

	c->rc = xtc_xproc_spawn_entry(c->loop, "wfo", "wfo_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		/* xtc_recv: no out_info, so the library owns the descriptor
		 * and must close it. */
		if (xtc_recv(&m, &n, 15000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			if (m) xtc_free(m);
			break;
		}
		if (n == FD_MARK_N && memcmp(m, FD_MARK, FD_MARK_N) == 0)
			c->msgs++;
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_win_send_fd_plain_recv(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct wfo_ctx c;
	DWORD before = 0, after = 0;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wfo_root", wfo_child_root),
	    ==, XTC_OK);
	memset(&c, 0, sizeof c);
	/* GetProcessHandleCount is the Windows analogue of counting
	 * /proc/self/fd: a handle the library forgot to close shows up as a
	 * higher count after the exchange. */
	(void)GetProcessHandleCount(GetCurrentProcess(), &before);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, wfo_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	(void)GetProcessHandleCount(GetCurrentProcess(), &after);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "handles %lu -> %lu after %d message(s)",
	    (unsigned long)before, (unsigned long)after, c.msgs);
	/* The message arrives even though the receive cannot see the
	 * descriptor, and the descriptor does not survive it. */
	munit_assert_int(c.msgs, ==, 1);
	munit_assert_uint32((uint32_t)after, <=, (uint32_t)before);
	return MUNIT_OK;
}

/*
 * A live child's xtc_xproc_parent_send reaches the parent while the child
 * still runs, and the parent's loop keeps running meanwhile (davros
 * report 50).  The parent's end of the channel was left blocking, so the
 * shadow's read stalled the loop thread until the child wrote or exited,
 * and its Winsock would-block tested errno, which Winsock leaves alone,
 * so the first empty read ended the relay.  The child sends, then waits
 * for the parent's reply; the parent replies only once it has the
 * message, so a message held back until the exit would stall the child
 * to its 5 s bound.  A ticker proc on the parent's loop must wake in the
 * meantime.
 */
#define WLV_MARK    "live"
#define WLV_MARK_N  4

struct wlv_ctx {
	xtc_loop_t *loop;
	int rc;
	int got;           /* the child's message arrived before its DOWN */
	int child_code;    /* the child's exit reason */
	int64_t got_ms;    /* when, from the spawn */
	int ticks;         /* the ticker's wakes before the message */
	int done;
};

static void
wlv_child_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_xproc_parent_send(WLV_MARK, WLV_MARK_N) != XTC_OK)
		xtc_exit_self(91);
	/* Live until the parent answers; 5 s is the hang bound. */
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
		xtc_exit_self(92);
	xtc_free(m);
	xtc_exit_self(0);
}

static void
wlv_ticker(void *a)
{
	struct wlv_ctx *c = a;

	while (!xtc_atomic_load_i32(&c->done, xtc_mo_seq_cst)) {
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
		xtc_atomic_fetch_add_i32(&c->ticks, 1, xtc_mo_seq_cst);
	}
}

static void
wlv_parent_fiber(void *a)
{
	struct wlv_ctx *c = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	int64_t t0 = xtc_clock_mono();
	int ticks = 0, go = 1;

	c->rc = xtc_xproc_spawn_entry(c->loop, "wlv", "wlv_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		goto out;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		goto out;
	}
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv(&m, &n, 15000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->child_code = di.reason;
			xtc_free(m);
			break;
		}
		if (n == WLV_MARK_N && memcmp(m, WLV_MARK, WLV_MARK_N) == 0 &&
		    !c->got) {
			c->got = 1;
			c->got_ms = (xtc_clock_mono() - t0) / 1000000;
			ticks = xtc_atomic_load_i32(&c->ticks, xtc_mo_seq_cst);
			(void)xtc_xproc_send(child, &go, sizeof go);
		}
		xtc_free(m);
	}
	c->ticks = ticks;
	xtc_xproc_destroy(child);
out:
	xtc_atomic_store_i32(&c->done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_xproc_win_parent_send_live(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct wlv_ctx c;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wlv_root", wlv_child_root),
	    ==, XTC_OK);
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, wlv_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wlv_ticker, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "message after %lld ms, %d ticks; child "
	    "exit %d", (long long)c.got_ms, c.ticks, c.child_code);
	/* Received while the child lived (it exits 0 only after the
	 * parent's answer to it), and the loop ran other procs meanwhile. */
	munit_assert_int(c.got, ==, 1);
	munit_assert_int(c.child_code, ==, 0);
	munit_assert_int(c.ticks, >, 0);
	return MUNIT_OK;
}

/*
 * xtc_xproc_destroy while the shadow is parked between polls of the
 * channel, and the reverse order.  The Windows destroy freed the handle
 * the shadow was still reading and unregistered the exit wait that
 * would have ended it, so the shadow read freed memory and the monitor
 * never got a DOWN.  The destroy runs with a free hook that poisons and
 * keeps each block, so a read of a freed one sees the poison rather
 * than the old contents.
 */
static struct __os_alloc_hook g_wdm_real;

static void
wdm_poison_free(void *p)
{
	/* Kept, not freed, so nothing reuses the block while poisoned. */
	memset(p, 0xa5, _msize(p));
}

static void
wdm_child_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;

	/* With an arg, exit 3 at once. */
	if (arg != NULL)
		xtc_exit_self(3);
	(void)xtc_recv(&m, &n, 30000LL * 1000 * 1000);
	xtc_exit_self(0);
}

struct wdm_ctx {
	xtc_loop_t *loop;
	int exit_first;    /* the child exits before the destroy */
	int rc;
	int kind;          /* the DOWN's kind and reason, or -1 */
	int reason;
	int done;
};

static void
wdm_watchdog(void *a)
{
	struct wdm_ctx *c = a;
	int i;

	for (i = 0; i < 1000; i++) {
		if (xtc_atomic_load_i32(&c->done, xtc_mo_seq_cst))
			return;
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
	}
	(void)xtc_loop_stop(c->loop);
}

static void
wdm_parent_fiber(void *a)
{
	struct wdm_ctx *c = a;
	struct __os_alloc_hook poison;
	xtc_xproc_t *child = NULL;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	void *m = NULL;
	size_t n = 0;
	uint64_t ref = 0;
	int one = 1;

	c->kind = c->reason = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "wdm", "wdm_root",
	    c->exit_first ? &one : NULL, c->exit_first ? sizeof one : 0,
	    &child);
	if (c->rc != XTC_OK)
		goto out;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		goto out;
	}
	if (!c->exit_first) {
		/* The shadow is now parked in its poll step. */
		(void)xtc_proc_sleep(50LL * 1000 * 1000);
		if (__os_alloc_get_hook(&g_wdm_real) != XTC_OK) {
			c->rc = XTC_E_STATE;
			goto out;
		}
		poison = g_wdm_real;
		poison.free = wdm_poison_free;
		if ((c->rc = __os_alloc_set_hook(&poison)) != XTC_OK)
			goto out;
		xtc_xproc_destroy(child);
		child = NULL;
	}
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK &&
	    xtc_down_info(m, n, &di) == XTC_OK) {
		c->kind = (int)di.kind;
		c->reason = di.reason;
	}
	if (child == NULL)
		(void)__os_alloc_set_hook(&g_wdm_real);
	xtc_free(m);
	xtc_xproc_destroy(child);
out:
	xtc_atomic_store_i32(&c->done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_xproc_win_destroy_monitored(const MunitParameter p[], void *d)
{
	struct wdm_ctx c;
	int i;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wdm_root", wdm_child_root),
	    ==, XTC_OK);
	for (i = 0; i < 2; i++) {
		xtc_loop_t *loop = NULL;

		memset(&c, 0, sizeof c);
		c.exit_first = i;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		c.loop = loop;
		munit_assert_int(xtc_proc_spawn(loop, wdm_parent_fiber, &c,
		    NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(loop, wdm_watchdog, &c, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		munit_assert_int(c.rc, ==, XTC_OK);
		munit_logf(MUNIT_LOG_INFO, "exit_first=%d: DOWN kind %d "
		    "reason %d", i, c.kind, c.reason);
		/* Destroy terminates the child with code 1; the child that
		 * goes first exits 3.  Kind NOCONNECTION, or no DOWN at all,
		 * is the shadow having lost the child. */
		munit_assert_int(c.kind, ==, XTC_DOWN_KIND_EXIT);
		munit_assert_int(c.reason, ==, i ? 3 : 1);
	}
	return MUNIT_OK;
}

/*
 * A child whose root ends at once: the parent must see the root's own
 * code.  The Windows child monitored its root only after spawning it,
 * so a root that ended first was reported as XTC_DOWN_NOPROC, which
 * reached the parent as exit code 96.  Code 0 is a plain return.
 */
static void
weo_child_root(void *arg)
{
	int code = 0;

	if (arg != NULL)
		memcpy(&code, arg, sizeof code);
	if (code != 0)
		xtc_exit_self(code);
}

struct weo_ctx {
	xtc_loop_t *loop;
	int code;
	int rc;
	int kind;          /* the DOWN's kind and reason, or -1 */
	int reason;
};

static void
weo_parent_fiber(void *a)
{
	struct weo_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	void *m = NULL;
	size_t n = 0;
	uint64_t ref = 0;

	c->kind = c->reason = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "weo", "weo_root", &c->code,
	    sizeof c->code, &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_monitor(child, &ref) == XTC_OK &&
	    xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK &&
	    xtc_down_info(m, n, &di) == XTC_OK) {
		c->kind = (int)di.kind;
		c->reason = di.reason;
	}
	xtc_free(m);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_win_exit_at_once(const MunitParameter p[], void *d)
{
	static const int codes[] = { 0, 1, 11 };
	struct weo_ctx c[3];
	size_t i;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("weo_root", weo_child_root),
	    ==, XTC_OK);
	for (i = 0; i < 3; i++) {
		xtc_loop_t *loop = NULL;

		memset(&c[i], 0, sizeof c[i]);
		c[i].code = codes[i];
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		c[i].loop = loop;
		munit_assert_int(xtc_proc_spawn(loop, weo_parent_fiber, &c[i],
		    NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		munit_assert_int(c[i].rc, ==, XTC_OK);
		munit_logf(MUNIT_LOG_INFO, "code %d: DOWN kind %d reason %d",
		    c[i].code, c[i].kind, c[i].reason);
	}
	/* Logged first, so a failure shows what each code became. */
	for (i = 0; i < 3; i++) {
		munit_assert_int(c[i].kind, ==, c[i].code == 0 ?
		    XTC_DOWN_KIND_CLEAN : XTC_DOWN_KIND_EXIT);
		munit_assert_int(c[i].reason, ==, c[i].code);
	}
	return MUNIT_OK;
}

/*
 * The parent's xtc_xproc_send into a full channel, from a fiber.  The
 * child's root sleeps while the parent sends more than its mailbox cap
 * holds (4096) and, past the cap, more than a socket buffer, so the
 * child's reader thread stops reading and the parent's sends must wait.
 * On a non-blocking channel the wait parks the sending proc, so a
 * ticker on the parent's loop runs during the sends, and every message
 * still arrives.  Like POSIX's /to_child_backpressure.
 */
#define WTF_N    6000
#define WTF_LEN  1024

struct wtf_ctx {
	xtc_loop_t *loop;
	int rc;
	int sent;
	int got;           /* the child's count, or -1 */
	int ticks;         /* the ticker's wakes during the sends */
	int64_t send_ms;
	int done;
	int sending;
};

static void
wtf_child_root(void *arg)
{
	int got = 0;
	(void)arg;

	(void)xtc_proc_sleep(1500LL * 1000 * 1000);
	for (;;) {
		void *m = NULL;
		size_t n = 0;

		if (xtc_recv(&m, &n, 500LL * 1000 * 1000) != XTC_OK)
			break;
		if (n == WTF_LEN)
			got++;
		xtc_free(m);
	}
	(void)xtc_xproc_parent_send(&got, sizeof got);
	xtc_exit_self(0);
}

static void
wtf_ticker(void *a)
{
	struct wtf_ctx *c = a;

	while (!xtc_atomic_load_i32(&c->done, xtc_mo_seq_cst)) {
		(void)xtc_proc_sleep(10LL * 1000 * 1000);
		if (xtc_atomic_load_i32(&c->sending, xtc_mo_seq_cst))
			xtc_atomic_fetch_add_i32(&c->ticks, 1, xtc_mo_seq_cst);
	}
}

static void
wtf_parent_fiber(void *a)
{
	struct wtf_ctx *c = a;
	static char buf[WTF_LEN];
	xtc_xproc_t *child = NULL;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	uint64_t ref = 0;
	int64_t t0;
	int i;

	c->got = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "wtf", "wtf_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		goto out;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		goto out;
	}
	t0 = xtc_clock_mono();
	xtc_atomic_store_i32(&c->sending, 1, xtc_mo_seq_cst);
	for (i = 0; i < WTF_N; i++)
		if (xtc_xproc_send(child, buf, sizeof buf) == XTC_OK)
			c->sent++;
	xtc_atomic_store_i32(&c->sending, 0, xtc_mo_seq_cst);
	c->send_ms = (xtc_clock_mono() - t0) / 1000000;
	for (;;) {
		void *m = NULL;
		size_t n = 0;

		if (xtc_recv(&m, &n, 20000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			xtc_free(m);
			break;
		}
		if (n == sizeof(int))
			memcpy(&c->got, m, sizeof c->got);
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
out:
	xtc_atomic_store_i32(&c->done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_xproc_win_to_child_full(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct wtf_ctx c;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wtf_root", wtf_child_root),
	    ==, XTC_OK);
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, wtf_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, wtf_ticker, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "%d of %d sent in %lld ms, %d ticks; child "
	    "got %d", c.sent, WTF_N, (long long)c.send_ms, c.ticks, c.got);
	munit_assert_int(c.sent, ==, WTF_N);
	munit_assert_int(c.got, ==, WTF_N);
	munit_assert_int(c.ticks, >, 0);
	return MUNIT_OK;
}

/*
 * A crashing child tells the parent at once (davros report 63), on
 * Windows as on POSIX (/crash_end_stalled there).  The child installs
 * the crash handler, sends its frames and crashes, by abort() or by a
 * fault on its root proc, with its standard error a pipe that is full and
 * that nobody reads, so the handler blocks in its first write after it
 * has shut the channel and the process stays alive, dying, until the
 * test ends it.  The parent must get every frame, then the end notice
 * while the child is alive, then nothing for 300 ms, then the DOWN with
 * the code the test ended it with.  The third run lets an abort() finish:
 * the DOWN then carries SIGABRT's 6, as on POSIX.
 */
#define WCE_FRAMES 3
#define WCE_MS     (1000LL * 1000)
#define WCE_KILL   77

static void
wce_child_root(void *arg)
{
	static char junk[4096];
	HANDLE rd = NULL, wr = NULL;
	DWORD mode = PIPE_NOWAIT, w = 0;
	volatile ULONG_PTR bad = 16;
	int how = 0, tag;

	if (arg != NULL)
		memcpy(&how, arg, sizeof how);
	(void)SetErrorMode(GetErrorMode() | SEM_NOGPFAULTERRORBOX);
	if (xtc_crash_handler_install() != XTC_OK)
		xtc_exit_self(91);
	if (how == 2) {
		/* Keep the dump out of the suite's output. */
		wr = CreateFileA("NUL", GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
		    0, NULL);
		if (wr == INVALID_HANDLE_VALUE ||
		    !SetStdHandle(STD_ERROR_HANDLE, wr))
			xtc_exit_self(92);
	} else {
		/* Fill the pipe without blocking, then make writes block. */
		if (!CreatePipe(&rd, &wr, NULL, sizeof junk) ||
		    !SetNamedPipeHandleState(wr, &mode, NULL, NULL))
			xtc_exit_self(92);
		while (WriteFile(wr, junk, sizeof junk, &w, NULL) && w > 0)
			continue;
		mode = PIPE_WAIT;
		if (!SetNamedPipeHandleState(wr, &mode, NULL, NULL) ||
		    !SetStdHandle(STD_ERROR_HANDLE, wr))
			xtc_exit_self(93);
	}
	for (tag = 1; tag <= WCE_FRAMES; tag++)
		(void)xtc_xproc_parent_send(&tag, sizeof tag);
	(void)xtc_proc_sleep(50 * WCE_MS);
	if (how == 1)
		*(volatile int *)bad = 1;
	abort();
}

struct wce_ctx {
	xtc_loop_t *loop;
	int how;            /* 0 abort, 1 fault, 2 abort left to finish */
	int rc;
	int frames;
	int frames_after_end;
	int ends;
	int end_from_shadow;
	int alive_at_end;
	int quiet_after_end;
	int downs;
	int down_kind;
	int down_reason;
	int done;
};

static void
wce_parent_fiber(void *a)
{
	struct wce_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	HANDLE h = NULL;
	int64_t deadline;

	c->down_reason = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "wce", "wce_root", &c->how,
	    sizeof c->how, &child);
	if (c->rc != XTC_OK)
		goto out;
	if ((c->rc = xtc_xproc_notify_end(child)) != XTC_OK ||
	    (c->rc = xtc_xproc_recv_from(child, XTC_PID_NONE, &from)) !=
	    XTC_OK ||
	    (c->rc = xtc_xproc_monitor(child, NULL)) != XTC_OK) {
		xtc_xproc_destroy(child);
		goto out;
	}
	if (xtc_xproc_notify_end(child) != XTC_E_STATE)
		c->rc = XTC_E_INTERNAL;
	h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE,
	    (DWORD)xtc_xproc_os_pid(child));
	if (h == NULL)
		c->rc = XTC_E_IO;
	deadline = xtc_clock_mono() + 10000 * WCE_MS;
	while (c->rc == XTC_OK && c->downs == 0) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		xtc_pid_t ef = XTC_PID_NONE;
		int64_t wait = deadline - xtc_clock_mono();

		if (c->how != 2 && c->ends == 1 && wait > 300 * WCE_MS)
			wait = 300 * WCE_MS;
		if (wait <= 0)
			break;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, wait) !=
		    XTC_OK) {
			if (c->how != 2 && c->ends == 1 && !c->quiet_after_end) {
				c->quiet_after_end = 1;
				(void)TerminateProcess(h, WCE_KILL);
				continue;
			}
			break;
		}
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_xproc_end_info(m, n, &ef) == XTC_OK) {
			c->ends++;
			c->end_from_shadow = xtc_pid_eq(ef, from) &&
			    xtc_pid_eq(mi.from, from);
			c->alive_at_end = WaitForSingleObject(h, 0) ==
			    WAIT_TIMEOUT;
		} else if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			c->downs++;
			c->down_kind = (int)di.kind;
			c->down_reason = di.reason;
		} else if (n == sizeof(int)) {
			c->frames++;
			if (c->ends > 0)
				c->frames_after_end++;
		}
		xtc_free(m);
	}
	/* A child still stuck in its handler has to go. */
	if (h != NULL && c->downs == 0)
		(void)TerminateProcess(h, WCE_KILL);
	xtc_xproc_destroy(child);
out:
	if (h != NULL)
		(void)CloseHandle(h);
	xtc_atomic_store_i32(&c->done, 1, xtc_mo_seq_cst);
}

static MunitResult
test_xproc_win_crash_end(const MunitParameter p[], void *d)
{
	struct wce_ctx c;
	int how;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("wce_root", wce_child_root),
	    ==, XTC_OK);
	for (how = 0; how < 3; how++) {
		xtc_loop_t *loop = NULL;

		memset(&c, 0, sizeof c);
		c.how = how;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		c.loop = loop;
		munit_assert_int(xtc_proc_spawn(loop, wce_parent_fiber, &c,
		    NULL, NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		munit_logf(MUNIT_LOG_INFO, "how %d: rc %d, frames %d, ends %d "
		    "(alive %d, quiet after %d), downs %d (kind %d reason %d)",
		    how, c.rc, c.frames, c.ends, c.alive_at_end,
		    c.quiet_after_end, c.downs, c.down_kind, c.down_reason);
		munit_assert_int(c.rc, ==, XTC_OK);
		munit_assert_int(c.frames, ==, WCE_FRAMES);
		munit_assert_int(c.frames_after_end, ==, 0);
		munit_assert_int(c.ends, ==, 1);
		munit_assert_int(c.end_from_shadow, ==, 1);
		munit_assert_int(c.downs, ==, 1);
		if (how == 2) {
			munit_assert_int(c.down_reason, ==, 6);
			continue;
		}
		munit_assert_int(c.alive_at_end, ==, 1);
		munit_assert_int(c.quiet_after_end, ==, 1);
		munit_assert_int(c.down_reason, ==, WCE_KILL);
	}
	return MUNIT_OK;
}

/* The rest of this suite is POSIX behaviour with no Windows analogue. */
static MunitResult
test_xproc_skip(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return MUNIT_SKIP;   /* fork/socketpair have no Windows equivalent */
}

static MunitTest tests[] = {
	{ "/skip", test_xproc_skip, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd", test_xproc_win_send_fd, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_socket", test_xproc_win_send_fd_socket, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_to_child", test_xproc_win_send_fd_to_child, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_plain_recv", test_xproc_win_send_fd_plain_recv, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/parent_send_live", test_xproc_win_parent_send_live, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_monitored", test_xproc_win_destroy_monitored, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/to_child_full", test_xproc_win_to_child_full, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exit_at_once", test_xproc_win_exit_at_once, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crash_end", test_xproc_win_crash_end, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#else /* POSIX */

#include <dirent.h>    /* report 26.2: counting the child processes in /proc */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>   /* review F1: a child at RLIMIT_NOFILE */
#include <sys/socket.h>
#if defined(__linux__)
#include <sys/syscall.h>   /* SYS_memfd_create: an unnamed shared object */
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>    /* net.local.inflight: the anchors' lifetime */
#endif
#include "xtc_fs.h"   /* report 27: xtc_fs_close owns a received fd */

/*
 * Spawn `fn`, registered as `entry` in main(), with xtc_xproc_spawn:
 * fork without exec, the path these cases exist to cover.
 *
 * Under ThreadSanitizer, spawn it with xtc_xproc_spawn_entry instead.
 * TSan registers every fiber as a thread, and xtc_xproc_spawn runs on
 * one, so it sees each fork as the fork of a multithreaded process.  In
 * such a child it Die()s at the first pthread_create with its exitcode
 * (CI's 66) and, short of that, reports false races, so the parent sees
 * neither the child's exit code nor its kind.  A re-exec'd child is a
 * fresh process TSan tracks normally, and the monitor's DOWN arrives
 * through the same shadow proc, so the assertions stay the same.
 */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)   /* coro_fctx.c's XTC_TSAN_FIBERS */
#define TEST_SPAWN_REEXEC 1
#endif
#endif
static int
test_spawn(xtc_loop_t *loop, const char *name, const char *entry,
    xtc_xproc_root_fn fn, const void *arg, size_t arg_len, xtc_xproc_t **out)
{
#if defined(TEST_SPAWN_REEXEC)
	(void)fn;
	return xtc_xproc_spawn_entry(loop, name, entry, arg, arg_len, out);
#else
	(void)entry;
	return xtc_xproc_spawn(loop, name, fn, arg, arg_len, out);
#endif
}

/* ---- child root proc: recv one message (a target exit code), exit with
 * it, so the parent's monitor sees exactly that reason. ---- */
static void
child_root(void *arg)
{
	int want_code = 7;   /* default if no arg */
	if (arg != NULL)
		memcpy(&want_code, arg, sizeof(int));
	{
		/* Wait for the parent's xtc_xproc_send, then exit with the code it
		 * carries (or want_code if none arrives in time). */
		void *msg = NULL; size_t n = 0;
		if (xtc_recv(&msg, &n, 1000LL * 1000 * 1000) == XTC_OK &&
		    n == sizeof(int)) {
			memcpy(&want_code, msg, sizeof(int));
		}
		if (msg) xtc_free(msg);
	}
	xtc_exit_self(want_code);
}

/* The monitoring fiber: xspawn a child, xsend it an exit code, xmonitor,
 * then recv the DOWN and record the decoded reason. */
struct mon_ctx {
	xtc_loop_t *loop;
	int    use_entry;        /* 1 = xtc_xproc_spawn_entry, 0 = xtc_xproc_spawn */
	int    down_seen;
	int    down_reason;
	int    xspawn_rc;
	long   child_os_pid;
};

static void
monitor_fiber(void *a)
{
	struct mon_ctx *m = a;
	xtc_loop_t *loop = m->loop;
	xtc_xproc_t *child = NULL;
	int init_code = 3;       /* child's default before our xsend */
	int exit_code = 42;      /* what we tell the child to exit with */
	uint64_t ref = 0;
	void *msg = NULL; size_t n = 0;

	m->xspawn_rc = m->use_entry
	    ? xtc_xproc_spawn_entry(loop, "xchild", "root",
	        &init_code, sizeof init_code, &child)
	    : test_spawn(loop, "xchild", "root", child_root,
	        &init_code, sizeof init_code, &child);
	if (m->xspawn_rc != XTC_OK)
		return;

	/* The child's OS pid is a real, positive pid on POSIX. */
	m->child_os_pid = xtc_xproc_os_pid(child);
	/* Monitor first, then tell the child to exit with 42. */
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &exit_code, sizeof exit_code);

	/* Wait for the DOWN the shadow proc delivers on the child's exit. */
	if (xtc_recv(&msg, &n, 3000LL * 1000 * 1000) == XTC_OK) {
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_down_info(msg, n, &di) == XTC_OK) {
			m->down_seen = 1;
			m->down_reason = di.reason;
		}
	}
	if (msg) xtc_free(msg);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_monitor_exit(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct mon_ctx m;
	(void)p; (void)d;

	memset(&m, 0, sizeof m);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	m.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, monitor_fiber, &m, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	if (m.xspawn_rc == XTC_E_NOSYS)
		return MUNIT_SKIP;   /* no fork on this build */
	munit_assert_int(m.xspawn_rc, ==, XTC_OK);
	munit_assert_int(m.down_seen, ==, 1);        /* got the DOWN */
	munit_assert_int(m.down_reason, ==, 42);     /* the code we sent */
	munit_assert_int64(m.child_os_pid, >, 0);    /* a real child pid */

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Entry-registry path (portable form; the only form that works on
 * Windows).  Registers child_root under a name, then spawns via
 * xtc_xproc_spawn_entry.  On POSIX this forks + resolves the name; the
 * monitored child exit surfaces as the same DOWN. */
static MunitResult
test_xproc_entry(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct mon_ctx m;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("root", child_root), ==,
	    XTC_OK);
	/* An unknown entry is rejected. */
	munit_assert_int(xtc_xproc_spawn_entry(loop, "x", "nope", NULL, 0, NULL),
	    ==, XTC_E_INVAL);   /* NULL loop/out caught first */

	memset(&m, 0, sizeof m);
	m.use_entry = 1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	m.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, monitor_fiber, &m, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	if (m.xspawn_rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(m.xspawn_rc, ==, XTC_OK);
	munit_assert_int(m.down_seen, ==, 1);
	munit_assert_int(m.down_reason, ==, 42);

	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Link path: the linking fiber binds its fate to the child via
 * xtc_xproc_link; the child's exit delivers an EXIT signal (link semantics),
 * which the linker receives and decodes. */
struct link_ctx { xtc_loop_t *loop; int exit_seen; int exit_reason; int rc; };

static void
linker_fiber(void *a)
{
	struct link_ctx *m = a;
	xtc_xproc_t *child = NULL;
	int init_code = 3, exit_code = 55;
	void *msg = NULL; size_t n = 0;

	m->rc = xtc_xproc_spawn_entry(m->loop, "lk", "root", &init_code,
	    sizeof init_code, &child);
	if (m->rc != XTC_OK) return;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	(void)xtc_proc_trap_exit(1);   /* receive the EXIT, do not die of it */
#endif
	if (xtc_xproc_link(child) != XTC_OK) { xtc_xproc_destroy(child); return; }
	(void)xtc_xproc_send(child, &exit_code, sizeof exit_code);
	/* A link EXIT arrives as a decodable signal in our mailbox. */
	if (xtc_recv(&msg, &n, 3000LL * 1000 * 1000) == XTC_OK) {
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_down_info(msg, n, &di) == XTC_OK) {
			m->exit_seen = 1;
			m->exit_reason = di.reason;
		}
	}
	if (msg) xtc_free(msg);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_link(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct link_ctx m;
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("root", child_root), ==,
	    XTC_OK);
	memset(&m, 0, sizeof m);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	m.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, linker_fiber, &m, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (m.rc == XTC_E_NOSYS) return MUNIT_SKIP;
	munit_assert_int(m.rc, ==, XTC_OK);
	munit_assert_int(m.exit_seen, ==, 1);       /* link EXIT delivered */
	munit_assert_int(m.exit_reason, ==, 55);    /* the code we sent */
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- PLAN 19.27.1 / 19.27.2: destroy while the child is still running --
 *
 * A child that simply sleeps (it would outlive the test on its own).  The
 * parent monitors it -- which starts a SHADOW proc parked in
 * xtc_osproc_wait on the child's osproc -- and then destroys the handle
 * while the child is alive.
 *
 * Before the fix, destroy freed the osproc under the parked shadow (a
 * heap-use-after-free, visible under ASan) and did not terminate the
 * child at all: it stayed alive, orphaned, and later became a zombie.
 * After it, destroy terminates + reaps, and the shadow still delivers a
 * DOWN because it holds its own reference to the osproc.  Under ASan this
 * test is the UAF regression; without ASan it is the reaping regression.
 */
static void
sleeper_root(void *arg)
{
	(void)arg;
	for (;;)
		(void)xtc_proc_sleep(100LL * 1000 * 1000);
}

struct live_destroy {
	xtc_loop_t *loop;
	long child_pid;
	int  down_seen;
	int  child_still_alive;   /* after destroy returned */
	int  zombie;              /* waitpid could still collect it */
};

static void
live_destroy_fiber(void *a)
{
	struct live_destroy *ld = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	void *msg = NULL;
	size_t n = 0;
	int st = 0;

	if (test_spawn(ld->loop, "sleeper", "sleeper_root", sleeper_root,
	    NULL, 0, &child) != XTC_OK)
		return;
	ld->child_pid = xtc_xproc_os_pid(child);
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_proc_sleep(20LL * 1000 * 1000);   /* shadow is now parked */
	xtc_xproc_destroy(child);                   /* child STILL RUNNING */

	/* Destroy must have terminated AND reaped it: no process, and
	 * nothing left for waitpid to collect. */
	ld->child_still_alive = (kill((pid_t)ld->child_pid, 0) == 0);
	ld->zombie = (waitpid((pid_t)ld->child_pid, &st, WNOHANG) > 0);

	/* The shadow held its own reference, so it survives the destroy and
	 * still reports the child's death to the monitor. */
	if (xtc_recv(&msg, &n, 3000LL * 1000 * 1000) == XTC_OK)
		ld->down_seen = 1;
	if (msg != NULL)
		xtc_free(msg);
	if (ld->child_still_alive) {               /* never leak it */
		(void)kill((pid_t)ld->child_pid, SIGKILL);
		(void)waitpid((pid_t)ld->child_pid, &st, 0);
	}
}

/* ---- PLAN 19.27.3: a child's death is reported with the RIGHT KIND ----
 *
 * One child per scenario; the monitor must see:
 *   exit(0)        -> XTC_DOWN_KIND_CLEAN
 *   exit(1)        -> XTC_DOWN_KIND_EXIT,   exit_code 1
 *   exit(11)       -> XTC_DOWN_KIND_EXIT,   exit_code 11
 *   killed SIGSEGV -> XTC_DOWN_KIND_SIGNAL, signal 11
 * The last two carry the same number, which is exactly the case that used
 * to collapse: every signal death arrived as kind=EXIT with the signal
 * number as the exit code, so a supervisor could not tell a crash from
 * exit(11).  The child dies by raise(SIGSEGV) with the default action
 * restored, i.e. a real OS signal death -- not the in-process containment
 * path, which never reaches waitpid.
 */
struct kind_case { int mode; int got_kind; int got_signal; int got_code; int seen; };

static void
kind_child_root(void *arg)
{
	int mode = 0;
	if (arg != NULL)
		memcpy(&mode, arg, sizeof mode);
	if (mode == 3) {
		signal(SIGSEGV, SIG_DFL);
		(void)raise(SIGSEGV);
	}
	(void)xtc_exit_self(mode == 0 ? 0 : (mode == 1 ? 1 : 11));
}

struct kind_ctx { xtc_loop_t *loop; struct kind_case *c; };

static void
kind_fiber(void *a)
{
	struct kind_ctx *k = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	void *msg = NULL;
	size_t n = 0;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	if (test_spawn(k->loop, "kind", "kind_root", kind_child_root,
	    &k->c->mode, sizeof k->c->mode, &child) != XTC_OK)
		return;
	if (xtc_xproc_monitor(child, &ref) == XTC_OK &&
	    xtc_recv(&msg, &n, 5000LL * 1000 * 1000) == XTC_OK &&
	    xtc_down_info(msg, n, &di) == XTC_OK) {
		k->c->seen = 1;
		k->c->got_kind = (int)di.kind;
		k->c->got_signal = di.signal;
		k->c->got_code = di.exit_code;
	}
	if (msg != NULL)
		xtc_free(msg);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_down_kind(const MunitParameter p[], void *d)
{
	struct kind_case c[4] = {
		{ 0, -1, -1, -1, 0 }, { 1, -1, -1, -1, 0 },
		{ 2, -1, -1, -1, 0 }, { 3, -1, -1, -1, 0 },
	};
	int i;
	(void)p; (void)d;

	for (i = 0; i < 4; i++) {
		xtc_loop_t *loop = NULL;
		struct kind_ctx k;
		munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
		k.loop = loop;
		k.c = &c[i];
		munit_assert_int(xtc_proc_spawn(loop, kind_fiber, &k, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
		xtc_loop_destroy(loop);
		munit_assert_int(c[i].seen, ==, 1);
	}
	munit_assert_int(c[0].got_kind, ==, XTC_DOWN_KIND_CLEAN);
	munit_assert_int(c[1].got_kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(c[1].got_code, ==, 1);
	munit_assert_int(c[2].got_kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(c[2].got_code, ==, 11);
	/* The discriminating case: same number as c[2], different fate. */
	munit_assert_int(c[3].got_kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(c[3].got_signal, ==, SIGSEGV);
	return MUNIT_OK;
}

/* When the shadow cannot wait for its OS child (xtc_osproc_wait fails,
 * forced here through the xproc.shadow.wait_fail point), the child's
 * fate is unknowable and the monitor must see kind NOCONNECTION, the
 * same kind a dead control channel gives, not EXIT with code 4. */
static void
noconn_inj(const char *name, void *user)
{
	(void)name;
	(void)user;
}

static MunitResult
test_xproc_wait_fail_noconnection(const MunitParameter p[], void *d)
{
	struct kind_case c = { 0, -1, -1, -1, 0 };
	xtc_loop_t *loop = NULL;
	struct kind_ctx k;
	(void)p;
	(void)d;

	munit_assert_int(xtc_inject_attach("xproc.shadow.wait_fail", noconn_inj,
	                     NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	k.loop = loop;
	k.c = &c;
	munit_assert_int(xtc_proc_spawn(loop, kind_fiber, &k, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(xtc_inject_detach("xproc.shadow.wait_fail"), ==,
	    XTC_OK);
	munit_assert_int(c.seen, ==, 1);
	munit_assert_int(c.got_kind, ==, XTC_DOWN_KIND_NOCONNECTION);
	return MUNIT_OK;
}

static MunitResult
test_xproc_destroy_live_child(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct live_destroy ld;
	(void)p; (void)d;

	memset(&ld, 0, sizeof ld);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	ld.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, live_destroy_fiber, &ld, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	munit_assert_long(ld.child_pid, >, 0);
	munit_assert_int(ld.child_still_alive, ==, 0);  /* terminated */
	munit_assert_int(ld.zombie, ==, 0);             /* and reaped */
	munit_assert_int(ld.down_seen, ==, 1);          /* shadow survived */
	return MUNIT_OK;
}

/* ---- PLAN 19.27.9: xtc_xproc_spawn_entry from a multithreaded parent ----
 *
 * Other threads continuously create and tear down loops (each takes the
 * process-global proc-table lock, __lt_lock) while a fiber spawns
 * FH_SPAWNS entry children in a row.  When the entry path forked
 * straight into a child runtime, a child forked while a churn thread held
 * __lt_lock blocked on it forever in its first xtc_proc_spawn --
 * reproduced about once per 200 spawns with 8 churn threads.  Re-exec
 * gives the child a fresh image, so every child must exit promptly.
 * A child that does not exit within 10 s counts as WEDGED (it is then
 * killed by xtc_xproc_destroy, so the test itself cannot hang). */
#define FH_SPAWNS  400
#define FH_THREADS 8
static int g_fh_stop;
static void fh_noop(void *a) { (void)a; }
static void fh_root(void *a) { (void)a; (void)xtc_exit_self(0); }

static void *
fh_churn(void *a)
{
	(void)a;
	while (!xtc_atomic_load_i32(&g_fh_stop, xtc_mo_seq_cst)) {
		xtc_loop_t *l = NULL;
		if (xtc_loop_create(&l) == XTC_OK) {
			(void)xtc_proc_spawn(l, fh_noop, NULL, NULL, NULL);
			xtc_loop_destroy(l);   /* no run: hold time maximal */
		}
	}
	return NULL;
}

struct fh_ctx { xtc_loop_t *loop; int clean, wedged, other, nostart; };

static void
fh_fiber(void *a)
{
	struct fh_ctx *c = a;
	int i;
	for (i = 0; i < FH_SPAWNS; i++) {
		xtc_xproc_t *ch = NULL;
		uint64_t ref = 0;
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		if (xtc_xproc_spawn_entry(c->loop, "fh", "fh_root", NULL, 0,
		    &ch) != XTC_OK) {
			c->other++;
			continue;
		}
		(void)xtc_xproc_monitor(ch, &ref);
		if (xtc_recv(&m, &n, 10LL * 1000 * 1000 * 1000) != XTC_OK)
			c->wedged++;
		else if (xtc_down_info(m, n, &di) == XTC_OK &&
		    di.kind == XTC_DOWN_KIND_CLEAN)
			c->clean++;
		else if (di.kind == XTC_DOWN_KIND_EXIT && di.exit_code >= 241 &&
		    di.exit_code <= 249) {
			/* The child EXITED, promptly, reporting that its own
			 * runtime could not start (240 - XTC_E_*; see
			 * xtc_xproc_child_main).  On CI's 4-vCPU runners, with 8
			 * threads creating and destroying io_uring rings, a few
			 * children in 400 cannot create their ring (XTC_E_INTERNAL
			 * -> 246).  That is host ring capacity, not the defect this
			 * test guards (a child blocked forever on an inherited
			 * lock); counted, logged, and bounded below. */
			c->nostart++;
			if (c->nostart <= 3)
				munit_logf(MUNIT_LOG_WARNING, "entry spawn %d: "
				    "child runtime did not start (exit %d)", i,
				    di.exit_code);
		} else {
			c->other++;
			if (c->other <= 3)
				munit_logf(MUNIT_LOG_WARNING, "entry spawn %d: "
				    "kind=%d exit_code=%d signal=%d reason=%d", i,
				    (int)di.kind, di.exit_code, di.signal, di.reason);
		}
		if (m != NULL)
			xtc_free(m);
		xtc_xproc_destroy(ch);
	}
	xtc_atomic_store_i32(&g_fh_stop, 1, xtc_mo_seq_cst);
}

static MunitResult
test_xproc_entry_mt_parent(const MunitParameter p[], void *d)
{
	pthread_t t[FH_THREADS];
	xtc_loop_t *loop = NULL;
	struct fh_ctx c;
	int i;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	xtc_atomic_store_i32(&g_fh_stop, 0, xtc_mo_seq_cst);
	munit_assert_int(xtc_xproc_register_entry("fh_root", fh_root), ==,
	    XTC_OK);
	for (i = 0; i < FH_THREADS; i++)
		munit_assert_int(pthread_create(&t[i], NULL, fh_churn, NULL),
		    ==, 0);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fh_fiber, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	xtc_atomic_store_i32(&g_fh_stop, 1, xtc_mo_seq_cst);
	for (i = 0; i < FH_THREADS; i++)
		(void)pthread_join(t[i], NULL);
	munit_logf(MUNIT_LOG_INFO, "entry spawns: clean=%d wedged=%d "
	    "nostart=%d other=%d", c.clean, c.wedged, c.nostart, c.other);
	/* THE property: no child wedges (the fork-without-exec defect).
	 * Every other child must have a real, classified fate: CLEAN, or a
	 * prompt "runtime could not start" exit.  How many cannot start is
	 * host ring capacity under 8 ring-churning threads -- 0 on a 32-vCPU
	 * box, up to 73 of 400 on a 4-vCPU CI runner -- so it is not capped
	 * at a percentage; instead at least one child must have run CLEAN,
	 * so a re-exec path that is broken outright (none ever start) still
	 * fails.  Anything else -- a signal, an unexpected code -- fails. */
	munit_assert_int(c.wedged, ==, 0);
	munit_assert_int(c.other, ==, 0);
	munit_assert_int(c.clean + c.nostart, ==, FH_SPAWNS);
	/* Since 1.51 the child retries its ring setup for ~2 s, so a start-up
	 * failure should not happen at all on a sane host; allow a handful
	 * (a genuinely exhausted host), not the tens CI saw in 1.50. */
	munit_assert_int(c.nostart, <=, 4);
	return MUNIT_OK;
}

/* ---- 21.5(a): child-to-parent messages --------------------------------
 *
 * The child answers with xtc_xproc_parent_send; the parent names a
 * receiver with xtc_xproc_recv_from and takes the messages with a plain
 * xtc_recv.  The properties under test, in one run:
 *
 *   - every message the child sent arrives, in order;
 *   - they arrive FROM the pid xtc_xproc_recv_from reported, which is
 *     also the pid the child's DOWN comes from;
 *   - the DOWN arrives LAST, after every message -- the ordering a
 *     result-collecting parent depends on (see the child's results below:
 *     if the DOWN could overtake them, a parent that stops at the DOWN
 *     would lose results the child did send);
 *   - the DOWN is still correctly classified (the child exits with a
 *     code, and the monitor sees EXIT with it);
 *   - a child message is NOT mistaken for a DOWN (xtc_down_info
 *     rejects it) and does not carry XTC_MSG_SYS.
 */
#define PS_N  16          /* messages the child sends before exiting */
#define PS_EXIT_CODE  23

static void
ps_child_root(void *arg)
{
	int i;
	(void)arg;
	/* Wait for the parent's go, so the parent has armed its receiver
	 * and we are not merely filling the socket buffer. */
	{
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
			xtc_free(m);
	}
	for (i = 0; i < PS_N; i++)
		if (xtc_xproc_parent_send(&i, sizeof i) != XTC_OK)
			xtc_exit_self(90);    /* a send failed: fail loudly */
	xtc_exit_self(PS_EXIT_CODE);
}

/* A child message is a payload of ours; nothing else may claim it. */
static int
ps_is_down(const void *m, size_t n)
{
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	return xtc_down_info(m, n, &di) == XTC_OK;
}

struct ps_ctx {
	xtc_loop_t *loop;
	int rc;                 /* the spawn's */
	int n_msgs;             /* child messages received */
	int in_order;           /* 1 = payloads arrived 0..PS_N-1 in order */
	int from_matches;       /* 1 = every message came from out_from */
	int msgs_before_down;   /* how many arrived before the DOWN */
	int down_seen;
	int down_kind;
	int down_code;
	int down_from_matches;  /* the DOWN came from out_from too */
	int msg_looked_like_down;
};

static void
ps_parent_fiber(void *a)
{
	struct ps_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1;
	int want = 0;

	c->in_order = 1;
	c->from_matches = 1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "ps", "ps_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	/* Arm the receiver BEFORE monitoring: the shadow reads the channel,
	 * so its target is fixed when it starts. */
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);

	/* Read until the DOWN.  Everything before it must be a child
	 * message; the DOWN must be the last thing we see. */
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    10000LL * 1000 * 1000) != XTC_OK)
			break;                  /* timed out: counts below */
		if (ps_is_down(m, n)) {
			xtc_down_info_t di = XTC_DOWN_INFO_INIT;
			(void)xtc_down_info(m, n, &di);
			c->down_seen = 1;
			c->down_kind = (int)di.kind;
			c->down_code = di.exit_code;
			c->down_from_matches =
			    xtc_pid_eq(mi.from, from) ? 1 : 0;
			c->msgs_before_down = c->n_msgs;
			xtc_free(m);
			break;
		}
		/* A child message: in order, from the right pid, and not
		 * flagged as the library's own. */
		if (n == sizeof(int)) {
			int got = 0;
			memcpy(&got, m, sizeof got);
			if (got != want)
				c->in_order = 0;
			want++;
		} else {
			c->in_order = 0;
		}
		if (!xtc_pid_eq(mi.from, from))
			c->from_matches = 0;
		if ((mi.flags & XTC_MSG_SYS) != 0)
			c->msg_looked_like_down = 1;
		c->n_msgs++;
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_parent_send(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct ps_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("ps_root", ps_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, ps_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "child messages: %d (before DOWN: %d)",
	    c.n_msgs, c.msgs_before_down);
	/* Every message arrived, in order, from the reported pid. */
	munit_assert_int(c.n_msgs, ==, PS_N);
	munit_assert_int(c.in_order, ==, 1);
	munit_assert_int(c.from_matches, ==, 1);
	munit_assert_int(c.msg_looked_like_down, ==, 0);
	/* The DOWN came last, from the same pid, correctly classified. */
	munit_assert_int(c.down_seen, ==, 1);
	munit_assert_int(c.msgs_before_down, ==, PS_N);
	munit_assert_int(c.down_from_matches, ==, 1);
	munit_assert_int(c.down_kind, ==, XTC_DOWN_KIND_EXIT);
	munit_assert_int(c.down_code, ==, PS_EXIT_CODE);
	return MUNIT_OK;
}

/*
 * A child cannot speak for a server in its parent.  The child sends
 * messages shaped like an xtc_svr reply (the tags count up from 1, and
 * the marker through 2026.12.31 was a constant) and like an xtc_svr call.
 * A parent proc that receives from it and calls a server that only ever
 * answers "no" must get "no", and its handle_call must see only that
 * proc's requests.  Through 2026.12.31 every call here returned "yes",
 * and the forged call ran handle_call, whose reply went to the pid the
 * child named.
 */
#define CF_CALLS 3

static void
cf_child_root(void *arg)
{
	static const unsigned char magic[8] = { 0xfe, 'x', 't', 'c', 's', 'v',
		'r', 0xa5 };
	unsigned char m[64];
	uint64_t t;

	(void)arg;
	for (t = 1; t <= 4 * CF_CALLS; t++) {
		memcpy(m, "yes", 3);
		memcpy(m + 3, &t, 8);
		memcpy(m + 11, magic, 8);
		(void)xtc_xproc_parent_send(m, 19);
		(void)xtc_xproc_parent_send(m, 11);
	}
	memset(m, 0, sizeof m);
	m[0] = 'C';
	m[1] = 's';
	memcpy(m + 16, "DROP TABLE", 10);
	(void)xtc_xproc_parent_send(m, 26);
}

static int
cf_is_down(const void *m, size_t n, void *u)
{
	(void)u;
	return ps_is_down(m, n);
}

static int g_cf_strange; /* requests handle_call saw that no one made */
static int g_cf_info;    /* messages that reached handle_info */

static int
cf_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	(void)st;
	if (n != 3 || memcmp(req, "may", 3) != 0)
		g_cf_strange++;
	(void)xtc_svr_reply(call, "no", 2);
	return XTC_SVR_CONTINUE;
}

static int
cf_info(void *st, const void *msg, size_t n)
{
	(void)st;
	(void)msg;
	(void)n;
	g_cf_info++;
	return XTC_SVR_CONTINUE;
}

struct cf_ctx {
	xtc_loop_t *loop;
	int to_server; /* the child's messages go to the server */
	int rc;
	int no;        /* calls that were answered "no" */
};

static void
cf_parent(void *a)
{
	struct cf_ctx *c = a;
	xtc_svr_callbacks_t cb = XTC_SVR_CALLBACKS_INIT;
	xtc_svr_t *s = NULL;
	xtc_xproc_t *x = NULL;
	uint64_t ref = 0;
	void *r, *m;
	size_t n;
	int i;

	cb.handle_call = cf_call;
	cb.handle_info = cf_info;
	if ((c->rc = xtc_svr_start(c->loop, &cb, NULL, NULL, &s)) != XTC_OK)
		return;
	c->rc = xtc_xproc_spawn_entry(c->loop, "cf", "cf_root", NULL, 0, &x);
	if (c->rc == XTC_OK)
		c->rc = xtc_xproc_recv_from(x,
		    c->to_server ? xtc_svr_pid(s) : xtc_self(), NULL);
	if (c->rc == XTC_OK && (c->rc = xtc_xproc_monitor(x, &ref)) == XTC_OK) {
		/* The DOWN follows the child's last message. */
		if ((c->rc = xtc_recv_match(cf_is_down, NULL, &m, &n,
		         10000LL * 1000 * 1000)) == XTC_OK)
			xtc_free(m);
		for (i = 0; i < CF_CALLS; i++) {
			r = NULL;
			if (xtc_svr_call(xtc_svr_pid(s), "may", 3, &r, &n,
			        5000LL * 1000 * 1000) == XTC_OK && n == 2 &&
			    memcmp(r, "no", 2) == 0)
				c->no++;
			xtc_free(r);
		}
	}
	if (x != NULL)
		xtc_xproc_destroy(x);
	(void)xtc_svr_stop(s);
	(void)xtc_svr_join(s, 5000LL * 1000 * 1000);
}

static MunitResult
test_xproc_child_cannot_forge(const MunitParameter p[], void *d)
{
	struct cf_ctx c;
	int to_server;

	(void)p;
	(void)d;
	munit_assert_int(xtc_xproc_register_entry("cf_root", cf_child_root),
	    ==, XTC_OK);
	for (to_server = 0; to_server < 2; to_server++) {
		memset(&c, 0, sizeof c);
		c.to_server = to_server;
		g_cf_strange = g_cf_info = 0;
		munit_assert_int(xtc_loop_create(&c.loop), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(c.loop, cf_parent, &c, NULL,
		    NULL), ==, XTC_OK);
		munit_assert_int(xtc_loop_run(c.loop), ==, XTC_OK);
		xtc_loop_destroy(c.loop);
		if (c.rc == XTC_E_NOSYS)
			return MUNIT_SKIP;
		munit_assert_int(c.rc, ==, XTC_OK);
		munit_assert_int(c.no, ==, CF_CALLS);
		munit_assert_int(g_cf_strange, ==, 0);
		munit_assert_int(g_cf_info, ==,
		    to_server ? 8 * CF_CALLS + 1 : 0);
	}
	return MUNIT_OK;
}

/*
 * A child cannot drain a part of its parent, and a drain of the parent's
 * own still reaches everything that takes one, the parts inside a child
 * process included.  Through 2026.12.31 each of these four ended on a
 * child's "$xtc_shutdown" and was not restarted: a supervised server
 * without handle_info, a nested supervisor, a registry's reaper, and the
 * body of another supervised child process, which passed it on to that
 * process.
 */
static int
cd_call(void *st, const void *req, size_t n, xtc_svr_call_t *call)
{
	(void)st;
	(void)req;
	(void)n;
	(void)xtc_svr_reply(call, NULL, 0);
	return XTC_SVR_CONTINUE;
}

static xtc_svr_callbacks_t g_cd_cb = XTC_SVR_CALLBACKS_INIT;
static xtc_svr_child_t g_cd_svr = XTC_SVR_CHILD_INIT;

/* The hostile child: the request as a plain frame and as one that
 * carries a descriptor, which the relay delivers by another call. */
static void
cd_child_root(void *arg)
{
	int fd = open("/dev/null", O_RDONLY);

	(void)arg;
	(void)xtc_xproc_parent_send(XTC_APP_SHUTDOWN_MSG,
	    sizeof XTC_APP_SHUTDOWN_MSG);
	(void)xtc_xproc_parent_send_fd(XTC_APP_SHUTDOWN_MSG,
	    sizeof XTC_APP_SHUTDOWN_MSG, fd);
}

/* The other child process: a server that its parent's drain ends. */
static void
cd_server_root(void *arg)
{
	(void)arg;
	xtc_svr_child_main(&g_cd_svr);
}

static int
cd_is_down(const void *m, size_t n, void *ref)
{
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	return xtc_down_info(m, n, &di) == XTC_OK &&
	    di.ref == *(const uint64_t *)ref;
}

/* Wait for the DOWN of monitor ref: its kind, or -1 when none came. */
static int
cd_down(uint64_t ref, int64_t timeout_ns)
{
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	void *m = NULL;
	size_t n = 0;

	if (xtc_recv_match(cd_is_down, &ref, &m, &n, timeout_ns) != XTC_OK)
		return -1;
	(void)xtc_down_info(m, n, &di);
	xtc_free(m);
	return (int)di.kind;
}

struct cd_ctx {
	xtc_loop_t *loop;
	xtc_proc_fn fn; /* the target */
	void *arg;
	int rc;
	int down_child; /* the target's DOWN after the child's request */
	int down_own;   /* and after this process's */
};

static void
cd_driver(void *a)
{
	struct cd_ctx *c = a;
	xtc_xproc_t *x = NULL;
	xtc_pid_t t;
	uint64_t tref = 0, xref = 0;

	c->down_child = c->down_own = -2;
	if ((c->rc = xtc_proc_spawn(c->loop, c->fn, c->arg, NULL, &t)) !=
	        XTC_OK ||
	    (c->rc = xtc_monitor(t, &tref)) != XTC_OK)
		return;
	c->rc = xtc_xproc_spawn_entry(c->loop, "cd", "cd_root", NULL, 0, &x);
	if (c->rc == XTC_OK &&
	    (c->rc = xtc_xproc_recv_from(x, t, NULL)) == XTC_OK &&
	    (c->rc = xtc_xproc_monitor(x, &xref)) == XTC_OK &&
	    cd_down(xref, 10000LL * 1000 * 1000) != XTC_DOWN_KIND_CLEAN)
		c->rc = XTC_E_INTERNAL;
	/* The child's messages are in the target's mailbox. */
	c->down_child = cd_down(tref, 300LL * 1000 * 1000);
	(void)xtc_send(t, XTC_APP_SHUTDOWN_MSG, sizeof XTC_APP_SHUTDOWN_MSG);
	c->down_own = cd_down(tref, 10000LL * 1000 * 1000);
	(void)xtc_exit_pid(t, 1); /* for a failed run: the loop must end */
	if (x != NULL)
		xtc_xproc_destroy(x);
}

static MunitResult
test_xproc_child_cannot_drain(const MunitParameter p[], void *d)
{
	static const char *const name[] = { "server", "supervisor", "reaper",
		"xproc body" };
	xtc_sup_child_t sup = XTC_SUP_CHILD_INIT;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	xtc_reg_t *reg = NULL;
	struct cd_ctx c[4];
	int i;

	(void)p;
	(void)d;
	munit_assert_int(xtc_reg_create(&reg), ==, XTC_OK);
	xs.entry = "cd_server_root";
	xs.forward = 1;
	memset(c, 0, sizeof c);
	c[0].fn = xtc_svr_child_main;
	c[0].arg = &g_cd_svr;
	c[1].fn = xtc_sup_child_main;
	c[1].arg = &sup;
	c[2].fn = xtc_reg_reaper;
	c[2].arg = reg;
	c[3].fn = xtc_xproc_child_body;
	c[3].arg = &xs;
	for (i = 0; i < 4; i++) {
		munit_assert_int(xtc_loop_create(&c[i].loop), ==, XTC_OK);
		munit_assert_int(xtc_proc_spawn(c[i].loop, cd_driver, &c[i],
		                     NULL, NULL),
		    ==, XTC_OK);
		munit_assert_int(xtc_loop_run(c[i].loop), ==, XTC_OK);
		xtc_loop_destroy(c[i].loop);
		munit_logf(MUNIT_LOG_INFO,
		    "%s: DOWN kind %d after the child's request, %d after "
		    "the parent's", name[i], c[i].down_child, c[i].down_own);
	}
	xtc_reg_destroy(reg);
	if (c[0].rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	for (i = 0; i < 4; i++) {
		munit_assert_int(c[i].rc, ==, XTC_OK);
		munit_assert_int(c[i].down_child, ==, -1);
		munit_assert_int(c[i].down_own, ==, XTC_DOWN_KIND_CLEAN);
	}
	return MUNIT_OK;
}

/* Back-pressure: the receiver has a mailbox of 4 and does not read for a
 * while, while the child sends far more than that.  Nothing may be lost
 * and nothing may be queued without bound -- the child blocks in its own
 * send until the parent drains.  Before this existed there was no child
 * send at all; the regression this guards is a future "drop when full",
 * which would make n_msgs < PS_BP_N. */
#define PS_BP_N  64

static void
bp_child_root(void *arg)
{
	int i;
	(void)arg;
	{
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
			xtc_free(m);
	}
	for (i = 0; i < PS_BP_N; i++)
		if (xtc_xproc_parent_send(&i, sizeof i) != XTC_OK)
			xtc_exit_self(91);
	xtc_exit_self(0);
}

struct bp_ctx { xtc_loop_t *loop; int rc; int n_msgs; int in_order; };

static void
bp_reader(void *a)
{
	struct bp_ctx *c = a;
	int want = 0;

	c->in_order = 1;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK)
			return;
		if (n == sizeof(int)) {
			int got = 0;
			memcpy(&got, m, sizeof got);
			if (got != want)
				c->in_order = 0;
			want++;
			c->n_msgs++;
		}
		xtc_free(m);
		if (c->n_msgs == PS_BP_N) {
			xtc_free(NULL);
			return;
		}
	}
}

static void
bp_parent_fiber(void *a)
{
	struct bp_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_proc_opts_t po;
	xtc_pid_t reader = XTC_PID_NONE;
	int go = 1;
	uint64_t ref = 0;
	void *m = NULL;
	size_t n = 0;

	/* A deliberately tiny mailbox, so the relay must wait for room. */
	memset(&po, 0, sizeof po);
	po.size = sizeof po;
	po.mailbox_cap = 4;
	if (xtc_proc_spawn(c->loop, bp_reader, c, &po, &reader) != XTC_OK)
		return;
	c->rc = xtc_xproc_spawn_entry(c->loop, "bp", "bp_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, reader, NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	/* Let the child fill the channel while the reader is idle, so the
	 * wait-for-room path is the one exercised. */
	(void)xtc_proc_sleep(100LL * 1000 * 1000);
	(void)xtc_proc_wake(reader);
	if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);                 /* the child's DOWN */
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_parent_send_backpressure(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct bp_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("bp_root", bp_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, bp_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "backpressure: %d of %d through a cap-4 "
	    "mailbox", c.n_msgs, PS_BP_N);
	/* Not one message lost through a mailbox 16x smaller than the run. */
	munit_assert_int(c.n_msgs, ==, PS_BP_N);
	munit_assert_int(c.in_order, ==, 1);
	return MUNIT_OK;
}

/* A FULL CHANNEL parks the sender (davros report 57).  The child sends
 * far more than the socket holds while the parent's receiver, behind a
 * mailbox of 4, does not read, so the relay stops reading and the socket
 * fills.  The child's pump is parked on the same channel for reading, on
 * the same loop as the sender, and the loop keeps one registration per
 * descriptor, so the sender's park for writability used to be refused:
 * xtc_xproc_parent_send returned XTC_E_INTERNAL after about 16 frames
 * and the child exited 92.  Now every frame arrives, in order. */
#define FS_N      64
#define FS_FRAME  (16 * 1024)

static void
fsk_child_root(void *arg)
{
	static char buf[FS_FRAME];
	int i;
	(void)arg;
	for (i = 0; i < FS_N; i++) {
		memset(buf, 'a' + i % 26, sizeof buf);
		memcpy(buf, &i, sizeof i);
		if (xtc_xproc_parent_send(buf, sizeof buf) != XTC_OK)
			xtc_exit_self(92);
	}
	xtc_exit_self(0);
}

/* The parent's side of the same collision.  Its reader is the shadow,
 * parked on the channel during its read slice; a send that meets a full
 * socket then (a frame bigger than the socket buffer, sent just after
 * the shadow starts) failed the same way.  The child echoes each
 * frame's length. */
#define FS_BIG  (512 * 1024)

static void
fsb_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		int len;
		if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
			xtc_exit_self(93);
		xtc_free(m);
		len = (int)n;
		(void)xtc_xproc_parent_send(&len, sizeof len);
		if (n == 1)
			xtc_exit_self(0);
	}
}

struct fsk_ctx {
	xtc_loop_t *loop;
	int rc;
	int n_msgs;
	int in_order;
	int down_code;
	int big_rc[3];
	int big_echo[3];
};

static void
fsk_reader(void *a)
{
	struct fsk_ctx *c = a;
	int want = 0;

	c->in_order = 1;
	(void)xtc_proc_sleep(200LL * 1000 * 1000);
	while (c->n_msgs < FS_N) {
		void *m = NULL;
		size_t n = 0;
		int got = -1;
		if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK)
			return;
		if (n == FS_FRAME) {
			memcpy(&got, m, sizeof got);
			if (got != want)
				c->in_order = 0;
			want++;
			c->n_msgs++;
		}
		xtc_free(m);
	}
}

static void
fsk_parent_fiber(void *a)
{
	struct fsk_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	xtc_pid_t reader = XTC_PID_NONE;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	uint64_t ref = 0;
	void *m = NULL;
	size_t n = 0;
	char *big = NULL;
	int i;

	c->down_code = -1;
	po.mailbox_cap = 4;
	if (xtc_proc_spawn(c->loop, fsk_reader, c, &po, &reader) != XTC_OK)
		return;
	c->rc = xtc_xproc_spawn_entry(c->loop, "fsk", "fsk_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, reader, NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (xtc_recv(&m, &n, 20000LL * 1000 * 1000) == XTC_OK) {
		if (xtc_down_info(m, n, &di) == XTC_OK)
			c->down_code = di.exit_code;
		xtc_free(m);
	}
	xtc_xproc_destroy(child);

	if ((big = xtc_malloc(FS_BIG)) == NULL) {
		c->rc = XTC_E_NOMEM;
		return;
	}
	memset(big, 'b', FS_BIG);
	for (i = 0; i < 3; i++) {
		child = NULL;
		c->big_echo[i] = -1;
		c->rc = xtc_xproc_spawn_entry(c->loop, "fsb", "fsb_root", NULL,
		    0, &child);
		if (c->rc != XTC_OK)
			break;
		if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK) {
			c->rc = XTC_E_STATE;
			xtc_xproc_destroy(child);
			break;
		}
		/* Let the shadow start and park on the channel. */
		(void)xtc_proc_sleep(2LL * 1000 * 1000);
		c->big_rc[i] = xtc_xproc_send(child, big, FS_BIG);
		if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK) {
			if (n == sizeof(int))
				memcpy(&c->big_echo[i], m, sizeof(int));
			xtc_free(m);
		}
		/* Take the echo of "x" before the destroy: the shadow relays
		 * what a dead child left behind, so an echo still in flight
		 * would land in the next round's mailbox. */
		if (xtc_xproc_send(child, "x", 1) == XTC_OK &&
		    xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK)
			xtc_free(m);
		xtc_xproc_destroy(child);
	}
	xtc_free(big);
}

static MunitResult
test_xproc_send_full_socket(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fsk_ctx c;
	int i;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fsk_root", fsk_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_xproc_register_entry("fsb_root", fsb_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fsk_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "child sends: %d of %d, child exit %d; "
	    "parent sends: rc %d %d %d", c.n_msgs, FS_N, c.down_code,
	    c.big_rc[0], c.big_rc[1], c.big_rc[2]);
	munit_assert_int(c.down_code, ==, 0);
	munit_assert_int(c.n_msgs, ==, FS_N);
	munit_assert_int(c.in_order, ==, 1);
	for (i = 0; i < 3; i++) {
		munit_assert_int(c.big_rc[i], ==, XTC_OK);
		munit_assert_int(c.big_echo[i], ==, FS_BIG);
	}
	return MUNIT_OK;
}

/* A reply reaches the receiver as it arrives (davros report 44).  The
 * child answers each request after RL_DELAY_MS.  The relay used to
 * alternate a 20 ms read of the channel with a 20 ms wait for the
 * child's exit that did not watch the channel, so a reply due 20 to 40
 * ms after the previous one waited out the exit check: every round
 * trip here took 40 ms.  Each round starts right after the previous
 * reply, which is where that phase put it.  The fastest of the rounds
 * must now be close to the delay; the bound leaves a loaded runner
 * about 10 ms. */
#define RL_DELAY_MS  25
#define RL_ROUNDS    5

static void
rl_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		int stop;
		if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
			xtc_exit_self(94);
		stop = n != 1;
		xtc_free(m);
		if (stop)
			xtc_exit_self(0);
		(void)xtc_proc_sleep(RL_DELAY_MS * 1000LL * 1000);
		(void)xtc_xproc_parent_send("r", 1);
	}
}

struct rl_ctx { xtc_loop_t *loop; int rc; int replies; int64_t best_ns; };

static void
rl_parent_fiber(void *a)
{
	struct rl_ctx *c = a;
	xtc_xproc_t *child = NULL;
	void *m = NULL;
	size_t n = 0;
	int i;

	c->rc = xtc_xproc_spawn_entry(c->loop, "rl", "rl_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	/* One round first, so the timed ones start right after a reply. */
	for (i = 0; i <= RL_ROUNDS; i++) {
		int64_t t0 = xtc_clock_mono(), dt;
		(void)xtc_xproc_send(child, "q", 1);
		if (xtc_recv(&m, &n, 2000LL * 1000 * 1000) != XTC_OK)
			break;
		dt = xtc_clock_mono() - t0;
		xtc_free(m);
		if (i == 0)
			continue;
		c->replies++;
		if (c->best_ns == 0 || dt < c->best_ns)
			c->best_ns = dt;
	}
	(void)xtc_xproc_send(child, "stop", 4);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_reply_latency(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct rl_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("rl_root", rl_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, rl_parent_fiber, &c, NULL,
	    NULL), ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "reply due at %d ms: fastest of %d "
	    "round trips %.2f ms", RL_DELAY_MS, c.replies, c.best_ns / 1e6);
	munit_assert_int(c.replies, ==, RL_ROUNDS);
	munit_assert_int64(c.best_ns, >=, RL_DELAY_MS * 1000LL * 1000);
	munit_assert_int64(c.best_ns, <, 35LL * 1000 * 1000);
	return MUNIT_OK;
}

/* A child that sends and then dies AT ONCE must not lose its message.
 * Its frames sit unread in the socket buffer at the instant the child
 * dies, so the parent's relay sees a readable channel and a dead child
 * together; a relay that reported the exit first would discard them and
 * the ordering promised above (every message before the DOWN) would be
 * false.  This is the shape a crashing worker has, and the shape the
 * supervised child body produces, so it is the case that matters.
 *
 * It is a RACE, which one platform's timing hides: before the relay
 * drained the channel on seeing the exit, FreeBSD 15.1 lost 20 of 20 of
 * these messages and Linux lost none.  Hence the 20 rounds -- one would
 * pass on Linux either way.
 */
#define DR_ROUNDS  20

static void
dr_child_root(void *arg)
{
	int tag = 1;
	(void)arg;
	(void)xtc_xproc_parent_send(&tag, sizeof tag);
	signal(SIGSEGV, SIG_DFL);
	(void)raise(SIGSEGV);          /* die with the frame unread */
}

struct dr_ctx { xtc_loop_t *loop; int rc; int rounds; int msgs; int downs; };

static void
dr_fiber(void *a)
{
	struct dr_ctx *c = a;
	int i;

	for (i = 0; i < DR_ROUNDS; i++) {
		xtc_xproc_t *child = NULL;
		uint64_t ref = 0;

		c->rc = xtc_xproc_spawn_entry(c->loop, "dr", "dr_root", NULL, 0,
		    &child);
		if (c->rc != XTC_OK)
			return;
		if (xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) != XTC_OK ||
		    xtc_xproc_monitor(child, &ref) != XTC_OK) {
			c->rc = XTC_E_STATE;
			xtc_xproc_destroy(child);
			return;
		}
		c->rounds++;
		for (;;) {
			void *m = NULL;
			size_t n = 0;
			xtc_down_info_t di = XTC_DOWN_INFO_INIT;

			if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
				break;
			if (xtc_down_info(m, n, &di) == XTC_OK) {
				c->downs++;
				xtc_free(m);
				break;          /* the DOWN ends the round */
			}
			if (n == sizeof(int))
				c->msgs++;
			xtc_free(m);
		}
		xtc_xproc_destroy(child);
	}
}

static MunitResult
test_xproc_parent_send_then_die(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct dr_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("dr_root", dr_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, dr_fiber, &c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "send-then-die: %d of %d messages, %d downs",
	    c.msgs, c.rounds, c.downs);
	munit_assert_int(c.rounds, ==, DR_ROUNDS);
	/* THE property: not one message lost to the child's own death, and
	 * every one of them seen BEFORE that round's DOWN (the loop above
	 * stops counting at the DOWN, so a late message is not counted). */
	munit_assert_int(c.msgs, ==, DR_ROUNDS);
	munit_assert_int(c.downs, ==, DR_ROUNDS);
	return MUNIT_OK;
}

/* ---- report 27: passing a file descriptor ------------------------------
 *
 * The report's own case, both directions: a descriptor crosses the
 * channel and names the SAME open object on the far side, which the
 * number alone never could (its probe shows the parent's fd 6 naming one
 * of the parent's own files).  Each case proves it by DATA, not by the
 * number: one side writes through its end and the other reads what was
 * written, so a descriptor that named something else could not pass.
 *
 * What the cases cover, in order:
 *   /send_fd              child to parent, a pipe: the parent reads bytes
 *                         the child wrote after the send.
 *   /send_fd_to_child     parent to child, a pipe: the child reads bytes
 *                         the parent wrote, and reports what it read.
 *   /send_fd_socket       a connected socket, both directions.
 *   /send_fd_shm          a shared mapping (memfd / SHM_ANON / a temp
 *                         file): both sides map it and see each other's
 *                         writes -- the report's step-buffer case.
 *   /send_fd_plain_recv   a plain xtc_recv closes the fd: the library
 *                         leaks nothing for a receiver that does not know
 *                         about descriptors.
 *   /send_fd_unread       a child that dies with an fd message unread
 *                         leaves no descriptor in the parent.
 *   /send_fd_many         1000 fd messages: the count returns to baseline.
 *   /send_fd_order        the ordering contract (every message before the
 *                         DOWN) still holds with descriptors.
 *   /send_fd_edges        a negative fd, and the cap.
 */

/* How many descriptors this process has open.  Linux and illumos have
 * /proc/self/fd; elsewhere count what fcntl says is live, which is as
 * good for a before/after comparison. */
static int
fd_count(void)
{
	int n = 0;
#if defined(__linux__) || defined(__sun)
	xtc_fs_dir_t *d = NULL;
	const char *name = NULL;
	const char *path =
#  if defined(__sun)
	    "/proc/self/fd";
#  else
	    "/proc/self/fd";
#  endif
	if (xtc_fs_dir_open(path, &d) == XTC_OK) {
		while (xtc_fs_dir_next(d, &name) == XTC_OK && name != NULL)
			if (name[0] != '.')
				n++;
		xtc_fs_dir_close(d);
		return n;
	}
#endif
	for (int fd = 0; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) >= 0)
			n++;
	return n;
}

/* Does `fd` name anything at all in this process? */
static int
fd_live(int fd)
{
	return fd >= 0 && fcntl(fd, F_GETFD) >= 0;
}

#define FD_MARK  "r27"            /* what a sender writes through its end */
#define FD_MARK_N  3
#define FD_SHM_SIZE  4096         /* one page is enough to prove sharing */

/*
 * An anonymous shared-memory object: a descriptor for memory with NO
 * NAME anywhere, which is exactly what report 27 wants (davros names a
 * /dev/shm object per model part today and must sweep the objects of
 * dead pids at start-up, because a SIGKILL between creating one and the
 * child opening it leaves it behind).  memfd_create on Linux, SHM_ANON
 * on FreeBSD.  Elsewhere an unlinked temp file: it is not RAM-backed, so
 * it is not what a consumer would use, but it shares the same mapping
 * and proves the descriptor crossed.  -1 where even that fails, and the
 * case SKIPs by name.
 */
static int
anon_shm(size_t size)
{
	int fd = -1;
#if defined(__linux__) && defined(SYS_memfd_create)
	fd = (int)syscall(SYS_memfd_create, "xtc-r27", 0);
#elif defined(__FreeBSD__) && defined(SHM_ANON)
	fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
#endif
	if (fd < 0) {
		char tmpl[256];
		char dir[200];
		if (xtc_fs_tmpdir(dir, sizeof dir) != XTC_OK)
			return -1;
		(void)snprintf(tmpl, sizeof tmpl, "%s/xtc-r27-XXXXXX", dir);
		if (xtc_fs_mkstemp(tmpl, &fd) != XTC_OK)
			return -1;
		(void)xtc_fs_unlink(tmpl);   /* no name survives either way */
	}
	if (ftruncate(fd, (off_t)size) != 0) {
		(void)xtc_fs_close(fd);
		return -1;
	}
	return fd;
}

/* -- child to parent: the child sends a pipe's read end and writes to it. */
static void
fp_child_root(void *arg)
{
	int pfd[2];
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	/* Wait for the parent's go, so its receiver is armed. */
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (pipe(pfd) != 0)
		xtc_exit_self(91);
	/* Send the READ end and keep the write end: the contract says the
	 * caller keeps its own descriptor, so this close is ours to make. */
	if (xtc_xproc_parent_send_fd(FD_MARK, FD_MARK_N, pfd[0]) != XTC_OK)
		xtc_exit_self(92);
	(void)xtc_fs_close(pfd[0]);     /* the parent has its own duplicate */
	if (write(pfd[1], FD_MARK, FD_MARK_N) != (ssize_t)FD_MARK_N)
		xtc_exit_self(93);
	(void)xtc_fs_close(pfd[1]);
	xtc_exit_self(0);
}

struct fp_ctx {
	xtc_loop_t *loop;
	int rc;
	int got_fd;          /* the fd arrived (>= 0) */
	int payload_ok;      /* the message's bytes came with it */
	int read_ok;         /* the child's bytes came through the fd */
	int closed_after;    /* we closed it and it is gone */
};

static void
fp_parent_fiber(void *a)
{
	struct fp_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1;

	c->rc = xtc_xproc_spawn_entry(c->loop, "fp", "fp_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		char buf[FD_MARK_N];
		size_t off = 0;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    10000LL * 1000 * 1000) != XTC_OK)
			break;
		if (mi.fd < 0) {           /* the DOWN, or a plain message */
			xtc_free(m);
			if (c->got_fd)
				break;     /* done: the fd case has run */
			continue;
		}
		c->got_fd = 1;
		c->payload_ok = (n == FD_MARK_N &&
		    memcmp(m, FD_MARK, FD_MARK_N) == 0);
		xtc_free(m);
		/* Read what the child wrote through ITS end.  A descriptor
		 * that named anything else could not deliver these bytes. */
		while (off < sizeof buf) {
			ssize_t r = read(mi.fd, buf + off, sizeof buf - off);
			if (r > 0) { off += (size_t)r; continue; }
			if (r < 0 && errno == EINTR) continue;
			break;
		}
		c->read_ok = (off == sizeof buf &&
		    memcmp(buf, FD_MARK, FD_MARK_N) == 0);
		/* We own it (we asked for it with a big enough out_info). */
		(void)xtc_fs_close(mi.fd);
		c->closed_after = !fd_live(mi.fd);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_send_fd(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fp_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fp_root", fp_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fp_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	/* THE property of report 27: the descriptor crossed, and it names the
	 * child's pipe -- proved by reading the child's bytes out of it. */
	munit_assert_int(c.got_fd, ==, 1);
	munit_assert_int(c.read_ok, ==, 1);
	munit_assert_int(c.payload_ok, ==, 1);   /* with its message */
	munit_assert_int(c.closed_after, ==, 1); /* and it is ours to close */
	return MUNIT_OK;
}

/* -- parent to child: the parent sends a pipe's read end and writes to it;
 * the child reads and reports what it read in its exit code. */
static void
fc_child_root(void *arg)
{
	char buf[FD_MARK_N];
	size_t off = 0;
	(void)arg;

	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    5000LL * 1000 * 1000) != XTC_OK)
			xtc_exit_self(90);          /* nothing arrived */
		if (m) xtc_free(m);
		if (mi.fd < 0)
			continue;                   /* not the fd message */
		while (off < sizeof buf) {
			ssize_t r = read(mi.fd, buf + off, sizeof buf - off);
			if (r > 0) { off += (size_t)r; continue; }
			if (r < 0 && errno == EINTR) continue;
			break;
		}
		(void)xtc_fs_close(mi.fd);
		/* 0 only if the bytes the parent wrote came through. */
		xtc_exit_self(off == sizeof buf &&
		    memcmp(buf, FD_MARK, FD_MARK_N) == 0 ? 0 : 94);
	}
}

/* -- parent to child, a socket the parent has finished with before the
 * child takes it: the child's end of the channel holds the queue then,
 * so this is the case the CHILD's anchor exists for.  The child waits
 * 300 ms before it reads, so the parent's close and its throwaway socket
 * pair (which runs macOS's collector) both happen while the socket is in
 * flight. */
static void
fce_child_read(void)
{
	char buf[FD_MARK_N];
	size_t off = 0;

	(void)xtc_proc_sleep(300LL * 1000 * 1000);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    5000LL * 1000 * 1000) != XTC_OK)
			xtc_exit_self(90);          /* nothing arrived */
		if (m) xtc_free(m);
		if (mi.fd < 0)
			continue;
		while (off < sizeof buf) {
			ssize_t r = recv(mi.fd, buf + off, sizeof buf - off, 0);
			if (r > 0) { off += (size_t)r; continue; }
			if (r < 0 && errno == EINTR) continue;
			break;
		}
		(void)xtc_fs_close(mi.fd);
		xtc_exit_self(off == sizeof buf &&
		    memcmp(buf, FD_MARK, FD_MARK_N) == 0 ? 0 : 94);
	}
}

/* The child the parent passes to at once, before it has started. */
static void
fce_child_root(void *arg)
{
	(void)arg;
	fce_child_read();
}

/* The child that says it is up before the parent passes anything: its
 * runtime, and so its channel anchor, exists by then. */
static void
fcr_child_root(void *arg)
{
	(void)arg;
	if (xtc_xproc_parent_send("up", 2) != XTC_OK)
		xtc_exit_self(91);
	fce_child_read();
}

struct fce_ctx {
	xtc_loop_t *loop;
	const char *entry;
	int wait_up;
	int rc;
	int down_seen;
	int down_code;
};

static void
fce_parent_fiber(void *a)
{
	struct fce_ctx *c = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	int sv[2], junk[2];

	c->rc = xtc_xproc_spawn_entry(c->loop, "fce", c->entry, NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if ((c->wait_up && xtc_xproc_recv_from(child, XTC_PID_NONE, NULL) !=
	    XTC_OK) || xtc_xproc_monitor(child, &ref) != XTC_OK ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (c->wait_up) {
		void *m = NULL;
		size_t n = 0;

		if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK ||
		    n != 2 || memcmp(m, "up", 2) != 0)
			c->rc = XTC_E_STATE;
		if (m) xtc_free(m);
	}
	if (xtc_xproc_send_fd(child, NULL, 0, sv[0]) != XTC_OK)
		c->rc = XTC_E_IO;
	(void)xtc_fs_close(sv[0]);
	if (send(sv[1], FD_MARK, FD_MARK_N, 0) != (ssize_t)FD_MARK_N)
		c->rc = XTC_E_IO;
	(void)xtc_fs_close(sv[1]);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, junk) == 0) {
		(void)xtc_fs_close(junk[0]);
		(void)xtc_fs_close(junk[1]);
	}
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->down_seen = 1;
			c->down_code = di.reason;
			xtc_free(m);
			break;
		}
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

/* `known_gap`: on macOS this order is the documented open case, so the
 * child's exit 94 (the socket arrived empty) is reported as a SKIP with
 * the measurement instead of a failure; any other result still fails. */
static MunitResult
fce_run(const char *entry, xtc_xproc_root_fn fn, int wait_up, int known_gap)
{
	xtc_loop_t *loop = NULL;
	struct fce_ctx c;

	memset(&c, 0, sizeof c);
	c.entry = entry;
	c.wait_up = wait_up;
	munit_assert_int(xtc_xproc_register_entry(entry, fn), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fce_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.down_seen, ==, 1);
#if defined(__APPLE__)
	if (known_gap && c.down_code == 94) {
		munit_log(MUNIT_LOG_INFO, "macOS: a socket passed before the "
		    "child is up arrived empty (the documented open case)");
		return MUNIT_SKIP;
	}
#else
	(void)known_gap;
#endif
	/* The child exits 0 only if it read the bytes through the socket. */
	munit_assert_int(c.down_code, ==, 0);
	return MUNIT_OK;
}

/* The parent passes the socket only after the child said it is up.
 * Measured on macOS 15 (arm64 and x86-64), 20 runs: 20 of 20 with the
 * child's anchor, 12 of 20 without it. */
static MunitResult
test_xproc_send_fd_to_child_socket_early(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return fce_run("fcr_root", fcr_child_root, 1, 0);
}

/* The parent passes the socket at once, while the child is still
 * re-exec'ing and starting its runtime, before its anchor exists.
 * Measured on macOS 15: 0 of 20 with and without the anchor, which is
 * why xtc_xproc(3) tells a parent to pass a socket only after the child
 * has answered.  Linux and the BSDs deliver it. */
static MunitResult
test_xproc_send_fd_to_child_socket_at_spawn(const MunitParameter p[],
    void *d)
{
	(void)p; (void)d;
	return fce_run("fce_root", fce_child_root, 0, 1);
}

struct fc_ctx {
	xtc_loop_t *loop;
	int rc;
	int send_rc;
	int down_seen;
	int down_code;
	int keeps_own;     /* our descriptor still works after the send */
};

static void
fc_parent_fiber(void *a)
{
	struct fc_ctx *c = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	int pfd[2];

	c->rc = xtc_xproc_spawn_entry(c->loop, "fc", "fc_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (pipe(pfd) != 0) {
		c->rc = XTC_E_IO;
		xtc_xproc_destroy(child);
		return;
	}
	c->send_rc = xtc_xproc_send_fd(child, FD_MARK, FD_MARK_N, pfd[0]);
	/* The caller keeps its descriptor: ours must still be live, and
	 * writing through the write end must reach the child's duplicate. */
	c->keeps_own = fd_live(pfd[0]);
	(void)xtc_fs_close(pfd[0]);
	if (write(pfd[1], FD_MARK, FD_MARK_N) != (ssize_t)FD_MARK_N)
		c->rc = XTC_E_IO;
	(void)xtc_fs_close(pfd[1]);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->down_seen = 1;
			c->down_code = di.reason;
			xtc_free(m);
			break;
		}
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_send_fd_to_child(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fc_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fc_root", fc_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fc_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.send_rc, ==, XTC_OK);
	munit_assert_int(c.keeps_own, ==, 1);
	munit_assert_int(c.down_seen, ==, 1);
	/* The child exits 0 only if it read, through the descriptor we sent,
	 * the bytes we wrote after sending it. */
	munit_assert_int(c.down_code, ==, 0);
	return MUNIT_OK;
}

/* -- a connected socket, child to parent.  DuplicateHandle "works" on a
 * Windows SOCKET but Microsoft documents that it may not for a layered
 * provider, so the Windows path uses WSADuplicateSocketW instead; this
 * case is what proves the chosen path actually carries a socket. */
static void
fs_child_root(void *arg)
{
	int sv[2];
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		xtc_exit_self(91);
	if (xtc_xproc_parent_send_fd(NULL, 0, sv[0]) != XTC_OK)
		xtc_exit_self(92);          /* len 0: a descriptor alone */
	(void)xtc_fs_close(sv[0]);
	/* Write only once the parent HAS the socket: macOS drops bytes
	 * written into a socket whose peer end is still in flight once
	 * the writer closes, so writing first would test the kernel, not
	 * libxtc.  fg_parent_fiber sends the ack when the fd arrives. */
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
		xtc_exit_self(94);
	if (m)
		xtc_free(m);
	if (send(sv[1], FD_MARK, FD_MARK_N, 0) != (ssize_t)FD_MARK_N)
		xtc_exit_self(93);
	(void)xtc_fs_close(sv[1]);
	xtc_exit_self(0);
}

/* -- a connected socket the child has finished with before the parent
 * takes it: the child passes one end, writes into the other, closes both,
 * and frees a throwaway socket pair, which on macOS runs the unix socket
 * garbage collector while the passed end is still in flight.  Measured
 * with no libxtc on macOS 15: without the library's anchor
 * (__xproc_gc_anchor in src/orc/xproc.c) the collector empties the passed
 * socket and the parent reads end-of-file.  Linux and FreeBSD deliver the
 * bytes either way. */
static void
fse_child_root(void *arg)
{
	int sv[2], junk[2];
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		xtc_exit_self(91);
	if (xtc_xproc_parent_send_fd(NULL, 0, sv[0]) != XTC_OK)
		xtc_exit_self(92);
	(void)xtc_fs_close(sv[0]);
	if (send(sv[1], FD_MARK, FD_MARK_N, 0) != (ssize_t)FD_MARK_N)
		xtc_exit_self(93);
	(void)xtc_fs_close(sv[1]);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, junk) == 0) {
		(void)xtc_fs_close(junk[0]);
		(void)xtc_fs_close(junk[1]);
	}
	xtc_exit_self(0);
}

/* -- a shared mapping, child to parent: the report's step-buffer case.
 * The child creates an anonymous shared object, writes a mark through its
 * mapping, and sends the descriptor; the parent maps the same object and
 * must see the mark, then writes a second one the child never sees (it
 * has exited) -- so the test's property is the parent's read. */
static void
fm_child_root(void *arg)
{
	int fd;
	void *m = NULL;
	size_t n = 0;
	char *map;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if ((fd = anon_shm(FD_SHM_SIZE)) < 0)
		xtc_exit_self(95);          /* no anonymous shm here */
	map = mmap(NULL, FD_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    0);
	if (map == MAP_FAILED)
		xtc_exit_self(91);
	memcpy(map, FD_MARK, FD_MARK_N);
	(void)munmap(map, FD_SHM_SIZE);
	if (xtc_xproc_parent_send_fd(NULL, 0, fd) != XTC_OK)
		xtc_exit_self(92);
	(void)xtc_fs_close(fd);
	xtc_exit_self(0);
}

/* The generic "child sends one descriptor, the parent reads through it"
 * driver, shared by the socket and shared-memory cases: they differ only
 * in how the parent reads, so the parent's read is a function pointer and
 * everything else -- spawn, arm, go, take the message with an out_info
 * that covers fd, close -- is written once. */
typedef int (*fd_read_fn)(int fd);

struct fg_ctx {
	xtc_loop_t *loop;
	const char *entry;
	fd_read_fn  reader;
	int rc;
	int got_fd;
	int read_ok;
	int child_code;      /* the child's own exit: 95 == unsupported */
};

static void
fg_parent_fiber(void *a)
{
	struct fg_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1;

	c->child_code = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "fg", c->entry, NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    10000LL * 1000 * 1000) != XTC_OK)
			break;
		if (mi.fd >= 0) {
			c->got_fd = 1;
			/* The socket child writes only after this ack (see
			 * fs_child_root); the shared-memory child may have
			 * exited, so a failed send is expected there. */
			(void)xtc_xproc_send(child, &go, sizeof go);
			c->read_ok = c->reader(mi.fd);
			(void)xtc_fs_close(mi.fd);
			if (m) xtc_free(m);
			continue;
		}
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->child_code = di.reason;
			if (m) xtc_free(m);
			break;
		}
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

/* Read the mark out of a received socket. */
static int
fg_read_socket(int fd)
{
	char buf[FD_MARK_N];
	size_t off = 0;

	while (off < sizeof buf) {
		ssize_t r = recv(fd, buf + off, sizeof buf - off, 0);
		if (r > 0) { off += (size_t)r; continue; }
		if (r < 0 && errno == EINTR) continue;
		break;
	}
	return off == sizeof buf && memcmp(buf, FD_MARK, FD_MARK_N) == 0;
}

/* Map a received shared-memory descriptor and read the mark. */
static int
fg_read_shm(int fd)
{
	char *map = mmap(NULL, FD_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0);
	int ok;

	if (map == MAP_FAILED)
		return 0;
	ok = memcmp(map, FD_MARK, FD_MARK_N) == 0;
	(void)munmap(map, FD_SHM_SIZE);
	return ok;
}

static MunitResult
fg_run(const char *entry, fd_read_fn reader)
{
	xtc_loop_t *loop = NULL;
	struct fg_ctx c;

	memset(&c, 0, sizeof c);
	c.entry = entry;
	c.reader = reader;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fg_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	if (c.child_code == 95)
		return MUNIT_SKIP;   /* the child said: not on this host */
	munit_assert_int(c.got_fd, ==, 1);
	munit_assert_int(c.read_ok, ==, 1);
	munit_assert_int(c.child_code, ==, 0);
	return MUNIT_OK;
}

static MunitResult
test_xproc_send_fd_socket(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("fs_root", fs_child_root),
	    ==, XTC_OK);
	return fg_run("fs_root", fg_read_socket);
}

static MunitResult
test_xproc_send_fd_socket_early(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("fse_root", fse_child_root),
	    ==, XTC_OK);
	return fg_run("fse_root", fg_read_socket);
}

/*
 * The anchors' lifetime (see __xproc_gc_anchor): on macOS every channel
 * end holds one extra descriptor and one in-flight reference for the
 * channel's life.  Spawn ANCHOR_LIFE_N children that each pass the parent
 * a socket and exit, three ways of ending them (the child exits on its
 * own and the handle is destroyed; destroy a live child; the parent
 * receives nothing), and require the parent's descriptor count and, on
 * macOS, the kernel's count of descriptors in flight
 * (net.local.inflight) to come back to where they started.  The same
 * loop with the anchor refused (the xproc.gc_anchor.fail point) must
 * also pass, and still deliver the socket's bytes where the collector
 * does not run.
 */
#define ANCHOR_LIFE_N 40

static long
anchor_inflight(void)
{
#if defined(__APPLE__)
	int v = 0;
	size_t n = sizeof v;

	if (sysctlbyname("net.local.inflight", &v, &n, NULL, 0) == 0)
		return v;
#endif
	return -1;
}

static void
anchor_skip_inj(const char *name, void *user)
{
	(void)name;
	(void)user;
}

struct al_ctx {
	xtc_loop_t *loop;
	int spawned;
	int read_ok;
};

static void
al_parent_fiber(void *a)
{
	struct al_ctx *c = a;
	int i;

	for (i = 0; i < ANCHOR_LIFE_N; i++) {
		xtc_xproc_t *child = NULL;
		xtc_pid_t from = XTC_PID_NONE;
		int go = 1;

		if (xtc_xproc_spawn_entry(c->loop, "al", "fs_root", NULL, 0,
		    &child) != XTC_OK)
			continue;
		c->spawned++;
		if (i % 3 == 1) {
			/* Destroy a live child that has not yet sent anything. */
			xtc_xproc_destroy(child);
			continue;
		}
		if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) == XTC_OK) {
			(void)xtc_xproc_send(child, &go, sizeof go);
			for (;;) {
				void *m = NULL;
				size_t n = 0;
				xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

				if (xtc_recv_match_info(0, NULL, NULL, &m, &n,
				    &mi, 2000LL * 1000 * 1000) != XTC_OK)
					break;
				if (mi.fd >= 0) {
					(void)xtc_xproc_send(child, &go, sizeof go);
					c->read_ok += fg_read_socket(mi.fd);
					(void)xtc_fs_close(mi.fd);
					if (m) xtc_free(m);
					break;
				}
				if (m) xtc_free(m);
			}
		}
		/* i % 3 == 2: give the child time to exit on its own (it does
		 * right after writing), so its end of the channel and its
		 * anchor go away before ours. */
		if (i % 3 == 2)
			(void)xtc_proc_sleep(100LL * 1000 * 1000);
		xtc_xproc_destroy(child);
	}
}

static MunitResult
anchor_life_run(int refuse)
{
	xtc_loop_t *loop = NULL;
	struct al_ctx c;
	int before, after;
	long inf_before, inf_after;

	memset(&c, 0, sizeof c);
	if (refuse)
		munit_assert_int(xtc_inject_attach("xproc.gc_anchor.fail",
		    anchor_skip_inj, NULL), ==, XTC_OK);
	before = fd_count();
	inf_before = anchor_inflight();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, al_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	after = fd_count();
	inf_after = anchor_inflight();
	if (refuse)
		munit_assert_int(xtc_inject_detach("xproc.gc_anchor.fail"), ==,
		    XTC_OK);
	fprintf(stderr, "anchor%s: %d children, %d sockets read, fds %d -> %d, "
	    "in flight %ld -> %ld\n", refuse ? " refused" : "", c.spawned,
	    c.read_ok, before, after, inf_before, inf_after);
	if (c.spawned == 0)
		return MUNIT_SKIP;   /* no xproc children here */
	munit_assert_int(after, ==, before);
	munit_assert_long(inf_after, ==, inf_before);
	return MUNIT_OK;
}

static MunitResult
test_xproc_anchor_lifetime(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("fs_root", fs_child_root),
	    ==, XTC_OK);
	return anchor_life_run(0);
}

static MunitResult
test_xproc_anchor_refused(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("fs_root", fs_child_root),
	    ==, XTC_OK);
	return anchor_life_run(1);
}

static MunitResult
test_xproc_send_fd_shm(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	munit_assert_int(xtc_xproc_register_entry("fm_root", fm_child_root),
	    ==, XTC_OK);
	return fg_run("fm_root", fg_read_shm);
}

/* -- the ownership rule, by fd count.
 *
 * Three ways a message's descriptor must NOT become a leak, each measured
 * the same way: the parent's open-descriptor count before the exchange
 * and after everything is torn down.  What differs is HOW the parent
 * takes (or fails to take) the messages:
 *
 *   FD_OWN_PLAIN   with xtc_recv, which cannot be told about a
 *                  descriptor, so the library must close it.  (The
 *                  message's bytes still arrive: a receiver that knows
 *                  nothing about descriptors is not broken by one.)
 *   FD_OWN_UNREAD  the parent never receives at all and the child dies,
 *                  so the descriptors are freed with the mailbox.
 *   FD_OWN_MANY    FD_MANY_N of them taken properly and closed, which is
 *                  the case that would show a per-message lost
 *                  descriptor rather than a single one.
 */
static void edge_noop_root(void *arg);   /* defined with the 2.4 edges */

#define FD_MANY_N  1000

enum fd_own_mode { FD_OWN_PLAIN, FD_OWN_UNREAD, FD_OWN_MANY };

/*
 * The child: send `n` pipe read ends, then exit.  It closes its own copy
 * of each, so a descriptor still open at the end is the PARENT's.
 *
 * XTC_E_AGAIN is the DOCUMENTED answer when too many descriptors are in
 * flight (an AF_UNIX socket caps that at a few hundred, and only the
 * receiver taking them clears it), so a sender in a loop has to pace
 * itself: yield and retry rather than treat it as a failure.  The 1000
 * message case hits this on a host where the parent's relay falls behind
 * -- it did, under ASan, at message 687 of 1000 -- and a child that
 * exited 92 there would have made a real contract into a flaky test.
 */
static void
fo_child_send(int n)
{
	int i;

	for (i = 0; i < n; i++) {
		int pfd[2];
		int rc, tries = 0;

		if (pipe(pfd) != 0)
			xtc_exit_self(91);
		while ((rc = xtc_xproc_parent_send_fd(FD_MARK, FD_MARK_N,
		    pfd[0])) == XTC_E_AGAIN && ++tries < 10000)
			(void)xtc_proc_sleep(1000LL * 1000);
		if (rc != XTC_OK) {
			(void)xtc_fs_close(pfd[0]);
			(void)xtc_fs_close(pfd[1]);
			/* Report WHICH code, so a failure here names the
			 * contract that was broken rather than just "92". */
			/* 100 - rc names WHICH code failed, so a regression
			 * here says which contract broke, not just "92". */
			xtc_exit_self(100 - rc);
		}
		(void)xtc_fs_close(pfd[0]);
		(void)xtc_fs_close(pfd[1]);
	}
	xtc_exit_self(0);
}

static void
fo_child_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	int want = 1;

	(void)arg;
	/* The parent's go carries how many to send; FD_OWN_UNREAD never
	 * sends a go, so the recv times out and we send one anyway -- the
	 * point of that case is a message the parent never takes. */
	if (xtc_recv(&m, &n, 2000LL * 1000 * 1000) == XTC_OK && m) {
		if (n == sizeof want)
			memcpy(&want, m, sizeof want);
		xtc_free(m);
	}
	fo_child_send(want);
}

struct fo_ctx {
	xtc_loop_t *loop;
	enum fd_own_mode mode;
	int rc;
	int msgs;          /* messages the parent took */
	int fd_after_take; /* FD_OWN_PLAIN: the fd was NOT left live */
	int child_code;    /* the child's exit reason, or -1 if unseen */
};

static void
fo_parent_fiber(void *a)
{
	struct fo_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int want = c->mode == FD_OWN_MANY ? FD_MANY_N : 1;

	c->fd_after_take = 1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "fo", "fo_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &want, sizeof want);
	if (c->mode == FD_OWN_UNREAD) {
		/* Ask for the message, then NEVER receive: the child's
		 * descriptor reaches the mailbox of a proc that exits with it
		 * still queued, so the mailbox drain is what must close it.
		 * The sleep is for the child to send and the relay to
		 * deliver; without it the child would be killed by the
		 * destroy below before it ever sent, and this case would
		 * prove nothing (it did, until a mutant that leaks here
		 * passed it). */
		(void)xtc_proc_sleep(500LL * 1000 * 1000);
		xtc_xproc_destroy(child);
		return;
	}
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (c->mode == FD_OWN_PLAIN) {
			/* The receive that CANNOT be told about a descriptor.
			 * The library must close it; nothing here can. */
			if (xtc_recv(&m, &n, 10000LL * 1000 * 1000) != XTC_OK)
				break;
		} else {
			xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
			if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
			    10000LL * 1000 * 1000) != XTC_OK)
				break;
			if (mi.fd >= 0)
				(void)xtc_fs_close(mi.fd);   /* ours */
		}
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->child_code = di.reason;
			if (m) xtc_free(m);
			break;
		}
		if (n == FD_MARK_N && memcmp(m, FD_MARK, FD_MARK_N) == 0)
			c->msgs++;
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
fo_run(enum fd_own_mode mode, int want_msgs)
{
	xtc_loop_t *loop = NULL;
	struct fo_ctx c;
	int before, after;

	munit_assert_int(xtc_xproc_register_entry("fo_root", fo_child_root),
	    ==, XTC_OK);
	memset(&c, 0, sizeof c);
	c.mode = mode;
	c.child_code = -1;
	/* Count across the WHOLE round trip, loop included: a message the
	 * parent never read is freed with its mailbox, which happens during
	 * teardown, so a count taken before xtc_loop_destroy would not see
	 * that leak at all (measured: it does not). */
	before = fd_count();
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fo_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	after = fd_count();

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "fd count %d -> %d after %d message(s), "
	    "child exit %d", before, after, c.msgs, c.child_code);
	if (want_msgs >= 0)
		munit_assert_int(c.msgs, ==, want_msgs);
	/* THE property: every descriptor the exchange produced is gone.  A
	 * library that forgot to close one of N shows up as after == before
	 * + N, which is why the volume case sends 1000. */
	munit_assert_int(after, ==, before);
	return MUNIT_OK;
}

static MunitResult
test_xproc_send_fd_plain_recv(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	/* The message arrives (1), and its descriptor does not survive. */
	return fo_run(FD_OWN_PLAIN, 1);
}

static MunitResult
test_xproc_send_fd_unread(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return fo_run(FD_OWN_UNREAD, -1);   /* took none, by design */
}

static MunitResult
test_xproc_send_fd_many(const MunitParameter p[], void *d)
{
	(void)p; (void)d;
	return fo_run(FD_OWN_MANY, FD_MANY_N);
}

/* -- the ordering contract, with descriptors.  2.4 promises every
 * message the child sent arrives BEFORE its DOWN; an fd message must not
 * be the exception (a parent that stops at the DOWN would lose the
 * descriptor it was waiting for).  The child sends FD_ORDER_N fd messages
 * and exits at once, the shape that broke plain messages on FreeBSD
 * before the shadow learned to drain. */
#define FD_ORDER_N  8

static void
fq_child_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	fo_child_send(FD_ORDER_N);
}

struct fq_ctx {
	xtc_loop_t *loop;
	int rc;
	int fds_before_down;
	int down_seen;
	int fd_on_down;      /* the DOWN itself must carry no descriptor */
};

static void
fq_parent_fiber(void *a)
{
	struct fq_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	uint64_t ref = 0;
	int go = 1, n_fds = 0;

	c->rc = xtc_xproc_spawn_entry(c->loop, "fq", "fq_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    10000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK &&
		    (mi.flags & XTC_MSG_SYS) != 0) {
			c->down_seen = 1;
			c->fd_on_down = mi.fd;
			c->fds_before_down = n_fds;
			if (m) xtc_free(m);
			break;
		}
		if (mi.fd >= 0) {
			n_fds++;
			(void)xtc_fs_close(mi.fd);
		}
		if (m) xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_send_fd_order(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fq_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fq_root", fq_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fq_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.down_seen, ==, 1);
	/* Every fd message was seen before the DOWN, not one lost to the
	 * child's immediate exit. */
	munit_assert_int(c.fds_before_down, ==, FD_ORDER_N);
	/* And a DOWN carries no descriptor: a receiver must be able to tell
	 * "no fd" from "fd 0". */
	munit_assert_int(c.fd_on_down, ==, -1);
	return MUNIT_OK;
}

/* -- the new calls' argument edges. */
struct fe_ctx {
	xtc_loop_t *loop;
	int rc;
	int neg_fd;             /* XTC_E_INVAL */
	int oversize;           /* XTC_E_RANGE, as the plain call */
	int parent_off_child;   /* XTC_E_STATE in the parent */
	int neg_fd_parent;      /* XTC_E_INVAL before the STATE check */
};

static void
fe_fiber(void *a)
{
	struct fe_ctx *e = a;
	xtc_xproc_t *child = NULL;
	char one = 'x';
	int pfd[2];

	/* The parent is no xtc_xproc child: parent_send_fd must say so --
	 * but a bad fd is caught first, so the two are distinguishable. */
	if (pipe(pfd) != 0) {
		e->rc = XTC_E_IO;
		return;
	}
	e->parent_off_child = xtc_xproc_parent_send_fd(&one, 1, pfd[0]);
	e->neg_fd_parent = xtc_xproc_parent_send_fd(&one, 1, -1);

	e->rc = xtc_xproc_spawn_entry(e->loop, "fe", "edge_root", NULL, 0,
	    &child);
	if (e->rc != XTC_OK) {
		(void)xtc_fs_close(pfd[0]);
		(void)xtc_fs_close(pfd[1]);
		return;
	}
	e->neg_fd = xtc_xproc_send_fd(child, &one, 1, -1);
	e->oversize = xtc_xproc_send_fd(child, &one,
	    (size_t)XTC_XPROC_MSG_MAX + 1, pfd[0]);
	(void)xtc_fs_close(pfd[0]);
	(void)xtc_fs_close(pfd[1]);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_send_fd_edges(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fe_ctx e;
	(void)p; (void)d;

	memset(&e, 0, sizeof e);
	munit_assert_int(xtc_xproc_register_entry("edge_root",
	    edge_noop_root), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	e.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fe_fiber, &e, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (e.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(e.rc, ==, XTC_OK);
	munit_assert_int(e.neg_fd, ==, XTC_E_INVAL);
	munit_assert_int(e.oversize, ==, XTC_E_RANGE);
	munit_assert_int(e.parent_off_child, ==, XTC_E_STATE);
	munit_assert_int(e.neg_fd_parent, ==, XTC_E_INVAL);
	/* A NULL handle, as the plain call. */
	munit_assert_int(xtc_xproc_send_fd(NULL, "x", 1, 1), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* The contract's edges: the size cap, a child-only call made in the
 * parent, and recv_from's ordering requirement against monitor. */
static void
edge_noop_root(void *arg)
{
	(void)arg;
	xtc_exit_self(0);
}

struct edge_ctx {
	xtc_loop_t *loop;
	int rc;
	int parent_send_off_child;   /* XTC_E_STATE in the parent */
	int oversize;                /* XTC_E_RANGE above the cap */
	int after_monitor;           /* XTC_E_STATE once the shadow runs */
	int twice;                   /* XTC_E_STATE on a second call */
};

static void
edge_fiber(void *a)
{
	struct edge_ctx *e = a;
	xtc_xproc_t *child = NULL;
	char one = 'x';
	uint64_t ref = 0;
	void *m = NULL;
	size_t n = 0;

	/* The parent is not an xtc_xproc child, so it cannot parent_send. */
	e->parent_send_off_child = xtc_xproc_parent_send(&one, 1);

	e->rc = xtc_xproc_spawn_entry(e->loop, "edge", "edge_root", NULL, 0,
	    &child);
	if (e->rc != XTC_OK)
		return;
	/* A payload past the cap is refused at the sender, not truncated or
	 * allocated: the receiver must not be made to hold it. */
	e->oversize = xtc_xproc_send(child, &one, (size_t)XTC_XPROC_MSG_MAX + 1);
	e->twice = xtc_xproc_recv_from(child, XTC_PID_NONE, NULL);   /* first:
	                                     * expected to SUCCEED */
	if (e->twice == XTC_OK)
		e->twice = xtc_xproc_recv_from(child, XTC_PID_NONE, NULL);
	(void)xtc_xproc_monitor(child, &ref);
	e->after_monitor = xtc_xproc_recv_from(child, XTC_PID_NONE, NULL);
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_parent_send_edges(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct edge_ctx e;
	(void)p; (void)d;

	memset(&e, 0, sizeof e);
	munit_assert_int(xtc_xproc_register_entry("edge_root", edge_noop_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	e.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, edge_fiber, &e, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (e.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(e.rc, ==, XTC_OK);
	munit_assert_int(e.parent_send_off_child, ==, XTC_E_STATE);
	munit_assert_int(e.oversize, ==, XTC_E_RANGE);
	munit_assert_int(e.twice, ==, XTC_E_STATE);
	munit_assert_int(e.after_monitor, ==, XTC_E_STATE);
	/* A NULL handle is caught before anything else. */
	munit_assert_int(xtc_xproc_recv_from(NULL, XTC_PID_NONE, NULL), ==,
	    XTC_E_INVAL);
	return MUNIT_OK;
}

/* ---- 21.5(b): an xtc_xproc child as a SUPERVISED child -----------------
 *
 * xtc_xproc_child_body is an ordinary proc body, so an ordinary child
 * spec supervises the child PROCESS: the supervisor's policy, intensity
 * and restart backoff all apply with no new spec kind.  Two cases, the
 * two the supervisor must tell apart.
 *
 * 1. A child process that CRASHES.  Each incarnation sends the parent its
 *    serial number and then dies by a signal, so the test can both count
 *    the incarnations and time them.  With a PERMANENT spec, delay 40 ms
 *    doubling to 80 ms and a budget of 2, the supervisor restarts it
 *    twice -- the second time no sooner than 40 ms after the first and
 *    the third no sooner than 80 ms after the second -- and then gives
 *    up, which ends the supervisor.  That is the backoff of 2.4 applying
 *    unchanged to a process, which is the whole point of this shape.
 *    With notify_down set, the receiver also gets each incarnation's
 *    DOWN, after its frames and from their pid (davros report 56): a
 *    proc holding a child's results can tell when it has the last of
 *    them, and which incarnation sent each.  With notify_up set, it gets
 *    each incarnation's start first, naming that pid (davros report 59),
 *    and with notify_end its end notice before the DOWN (davros report
 *    63), so the order is start, frames, end, DOWN, start, and so on.
 *
 * 2. A child process that exits NORMALLY.  With a TRANSIENT spec a clean
 *    exit must be left alone: exactly one incarnation, no restart.  This
 *    is the case the body's exit-as-the-child-did rule exists for -- if
 *    the body exited with its own code instead, a clean child would look
 *    like a failure and be restarted forever.
 */
#define SUPK_MS  (1000LL * 1000)

/* The supervised child process.  It reports its own incarnation to the
 * parent in SUPK_FRAMES numbered messages, so the parent counts processes
 * rather than guessing from timings, then meets its fate: mode 0
 * crashes, mode 1 exits cleanly. */
#define SUPK_FRAMES  3

static void
supk_child_root(void *arg)
{
	int mode = 0;
	int tag;

	if (arg != NULL)
		memcpy(&mode, arg, sizeof mode);
	for (tag = 1; tag <= SUPK_FRAMES; tag++)
		(void)xtc_xproc_parent_send(&tag, sizeof tag);
	if (mode == 0) {
		signal(SIGSEGV, SIG_DFL);
		(void)raise(SIGSEGV);      /* a real process crash */
	}
	xtc_exit_self(0);
}

/* Counts the incarnations by the messages they send, and when each
 * arrived, so the backoff between them is measurable.  It ends on its own
 * deadline rather than waiting forever, so the loop can go idle however
 * the run turns out (a supervisor that gives up, or one that correctly
 * never restarts). */
struct supk_ctx {
	xtc_loop_t *loop;
	int      n;
	int64_t  at[4];
	int64_t  run_ns;    /* how long to keep counting */
	/* Each incarnation's fate, for the diagnosis a bare count cannot
	 * give: a child whose own send failed exits 90, which looks the
	 * same in the count as a child that never ran. */
	int      n_down;
	int      dk[6];
	int      dr[6];
	/* What the receiver saw per incarnation: its frames, and the DOWNs
	 * from the pid they came from.  `misorder` counts a frame after its
	 * incarnation's DOWN, a DOWN from any other pid, and an incarnation
	 * whose pid repeats the previous one's. */
	xtc_pid_t from[4];
	int      frames[4];
	int      downs[4];
	int      down_kind[4];
	int      misorder;
	/* With notify_up: each incarnation's start message, the pid it
	 * named, and whether a start must precede every incarnation.  A
	 * start that comes before the previous incarnation's DOWN, or a
	 * first frame from a pid no start named, is a misorder. */
	int      want_up;
	int      n_up;
	xtc_pid_t up_from[4];
	/* With notify_end: each incarnation's end notice, which must come
	 * from its pid after all its frames and before its DOWN. */
	int      want_end;
	int      ends[4];
};

static void
supk_on_down(xtc_supervisor_t *sup, const xtc_child_spec_t *spec,
    const xtc_down_info_t *info, void *user)
{
	struct supk_ctx *c = user;
	(void)sup; (void)spec;
	if (c->n_down < 6) {
		c->dk[c->n_down] = (int)info->kind;
		c->dr[c->n_down] = info->reason;
	}
	c->n_down++;
}

static void
supk_counter(void *a)
{
	struct supk_ctx *c = a;
	int64_t deadline = xtc_clock_mono() + c->run_ns;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		int64_t now = xtc_clock_mono();
		if (now >= deadline)
			return;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		xtc_pid_t up = XTC_PID_NONE;
		int i, tag = 0;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    deadline - now) != XTC_OK)
			continue;
		i = c->n - 1;
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_xproc_up_info(m, n, &up) == XTC_OK) {
			if (c->n_up != c->n ||
			    (c->n > 0 && (i >= 4 || c->downs[i] != 1)))
				c->misorder++;
			if (c->n_up < 4)
				c->up_from[c->n_up] = up;
			c->n_up++;
		} else if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_xproc_end_info(m, n, &up) == XTC_OK) {
			if (i < 0 || i >= 4 || !xtc_pid_eq(up, c->from[i]) ||
			    c->frames[i] != SUPK_FRAMES || c->downs[i] != 0)
				c->misorder++;
			else
				c->ends[i]++;
		} else if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			if (i < 0 || i >= 4 ||
			    !xtc_pid_eq(mi.from, c->from[i]) ||
			    (c->want_end && c->ends[i] != 1))
				c->misorder++;
			else if (c->downs[i]++ == 0)
				c->down_kind[i] = (int)di.kind;
		} else if (n == sizeof(int)) {
			memcpy(&tag, m, sizeof tag);
			if (tag == 1) {
				if (c->n < 4) {
					c->at[c->n] = xtc_clock_mono();
					c->from[c->n] = mi.from;
					if (c->n > 0 && xtc_pid_eq(mi.from,
					    c->from[c->n - 1]))
						c->misorder++;
					if (c->want_up &&
					    (c->n_up != c->n + 1 ||
					    !xtc_pid_eq(mi.from,
					    c->up_from[c->n])))
						c->misorder++;
				}
				c->n++;
				i++;
			}
			if (i >= 0 && i < 4) {
				if (c->downs[i] > 0 ||
				    !xtc_pid_eq(mi.from, c->from[i]))
					c->misorder++;
				c->frames[i]++;
			}
		}
		xtc_free(m);
	}
}

static MunitResult
test_xproc_supervised_backoff(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	struct supk_ctx c;
	xtc_pid_t counter = XTC_PID_NONE;
	int mode = 0;                  /* crash */
	int i, nrs;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	c.run_ns = 2000 * SUPK_MS;   /* 0 + 40 + 80 ms of backoff, with room */
	munit_assert_int(xtc_xproc_register_entry("supk_root", supk_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	/* The counter outlives the restarts, which is what recv_to requires:
	 * each incarnation re-arms the relay to the same proc. */
	munit_assert_int(xtc_proc_spawn(loop, supk_counter, &c, NULL,
	    &counter), ==, XTC_OK);

	xs.entry = "supk_root";
	xs.name = "supk";
	xs.arg = &mode;
	xs.arg_len = sizeof mode;
	xs.recv_to = counter;
	xs.notify_down = 1;
	xs.notify_up = 1;
	xs.notify_end = 1;
	c.want_up = 1;
	c.want_end = 1;

	opts.max_restarts = 2;
	opts.on_child_down = supk_on_down;
	opts.on_child_down_user = &c;
	k.name = "supk";
	k.fn = xtc_xproc_child_body;
	k.arg = &xs;
	k.policy = XTC_RESTART_PERMANENT;
	k.restart_delay_ns = 40 * SUPK_MS;
	k.restart_delay_max_ns = 80 * SUPK_MS;
	munit_assert_int(xtc_sup_start(loop, &opts, &k, 1, &sup), ==, XTC_OK);
	/* The supervisor gives up on the third death, which ends it and (with
	 * the counter killed below) the loop. */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	for (i = 0; i < c.n_down && i < 6; i++)
		munit_logf(MUNIT_LOG_INFO, "down[%d]: kind=%d reason=%d", i,
		    c.dk[i], c.dr[i]);
	nrs = xtc_sup_n_restarts(sup);
	munit_logf(MUNIT_LOG_INFO, "incarnations=%d restarts=%d downs=%d", c.n,
	    nrs, c.n_down);
	/* The supervisor has exited (it gave up); the join frees it. */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	if (c.n == 0) {
		xtc_loop_destroy(loop);
		return MUNIT_SKIP;   /* no process spawn on this build */
	}
	/* Three processes ran: the first start and two restarts. */
	munit_assert_int(c.n, ==, 3);
	munit_assert_int(nrs, ==, 2);
	/* THE property: the backoff applied, and doubled, between PROCESSES.
	 * Measured between the incarnations' own reports, so it is the real
	 * gap between one child dying and the next one running. */
	munit_assert_int64(c.at[1] - c.at[0], >=, 40 * SUPK_MS);
	munit_assert_int64(c.at[2] - c.at[1], >=, 80 * SUPK_MS);
	/* notify_up, notify_end and notify_down: each incarnation's start
	 * naming its pid, then every frame of it, then its end notice, then
	 * exactly one DOWN from the same pid, carrying the crash; each
	 * incarnation from a new pid. */
	munit_logf(MUNIT_LOG_INFO, "receiver: starts %d, frames %d %d %d, "
	    "downs %d %d %d, misordered %d", c.n_up, c.frames[0],
	    c.frames[1], c.frames[2], c.downs[0], c.downs[1], c.downs[2],
	    c.misorder);
	munit_assert_int(c.misorder, ==, 0);
	munit_assert_int(c.n_up, ==, 3);
	for (i = 0; i < 3; i++) {
		munit_assert_int(c.frames[i], ==, SUPK_FRAMES);
		munit_assert_int(c.ends[i], ==, 1);
		munit_assert_int(c.downs[i], ==, 1);
		munit_assert_int(c.down_kind[i], ==, XTC_DOWN_KIND_SIGNAL);
	}
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* Gives a wrongly-restarting supervisor time to prove it, then stops it
 * so the loop can end.  A supervisor that respects the TRANSIENT policy
 * has been idle the whole time. */
static void
supk_stopper(void *a)
{
	xtc_supervisor_t *sup = a;
	(void)xtc_proc_sleep(700LL * 1000 * 1000);
	(void)xtc_sup_stop(sup);
}

static MunitResult
test_xproc_supervised_clean_exit(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	struct supk_ctx c;
	xtc_pid_t counter = XTC_PID_NONE;
	int mode = 1;                  /* exit cleanly */
	int nrs;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	/* Long enough that a supervisor restarting a cleanly-exited child
	 * would be caught doing it several times over. */
	c.run_ns = 600 * SUPK_MS;
	munit_assert_int(xtc_xproc_register_entry("supk_root", supk_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, supk_counter, &c, NULL,
	    &counter), ==, XTC_OK);

	xs.entry = "supk_root";
	xs.name = "supk_clean";
	xs.arg = &mode;
	xs.arg_len = sizeof mode;
	xs.recv_to = counter;

	opts.max_restarts = 3;
	k.name = "supk_clean";
	k.fn = xtc_xproc_child_body;
	k.arg = &xs;
	k.policy = XTC_RESTART_TRANSIENT;   /* a clean exit is final */
	munit_assert_int(xtc_sup_start(loop, &opts, &k, 1, &sup), ==, XTC_OK);
	/* The counter runs for its window, which gives a wrongly-restarting
	 * supervisor time to prove it; the stopper then ends the supervisor
	 * (which a TRANSIENT spec leaves alive, waiting) so the loop ends. */
	munit_assert_int(xtc_proc_spawn(loop, supk_stopper, sup, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);

	nrs = xtc_sup_n_restarts(sup);
	munit_logf(MUNIT_LOG_INFO, "clean-exit incarnations=%d restarts=%d",
	    c.n, nrs);
	/* The stopper ended the supervisor; the join frees it. */
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	if (c.n == 0) {
		xtc_loop_destroy(loop);
		return MUNIT_SKIP;
	}
	/* THE property: a child PROCESS that exits 0 is done, not restarted.
	 * The body must report the child's own CLEAN kind for a TRANSIENT
	 * spec to make this decision. */
	munit_assert_int(c.n, ==, 1);
	munit_assert_int(nrs, ==, 0);
	/* Without notify_down, notify_up and notify_end the receiver gets
	 * the frames and nothing else. */
	munit_assert_int(c.frames[0], ==, SUPK_FRAMES);
	munit_assert_int(c.downs[0], ==, 0);
	munit_assert_int(c.n_up, ==, 0);
	munit_assert_int(c.ends[0], ==, 0);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * notify_up when the BODY is killed (davros report 59).  A body that ends
 * on its child's DOWN has relayed everything first; a killed one has not,
 * and the next incarnation's start is a library message that no full
 * mailbox holds back.  Here the receiver sleeps with a mailbox cap of 2
 * while the child's frames wait for room, the body is killed, and the
 * supervisor restarts it.  The receiver must still see the first
 * incarnation's start, all its frames and its DOWN before the second
 * incarnation's start, and that start before the second's frames.
 */
#define SUPKO_FRAMES 8
#define SUPKO_EVENTS 48

static void
supko_child_root(void *arg)
{
	int tag;

	(void)arg;
	for (tag = 1; tag <= SUPKO_FRAMES; tag++)
		(void)xtc_xproc_parent_send(&tag, sizeof tag);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, -1) == XTC_OK)
			xtc_free(m);
	}
}

struct supko_ctx {
	xtc_loop_t       *loop;
	xtc_reg_t        *reg;
	xtc_supervisor_t *sup;
	xtc_xproc_sup_t  *xs;
	xtc_pid_t         router;
	int               sup_rc;
	int               n;            /* events the router recorded */
	char              ev[SUPKO_EVENTS];        /* 'U', 'F' or 'D' */
	xtc_pid_t         ev_pid[SUPKO_EVENTS];    /* named or sender */
};

/* The receiver: asleep long enough for the kill and the restart to
 * happen behind it, then records every message in arrival order until
 * the second incarnation's DOWN. */
static void
supko_router(void *a)
{
	struct supko_ctx *c = a;
	int64_t deadline;
	int downs = 0;

	(void)xtc_proc_sleep(600 * SUPK_MS);
	deadline = xtc_clock_mono() + 5000 * SUPK_MS;
	while (downs < 2 && c->n < SUPKO_EVENTS) {
		void *m = NULL;
		size_t n = 0;
		int64_t now = xtc_clock_mono();
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		xtc_pid_t up = XTC_PID_NONE;
		char kind = 0;

		if (now >= deadline)
			return;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    deadline - now) != XTC_OK)
			continue;
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_xproc_up_info(m, n, &up) == XTC_OK) {
			kind = 'U';
			mi.from = up;
		} else if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			kind = 'D';
			downs++;
		} else if (n == sizeof(int)) {
			kind = 'F';
		}
		if (kind != 0) {
			c->ev[c->n] = kind;
			c->ev_pid[c->n] = mi.from;
			c->n++;
		}
		xtc_free(m);
	}
}

static void
supko_driver(void *a)
{
	struct supko_ctx *c = a;
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t body = XTC_PID_NONE, next = XTC_PID_NONE;

	spec.name = "supko";
	spec.fn = xtc_xproc_child_body;
	spec.arg = c->xs;
	spec.policy = XTC_RESTART_TRANSIENT;
	spec.reg_name = "supko";
	so.registry = c->reg;
	so.max_restarts = 1;
	c->sup_rc = xtc_sup_start(c->loop, &so, &spec, 1, &c->sup);
	if (c->sup_rc != XTC_OK)
		return;
	if (xtc_reg_whereis_wait(c->reg, "supko", XTC_PID_NONE,
	    5000 * SUPK_MS, &body) != XTC_OK)
		return;
	/* The child has sent its frames; two fill the receiver's mailbox
	 * and the shadow waits for room with the rest. */
	(void)xtc_proc_sleep(200 * SUPK_MS);
	(void)xtc_exit_pid(body, 1);
	(void)xtc_reg_whereis_wait(c->reg, "supko", body, 5000 * SUPK_MS,
	    &next);
	(void)xtc_proc_sleep(1000 * SUPK_MS);
	(void)xtc_sup_stop(c->sup);
}

static MunitResult
test_xproc_supervised_kill_order(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	xtc_proc_opts_t ro = XTC_PROC_OPTS_INIT;
	struct supko_ctx c;
	int i, inc = -1, frames = 0, misorder = 0, ups = 0, downs = 0;
	xtc_pid_t cur = XTC_PID_NONE;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("supko_root",
	    supko_child_root), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&c.reg), ==, XTC_OK);
	c.loop = loop;
	c.xs = &xs;
	ro.mailbox_cap = 2;
	munit_assert_int(xtc_proc_spawn(loop, supko_router, &c, &ro,
	    &c.router), ==, XTC_OK);
	xs.entry = "supko_root";
	xs.recv_to = c.router;
	xs.notify_down = 1;
	xs.notify_up = 1;
	munit_assert_int(xtc_proc_spawn(loop, supko_driver, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (c.sup != NULL)
		(void)xtc_sup_join(c.sup, 1000 * SUPK_MS);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(c.reg);
	if (c.sup_rc == XTC_E_NOSYS)
		return MUNIT_SKIP;   /* no process spawn on this build */
	munit_assert_int(c.sup_rc, ==, XTC_OK);

	/* Walk the record: a start opens an incarnation, and must follow
	 * the previous one's DOWN; every frame and the DOWN come from the
	 * pid the start named. */
	for (i = 0; i < c.n; i++) {
		switch (c.ev[i]) {
		case 'U':
			if (inc >= 0 && (frames != SUPKO_FRAMES || downs !=
			    inc + 1))
				misorder++;
			inc++;
			ups++;
			frames = 0;
			cur = c.ev_pid[i];
			break;
		case 'F':
			if (inc < 0 || downs != inc ||
			    !xtc_pid_eq(c.ev_pid[i], cur))
				misorder++;
			frames++;
			break;
		default:
			if (inc < 0 || !xtc_pid_eq(c.ev_pid[i], cur))
				misorder++;
			downs++;
			break;
		}
	}
	{
		char seq[SUPKO_EVENTS + 1];
		for (i = 0; i < c.n; i++)
			seq[i] = c.ev[i];
		seq[c.n] = '\0';
		munit_logf(MUNIT_LOG_INFO, "kill order: %s (%d starts, %d "
		    "downs, %d misordered)", seq, ups, downs, misorder);
	}
	munit_assert_int(misorder, ==, 0);
	munit_assert_int(ups, ==, 2);
	munit_assert_int(downs, ==, 2);
	return MUNIT_OK;
}

/*
 * A crashing child tells the parent at once (davros report 63).  The
 * kernel holds a dumping process's descriptors open until its core is
 * written, so without help the channel's end, the exit and the DOWN all
 * wait for the core.  A child with xtc_crash_handler_install's handler
 * closes its side of the channel when the signal arrives, so the shadow
 * sees the end and sends the receiver that asked (xtc_xproc_notify_end)
 * its end notice, and the DOWN follows when the child is reaped.
 *
 * The core write is stood in for by a crash handler that cannot finish:
 * the child points its stderr at a pipe nobody reads and fills it, so
 * the handler's banner blocks after the channel is closed and the
 * process stays alive, dying, for as long as the test likes.  The parent must
 * get the end notice while the child is stuck there, then nothing more
 * until the test kills the child, then the DOWN.  The same run with a
 * real core is crash_end_core below.
 */
#define CE_FRAMES 3

/* Make stderr a full pipe, so the crash handler's first write blocks,
 * then crash: by abort(), or with an arg by XTC_PANIC with no handler,
 * which ends the channel itself.  A child that cannot set that up sends
 * no frames, and the case fails on the count. */
static void
ce_stall_root(void *arg)
{
	static char junk[4096];
	int tag, pv[2];

	if (arg == NULL)
		(void)xtc_crash_handler_install();
	if (pipe(pv) != 0 || fcntl(pv[1], F_SETFL, O_NONBLOCK) != 0)
		abort();
	while (write(pv[1], junk, sizeof junk) > 0)
		continue;
	if (fcntl(pv[1], F_SETFL, 0) != 0 || dup2(pv[1], 2) < 0)
		abort();
	for (tag = 1; tag <= CE_FRAMES; tag++)
		(void)xtc_xproc_parent_send(&tag, sizeof tag);
	(void)xtc_proc_sleep(50 * 1000 * 1000);
	if (arg != NULL)
		XTC_PANIC("ce_stall_root");
	abort();
}

/* Fill `mb` MiB, so the core has something to write, then crash. */
static void
ce_core_root(void *arg)
{
	size_t mb = 0, i;
	char *p = NULL;
	int tag;

	if (arg != NULL)
		memcpy(&mb, arg, sizeof mb);
	(void)xtc_crash_handler_install();
	if (mb > 0 && (p = xtc_malloc(mb << 20)) != NULL)
		for (i = 0; i < (mb << 20); i += 4096)
			p[i] = (char)i;
	for (tag = 1; tag <= CE_FRAMES; tag++)
		(void)xtc_xproc_parent_send(&tag, sizeof tag);
	(void)xtc_proc_sleep(50 * 1000 * 1000);
	abort();
}

struct ce_ctx {
	const char *entry;
	const void *arg;
	size_t      arg_len;
	int         stall;       /* the child's handler blocks: kill it */
	int64_t     run_ns;      /* how long to wait for the DOWN */
	int         rc;
	int         frames;
	int         frames_after_end;
	int         ends;
	int         downs;
	int         end_from_shadow;
	int         alive_at_end;   /* the child had not exited at the end */
	int         quiet_after_end; /* nothing for 300 ms after it */
	int         down_kind;
	int         down_signal;
	int64_t     t_last_frame;
	int64_t     t_end;
	int64_t     t_down;
};

static void
ce_parent(void *a)
{
	struct ce_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	int64_t deadline;
	siginfo_t si;

	c->rc = xtc_xproc_spawn_entry(xtc_proc_loop(), "ce", c->entry,
	    c->arg, c->arg_len, &child);
	if (c->rc != XTC_OK)
		return;
	if ((c->rc = xtc_xproc_notify_end(child)) != XTC_OK ||
	    (c->rc = xtc_xproc_recv_from(child, XTC_PID_NONE, &from)) !=
	    XTC_OK ||
	    (c->rc = xtc_xproc_monitor(child, NULL)) != XTC_OK) {
		xtc_xproc_destroy(child);
		return;
	}
	/* Asked too late: the shadow has its receiver already. */
	if (xtc_xproc_notify_end(child) != XTC_E_STATE)
		c->rc = XTC_E_INTERNAL;
	deadline = xtc_clock_mono() + c->run_ns;
	while (c->downs == 0) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;
		xtc_pid_t ef = XTC_PID_NONE;
		int64_t now = xtc_clock_mono();
		int64_t wait = deadline - now;

		/* After the notice from a stuck child, nothing may come until
		 * the child is killed. */
		if (c->stall && c->ends == 1 && wait > 300 * SUPK_MS)
			wait = 300 * SUPK_MS;
		if (wait <= 0)
			break;
		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, wait) !=
		    XTC_OK) {
			if (c->stall && c->ends == 1 && !c->quiet_after_end) {
				c->quiet_after_end = 1;
				(void)kill((pid_t)xtc_xproc_os_pid(child),
				    SIGKILL);
				continue;
			}
			break;
		}
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_xproc_end_info(m, n, &ef) == XTC_OK) {
			c->ends++;
			c->t_end = xtc_clock_mono();
			c->end_from_shadow = xtc_pid_eq(ef, from) &&
			    xtc_pid_eq(mi.from, from);
			/* Not yet exited: waitid without reaping it. */
			memset(&si, 0, sizeof si);
			c->alive_at_end = waitid(P_PID,
			    (id_t)xtc_xproc_os_pid(child), &si,
			    WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == 0;
		} else if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			c->downs++;
			c->t_down = xtc_clock_mono();
			c->down_kind = (int)di.kind;
			c->down_signal = di.signal;
		} else if (n == sizeof(int)) {
			c->frames++;
			c->t_last_frame = xtc_clock_mono();
			if (c->ends > 0)
				c->frames_after_end++;
		}
		xtc_free(m);
	}
	/* A child still stuck has to go: the destroy only signals it. */
	if (c->downs == 0)
		(void)kill((pid_t)xtc_xproc_os_pid(child), SIGKILL);
	xtc_xproc_destroy(child);
}

static void
ce_run(struct ce_ctx *c)
{
	xtc_loop_t *loop = NULL;

	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, ce_parent, c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_logf(MUNIT_LOG_INFO, "crash end: rc %d, frames %d, ends %d, "
	    "downs %d (kind %d signal %d), alive at the end %d; end at last "
	    "frame +%.3f s, DOWN at end +%.3f s", c->rc, c->frames, c->ends,
	    c->downs, c->down_kind, c->down_signal, c->alive_at_end,
	    (double)(c->t_end - c->t_last_frame) / 1e9,
	    (double)(c->t_down - c->t_end) / 1e9);
}

static MunitResult
test_xproc_crash_end_stalled(const MunitParameter p[], void *d)
{
	struct ce_ctx c;
	int panic;
	(void)p; (void)d;

	/* An abort under the handler, then an XTC_PANIC without it. */
	for (panic = 0; panic < 2; panic++) {
		memset(&c, 0, sizeof c);
		c.entry = "ce_stall_root";
		c.arg = panic ? &panic : NULL;
		c.arg_len = panic ? sizeof panic : 0;
		c.stall = 1;
		c.run_ns = 5000 * SUPK_MS;
		ce_run(&c);
		if (c.rc == XTC_E_NOSYS)
			return MUNIT_SKIP;
		munit_assert_int(c.rc, ==, XTC_OK);
		/* Every frame, then one notice from the frames' pid while
		 * the child is still alive and stuck in its dump, then
		 * nothing until it is killed, then the DOWN with the kill's
		 * signal. */
		munit_assert_int(c.frames, ==, CE_FRAMES);
		munit_assert_int(c.frames_after_end, ==, 0);
		munit_assert_int(c.ends, ==, 1);
		munit_assert_int(c.end_from_shadow, ==, 1);
		munit_assert_int(c.alive_at_end, ==, 1);
		munit_assert_int(c.quiet_after_end, ==, 1);
		munit_assert_int(c.downs, ==, 1);
		munit_assert_int(c.down_kind, ==, XTC_DOWN_KIND_SIGNAL);
		munit_assert_int(c.down_signal, ==, SIGKILL);
		munit_assert_int64(c.t_down - c.t_end, >=, 300 * SUPK_MS);
	}
	return MUNIT_OK;
}

/*
 * The same with a real core: a child that fills XTC_TEST_XPROC_CORE_MB
 * MiB and aborts under the core limit the test inherits.  It is a
 * measurement more than a check, so it runs only when that is set: a
 * test cannot see how long the host's core_pattern handler takes.  The
 * check is the order, every frame, the notice, then the DOWN with
 * SIGABRT; the log line has the times.
 */
static MunitResult
test_xproc_crash_end_core(const MunitParameter p[], void *d)
{
	struct ce_ctx c;
	char *env = getenv("XTC_TEST_XPROC_CORE_MB");
	size_t mb;
	(void)p; (void)d;

	if (env == NULL || *env == '\0')
		return MUNIT_SKIP;    /* a measurement: XTC_TEST_XPROC_CORE_MB */
	mb = (size_t)strtoul(env, NULL, 10);
	memset(&c, 0, sizeof c);
	c.entry = "ce_core_root";
	c.arg = &mb;
	c.arg_len = sizeof mb;
	c.run_ns = 600000 * SUPK_MS;
	ce_run(&c);
	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	/* The measurement, shown with --show-stderr. */
	fprintf(stderr, "crash_end_core %zu MiB: end notice at last frame "
	    "+%.3f s, DOWN at end notice +%.3f s\n", mb,
	    (double)(c.t_end - c.t_last_frame) / 1e9,
	    (double)(c.t_down - c.t_end) / 1e9);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.frames, ==, CE_FRAMES);
	munit_assert_int(c.frames_after_end, ==, 0);
	munit_assert_int(c.ends, ==, 1);
	munit_assert_int(c.downs, ==, 1);
	munit_assert_int(c.down_kind, ==, XTC_DOWN_KIND_SIGNAL);
	munit_assert_int(c.down_signal, ==, SIGABRT);
	return MUNIT_OK;
}

/*
 * A fork() of an xproc child inherits its channel, and shutdown() acts
 * on the socket, not on the descriptor, so a crash in the forked process
 * must not end the channel of the healthy child that forked it.  The
 * child installs the crash handler, sends a frame, and forks a process
 * that aborts under that handler; once it has reaped it, the child sends
 * a second frame and exits.  The parent must get both frames, then the
 * end notice, then a clean DOWN.  With the handler's process check
 * removed, the abort shuts the shared socket: the second frame is lost
 * and the notice comes after the first.
 */
static void
ce_fork_root(void *arg)
{
	struct rlimit nocore = { 0, 0 };
	int tag = 1, st = 0, nul;
	pid_t pid;

	(void)arg;
	(void)xtc_crash_handler_install();
	(void)xtc_xproc_parent_send(&tag, sizeof tag);
	pid = fork();
	if (pid == 0) {
		/* No core, no dump on the suite's stderr, no hang. */
		(void)setrlimit(RLIMIT_CORE, &nocore);
		if ((nul = open("/dev/null", O_WRONLY)) >= 0)
			(void)dup2(nul, 2);
		(void)alarm(10);
		abort();
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFSIGNALED(st))
		xtc_exit_self(91);
	tag = 2;
	(void)xtc_xproc_parent_send(&tag, sizeof tag);
	xtc_exit_self(0);
}

static MunitResult
test_xproc_crash_end_fork(const MunitParameter p[], void *d)
{
	struct ce_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	c.entry = "ce_fork_root";
	c.run_ns = 5000 * SUPK_MS;
	ce_run(&c);
	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.frames, ==, 2);
	munit_assert_int(c.frames_after_end, ==, 0);
	munit_assert_int(c.ends, ==, 1);
	munit_assert_int(c.downs, ==, 1);
	munit_assert_int(c.down_kind, ==, XTC_DOWN_KIND_CLEAN);
	return MUNIT_OK;
}

/* A bad xtc_xproc_sup_t ends the incarnation with the error rather than
 * wedging the supervisor: the contract xtc_svr_child_main also has. */
static MunitResult
test_xproc_supervised_bad_spec(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_supervisor_t *sup = NULL;
	xtc_sup_opts_t opts = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t k = XTC_CHILD_SPEC_INIT;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;   /* entry == NULL: invalid */
	(void)p; (void)d;

	opts.max_restarts = 0;   /* give up on the first death */
	k.name = "bad";
	k.fn = xtc_xproc_child_body;
	k.arg = &xs;
	k.policy = XTC_RESTART_PERMANENT;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_start(loop, &opts, &k, 1, &sup), ==, XTC_OK);
	/* It must END -- the body exits with XTC_E_INVAL and the supervisor
	 * gives up -- rather than hang, which is what the loop returning
	 * proves. */
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	munit_assert_int(xtc_sup_join(sup, 1LL * 1000 * 1000 * 1000), ==,
	    XTC_OK);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/* ---- report 28: a child must not outlive its dead parent -------------
 *
 * xtc_xproc.h promises a child "exits when the parent closes the
 * channel".  The pump did stop on the close, but nothing then ended the
 * root or the process: a root parked in xtc_recv(-1) -- every
 * request/response child -- kept the loop alive, so the process was
 * reparented to init and ran on (davros report 28: a device child kept
 * the GPU).  Each case forks a "server" that spawns a child and then
 * _exit()s without destroying the handle, which is what a crash or a
 * SIGKILL looks like from the child's side, then checks the child is gone.
 *
 * The child is a GRANDchild of this process (the dead server forked it),
 * so nothing here can reap it; after the server dies init does.
 * kill(pid, 0) is therefore the question available, asked after the
 * server has been reaped so the channel has certainly closed.
 *
 * FAIL BEFORE: the child was alive 4 s later in both shapes.
 */

/* A root parked in xtc_recv(-1): woken by nothing, the common shape. */
static void
orphan_recv_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, -1) == XTC_OK)
			xtc_free(m);
	}
}

/* A root waiting on a plain OS thread that never answers (a device
 * thread inside a driver call).  A link cannot reach a root blocked off
 * the fiber, so the hard bound is what ends this one. */
static void *
orphan_blocked_thread(void *a)
{
	(void)a;
	for (;;)
		(void)pause();
	return NULL;
}

static void
orphan_thread_root(void *arg)
{
	pthread_t t;
	xtc_notify_t *done = NULL;

	(void)arg;
	if (xtc_notify_create(NULL, &done) != XTC_OK)
		return;
	(void)pthread_create(&t, NULL, orphan_blocked_thread, NULL);
	(void)xtc_notify_wait(done, -1);
}

/* A root that TRAPS exits: it must receive the pump's NOCONNECTION EXIT
 * and run its cleanup before the process ends.  It writes a marker file
 * naming what it received -- the only channel left once the parent is
 * gone -- whose path arrives as the spawn arg. */
static void
orphan_trap_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	const char *path = arg;
	FILE *f;

	if (path == NULL || path[0] == '\0')
		return;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	(void)xtc_proc_trap_exit(1);
#endif
	if (xtc_recv(&m, &n, -1) != XTC_OK)
		return;
	if (xtc_down_info(m, n, &di) == XTC_OK &&
	    (f = fopen(path, "w")) != NULL) {
		(void)fprintf(f, "%d %d\n", (int)di.kind, di.reason);
		(void)fclose(f);
	}
	xtc_free(m);
}

/* Traps exits and then IGNORES the EXIT forever: nothing cooperative can
 * end it, so the 2 s bound must. */
static void
orphan_stubborn_root(void *arg)
{
	(void)arg;
#ifdef XTC_HAVE_PROC_TRAP_EXIT
	(void)xtc_proc_trap_exit(1);
#endif
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, -1) == XTC_OK)
			xtc_free(m);   /* the EXIT included: never leave */
	}
}

/* The dying server: spawn the named entry, publish the child's pid down
 * a pipe, then _exit without destroying the handle. */
struct orphan_server {
	xtc_loop_t *loop;
	const char *entry;
	const void *arg;
	size_t      arg_len;
	int         wfd;
};

static void
orphan_server_fiber(void *a)
{
	struct orphan_server *s = a;
	xtc_xproc_t *child = NULL;
	long pid = -1;

	if (xtc_xproc_spawn_entry(s->loop, "orph", s->entry, s->arg,
	    s->arg_len, &child) == XTC_OK)
		pid = xtc_xproc_os_pid(child);
	(void)xtc_proc_sleep(300LL * 1000 * 1000);   /* the child is up */
	if (write(s->wfd, &pid, sizeof pid) != (ssize_t)sizeof pid)
		_exit(3);   /* the reader treats a short write as a skip */
	_exit(0);   /* the parent dies WITHOUT xtc_xproc_destroy */
}

/* Fork a server that spawns `entry`, wait for it to die, and return the
 * child's pid (-1 if the spawn failed, so the caller can SKIP). */
static long
orphan_spawn_via_dying_parent(const char *entry, const void *arg,
    size_t arg_len)
{
	int fds[2];
	long pid = -1;
	pid_t server;
	ssize_t got;

	if (pipe(fds) != 0)
		return -1;
	server = fork();
	if (server == 0) {
		struct orphan_server s;
		xtc_loop_t *loop = NULL;
		(void)close(fds[0]);
		if (xtc_loop_create(&loop) != XTC_OK)
			_exit(2);
		memset(&s, 0, sizeof s);
		s.loop = loop;
		s.entry = entry;
		s.arg = arg;
		s.arg_len = arg_len;
		s.wfd = fds[1];
		(void)xtc_proc_spawn(loop, orphan_server_fiber, &s, NULL, NULL);
		(void)xtc_loop_run(loop);
		_exit(0);
	}
	(void)close(fds[1]);
	if (server < 0) {
		(void)close(fds[0]);
		return -1;
	}
	got = read(fds[0], &pid, sizeof pid);
	(void)close(fds[0]);
	(void)waitpid(server, NULL, 0);   /* the parent is now certainly dead */
	return got == (ssize_t)sizeof pid ? pid : -1;
}

/* Is `pid` still live?  It is a reparented grandchild, so this process
 * can never reap it and kill(pid, 0) is the only question available.
 * Polls up to budget_ns for it to go, and logs how long it actually
 * took, so a budget raised for a slow build still shows the real figure
 * rather than hiding it.
 *
 * The budgets its callers pass are generous on purpose.  What is under
 * test is that the child DIES, not how fast: a sanitizer build runs the
 * whole child runtime instrumented, and measured under ThreadSanitizer
 * the orderly path needs about 1.2 s where a native build takes 50 ms.
 * A tight budget there would fail a working fix. */
static int
orphan_gone_within(long pid, int64_t budget_ns)
{
	int64_t waited = 0;

	while (kill((pid_t)pid, 0) == 0) {
		if (waited >= budget_ns) {
			munit_logf(MUNIT_LOG_INFO,
			    "orphan %ld STILL ALIVE after %lld ms", pid,
			    (long long)(waited / (1000 * 1000)));
			return 0;
		}
		(void)usleep(50 * 1000);
		waited += 50LL * 1000 * 1000;
	}
	munit_logf(MUNIT_LOG_INFO, "orphan %ld gone after ~%lld ms", pid,
	    (long long)(waited / (1000 * 1000)));
	return 1;   /* ESRCH: gone */
}

static MunitResult
test_xproc_orphan_recv(const MunitParameter p[], void *d)
{
	long pid;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("orph_recv",
	    orphan_recv_root), ==, XTC_OK);
	pid = orphan_spawn_via_dying_parent("orph_recv", NULL, 0);
	if (pid <= 0)
		return MUNIT_SKIP;   /* no process spawn on this build */
	/* THE property: a root parked in xtc_recv(-1) does not keep the
	 * child alive once its parent is gone.  The report's bar is 1 s and
	 * a native build clears it in about 50 ms; the budget is 4 s so a
	 * sanitizer build, which needs about 1.2 s, does not fail a working
	 * fix.  The logged figure is the one to read. */
	munit_assert_int(orphan_gone_within(pid, 4000LL * 1000 * 1000), ==, 1);
	return MUNIT_OK;
}

static MunitResult
test_xproc_orphan_blocked_thread(const MunitParameter p[], void *d)
{
	long pid;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("orph_thr",
	    orphan_thread_root), ==, XTC_OK);
	pid = orphan_spawn_via_dying_parent("orph_thr", NULL, 0);
	if (pid <= 0)
		return MUNIT_SKIP;
	/* A root waiting on a thread blocked in pause() cannot be killed by
	 * the link, so this is the hard bound's case: allow the bound (2 s)
	 * plus slack. */
	munit_assert_int(orphan_gone_within(pid, 4000LL * 1000 * 1000), ==, 1);
	return MUNIT_OK;
}

static MunitResult
test_xproc_orphan_trap_cleanup(const MunitParameter p[], void *d)
{
	const char *td = getenv("TMPDIR");
	char path[256];
	char buf[64];
	long pid;
	FILE *f;
	int kind = -1, reason = -1;
	(void)p; (void)d;

	if (td == NULL || td[0] == '\0')
		td = "/tmp";
	(void)snprintf(path, sizeof path, "%s/xtc-xproc-trap-%ld.marker", td,
	    (long)getpid());
	(void)unlink(path);
	munit_assert_int(xtc_xproc_register_entry("orph_trap",
	    orphan_trap_root), ==, XTC_OK);
	pid = orphan_spawn_via_dying_parent("orph_trap", path,
	    strlen(path) + 1);
	if (pid <= 0)
		return MUNIT_SKIP;
	munit_assert_int(orphan_gone_within(pid, 4000LL * 1000 * 1000), ==, 1);
	/* THE property: a root that traps exits RAN ITS CLEANUP, and what it
	 * received names the parent's death and not some other exit. */
	f = fopen(path, "r");
	munit_assert_ptr_not_null(f);
	munit_assert_ptr_not_null(fgets(buf, sizeof buf, f));
	(void)fclose(f);
	(void)unlink(path);
	munit_assert_int(sscanf(buf, "%d %d", &kind, &reason), ==, 2);
	munit_assert_int(kind, ==, XTC_DOWN_KIND_NOCONNECTION);
	munit_assert_int(reason, ==, XTC_DOWN_KIND_NOCONNECTION);
	return MUNIT_OK;
}

static MunitResult
test_xproc_orphan_stubborn_root(const MunitParameter p[], void *d)
{
	long pid;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("orph_stub",
	    orphan_stubborn_root), ==, XTC_OK);
	pid = orphan_spawn_via_dying_parent("orph_stub", NULL, 0);
	if (pid <= 0)
		return MUNIT_SKIP;
	/* THE property: a root that traps exits and never leaves does not
	 * keep the process alive indefinitely -- the bound ends it. */
	munit_assert_int(orphan_gone_within(pid, 4000LL * 1000 * 1000), ==, 1);
	return MUNIT_OK;
}

/* ---- the link's other half: a dying linker takes its child ----
 *
 * xtc_xproc_link promises that the child shuts down when the LINKING
 * fiber dies, not only when the parent process does.  Until 2.8 only the
 * process's death did it: the shadow trapped exits and parked mail-blind
 * in the wait for the child, so the linker's EXIT sat unread and the
 * child kept running.  Link semantics are xtc_link's, so an abnormal exit
 * of the linker (a kill, a nonzero code) ends the child and a normal one
 * does not.  The root here is orphan_recv_root: parked in xtc_recv(-1),
 * it stays alive until something ends it.
 */
struct linkdie_ctx {
	xtc_loop_t *loop;
	int         reason;       /* the linker's exit: 0 normal, else killed */
	xtc_pid_t   linker;
	xtc_xproc_t *child;       /* destroyed by the watcher */
	long        child_pid;
	int         rc;
	int         alive_after;  /* child alive 4 s after the linker went */
	int64_t     gone_ms;
};

static void
linkdie_linker(void *a)
{
	struct linkdie_ctx *c = a;
	xtc_xproc_t *child = NULL;

	c->linker = xtc_self();
	c->rc = test_spawn(c->loop, "ld", "orph_recv", orphan_recv_root, NULL,
	    0, &child);
	if (c->rc != XTC_OK)
		return;
	c->child = child;
	c->child_pid = xtc_xproc_os_pid(child);
	if ((c->rc = xtc_xproc_link(child)) != XTC_OK)
		return;
	/* The handle is left for the watcher to destroy: destroying it would
	 * end the child by itself.  A normal exit returns; an abnormal one
	 * is the watcher's xtc_exit_pid. */
	if (c->reason == 0)
		return;
	for (;;)
		(void)xtc_proc_sleep(100LL * 1000 * 1000);
}

static void
linkdie_watcher(void *a)
{
	struct linkdie_ctx *c = a;
	int i;

	(void)xtc_proc_sleep(200LL * 1000 * 1000);   /* the child is up */
	if (c->rc != XTC_OK || c->child_pid <= 0) {
		xtc_xproc_destroy(c->child);
		return;
	}
	if (c->reason != 0)
		(void)xtc_exit_pid(c->linker, c->reason);
	for (i = 0; i < 40 && kill((pid_t)c->child_pid, 0) == 0; i++)
		(void)xtc_proc_sleep(100LL * 1000 * 1000);
	c->gone_ms = (int64_t)i * 100;
	c->alive_after = kill((pid_t)c->child_pid, 0) == 0;
	xtc_xproc_destroy(c->child);   /* ends it if it is still running */
}

static int
linkdie_run(int reason, struct linkdie_ctx *c)
{
	xtc_loop_t *loop = NULL;

	memset(c, 0, sizeof *c);
	c->reason = reason;
	c->child_pid = -1;
	if (xtc_loop_create(&loop) != XTC_OK)
		return -1;
	c->loop = loop;
	(void)xtc_proc_spawn(loop, linkdie_linker, c, NULL, NULL);
	(void)xtc_proc_spawn(loop, linkdie_watcher, c, NULL, NULL);
	(void)xtc_loop_run(loop);
	xtc_loop_destroy(loop);
	munit_logf(MUNIT_LOG_INFO, "linker exit %d: child %s after ~%lld ms",
	    reason, c->alive_after ? "ALIVE" : "gone", (long long)c->gone_ms);
	return 0;
}

static MunitResult
test_xproc_link_linker_dies(const MunitParameter p[], void *d)
{
	struct linkdie_ctx c;
	(void)p; (void)d;

	munit_assert_int(xtc_xproc_register_entry("orph_recv",
	    orphan_recv_root), ==, XTC_OK);
	munit_assert_int(linkdie_run(9, &c), ==, 0);
	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	/* THE property: killing the linker ends the linked child, while the
	 * parent process lives on.  The budget is 4 s as for the orphan
	 * cases above, for a sanitizer build; a native one takes ~50 ms. */
	munit_assert_int(c.alive_after, ==, 0);

	/* A normal exit of the linker is silent, as for xtc_link: the child
	 * keeps running until its handle is destroyed. */
	munit_assert_int(linkdie_run(0, &c), ==, 0);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.alive_after, ==, 1);
	return MUNIT_OK;
}

/* ---- report 26: the body forwards work, and dies with its process ----
 *
 * 1. forward.  A supervised child process could be sent nothing: the
 *    parent's only handle is the body's pid, and the body freed every
 *    message but the drain.  With xtc_xproc_sup_t.forward the request
 *    reaches the child and its answer returns on recv_to.
 * 2. the exit hook.  Killing the body left its process running, and the
 *    restart started a second one beside it.
 */

/* Echoes every message back, prefixed, so the driver can tell a real
 * round trip from a coincidence. */
static void
fwd_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		char buf[64];
		int k;
		if (xtc_recv(&m, &n, -1) != XTC_OK)
			continue;
		k = snprintf(buf, sizeof buf, "echo:%.*s", (int)n,
		    (const char *)m);
		xtc_free(m);
		if (k > 0)
			(void)xtc_xproc_parent_send(buf, (size_t)k);
	}
}

struct fwd_ctx {
	xtc_loop_t       *loop;
	xtc_reg_t        *reg;
	xtc_supervisor_t *sup;
	xtc_xproc_sup_t  *xs;
	int               answered;
	int               sup_rc;
	char              answer[64];
};

static void
fwd_driver(void *a)
{
	struct fwd_ctx *c = a;
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t body = XTC_PID_NONE;
	void *m = NULL;
	size_t n = 0;

	c->xs->recv_to = xtc_self();
	spec.name = "device";
	spec.fn = xtc_xproc_child_body;
	spec.arg = c->xs;
	spec.policy = XTC_RESTART_TRANSIENT;
	spec.reg_name = "device";
	so.registry = c->reg;
	c->sup_rc = xtc_sup_start(c->loop, &so, &spec, 1, &c->sup);
	if (c->sup_rc != XTC_OK)
		return;
	/* The body's pid by its reg_name: the only handle a supervised
	 * child process exposes. */
	if (xtc_reg_whereis_wait(c->reg, "device", XTC_PID_NONE,
	    5LL * 1000 * 1000 * 1000, &body) != XTC_OK)
		goto out;
	(void)xtc_proc_sleep(500LL * 1000 * 1000);   /* the process is up */
	(void)xtc_send(body, "ping", 4);
	if (xtc_recv(&m, &n, 2LL * 1000 * 1000 * 1000) == XTC_OK) {
		if (n > 0 && n < sizeof c->answer) {
			memcpy(c->answer, m, n);
			c->answer[n] = '\0';
			c->answered = 1;
		}
		xtc_free(m);
	}
out:
	(void)xtc_sup_stop(c->sup);
	(void)xtc_proc_sleep(500LL * 1000 * 1000);
}

/* Run fwd_driver with the given xtc_xproc_sup_t and report the outcome. */
static MunitResult
fwd_run(xtc_xproc_sup_t *xs, struct fwd_ctx *c)
{
	xtc_loop_t *loop = NULL;

	memset(c, 0, sizeof *c);
	munit_assert_int(xtc_xproc_register_entry("fwd_root", fwd_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&c->reg), ==, XTC_OK);
	xs->entry = "fwd_root";
	c->loop = loop;
	c->xs = xs;
	munit_assert_int(xtc_proc_spawn(loop, fwd_driver, c, NULL, NULL), ==,
	    XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	/* The driver stopped the supervisor; the join frees it, as every
	 * other supervised case here does. */
	if (c->sup != NULL)
		(void)xtc_sup_join(c->sup, 1LL * 1000 * 1000 * 1000);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(c->reg);
	if (c->sup_rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c->sup_rc, ==, XTC_OK);
	return MUNIT_OK;
}

static MunitResult
test_xproc_body_forward(const MunitParameter p[], void *d)
{
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	struct fwd_ctx c;
	MunitResult r;
	(void)p; (void)d;

	xs.forward = 1;             /* 2.5: pass our messages to the child */
	if ((r = fwd_run(&xs, &c)) != MUNIT_OK)
		return r;
	/* THE property: the message reached the child PROCESS and its answer
	 * came back.  Without forward the body freed it and this timed out. */
	munit_assert_int(c.answered, ==, 1);
	munit_assert_string_equal(c.answer, "echo:ping");
	return MUNIT_OK;
}

static MunitResult
test_xproc_body_no_forward_default(const MunitParameter p[], void *d)
{
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;   /* forward LEFT UNSET */
	struct fwd_ctx c;
	MunitResult r;
	(void)p; (void)d;

	if ((r = fwd_run(&xs, &c)) != MUNIT_OK)
		return r;
	/* The opt-in holds: an embedder that did not ask for forwarding sees
	 * exactly the 2.4 behaviour, so this change breaks nobody. */
	munit_assert_int(c.answered, ==, 0);
	return MUNIT_OK;
}

/* The supervised child process for the kill case: it only waits, so
 * nothing but the body's exit hook can end it. */
static void
bodykill_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, -1) == XTC_OK)
			xtc_free(m);
	}
}

/* Live processes whose command line holds "--xtc-xproc-exec <entry> ".
 * They are grandchildren of this process (the body's loop spawned them),
 * so /proc is the way to count them.
 *
 * The match includes THIS BINARY'S PATH, not the entry name alone: a
 * re-exec'd child's argv[0] is the path of the image that spawned it, and
 * several checkouts of libxtc are routinely built and tested on one host
 * at the same time.  Matching the name alone counted another tree's
 * test_xproc children as this test's own, which failed the case with
 * "3 before" where it asserts 1 -- a real failure in the test, not in the
 * library. */
static int
bodykill_count(const char *entry)
{
#if defined(__linux__)
	char self[512];
	char want[640];
	DIR *dir;
	struct dirent *e;
	ssize_t sn;
	int n = 0;

	sn = readlink("/proc/self/exe", self, sizeof self - 1);
	if (sn <= 0)
		return -1;
	self[sn] = '\0';
	if ((dir = opendir("/proc")) == NULL)
		return -1;
	(void)snprintf(want, sizeof want, "%s --xtc-xproc-exec %s ", self,
	    entry);
	while ((e = readdir(dir)) != NULL) {
		char path[300], buf[1024];
		FILE *f;
		size_t k, i;
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		(void)snprintf(path, sizeof path, "/proc/%s/cmdline",
		    e->d_name);
		if ((f = fopen(path, "r")) == NULL)
			continue;
		k = fread(buf, 1, sizeof buf - 1, f);
		(void)fclose(f);
		for (i = 0; i < k; i++)
			if (buf[i] == '\0')
				buf[i] = ' ';
		buf[k] = '\0';
		if (strstr(buf, want) != NULL)
			n++;
	}
	(void)closedir(dir);
	return n;
#else
	(void)entry;
	return -1;   /* no /proc: the case SKIPs */
#endif
}

struct bodykill_ctx {
	xtc_loop_t       *loop;
	xtc_reg_t        *reg;
	xtc_supervisor_t *sup;
	xtc_xproc_sup_t  *xs;
	int               sup_rc;
	int               before;
	int               after_kill;
	int               after_stop;
};

static void
bodykill_driver(void *a)
{
	struct bodykill_ctx *c = a;
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t body = XTC_PID_NONE, next = XTC_PID_NONE;

	spec.name = "device";
	spec.fn = xtc_xproc_child_body;
	spec.arg = c->xs;
	spec.policy = XTC_RESTART_TRANSIENT;
	spec.reg_name = "device";
	so.registry = c->reg;
	c->sup_rc = xtc_sup_start(c->loop, &so, &spec, 1, &c->sup);
	if (c->sup_rc != XTC_OK)
		goto done;
	if (xtc_reg_whereis_wait(c->reg, "device", XTC_PID_NONE,
	    5LL * 1000 * 1000 * 1000, &body) != XTC_OK)
		goto done;
	(void)xtc_proc_sleep(500LL * 1000 * 1000);
	c->before = bodykill_count("bk_root");
	/* What a hang watchdog would do: it can only reach the body's pid. */
	(void)xtc_exit_pid(body, 1);
	(void)xtc_reg_whereis_wait(c->reg, "device", body,
	    5LL * 1000 * 1000 * 1000, &next);
	(void)xtc_proc_sleep(1000LL * 1000 * 1000);
	c->after_kill = bodykill_count("bk_root");
	(void)xtc_sup_stop(c->sup);
	(void)xtc_proc_sleep(3000LL * 1000 * 1000);
	c->after_stop = bodykill_count("bk_root");
done:
	/*
	 * Stop the loop rather than leaving it to go idle on its own.
	 *
	 * Without the exit hook this case exists to check, the body's child
	 * PROCESS outlives the body, so the shadow proc that waits on that
	 * process never exits and the loop never goes idle -- the case then
	 * detected its defect by HANGING until CI killed the job, which
	 * reports a timeout instead of naming the property (and munit's
	 * per-test fork leaves the leaked children holding the pipe).
	 * Stopping here means xtc_loop_run returns either way and the
	 * counts below decide the verdict.
	 */
	if (c->loop != NULL)
		(void)xtc_loop_stop(c->loop);
}

static MunitResult
test_xproc_body_kill_ends_process(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	struct bodykill_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("bk_root",
	    bodykill_child_root), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&c.reg), ==, XTC_OK);
	xs.entry = "bk_root";
	c.loop = loop;
	c.xs = &xs;
	munit_assert_int(xtc_proc_spawn(loop, bodykill_driver, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (c.sup != NULL)
		(void)xtc_sup_join(c.sup, 1LL * 1000 * 1000 * 1000);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(c.reg);
	if (c.sup_rc == XTC_E_NOSYS || c.before < 0)
		return MUNIT_SKIP;   /* no process spawn, or no /proc */
	munit_assert_int(c.sup_rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "child processes: %d before, %d after the "
	    "kill, %d after stop", c.before, c.after_kill, c.after_stop);
	/* THE properties, exactly report 26.2's expected 1, 1, 0: the kill
	 * took the process with it (so the restart's is the only one), and
	 * stopping the supervisor left none. */
	munit_assert_int(c.before, ==, 1);
	munit_assert_int(c.after_kill, ==, 1);
	munit_assert_int(c.after_stop, ==, 0);
	return MUNIT_OK;
}

/* ---- a bad inbound frame must not end the child (review F1, F7) ------
 *
 * The pump used to treat EVERY receive error but XTC_E_AGAIN as "the
 * parent is gone": it ended the child process and labelled the cause
 * NOCONNECTION.  Two of those codes are local and recoverable, and one
 * is reachable with neither side misbehaving at all:
 *
 *   /frame_io_survived  a child AT RLIMIT_NOFILE is sent one descriptor.
 *                       The kernel cannot install it, so recvmsg reports
 *                       MSG_CTRUNC and the reader returns XTC_E_IO.  The
 *                       child must lose that one frame, stay alive, and
 *                       receive the NEXT plain message -- which also
 *                       proves the stream was left in step, since
 *                       MSG_CTRUNC delivers the header and leaves the
 *                       payload queued (measured on Linux 6.12:
 *                       .agent/p171/probe/fix-xproc/ctrunc.c).
 *   /frame_over_cap     a frame whose length exceeds XTC_XPROC_MSG_MAX IS
 *                       the peer out of step, so the child does end.
 *                       That cap is F7: the pump read with no cap, so
 *                       such a header made it allocate what the header
 *                       asked for, up to the 31-bit maximum.
 *
 * FAIL BEFORE (measured, this tree, with only the library change
 * reverted): /frame_io_survived reported kind=1 code=4, that is
 * XTC_DOWN_KIND_EXIT with exit code 4 -- the pump's NOCONNECTION
 * (XTC_DOWN_KIND_NOCONNECTION == 4) arriving as the child process's exit
 * status, where the child's own clean exit belonged.  /frame_over_cap
 * left its child STILL RUNNING after 10 s (try_wait -5 = XTC_E_AGAIN),
 * since the uncapped pump sat waiting for a 1 MiB payload that never
 * came.
 */

/*
 * WHERE THESE TWO CASES RUN, and why they are not portable.
 *
 * Both fill a process's descriptor table and then send that process a
 * descriptor, which is the only way to reach this path from the public
 * API.  What the kernel does then is not the same everywhere (measured
 * with a plain socketpair and no libxtc,
 * .agent/p173/upstream/freebsd-scm-rights-emfile/repro.c):
 *
 *   Linux 6.12: recvmsg reports MSG_CTRUNC, returns the data segment it
 *     was asked for, and leaves the rest of the frame queued.
 *
 *   FreeBSD 15.1-RELEASE-p3 and later (measured on p8), 15.0-RELEASE-p13
 *     and later: recvmsg fails with EMFILE and leaves every byte queued.
 *     The reader maps that to the same lost frame.  Before this, the
 *     reader called EMFILE an unexpected socket error, so the child
 *     ended as if its parent had gone (/frame_io_survived: kind=1
 *     code=240) and the parent stopped relaying (/frame_io_relay:
 *     tail_seen=0), measured on p8 with the gate below forced on.
 *
 *   FreeBSD 15.1-RELEASE-p2 and earlier, 15.0-RELEASE-p12 and earlier:
 *     the receiving process WEDGES IN THE KERNEL, unkillably, until a
 *     reboot (FreeBSD-SA-26:57.unix; measured on p2, and on p8 with the
 *     fix reverted: .agent/p171/fbsd-hang/evidence.txt and
 *     .agent/p173/upstream/freebsd-scm-rights-emfile/).
 *
 *   illumos: recvmsg fails with EMFILE after consuming the bytes it was
 *     asked for; the reader takes a frame's first byte alone there (see
 *     __NET_RIGHTS_FAIL_CONSUMES in src/io/io_net.c).
 *
 * So these run by default only on Linux.  Nothing in a test can tell a
 * fixed FreeBSD kernel from an affected one (a patch level is not a
 * fact about the code: a custom kernel, -STABLE, or a backported fix
 * all break that guess), and a wrong guess leaves an unkillable process
 * on the test host.  Anywhere else they run only when asked, with
 * XTC_TEST_FD_LIMIT_PASS=1 in the environment, on a host known to be
 * safe: a FreeBSD 15.1 kernel at -p3 or later passes both.  The library
 * fix itself is portable and unconditional.
 */
#if defined(__linux__)
#  define XPROC_CAN_TEST_FD_LIMIT 1
#else
#  define XPROC_CAN_TEST_FD_LIMIT 0
#endif

/* Whether to run the fd-limit cases: by default where the kernel cannot
 * wedge, or wherever XTC_TEST_FD_LIMIT_PASS=1 asks. */
static int
xproc_fd_limit_runs(void)
{
	const char *v = getenv("XTC_TEST_FD_LIMIT_PASS");

	return XPROC_CAN_TEST_FD_LIMIT || (v != NULL && strcmp(v, "1") == 0);
}

/* What the fd-limit child reports in its exit code. */
#define FL_SURVIVED      0    /* lost the fd frame, got the next message */
#define FL_NO_LIMIT     90    /* could not fill the table: SKIP */
#define FL_NO_SECOND    91    /* the second message never arrived */
#define FL_WRONG_SECOND 92    /* it arrived with the wrong bytes */

#define FL_GO     "go"
#define FL_SECOND "second"

/*
 * Fill this process's descriptor table, so the next SCM_RIGHTS the
 * kernel tries to install has nowhere to go.  Returns 0 once the table
 * is genuinely full.
 *
 * RLIMIT_NOFILE is lowered first, so the loop is short rather than
 * running to a default limit in the thousands.  It must stay above what
 * the child runtime already holds, or the first open would fail for that
 * reason instead and the test would prove nothing -- which is why EMFILE
 * plus at least one descriptor taken is the success condition.
 */
static int
fl_fill_fd_table(void)
{
	struct rlimit rl;
	int taken = 0;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		return -1;
	if (rl.rlim_max < 64)
		return -1;
	rl.rlim_cur = 64;
	if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
		return -1;
	errno = 0;
	for (;;) {
		int fd = open("/dev/null", O_RDONLY);
		if (fd < 0)
			break;
		taken++;
	}
	return (errno == EMFILE && taken > 0) ? 0 : -1;
}

static void
fl_child_root(void *arg)
{
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	/* Wait for the parent's go, so no part of start-up is still opening
	 * descriptors when the table is filled. */
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (fl_fill_fd_table() != 0)
		xtc_exit_self(FL_NO_LIMIT);
	/* The parent now sends an fd-carrying message, which cannot be
	 * received here, and then a plain one.  Reading the plain one is the
	 * whole property. */
	m = NULL; n = 0;
	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) != XTC_OK)
		xtc_exit_self(FL_NO_SECOND);
	if (n != strlen(FL_SECOND) || memcmp(m, FL_SECOND, n) != 0) {
		xtc_free(m);
		xtc_exit_self(FL_WRONG_SECOND);
	}
	xtc_free(m);
	xtc_exit_self(FL_SURVIVED);
}

struct fl_ctx {
	xtc_loop_t *loop;
	int rc;
	int send_fd_rc;
	int down_seen;
	int down_kind;
	int down_code;
};

static void
fl_parent_fiber(void *a)
{
	struct fl_ctx *c = a;
	xtc_xproc_t *child = NULL;
	uint64_t ref = 0;
	int pfd[2];

	c->rc = xtc_xproc_spawn_entry(c->loop, "fl", "fl_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	if (pipe(pfd) != 0) {
		c->rc = XTC_E_IO;
		xtc_xproc_destroy(child);
		return;
	}
	(void)xtc_xproc_send(child, FL_GO, strlen(FL_GO));
	/* Let the child fill its table before the descriptor goes. */
	(void)xtc_proc_sleep(500LL * 1000 * 1000);
	c->send_fd_rc = xtc_xproc_send_fd(child, FD_MARK, FD_MARK_N, pfd[0]);
	(void)xtc_fs_close(pfd[0]);
	(void)xtc_fs_close(pfd[1]);
	/* The frame the child must still be able to receive. */
	(void)xtc_xproc_send(child, FL_SECOND, strlen(FL_SECOND));
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv(&m, &n, 15000LL * 1000 * 1000) != XTC_OK)
			break;
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->down_seen = 1;
			c->down_kind = (int)di.kind;
			c->down_code = di.exit_code;
			xtc_free(m);
			break;
		}
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_frame_io_survived(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fl_ctx c;
	(void)p; (void)d;

	if (!xproc_fd_limit_runs()) {
		/* Provoking this needs a receiver at RLIMIT_NOFILE, which
		 * wedges an unpatched FreeBSD kernel (unkillable process; see
		 * the comment above).  SKIP rather than risk it. */
		return MUNIT_SKIP;
	}
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fl_root", fl_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fl_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.send_fd_rc, ==, XTC_OK);   /* the SEND is fine */
	munit_assert_int(c.down_seen, ==, 1);
	munit_logf(MUNIT_LOG_INFO, "fd-limit child: kind=%d code=%d",
	    c.down_kind, c.down_code);
	if (c.down_kind == XTC_DOWN_KIND_EXIT && c.down_code == FL_NO_LIMIT)
		return MUNIT_SKIP;   /* the table could not be filled here */
	/* THE property: a descriptor the kernel would not install costs that
	 * one message and nothing else.  Before the fix the child killed
	 * itself and blamed a parent that was alive and holding the other end
	 * throughout: the pump's NOCONNECTION became the process's exit
	 * status, so this read kind=EXIT code=4. */
	munit_assert_int(c.down_kind, ==, XTC_DOWN_KIND_CLEAN);
	return MUNIT_OK;
}

/*
 * An over-cap frame IS the peer out of step.
 *
 * The pump now reads with the same XTC_XPROC_MSG_MAX cap the parent's
 * relay uses.  A length past it cannot be honoured and cannot be
 * skipped (the bytes behind it may never arrive), so the child ends
 * with NOCONNECTION: the channel is no longer usable.
 *
 * This case cannot go through xtc_xproc_send, which refuses an over-cap
 * length at the sender; what is under test is the receiver's half of
 * that rule, so the harness owns the channel itself.  xtc_osproc with
 * ctrl_socket + fn gives exactly the child xtc_xproc_spawn builds (it
 * calls xtc_xproc_child_main the same way) while leaving the parent end
 * in the test's hands.
 */
static void
fcap_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, -1) == XTC_OK)
			xtc_free(m);
	}
}

static int
fcap_child_fn(int ctrl_fd, void *arg)
{
	(void)arg;
	return xtc_xproc_child_main(ctrl_fd, fcap_child_root, NULL);
}

static MunitResult
test_xproc_frame_over_cap(const MunitParameter p[], void *d)
{
	xtc_osproc_opts_t oo;
	xtc_osproc_t *os = NULL;
	uint8_t hdr[4];
	size_t over = (size_t)XTC_XPROC_MSG_MAX + 1;
	int64_t waited = 0;
	int fd, rc, status = 0, wrc;
	(void)p; (void)d;

	memset(&oo, 0, sizeof oo);
	oo.size = sizeof oo;
	oo.name = "fcap";
	oo.fn = fcap_child_fn;
	oo.ctrl_socket = 1;
	rc = xtc_osproc_spawn(&oo, &os);
	if (rc == XTC_E_NOSYS)
		return MUNIT_SKIP;   /* no fork-a-callback child here */
	munit_assert_int(rc, ==, XTC_OK);
	fd = xtc_osproc_ctrl_fd(os);
	munit_assert_int(fd >= 0, ==, 1);
	(void)usleep(300 * 1000);   /* the child's pump is reading */
	/* A bare over-cap header, in the frame layout's own 4-byte
	 * big-endian length.  NO payload follows: the child must refuse on
	 * the length alone rather than wait for bytes nobody will send. */
	hdr[0] = (uint8_t)(over >> 24); hdr[1] = (uint8_t)(over >> 16);
	hdr[2] = (uint8_t)(over >> 8);  hdr[3] = (uint8_t)over;
	munit_assert_int((int)write(fd, hdr, sizeof hdr), ==,
	    (int)sizeof hdr);
	/* THE property: the child ENDS, promptly, rather than allocating
	 * what the header asked for and waiting for it.  Before the cap the
	 * pump passed max_len = 0, so this was an __os_malloc of 1 MiB + 1
	 * and then an indefinite wait for a payload. */
	while ((wrc = xtc_osproc_try_wait(os, &status)) != XTC_OK) {
		if (waited >= 10000LL * 1000 * 1000) {
			munit_log(MUNIT_LOG_INFO,
			    "the over-cap child is STILL RUNNING");
			break;
		}
		(void)usleep(50 * 1000);
		waited += 50LL * 1000 * 1000;
	}
	munit_logf(MUNIT_LOG_INFO, "over-cap child: wrc=%d status=0x%x after "
	    "~%lld ms", wrc, (unsigned)status,
	    (long long)(waited / (1000 * 1000)));
	munit_assert_int(wrc, ==, XTC_OK);
	/* The pump's channel-gone status, 240: a value of its own rather
	 * than the kind constant 4 the pump used to store, which a reader
	 * could not tell from an application exit code 4. */
	munit_assert_int(WIFEXITED(status), !=, 0);
	munit_assert_int(WEXITSTATUS(status), ==, 240);
	xtc_osproc_destroy(os);
	return MUNIT_OK;
}

/*
 * A plain OS thread in the child that is still inside
 * xtc_xproc_parent_send when xtc_xproc_child_main tears down.  The
 * child's senders write through a dup of the channel that child_main
 * closes on its way out; a thread blocked on a full channel had already
 * loaded that number, so it then wrote to a closed descriptor, or to
 * whatever reused the number.  The harness owns the channel, as
 * /frame_over_cap's does, so the parent reads only once child_main has
 * finished, and the child refills its descriptor table before the
 * thread wakes.  The thread's frame must arrive whole, and its next send
 * must be refused with XTC_E_STATE.
 *
 * FAIL BEFORE (measured, this tree, with only the library change
 * reverted): the parent met end-of-channel inside the frame
 * (XTC_E_INVAL), and the thread's send failed with XTC_E_INTERNAL
 * (child exit 16).
 */
static pthread_t g_tdn_thr;
static int g_tdn_started;
static int g_tdn_rc1 = 1, g_tdn_rc2 = 1;

static void *
tdn_sender(void *a)
{
	static char buf[FS_BIG];
	(void)a;
	memset(buf, 't', sizeof buf);
	g_tdn_rc1 = xtc_xproc_parent_send(buf, sizeof buf);
	g_tdn_rc2 = xtc_xproc_parent_send("y", 1);
	return NULL;
}

static void
tdn_child_root(void *arg)
{
	(void)arg;
	if (pthread_create(&g_tdn_thr, NULL, tdn_sender, NULL) != 0)
		xtc_exit_self(0);
	g_tdn_started = 1;
	(void)xtc_proc_sleep(200LL * 1000 * 1000);  /* the thread is blocked */
	xtc_exit_self(0);
}

static int
tdn_child_fn(int ctrl_fd, void *arg)
{
	int i, r;
	(void)arg;
	r = xtc_xproc_child_main(ctrl_fd, tdn_child_root, NULL);
	/* Take every low number child_main freed, its senders' one too. */
	for (i = 0; i < 64; i++)
		(void)open("/dev/null", O_RDONLY);
	if (r != 0 || !g_tdn_started)
		return 3;
	(void)pthread_join(g_tdn_thr, NULL);
	if (g_tdn_rc1 != XTC_OK)
		return 10 + (-g_tdn_rc1 & 0x1f);
	if (g_tdn_rc2 != XTC_E_STATE)
		return 50 + (-g_tdn_rc2 & 0x1f);
	return 0;
}

static MunitResult
test_xproc_teardown_thread_send(const MunitParameter p[], void *d)
{
	xtc_osproc_opts_t oo;
	xtc_osproc_t *os = NULL;
	void *m = NULL;
	size_t n = 0;
	int64_t waited = 0;
	int fd, rc, frc, status = 0, wrc;
	(void)p; (void)d;

	memset(&oo, 0, sizeof oo);
	oo.size = sizeof oo;
	oo.name = "tdn";
	oo.fn = tdn_child_fn;
	oo.ctrl_socket = 1;
	rc = xtc_osproc_spawn(&oo, &os);
	if (rc == XTC_E_NOSYS)
		return MUNIT_SKIP;   /* no fork-a-callback child here */
	munit_assert_int(rc, ==, XTC_OK);
	fd = xtc_osproc_ctrl_fd(os);
	/* The root exits at 200 ms and child_main tears down behind it. */
	(void)usleep(500 * 1000);
	frc = xtc_net_recv_frame(fd, &m, &n, XTC_XPROC_MSG_MAX,
	    5000LL * 1000 * 1000);
	if (m != NULL)
		xtc_free(m);
	while ((wrc = xtc_osproc_try_wait(os, &status)) != XTC_OK &&
	    waited < 10000LL * 1000 * 1000) {
		(void)usleep(20 * 1000);
		waited += 20LL * 1000 * 1000;
	}
	if (wrc != XTC_OK)
		(void)xtc_osproc_signal(os, SIGKILL);
	munit_logf(MUNIT_LOG_INFO, "frame rc %d len %zu; child status 0x%x",
	    frc, n, (unsigned)status);
	munit_assert_int(wrc, ==, XTC_OK);
	munit_assert_int(frc, ==, XTC_OK);
	munit_assert_size(n, ==, FS_BIG);
	munit_assert_int(WIFEXITED(status), !=, 0);
	munit_assert_int(WEXITSTATUS(status), ==, 0);
	xtc_osproc_destroy(os);
	return MUNIT_OK;
}

/*
 * The parent's side of the same condition (the lead's steer on F1): a
 * PARENT at RLIMIT_NOFILE receiving a descriptor from its child.  The
 * shadow relay reads the same frames the pump does, so XTC_E_IO must
 * cost that one message and nothing else here either -- before this it
 * set inbox_to to NONE, which silently dropped every LATER message the
 * child sent and so broke the ordering guarantee xtc_xproc_recv_from
 * documents (every message before the DOWN) over a condition local to
 * the parent.
 *
 * The parent cannot fill its table the way the child does: it must keep
 * the descriptors that run its loop and read the channel.  So it lowers
 * RLIMIT_NOFILE to just above what it already holds, which is what makes
 * the kernel refuse to install one more, and restores it afterwards.
 *
 * FAIL BEFORE (measured, this tree, with only the library change
 * reverted): tail_seen 0 -- the message the child sent AFTER the
 * descriptor never arrived.
 */
#define FR_TAIL  "tail"

static void
fr_child_root(void *arg)
{
	int pfd[2];
	void *m = NULL;
	size_t n = 0;
	(void)arg;

	if (xtc_recv(&m, &n, 5000LL * 1000 * 1000) == XTC_OK && m)
		xtc_free(m);
	if (pipe(pfd) != 0)
		xtc_exit_self(91);
	/* The descriptor the parent cannot install ... */
	if (xtc_xproc_parent_send_fd(FD_MARK, FD_MARK_N, pfd[0]) != XTC_OK)
		xtc_exit_self(92);
	(void)xtc_fs_close(pfd[0]);
	(void)xtc_fs_close(pfd[1]);
	/* ... and the message that must still get through after it. */
	if (xtc_xproc_parent_send(FR_TAIL, strlen(FR_TAIL)) != XTC_OK)
		xtc_exit_self(93);
	xtc_exit_self(0);
}

struct fr_ctx {
	xtc_loop_t *loop;
	int rc;
	int limited;      /* the parent's table really was full */
	int tail_seen;    /* the message after the descriptor arrived */
	int down_seen;
};

/* Take every descriptor this process can still open, leaving the ones it
 * already holds alone.  *out_n is how many were taken, so the caller can
 * give them back. */
static int
fr_fill_own_table(int *fds, int cap, int *out_n)
{
	int n = 0;

	*out_n = 0;
	errno = 0;
	while (n < cap) {
		int fd = open("/dev/null", O_RDONLY);
		if (fd < 0)
			break;
		fds[n++] = fd;
	}
	*out_n = n;
	/* Full only if open ran out of descriptors rather than of room in
	 * `fds`; otherwise the case cannot prove anything and SKIPs. */
	return (n < cap && errno == EMFILE) ? 0 : -1;
}

static void
fr_parent_fiber(void *a)
{
	struct fr_ctx *c = a;
	xtc_xproc_t *child = NULL;
	xtc_pid_t from = XTC_PID_NONE;
	struct rlimit rl, low;
	static int held[256];
	uint64_t ref = 0;
	int nheld = 0, go = 1, i;

	c->rc = xtc_xproc_spawn_entry(c->loop, "fr", "fr_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, XTC_PID_NONE, &from) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	/* Squeeze this process's own table: the limit comes down to a little
	 * above what the runtime already holds, then the rest is taken.  The
	 * channel and the loop keep working, since their descriptors are
	 * already open; only a NEW one fails, which is the condition. */
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_max >= 96) {
		low = rl;
		low.rlim_cur = 96;
		if (setrlimit(RLIMIT_NOFILE, &low) == 0)
			c->limited = fr_fill_own_table(held,
			    (int)(sizeof held / sizeof held[0]), &nheld) == 0;
	}
	(void)xtc_xproc_send(child, &go, sizeof go);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		xtc_down_info_t di = XTC_DOWN_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    15000LL * 1000 * 1000) != XTC_OK)
			break;
		if ((mi.flags & XTC_MSG_SYS) != 0 &&
		    xtc_down_info(m, n, &di) == XTC_OK) {
			c->down_seen = 1;
			xtc_free(m);
			break;
		}
		if (mi.fd >= 0)
			(void)xtc_fs_close(mi.fd);
		if (n == strlen(FR_TAIL) && memcmp(m, FR_TAIL, n) == 0)
			c->tail_seen = 1;
		xtc_free(m);
	}
	/* Give the descriptors and the limit back before the harness runs
	 * anything else in this process. */
	for (i = 0; i < nheld; i++)
		(void)xtc_fs_close(held[i]);
	(void)setrlimit(RLIMIT_NOFILE, &rl);
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_frame_io_relay(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct fr_ctx c;
	(void)p; (void)d;

	if (!xproc_fd_limit_runs())
		return MUNIT_SKIP;   /* as /frame_io_survived: the kernel */
	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("fr_root", fr_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, fr_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	if (!c.limited)
		return MUNIT_SKIP;   /* could not fill the parent's own table */
	munit_logf(MUNIT_LOG_INFO, "parent at its fd limit: tail_seen=%d "
	    "down_seen=%d", c.tail_seen, c.down_seen);
	/* THE property: the relay lost the descriptor's message and kept
	 * going, so the child's NEXT message still arrived, and the DOWN
	 * still came last. */
	munit_assert_int(c.tail_seen, ==, 1);
	munit_assert_int(c.down_seen, ==, 1);
	return MUNIT_OK;
}

/*
 * The two features davros asked for in this round, combined (review F2):
 * a supervised child process sent an fd-CARRYING request.  forward's
 * paragraph said nothing about descriptors, and the body dropped them:
 * its receive uses a full-size out_info, which by the ownership rule
 * takes the descriptor, and it then forwarded the bytes alone with
 * xtc_xproc_send and freed the buffer.  So the descriptor was detached
 * from its envelope (no free path would close it), never forwarded, and
 * never closed -- one descriptor leaked per such message, in a body that
 * lives as long as its child.
 *
 * Now forward carries it: xtc_xproc_send_fd duplicates it into the child
 * and the body closes its own copy.  The child reads through it and
 * answers on recv_to, so the test's property is DATA crossing two
 * process boundaries, which a descriptor naming anything else could not
 * deliver.
 *
 * The message is delivered with the relays' own internal call
 * (__xtc_send_owned_fd, as test/sim/test_sim_fdpass.c does): a local
 * xtc_send cannot attach a descriptor, and the public way in -- a child
 * of THIS process relaying to the body -- cannot name the body's pid,
 * which the supervisor mints per incarnation.
 *
 * FAIL BEFORE (measured, this tree, library change reverted):
 * `answered=1 answer=nofd leaked=1` -- the child was reached but got NO
 * descriptor (so it answered "nofd"), and this process's copy was still
 * open afterwards.  Both halves of the reviewer's finding, in one run.
 */
int __xtc_send_owned_fd(xtc_pid_t to, void *buf, size_t size, int fd,
    int fd_sock, int kind);

/* Reads what the descriptor names and answers with it, so the parent
 * learns the child really had the object and not just a number. */
static void
ffwd_child_root(void *arg)
{
	(void)arg;
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;
		char got[FD_MARK_N];
		char out[64];
		size_t off = 0;
		int k;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi, -1) !=
		    XTC_OK)
			continue;
		xtc_free(m);
		if (mi.fd < 0) {
			/* A plain forward: say so, so a test that gets this
			 * answer knows the fd was dropped on the way. */
			(void)xtc_xproc_parent_send("nofd", 4);
			continue;
		}
		while (off < sizeof got) {
			ssize_t r = read(mi.fd, got + off, sizeof got - off);
			if (r > 0) { off += (size_t)r; continue; }
			if (r < 0 && errno == EINTR) continue;
			break;
		}
		(void)xtc_fs_close(mi.fd);
		k = snprintf(out, sizeof out, "read:%.*s", (int)off, got);
		if (k > 0)
			(void)xtc_xproc_parent_send(out, (size_t)k);
	}
}

struct ffwd_ctx {
	xtc_loop_t       *loop;
	xtc_reg_t        *reg;
	xtc_supervisor_t *sup;
	xtc_xproc_sup_t  *xs;
	int               sup_rc;
	int               answered;
	int               fd_leaked;   /* our copy outlived the forward */
	char              answer[64];
};

static void
ffwd_driver(void *a)
{
	struct ffwd_ctx *c = a;
	xtc_child_spec_t spec = XTC_CHILD_SPEC_INIT;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_pid_t body = XTC_PID_NONE;
	void *m = NULL, *payload = NULL;
	size_t n = 0;
	int pfd[2];

	c->xs->recv_to = xtc_self();
	c->xs->forward = 1;
	spec.name = "device";
	spec.fn = xtc_xproc_child_body;
	spec.arg = c->xs;
	spec.policy = XTC_RESTART_TRANSIENT;
	spec.reg_name = "device";
	so.registry = c->reg;
	c->sup_rc = xtc_sup_start(c->loop, &so, &spec, 1, &c->sup);
	if (c->sup_rc != XTC_OK)
		return;
	if (xtc_reg_whereis_wait(c->reg, "device", XTC_PID_NONE,
	    5LL * 1000 * 1000 * 1000, &body) != XTC_OK)
		goto out;
	(void)xtc_proc_sleep(500LL * 1000 * 1000);   /* the process is up */
	if (pipe(pfd) != 0)
		goto out;
	if (write(pfd[1], FD_MARK, FD_MARK_N) != (ssize_t)FD_MARK_N)
		goto out;
	(void)xtc_fs_close(pfd[1]);
	/* The request, with the pipe's read end attached.  __xtc_send_owned_fd
	 * takes the buffer and the descriptor on delivery, which is the shape
	 * the relays produce, so the payload is an owned block. */
	if ((payload = xtc_malloc(4)) == NULL)
		goto out;
	memcpy(payload, "ping", 4);
	if (__xtc_send_owned_fd(body, payload, 4, pfd[0], 0, 0) != XTC_OK) {
		(void)xtc_fs_close(pfd[0]);
		goto out;
	}
	if (xtc_recv(&m, &n, 5LL * 1000 * 1000 * 1000) == XTC_OK) {
		if (n > 0 && n < sizeof c->answer) {
			memcpy(c->answer, m, n);
			c->answer[n] = '\0';
			c->answered = 1;
		}
		xtc_free(m);
	}
	/* The body owned the descriptor and must have closed its copy; ours
	 * went with the delivery, so the value must name nothing here. */
	c->fd_leaked = fd_live(pfd[0]);
out:
	(void)xtc_sup_stop(c->sup);
	(void)xtc_proc_sleep(500LL * 1000 * 1000);
}

static MunitResult
test_xproc_body_forward_fd(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_xproc_sup_t xs = XTC_XPROC_SUP_INIT;
	struct ffwd_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("ffwd_root",
	    ffwd_child_root), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_reg_create(&c.reg), ==, XTC_OK);
	xs.entry = "ffwd_root";
	c.loop = loop;
	c.xs = &xs;
	munit_assert_int(xtc_proc_spawn(loop, ffwd_driver, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	if (c.sup != NULL)
		(void)xtc_sup_join(c.sup, 1LL * 1000 * 1000 * 1000);
	xtc_loop_destroy(loop);
	xtc_reg_destroy(c.reg);

	if (c.sup_rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.sup_rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "forward+fd: answered=%d answer=%s "
	    "leaked=%d", c.answered, c.answer, c.fd_leaked);
	/* THE property: the descriptor went WITH its message, so the child
	 * read the bytes this process wrote into the pipe before sending.
	 * "nofd" is the answer a dropped descriptor produces. */
	munit_assert_int(c.answered, ==, 1);
	munit_assert_string_equal(c.answer, "read:" FD_MARK);
	/* And the body closed its own copy rather than holding it for the
	 * life of the incarnation. */
	munit_assert_int(c.fd_leaked, ==, 0);
	return MUNIT_OK;
}

/*
 * One refused fd message must not tear down the whole relay (review F8).
 *
 * An fd-carrying message is offered to the mailbox ONCE rather than
 * waiting for room, because xtc_send_wait retries by re-sending the
 * payload and an ancillary descriptor cannot be re-sent.  So a full
 * mailbox answers XTC_E_AGAIN, which 2.5 made a routine outcome from a
 * live, healthy receiver.  Both relays treated ANY failed delivery as
 * "the receiver is gone" and set inbox_to to XTC_PID_NONE, which is
 * irreversible: one descriptor arriving at a momentarily-full mailbox
 * then dropped every LATER message from that child, plain ones
 * included, with nothing reported at either end -- the child's
 * xtc_xproc_parent_send kept returning XTC_OK, because the frames did
 * reach the parent, where the shadow read them and threw them away.
 *
 * The shape is the reviewer's probe (.agent/p171/rv-xproc-probes/f8.c):
 * a receiver with mailbox_cap 2 that does not read for a while, and a
 * child that sends plain messages to fill it, then ONE fd message, then
 * 20 more plain ones.  The cap is small only to make the refusal quick;
 * the default is 4096, so any receiver that falls that far behind while
 * a descriptor is in flight hits the same thing.
 *
 * FAIL BEFORE (measured, this tree, library change reverted): 0 of 20
 * "after" messages, against 20 of 20 here.  The reviewer's control --
 * the same traffic with the middle message PLAIN -- keeps the relay
 * alive either way, which is what identifies the descriptor as the
 * trigger.
 */
#define F8_AFTER_N  20

static void
f8_child_root(void *arg)
{
	char msg[16];
	int i, fd;
	(void)arg;

	/* Fill the receiver's small mailbox. */
	for (i = 0; i < 64; i++) {
		(void)snprintf(msg, sizeof msg, "plain%d", i);
		(void)xtc_xproc_parent_send(msg, strlen(msg) + 1);
	}
	/* One fd message, refused with XTC_E_AGAIN by the full mailbox. */
	if ((fd = open("/dev/null", O_RDONLY)) >= 0) {
		(void)xtc_xproc_parent_send_fd("FD", 3, fd);
		(void)xtc_fs_close(fd);
	}
	(void)xtc_proc_sleep(100LL * 1000 * 1000);
	/* These have nothing to do with descriptors and must arrive. */
	for (i = 0; i < F8_AFTER_N; i++) {
		(void)snprintf(msg, sizeof msg, "after%d", i);
		(void)xtc_xproc_parent_send(msg, strlen(msg) + 1);
		(void)xtc_proc_sleep(20LL * 1000 * 1000);
	}
	(void)xtc_proc_sleep(1500LL * 1000 * 1000);
	xtc_exit_self(0);
}

struct f8_ctx {
	xtc_loop_t *loop;
	int rc;
	int n_plain;
	int n_after;
};

static void
f8_receiver(void *a)
{
	struct f8_ctx *c = a;
	xtc_xproc_t *child = NULL;
	int i;

	c->rc = xtc_xproc_spawn_entry(c->loop, "f8", "f8_root", NULL, 0,
	    &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, xtc_self(), NULL) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	/* Do not read for a while: the mailbox fills and the fd message is
	 * offered into a full one. */
	(void)xtc_proc_sleep(1200LL * 1000 * 1000);
	for (i = 0; i < 200; i++) {
		void *m = NULL;
		size_t n = 0;
		xtc_msg_info_t mi = XTC_MSG_INFO_INIT;

		if (xtc_recv_match_info(0, NULL, NULL, &m, &n, &mi,
		    1000LL * 1000 * 1000) != XTC_OK)
			break;
		if (mi.fd >= 0)
			(void)xtc_fs_close(mi.fd);
		if (m != NULL) {
			if (strncmp((char *)m, "plain", 5) == 0)
				c->n_plain++;
			else if (strncmp((char *)m, "after", 5) == 0)
				c->n_after++;
			xtc_free(m);
		}
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_relay_full_mailbox(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	struct f8_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("f8_root", f8_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	po.mailbox_cap = 2;          /* small, so one refusal is easy */
	munit_assert_int(xtc_proc_spawn(loop, f8_receiver, &c, &po, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_logf(MUNIT_LOG_INFO, "after one refused fd message: %d plain, "
	    "%d of %d later messages", c.n_plain, c.n_after, F8_AFTER_N);
	/* THE property: the refusal cost that one message and nothing else,
	 * so every later plain message still arrived. */
	munit_assert_int(c.n_after, ==, F8_AFTER_N);
	return MUNIT_OK;
}

/* Back-pressure into the CHILD.  The parent sends more messages than
 * the child root's default mailbox_cap (4096) holds while the root
 * sleeps; the root then counts them and reports the count.  Through 2.7
 * the child's pump offered each frame once, so every message past the
 * cap was dropped after xtc_xproc_send had returned XTC_OK (API audit D3:
 * 6000 sent, 4096 received).  The pump now waits for room, which stops
 * it reading, so the channel fills and the parent's send waits instead. */
#define TB_N 6000

static void
tb_child_root(void *arg)
{
	int got = 0;
	(void)arg;
	(void)xtc_proc_sleep(1500LL * 1000 * 1000);
	/* arg set: exit with the pump parked on the full mailbox, which must
	 * end the wait and so the child process. */
	if (arg != NULL)
		xtc_exit_self(7);
	for (;;) {
		void *m = NULL;
		size_t n = 0;
		if (xtc_recv(&m, &n, 500LL * 1000 * 1000) != XTC_OK)
			break;
		xtc_free(m);
		got++;
	}
	(void)xtc_xproc_parent_send(&got, sizeof got);
	xtc_exit_self(0);
}

struct tb_ctx { xtc_loop_t *loop; int rc; int sent; int got; int quit;
	int down_code; };

static void
tb_parent_fiber(void *a)
{
	struct tb_ctx *c = a;
	xtc_xproc_t *child = NULL;
	char b = 'm';
	void *m = NULL;
	size_t n = 0;
	int i;

	uint64_t ref = 0;
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;

	c->got = -1;
	c->down_code = -1;
	c->rc = xtc_xproc_spawn_entry(c->loop, "tb", "tb_root", &c->quit,
	    c->quit ? sizeof c->quit : 0, &child);
	if (c->rc != XTC_OK)
		return;
	if (xtc_xproc_recv_from(child, xtc_self(), NULL) != XTC_OK ||
	    xtc_xproc_monitor(child, &ref) != XTC_OK) {
		c->rc = XTC_E_STATE;
		xtc_xproc_destroy(child);
		return;
	}
	for (i = 0; i < TB_N; i++)
		if (xtc_xproc_send(child, &b, 1) == XTC_OK)
			c->sent++;
	while (xtc_recv(&m, &n, 20000LL * 1000 * 1000) == XTC_OK) {
		if (xtc_down_info(m, n, &di) == XTC_OK) {
			c->down_code = di.exit_code;
			xtc_free(m);
			break;
		}
		if (n == sizeof(int))
			memcpy(&c->got, m, sizeof c->got);
		xtc_free(m);
	}
	xtc_xproc_destroy(child);
}

static MunitResult
test_xproc_to_child_backpressure(const MunitParameter p[], void *d)
{
	xtc_loop_t *loop = NULL;
	struct tb_ctx c;
	(void)p; (void)d;

	memset(&c, 0, sizeof c);
	munit_assert_int(xtc_xproc_register_entry("tb_root", tb_child_root),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, tb_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);

	if (c.rc == XTC_E_NOSYS)
		return MUNIT_SKIP;
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.sent, ==, TB_N);
	munit_assert_int(c.got, ==, TB_N);
	munit_assert_int(c.down_code, ==, 0);

	/* The root exits while the pump waits for room: the wait ends, the
	 * child process exits with the root's code, and the parent's sends
	 * end with it (the rest fail on the closed channel). */
	memset(&c, 0, sizeof c);
	c.quit = 1;
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	c.loop = loop;
	munit_assert_int(xtc_proc_spawn(loop, tb_parent_fiber, &c, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	xtc_loop_destroy(loop);
	munit_assert_int(c.rc, ==, XTC_OK);
	munit_assert_int(c.down_code, ==, 7);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/monitor_exit", test_xproc_monitor_exit, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/supervised_backoff", test_xproc_supervised_backoff, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/supervised_clean_exit", test_xproc_supervised_clean_exit, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/supervised_kill_order", test_xproc_supervised_kill_order, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crash_end_stalled", test_xproc_crash_end_stalled, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crash_end_core", test_xproc_crash_end_core, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/crash_end_fork", test_xproc_crash_end_fork, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/supervised_bad_spec", test_xproc_supervised_bad_spec, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/parent_send", test_xproc_parent_send, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/child_cannot_forge", test_xproc_child_cannot_forge, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/child_cannot_drain", test_xproc_child_cannot_drain, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/parent_send_backpressure", test_xproc_parent_send_backpressure,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/parent_send_then_die", test_xproc_parent_send_then_die, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_full_socket", test_xproc_send_full_socket, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/reply_latency", test_xproc_reply_latency, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/parent_send_edges", test_xproc_parent_send_edges, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd",      test_xproc_send_fd,      NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_to_child", test_xproc_send_fd_to_child, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_to_child_socket_early",
	    test_xproc_send_fd_to_child_socket_early, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_to_child_socket_at_spawn",
	    test_xproc_send_fd_to_child_socket_at_spawn, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_socket", test_xproc_send_fd_socket, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_socket_early", test_xproc_send_fd_socket_early, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/anchor_lifetime", test_xproc_anchor_lifetime, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/anchor_refused", test_xproc_anchor_refused, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_shm",  test_xproc_send_fd_shm,  NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_plain_recv", test_xproc_send_fd_plain_recv, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_unread", test_xproc_send_fd_unread, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_many", test_xproc_send_fd_many, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_order", test_xproc_send_fd_order, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/send_fd_edges", test_xproc_send_fd_edges, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/destroy_live_child", test_xproc_destroy_live_child, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/down_kind",          test_xproc_down_kind,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/wait_fail_noconnection", test_xproc_wait_fail_noconnection, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/entry_mt_parent",    test_xproc_entry_mt_parent,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/entry",        test_xproc_entry,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link",         test_xproc_link,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/link_linker_dies", test_xproc_link_linker_dies, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/orphan_recv",  test_xproc_orphan_recv,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/orphan_blocked_thread", test_xproc_orphan_blocked_thread, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/orphan_trap_cleanup", test_xproc_orphan_trap_cleanup, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/orphan_stubborn_root", test_xproc_orphan_stubborn_root, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/body_forward", test_xproc_body_forward, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/body_no_forward_default", test_xproc_body_no_forward_default,
	    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/body_kill_ends_process", test_xproc_body_kill_ends_process, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/frame_io_survived", test_xproc_frame_io_survived, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/frame_over_cap", test_xproc_frame_over_cap, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/teardown_thread_send", test_xproc_teardown_thread_send, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/frame_io_relay", test_xproc_frame_io_relay, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/body_forward_fd", test_xproc_body_forward_fd, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/relay_full_mailbox", test_xproc_relay_full_mailbox, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/to_child_backpressure", test_xproc_to_child_backpressure, NULL,
	    NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

#endif /* _WIN32 */

static const MunitSuite suite = { "/m10.10/xproc", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char *argv[])
{
#if !defined(_WIN32)
	/* xtc_xproc_spawn_entry re-execs THIS binary; the child must resolve the
	 * same names, so register them BEFORE the child hook, which runs the
	 * entry and _exit()s when this is a child launch. */
	(void)xtc_xproc_register_entry("root", child_root);
	(void)xtc_xproc_register_entry("sleeper_root", sleeper_root);
	(void)xtc_xproc_register_entry("kind_root", kind_child_root);
	(void)xtc_xproc_register_entry("fh_root", fh_root);
	(void)xtc_xproc_register_entry("ps_root", ps_child_root);
	(void)xtc_xproc_register_entry("cf_root", cf_child_root);
	g_cd_cb.handle_call = cd_call;
	g_cd_svr.cb = &g_cd_cb;
	(void)xtc_xproc_register_entry("cd_root", cd_child_root);
	(void)xtc_xproc_register_entry("cd_server_root", cd_server_root);
	(void)xtc_xproc_register_entry("bp_root", bp_child_root);
	(void)xtc_xproc_register_entry("fsk_root", fsk_child_root);
	(void)xtc_xproc_register_entry("fsb_root", fsb_child_root);
	(void)xtc_xproc_register_entry("rl_root", rl_child_root);
	(void)xtc_xproc_register_entry("edge_root", edge_noop_root);
	(void)xtc_xproc_register_entry("supk_root", supk_child_root);
	(void)xtc_xproc_register_entry("supko_root", supko_child_root);
	(void)xtc_xproc_register_entry("ce_stall_root", ce_stall_root);
	(void)xtc_xproc_register_entry("ce_core_root", ce_core_root);
	(void)xtc_xproc_register_entry("ce_fork_root", ce_fork_root);
	(void)xtc_xproc_register_entry("dr_root", dr_child_root);
	(void)xtc_xproc_register_entry("fp_root", fp_child_root);
	(void)xtc_xproc_register_entry("fc_root", fc_child_root);
	(void)xtc_xproc_register_entry("fce_root", fce_child_root);
	(void)xtc_xproc_register_entry("fcr_root", fcr_child_root);
	(void)xtc_xproc_register_entry("fs_root", fs_child_root);
	(void)xtc_xproc_register_entry("fse_root", fse_child_root);
	(void)xtc_xproc_register_entry("fm_root", fm_child_root);
	(void)xtc_xproc_register_entry("fo_root", fo_child_root);
	(void)xtc_xproc_register_entry("fq_root", fq_child_root);
	/* reports 26 and 28: the re-exec'd child must resolve these too. */
	(void)xtc_xproc_register_entry("orph_recv", orphan_recv_root);
	(void)xtc_xproc_register_entry("orph_thr", orphan_thread_root);
	(void)xtc_xproc_register_entry("orph_trap", orphan_trap_root);
	(void)xtc_xproc_register_entry("orph_stub", orphan_stubborn_root);
	(void)xtc_xproc_register_entry("fwd_root", fwd_child_root);
	(void)xtc_xproc_register_entry("bk_root", bodykill_child_root);
	/* The review's F1 case: a frame the child cannot receive must not
	 * end it.  (/frame_over_cap needs no entry: it spawns its child
	 * over xtc_osproc, with a direct function pointer.) */
	(void)xtc_xproc_register_entry("fl_root", fl_child_root);
	(void)xtc_xproc_register_entry("fr_root", fr_child_root);
	(void)xtc_xproc_register_entry("ffwd_root", ffwd_child_root);
	(void)xtc_xproc_register_entry("f8_root", f8_child_root);
	(void)xtc_xproc_register_entry("tb_root", tb_child_root);
	(void)xtc_xproc_win_child_maybe(argc, argv);
#else
	/* Report 27's cases spawn children here too (fd passing must work on
	 * Windows), so the same register-then-hook order applies. */
	(void)xtc_xproc_register_entry("wfp_root", wfp_child_root);
	(void)xtc_xproc_register_entry("wfs_root", wfs_child_root);
	(void)xtc_xproc_register_entry("wfc_root", wfc_child_root);
	(void)xtc_xproc_register_entry("wfo_root", wfo_child_root);
	(void)xtc_xproc_register_entry("wlv_root", wlv_child_root);
	(void)xtc_xproc_register_entry("wdm_root", wdm_child_root);
	(void)xtc_xproc_register_entry("wtf_root", wtf_child_root);
	(void)xtc_xproc_register_entry("weo_root", weo_child_root);
	(void)xtc_xproc_register_entry("wce_root", wce_child_root);
	(void)xtc_xproc_win_child_maybe(argc, argv);
#endif
	return munit_suite_main(&suite, NULL, argc, argv);
}
