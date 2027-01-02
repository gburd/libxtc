/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/orc/osproc.c
 *	OS-process spawn + control socket + lifecycle (R3).
 *	See src/inc/xtc_osproc.h for the contract.
 */

#include "xtc_int.h"
#include "xtc_osproc.h"

#if !defined(_WIN32)

#include "xtc_proc.h"
#include "xtc_io.h"
#include "xtc_net.h"
#include "xtc_sim.h"
#include "loop_int.h"   /* __xtc_current_loop: place the sim child fiber */
#include "os_sharp.h"   /* __os_env_get / __os_strlcpy */
#include "proc_int.h"   /* __xtc_fiber_wait_fd / __xtc_fiber_sleep: any caller */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>   /* pthread_sigmask: reset the child's mask post-fork */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;   /* POSIX: the application declares it */

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

/* What the library remembers of the parent's (app.c, log.c), and the
 * io_uring rings. */
int __xtc_io_forked(int closed);
void __xtc_app_forked(void);
void __xtc_log_forked(unsigned lo, unsigned hi);

/* Goes up in a child that closed its parent's descriptors: a handle made
 * before that (xtc_osproc.fd_gen) holds numbers that are not its own. */
static int g_fd_gen;

/* Close every file descriptor at or above `from`, EXCEPT `keep` (or -1
 * for none), just before execvp() so the exec'd image does not inherit
 * the parent's event-loop fds, listening/connected sockets, TLS
 * connections, or any descriptor the embedder happened to have open
 * (CWE-403, fd leak to child).  The runtime CLOEXEC-marks its own fds,
 * but a general spawn primitive cannot assume the same of embedder fds,
 * so this is defense in depth at the exec trust boundary.
 *
 * Must be async-signal-safe: it runs post-fork, pre-exec.  Prefers the
 * close_range(2) syscall (Linux 5.9+, one call); otherwise a bounded
 * close() loop.  close() and the raw syscall are async-signal-safe. */
static void
__child_close_fds_from(int from, int keep)
{
	long maxfd;

#if defined(__linux__) && defined(SYS_close_range)
	if (keep < from) {
		/* No fd to preserve in range: one syscall closes it all. */
		if (syscall(SYS_close_range, (unsigned)from, ~0U, 0U) == 0)
			return;
		/* else fall through to the portable loop (old kernel). */
	} else {
		/* Preserve `keep`: close [from, keep) and (keep, MAX]. */
		if (keep > from &&
		    syscall(SYS_close_range, (unsigned)from,
		        (unsigned)(keep - 1), 0U) != 0)
			goto loop;
		if (syscall(SYS_close_range, (unsigned)(keep + 1), ~0U, 0U) == 0)
			return;
	}
loop:
#endif
	maxfd = sysconf(_SC_OPEN_MAX);
	if (maxfd < 0 || maxfd > 1 << 20)
		maxfd = 1 << 20;   /* sane cap if unlimited/unknown */
	for (long fd = from; fd < maxfd; fd++) {
		if ((int)fd == keep)
			continue;
		(void)close((int)fd);
	}
}

/* Whether a forked callback closes the descriptors it inherited, which
 * on this line the program asks for.  Called in the parent: a child may
 * not read the environment before it execs. */
static int
__fn_closes_fds(void)
{
	char e[2];

	return __os_env_get("XTC_OSPROC_CLOSE_FDS", e, sizeof e) == XTC_OK &&
	    e[0] == '1';
}

struct xtc_osproc {
	pid_t pid;
	int   ctrl_fd;     /* parent end of the control socket, or -1 */
	int   pidfd;       /* Linux pidfd for pollable exit, or -1 */
	int   reaped;      /* 1 once waitpid has collected the child */
	int   status;      /* raw waitpid status, valid when reaped */
	_Atomic int in_call; /* see xtc_osproc_call */
	int   fd_gen;      /* g_fd_gen when it was made */

