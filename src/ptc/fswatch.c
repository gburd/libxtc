/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/fswatch.c
 *	Directory change watch (xtc_fs_watch_*): a wait that ends when
 *	something in one directory changed, for a proc that shares a
 *	directory with other processes and must notice their writes.  See
 *	xtc_fs.h.
 *
 *	It reports "something changed", not what: every change since the
 *	last wait coalesces into one wake, and the caller rescans.  That is
 *	what a directory shared by several writers needs (a list of events
 *	can overflow, and the caller rescans after an overflow anyway), and
 *	it is the one thing every mechanism below can give.
 *
 *	Mechanisms:
 *	  - Linux: inotify (IN_CREATE, IN_DELETE, IN_MOVED_FROM/TO,
 *	    IN_CLOSE_WRITE, IN_MODIFY, IN_ATTRIB, and the watched
 *	    directory's own IN_DELETE_SELF / IN_MOVE_SELF).
 *	  - kqueue (FreeBSD, macOS, the other BSDs): EVFILT_VNODE on the
 *	    directory with NOTE_WRITE (an entry was added, removed or
 *	    renamed), NOTE_EXTEND, NOTE_ATTRIB, NOTE_DELETE and NOTE_RENAME.
 *	    It sees changes to the directory's entries, not writes inside a
 *	    file that keep its name.
 *	  - Elsewhere (illumos, AIX, Windows): a poll.  The wait compares a
 *	    signature of the directory (each entry's name, size and
 *	    modification time) every XTC_FS_WATCH_POLL_NS.
 *	Each of the first two is an fd the proc parks on with
 *	xtc_proc_wait_fd (poll(2) off a proc), so the wait never blocks
 *	the loop; the poll sleeps with xtc_proc_sleep between scans.  Under
 *	the simulator every platform polls: no kernel readiness reaches the
 *	sim backend, and the scans on virtual time replay.
 *
 *	Windows: ReadDirectoryChangesW wants an overlapped directory handle
 *	and an IOCP completion the loop's IOCP backend does not route to a
 *	fiber, so a fiber cannot park on it today; the poll stands in.
 *	shortcut: Windows polls the directory signature, every
 *	XTC_FS_WATCH_POLL_NS; route ReadDirectoryChangesW completions
 *	through the IOCP backend when a consumer needs lower latency there.
 */

#include "xtc_int.h"
#include "xtc_fs.h"
#include "xtc_proc.h"
#include "xtc_io.h"   /* XTC_IO_READABLE */
#include "sim_int.h"  /* __xtc_sim_active */
#include "os_time.h"  /* __os_sleep_ns */
#include "os_errno.h" /* __os_errno_map */
#include "proc_int.h" /* __xtc_fswatch_proc_exit */
#include "preempt_int.h" /* __xtc_mtx_lock */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <poll.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/inotify.h>
#define FSW_INOTIFY 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__)
#include <fcntl.h>
#include <sys/event.h>
#include <sys/types.h>
#define FSW_KQUEUE 1
#endif

#define XTC_FS_WATCH_POLL_NS (100LL * 1000 * 1000)

/*
 * A watch opened on a proc belongs to that proc: it is linked on a list
 * of open watches under its opener's pid, and the proc exit path
 * (__xtc_fswatch_proc_exit) frees the watches still open there, so a
 * proc killed while it holds a watch (parked in the wait, typically)
 * leaks nothing.  A close on any proc or thread unlinks it and frees it
 * at once.  The list costs no recovery slot of the proc, so a proc may
 * hold any number of watches and hand them to others to close.  Nobody
 * may use a watch once its opener exited.
 */
struct xtc_fs_watch {
	int fd;             /* inotify / kqueue fd; -1 when polling */
	int dirfd;          /* kqueue: the watched directory */
	char *path;         /* poll: the directory */
	uint64_t sig;       /* poll: the last signature */
	int gone;           /* the directory was removed or renamed */
	int linked;         /* on g_fsw_open (under g_fsw_lock) */
	xtc_pid_t owner;    /* the opening proc; none off a proc */
	struct xtc_fs_watch *prev, *next;
};

/* The watches opened on a proc and not closed yet.  g_fsw_n lets a proc
 * exit skip the lock when there are none (a proc's open happens-before
 * its exit, as for the pdict's count). */
static pthread_mutex_t g_fsw_lock = PTHREAD_MUTEX_INITIALIZER;
static struct xtc_fs_watch *g_fsw_open;
static uint32_t g_fsw_n;

static void
fsw_link(xtc_fs_watch_t *w, xtc_pid_t owner)
{
	(void)__xtc_mtx_lock(&g_fsw_lock);
	w->owner = owner;
	w->prev = NULL;
	w->next = g_fsw_open;
	if (g_fsw_open != NULL)
		g_fsw_open->prev = w;
	g_fsw_open = w;
	w->linked = 1;
	xtc_atomic_fetch_add_u32(&g_fsw_n, 1, xtc_mo_relaxed);
	(void)__xtc_mtx_unlock(&g_fsw_lock);
}

/* Unlink w; returns 1 if this call did (so it is the one to free). */
static int
fsw_unlink_locked(xtc_fs_watch_t *w)
{
	if (!w->linked)
		return 0;
	if (w->prev != NULL)
		w->prev->next = w->next;
	else
		g_fsw_open = w->next;
	if (w->next != NULL)
		w->next->prev = w->prev;
	w->linked = 0;
	xtc_atomic_fetch_sub_u32(&g_fsw_n, 1, xtc_mo_relaxed);
	return 1;
}

/*
 * The directory's signature for the poll: an FNV-1a hash over every
 * entry's name, size and modification time, in the order xtc_fs_dir_next
 * gives (the same order between two scans of an unchanged directory on
 * every file system the poll runs on).  Under the simulator the file's
 * change generation (__xtc_sim_io_path_gen) stands in for the time,
 * which would make the watch depend on real elapsed time rather than on
 * the seed.  Returns XTC_OK or the error of opening the directory.
 */
static int
fsw_signature(const char *path, uint64_t *out)
{
	xtc_fs_dir_t *d = NULL;
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	const char *name;
	char *full = NULL;
	uint64_t h = 0xcbf29ce484222325ull, t;
	size_t i, plen = strlen(path), cap = 0, need;
	int rc, sim = __xtc_sim_active();

	if ((rc = xtc_fs_dir_open(path, &d)) != XTC_OK)
		return rc;
	while (xtc_fs_dir_next(d, &name) == XTC_OK && name != NULL) {
		for (i = 0; name[i] != '\0'; i++)
			h = (h ^ (unsigned char)name[i]) * 0x100000001b3ull;
		/* The entry's full path, in a buffer grown to fit (a fixed
		 * one would truncate a long path into another path). */
		need = plen + 1 + i + 1;
		if (need > cap) {
			__os_free(full);
			full = NULL;
			cap = 0;
			if (__os_malloc(need, (void **)&full) != XTC_OK) {
				xtc_fs_dir_close(d);
				return XTC_E_NOMEM;
			}
			cap = need;
		}
		(void)snprintf(full, cap, "%s/%s", path, name);
		if (xtc_fs_lstat(full, &st) == XTC_OK) {
			t = sim ? __xtc_sim_io_path_gen(full) :
			          (uint64_t)st.mtime_ns;
			h = ((h ^ (uint64_t)st.bytes) * 0x100000001b3ull ^ t) *
			    0x100000001b3ull;
		}
		h = (h ^ 0xff) * 0x100000001b3ull;
	}
	xtc_fs_dir_close(d);
	__os_free(full);
	*out = h;
	return XTC_OK;
}

/*
 * Arm the kernel watch on path: XTC_OK, XTC_E_NOSYS where there is none
 * (the caller polls), or the error.
 */
static int
fsw_native_open(xtc_fs_watch_t *w, const char *path)
{
#if defined(FSW_INOTIFY)
	w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (w->fd < 0 || inotify_add_watch(w->fd, path,
	                     IN_CREATE | IN_DELETE | IN_MOVED_FROM |
	                         IN_MOVED_TO | IN_CLOSE_WRITE | IN_MODIFY |
	                         IN_ATTRIB | IN_DELETE_SELF |
	                         IN_MOVE_SELF) < 0)
		return __os_errno_map(errno);
	return XTC_OK;
#elif defined(FSW_KQUEUE)
	struct kevent kev;

#if defined(O_EVTONLY)
	w->dirfd = open(path, O_EVTONLY | O_CLOEXEC);
#else
	w->dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
	if (w->dirfd < 0 || (w->fd = kqueue()) < 0)
		return __os_errno_map(errno);
	EV_SET(&kev, w->dirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
	    NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE |
	        NOTE_RENAME,
	    0, NULL);
	if (kevent(w->fd, &kev, 1, NULL, 0, NULL) < 0)
		return __os_errno_map(errno);
	return XTC_OK;
#else
	(void)w;
	(void)path;
	return XTC_E_NOSYS;
#endif
}

static void
fsw_free(xtc_fs_watch_t *w)
{
#if !defined(_WIN32)
	if (w->fd >= 0)
		(void)close(w->fd);
	if (w->dirfd >= 0)
		(void)close(w->dirfd);
#endif
	if (w->path != NULL)
		__os_free(w->path);
	__os_free(w);
}

/*
 * Free the watches proc pid opened and did not close.  Called from the
 * proc exit path and by xtc_loop_destroy for a proc it tears down.
 */
void
__xtc_fswatch_proc_exit(xtc_pid_t pid)
{
	xtc_fs_watch_t *w, *next, *mine = NULL;

	if (xtc_atomic_load_u32(&g_fsw_n, xtc_mo_relaxed) == 0)
		return;
	(void)__xtc_mtx_lock(&g_fsw_lock);
	for (w = g_fsw_open; w != NULL; w = next) {
		next = w->next;
		if (xtc_pid_eq(w->owner, pid) && fsw_unlink_locked(w)) {
			w->next = mine;
			mine = w;
		}
	}
	(void)__xtc_mtx_unlock(&g_fsw_lock);
	for (w = mine; w != NULL; w = next) {
		next = w->next;
		fsw_free(w);
	}
}

/* PUBLIC: int xtc_fs_watch_open __P((const char *, xtc_fs_watch_t **)); */
int
xtc_fs_watch_open(const char *path, xtc_fs_watch_t **out)
{
	xtc_fs_watch_t *w;
	xtc_fs_stat_t st = XTC_FS_STAT_INIT;
	int rc;

	if (path == NULL || out == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = xtc_fs_stat(path, &st)) != XTC_OK)
		return rc;
	if (!st.is_dir)
		return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *w, (void **)&w)) != XTC_OK)
		return rc;
	w->fd = -1;
	w->dirfd = -1;
	if (__xtc_sim_active() || (rc = fsw_native_open(w, path)) == XTC_E_NOSYS) {
		if ((rc = __os_strdup(path, &w->path)) != XTC_OK ||
		    (rc = fsw_signature(path, &w->sig)) != XTC_OK)
			goto fail;
	} else if (rc != XTC_OK) {
		goto fail;
	}
	if (!xtc_pid_is_none(xtc_self()))
		fsw_link(w, xtc_self());
	*out = w;
	return XTC_OK;
