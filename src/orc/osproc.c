/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/orc/osproc.c
 *	OS-process spawn + control socket + lifecycle (R3).
 *	Three implementations: POSIX (fork/exec, a pidfd or a WNOHANG
 *	poll, a socketpair), the simulator's model of the fn-callback
 *	child as a fiber, and Windows (CreateProcess, a wait
 *	registration on the process handle, no fn child and no control
 *	socket).  See src/inc/xtc_osproc.h for the contract and the one
 *	place the three differ.
 */

#include "xtc_int.h"
#include "xtc_osproc.h"
#include "xtc_net.h"    /* the framed call/serve, shared by both platforms */

#include <stdlib.h>     /* free: the user handler's reply (xtc_osproc_serve) */
#include <string.h>

#include "proc_int.h"   /* __xtc_fiber_wait_fd / __xtc_fiber_sleep: any caller */

#if !defined(_WIN32)

#include "xtc_proc.h"
#include "xtc_io.h"
#include "sim_int.h"
#include "loop_int.h"   /* __xtc_current_loop: place the sim child fiber */
#include "os_sharp.h"   /* __os_env_get / __os_strlcpy */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>   /* pthread_sigmask: reset the child's mask post-fork */
#include <stdio.h>
#include <unistd.h>

extern char **environ;   /* POSIX: the application declares it */

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>

#if defined(__linux__) || defined(__FreeBSD__)
#include <sys/syscall.h>
#endif

/* What the library remembers of the parent's descriptors, by number
 * (app.c, xproc.c, tls_fd.c, log.c), and the io_uring rings. */
int __xtc_io_forked(int closed);
void __xtc_app_forked(void);
void __xtc_xproc_forked(void);
void __xtc_tls_fd_forked(unsigned lo, unsigned hi);
void __xtc_log_forked(unsigned lo, unsigned hi);
void __xtc_thrd_wait_forked(void);

/* Goes up in a child that closed its parent's descriptors: a handle made
 * before that (xtc_osproc.fd_gen) holds numbers that are not its own. */
static int g_fd_gen;

/* Close the descriptors lo to hi, which the child may then reuse.
 * Async-signal-safe. */
static void
__child_close_range(unsigned lo, unsigned hi)
{
	long fd, maxfd;

#if !defined(XTC_AMALGAMATION) /* which has no TLS, and so no table */
	__xtc_tls_fd_forked(lo, hi);
#endif
	__xtc_log_forked(lo, hi);
#if defined(SYS_close_range)
	if (syscall(SYS_close_range, lo, hi, 0) == 0)
		return;            /* else a kernel without it */
#endif
	maxfd = sysconf(_SC_OPEN_MAX);
	if (maxfd < 0 || maxfd > 1 << 20)
		maxfd = 1 << 20;   /* sane cap if unlimited/unknown */
	for (fd = (long)lo; fd < maxfd && fd <= (long)hi; fd++)
		(void)close((int)fd);
}

/*
 * In the child: close every descriptor above stderr but keep[0..n),
 * which is sorted.  The child must not hold the parent's loop, its
 * listening and connected sockets, another child's control channel, or
 * whatever else the embedder has open (CWE-403), and close-on-exec
 * covers neither a child that does not exec nor a descriptor the
 * embedder did not mark.  Async-signal-safe.
 */
static void
__child_close_fds(const int *keep, size_t n)
{
	unsigned lo = STDERR_FILENO + 1;
	size_t i;

	for (i = 0; i < n; i++) {
		if ((unsigned)keep[i] < lo)
			continue;        /* a standard one, or a duplicate */
		if ((unsigned)keep[i] > lo)
			__child_close_range(lo, (unsigned)keep[i] - 1);
		lo = (unsigned)keep[i] + 1;
	}
	__child_close_range(lo, ~0U);
}

static int
__fd_cmp(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;

	return (x > y) - (x < y);
}

/* The child's sorted keep list: the caller's and child_fd (-1: none).
 * *out is the caller's to free, NULL for none. */