	/* Deterministic-simulation model.  Under sim there is no real OS
	 * process (a fork'd child runs on the real scheduler/clock, outside
	 * the sim's control -- the same not-coverable boundary FoundationDB
	 * hits, which is why FDB models a "process" as an in-process actor
	 * with a simulated lifecycle rather than fork/exec'ing under sim).
	 * We do the same: the fn-callback child runs as an xtc_proc FIBER
	 * and its lifecycle (running -> exited-with-status, signalled) is
	 * modelled here on the sim clock. */
	int          is_sim;
	_Atomic int  sim_done;     /* 1 once the fiber returned / was killed */
	int          sim_status;   /* raw waitpid-style status when done */
	_Atomic int  sim_signal;   /* last signal delivered (0 = none) */
};

/* Argument for the simulated child fiber. */
struct sim_child_arg {
	struct xtc_osproc *p;
	int  (*fn)(int, void *);
	void  *arg;
};

static _Atomic long g_sim_pid_next = 1;   /* synthetic sim pids */

static void
sim_child_main(void *a)
{
	struct sim_child_arg *ca = a;
	struct xtc_osproc *p = ca->p;
	int r;

	/* A signal delivered before we start (or during) terminates the
	 * child: model SIGKILL/SIGTERM/SIGINT as termination.  Otherwise run
	 * the callback and encode its return as a normal exit status. */
	r = ca->fn(-1, ca->arg);
	if (atomic_load(&p->sim_signal) != 0 && !atomic_load(&p->sim_done)) {
		/* Killed by signal: encode as WIFSIGNALED (low 7 bits = sig). */
		p->sim_status = atomic_load(&p->sim_signal) & 0x7f;
	} else {
		p->sim_status = (r & 0xff) << 8;   /* WIFEXITED, code r */
	}
	atomic_store(&p->sim_done, 1);
	__os_free(ca);
}

/*
 * Everything the exec child needs, prepared in the PARENT so the child
 * does nothing but async-signal-safe work between fork and exec.
 *
 *   ctrl_kv  "XTC_CTRL_FD=<fd>", formatted here, published in the
 *            child by __exec_child (see __exec_prep for why not setenv).
 *   paths    candidate absolute paths for argv[0]: itself if it contains
 *            a '/', else each PATH element + "/" + argv[0] -- the search
 *            execvp would have done, but execvp may allocate and takes
 *            no lock-free path, so it is resolved here instead.  The
 *            child tries each with execve, which is async-signal-safe.
 */
struct exec_prep {
	char  *ctrl_kv;   /* "XTC_CTRL_FD=<n>" or NULL (see __exec_prep) */
	char **paths;     /* NULL-terminated candidate program paths */
	char  *path_buf;  /* backing store for paths[] */
	char **envp;      /* XTC_EXEC_ENV_MAX + 2 slots, filled by the child */
};

/*
 * The most environment entries the exec child passes on; see
 * __exec_child.
 */
#define XTC_EXEC_ENV_MAX 4096

static void
__exec_prep_free(struct exec_prep *xp)
{
	if (xp->ctrl_kv != NULL) __os_free(xp->ctrl_kv);
	if (xp->paths != NULL) __os_free(xp->paths);
	if (xp->path_buf != NULL) __os_free(xp->path_buf);
	if (xp->envp != NULL) __os_free(xp->envp);
	memset(xp, 0, sizeof *xp);
}

