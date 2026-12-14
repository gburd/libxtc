/*-
 * Copyright (c) 2026, The XTC Project
 *
 * Use of this source code is governed by the ISC License.
 *
 * src/xtc_strerror.c
 *	Stable English descriptions of XTC_E_* codes.
 *	The text is part of the API contract for log-message
 *	stability (PLAN.md (S)18.7); changes follow the same
 *	deprecation lifecycle as function signatures.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>  /* snprintf */
#include <string.h> /* strerror_r / strerror_s */

#include "xtc.h"
#include "os_alloc.h"
#include "os_time.h"
#include "os_atomic.h"
#include "os_thread.h"   /* XTC_THREAD_LOCAL */
#include "os_sharp.h"
#include "os_cpu.h"      /* CPU/NUMA topology, exposed as xtc_* below */
#include "sim_int.h"     /* __xtc_sim_active: xtc_cpu_quota under a run */

/*
 * The largest errno the band carries.  Every platform's errno values are
 * far below it; a larger value would leave int's range near INT_MIN.
 */
#define XTC_SYS_ERRNO_MAX 65535

/*
 * PUBLIC: int xtc_err_errno __P((int));
 */
int
xtc_err_errno(int rc)
{
	if (rc > XTC_E_SYS_BASE || rc < XTC_E_SYS(XTC_SYS_ERRNO_MAX))
		return 0;
	return XTC_E_SYS_BASE - rc; /* rc == XTC_E_SYS_BASE is errno 0 */
}

/*
 * PUBLIC: int xtc_err_from_errno __P((int));
 */
int
xtc_err_from_errno(int e)
{
	if (e < 0) {
		if (e < -XTC_SYS_ERRNO_MAX)
			return XTC_E_INTERNAL;
		e = -e;
	}
	if (e == 0)
		return XTC_OK;
	if (e > XTC_SYS_ERRNO_MAX)
		return XTC_E_INTERNAL;
	return XTC_E_SYS(e);
}

/*
 * The C library's text for errno `e`, written into buf.  Thread-safe:
 * strerror_r (POSIX) or strerror_s (Windows CRT), never strerror.
 * glibc with _GNU_SOURCE declares the GNU strerror_r, which returns a
 * pointer that may not be buf; every other libc has the XSI form, which
 * fills buf and returns 0.
 */
static void
__sys_strerror(int e, char *buf, size_t n)
{
#if defined(_WIN32)
	if (strerror_s(buf, n, e) != 0)
		buf[0] = '\0';
#elif defined(__GLIBC__) && defined(_GNU_SOURCE)
	const char *m = strerror_r(e, buf, n);
	if (m != buf)
		(void)__os_strlcpy(buf, m != NULL ? m : "", n);
#else
	if (strerror_r(e, buf, n) != 0)
		buf[0] = '\0';
#endif
	if (buf[0] == '\0')
		(void)snprintf(buf, n, "errno %d", e);
}

/*
 * "system error: <text>" for a code in the band, in a per-thread buffer:
 * the pointer stays valid until this thread's next xtc_strerror.
 */
static XTC_THREAD_LOCAL char xtc_strerror_buf[128];

static const char *
__strerror_sys(int e)
{
	static const char pfx[] = "system error: ";
	(void)__os_strlcpy(xtc_strerror_buf, pfx, sizeof xtc_strerror_buf);
	__sys_strerror(e, xtc_strerror_buf + sizeof pfx - 1,
	    sizeof xtc_strerror_buf - (sizeof pfx - 1));
	return xtc_strerror_buf;
}

/*
 * PUBLIC: int xtc_err_is_timeout __P((int));
 */
int
xtc_err_is_timeout(int rc)
{
	return rc == XTC_E_TIMEDOUT || rc == XTC_E_AGAIN;
}

/*
 * PUBLIC: const char *xtc_strerror __P((int));
 */
const char *
xtc_strerror(int e)
{
	int sys = xtc_err_errno(e);
	if (sys != 0)
		return __strerror_sys(sys);
	switch ((xtc_err_t)e) {
	case XTC_OK:		return "ok";
	case XTC_E_INVAL:	return "invalid argument";
	case XTC_E_NOMEM:	return "out of memory";
	case XTC_E_NOSYS:	return "not implemented on this platform";
	case XTC_E_RANGE:	return "numeric out of range";
	case XTC_E_AGAIN:	return "resource temporarily unavailable";
	case XTC_E_INTERNAL:	return "internal invariant violation";
	case XTC_E_RESOURCE:	return "resource cap reached";
	case XTC_E_DEADLK:	return "deadlock victim";
	case XTC_E_VERSION:	return "version mismatch";
	case XTC_E_ABORTED:	return "operation aborted";
	case XTC_E_NOTFOUND:	return "requested item does not exist";
	case XTC_E_IO:		return "I/O error";
	case XTC_E_EXIST:	return "already exists";
	case XTC_E_STATE:	return "not allowed in this state or context";
	case XTC_E_TIMEDOUT:	return "timed out";
	case XTC_E_CLOSED:	return "closed";
	}
	return "unknown";
}

/*
 * Public deallocation entry point for buffers libxtc hands the caller
 * to own (xtc_recv / xtc_net_recv_frame / xtc_osproc_call / xtc_svr_call
 * results, etc.).  A thin wrapper over the library allocator so the
 * caller need not (and must not) reach the internal __os_free directly.
 * NULL is a no-op.  Declared in xtc.h (the umbrella public header).
 */
void
xtc_free(void *p)
{
	__os_free(p);
}

void *
xtc_malloc(size_t size)
{
	void *p = NULL;
	if (__os_malloc(size, &p) != XTC_OK)
		return NULL;
	return p;
}

