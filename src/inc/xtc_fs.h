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
 *	not inherit them.  Since 2.6; before it, a posix_spawn or a
 *      fork+exec handed the child every open xtc_fs descriptor.  A caller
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
                                * on Windows, where the open is buffered.
                                * Buffer address, file offset and transfer
                                * length must satisfy xtc_fs_dio_align().
                                * Took effect on Linux with glibc in 2.5;
                                * before that the open was buffered there. */
/* Refuse a symlink as the last path component (O_NOFOLLOW): the open
 * fails with XTC_E_INVAL instead of following it.  A symlink among the
 * directories of the path is still followed.  On Windows the refused
 * symlink is a reparse point, checked on the opened handle.  2.4. */
#define XTC_FS_NOFOLLOW 0x80u
/* Do not block in the open itself (O_NONBLOCK), so a FIFO or a device
 * cannot hang the opener; the flag is cleared on the returned fd.  2.4. */
#define XTC_FS_NONBLOCK 0x100u
/* Every write is durable when it returns (O_DSYNC): its bytes, and the
 * metadata needed to read them back, are on the device, as if each write
 * were followed by an fdatasync.  A log that syncs every append saves the
 * second operation: on a fiber that is a second park, and on io_uring a
 * punt of the fdatasync to a worker thread.  Windows:
 * FILE_FLAG_WRITE_THROUGH.  macOS: O_DSYNC, which, as fsync there, does
 * not empty the drive's own cache (xtc_fs_fsync does, with F_FULLFSYNC).
 * A platform without O_DSYNC gets O_SYNC.  Under the simulator the crash
 * models treat each write through the descriptor as an fdatasync of its
 * file.  2.9. */
#define XTC_FS_DSYNC 0x200u

/* xtc_fs_stat_t.kind (2.4).  0 is also what a library older than 2.4
 * leaves there. */
#define XTC_FS_KIND_UNKNOWN 0 /* not reported */
#define XTC_FS_KIND_REGULAR 1 /* a regular file */
#define XTC_FS_KIND_DIR 2     /* a directory */
#define XTC_FS_KIND_SYMLINK 3 /* a symbolic link (xtc_fs_lstat only) */
#define XTC_FS_KIND_OTHER 4   /* FIFO, socket, device, ... */

/* Metadata returned by xtc_fs_stat, xtc_fs_lstat and xtc_fs_fstat. */
typedef struct xtc_fs_stat {
	size_t  size;        /* sizeof(xtc_fs_stat_t): XTC_FS_STAT_INIT */
	int64_t bytes;       /* file size in bytes (1.x: `size`) */
	int64_t mtime_ns;    /* last-modified time, nanoseconds since the epoch */
	int     is_dir;      /* 1 if a directory, 0 otherwise */
	/* XTC_FS_KIND_*; 2.4.  64 bits so it lies past the 2.0 struct's
	 * tail padding: a 2.0 library zeroes it rather than leaving the
	 * padding's bytes there. */
	int64_t kind;
} xtc_fs_stat_t;

#define XTC_FS_STAT_INIT { .size = sizeof(xtc_fs_stat_t) }

/* Opaque directory iterator (xtc_fs_dir_open/next/close). */
typedef struct xtc_fs_dir xtc_fs_dir_t;

/* ---- file handles (int fd; composes with xtc_aio_* and read/write) ----
 *
 * @context THREAD
 */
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
 * (statx STATX_DIOALIGN), and on Windows from the volume
 * (GetFileInformationByHandleEx: the logical sector size for *off and
 * *len, the file system's alignment requirement for *mem); elsewhere,
 * and where the query fails, they are 4096.  Note that Windows ignores
 * XTC_FS_DIRECT (the open is buffered), so there the answer is what an
 * unbuffered transfer would need, and any alignment works on the fd
 * itself.  *mem is never below sizeof(void *), which xtc_fs_dio_alloc
 * needs and the kernel can report under.  Ask rather than assume:
 * widening a read to 4096 where the device wants 512 reads bytes the
 * caller does not need.  2.5 on Linux, 3.0 on Windows; before that the
 * answer was always 4096 there.
 *
 * NB: the answer is per-FD, and a raw-device fd and a file ON that
 * device legitimately differ.  The kernel reports what the fd's own
 * path requires: a file system that bounces a misaligned buffer answers
 * with its own looser requirement (ext4 and XFS over a 512-byte-logical
 * device report a memory alignment of 4, raised to sizeof(void *)
 * here), while the device node answers with the device's DMA alignment
 * (512 on the same host).  Both answers are right for their fd.  So ask
 * on the descriptor the transfer will use, and do not carry an answer
 * from one fd to another -- a buffer sized for a file on the device may
 * be too loosely aligned for the device itself.
 *
 * @context ANY
 */
XTC_API int xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len);