static int
__exec_prep(const char *prog, int ctrl_fd, struct exec_prep *xp)
{
	size_t i, plen, n_dirs, blen;
	char pathval[4096];
	const char *d, *e;
	char *w;
	int rc;

	if (prog == NULL || prog[0] == '\0')
		return XTC_E_INVAL;

	/* ---- the child's envp array, allocated here ----
	 * The child fills it (__exec_child) and may not allocate.  Kept off
	 * the child's stack too: the child runs on the forking fiber's stack,
	 * and a 32 KB array there faulted on macOS x86-64, whose stack probe
	 * for a frame that large touches about twice its size below the
	 * stack pointer. */
	if ((rc = __os_calloc(XTC_EXEC_ENV_MAX + 2, sizeof(char *),
	    (void **)&xp->envp)) != XTC_OK)
		return rc;

	/* ---- control fd: passed via a fixed-size string, not setenv ----
	 * The child used to setenv("XTC_CTRL_FD") after fork, which takes
	 * libc's environment lock.  Instead the parent formats the value
	 * NOW and the child builds its envp from its own environ plus this
	 * string (see __exec_child) -- no putenv/setenv, which share the
	 * same lock.  Also NOT a parent-side copy of environ: glibc's
	 * environment lock is private, so walking environ from the parent
	 * races any thread calling setenv directly -- tried, and ASan caught
	 * the snapshot overflowing when an entry grew between the sizing and
	 * copying passes.  The child's environ is its own after fork (no
	 * other thread exists there), so it is read there, lock-free. */
	if (ctrl_fd >= 0) {
		if ((rc = __os_malloc(32, (void **)&xp->ctrl_kv)) != XTC_OK)
			goto fail;
		(void)snprintf(xp->ctrl_kv, 32, "XTC_CTRL_FD=%d", ctrl_fd);
	}

	/* ---- program path candidates ---- */
	plen = strlen(prog);
	if (strchr(prog, '/') != NULL) {
		n_dirs = 1;
		pathval[0] = '\0';
	} else {
		/* PATH lookup the way execvp does it; default like glibc. */
		if (__os_env_get("PATH", pathval, sizeof pathval) != XTC_OK ||
		    pathval[0] == '\0')
			(void)__os_strlcpy(pathval, "/bin:/usr/bin", sizeof pathval);
		for (n_dirs = 1, d = pathval; *d != '\0'; d++)
			if (*d == ':')
				n_dirs++;
	}
	/* n_dirs <= sizeof pathval, so bounding plen bounds the product. */
	if (plen > 65536) {
		rc = XTC_E_RANGE;
		goto fail;
	}
	blen = n_dirs * (plen + 2) + strlen(pathval) + 1;
	if ((rc = __os_calloc(n_dirs + 1, sizeof(char *),
	    (void **)&xp->paths)) != XTC_OK)
		goto fail;
	if ((rc = __os_malloc(blen, (void **)&xp->path_buf)) != XTC_OK)
		goto fail;
	w = xp->path_buf;
	if (strchr(prog, '/') != NULL) {
		memcpy(w, prog, plen + 1);
		xp->paths[0] = w;
	} else {
		for (i = 0, d = pathval; i < n_dirs; i++) {
			size_t dl;
			e = strchr(d, ':');
			dl = (e != NULL) ? (size_t)(e - d) : strlen(d);
			xp->paths[i] = w;
			if (dl == 0) {          /* empty element = current dir */
				*w++ = '.';
			} else {
				memcpy(w, d, dl);
				w += dl;
			}
			*w++ = '/';
			memcpy(w, prog, plen + 1);
			w += plen + 1;
			d = (e != NULL) ? e + 1 : d + dl;
		}
	}
	return XTC_OK;
fail:
	__exec_prep_free(xp);
	return rc;
}

/*
 * Child side, post-fork: build the envp and execve each candidate.
 *
 * Async-signal-safe only: no allocation, no locks.  After fork the child
 * is single-threaded and its environ is a private copy, so reading it is
 * safe here (it is NOT safe in the parent, where any thread may setenv).
 * The envp goes in the array the parent allocated (xp->envp): the
 * inherited entries minus any old XTC_CTRL_FD, plus xp->ctrl_kv.  An
 * environment with more than XTC_EXEC_ENV_MAX entries is truncated
 * rather than allocated for -- far beyond any real environment, and the
 * only alternative (malloc) is exactly what must not happen here.
 * Returns only if every candidate failed (the caller _exit(127)s).
 */
