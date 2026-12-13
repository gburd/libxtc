/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/m1/test_cpu_cgroup.c
 *	Container/cgroup awareness (PLAN.md 19.15): __os_ncpus() reading
 *	cgroup v2 cpu.max, and __os_mem_max() reading cgroup v2
 *	memory.max, via the Linux-only fixture-path test seam
 *	(__xtc_os_cgroup_cpu_path_override / _mem_path_override) so this
 *	runs without root or a real cgroup.  On non-Linux platforms the
 *	seam does not exist (no cgroup concept), so this whole suite is
 *	a no-op there -- see the guard around main().
 *
 *	The chain cases use the other half of the seam
 *	(__xtc_os_cgroup_self_override) to stand a FAKE tree of cgroup
 *	directories in for /sys/fs/cgroup and /proc/self/cgroup, because
 *	the limit a process runs under is not in the cgroup root's own
 *	files: it is the minimum over the chain from the process's own
 *	cgroup up to the root, and a test must be able to put a limit at a
 *	middle level.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1       /* mkstemp/fdopen */
#endif

#include "munit.h"
#include "xtc.h"
#include "xtc_int.h"

#if defined(__linux__)

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>   /* mkdir: the fake cgroup tree */
#include <unistd.h>

/* Write "contents" to a fresh temp file, return its path in "path"
 * (caller-sized buffer).  Aborts the test on failure. */
static void
write_fixture(char *path, size_t pathsize, const char *contents)
{
	char tmpl[] = "/tmp/xtc_cgroup_fixture_XXXXXX";
	int fd;
	FILE *f;

	fd = mkstemp(tmpl);
	munit_assert_int(fd, >=, 0);
	munit_assert_size(strlen(tmpl) + 1, <=, pathsize);
	memcpy(path, tmpl, strlen(tmpl) + 1);

	f = fdopen(fd, "w");
	munit_assert_not_null(f);
	munit_assert_true(fputs(contents, f) >= 0);
	munit_assert_int(fclose(f), ==, 0);
}

/* --- __os_ncpus() cgroup cases ------------------------------------- */

/* The schedulable count with NO cgroup quota applied: the seam pointed at
 * a file that does not exist.  Not "seam off": inside a CPU-capped
 * container (CI runners) the real /sys/fs/cgroup/cpu.max caps it, and the
 * uncapped-fixture cases below must compare against the uncapped count. */
static int
uncapped_ncpus(void)
{
	int n;
	__xtc_os_cgroup_cpu_path_override("/tmp/xtc_cgroup_fixture_does_not_exist");
	n = __os_ncpus();
	__xtc_os_cgroup_cpu_path_override(NULL);
	return n;
}

/* "100000 100000" (100ms quota / 100ms period) -> exactly 1 CPU. */
static MunitResult
test_ncpus_cgroup_one(const MunitParameter p[], void *d)
{
	char path[64];
	(void)p; (void)d;

	write_fixture(path, sizeof path, "100000 100000\n");
	__xtc_os_cgroup_cpu_path_override(path);
	munit_assert_int(__os_ncpus(), ==, 1);
	__xtc_os_cgroup_cpu_path_override(NULL);
	(void)unlink(path);
	return MUNIT_OK;
}

/* "max 100000" (unlimited quota) -> falls back to the real hw count. */
static MunitResult
test_ncpus_cgroup_max(const MunitParameter p[], void *d)
{
	char path[64];
	int hw;
	(void)p; (void)d;

	hw = uncapped_ncpus();

	write_fixture(path, sizeof path, "max 100000\n");
	__xtc_os_cgroup_cpu_path_override(path);
	munit_assert_int(__os_ncpus(), ==, hw);
	__xtc_os_cgroup_cpu_path_override(NULL);
	(void)unlink(path);
	return MUNIT_OK;
}

