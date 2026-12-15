/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_wal_stamp.c
 *	DST: sqlxtc's segmented WAL (examples/06_sqlxtc/wal.c) tells a torn
 *	tail from damage at rest for every payload.  A segment's frames
 *	carry a non-zero stamp at every 512th byte, so a 512-byte file
 *	sector whose share of a frame is all zero was never written, even
 *	when the row is a zero BLOB.  Per seed, over one log:
 *
 *	  commit  committer fibers on two loops commit a seeded mix of text
 *	          records, all-zero records of 600 to 3000 bytes, and a
 *	          2 MiB all-zero record (wal.c's direct path), under the
 *	          simulator (seeded I/O latency, buggify, a pessimal
 *	          scheduler on part of the sweep); then a clean close.  On
 *	          half the seeds the log starts from a version 1 segment
 *	          (unstamped frames, as builds before the stamp wrote them),
 *	          built here byte by byte;
 *	  tear    one 512-byte file sector of a frame of the newest segment
 *	          is zeroed (an inner sector of an all-zero record when
 *	          there is one), and the frames after it get the plain first
 *	          stamp (none marks a flush boundary): the image of one
 *	          write the device did not finish.  The log must read up to
 *	          that frame and no further, and the append open must accept
 *	          it;
 *	  commit  more commits after the open's cut, then a clean close;
 *	  flip    one bit of an all-zero record of the newest segment with
 *	          whole frames after it is flipped (the frame now where the
 *	          torn one was, on half the seeds): damage at rest.  The scan
 *	          and the append open must refuse the log.  The bit is put
 *	          back;
 *	  newest  one bit of the newest durable frame, outside its length
 *	          field, is flipped: it is whole, so it was written in full
 *	          and changed at rest, and the log must be refused although
 *	          nothing follows it.  The bit is put back;
 *	  block   a few more commits after a reopen, then the aligned 4 KiB
 *	          blocks holding two adjacent frames of the newest segment
 *	          are zeroed, a lost write at rest, with the first frame of
 *	          those commits (the first flush after an open, which marks a
 *	          flush boundary) whole after them.  The log must be refused.
 *	          A seed with no such pair skips it; the sweep fails if no
 *	          seed ran it.
 *
 *	Invariants, each a "FAIL" line naming the seed:
 *	  DURABILITY  after a clean close every acknowledged record reads
 *	              back, exactly;
 *	  TEAR        a frame with an all-zero sector does not check, and
 *	              the log ends there, keeping every frame before it;
 *	  DAMAGE      a flipped bit with whole frames after it, a flipped bit
 *	              in the newest durable frame, and a zeroed block before
 *	              a flush boundary refuse the log (never end it there,
 *	              dropping acknowledged commits);
 *	  REPLAY      a second run of the seed assigns the same LSNs and
 *	              reads the same log.
 *
 *	The oracle is built from the commit side: a frame's place comes
 *	from its WAL address and its size from wal.h's description of the
 *	segment frame, not from the reader under test.
 *
 *	usage: test_sim_wal_stamp [base [count]]
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../examples/06_sqlxtc/wal.c"

#include "xtc_exec.h"
#include "sim_int.h"

#define N_LOOPS   2
#define N_CMT     4
#define QUOTA1    30              /* records per committer, first run */
#define QUOTA2    12              /* ... second run */
#define QUOTA3    2               /* ... third run (the block event) */
#define MAX_LSN   512
#define V1_N      6               /* frames of the version 1 segment */
#define SEG_BYTES (4u << 20)
#define BIG_LEN   ((2u << 20) + 77)
#define MAX_STEPS 4000000L

struct rec {                      /* one acknowledged record, by LSN */
	int      acked;
	uint32_t slot, seq, len;
	uint64_t wa;
	int      found;
};

static uint64_t    g_seed;
static wal_t      *g_wal;
static char        g_dir[256];
static struct rec  g_rec[MAX_LSN];
static uint32_t    g_quota;
static uint32_t    g_seq0;         /* first sequence number of the run */
static int         g_errs;
static uint64_t    g_fp;

/* A seeded draw for the test's own choices, outside the sim streams. */
static uint64_t
mix(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

/* Record (slot, seq)'s length and kind: 0 text, 1 zero, 2 big zero.
 * Slot 0's record 3 of the first run is the big one. */
static uint32_t
rec_len(uint32_t slot, uint32_t seq, int *zero)
{
	uint64_t h = mix(g_seed ^ ((uint64_t)slot << 32 | seq));

	*zero = 1;
	if (slot == 0 && seq == 3)
		return BIG_LEN;
	if (h % 3 != 0)
		return 600u + (uint32_t)(h >> 8) % 2401u;
	*zero = 0;
	return 16u + (uint32_t)(h >> 8) % 200u;
}

/* Byte i of record (slot, seq): the id in bytes 0..7, then zeros or a
 * text pattern. */
static uint8_t
rec_byte(uint32_t slot, uint32_t seq, uint32_t i, int zero)
{
	if (i < 8)
		return (uint8_t)((i < 4 ? slot : seq) >> (8 * (i % 4)));
	return zero ? 0 : (uint8_t)('a' + (slot * 7 + seq + i) % 26);
}

static void
rec_fill(uint8_t *b, uint32_t slot, uint32_t seq, uint32_t len, int zero)
{
	uint32_t i;

	memset(b, 0, len);
	for (i = 0; i < len && (i < 8 || !zero); i++)
		b[i] = rec_byte(slot, seq, i, zero);
}

static void
committer(void *arg)
{
	uint32_t slot = (uint32_t)(uintptr_t)arg, seq, len;
	uint8_t *buf = malloc(BIG_LEN);
	uint64_t lsn, wa;
	int zero;

	if (buf == NULL) {
		g_errs++;
		return;
	}
	for (seq = g_seq0; seq < g_seq0 + g_quota; seq++) {
		len = rec_len(slot, seq, &zero);
		rec_fill(buf, slot, seq, len, zero);
		lsn = wa = 0;
		if (wal_commit_wa(g_wal, buf, len, &lsn, &wa) != XTC_OK ||
		    lsn == 0 || lsn >= MAX_LSN) {
			g_errs++;
			break;
		}
		g_rec[lsn].acked = 1;
		g_rec[lsn].slot = slot;
		g_rec[lsn].seq = seq;
		g_rec[lsn].len = len;
		g_rec[lsn].wa = wa;
		g_fp = (g_fp ^ (lsn << 20 ^ slot << 16 ^ seq)) * 0x100000001B3ull;
		if (seq % 5 == 4)
			(void)xtc_proc_sleep((int64_t)(mix(lsn) % 200) * 1000);
	}
	free(buf);
}

/* 1 if acknowledged LSN l holds an all-zero record. */
static int
is_zero(uint64_t l)
{
	int zero;

	(void)rec_len(g_rec[l].slot, g_rec[l].seq, &zero);
	return zero;
}

/* The segment file seg. */
static void
seg_path(uint32_t seg, char *p, size_t cap)
{
	snprintf(p, cap, "%s/wal-%08u.log", g_dir, seg);
}

/* Segment seg's header version (bytes 8..11), or 0. */
static uint32_t
seg_ver(uint32_t seg)
{
	char p[300];
	uint32_t v = 0;
	int fd;

	seg_path(seg, p, sizeof p);
	if ((fd = open(p, O_RDONLY)) < 0)
		return 0;
	if (pread(fd, &v, 4, 8) != 4)
		v = 0;
	close(fd);
	return v;
}

/* The file extent [*a, *b) of LSN l's frame, from its WAL address and
 * the frame format of its segment's version. */
static void
frame_extent(uint64_t l, off_t *a, off_t *b)
{
	int st = seg_ver(WAL_WA_SEG(g_rec[l].wa)) >= 2;

	*a = (off_t)WAL_WA_OFF(g_rec[l].wa) - (st ? WAL_SEG_BODY_AT : 12);
	*b = *a + (off_t)(st ? wal_seg_frame_bytes(g_rec[l].len) :
	    20u + (uint64_t)g_rec[l].len);
}

static int
scan_cb(uint64_t lsn, uint64_t wa, const void *rec, uint32_t len, void *u)
{
	const uint8_t *p = rec;
	struct rec *r;
	uint32_t i;
	int zero;

	(void)u;
	g_fp = (g_fp ^ lsn ^ wa << 1) * 0x100000001B3ull;
	if (lsn >= MAX_LSN || !g_rec[lsn].acked) {
		g_errs++;
		return 0;
	}
	r = &g_rec[lsn];
	if (len != r->len || wa != r->wa ||
	    rec_len(r->slot, r->seq, &zero) != len) {
		g_errs++;
		return 0;
	}
	for (i = 0; i < len; i++)
		if (p[i] != rec_byte(r->slot, r->seq, i, zero)) {
			g_errs++;
			return 0;
		}
	r->found = 1;
	return 0;
}

/* Scan the log; the scan's rc, with every record it read marked. */
static int
scan(void)
{
	int l;

	for (l = 0; l < MAX_LSN; l++)
		g_rec[l].found = 0;
	return wal_scan_segs(g_dir, 0, scan_cb, NULL);
}

static uint64_t
max_lsn(void)
{
	uint64_t l, m = 0;

	for (l = 1; l < MAX_LSN; l++)
		if (g_rec[l].acked)
			m = l;
	return m;
}

/* A version 1 segment 1 holding V1_N frames, LSNs 1..V1_N, as a build
 * before the stamp wrote it (tagged CRC32C trailers, host order). */
static int
v1_write(void)
{
	static uint8_t f[4096], zeros[WAL_SEG_HDR];
	uint8_t h[36];
	uint32_t v = 1, seg = 1, len, c;
	uint64_t first = 1, base = 0, lsn, trl;
	off_t at = WAL_SEG_HDR;
	char p[300];
	int fd, zero, ok = 1;

	seg_path(1, p, sizeof p);
	if ((fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600)) < 0)
		return -1;
	memset(h, 0, sizeof h);
	memcpy(h, "SXWALSEG", 8);
	memcpy(h + 8, &v, 4);
	memcpy(h + 12, &seg, 4);
	memcpy(h + 16, &first, 8);
	memcpy(h + 24, &base, 8);
	c = wal_crc32c(0, h, 32);
	memcpy(h + 32, &c, 4);
	ok &= pwrite(fd, zeros, sizeof zeros, 0) == (ssize_t)sizeof zeros;
	ok &= pwrite(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
	for (lsn = 1; lsn <= V1_N; lsn++) {
		len = rec_len(9, (uint32_t)lsn, &zero);
		rec_fill(f + 12, 9, (uint32_t)lsn, len, zero);
		memcpy(f, &lsn, 8);
		memcpy(f + 8, &len, 4);
		trl = WAL_SUM_TRL(wal_c32c(~0u, f, 12u + len));
		memcpy(f + 12 + len, &trl, 8);
		ok &= pwrite(fd, f, 20u + len, at) == (ssize_t)(20u + len);
		g_rec[lsn].acked = 1;
		g_rec[lsn].slot = 9;
		g_rec[lsn].seq = (uint32_t)lsn;
		g_rec[lsn].len = len;
		g_rec[lsn].wa = WAL_WA(1, (uint64_t)at + 12);
		at += 20 + (off_t)len;
	}
	ok &= pwrite(fd, zeros, sizeof zeros, at) == (ssize_t)sizeof zeros;
	close(fd);
	return ok ? 0 : -1;
}

/* One run of committers on the open log, then a clean close.  0, or -1. */
static int
commit_run(uint64_t seed, uint32_t seq0, uint32_t quota)
{
	xtc_exec_t *ex = NULL;
	xtc_proc_opts_t po = { .size = sizeof(xtc_proc_opts_t), .name = "cmt" };
	wal_opts_t wo;
	xtc_pid_t pid;
	uint32_t c;
	int rc;

	memset(&wo, 0, sizeof wo);
	wo.path = g_dir;
	wo.append = 1;
	wo.segment_bytes = SEG_BYTES;
	if (wal_open(&wo, &g_wal) != XTC_OK)
		return -1;
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = N_LOOPS }, &ex) !=
	    XTC_OK)
		return -1;
	g_seq0 = seq0;
	g_quota = quota;
	for (c = 0; c < N_CMT; c++)
		if (xtc_proc_spawn(xtc_exec_loop(ex, (int)(c % N_LOOPS)),
		    committer, (void *)(uintptr_t)c, &po, &pid) != XTC_OK)
			return -1;
	xtc_sim_io_faults_enable(20 * 1000LL, 300 * 1000LL, 0);
	xtc_sim_buggify_enable(400);
	if (seed >> 3 & 1)
		xtc_sim_sched_pessimal_enable(400);
	rc = xtc_sim_exec_run(ex, seed, MAX_STEPS);
	xtc_sim_buggify_disable();
	xtc_sim_io_faults_disable();
	xtc_exec_destroy(ex);
	wal_close(g_wal);
	g_wal = NULL;
	return rc == XTC_OK && g_errs == 0 ? 0 : -1;
}

