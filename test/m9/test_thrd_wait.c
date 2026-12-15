/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m9/test_thrd_wait.c
 *	xtc_thrd_wait: a plain thread waits on fds and xtc_notify signals
 *	together.  A socket made readable wakes it; a signal from another
 *	thread wakes it and is consumed once; a stored signal returns at
 *	once; the timeout returns XTC_E_AGAIN; N signals to N waiters on
 *	one notify wake each exactly once; a signal goes to a parked fiber
 *	before a thread; a fiber caller and bad items are refused.  Last, a
 *	foreign thread completes an xtc_future a fiber awaits (report 21.7
 *	asks for both halves).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#if defined(__linux__)
#include <sched.h>     /* CPU_COUNT: /spawn */
#include <signal.h>    /* pthread_sigmask: /spawn */
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define sock_close close
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_async.h"
#include "xtc_future.h"
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_sim.h"
#include "xtc_sync.h"
#include "xtc_thread.h"

#define MS (1000LL * 1000)

/* A connected pair of loopback UDP sockets: a datagram sent on s[1]
 * makes s[0] readable.  Sockets, so the same test runs on Windows,
 * where xtc_thrd_wait takes SOCKETs. */
static void
sock_pair(sock_t s[2])
{
	struct sockaddr_in a;
	socklen_t len = sizeof a;
#if defined(_WIN32)
	WSADATA w;
	(void)WSAStartup(MAKEWORD(2, 2), &w);
#endif
	s[0] = socket(AF_INET, SOCK_DGRAM, 0);
	s[1] = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	munit_assert_int(bind(s[0], (struct sockaddr *)&a, sizeof a), ==, 0);
	munit_assert_int(getsockname(s[0], (struct sockaddr *)&a, &len), ==, 0);
	munit_assert_int(connect(s[1], (struct sockaddr *)&a, sizeof a), ==, 0);
}

static void
sleep_ms(int ms)
{
	(void)xtc_thrd_sleep_ns(ms * MS);
}

struct delayed {
	xtc_notify_t *n;
	sock_t fd;
	int has_fd;
	int ms;
};

static void *
signal_later(void *arg)
{
	struct delayed *d = arg;
	sleep_ms(d->ms);
	if (d->n != NULL)
		(void)xtc_notify_signal(d->n);
	if (d->has_fd)
		munit_assert_int((int)send(d->fd, "x", 1, 0), ==, 1);
	return NULL;
}

/* An fd made readable by another thread ends the wait; the notify item
 * stays unfired. */
static MunitResult
test_fd(const MunitParameter p[], void *d)
{
	xtc_notify_t *n;
	xtc_wait_item_t it[2];
	struct delayed dl;
	pthread_t th;
	sock_t pf[2];
	int ready = -1;
	int64_t t0;

	(void)p;
	(void)d;
	sock_pair(pf);
	munit_assert_int(xtc_notify_create(NULL, &n), ==, XTC_OK);
	memset(it, 0, sizeof it);
	it[0].kind = XTC_WAIT_FD;
	it[0].fd = (int)pf[0];
	it[0].events = XTC_IO_READABLE;
	it[1].kind = XTC_WAIT_NOTIFY;
	it[1].notify = n;
	dl.n = NULL;
	dl.fd = pf[1];
	dl.has_fd = 1;
	dl.ms = 20;
	munit_assert_int(pthread_create(&th, NULL, signal_later, &dl), ==, 0);
	t0 = xtc_clock_mono();
	munit_assert_int(xtc_thrd_wait(it, 2, 5000 * MS, &ready), ==, XTC_OK);
	munit_assert_llong(xtc_clock_mono() - t0, >=, 10 * MS);
	munit_assert_int(ready, ==, 1);
	munit_assert_uint(it[0].revents & XTC_IO_READABLE, !=, 0);
	munit_assert_uint(it[1].revents, ==, 0);
	(void)pthread_join(th, NULL);
	/* Level-checked: the byte is still there. */
	munit_assert_int(xtc_thrd_wait(it, 1, 0, &ready), ==, XTC_OK);
	(void)sock_close(pf[0]);
	(void)sock_close(pf[1]);
	xtc_notify_destroy(n);
	return MUNIT_OK;
}

/* A signal from another thread ends the wait and is consumed: the next
 * poll of the same notify finds nothing.  A stored signal returns at
 * once.  The timeout returns XTC_E_AGAIN. */