fail:
	fsw_free(w);
	return rc;
}

#if defined(FSW_INOTIFY) || defined(FSW_KQUEUE)
/*
 * Read every event queued on the watch fd, without blocking: the
 * coalescing.  Returns 1 if there was at least one.
 */
static int
fsw_drain(xtc_fs_watch_t *w)
{
	int any = 0;
#if defined(FSW_INOTIFY)
	/* Room for several events with their names (inotify(7): one needs
	 * at most sizeof(struct inotify_event) + NAME_MAX + 1); the loop
	 * reads until the queue is empty.  Kept under 4 KiB because this
	 * runs on a fiber. */
	_Alignas(struct inotify_event) char buf[1024];
	const struct inotify_event *ev;
	ssize_t n, off;

	while ((n = read(w->fd, buf, sizeof buf)) > 0) { /* XTC_BLOCKING_OK: an IN_NONBLOCK fd */
		any = 1;
		/* buf is aligned for the event, and the kernel pads each
		 * name (len) so the next event is aligned too (inotify(7)). */
		for (off = 0; off < n; off += (ssize_t)sizeof *ev + ev->len) {
			ev = (const struct inotify_event *)(void *)(buf + off);
			if ((ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF |
			                    IN_IGNORED)) != 0)
				w->gone = 1;
		}
	}
