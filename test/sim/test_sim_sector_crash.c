/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_sector_crash.c
 *	The out-of-order sector crash model (xtc_sim_io_sector_crash_enable)
 *	on its own: no storage engine, one fiber writing one file.
 *
 *	Per seed, the file starts with BASE durable sectors (pattern 'D').
 *	The fiber overwrites some of them twice without an fsync (first
 *	'A', then 'B'), extends the file by EXT sectors ('E', and the last
 *	of those half a sector long), fsyncs one more sector ('S') with an
 *	xtc_aio_fdatasync, and then writes it again ('T') without one.  The
 *	crash then keeps a seeded subset of the unsynced sectors.
 *
 *	Invariants (each a FAIL line naming the seed):
 *	  WHOLE     every sector holds one pattern end to end (never torn
 *	            inside a sector), and only its newest bytes or the bytes
 *	            its last fsync left: an overwritten sector is 'B' or
 *	            'D', never 'A' (plant 220 reverts it to 'A'); an
 *	            extending sector is 'E' or zeros; the synced sector is
 *	            'T' or 'S'.
 *	  SIZE      the size is the larger of the durable size and the end
 *	            of the last surviving extending sector.
 *	  BOTH      over the sweep at survive 500, every kind of dirty
 *	            sector both survived and reverted at least once.
 *	  EXTREMES  survive 1000 keeps every write, survive 0 reverts every
 *	            unsynced one (the synced 'S' stays).
 *	  REPORT    xtc_sim_io_sector_reverted counts what the crash put back.
 *	  REPLAY    the same seed gives the same image.
 *	  RANGE     past the 65536-sector bound the crash returns
 *	            XTC_E_RESOURCE, and still applies the model to what it
 *	            recorded.
 *	  OFF       disarmed (and with the write-back model off) the crash
 *	            changes nothing.
 *	  DSYNC     a write through an XTC_FS_DSYNC descriptor is durable when
 *	            it returns: survive 0 keeps it, and the size it reached,
 *	            and still reverts a write to the same file through a plain
 *	            descriptor.
 *
 *	usage: test_sim_sector_crash [base [count]]   (default 1 64)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define SECT  512
#define BASE  16             /* durable sectors at the start */
#define OVER  8              /* of which overwritten twice: 0..7 */
#define SYNC  9              /* the sector fsynced, then rewritten */
#define EXT   8              /* sectors appended past BASE */
#define NSECT (BASE + EXT)
#define FSIZE ((BASE + EXT - 1) * SECT + SECT / 2)  /* last one is half */

static char g_path[600];
static int g_fd = -1;
static size_t g_n;             /* the writers' unchecked counts */
static int g_bad;
static unsigned char g_img[NSECT * SECT];
static long g_size;

#define FAILF(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); \
	g_bad++; } while (0)

static void
fill(unsigned char *b, int c, size_t n)
{
	memset(b, c, n);
}

/* The workload, as a fiber: every write and sync goes through xtc_aio. */
static void
writer(void *arg)
{
	unsigned char b[SECT];
	int k;

	(void)arg;
	for (k = 0; k < OVER; k++) {
		fill(b, 'A', SECT);
		(void)xtc_aio_pwrite(g_fd, b, SECT, (int64_t)k * SECT, &g_n);
	}
	for (k = 0; k < OVER; k++) {
		fill(b, 'B', SECT);
		(void)xtc_aio_pwrite(g_fd, b, SECT, (int64_t)k * SECT, &g_n);
	}
	for (k = 0; k < EXT; k++) {
		fill(b, 'E', SECT);
		(void)xtc_aio_pwrite(g_fd, b, k == EXT - 1 ? SECT / 2 : SECT,
		    (int64_t)(BASE + k) * SECT, &g_n);
	}
}

/* Lay down the durable base: BASE 'D' sectors, fsynced, off the sim. */
static int
base_file(void)
{
	unsigned char b[BASE * SECT];

	fill(b, 'D', sizeof b);
	if (ftruncate(g_fd, 0) != 0 ||
	    pwrite(g_fd, b, sizeof b, 0) != (ssize_t)sizeof b ||
	    fsync(g_fd) != 0)
		return -1;
	return 0;
}