static void
__exec_child(const struct exec_prep *xp, char *const argv[])
{
	char **envp = xp->envp;
	char **ev = environ;
	int i, j = 0;

	for (i = 0; ev != NULL && ev[i] != NULL && j < XTC_EXEC_ENV_MAX; i++) {
		/* An open-coded prefix test: strncmp is not on the POSIX
		 * async-signal-safe list. */
		const char *k = ev[i], *pfx = "XTC_CTRL_FD=";
		while (*pfx != '\0' && *k == *pfx) { k++; pfx++; }
		if (xp->ctrl_kv != NULL && *pfx == '\0')
			continue;
		envp[j++] = ev[i];
	}
	if (xp->ctrl_kv != NULL)
		envp[j++] = xp->ctrl_kv;
	envp[j] = NULL;
	for (i = 0; xp->paths != NULL && xp->paths[i] != NULL; i++)
		(void)execve(xp->paths[i], argv, envp);
}

static int
__pidfd_open(pid_t pid)
{
#if defined(__linux__) && defined(SYS_pidfd_open)
	long fd = syscall(SYS_pidfd_open, pid, 0);
	if (fd < 0) return -1;
	return (int)fd;
#else
	(void)pid;
	return -1;
#endif
}

int
xtc_osproc_spawn(const xtc_osproc_opts_t *uopts, xtc_osproc_t **out)
{
	xtc_osproc_opts_t o;
	const xtc_osproc_opts_t *opts = &o;
	struct xtc_osproc *p;
	struct exec_prep xp;
	sigset_t all, old;
	int sv[2] = { -1, -1 };
	int rc, close_fds;
	pid_t pid;

	memset(&xp, 0, sizeof xp);
	if (out == NULL || uopts == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = __xtc_sized_in(&o, NULL, sizeof o, uopts, 0)) != XTC_OK)
		return rc;
	/* Exactly one of argv / fn. */
	if ((opts->argv == NULL) == (opts->fn == NULL))
		return XTC_E_INVAL;

	if ((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK)
		return rc;
	p->pid = -1;
	p->ctrl_fd = -1;
	p->pidfd = -1;
	p->fd_gen = g_fd_gen;

	/* Deterministic simulation: model the fn-callback child as an
	 * in-process fiber with a simulated lifecycle (FoundationDB's
	 * "process = actor" pattern), instead of fork()ing a real child
	 * whose scheduling/clock the sim cannot control.  The exec (argv)
	 * path has no in-process equivalent -- there is no real program to
	 * run under sim -- and the live control SOCKET would need a real
	 * kernel socketpair, so both decline cleanly under sim (a consumer
	 * that needs them is exercising the not-coverable real-kernel tier,
	 * matching FDB pushing real exec out to fdbmonitor).  The common
	 * "run isolated work, collect its exit status" contract IS
	 * modelled.  ADDITIVE: gated on __xtc_sim_active(); the production
	 * fork path below is byte-identical. */
	if (__xtc_sim_active()) {
		struct sim_child_arg *ca;
		xtc_pid_t cpid;
		if (opts->argv != NULL || opts->ctrl_socket) {
			__os_free(p);
			return XTC_E_NOSYS;   /* real-kernel tier, not simulated */
		}
		if (__os_calloc(1, sizeof *ca, (void **)&ca) != XTC_OK) {
			__os_free(p);
			return XTC_E_NOMEM;
		}
		p->is_sim = 1;
		p->pid = (pid_t)atomic_fetch_add(&g_sim_pid_next, 1);
		atomic_init(&p->sim_done, 0);
		atomic_init(&p->sim_signal, 0);
		ca->p = p;
		ca->fn = opts->fn;
		ca->arg = opts->arg;
		if (xtc_proc_spawn(__xtc_current_loop, sim_child_main, ca,
		    NULL, &cpid) != XTC_OK) {
			__os_free(ca);
			__os_free(p);
			return XTC_E_INTERNAL;
		}
		*out = p;
		return XTC_OK;
	}

	if (opts->ctrl_socket) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
			__os_free(p);
			return XTC_E_INTERNAL;
		}