static int
__keep_list(const xtc_osproc_opts_t *o, int child_fd, int **out, size_t *n)
{
	size_t i, nk = o->n_keep_fds > 0 ? (size_t)o->n_keep_fds : 0;
	int rc;

	*out = NULL;
	*n = 0;
	if (nk > 1 << 20 || (nk > 0 && o->keep_fds == NULL) ||
	    o->n_keep_fds < XTC_OSPROC_KEEP_ALL)
		return XTC_E_INVAL;
	for (i = 0; i < nk; i++)
		if (o->keep_fds[i] < 0)
			return XTC_E_INVAL;
	if (nk == 0 && child_fd < 0)
		return XTC_OK;
	if ((rc = __os_calloc(nk + 1, sizeof **out, (void **)out)) != XTC_OK)
		return rc;
	if (nk > 0)
		memcpy(*out, o->keep_fds, nk * sizeof **out);
	if (child_fd >= 0)
		(*out)[nk++] = child_fd;
	qsort(*out, nk, sizeof **out, __fd_cmp);
	*n = nk;
	return XTC_OK;
}

struct xtc_osproc {
	pid_t pid;
	int   ctrl_fd;     /* parent end of the control socket, or -1 */
	int   pidfd;       /* Linux pidfd for pollable exit, or -1 */
	int   reaped;      /* 1 once waitpid has collected the child */
	int   status;      /* raw waitpid status, valid when reaped */
	int   in_call;     /* see xtc_osproc_call */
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
	int sim_done;              /* 1 once the fiber returned / was killed */
	int          sim_status;   /* raw waitpid-style status when done */
	int sim_signal;            /* last signal delivered (0 = none) */
};

/* Argument for the simulated child fiber. */
struct sim_child_arg {
	struct xtc_osproc *p;
	int  (*fn)(int, void *);
	void  *arg;
};

static long g_sim_pid_next = 1; /* synthetic sim pids */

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
	if (xtc_atomic_load_i32(&p->sim_signal, xtc_mo_seq_cst) != 0 &&
	    !xtc_atomic_load_i32(&p->sim_done, xtc_mo_seq_cst)) {
		/* Killed by signal: encode as WIFSIGNALED (low 7 bits = sig). */
		p->sim_status =
		    xtc_atomic_load_i32(&p->sim_signal, xtc_mo_seq_cst) & 0x7f;
	} else {
		p->sim_status = (r & 0xff) << 8;   /* WIFEXITED, code r */
	}
	xtc_atomic_store_i32(&p->sim_done, 1, xtc_mo_seq_cst);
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

/* The PATH value __exec_prep searches, bounded like any environment
 * read here. */
#define XTC_EXEC_PATH_MAX 4096

static int
__exec_prep(const char *prog, int ctrl_fd, struct exec_prep *xp)
{
	size_t i, plen, n_dirs, blen;
	char *pathval = NULL;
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
	if ((rc = __os_malloc(XTC_EXEC_PATH_MAX, (void **)&pathval)) !=
	    XTC_OK)
		goto fail;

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
		if (__os_env_get("PATH", pathval, XTC_EXEC_PATH_MAX) !=
		    XTC_OK || pathval[0] == '\0')
			(void)__os_strlcpy(pathval, "/bin:/usr/bin",
			    XTC_EXEC_PATH_MAX);
		for (n_dirs = 1, d = pathval; *d != '\0'; d++)
			if (*d == ':')
				n_dirs++;
	}
	/* n_dirs <= XTC_EXEC_PATH_MAX, so bounding plen bounds the
	 * product. */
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
	__os_free(pathval);
	return XTC_OK;
