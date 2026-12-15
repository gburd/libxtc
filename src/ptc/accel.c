/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/ptc/accel.c
 *	Attached-compute (GPU / NPU) fiber-parking bridge -- see
 *	src/inc/xtc_accel.h for the scope statement.  This file is
 *	ALWAYS compiled; the device-discovery path self-gates on
 *	XTC_HAVE_ACCEL (defined by configure on Linux, FreeBSD and
 *	illumos), returning "no devices" / XTC_E_NOSYS otherwise, per
 *	the module's "always linkable, NOSYS when unsupported"
 *	convention.
 *
 *	The two wait paths are thin, honest delegations to primitives
 *	that already exist:
 *	  - xtc_accel_wait_fence -> xtc_proc_wait_fd (a fence sync_file
 *	    fd becomes readable when the dma-fence signals; this is the
 *	    same loop-readiness park xtc_io/net use, no OS thread held;
 *	    mail in the caller's mailbox is left alone, see
 *	    __xtc_accel_fence_wait);
 *	  - xtc_accel_run_blocking -> xtc_blocking_run (the pool
 *	    fallback, one thread parked for the call).
 *	No vendor runtime is linked; the consumer submits the work and
 *	produces the fence fd (or the blocking closure).
 */

#include "xtc_int.h"
#include "xtc_accel.h"
#include "xtc_io.h"        /* XTC_IO_READABLE etc. */
#include "xtc_proc.h"      /* xtc_proc_wait_fd */
#include "proc_int.h"      /* __xtc_fiber_wait_fd: a coroutine's park */
#include "coro_int.h"      /* __xtc_current_task */
#include "xtc_blocking.h"  /* xtc_blocking_run */
#include "os_time.h"       /* __os_clock_mono (sim-virtualized) */
#include "xtc_log.h"       /* xtc_log_write */

/* Internal; declared here and at its one caller (src/ptc/batch.c). */
int __xtc_accel_fence_wait(int, int64_t, int (*)(void *), void *);

#include <string.h>

#if defined(XTC_HAVE_ACCEL)
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <unistd.h>
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#if defined(__sun)
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mkdev.h>
#include <errno.h>
#endif

#if defined(__linux__)
/*
 * Read the kernel driver name backing a DRM/accel device into
 * drv[0..drvsz) from sysfs (.../device/driver is a symlink whose
 * basename is the driver, e.g. "xe", "intel_vpu", "amdgpu").  Best
 * effort: leaves drv as "" on any failure.  `cls` is "drm" or "accel",
 * `dev` the node name (e.g. "renderD128", "accel0").
 */
static void
read_driver(const char *cls, const char *dev, char *drv, size_t drvsz)
{
	char link[128];
	char target[256];
	ssize_t n;
	const char *base;

	drv[0] = '\0';
	if ((size_t)snprintf(link, sizeof link,
	    "/sys/class/%s/%s/device/driver", cls, dev) >= sizeof link)
		return;
	if ((n = readlink(link, target, sizeof target - 1)) <= 0)
		return;
	target[n] = '\0';
	base = strrchr(target, '/');
	base = (base != NULL) ? base + 1 : target;
	/* Bounded copy; precision (drvsz-1) satisfies -Wformat-truncation
	 * regardless of optimization level -- driver names are short. */
	(void)snprintf(drv, drvsz, "%.*s", (int)(drvsz - 1), base);
}
#elif defined(__FreeBSD__)
/*
 * FreeBSD (drm-kmod): the driver of /dev/dri/renderD<N> is the first
 * word of sysctl hw.dri.<N-128>.name ("amdgpu 0x6f"), the mapping
 * libdrm's drmParsePciBusInfo uses.  It holds while every GPU has both
 * a card and a render node and none has been detached: hw.dri.<i> is
 * the first free slot when a device attaches, and the render minor the
 * first free one from 128, so a display-only GPU or a re-attach shifts
 * one against the other and the name can be another GPU's.  An exact
 * answer needs DRM_IOCTL_VERSION on the node, and the probe opens
 * nothing.  `cls` is unused (FreeBSD has no accel subsystem).  Best
 * effort: "" on any failure.
 */
