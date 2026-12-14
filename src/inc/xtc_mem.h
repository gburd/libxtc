/*-
 * Copyright (c) 2026, The XTC Project
 * @stability experimental
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_mem.h
 *	Placed memory: anonymous mappings on a chosen NUMA node, with huge
 *	pages and prefaulting on request.  See xtc_mem(3).
 *
 *	Experimental because it is new and its value has been measured on
 *	one two-socket host only; the stable promise waits for more.
 */

#ifndef XTC_MEM_H
#define XTC_MEM_H

#include "xtc_export.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* xtc_mem_map flags. */
#define XTC_MEM_HUGE      (1u << 0)  /* back with huge pages if it can */
#define XTC_MEM_POPULATE  (1u << 1)  /* fault every page in before return */

/* xtc_mem_map node: the calling thread's node. */
#define XTC_MEM_NODE_LOCAL (-1)

/*
 * xtc_mem_map --
 *	Map len bytes of zeroed, private, read-write memory and store its
 *	address in *out.  The address is page aligned (huge-page aligned
 *	when XTC_MEM_HUGE is set and len is at least one huge page).
 *	Release it with xtc_mem_unmap and the same len, never xtc_free.
 *
 *	node is the NUMA node the pages should come from: a node number
 *	(as xtc_numa_node_of_cpu and xtc_topology report it), or
 *	XTC_MEM_NODE_LOCAL (-1) for the node the calling thread runs on
 *	when the call is made.  The node is a preference, not a cap: when
 *	it is short of memory the kernel takes pages from another node
 *	rather than fail.  On Linux the call binds the range with mbind(2)
 *	(MPOL_PREFERRED), so the pages land there whichever thread touches
 *	them first, and the kernel's automatic NUMA balancing
 *	(kernel.numa_balancing) leaves them there: it does not move pages
 *	that have a policy.  So choose the node of the threads that will
 *	use the memory.  Where the platform cannot place memory (everywhere but
 *	Linux and Windows), a node number is XTC_E_NOSYS and
 *	XTC_MEM_NODE_LOCAL maps plain memory, which the kernel places by
 *	first touch.
 *
 *	XTC_MEM_HUGE asks for huge pages.  On Linux the call first tries
 *	MAP_HUGETLB, which needs pages reserved in the kernel's huge page
 *	pool (vm.nr_hugepages) and a len that is a multiple of the default
 *	huge page size; otherwise it maps huge-page-aligned memory and
 *	advises transparent huge pages (MADV_HUGEPAGE), which the kernel
 *	honours when THP is "always" or "madvise".  It is a request: with
 *	neither available the memory is plain pages, and the call still
 *	succeeds.  Elsewhere it is ignored.
 *
 *	XTC_MEM_POPULATE faults every page in before the call returns, on
 *	the chosen node, so the first touches on a hot path do not pay for
 *	the page faults.  It costs the faults up front, on the calling
 *	thread: map a large populated region at start-up.
 *
 *	Under the simulator (a sim build, or any call while it is active)
 *	the memory is plain pages: the node and XTC_MEM_HUGE are checked
 *	and ignored, so a seeded run maps alike on every host.
 *
 *	Returns XTC_OK; XTC_E_INVAL for a NULL out, a len of 0, an unknown
 *	flag, a node below -1, or a node the kernel does not have (or the
 *	process may not use); XTC_E_NOSYS for a node number where the
 *	platform cannot place memory, or where the kernel refuses to (a
 *	container whose seccomp profile denies mbind), XTC_MEM_NODE_LOCAL
 *	then mapping plain memory; XTC_E_NOMEM when the memory is not
 *	there.  *out is written only on XTC_OK.
 *
 * PUBLIC: int xtc_mem_map __P((size_t, int, unsigned, void **));
 *
 * @context ANY
 */
XTC_API int xtc_mem_map(size_t len, int node, unsigned flags, void **out);

/*
 * xtc_mem_unmap --
 *	Release memory from xtc_mem_map.  len must be the len it was
 *	mapped with.  A NULL p is a no-op.
 *
 * PUBLIC: void xtc_mem_unmap __P((void *, size_t));
 *
 * @context ANY
 */
XTC_API void xtc_mem_unmap(void *p, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* XTC_MEM_H */