/* A missing fixture file -> falls back to the real hw count. */
static MunitResult
test_ncpus_cgroup_missing(const MunitParameter p[], void *d)
{
	int hw;
	(void)p; (void)d;

	hw = uncapped_ncpus();

	__xtc_os_cgroup_cpu_path_override("/tmp/xtc_cgroup_fixture_does_not_exist");
	munit_assert_int(__os_ncpus(), ==, hw);
	__xtc_os_cgroup_cpu_path_override(NULL);
	return MUNIT_OK;
}

/* A quota bigger than one period (e.g. 2.5 cores worth) rounds UP:
 * ceil(250000/100000) == 3, clamped to the real hw count. */
static MunitResult
test_ncpus_cgroup_ceil(const MunitParameter p[], void *d)
{
	char path[64];
	int hw, want;
	(void)p; (void)d;

	hw = uncapped_ncpus();
	want = hw < 3 ? hw : 3;

	write_fixture(path, sizeof path, "250000 100000\n");
	__xtc_os_cgroup_cpu_path_override(path);
	munit_assert_int(__os_ncpus(), ==, want);
	__xtc_os_cgroup_cpu_path_override(NULL);
	(void)unlink(path);
	return MUNIT_OK;
}

/*
 * xtc_cpu_quota reports the quota itself, unclamped by the CPU count, so
 * a 2.5-CPU quota reads 3 on any host (xtc_ncpus reads min(3, CPUs)),
 * "max" reads 0, and a missing file reads 0.  The unclamped value is
 * what tells a quota from a mask: under the 400% quota of a 48-CPU host
 * xtc_ncpus and the quota both read 4 while xtc_topology lists 48.
 */
static MunitResult
test_cpu_quota_public(const MunitParameter p[], void *d)
{
	char path[64];
	int q = -1;
	(void)p; (void)d;

	munit_assert_int(xtc_cpu_quota(NULL), ==, XTC_E_INVAL);
	write_fixture(path, sizeof path, "250000 100000\n");
	__xtc_os_cgroup_cpu_path_override(path);
	munit_assert_int(xtc_cpu_quota(&q), ==, XTC_OK);
	munit_assert_int(q, ==, 3);
	__xtc_os_cgroup_cpu_path_override(NULL);
	(void)unlink(path);

	write_fixture(path, sizeof path, "max 100000\n");
	__xtc_os_cgroup_cpu_path_override(path);
	munit_assert_int(xtc_cpu_quota(&q), ==, XTC_OK);
	munit_assert_int(q, ==, 0);
	__xtc_os_cgroup_cpu_path_override(NULL);
	(void)unlink(path);

	__xtc_os_cgroup_cpu_path_override(
	    "/tmp/xtc_cgroup_fixture_does_not_exist");
	q = -1;
	munit_assert_int(xtc_cpu_quota(&q), ==, XTC_OK);
	munit_assert_int(q, ==, 0);
	__xtc_os_cgroup_cpu_path_override(NULL);
	return MUNIT_OK;
}

/* --- __os_mem_max() cgroup cases ------------------------------------ */

/* The host total __os_mem_max() falls back to.  Read with the cgroup file
 * pointed at a missing path: in a memory-limited container (a CI runner)
 * the real /sys/fs/cgroup/memory.max is the container's limit, not the
 * host total the "max" and missing-file fixtures fall back to (Codeberg:
 * 6 GiB against 1.5 TiB). */
static int64_t
uncapped_mem_max(void)
{
	int64_t m;
	__xtc_os_cgroup_mem_path_override(
	    "/tmp/xtc_cgroup_fixture_does_not_exist");
	m = __os_mem_max();
	__xtc_os_cgroup_mem_path_override(NULL);
	return m;
}

/* A numeric memory.max is returned verbatim. */
static MunitResult
test_mem_max_cgroup_numeric(const MunitParameter p[], void *d)
{
	char path[64];
	(void)p; (void)d;

	write_fixture(path, sizeof path, "104857600\n");   /* 100 MiB */
	__xtc_os_cgroup_mem_path_override(path);
	munit_assert_int64(__os_mem_max(), ==, 104857600);
	__xtc_os_cgroup_mem_path_override(NULL);
	(void)unlink(path);
	return MUNIT_OK;
}

