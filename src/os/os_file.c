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

/*
 * Direct I/O lives behind each platform's extension visibility.  glibc
 * declares O_DIRECT, statx() and STATX_DIOALIGN only under __USE_GNU, and
 * xtc_int.h asks for _XOPEN_SOURCE 700 plus _DEFAULT_SOURCE, neither of
 * which sets it: without this every `#if defined(O_DIRECT)` below is false
 * and XTC_FS_DIRECT silently opens a buffered descriptor.  NB: this must
 * precede every system header, so it precedes xtc_int.h too.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* expose fcntl(F_NOCACHE) for direct I/O */
#endif

#include "xtc_int.h"
#include "xtc_fs.h"
#include "os_errno.h"
#include "os_sharp.h"   /* __os_env_get: the determinism-guarded env read */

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
	/* Not inherited by a spawned child, as every socket already is: a
	 * CRT _open handle IS inheritable unless asked otherwise, so a
	 * CreateProcess with bInheritHandles TRUE handed the child every
	 * open file.  A caller that wants inheritance clears the flag with
	 * SetHandleInformation after the open. */
	oflags |= _O_NOINHERIT;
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

/*
 * The nanoseconds since the Unix epoch of a FILETIME, which counts
 * 100 ns ticks from 1601-01-01.  A file system that records no time
 * leaves the FILETIME zero; report 0 rather than a negative time.
 */
#define WIN_FT_EPOCH_DELTA 116444736000000000ULL
static int64_t
win_ft_ns(const FILETIME *ft)
{
	uint64_t t = ((uint64_t)ft->dwHighDateTime << 32) | ft->dwLowDateTime;

	if (t <= WIN_FT_EPOCH_DELTA)
		return 0;
	return (int64_t)(t - WIN_FT_EPOCH_DELTA) * 100;
}

/*
 * The 100 ns modification time of a path, or -1 if it has none.  The
 * attributes alone would be the time of the NAME, not of what it points
 * at, so a reparse point is followed through a read-attributes handle
 * instead, keeping the time in step with the size and kind _stat64
 * reports (it follows the link too).  BACKUP_SEMANTICS so a directory
 * also opens.
 */