/*
 * Allocate a buffer suitable for direct I/O on fd: address-aligned to
 * the memory requirement and size rounded up to the length granularity.
 * Free with xtc_fs_dio_free.  Returns XTC_OK or XTC_E_NOMEM.
 *
 * @context ANY
 */
XTC_API int xtc_fs_dio_alloc(int fd, size_t size, void **out);
XTC_API void xtc_fs_dio_free(void *p);

/*
 * Turn direct I/O on (on nonzero) or off for an open fd, as
 * XTC_FS_DIRECT does at the open: O_DIRECT through fcntl(F_SETFL) on
 * Linux and the BSDs, F_NOCACHE on macOS, directio() on illumos.  A
 * caller that must read a file's unaligned head before its aligned
 * transfers, or probe whether the file system takes direct writes,
 * opens buffered and switches.  Returns XTC_OK; XTC_E_INVAL for a
 * negative fd; XTC_E_NOSYS where the file system refuses direct I/O
 * (Linux tmpfs) and on Windows, where the mode is fixed at CreateFile;
 * XTC_E_SYS(errno) for another refusal.  The fd keeps its mode on any
 * error.  Under the simulator it changes the fd as it does off it, as
 * the open flag does.  2.9.
 *
 * @context ANY
 */
XTC_API int xtc_fs_set_direct(int fd, int on);

/* xtc_fs_fadvise's advice (2.9). */
#define XTC_FS_ADVICE_NORMAL     0
#define XTC_FS_ADVICE_SEQUENTIAL 1
#define XTC_FS_ADVICE_RANDOM     2
#define XTC_FS_ADVICE_WILLNEED   3
#define XTC_FS_ADVICE_DONTNEED   4

/* ---- access-pattern advice (2.9) ----
 *
 * Tell the kernel how [off, off + len) of fd will be read (len 0: to the
 * end of the file), posix_fadvise(2): XTC_FS_ADVICE_SEQUENTIAL widens
 * read-ahead for a front-to-back scan, RANDOM turns it off, WILLNEED
 * starts reading the range into the page cache, DONTNEED drops its
 * clean pages, NORMAL undoes the others.  Advice only: no byte a read
 * returns changes, and WILLNEED and DONTNEED queue their work and return
 * without waiting for it.  Returns XTC_OK; XTC_E_INVAL for a negative fd,
 * off or len, or an unknown advice; XTC_E_NOSYS where the platform has no
 * posix_fadvise (macOS, Windows); XTC_E_SYS(errno) when the kernel
 * refuses (ESPIPE for a pipe).  Under the simulator it validates and does
 * nothing, so the host's page cache stays out of a seeded run.
 *
 * @context ANY
 */
XTC_API int xtc_fs_fadvise(int fd, int64_t off, int64_t len, int advice);

/* ---- namespace operations ----
 *
 * @context THREAD
 */
XTC_API int xtc_fs_stat(const char *path, xtc_fs_stat_t *out);
/* As xtc_fs_stat, but a symlink is described itself, not followed
 * (kind XTC_FS_KIND_SYMLINK); and of an open fd.  2.4.
 *
 * @context THREAD
 */
XTC_API int xtc_fs_lstat(const char *path, xtc_fs_stat_t *out);
XTC_API int xtc_fs_fstat(int fd, xtc_fs_stat_t *out);
XTC_API int xtc_fs_exists(const char *path); /* returns 1 (yes) or 0 (no) */
XTC_API int xtc_fs_unlink(const char *path);
/* Replace `to` with `from` atomically.  On Windows the replace carries
 * POSIX semantics (SetFileInformationByHandle, Windows 10 1607 and
 * later), so it succeeds while another process holds `to` open; before
 * that, or on a file system without the operation, it falls back to
 * MoveFileEx, which fails with XTC_E_IO against an open `to`.
 *
 * @context THREAD
 */