fail:
	if (pathval != NULL)
		__os_free(pathval);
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
	sigset_t all, empty, old;
	int sv[2] = { -1, -1 };
	int *keep = NULL;
	size_t n_keep = 0;
	int rc;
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
		p->pid = (pid_t)xtc_atomic_fetch_add_long(&g_sim_pid_next, 1,
		    xtc_mo_seq_cst);
		xtc_atomic_store_i32(&p->sim_done, 0, xtc_mo_relaxed);
		xtc_atomic_store_i32(&p->sim_signal, 0, xtc_mo_relaxed);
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
	if ((rc = __keep_list(opts, sv[1], &keep, &n_keep)) != XTC_OK ||
	    (opts->argv != NULL &&
	        (rc = __exec_prep(opts->argv[0], sv[1], &xp)) != XTC_OK)) {
		if (sv[0] >= 0) { (void)close(sv[0]); (void)close(sv[1]); }
		__os_free(keep);
		__os_free(p);
		return rc;
	}

	/* No signal reaches the child before it has forgotten the parent's
	 * handlers (__xtc_app_forked). */
	sigfillset(&all);
	sigemptyset(&empty);
	(void)pthread_sigmask(SIG_SETMASK, &all, &old);
	pid = fork();
	if (pid != 0)
		(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (pid < 0) {
		if (sv[0] >= 0) { (void)close(sv[0]); (void)close(sv[1]); }
		__exec_prep_free(&xp);
		__os_free(keep);
		__os_free(p);
		return XTC_E_INTERNAL;
	}

	if (pid == 0) {
		/* ---- child ---- async-signal-safe only until exec/fn ---- */
		if (sv[0] >= 0)
			(void)close(sv[0]);     /* parent end */
		__xtc_app_forked();
		__xtc_xproc_forked();
		if (opts->fn != NULL &&
		    __xtc_io_forked(opts->n_keep_fds != XTC_OSPROC_KEEP_ALL) !=
		        XTC_OK)
			_exit(127);
		if (opts->n_keep_fds != XTC_OSPROC_KEEP_ALL) {
			g_fd_gen++;
			__xtc_thrd_wait_forked();
			__child_close_fds(keep, n_keep);
		}
		/* Start the child from an empty signal mask.  A proc fiber's
		 * blocks all signals (except the preemption timer) so
		 * process-directed ones do not land on runtime scheduler
		 * threads; inherited, it would leave this child (and any image
		 * it exec's) with everything blocked. */
		(void)pthread_sigmask(SIG_SETMASK, &empty, NULL);
		if (opts->fn != NULL) {
			int r = opts->fn(sv[1], opts->arg);
			_exit(r & 0xff);
		}
		/* exec path.  The control fd (intentionally not CLOEXEC) is
		 * published as XTC_CTRL_FD in xp.envp, built by the parent. */
		__exec_child(&xp, opts->argv);  /* execve only; never returns */
		_exit(127);                     /* exec failed */
	}
	__exec_prep_free(&xp);
	__os_free(keep);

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
		if (xtc_atomic_load_i32(&m->sim_done, xtc_mo_seq_cst))
			return XTC_E_INVAL;             /* already exited */
		xtc_atomic_store_i32(&m->sim_signal, sig, xtc_mo_seq_cst);
		if (sig == 9 /*SIGKILL*/ || sig == 15 /*SIGTERM*/ ||
		    sig == 2 /*SIGINT*/) {
			m->sim_status = sig & 0x7f;     /* WIFSIGNALED */
			xtc_atomic_store_i32(&m->sim_done, 1, xtc_mo_seq_cst);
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
		if (!xtc_atomic_load_i32(&((xtc_osproc_t *)p)->sim_done,
		        xtc_mo_seq_cst))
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
			 * pidfd: xtc_xproc_destroy's reap beside the shadow),
			 * XTC_E_RESOURCE (a pidfd the io backend cannot take,
			 * such as one past FD_SETSIZE on select) and
			 * XTC_E_STATE (not on a fiber) fall through to the
			 * poll.  Until 2.8 that poll called xtc_proc_sleep,
			 * which refuses a plain thread, so a wait off a fiber
			 * spun and its timeout passed at once. */
			int prc = __xtc_fiber_wait_fd(p->pidfd,
			    XTC_IO_READABLE, timeout_ns);
			if (prc == XTC_E_TIMEDOUT)
				return XTC_E_TIMEDOUT;
			if (prc == XTC_OK)
				continue;           /* woken: reap */
			if (prc != XTC_E_INVAL && prc != XTC_E_RESOURCE &&
			    prc != XTC_E_STATE)
				return prc;
		}

		/* No pidfd, or not on a fiber: poll.  Sleep a slice (bounded
		 * by the deadline) and retry; a fiber parks, so this never
		 * blocks a loop thread. */
		if (timeout_ns >= 0 && waited >= timeout_ns)
			return timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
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

#else  /* _WIN32 */

/*
 * The Windows port.  CreateProcess gives the exec (argv) path the same
 * contract as fork+execve does on POSIX; the fork-a-callback (fn) path
 * has no Windows form and declines, and so does the control socket,
 * which exists for it (see xtc_osproc.h for the two differences and
 * why).  The ANSI entry points, as everywhere else in the library: an
 * xtc_osproc_opts_t carries char argv, so a wide CreateProcessW would
 * widen through the ANSI code page and gain nothing.  What is shared
 * with POSIX -- xtc_osproc_isolated_spawn, _call, _serve -- sits below
 * the #endif.
 */

#include "xtc_proc.h"
#include "xtc_sync.h"
#include "os_sharp.h"   /* __os_env_get: the guarded PATH read */
#include "os_time.h"   /* __os_clock_mono: xtc_osproc_wait's deadline */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

struct xtc_osproc {
	HANDLE         h;        /* the process, or INVALID_HANDLE_VALUE */
	HANDLE         wait;     /* RegisterWaitForSingleObject, or NULL */
	DWORD          pid;
	xtc_notify_t  *exited;    /* signalled by the wait callback */
	int            reaped;    /* 1 once the status has been collected */
	int            status;    /* waitpid-style status, valid when reaped */
	int            killsig;   /* the signal TerminateProcess stood in for */
	int            in_call;   /* see xtc_osproc_call */
};

/*
 * The XTC_E_* code of a Win32 error.  The POSIX side returns only
 * XTC_E_INVAL, XTC_E_NOMEM and XTC_E_INTERNAL from its spawn, plus
 * XTC_E_NOTFOUND for a program that is not there (what the POSIX child
 * reports as exit 127 after every execve failed); this keeps to those.
 */
static int
win_err(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:		return XTC_E_NOTFOUND;
	case ERROR_NOT_ENOUGH_MEMORY:
	case ERROR_OUTOFMEMORY:			return XTC_E_NOMEM;
	default:				return XTC_E_INTERNAL;
	}
}

