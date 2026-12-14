/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_aio.h
 *	Async file I/O for fibers.  A read/write/fsync that suspends the
 *	calling fiber and resumes it on completion, keeping the loop live
 *	for other work meanwhile.
 *
 *	This is a SINGLE, PORTABLE async-file-I/O API: write storage code
 *	once as though true AIO is always available, and it runs unchanged
 *	everywhere libxtc builds.  Where the host has a native completion
 *	engine (io_uring on Linux, IOCP on Windows) the call uses it; where
 *	it does not, the call transparently offloads to the blocking thread
 *	pool -- the SAME API and the same observable behavior (the fiber
 *	parks, the loop keeps running, the call returns the byte count or an
 *	error).  The caller never branches on the platform.
 *
 *	Must be called from a fiber running on a loop; off a loop the op
 *	runs synchronously.  Each call returns XTC_OK or, on failure,
 *	XTC_E_SYS(errno) -- the system-error band of xtc_base.h, so
 *	xtc_err_errno(rc) gives the errno and xtc_strerror(rc) its text.
 *	A byte count or a descriptor comes back through an out-parameter,
 *	written only on XTC_OK (2.9; the 2.8 data calls and xtc_aio_open
 *	returned it in the int, and are deprecated).  (Through 2.1 a
 *	failure was a raw negative errno, which collides with the XTC_E_*
 *	codes: -EIO is XTC_E_AGAIN.)  See xtc_aio(3).
 */

#ifndef XTC_AIO_H
#define XTC_AIO_H

#include "xtc_export.h"
#include "xtc_base.h"    /* XTC_OK, XTC_E_SYS: what every call returns */
#include "xtc_fs.h"      /* xtc_fs_stat_t, XTC_FS_* (the namespace ops) */

#include <stdint.h>
#if !defined(_WIN32)
#include <sys/uio.h>     /* struct iovec (POSIX scatter/gather) */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PUBLIC: int xtc_aio_read __P((int, void *, size_t, int64_t, size_t *));
 * PUBLIC: int xtc_aio_write __P((int, const void *, size_t, int64_t, size_t *));
 * PUBLIC: int xtc_aio_fsync __P((int));
 * PUBLIC: int xtc_aio_fdatasync __P((int));
 *
 * xtc_aio_read reads up to len bytes of fd at file offset off into buf;
 * xtc_aio_write writes up to len bytes of buf to fd at off.  XTC_OK
 * with the bytes moved in *out_n, which may be less than len, as with
 * pread(2) and pwrite(2): a read at end of file is short, and 0 is end
 * of file.  One call moves at most XTC_AIO_MAX_LEN bytes; a larger len
 * is a short transfer, never a truncated length.  XTC_E_INVAL for a
 * NULL out_n (rule E2) and XTC_E_SYS(EBADF) for a negative fd, before anything
 * runs; otherwise the operation's own XTC_E_SYS(errno).  *out_n is
 * written only on XTC_OK.  2.9: they replace xtc_aio_pread and
 * xtc_aio_pwrite, which return the count in the int and take a
 * uint32_t len.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_read(int fd, void *buf, size_t len, int64_t off,
    size_t *out_n);
XTC_API int xtc_aio_write(int fd, const void *buf, size_t len, int64_t off,
    size_t *out_n);

/* The most bytes one xtc_aio_read or xtc_aio_write moves: Linux's own
 * limit for one read(2), 2 GiB less a page, and a multiple of every
 * direct-I/O alignment. */
#define XTC_AIO_MAX_LEN ((size_t)0x7ffff000)

