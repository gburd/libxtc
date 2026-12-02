/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_fs.h
 *	Portable synchronous filesystem helpers.  A small, uniform surface
 *	over the platform's file API (POSIX fds / Win32) so callers do not
 *	re-roll open/read/write/stat/rename/dir-walk and the per-platform
 *	quirks (F_FULLFSYNC vs fdatasync vs _commit, mkstemp vs _mktemp_s,
 *	dirent vs FindFirstFile, $TMPDIR vs GetTempPath).
 *
 *	Files are int fds, so a handle from xtc_fs_open composes directly
 *	with the async xtc_aio_* ops and with raw read/write.  read/write
 *	retry on EINTR/EAGAIN and loop to completion; a short pread is end
 *	of file.  Functions return XTC_OK or a negative XTC_E_* code (see
 *	xtc_strerror); byte counts and metadata come back via out-params.
 *
 *	These are blocking calls -- on a fiber loop, prefer xtc_aio_* for
 *	the read/write hot path and use these for open/stat/rename/dir
 *	management.  See xtc_fs(3).
 *
 *	Every descriptor these calls return is CLOSE-ON-EXEC (FD_CLOEXEC,
 *	and a non-inheritable handle on Windows), as every xtc_net socket
 *	already is: a child this process spawns while files are open does
 *	not inherit them.  Since 2.1.10; before it, a posix_spawn or a
 *	fork+exec handed the child every open xtc_fs descriptor.  A caller
 *	that WANTS a child to inherit one clears the flag itself after the
 *	open, with fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) & ~FD_CLOEXEC) or
 *	SetHandleInformation; there is no open flag for it.
 */

#ifndef XTC_FS_H
#define XTC_FS_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Flags for xtc_fs_open (mapped to O_* / _O_* per platform). */
#define XTC_FS_READ    0x01u   /* open for reading */
#define XTC_FS_WRITE   0x02u   /* open for writing */
#define XTC_FS_CREATE  0x04u   /* create the file if it does not exist */
#define XTC_FS_TRUNC   0x08u   /* truncate to zero length on open */
#define XTC_FS_APPEND  0x10u   /* each write appends at end of file */
#define XTC_FS_EXCL    0x20u   /* with CREATE: fail if the file exists */
#define XTC_FS_DIRECT  0x40u   /* bypass the OS page cache (direct I/O):
                                * O_DIRECT (Linux and BSD), F_NOCACHE (macOS),
                                * directio() (illumos); accepted and ignored
                                * on Windows, where the flag would need
                                * CreateFile.
                                * Buffer address, file offset and transfer
                                * length must satisfy xtc_fs_dio_align().
                                * Took effect on Linux with glibc in 2.1.9;
                                * before that the open was buffered there. */

/* Metadata returned by xtc_fs_stat. */
typedef struct xtc_fs_stat {
	size_t  size;        /* sizeof(xtc_fs_stat_t): XTC_FS_STAT_INIT */
	int64_t bytes;       /* file size in bytes (1.x: `size`) */
	int64_t mtime_ns;    /* last-modified time, nanoseconds since the epoch */
	int     is_dir;      /* 1 if a directory, 0 otherwise */
} xtc_fs_stat_t;

#define XTC_FS_STAT_INIT { .size = sizeof(xtc_fs_stat_t) }

/* Opaque directory iterator (xtc_fs_dir_open/next/close). */
typedef struct xtc_fs_dir xtc_fs_dir_t;

/* ---- file handles (int fd; composes with xtc_aio_* and read/write) ---- */
XTC_API int xtc_fs_open(const char *path, uint32_t flags, int *out_fd);
XTC_API int xtc_fs_close(int fd);
XTC_API int
xtc_fs_pread(int fd, void *buf, size_t n, int64_t off, size_t *out_done);
XTC_API int
xtc_fs_pwrite(int fd, const void *buf, size_t n, int64_t off, size_t *out_done);
XTC_API int xtc_fs_fsync(int fd);     /* data + metadata durable */
XTC_API int xtc_fs_fdatasync(int fd); /* data durable (metadata best-effort) */
XTC_API int xtc_fs_ftruncate(int fd, int64_t len);
XTC_API int xtc_fs_fsize(int fd, int64_t *out_size);

/* ---- direct I/O alignment ---- */
/*
 * Report the alignment a direct-I/O (XTC_FS_DIRECT) transfer on fd must
 * satisfy: *mem = buffer address alignment, *off = file-offset
 * alignment, *len = transfer-length granularity, each a power-of-two
 * byte count.  Any out-param may be NULL.  The values describe what a
 * direct op on fd requires whether or not fd is currently in direct
 * mode, so callers can align proactively.  Returns XTC_OK.
 *
 * On Linux 6.1 and later these come from the kernel per file
 * (statx STATX_DIOALIGN); elsewhere, and where the file system reports
 * no alignment, they are 4096.  *mem is never below sizeof(void *),
 * which xtc_fs_dio_alloc needs and the kernel can report under.  Ask
 * rather than assume: widening a read to 4096 where the device wants
 * 512 reads bytes the caller does not need.  2.1.9 on Linux; before
 * that the answer was always 4096 there.
 */
XTC_API int xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len);

/*
 * Allocate a buffer suitable for direct I/O on fd: address-aligned to
 * the memory requirement and size rounded up to the length granularity.
 * Free with xtc_fs_dio_free.  Returns XTC_OK or XTC_E_NOMEM.
 */
XTC_API int xtc_fs_dio_alloc(int fd, size_t size, void **out);
XTC_API void xtc_fs_dio_free(void *p);

/* ---- namespace operations ---- */
XTC_API int xtc_fs_stat(const char *path, xtc_fs_stat_t *out);
XTC_API int xtc_fs_exists(const char *path); /* returns 1 (yes) or 0 (no) */
XTC_API int xtc_fs_unlink(const char *path);
XTC_API int
xtc_fs_rename(const char *from, const char *to); /* atomic replace */
XTC_API int xtc_fs_mkdir(const char *path);
XTC_API int xtc_fs_rmdir(const char *path);

/* ---- temporary files ---- */
XTC_API int
xtc_fs_tmpdir(char *buf, size_t cap); /* $TMPDIR/$TMP/$TEMP, else /tmp */
XTC_API int xtc_fs_mkstemp(char *tmpl, int *out_fd); /* tmpl ends in "XXXXXX" */

/* ---- directory iteration ---- */
XTC_API int xtc_fs_dir_open(const char *path, xtc_fs_dir_t **out);
XTC_API int xtc_fs_dir_next(xtc_fs_dir_t *d,
    const char **out_name); /* *out_name == NULL at end */
XTC_API void xtc_fs_dir_close(xtc_fs_dir_t *d);

#ifdef __cplusplus
}
#endif

#endif /* XTC_FS_H */