/*
 * One argument, appended to *w in the form CommandLineToArgvW (and the
 * C run-time's own startup code) parses back to it: quoted if it holds
 * a space, a tab, a quote or nothing at all, with the backslashes that
 * precede a quote doubled and the quote itself escaped.  Advances *w.
 * Returns the number of characters it wrote, so a first pass with w ==
 * NULL sizes the buffer.
 */
static size_t
win_quote_arg(const char *a, char **w)
{
	size_t n = 0, slashes, i;
	int quote;

#define PUT(c) do { if (w != NULL) *(*w)++ = (c); n++; } while (0)
	quote = a[0] == '\0' || strpbrk(a, " \t\"") != NULL;
	if (quote)
		PUT('"');
	for (i = 0; a[i] != '\0'; i++) {
		if (a[i] == '\\') {
			for (slashes = 0; a[i] == '\\'; i++)
				slashes++;
			/* Backslashes are literal unless a quote (or, inside
			 * quotes, the closing one) follows them. */
			if (a[i] == '\0') {
				slashes *= quote ? 2 : 1;
				while (slashes-- > 0)
					PUT('\\');
				break;
			}
			if (a[i] == '"')
				slashes *= 2;
			while (slashes-- > 0)
				PUT('\\');
		}
		if (a[i] == '"')
			PUT('\\');
		PUT(a[i]);
	}
	if (quote)
		PUT('"');
#undef PUT
	return n;
}

/*
 * The command line of an argv, allocated into *out (the caller frees it
 * with __os_free).  Sized by a first pass, so the join cannot overrun.
 */
static int
win_cmdline(char *const argv[], char **out)
{
	size_t n = 1;            /* the terminator */
	char *buf, *w;
	int i, rc;

	for (i = 0; argv[i] != NULL; i++)
		n += win_quote_arg(argv[i], NULL) + 1;   /* + a separator */
	if ((rc = __os_malloc(n, (void **)&buf)) != XTC_OK)
		return rc;
	w = buf;
	for (i = 0; argv[i] != NULL; i++) {
		if (i > 0)
			*w++ = ' ';
		(void)win_quote_arg(argv[i], &w);
	}
	*w = '\0';
	*out = buf;
	return XTC_OK;
}