#if !defined(_WIN32)
/*
 * PUBLIC: int xtc_aio_readv __P((int, const struct iovec *, int, int64_t, size_t *));
 * PUBLIC: int xtc_aio_writev __P((int, const struct iovec *, int, int64_t, size_t *));
 *
 * Vectored (scatter/gather) variants: read into / write from the
 * iovcnt buffers described by iov, at file offset off, as one atomic
 * positioned op -- the async-fiber analog of preadv(2)/pwritev(2).
 * They exist so code that already builds struct iovec arrays (a WAL
 * writer, PostgreSQL's smgr/md layer, any readv/writev consumer) can
 * move to libxtc without flattening or looping.  Same semantics as the
 * scalar calls: the fiber parks and the loop stays live; XTC_OK with the
 * total bytes moved in *out_n (possibly short), or XTC_E_SYS(errno).
 *
 * Where the host has io_uring the op is submitted natively
 * (IORING_OP_READV/WRITEV); elsewhere it transparently offloads to the
 * blocking pool (preadv/pwritev on a worker thread) -- identical
 * observable behavior, as with the scalar API.  iovcnt must be in
 * [1, IOV_MAX]; out of range or a NULL iov returns XTC_E_SYS(EINVAL),
 * as preadv/pwritev always did, so a caller cannot force an unbounded
 * submission; a NULL out_n is XTC_E_INVAL.  Direct-I/O builds validate each
 * iovec base and the total length against the device alignment.
 *
 * POSIX only: Windows lacks preadv/pwritev and struct iovec; a
 * WSABUF/OVERLAPPED-scatter port is future work, so these are not
 * declared there.  The scalar xtc_aio_read/write remain available on
 * every platform.  2.9: they replace xtc_aio_preadv and xtc_aio_pwritev,
 * which return the count in the int.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_readv(int fd, const struct iovec *iov, int iovcnt,
    int64_t off, size_t *out_n);
XTC_API int xtc_aio_writev(int fd, const struct iovec *iov, int iovcnt,
    int64_t off, size_t *out_n);
#endif /* !_WIN32 */

/* @context FIBER */
XTC_API int xtc_aio_fsync(int fd);       /* full sync: data + metadata */
/* @context FIBER */
XTC_API int xtc_aio_fdatasync(int fd);   /* data only (the page/WAL flush hot path) */

/* xtc_aio_fallocate's mode and xtc_aio_sync_range's flags (2.9). */
#define XTC_AIO_FALLOC_KEEP_SIZE  0x1u
#define XTC_AIO_FALLOC_PUNCH_HOLE 0x2u
#define XTC_AIO_RANGE_WAIT        0x1u

/*
 * PUBLIC: int xtc_aio_fallocate __P((int, int64_t, int64_t, unsigned));
 * PUBLIC: int xtc_aio_sync_range __P((int, int64_t, int64_t, unsigned));
 *
 * SPACE AND WRITE-BACK (2.9).  Both park the calling fiber while a
 * blocking-pool thread makes the call (io_uring runs either on a worker
 * thread too, so a native submit would save no hand-off); off a loop and
 * under the simulator they run inline.  Each returns 0 or
 * XTC_E_SYS(errno), as xtc_aio_fsync does; XTC_E_SYS(EINVAL) for a
 * negative fd, off or len, a zero len to xtc_aio_fallocate, or an unknown
 * mode or flag bit, before anything runs; XTC_E_NOSYS where the platform
 * has no such call.
 *
 * xtc_aio_fallocate gives [off, off + len) of fd blocks.  mode 0
 * allocates them and moves the size past them, writing nothing: a later
 * write lands in allocated space, and a store that grows ahead stops
 * paying the file system's block allocation on its write path.
 * XTC_AIO_FALLOC_KEEP_SIZE allocates without moving the size.
 * XTC_AIO_FALLOC_PUNCH_HOLE gives the range's blocks back to the file
 * system and keeps the size; the range then reads as zeros.  Linux has
 * all three (fallocate(2)); FreeBSD, NetBSD, illumos and AIX take mode 0
 * as posix_fallocate, which fails with EINVAL on a file system that
 * cannot preallocate (ZFS), and answer XTC_E_NOSYS to the others; macOS,
 * OpenBSD and Windows answer XTC_E_NOSYS to every mode.  Not
 * durable by itself: the new size and blocks reach the device with the
 * next xtc_aio_fsync.  A file system without the mode answers
 * XTC_E_SYS(EOPNOTSUPP).  Under the simulator a seeded disk-full
 * (xtc_sim_io_enospc_enable) fails mode 0 and KEEP_SIZE with
 * XTC_E_SYS(ENOSPC), as it fails a write.
 *
 * xtc_aio_sync_range starts write-back of the dirty pages of
 * [off, off + len) (len 0: to the end of the file) and returns without
 * waiting for it; XTC_AIO_RANGE_WAIT also waits until that write-back
 * is done.  It is a pacing tool: a large write that the kernel would
 * otherwise write back in one burst, behind which a log's own syncs
 * queue, is written back as it goes.  It does NOT make the range
 * durable: it writes no metadata and empties no device cache, so a
 * caller still needs xtc_aio_fdatasync for durability.  Linux only
 * (sync_file_range(2)); elsewhere XTC_E_NOSYS.  Under the simulator it
 * validates and does nothing, since the crash models count only syncs.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_fallocate(int fd, int64_t off, int64_t len, unsigned mode);
XTC_API int xtc_aio_sync_range(int fd, int64_t off, int64_t len,
    unsigned flags);

/*
 * BATCHED REQUESTS (2.5; op and flags 2.9).  One request: a read of len
 * bytes into buf at file offset off, with the result left in res; from
 * 2.9 xtc_aio_submitn also takes a write of len bytes from buf, an fsync
 * or an fdatasync (op), and the XTC_AIO_LINK flag.  Size-first, as every
 * public struct here is: set .size, or start from XTC_AIO_REQ_INIT,
 * which makes a read with no flags.
 *
 * res carries each request's own outcome in the same form the scalar
 * calls return: the byte count (>= 0, possibly short; 0 for a sync) or
 * XTC_E_SYS(errno).  The library writes only res; the other fields are
 * the caller's.
 *
 * res is 64 bits so a field appended in a later minor starts at an
 * 8-aligned offset rather than in this struct's tail padding, where a
 * caller built against 2.5 would never have set it.  op and flags are
 * that field.  The batch calls step through reqs by reqs[0].size, the
 * caller's own sizeof, and every request in the array must have that
 * size, so an array built against an older or newer xtc_aio.h is read
 * as the caller laid it out (a field it lacks reads as zero).
 * xtc_aio_preadn reads neither op nor flags (every request it takes is
 * a read), so a 40-byte request sized for 2.5 to 2.8 still works there;
 * xtc_aio_submitn refuses one, since it reads both.
 */
typedef struct xtc_aio_req {
	size_t    size;     /* sizeof(xtc_aio_req_t): XTC_AIO_REQ_INIT */
	int       fd;
	uint32_t  len;      /* bytes to read into (or write from) buf */
	void     *buf;
	int64_t   off;      /* file offset */
	int64_t   res;      /* OUT: bytes moved, or XTC_E_SYS(errno) */
	int32_t   op;       /* XTC_AIO_OP_*; 2.9, xtc_aio_submitn only */
	uint32_t  flags;    /* XTC_AIO_LINK; 2.9, xtc_aio_submitn only */
} xtc_aio_req_t;

/* xtc_aio_req_t.op (2.9).  Equal to xtc_io.h's XTC_AIO_PREAD, _PWRITE,
 * _FSYNC and _FDATASYNC. */
#define XTC_AIO_OP_READ      0
#define XTC_AIO_OP_WRITE     1
#define XTC_AIO_OP_FSYNC     2   /* data and metadata; buf, len, off unused */
#define XTC_AIO_OP_FDATASYNC 3   /* data; buf, len, off unused */

/* xtc_aio_req_t.flags (2.9): the next request of the array starts only
 * after this one succeeded in full (see xtc_aio_submitn). */
#define XTC_AIO_LINK 0x1u

#define XTC_AIO_REQ_INIT { .size = sizeof(xtc_aio_req_t) }

/* The most requests one xtc_aio_preadn call takes. */
#define XTC_AIO_PREADN_MAX 256

