/*
 * test_thread_sigmask.c -- libxtc runtime threads must not steal a
 * process-directed signal (carrier SIGCHLD-to-scheduler bug, 2026-07).
 *
 * A process-directed signal (kill(getpid(), SIG)) is delivered to ANY
 * one thread whose mask does not block it.  If libxtc's scheduler /
 * loop / worker / blocking-pool / detector threads inherited the
 * creator's (permissive) mask, such a signal could land on one of them
 * -- where the embedder's per-thread state (e.g. PostgreSQL's
 * MyProcPid) is absent -- instead of the thread the embedder designated
 * to handle it.
 *
 * libxtc now creates every thread with all signals blocked
 * (__os_pthread_create_masked, used by __os_thread_create and the two
 * raw-pthread call sites).  This test proves it: the main thread is the
 * ONLY thread with SIGUSR1 unblocked; it stands up a multi-loop
 * executor (spawning worker threads) plus the blocking pool, sends
 * itself a process-directed SIGUSR1 many times, and asserts EVERY
 * delivery was handled on the main thread -- never on a libxtc thread.
 *
 * STATUS (2026-07): RESOLVED and gating.  Root cause was the ucontext
 * substrate restoring a fiber's captured (possibly permissive)
 * uc_sigmask onto a runtime thread on every swapcontext.  Fixed in
 * coro_uctx.c (fiber uc_sigmask blocks process-directed signals but
 * exempts SIGVTALRM/SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT so preemption
 * and R1 fault containment still work) plus a child-side mask reset in
 * xtc_osproc after fork.  0 deliveries to a libxtc thread, 20/20 under
 * load; fault containment + fork/exec + preemption all still pass.
 */

#include "coro_select.h"   /* XTC_CORO_FCTX: the macOS ucontext skip */
#include "xtc.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_blocking.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define N_LOOPS   4
#define N_SIG     200

static pthread_t   g_main_tid;
static int g_on_main;  /* SIGUSR1s handled on the main thread */
static int g_on_other; /* SIGUSR1s handled on ANY other thread (bug!) */

static void
usr1_handler(int sig)
{
	(void)sig;
	/* pthread_self / pthread_equal are not async-signal-safe in the
	 * strict letter of POSIX, but pthread_equal is a pure comparison in
	 * practice and this is a test; record which thread took the signal. */
	if (pthread_equal(pthread_self(), g_main_tid))
		xtc_atomic_fetch_add_i32(&g_on_main, 1, xtc_mo_seq_cst);
	else
		xtc_atomic_fetch_add_i32(&g_on_other, 1, xtc_mo_seq_cst);
}

/* A blocking-pool job (forces the pool threads to exist + be busy). */
static int
blk_job(void *arg)
{
	(void)arg;
	struct timespec ts = { 0, 200 * 1000 };   /* 200us */
	nanosleep(&ts, NULL);
	return 0;
}

/* A worker proc that just yields for a while so the executor's worker
 * threads are alive and cycling when the signals arrive. */
static void
spin(void *arg)
{
	int i;
	(void)arg;
	for (i = 0; i < 100000; i++)
		xtc_yield();
}

static xtc_exec_t *g_e;
static void *
exec_thread(void *arg)
{
	sigset_t all;
	(void)arg;
	/* This helper thread is created by the TEST (a raw pthread_create),
	 * so it inherits main's mask where SIGUSR1 is unblocked.  Block
	 * everything here so ONLY main can take the process-directed signal;
	 * that isolates the property under test to libxtc's OWN threads
	 * (the workers/pool/detector xtc_exec_run spawns via
	 * __os_thread_create). */
	sigfillset(&all);
	(void)pthread_sigmask(SIG_SETMASK, &all, NULL);
	(void)xtc_exec_run(g_e);
	return NULL;
}

int
main(void)
{
	struct sigaction sa;
	sigset_t only_usr1, prev;
	pthread_t th;
	int i;

	g_main_tid = pthread_self();

	/* Install the handler and ensure ONLY the main thread has SIGUSR1
	 * unblocked.  We block SIGUSR1 process-wide first, then unblock it
	 * on just this (main) thread -- so if any libxtc thread wrongly has
	 * it unblocked (inherited mask), the kernel could deliver there. */
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = usr1_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);

	sigemptyset(&only_usr1);
	sigaddset(&only_usr1, SIGUSR1);
	/* Block SIGUSR1 on the main thread while we spawn everything, so
	 * any thread created now inherits it BLOCKED (which is what we
	 * want) -- and, critically, tests that libxtc ALSO blocks it even
	 * if the creator had left it unblocked.  To exercise the inherited-
	 * mask path we UNBLOCK it on main here (the permissive creator
	 * mask), then rely on libxtc to block it on its own threads. */
	pthread_sigmask(SIG_UNBLOCK, &only_usr1, &prev);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &g_e) != XTC_OK) {
		fprintf(stderr, "SKIP: exec_init failed\n");
		return 77;
	}
	xtc_exec_set_service_mode(g_e, 1);
	for (i = 0; i < N_LOOPS; i++)
		(void)xtc_proc_spawn(xtc_exec_loop(g_e, i), spin, NULL,
		    NULL, NULL);
	if (pthread_create(&th, NULL, exec_thread, NULL) != 0) {
		fprintf(stderr, "SKIP: exec thread create failed\n");
		return 77;
	}

	/* Kick the blocking pool so its threads exist too. */
	for (i = 0; i < N_LOOPS; i++)
		(void)xtc_blocking_run(blk_job, NULL, NULL);

	/* Give the worker + pool threads time to be alive and cycling. */
	{ struct timespec ts = { 0, 50 * 1000 * 1000 }; nanosleep(&ts, NULL); }

	/* Fire many PROCESS-directed SIGUSR1s.  With libxtc's threads all
	 * masked, every one must be delivered to the main thread (the only
	 * thread with SIGUSR1 unblocked). */
	for (i = 0; i < N_SIG; i++) {
		kill(getpid(), SIGUSR1);
		{ struct timespec ts = { 0, 100 * 1000 }; nanosleep(&ts, NULL); }
	}

	(void)xtc_exec_stop(g_e);
	(void)pthread_join(th, NULL);
	xtc_exec_destroy(g_e);

	{
		int m = xtc_atomic_load_i32(&g_on_main, xtc_mo_seq_cst),
		    o = xtc_atomic_load_i32(&g_on_other, xtc_mo_seq_cst);
		printf("SIGUSR1: %d on main, %d on other threads\n", m, o);
		if (o != 0) {
			printf("FAIL: %d process-directed signal(s) landed on a "
			    "libxtc runtime thread -- a runtime thread inherited "
			    "an unblocked mask\n", o);
			return 1;
		}
		if (m == 0) {
			/* Nothing took any of the signals: they are blocked
			 * in the main thread too, which only something that
			 * sets another thread's mask can do. */
#if defined(__APPLE__) && !defined(XTC_CORO_FCTX)
			printf("SKIP: this build switches fibers with "
			    "swapcontext, which on macOS sets every thread's "
			    "signal mask at each switch, so SIGUSR1 is blocked "
			    "in the main thread as well (KNOWN_ISSUES.md)\n");
			return 77;
#else
			printf("FAIL: none of %d process-directed SIGUSR1s was "
			    "delivered: the main thread's mask was changed "
			    "from another thread\n", N_SIG);
			return 1;
#endif
		}
		printf("OK: all %d process-directed SIGUSR1s handled on the "
		    "designated (main) thread; no libxtc thread stole one\n", m);
	}
	return 0;
}