/*
 * The program argv[0] names, resolved to a path, in prog (cap bytes).
 * CreateProcess resolves a bare name itself, but only when handed a
 * command line with no application name -- and then it also splits an
 * unquoted path at each space and tries every prefix, so a command line
 * naming C:\Program Files\x\y.exe can run C:\Program.exe.  Resolving
 * here closes that and mirrors what the POSIX side does in the parent
 * before the fork.
 *
 * A name holding a path separator is used as it stands, as execvp does
 * not search one.  A bare name is searched for in PATH and nowhere
 * else: SearchPath's default order would try this program's directory
 * and THE CURRENT DIRECTORY first, so a file dropped in the working
 * directory would be run in place of the command the caller named, and
 * a library's spawn primitive must not do that to its embedder.  Naming
 * the path list explicitly is also what makes this the same search
 * execvp does, which is what xtc_osproc(3) promises.  SearchPath
 * appends .exe to a name with no extension.
 *
 * NB: an EMPTY element of PATH still means the current directory, in
 * SearchPath and in execvp alike (__exec_prep writes "." for one), so a
 * PATH that asks for the current directory gets it on both platforms.
 * The point here is that the current directory is not searched when
 * PATH does not ask.
 */
static int
win_resolve_prog(const char *arg0, char *prog, DWORD cap)
{
	/* 32767 characters is the most an environment variable holds, so
	 * a PATH is never cut short here: a cut one lost its tail, and a
	 * program in a directory there could no longer be found.  On the
	 * heap, as a spawn may run on any thread. */
	enum { PATH_CAP = 32768 };
	char *path = NULL;
	const char *ext;
	DWORD n;
	int rc;

	if (arg0 == NULL || arg0[0] == '\0')
		return XTC_E_INVAL;
	if (strpbrk(arg0, "\\/") != NULL) {
		n = GetFullPathNameA(arg0, cap, prog, NULL);
		if (n == 0)
			return win_err(GetLastError());
		return n >= cap ? XTC_E_RANGE : XTC_OK;
	}
	if ((rc = __os_malloc(PATH_CAP, (void **)&path)) != XTC_OK)
		return rc;
	/* Through the guarded wrapper, never raw getenv: the environment is
	 * ambient host state (and the POSIX side reads PATH the same way).
	 * With no PATH, the system directory alone, which is where the
	 * programs a spawn without a PATH could still mean live. */
	if (__os_env_get("PATH", path, PATH_CAP) != XTC_OK ||
	    path[0] == '\0') {
		if (GetSystemDirectoryA(path, (UINT)PATH_CAP) == 0) {
			__os_free(path);
			return XTC_E_INTERNAL;
		}
	}
	ext = strrchr(arg0, '.');
	n = SearchPathA(path, arg0, ext != NULL ? NULL : ".exe", cap, prog,
	    NULL);
	rc = n == 0 ? win_err(GetLastError()) :
	    n >= cap ? XTC_E_RANGE : XTC_OK;
	__os_free(path);
	return rc;
}

/*
 * The three standard handles the child gets, as inheritable duplicates
 * of this process's own (or of NUL where it has none, so the child
 * always has all three and a write to its stdout cannot fail for want
 * of a handle).  Duplicates rather than the originals because the
 * handle list below requires every handle in it to be inheritable, and
 * marking the parent's own std handles inheritable would change them
 * for every other CreateProcess in the process.  The caller closes
 * what this wrote on both the success and the failure path.
 */
static int
win_std_handles(HANDLE out[3])
{
	static const DWORD which[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE,
		STD_ERROR_HANDLE };
	HANDLE nul = INVALID_HANDLE_VALUE, src;
	int i, rc = XTC_OK;

	for (i = 0; i < 3; i++)
		out[i] = INVALID_HANDLE_VALUE;
	for (i = 0; i < 3; i++) {
		src = GetStdHandle(which[i]);
		if (src == NULL || src == INVALID_HANDLE_VALUE) {
			if (nul == INVALID_HANDLE_VALUE) {
				nul = CreateFileA("NUL",
				    GENERIC_READ | GENERIC_WRITE,
				    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				    OPEN_EXISTING, 0, NULL);
				if (nul == INVALID_HANDLE_VALUE) {
					rc = win_err(GetLastError());
					break;
				}
			}
			src = nul;
		}
		if (!DuplicateHandle(GetCurrentProcess(), src,
		    GetCurrentProcess(), &out[i], 0, TRUE,
		    DUPLICATE_SAME_ACCESS)) {
			rc = win_err(GetLastError());
			break;
		}
	}
	if (nul != INVALID_HANDLE_VALUE)
		(void)CloseHandle(nul);
	return rc;
}

