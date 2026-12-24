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
#include "fs_int.h"     /* __xtc_fs_ns: xtc_aio's namespace ops */
#include "os_errno.h"
#include "os_sharp.h"   /* __os_env_get: the determinism-guarded env read */
#include "sim_int.h"    /* __xtc_sim_active */
#include "xtc_dst_inject.h" /* planted bug 255 (no-op in prod) */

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
 * PUBLIC: int xtc_fs_set_direct __P((int, int));
 * PUBLIC: int xtc_fs_fadvise __P((int, int64_t, int64_t, int));
 * PUBLIC: int xtc_fs_stat __P((const char *, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_lstat __P((const char *, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_fstat __P((int, xtc_fs_stat_t *));
 * PUBLIC: int xtc_fs_exists __P((const char *));
 * PUBLIC: int xtc_fs_unlink __P((const char *));
 * PUBLIC: int xtc_fs_rename __P((const char *, const char *));
 * PUBLIC: int xtc_fs_mkdir __P((const char *));
 * PUBLIC: int xtc_fs_mkdir_mode __P((const char *, unsigned));
 * PUBLIC: int xtc_fs_rmdir __P((const char *));
 * PUBLIC: int xtc_fs_sync_dir __P((const char *));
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
#include <sddl.h>       /* the private-directory DACL (xtc_fs_mkdir_mode) */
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
 * The wide form of a path, in the caller's buffer.  Every other Win32
 * call in this file is the ANSI one, so the conversion is through the
 * ANSI code page: a path xtc_fs_open accepts is a path the wide-only
 * calls below (the rename, the mode-setting mkdir) accept too.
 * Returns the length in WCHARs including the terminator, or 0.
 */
static int
win_widen(const char *path, WCHAR *buf, int cap)
{
	return MultiByteToWideChar(CP_ACP, 0, path, -1, buf, cap);
}

/*
 * Open a file and wrap it in a CRT descriptor.  CreateFile rather than
 * the CRT's _open for two reasons the contract needs:
 *
 *   FILE_SHARE_DELETE, which no _open or _sopen share mode offers
 *   (_SH_DENYNO is FILE_SHARE_READ | FILE_SHARE_WRITE).  Without it a
 *   reader of a file holds off every rename over it and every unlink of
 *   it, so a writer's atomic replace fails with a sharing violation for
 *   as long as any CRT fopen reader is open -- the POSIX behaviour
 *   callers expect, and what xtc_fs_rename's POSIX semantics need from
 *   the other side.
 *
 *   FILE_FLAG_OPEN_REPARSE_POINT for XTC_FS_NOFOLLOW.  A check of the
 *   path followed by an open of it would leave a window in which a
 *   writer of the directory swaps a reparse point in, and the open
 *   follows it: the shared directory NOFOLLOW is for.  So open the name
 *   itself, refuse the handle if it is a reparse point, and only then
 *   wrap it.  XTC_E_INVAL for a reparse point, as on POSIX.
 *
 * TRUNC is applied to the handle rather than through the disposition
 * (CREATE_ALWAYS or TRUNCATE_EXISTING would act on a link before
 * NOFOLLOW could refuse it); the file pointer is at 0 on a fresh
 * handle, so SetEndOfFile empties the file.
 */
static int
win_open(const char *path, uint32_t flags, int oflags, int *out_fd)
{
	BY_HANDLE_FILE_INFORMATION bi;
	DWORD access = 0, disp, attrs = FILE_ATTRIBUTE_NORMAL, e;
	HANDLE h;
	int fd;

	if (flags & XTC_FS_READ)  access |= GENERIC_READ;
	if (flags & XTC_FS_WRITE) access |= GENERIC_WRITE;
	if (access == 0)          access = GENERIC_READ;
	if ((flags & XTC_FS_CREATE) && (flags & XTC_FS_EXCL))
		disp = CREATE_NEW;
	else if (flags & XTC_FS_CREATE)
		disp = OPEN_ALWAYS;
	else
		disp = OPEN_EXISTING;
	if ((flags & XTC_FS_NOFOLLOW) != 0)
		attrs |= FILE_FLAG_OPEN_REPARSE_POINT;
	if ((flags & XTC_FS_DSYNC) != 0)
		attrs |= FILE_FLAG_WRITE_THROUGH;
	h = CreateFileA(path, access,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disp,
	    attrs, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		e = GetLastError();
		return (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) ?
		    XTC_E_INVAL : err_map(e);
	}
	if ((flags & XTC_FS_NOFOLLOW) != 0) {
		if (!GetFileInformationByHandle(h, &bi)) {
			(void)CloseHandle(h);
			return XTC_E_IO;
		}
		if ((bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			(void)CloseHandle(h);
			return XTC_E_INVAL;
		}
	}
	if ((flags & XTC_FS_TRUNC) != 0 && !SetEndOfFile(h)) {
		e = GetLastError();
		(void)CloseHandle(h);
		return err_map(e);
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
	int oflags = _O_BINARY;
	if (path == NULL || out_fd == NULL)
		return XTC_E_INVAL;
	if ((flags & XTC_FS_READ) && (flags & XTC_FS_WRITE))
		oflags |= _O_RDWR;
	else if (flags & XTC_FS_WRITE)
		oflags |= _O_WRONLY;
	else
		oflags |= _O_RDONLY;
	if (flags & XTC_FS_APPEND) oflags |= _O_APPEND;
	/* A Windows open does not block on a FIFO, so XTC_FS_NONBLOCK has
	 * nothing to do. */
	return win_open(path, flags, oflags, out_fd);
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
 * The xtc_fs_stat_t of a CRT stat result.  The CRT's st_mtime is whole
 * seconds, which is too coarse for a cache keyed on (size, mtime): two
 * writes in one second look identical.  So the caller passes the
 * FILETIME it already has from the attributes or the handle, which is
 * 100 ns, and only a path with no FILETIME available (mtime_ns < 0)
 * falls back to the second-resolution st_mtime.
 */
static int
stat_out(const struct __stat64 *st, int64_t mtime_ns, xtc_fs_stat_t *uout)
{
	xtc_fs_stat_t full;

	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.bytes = (int64_t)st->st_size;
	full.mtime_ns = mtime_ns >= 0 ? mtime_ns :
	    (int64_t)st->st_mtime * 1000000000LL;
	full.is_dir = (st->st_mode & _S_IFDIR) ? 1 : 0;
	full.kind = (st->st_mode & _S_IFDIR) ? XTC_FS_KIND_DIR :
	    (st->st_mode & _S_IFREG)         ? XTC_FS_KIND_REGULAR :
	                                       XTC_FS_KIND_OTHER;
	return __xtc_sized_out(uout, &full, sizeof full);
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
	struct __stat64 st;
	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (_stat64(path, &st) != 0)
		return errno == ENOENT ? XTC_E_NOTFOUND : XTC_E_IO;
	return stat_out(&st, win_path_mtime_ns(path), uout);
}

/*
 * The CRT stat follows a reparse point (a symlink or junction), so ask
 * for the attributes first and report a reparse point as a symlink.
 */
int
xtc_fs_lstat(const char *path, xtc_fs_stat_t *uout)
{
	WIN32_FILE_ATTRIBUTE_DATA ad;
	xtc_fs_stat_t full;

	if (path == NULL || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (!GetFileAttributesExA(path, GetFileExInfoStandard, &ad))
		return err_map(GetLastError());
	if ((ad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
		return xtc_fs_stat(path, uout);
	memset(&full, 0, sizeof full);
	full.size = sizeof full;
	full.mtime_ns = win_ft_ns(&ad.ftLastWriteTime);
	full.kind = XTC_FS_KIND_SYMLINK;
	return __xtc_sized_out(uout, &full, sizeof full);
}

int
xtc_fs_fstat(int fd, xtc_fs_stat_t *uout)
{
	BY_HANDLE_FILE_INFORMATION bi;
	struct __stat64 st;
	HANDLE h;
	if (fd < 0 || !__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	if (_fstat64(fd, &st) != 0)
		return XTC_E_IO;
	h = (HANDLE)_get_osfhandle(fd);
	if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &bi))
		return stat_out(&st, -1, uout);
	return stat_out(&st, win_ft_ns(&bi.ftLastWriteTime), uout);
}

int xtc_fs_exists(const char *path) { return path && _access(path, 0) == 0; }
int xtc_fs_unlink(const char *path) { return _unlink(path) == 0 ? XTC_OK : (errno == ENOENT ? XTC_E_NOTFOUND : XTC_E_IO); }
int xtc_fs_rmdir(const char *path)  { return _rmdir(path) == 0 ? XTC_OK : XTC_E_IO; }
int xtc_fs_mkdir(const char *path)  { return xtc_fs_mkdir_mode(path, 0755); }

/*
 * FILE_RENAME_INFO for SetFileInformationByHandle(FileRenameInfoEx).
 * Declared here rather than taken from <winbase.h> because the Flags
 * field is only a Flags field in a Windows 10 RS1 or newer SDK (older
 * ones spell it ReplaceIfExists, a BOOLEAN), and this build must work
 * against both.  The layout matches: a 4-byte field, then the padding
 * the HANDLE's alignment forces, then the handle and the length.
 */
struct win_rename_info {
	DWORD  Flags;
	HANDLE RootDirectory;
	DWORD  FileNameLength;   /* bytes, not characters */
	WCHAR  FileName[1];
};
#define WIN_FileRenameInfoEx            22   /* FILE_INFO_BY_HANDLE_CLASS */
#define WIN_RENAME_REPLACE_IF_EXISTS  0x01u
#define WIN_RENAME_POSIX_SEMANTICS    0x02u

/*
 * Rename with POSIX semantics: replace the destination even while
 * another process holds it open, the way rename(2) does.  MoveFileEx
 * cannot (it fails with a sharing violation unless every holder opened
 * the destination with FILE_SHARE_DELETE, which no CRT fopen reader
 * does), so the destination's directory entry is detached from the open
 * handle instead -- the readers keep reading the file they opened and
 * the name points at the new file at once.
 *
 * Returns XTC_OK, XTC_E_NOSYS when the platform or the file system does
 * not have the operation (before Windows 10 1607, or a file system
 * whose driver refuses the class), or an XTC_E_* code.
 */
static int
win_rename_posix(const char *from, const char *to)
{
	struct win_rename_info *ri = NULL;
	WCHAR wto[MAX_PATH], wfull[MAX_PATH];
	DWORD e, n, bytes;
	HANDLE h;
	int rc;

	if (win_widen(to, wto, MAX_PATH) == 0)
		return XTC_E_NOSYS;             /* too long for the fast path */
	/* The destination must be a full path: the rename is relative to
	 * RootDirectory, and a NULL RootDirectory means "fully qualified". */
	n = GetFullPathNameW(wto, MAX_PATH, wfull, NULL);
	if (n == 0 || n >= MAX_PATH)
		return XTC_E_NOSYS;
	h = CreateFileA(from, DELETE | SYNCHRONIZE,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return err_map(GetLastError());
	bytes = (n + 1) * (DWORD)sizeof(WCHAR);
	if (__os_calloc(1, sizeof *ri + bytes, (void **)&ri) != XTC_OK) {
		(void)CloseHandle(h);
		return XTC_E_NOMEM;
	}
	ri->Flags = WIN_RENAME_REPLACE_IF_EXISTS | WIN_RENAME_POSIX_SEMANTICS;
	ri->FileNameLength = n * (DWORD)sizeof(WCHAR);
	memcpy(ri->FileName, wfull, bytes);
	if (SetFileInformationByHandle(h, WIN_FileRenameInfoEx, ri,
	    (DWORD)(sizeof *ri + bytes))) {
		rc = XTC_OK;
	} else {
		e = GetLastError();
		/* An information class the kernel or the file-system driver
		 * does not implement: the caller falls back to MoveFileEx. */
		rc = (e == ERROR_INVALID_PARAMETER ||
		    e == ERROR_NOT_SUPPORTED ||
		    e == ERROR_INVALID_FUNCTION ||
		    e == ERROR_CALL_NOT_IMPLEMENTED) ? XTC_E_NOSYS : err_map(e);
	}
	__os_free(ri);
	(void)CloseHandle(h);
	return rc;
}

int
xtc_fs_rename(const char *from, const char *to)
{
	int rc;

	if (from == NULL || to == NULL)
		return XTC_E_INVAL;
	if ((rc = win_rename_posix(from, to)) != XTC_E_NOSYS)
		return rc;
	/* Before Windows 10 1607, or on a file system without the POSIX
	 * rename: an atomic replace that fails while another process holds
	 * the destination open. */
	return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ?
	    XTC_OK : err_map(GetLastError());
}

/*
 * Windows has no mode bits.  What the mode is read for is whether the
 * directory is private: a mode with no group and no other bits gets an
 * explicit DACL naming the owner, SYSTEM and Administrators and nobody
 * else, so a directory of secrets is not readable by other users of the
 * machine.  Every other mode takes the directory's inherited default,
 * which is what CreateDirectory with no descriptor gives.  The read,
 * write and execute bits themselves have no Windows meaning and are not
 * mapped.
 *
 * The descriptor is written as SDDL rather than built ACE by ACE: P
 * blocks the parent's inheritable ACEs, OICI makes each ACE inheritable
 * by the files and directories created under it, FA is full access, and
 * OW (OWNER RIGHTS) is whoever owns the object, so the ACL needs no
 * lookup of the calling user's SID.
 */
int
xtc_fs_mkdir_mode(const char *path, unsigned mode)
{
	SECURITY_ATTRIBUTES sa;
	void *sd = NULL;
	int rc;

	if (path == NULL)
		return XTC_E_INVAL;
	if ((mode & 0077u) != 0)
		return CreateDirectoryA(path, NULL) ? XTC_OK :
		    err_map(GetLastError());
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
	    L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)",
	    SDDL_REVISION_1, &sd, NULL))
		return XTC_E_IO;
	memset(&sa, 0, sizeof sa);
	sa.nLength = sizeof sa;
	sa.lpSecurityDescriptor = sd;
	rc = CreateDirectoryA(path, &sa) ? XTC_OK : err_map(GetLastError());
	(void)LocalFree(sd);
	return rc;
}

/*
 * Make a rename, create or unlink in a directory durable.
 *
 * NTFS logs a directory-entry change through its own metadata journal
 * and has no user-visible flush of one directory: FlushFileBuffers on a
 * directory handle fails with ERROR_ACCESS_DENIED (measured on Windows
 * Server 2025 / NTFS, 2026-11-28), and the handle a flush would need
 * write access to is not a thing a directory grants.  So the call opens
 * the directory (FILE_FLAG_BACKUP_SEMANTICS, the only way to get a
 * directory handle) and asks for the flush where it is accepted, and
 * reports XTC_OK where the file system refuses it: on NTFS the entry is
 * already journalled by the time the rename returned, so there is
 * nothing left to force.  It still fails for a path that is not a
 * directory, so a caller's mistake is reported rather than ignored.
 */
int
xtc_fs_sync_dir(const char *path)
{
	DWORD attr, e;
	HANDLE h;
	int rc;

	if (path == NULL)
		return XTC_E_INVAL;
	attr = GetFileAttributesA(path);
	if (attr == INVALID_FILE_ATTRIBUTES)
		return err_map(GetLastError());
	if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
		return XTC_E_INVAL;
	h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		e = GetLastError();
		return e == ERROR_ACCESS_DENIED ? XTC_OK : err_map(e);
	}
	if (FlushFileBuffers(h)) {
		rc = XTC_OK;
	} else {
		e = GetLastError();
		rc = (e == ERROR_ACCESS_DENIED || e == ERROR_INVALID_FUNCTION ||
		    e == ERROR_NOT_SUPPORTED) ? XTC_OK : err_map(e);
	}
	(void)CloseHandle(h);
	return rc;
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
	if (tmpl == NULL || out_fd == NULL) return XTC_E_INVAL;
	if (_mktemp_s(tmpl, strlen(tmpl) + 1) != 0) return XTC_E_IO;
	/* Through xtc_fs_open, so the temporary file shares FILE_SHARE_DELETE
	 * with every other file this layer opens and can be renamed over or
	 * unlinked while the creator holds it. */
	return xtc_fs_open(tmpl, XTC_FS_READ | XTC_FS_WRITE | XTC_FS_CREATE |
	    XTC_FS_EXCL, out_fd);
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
	case __XTC_FS_NS_SYNCDIR:
		return ns_errno(xtc_fs_sync_dir(ns->path));
	default:
		return -EINVAL;
	}
}

/* ---- direct I/O alignment (Windows) ----
 * NB: win_open does not set FILE_FLAG_NO_BUFFERING, so XTC_FS_DIRECT is
 * not honored on Windows (the open is buffered). */
/* PUBLIC: int __xtc_dio_is_direct __P((int)); */
int __xtc_dio_is_direct(int fd) { (void)fd; return 0; }

/*
 * What an unbuffered transfer on fd's volume must meet, as the statx
 * query answers it on Linux.  Windows requires the offset and length of
 * a FILE_FLAG_NO_BUFFERING transfer in whole logical sectors, and the
 * buffer at the file system's alignment requirement (FileAlignmentInfo
 * is a mask: 3 asks for 4 bytes), raised to sizeof(void *) for the
 * reason the POSIX version gives.  A handle for which either query
 * fails gets the 4096 fallback.
 */
int
xtc_fs_dio_align(int fd, size_t *mem, size_t *off, size_t *len)
{
	FILE_STORAGE_INFO si;
	FILE_ALIGNMENT_INFO ai;
	HANDLE h = INVALID_HANDLE_VALUE;
	size_t m = 4096, o = 4096;

	/* The CRT ends the process for a negative descriptor. */
	if (fd >= 0)
		h = (HANDLE)_get_osfhandle(fd);
	if (h != INVALID_HANDLE_VALUE &&
	    GetFileInformationByHandleEx(h, FileStorageInfo, &si, sizeof si) &&
	    GetFileInformationByHandleEx(h, FileAlignmentInfo, &ai,
	    sizeof ai) &&
	    si.LogicalBytesPerSector != 0 &&
	    (si.LogicalBytesPerSector & (si.LogicalBytesPerSector - 1)) == 0 &&
	    (ai.AlignmentRequirement & (ai.AlignmentRequirement + 1)) == 0) {
		o = (size_t)si.LogicalBytesPerSector;
		m = (size_t)ai.AlignmentRequirement + 1;
		if (m < sizeof(void *))
			m = sizeof(void *);
	}
	if (mem) *mem = m;
	if (off) *off = o;
	if (len) *len = o;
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

void xtc_fs_dio_free(void *p) { __os_aligned_free(p); }

int
xtc_fs_fadvise(int fd, int64_t off, int64_t len, int advice)
{
	if (fd < 0 || off < 0 || len < 0 || advice < XTC_FS_ADVICE_NORMAL ||
	    advice > XTC_FS_ADVICE_DONTNEED)
		return XTC_E_INVAL;
	return XTC_E_NOSYS;
}

/* FILE_FLAG_NO_BUFFERING is fixed when CreateFile opens the handle. */
int
xtc_fs_set_direct(int fd, int on)
{
	(void)on;
	return fd < 0 ? XTC_E_INVAL : XTC_E_NOSYS;
}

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
 * The open(2) flags of a set of XTC_FS_* flags.  Shared with xtc_aio_open_fd,
 * which hands them to IORING_OP_OPENAT.
 *
 * Every descriptor is close-on-exec, as every socket already is
 * (xtc_net_setnonblock): a caller that spawns a child while a file is
 * open otherwise hands that child a read or write descriptor it has no
 * business holding, and keeps an unlinked file's blocks allocated for as
 * long as the child lives.  There is no flag to opt out; a caller that
 * wants a child to inherit a descriptor clears FD_CLOEXEC on it with
 * fcntl(2) after the open.
 */
int
__xtc_fs_oflags(uint32_t flags)
{
	int oflags = O_CLOEXEC;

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
#if defined(O_DSYNC)
	if (flags & XTC_FS_DSYNC)
		oflags |= O_DSYNC;
#else
	if (flags & XTC_FS_DSYNC)
		oflags |= O_SYNC;
#endif
	return oflags;
}

/*
 * PUBLIC: void __xtc_fs_opened __P((int, uint32_t));
 *
 * What xtc_fs_open does to a descriptor after the open itself, however
 * the open was made (open(2), or IORING_OP_OPENAT for xtc_aio_open_fd).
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
	__xtc_sim_io_sect_before(fd, (uint64_t)off, (uint64_t)n);
	while (done < n) {
		ssize_t w = pwrite(fd, (const char *)buf + done, n - done,  /* XTC_BLOCKING_OK */
		    (off_t)off + (off_t)done);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			return err_map(errno);
		}
		if (w == 0) return XTC_E_IO;
		__xtc_sim_io_dsync_wrote(fd, (uint64_t)off + done,
		    (uint64_t)w);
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
	if (rc != 0)
		return err_map(errno);
	__xtc_sim_io_sect_synced(fd);
	return XTC_OK;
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
	if (rc != 0)
		return err_map(errno);
	__xtc_sim_io_sect_synced(fd);
	return XTC_OK;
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
	return xtc_fs_mkdir_mode(path, 0755);
}

/*
 * mkdir(2) with the mode the caller names.  The mode is masked by the
 * process umask exactly as mkdir(2) masks it, so a 0700 directory of
 * secrets needs no umask of its own but a umask that clears more still
 * wins.
 */
int
xtc_fs_mkdir_mode(const char *path, unsigned mode)
{
	if (path == NULL)
		return XTC_E_INVAL;
	return mkdir(path, (mode_t)mode) == 0 ? XTC_OK : err_map(errno);
}

/*
 * Make a rename, create or unlink in a directory durable: the entry
 * itself, not the file's data.  A crash after a rename that was never
 * followed by this can leave the directory without the new name even
 * though the renamed file's own fsync returned.
 */
int
xtc_fs_sync_dir(const char *path)
{
#if defined(O_DIRECTORY)
	const int dflag = O_DIRECTORY;
#else
	const int dflag = 0;        /* pre-2008 POSIX: checked after the open */
#endif
	struct stat st;
	int fd, rc;

	if (path == NULL)
		return XTC_E_INVAL;
	FS_OPEN_RETRY(open(path, O_RDONLY | O_CLOEXEC | dflag), fd);   /* XTC_BLOCKING_OK: blocking fs helper */
	if (fd < 0)
		return errno == ENOTDIR ? XTC_E_INVAL : err_map(errno);
	if (dflag == 0 && (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode))) {
		(void)xtc_fs_close(fd);
		return XTC_E_INVAL;
	}
	rc = xtc_fs_fsync(fd);
	/* The close's own error is not the sync's: the data was already
	 * forced (or not) by the fsync above, and this descriptor carries
	 * no buffered writes. */
	(void)xtc_fs_close(fd);
	return rc;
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
		FS_OPEN_RETRY(open(tmpl, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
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
	case __XTC_FS_NS_SYNCDIR:
		/* As xtc_fs_sync_dir, keeping the errno for the xtc_aio
		 * result, and telling the simulator's namespace crash model
		 * what the sync made durable (xtc_fs_fsync does not). */
#if defined(O_DIRECTORY)
		FS_OPEN_RETRY(open(ns->path, O_RDONLY | O_CLOEXEC | O_DIRECTORY), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
#else
		FS_OPEN_RETRY(open(ns->path, O_RDONLY | O_CLOEXEC), fd);    /* XTC_BLOCKING_OK: xtc_aio offload */
		if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode))) {
			(void)close(fd);
			return -ENOTDIR;
		}
#endif
		if (fd < 0)
			return -errno;
		FS_RETRY(fsync(fd), rc);          /* XTC_BLOCKING_OK */
		rc = rc == 0 ? 0 : -errno;
#if !XTC_DST_BUG(XTC_DST_BUG_SYNCDIR_NS_SKIP)
		if (rc == 0)
			__xtc_sim_io_ns_synced(fd);
#endif
		(void)close(fd);
		return rc;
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

/*
 * Direct mode on or off for an open descriptor, the way XTC_FS_DIRECT
 * sets it at the open (__xtc_fs_opened).  Linux refuses O_DIRECT with
 * EINVAL on a file system that has no direct I/O, which is XTC_E_NOSYS
 * here: the call is valid, this file cannot do it.
 */
int
xtc_fs_set_direct(int fd, int on)
{
	int rc = 0;
#if defined(O_DIRECT) && !defined(__APPLE__)
	int fl, nfl;
#endif

	if (fd < 0)
		return XTC_E_INVAL;
#if defined(__APPLE__)
	rc = fcntl(fd, F_NOCACHE, on ? 1 : 0);
#elif defined(O_DIRECT)
	if ((fl = fcntl(fd, F_GETFL)) < 0)
		return XTC_E_SYS(errno);
	nfl = on ? (fl | O_DIRECT) : (fl & ~O_DIRECT);
	if (nfl != fl)
		rc = fcntl(fd, F_SETFL, nfl);
#elif defined(DIRECTIO_ON)
	rc = directio(fd, on ? DIRECTIO_ON : DIRECTIO_OFF);
#else
	(void)on;
	return XTC_E_NOSYS;
#endif
	if (rc != 0)
		return errno == EINVAL || errno == ENOTSUP ? XTC_E_NOSYS :
		    XTC_E_SYS(errno);
#if defined(XTC_DIAGNOSTIC)
	__xtc_dio_unregister(fd);
#if !defined(O_DIRECT) || defined(__APPLE__)
	/* Only where F_GETFL cannot tell: an entry outlives a raw close(2),
	 * and the fd number's next file would read as direct. */
	if (on)
		__xtc_dio_register(fd);
#endif
#endif
	return XTC_OK;
}

int
xtc_fs_fadvise(int fd, int64_t off, int64_t len, int advice)
{
#if defined(POSIX_FADV_NORMAL)
	static const int adv[] = { POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL,
	    POSIX_FADV_RANDOM, POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED };
	int rc;
#endif

	if (fd < 0 || off < 0 || len < 0 || advice < XTC_FS_ADVICE_NORMAL ||
	    advice > XTC_FS_ADVICE_DONTNEED)
		return XTC_E_INVAL;
#if defined(POSIX_FADV_NORMAL)
	if (__xtc_sim_active())
		return XTC_OK;
	/* posix_fadvise returns the error number; it does not set errno. */
	rc = posix_fadvise(fd, (off_t)off, (off_t)len, adv[advice]);
	return rc == 0 ? XTC_OK : XTC_E_SYS(rc);
#else
	return XTC_E_NOSYS;
#endif
}

#endif /* _WIN32 vs POSIX */