static void
read_driver(const char *cls, const char *dev, char *drv, size_t drvsz)
{
	char oid[32];
	char val[64];
	size_t len = sizeof val - 1;
	long idx;

	(void)cls;
	drv[0] = '\0';
	if (strncmp(dev, "renderD", 7) != 0)
		return;
	idx = strtol(dev + 7, NULL, 10) - 128;
	if (idx < 0 ||
	    (size_t)snprintf(oid, sizeof oid, "hw.dri.%ld.name", idx) >=
	        sizeof oid)
		return;
	if (sysctlbyname(oid, val, &len, NULL, 0) != 0)
		return;
	val[len] = '\0';
	(void)snprintf(drv, drvsz, "%.*s", (int)strcspn(val, " "), val);
}
#elif defined(__sun)
/*
 * illumos: /dev/dri/<node> links into /devices, but the link names the
 * device node ("pci@0,0/display@2:renderD128"), which for a PCI device
 * is its class, not its driver.  The driver is the one that owns the
 * node's major number, read from /etc/name_to_major ("i915 363",
 * "nvidia_drm 369").  `cls` is unused.  Best effort: "" on any failure.
 */
static void
read_driver(const char *cls, const char *dev, char *drv, size_t drvsz)
{
	char path[64];
	char line[128];
	char name[64];
	struct stat st;
	unsigned long maj;
	FILE *f;

	(void)cls;
	drv[0] = '\0';
	if ((size_t)snprintf(path, sizeof path, "/dev/dri/%s", dev) >=
	        sizeof path ||
	    stat(path, &st) != 0 || !S_ISCHR(st.st_mode))
		return;
	if ((f = fopen("/etc/name_to_major", "r")) == NULL)
		return;
	while (fgets(line, sizeof line, f) != NULL) {
		if (sscanf(line, "%63s %lu", name, &maj) == 2 &&
		    maj == (unsigned long)major(st.st_rdev)) {
			(void)snprintf(drv, drvsz, "%.*s", (int)(drvsz - 1),
			    name);
			break;
		}
	}
	(void)fclose(f);
}
#else
/*
 * Any other platform: configure never sets XTC_HAVE_ACCEL there, but a
 * hand-made configuration may.  The driver name is unknown.
 */
static void
read_driver(const char *cls, const char *dev, char *drv, size_t drvsz)
{
	(void)cls;
	(void)dev;
	(void)drvsz;
	drv[0] = '\0';
}
#endif

/*
 * Scan one device class directory (/dev/dri or /dev/accel) for nodes
 * whose name starts with `prefix` (e.g. "renderD", "accel"), appending
 * each as a device of kind `kind`.  Returns how many matched (the true
 * total), writing at most (max - *idx) into out starting at *idx.
 * *idx is advanced by the number actually written.
 */
static int
scan_class(const char *devdir, const char *sysclass, const char *prefix,
    xtc_accel_kind_t kind, xtc_accel_dev_t *out, int max, int *idx)
{
	DIR *d;
	struct dirent *e;
	int found = 0;
	size_t plen = strlen(prefix);

	if ((d = opendir(devdir)) == NULL)
		return 0;
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, prefix, plen) != 0)
			continue;
		/* "renderD" must be followed by a digit; "accel" likewise --
		 * skip control nodes / dotfiles. */
		if (e->d_name[plen] < '0' || e->d_name[plen] > '9')
			continue;
		found++;
		if (out != NULL && *idx < max) {
			xtc_accel_dev_t *dv = &out[*idx];
			memset(dv, 0, sizeof *dv);
			dv->kind = kind;
			/* snprintf already truncates safely; the explicit
			 * precision (buffer size minus the NUL) tells the
			 * compiler the output is bounded so -Wformat-truncation
			 * is satisfied.  Device node names are short in practice
			 * ("renderD128", "accel0"); the bound is defensive. */
			(void)snprintf(dv->name, sizeof dv->name, "%.31s",
			    e->d_name);
			(void)snprintf(dv->node, sizeof dv->node, "%s/%.51s",
			    devdir, e->d_name);
			read_driver(sysclass, e->d_name, dv->driver,
			    sizeof dv->driver);
			(*idx)++;
		}
	}
	(void)closedir(d);
	return found;
}

