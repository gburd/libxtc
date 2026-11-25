/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/os_file.c
 *	Portable synchronous filesystem helpers (xtc_fs_*).  See xtc_fs.h.
 *	Two implementations: POSIX (fds, dirent, fdatasync) and Win32 (CRT
 *	fds + overlapped ReadFile/WriteFile for positioned I/O, _commit,
 *	FindFirstFile).  Files are int fds so a handle composes with the
 *	async xtc_aio_* ops.
 */

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* expose fcntl(F_NOCACHE) for direct I/O */
#endif

#include "xtc_int.h"
#include "xtc_fs.h"
#include "fs_int.h"     /* __xtc_fs_ns: xtc_aio's namespace ops */
#include "os_errno.h"
#include "os_sharp.h"   /* __os_env_get: the determinism-guarded env read */
#include "sim_int.h"    /* __xtc_sim_active */

#include <errno.h>
#include <stdio.h>      /* rename, snprintf */
#include <stdlib.h>
#include <string.h>

/*
 * PUBLIC: int xtc_fs_open __P((const char *, uint32_t, int *));
 * PUBLIC: int xtc_fs_close __P((int));
 * PUBLIC: int xtc_fs_pread __P((int, void *, size_t, int64_t, size_t *));
 * PUBLIC: int xtc_fs_pwrite __P((int, const void *, size_t, int64_t, size_t *));
 * PUBLIC: int xtc_fs_fsync __P((int));
 * PUBLIC: int xtc_fs_fdatasync __P((int));
 * PUBLIC: int xtc_fs_ftruncate __P((int, int64_t));
 * PUBLIC: int xtc_fs_fsize __P((int, int64_t *));
 * PUBLIC: int xtc_fs_dio_align __P((int, size_t *, size_t *, size_t *));
 * PUBLIC: int xtc_fs_dio_alloc __P((int, size_t, void **));
 * PUBLIC: void xtc_fs_dio_free __P((void *));
 * PUBLIC: int xtc_fs_stat __P((const char *, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_lstat __P((const char *, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_fstat __P((int, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_exists __P((const char *));
 * PUBLIC: int xtc_fs_unlink __P((const char *));
 * PUBLIC: int xtc_fs_rename __P((const char *, const char *));
 * PUBLIC: int xtc_fs_mkdir __P((const char *));
 * PUBLIC: int xtc_fs_rmdir __P((const char *));
 * PUBLIC: int xtc_fs_tmpdir __P((char *, size_t));
 * PUBLIC: int xtc_fs_mkstemp __P((char *, int *));
 * PUBLIC: int xtc_fs_dir_open __P((const char *, xtc_fs_dir_t **));
 * PUBLIC: int xtc_fs_dir_next __P((xtc_fs_dir_t *, const char **));
 * PUBLIC: void xtc_fs_dir_close __P((xtc_fs_dir_t *));
 */

#if defined(_WIN32)
/* ===================== Windows (Win32 + CRT) ======================= */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

struct xtc_fs_dir {
	HANDLE          h;
	WIN32_FIND_DATAA fd;
	int             first;     /* 1 until the first FindNextFile */
	int             done;
};

static int
err_map(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:	return XTC_E_NOTFOUND;
	case ERROR_NOT_ENOUGH_MEMORY:
	case ERROR_OUTOFMEMORY:		return XTC_E_NOMEM;
	case ERROR_INVALID_PARAMETER:	return XTC_E_INVAL;
	default:			return XTC_E_IO;
	}
}

/*
 * xtc_fs_open with XTC_FS_NOFOLLOW.  A check of the path followed by an
 * open of it would leave a window in which a writer of the directory
 * swaps a reparse point in, and the open follows it: the shared
 * directory NOFOLLOW is for.  So open the name itself, not what it
 * points to (FILE_FLAG_OPEN_REPARSE_POINT), refuse the handle if it is a
 * reparse point, and only then wrap it in a CRT fd.  XTC_E_INVAL for a
 * reparse point, as on POSIX.
 */