static MunitResult
test_notify(const MunitParameter p[], void *d)
{
	xtc_notify_t *n;
	xtc_wait_item_t it;
	struct delayed dl;
	pthread_t th;
	int ready = -1;
	int64_t t0;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(NULL, &n), ==, XTC_OK);
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = n;
	dl.n = n;
	dl.has_fd = 0;
	dl.ms = 20;
	munit_assert_int(pthread_create(&th, NULL, signal_later, &dl), ==, 0);
	munit_assert_int(xtc_thrd_wait(&it, 1, -1, &ready), ==, XTC_OK);
	munit_assert_int(ready, ==, 1);
	munit_assert_uint(it.revents, ==, 1);
	(void)pthread_join(th, NULL);
	munit_assert_int(xtc_thrd_wait(&it, 1, 0, &ready), ==, XTC_E_AGAIN);
	munit_assert_int(xtc_notify_wait(n, 0), ==, XTC_E_AGAIN);

	(void)xtc_notify_signal(n); /* stored */
	munit_assert_int(xtc_thrd_wait(&it, 1, -1, &ready), ==, XTC_OK);
	munit_assert_int(xtc_notify_wait(n, 0), ==, XTC_E_AGAIN);

	t0 = xtc_clock_mono();
	munit_assert_int(xtc_thrd_wait(&it, 1, 30 * MS, &ready), ==,
	    XTC_E_TIMEDOUT);
	munit_assert_llong(xtc_clock_mono() - t0, >=, 25 * MS);
	munit_assert_int(ready, ==, 0);
	xtc_notify_destroy(n);
	return MUNIT_OK;
}

/* N waiter threads on one notify, N signals: every waiter wakes, and no
 * signal is left over or lost.
 *
 * NB: the signals go out ONE AT A TIME, each after the previous waiter
 * woke.  A notify's stored signal is one flag, not a count, and
 * xtc_sync.h says so: a signal that finds no registered waiter sets the
 * flag, and a later signal before any wait collapses into it.  Waiters
 * register inside xtc_thrd_wait, after pthread_create has returned, so a
 * burst of N signals sent on a sleep's say-so reaches only the waiters
 * that happened to arrive, plus one from the flag.  One late waiter still
 * wakes, which is why that shape passed; two or more lose a wakeup, which
 * a loaded CI runner duly produced (g_woke 7 of 8).  Keeping one signal
 * outstanding at a time makes the case independent of when the waiters
 * register rather than merely sleeping longer, and still proves what it
 * set out to: each signal wakes exactly one waiter, and none is left
 * over.
 */
#define NW 8
static xtc_notify_t *g_n;
static int g_woke;

static void *
waiter(void *arg)
{
	xtc_wait_item_t it;
	(void)arg;
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = g_n;
	if (xtc_thrd_wait(&it, 1, 10000 * MS, NULL) == XTC_OK)
		(void)xtc_atomic_fetch_add_i32(&g_woke, 1, xtc_mo_seq_cst);
	return NULL;
}

static MunitResult
test_exactly_once(const MunitParameter p[], void *d)
{
	pthread_t th[NW];
	int i, r, spins;

	(void)p;
	(void)d;
	for (r = 0; r < 20; r++) {
		munit_assert_int(xtc_notify_create(NULL, &g_n), ==, XTC_OK);
		xtc_atomic_store_i32(&g_woke, 0, xtc_mo_seq_cst);
		for (i = 0; i < NW; i++)
			munit_assert_int(pthread_create(&th[i], NULL, waiter,
			                     NULL),
			    ==, 0);
		/* One signal, one wakeup, in step: with at most one signal
		 * outstanding the stored flag cannot swallow a second. */
		for (i = 0; i < NW; i++) {
			(void)xtc_notify_signal(g_n);
			for (spins = 0;
			     xtc_atomic_load_i32(&g_woke, xtc_mo_seq_cst) <= i;
			     spins++) {
				/* 10 s, the waiters' own timeout. */
				munit_assert_int(spins, <, 10000);
				sleep_ms(1);
			}
		}
		for (i = 0; i < NW; i++)
			(void)pthread_join(th[i], NULL);
		munit_assert_int(g_woke, ==, NW);
		munit_assert_int(xtc_notify_wait(g_n, 0), ==, XTC_E_AGAIN);
		xtc_notify_destroy(g_n);
	}
	return MUNIT_OK;
}

/* A parked fiber is served before a thread in xtc_thrd_wait: one
 * signal wakes the fiber, the second the thread. */
static int g_fiber_got, g_thread_got;
static xtc_loop_t *g_loop;

