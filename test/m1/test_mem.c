/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m1/test_mem.c
 *	xtc_mem_map / xtc_mem_unmap: argument checks, zeroed and writable
 *	memory, huge-page alignment, prefaulting, that a node binding
 *	puts the pages on that node (Linux, read back with move_pages),
 *	and plain memory under the simulator.
 */

#if defined(__linux__)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE
#  endif
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/syscall.h>
#  include <unistd.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "munit.h"
#include "xtc.h"
#include "xtc_mem.h"
#include "xtc_sim.h"

#define MiB ((size_t)1 << 20)

#if defined(__linux__)
/*
 * The node page p is on, by move_pages(2) with no target nodes (a
 * query): the kernel's own answer, not a guess from where the thread
 * runs.  -1 when the kernel cannot say (no NUMA, or not resident).
 */
static int
node_of_page(void *p)
{
	void *pages[1];
	int status[1] = { -1 };

	pages[0] = p;
	if (syscall(SYS_move_pages, 0, 1UL, pages, NULL, status, 0) != 0)
		return -1;
	return status[0];
}

/* The PMD (transparent huge page) size, 0 when the kernel has no THP. */
static size_t
huge_size(void)
{
	FILE *f;
	unsigned long long v = 0;

	f = fopen("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", "r");
	if (f == NULL)
		return 0;
	if (fscanf(f, "%llu", &v) != 1)
		v = 0;
	fclose(f);
	return (size_t)v;
}

/*
 * The process's mapped size in pages (the first field of
 * /proc/self/statm), read with open/read so that reading it maps
 * nothing itself (stdio would allocate a buffer).
 */
static long
mapped_pages(void)
{
	char buf[128];
	ssize_t n;
	int fd = open("/proc/self/statm", O_RDONLY);

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof buf - 1);
	(void)close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return strtol(buf, NULL, 10);
}
#endif

/* Refusals: nothing is mapped and *out is not written. */
static MunitResult
test_args(const MunitParameter p[], void *d)
{
	void *m = (void *)&m;

	(void)p;
	(void)d;
	munit_assert_int(xtc_mem_map(4096, -1, 0, NULL), ==, XTC_E_INVAL);
	munit_assert_int(xtc_mem_map(0, -1, 0, &m), ==, XTC_E_INVAL);
	munit_assert_int(xtc_mem_map(4096, -2, 0, &m), ==, XTC_E_INVAL);
	munit_assert_int(xtc_mem_map(4096, -1, 1u << 7, &m), ==,
	    XTC_E_INVAL);
	munit_assert_ptr_equal(m, (void *)&m);
	xtc_mem_unmap(NULL, 4096);
	return MUNIT_OK;
}

/* Every flag combination maps zeroed, writable, page-aligned memory. */
static MunitResult
test_map(const MunitParameter p[], void *d)
{
	static const unsigned fl[] = { 0, XTC_MEM_HUGE, XTC_MEM_POPULATE,
	    XTC_MEM_HUGE | XTC_MEM_POPULATE };
	size_t lens[] = { 1, 4096 + 1, 4 * MiB, 3 * MiB + 4096 };
	size_t i, j, k;

	(void)p;
	(void)d;
	for (i = 0; i < sizeof fl / sizeof fl[0]; i++)
		for (j = 0; j < sizeof lens / sizeof lens[0]; j++) {
			unsigned char *m = NULL;

			munit_assert_int(xtc_mem_map(lens[j], XTC_MEM_NODE_LOCAL,
			    fl[i], (void **)&m), ==, XTC_OK);
			munit_assert_not_null(m);
			munit_assert_size((uintptr_t)m % 4096, ==, 0);
			for (k = 0; k < lens[j]; k += 4096)
				munit_assert_uint8(m[k], ==, 0);
			munit_assert_uint8(m[lens[j] - 1], ==, 0);
			memset(m, 0x5a, lens[j]);
			xtc_mem_unmap(m, lens[j]);
		}
	return MUNIT_OK;
}

/*
 * XTC_MEM_HUGE aligns a region of a huge page or more to the huge page
 * size, which is what lets the kernel back it with huge pages at all.
 */