#else
	struct kevent kev[8];
	struct timespec zero = { 0, 0 };
	int n, i;

	while ((n = kevent(w->fd, NULL, 0, kev, 8, &zero)) > 0) {
		any = 1;
		for (i = 0; i < n; i++)
			if ((kev[i].fflags & (NOTE_DELETE | NOTE_RENAME)) != 0)
				w->gone = 1;
	}
#endif
	return any;
}

/* Wait until the watch fd is readable: parked on a fiber, poll(2) off
 * one.  XTC_OK when readable, XTC_E_TIMEDOUT on the timeout. */
static int
fsw_wait_fd(int fd, int64_t timeout_ns)
{
	struct pollfd pfd;
	int rc, ms;

	rc = __xtc_fiber_wait_fd(fd, XTC_IO_READABLE, timeout_ns);
	if (rc != XTC_E_STATE)
		return rc;
	pfd.fd = fd;
	pfd.events = POLLIN;
	ms = timeout_ns < 0 ? -1 :
	    timeout_ns / 1000000 > 0x7fffffff ? 0x7fffffff :
	                                       (int)((timeout_ns + 999999) /
	                                           1000000);
	do {
		rc = poll(&pfd, 1, ms); /* XTC_BLOCKING_OK: off a proc */
	} while (rc < 0 && errno == EINTR);
	if (rc < 0)
		return __os_errno_map(errno);
	return rc == 0 ? XTC_E_TIMEDOUT : XTC_OK;
}
#endif