static void
writer_all(void *arg)
{
	unsigned char b[SECT];

	(void)arg;
	/* The synced sector: written, fdatasynced (everything dirty so far
	 * is durable), then written again unsynced. */
	fill(b, 'S', SECT);
	(void)xtc_aio_pwrite(g_fd, b, SECT, (int64_t)SYNC * SECT, &g_n);
	(void)xtc_aio_fdatasync(g_fd);
	fill(b, 'T', SECT);
	(void)xtc_aio_pwrite(g_fd, b, SECT, (int64_t)SYNC * SECT, &g_n);
	writer(NULL);
}

static int
read_image(void)
{
	struct stat st;
	ssize_t n;

	memset(g_img, 0, sizeof g_img);
	if (stat(g_path, &st) != 0)
		return -1;
	g_size = (long)st.st_size;
	n = pread(g_fd, g_img, sizeof g_img, 0);
	return n < 0 ? -1 : 0;
}

/* One run: base, workload under the simulator, crash.  Returns the
 * crash's rc. */
static int
run(uint64_t seed, unsigned survive, int arm)
{
	xtc_exec_t *e = NULL;
	int rc;

	if (base_file() != 0 ||
	    xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = 1 }, &e) != XTC_OK)
		return -100;
	xtc_sim_io_wb_enable(arm);
	if (xtc_sim_io_sector_crash_enable(arm, survive) != XTC_OK) {
		xtc_exec_destroy(e);
		return -101;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), writer_all, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(e, seed, 100000);
	xtc_exec_destroy(e);
	if (rc != XTC_OK)
		return -102;
	rc = xtc_sim_io_ns_crash();
	if (read_image() != 0)
		rc = -103;
	return rc;
}

/* The pattern sector s holds end to end, or -1 if it is torn; a sector
 * past the size reads as 0. */
static int
sector_pattern(int s)
{
	const unsigned char *p = g_img + (size_t)s * SECT;
	long end = g_size - (long)s * SECT;
	int k, n;

	if (end <= 0)
		return 0;
	n = end < SECT ? (int)end : SECT;
	for (k = 1; k < n; k++)
		if (p[k] != p[0])
			return -1;
	return p[0];
}

/*
 * Check one image against the model's rules; count each dirty kind's
 * outcomes in kept[] / rev[] (0 overwritten, 1 extending, 2 synced).
 * Returns the number of sectors that are not their newest bytes.
 */
static int
check_image(uint64_t seed, unsigned survive, int kept[3], int rev[3])
{
	int s, c, last_e = -1, reverted = 0;
	long want;

	for (s = 0; s < NSECT; s++) {
		c = sector_pattern(s);
		if (c < 0) {
			FAILF("seed 0x%016llx WHOLE: sector %d is torn",
			    (unsigned long long)seed, s);
			continue;
		}
		if (s < OVER) {
			if (c == 'A')
				FAILF("seed 0x%016llx WHOLE: sector %d "
				    "reverted to bytes that were never durable "
				    "('A', want 'B' or 'D')",
				    (unsigned long long)seed, s);
			else if (c != 'B' && c != 'D')
				FAILF("seed 0x%016llx WHOLE: sector %d holds "
				    "0x%02x", (unsigned long long)seed, s, c);
			kept[0] += c == 'B';
			rev[0] += c == 'D';
			reverted += c == 'D';
		} else if (s == SYNC) {
			if (c != 'T' && c != 'S')
				FAILF("seed 0x%016llx WHOLE: the synced sector "
				    "holds 0x%02x (want 'T' or 'S')",
				    (unsigned long long)seed, c);
			kept[2] += c == 'T';
			rev[2] += c == 'S';
			reverted += c == 'S';
		} else if (s < BASE) {
			if (c != 'D')
				FAILF("seed 0x%016llx WHOLE: unwritten sector "
				    "%d holds 0x%02x", (unsigned long long)seed,
				    s, c);
		} else {
			if (c != 'E' && c != 0)
				FAILF("seed 0x%016llx WHOLE: extending sector "
				    "%d holds 0x%02x", (unsigned long long)seed,
				    s, c);
			if (c == 'E')
				last_e = s;
			kept[1] += c == 'E';
			rev[1] += c == 0;
			reverted += c == 0;
		}
	}
	want = (long)BASE * SECT;
	if (last_e >= 0)
		want = last_e == NSECT - 1 ? FSIZE : (long)(last_e + 1) * SECT;
	if (g_size != want)
		FAILF("seed 0x%016llx SIZE: %ld bytes, want %ld (survive %u)",
		    (unsigned long long)seed, g_size, want, survive);
	return reverted;
}

