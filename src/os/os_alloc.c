/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_alloc.c
 *	The default backend wraps malloc(3); the hook lets PG (or
 *	libumem, etc.) substitute its own primitives.  The hook
 *	pointer itself is read with seq-cst atomic semantics so a
 *	swap from one thread is observed by every subsequent
 *	allocator call.
 */

#include "xtc_int.h"
#include "xtc_probes.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <malloc.h>            /* _msize */
#elif defined(__APPLE__)
#include <malloc/malloc.h>     /* malloc_size */
#elif defined(__linux__)
#include <malloc.h>            /* malloc_usable_size (glibc and musl) */
#endif

/*
 * Default backend.  Implemented as ordinary functions so they take
 * normal addresses (a vtable of malloc directly does not work on all
 * platforms because malloc is sometimes a macro).
 */
XTC_HOT
static void *
__default_malloc(size_t sz)
{
	return malloc(sz);
}

XTC_HOT
static void *
__default_calloc(size_t n, size_t sz)
{
	return calloc(n, sz);
}

static void *
__default_realloc(void *p, size_t sz)
{
	return realloc(p, sz);
}

static void
__default_free(void *p)
{
	free(p);
}

static void *
__default_aligned(size_t align, size_t sz)
{
	void *p = NULL;
	/* Rounding sz up to a multiple of align must not wrap size_t.  It
	 * did: a huge sz wrapped to a TINY (even zero) request that the
	 * platform happily satisfied, so the caller got a few bytes back
	 * for a multi-exabyte ask and corrupted the heap on first write.
	 * __os_aligned_alloc screens this too; the guard is repeated here
	 * because a consumer can reach the vtable entry directly through
	 * __os_alloc_get_hook. */
	if (sz > (size_t)-1 - (align - 1))
		return NULL;
#if defined(_WIN32)
	p = _aligned_malloc(sz, align);
#elif defined(_ISOC11_SOURCE) || (__STDC_VERSION__ >= 201112L)
	if (sz % align != 0)
		sz += align - (sz % align);   /* aligned_alloc requires it */
	p = aligned_alloc(align, sz);
#else
	if (posix_memalign(&p, align, sz) != 0)
		p = NULL;
#endif
	return p;
}

static void
__default_aligned_free(void *p)
{
#if defined(_WIN32)
	/* Memory from _aligned_malloc lives on a separate heap and
	 * MUST NOT be passed to free(). */
	_aligned_free(p);
#else
	free(p);
#endif
}

static const struct __os_alloc_hook __default_hook = {
	__default_malloc,
	__default_calloc,
	__default_realloc,
	__default_free,
	__default_aligned,
	__default_aligned_free,
};

/*
 * The active hook is read-mostly: seq-cst atomic load on the hot path,
 * one-time init via a published pointer.
 */
static const struct __os_alloc_hook *volatile __active_hook = &__default_hook;

/*
 * Published hook storage.  __os_alloc_set_hook COPIES the caller's
 * vtable into one of these slots rather than publishing the caller's
 * own pointer: borrowing made the vtable's LIFETIME the caller's
 * problem, an unwritten requirement that two in-tree callers already
 * got wrong by registering a stack local.  Once such a caller returns,
 * __active_hook points into a dead frame, and the next __os_alloc_get_hook
 * copies whatever now occupies that stack (ASan: stack-use-after-return
 * in __os_alloc_get_hook) -- so restoring the "saved" hook fails
 * validation with XTC_E_INVAL.
 *
 * Two slots, used alternately, because a swap must not mutate the
 * struct that a concurrent allocation is still reading through the
 * previously published pointer.
 */
static struct __os_alloc_hook __hook_slot[2];
static unsigned __hook_slot_next;

/*
 * Async-signal-unsafe-region bracket (defined in src/ptc/preempt.c, L3).
 * Forward-declared here rather than including the L3 header so the L0
 * allocator keeps its layering -- the same pattern os_time.c uses to
 * consult __xtc_sim_vclock.  Bracketing every allocator call marks the
 * malloc/free window unsafe so the preemption timer defers a
 * signal-context yield across it (and the fault handler does not unwind
 * out of a corrupt arena).  In the full build (autoconf / amalgamation)
 * preempt.c provides these.  The minimal meson M0 library does not link
 * preempt.c; it links src/os/os_unsafe_stub.c instead, which supplies
 * no-op fallbacks so the allocator links standalone there. */
