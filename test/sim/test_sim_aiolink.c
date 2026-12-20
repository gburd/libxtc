/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/sim/test_sim_aiolink.c
 *	xtc_aio_submitn's linked chains (XTC_AIO_LINK) under the simulator,
 *	with seeded I/O faults: short transfers, EIO from a sync, and
 *	reordered completion.
 *
 *	Per seed, F fibers each run C group commits on one shared log file.
 *	A commit is one xtc_aio_submitn of [write LINK, fdatasync] for the
 *	fiber's own 512-byte record at its own offset, plus an unlinked read
 *	of an earlier record in the same call.  The fiber acknowledges the
 *	commit only when the sync's res is 0.  Then the write-back crash
 *	model drops everything no sync made durable.
 *
 *	Invariants (each a FAIL line naming the seed):
 *	  LINK      a request after a short or failed one in its chain has
 *	            res XTC_E_SYS(ECANCELED): it never ran (plant 254 runs
 *	            it, and a sync behind a short write then reports 0).
 *	  DURABLE   every acknowledged record is in the file after the crash,
 *	            whole.
 *	  ALONE     an unlinked request is never cancelled.
 *	  REPLAY    the same seed gives the same results, request by request.
 *	  INLINE    one more run with the faults off, where every request
 *	            completes at submit and posts no wake, finishes with
 *	            LINK, DURABLE and ALONE intact (davros report 45).
 *
 *	usage: test_sim_aiolink [base [count]]   (default 0 64)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_exec.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define F    4               /* fibers */
#define C    6               /* commits per fiber */
#define REC  512             /* one record */

static char g_path[600];
static int g_fd = -1;
static int g_bad;
static int g_acked[F][C];
static int64_t g_res[F][C][3];
static int g_cancels, g_breaks;
static int g_faults = 1;   /* 0: every completion inline, for INLINE */

#define FAILF(...) do { printf("  FAIL: " __VA_ARGS__); printf("\n"); \
	g_bad++; } while (0)

static int64_t
rec_off(int f, int k)
{
	return (int64_t)(f * C + k) * REC;
}

static void
committer(void *arg)
{
	int f = (int)(intptr_t)arg, k;
	unsigned char rec[REC], back[REC];

	for (k = 0; k < C; k++) {
		xtc_aio_req_t r[3] = { XTC_AIO_REQ_INIT, XTC_AIO_REQ_INIT,
		    XTC_AIO_REQ_INIT };

		memset(rec, 'a' + f * C + k, sizeof rec);
		r[0].op = XTC_AIO_OP_WRITE;
		r[0].fd = g_fd;
		r[0].buf = rec;
		r[0].len = REC;
		r[0].off = rec_off(f, k);
		r[0].flags = XTC_AIO_LINK;
		r[1].op = XTC_AIO_OP_FDATASYNC;
		r[1].fd = g_fd;
		r[2].op = XTC_AIO_OP_READ;
		r[2].fd = g_fd;
		r[2].buf = back;
		r[2].len = REC;
		r[2].off = rec_off(f, k > 0 ? k - 1 : 0);
		if (xtc_aio_submitn(r, 3, 0) != XTC_OK) {
			g_bad++;
			printf("  FAIL: xtc_aio_submitn refused a valid batch\n");
			return;
		}
		g_res[f][k][0] = r[0].res;
		g_res[f][k][1] = r[1].res;
		g_res[f][k][2] = r[2].res;
		g_acked[f][k] = r[0].res == REC && r[1].res == 0;
	}
}

/* One run; 0, or -1 if the harness failed. */
static int
run(uint64_t seed)
{
	xtc_exec_t *e = NULL;
	int f, rc;

	memset(g_acked, 0, sizeof g_acked);
	memset(g_res, 0, sizeof g_res);
	if (ftruncate(g_fd, 0) != 0 || fsync(g_fd) != 0 ||
	    xtc_exec_create(&(xtc_exec_opts_t){ .size = sizeof(xtc_exec_opts_t),
	    .n_loops = 1 }, &e) != XTC_OK)
		return -1;
	xtc_sim_io_wb_enable(1);
	(void)xtc_sim_io_sector_crash_enable(1, 0);
	if (g_faults)
		xtc_sim_io_faults_enable(1000, 50000, 150);
	for (f = 0; f < F; f++)
		(void)xtc_proc_spawn(xtc_exec_loop(e, 0), committer,
		    (void *)(intptr_t)f, NULL, NULL);
	rc = xtc_sim_exec_run(e, seed, 1000000);
	xtc_sim_io_faults_disable();
	xtc_exec_destroy(e);
	if (rc != XTC_OK)
		return -1;
	return xtc_sim_io_ns_crash() == XTC_OK ? 0 : -1;
}

