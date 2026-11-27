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
 *	on failure, XTC_E_SYS(errno) -- the system-error band of xtc.h, so
 *	xtc_err_errno(rc) gives the errno and xtc_strerror(rc) its text;
 *	xtc_aio_fsync returns 0 or XTC_E_SYS(errno).  (Through 2.1 these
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

XTC_API int xtc_aio_pread(int fd, void *buf, uint32_t len, int64_t off);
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
 */
XTC_API int xtc_aio_preadv(int fd, const struct iovec *iov, int iovcnt, int64_t off);
XTC_API int xtc_aio_pwritev(int fd, const struct iovec *iov, int iovcnt, int64_t off);
#endif /* !_WIN32 */

XTC_API int xtc_aio_fsync(int fd);       /* full sync: data + metadata */
XTC_API int xtc_aio_fdatasync(int fd);   /* data only (the page/WAL flush hot path) */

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
 *   xtc_aio_open     opens path with XTC_FS_* flags (as xtc_fs_open)
 *                    and returns the fd (>= 0).  XTC_FS_NOFOLLOW on a
 *                    symlink is XTC_E_SYS(ELOOP) on every platform.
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