/* "max" (unlimited) -> falls back to the host total. */
static MunitResult
test_mem_max_cgroup_max(const MunitParameter p[], void *d)
{
	char path[64];
	int64_t host;
	(void)p; (void)d;

	host = uncapped_mem_max();
	munit_assert_int64(host, >, 0);

	write_fixture(path, sizeof path, "max\n");
	__xtc_os_cgroup_mem_path_override(path);
	munit_assert_int64(__os_mem_max(), ==, host);
	__xtc_os_cgroup_mem_path_override(NULL);
	(void)unlink(path);
	return MUNIT_OK;
}

/* A missing fixture file -> falls back to the host total. */
static MunitResult
test_mem_max_cgroup_missing(const MunitParameter p[], void *d)
{
	int64_t host;
	(void)p; (void)d;

	host = uncapped_mem_max();

	__xtc_os_cgroup_mem_path_override(
	    "/tmp/xtc_cgroup_fixture_does_not_exist");
	munit_assert_int64(__os_mem_max(), ==, host);
	__xtc_os_cgroup_mem_path_override(NULL);
	return MUNIT_OK;
}

/* --- the cgroup CHAIN (a fake tree, not one fixture file) ----------- */

/*
 * Build a fake cgroup v2 tree under a fresh directory and point the seam
 * at it: a root, a middle level, and a leaf that the fake
 * /proc/self/cgroup names.  Returns the tree's directory in `root`
 * (caller-sized) and the fake /proc/self/cgroup in `self`, so the caller
 * can point the seam at them and take the tree down again.
 *
 * The leaf path is "/a/b", so the chain the walk must follow is
 * <root>/a/b, <root>/a, <root>.
 */
static const char *const tree_levels[3] = { "", "/a", "/a/b" };

static void
tree_begin(char *root, size_t rootsize, char *self, size_t selfsize)
{
	char tmpl[] = "/tmp/xtc_cgroup_tree_XXXXXX";
	char dir[256], f[320];
	FILE *fp;
	int i;

	munit_assert_not_null(mkdtemp(tmpl));
	munit_assert_size(strlen(tmpl) + 1, <=, rootsize);
	memcpy(root, tmpl, strlen(tmpl) + 1);
	for (i = 1; i < 3; i++) {
		snprintf(dir, sizeof dir, "%s%s", root, tree_levels[i]);
		munit_assert_int(mkdir(dir, 0700), ==, 0);
	}
	/* The fake /proc/self/cgroup, in the kernel's v2 one-line form. */
	snprintf(f, sizeof f, "%s/self", root);
	munit_assert_size(strlen(f) + 1, <=, selfsize);
	memcpy(self, f, strlen(f) + 1);
	munit_assert_not_null(fp = fopen(f, "w"));
	munit_assert_true(fputs("0::/a/b\n", fp) >= 0);
	munit_assert_int(fclose(fp), ==, 0);
}

/* Write one cgroup file at level `lvl` (0 root, 1 middle, 2 leaf).
 * NULL contents means "no file at all", which is what the real root
 * has for memory.max. */
static void
tree_put(const char *root, int lvl, const char *name, const char *contents)
{
	char f[384];
	FILE *fp;

	if (contents == NULL)
		return;
	snprintf(f, sizeof f, "%s%s/%s", root, tree_levels[lvl], name);
	munit_assert_not_null(fp = fopen(f, "w"));
	munit_assert_true(fputs(contents, fp) >= 0);
	munit_assert_int(fclose(fp), ==, 0);
}