static MunitResult
test_huge_aligned(const MunitParameter p[], void *d)
{
#if defined(__linux__)
	size_t hp = huge_size();
	void *m = NULL;
	long before;

	(void)p;
	(void)d;
	if (hp == 0)
		return MUNIT_SKIP;
	munit_assert_int(xtc_mem_map(2 * hp + 4096, -1, XTC_MEM_HUGE, &m), ==,
	    XTC_OK);
	munit_assert_size((uintptr_t)m % hp, ==, 0);
	memset(m, 1, 2 * hp + 4096);
	xtc_mem_unmap(m, 2 * hp + 4096);

	/* A length that is not a whole number of pages: after the unmap
	 * the process maps exactly what it did before, so none of the
	 * alignment slack the call trimmed was left behind. */
	before = mapped_pages();
	munit_assert_int(xtc_mem_map(2 * hp + 1, -1, XTC_MEM_HUGE, &m), ==,
	    XTC_OK);
	memset(m, 1, 2 * hp + 1);
	xtc_mem_unmap(m, 2 * hp + 1);
	munit_assert_long(mapped_pages(), ==, before);
	return MUNIT_OK;
#else
	(void)p;
	(void)d;
	return MUNIT_SKIP;
#endif
}

/*
 * A node binding puts the pages on that node, whichever thread faults
 * them: XTC_MEM_POPULATE faults them here, and move_pages reads back
 * where each one is.  Every node of the host, so on a two-node host
 * the remote node is checked too.  A node past the last is refused.
 */
static MunitResult
test_node(const MunitParameter p[], void *d)
{
#if defined(__linux__)
	int n = xtc_numa_nnodes(), node, got;
	size_t len = 4 * MiB, off;
	unsigned char *m;

	(void)p;
	(void)d;
	/* A kernel that refuses mbind (a container's seccomp profile)
	 * cannot place a node: the call says so, and there is nothing to
	 * check. */
	m = NULL;
	if (xtc_mem_map(len, 0, 0, (void **)&m) == XTC_E_NOSYS)
		return MUNIT_SKIP;
	xtc_mem_unmap(m, len);
	for (node = 0; node < n; node++) {
		m = NULL;
		munit_assert_int(xtc_mem_map(len, node, XTC_MEM_POPULATE,
		    (void **)&m), ==, XTC_OK);
		for (off = 0; off < len; off += MiB) {
			got = node_of_page(m + off);
			if (got < 0 && n == 1)
				break;   /* a kernel without NUMA */
			munit_assert_int(got, ==, node);
		}
		xtc_mem_unmap(m, len);
	}
	m = (void *)&m;
	munit_assert_int(xtc_mem_map(len, 1023, 0, (void **)&m), ==,
	    XTC_E_INVAL);
	munit_assert_int(xtc_mem_map(len, 4096, 0, (void **)&m), ==,
	    XTC_E_INVAL);
	munit_assert_ptr_equal(m, (void *)&m);
	return MUNIT_OK;
#elif defined(_WIN32)
	void *m = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_mem_map(MiB, 0, XTC_MEM_POPULATE, &m), ==,
	    XTC_OK);
	xtc_mem_unmap(m, MiB);
	return MUNIT_OK;
#else
	void *m = NULL;

	(void)p;
	(void)d;
	munit_assert_int(xtc_mem_map(MiB, 0, 0, &m), ==, XTC_E_NOSYS);
	munit_assert_null(m);
	return MUNIT_OK;
#endif
}

/*
 * Under the simulator a node and XTC_MEM_HUGE are checked and ignored:
 * a node past the host's still maps, a bad argument is still refused,
 * and nothing trips the determinism guard.
 */
static MunitResult
test_sim(const MunitParameter p[], void *d)
{
	unsigned char *m = NULL;
	int rc, bad, trips;

	(void)p;
	(void)d;
	xtc_sim_activate(1);
	xtc_sim_strict(0);
	rc = xtc_mem_map(MiB, 1000, XTC_MEM_HUGE | XTC_MEM_POPULATE,
	    (void **)&m);
	bad = xtc_mem_map(MiB, -2, 0, (void **)&m);
	trips = xtc_sim_nondeterminism_count();
	xtc_sim_strict(1);
	xtc_sim_deactivate();
	munit_assert_int(rc, ==, XTC_OK);
	munit_assert_int(bad, ==, XTC_E_INVAL);
	munit_assert_int(trips, ==, 0);
	munit_assert_uint8(m[MiB - 1], ==, 0);
	xtc_mem_unmap(m, MiB);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/args", test_args, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/map", test_map, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/huge_aligned", test_huge_aligned, NULL, NULL,
	    MUNIT_TEST_OPTION_NONE, NULL },
	{ "/node", test_node, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/sim", test_sim, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/mem", tests, NULL, 1,
	MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }
