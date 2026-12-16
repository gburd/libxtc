/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * bench/bench_aio_fibers.c
 *	Fiber-driven file I/O through xtc_aio -- the ONLY libxtc path that
 *	reaches io_uring's kernel io-wq worker pool.
 *
 *	WHY THIS EXISTS.  Two proposals from the Seastar asymmetric-io_uring
 *	review are gated on the same precondition, and neither could be
 *	evaluated because nothing in this tree measured the affected path:
 *
 *	  P2  io_uring_register_iowq_aff -- confine the bounded io-wq pool
 *	      to designated cores (Seastar's mechanism for keeping kernel
 *	      I/O work off application cores).
 *	  P5  registered files (IOSQE_FIXED_FILE) -- skip the per-op
 *	      fget/fput on fds used repeatedly by xtc_io_aio_submit.
 *
 *	The existing bench_uring_disk.c drives liburing DIRECTLY and never
 *	calls xtc_aio, so it cannot show whether libxtc's own AIO path is
 *	worker-bound or lookup-bound.  Without that, both proposals would
 *	have been adopted or rejected on intuition.  This is the instrument
 *	that makes them decidable.
 *
 *	WHY xtc_aio IS THE ONLY RELEVANT PATH.  Of the ops libxtc submits --
 *	poll_add / poll_multishot / poll_remove, a preempt timeout, and file
 *	read/write/readv/writev/fsync/fdatasync -- only the file ops can be
 *	handed to io-wq.  Polls and timeouts never are, and sockets are
 *	polled for readiness then read/written INLINE on the fiber's own
 *	thread.  So io-wq affinity and registered files can only ever affect
 *	FILE I/O in libxtc, which means a network benchmark cannot justify
 *	either one.  That is why this bench is separate from
 *	bench_net_compute.c rather than a mode of it.
 *
 *	WHAT IT REPORTS.  IOPS, p50/p99 completion latency, CPU-us per op,
 *	and the io-wq thread count observed during the run (read from
 *	/proc/<pid>/task, counting "iou-wrk" kernel threads).  That last
 *	number is the one P2 turns on: if the bounded pool never grows and
 *	never saturates, pinning it is a knob for a problem this workload
 *	does not have.
 *
 *	Usage:
 *	  bench_aio_fibers <file> [fibers] [ops_each] [bytes] [op] [iowq_cap]
 *	                   [direct] [loops=N] [batch] [bdev]
 *	    op: read | write | fsync | fdatasync   (default read)
 *	    iowq_cap: 0 = leave the shipped default, N = xtc_runtime_set_iowq_workers(N,0)
 *	    direct:  open the file O_DIRECT, so the reads bypass the page
 *	             cache -- the shape a consumer streaming a model file off
 *	             an SSD uses, and the one a file system can refuse to
 *	             complete inline.
 *	    loops=N: run the executor on N loops (default: one per CPU, capped
 *	             at 16).  The io-wq cap is PER RING and a loop owns one
 *	             ring, so the loop count decides how many kernel workers
 *	             the whole run may use: loops=1 is the shape of a consumer
 *	             that gives file reads their own private loop.
 *	    batch:   each fiber issues its reads through xtc_aio_preadn, all
 *	             of its in-flight reads in one call, instead of one read
 *	             per fiber -- so the batched submit can be measured
 *	             against the fiber-per-read shape it replaces.  With it,
 *	             `fibers` is the BATCH SIZE and one fiber runs the batch.
 *	    bdev:    open <file> with xtc_bdev_open and issue the reads and
 *	             writes through xtc_bdev_pread / _pwrite (fsync and
 *	             fdatasync through xtc_bdev_flush), so the block-device
 *	             layer and its direct-I/O buffer check are what is
 *	             measured.  On a real block device the ops are direct and
 *	             span the device's capacity.  A write op OVERWRITES the
 *	             device.  Not with `batch` or `direct` (xtc_bdev decides).
 *	    The blocking-pool path is selected with XTC_AIO_FORCE_OFFLOAD=1 in
 *	    the environment, so a native-engine build can be A/B'd against the
 *	    pool without rebuilding on another backend.
 *
 *	The keywords come after iowq_cap, in any order.  The header line
 *	reports the fd's F_GETFL, so a run that asked for direct I/O and did
 *	not get it is visible rather than silently buffered.
 *
 *	MUST run against a real block device (AGENTS.md: durable benchmarks on
 *	real NVMe, never tmpfs) or the numbers measure page cache.
 *
 *	ALWAYS RECORD THE FILESYSTEM with any p99 from this bench.  Measured
 *	here: the write/sync tail is dominated by the FILESYSTEM's fsync cost,
 *	not by libxtc or io_uring -- a plain blocking pwrite+fdatasync loop
 *	with no io_uring and no libxtc shows p99 6.6-9.9ms on btrfs-on-LUKS,
 *	the same order as this bench reports.  btrfs (COW + tree-log),
 *	ext4 (journal) and XFS differ by an order of magnitude on exactly this
 *	operation, so a p99 quoted without the filesystem is uninterpretable.
 *	I mis-recorded it as ext4 the first time and had to correct the
 *	conclusion; do not repeat that.
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "xtc.h"
#include "xtc_aio.h"
#include "xtc_bdev.h"
#include "xtc_fs.h"
#include "xtc_exec.h"
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "xtc_runtime.h"

#define MAX_FIBERS 512

enum { OP_READ, OP_WRITE, OP_FSYNC, OP_FDATASYNC };

static int      g_fd;
static int      g_direct;
static int      g_batch;
static xtc_bdev_t *g_bdev;       /* the `bdev` keyword: NULL otherwise */
static int      g_bdev_excl = -1; /* its O_EXCL claim on a block device */
static int      g_bdev_direct;   /* its descriptor took direct I/O */
static size_t   g_align = 4096;  /* the device's offset alignment */
static int      g_op;
static int      g_ops_each;
static int      g_bytes;
static off_t    g_file_size;
static int      g_nfibers;

static uint64_t g_done;
static uint64_t g_errs;
static uint64_t g_bytes_moved;   /* summed op results: a short read is visible */
static uint64_t g_shorts;
static int64_t         *g_lat;          /* nfibers * ops_each */
static int g_lat_idx;

static int64_t
now_ns(void)
{
	struct timespec ts;
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/*
 * Count this process's io-wq kernel threads.  They appear in
 * /proc/self/task as comm "iou-wrk-<pid>" (and "iou-sqp-" for a SQPOLL
 * thread, which libxtc never creates).  This is the direct measurement of
 * whether the bounded pool is under pressure -- the question P2's
 * affinity knob would address.
 */
static int
count_iowq_threads(void)
{
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	int n = 0;

	if (d == NULL)
		return -1;
	while ((e = readdir(d)) != NULL) {
		char path[512], comm[128];
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof path, "/proc/self/task/%s/comm",
		    e->d_name);
		f = fopen(path, "r");
		if (f == NULL)
			continue;
		if (fgets(comm, sizeof comm, f) != NULL &&
		    strncmp(comm, "iou-", 4) == 0)
			n++;
		(void)fclose(f);
	}
	(void)closedir(d);
	return n;
}

static int g_peak_iowq;

/*
 * The aligned offset op (id, i) reads from, spread over the WHOLE file.
 *
 * The mix this replaced (id * 2654435761 + i * 40503, modulo the span)
 * put every op of one fiber within 1.6 MB of the file's start, so the
 * device served them from its own cache and the bench reported 30 GB/s --
 * a number no NVMe on this host can produce.  A splitmix64 of (id, i)
 * over the file's aligned blocks gives each op an independent block,
 * which is what a cache-miss read stream looks like.
 */
static off_t
rand_off(int id, int i)
{
	off_t span = g_file_size > g_bytes ? (g_file_size - g_bytes) : 0;
	uint64_t blocks, x;

	if (span <= 0)
		return 0;
	blocks = (uint64_t)span / g_align;
	x = (uint64_t)id << 32 | (uint32_t)i;
	x += 0x9E3779B97F4A7C15ULL;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
	x ^= x >> 31;
	return (off_t)((x % blocks) * (uint64_t)g_align);
}

/*
 * The batched counterpart of aio_fiber: ONE fiber issues g_nfibers reads
 * per xtc_aio_preadn call, which is the shape xtc_aio_preadn exists to
 * replace a fiber per read with.  Same offsets, same count of reads, so
 * the two arms are comparable op for op.
 */
static void
batch_fiber(void *arg)
{
	int id = (int)(intptr_t)arg;
	xtc_aio_req_t *req = calloc((size_t)g_nfibers, sizeof *req);
	unsigned char **bufs = calloc((size_t)g_nfibers, sizeof *bufs);
	int i, k;

	if (req == NULL || bufs == NULL) {
		free(req);
		free(bufs);
		xtc_atomic_fetch_add_u64(&g_errs, 1, xtc_mo_seq_cst);
		return;
	}
	for (i = 0; i < g_nfibers; i++)
		if (posix_memalign((void **)&bufs[i], g_align,
		    (size_t)g_bytes) != 0) {
			xtc_atomic_fetch_add_u64(&g_errs, 1, xtc_mo_seq_cst);
			goto out;
		}

	for (k = 0; k < g_ops_each; k++) {
		int64_t s, e;

		for (i = 0; i < g_nfibers; i++) {
			memset(&req[i], 0, sizeof req[i]);
			req[i].size = sizeof req[i];
			req[i].fd = g_fd;
			req[i].buf = bufs[i];
			req[i].len = (uint32_t)g_bytes;
			req[i].off = rand_off(i, k);
		}
		s = now_ns();
		if (xtc_aio_preadn(req, g_nfibers) != XTC_OK) {
			xtc_atomic_fetch_add_u64(&g_errs, 1, xtc_mo_relaxed);
			continue;
		}
		e = now_ns();
		/* One latency sample per BATCH, and the batch's bytes: a
		 * per-read latency is not defined for a batched submit. */
		{
			int idx = xtc_atomic_fetch_add_i32(&g_lat_idx, 1,
			    xtc_mo_relaxed);
			if (idx < g_nfibers * g_ops_each)
				g_lat[idx] = (e - s) / g_nfibers;
		}
		for (i = 0; i < g_nfibers; i++) {
			if (req[i].res < 0) {
				xtc_atomic_fetch_add_u64(&g_errs, 1,
				    xtc_mo_relaxed);
				continue;
			}
			xtc_atomic_fetch_add_u64(&g_bytes_moved,
			    (uint64_t)req[i].res, xtc_mo_relaxed);
			if (req[i].res != g_bytes)
				xtc_atomic_fetch_add_u64(&g_shorts, 1,
				    xtc_mo_relaxed);
			xtc_atomic_fetch_add_u64(&g_done, 1, xtc_mo_relaxed);
		}
		if ((k & 63) == 0) {
			int nt = count_iowq_threads();
			int prev =
			    xtc_atomic_load_i32(&g_peak_iowq, xtc_mo_relaxed);
			while (nt > prev &&
			    !xtc_atomic_cas_weak_i32(&g_peak_iowq, &prev, nt,
			        xtc_mo_relaxed, xtc_mo_relaxed))
				;
		}
	}
	(void)id;
out:
	for (i = 0; i < g_nfibers; i++)
		free(bufs[i]);
	free(bufs);
	free(req);
}

/*
 * Bytes this process has fetched through the block layer, from
 * /proc/self/io.  Reported as a delta over the run: it answers whether a
 * path moves MORE bytes than the reads asked for (readahead on a punted
 * buffered read), which is one of the things a native-vs-pool comparison
 * has to rule out before blaming latency on the engine.
 */
static unsigned long long
read_bytes(void)
{
	FILE *f = fopen("/proc/self/io", "r");
	char line[128];
	unsigned long long v = 0;

	if (f == NULL)
		return 0;
	while (fgets(line, sizeof line, f) != NULL)
		if (sscanf(line, "read_bytes: %llu", &v) == 1)
			break;
	(void)fclose(f);
	return v;
}

/*
 * The `bdev` keyword: open the target with xtc_bdev_open.  Offsets stay
 * page aligned (a multiple of every logical sector size up to 4096), so
 * the device's sector size never refuses one.
 *
 * The handle keeps its descriptor private, so whether the open took
 * direct I/O is read from the handle's own buffer check: on a direct
 * descriptor a misaligned buffer is refused with XTC_E_INVAL before any
 * I/O, and on a buffered one the read just runs (off a loop, inline).
 * The header line reports it as o_direct.
 *
 * A block device is first claimed with O_EXCL, and the claim is held
 * until close_target.  Linux refuses that open with EBUSY while the
 * device, or for a whole disk any of its partitions, is mounted, swapped
 * on, held by dm, md or LVM, or claimed by another O_EXCL opener, so a
 * write op can never land on a file system in use, whatever name the
 * device was given.  Holding it keeps a mount from starting mid-run.
 */
static int
open_bdev(const char *path)
{
	static char probe[2 * 65536];
	struct stat st;
	uint32_t ls;

	if (g_batch || g_direct) {
		fprintf(stderr, "bdev takes neither batch nor direct\n");
		return -1;
	}
	if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) {
		g_bdev_excl = open(path, O_RDONLY | O_EXCL | O_CLOEXEC);
		if (g_bdev_excl < 0) {
			fprintf(stderr, "bdev: %s: exclusive open: %s (mounted, "
			    "swap, held by dm/md/LVM, or in use); refusing\n",
			    path, strerror(errno));
			return -1;
		}
	}
	if (xtc_bdev_open(path, g_op == OP_READ ? XTC_BDEV_READ :
	    XTC_BDEV_WRITE, &g_bdev) != XTC_OK) {
		perror("xtc_bdev_open");
		if (g_bdev_excl >= 0)
			(void)close(g_bdev_excl);
		return -1;
	}
	ls = xtc_bdev_logical_sector(g_bdev);
	g_align = ls > 4096 ? ls : 4096;
	g_file_size = (off_t)xtc_bdev_capacity(g_bdev);
	g_bdev_direct = ls <= 65536 &&
	    xtc_bdev_pread(g_bdev, probe + 1, ls, 0) == XTC_E_INVAL;
	return 0;
}

/* Close what main opened: the xtc_bdev handle, or the xtc_fs descriptor. */
static void
close_target(void)
{
	if (g_bdev != NULL)
		xtc_bdev_close(g_bdev);
	else
		(void)close(g_fd);
	if (g_bdev_excl >= 0)
		(void)close(g_bdev_excl);
}

/* One op through xtc_bdev: a byte count, or a negative XTC_E_* code. */
static int
bdev_op(void *buf, off_t off)
{
	ssize_t n = 0;

	switch (g_op) {
	case OP_READ:
		n = xtc_bdev_pread(g_bdev, buf, (size_t)g_bytes, (uint64_t)off);
		break;
	case OP_WRITE:
		n = xtc_bdev_pwrite(g_bdev, buf, (size_t)g_bytes, (uint64_t)off);
		break;
	default:
		n = xtc_bdev_flush(g_bdev);
		break;
	}
	return (int)n;
}

static void
aio_fiber(void *arg)
{
	int id = (int)(intptr_t)arg;
	void *buf = NULL;
	int i;

	if (g_op == OP_READ || g_op == OP_WRITE) {
		/* Aligned for a possible O_DIRECT fd; harmless otherwise. */
		if (posix_memalign(&buf, g_align, (size_t)g_bytes) != 0) {
			xtc_atomic_fetch_add_u64(&g_errs, 1, xtc_mo_seq_cst);
			return;
		}
		memset(buf, 'a' + (id % 26), (size_t)g_bytes);
	}

	for (i = 0; i < g_ops_each; i++) {
		int64_t s, e;
		int rc = 0;
		size_t n = 0;
		off_t off = 0;

		if (g_op == OP_READ || g_op == OP_WRITE)
			off = rand_off(id, i);
		s = now_ns();
		if (g_bdev != NULL)
			rc = bdev_op(buf, off);
		else switch (g_op) {
		case OP_READ:
			rc = xtc_aio_pread(g_fd, buf, (size_t)g_bytes, off, &n);
			rc = rc == XTC_OK ? (int)n : rc;
			break;
		case OP_WRITE:
			rc = xtc_aio_pwrite(g_fd, buf, (size_t)g_bytes, off,
			    &n);
			rc = rc == XTC_OK ? (int)n : rc;
			break;
		case OP_FSYNC:
			rc = xtc_aio_fsync(g_fd);
			break;
		case OP_FDATASYNC:
			rc = xtc_aio_fdatasync(g_fd);
			break;
		}
		e = now_ns();
		if (rc < 0)
			xtc_atomic_fetch_add_u64(&g_errs, 1, xtc_mo_relaxed);
		else {
			xtc_atomic_fetch_add_u64(&g_bytes_moved, (uint64_t)rc,
			    xtc_mo_relaxed);
			if ((g_op == OP_READ || g_op == OP_WRITE) &&
			    rc != g_bytes)
				xtc_atomic_fetch_add_u64(&g_shorts, 1,
				    xtc_mo_relaxed);
		}
		{
			int idx = xtc_atomic_fetch_add_i32(&g_lat_idx, 1,
			    xtc_mo_relaxed);
			if (idx < g_nfibers * g_ops_each)
				g_lat[idx] = e - s;
		}
		xtc_atomic_fetch_add_u64(&g_done, 1, xtc_mo_relaxed);

		/* Sample the io-wq pool periodically: it grows on demand, so
		 * the peak during the run is the informative figure. */
		if ((i & 63) == 0) {
			int n = count_iowq_threads();
			int prev =
			    xtc_atomic_load_i32(&g_peak_iowq, xtc_mo_relaxed);
			while (n > prev &&
			    !xtc_atomic_cas_weak_i32(&g_peak_iowq, &prev, n,
			        xtc_mo_relaxed, xtc_mo_relaxed))
				;
		}
	}
	free(buf);
}

static int
cmp_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

int
main(int argc, char **argv)
{
	xtc_exec_t *e = NULL;
	const char *path;
	const char *opname = "read";
	int nloops, i, iowq_cap = 0, want_loops = 0, want_bdev = 0;
	unsigned long long rb0 = 0, rb1 = 0;
	int64_t t0, t1;
	struct stat st;

	if (argc < 2) {
		fprintf(stderr,
		    "usage: %s <file> [fibers] [ops_each] [bytes] "
		    "[read|write|fsync|fdatasync] [iowq_cap] [direct] [loops=N]"
		    " [batch]\n"
		    "\n"
		    "Drives libxtc's xtc_aio path -- the only path that reaches\n"
		    "io_uring's io-wq.  Use a file on a REAL block device; on\n"
		    "tmpfs this measures the page cache, not I/O.\n", argv[0]);
		return 2;
	}
	path = argv[1];
	g_nfibers  = argc > 2 ? atoi(argv[2]) : 32;
	g_ops_each = argc > 3 ? atoi(argv[3]) : 200;
	g_bytes    = argc > 4 ? atoi(argv[4]) : 4096;
	if (argc > 5)
		opname = argv[5];
	if (argc > 6)
		iowq_cap = atoi(argv[6]);
	for (i = 7; i < argc; i++) {
		if (strcmp(argv[i], "direct") == 0)
			g_direct = 1;
		else if (strncmp(argv[i], "loops=", 6) == 0)
			want_loops = atoi(argv[i] + 6);
		else if (strcmp(argv[i], "batch") == 0)
			g_batch = 1;
		else if (strcmp(argv[i], "bdev") == 0)
			want_bdev = 1;
		else {
			fprintf(stderr, "unknown keyword %s\n", argv[i]);
			return 2;
		}
	}

	if (g_nfibers < 1 || g_nfibers > MAX_FIBERS) {
		fprintf(stderr, "fibers must be 1..%d\n", MAX_FIBERS);
		return 2;
	}
	if (strcmp(opname, "read") == 0)            g_op = OP_READ;
	else if (strcmp(opname, "write") == 0)      g_op = OP_WRITE;
	else if (strcmp(opname, "fsync") == 0)      g_op = OP_FSYNC;
	else if (strcmp(opname, "fdatasync") == 0)  g_op = OP_FDATASYNC;
	else {
		fprintf(stderr, "unknown op %s\n", opname);
		return 2;
	}

	/* Set the io-wq cap BEFORE the executor creates any ring: the cap is
	 * read once per ring at init, which is exactly the ordering
	 * constraint the public knob documents. */
	if (iowq_cap > 0)
		xtc_runtime_set_iowq_workers((unsigned)iowq_cap, 0);

	if (want_bdev) {
		if (open_bdev(path) != 0)
			return 2;
	} else {
		/* xtc_fs_open, not open(2): XTC_FS_DIRECT is what a consumer
		 * uses, so the bench exercises the same path (and the same
		 * alignment query). */
		if (xtc_fs_open(path, (g_op == OP_READ ? XTC_FS_READ :
		    (XTC_FS_READ | XTC_FS_WRITE)) | XTC_FS_CREATE |
		    (g_direct ? XTC_FS_DIRECT : 0u), &g_fd) != XTC_OK) {
			perror("xtc_fs_open");
			return 1;
		}
		size_t ma = 4096, oa = 4096, la = 4096;
		(void)xtc_fs_dio_align(g_fd, &ma, &oa, &la);
		g_align = ma > oa ? ma : oa;
		if (g_align < la)
			g_align = la;
		if (g_align == 0)
			g_align = 4096;
		if (fstat(g_fd, &st) != 0) {
			perror("fstat");
			close_target();
			return 1;
		}
		g_file_size = st.st_size;
	}
	if ((g_op == OP_READ || g_op == OP_WRITE) &&
	    g_file_size < (off_t)g_bytes * 16) {
		fprintf(stderr,
		    "file is %lld bytes; too small to spread %d-byte ops.\n"
		    "Create one first, e.g.:\n"
		    "  dd if=/dev/zero of=%s bs=1M count=256\n",
		    (long long)g_file_size, g_bytes, path);
		close_target();
		return 2;
	}

	g_lat = calloc((size_t)g_nfibers * g_ops_each, sizeof *g_lat);
	if (g_lat == NULL) {
		fprintf(stderr, "oom\n");
		close_target();
		return 1;
	}

	if (want_loops > 0)
		nloops = want_loops;
	else {
		nloops = xtc_ncpus();
		if (nloops < 1)
			nloops = 4;
		if (nloops > 16)
			nloops = 16;
	}
	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = nloops }, &e) != XTC_OK) {
		fprintf(stderr, "xtc_exec_create failed\n");
		free(g_lat);
		close_target();
		return 1;
	}
	/* With `batch` ONE fiber runs all g_nfibers reads per call, which is
	 * the point of the comparison. */
	for (i = 0; i < (g_batch ? 1 : g_nfibers); i++) {
		xtc_proc_opts_t o;
		memset(&o, 0, sizeof o);
		o.size = sizeof o;
		o.name = "aio";
		o.migratable = 1;
		if (xtc_proc_spawn(xtc_exec_loop(e, i % nloops),
		    g_batch ? batch_fiber : aio_fiber,
		    (void *)(intptr_t)i, &o, NULL) != XTC_OK) {
			fprintf(stderr, "spawn failed at %d\n", i);
			xtc_exec_destroy(e);
			free(g_lat);
			close_target();
			return 1;
		}
	}

	fprintf(stderr, "[aio] backend=%s loops=%d fibers=%d ops_each=%d "
	    "bytes=%d op=%s iowq_cap=%s direct=%d o_direct=%d align=%zu "
	    "batch=%d\n",
	    xtc_io_backend_name(), nloops, g_nfibers, g_ops_each, g_bytes,
	    opname, iowq_cap > 0 ? argv[6] : "default", g_direct,
	    g_bdev != NULL ? g_bdev_direct :
	    (fcntl(g_fd, F_GETFL) & O_DIRECT) != 0, g_align, g_batch);
	if (g_bdev != NULL)
		fprintf(stderr, "[aio] bdev logical=%u physical=%u "
		    "capacity=%llu\n", xtc_bdev_logical_sector(g_bdev),
		    xtc_bdev_physical_sector(g_bdev),
		    (unsigned long long)xtc_bdev_capacity(g_bdev));

	rb0 = read_bytes();
	t0 = now_ns();
	(void)xtc_exec_run(e);
	t1 = now_ns();
	rb1 = read_bytes();

	{
		uint64_t done = xtc_atomic_load_u64(&g_done, xtc_mo_seq_cst);
		uint64_t errs = xtc_atomic_load_u64(&g_errs, xtc_mo_seq_cst);
		int nlat = xtc_atomic_load_i32(&g_lat_idx, xtc_mo_seq_cst);
		double secs = (double)(t1 - t0) / 1e9;
		struct timespec cpu;
		double cpu_s = 0.0;

		if (nlat > g_nfibers * g_ops_each)
			nlat = g_nfibers * g_ops_each;
		if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) == 0)
			cpu_s = (double)cpu.tv_sec +
			    (double)cpu.tv_nsec / 1e9;

		uint64_t moved = xtc_atomic_load_u64(&g_bytes_moved,
		    xtc_mo_seq_cst);
		uint64_t shorts = xtc_atomic_load_u64(&g_shorts,
		    xtc_mo_seq_cst);

		printf("ops=%llu errors=%llu short=%llu moved=%llu "
		    "elapsed=%.3fs iops=%.0f mibps=%.1f\n",
		    (unsigned long long)done, (unsigned long long)errs,
		    (unsigned long long)shorts, (unsigned long long)moved, secs,
		    secs > 0 ? (double)done / secs : 0.0,
		    secs > 0 ? (double)moved / secs / 1048576.0 : 0.0);
		if (nlat > 0) {
			qsort(g_lat, (size_t)nlat, sizeof *g_lat, cmp_i64);
			printf("p50=%.1fus p99=%.1fus\n",
			    (double)g_lat[nlat / 2] / 1000.0,
			    (double)g_lat[(nlat * 99) / 100] / 1000.0);
		}
		printf("cpu=%.3fs", cpu_s);
		if (done > 0)
			printf(" cpu_us_per_op=%.3f",
			    cpu_s * 1e6 / (double)done);
		printf("\n");
		/*
		 * The P2 verdict hinges on this line.  A peak at or below the
		 * shipped cap with no latency cliff means the bounded pool is
		 * not under pressure, and confining it to specific cores would
		 * be a knob for a problem this workload does not have.
		 */
		printf("peak_iowq_threads=%d\n",
		    xtc_atomic_load_i32(&g_peak_iowq, xtc_mo_seq_cst));
		printf("block_read_bytes=%llu", rb1 - rb0);
		if (done > 0)
			printf(" amplification=%.3f",
			    (double)(rb1 - rb0) /
			    ((double)done * (double)g_bytes));
		printf("\n");
	}

	xtc_exec_destroy(e);
	free(g_lat);
	close_target();
	return 0;
}