static int
win_open_nofollow(const char *path, uint32_t flags, int oflags, int *out_fd)
{
	BY_HANDLE_FILE_INFORMATION bi;
	DWORD access = 0, disp;
	HANDLE h;
	int fd;

	if (flags & XTC_FS_READ)  access |= GENERIC_READ;
	if (flags & XTC_FS_WRITE) access |= GENERIC_WRITE;
	if (access == 0)          access = GENERIC_READ;
	/* TRUNC is applied to the handle after the reparse check:
	 * CREATE_ALWAYS or TRUNCATE_EXISTING would act on a link before it
	 * could be refused. */
	if ((flags & XTC_FS_CREATE) && (flags & XTC_FS_EXCL))
		disp = CREATE_NEW;
	else if (flags & XTC_FS_CREATE)
		disp = OPEN_ALWAYS;
	else
		disp = OPEN_EXISTING;
	h = CreateFileA(path, access,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disp,
	    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_FILE_EXISTS ? XTC_E_INVAL :
		    err_map(GetLastError());
	if (!GetFileInformationByHandle(h, &bi)) {
		(void)CloseHandle(h);
		return XTC_E_IO;
	}
	if ((bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		(void)CloseHandle(h);
		return XTC_E_INVAL;
	}
	if ((flags & XTC_FS_TRUNC) != 0 && !SetEndOfFile(h)) {
		(void)CloseHandle(h);
		return err_map(GetLastError());
	}
	oflags &= _O_RDONLY | _O_WRONLY | _O_RDWR | _O_APPEND | _O_BINARY;
	if ((fd = _open_osfhandle((intptr_t)h, oflags)) < 0) {
		(void)CloseHandle(h);
		return XTC_E_IO;
	}
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_fs_open(const char *path, uint32_t flags, int *out_fd)
{
	int oflags = _O_BINARY, fd;
	if (path == NULL || out_fd == NULL)
		return XTC_E_INVAL;
	if ((flags & XTC_FS_READ) && (flags & XTC_FS_WRITE))
		oflags |= _O_RDWR;
	else if (flags & XTC_FS_WRITE)
		oflags |= _O_WRONLY;
	else
		oflags |= _O_RDONLY;
	if (flags & XTC_FS_CREATE) oflags |= _O_CREAT;
	if (flags & XTC_FS_TRUNC)  oflags |= _O_TRUNC;
	if (flags & XTC_FS_APPEND) oflags |= _O_APPEND;
	if (flags & XTC_FS_EXCL)   oflags |= _O_EXCL;
	/* A Windows open does not block on a FIFO (XTC_FS_NONBLOCK has
	 * nothing to do).  A symlink is a reparse point the CRT follows. */
	if ((flags & XTC_FS_NOFOLLOW) != 0)
		return win_open_nofollow(path, flags, oflags, out_fd);
	fd = _open(path, oflags, _S_IREAD | _S_IWRITE);
	if (fd < 0)
		return errno == ENOENT ? XTC_E_NOTFOUND :
		    errno == EEXIST ? XTC_E_INVAL : XTC_E_IO;
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_fs_close(int fd)
{
	return _close(fd) == 0 ? XTC_OK : XTC_E_IO;
}

int
xtc_fs_pread(int fd, void *buf, size_t n, int64_t off, size_t *out_done)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	size_t done = 0;
	if (out_done) *out_done = 0;
	if (h == INVALID_HANDLE_VALUE) return XTC_E_INVAL;
	while (done < n) {
		OVERLAPPED ov;
		DWORD got = 0, want = (n - done) > 0x40000000u ? 0x40000000u
		    : (DWORD)(n - done);
		uint64_t at = (uint64_t)off + done;
		memset(&ov, 0, sizeof ov);
		ov.Offset = (DWORD)(at & 0xFFFFFFFFu);
		ov.OffsetHigh = (DWORD)(at >> 32);
		if (!ReadFile(h, (char *)buf + done, want, &got, &ov)) {
			if (GetLastError() == ERROR_HANDLE_EOF) break;
			return err_map(GetLastError());
		}
		if (got == 0) break;            /* EOF */
		done += got;
	}
	if (out_done) *out_done = done;
	return XTC_OK;
}

int
xtc_fs_pwrite(int fd, const void *buf, size_t n, int64_t off, size_t *out_done)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	size_t done = 0;
	if (out_done) *out_done = 0;
	if (h == INVALID_HANDLE_VALUE) return XTC_E_INVAL;
	while (done < n) {
		OVERLAPPED ov;
		DWORD put = 0, want = (n - done) > 0x40000000u ? 0x40000000u
		    : (DWORD)(n - done);
		uint64_t at = (uint64_t)off + done;
		memset(&ov, 0, sizeof ov);
		ov.Offset = (DWORD)(at & 0xFFFFFFFFu);
		ov.OffsetHigh = (DWORD)(at >> 32);
		if (!WriteFile(h, (const char *)buf + done, want, &put, &ov))
			return err_map(GetLastError());
		if (put == 0) return XTC_E_IO;
		done += put;
	}
	if (out_done) *out_done = done;
	return XTC_OK;
}

int xtc_fs_fsync(int fd)     { return _commit(fd) == 0 ? XTC_OK : XTC_E_IO; }
int xtc_fs_fdatasync(int fd) { return _commit(fd) == 0 ? XTC_OK : XTC_E_IO; }

int
xtc_fs_ftruncate(int fd, int64_t len)
{
	return _chsize_s(fd, len) == 0 ? XTC_OK : XTC_E_IO;
}

int
xtc_fs_fsize(int fd, int64_t *out_size)
{
	__int64 z = _filelengthi64(fd);
	if (out_size == NULL) return XTC_E_INVAL;
	if (z < 0) return XTC_E_IO;
	*out_size = (int64_t)z;
	return XTC_OK;
}

/* The xtc_fs_stat_t of a CRT stat result. */
static int
stat_out(const struct __stat64 *st, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full;

	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.bytes = (int64_t)st->st_size;
	full.mtime_ns = (int64_t)st->st_mtime * 1000000000LL;
	full.is_dir = (st->st_mode & _S_IFDIR) ? 1 : 0;
	full.kind = (st->st_mode & _S_IFDIR) ? XTC_FS_KIND_DIR :
	    (st->st_mode & _S_IFREG)         ? XTC_FS_KIND_REGULAR :
	                                       XTC_FS_KIND_OTHER;
	return __xtc_sized_out(uout, &full, sizeof full);
}

int
xtc_fs_stat(const char *path, xtc_fs_stat_t *uout)
{
	struct __stat64 st;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (_stat64(path, &st) != 0)
		return errno == ENOENT ? XTC_E_NOTFOUND : XTC_E_IO;
	return stat_out(&st, uout);
}

/*
 * The CRT stat follows a reparse point (a symlink or junction), so ask
 * for the attributes first and report a reparse point as a symlink.
 */
int
xtc_fs_lstat(const char *path, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full;
	DWORD attr;

	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	attr = GetFileAttributesA(path);
	if (attr == INVALID_FILE_ATTRIBUTES)
		return err_map(GetLastError());
	if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
		return xtc_fs_stat(path, uout);
	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.kind = XTC_FS_KIND_SYMLINK;
	return __xtc_sized_out(uout, &full, sizeof full);
}

int
xtc_fs_fstat(int fd, xtc_fs_stat_t *uout)
{
	struct __stat64 st;
	if (fd < 0 || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (_fstat64(fd, &st) != 0)
		return XTC_E_IO;
	return stat_out(&st, uout);
}

int xtc_fs_exists(const char *path) { return path && _access(path, 0) == 0; }
int xtc_fs_unlink(const char *path) { return _unlink(path) == 0 ? XTC_OK : (errno == ENOENT ? XTC_E_NOTFOUND : XTC_E_IO); }
int xtc_fs_mkdir(const char *path)  { return _mkdir(path) == 0 ? XTC_OK : XTC_E_IO; }
int xtc_fs_rmdir(const char *path)  { return _rmdir(path) == 0 ? XTC_OK : XTC_E_IO; }

int
xtc_fs_rename(const char *from, const char *to)
{
	/* MoveFileEx with REPLACE_EXISTING gives atomic replace semantics. */
	return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ?
	    XTC_OK : err_map(GetLastError());
}

int
xtc_fs_tmpdir(char *buf, size_t cap)
{
	DWORD n;
	if (buf == NULL || cap == 0) return XTC_E_INVAL;
	n = GetTempPathA((DWORD)cap, buf);    /* honors TMP/TEMP/USERPROFILE */
	if (n == 0 || n >= cap) return XTC_E_IO;
	if (n > 0 && (buf[n - 1] == '\\' || buf[n - 1] == '/')) buf[n - 1] = '\0';
	return XTC_OK;
}

int
xtc_fs_mkstemp(char *tmpl, int *out_fd)
{
	int fd;
	if (tmpl == NULL || out_fd == NULL) return XTC_E_INVAL;
	if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0) return XTC_E_IO;
	fd = _open(tmpl, _O_BINARY | _O_RDWR | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
	if (fd < 0) return XTC_E_IO;
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_fs_dir_open(const char *path, xtc_fs_dir_t **out)
{
	xtc_fs_dir_t *d;
	char pat[1024];
	if (path == NULL || out == NULL) return XTC_E_INVAL;
	if (__os_calloc(1, sizeof *d, (void **)&d) != XTC_OK) return XTC_E_NOMEM;
	snprintf(pat, sizeof pat, "%s\\*", path);
	d->h = FindFirstFileA(pat, &d->fd);
	if (d->h == INVALID_HANDLE_VALUE) {
		DWORD e = GetLastError();
		__os_free(d);
		return e == ERROR_FILE_NOT_FOUND ? XTC_E_NOTFOUND : err_map(e);
	}
	d->first = 1;
	*out = d;
	return XTC_OK;
}

int
xtc_fs_dir_next(xtc_fs_dir_t *d, const char **out_name)
{
	if (d == NULL || out_name == NULL) return XTC_E_INVAL;
	*out_name = NULL;
	for (;;) {
		if (d->done) return XTC_OK;
		if (!d->first && !FindNextFileA(d->h, &d->fd)) { d->done = 1; return XTC_OK; }
		d->first = 0;
		if (strcmp(d->fd.cFileName, ".") == 0 ||
		    strcmp(d->fd.cFileName, "..") == 0)
			continue;
		*out_name = d->fd.cFileName;
		return XTC_OK;
	}
}

void
xtc_fs_dir_close(xtc_fs_dir_t *d)
{
	if (d == NULL) return;
	if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
	__os_free(d);
}

/* The negative errno of an xtc_fs result on Windows, where the CRT and
 * Win32 errors are already folded into XTC_E_* codes. */
static int
ns_errno(int rc)
{
	switch (rc) {
	case XTC_OK:		return 0;
	case XTC_E_NOTFOUND:	return -ENOENT;
	case XTC_E_INVAL:	return -EINVAL;
	case XTC_E_NOMEM:	return -ENOMEM;
	default:		return -EIO;
	}
}

/* ---- one namespace op, synchronously (xtc_aio's offload and sim) ---- */

static int
ns_name_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/*
 * Read the directory ns->path into ns->names: every name but "." and
 * "..", sorted bytewise, so a reader sees one order on every platform
 * and file system (and a simulated run replays).  Returns the count, or
 * a negative errno.
 */
static int
ns_dirread(struct __xtc_fs_ns *ns)
{
	xtc_fs_dir_t *d = NULL;
	const char *name;
	char **v = NULL, **nv, *out, *o;
	size_t n = 0, cap = 0, total = 0, i, k, len;
	int rc;

	ns->names = NULL;
	ns->n_names = 0;
	if ((rc = xtc_fs_dir_open(ns->path, &d)) != XTC_OK)
		return rc == XTC_E_NOTFOUND ? -ENOENT :
		    rc == XTC_E_NOMEM ? -ENOMEM : -EIO;
	for (;;) {
		if ((rc = xtc_fs_dir_next(d, &name)) != XTC_OK) {
			rc = -EIO;
			goto out;
		}
		if (name == NULL)
			break;
		if (n == cap) {
			cap = cap != 0 ? cap * 2 : 16;
			if (__os_realloc(v, cap * sizeof *v, (void **)&nv) !=
			    XTC_OK) {
				rc = -ENOMEM;
				goto out;
			}
			v = nv;
		}
		if (__os_strdup(name, &v[n]) != XTC_OK) {
			rc = -ENOMEM;
			goto out;
		}
		total += strlen(name) + 1;
		n++;
	}
	rc = 0;
	if (n == 0)
		goto out;
	qsort(v, n, sizeof *v, ns_name_cmp);
	if (__os_malloc(total, (void **)&out) != XTC_OK) {
		rc = -ENOMEM;
		goto out;
	}
	/* A rename during the read can show readdir one name twice:
	 * sorted, the copies are neighbours, and the block holds one. */
	for (o = out, k = 0, i = 0; i < n; i++) {
		if (i > 0 && strcmp(v[i], v[i - 1]) == 0)
			continue;
		len = strlen(v[i]) + 1;
		memcpy(o, v[i], len);
		o += len;
		k++;
	}
	ns->names = out;
	ns->n_names = (int)k;
	rc = (int)k;
out:
	for (i = 0; i < n; i++)
		__os_free(v[i]);
	if (v != NULL)
		__os_free(v);
	xtc_fs_dir_close(d);
	return rc;
}

/*
 * PUBLIC: int __xtc_fs_ns_exec __P((struct __xtc_fs_ns *));
 */
int
__xtc_fs_ns_exec(struct __xtc_fs_ns *ns)
{
	DWORD attr;
	int fd, rc;

	switch (ns->op) {
	case __XTC_FS_NS_OPEN:
		/* "created" is only read by the sim backend, POSIX-only. */
		attr = GetFileAttributesA(ns->path);
		ns->created = (ns->flags & XTC_FS_CREATE) != 0 &&
		    attr == INVALID_FILE_ATTRIBUTES;
		rc = xtc_fs_open(ns->path, ns->flags, &fd);
		/* xtc_fs_open's NOFOLLOW refusal is the POSIX ELOOP here; the
		 * open checked the handle it opened, so a reparse point it
		 * refused is the one it would have followed. */
		if (rc == XTC_E_INVAL && (ns->flags & XTC_FS_NOFOLLOW) != 0 &&
		    (ns->flags & XTC_FS_EXCL) == 0)
			return -ELOOP;
		return rc == XTC_OK ? fd : ns_errno(rc);
	case __XTC_FS_NS_STAT:
		rc = (ns->flags & XTC_FS_NOFOLLOW) != 0 ?
		    xtc_fs_lstat(ns->path, ns->out) :
		    xtc_fs_stat(ns->path, ns->out);
		return ns_errno(rc);
	case __XTC_FS_NS_RENAME:
		return ns_errno(xtc_fs_rename(ns->path, ns->path2));
	case __XTC_FS_NS_UNLINK:
		return ns_errno(xtc_fs_unlink(ns->path));
	case __XTC_FS_NS_DIRREAD:
		return ns_dirread(ns);
	default:
		return -EINVAL;
	}
}

/* ---- direct I/O alignment (Windows) ----
 * NB: FILE_FLAG_NO_BUFFERING requires CreateFile and does not compose
 * with the CRT _open() fd path used above, so XTC_FS_DIRECT is not yet
 * honored on Windows (the open is buffered).  These helpers exist for
 * link parity and report the NTFS sector granularity. */
/* PUBLIC: int __xtc_dio_is_direct __P((int)); */
int __xtc_dio_is_direct(int fd) { (void)fd; return 0; }

int
xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len)
{
	(void)fd;
	if (mem) *mem = 4096;
	if (off) *off = 4096;
	if (len) *len = 4096;
	return XTC_OK;
}

int
xtc_fs_dio_alloc(int fd, size_t size, void **out)
{
	size_t rounded = (size + 4095) & ~(size_t)4095;
	void *p = NULL;
	int rc;
	(void)fd;
	if (out == NULL) return XTC_E_INVAL;
	if (rounded == 0) rounded = 4096;
	if ((rc = __os_aligned_alloc(4096, rounded, &p)) != XTC_OK) return rc;
	*out = p;
	return XTC_OK;
}

void xtc_fs_dio_free(void *p) { __os_aligned_free(p); }

#else
/* ========================== POSIX ================================= */

#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>

#define FS_RETRY(expr, rc) do {                                  \
	for (;;) {                                               \
		(rc) = (expr);                                   \
		if ((rc) >= 0 || (errno != EINTR && errno != EAGAIN)) break; \
	}                                                        \
} while (0)

/* open(2) retries EINTR only: an O_NONBLOCK open that fails EAGAIN (a
 * file under a conflicting lease) must reach the caller, not spin. */
#define FS_OPEN_RETRY(expr, fd) do {                             \
	for (;;) {                                               \
		(fd) = (expr);                                   \
		if ((fd) >= 0 || errno != EINTR) break;          \
	}                                                        \
} while (0)

struct xtc_fs_dir { DIR *dp; };

#if defined(XTC_DIAGNOSTIC)
void __xtc_dio_register(int fd);
void __xtc_dio_unregister(int fd);
#endif

static int
err_map(int e)
{
	return __os_errno_map(e);
}

/*
 * An open's error.  O_NOFOLLOW on a symlink fails ELOOP (Linux, illumos,
 * macOS) or EMLINK (FreeBSD, NetBSD), both of which __os_errno_map folds
 * to XTC_E_IO; report XTC_E_INVAL, "not this kind of file", instead.
 */
static int
open_err(int e, uint32_t flags)
{
	if ((flags & XTC_FS_NOFOLLOW) != 0 && (e == ELOOP || e == EMLINK))
		return XTC_E_INVAL;
	return err_map(e);
}

/*
 * PUBLIC: int __xtc_fs_oflags __P((uint32_t));
 *
 * The open(2) flags of a set of XTC_FS_* flags.  Shared with xtc_aio_open,
 * which hands them to IORING_OP_OPENAT.
 */
int
__xtc_fs_oflags(uint32_t flags)
{
	int oflags = 0;

	if ((flags & XTC_FS_READ) && (flags & XTC_FS_WRITE))
		oflags |= O_RDWR;
	else if (flags & XTC_FS_WRITE)
		oflags |= O_WRONLY;
	else
		oflags |= O_RDONLY;
	if (flags & XTC_FS_CREATE) oflags |= O_CREAT;
	if (flags & XTC_FS_TRUNC)  oflags |= O_TRUNC;
	if (flags & XTC_FS_APPEND) oflags |= O_APPEND;
	if (flags & XTC_FS_EXCL)   oflags |= O_EXCL;
#if defined(O_DIRECT)
	if (flags & XTC_FS_DIRECT) oflags |= O_DIRECT;   /* Linux, *BSD, illumos */
#endif
	if (flags & XTC_FS_NOFOLLOW)
		oflags |= O_NOFOLLOW;
	if (flags & XTC_FS_NONBLOCK)
		oflags |= O_NONBLOCK;
	return oflags;
}

/*
 * PUBLIC: void __xtc_fs_opened __P((int, uint32_t));
 *
 * What xtc_fs_open does to a descriptor after the open itself, however
 * the open was made (open(2), or IORING_OP_OPENAT for xtc_aio_open).
 */
void
__xtc_fs_opened(int fd, uint32_t flags)
{
	/* NONBLOCK is for the open: a FIFO's open returns at once instead of
	 * waiting for a writer.  The caller's reads and writes keep their
	 * usual blocking meaning, so clear it again. */
	if ((flags & XTC_FS_NONBLOCK) != 0)
		(void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	if (flags & XTC_FS_DIRECT) {
#if defined(__APPLE__)
		/* Darwin has no O_DIRECT; F_NOCACHE bypasses the unified
		 * buffer cache for this descriptor. */
		(void)fcntl(fd, F_NOCACHE, 1);
#elif !defined(O_DIRECT) && defined(DIRECTIO_ON)
		/* illumos without O_DIRECT: directio() per fd. */
		(void)directio(fd, DIRECTIO_ON);
#endif
#if defined(XTC_DIAGNOSTIC)
		__xtc_dio_register(fd);
#endif
	}
}

int
xtc_fs_open(const char *path, uint32_t flags, int *out_fd)
{
	int fd;
	if (path == NULL || out_fd == NULL)
		return XTC_E_INVAL;
	FS_OPEN_RETRY(open(path, __xtc_fs_oflags(flags), 0644), fd);    /* XTC_BLOCKING_OK: blocking fs helper */
	if (fd < 0)
		return open_err(errno, flags);
	__xtc_fs_opened(fd, flags);
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_fs_close(int fd)
{
	int rc;
#if defined(XTC_DIAGNOSTIC)
	__xtc_dio_unregister(fd);
#endif
	FS_RETRY(close(fd), rc);                   /* XTC_BLOCKING_OK */
	return rc == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_pread(int fd, void *buf, size_t n, int64_t off, size_t *out_done)
{
	size_t done = 0;
	if (out_done) *out_done = 0;
	while (done < n) {
		ssize_t r = pread(fd, (char *)buf + done, n - done,  /* XTC_BLOCKING_OK */
		    (off_t)off + (off_t)done);
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			return err_map(errno);
		}
		if (r == 0) break;                 /* end of file */
		done += (size_t)r;
	}
	if (out_done) *out_done = done;
	return XTC_OK;
}

int
xtc_fs_pwrite(int fd, const void *buf, size_t n, int64_t off, size_t *out_done)
{
	size_t done = 0;
	if (out_done) *out_done = 0;
	while (done < n) {
		ssize_t w = pwrite(fd, (const char *)buf + done, n - done,  /* XTC_BLOCKING_OK */
		    (off_t)off + (off_t)done);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			return err_map(errno);
		}
		if (w == 0) return XTC_E_IO;
		done += (size_t)w;
	}
	if (out_done) *out_done = done;
	return XTC_OK;
}

int
xtc_fs_fsync(int fd)
{
	int rc;
#if defined(F_FULLFSYNC)
	rc = fcntl(fd, F_FULLFSYNC, 0);   /* macOS: true platter flush */
	if (rc != 0)
		FS_RETRY(fsync(fd), rc);  /* XTC_BLOCKING_OK */
#else
	FS_RETRY(fsync(fd), rc);          /* XTC_BLOCKING_OK */
#endif
	return rc == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_fdatasync(int fd)
{
	int rc;
#if defined(__APPLE__)
	FS_RETRY(fsync(fd), rc);          /* macOS has no fdatasync */ /* XTC_BLOCKING_OK */
#else
	FS_RETRY(fdatasync(fd), rc);      /* XTC_BLOCKING_OK */
#endif
	return rc == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_ftruncate(int fd, int64_t len)
{
	int rc;
	FS_RETRY(ftruncate(fd, (off_t)len), rc);   /* XTC_BLOCKING_OK */
	return rc == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_fsize(int fd, int64_t *out_size)
{
	struct stat st;
	if (out_size == NULL) return XTC_E_INVAL;
	if (fstat(fd, &st) != 0) return err_map(errno);
	*out_size = (int64_t)st.st_size;
	return XTC_OK;
}

/* The xtc_fs_stat_t of a stat(2) result, written into the caller's
 * sized struct. */
static int
__xtc_fs_stat_out(const struct stat *st, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full;

	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.bytes = (int64_t)st->st_size;
#if defined(__APPLE__)
	full.mtime_ns = (int64_t)st->st_mtimespec.tv_sec * 1000000000LL +
	    st->st_mtimespec.tv_nsec;
#elif defined(st_mtime)
	full.mtime_ns =
	    (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#else
	full.mtime_ns = (int64_t)st->st_mtime * 1000000000LL;
#endif
	full.is_dir = S_ISDIR(st->st_mode) ? 1 : 0;
	full.kind = S_ISREG(st->st_mode) ? XTC_FS_KIND_REGULAR :
	    S_ISDIR(st->st_mode)         ? XTC_FS_KIND_DIR :
	    S_ISLNK(st->st_mode)         ? XTC_FS_KIND_SYMLINK :
	                                   XTC_FS_KIND_OTHER;
	return __xtc_sized_out(uout, &full, sizeof full);
}

int
xtc_fs_stat(const char *path, xtc_fs_stat_t *uout)
{
	struct stat st;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (stat(path, &st) != 0)
		return err_map(errno);
	return __xtc_fs_stat_out(&st, uout);
}

int
xtc_fs_lstat(const char *path, xtc_fs_stat_t *uout)
{
	struct stat st;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (lstat(path, &st) != 0)
		return err_map(errno);
	return __xtc_fs_stat_out(&st, uout);
}

int
xtc_fs_fstat(int fd, xtc_fs_stat_t *uout)
{
	struct stat st;
	if (fd < 0 || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (fstat(fd, &st) != 0)
		return err_map(errno);
	return __xtc_fs_stat_out(&st, uout);
}

int
xtc_fs_exists(const char *path)
{
	return path != NULL && access(path, F_OK) == 0;
}

int
xtc_fs_unlink(const char *path)
{
	if (unlink(path) == 0) return XTC_OK;
	return err_map(errno);
}

int
xtc_fs_rename(const char *from, const char *to)
{
	return rename(from, to) == 0 ? XTC_OK : err_map(errno);   /* atomic on POSIX */
}

int
xtc_fs_mkdir(const char *path)
{
	return mkdir(path, 0755) == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_rmdir(const char *path)
{
	return rmdir(path) == 0 ? XTC_OK : err_map(errno);
}

int
xtc_fs_tmpdir(char *buf, size_t cap)
{
	char env[1024];
	const char *d = "/tmp";
	size_t n;
	if (buf == NULL || cap == 0) return XTC_E_INVAL;
	/*
	 * Read through the GUARDED wrapper (__os_env_get), never raw getenv:
	 * the environment is ambient host state, so a sim-reachable read
	 * makes a run depend on how the process was launched rather than on
	 * the seed.  The guard traps that; raw getenv silently bypassed it.
	 */
	if (__os_env_get("TMPDIR", env, sizeof env) == XTC_OK && env[0] != '\0')
		d = env;
	else if (__os_env_get("TMP", env, sizeof env) == XTC_OK &&
	    env[0] != '\0')
		d = env;
	else if (__os_env_get("TEMP", env, sizeof env) == XTC_OK &&
	    env[0] != '\0')
		d = env;
	n = strlen(d);
	/* __os_env_get truncates silently; a truncated directory would be the
	 * WRONG path, so refuse rather than return it. */
	if (d == env && n == sizeof env - 1) return XTC_E_RANGE;
	while (n > 1 && d[n - 1] == '/') n--;     /* trim trailing slash */
	if (n + 1 > cap) return XTC_E_RANGE;
	memcpy(buf, d, n);
	buf[n] = '\0';
	return XTC_OK;
}

int
xtc_fs_mkstemp(char *tmpl, int *out_fd)
{
	int fd;
	if (tmpl == NULL || out_fd == NULL) return XTC_E_INVAL;
	fd = mkstemp(tmpl);                        /* XTC_BLOCKING_OK */
	if (fd < 0) return err_map(errno);
	*out_fd = fd;
	return XTC_OK;
}

int
xtc_fs_dir_open(const char *path, xtc_fs_dir_t **out)
{
	xtc_fs_dir_t *d;
	if (path == NULL || out == NULL) return XTC_E_INVAL;
	if (__os_calloc(1, sizeof *d, (void **)&d) != XTC_OK) return XTC_E_NOMEM;
	d->dp = opendir(path);
	if (d->dp == NULL) {
		int e = errno;
		__os_free(d);
		return err_map(e);
	}
	*out = d;
	return XTC_OK;
}

int
xtc_fs_dir_next(xtc_fs_dir_t *d, const char **out_name)
{
	struct dirent *de;
	if (d == NULL || out_name == NULL) return XTC_E_INVAL;
	*out_name = NULL;
	for (;;) {
		errno = 0;
		de = readdir(d->dp);
		if (de == NULL)
			return errno == 0 ? XTC_OK : err_map(errno);
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		*out_name = de->d_name;
		return XTC_OK;
	}
}

void
xtc_fs_dir_close(xtc_fs_dir_t *d)
{
	if (d == NULL) return;
	if (d->dp != NULL) (void)closedir(d->dp);
	__os_free(d);
}

/* ---- one namespace op, synchronously (xtc_aio's offload and sim) ---- */

static int
ns_name_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/*
 * Read the directory ns->path into ns->names: every name but "." and
 * "..", sorted bytewise, so a reader sees one order on every platform
 * and file system (and a simulated run replays).  Returns the count, or
 * a negative errno.
 */
static int
ns_dirread(struct __xtc_fs_ns *ns)
{
	xtc_fs_dir_t *d = NULL;
	const char *name;
	char **v = NULL, **nv, *out, *o;
	size_t n = 0, cap = 0, total = 0, i, k, len;
	int rc;

	ns->names = NULL;
	ns->n_names = 0;
	if ((rc = xtc_fs_dir_open(ns->path, &d)) != XTC_OK)
		return rc == XTC_E_NOTFOUND ? -ENOENT :
		    rc == XTC_E_NOMEM ? -ENOMEM : -EIO;
	for (;;) {
		if ((rc = xtc_fs_dir_next(d, &name)) != XTC_OK) {
			rc = -EIO;
			goto out;
		}
		if (name == NULL)
			break;
		if (n == cap) {
			cap = cap != 0 ? cap * 2 : 16;
			if (__os_realloc(v, cap * sizeof *v, (void **)&nv) !=
			    XTC_OK) {
				rc = -ENOMEM;
				goto out;
			}
			v = nv;
		}
		if (__os_strdup(name, &v[n]) != XTC_OK) {
			rc = -ENOMEM;
			goto out;
		}
		total += strlen(name) + 1;
		n++;
	}
	rc = 0;
	if (n == 0)
		goto out;
	qsort(v, n, sizeof *v, ns_name_cmp);
	if (__os_malloc(total, (void **)&out) != XTC_OK) {
		rc = -ENOMEM;
		goto out;
	}
	/* A rename during the read can show readdir one name twice:
	 * sorted, the copies are neighbours, and the block holds one. */
	for (o = out, k = 0, i = 0; i < n; i++) {
		if (i > 0 && strcmp(v[i], v[i - 1]) == 0)
			continue;
		len = strlen(v[i]) + 1;
		memcpy(o, v[i], len);
		o += len;
		k++;
	}
	ns->names = out;
	ns->n_names = (int)k;
	rc = (int)k;
out:
	for (i = 0; i < n; i++)
		__os_free(v[i]);
	if (v != NULL)
		__os_free(v);
	xtc_fs_dir_close(d);
	return rc;
}

/*
 * PUBLIC: int __xtc_fs_ns_exec __P((struct __xtc_fs_ns *));
 */
int
__xtc_fs_ns_exec(struct __xtc_fs_ns *ns)
{
	struct stat st;
	int fd, rc, oflags;

	switch (ns->op) {
	case __XTC_FS_NS_OPEN:
		oflags = __xtc_fs_oflags(ns->flags);
		ns->created = 0;
		if (__xtc_sim_active() && (ns->flags & XTC_FS_CREATE) != 0 &&
		    (ns->flags & XTC_FS_EXCL) == 0) {
			/* The namespace crash model needs to know whether
			 * the open created the file: O_EXCL first, then the
			 * plain open (a dangling symlink fails O_EXCL with
			 * EEXIST, then the open without O_CREAT with ENOENT,
			 * and the plain open creates its target). */
			FS_OPEN_RETRY(open(ns->path, oflags | O_EXCL, 0644), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
			if (fd >= 0)
				ns->created = 1;
			else if (errno == EEXIST)
				FS_OPEN_RETRY(open(ns->path, oflags & ~O_CREAT, 0644), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
			if (fd < 0 && errno == ENOENT) {
				FS_OPEN_RETRY(open(ns->path, oflags, 0644), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
				ns->created = fd >= 0;
			}
		} else {
			FS_OPEN_RETRY(open(ns->path, oflags, 0644), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
			if (fd >= 0 && (ns->flags & XTC_FS_CREATE) != 0)
				ns->created = 1;
		}
		if (fd < 0)
			return (ns->flags & XTC_FS_NOFOLLOW) != 0 &&
			    errno == EMLINK ? -ELOOP : -errno;
		__xtc_fs_opened(fd, ns->flags);
		return fd;
	case __XTC_FS_NS_STAT:
		rc = (ns->flags & XTC_FS_NOFOLLOW) != 0 ?
		    lstat(ns->path, &st) : stat(ns->path, &st);
		if (rc != 0)
			return -errno;
		(void)__xtc_fs_stat_out(&st, ns->out);
		return 0;
	case __XTC_FS_NS_RENAME:
		return rename(ns->path, ns->path2) == 0 ? 0 : -errno;
	case __XTC_FS_NS_UNLINK:
		return unlink(ns->path) == 0 ? 0 : -errno;
	case __XTC_FS_NS_DIRREAD:
		return ns_dirread(ns);
	default:
		return -EINVAL;
	}
}

/* ---- direct I/O alignment (POSIX) ---- */

#if defined(XTC_DIAGNOSTIC)
/* Diagnostic-only registry of fds opened XTC_FS_DIRECT, so the aio
 * alignment assert works even where direct mode is not queryable from
 * the kernel (Darwin F_NOCACHE).  Small, mutex-guarded, debug-build. */
#include <pthread.h>
#define DIO_REG_MAX 1024
static int             g_dio_reg[DIO_REG_MAX];
static int             g_dio_reg_n;
static pthread_mutex_t g_dio_reg_lock = PTHREAD_MUTEX_INITIALIZER;
/* Taken from fibers (xtc_aio's alignment check, xtc_fs_open): hold the
 * preemption-unsafe bracket across it, as __os_mutex_lock does, so an
 * involuntary tick cannot strand the holder while a loop-mate on this
 * thread blocks on the lock.  Forward-declared to keep L0 off the
 * preemption header (see os_mutex.c). */
void __xtc_unsafe_enter(void);
void __xtc_unsafe_leave(void);
#define DIO_REG_LOCK()   do { __xtc_unsafe_enter(); \
	(void)pthread_mutex_lock(&g_dio_reg_lock); } while (0)
#define DIO_REG_UNLOCK() do { \
	(void)pthread_mutex_unlock(&g_dio_reg_lock); \
	__xtc_unsafe_leave(); } while (0)

void
__xtc_dio_register(int fd)
{
	DIO_REG_LOCK();
	if (g_dio_reg_n < DIO_REG_MAX)
		g_dio_reg[g_dio_reg_n++] = fd;
	DIO_REG_UNLOCK();
}

void
__xtc_dio_unregister(int fd)
{
	int i;
	DIO_REG_LOCK();
	for (i = 0; i < g_dio_reg_n; i++)
		if (g_dio_reg[i] == fd) {
			g_dio_reg[i] = g_dio_reg[--g_dio_reg_n];
			break;
		}
	DIO_REG_UNLOCK();
}

static int
dio_registered(int fd)
{
	int i, hit = 0;
	DIO_REG_LOCK();
	for (i = 0; i < g_dio_reg_n; i++)
		if (g_dio_reg[i] == fd) { hit = 1; break; }
	DIO_REG_UNLOCK();
	return hit;
}
#endif /* XTC_DIAGNOSTIC */

/*
 * PUBLIC: int __xtc_dio_is_direct __P((int));
 *
 * O_DIRECT is queryable via F_GETFL on Linux and BSD; Darwin F_NOCACHE is
 * not, so a DIAGNOSTIC build also consults the registry populated by
 * xtc_fs_open(XTC_FS_DIRECT).
 */
int
__xtc_dio_is_direct(int fd)
{
#if defined(XTC_DIAGNOSTIC)
	if (dio_registered(fd)) return 1;
#endif
#if defined(O_DIRECT)
	{
		int fl = fcntl(fd, F_GETFL);
		return (fl >= 0 && (fl & O_DIRECT)) ? 1 : 0;
	}
#else
	(void)fd;
	return 0;
#endif
}

int
xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len)
{
	size_t a = 4096;   /* conservative; accepted by every common device */
#if defined(__linux__) && defined(STATX_DIO_ALIGN)
	struct statx stx;
	if (statx(fd, "", AT_EMPTY_PATH, STATX_DIO_ALIGN, &stx) == 0 &&
	    (stx.stx_mask & STATX_DIO_ALIGN) != 0 &&
	    stx.stx_dio_offset_align != 0) {
		size_t o = (size_t)stx.stx_dio_offset_align;
		size_t m = (size_t)stx.stx_dio_mem_align;
		if (mem) *mem = m ? m : o;
		if (off) *off = o;
		if (len) *len = o;
		return XTC_OK;
	}
#else
	(void)fd;
#endif
	if (mem) *mem = a;
	if (off) *off = a;
	if (len) *len = a;
	return XTC_OK;
}

int
xtc_fs_dio_alloc(int fd, size_t size, void **out)
{
	size_t mem = 4096, len = 4096, rounded;
	void *p = NULL;
	int rc;
	if (out == NULL) return XTC_E_INVAL;
	(void)xtc_fs_dio_align(fd, &mem, NULL, &len);
	rounded = (size + len - 1) & ~(len - 1);
	if (rounded == 0) rounded = len;
	if ((rc = __os_aligned_alloc(mem, rounded, &p)) != XTC_OK) return rc;
	*out = p;
	return XTC_OK;
}

void
xtc_fs_dio_free(void *p)
{
	__os_aligned_free(p);
}

#endif /* _WIN32 vs POSIX */