static void
fiber_waiter(void *arg)
{
	(void)arg;
	if (xtc_notify_wait(g_n, 5000 * MS) == XTC_OK)
		xtc_atomic_store_i32(&g_fiber_got, 1, xtc_mo_seq_cst);
}

static void *
thread_waiter(void *arg)
{
	xtc_wait_item_t it;
	(void)arg;
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = g_n;
	if (xtc_thrd_wait(&it, 1, 5000 * MS, NULL) == XTC_OK)
		xtc_atomic_store_i32(&g_thread_got, 1, xtc_mo_seq_cst);
	return NULL;
}

static void *
loop_thread(void *arg)
{
	(void)arg;
	(void)xtc_loop_run(g_loop);
	return NULL;
}

/* A fiber may not call it. */
static int g_fiber_rc;
static void
fiber_caller(void *arg)
{
	xtc_wait_item_t it;
	(void)arg;
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = g_n;
	g_fiber_rc = xtc_thrd_wait(&it, 1, 0, NULL);
}

static MunitResult
test_fiber_first(const MunitParameter p[], void *d)
{
	pthread_t lt, tt;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(NULL, &g_n), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&g_loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_loop, fiber_caller, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(g_loop, fiber_waiter, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&lt, NULL, loop_thread, NULL), ==, 0);
	sleep_ms(20); /* the fiber parks */
	munit_assert_int(pthread_create(&tt, NULL, thread_waiter, NULL), ==, 0);
	sleep_ms(20); /* the thread waits */
	(void)xtc_notify_signal(g_n);
	sleep_ms(20);
	munit_assert_int(xtc_atomic_load_i32(&g_fiber_got, xtc_mo_seq_cst), ==,
	    1);
	munit_assert_int(xtc_atomic_load_i32(&g_thread_got, xtc_mo_seq_cst), ==,
	    0);
	(void)xtc_notify_signal(g_n);
	(void)pthread_join(tt, NULL);
	(void)pthread_join(lt, NULL);
	munit_assert_int(g_thread_got, ==, 1);
	munit_assert_int(g_fiber_rc, ==, XTC_E_STATE);
	xtc_loop_destroy(g_loop);
	xtc_notify_destroy(g_n);
	return MUNIT_OK;
}