/* A tree whose levels carry cpu.max and memory.max: the cap cases. */
static void
make_tree(char *root, size_t rootsize, char *self, size_t selfsize,
    const char *root_cpu, const char *root_mem,
    const char *mid_cpu, const char *mid_mem,
    const char *leaf_cpu, const char *leaf_mem)
{
	tree_begin(root, rootsize, self, selfsize);
	tree_put(root, 0, "cpu.max", root_cpu);
	tree_put(root, 0, "memory.max", root_mem);
	tree_put(root, 1, "cpu.max", mid_cpu);
	tree_put(root, 1, "memory.max", mid_mem);
	tree_put(root, 2, "cpu.max", leaf_cpu);
	tree_put(root, 2, "memory.max", leaf_mem);
}

/* A tree whose levels carry memory.max and memory.current: the
 * headroom cases, which need the two files side by side. */
static void
make_tree_mem(char *root, size_t rootsize, char *self, size_t selfsize,
    const char *root_max, const char *root_cur,
    const char *mid_max, const char *mid_cur,
    const char *leaf_max, const char *leaf_cur)
{
	tree_begin(root, rootsize, self, selfsize);
	tree_put(root, 0, "memory.max", root_max);
	tree_put(root, 0, "memory.current", root_cur);
	tree_put(root, 1, "memory.max", mid_max);
	tree_put(root, 1, "memory.current", mid_cur);
	tree_put(root, 2, "memory.max", leaf_max);
	tree_put(root, 2, "memory.current", leaf_cur);
}

/* Remove what either builder made. */
static void
kill_tree(const char *root)
{
	char p[384];
	const char *names[] = { "cpu.max", "memory.max", "memory.current" };
	size_t i;
	int lvl;

	for (lvl = 2; lvl >= 0; lvl--) {
		for (i = 0; i < sizeof names / sizeof names[0]; i++) {
			snprintf(p, sizeof p, "%s%s/%s", root,
			    tree_levels[lvl], names[i]);
			(void)unlink(p);
		}
	}
	snprintf(p, sizeof p, "%s/self", root);
	(void)unlink(p);
	snprintf(p, sizeof p, "%s/a/b", root);
	(void)rmdir(p);
	snprintf(p, sizeof p, "%s/a", root);
	(void)rmdir(p);
	(void)rmdir(root);
}

/* --- __os_mem_avail() -------------------------------------------- */

/*
 * The host answer, with no cgroup headroom in play: the real chain is
 * whatever this machine has, so these cases compare against it rather
 * than against a constant.
 */
static MunitResult
test_mem_avail_host(const MunitParameter p[], void *d)
{
	int64_t avail = -1;
	(void)p; (void)d;

	munit_assert_int(__os_mem_avail(NULL), ==, XTC_E_INVAL);
	munit_assert_int((int)__os_mem_avail(&avail), ==, XTC_OK);
	/* Available is a real quantity on a running Linux host, and it
	 * cannot exceed the cap -- the relation that makes the pair of
	 * calls meaningful to a caller sizing a cache. */
	munit_assert_int64(avail, >, 0);
	munit_assert_int64(avail, <=, __os_mem_max());
	return MUNIT_OK;
}

/*
 * A cgroup's headroom caps it.  The fake tree puts a small memory.max
 * and a memory.current at a middle level, so the answer must be their
 * difference and not the host's MemAvailable, which on any real machine
 * is far larger.  This is the container case davros hit: the host had
 * memory the cgroup could not use.
 */