/* Every acknowledged record reads back after a clean close. */
static int
check_durable(const char *when)
{
	uint64_t l;
	int rc = scan();

	if (rc != XTC_OK || g_errs != 0) {
		printf("  seed 0x%016llx: FAIL DURABILITY: the scan %s returned "
		    "%d (%d bad records)\n", (unsigned long long)g_seed, when,
		    rc, g_errs);
		return 1;
	}
	for (l = 1; l < MAX_LSN; l++)
		if (g_rec[l].acked && !g_rec[l].found) {
			printf("  seed 0x%016llx: FAIL DURABILITY: acknowledged "
			    "lsn %llu (%u bytes) missing %s\n",
			    (unsigned long long)g_seed, (unsigned long long)l,
			    g_rec[l].len, when);
			return 1;
		}
	return 0;
}

/* The newest segment number, and its frames' LSNs in [*lo, *hi]. */
static uint32_t
newest(uint64_t *lo, uint64_t *hi)
{
	uint64_t l;
	uint32_t s = 0;

	for (l = 1; l < MAX_LSN; l++)
		if (g_rec[l].acked && WAL_WA_SEG(g_rec[l].wa) > s)
			s = WAL_WA_SEG(g_rec[l].wa);
	*lo = *hi = 0;
	for (l = 1; l < MAX_LSN; l++)
		if (g_rec[l].acked && WAL_WA_SEG(g_rec[l].wa) == s) {
			if (*lo == 0)
				*lo = l;
			*hi = l;
		}
	return s;
}