static MunitResult
test_inval(const MunitParameter p[], void *d)
{
	xtc_wait_item_t it;

	(void)p;
	(void)d;
	memset(&it, 0, sizeof it);
	munit_assert_int(xtc_thrd_wait(NULL, 1, 0, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thrd_wait(&it, 0, 0, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_thrd_wait(&it, 1, 0, NULL), ==, XTC_E_INVAL);
	it.kind = XTC_WAIT_FD;
	it.fd = 0;
	munit_assert_int(xtc_thrd_wait(&it, 1, 0, NULL), ==, XTC_E_INVAL);
	it.kind = XTC_WAIT_NOTIFY;
	munit_assert_int(xtc_thrd_wait(&it, 1, 0, NULL), ==, XTC_E_INVAL);
	return MUNIT_OK;
}

/* A foreign thread completes a future a fiber awaits (xtc_promise_set
 * may be called from any thread): the fiber wakes with the value. */
struct fset {
	xtc_promise_t *pr;
};
static intptr_t g_fut_val;

static void *
foreign_setter(void *arg)
{
	struct fset *f = arg;
	sleep_ms(20);
	(void)xtc_promise_set(f->pr, 4242, XTC_OK);
	return NULL;
}

static xtc_future_t *g_fut;
static void
fut_awaiter(void *arg)
{
	intptr_t v = 0;
	(void)arg;
	if (xtc_future_await(g_fut, &v) == XTC_OK)
		g_fut_val = v;
}

static MunitResult
test_foreign_promise(const MunitParameter p[], void *d)
{
	struct fset f;
	pthread_t th;
	xtc_loop_t *loop;

	(void)p;
	(void)d;
	munit_assert_int(xtc_future_create(&f.pr, &g_fut), ==, XTC_OK);
	munit_assert_int(xtc_loop_create(&loop), ==, XTC_OK);
	munit_assert_int(xtc_proc_spawn(loop, fut_awaiter, NULL, NULL, NULL),
	    ==, XTC_OK);
	munit_assert_int(pthread_create(&th, NULL, foreign_setter, &f), ==, 0);
	munit_assert_int(xtc_loop_run(loop), ==, XTC_OK);
	(void)pthread_join(th, NULL);
	munit_assert_llong((long long)g_fut_val, ==, 4242);
	xtc_loop_destroy(loop);
	return MUNIT_OK;
}

/*
 * A timeout keeps sub-millisecond precision on Linux and FreeBSD (ppoll
 * with high-resolution timers): a 100 us wait returns well before a
 * whole millisecond.  illumos's ppoll sleeps to the 1 ms clock tick, and
 * the other platforms round up to whole milliseconds, which the man page
 * says.
 */
static MunitResult
test_timeout_ns(const MunitParameter p[], void *d)
{
	xtc_notify_t *n;
	xtc_wait_item_t it;
	int64_t t0, el, best = INT64_MAX;
	int i;

	(void)p;
	(void)d;
	munit_assert_int(xtc_notify_create(NULL, &n), ==, XTC_OK);
	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = n;
	for (i = 0; i < 10; i++) {
		t0 = xtc_clock_mono();
		munit_assert_int(xtc_thrd_wait(&it, 1, 100 * 1000, NULL), ==,
		    XTC_E_TIMEDOUT);
		el = xtc_clock_mono() - t0;
		munit_assert_llong((long long)el, >=, 100 * 1000);
		if (el < best)
			best = el;
	}
	xtc_notify_destroy(n);
	fprintf(stderr, "  100 us wait: best %lld us\n",
	    (long long)(best / 1000));
#if defined(__linux__) || defined(__FreeBSD__)
	munit_assert_llong((long long)best, <, 900 * 1000);
#endif
	return MUNIT_OK;
}

/*
 * During a simulation run on another thread, with the virtual clock
 * frozen, a device thread's timeout still passes in real time: the wait
 * is outside the seed.
 */
struct sim_tw {
	xtc_notify_t *n;
	int rc;
	int64_t el;
};

/* Host time in ns, past the simulator's virtual clock.  On Windows this
 * is QueryPerformanceCounter, as the library's own host clock is:
 * GetTickCount64 steps by 15-16 ms, so a correct 50 ms wait can read as
 * 47 ms. */
static int64_t
host_ns(void)
{
#if defined(_WIN32)
	LARGE_INTEGER c, f;
	(void)QueryPerformanceCounter(&c);
	(void)QueryPerformanceFrequency(&f);
	return (int64_t)(c.QuadPart / f.QuadPart) * 1000000000LL +
	    (int64_t)(c.QuadPart % f.QuadPart) * 1000000000LL / f.QuadPart;
#else
	struct timespec t;
	(void)clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
#endif
}

static void *
sim_device(void *arg)
{
	struct sim_tw *s = arg;
	xtc_wait_item_t it;
	int64_t t0;

	memset(&it, 0, sizeof it);
	it.kind = XTC_WAIT_NOTIFY;
	it.notify = s->n;
	t0 = host_ns();
	s->rc = xtc_thrd_wait(&it, 1, 50 * MS, NULL);
	s->el = host_ns() - t0;
	return NULL;
}

static MunitResult
test_sim_clock(const MunitParameter p[], void *d)
{
	struct sim_tw s;
	pthread_t th;

	(void)p;
	(void)d;
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_notify_create(NULL, &s.n), ==, XTC_OK);
	xtc_sim_activate(7);
	xtc_sim_clock_enable(1000);
	munit_assert_int(pthread_create(&th, NULL, sim_device, &s), ==, 0);
	(void)pthread_join(th, NULL);
	xtc_sim_clock_disable();
	xtc_sim_deactivate();
	xtc_notify_destroy(s.n);
	munit_assert_int(s.rc, ==, XTC_E_TIMEDOUT);
	munit_assert_llong((long long)s.el, >=, 50 * MS);
	munit_assert_llong((long long)s.el, <, 2000 * MS);
	return MUNIT_OK;
}

/*
 * xtc_thread_spawn (2.9): the thread runs fn after its set-up, carries a
 * registered identity, opens the fault signals, and takes its pin; a
 * placement it cannot take fails the spawn with fn never run; a join
 * with a bound that runs out leaves the handle joinable.
 */
struct spawn_seen {
	xtc_notify_t *go;     /* fn waits for it, so a bounded join times out */
	int ran;
	int fault_open;       /* SIGSEGV unblocked on the thread */
	int ncpu;             /* CPUs in its mask, -1 unknown */
	int64_t sent;         /* XTC_OK when its xtc_send carried a pid */
};

static void
spawn_body(void *user)
{
	struct spawn_seen *s = user;
#if defined(__linux__)
	cpu_set_t m;
	sigset_t ss;

	CPU_ZERO(&m);
	s->ncpu = pthread_getaffinity_np(pthread_self(), sizeof m, &m) == 0 ?
	    CPU_COUNT(&m) : -1;
	s->fault_open = pthread_sigmask(SIG_BLOCK, NULL, &ss) == 0 &&
	    !sigismember(&ss, SIGSEGV);
#else
	s->ncpu = -1;
	s->fault_open = 1;
#endif
	s->ran = 1;
	if (s->go != NULL) {
		xtc_wait_item_t it;

		memset(&it, 0, sizeof it);
		it.kind = XTC_WAIT_NOTIFY;
		it.notify = s->go;
		(void)xtc_thrd_wait(&it, 1, XTC_FOREVER, NULL);
	}
}

static MunitResult
test_spawn(const MunitParameter p[], void *d)
{
	xtc_thread_opts_t o = XTC_THREAD_OPTS_INIT;
	struct spawn_seen s;
	xtc_thread_t *t = NULL;
	int bad = 1 << 20, cpu = -1, n;
	xtc_topology_cpu_t topo[1];

	(void)p;
	(void)d;
	munit_assert_int(xtc_thread_spawn(NULL, NULL, NULL, &t), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_thread_spawn(NULL, spawn_body, &s, NULL), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_thread_join(NULL, XTC_FOREVER), ==, XTC_E_INVAL);
	o.n_cpus = 1;   /* cpus NULL */
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==,
	    XTC_E_INVAL);
	o.n_cpus = 0;
	o.qos = 9;
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==,
	    XTC_E_INVAL);
	o.qos = XTC_QOS_DEFAULT;

	/* A placement the thread cannot take: fn never runs.  macOS cannot
	 * pin at all. */
	memset(&s, 0, sizeof s);
	o.cpus = &bad;
	o.n_cpus = 1;
