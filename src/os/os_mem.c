/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_mem.c
 *	Placed memory (xtc_mem_map, xtc_mem_unmap): an anonymous mapping
 *	bound to a NUMA node, with huge pages and prefaulting on request.
 *	See xtc_mem(3).
 *
 *	Linux binds with the mbind(2) system call itself, not libnuma, so
 *	the library takes no new dependency.  The policy is MPOL_PREFERRED:
 *	the pages come from the node while it has memory and from another
 *	node after that, which is the behaviour a buffer pool wants (slower
 *	memory, not an OOM kill).  Windows asks VirtualAllocExNuma for the
 *	same preference.  Elsewhere there is no placement call, so a node
 *	number is refused and XTC_MEM_NODE_LOCAL maps plain memory.
 *
 *	The simulator maps plain memory and ignores the node and the
 *	huge-page request: where pages land is host state the seed does
 *	not decide, the same rule xtc_thread_set_cpus follows.
 */

#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include "xtc_int.h"
#include "xtc_mem.h"
#include "os_errno.h"
#include "sim_int.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#if !defined(_WIN32) && !defined(MAP_ANONYMOUS)
#define MAP_ANONYMOUS MAP_ANON
#endif

#define OSMEM_FLAGS_ALL (XTC_MEM_HUGE | XTC_MEM_POPULATE)

/* mbind(2) policy and the node mask width (bits) it is given. */
#define OSMEM_MPOL_PREFERRED 1
#define OSMEM_MAX_NODES      1024

/* Placement is host state: under the simulator memory is plain pages. */
static int
mem_simulated(void)
{
#if defined(XTC_IO_BACKEND_SIM)
	return 1;
#else
	return __xtc_sim_active();
#endif
}

/* The system page size. */
static size_t
mem_page(void)
{
#if defined(_WIN32)
	SYSTEM_INFO si;

	GetSystemInfo(&si);
	return (size_t)si.dwPageSize;
#else
	long pg = sysconf(_SC_PAGESIZE);

	return pg > 0 ? (size_t)pg : 4096;
#endif
}

/*
 * Write one byte of every page of [p, p + len), so each page is faulted
 * in now.  The memory is fresh and zero, so writing zero changes nothing
 * a caller can see.
 */
static void
mem_touch(void *p, size_t len)
{
	volatile unsigned char *b = p;
	size_t pg = mem_page(), off;

	for (off = 0; off < len; off += pg)
		b[off] = 0;
}

#if defined(__linux__)
/*
 * The transparent huge page size (the PMD size), or 0 when the kernel
 * has no THP.  It is also the huge page size MAP_HUGETLB is asked for,
 * so one size serves both paths.
 */
static size_t
mem_huge_size(void)
{
	FILE *f;
	unsigned long long v = 0;

	f = fopen("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", "r");
	if (f == NULL)
		return 0;
	if (fscanf(f, "%llu", &v) != 1)
		v = 0;
	(void)fclose(f);
	/* A power of two at least a page, or nothing usable. */
	if (v < mem_page() || (v & (v - 1)) != 0)
		return 0;
	return (size_t)v;
}

#if defined(MAP_HUGETLB) && defined(MAP_HUGE_SHIFT)
/* log2 of a power of two. */
static int
mem_log2(size_t v)
{
	int n = 0;

	while (v > 1) {
		v >>= 1;
		n++;
	}
	return n;
}
#endif

/*
 * Map len bytes for XTC_MEM_HUGE.  First MAP_HUGETLB, from the reserved
 * huge page pool, when len is a whole number of huge pages (munmap of
 * a hugetlb mapping needs that, and xtc_mem_unmap is given only len);
 * it fails at once with no pages reserved.  Otherwise an ordinary
 * mapping trimmed to a huge-page-aligned start, advised MADV_HUGEPAGE
 * so the kernel backs it with transparent huge pages where it can.
 * NULL when the memory is not there (errno set).
 */
static void *
mem_map_huge(size_t len)
{
	size_t hp = mem_huge_size(), pg = mem_page(), head, slack;
	unsigned char *m, *a;

	if (hp == 0 || len < hp) {
		m = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		return m == MAP_FAILED ? NULL : m;
	}
#if defined(MAP_HUGETLB) && defined(MAP_HUGE_SHIFT)
	if (len % hp == 0) {
		m = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
		    (mem_log2(hp) << MAP_HUGE_SHIFT), -1, 0);
		if (m != MAP_FAILED)
			return m;
	}
#endif
	if (len > SIZE_MAX - hp) {
		errno = ENOMEM;
		return NULL;
	}
	/* The trim works in whole pages: the tail munmap needs a page
	 * aligned start, and the caller's unmap of len covers len rounded
	 * up to a page, so that rounded length is what stays mapped. */
	len = (len + pg - 1) & ~(pg - 1);
	slack = hp - pg;
	m = mmap(NULL, len + slack, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED)
		return NULL;
	a = (unsigned char *)(((uintptr_t)m + hp - 1) & ~(uintptr_t)(hp - 1));
	head = (size_t)(a - m);
	if (head > 0)
		(void)munmap(m, head);
	if (slack - head > 0)
		(void)munmap(a + len, slack - head);
#if defined(MADV_HUGEPAGE)
	/* Advice only: THP off ("never") or absent is plain pages. */
	(void)madvise(a, len, MADV_HUGEPAGE);
#endif
	return a;
}

/*
 * Prefer node for [p, p + len).  XTC_OK, or the mapped errno: EINVAL
 * for a node the kernel does not have or the process may not use.  A
 * kernel built without NUMA (ENOSYS) has one node, 0, which every page
 * is on already.
 */