/* Zero one 512-byte file sector's share of a frame of the newest
 * segment, then check the log ends just before that frame.  *t gets
 * its LSN and [*za, *zb) the zeroed bytes. */
static int
tear(uint64_t *t, off_t *za, off_t *zb)
{
	static const uint8_t zeros[WAL_SECTOR], plain = WAL_STAMP;
	uint64_t lo, hi, l, pick[MAX_LSN], n = 0, kept = 0;
	uint32_t seg = newest(&lo, &hi);
	off_t a, b, s, first;
	char p[300];
	int fd, rc;

	for (l = lo; l <= hi; l++) {
		frame_extent(l, &a, &b);
		if (is_zero(l) && b - a >= 2 * (off_t)WAL_SECTOR)
			pick[n++] = l;
	}
	*t = n > 0 ? pick[mix(g_seed ^ 0x7465) % n] :
	    lo + mix(g_seed ^ 0x7465) % (hi - lo + 1);
	frame_extent(*t, &a, &b);
	/* An inner sector when the frame has one, else its first share. */
	first = (a + (off_t)WAL_SECTOR - 1) & ~(off_t)(WAL_SECTOR - 1);
	if (first + (off_t)WAL_SECTOR <= b)
		s = first + (off_t)WAL_SECTOR * (off_t)(mix(g_seed ^ 0x5ec) %
		    (uint64_t)((b - first) / (off_t)WAL_SECTOR));
	else
		s = a & ~(off_t)(WAL_SECTOR - 1);
	*za = s > a ? s : a;
	*zb = s + (off_t)WAL_SECTOR < b ? s + (off_t)WAL_SECTOR : b;
	seg_path(seg, p, sizeof p);
	if ((fd = open(p, O_RDWR)) < 0)
		return 1;
	rc = pwrite(fd, zeros, (size_t)(*zb - *za), *za) != *zb - *za;
	/* One interrupted write: the frames after the torn one were written
	 * with it, so none of them marks a flush boundary (wal.c,
	 * WAL_STAMP_SYNC); the checksum leaves the stamps out. */
	for (l = *t + 1; l <= hi && !rc; l++) {
		frame_extent(l, &a, &b);
		rc = pwrite(fd, &plain, 1, a) != 1;
	}
	close(fd);
	if (rc)
		return 1;
	rc = scan();
	for (l = 1; l < MAX_LSN; l++)
		kept += g_rec[l].found;
	if (rc != XTC_OK || kept != *t - 1 || g_rec[*t].found) {
		printf("  seed 0x%016llx: FAIL TEAR: frame lsn %llu (%u bytes, "
		    "segment v%u) with an all-zero sector at %#llx: scan rc %d, "
		    "kept %llu frames, want %llu%s\n", (unsigned long long)g_seed,
		    (unsigned long long)*t, g_rec[*t].len, seg_ver(seg),
		    (unsigned long long)*za, rc, (unsigned long long)kept,
		    (unsigned long long)(*t - 1), g_rec[*t].found ?
		    " (the frame with an all-zero sector still checked)" : "");
		return 1;
	}
	/* The cut is the end of the log now: its frames were not durable. */
	for (l = *t; l < MAX_LSN; l++)
		g_rec[l].acked = 0;
	return 0;
}

/* XOR the byte at `at` of segment seg with x: 0, or -1. */
static int
seg_xor(uint32_t seg, off_t at, uint8_t x)
{
	uint8_t byte;
	char p[300];
	int fd, rc;

	seg_path(seg, p, sizeof p);
	if ((fd = open(p, O_RDWR)) < 0)
		return -1;
	rc = pread(fd, &byte, 1, at) == 1 ? 0 : -1;
	byte ^= x;
	if (rc == 0 && pwrite(fd, &byte, 1, at) != 1)
		rc = -1;
	close(fd);
	return rc;
}

/* The scan and the append open both refuse the log (XTC_E_IO); their
 * rcs in *rc and *orc. */
static int
refused(int *rc, int *orc)
{
	wal_opts_t wo;
	wal_t *w = NULL;

	*rc = scan();
	memset(&wo, 0, sizeof wo);
	wo.path = g_dir;
	wo.append = 1;
	wo.segment_bytes = SEG_BYTES;
	*orc = wal_open(&wo, &w);
	if (*orc == XTC_OK)
		wal_close(w);
	return *rc == XTC_E_IO && *orc == XTC_E_IO;
}

/* The acknowledged commits from LSN d on that the last scan missed. */
static uint64_t
lost_from(uint64_t d)
{
	uint64_t l, lost = 0;

	for (l = d; l < MAX_LSN; l++)
		lost += g_rec[l].acked && !g_rec[l].found;
	return lost;
}

/* Flip one bit of an all-zero record of the newest segment that has a
 * whole frame after it (on half the seeds the frame that now starts
 * where the torn one did, old_a).  The log must be refused; the bit is
 * put back.  *skipped when no frame qualifies. */
static int
flip(off_t old_a, int *skipped)
{
	uint64_t lo, hi, l, pick[MAX_LSN], n = 0, d = 0;
	uint32_t seg = newest(&lo, &hi);
	off_t a, b, at;
	uint8_t x;
	int rc, orc;

	*skipped = 0;
	for (l = lo; l < hi; l++) {
		frame_extent(l, &a, &b);
		if (!is_zero(l))
			continue;
		pick[n++] = l;
		if (a <= old_a && old_a < b && (mix(g_seed) & 1))
			d = l;
	}
	if (n == 0) {
		*skipped = 1;
		return 0;
	}
	if (d == 0)
		d = pick[mix(g_seed ^ 0xf11b) % n];
	frame_extent(d, &a, &b);
	at = a + (off_t)(mix(g_seed ^ 0xb17) % (uint64_t)(b - a));
	x = (uint8_t)(1u << (mix(g_seed ^ (uint64_t)at) % 8));
	if (seg_xor(seg, at, x) != 0)
		return 1;
	if (!refused(&rc, &orc)) {
		printf("  seed 0x%016llx: FAIL DAMAGE: a flipped bit at %#llx "
		    "in frame lsn %llu (an all-zero record of %u bytes, segment "
		    "v%u) with whole frames after it was read as a torn tail: "
		    "scan rc %d, open rc %d, %llu acknowledged commits dropped\n",
		    (unsigned long long)g_seed, (unsigned long long)at,
		    (unsigned long long)d, g_rec[d].len, seg_ver(seg), rc, orc,
		    (unsigned long long)lost_from(d));
		return 1;
	}
	return seg_xor(seg, at, x) != 0;
}

/* Flip one bit of the newest durable frame, outside its length field
 * (a flip there can lengthen the frame past what was written, which
 * the open still reads as a tear: wal.c, wal_tail_is_torn).  The frame
 * is whole, so the log must be refused; the bit is put back. */
static int
newest_flip(void)
{
	uint64_t lo, hi;
	uint32_t seg = newest(&lo, &hi);
	off_t a, b, at;
	uint8_t x;
	int rc, orc;

	frame_extent(hi, &a, &b);
	at = a + (off_t)(mix(g_seed ^ 0x4e3) % (uint64_t)(b - a - 4));
	if (at >= a + (off_t)WAL_SEG_LEN_AT)
		at += 4;
	x = (uint8_t)(1u << (mix(g_seed ^ (uint64_t)at) % 8));
	if (seg_xor(seg, at, x) != 0)
		return 1;
	if (!refused(&rc, &orc)) {
		printf("  seed 0x%016llx: FAIL DAMAGE: a flipped bit at %#llx "
		    "in the newest durable frame lsn %llu (%u bytes, segment "
		    "v%u) was read as a torn tail: scan rc %d, open rc %d, %llu "
		    "acknowledged commits dropped\n", (unsigned long long)g_seed,
		    (unsigned long long)at, (unsigned long long)hi,
		    g_rec[hi].len, seg_ver(seg), rc, orc,
		    (unsigned long long)lost_from(hi));
		return 1;
	}
	return seg_xor(seg, at, x) != 0;
}

/*
 * Commit a third run, then zero the aligned 4 KiB blocks holding frames
 * d and d + 1 of the newest segment, a lost write at rest, where frame
 * `mark` (the run's first commit) lies whole past them.  The first flush
 * after an open starts where everything before it is durable, so it
 * marks its first frame as a flush boundary (wal.c, WAL_STAMP_SYNC), and
 * a failing frame before a marked one was durable: the log must be
 * refused.  *skipped when no pair qualifies.
 */
static int
zero_block(int *skipped)
{
	static const uint8_t zeros[4096];
	uint64_t lo, hi, l, pick[MAX_LSN], n = 0, d, mark = max_lsn() + 1;
	uint32_t seg;
	off_t a, b, ma, mb, za, zb;
	char p[300];
	int fd, rc, orc;

	*skipped = 1;
	g_errs = 0;
	if (commit_run(g_seed ^ 0xb10c, QUOTA1 + QUOTA2, QUOTA3) != 0) {
		printf("  seed 0x%016llx: FAIL: the third run's commits failed "
		    "(%d errors)\n", (unsigned long long)g_seed, g_errs);
		return 1;
	}
	seg = newest(&lo, &hi);
	if (mark < lo || mark > hi)
		return 0;
	frame_extent(mark, &ma, &mb);
	for (l = lo; l + 1 < mark; l++) {
		frame_extent(l + 1, &a, &b);
		if (((b + 4095) & ~(off_t)4095) <= ma)
			pick[n++] = l;
	}
	if (n == 0)
		return 0;
	*skipped = 0;
	d = pick[mix(g_seed ^ 0x2e70) % n];
	frame_extent(d, &za, &b);
	frame_extent(d + 1, &a, &zb);
	za &= ~(off_t)4095;
	zb = (zb + 4095) & ~(off_t)4095;
	seg_path(seg, p, sizeof p);
	if ((fd = open(p, O_RDWR)) < 0)
		return 1;
	for (a = za, rc = 0; a < zb && !rc; a += 4096)
		rc = pwrite(fd, zeros, sizeof zeros, a) != (ssize_t)sizeof zeros;
	close(fd);
	if (rc)
		return 1;
	if (!refused(&rc, &orc)) {
		printf("  seed 0x%016llx: FAIL DAMAGE: the 4 KiB blocks "
		    "[%#llx, %#llx) holding frames lsn %llu and %llu (segment v%u) "
		    "zeroed, with the flush boundary lsn %llu whole after them, "
		    "were read as a torn tail: scan rc %d, open rc %d, %llu "
		    "acknowledged commits dropped\n", (unsigned long long)g_seed,
		    (unsigned long long)za, (unsigned long long)zb,
		    (unsigned long long)d, (unsigned long long)(d + 1),
		    seg_ver(seg), (unsigned long long)mark, rc, orc,
		    (unsigned long long)lost_from(d));
		return 1;
	}
	return 0;
}

static void
dir_rm(void)
{
	char p[300];
	uint32_t s;

	for (s = 1; s < 64; s++) {
		seg_path(s, p, sizeof p);
		(void)unlink(p);
	}
	(void)rmdir(g_dir);
}

/* One seed.  0, or 1 on a violation.  *fp: the replay fingerprint;
 * *flipped: the flip event ran; *zeroed: the block event ran. */
static int
run_one(uint64_t seed, uint64_t *fp, int *flipped, int *zeroed)
{
	const char *td = getenv("TMPDIR");
	uint64_t t = 0;
	off_t ta = 0, tb, za = 0, zb = 0;
	int skipped = 0, zskipped = 1, v1 = (int)(seed >> 4 & 1), bad = 0;

	g_seed = seed;
	g_errs = 0;
	g_fp = 0xCBF29CE484222325ull;
	memset(g_rec, 0, sizeof g_rec);
	snprintf(g_dir, sizeof g_dir, "%s/sim_walstamp_XXXXXX",
	    td != NULL && td[0] != '\0' ? td : "/tmp");
	if (mkdtemp(g_dir) == NULL)
		return 1;
	if (v1 && v1_write() != 0)
		bad = 1;
	if (!bad && commit_run(seed, 0, QUOTA1) != 0) {
		printf("  seed 0x%016llx: FAIL: the first run's commits failed "
		    "(%d errors)\n", (unsigned long long)seed, g_errs);
		bad = 1;
	}
	if (!bad)
		bad = check_durable("after a clean close");
	if (!bad)
		bad = tear(&t, &za, &zb);
	if (!bad) {
		frame_extent(t, &ta, &tb);
		g_errs = 0;
		if (commit_run(seed ^ 0x5ec0, QUOTA1, QUOTA2) != 0) {
			printf("  seed 0x%016llx: FAIL TEAR: the append open or the "
			    "commits after the torn tail failed (%d errors)\n",
			    (unsigned long long)seed, g_errs);
			bad = 1;
		}
	}
	if (!bad)
		bad = check_durable("after the cut, commits and a clean close");
	if (!bad)
		bad = flip(ta, &skipped);
	if (!bad)
		bad = newest_flip();
	if (!bad)
		bad = zero_block(&zskipped);
	*flipped = !bad && !skipped;
	*zeroed = !bad && !zskipped;
	*fp = (g_fp ^ max_lsn()) * 0x100000001B3ull;
	dir_rm();
	return bad;
}

int
main(int argc, char **argv)
{
	uint64_t base = 0x7374616d;      /* "stam" */
	uint64_t fa, fb;
	int n = 16, i, flips = 0, zeros = 0, fa_ok, fb_ok, za_ok, zb_ok;

	if (argc > 1)
		base = strtoull(argv[1], NULL, 0);
	if (argc > 2)
		n = atoi(argv[2]);
	printf("== wal stamp DST: %d seeds from base 0x%llx ==\n", n,
	    (unsigned long long)base);
	for (i = 0; i < n; i++) {
		uint64_t seed = base + (uint64_t)(i + 1) * 0x9E3779B97F4A7C15ull;

		if (run_one(seed, &fa, &fa_ok, &za_ok) != 0) {
			printf("  replay: test_sim_wal_stamp 0x%llx 1\n",
			    (unsigned long long)(seed - 0x9E3779B97F4A7C15ull));
			return 1;
		}
		if (run_one(seed, &fb, &fb_ok, &zb_ok) != 0 || fa != fb) {
			printf("  seed 0x%016llx: FAIL REPLAY: fingerprint %llx != "
			    "%llx\n", (unsigned long long)seed,
			    (unsigned long long)fa, (unsigned long long)fb);
			return 1;
		}
		flips += fa_ok;
		zeros += za_ok;
	}
	if (flips == 0 || zeros == 0) {
		printf("FAIL: no %s event ran across the sweep\n",
		    flips == 0 ? "flip" : "zeroed-block");
		return 1;
	}
	printf("OK: %d seeds, a torn sector in each read as a tear, %d flipped "
	    "bits in all-zero records, %d in the newest frame and %d zeroed "
	    "blocks before a flush boundary refused, every acknowledged "
	    "record durable, replay identical\n", n, flips, n, zeros);
	return 0;
}