#if defined(__APPLE__)
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==,
	    XTC_E_NOSYS);
#else
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==,
	    XTC_E_INVAL);
#endif
	o.cpus = NULL;
	o.n_cpus = 0;
	o.sched = 7;
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==,
	    XTC_E_INVAL);
	munit_assert_int(s.ran, ==, 0);
	o.sched = XTC_THREAD_SCHED_NORMAL;

	/* A placed thread: one CPU, a name, and a bounded join that runs out
	 * while fn waits, then a join that frees it. */
	topo[0].size = sizeof topo[0];
	if ((n = xtc_topology(topo, 1)) >= 1)
		cpu = topo[0].cpu;
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_notify_create(NULL, &s.go), ==, XTC_OK);
	o.name = "spawned";
	if (cpu >= 0) {
		o.cpus = &cpu;
		o.n_cpus = 1;
	}
	t = NULL;
	munit_assert_int(xtc_thread_spawn(&o, spawn_body, &s, &t), ==, XTC_OK);
	munit_assert_not_null(t);
	munit_assert_int(xtc_thread_join(t, XTC_NOWAIT), ==, XTC_E_TIMEDOUT);
	munit_assert_int(xtc_thread_join(t, 20 * MS), ==, XTC_E_TIMEDOUT);
	munit_assert_int(xtc_notify_signal(s.go), ==, XTC_OK);
	munit_assert_int(xtc_thread_join(t, XTC_FOREVER), ==, XTC_OK);
	xtc_notify_destroy(s.go);
	munit_assert_int(s.ran, ==, 1);
	munit_assert_int(s.fault_open, ==, 1);
#if defined(__linux__)
	if (cpu >= 0)
		munit_assert_int(s.ncpu, ==, 1);
#endif
	/* NULL opts: every default, and a join with any negative bound waits. */
	memset(&s, 0, sizeof s);
	munit_assert_int(xtc_thread_spawn(NULL, spawn_body, &s, &t), ==,
	    XTC_OK);
	munit_assert_int(xtc_thread_join(t, -5), ==, XTC_OK);
	munit_assert_int(s.ran, ==, 1);
	return MUNIT_OK;
}

static MunitTest tests[] = { { "/fd", test_fd, NULL, NULL,
	                         MUNIT_TEST_OPTION_NONE, NULL },
	{ "/notify", test_notify, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/exactly_once", test_exactly_once, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/fiber_first", test_fiber_first, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/inval", test_inval, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/foreign_promise", test_foreign_promise, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/timeout_ns", test_timeout_ns, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/sim_clock", test_sim_clock, NULL, NULL, MUNIT_TEST_OPTION_NONE,
	    NULL },
	{ "/spawn", test_spawn, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL } };
static const MunitSuite suite = { "/m9/thrd_wait", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int
main(int argc, char *argv[])
{
	return munit_suite_main(&suite, NULL, argc, argv);
}