#if defined(SO_NOSIGPIPE)
		/* Where send() has no MSG_NOSIGNAL (macOS), a write to a dead
		 * child must return EPIPE, not kill the parent. */
		{
			int one = 1;
			(void)setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one,
			    sizeof one);
			(void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one,
			    sizeof one);
		}
#endif
	}

	/*
	 * Exec path: build the child's environment NOW, in the parent.
	 * The child used to snprintf + setenv("XTC_CTRL_FD") between fork
	 * and exec; setenv takes libc's environment lock and may allocate,
	 * and a parent thread holding that lock at the moment of fork left
	 * the child wedged in __add_to_environ forever (reproduced 5/5 with
	 * threads doing setenv/unsetenv).  Only async-signal-safe calls are
	 * legal there, so everything the child needs -- the envp and the
	 * resolved program path -- is prepared here and it just execve()s.
	 */
	if (opts->argv != NULL &&
	    (rc = __exec_prep(opts->argv[0], opts->ctrl_socket ? sv[1] : -1,
	    &xp)) != XTC_OK) {
		if (sv[0] >= 0) { (void)close(sv[0]); (void)close(sv[1]); }
		__os_free(p);
		return rc;
	}

	close_fds = opts->fn != NULL && __fn_closes_fds();
	/* No signal reaches the child before it has forgotten the parent's
	 * handlers (__xtc_app_forked). */
	sigfillset(&all);
	(void)pthread_sigmask(SIG_SETMASK, &all, &old);
	pid = fork();
	if (pid != 0)
		(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (pid < 0) {
		if (sv[0] >= 0) { (void)close(sv[0]); (void)close(sv[1]); }
		__exec_prep_free(&xp);
		__os_free(p);
		return XTC_E_INTERNAL;
	}

	if (pid == 0) {
		/* ---- child ---- async-signal-safe only until exec/fn ---- */
		int child_fd = -1;
		__xtc_app_forked();
		/* Reset the signal mask to a clean default.  The parent was a
		 * proc fiber, whose ucontext uc_sigmask blocks all signals
		 * (except the preemption timer) so process-directed signals do
		 * not land on runtime scheduler threads; that mask is inherited
		 * across fork and would leave this child (and any image it
		 * exec's) with everything blocked -- breaking its own signal
		 * handling and any wait that relies on delivery.  A fresh child
		 * process must start from an empty mask.  pthread_sigmask is
		 * async-signal-safe. */
		{
			sigset_t empty;
			sigemptyset(&empty);
			(void)pthread_sigmask(SIG_SETMASK, &empty, NULL);
		}
		if (opts->ctrl_socket) {
			(void)close(sv[0]);     /* parent end */
			child_fd = sv[1];
		}
		if (close_fds) {
			/* The callback may reuse the numbers, so what
			 * remembers one must forget it. */
			__xtc_log_forked(3, ~0U);
			g_fd_gen++;
			__child_close_fds_from(3, child_fd);
		}
		if (opts->fn != NULL) {
			int r;
			if (__xtc_io_forked(close_fds) != XTC_OK)
				_exit(127);
			r = opts->fn(child_fd, opts->arg);
			_exit(r & 0xff);
		}
		/* exec path.  The control fd (intentionally not CLOEXEC) is
		 * published as XTC_CTRL_FD in xp.envp, built by the parent. */
		/* Do not leak the parent's fds (loop/epoll/uring, sockets, TLS,
		 * embedder fds) into the exec'd image; keep only std{in,out,err}
		 * and the control fd.  Defense in depth at the exec boundary. */
		__child_close_fds_from(3, child_fd);
		__exec_child(&xp, opts->argv);  /* execve only; never returns */
		_exit(127);                     /* exec failed */
	}
	__exec_prep_free(&xp);

	/* ---- parent ---- */
	p->pid = pid;
	if (opts->ctrl_socket) {
		int fl;
		(void)close(sv[1]);             /* child end */
		p->ctrl_fd = sv[0];
		fl = fcntl(p->ctrl_fd, F_GETFL, 0);  /* XTC_BLOCKING_OK: fd flag query */
		if (fl != -1) (void)fcntl(p->ctrl_fd, F_SETFL, fl | O_NONBLOCK);  /* XTC_BLOCKING_OK: fd flag set */
		(void)fcntl(p->ctrl_fd, F_SETFD, FD_CLOEXEC);  /* XTC_BLOCKING_OK: fd flag set */
	}
	p->pidfd = __pidfd_open(pid);
	*out = p;
	return XTC_OK;
}