static MunitResult
test_mem_avail_cgroup_headroom(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int64_t avail = -1;
	(void)p; (void)d;

	/* 64 MiB limit, 24 MiB in use: 40 MiB of headroom. */
	make_tree_mem(root, sizeof root, self, sizeof self,
	    NULL, NULL, "67108864", "25165824", "max", NULL);
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int((int)__os_mem_avail(&avail), ==, XTC_OK);
	munit_assert_int64(avail, ==, 67108864 - 25165824);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/* A cgroup at or over its limit has NO headroom, not negative. */
static MunitResult
test_mem_avail_cgroup_full(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int64_t avail = -1;
	(void)p; (void)d;

	make_tree_mem(root, sizeof root, self, sizeof self,
	    NULL, NULL, "67108864", "70000000", "max", NULL);
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int((int)__os_mem_avail(&avail), ==, XTC_OK);
	munit_assert_int64(avail, ==, 0);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/*
 * The TIGHTEST headroom along the chain binds, as it does for the cap:
 * the leaf has a bigger limit than the middle, and the middle's
 * remaining room is what the kernel would enforce.
 */
static MunitResult
test_mem_avail_chain_minimum(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int64_t avail = -1;
	(void)p; (void)d;

	make_tree_mem(root, sizeof root, self, sizeof self,
	    NULL, NULL,
	    "67108864", "58000000",         /* middle: ~8.7 MiB left */
	    "268435456", "25165824");       /* leaf:  ~232 MiB left */
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int((int)__os_mem_avail(&avail), ==, XTC_OK);
	munit_assert_int64(avail, ==, 67108864 - 58000000);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/*
 * A limit with no memory.current beside it (an unreadable or absent
 * file) treats usage as 0, so the whole limit is the headroom: an
 * over-estimate bounded by the limit, never the host's larger number.
 */
static MunitResult
test_mem_avail_no_current(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int64_t avail = -1;
	(void)p; (void)d;

	make_tree_mem(root, sizeof root, self, sizeof self,
	    NULL, NULL, "67108864", NULL, "max", NULL);
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int((int)__os_mem_avail(&avail), ==, XTC_OK);
	munit_assert_int64(avail, ==, 67108864);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/*
 * The limit set at a MIDDLE level binds, with the leaf and the root
 * unlimited.  This is the shape a systemd scope leaves (the slice caps,
 * the scope does not) and the one the old code could not see at all: it
 * read the root's own memory.max, which does not exist.
 */
static MunitResult
test_chain_middle_binds(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int uncapped = uncapped_ncpus();
	(void)p; (void)d;

	make_tree(root, sizeof root, self, sizeof self,
	    NULL, NULL,                      /* the root: no files */
	    "200000 100000", "67108864",     /* the middle: 2 CPUs, 64 MiB */
	    "max 100000", "max");            /* the leaf: unlimited */
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, 67108864);
	if (uncapped >= 2)
		munit_assert_int(__os_ncpus(), ==, 2);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/* Limits at two levels: the SMALLER one binds, whichever level it is on,
 * because an ancestor's cap binds a descendant that sets a larger one. */
static MunitResult
test_chain_minimum(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int uncapped = uncapped_ncpus();
	(void)p; (void)d;

	/* The leaf is the smaller one. */
	make_tree(root, sizeof root, self, sizeof self,
	    NULL, NULL,
	    "800000 100000", "268435456",     /* middle: 8 CPUs, 256 MiB */
	    "200000 100000", "67108864");     /* leaf:   2 CPUs,  64 MiB */
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, 67108864);
	if (uncapped >= 8)
		munit_assert_int(__os_ncpus(), ==, 2);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);

	/* The middle is the smaller one. */
	make_tree(root, sizeof root, self, sizeof self,
	    NULL, NULL,
	    "200000 100000", "67108864",      /* middle: 2 CPUs,  64 MiB */
	    "800000 100000", "268435456");    /* leaf:   8 CPUs, 256 MiB */
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, 67108864);
	if (uncapped >= 8)
		munit_assert_int(__os_ncpus(), ==, 2);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/*
 * "0::/", which is what /proc/self/cgroup reads inside a container's
 * cgroup namespace: the chain is one level, the root, and its own files
 * are the limit.  That is the behaviour before the chain walk, so a
 * container must see exactly what it saw.
 */
static MunitResult
test_chain_namespace_root(const MunitParameter p[], void *d)
{
	char root[256], self[320], f[320];
	int uncapped = uncapped_ncpus();
	FILE *fp;
	(void)p; (void)d;

	make_tree(root, sizeof root, self, sizeof self,
	    "200000 100000", "67108864",      /* the root HAS the limit */
	    "max 100000", "max",
	    "max 100000", "max");
	/* Rewrite the fake /proc/self/cgroup as a namespaced process sees
	 * it: its own cgroup IS the root. */
	snprintf(f, sizeof f, "%s/self", root);
	munit_assert_not_null(fp = fopen(f, "w"));
	munit_assert_true(fputs("0::/\n", fp) >= 0);
	munit_assert_int(fclose(fp), ==, 0);

	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, 67108864);
	if (uncapped >= 2)
		munit_assert_int(__os_ncpus(), ==, 2);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/* No limit anywhere in the chain -> the uncapped host numbers. */
static MunitResult
test_chain_unlimited(const MunitParameter p[], void *d)
{
	char root[256], self[320];
	int64_t host = uncapped_mem_max();
	int uncapped = uncapped_ncpus();
	(void)p; (void)d;

	make_tree(root, sizeof root, self, sizeof self,
	    NULL, NULL, "max 100000", "max", "max 100000", "max");
	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, host);
	munit_assert_int(__os_ncpus(), ==, uncapped);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

/* A cgroup v1 /proc/self/cgroup (controller names, not "0::") has its
 * limits elsewhere, so the walk gives up and the host numbers stand. */
static MunitResult
test_chain_v1_ignored(const MunitParameter p[], void *d)
{
	char root[256], self[320], f[320];
	int64_t host = uncapped_mem_max();
	FILE *fp;
	(void)p; (void)d;

	make_tree(root, sizeof root, self, sizeof self,
	    NULL, NULL, "200000 100000", "67108864", "max 100000", "max");
	snprintf(f, sizeof f, "%s/self", root);
	munit_assert_not_null(fp = fopen(f, "w"));
	munit_assert_true(fputs("11:memory:/a/b\n", fp) >= 0);
	munit_assert_int(fclose(fp), ==, 0);

	__xtc_os_cgroup_self_override(self, root);
	munit_assert_int64(__os_mem_max(), ==, host);
	__xtc_os_cgroup_self_override(NULL, NULL);
	kill_tree(root);
	return MUNIT_OK;
}

static MunitTest tests[] = {
	{ "/ncpus_cgroup_one",     test_ncpus_cgroup_one,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ncpus_cgroup_max",     test_ncpus_cgroup_max,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ncpus_cgroup_missing", test_ncpus_cgroup_missing, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/ncpus_cgroup_ceil",    test_ncpus_cgroup_ceil,    NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/cpu_quota_public",     test_cpu_quota_public,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_max_cgroup_numeric", test_mem_max_cgroup_numeric, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_max_cgroup_max",     test_mem_max_cgroup_max,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_max_cgroup_missing", test_mem_max_cgroup_missing, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_avail_host",         test_mem_avail_host,         NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_avail_cgroup_headroom", test_mem_avail_cgroup_headroom, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_avail_cgroup_full",  test_mem_avail_cgroup_full,  NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_avail_chain_minimum", test_mem_avail_chain_minimum, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/mem_avail_no_current",   test_mem_avail_no_current,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chain_middle_binds",     test_chain_middle_binds,     NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chain_minimum",          test_chain_minimum,          NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chain_namespace_root",   test_chain_namespace_root,   NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chain_unlimited",        test_chain_unlimited,        NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ "/chain_v1_ignored",       test_chain_v1_ignored,       NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL },
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
static const MunitSuite suite = { "/m1/cpu_cgroup", tests, NULL, 1, MUNIT_SUITE_OPTION_NONE };
int main(int argc, char *argv[]) { return munit_suite_main(&suite, NULL, argc, argv); }

#else /* !__linux__: no cgroup seam; nothing to test here. */

int
main(void)
{
	return 0;
}

#endif