static void
win_close_handles(HANDLE h[3])
{
	int i;

	for (i = 0; i < 3; i++)
		if (h[i] != INVALID_HANDLE_VALUE) {
			(void)CloseHandle(h[i]);
			h[i] = INVALID_HANDLE_VALUE;
		}
}

/*
 * CreateProcess with bInheritHandles TRUE hands the child EVERY
 * inheritable handle this process holds -- the loop's sockets, a TLS
 * connection, whatever the embedder left inheritable (and a Windows
 * socket is inheritable unless its creator said otherwise).  A child
 * that holds a listening socket keeps the port open after the parent
 * exits, so the next server cannot bind.  The POSIX side closes every
 * descriptor at or above 3 before the exec; the Windows equivalent is
 * PROC_THREAD_ATTRIBUTE_HANDLE_LIST, which makes inheritance an
 * allow-list of exactly the three standard handles.
 *
 * Builds the list into *out_list (freed with __os_free after
 * DeleteProcThreadAttributeList).
 */
static int
win_handle_list(HANDLE std[3], LPPROC_THREAD_ATTRIBUTE_LIST *out_list)
{
	LPPROC_THREAD_ATTRIBUTE_LIST list = NULL;
	SIZE_T sz = 0;
	int rc;

	*out_list = NULL;
	if (InitializeProcThreadAttributeList(NULL, 1, 0, &sz) ||
	    GetLastError() != ERROR_INSUFFICIENT_BUFFER)
		return XTC_E_INTERNAL;
	if ((rc = __os_calloc(1, sz, (void **)&list)) != XTC_OK)
		return rc;
	if (!InitializeProcThreadAttributeList(list, 1, 0, &sz)) {
		rc = win_err(GetLastError());
		__os_free(list);
		return rc;
	}
	if (!UpdateProcThreadAttribute(list, 0,
	    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, std, 3 * sizeof(HANDLE), NULL,
	    NULL)) {
		rc = win_err(GetLastError());
		DeleteProcThreadAttributeList(list);
		__os_free(list);
		return rc;
	}
	*out_list = list;
	return XTC_OK;
}

/*
 * The wait registration's callback, run on a thread-pool thread when
 * the process handle signals.  It only signals the notify the waiting
 * fiber or thread is parked on; the status is collected by the waiter,
 * so this does no allocation and takes no lock but the notify's own.
 * xtc_notify_signal is safe from a thread libxtc does not manage (it is
 * the same cross-thread wake xtc_proc_wake uses).
 */
static void CALLBACK
win_exit_cb(void *arg, BOOLEAN timed_out)
{
	struct xtc_osproc *p = arg;

	(void)timed_out;
	(void)xtc_notify_signal(p->exited);
}