long
xtc_osproc_pid(const xtc_osproc_t *p)
{
	return (p != NULL) ? (long)p->pid : -1;
}

int
xtc_osproc_ctrl_fd(const xtc_osproc_t *p)
{
	return (p != NULL) ? p->ctrl_fd : -1;
}

int
xtc_osproc_signal(const xtc_osproc_t *p, int sig)
{
	if (p == NULL || p->pid <= 0)
		return XTC_E_INVAL;
	if (p->is_sim) {
		/* Model the signal: record it, and for a terminating signal
		 * mark the (not-yet-exited) child done with a signalled
		 * status.  A cooperative child could also observe sim_signal. */
		xtc_osproc_t *m = (xtc_osproc_t *)p;   /* atomics are mutable */
		if (atomic_load(&m->sim_done))
			return XTC_E_INVAL;             /* already exited */
		atomic_store(&m->sim_signal, sig);
		if (sig == 9 /*SIGKILL*/ || sig == 15 /*SIGTERM*/ ||
		    sig == 2 /*SIGINT*/) {
			m->sim_status = sig & 0x7f;     /* WIFSIGNALED */
			atomic_store(&m->sim_done, 1);
		}
		return XTC_OK;
	}
	if (p->reaped)
		return XTC_E_INVAL;             /* already exited */
	if (kill(p->pid, sig) != 0)
		return XTC_E_INTERNAL;
	return XTC_OK;
}

int
xtc_osproc_try_wait(xtc_osproc_t *p, int *status)
{
	pid_t r;
	int st = 0;

	if (p == NULL || p->pid <= 0)
		return XTC_E_INVAL;
	if (p->is_sim) {
		if (p->reaped) {
			if (status != NULL) *status = p->status;
			return XTC_OK;
		}
		if (!atomic_load(&((xtc_osproc_t *)p)->sim_done))
			return XTC_E_AGAIN;             /* still running */
		((xtc_osproc_t *)p)->reaped = 1;
		((xtc_osproc_t *)p)->status = p->sim_status;
		if (status != NULL) *status = p->sim_status;
		return XTC_OK;
	}
	if (p->reaped) {
		if (status != NULL) *status = p->status;
		return XTC_OK;
	}
	do {
		r = waitpid(p->pid, &st, WNOHANG);  /* XTC_BLOCKING_OK: WNOHANG never blocks */
	} while (r < 0 && errno == EINTR);
	if (r == 0)
		return XTC_E_AGAIN;             /* still running */
	if (r < 0)
		return XTC_E_INTERNAL;
	p->reaped = 1;
	p->status = st;
	if (status != NULL) *status = st;
	return XTC_OK;
}