void __xtc_unsafe_enter(void);
void __xtc_unsafe_leave(void);

/* __os_alloc_unowned_enter/leave: the depth of this thread's bracket. */
static XTC_THREAD_LOCAL int __alloc_unowned;

void
__os_alloc_unowned_enter(void)
{
	__xtc_unsafe_enter();
	__alloc_unowned++;
}

void
__os_alloc_unowned_leave(void)
{
	__alloc_unowned--;
	__xtc_unsafe_leave();
}

int
__os_alloc_unowned(void)
{
	return __alloc_unowned;
}

static const struct __os_alloc_hook *
__hook(void)
{
	const struct __os_alloc_hook *h;
	h = (const struct __os_alloc_hook *)__os_atomic_load_ptr(
	    (void *const *)&__active_hook);
	return h;
}

/*
 * PUBLIC: int __os_malloc __P((size_t, void **));
 */
XTC_HOT
int
__os_malloc(size_t sz, void **out)
{
	void *p;
	if (out == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	/* Request at least 1 byte so a 0-size allocation still yields a
	 * unique, non-NULL, freeable pointer.  This makes the invariant
	 * UNCONDITIONAL: __os_malloc returning XTC_OK always sets *out to
	 * non-NULL, so callers check only the return code -- never both the
	 * rc and *out == NULL. */
	p = __hook()->malloc(sz != 0 ? sz : 1);
	__xtc_unsafe_leave();
	if (p == NULL) {
		XTC_PROBE_ALLOC_FAIL(sz);
		return XTC_E_NOMEM;
	}
	*out = p;
	return XTC_OK;
}

/*
 * PUBLIC: int __os_calloc __P((size_t, size_t, void **));
 */
XTC_HOT
int
__os_calloc(size_t n, size_t sz, void **out)
{
	void *p;
	if (out == NULL)
		return XTC_E_INVAL;
	if (n != 0 && sz > (size_t)-1 / n)
		return XTC_E_RANGE;
	__xtc_unsafe_enter();
	/* At least one element of one byte, so XTC_OK always yields a
	 * non-NULL pointer (see __os_malloc). */
	p = __hook()->calloc(n != 0 ? n : 1, sz != 0 ? sz : 1);
	__xtc_unsafe_leave();
	if (p == NULL) {
		XTC_PROBE_ALLOC_FAIL(n * sz);
		return XTC_E_NOMEM;
	}
	*out = p;
	return XTC_OK;
}

/*
 * PUBLIC: int __os_realloc __P((void *, size_t, void **));
 */
int
__os_realloc(void *p, size_t sz, void **out)
{
	void *q;
	if (out == NULL)
		return XTC_E_INVAL;
	__xtc_unsafe_enter();
	/* At least 1 byte so XTC_OK always yields a non-NULL pointer. */
	q = __hook()->realloc(p, sz != 0 ? sz : 1);
	__xtc_unsafe_leave();
	if (q == NULL) {
		XTC_PROBE_ALLOC_FAIL(sz);
		return XTC_E_NOMEM;
	}
	*out = q;
	return XTC_OK;
}

/*
 * PUBLIC: size_t __os_msize __P((void *));
 *
 * Usable byte count of a block from __os_malloc/__os_realloc -- the
 * size actually available to the caller, which may exceed what was
 * requested.  Returns 0 when the active backend cannot report it (any
 * custom hook): only the default malloc(3) backend knows usable size,
 * via the platform's primitive.  Callers treat 0 as "unknown" and fall
 * back to the requested size.
 */
size_t
__os_msize(void *p)
{
	if (p == NULL)
		return 0;
	/* Only the default backend's pointers are valid for the platform
	 * usable-size primitives; a custom hook may use a foreign heap. */
	if (__hook() != &__default_hook)
		return 0;
#if defined(_WIN32)
	return _msize(p);
#elif defined(__APPLE__)
	return malloc_size(p);
#elif defined(__linux__)
	return malloc_usable_size(p);
#else
	return 0;
#endif
}

/*
 * PUBLIC: void __os_free __P((void *));
 */
XTC_HOT
void
__os_free(void *p)
{
	if (p == NULL)
		return;
	__xtc_unsafe_enter();
	__hook()->free(p);
	__xtc_unsafe_leave();
}

/*
 * PUBLIC: int __os_strdup __P((const char *, char **));
 */
int
__os_strdup(const char *s, char **out)
{
	void *p;
	size_t n;
	int rc;

	if (s == NULL || out == NULL)
		return XTC_E_INVAL;
	n = strlen(s) + 1;
	if ((rc = __os_malloc(n, &p)) != XTC_OK)
		return rc;
	memcpy(p, s, n);
	*out = (char *)p;
	return XTC_OK;
}

/*
 * PUBLIC: int __os_aligned_alloc __P((size_t, size_t, void **));
 */
int
__os_aligned_alloc(size_t align, size_t sz, void **out)
{
	void *p;
	if (out == NULL)
		return XTC_E_INVAL;
	if (align == 0 || (align & (align - 1)) != 0)
		return XTC_E_INVAL;
	if (align < sizeof(void *))
		return XTC_E_INVAL;
	/* A backend must round sz up to a multiple of align (C11
	 * aligned_alloc requires it).  Reject a size for which that
	 * rounding cannot be represented, rather than letting it wrap to a
	 * tiny allocation: xtc_aligned_alloc(64, SIZE_MAX) used to return a
	 * NON-NULL 64-byte block.  XTC_E_RANGE matches __os_calloc's
	 * convention for a size computation that does not fit. */
	if (sz > (size_t)-1 - (align - 1))
		return XTC_E_RANGE;
	/* At least 1 byte so XTC_OK always yields a non-NULL, freeable
	 * pointer -- the same unconditional invariant __os_malloc keeps, so
	 * callers check only the return code. */
	__xtc_unsafe_enter();
	p = __hook()->aligned(align, sz != 0 ? sz : 1);
	__xtc_unsafe_leave();
	if (p == NULL)
		return XTC_E_NOMEM;
	*out = p;
	return XTC_OK;
}

/*
 * PUBLIC: void __os_aligned_free __P((void *));
 */
void
__os_aligned_free(void *p)
{
	if (p == NULL)
		return;
	__xtc_unsafe_enter();
	__hook()->aligned_free(p);
	__xtc_unsafe_leave();
}

/*
 * PUBLIC: int __os_alloc_set_hook __P((const struct __os_alloc_hook *));
 */
int
__os_alloc_set_hook(const struct __os_alloc_hook *h)
{
	struct __os_alloc_hook *slot;

	/* All six callbacks are required.  aligned_free was historically
	 * unchecked even though __os_aligned_free calls it unconditionally,
	 * so a hook that omitted it published a NULL (or uninitialized)
	 * function pointer and crashed on the first aligned release. */
	if (h == NULL || h->malloc == NULL || h->calloc == NULL ||
	    h->realloc == NULL || h->free == NULL || h->aligned == NULL ||
	    h->aligned_free == NULL)
		return XTC_E_INVAL;
	/* Keep the default backend's pointer IDENTITY: __os_msize uses it
	 * to decide whether the platform usable-size primitive applies. */
	if (h == &__default_hook) {
		__os_atomic_store_ptr((void **)&__active_hook,
		    (void *)(uintptr_t)&__default_hook);
		return XTC_OK;
	}
	slot = &__hook_slot[__hook_slot_next & 1u];
	__hook_slot_next++;
	*slot = *h;
	__os_atomic_store_ptr((void **)&__active_hook, slot);
	return XTC_OK;
}

/*
 * PUBLIC: int __os_alloc_get_hook __P((struct __os_alloc_hook *));
 */
int
__os_alloc_get_hook(struct __os_alloc_hook *out)
{
	const struct __os_alloc_hook *h;
	if (out == NULL)
		return XTC_E_INVAL;
	h = __hook();
	*out = *h;
	return XTC_OK;
}