/* The code of a wait that found no change: XTC_NOWAIT's "would block
 * now", or the run-out of a bounded wait. */
static int
fsw_runout(int64_t timeout_ns)
{
	return timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
}

/*
 * The poll: compare the directory's signature every
 * XTC_FS_WATCH_POLL_NS until it differs or the timeout passes.
 */
static int
fsw_poll_wait(xtc_fs_watch_t *w, int64_t timeout_ns)
{
	uint64_t sig;
	int64_t waited = 0, step;
	int rc;

	for (;;) {
		if ((rc = fsw_signature(w->path, &sig)) != XTC_OK) {
			/* Gone, as the kernel watches latch it: a directory
			 * made again under the name is another directory. */
			if (rc == XTC_E_NOTFOUND)
				w->gone = 1;
			return rc;
		}
		if (sig != w->sig) {
			w->sig = sig;
			return XTC_OK;
		}
		if (timeout_ns >= 0 && waited >= timeout_ns)
			return fsw_runout(timeout_ns);
		step = XTC_FS_WATCH_POLL_NS;
		if (timeout_ns >= 0 && timeout_ns - waited < step)
			step = timeout_ns - waited;
		(void)__xtc_fiber_sleep(step);
		waited += step;
	}
}

/* PUBLIC: int xtc_fs_watch_wait __P((xtc_fs_watch_t *, int64_t)); */
int
xtc_fs_watch_wait(xtc_fs_watch_t *w, int64_t timeout_ns)
{
#if defined(FSW_INOTIFY) || defined(FSW_KQUEUE)
	int64_t deadline, left;
	int rc;
#endif

	if (w == NULL)
		return XTC_E_INVAL;
	if (w->gone)
		return XTC_E_NOTFOUND;
	if (w->fd < 0)
		return fsw_poll_wait(w, timeout_ns);
#if defined(FSW_INOTIFY) || defined(FSW_KQUEUE)
	/* Changes since the last wait are pending already: report them
	 * now, all as one. */
	if (fsw_drain(w))
		return w->gone ? XTC_E_NOTFOUND : XTC_OK;
	deadline = timeout_ns < 0 ? -1 : xtc_clock_mono() + timeout_ns;
	for (;;) {
		left = deadline < 0 ? -1 : deadline - xtc_clock_mono();
		if (deadline >= 0 && left < 0)
			left = 0;
		if ((rc = fsw_wait_fd(w->fd, left)) != XTC_OK)
			return xtc_err_is_timeout(rc) ? fsw_runout(timeout_ns) : rc;
		/* A readable fd with nothing to read is a spurious wake:
		 * wait again for the time left. */
		if (fsw_drain(w))
			return w->gone ? XTC_E_NOTFOUND : XTC_OK;
		if (deadline >= 0 && xtc_clock_mono() >= deadline)
			return fsw_runout(timeout_ns);
	}
#else
	return XTC_E_INTERNAL; /* not reached: no fd without a kernel watch */
#endif
}

/* PUBLIC: void xtc_fs_watch_close __P((xtc_fs_watch_t *)); */
void
xtc_fs_watch_close(xtc_fs_watch_t *w)
{
	int mine = 1;

	if (w == NULL)
		return;
	/* Opened on a proc: whoever unlinks it (this close, or its
	 * opener's exit racing it) frees it. */
	if (!xtc_pid_is_none(w->owner)) {
		(void)__xtc_mtx_lock(&g_fsw_lock);
		mine = fsw_unlink_locked(w);
		(void)__xtc_mtx_unlock(&g_fsw_lock);
	}
	if (mine)
		fsw_free(w);
}
