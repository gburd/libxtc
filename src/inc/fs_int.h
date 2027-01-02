/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/fs_int.h
 *	Internal: one file-system namespace operation (open, stat, rename,
 *	unlink, directory read) as data, so the three places that run one
 *	agree on what it is: the blocking-pool fallback of xtc_aio
 *	(src/ptc/aio.c), the sim backend's deterministic model
 *	(src/io/io_sim.c, src/evt/sim.c), and io_uring, which submits the
 *	first four natively (src/io/io_uring.c).  __xtc_fs_ns_exec
 *	(src/os/os_file.c) runs one synchronously.
 *
 *	Layer-neutral on purpose (no xtc_io.h): L0 runs the op, L1 wraps
 *	it in an xtc_aio_t.
 */

#ifndef XTC_FS_INT_H
#define XTC_FS_INT_H

#include <stdint.h>
#include <sys/types.h>

#include "xtc_fs.h"

#if !defined(_WIN32)
/* Offsets are int64_t here and cast to off_t for the system call.  Windows
 * passes them in an OVERLAPPED instead. */
_Static_assert(sizeof(off_t) == 8,
    "libxtc needs a 64-bit off_t: build with -D_FILE_OFFSET_BITS=64");
#endif

/* The op.  Internal codes, never seen by xtc_io_aio_submit, which keeps
 * refusing anything but the public XTC_AIO_* values. */
enum {
	__XTC_FS_NS_OPEN = 64,
	__XTC_FS_NS_STAT = 65,
	__XTC_FS_NS_RENAME = 66,
	__XTC_FS_NS_UNLINK = 67,
	__XTC_FS_NS_DIRREAD = 68,
	__XTC_FS_NS_SYNCDIR = 69
};

struct __xtc_fs_ns {
	int op;            /* __XTC_FS_NS_* */
	const char *path;  /* the path (rename: from) */
	const char *path2; /* rename: to; NULL otherwise */
	uint32_t flags;    /* open: XTC_FS_*; stat: XTC_FS_NOFOLLOW or 0 */
	xtc_fs_stat_t *out; /* stat: the caller's sized struct */
	/* Directory read: the names, each NUL-terminated, back to back in
	 * bytewise order, "." and ".." left out.  Allocated by the reader
	 * (__os_malloc), freed by the caller (__os_free); NULL when there
	 * are none or the read failed. */
	char *names;
	int n_names;
	/* Open: 1 when the open created the file (it did not exist and
	 * XTC_FS_CREATE was set); the sim's crash model reads it. */
	int created;
	/* io_uring's IORING_OP_STATX writes its struct statx here (256
	 * bytes); the reaper converts it into *out. */
	uint64_t stx[32];
};

/*
 * Run ns on this thread (it blocks).  Returns what the op's xtc_aio
 * result is built from: open's fd (>= 0), 0 for the others' success,
 * a directory read's name count, or a negative errno.
 */
int __xtc_fs_ns_exec(struct __xtc_fs_ns *ns);

/* The open(2) flags of XTC_FS_* flags, and what xtc_fs_open does to a
 * descriptor after the open (POSIX; io_uring's OPENAT uses both). */
int __xtc_fs_oflags(uint32_t flags);
void __xtc_fs_opened(int fd, uint32_t flags);

#endif /* XTC_FS_INT_H */