#if defined(__sun)
/*
 * illumos: which fds the fence wait may park on.  The solnix DRM ports
 * (i915, nvidia_drm) export a sync_file or dma-buf as a character-device
 * fd of the driver itself, and their chpoll(9E) reports such an fd
 * readable at once whether or not the fence has signalled
 * (docs/KNOWN_ISSUES.md).  Parking on one would resume the fiber while
 * the GPU still runs.
 *
 * The fd carries no usable signature (on solnix it answers neither
 * SYNC_IOC_FILE_INFO nor DRM_IOCTL_VERSION), and the waiting process may
 * not see the driver's /dev/dri nodes at all: the fence can arrive over
 * a socket, or the process can run in a zone without /dev/dri.  So the
 * check allows rather than denies.  The wait parks on an fd that is not
 * a character device (a pipe, FIFO, socket or regular file) and on an
 * eventfd, a character device of the eventfd driver; every other
 * character device is refused.
 *
 * The eventfd driver's major number differs between hosts, so it is
 * learned from stat("/dev/eventfd"), which needs no fd, and kept as
 * major + 1 (0: not learned yet).  That is the node of the caller's
 * root that eventfd(3C) itself opens, so a node there that names
 * another driver misleads both alike.  A failed stat refuses that one
 * wait and the next wait tries again: a failure is never kept.  There
 * is no lock and no once, so a fork(2) at any moment leaves the child
 * nothing to wait for.
 */
static uint32_t eventfd_major_p1;
static int32_t fence_warned; /* the refusal is logged once per process */

/*
 * True iff the fence wait may park on fd.  A closed fd (EBADF) goes on
 * to the wait, which reports it as XTC_E_INVAL; any other fstat(2)
 * failure refuses, because in a 32-bit process fstat fails with
 * EOVERFLOW on every solnix DRM export (its minor does not fit).
 */
static int
fence_fd_parks(int fd)
{
	struct stat st, ev;
	uint32_t m;

	if (fstat(fd, &st) != 0)
		return errno == EBADF;
	if (!S_ISCHR(st.st_mode))
		return 1;
	m = xtc_atomic_load_u32(&eventfd_major_p1, xtc_mo_relaxed);
	if (m == 0) {
		if (stat("/dev/eventfd", &ev) != 0 || !S_ISCHR(ev.st_mode))
			return 0;
		m = (uint32_t)major(ev.st_rdev) + 1;
		xtc_atomic_store_u32(&eventfd_major_p1, m, xtc_mo_relaxed);
	}
	return (uint32_t)major(st.st_rdev) + 1 == m;
}
#endif /* __sun */
#endif /* XTC_HAVE_ACCEL */

int
xtc_accel_probe(xtc_accel_dev_t *out, int max, int *out_n)
{
	if (out_n == NULL || (out == NULL && max != 0) || max < 0)
		return XTC_E_INVAL;
#if defined(XTC_HAVE_ACCEL)
	{
		int idx = 0, total = 0;
		/* GPUs: render nodes only (never the privileged cardN /
		 * control node -- render nodes are the unprivileged compute
		 * submission path). */
		total += scan_class("/dev/dri", "drm", "renderD",
		    XTC_ACCEL_KIND_GPU, out, max, &idx);
		/* NPUs: the accel subsystem. */
		total += scan_class("/dev/accel", "accel", "accel",
		    XTC_ACCEL_KIND_NPU, out, max, &idx);
		*out_n = total;
	}
#else
	*out_n = 0;   /* no accelerator support built in: nothing to report */
#endif
	return XTC_OK;
}

/*
 * Internal (batch.c): wait for fence_fd until the absolute
 * __os_clock_mono deadline deadline_ns (< 0: none).  After every wake,
 * stop(arg) (if non-NULL) is consulted; true returns XTC_E_ABORTED, so a
 * caller can end the wait by making stop true and waking the fiber with
 * xtc_proc_wake.  Any other wake (a stray xtc_proc_wake) re-waits for the
 * time left, never for less.
 *
 * Mail: the wait is mail-blind (XTC_WAIT_FD_ONLY), so it parks on the fd
 * whatever the caller's mailbox holds and leaves the messages for the
 * caller.  The clock is __os_clock_mono, which the simulator virtualizes.
 *
 * A coroutine (a fiber with no pid) parks its task on the fd instead,
 * which ends only when the fd fires or the time runs out.  Through 2.7
 * it got xtc_proc_wait_fd's XTC_E_INVAL at once, though the public call
 * promises to park the calling fiber.
 */