static int64_t
win_path_mtime_ns(const char *path)
{
	WIN32_FILE_ATTRIBUTE_DATA ad;
	BY_HANDLE_FILE_INFORMATION bi;
	int64_t ns;
	HANDLE h;

	if (!GetFileAttributesExA(path, GetFileExInfoStandard, &ad))
		return -1;
	if ((ad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
		return win_ft_ns(&ad.ftLastWriteTime);
	h = CreateFileA(path, FILE_READ_ATTRIBUTES,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	ns = GetFileInformationByHandle(h, &bi) ?
	    win_ft_ns(&bi.ftLastWriteTime) : -1;
	(void)CloseHandle(h);
	return ns;
}

int
xtc_fs_stat(const char *path, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full, *out = &full;
	struct __stat64 st;
	int64_t mtime_ns;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout)) return XTC_E_INVAL;
	full.size = sizeof full;
	if (_stat64(path, &st) != 0)
		return errno == ENOENT ? XTC_E_NOTFOUND : XTC_E_IO;
	out->bytes = (int64_t)st.st_size;
	/* The CRT's st_mtime is whole seconds, which is too coarse for a
	 * cache keyed on (size, mtime): two writes one second apart look
	 * alike.  Prefer the FILETIME, which is 100 ns; only a path with
	 * none falls back to st_mtime. */
	mtime_ns = win_path_mtime_ns(path);
	out->mtime_ns = mtime_ns >= 0 ? mtime_ns :
	    (int64_t)st.st_mtime * 1000000000LL;
	out->is_dir = (st.st_mode & _S_IFDIR) ? 1 : 0;
	return __xtc_sized_out(uout, &full, sizeof full);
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
	fd = _open(tmpl, _O_BINARY | _O_RDWR | _O_CREAT | _O_EXCL |
	    _O_NOINHERIT, _S_IREAD | _S_IWRITE);   /* not inherited: see xtc_fs_open */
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

/* Offsets are int64_t here and cast to off_t for the system call. */
_Static_assert(sizeof(off_t) == 8,
    "libxtc needs a 64-bit off_t: build with -D_FILE_OFFSET_BITS=64");

#define FS_RETRY(expr, rc) do {                                  \
	for (;;) {                                               \
		(rc) = (expr);                                   \
		if ((rc) >= 0 || (errno != EINTR && errno != EAGAIN)) break; \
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

int
xtc_fs_open(const char *path, uint32_t flags, int *out_fd)
{
	/* Every descriptor is close-on-exec, as every socket already is
	 * (xtc_net_setnonblock): a caller that spawns a child while a file
	 * is open otherwise hands that child a read or write descriptor it
	 * has no business holding, and keeps an unlinked file's blocks
	 * allocated for as long as the child lives.  There is no flag to
	 * opt out; a caller that wants a child to inherit a descriptor
	 * clears FD_CLOEXEC with fcntl(2) after the open. */
	int oflags = O_CLOEXEC, fd;
	if (path == NULL || out_fd == NULL)
		return XTC_E_INVAL;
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
	FS_RETRY(open(path, oflags, 0644), fd);    /* XTC_BLOCKING_OK: blocking fs helper */
	if (fd < 0)
		return err_map(errno);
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

int
xtc_fs_stat(const char *path, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full, *out = &full;
	struct stat st;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout)) return XTC_E_INVAL;
	full.size = sizeof full;
	if (stat(path, &st) != 0) return err_map(errno);
	out->bytes = (int64_t)st.st_size;
#if defined(__APPLE__)
	out->mtime_ns = (int64_t)st.st_mtimespec.tv_sec * 1000000000LL +
	    st.st_mtimespec.tv_nsec;
#elif defined(st_mtime)
	out->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL +
	    st.st_mtim.tv_nsec;
#else
	out->mtime_ns = (int64_t)st.st_mtime * 1000000000LL;
#endif
	out->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
	return __xtc_sized_out(uout, &full, sizeof full);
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

#if !defined(XTC_HAVE_MKOSTEMP)
/*
 * mkostemp(tmpl, O_CLOEXEC) where the platform's headers do not declare
 * it: macOS, whose SDK declares no mkostemp under any feature macro
 * (macOS 15, arm64 and x86-64), so configure answers no there.  glibc,
 * musl, FreeBSD and illumos all declare it and never take this path.
 *
 * mkstemp followed by fcntl(FD_CLOEXEC) is not a substitute: a fork +
 * exec on another thread between the two calls inherits the descriptor.
 * So the name is generated here and opened O_CREAT | O_EXCL | O_CLOEXEC,
 * which creates the file and sets the flag in one call, as mkostemp
 * does.  The rules are mkstemp's: the template must end in at least six
 * 'X's, which are rewritten in place (on success, the name opened; on
 * failure, unspecified), the file is created mode 0600, and a name that
 * exists already is retried with another.
 *
 * The suffix comes from __os_rand_u64, the per-thread generator.  The
 * name only has to be unlikely to exist: O_EXCL, not the name, is what
 * makes the open safe (it also refuses a symlink planted at the name),
 * so a collision, including a forked child drawing its parent's next
 * names from the inherited state, costs a retry.  Returns the
 * descriptor, or -1 with errno set.
 */
static int
mkstemp_cloexec(char *tmpl)
{
	static const char abc[] =
	    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	size_t len = strlen(tmpl), nx = 0, i, k;
	uint64_t r = 0;
	int fd, tries;

	while (nx < len && tmpl[len - 1 - nx] == 'X')
		nx++;
	if (nx < 6) {
		errno = EINVAL;
		return -1;
	}
	/* 62^6 names at least; the bound only stops a directory that
	 * refuses every one of them. */
	for (tries = 0; tries < 100; tries++) {
		/* One draw yields ten characters: 62^10 < 2^64. */
		for (i = len - nx, k = 0; i < len; i++, k++) {
			if (k % 10 == 0)
				r = __os_rand_u64();
			tmpl[i] = abc[r % (sizeof abc - 1)];
			r /= sizeof abc - 1;
		}
		FS_RETRY(open(tmpl, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
		    0600), fd);                          /* XTC_BLOCKING_OK */
		if (fd >= 0 || errno != EEXIST)
			return fd;
	}
	errno = EEXIST;
	return -1;
}
#endif

int
xtc_fs_mkstemp(char *tmpl, int *out_fd)
{
	int fd;
	if (tmpl == NULL || out_fd == NULL) return XTC_E_INVAL;
#if defined(XTC_HAVE_MKOSTEMP)
	fd = mkostemp(tmpl, O_CLOEXEC);            /* XTC_BLOCKING_OK */
#else
	fd = mkstemp_cloexec(tmpl);
#endif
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

/*
 * The alignment a direct transfer on fd must meet.
 *
 * Linux 6.1 and later report it per file through statx(STATX_DIOALIGN);
 * where the kernel is older, the file system does not report it, or the
 * libc header predates the constant (musl 1.2.5 has neither STATX_DIOALIGN
 * nor the stx_dio_* members), fall back to 4096, which every common device
 * accepts.  A fallback can only over-align, never under-align, except on a
 * device whose own requirement exceeds 4096 -- there the kernel refuses the
 * transfer with EINVAL rather than corrupting it.
 *
 * NB: the kernel's memory alignment can be smaller than a pointer (ext4 and
 * XFS on a 512-byte-logical NVMe report 4), and an alignment that small is
 * no use to a caller: both xtc_fs_dio_alloc and xtc_aligned_alloc refuse
 * anything under sizeof(void *), as C11 aligned_alloc does.  Report at
 * least that, since a stricter alignment always satisfies a looser one.
 */
int
xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len)
{
	size_t a = 4096;   /* conservative; accepted by every common device */
#if defined(__linux__) && defined(STATX_DIOALIGN)
	struct statx stx;
	if (statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &stx) == 0 &&
	    (stx.stx_mask & STATX_DIOALIGN) != 0 &&
	    stx.stx_dio_offset_align != 0) {
		size_t o = (size_t)stx.stx_dio_offset_align;
		size_t m = (size_t)stx.stx_dio_mem_align;
		if (m < sizeof(void *)) m = sizeof(void *);
		if (mem) *mem = m;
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
