/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_futex.c
 *	Wait on, and wake, a 32-bit word: the futex shape, on every
 *	platform.  __os_futex_wait sleeps while *addr == expect, and
 *	__os_futex_wake wakes threads sleeping on addr.  Neither takes a
 *	lock on the fast path where the platform has a native call:
 *
 *	  Linux    futex(2) FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE
 *	  FreeBSD  _umtx_op(2) UMTX_OP_WAIT_UINT_PRIVATE / UMTX_OP_WAKE_PRIVATE
 *	  Windows  WaitOnAddress / WakeByAddressSingle / WakeByAddressAll
 *	           (Synchronization.lib)
 *	  others   a table of 64 mutex + condvar buckets hashed by address
 *	           (macOS, illumos, the other BSDs, AIX).  A waiter checks
 *	           the word under its bucket's mutex and a waker takes the
 *	           same mutex before it broadcasts, so a store followed by a
 *	           wake cannot slip between a waiter's check and its sleep.
 *
 *	The contract is the futex one: a wait may return early (a signal,
 *	a spurious wake, another word in the same bucket), so the caller
 *	re-tests its condition in a loop.  The waker must store the new
 *	value BEFORE it calls __os_futex_wake.
 */

#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include "xtc_int.h"

#include <errno.h>
#include <limits.h>

#if defined(__linux__)
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
/*
 * The two futex(2) operations, by their kernel ABI values, rather than
 * from <linux/futex.h>: a musl toolchain without kernel headers (the
 * musl-gcc wrapper) has no such header, and these values are fixed.
 */
#ifndef FUTEX_WAIT_PRIVATE
#define FUTEX_WAIT_PRIVATE (0 | 128)
#endif
#ifndef FUTEX_WAKE_PRIVATE
#define FUTEX_WAKE_PRIVATE (1 | 128)
#endif
#elif defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/umtx.h>
#include <time.h>
#elif defined(_WIN32)
#include <windows.h>
#if defined(_MSC_VER)
#pragma comment(lib, "synchronization.lib")
#endif
#else
#include <pthread.h>
#include <time.h>
#define FUTEX_BUCKETS 64
/* The absolute deadline every timed plain-thread wait takes (sim.c):
 * no wall-clock read on a sim-reachable path. */
int __xtc_sim_cond_deadline(int64_t timeout_ns, struct timespec *ts);
#endif

#if defined(__linux__) || defined(__FreeBSD__)
/* A relative timeout of ns (>= 0) as a timespec. */
static void
futex_rel_ts(int64_t ns, struct timespec *ts)
{
	ts->tv_sec = (time_t)(ns / 1000000000LL);
	ts->tv_nsec = (long)(ns % 1000000000LL);
}
#endif

#if !defined(__linux__) && !defined(__FreeBSD__) && !defined(_WIN32)
static struct futex_bucket {
	pthread_mutex_t m;
	pthread_cond_t cv;
} g_futex_buckets[FUTEX_BUCKETS];
static pthread_once_t g_futex_once = PTHREAD_ONCE_INIT;

static void
futex_buckets_init(void)
{
	int i;

	for (i = 0; i < FUTEX_BUCKETS; i++) {
		(void)pthread_mutex_init(&g_futex_buckets[i].m, NULL);
		(void)pthread_cond_init(&g_futex_buckets[i].cv, NULL);
	}
}

static struct futex_bucket *
futex_bucket(const uint32_t *addr)
{
	uintptr_t a = (uintptr_t)addr;

	(void)pthread_once(&g_futex_once, futex_buckets_init);
	return &g_futex_buckets[((a >> 2) ^ (a >> 9)) % FUTEX_BUCKETS];
}
#endif

/*
 * Sleep while *addr == expect, for at most timeout_ns (< 0: no limit).
 * Returns XTC_OK when woken, when *addr already differed, or on a
 * spurious wake, and XTC_E_AGAIN when the timeout passed.  The caller
 * loops on its own condition either way.
 *
 * PUBLIC: int __os_futex_wait __P((uint32_t *, uint32_t, int64_t));
 */
int
__os_futex_wait(uint32_t *addr, uint32_t expect, int64_t timeout_ns)
{
#if defined(__linux__)
	struct timespec ts, *tp = NULL;

	if (timeout_ns >= 0) {
		futex_rel_ts(timeout_ns, &ts);
		tp = &ts;
	}
	if (syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expect, tp, NULL, 0) ==
	    0)
		return XTC_OK;
	return errno == ETIMEDOUT ? XTC_E_AGAIN : XTC_OK;
#elif defined(__FreeBSD__)
	struct timespec ts;
	void *tsz = NULL, *tp = NULL;

	if (timeout_ns >= 0) {
		futex_rel_ts(timeout_ns, &ts);
		tsz = (void *)(uintptr_t)sizeof ts;
		tp = &ts;
	}
	if (_umtx_op(addr, UMTX_OP_WAIT_UINT_PRIVATE, expect, tsz, tp) == 0)
		return XTC_OK;
	return errno == ETIMEDOUT ? XTC_E_AGAIN : XTC_OK;
#elif defined(_WIN32)
	DWORD ms = INFINITE;

	if (timeout_ns >= 0) {
		int64_t m = (timeout_ns + 999999) / 1000000;
		ms = m >= (int64_t)INFINITE ? INFINITE - 1 : (DWORD)m;
	}
	if (WaitOnAddress(addr, &expect, sizeof expect, ms))
		return XTC_OK;
	return GetLastError() == ERROR_TIMEOUT ? XTC_E_AGAIN : XTC_OK;
#else
	struct futex_bucket *b = futex_bucket(addr);
	struct timespec ts;
	int rc = XTC_OK;

	(void)pthread_mutex_lock(&b->m);
	if (xtc_atomic_load_u32(addr, xtc_mo_seq_cst) == expect) {
		if (timeout_ns < 0) {
			(void)pthread_cond_wait(&b->cv, &b->m);
		} else {
			(void)__xtc_sim_cond_deadline(timeout_ns, &ts);
			if (pthread_cond_timedwait(&b->cv, &b->m, &ts) ==
			    ETIMEDOUT)
				rc = XTC_E_AGAIN;
		}
	}
	(void)pthread_mutex_unlock(&b->m);
	return rc;
#endif
}

/*
 * Wake up to n threads sleeping on addr (n == INT_MAX: all of them).
 * Store the new value first.  The bucket fallback wakes every sleeper
 * of the bucket; each re-tests its word.
 *
 * PUBLIC: void __os_futex_wake __P((uint32_t *, int));
 */
void
__os_futex_wake(uint32_t *addr, int n)
{
#if defined(__linux__)
	(void)syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
#elif defined(__FreeBSD__)
	(void)_umtx_op(addr, UMTX_OP_WAKE_PRIVATE, n, NULL, NULL);
#elif defined(_WIN32)
	if (n == 1)
		WakeByAddressSingle(addr);
	else
		WakeByAddressAll(addr);
#else
	struct futex_bucket *b = futex_bucket(addr);

	(void)n;
	(void)pthread_mutex_lock(&b->m);
	(void)pthread_cond_broadcast(&b->cv);
	(void)pthread_mutex_unlock(&b->m);
#endif
}