/* The bound: 65536 sectors recorded, then one more write. */
static void
writer_big(void *arg)
{
	static unsigned char b[1 << 20];
	int k;

	(void)arg;
	fill(b, 'X', sizeof b);
	for (k = 0; k < 32; k++)          /* 32 MiB = 65536 sectors */
		(void)xtc_aio_pwrite(g_fd, b, sizeof b, (int64_t)k << 20, &g_n);
	(void)xtc_aio_pwrite(g_fd, b, SECT, (int64_t)32 << 20, &g_n);
}

static void
check_range(void)
{
	xtc_exec_t *e = NULL;
	int rc;

	if (ftruncate(g_fd, 0) != 0 || fsync(g_fd) != 0 ||
	    xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = 1 }, &e) != XTC_OK) {
		FAILF("RANGE: setup failed");
		return;
	}
	xtc_sim_io_wb_enable(1);
	(void)xtc_sim_io_sector_crash_enable(1, 0);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), writer_big, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(e, 7, 100000);
	xtc_exec_destroy(e);
	if (rc != XTC_OK) {
		FAILF("RANGE: run rc %d", rc);
		return;
	}
	rc = xtc_sim_io_ns_crash();
	if (rc != XTC_E_RESOURCE)
		FAILF("RANGE: the crash past the bound returned %d, want "
		    "XTC_E_RESOURCE", rc);
	if (read_image() != 0 || g_size != 0)
		FAILF("RANGE: survive 0 left %ld bytes of what it recorded",
		    g_size);
	if (xtc_sim_io_sector_reverted(g_path, NULL) != 65536)
		FAILF("RANGE: reverted %d sectors, want 65536",
		    xtc_sim_io_sector_reverted(g_path, NULL));
}

/* The DSYNC workload: sector 0 through the plain fd, sectors 10 and 11
 * and one appended sector through the DSYNC fd, no fsync. */
static int g_dfd = -1;

static void
writer_dsync(void *arg)
{
	unsigned char b[SECT];
	int k;

	(void)arg;
	fill(b, 'A', SECT);
	(void)xtc_aio_pwrite(g_fd, b, SECT, 0, &g_n);
	fill(b, 'Y', SECT);
	for (k = 10; k <= 11; k++)
		(void)xtc_aio_pwrite(g_dfd, b, SECT, (int64_t)k * SECT, &g_n);
	(void)xtc_aio_pwrite(g_dfd, b, SECT, (int64_t)BASE * SECT, &g_n);
}

static void
check_dsync(void)
{
	xtc_exec_t *e = NULL;
	int rc;

	if (base_file() != 0 ||
	    xtc_fs_open(g_path, XTC_FS_WRITE | XTC_FS_DSYNC, &g_dfd) != XTC_OK ||
	    xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = 1 }, &e) != XTC_OK) {
		FAILF("DSYNC: setup failed");
		return;
	}
	xtc_sim_io_wb_enable(1);
	(void)xtc_sim_io_sector_crash_enable(1, 0);
	(void)xtc_proc_spawn(xtc_exec_loop(e, 0), writer_dsync, NULL, NULL,
	    NULL);
	rc = xtc_sim_exec_run(e, 13, 100000);
	xtc_exec_destroy(e);
	if (rc == XTC_OK)
		rc = xtc_sim_io_ns_crash();
	(void)xtc_fs_close(g_dfd);
	g_dfd = -1;
	if (rc != XTC_OK || read_image() != 0) {
		FAILF("DSYNC: run/crash rc %d", rc);
		return;
	}
	if (sector_pattern(10) != 'Y' || sector_pattern(11) != 'Y' ||
	    sector_pattern(BASE) != 'Y')
		FAILF("DSYNC: survive 0 reverted a write that returned through "
		    "an XTC_FS_DSYNC descriptor (sectors 10 11 %d: 0x%02x "
		    "0x%02x 0x%02x)", BASE, sector_pattern(10),
		    sector_pattern(11), sector_pattern(BASE));
	if (g_size != (long)(BASE + 1) * SECT)
		FAILF("DSYNC: size %ld, want %ld", g_size,
		    (long)(BASE + 1) * SECT);
	if (sector_pattern(0) != 'D')
		FAILF("DSYNC: the plain fd's unsynced write survived survive 0 "
		    "(0x%02x)", sector_pattern(0));
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, seed;
	int count = argc > 2 ? atoi(argv[2]) : 64, i, rc, k;
	int kept[3] = { 0, 0, 0 }, rev[3] = { 0, 0, 0 }, k2[3], r2[3];
	unsigned char first[sizeof g_img];
	long first_size;
	unsigned dirty = 0;
	const char *td = getenv("TMPDIR");

	snprintf(g_path, sizeof g_path, "%s/sim_sect_XXXXXX",
	    td != NULL && *td != '\0' ? td : "/tmp");
	if ((g_fd = mkstemp(g_path)) < 0) {
		printf("FAIL: cannot create %s\n", g_path);
		return 1;
	}
	printf("== sector crash model: %d seeds from %llu ==\n", count,
	    (unsigned long long)base);

	/* A fair coin over many seeds: the rules, both outcomes, replay. */
	for (i = 0; i < count; i++) {
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)i + 1);
		if ((rc = run(seed, 500, 1)) != XTC_OK) {
			FAILF("seed 0x%016llx: run/crash rc %d",
			    (unsigned long long)seed, rc);
			continue;
		}
		k = check_image(seed, 500, kept, rev);
		if (xtc_sim_io_sector_reverted(g_path, &dirty) != k ||
		    dirty != OVER + EXT + 1)
			FAILF("seed 0x%016llx REPORT: reverted %d of %u, the "
			    "image shows %d of %d", (unsigned long long)seed,
			    xtc_sim_io_sector_reverted(g_path, NULL), dirty, k,
			    OVER + EXT + 1);
		memcpy(first, g_img, sizeof first);
		first_size = g_size;
		if ((rc = run(seed, 500, 1)) != XTC_OK ||
		    g_size != first_size ||
		    memcmp(first, g_img, sizeof first) != 0)
			FAILF("seed 0x%016llx REPLAY: a second run gave another "
			    "image (rc %d)", (unsigned long long)seed, rc);
	}
	for (k = 0; k < 3; k++)
		if (count >= 16 && (kept[k] == 0 || rev[k] == 0))
			FAILF("BOTH: dirty kind %d kept %d, reverted %d", k,
			    kept[k], rev[k]);

	/* The extremes. */
	memset(k2, 0, sizeof k2);
	memset(r2, 0, sizeof r2);
	if ((rc = run(11, 1000, 1)) != XTC_OK)
		FAILF("EXTREMES: survive 1000 rc %d", rc);
	else if (check_image(11, 1000, k2, r2) != 0)
		FAILF("EXTREMES: survive 1000 reverted a sector");
	memset(k2, 0, sizeof k2);
	memset(r2, 0, sizeof r2);
	if ((rc = run(11, 0, 1)) != XTC_OK)
		FAILF("EXTREMES: survive 0 rc %d", rc);
	else if (check_image(11, 0, k2, r2) != OVER + EXT + 1 ||
	    g_size != (long)BASE * SECT)
		FAILF("EXTREMES: survive 0 kept a sector (size %ld)", g_size);

	/* Disarmed: the crash leaves the file as the run wrote it. */
	if ((rc = run(11, 0, 0)) != XTC_OK)
		FAILF("OFF: rc %d", rc);
	else if (sector_pattern(0) != 'B' || sector_pattern(SYNC) != 'T' ||
	    g_size != FSIZE)
		FAILF("OFF: the disarmed crash changed the file");

	check_range();
	check_dsync();
	(void)xtc_sim_io_sector_crash_enable(0, 0);
	xtc_sim_io_wb_enable(0);
	(void)close(g_fd);
	(void)unlink(g_path);
	if (g_bad != 0) {
		printf("FAIL: %d violation(s)\n", g_bad);
		return 1;
	}
	printf("OK: sector crash model -- %d seeds x2 (replayed), every "
	    "sector whole and new or durable, kept/reverted %d/%d "
	    "overwritten, %d/%d extending, %d/%d synced-then-rewritten; "
	    "extremes, report, bound, off and dsync checked\n", count, kept[0],
	    rev[0], kept[1], rev[1], kept[2], rev[2]);
	return 0;
}