int
xtc_osproc_spawn(const xtc_osproc_opts_t *uopts, xtc_osproc_t **out)
{
	LPPROC_THREAD_ATTRIBUTE_LIST list = NULL;
	HANDLE std[3] = { INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE,
		INVALID_HANDLE_VALUE };
	PROCESS_INFORMATION pi;
	xtc_osproc_opts_t o;
	struct xtc_osproc *p = NULL;
	STARTUPINFOEXA si;
	char prog[MAX_PATH];
	char *cmd = NULL;
	int rc;

	if (out == NULL || uopts == NULL)
		return XTC_E_INVAL;
	*out = NULL;
	if ((rc = __xtc_sized_in(&o, NULL, sizeof o, uopts, 0)) != XTC_OK)
		return rc;
	/* Exactly one of argv / fn, as on POSIX. */
	if ((o.argv == NULL) == (o.fn == NULL))
		return XTC_E_INVAL;
	/* The fork-a-callback child, and the control socket that exists to
	 * talk to one, have no Windows form: see xtc_osproc.h. */
	if (o.fn != NULL || o.ctrl_socket || o.n_keep_fds != 0)
		return XTC_E_NOSYS;
	if (o.argv[0] == NULL)
		return XTC_E_INVAL;

	if ((rc = win_resolve_prog(o.argv[0], prog, (DWORD)sizeof prog)) !=
	    XTC_OK)
		return rc;
	if ((rc = win_cmdline(o.argv, &cmd)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK)
		goto out;
	p->h = INVALID_HANDLE_VALUE;
	if ((rc = xtc_notify_create(NULL, &p->exited)) != XTC_OK)
		goto out;
	if ((rc = win_std_handles(std)) != XTC_OK)
		goto out;
	if ((rc = win_handle_list(std, &list)) != XTC_OK)
		goto out;

	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = std[0];
	si.StartupInfo.hStdOutput = std[1];
	si.StartupInfo.hStdError = std[2];
	si.lpAttributeList = list;
	memset(&pi, 0, sizeof pi);
	if (!CreateProcessA(prog, cmd, NULL, NULL, TRUE,
	    EXTENDED_STARTUPINFO_PRESENT | (o.no_window ? CREATE_NO_WINDOW : 0),
	    NULL, NULL, &si.StartupInfo, &pi)) {
		rc = win_err(GetLastError());
		goto out;
	}
	(void)CloseHandle(pi.hThread);
	p->h = pi.hProcess;
	p->pid = pi.dwProcessId;
	/* Park on the exit instead of polling for it, the way the Linux
	 * pidfd path does.  WT_EXECUTEONLYONCE: the handle signals once and
	 * stays signalled. */
	if (!RegisterWaitForSingleObject(&p->wait, p->h, win_exit_cb, p,
	    INFINITE, WT_EXECUTEONLYONCE))
		p->wait = NULL;   /* the wait falls back to try_wait + sleep */
	*out = p;
	p = NULL;
	rc = XTC_OK;
out:
	if (list != NULL) {
		DeleteProcThreadAttributeList(list);
		__os_free(list);
	}
	win_close_handles(std);
	if (p != NULL) {
		if (p->exited != NULL)
			xtc_notify_destroy(p->exited);
		__os_free(p);
	}
	__os_free(cmd);
	return rc;
}

long
xtc_osproc_pid(const xtc_osproc_t *p)
{
	return (p != NULL && p->h != INVALID_HANDLE_VALUE) ? (long)p->pid : -1;
}

/* No control socket on Windows (see xtc_osproc_spawn). */
int
xtc_osproc_ctrl_fd(const xtc_osproc_t *p)
{
	(void)p;
	return -1;
}

/*
 * Windows has no signals to send another process.  What a caller sends
 * one for is to end it, so a terminating signal is TerminateProcess and
 * everything else declines rather than pretending.  The exit code
 * TerminateProcess leaves is not read: xtc_osproc_try_wait reports the
 * process as killed by the signal named here, so the status matches what
 * a POSIX kill of the same signal would give.
 *
 * NB: a child that has ALREADY exited keeps its own status.  POSIX
 * accepts a kill of an unreaped zombie and waitpid still reports the
 * real exit, and TerminateProcess on an exited process succeeds without
 * doing anything, so claiming the kill here would relabel a clean exit
 * as a signalled one.  A child that exits between the check and the
 * terminate is reported as killed, which is the same race POSIX has in
 * the other direction.
 */
int
xtc_osproc_signal(const xtc_osproc_t *p, int sig)
{
	xtc_osproc_t *m = (xtc_osproc_t *)p;   /* killsig is mutable state */

	if (p == NULL || p->h == INVALID_HANDLE_VALUE)
		return XTC_E_INVAL;
	if (p->reaped)
		return XTC_E_INVAL;             /* already exited */
	if (sig != 9 /*SIGKILL*/ && sig != 15 /*SIGTERM*/ && sig != 2 /*SIGINT*/)
		return XTC_E_NOSYS;
	if (WaitForSingleObject(p->h, 0) == WAIT_OBJECT_0)
		return XTC_OK;                  /* gone; its status still stands */
	m->killsig = sig;
	if (!TerminateProcess(p->h, (UINT)(128 + sig))) {
		m->killsig = 0;
		return win_err(GetLastError());
	}
	return XTC_OK;
}

int
xtc_osproc_try_wait(xtc_osproc_t *p, int *status)
{
	DWORD code = 0;

	if (p == NULL || p->h == INVALID_HANDLE_VALUE)
		return XTC_E_INVAL;
	if (p->reaped) {
		if (status != NULL) *status = p->status;
		return XTC_OK;
	}
	if (WaitForSingleObject(p->h, 0) != WAIT_OBJECT_0)
		return XTC_E_AGAIN;             /* still running */
	if (!GetExitCodeProcess(p->h, &code))
		return XTC_E_INTERNAL;
	/* The waitpid-style encoding xtc_osproc(3) documents: a process
	 * this library terminated for a signal reports that signal, and
	 * anything else reports a normal exit with the low 8 bits of its
	 * exit code (Windows exit codes are 32 bits wide, so an unhandled
	 * exception's NTSTATUS is truncated the same way a POSIX exit code
	 * above 255 is). */
	p->status = p->killsig != 0 ? (p->killsig & 0x7f) :
	    (int)((code & 0xffu) << 8);
	p->reaped = 1;
	if (status != NULL) *status = p->status;
	return XTC_OK;
}

int
xtc_osproc_wait(xtc_osproc_t *p, int *status, int64_t timeout_ns)
{
	const int64_t slice = 10LL * 1000 * 1000;   /* 10 ms poll fallback */
	int64_t left = timeout_ns, now = 0, prev = 0;
	int rc;

	if (p == NULL || p->h == INVALID_HANDLE_VALUE)
		return XTC_E_INVAL;
	if (timeout_ns >= 0)
		(void)__os_clock_mono(&prev);
	for (;;) {
		rc = xtc_osproc_try_wait(p, status);
		if (rc != XTC_E_AGAIN)
			return rc;              /* exited (OK) or error */
		if (timeout_ns >= 0) {
			/* Charge the time the last park took, so a spurious
			 * wake does not start the caller's deadline again. */
			(void)__os_clock_mono(&now);
			left -= now - prev;
			prev = now;
			if (left <= 0)
				return timeout_ns == 0 ? XTC_E_AGAIN :
				                         XTC_E_TIMEDOUT;
		}
		if (p->wait != NULL) {
			/* Park on the registration's notify: on a fiber it
			 * parks and the loop keeps running, off one it blocks
			 * this thread.  A spurious wake re-checks and re-parks,
			 * so the loop is correct either way. */
			rc = xtc_notify_wait(p->exited, left);
			if (rc == XTC_E_TIMEDOUT)
				return XTC_E_TIMEDOUT;
			if (rc != XTC_OK)
				return rc;              /* killed while parked */
			continue;
		}
		/* The registration could not be made: poll, sleeping a slice
		 * bounded by the deadline, as the POSIX platforms without a
		 * pidfd do. */
		(void)__xtc_fiber_sleep(left >= 0 && left < slice ? left :
		    slice);
	}
}

void
xtc_osproc_destroy(xtc_osproc_t *p)
{
	if (p == NULL)
		return;
	/* INVALID_HANDLE_VALUE waits for a callback already running to
	 * return, so the notify below cannot be freed under it.  The
	 * callback itself never waits, so this does not deadlock. */
	if (p->wait != NULL)
		(void)UnregisterWaitEx(p->wait, INVALID_HANDLE_VALUE);
	if (p->exited != NULL)
		xtc_notify_destroy(p->exited);
	/* Closing the process handle releases the kernel's record of an
	 * exited child, the Windows counterpart of the POSIX reap; a
	 * still-running child is left to the caller, as on POSIX. */
	if (p->h != INVALID_HANDLE_VALUE)
		(void)CloseHandle(p->h);
	__os_free(p);
}

#endif /* _WIN32 */

/* ---- the same on every platform ------------------------------------
 *
 * The request/reply convenience over the control socket, and the
 * isolated worker it talks to.  On Windows the spawn declines, so
 * xtc_osproc_isolated_spawn is XTC_E_NOSYS there and xtc_osproc_call
 * has no control socket to use; xtc_osproc_serve is the CHILD side and
 * works wherever xtc_net does. */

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
 * handle answers XTC_E_STATE from then on rather than hand a later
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
	if (xtc_atomic_exchange_i32(&p->in_call, 1, xtc_mo_acq_rel))
		return XTC_E_STATE;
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
		xtc_atomic_store_i32(&p->in_call, 0, xtc_mo_release);
	else if (xtc_err_is_timeout(rc))
		rc = timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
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