int
xtc_osproc_wait(xtc_osproc_t *p, int *status, int64_t timeout_ns)
{
	int rc;
	int64_t waited = 0;
	const int64_t slice = 10LL * 1000 * 1000;   /* 10ms poll fallback */

	if (p == NULL || p->pid <= 0)
		return XTC_E_INVAL;

	for (;;) {
		rc = xtc_osproc_try_wait(p, status);
		if (rc != XTC_E_AGAIN)
			return rc;              /* exited (OK) or error */

		if (p->pidfd >= 0) {
			/* Park on the pidfd: readable once the child exits.
			 * XTC_E_INVAL (another fiber already waits on this
			 * pidfd: xtc_xproc_destroy's reap beside the shadow)
			 * and __XTC_NOT_FIBER fall through to the poll.
			 * Through 2.1.13 that poll called xtc_proc_sleep,
			 * which refuses a plain thread, so a wait off a fiber
			 * spun and its timeout passed at once. */
			int prc = __xtc_fiber_wait_fd(p->pidfd,
			    XTC_IO_READABLE, timeout_ns);
			if (prc == XTC_E_AGAIN)
				return XTC_E_AGAIN; /* timeout */
			if (prc == XTC_OK)
				continue;           /* woken: reap */
			if (prc != XTC_E_INVAL && prc != __XTC_NOT_FIBER)
				return prc;
		}

		/* No pidfd, or not on a fiber: poll.  Sleep a slice (bounded
		 * by the deadline) and retry; a fiber parks, so this never
		 * blocks a loop thread. */
		if (timeout_ns >= 0 && waited >= timeout_ns)
			return XTC_E_AGAIN;
		{
			int64_t nap = slice;
			if (timeout_ns >= 0 && timeout_ns - waited < nap)
				nap = timeout_ns - waited;
			(void)__xtc_fiber_sleep(nap);
			waited += nap;
		}
	}
}

/*
 * Whether p came with the fork to a child that closed its descriptors:
 * their numbers name whatever this process has opened since.
 *
 * PUBLIC: int __xtc_osproc_fds_gone __P((const xtc_osproc_t *));
 */
int
__xtc_osproc_fds_gone(const xtc_osproc_t *p)
{
	return p->fd_gen != g_fd_gen;
}

void
xtc_osproc_destroy(xtc_osproc_t *p)
{
	if (p == NULL)
		return;
	if (p->is_sim) {
		/* No real fds or child; the fiber (if still running) is owned by
		 * the executor and will complete on the sim clock.  Just free
		 * the handle. */
		__os_free(p);
		return;
	}
	if (p->ctrl_fd >= 0 && !__xtc_osproc_fds_gone(p))
		(void)close(p->ctrl_fd);
	if (p->pidfd >= 0 && !__xtc_osproc_fds_gone(p))
		(void)close(p->pidfd);
	/* Best-effort reap so an already-exited child does not linger as a
	 * zombie; a still-running child is left for the caller. */
	if (!p->reaped && p->pid > 0) {
		int st = 0;
		(void)waitpid(p->pid, &st, WNOHANG);  /* XTC_BLOCKING_OK: WNOHANG */
	}
	__os_free(p);
}

int
xtc_osproc_isolated_spawn(const char *name, int (*fn)(int, void *),
                          void *arg, xtc_osproc_t **out)
{
	xtc_osproc_opts_t o;
	memset(&o, 0, sizeof o);
	o.size = sizeof o;
	o.name = name;
	o.fn = fn;
	o.arg = arg;
	o.ctrl_socket = 1;
	return xtc_osproc_spawn(&o, out);
}

/* io_net.c */
int __xtc_net_send_frame_deadline(int fd, const void *buf, size_t len,
    int64_t deadline_ns);

/*
 * The frames carry no request id (a worker may write them by hand), so
 * the only thing that pairs a reply with its request is that the channel
 * holds no other.  p->in_call is therefore set from before the first
 * byte is sent until the reply is complete.  Any other way out of the
 * call, the caller killed in its wait included, leaves it set, and the
 * handle answers XTC_E_INVAL from then on rather than hand a later
 * request an earlier one's reply.
 */