static void
check(uint64_t seed)
{
	unsigned char got[REC], want[REC];
	int f, k;

	for (f = 0; f < F; f++)
		for (k = 0; k < C; k++) {
			int64_t w = g_res[f][k][0], s = g_res[f][k][1];

			if (g_res[f][k][2] == XTC_E_SYS(ECANCELED))
				FAILF("seed 0x%016llx ALONE: fiber %d commit %d: "
				    "an unlinked read was cancelled",
				    (unsigned long long)seed, f, k);
			if (w != REC) {
				g_breaks++;
				if (s != XTC_E_SYS(ECANCELED))
					FAILF("seed 0x%016llx LINK: a link ran "
					    "after a broken one (fiber %d "
					    "commit %d: write %lld, sync %lld)",
					    (unsigned long long)seed, f, k,
					    (long long)w, (long long)s);
				else
					g_cancels++;
			}
			if (!g_acked[f][k])
				continue;
			memset(want, 'a' + f * C + k, sizeof want);
			if (pread(g_fd, got, REC, rec_off(f, k)) != REC ||
			    memcmp(got, want, REC) != 0)
				FAILF("seed 0x%016llx DURABLE: fiber %d commit %d "
				    "was acknowledged and is not in the file",
				    (unsigned long long)seed, f, k);
		}
}

int
main(int argc, char **argv)
{
	uint64_t base = argc > 1 ? strtoull(argv[1], NULL, 0) : 0, seed;
	int count = argc > 2 ? atoi(argv[2]) : 64, i, acked = 0, f, k;
	int64_t first[F][C][3];
	const char *td = getenv("TMPDIR");

	snprintf(g_path, sizeof g_path, "%s/sim_aiolink_XXXXXX",
	    td != NULL && *td != '\0' ? td : "/tmp");
	if ((g_fd = mkstemp(g_path)) < 0) {
		printf("FAIL: cannot create %s\n", g_path);
		return 1;
	}
	printf("== xtc_aio_submitn chains: %d seeds from %llu ==\n", count,
	    (unsigned long long)base);
	for (i = 0; i < count; i++) {
		seed = 0x9E3779B97F4A7C15ull * (base + (uint64_t)i + 1);
		if (run(seed) != 0) {
			FAILF("seed 0x%016llx: run/crash failed",
			    (unsigned long long)seed);
			continue;
		}
		check(seed);
		for (f = 0; f < F; f++)
			for (k = 0; k < C; k++)
				acked += g_acked[f][k];
		memcpy(first, g_res, sizeof first);
		if (run(seed) != 0 || memcmp(first, g_res, sizeof first) != 0)
			FAILF("seed 0x%016llx REPLAY: a second run gave other "
			    "results", (unsigned long long)seed);
	}
	if (count >= 16 && g_breaks == 0)
		FAILF("COVERAGE: no chain broke in %d seeds (the faults never "
		    "reached a linked write)", count);
	g_faults = 0;
	seed = 0x9E3779B97F4A7C15ull * (base + 1);
	if (run(seed) != 0)
		FAILF("INLINE: the run with every request completing at "
		    "submit failed");
	else
		check(seed);
	(void)xtc_sim_io_sector_crash_enable(0, 0);
	xtc_sim_io_wb_enable(0);
	(void)close(g_fd);
	(void)unlink(g_path);
	if (g_bad != 0) {
		printf("FAIL: %d violation(s)\n", g_bad);
		return 1;
	}
	printf("OK: xtc_aio_submitn chains -- %d seeds x2 (replayed), %d "
	    "commits acknowledged and durable, %d broken chains all "
	    "cancelled (%d)\n", count, acked, g_breaks, g_cancels);
	return 0;
}