void *
xtc_calloc(size_t n, size_t size)
{
	void *p = NULL;
	if (__os_calloc(n, size, &p) != XTC_OK)
		return NULL;
	return p;
}

void *
xtc_realloc(void *p, size_t size)
{
	void *q = NULL;
	if (__os_realloc(p, size, &q) != XTC_OK)
		return NULL;
	return q;
}

void *
xtc_aligned_alloc(size_t align, size_t size)
{
	void *p = NULL;
	if (__os_aligned_alloc(align, size, &p) != XTC_OK)
		return NULL;
	return p;
}

void
xtc_aligned_free(void *p)
{
	__os_aligned_free(p);
}

int64_t
xtc_clock_mono(void)
{
	int64_t ns = 0;
	(void)__os_clock_mono(&ns);
	return ns;
}

int64_t
xtc_clock_real(void)
{
	int64_t ns = 0;
	(void)__os_clock_real(&ns);
	return ns;
}

/* XTC_OK; XTC_E_INVAL (no sleep) for ns < 0; XTC_E_INTERNAL if the
 * OS sleep fails other than by EINTR (which resumes).  xtc_free(3). */
int
xtc_thrd_sleep_ns(int64_t ns)
{
	return __os_sleep_ns(ns);
}

int64_t
xtc_atomic_i64_load(const int64_t *p)
{
	return __os_atomic_load_i64((int64_t *)p);
}

int64_t
xtc_atomic_i64_add(int64_t *p, int64_t delta)
{
	return __os_atomic_fetch_add_i64(p, delta);
}

/*
 * Per-thread return buffer for xtc_env_get: the value is copied here
 * under the environment lock so the pointer cannot be invalidated by a
 * setenv from another thread.  Valid until the next xtc_env_get on the
 * same thread.  1024 bytes covers PATH-sized values; longer values are
 * truncated (still NUL-terminated).
 */
static XTC_THREAD_LOCAL char xtc_env_buf[1024];

const char *
xtc_env_get(const char *name)
{
	if (__os_env_get(name, xtc_env_buf, sizeof xtc_env_buf) != XTC_OK)
		return NULL;
	return xtc_env_buf;
}

int
xtc_env_set(const char *name, const char *value, int overwrite)
{
	return __os_env_set(name, value, overwrite);
}

uint64_t
xtc_rand_u64(void)
{
	return __os_rand_u64();
}

void
xtc_rand_seed(uint64_t seed)
{
	__os_rand_seed(seed);
}

size_t
xtc_strlcpy(char *dst, const char *src, size_t dstsize)
{
	return __os_strlcpy(dst, src, dstsize);
}

size_t
xtc_strlcat(char *dst, const char *src, size_t dstsize)
{
	return __os_strlcat(dst, src, dstsize);
}

/*
 * CPU / NUMA topology, and the memory cap.
 *
 * Public names for the queries a consumer needs when it wants to shard
 * state per core or per NUMA node (a buffer pool, a partitioned index, a
 * per-core free list), or to size a cache against the memory it may
 * actually use.  These exist because AGENTS.md rule 3 says a consumer
 * must use only the public xtc_* surface: before this,
 * examples/06_sqlxtc reached into the internal __os_ncpus /
 * __os_numa_node_of_cpu, which is exactly the "if a consumer needs a
 * primitive, add the public xtc_* for it" case.  xtc_mem_max joined them
 * for the same reason: the example's buffer pool was sized from the
 * store alone and so could choose a pool larger than the cgroup it runs
 * in, and __os_mem_max -- which already consults cgroup v2's memory.max
 * -- was not reachable from a consumer.
 *
 * All are cheap, cached queries and safe to call from any thread.
 * xtc_numa_nnodes() returns 1 on a non-NUMA (or unqueryable) system, and
 * xtc_numa_node_of_cpu() returns 0 there -- so a caller can always shard
 * by the returned node without special-casing.
 */
int
xtc_ncpus(void)
{
	return __os_ncpus();
}

int
xtc_numa_nnodes(void)
{
	return __os_numa_nnodes();
}

int
xtc_numa_node_of_cpu(int cpu)
{
	return __os_numa_node_of_cpu(cpu);
}

int
xtc_numa_current_node(void)
{
	return __os_numa_current_node();
}

int64_t
xtc_mem_max(void)
{
	return __os_mem_max();
}

int
xtc_mem_avail(int64_t *out_bytes)
{
	return (int)__os_mem_avail(out_bytes);
}

/*
 * PUBLIC: int xtc_cpu_quota __P((int *));
 *
 * The quota xtc_ncpus folds in, unclamped (__os_cpu_quota_ncpus is the
 * same reading), so a caller comparing it against xtc_topology sees the
 * quota and not an already-folded count.  The simulator's synthetic host
 * has no quota, and the cgroup files are host state the seed does not
 * decide, so a sim build, or a run of a native one, reads 0 without
 * touching them (as xtc_topology answers with the synthetic host).
 */
int
xtc_cpu_quota(int *out_ncpus)
{
#if defined(__linux__)
	int q = 0;
#endif

	if (out_ncpus == NULL)
		return XTC_E_INVAL;
	/* The synthetic host is the same on every platform. */
	if (__xtc_sim_active()) {
		*out_ncpus = 0;
		return XTC_OK;
	}
#if !defined(__linux__)
	return XTC_E_NOSYS;
#else
# if !defined(XTC_IO_BACKEND_SIM)
	q = __os_cpu_quota_ncpus();
# endif
	*out_ncpus = q > 0 ? q : 0;
	return XTC_OK;
#endif
}