XTC_API int xtc_fs_rename(const char *from, const char *to);
XTC_API int xtc_fs_mkdir(const char *path);
/* mkdir with the mode the caller names (POSIX: masked by the umask, as
 * mkdir(2) masks it).  Windows has no mode bits: a mode with no group
 * and no other bits (0700) gets an explicit DACL naming the owner,
 * SYSTEM and Administrators, so a directory of secrets is not readable
 * by other users of the machine; any other mode takes the directory's
 * inherited default.  The read, write and execute bits have no Windows
 * meaning and are not mapped.  2.4.
 *
 * @context THREAD
 */
XTC_API int xtc_fs_mkdir_mode(const char *path, unsigned mode);
XTC_API int xtc_fs_rmdir(const char *path);

/* Make the directory's own content durable: the entries a rename,
 * create or unlink in it changed, not the data of the files in it.
 * A crash after a rename whose directory was never synced can leave the
 * directory without the new name although the renamed file's own
 * xtc_fs_fsync returned.  POSIX opens the directory and fsyncs it; on
 * Windows NTFS journals a directory entry before the rename returns and
 * refuses a flush of a directory handle, so there XTC_OK means the
 * entry needed no further forcing.  XTC_E_INVAL if path is not a
 * directory.  2.4.
 *
 * @context THREAD
 */
XTC_API int xtc_fs_sync_dir(const char *path);

/* ---- directory change watch (2.4) ---- */
/*
 * Wake when something in one directory changed: an entry was created,
 * removed, renamed, written or had its attributes changed.  Every change
 * since the last wait coalesces into one wake; the watch says that, not
 * what, so rescan the directory after each one.  Not recursive.
 *
 *   xtc_fs_watch_open   watch the directory path.  XTC_E_INVAL if it is
 *                       not a directory, XTC_E_NOTFOUND, XTC_E_NOMEM, or
 *                       the error of arming the kernel watch.
 *   xtc_fs_watch_wait   XTC_OK when something changed since the last
 *                       wait (or the open), XTC_E_TIMEDOUT when the wait
 *                       ran out first (timeout_ns: XTC_FOREVER,
 *                       XTC_NOWAIT, or a bound), XTC_E_NOTFOUND
 *                       once the directory was removed or renamed away
 *                       (every later wait too; open a new watch).  On a
 *                       fiber (a proc or a coroutine) it parks it (a
 *                       kill ends a proc's wait as for xtc_proc_wait_fd);
 *                       off one it blocks the thread.
 *   xtc_fs_watch_close  release it, from any proc or thread.  Not while
 *                       a wait on it is in flight.  A watch still open
 *                       when the proc that opened it exits or is killed
 *                       is released then, so do not use it after that
 *                       (close a handed-off watch before its opener exits).
 *                       A watch takes no recovery slot of the proc.
 *
 * inotify on Linux and EVFILT_VNODE on the BSDs and macOS (which sees
 * the directory's entries change, not a write inside a file that keeps
 * its name); elsewhere (illumos, AIX, Windows) and under the simulator
 * the wait compares the directory's names, sizes and modification times
 * every 100 ms.  A proc may hold any number of watches, limited only by
 * its descriptors (one or two each) and memory.  See xtc_fs(3).
 */
typedef struct xtc_fs_watch xtc_fs_watch_t;
/* @context THREAD */
XTC_API int xtc_fs_watch_open(const char *path, xtc_fs_watch_t **out);
/* XTC_E_TIMEDOUT when the wait runs out (see above).
 *
 * @context FIBER
 */
XTC_API int xtc_fs_watch_wait(xtc_fs_watch_t *w, int64_t timeout_ns);
/* @context THREAD */
XTC_API void xtc_fs_watch_close(xtc_fs_watch_t *w);

/* ---- temporary files ----
 *
 * @context ANY
 * @context THREAD xtc_fs_mkstemp
 */
XTC_API int
xtc_fs_tmpdir(char *buf, size_t cap); /* $TMPDIR/$TMP/$TEMP, else /tmp */
XTC_API int xtc_fs_mkstemp(char *tmpl, int *out_fd); /* tmpl ends in "XXXXXX" */

/* ---- directory iteration ----
 *
 * @context THREAD
 */
XTC_API int xtc_fs_dir_open(const char *path, xtc_fs_dir_t **out);
XTC_API int xtc_fs_dir_next(xtc_fs_dir_t *d,
    const char **out_name); /* *out_name == NULL at end */
XTC_API void xtc_fs_dir_close(xtc_fs_dir_t *d);

#ifdef __cplusplus
}
#endif

#endif /* XTC_FS_H */