/*
 * PUBLIC: int xtc_aio_preadn __P((xtc_aio_req_t *, int));
 *
 * Issue n positioned reads together and park the calling fiber until ALL
 * of them have finished, leaving each one's outcome in its own res.  It
 * exists so a caller with several reads to make at once does not need a
 * fiber per read: davros spawns one xtc_proc per expert matrix it is
 * about to read (24 to 48 per layer, each an xtc_proc_spawn, a fiber
 * stack and an allocation) purely to get them in flight together.
 *
 * Returns XTC_OK once every request has completed -- including when some
 * of them failed, because their results are per request.  The call
 * itself fails, having submitted NOTHING, for:
 *   XTC_E_INVAL  reqs is NULL, n is not in [1, XTC_AIO_PREADN_MAX], or
 *                some request has a .size that does not cover res or
 *                differs from reqs[0].size, a negative fd, a NULL buf
 *                with a non-zero len, or a negative off.
 *   XTC_E_NOMEM  n > 8 and the call's one allocation (its per-request
 *                bookkeeping; 8 or fewer use about 1 KB of stack)
 *                failed.
 * Every request is validated before any is submitted, so a bad one never
 * leaves the caller with a partial batch in flight.
 *
 * ORDER.  The reads are issued together and complete in whatever order
 * the device and the kernel choose; there is no ordering between them,
 * and two requests whose ranges overlap in one call have no defined
 * outcome.  Where the host has io_uring the batch is one submit for all
 * n; elsewhere (and on a loop told to offload, xtc_loop_set_aio_offload)
 * they are n blocking-pool jobs, all queued before the first wait.  A
 * ring that cannot take all n at once takes them in chunks, still as one
 * park.  Off a loop every read runs synchronously in turn, as the scalar
 * calls do there.
 *
 * KILL.  A kill (xtc_exit_pid) that arrives while the batch is in flight
 * is held until every request has completed or been cancelled, and
 * delivered when the call would have returned, because the buffers and
 * the array are the caller's and the kernel writes them.  So a frame that
 * has returned from xtc_aio_preadn, by a kill or otherwise, is never
 * written again -- the same guarantee xtc_aio_pread gives.  Inside an
 * enclosing cancellation mask (xtc_mask_enter, xtc_uncancelable,
 * xtc_bracket's acquire) the kill waits for that mask instead.
 *
 * DIRECT I/O.  Each request is subject to the device's alignment, as the
 * scalar calls are; a DIAGNOSTIC build aborts on a violation naming the
 * offending request.
 *
 * DEPTH.  It is a submit-batching tool, not a queue-depth tool: the call
 * returns when its LAST read does, so a fiber that loops on it keeps
 * fewer reads in flight while each batch drains.  One fiber calling it
 * with 32 reads reached 159,724 random 4 KiB reads per second where 32
 * fibers each calling xtc_aio_pread reached 243,329 (one loop, io_uring,
 * an NVMe array).  For depth, run more fibers.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_preadn(xtc_aio_req_t *reqs, int n);

/*
 * PUBLIC: int xtc_aio_submitn __P((xtc_aio_req_t *, int, unsigned));
 *
 * Issue n reads, writes and syncs (each request's op) together and park
 * the calling fiber until ALL of them have finished, leaving each one's
 * outcome in its own res.  Its point is the group commit: a log's
 * write and the fdatasync that makes it durable, linked, are one park
 * and one submit, where xtc_aio_pwrite then xtc_aio_fdatasync are two of
 * each.
 *
 * LINKS.  A request with XTC_AIO_LINK in flags is linked to the next one
 * in the array: the next starts only after this one succeeded in full (a
 * read or write that moved all len bytes, a sync that returned 0).  A
 * run of linked requests is a chain; the chain ends at the first request
 * without the flag.  When a request of a chain fails or moves fewer
 * bytes than len, every later request of that chain is not run and gets
 * res XTC_E_SYS(ECANCELED).  So [write LINK, fdatasync] either reports
 * the write whole and its sync's result, or reports why the write fell
 * short and a cancelled sync: a caller acknowledges the commit only when
 * the sync's res is 0.  Requests in different chains, or unlinked, are
 * as in xtc_aio_preadn: issued together, no order between them.  On
 * io_uring a chain is IOSQE_IO_LINK, one submit for the whole batch; on
 * the blocking pool, and on a loop told to offload, each chain is one
 * pool job that runs its requests in turn, and the chains run at once.
 * Off a loop everything runs in turn.
 *
 * flags (of the call) is 0; there are none yet.
 *
 * Returns XTC_OK once every request has completed or been cancelled,
 * including when some failed.  The call itself fails, having submitted
 * NOTHING, with XTC_E_INVAL when reqs is NULL, n is not in
 * [1, XTC_AIO_PREADN_MAX], flags is not 0, or some request has a .size
 * that does not cover flags or differs from reqs[0].size, a negative fd, an op that is not an
 * XTC_AIO_OP_*, an unknown flag bit, XTC_AIO_LINK on the last request,
 * or (a read or write) a NULL buf with a non-zero len or a negative off;
 * and with XTC_E_NOMEM when n > 8 and its one allocation failed.
 *
 * KILL and DIRECT I/O as for xtc_aio_preadn: a kill is held until every
 * request is over, and each read or write meets the device's alignment.
 * Under the simulator the chain rule is the same, and a seeded short
 * transfer or I/O error breaks a chain as it would on a device.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_submitn(xtc_aio_req_t *reqs, int n, unsigned flags);

/*
 * Namespace operations (2.4): open, stat, rename, unlink and a directory
 * read, for a fiber that must not block its loop on a path lookup.  Each
 * parks the calling fiber like the data ops above.  On io_uring the
 * first four are submitted natively (IORING_OP_OPENAT, STATX, RENAMEAT,
 * UNLINKAT, when the kernel has them); everywhere else, and for the
 * directory read always (io_uring has no getdents), they run on the
 * blocking pool.  Off a loop they run synchronously.  Under the
 * simulator they take a seeded latency and can fail with EIO, so a
 * crash test reaches their error paths (xtc_sim(3)).
 *
 * Results are those of the data ops: XTC_E_SYS(errno) on failure.
 *
 *   xtc_aio_open_fd  opens path with XTC_FS_* flags (as xtc_fs_open,
 *                    close-on-exec included) and stores the fd in
 *                    *out_fd; XTC_OK.  XTC_FS_NOFOLLOW on a symlink is
 *                    XTC_E_SYS(ELOOP) on every platform; a NULL path is
 *                    XTC_E_SYS(EINVAL), as xtc_aio_open, and a NULL
 *                    out_fd XTC_E_INVAL.  2.9: it replaces
 *                    xtc_aio_open, which returns the fd in the int.
 *   xtc_aio_stat     fills out (XTC_FS_STAT_INIT) as xtc_fs_stat, or as
 *                    xtc_fs_lstat when flags is XTC_FS_NOFOLLOW; 0.
 *   xtc_aio_rename   atomically replaces to with from (as xtc_fs_rename); 0.
 *   xtc_aio_unlink   removes path; 0.
 *   xtc_aio_dir_read reads the directory's names, without "." and "..",
 *                    sorted bytewise, into one block: *out_names holds
 *                    *out_n NUL-terminated names back to back (walk it
 *                    with strlen + 1), NULL when there are none.  Free
 *                    it with xtc_free.  XTC_OK.
 *
 * A kill (xtc_exit_pid) that arrives while one is in flight is held
 * until the op is over and delivered when the call returns, after the
 * call has closed the fd or freed the names it would have returned
 * (*out_fd is then not written).
 * Inside an enclosing cancellation mask (xtc_mask_enter, xtc_uncancelable,
 * xtc_bracket's acquire) the kill waits for that mask instead, so the
 * call returns the fd or the names as usual and the enclosing region
 * releases them.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_open_fd(const char *path, uint32_t flags, int *out_fd);
XTC_API int xtc_aio_stat(const char *path, uint32_t flags, xtc_fs_stat_t *out);
XTC_API int xtc_aio_rename(const char *from, const char *to);
XTC_API int xtc_aio_unlink(const char *path);
XTC_API int xtc_aio_dir_read(const char *path, char **out_names, int *out_n);

/*
 * PUBLIC: int xtc_aio_sync_dir __P((const char *));
 *
 * xtc_fs_sync_dir for a fiber (2.9): makes the entries a create, rename
 * or unlink changed in the directory path durable, and parks the calling
 * fiber while the blocking pool opens and fsyncs it (io_uring included:
 * its FSYNC takes an fd, not a path).  Off a loop it runs synchronously.
 * Under the simulator it takes the namespace ops' seeded latency and EIO,
 * and the namespace crash model (xtc_sim_io_ns_enable) keeps what it
 * made durable, as it does for an xtc_aio_fsync of the directory's fd.
 * 0, or XTC_E_SYS(errno): ENOTDIR if path is not a directory, ENOENT,
 * EIO.  A kill is held as for the namespace ops above.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_sync_dir(const char *path);

/*
 * The internal / test hook __xtc_aio_force_offload (force the
 * blocking-pool offload path even on a host with a native completion
 * engine) is library-internal (the __ prefix) and not part of the
 * stable API; it lives in "aio_int.h", not in this installed public
 * header.
 */

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.  Through 2.8
 * the data calls returned the byte count in the int and took a uint32_t
 * len, and xtc_aio_open returned the fd there; each is its 2.9
 * replacement with the count or the fd put back in the int.
 *
 * @context FIBER
 */
XTC_DEPRECATED("use xtc_aio_read")
XTC_API int xtc_aio_pread(int fd, void *buf, uint32_t len, int64_t off);
XTC_DEPRECATED("use xtc_aio_write")
XTC_API int xtc_aio_pwrite(int fd, const void *buf, uint32_t len, int64_t off);
#if !defined(_WIN32)
XTC_DEPRECATED("use xtc_aio_readv")
XTC_API int xtc_aio_preadv(int fd, const struct iovec *iov, int iovcnt,
    int64_t off);
XTC_DEPRECATED("use xtc_aio_writev")
XTC_API int xtc_aio_pwritev(int fd, const struct iovec *iov, int iovcnt,
    int64_t off);
#endif
XTC_DEPRECATED("use xtc_aio_open_fd")
XTC_API int xtc_aio_open(const char *path, uint32_t flags);

#ifdef __cplusplus
}
#endif

#endif /* XTC_AIO_H */