static int
mem_bind(void *p, size_t len, int node)
{
	unsigned long mask[OSMEM_MAX_NODES / (8 * sizeof(unsigned long))];
	size_t w = 8 * sizeof mask[0];

	memset(mask, 0, sizeof mask);
	mask[(size_t)node / w] = 1UL << ((size_t)node % w);
	if (syscall(SYS_mbind, p, len, OSMEM_MPOL_PREFERRED, mask,
	    (unsigned long)OSMEM_MAX_NODES + 1, 0UL) == 0)
		return XTC_OK;
	/* No NUMA in this kernel (or an emulator without mbind): node 0 is
	 * the only node, so any other is one the kernel does not have. */
	if (errno == ENOSYS)
		return node == 0 ? XTC_OK : XTC_E_INVAL;
	/* A seccomp filter that refuses mbind (docker's default profile
	 * does, without CAP_SYS_NICE): the range cannot be placed. */
	if (errno == EPERM)
		return XTC_E_NOSYS;
	return __os_errno_map(errno);
}

/* The node the calling thread runs on now (0 when it cannot be read). */
static int
mem_local_node(void)
{
	unsigned cpu = 0, node = 0;

	if (syscall(SYS_getcpu, &cpu, &node, NULL) != 0)
		return 0;
	return (int)node;
}

#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23   /* Linux 5.14 */
#endif

/* Fault [p, p + len) in, under the policy mem_bind set. */
static void
mem_populate(void *p, size_t len)
{
	/* One call where the kernel has it, else a write per page. */
	if (madvise(p, len, MADV_POPULATE_WRITE) != 0)
		mem_touch(p, len);
}

static int
mem_map_os(size_t len, int node, unsigned flags, void **out)
{
	void *m;
	int rc, local = node == XTC_MEM_NODE_LOCAL;

	if (local)
		node = mem_local_node();
	if (node >= OSMEM_MAX_NODES)
		return XTC_E_INVAL;
	if (flags & XTC_MEM_HUGE) {
		m = mem_map_huge(len);
	} else {
		m = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED)
			m = NULL;
	}
	if (m == NULL)
		return __os_errno_map(errno);
	/* Bind before the first touch, or the pages are placed already.
	 * Where mbind is refused (NOSYS), an explicit node cannot be
	 * placed, but the local node is where first touch puts the pages
	 * anyway, so that request keeps them, as on a platform with no
	 * placement. */
	if ((rc = mem_bind(m, len, node)) != XTC_OK &&
	    !(local && rc == XTC_E_NOSYS)) {
		(void)munmap(m, len);
		return rc;
	}
	if (flags & XTC_MEM_POPULATE)
		mem_populate(m, len);
	*out = m;
	return XTC_OK;
}

static void
mem_unmap_os(void *p, size_t len)
{
	(void)munmap(p, len);
}

#elif defined(_WIN32)

static int
mem_map_os(size_t len, int node, unsigned flags, void **out)
{
	PROCESSOR_NUMBER pn;
	USHORT n = 0;
	ULONG highest = 0;
	void *m;

	if (node != XTC_MEM_NODE_LOCAL &&
	    (!GetNumaHighestNodeNumber(&highest) || (ULONG)node > highest))
		return XTC_E_INVAL;
	if (node == XTC_MEM_NODE_LOCAL) {
		GetCurrentProcessorNumberEx(&pn);
		if (GetNumaProcessorNodeEx(&pn, &n))
			node = (int)n;
		else
			node = 0;
	}
	/* Large pages need SeLockMemoryPrivilege: XTC_MEM_HUGE is ignored. */
	m = VirtualAllocExNuma(GetCurrentProcess(), NULL, len,
	    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, (DWORD)node);
	if (m == NULL)
		return XTC_E_NOMEM;
	if (flags & XTC_MEM_POPULATE)
		mem_touch(m, len);
	*out = m;
	return XTC_OK;
}

static void
mem_unmap_os(void *p, size_t len)
{
	(void)len;
	(void)VirtualFree(p, 0, MEM_RELEASE);
}

#else /* POSIX without a placement call */

static int
mem_map_os(size_t len, int node, unsigned flags, void **out)
{
	void *m;

	if (node != XTC_MEM_NODE_LOCAL)
		return XTC_E_NOSYS;
	m = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED)
		return __os_errno_map(errno);
	if (flags & XTC_MEM_POPULATE)
		mem_touch(m, len);
	*out = m;
	return XTC_OK;
}

static void
mem_unmap_os(void *p, size_t len)
{
	(void)munmap(p, len);
}

#endif

/* Plain pages, for the simulator. */
static int
mem_map_plain(size_t len, unsigned flags, void **out)
{
#if defined(_WIN32)
	void *m = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT,
	    PAGE_READWRITE);

	if (m == NULL)
		return XTC_E_NOMEM;
#else
	void *m = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (m == MAP_FAILED)
		return __os_errno_map(errno);
#endif
	if (flags & XTC_MEM_POPULATE)
		mem_touch(m, len);
	*out = m;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_mem_map __P((size_t, int, unsigned, void **));
 */
int
xtc_mem_map(size_t len, int node, unsigned flags, void **out)
{
	if (out == NULL || len == 0 || node < XTC_MEM_NODE_LOCAL ||
	    (flags & ~(unsigned)OSMEM_FLAGS_ALL) != 0)
		return XTC_E_INVAL;
	if (mem_simulated())
		return mem_map_plain(len, flags, out);
	return mem_map_os(len, node, flags, out);
}

/*
 * PUBLIC: void xtc_mem_unmap __P((void *, size_t));
 */
void
xtc_mem_unmap(void *p, size_t len)
{
	if (p == NULL)
		return;
	mem_unmap_os(p, len);
}