int
xtc_osproc_call(xtc_osproc_t *p, const void *req, size_t req_len,
                void **reply, size_t *reply_len, size_t max_reply,
                int64_t timeout_ns)
{
	int64_t deadline = -1, now = 0, left = timeout_ns;
	int fd, rc;

	if (p == NULL || reply == NULL || reply_len == NULL ||
	    (req == NULL && req_len > 0) || req_len > 0xFFFFFFFFu)
		return XTC_E_INVAL;
	*reply = NULL;
	*reply_len = 0;
	fd = xtc_osproc_ctrl_fd(p);
	if (fd < 0) return XTC_E_INVAL;
	if (atomic_exchange_explicit(&p->in_call, 1,
	        memory_order_acq_rel))
		return XTC_E_INVAL;
	if (timeout_ns >= 0) {
		(void)__os_clock_mono(&now);
		deadline = timeout_ns > INT64_MAX - now ? INT64_MAX :
		    now + timeout_ns;
	}
	rc = __xtc_net_send_frame_deadline(fd, req, req_len, deadline);
	if (rc == XTC_OK) {
		if (timeout_ns > 0) {
			(void)__os_clock_mono(&now);
			left = deadline > now ? deadline - now : 0;
		}
		rc = xtc_net_recv_frame(fd, reply, reply_len, max_reply, left);
	}
	if (rc == XTC_OK)
		atomic_store_explicit(&p->in_call, 0, memory_order_release);
	return rc;
}

int
xtc_osproc_serve(int ctrl_fd, xtc_osproc_handler_fn handler, void *arg)
{
	if (ctrl_fd < 0 || handler == NULL) return XTC_E_INVAL;
	for (;;) {
		void  *req = NULL, *reply = NULL;
		size_t req_len = 0, reply_len = 0;
		int    rc, hr;
		rc = xtc_net_recv_frame(ctrl_fd, &req, &req_len, 0, -1);
		if (rc != XTC_OK)
			return XTC_OK;   /* peer closed: clean stop */
		hr = handler(req, req_len, &reply, &reply_len, arg);
		__os_free(req);
		if (hr != XTC_OK) {
			free(reply);   /* XTC_RAW_OK: reply is malloc'd by the user handler (see xtc_osproc.h), freed with the matching free */
			return hr;
		}
		rc = xtc_net_send_frame(ctrl_fd, reply, reply_len);
		free(reply);   /* XTC_RAW_OK: user-handler-malloc'd reply */
		if (rc != XTC_OK)
			return rc;
	}
}

#else  /* _WIN32 -- fork/exec + pidfd have no Windows equivalent yet */

int  xtc_osproc_spawn(const xtc_osproc_opts_t *opts, xtc_osproc_t **out)
{
	if (out) *out = NULL;
	if (opts == NULL || opts->size < sizeof(size_t)) return XTC_E_INVAL;
	return XTC_E_NOSYS;
}
long xtc_osproc_pid(const xtc_osproc_t *p) { (void)p; return -1; }
int  xtc_osproc_ctrl_fd(const xtc_osproc_t *p) { (void)p; return -1; }
int  xtc_osproc_signal(const xtc_osproc_t *p, int sig) { (void)p; (void)sig; return XTC_E_NOSYS; }
int  xtc_osproc_try_wait(xtc_osproc_t *p, int *status) { (void)p; (void)status; return XTC_E_NOSYS; }
int  xtc_osproc_wait(xtc_osproc_t *p, int *status, int64_t t) { (void)p; (void)status; (void)t; return XTC_E_NOSYS; }
void xtc_osproc_destroy(xtc_osproc_t *p) { (void)p; }

int xtc_osproc_isolated_spawn(const char *n, int (*f)(int, void *), void *a, xtc_osproc_t **o)
{ (void)n; (void)f; (void)a; (void)o; return XTC_E_NOSYS; }
int xtc_osproc_call(xtc_osproc_t *p, const void *r, size_t rl, void **rp, size_t *rpl, size_t m, int64_t t)
{ (void)p; (void)r; (void)rl; (void)rp; (void)rpl; (void)m; (void)t; return XTC_E_NOSYS; }
int xtc_osproc_serve(int fd, xtc_osproc_handler_fn h, void *a)
{ (void)fd; (void)h; (void)a; return XTC_E_NOSYS; }

#endif /* _WIN32 */