int
__xtc_accel_fence_wait(int fence_fd, int64_t deadline_ns,
    int (*stop)(void *), void *arg)
{
#if defined(XTC_HAVE_ACCEL)
	const uint32_t interest = XTC_IO_READABLE | XTC_IO_ERR | XTC_IO_HUP;
	int64_t now = 0, remaining;
	uint32_t revents;
	int rc;
#if defined(__sun)
	xtc_log_t *log;
#endif

	if (fence_fd < 0)
		return XTC_E_INVAL;
#if defined(__sun)
	if (!fence_fd_parks(fence_fd)) {
		/* The warning is spent only once a logger can take it. */
		log = xtc_log_default();
		if (log != NULL &&
		    xtc_atomic_exchange_i32(&fence_warned, 1, xtc_mo_relaxed) ==
		        0)
			xtc_log_write(log, XTC_LOG_WARN,
			    "xtc_accel_wait_fence: fd %d refused: on illumos "
			    "only an eventfd or an fd that is not a character "
			    "device is waited on (a DRM sync_file polls ready "
			    "early); for a DRM fence use "
			    "xtc_accel_run_blocking with "
			    "DRM_IOCTL_SYNCOBJ_WAIT",
			    fence_fd);
		return XTC_E_NOSYS;
	}
#endif
	for (;;) {
		if (stop != NULL && stop(arg))
			return XTC_E_ABORTED;
		remaining = -1;
		if (deadline_ns >= 0) {
			(void)__os_clock_mono(&now);
			remaining = deadline_ns > now ? deadline_ns - now : 0;
		}
		if (xtc_pid_is_none(xtc_self()) && __xtc_current_task() != NULL)
			return __xtc_fiber_wait_fd(fence_fd, interest, remaining);
		revents = 0;
		rc = xtc_proc_wait_fd(fence_fd, interest | XTC_WAIT_FD_ONLY,
		    remaining, &revents);
		if (rc != XTC_OK)
			return rc;          /* TIMEDOUT = deadline, INVAL = bad fd */
		if (revents & interest)
			return XTC_OK;      /* the fence signalled */
		/* A stray wake or a stop request: re-evaluate. */
	}
#else
	(void)fence_fd;
	(void)deadline_ns;
	(void)stop;
	(void)arg;
	return XTC_E_NOSYS;
#endif
}

int
xtc_accel_wait_fence(int fence_fd, int64_t timeout_ns)
{
#if defined(XTC_HAVE_ACCEL)
	int64_t deadline = -1;
	int rc;

	/*
	 * A dma-fence exported as a sync_file becomes READABLE when it
	 * signals -- the identical readiness event the loop already
	 * multiplexes for sockets/pipes.  Park the fiber on it; no OS
	 * thread is held.  A deadline (not a relative budget) keeps the
	 * timeout exact across mail and spurious wakes.
	 */
	if (timeout_ns >= 0) {
		(void)__os_clock_mono(&deadline);
		deadline = timeout_ns > INT64_MAX - deadline ? INT64_MAX :
		    deadline + timeout_ns;
	}
	rc = __xtc_accel_fence_wait(fence_fd, deadline, NULL, NULL);
	/* A wait clamped to 0 at the deadline polls; the caller's own
	 * XTC_NOWAIT is the only "would block now". */
	if (xtc_err_is_timeout(rc))
		rc = timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
	return rc;
#else
	(void)fence_fd;
	(void)timeout_ns;
	return XTC_E_NOSYS;
#endif
}

int
xtc_accel_run_blocking(int (*fn)(void *), void *arg, int *out_result)
{
	if (fn == NULL)
		return XTC_E_INVAL;
	/*
	 * No XTC_HAVE_ACCEL gate: this needs no device support.  fn is the
	 * consumer's own synchronous accelerator call; the pool just runs
	 * it off the loop thread and resumes the fiber with its result.
	 */
	return xtc_blocking_run(fn, arg, out_result);
}
