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
 *	runs synchronously.  Returns the byte count transferred (>= 0) or,
 *	on failure, XTC_E_SYS(errno) -- the system-error band of
 *	xtc_base.h, so xtc_err_errno(rc) gives the errno and
 *	xtc_strerror(rc) its text; xtc_aio_fsync returns 0 or
 *	XTC_E_SYS(errno).  (Through 2.1 these
 *	returned a raw negative errno, which collides with the XTC_E_*
 *	codes: -EIO is XTC_E_AGAIN.)  See xtc_aio(3).
 */

#ifndef XTC_AIO_H
#define XTC_AIO_H

#include "xtc_export.h"
#include "xtc_fs.h"      /* xtc_fs_stat_t, XTC_FS_* (the namespace ops) */

#include <stdint.h>
#if !defined(_WIN32)
#include <sys/uio.h>     /* struct iovec (POSIX scatter/gather) */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PUBLIC: int xtc_aio_pread __P((int, void *, uint32_t, int64_t));
 * PUBLIC: int xtc_aio_pwrite __P((int, const void *, uint32_t, int64_t));
 * PUBLIC: int xtc_aio_fsync __P((int));
 * PUBLIC: int xtc_aio_fdatasync __P((int));
 */

/* @context FIBER */
XTC_API int xtc_aio_pread(int fd, void *buf, uint32_t len, int64_t off);
/* @context FIBER */
XTC_API int xtc_aio_pwrite(int fd, const void *buf, uint32_t len, int64_t off);

#if !defined(_WIN32)
/*
 * PUBLIC: int xtc_aio_preadv __P((int, const struct iovec *, int, int64_t));
 * PUBLIC: int xtc_aio_pwritev __P((int, const struct iovec *, int, int64_t));
 *
 * Vectored (scatter/gather) variants: read into / write from the
 * iovcnt buffers described by iov, at file offset off, as one atomic
 * positioned op -- the async-fiber analog of preadv(2)/pwritev(2).
 * They exist so code that already builds struct iovec arrays (a WAL
 * writer, PostgreSQL's smgr/md layer, any readv/writev consumer) can
 * move to libxtc without flattening or looping.  Same semantics as the
 * scalar calls: the fiber parks and the loop stays live; returns the
 * total byte count transferred (>= 0) or XTC_E_SYS(errno).
 *
 * Where the host has io_uring the op is submitted natively
 * (IORING_OP_READV/WRITEV); elsewhere it transparently offloads to the
 * blocking pool (preadv/pwritev on a worker thread) -- identical
 * observable behavior, as with the scalar API.  iovcnt must be in
 * [1, IOV_MAX]; out of range returns XTC_E_SYS(EINVAL), so a caller
 * cannot force an unbounded submission.  Direct-I/O builds validate each
 * iovec base and the total length against the device alignment.
 *
 * POSIX only: Windows lacks preadv/pwritev and struct iovec; a
 * WSABUF/OVERLAPPED-scatter port is future work, so these are not
 * declared there.  The scalar xtc_aio_pread/pwrite remain available on
 * every platform.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_preadv(int fd, const struct iovec *iov, int iovcnt, int64_t off);
XTC_API int xtc_aio_pwritev(int fd, const struct iovec *iov, int iovcnt, int64_t off);
#endif /* !_WIN32 */

/* @context FIBER */
XTC_API int xtc_aio_fsync(int fd);       /* full sync: data + metadata */
/* @context FIBER */
XTC_API int xtc_aio_fdatasync(int fd);   /* data only (the page/WAL flush hot path) */

/*
 * BATCHED POSITIONED READS (2.5).  One request: a read of len bytes into
 * buf at file offset off, with the result left in res.  Size-first, as
 * every public struct here is: set .size, or start from
 * XTC_AIO_REQ_INIT.
 *
 * res carries each read's own outcome in the same form the scalar calls
 * return: the byte count (>= 0, possibly short) or XTC_E_SYS(errno).
 * The library writes only res; fd, buf, len and off are the caller's.
 *
 * res is 64 bits so a field appended in a later minor starts at an
 * 8-aligned offset rather than in this struct's tail padding, where a
 * caller built against 2.5 would never have set it.
 */
typedef struct xtc_aio_req {
	size_t    size;     /* sizeof(xtc_aio_req_t): XTC_AIO_REQ_INIT */
	int       fd;
	uint32_t  len;      /* bytes to read into buf */
	void     *buf;
	int64_t   off;      /* file offset */
	int64_t   res;      /* OUT: bytes read, or XTC_E_SYS(errno) */
} xtc_aio_req_t;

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
 *                some request has a .size that does not cover res, a
 *                negative fd, a NULL buf with a non-zero len, or a
 *                negative off.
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
 * @context FIBER
 */
XTC_API int xtc_aio_preadn(xtc_aio_req_t *reqs, int n);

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
 *   xtc_aio_open     opens path with XTC_FS_* flags (as xtc_fs_open,
 *                    close-on-exec included) and returns the fd (>= 0).
 *                    XTC_FS_NOFOLLOW on a symlink is XTC_E_SYS(ELOOP)
 *                    on every platform.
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
 * call has closed the fd or freed the names it would have returned.
 * Inside an enclosing cancellation mask (xtc_mask_enter, xtc_uncancelable,
 * xtc_bracket's acquire) the kill waits for that mask instead, so the
 * call returns the fd or the names as usual and the enclosing region
 * releases them.
 *
 * @context FIBER
 */
XTC_API int xtc_aio_open(const char *path, uint32_t flags);
XTC_API int xtc_aio_stat(const char *path, uint32_t flags, xtc_fs_stat_t *out);
XTC_API int xtc_aio_rename(const char *from, const char *to);
XTC_API int xtc_aio_unlink(const char *path);
XTC_API int xtc_aio_dir_read(const char *path, char **out_names, int *out_n);

/*
 * The internal / test hook __xtc_aio_force_offload (force the
 * blocking-pool offload path even on a host with a native completion
 * engine) is library-internal (the __ prefix) and not part of the
 * stable API; it lives in "aio_int.h", not in this installed public
 * header.
 */

#ifdef __cplusplus
}
#endif

#endif /* XTC_AIO_H */
