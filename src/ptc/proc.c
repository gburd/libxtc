/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/ptc/proc.c
 *	BEAM-style processes built on top of the M4 coroutine substrate.
 *	Each process is a fiber with identity, a mailbox, and signal
 *	handling for links and monitors.  Selective receive uses the
 *	classic save-queue pattern.
 */

/* glibc's adaptive mutex (__mbox_lock_init) is a GNU extension. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "xtc_int.h"
#include "xtc_inject.h"
#include "xtc_sync.h"       /* xtc_notify: senders waiting for room */
#include "sim_int.h"
#include "xtc_dst_inject.h"
#include "xtc_proc.h"
#include "proc_int.h"   /* __xtc_proc_ctx_save/restore (internal) */
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "loop_int.h"
#include "xtc_tail.h"     /* __xtc_tail_emit SCHED source (spawn/exit) */
#include "tail_int.h"     /* __xtc_tail_emit / __xtc_tail_on (internal) */
#include "coro_int.h"
#include "xtc_tailcall.h"
#include "xtc_slab.h"
#include "xtc_inspect.h"
#include "xtc_log.h"       /* a loop finalized with procs that never unwound */
#include "xtc_runtime.h"
#include "os_cpu.h"
#include "xtc_trace.h"
#include "xtc_slab.h"
#include "xtc_mctx.h"
#include "xtc_fs.h"     /* xtc_fs_close: portable fd close for recovery */
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_probes.h"
#include <stdio.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>    /* sysconf(_SC_PAGESIZE) for stack-overflow detection */

/* io_net.c: the recovery close of a socket xtc_net charged. */
int __xtc_net_close_charged(int fd);
/* blocking.c: wait out the loop's fibers parked in xtc_blocking_run. */
void __xtc_blocking_loop_fini(xtc_loop_t *loop);

/*
 * The exit unwind (xtc_exit_self -> __proc_entry).  It must leave the
 * signal mask alone, so on POSIX it is _setjmp and _longjmp, which never
 * save or restore one.  setjmp and longjmp do on macOS and the BSDs, and
 * macOS's longjmp restores the mask with sigprocmask, which there sets
 * the mask of every thread in the process: an exit on a loop thread,
 * which blocks nearly every signal, blocked them in the embedder's
 * signal-handling thread too.  Windows has no mask and keeps setjmp.
 *
 * glibc 2.44 changed setjmp's pointer mangling and TSan's longjmp
 * interceptor no longer finds the buffer ("can't find longjmp buf",
 * llvm-project#228263), so every kill or exit aborts a TSan run.  Under
 * TSan on x86-64 the unwind uses the compiler's builtin pair instead,
 * which TSan does not intercept and which saves no mask either.  It
 * carries only 1, and so does the libc pair here: the exit code travels
 * in the proc (exit_req), because a longjmp value of 0 arrives as 1 and
 * so cannot carry every int.  aarch64 clang has no __builtin_longjmp and
 * keeps the libc pair.
 */
#if !defined(__has_feature)
#  define __has_feature(x) 0     /* non-clang: the sanitizer probes are 0 */
#endif
#if __has_feature(thread_sanitizer) && defined(__x86_64__)
#define XTC_EXIT_BUILTIN_JMP 1
#endif
#if !defined(XTC_EXIT_BUILTIN_JMP) && defined(__SANITIZE_THREAD__) &&          \
    defined(__x86_64__)
#define XTC_EXIT_BUILTIN_JMP 1
#endif
#if defined(XTC_EXIT_BUILTIN_JMP)
#define EXIT_SETJMP(p) __builtin_setjmp((p)->exit_jb)
#define EXIT_LONGJMP(p) __builtin_longjmp((p)->exit_jb, 1)
#elif defined(_WIN32)
#define EXIT_SETJMP(p) setjmp((p)->exit_jb)
#define EXIT_LONGJMP(p) longjmp((p)->exit_jb, 1)
#else
#define EXIT_SETJMP(p) _setjmp((p)->exit_jb)
#define EXIT_LONGJMP(p) _longjmp((p)->exit_jb, 1)
#endif

/* ---------- envelope ---------- */

/*
 * Deferred cross-loop delivery (DST net-latency).  In a sim build the
 * sim I/O backend enqueues a callback on the target loop's event store
 * to run at a virtual-time deadline; a non-sim build has no such backend,
 * so a stub reports "unavailable" and the delay path is never taken
 * (xtc_sim_net_latency_enable only fires under sim anyway).  This keeps proc.c
 * linkable in every build -- mirrors exec.c's __xtc_io_sim_next_due. */
#if defined(XTC_IO_BACKEND_SIM)
extern int __xtc_io_sim_defer_cb(xtc_io_t *io, int64_t due_ns,
    void (*fn)(void *), void (*drop)(void *), void *arg);
#else
static inline int
__xtc_io_sim_defer_cb(xtc_io_t *io, int64_t due_ns, void (*fn)(void *),
    void (*drop)(void *), void *arg)
{
	(void)io;
	(void)due_ns;
	(void)fn;
	(void)drop;
	(void)arg;
	return XTC_E_NOSYS;
}
#endif

/*
 * A message.  The payload is either inline (data[], ext == NULL: a copy
 * of at most ENV_POOL_PAYLOAD bytes) or a library-allocator block at ext
 * that xtc_recv hands to the receiver as is, with no copy.  A larger
 * xtc_send makes ONE block, payload first and this header after it
 * (ENV_F_TRAIL), so the receiver's xtc_free(payload) releases both; an
 * xtc_send_owned moves the caller's buffer in under a small malloc'd
 * header.  (A pooled header for those cost a cross-thread slab depot
 * round trip per message: 2 loops x 4 KiB ran 0.81x the old one-malloc
 * envelope.)  A match predicate sees data[] in place, so it sits at a
 * multiple of XTC_MSG_ALIGN (offset 64 on a 64-bit target) in a block
 * that is at least as aligned: a 64-byte slab slot, an allocator block,
 * or the ENV_F_TRAIL header's 16-byte offset.  It is padded to that, not
 * declared _Alignas, so the struct is never over-aligned for the heap.
 */
struct envelope {
	struct envelope *next;
	xtc_pid_t        from;
	size_t           size;
	uint64_t         hlc;        /* sender's HLC stamp (causal tracing) */
	void            *ext;        /* payload handed to the receiver, or NULL */
	uint32_t         flags;      /* ENV_F_* */
	int              fd;         /* ENV_F_FD: the carried descriptor */
	uint64_t         pad;        /* data[] to a 16-byte offset */
	unsigned char    data[];     /* inline payload (ext == NULL) */
};
_Static_assert(sizeof(void *) != 8 ||
    offsetof(struct envelope, data) % XTC_MSG_ALIGN == 0,
    "envelope data[] must stay 16-aligned on a 64-bit target");
#define ENV_F_SLAB  1u           /* header came from __env_slab */
#define ENV_F_OWNED 2u           /* ext is the xtc_send_owned caller's buffer */
#define ENV_F_TRAIL 4u           /* header lives inside the ext block */
#define ENV_F_FD 16u             /* fd is a live descriptor this envelope owns */
#define ENV_F_FDSOCK 32u         /* that descriptor is a socket (Windows close) */
#define ENV_F_DTOR 64u           /* data[] holds the env_dtor for ext */
#define ENV_KIND_SHIFT 8         /* the bits above: XTC_MK_* (proc_int.h) */
#define ENV_TRAIL_OFF(n)  (((n) + 15) & ~(size_t)15)

/*
 * Close the descriptor an undelivered envelope carries (2.5, report 27).
 *
 * An fd-carrying message is the library's until a receiver takes
 * ownership of it, which only xtc_recv_match_info with a big enough
 * out_info does (see xtc_msg_info_t.fd).  Every other way a message
 * leaves the system -- a plain xtc_recv, a refusal, a dying mailbox, a
 * torn-down table -- goes through __env_free, so closing here is what
 * makes "code that does not know about fds leaks nothing" true.
 *
 * The close itself is __xtc_fdpass_close (src/orc/xproc.c), because on
 * Windows a socket needs closesocket() and a handle CloseHandle(), and
 * that is where the Win32 headers are.  The flag is cleared first so a
 * second call cannot close the same descriptor twice.
 */
static void
__env_fd_close(struct envelope *e)
{
	int fd, sock;

	if ((e->flags & ENV_F_FD) == 0)
		return;
	/* Planted bug 192 (FDPASS_PLAIN_RECV_LEAK): drop it instead. */
	if (XTC_DST_BUG(XTC_DST_BUG_FDPASS_PLAIN_RECV_LEAK))
		return;
	sock = (e->flags & ENV_F_FDSOCK) != 0;
	e->flags &= ~(ENV_F_FD | ENV_F_FDSOCK);
	fd = e->fd;
	e->fd = -1;
	if (fd >= 0)
		__xtc_fdpass_close(fd, sock);
}

/* ---------- proc ---------- */

/*
 * A link is one block with two entries, one on each proc's `links` list,
 * each naming the other proc.  refs counts the entries not yet let go: an
 * entry with refs == 1 is the last, because the other proc has exited (and
 * reported to this one), and the next push onto its list sweeps it out
 * (__link_sweep_locked).  So a list tracks the live links of its proc, not
 * every link it ever had.
 */
struct link;
struct link_entry {
	struct link_entry *next;
	xtc_pid_t          peer;
	struct link       *link;
};
struct link {
	struct link_entry end[2];
	int refs;
};
/*
 * A monitor is two entries: the watcher's (on watcher->monitors) and the
 * target's (on target->monitored_by, peer = the watcher's entry).  The
 * watcher's entry is shared: refs counts its holders (the watcher's list
 * and the target's peer pointer).  The target drops its reference when
 * its exit has sent the DOWN; the watcher then finds refs == 1 and frees
 * the entry on its own thread (__mon_watch_push), so the watcher's list
 * stays owner-only and tracks its LIVE monitors, not every monitor it
 * ever created.
 */
struct mon_entry  {
	struct mon_entry *next;
	uint64_t          ref;
	xtc_pid_t         target;
	xtc_pid_t         watcher;
	struct mon_entry *peer;   /* target side: the watcher's entry */
	int refs;                 /* watcher side: holders (1 to 3) */
	/* Watcher side, under the WATCHER's mbox_lock: the DOWN reached the
	 * mailbox; xtc_demonitor turned the monitor off, so a DOWN still in
	 * flight is dropped instead of queued. */
	int down_queued;
	int cancelled;
};

/* M11.5b: pools for link_entry / mon_entry (fixed-size, hot path). */
static xtc_slab_t *__link_slab = NULL;
static xtc_slab_t *__mon_slab = NULL;
static xtc_slab_t *__env_slab = NULL;
static pthread_mutex_t  __proc_slab_init_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * Small-message envelope pool.  Message passing is the actor hot
 * path; allocating every envelope with malloc puts an allocator
 * round-trip on every send.  Envelopes whose payload fits in
 * ENV_POOL_PAYLOAD bytes are served from a fixed-size slab instead
 * (one magazine pop on the fast path, no global allocator call);
 * larger payloads fall back to malloc.  The discriminator on free is
 * the envelope's own size field -- a pooled envelope always has
 * size <= ENV_POOL_PAYLOAD -- so no per-envelope flag is needed.
 */
#define ENV_POOL_PAYLOAD  256

/*
 * Preemption-safe mutex brackets: proc-layer mutexes go through the
 * shared __xtc_mtx_lock/unlock (src/ptc/preempt.c) so a fiber holding a
 * proc mutex is never involuntarily preempted -- otherwise the loop
 * (many fibers, one OS thread) deadlocks when another same-loop fiber
 * blocks on the same mutex (captured on cloud as a hang in
 * __notify_links_and_monitors on tbl->lock).  These thin aliases keep
 * the proc.c call sites readable and route every acquire/release
 * through the one library-wide helper.
 */
#define __proc_mtx_lock(m)    __xtc_mtx_lock(m)
#define __proc_mtx_unlock(m)  __xtc_mtx_unlock(m)

/*
 * Initialise a proc's mailbox lock.  With glibc (__GLIBC__ and its
 * PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP; musl defines neither) the lock
 * is an adaptive mutex: a thread that finds it held spins briefly before
 * it sleeps.  FreeBSD's libthr also defines the macro, but its adaptive
 * mutex spins 2,000 times to glibc's 100, and measured on an 8-CPU
 * FreeBSD 15.1 host it LOST 16-22% with twice and four times as many
 * loops as CPUs and gained nothing below that, so the lock stays a
 * default mutex there and on every other libc.
 *
 * The lock is held for a few hundred nanoseconds at a time, but a
 * cross-loop hop takes it from two threads at once: the owner's own
 * receives and the deliveries from the other loop.  A default mutex
 * sends every collision through a futex wait and wake, and how often
 * they collide depends on how fast either loop runs, which code
 * placement alone moves.  On a 96-vCPU x86-64 host hop_cross_2x64 made
 * 0.3 to 0.5 futex calls a hop and lost 8% between two releases that
 * ran the same instructions; adaptive, it makes 0.001 and runs 12%
 * faster at every layout tried.
 *
 * The spin is glibc's, bounded, and happens inside __xtc_mtx_lock's
 * unsafe bracket like any other wait for this lock, so a preemption
 * tick during it defers to the next yield instead of redirecting the
 * fiber.  The spin also replaces the futex round trips, so CPU per hop
 * fell (by 7-10%) rather than rose there, below saturation.  Two costs:
 * in a process with a single thread glibc's default mutex skips its
 * atomics and this one does not (micro_proc_send_recv, 26 ns a round);
 * and with more loops than CPUs the spin buys nothing and costs user
 * CPU (64 loops on 32 vCPUs: throughput -1 to -3%, user CPU +8 to +12%).
 */
static void
__mbox_lock_init(pthread_mutex_t *m)
{
#if defined(__GLIBC__) && defined(PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP)
	pthread_mutexattr_t a;

	if (pthread_mutexattr_init(&a) == 0) {
		if (pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ADAPTIVE_NP) == 0 &&
		    pthread_mutex_init(m, &a) == 0) {
			(void)pthread_mutexattr_destroy(&a);
			return;
		}
		(void)pthread_mutexattr_destroy(&a);
	}
#endif
	(void)pthread_mutex_init(m, NULL);
}

XTC_HOT
static void
__proc_slabs_ensure(void)
{
	/* Double-checked lazy init.  The pointers are _Atomic so the
	 * fast-path check loads them race-free (acquire) rather than a
	 * plain read that TSan flags against the release store under the
	 * lock -- the same fix applied to xtc_rcu's slab init.  Each pool
	 * is published exactly once. */
	if (xtc_atomic_load_ptr(&__link_slab, xtc_mo_acquire) != NULL &&
	    xtc_atomic_load_ptr(&__mon_slab, xtc_mo_acquire) != NULL &&
	    xtc_atomic_load_ptr(&__env_slab, xtc_mo_acquire) != NULL)
		return;
	(void) __proc_mtx_lock(&__proc_slab_init_lock);
	__os_alloc_unowned_enter();     /* process-wide caches */
	if (xtc_atomic_load_ptr(&__link_slab, xtc_mo_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		xtc_slab_t *sl = NULL;
		o.name = "proc.link"; o.obj_size = sizeof(struct link);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			xtc_atomic_store_ptr(&__link_slab, sl, xtc_mo_release);
	}
	if (xtc_atomic_load_ptr(&__mon_slab, xtc_mo_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		xtc_slab_t *sl = NULL;
		o.name = "proc.mon"; o.obj_size = sizeof(struct mon_entry);
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			xtc_atomic_store_ptr(&__mon_slab, sl, xtc_mo_release);
	}
	if (xtc_atomic_load_ptr(&__env_slab, xtc_mo_relaxed) == NULL) {
		xtc_slab_opts_t o = XTC_SLAB_OPTS_INIT;
		xtc_slab_t *sl = NULL;
		o.name = "proc.env";
		o.obj_size = sizeof(struct envelope) + ENV_POOL_PAYLOAD;
		if (xtc_slab_create(&o, &sl) == XTC_OK)
			xtc_atomic_store_ptr(&__env_slab, sl, xtc_mo_release);
	}
	__os_alloc_unowned_leave();
	(void) __proc_mtx_unlock(&__proc_slab_init_lock);
}

/* Allocate an envelope with room for `inline_size` inline payload bytes,
 * from the pool when it fits, else from malloc.  ext is NULL. */
XTC_HOT
static struct envelope *
__env_alloc(size_t inline_size)
{
	struct envelope *e = NULL;
	void *p = NULL;
	if (inline_size <= ENV_POOL_PAYLOAD) {
		__proc_slabs_ensure();
		if (XTC_LIKELY(xtc_atomic_load_ptr(&__env_slab,
		                   xtc_mo_seq_cst) != NULL) &&
		    (e = xtc_slab_alloc(xtc_atomic_load_ptr(&__env_slab,
		         xtc_mo_seq_cst))) != NULL) {
			e->flags = ENV_F_SLAB;
			e->ext = NULL;
			e->fd = -1;
			return e;
		}
	}
	if (__os_malloc(sizeof(struct envelope) + inline_size, &p) != XTC_OK)
		return NULL;
	e = p;
	e->flags = 0;
	e->ext = NULL;
	e->fd = -1;
	return e;
}

/* An xtc_send copy of size > ENV_POOL_PAYLOAD bytes: one block holding
 * the payload at its start and the header after it. */
static struct envelope *
__env_alloc_trail(const void *data, size_t size)
{
	struct envelope *e;
	void *p = NULL;
	if (__os_malloc(ENV_TRAIL_OFF(size) + sizeof *e, &p) != XTC_OK)
		return NULL;
	memcpy(p, data, size);
	/* p is an allocator block and the offset a multiple of 16. */
	e = (struct envelope *)(void *)((unsigned char *)p +
	    ENV_TRAIL_OFF(size));
	e->flags = ENV_F_TRAIL;
	e->ext = p;
	e->fd = -1;
	return e;
}

/*
 * The destructor of an xtc_send_owned_dtor payload (report 42).  An owned
 * payload travels in ext, so the header's inline area is unused, and the
 * pair lives there (ENV_F_DTOR): no field is added to struct envelope,
 * and a plain send stores nothing more.
 */
struct env_dtor {
	void (*fn)(void *buf, void *ud);
	void *ud;
};

/* Hand an untaken dtor payload to its destructor.  NB: the caller holds no
 * libxtc lock; the destructor may call back in (xtc_send). */
static void
__env_dtor_run(struct envelope *e)
{
	struct env_dtor d;

	memcpy(&d, e->data, sizeof d);
	d.fn(e->ext, d.ud);
}

/* A receive that owns the destructor takes it with the message. */
static void
__env_dtor_take(struct envelope *e, struct __xtc_dtor_take *t)
{
	struct env_dtor d;

	if ((e->flags & ENV_F_DTOR) == 0)
		return;
	memcpy(&d, e->data, sizeof d);
	t->fn = d.fn;
	t->ud = d.ud;
	e->flags &= ~ENV_F_DTOR;
}

/* Free an envelope and the payload it still owns (ext).  A descriptor no
 * receiver took ownership of is closed with it (__env_fd_close), and an
 * xtc_send_owned_dtor payload goes to its destructor instead of being
 * freed, so NB: never call this with a mailbox lock held. */
XTC_HOT
static void
__env_free(struct envelope *e)
{
	if (e == NULL) return;
	__env_fd_close(e);
	if ((e->flags & ENV_F_TRAIL) != 0) {
		/* The header is inside ext; once a receiver took ext it is
		 * the receiver's, header and all. */
		if (e->ext != NULL)
			__os_free(e->ext);
		return;
	}
	if (e->ext != NULL) {
		if ((e->flags & ENV_F_DTOR) != 0)
			__env_dtor_run(e);
		else
			__os_free(e->ext);
	}
	if ((e->flags & ENV_F_SLAB) != 0)
		xtc_slab_free(xtc_atomic_load_ptr(&__env_slab, xtc_mo_seq_cst),
		    e);
	else
		__os_free(e);
}

/* Free an envelope the mailbox refused (dead target, full, partition).
 * An xtc_send_owned buffer goes back to its caller, who still owns it on
 * any error, so it is detached rather than freed -- and so is a carried
 * descriptor, for the same reason: xtc_xproc_send_fd's duplicate is
 * still the sender's to close or to retry with (see __xtc_send_fd). */
static void
__env_reject(struct envelope *e)
{
	if ((e->flags & ENV_F_OWNED) != 0)
		e->ext = NULL;
	/* Planted bug 194 (FDPASS_REJECT_CLOSES): keep the flag, so
	 * __env_free closes a descriptor that is still the sender's. */
	if (!XTC_DST_BUG(XTC_DST_BUG_FDPASS_REJECT_CLOSES))
		e->flags &= ~(ENV_F_FD | ENV_F_FDSOCK);
	__env_free(e);
}

/* The payload bytes a match predicate / receiver sees. */
static inline const void *
__env_payload(const struct envelope *e)
{
	return e->ext != NULL ? e->ext : (const void *)e->data;
}

/* What e is (XTC_MK_*, proc_int.h), as its sender's library call set it. */
static inline int
__env_kind(const struct envelope *e)
{
	return (int)(e->flags >> ENV_KIND_SHIFT);
}

/* ---------- causal tracing + hybrid logical clock (xtc_trace.h) ---------- */

#define XTC_TRACE_RING 8192u
static uint64_t __g_hlc;
static int __trace_on;
static pthread_mutex_t  __trace_lock = PTHREAD_MUTEX_INITIALIZER;
static xtc_trace_rec_t  __trace_ring[XTC_TRACE_RING];
static uint64_t         __trace_seq;        /* total records ever written */

static uint64_t
__phys_us(void)
{
	int64_t ns = 0;
	(void)__os_clock_mono(&ns);
	return (uint64_t)(ns / 1000);
}

/* HLC: high 48 bits physical microseconds, low 16 bits logical. */
static uint64_t
__hlc_tick(void)
{
	uint64_t prev, next, pt = __phys_us();
	do {
		uint64_t pphys, plog;
		prev = xtc_atomic_load_u64(&__g_hlc, xtc_mo_relaxed);
		pphys = prev >> 16; plog = prev & 0xFFFF;
		if (pt > pphys) {
			next = pt << 16;
		} else if (plog + 1 > 0xFFFF) {
			next = (pphys + 1) << 16;
		} else {
			next = (pphys << 16) | (plog + 1);
		}
	} while (!xtc_atomic_cas_weak_u64(&__g_hlc, &prev, next, xtc_mo_relaxed,
	    xtc_mo_relaxed));
	return next;
}

/* Advance the clock past a received stamp `m`; return the new stamp. */
static uint64_t
__hlc_update(uint64_t m)
{
	uint64_t prev, next, pt = __phys_us();
	do {
		uint64_t pphys = 0, plog = 0, mphys = m >> 16, mlog = m & 0xFFFF;
		uint64_t nphys, nlog;
		prev = xtc_atomic_load_u64(&__g_hlc, xtc_mo_relaxed);
		pphys = prev >> 16; plog = prev & 0xFFFF;
		nphys = pphys;
		if (mphys > nphys) nphys = mphys;
		if (pt > nphys) nphys = pt;
		if (nphys == pphys && nphys == mphys)
			nlog = (plog > mlog ? plog : mlog) + 1;
		else if (nphys == pphys)
			nlog = plog + 1;
		else if (nphys == mphys)
			nlog = mlog + 1;
		else
			nlog = 0;
		if (nlog > 0xFFFF) { nphys++; nlog = 0; }
		next = (nphys << 16) | (nlog & 0xFFFF);
	} while (!xtc_atomic_cas_weak_u64(&__g_hlc, &prev, next, xtc_mo_relaxed,
	    xtc_mo_relaxed));
	return next;
}

static void
__trace_record(int kind, xtc_pid_t self, xtc_pid_t peer, uint64_t hlc,
    uint64_t cause, uint32_t detail)
{
	/* Hot-path guard: a single relaxed load when tracing is off. */
	if (!xtc_atomic_load_i32(&__trace_on, xtc_mo_relaxed))
		return;
	(void) __proc_mtx_lock(&__trace_lock);
	if (xtc_atomic_load_i32(&__trace_on, xtc_mo_relaxed)) {
		xtc_trace_rec_t *r = &__trace_ring[__trace_seq % XTC_TRACE_RING];
		r->hlc = hlc; r->cause = cause; r->kind = kind;
		r->self = self; r->peer = peer; r->detail = detail;
		__trace_seq++;
	}
	(void) __proc_mtx_unlock(&__trace_lock);
}

/* True iff tracing is currently enabled (hot-path predicate). */
static int
__trace_active(void)
{
	return xtc_atomic_load_i32(&__trace_on, xtc_mo_relaxed) != 0;
}

static uint64_t __mon_ref_seq = 0;

/* A link of procs a and b, on neither list yet: end[0] goes on a's. */
static struct link *
__link_alloc(xtc_pid_t a, xtc_pid_t b)
{
	struct link *l;
	__proc_slabs_ensure();
	if (xtc_atomic_load_ptr(&__link_slab, xtc_mo_seq_cst) == NULL)
		return NULL;
	l = xtc_slab_alloc(xtc_atomic_load_ptr(&__link_slab, xtc_mo_seq_cst));
	if (l == NULL)
		return NULL;
	l->end[0].peer = b;
	l->end[1].peer = a;
	l->end[0].link = l->end[1].link = l;
	xtc_atomic_store_i32(&l->refs, 2, xtc_mo_relaxed);
	return l;
}
/* Let go of one entry, which is on no list; the second frees the link. */
static void
__link_put(struct link_entry *e)
{
	if (xtc_atomic_fetch_sub_i32(&e->link->refs, 1, xtc_mo_acq_rel) == 1)
		xtc_slab_free(
		    xtc_atomic_load_ptr(&__link_slab, xtc_mo_seq_cst), e->link);
}
static struct mon_entry *
__mon_alloc(void)
{
	__proc_slabs_ensure();
	if (xtc_atomic_load_ptr(&__mon_slab, xtc_mo_seq_cst) == NULL)
		return NULL;
	return xtc_slab_alloc(xtc_atomic_load_ptr(&__mon_slab, xtc_mo_seq_cst));
}
static void __mon_free(struct mon_entry *e) {
	if (e == NULL) return;
	if (xtc_atomic_load_ptr(&__mon_slab, xtc_mo_seq_cst))
		xtc_slab_free(xtc_atomic_load_ptr(&__mon_slab, xtc_mo_seq_cst),
		    e);
	else
		free(e); /* XTC_RAW_OK: unchanged; never reached */
}
/* Drop one holder of a watcher-side entry; free it with the last. */
static void
__mon_put(struct mon_entry *w)
{
	if (w != NULL &&
	    xtc_atomic_fetch_sub_i32(&w->refs, 1, xtc_mo_acq_rel) == 1)
		__mon_free(w);
}

/*
 * The opaque recovery frame of xtc_recovery.h, around the platform's own
 * buffer.  The xtc_proc_recovery_arm() macro casts the pointer
 * __xtc_proc_recovery_slot returns to a sigjmp_buf * in the caller's
 * frame, so on POSIX the struct must be exactly a sigjmp_buf: same size,
 * same alignment, the buffer at offset 0.  It replaced a typedef of
 * sigjmp_buf itself, so the layout of struct xtc_proc is unchanged.
 */
struct xtc_recovery_buf {
#if defined(_WIN32)
	CONTEXT ctx;
#else
	sigjmp_buf jb;
#endif
};
#if !defined(_WIN32)
_Static_assert(sizeof(struct xtc_recovery_buf) == sizeof(sigjmp_buf),
    "the recovery frame is a sigjmp_buf");
_Static_assert(_Alignof(struct xtc_recovery_buf) == _Alignof(sigjmp_buf),
    "the recovery frame is aligned as a sigjmp_buf");
#endif

/*
 * On macOS a contained fault does not jump out of its signal handler:
 * the handler returns, and the kernel resumes the fiber in
 * __fault_landing, which makes the jump (see __fault_land).
 */
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__x86_64__))
#define XTC_FAULT_LAND 1
#endif

struct xtc_proc {
	xtc_pid_t   pid;
	xtc_loop_t *loop;
	xtc_task_t *task;            /* the underlying task */
	struct xtc_coro *coro;        /* the underlying fiber */

	/*
	 * Mailbox (singly-linked FIFO of envelopes).
	 *
	 * False-sharing fix: the producer-side fields (mbox_lock,
	 * mbox_tail) are written by senders on remote threads, while
	 * the consumer-side fields (mbox_head, mbox_n) are written
	 * by the owning proc.  We cache-line-separate them to avoid
	 * cache-line ping-pong under concurrent send/recv.
	 *
	 * Layout:
	 *   [consumer-side] mbox_head, mbox_n
	 *   <64-byte pad>
	 *   [producer-side] mbox_lock, mbox_tail, mbox_cap
	 */
	/* ---- consumer-side (owner writes) ---- */
	struct envelope  *mbox_head;
	size_t            mbox_n;

	char              __mbox_pad[XTC_CACHE_LINE
	                            - sizeof(struct envelope *)
	                            - sizeof(size_t)];

	/* ---- producer-side (senders write) ---- */
	pthread_mutex_t   mbox_lock;
	struct envelope  *mbox_tail;
	size_t            mbox_cap;

	/* Mailbox statistics (all under mbox_lock): peak depth ever
	 * reached, total messages accepted, total rejected (mailbox full
	 * or proc dead).  For xtc_proc_mailbox_stats / overload scrapes. */
	size_t            mbox_peak;
	uint64_t          mbox_recv_total;
	uint64_t          mbox_drop_total;

	/* Watermark hook: when an accepted message pushes the depth to or
	 * past mbox_wm_lvl (computed from a percent of cap at spawn), the
	 * callback fires once on the rising edge so the app can shed load
	 * before the hard cap.  mbox_wm_fired latches until depth falls
	 * back below the level. */
	size_t            mbox_wm_lvl;     /* 0 = disabled */
	int               mbox_wm_fired;
	void            (*mbox_wm_fn)(xtc_pid_t, size_t, size_t, void *);
	void             *mbox_wm_user;

	/* Selective-receive save queue (envelopes that the receiver
	 * already inspected and rejected).  mbox_saved counts them; it is
	 * written by the owning proc during recv and read by senders
	 * (under mbox_lock) so the admission cap bounds mailbox + save
	 * queue together -- otherwise a flood of non-matching messages
	 * drains into the unbounded save queue and defeats mailbox_cap. */
	struct envelope  *save_head;
	struct envelope  *save_tail;
	size_t mbox_saved;
	/* The receive mark (xtc_recv_mark), owner-only.  Every envelope up to
	 * and including rmark arrived before the mark; NULL: none did.  A
	 * take of rmark moves it to its predecessor.  rmark_id names the
	 * mark (0: none); a newer mark replaces it. */
	struct envelope *rmark;
	uint64_t rmark_id;
	/* Messages admitted but still in flight to this mailbox (the
	 * simulator's cross-loop latency), under mbox_lock.  They count
	 * against mailbox_cap like queued ones: the sender was told XTC_OK,
	 * so the delivery must not find the mailbox full. */
	size_t mbox_inflight;
	/* Those messages themselves, in send order, under mbox_lock (see
	 * __mbox_defer); fly_seq names each one for its due event. */
	struct __mbox_fly *fly_head;
	struct __mbox_fly *fly_tail;
	uint64_t fly_seq;

	/* Receive coordination. */
	xtc_waker_t       recv_waker;
	int               waker_armed;
	int waker_no_mail; /* armed by an XTC_WAIT_FD_ONLY wait: mail does
	                    * not fire it (under mbox_lock) */
	/* An xtc_proc_wake that found no park to fire (under mbox_lock).
	 * The next park point that arms recv_waker consumes it and returns
	 * at once, so a wake that lands between a proc's condition check
	 * and its park is not lost.  A flag, not a count: N wakes before
	 * one park are one wake. */
	int wake_stored;

	/* Senders waiting for room in this mailbox (xtc_send_wait,
	 * xtc_send_notify), FIFO, under mbox_lock.  The owner reads `room`
	 * without the lock (seq_cst) after each take to skip the lock when
	 * nobody waits; room_closed (under mbox_lock) is set when the proc
	 * exits, after which nobody may wait. */
	struct room_waiter *room;
	struct room_waiter *room_tail;
	int                 room_closed;

	/* A start acknowledgement the spawner waits for (2.2: a supervisor
	 * starting its children with wait_children): __xtc_proc_start_ack
	 * sends {'K', ack_ref} to ack_to once, from the proc's own fiber.
	 * Set at spawn, before the proc runs; owner-only after that. */
	xtc_pid_t ack_to;
	uint64_t ack_ref;

	/* Entry. */
	xtc_proc_fn fn;
	void       *arg;

	/* Exit handling. */
#if defined(XTC_EXIT_BUILTIN_JMP)
	void *exit_jb[5]; /* __builtin_setjmp's buffer */
#else
	jmp_buf     exit_jb;
#endif
	int         exit_jb_set;
	int exit_req; /* the code xtc_exit_self unwinds with */
	int         exit_reason;
	int         exit_kind;   /* xtc_down_kind_t: 0 clean, 1 exit, 2 signal */
	int exit_killed; /* the unwind is the delivery of an xtc_exit_pid */
	/* -1, or the xtc_down_kind_t the NEXT xtc_exit_self must report,
	 * set only by __xtc_exit_self_kind.  Lets a proc that stands in for
	 * something else (the xproc shadow standing in for an OS child) say
	 * "this death was a SIGNAL" -- the plain exit path can only infer
	 * CLEAN or EXIT from the numeric code. */
	int         exit_kind_override;

	/* R1 fault containment: a recovery frame the proc arms with
	 * xtc_proc_recovery_arm().  A per-process SIGSEGV/SIGBUS handler,
	 * on a fault in this proc's fiber (identified via __current_proc),
	 * siglongjmps here -- but only outside a critical section
	 * (crit_depth == 0); inside one the fault escalates to process
	 * abort, preserving PG's critical-section PANIC semantics. */
	xtc_recovery_buf_t recovery_buf;
#if defined(XTC_FAULT_LAND)
	/* Recorded by the proc at each arm for __fault_landing: a stack
	 * address just below the arming frame, where it runs, and the
	 * thread's signal mask, which it puts back. */
	uintptr_t recovery_sp;
	sigset_t recovery_mask;
#endif
	volatile sig_atomic_t recovery_armed;
	volatile sig_atomic_t recovery_fired;   /* Windows: set by the VEH */
	/* xtc_proc_critical_enter depth.  A lock-free atomic, not volatile
	 * sig_atomic_t: the owner writes it, its own signal handler reads it
	 * (C11 7.14.1.1 allows a lock-free atomic there), and xtc_proc_info
	 * reads it from other threads.  Relaxed everywhere. */
	int crit_depth;
	volatile sig_atomic_t fault_sig;

	/* Per-proc at-exit callbacks, run LIFO on the exit path -- both a
	 * normal return and a contained-fault recovery (xtc_exit_self).
	 * Where an embedder reclaims resources a faulted session held
	 * (lock-manager release-all, fd close, memory-context reset) so
	 * they never outlive the proc.  Runs outside signal context. */
#define XTC_PROC_MAX_ATEXIT 8
	struct { void (*fn)(void *); void *arg; } at_exit[XTC_PROC_MAX_ATEXIT];
	int           n_at_exit;
	struct xtc_mctx *proc_mctx;   /* lazily created by xtc_proc_mctx() */

	/* Recovery resource registry: the resources a proc holds that must
	 * be released if a contained fault unwinds its stack (the stack
	 * unwind via siglongjmp/VEH frees no locks, fds, or pins).  Each
	 * record names a built-in kind (fd close, mctx reset, lock-manager
	 * release-all) or a generic callback.  xtc_proc_recovery_cleanup()
	 * releases them LIFO; it is the default recovery action and is also
	 * callable from a custom recovery block to finish the standard
	 * bits.  Released records are also run on the normal exit path so a
	 * proc that returns without explicitly releasing still cleans up. */
#define XTC_PROC_MAX_RECOVERY 16
/* Recovery-resource kinds (struct xtc_recov_rec.kind). */
#define XTC_RECOV_FD    1   /* close(fd) */
#define XTC_RECOV_MCTX  2   /* xtc_mctx_reset(ptr) */
#define XTC_RECOV_LOCKS 3   /* lock-manager release-all (fn(ptr) with u64=locker) */
#define XTC_RECOV_CB    4   /* generic fn(ptr) */
#define XTC_RECOV_PRE   5   /* fn(ptr), run before an exit's unwind */
	struct xtc_recov_rec {
		int   kind;       /* XTC_RECOV_* */
		int   fd;         /* XTC_RECOV_FD */
		void *ptr;        /* mctx (RESET) / lockmgr (LOCKS) / arg (CB) */
		uint64_t u64;     /* locker id (LOCKS) */
		void (*fn)(void *); /* XTC_RECOV_CB */
		void (*lock_release)(void *, uint64_t); /* XTC_RECOV_LOCKS */
	} recov[XTC_PROC_MAX_RECOVERY];
	int           n_recov;

	/* Asynchronous kill (cross-process exit signal).  Set by
	 * xtc_exit_pid; checked at every yield/recv parking point.  A kill
	 * word (__kill_word): 0 = no kill pending, else the flag bit and
	 * the reason in one value, so the first-wins CAS publishes both
	 * and every int reason, 0 and negatives included, is pending. */
	int64_t kill_pending;

	/* Kill-wake target: the task this proc's fiber runs as and the loop
	 * it last yielded on, recorded by __xtc_proc_ctx_save at every yield
	 * so xtc_exit_pid can make the proc runnable wherever it is parked. */
	xtc_task_t *run_task;
	xtc_loop_t *run_loop;
	int                   yield_park;   /* last yield was a park (owner) */

	/* xtc_proc_trap_exit: 1 = a linked peer's exit arrives as an 'E'
	 * message; 0 (default) = a non-normal peer exit kills this proc.
	 * Written by the owner, read by the exiting peer's thread. */
	int trap_exit;

	/* A2 cancellation masking (MonadCancel uncancelable/poll).  While
	 * mask_depth > 0 an asynchronous kill (xtc_exit_pid) delivered at a
	 * yield/recv point is DEFERRED, not acted on: the kill word is latched
	 * in mask_deferred and the unwind runs only when mask_depth falls
	 * back to 0 (or when a poll region re-admits it).  This is what lets
	 * a resource acquired in a masked region always register its release
	 * before cancellation is observed -- A1's guaranteed-release has,
	 * without it, the finalizer-eating race Cats Effect had pre-masking.
	 *
	 * WRITTEN owner-only (the proc mutates them on its own fiber, so the
	 * write side needs no lock), but ATOMIC because a supervisor on
	 * another thread READS them for introspection: a wedged fiber is
	 * exactly one that will never run again to publish its own state, so
	 * "is this fiber stuck inside a critical section, or merely slow?"
	 * has to be answerable from outside.  Relaxed on both sides -- these
	 * are a sampled health signal (like run_state), not a synchronizing
	 * read.  See xtc_proc_info's mask_depth / mask_deferred. */
	unsigned mask_depth;
	int64_t mask_deferred; /* latched kill word; 0 = none pending */
	/* > 0 while the fiber runs code that is not the proc's own, as a
	 * pool thread would (an xtc_par virtual worker's fn under DST):
	 * xtc_exit_self refuses then.  Owner-only. */
	int not_proc;

	/* A3 async causal trace: a small per-fiber ring of the recent
	 * suspend/resume boundaries (park reason / resume) with a static
	 * site label, so xtc_dump can splice "how did this fiber get here"
	 * onto its current-state line.  Owner-only / core-private: the ring
	 * is written ONLY on this proc's own fiber, one index bump + a store
	 * per event, no lock and no atomic on the record (Invariant 1: no
	 * shared-line write on the hot path).  Written only when the causal
	 * trace is enabled, so a default build never touches it; a reader
	 * (xtc_dump / xtc_trace_causal_dump) snapshots it best-effort.
	 * ct_seq is the total events ever recorded; the live window is the
	 * last min(ct_seq, XTC_PROC_CAUSAL_RING) entries. */
#define XTC_PROC_CAUSAL_RING 16u
	struct { int kind; const char *site; } ct_ring[XTC_PROC_CAUSAL_RING];
	unsigned      ct_seq;

	/* Lifecycle. */
	/*
	 * Liveness flag.  ATOMIC because it is written by the EXITING FIBER
	 * (proc_exit clears it) and read by FOREIGN THREADS as a gate before
	 * acting on the proc -- xtc_proc_wake, xtc_send, the link/monitor
	 * paths, xtc_exit_pid_timeout, xtc_proc_info.  A plain int there is
	 * a data race whatever the values (measured by ThreadSanitizer on the
	 * uring backend: __proc_entry's store vs xtc_proc_wake's read from a
	 * foreign poker thread).
	 *
	 * Benign in OUTCOME, which is why it never misbehaved: a stale
	 * "alive" read costs at most a harmless no-op wake or an E_INVAL that
	 * the caller already has to tolerate, and __resolve holds a refcount
	 * so the struct cannot be freed under the reader.  It is still UB, and
	 * it reads identically to a case that would NOT be benign.
	 *
	 * Relaxed ordering: this is a hint, not a lock.  It is deliberately
	 * NOT proof that the proc's at-exit hooks have finished -- the flag
	 * is cleared BEFORE __run_proc_at_exit runs (see the note on
	 * xtc_exit_pid_timeout in xtc_proc.h), and code needing
	 * cleanup-complete must wait for the pid to leave the proc TABLE, as
	 * arena-group discard does.  Matches how xtc_sup / xtc_svr already
	 * declare their own alive flags.
	 */
	int alive;

	/*
	 * Teardown-safety refcount.  A resolver (__table_lookup) takes a
	 * ref WHILE HOLDING the owning table lock -- atomic with the
	 * detach in __notify_links_and_monitors -- so a proc cannot be
	 * freed out from under an in-flight cross-thread send / wake / DOWN
	 * delivery.  The owner (spawn) holds one ref; __notify drops it
	 * after detaching from the table, and the struct is freed only when
	 * the count reaches zero (see __proc_ref / __proc_release).  This
	 * closes the resolve-then-deliver use-after-free race class
	 * (KNOWN_ISSUES: DOWN-send vs teardown, blocking-pool wake). */
	int refs;

	/* Consumer-owned opaque per-proc pointer (xtc_proc_set_userdata /
	 * xtc_proc_userdata).  NULL by default (the struct is calloc'd).
	 * Rides with the proc, so it survives work-stealing migration
	 * exactly like the mailbox and __current_proc.  The runtime never
	 * dereferences or frees it -- same lifetime contract as
	 * xtc_proc_at_exit's arg (the consumer owns whatever it points to);
	 * it is simply dropped when the proc is freed. */
	void             *userdata;

	/* Introspection strings (xtc_proc_opts_t.name at spawn,
	 * xtc_proc_set_label later), NUL-terminated and truncated.  Written
	 * only by the spawner before the proc runs, and by the proc itself;
	 * a foreign reader (xtc_proc_info under the table lock) copies them
	 * byte by byte with relaxed loads, so a label being rewritten reads
	 * as a mix of old and new, never past the end. */
	char name[XTC_PROC_NAME_MAX];
	char label[XTC_PROC_LABEL_MAX];

	/* L1 proportional-share scheduler: the class handle from
	 * xtc_proc_opts_t.sched_class, stashed at spawn and applied by
	 * __proc_entry on the proc's OWN loop thread (setting the task's
	 * class there avoids racing a cross-loop spawn that begins running
	 * before the spawner's next statement).  NULL = default class. */
	xtc_exec_class_t  spawn_class;
	size_t stack_size; /* fiber stack bytes, fixed at spawn */

	/* Links & monitors. */
	struct link_entry *links;
	/* Under the table lock, as `links`: its length, and the length at
	 * which the next push sweeps out entries whose peer has exited. */
	size_t             link_n;
	size_t             link_sweep_at;
	struct mon_entry  *monitors;     /* monitors WE created (we are watcher) */
	struct mon_entry  *monitored_by; /* monitors others created on us */
	/* Owner-only: entries on `monitors`, and the length at which the
	 * next push sweeps out entries whose target has exited. */
	size_t             mon_n;
	size_t             mon_sweep_at;
};

/*
 * Static assertion: mbox producer/consumer fields are cache-line separated.
 * offsetof(mbox_lock) should be at least 64 bytes beyond offsetof(mbox_head).
 */
_Static_assert(
    offsetof(struct xtc_proc, mbox_lock) - offsetof(struct xtc_proc, mbox_head)
        >= XTC_CACHE_LINE,
    "mbox producer/consumer fields must be cache-line separated");

/*
 * Per-loop slot table.  A loop owns its own proc_slots array; we
 * grow on demand (powers of two).  Slot reuse bumps the generation
 * so stale pids can be detected.
 */
struct xtc_proc_slot {
	struct xtc_proc *proc;       /* NULL if free */
	uint64_t         gen;        /* bumped per hand-out; never wraps */
	uint32_t         next_free;  /* free-list link (XTC_PT_FREE_NONE = end) */
};
#define XTC_PT_FREE_NONE UINT32_MAX

/*
 * Write striping for the per-loop proc table (PLAN.md 19.5c).  The old
 * design had ONE mutex per table (t->lock), so every xtc_send to any
 * proc on a carrier -- including same-carrier fiber-to-fiber hand-offs,
 * the PG fiber-per-session hot path -- serialized on it (measured
 * ~367k futex-waits/10s, flat in carrier count).  A key's stripe is
 * derived from its local_id ONLY (stripe = local_id & (NSTRIPES-1)),
 * so a lookup and the matching detach/teardown for the SAME proc always
 * take the SAME stripe -- mandatory for the "see-live-and-pin OR
 * see-NULL, never a freed pointer" atomicity between __table_lookup and
 * __table_release.  Two procs with different local_ids that share a
 * stripe only pay a false-sharing serialization, never a correctness
 * bug.  A grow (slot-array realloc) or a whole-table scan claims ALL
 * stripes in ASCENDING order (the sole multi-stripe hold -> the one
 * deadlock-avoidance rule), exactly as xtc_chash does.
 */
#define XTC_PT_NSTRIPES  16u

struct xtc_proc_table {
	struct xtc_proc_slot *slots;
	size_t                cap;
	/*
	 * Occupied-slot count.  ATOMIC because it is written under DIFFERENT
	 * locks: the allocate path holds ALL stripes (__pt_lock_all), while
	 * both release paths hold only the ONE stripe of the slot they are
	 * freeing (__table_release, and the teardown in
	 * __notify_links_and_monitors).  Two releases on different stripes
	 * therefore ran concurrently with no common lock -- measured by
	 * ThreadSanitizer as two threads writing this field while each held
	 * a DIFFERENT mutex -- so a decrement could be lost.
	 *
	 * That matters beyond a wrong statistic: after a grow the allocate
	 * path uses `idx = n_used` as the first fresh slot index, on the
	 * invariant that a full scan found nothing free.  A drifted count
	 * either fails a spawn with XTC_E_RESOURCE (count too high) or aims
	 * at an occupied slot (too low).  The bounds check below the read is
	 * what has kept this from corrupting the table.
	 *
	 * Relaxed is sufficient: every ACCESS is still inside a stripe lock
	 * (so the slot state it describes is ordered), and this only needs
	 * the increment/decrement not to be lost.
	 */
	size_t n_used;
	pthread_mutex_t       stripes[XTC_PT_NSTRIPES];
	/* Free slot indices (LIFO through slot.next_free) and the count of
	 * slots ever handed out, so a spawn is O(1) instead of a scan from
	 * slot 0 under all 16 stripes.  free_lock nests INSIDE a stripe
	 * (release paths hold one stripe, the allocator holds all). */
	pthread_mutex_t       free_lock;
	uint32_t              free_head;
	size_t                hw;
	int                   inited;
	/* Retired-table list link (__lt_tbl_free, under __lt_lock).  A
	 * finalized loop's table is kept for reuse rather than freed; see
	 * __xtc_proc_loop_unregister. */
	struct xtc_proc_table *retired_next;
};

static inline unsigned
__pt_stripe(uint32_t local_id)
{
	return (unsigned)local_id & (XTC_PT_NSTRIPES - 1u);
}

/* Lock/unlock EVERY stripe (ascending / descending), for a grow or a
 * whole-table scan.  Ascending lock order is the only deadlock rule. */
static void
__pt_lock_all(struct xtc_proc_table *t)
{
	unsigned s;
	for (s = 0; s < XTC_PT_NSTRIPES; s++)
		(void) __proc_mtx_lock(&t->stripes[s]);
}
static void
__pt_unlock_all(struct xtc_proc_table *t)
{
	unsigned s;
	for (s = XTC_PT_NSTRIPES; s-- > 0; )
		(void) __proc_mtx_unlock(&t->stripes[s]);
}

/* Each loop carries one of these (lazy-allocated on first proc spawn). */
/*
 * The running proc, per OS thread.  NEVER touch the TLS slot directly:
 * every access goes through __current_proc_slot(), a non-inlinable
 * function whose volatile round-trip makes each call compute the slot
 * from the CURRENT thread's TLS base.
 *
 * Why: a compiler computes a thread-local's address once (%fs:0 + off,
 * or a __tls_get_addr result) and may keep it live across an opaque call.
 * xtc_yield() is such a call, and a MIGRATABLE fiber can come back from
 * it on a different OS thread.  clang does exactly this (measured, plain
 * -O2 and ASan -O1): xtc_proc_wait_fd / xtc_proc_sleep / xtc_recv cached
 * &__current_proc at entry, and their post-yield `__current_proc = self`
 * stored into the PRE-migration thread's slot -- overwriting the
 * identity of whatever proc that thread was running.  The victim then
 * ctx_save()d the foreign proc at its next yield, restored it on resume,
 * and the resume kill hook read that proc's kill_pending after it had
 * exited and been freed (the Blk2 heap-use-after-free; __proc_reanchor's
 * self->task read was the same stale pointer).  gcc re-reads %fs per
 * access for the static-exe/IE models, which is why gcc CI never saw it.
 * Same hazard as MSVC caching __declspec(thread) across SwitchToFiber
 * (docs/KNOWN_ISSUES.md).  Regression: test/m5 Blk8.
 */
static XTC_THREAD_LOCAL struct xtc_proc *__current_proc_tls = NULL;
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
XTC_HOT
static struct xtc_proc **
__current_proc_slot(void)
{
	struct xtc_proc **volatile slot = &__current_proc_tls;
	return slot;
}
#define __current_proc (*__current_proc_slot())
static void __xtc_proc_kill_check(void);   /* installed as the resume kill hook */
static void __room_fire(struct xtc_proc *p, int gone);
static struct xtc_proc *__proc_reanchor(struct xtc_proc *self);

/*
 * Loop registry: loop pointer -> proc table, for every loop hosting
 * procs.  Read on EVERY send/wake (__table_for), written only when a
 * loop gets its first proc or is finalized.
 *
 *   __lt     dense array of the live entries [0, __lt_n) (inspection,
 *            the by-id fallback scan, and the hash rebuild source)
 *   __lt_h   open-addressed hash of the same entries (load <= 1/2), so
 *            a send finds its loop's table in O(1)
 *   __lt_ih  open-addressed hash keyed by the loop's process-wide id
 *            (pid.loop_id) -> the loop and its table, for __resolve.
 *            An id names one loop for the life of the process (see
 *            __xtc_loop_id_take), so a pid resolves to the loop that
 *            minted it or to nothing -- never to another executor's loop
 *            in the same slot, which the exec-relative ids of 2.1 did.
 *
 * Writers serialize on __lt_lock and bracket every change with the
 * __lt_seq seqlock; readers are lock-free and retry if a writer ran
 * (rare).  LOOP_TABLE_MAX bounds live loops, not loops ever created; a
 * full registry fails the spawn with XTC_E_RESOURCE.
 */
#define LOOP_TABLE_MAX 1024
#define LT_HCAP (2 * LOOP_TABLE_MAX)
struct lt_entry {
	xtc_loop_t *loop;
	struct xtc_proc_table *tbl;
};
/* __lt_ih entry: the id is copied in so a reader never dereferences a
 * loop it has not validated (the loop may be mid-finalize). */
struct lt_id_entry {
	uint32_t id;
	xtc_loop_t *loop;
	struct xtc_proc_table *tbl;
};
static pthread_mutex_t __lt_lock = PTHREAD_MUTEX_INITIALIZER;
static struct lt_entry __lt[LOOP_TABLE_MAX];
static int __lt_n;                                  /* under __lt_lock */
static struct lt_entry __lt_h[LT_HCAP];
static struct lt_id_entry __lt_ih[LT_HCAP];
static unsigned __lt_seq;

static inline unsigned
__lt_hash(const xtc_loop_t *loop)
{
	uint64_t v = (uint64_t)(uintptr_t)loop;
	v ^= v >> 29;
	v *= 0x9E3779B97F4A7C15ULL;
	return (unsigned)(v >> 40) & (LT_HCAP - 1u);
}

/* The id a pid minted on l carries, and the registry's key for l. */
static inline uint32_t
__lt_loop_id(const xtc_loop_t *l)
{
#if XTC_DST_BUG(XTC_DST_BUG_PIDEXEC)
	return (uint32_t)(l->exec_id < 0 ? 0 : l->exec_id + 1); /* 2.1 */
#else
	return l->id;
#endif
}

static inline unsigned
__lt_id_hash(uint32_t id)
{
	return (unsigned)((id * 2654435761u) >> 21) & (LT_HCAP - 1u);
}

/* Writer side of the seqlock (caller holds __lt_lock). */
static void
__lt_write_begin(void)
{
	xtc_atomic_store_u32(&__lt_seq,
	    xtc_atomic_load_u32(&__lt_seq, xtc_mo_relaxed) + 1u,
	    xtc_mo_relaxed);
	xtc_atomic_thread_fence(xtc_mo_release);
}
static void
__lt_write_end(void)
{
	xtc_atomic_store_u32(&__lt_seq,
	    xtc_atomic_load_u32(&__lt_seq, xtc_mo_relaxed) + 1u,
	    xtc_mo_release);
}

static void
__lt_hash_put(xtc_loop_t *loop, struct xtc_proc_table *t)
{
	unsigned h = __lt_hash(loop);
	while (xtc_atomic_load_ptr(&__lt_h[h].loop, xtc_mo_relaxed) != NULL)
		h = (h + 1u) & (LT_HCAP - 1u);
	xtc_atomic_store_ptr(&__lt_h[h].tbl, t, xtc_mo_release);
	xtc_atomic_store_ptr(&__lt_h[h].loop, loop, xtc_mo_release);
}

static void
__lt_id_put(xtc_loop_t *loop, struct xtc_proc_table *t)
{
	uint32_t id = __lt_loop_id(loop);
	unsigned h = __lt_id_hash(id);
	while (xtc_atomic_load_ptr(&__lt_ih[h].loop, xtc_mo_relaxed) != NULL)
		h = (h + 1u) & (LT_HCAP - 1u);
	xtc_atomic_store_u32(&__lt_ih[h].id, id, xtc_mo_release);
	xtc_atomic_store_ptr(&__lt_ih[h].tbl, t, xtc_mo_release);
	xtc_atomic_store_ptr(&__lt_ih[h].loop, loop, xtc_mo_release);
}

/* Lock-free lookup of loop's table (NULL if none). */
static struct xtc_proc_table *
__lt_find(xtc_loop_t *loop)
{
	unsigned seq, h;
	xtc_loop_t *l;
	struct xtc_proc_table *t;
	for (;;) {
		seq = xtc_atomic_load_u32(&__lt_seq, xtc_mo_acquire);
		if (seq & 1u)
			continue;              /* a writer is mid-change */
		t = NULL;
		for (h = __lt_hash(loop); ; h = (h + 1u) & (LT_HCAP - 1u)) {
			l = xtc_atomic_load_ptr(&__lt_h[h].loop,
			    xtc_mo_acquire);
			if (l == NULL)
				break;
			if (l == loop) {
				t = xtc_atomic_load_ptr(&__lt_h[h].tbl,
				    xtc_mo_acquire);
				break;
			}
		}
		xtc_atomic_thread_fence(xtc_mo_acquire);
		if (xtc_atomic_load_u32(&__lt_seq, xtc_mo_relaxed) == seq)
			return t;
	}
}

/*
 * Lock-free: the live registered loop whose id is `id` and its table
 * (NULL, NULL if none).  This is the cross-thread send/wake path and must
 * not take __lt_lock.  The probe is bounded: load <= 1/2, but a reader
 * racing a rebuild sees a mix of two states, so do not rely on reaching
 * an empty slot.
 */
static xtc_loop_t *
__lt_find_id(uint32_t id, struct xtc_proc_table **out_tbl)
{
	unsigned seq, h, k;
	xtc_loop_t *l, *found;
	struct xtc_proc_table *t;
	for (;;) {
		seq = xtc_atomic_load_u32(&__lt_seq, xtc_mo_acquire);
		if (seq & 1u)
			continue;
		found = NULL;
		t = NULL;
		for (h = __lt_id_hash(id), k = 0; k < LT_HCAP;
		     h = (h + 1u) & (LT_HCAP - 1u), k++) {
			l = xtc_atomic_load_ptr(&__lt_ih[h].loop,
			    xtc_mo_acquire);
			if (l == NULL)
				break;
			if (xtc_atomic_load_u32(&__lt_ih[h].id,
			        xtc_mo_acquire) == id) {
				found = l;
				t = xtc_atomic_load_ptr(&__lt_ih[h].tbl,
				    xtc_mo_acquire);
				break;
			}
		}
		xtc_atomic_thread_fence(xtc_mo_acquire);
		if (xtc_atomic_load_u32(&__lt_seq, xtc_mo_relaxed) == seq) {
			*out_tbl = t;
			return found;
		}
	}
}

/* Remove loop from the registry; returns its table (NULL if absent).
 * Caller holds __lt_lock. */
static struct xtc_proc_table *
__lt_remove_locked(xtc_loop_t *loop)
{
	struct xtc_proc_table *tbl = NULL;
	int i, j;
	for (i = 0; i < __lt_n; i++)
		if (xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed) == loop)
			break;
	if (i == __lt_n)
		return NULL;
	tbl = xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
	__lt_write_begin();
	/* Dense array: move the last entry into the hole. */
	__lt_n--;
	xtc_atomic_store_ptr(&__lt[i].loop,
	    xtc_atomic_load_ptr(&__lt[__lt_n].loop, xtc_mo_relaxed),
	    xtc_mo_release);
	xtc_atomic_store_ptr(&__lt[i].tbl,
	    xtc_atomic_load_ptr(&__lt[__lt_n].tbl, xtc_mo_relaxed),
	    xtc_mo_release);
	xtc_atomic_store_ptr(&__lt[__lt_n].loop, NULL, xtc_mo_release);
	xtc_atomic_store_ptr(&__lt[__lt_n].tbl, NULL, xtc_mo_release);
	/* Both hashes: rebuild from the dense array (no tombstones). */
	for (j = 0; j < (int)LT_HCAP; j++) {
		xtc_atomic_store_ptr(&__lt_h[j].loop, NULL, xtc_mo_relaxed);
		xtc_atomic_store_ptr(&__lt_h[j].tbl, NULL, xtc_mo_relaxed);
		xtc_atomic_store_ptr(&__lt_ih[j].loop, NULL, xtc_mo_relaxed);
		xtc_atomic_store_ptr(&__lt_ih[j].tbl, NULL, xtc_mo_relaxed);
		xtc_atomic_store_u32(&__lt_ih[j].id, 0, xtc_mo_relaxed);
	}
	for (j = 0; j < __lt_n; j++) {
		__lt_hash_put(xtc_atomic_load_ptr(&__lt[j].loop,
		                  xtc_mo_relaxed),
		    xtc_atomic_load_ptr(&__lt[j].tbl, xtc_mo_relaxed));
		__lt_id_put(xtc_atomic_load_ptr(&__lt[j].loop, xtc_mo_relaxed),
		    xtc_atomic_load_ptr(&__lt[j].tbl, xtc_mo_relaxed));
	}
	__lt_write_end();
	return tbl;
}

/* Tables of finalized loops, kept for reuse (under __lt_lock). */
static struct xtc_proc_table *__lt_tbl_free;
static void __proc_release(struct xtc_proc *p);
static void __scope_recover_cb(void *arg);
struct xtc_scope;
static void __scope_abandon(struct xtc_scope *s);

/*
 * `loop` is about to be finalized with procs still on it.  None of them
 * will unwind (see __xtc_proc_loop_unregister), so drop what each one
 * registered, newest first: an open scope gives up the wait state the
 * library holds outside the proc on its behalf (__scope_abandon; the
 * heap node of a proc parked in xtc_send_wait or xtc_reg_whereis_wait,
 * which a later wake would otherwise follow to the freed fiber) and is
 * freed; every other record, and every at-exit hook, is dropped unrun.
 *
 * Called by __xtc_proc_loop_unregister, and by xtc_exec_destroy for all
 * of its loops before it finalizes the first (__proc_loop_unwait_early):
 * a migratable waiter parked on another loop of the executor is woken
 * through that loop, so its node must go while every loop still exists.
 * A second call finds nothing.  A proc that unwound is not here: its
 * exit emptied its registry and took it out of the table.  The caller
 * has ended the pool work of the loop's fibers (xtc_par,
 * xtc_blocking_run), which may use a waiting proc's scope.
 *
 * No table lock is held across a proc: a finalizer takes the lock of
 * the object it unlinks from.  The loop is stopped, so nothing else
 * reads or writes these procs' registries, and none of them can exit.
 */
static void
__proc_loop_unwait(xtc_loop_t *loop)
{
	struct xtc_proc_table *tbl;
	struct xtc_proc *p;
	struct xtc_recov_rec r;
	size_t k;
	unsigned st;
	int done, n_procs = 0, n_recs = 0, n_scopes = 0, n_hooks = 0;

	if ((tbl = __lt_find(loop)) == NULL)
		return;
	for (k = 0;; k++) {
		st = __pt_stripe((uint32_t)k);
		(void) __proc_mtx_lock(&tbl->stripes[st]);
		done = k >= tbl->cap;
		p = done ? NULL : tbl->slots[k].proc;
		(void) __proc_mtx_unlock(&tbl->stripes[st]);
		if (done)
			break;
		if (p == NULL)
			continue;
		if (p->n_recov > 0 || p->n_at_exit > 0)
			n_procs++;
		n_hooks += p->n_at_exit;
		p->n_at_exit = 0;
		while (p->n_recov > 0) {
			r = p->recov[--p->n_recov];
			n_recs++;
			if (r.kind == XTC_RECOV_CB &&
			    r.fn == __scope_recover_cb) {
				n_scopes++;
				__scope_abandon(r.ptr);
			}
		}
	}
	/* Silent otherwise: what these would have released is still held. */
	if (n_procs > 0)
		xtc_log_write(xtc_log_default(), XTC_LOG_DEBUG,
		    "loop %u: freed %d proc(s) that had not unwound; their "
		    "%d recovery record(s) (%d open scope(s)) and %d at-exit "
		    "hook(s) did not run",
		    loop->id, n_procs, n_recs, n_scopes, n_hooks);
}

/*
 * M11.5b: invalidate the registry entry for `loop` and tear down its
 * table.  Called from xtc_loop_destroy.  Idempotent.
 *
 * A loop may be finalized with procs still alive (an executor shut down
 * with idle connection procs parked in recv).  Their fibers are freed by
 * the loop's all_tasks walk right after this, so the procs can never
 * exit: release here what exit would have -- queued and saved messages,
 * link and monitor entries, the proc's memory context -- then drop the
 * owner reference (a sender still holding a resolver reference frees the
 * struct when it lets go).  At-exit callbacks are NOT run: they would
 * run off their fiber, after their loop stopped.  Nor are the recovery
 * registry's records, for the same reason (__proc_loop_unwait).
 *
 * The table itself is not freed: __lt_find is lock-free, so a reader on
 * another thread may hold the table pointer across this removal.  The
 * table is emptied under all its stripes (cap 0, so such a reader takes
 * a still-valid stripe lock and finds nothing) and kept on a list that
 * __table_get reuses, bounded by the peak number of loops with procs.
 */
void
__xtc_proc_loop_unregister(xtc_loop_t *loop)
{
	struct xtc_proc_table *tbl = NULL;
	struct xtc_proc_slot *slots;
	size_t k, cap;

	/* Before anything of the loop is torn down: a pool worker still
	 * running a parked fiber's offload writes into that fiber's frame
	 * and wakes its task when it finishes. */
	__xtc_blocking_loop_fini(loop);
	__proc_loop_unwait(loop);
	(void) __proc_mtx_lock(&__lt_lock);
	tbl = __lt_remove_locked(loop);
	(void) __proc_mtx_unlock(&__lt_lock);
	if (tbl == NULL)
		return;

	__pt_lock_all(tbl);
	slots = tbl->slots;
	cap = tbl->cap;
	tbl->slots = NULL;
	tbl->cap = 0;
	tbl->hw = 0;
	xtc_atomic_store_size(&tbl->n_used, 0, xtc_mo_relaxed);
	(void) __proc_mtx_lock(&tbl->free_lock);
	tbl->free_head = XTC_PT_FREE_NONE;
	(void) __proc_mtx_unlock(&tbl->free_lock);
	__pt_unlock_all(tbl);

	for (k = 0; k < cap; k++) {
		struct xtc_proc *p = slots[k].proc;
		struct envelope *e, *n, *dead;
		struct link_entry *le, *next_le;
		struct mon_entry *me, *next_me;
		if (p == NULL)
			continue;
		/* Under mbox_lock: a late sender either queued before this
		 * (drained here) or sees the proc dead and drops its message. */
		(void) __proc_mtx_lock(&p->mbox_lock);
		xtc_atomic_store_i32(&p->alive, 0, xtc_mo_relaxed);
		xtc_atomic_store_ptr(&p->run_task, NULL, xtc_mo_relaxed);
		p->waker_armed = 0;
		/* The proc is gone; nothing will consume a stored wake.  The
		 * two flags are written together everywhere else, so leaving
		 * one set here would invite a later reader to trust it. */
		p->wake_stored = 0;
		dead = p->mbox_head;
		p->mbox_head = p->mbox_tail = NULL;
		p->mbox_n = 0;
		(void) __proc_mtx_unlock(&p->mbox_lock);
		/* Freed unlocked: a payload destructor may call back in. */
		for (e = dead; e != NULL; e = n) {
			n = e->next;
			/* Planted bug 193 (FDPASS_MBOX_DRAIN_LEAK): a dying
			 * mailbox frees its messages but not their
			 * descriptors. */
			if (XTC_DST_BUG(XTC_DST_BUG_FDPASS_MBOX_DRAIN_LEAK))
				e->flags &= ~(ENV_F_FD | ENV_F_FDSOCK);
			__env_free(e);
		}
		__room_fire(p, 1);
		for (e = p->save_head; e != NULL; e = n) {
			n = e->next;
			__env_free(e);
		}
		p->save_head = p->save_tail = p->rmark = NULL;
		xtc_atomic_store_size(&p->mbox_saved, 0, xtc_mo_relaxed);
		for (le = p->links; le != NULL; le = next_le) {
			next_le = le->next;
			__link_put(le);
		}
		p->links = NULL;
		for (me = p->monitors; me != NULL; me = next_me) {
			next_me = me->next;
			__mon_put(me);
		}
		p->monitors = NULL;
		for (me = p->monitored_by; me != NULL; me = next_me) {
			next_me = me->next;
			__mon_put(me->peer);
			__mon_free(me);
		}
		p->monitored_by = NULL;
		__xtc_pdict_proc_exit(p->pid);
		__xtc_fswatch_proc_exit(p->pid);
		if (p->proc_mctx != NULL) {
			xtc_mctx_destroy(p->proc_mctx);
			p->proc_mctx = NULL;
		}
		__proc_release(p);   /* the owner reference */
	}
	__os_free(slots);

	(void) __proc_mtx_lock(&__lt_lock);
	tbl->retired_next = __lt_tbl_free;
	__lt_tbl_free = tbl;
	(void) __proc_mtx_unlock(&__lt_lock);
}

static struct xtc_proc_table *
__table_for(xtc_loop_t *loop, int create)
{
	(void)create;   /* lookup only; creation is __table_get */
	return __lt_find(loop);
}

/* The table for `loop`, creating and registering it on first use.
 * XTC_E_RESOURCE when LOOP_TABLE_MAX live loops already host procs. */
static int
__table_get(xtc_loop_t *loop, struct xtc_proc_table **out)
{
	struct xtc_proc_table *t;
	unsigned s;
	int rc = XTC_OK;

	if ((t = __lt_find(loop)) != NULL) {
		*out = t;
		return XTC_OK;
	}
	(void) __proc_mtx_lock(&__lt_lock);
	if ((t = __lt_find(loop)) != NULL)
		goto out;
	if (__lt_n >= LOOP_TABLE_MAX) {
		rc = XTC_E_RESOURCE;
		goto out;
	}
	if ((t = __lt_tbl_free) != NULL) {
		/* A finalized loop's table: already emptied, locks live. */
		__lt_tbl_free = t->retired_next;
		t->retired_next = NULL;
	} else {
		if ((rc = __os_calloc(1, sizeof *t, (void **)&t)) != XTC_OK) {
			t = NULL;
			goto out;
		}
		for (s = 0; s < XTC_PT_NSTRIPES; s++)
			(void)pthread_mutex_init(&t->stripes[s], NULL);
		(void)pthread_mutex_init(&t->free_lock, NULL);
		t->free_head = XTC_PT_FREE_NONE;
		t->inited = 1;
	}
	__lt_write_begin();
	xtc_atomic_store_ptr(&__lt[__lt_n].tbl, t, xtc_mo_release);
	xtc_atomic_store_ptr(&__lt[__lt_n].loop, loop, xtc_mo_release);
	__lt_n++;
	__lt_hash_put(loop, t);
	__lt_id_put(loop, t);
	__lt_write_end();
out:
	(void) __proc_mtx_unlock(&__lt_lock);
	*out = t;
	return rc;
}

/*
 * Ceiling on slot indices per loop.  local_id is 32 bits and
 * XTC_PT_FREE_NONE (UINT32_MAX) ends the free list, so indices stop one
 * short of it.  In practice memory and the xtc_res caps (tasks, fds)
 * stop a loop long before: a live proc costs a fiber stack.  Through
 * 1.x local_id was 16 bits and this was 65,536 -- a server running one
 * proc per connection stopped accepting at ~65,500 clients per loop.
 * Refused with XTC_E_RESOURCE (never wrapped: a wrapped index would hand
 * out a pid identical to a live one).
 */
#define XTC_PROC_MAX_LOCAL_ID ((size_t)UINT32_MAX)

/* Give p a slot and its pid (p->loop set by the caller). */
static int
__table_alloc_slot(struct xtc_proc_table *t, struct xtc_proc *p)
{
	size_t i;
	int rc = XTC_OK;
	size_t new_cap, idx;
	struct xtc_proc_slot *ns = NULL;
	/* Spawn path: may grow (realloc) the slot array, so it claims ALL
	 * stripes -- no lookup/release on any local_id can be mid-flight
	 * while the array base moves.  Spawns are far rarer than sends, so
	 * serializing them is fine; the slot pick itself is O(1). */
	__pt_lock_all(t);
	(void) __proc_mtx_lock(&t->free_lock);
	idx = t->free_head;
	if (idx != XTC_PT_FREE_NONE)
		t->free_head = t->slots[idx].next_free;
	(void) __proc_mtx_unlock(&t->free_lock);
	if (idx != XTC_PT_FREE_NONE)
		goto take;
	if (t->hw < t->cap) {
		idx = t->hw++;
		goto take;
	}
	/* Grow -- but never past what local_id can represent. */
	if (t->cap >= XTC_PROC_MAX_LOCAL_ID) {
		rc = XTC_E_RESOURCE; goto out;
	}
	new_cap = t->cap == 0 ? 16 : t->cap * 2;
	if (new_cap > XTC_PROC_MAX_LOCAL_ID)
		new_cap = XTC_PROC_MAX_LOCAL_ID;
	if (new_cap > SIZE_MAX / sizeof *ns) {   /* 32-bit size_t */
		rc = XTC_E_NOMEM; goto out;
	}
	__os_alloc_unowned_enter();     /* the table's, not the spawner's */
	rc = __os_realloc(t->slots, new_cap * sizeof *ns, (void **)&ns);
	__os_alloc_unowned_leave();
	if (rc != XTC_OK) {
		rc = XTC_E_NOMEM; goto out;
	}
	for (i = t->cap; i < new_cap; i++) {
		ns[i].proc = NULL;
		ns[i].gen = 0;
		ns[i].next_free = XTC_PT_FREE_NONE;
	}
	t->slots = ns;
	t->cap = new_cap;
	idx = t->hw++;
take:
	t->slots[idx].proc = p;
	/* p->pid before the stripes drop: a resolver that finds p here
	 * compares it (see __resolve). */
	p->pid.loop_id = __lt_loop_id(p->loop);
	p->pid.local_id = (uint32_t)idx;
	p->pid.gen = ++t->slots[idx].gen;
	xtc_atomic_fetch_add_size(&t->n_used, 1, xtc_mo_relaxed);
out:
	__pt_unlock_all(t);
	return rc;
}

/* Vacate slot `local_id` (caller holds its stripe and saw proc != NULL)
 * and return it to the free list. */
static void
__table_vacate_locked(struct xtc_proc_table *t, uint32_t local_id)
{
	t->slots[local_id].proc = NULL;
	xtc_atomic_fetch_sub_size(&t->n_used, 1, xtc_mo_relaxed);
	(void) __proc_mtx_lock(&t->free_lock);
	t->slots[local_id].next_free = t->free_head;
	t->free_head = local_id;
	(void) __proc_mtx_unlock(&t->free_lock);
}

static void
__proc_free(struct xtc_proc *p);   /* final teardown; see __notify_links_and_monitors */

/* Drop a reference; free the struct when the last one goes.  Safe to
 * call from any thread. */
XTC_HOT
static void
__proc_release(struct xtc_proc *p)
{
	if (p == NULL) return;
	if (xtc_atomic_fetch_sub_i32(&p->refs, 1, xtc_mo_acq_rel) == 1)
		__proc_free(p);
}

XTC_HOT
static struct xtc_proc *
__table_lookup(struct xtc_proc_table *t, uint32_t local_id, uint64_t gen)
{
	struct xtc_proc *p = NULL;
	unsigned st = __pt_stripe(local_id);
	(void) __proc_mtx_lock(&t->stripes[st]);
	if (local_id < t->cap &&
	    t->slots[local_id].proc != NULL &&
	    t->slots[local_id].gen == gen) {
		p = t->slots[local_id].proc;
		/* Take a ref WHILE this local_id's stripe is held.  The
		 * teardown path (__table_release) detaches the slot
		 * (proc = NULL) under the SAME stripe before dropping the
		 * owner ref, so a resolver either sees the live proc and pins
		 * it here, or sees NULL -- never a freed pointer in between.
		 * The caller must __proc_release when done. */
		xtc_atomic_fetch_add_i32(&p->refs, 1, xtc_mo_relaxed);
	}
	(void) __proc_mtx_unlock(&t->stripes[st]);
	return p;
}

/* An owner-qualified presence check for child teardown. Unlike a global PID
 * search, this cannot mistake another standalone loop's equal PID for ours.
 * The caller keeps loop alive and serializes owner/quiescent use. */
int
__xtc_proc_loop_contains(xtc_loop_t *loop, xtc_pid_t pid)
{
	struct xtc_proc_table *table;
	struct xtc_proc *p;
	int found;

	table = __table_for(loop, 0);
	if (table == NULL)
		return 0;
	p = __table_lookup(table, pid.local_id, pid.gen);
	found = p != NULL && xtc_pid_eq(p->pid, pid);
	__proc_release(p);
	return found;
}

/* 1 iff `pid` names a live proc (resolved by its loop id, any thread):
 * its body has not yet ended.  A proc in its exit hooks is no longer
 * alive.  A snapshot: the proc may exit right after. */
static struct xtc_proc *__resolve(xtc_pid_t pid, xtc_loop_t **out);
int
__xtc_proc_alive(xtc_pid_t pid)
{
	struct xtc_proc *p;
	int alive;
	if (xtc_pid_is_none(pid))
		return 0;
	p = __resolve(pid, NULL);
	alive = p != NULL && xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed);
	__proc_release(p);
	return alive;
}

/* Test seam: set the generation of FREE slot `local_id` on `loop`, so a
 * test can reach a generation a real run would need 2^32 spawns of one
 * slot to reach.  XTC_E_INVAL if the slot is out of range or occupied. */
int
__xtc_proc_slot_gen_set(xtc_loop_t *loop, uint32_t local_id, uint64_t gen)
{
	struct xtc_proc_table *t = __table_for(loop, 0);
	unsigned st = __pt_stripe(local_id);
	int rc = XTC_E_INVAL;

	if (t == NULL)
		return XTC_E_INVAL;
	(void) __proc_mtx_lock(&t->stripes[st]);
	if (local_id < t->hw && t->slots[local_id].proc == NULL) {
		t->slots[local_id].gen = gen;
		rc = XTC_OK;
	}
	(void) __proc_mtx_unlock(&t->stripes[st]);
	return rc;
}

static void
__table_release(struct xtc_proc_table *t, uint32_t local_id)
{
	unsigned st = __pt_stripe(local_id);
	(void) __proc_mtx_lock(&t->stripes[st]);
	if (local_id < t->cap) {
		if (t->slots[local_id].proc != NULL)
			__table_vacate_locked(t, local_id);
	}
	(void) __proc_mtx_unlock(&t->stripes[st]);
}

/* ---------- mailbox plumbing ---------- */

static void
__mbox_push_locked(struct xtc_proc *p, struct envelope *e)
{
	e->next = NULL;
	if (p->mbox_tail == NULL) p->mbox_head = p->mbox_tail = e;
	else { p->mbox_tail->next = e; p->mbox_tail = e; }
	p->mbox_n++;
	if (p->mbox_n > p->mbox_peak) {
		p->mbox_peak = p->mbox_n;
		/* xtc_tail MSG source: a new mailbox depth high-water -- the
		 * signal that a consumer is falling behind its producers. */
		__xtc_tail_emit(XTC_TAIL_MSG, XTC_TAIL_MBOX_HWM, p->pid,
		    (uint64_t)p->mbox_peak);
	}
	p->mbox_recv_total++;
}

/*
 * A sender waiting for room in a mailbox.  WAIT: xtc_send_wait, parked
 * on `wake` (its own heap node; a kill unlinks it through a scope
 * finalizer).  NOTE: xtc_send_notify, one per (caller, target), answered
 * with an 'R' ROOM message.  Linked on the target, under its mbox_lock.
 */
struct room_waiter {
	struct room_waiter *next;
	int                 note;      /* 1 = NOTE, 0 = WAIT */
	int                 linked;    /* on the target's list */
	int                 gone;      /* fired because the target exited */
	/* WAIT */
	xtc_notify_t       *wake;
	struct xtc_proc    *target;    /* pinned by a resolver ref */
	/* NOTE */
	xtc_pid_t           from;
	uint64_t            ref;
};

/* The room a waiter needs: at most half of cap in use (mailbox + save
 * queue), so a woken sender is not refused again at once.  The seq_cst
 * load pairs with the owner's seq_cst decrement of mbox_saved on a
 * save-queue take (see __room_check).  Called with p->mbox_lock held. */
static int
__room_ok_locked(const struct xtc_proc *p)
{
	return p->mbox_n + p->mbox_inflight +
	    xtc_atomic_load_size(&p->mbox_saved, xtc_mo_seq_cst) <=
	    p->mbox_cap / 2;
}

/* Append w.  The head is published seq_cst: the owner reads it without
 * the lock.  Called with p->mbox_lock held. */
static void
__room_link_locked(struct xtc_proc *p, struct room_waiter *w)
{
	w->next = NULL;
	w->linked = 1;
	if (p->room_tail == NULL)
		xtc_atomic_store_ptr(&p->room, w, xtc_mo_seq_cst);
	else
		p->room_tail->next = w;
	p->room_tail = w;
}

/* Unlink w if linked.  Called with p->mbox_lock held. */
static void
__room_unlink_locked(struct xtc_proc *p, struct room_waiter *w)
{
	struct room_waiter *cur, *prev = NULL;
	if (!w->linked)
		return;
	for (cur = xtc_atomic_load_ptr(&p->room, xtc_mo_relaxed); cur != NULL;
	    prev = cur, cur = cur->next)
		if (cur == w)
			break;
	if (cur != NULL) {
		if (prev == NULL)
			xtc_atomic_store_ptr(&p->room, w->next, xtc_mo_seq_cst);
		else
			prev->next = w->next;
		if (p->room_tail == w)
			p->room_tail = prev;
	}
	w->linked = 0;
}

struct env_fd;
static int __send_ex(xtc_loop_t *, xtc_pid_t, const void *, size_t, void *,
    unsigned, struct mon_entry *, const struct env_fd *);

/*
 * Wake the senders waiting on p's mailbox: all of them when the proc
 * exits (gone), else those that the room below half of cap allows, from
 * the head.  WAIT nodes are signalled under the lock (the notify lives in
 * the waiter's node, which it frees only after unlinking under this same
 * lock); NOTE nodes are unlinked here and answered with a ROOM message
 * after the unlock (a send takes another proc's mbox_lock).
 */
static void
__room_fire(struct xtc_proc *p, int gone)
{
	struct room_waiter *notes = NULL, **ntail = &notes, *w, *next;
	size_t budget;
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		uint64_t  ref;
		xtc_pid_t pid;
		uint8_t   gone;
	} XTC_PACKED rm;
	XTC_PACK_POP

	(void) __proc_mtx_lock(&p->mbox_lock);
	if (gone)
		p->room_closed = 1;
	/* Wake as many as there is room for (each sends one message), not
	 * the whole list: the rest stay queued for the next take. */
	budget = __room_ok_locked(p) ?
	    p->mbox_cap - p->mbox_n - p->mbox_inflight -
	        xtc_atomic_load_size(&p->mbox_saved, xtc_mo_relaxed) :
	    0;
	while ((w = xtc_atomic_load_ptr(&p->room, xtc_mo_relaxed)) != NULL &&
	    (gone || budget-- > 0)) {
		__room_unlink_locked(p, w);
		w->gone = gone;
		if (w->note) {
			w->next = NULL;
			*ntail = w;
			ntail = &w->next;
		} else {
			(void)xtc_notify_signal(w->wake);
		}
	}
	(void) __proc_mtx_unlock(&p->mbox_lock);
	for (w = notes; w != NULL; w = next) {
		next = w->next;
		rm.kind = 'R';
		rm.ref = w->ref;
		rm.pid = p->pid;
		rm.gone = (uint8_t)w->gone;
		/* XTC_CONTROL_BOUND: one per xtc_send_notify the caller
		 * made; it bypasses the caller's own cap (it asked). */
		(void)__xtc_send_control(NULL, w->from, &rm, sizeof rm, NULL,
		    XTC_MK_SYS);
		__os_free(w);
	}
}

/* After the owner took a message: wake room waiters if any.  A mailbox
 * pop is under mbox_lock, so it is ordered with a waiter's link by the
 * lock.  A save-queue take is not: its seq_cst decrement of mbox_saved
 * and this seq_cst load, against the waiter's seq_cst publish of `room`
 * and seq_cst read of mbox_saved (__room_link_locked, __room_ok_locked),
 * mean either the owner sees the waiter or the waiter sees the room. */
static inline void
__room_check(struct xtc_proc *p)
{
	if (XTC_UNLIKELY(xtc_atomic_load_ptr(&p->room, xtc_mo_seq_cst) !=
	        NULL))
		__room_fire(p, 0);
}

static struct envelope *
__mbox_pop_locked(struct xtc_proc *p)
{
	struct envelope *e = p->mbox_head;
	if (e == NULL) return NULL;
	p->mbox_head = e->next;
	if (p->mbox_head == NULL) p->mbox_tail = NULL;
	p->mbox_n--;
	/* Drop the watermark latch once the backlog drains below the
	 * level, so a later refill fires the callback again. */
	if (p->mbox_wm_lvl > 0 && p->mbox_n < p->mbox_wm_lvl)
		p->mbox_wm_fired = 0;
	return e;
}

/*
 * Whether p's mailbox refuses a message now: the proc is dead, or the
 * message has USER admission and the mailbox is full (queued, saved and
 * in flight count against the cap), or the simulator's spurious-full
 * buggify fires.  Called with p->mbox_lock held.
 */
XTC_HOT
static int
__mbox_refuses_locked(struct xtc_proc *p, int control)
{
	if (!xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed))
		return 1;
	/* control: a message the library sends a receiver that must get it
	 * (a DOWN, a reply, a stop kick: see __xtc_send_control).  It
	 * bypasses mailbox_cap (and the spurious-full buggify): those
	 * messages are bounded by protocol, not by traffic, and dropping one
	 * leaves a supervisor waiting forever for a death it asked to
	 * observe, or a caller for its reply. */
	if (control)
		return 0;
	if (p->mbox_cap > 0 &&
	    p->mbox_n + p->mbox_inflight +
	            xtc_atomic_load_size(&p->mbox_saved, xtc_mo_relaxed) >=
	        p->mbox_cap)
		return 1;
	/* Buggify: under sim, when the "spurious_full" site is activated for
	 * this run (a once-per-run seeded gate), report the mailbox full on
	 * SOME sends (a fresh per-call seeded coin) even with room to spare.
	 * Reporting XTC_E_AGAIN early is a LEGAL outcome (the cap is a soft
	 * backpressure limit), so this exercises every sender's drop/retry
	 * handling under the seeded schedule -- FoundationDB's "smallest
	 * legal buffer" buggify.  The per-call coin (25%) keeps sends
	 * eventually succeeding so senders that retry make progress.  A
	 * no-op in production. */
	return XTC_SIM_BUGGIFY("proc.mbox.spurious_full") && xtc_sim_fault(250);
}

/* queued != NULL: a synchronous send, told whether e was queued; a
 * refused e is then handed back (__env_reject: an owned buffer returns
 * to its caller).  queued == NULL: a deferred delivery (the simulator's
 * net latency) that __mbox_deliver admitted when it was sent, holding a
 * slot in mbox_inflight unless it is control; it is queued unless the
 * proc died meanwhile, and a dropped e is the library's to free. */
static int
__mbox_deliver_locked(struct xtc_proc *p, struct envelope *e, int control,
    int *queued, struct mon_entry *mon)
{
	int armed, refused, rc = XTC_OK;
	int wm_fire = 0;
	size_t wm_depth = 0, wm_cap = 0;
	xtc_waker_t wk = { 0 };
	(void) __proc_mtx_lock(&p->mbox_lock);
#if !XTC_DST_BUG(XTC_DST_BUG_SIM_DROP_LATE)
	if (queued == NULL && !control)
		p->mbox_inflight--;
#endif
	/* A monitor's DOWN (mon is the watcher's entry): dropped if the
	 * watcher has called xtc_demonitor, else recorded as queued.  Both
	 * under this lock, which xtc_demonitor takes to decide, so a DOWN is
	 * either seen by it in the mailbox or never queued. */
	if (mon != NULL) {
#if !XTC_DST_BUG(XTC_DST_BUG_DEMON_INFLIGHT)
		if (mon->cancelled) {
			(void)__proc_mtx_unlock(&p->mbox_lock);
			if (queued != NULL)
				*queued = 1; /* delivered, then demonitored */
			__env_free(e);
			return XTC_OK;
		}
#endif
		mon->down_queued = 1;
	}
	/* An admitted deferred delivery is refused only by a death: its
	 * room was reserved when it was sent. */
#if !XTC_DST_BUG(XTC_DST_BUG_SIM_DROP_LATE)
	if (queued == NULL)
		refused = !xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed);
	else
#endif
		refused = __mbox_refuses_locked(p, control);
	if (refused) {
		p->mbox_drop_total++;
		(void) __proc_mtx_unlock(&p->mbox_lock);
		if (queued != NULL) {
			*queued = 0;
			__env_reject(e);
		} else {
			__env_free(e);
		}
		return XTC_E_AGAIN;
	}
	/* Race window: the alive/capacity check passed but the envelope
	 * is not yet linked.  A test pauses a sender here, exits or
	 * fills the target, then releases to confirm the delivery still
	 * observes a consistent mailbox state under the lock. */
	XTC_INJECTION_POINT("proc.mbox.pre_push");
	__mbox_push_locked(p, e);
	if (queued != NULL)
		*queued = 1;
	/* Watermark rising edge: fire once when the depth first reaches
	 * the level; capture under the lock, invoke after releasing it
	 * (the callback must be free to call back into proc APIs). */
	if (p->mbox_wm_lvl > 0 && !p->mbox_wm_fired &&
	    p->mbox_n >= p->mbox_wm_lvl) {
		p->mbox_wm_fired = 1;
		wm_fire = (p->mbox_wm_fn != NULL);
		wm_depth = p->mbox_n;
		wm_cap = p->mbox_cap;
	}
	/* A mail-blind (XTC_WAIT_FD_ONLY) wait does not wake for mail; the
	 * message waits for the receiver's next recv. */
	armed = p->waker_armed && !p->waker_no_mail;
	/* Wake the parked receiver UNDER mbox_lock, as xtc_proc_wake and
	 * xtc_exit_pid do.  The receiver clears waker_armed under this lock
	 * after it resumes, and its exit takes it too, so while we hold it
	 * the receiver cannot run past its park, exit and have its task
	 * reclaimed and reused: the wake and the wake_revents bit always land
	 * on the task that armed the waker.  Firing after the unlock let a
	 * descheduled sender wake (and tag) whatever task reused the struct.
	 * xtc_waker_wake takes no proc lock (it CASes the task state and
	 * queues it locally or on the target loop's lock-free inbox). */
	if (armed) {
		wk = p->recv_waker;
		/* Record the wake cause so xtc_proc_wait_fd / etc. can
		 * tell why we resumed. */
		if (p->task != NULL)
			xtc_atomic_fetch_or_u32(&p->task->wake_revents,
			    XTC_WAIT_MAILBOX, xtc_mo_relaxed);
#if !XTC_DST_BUG(XTC_DST_BUG_LOSTWAKE)
		/* The message is already queued, so a failed wake cannot be
		 * rolled back.  Report it instead of returning XTC_OK over a
		 * parked receiver that was never woken: the caller must not
		 * resend (the message IS delivered) and may retry the wake with
		 * xtc_proc_wake. */
		rc = xtc_waker_wake(&wk);
#endif   /* planted bug LOSTWAKE: drop this wake -> parked receiver hangs */
	}
	(void) __proc_mtx_unlock(&p->mbox_lock);
	if (wm_fire)
		p->mbox_wm_fn(p->pid, wm_depth, wm_cap, p->mbox_wm_user);
	return rc;
}

/*
 * DST net-latency: deferred cross-loop deliveries, kept in per-pair order.
 *
 * Under xtc_sim_net_latency_enable a cross-loop message is held in flight for a
 * seeded latency and then pushed into the mailbox through
 * __mbox_deliver_locked, the production path, so a delayed message
 * behaves like an on-time one observed later in virtual time.  The
 * mailbox admits it when it is sent and holds its room (mbox_inflight),
 * so a sender told XTC_OK never has it dropped for want of room.
 *
 * Each latency is drawn per message, so a later message of one pair can
 * fall due first.  Delivering it then would break the DELIVERY contract
 * (xtc_proc.h): one sender's messages in send order, a DOWN after the
 * dead proc's last message to the watcher.  So the receiver keeps every
 * in-flight message in a list in send order (fly_head, under
 * mbox_lock), each node keyed by its sender (e->from: a DOWN or link
 * EXIT is sent from the dying proc's fiber, a reply from the server's).
 * Plain threads that never called xtc_thread_register all send as
 * XTC_PID_NONE and so share one order, which the contract allows.
 * A due event only marks its own node RIPE, then delivers the pair's
 * ripe prefix: the pair's nodes from the oldest on, up to its first node
 * not yet due.  Message j of a pair therefore lands at the max of the
 * due times of messages 1..j, never before an earlier one, whatever
 * order the events fire in (swizzle may run one past a later peer).
 * Messages of different senders still interleave by their own draws.
 * No coin is drawn for it, so every seed keeps its draws.
 *
 * A send that is not deferred (same loop, or a zero latency) to a
 * receiver holding an in-flight message of the same pair joins the list
 * already ripe, with no event, and is delivered right behind it: a
 * migratable sender that moved to the receiver's loop between two sends,
 * or a DOWN sent from the watcher's loop.
 *
 * The list is bounded by what is in flight to this one receiver: user
 * messages by its mailbox_cap (mbox_inflight), control ones by their
 * protocol.  It dies with the receiver (__proc_free), so a dead
 * receiver's in-flight messages are freed there.
 *
 * The due event holds a TICKET (receiver pid, node seq), never a node or
 * the proc: between scheduling and firing the receiver can exit and be
 * reaped, its slot reused, so the ticket re-resolves the pid at fire time
 * (the generation check in __resolve rejects a reused slot) and finds
 * nothing if the proc, and its list, are gone.  Capturing a raw struct
 * xtc_proc * here was a use-after-free (DST machine death + net latency).
 */
struct __mbox_fly {
	struct __mbox_fly *next;
	xtc_pid_t key;        /* the sender: the pair's identity */
	uint64_t seq;         /* the ticket's name for it */
	int ripe;             /* due: deliverable once the pair's head is */
	int control;
	struct envelope *e;
	struct mon_entry *mon; /* a DOWN's watcher entry; holds a ref */
};

struct __mbox_deferred {
	xtc_pid_t pid;        /* the receiver */
	uint64_t seq;         /* its in-flight node */
};

/* Forward decl (definition at __resolve below): the deferred callback
 * re-resolves the target by pid at fire time. */
static struct xtc_proc *__resolve(xtc_pid_t pid, xtc_loop_t **out);
/* Link-list edits under a proc's table lock (defined with xtc_link). */
static int  __peer_push_link(xtc_pid_t peer_pid, struct link_entry *e);
static struct link_entry *__peer_take_link(xtc_pid_t, xtc_pid_t,
    const struct link *);

/* The pair e travels on: its sender.  Planted bug 247 (ORDER_DOWN) puts
 * a DOWN or link EXIT on a pair of its own, so it overtakes. */
static xtc_pid_t
__fly_key(const struct envelope *e)
{
	xtc_pid_t k = e->from;
	if (XTC_DST_BUG(XTC_DST_BUG_ORDER_DOWN) &&
	    __env_kind(e) == XTC_MK_SYS) {
		k.loop_id = 0;
		k.local_id = 0;
		k.gen = (uint64_t)(uintptr_t)e; /* no real pid has loop 0 */
	}
	return k;
}

/* Under p's mbox_lock: 1 iff a message on pair `key` is in flight to p,
 * so an undelayed one must wait behind it.  Planted bugs 246
 * (ORDER_PAIR) and 248 (ORDER_INLINE) never wait. */
static int
__fly_behind_locked(const struct xtc_proc *p, xtc_pid_t key)
{
	const struct __mbox_fly *n;
	if (XTC_DST_BUG(XTC_DST_BUG_ORDER_PAIR) ||
	    XTC_DST_BUG(XTC_DST_BUG_ORDER_INLINE))
		return 0;
	for (n = p->fly_head; n != NULL; n = n->next)
		if (xtc_pid_eq(n->key, key))
			return 1;
	return 0;
}

/*
 * Under p's mbox_lock: mark node `seq` ripe, then unlink and return, in
 * send order, its pair's ripe prefix (NULL if the pair's oldest node is
 * not yet due, or seq names no node).
 */
static struct __mbox_fly *
__fly_ripen_locked(struct xtc_proc *p, uint64_t seq)
{
	struct __mbox_fly **pp, *n, *out = NULL, **otail = &out;
	xtc_pid_t key;
	int taking = 1;

	for (n = p->fly_head; n != NULL && n->seq != seq; n = n->next)
		;
	if (n == NULL)
		return NULL;
	n->ripe = 1;
	key = n->key;
	p->fly_tail = NULL;
	for (pp = &p->fly_head; (n = *pp) != NULL;) {
		/* Planted bug 246 (ORDER_PAIR): only the due message itself,
		 * at its own due time, as through 2.7. */
		if (taking && (XTC_DST_BUG(XTC_DST_BUG_ORDER_PAIR) ?
		        n->seq == seq : xtc_pid_eq(n->key, key))) {
			if (!n->ripe)
				taking = 0; /* the pair's next is not due */
			else {
				*pp = n->next;
				n->next = NULL;
				*otail = n;
				otail = &n->next;
				continue;
			}
		}
		p->fly_tail = n;
		pp = &n->next;
	}
	return out;
}

/* Deliver a ripened prefix in order through the production path, which
 * gives back the room each held and drops it if p died meanwhile. */
static void
__fly_deliver(struct xtc_proc *p, struct __mbox_fly *n)
{
	struct __mbox_fly *next;
	for (; n != NULL; n = next) {
		next = n->next;
		(void)__mbox_deliver_locked(p, n->e, n->control, NULL, n->mon);
		__mon_put(n->mon);
		__os_free(n);
	}
}

/* The due event of one in-flight message (see above). */
static void
__mbox_deferred_run(void *arg)
{
	struct __mbox_deferred *d = arg;
	struct __mbox_fly *ready;
	struct xtc_proc *p = __resolve(d->pid, NULL);
	if (p != NULL) {
		(void)__proc_mtx_lock(&p->mbox_lock);
		ready = __fly_ripen_locked(p, d->seq);
		(void)__proc_mtx_unlock(&p->mbox_lock);
		__fly_deliver(p, ready);
		__proc_release(p);
	}
	__os_free(d);
}

/* A due event its loop drops unrun (the loop finalized with the message
 * in flight: a run stopped by its step budget, an executor shut down).
 * The message itself is the receiver's, freed with it (__proc_free). */
static void
__mbox_deferred_drop(void *arg)
{
	__os_free(arg);
}

/* __proc_free: free what is still in flight to p (no lock: last ref). */
static void
__fly_free_all(struct xtc_proc *p)
{
	struct __mbox_fly *n, *next;
	for (n = p->fly_head; n != NULL; n = next) {
		next = n->next;
		__env_free(n->e);
		__mon_put(n->mon);
		__os_free(n);
	}
	p->fly_head = p->fly_tail = NULL;
}

/*
 * Put e in flight to p: for lat ns of virtual time (lat > 0), or, with
 * lat == 0, only behind a message of the same pair already in flight
 * (XTC_E_NOSYS if there is none: deliver inline).  The mailbox admits it
 * now, under its lock, as an inline delivery would: a refused send
 * returns XTC_E_AGAIN (e is still the caller's), an admitted one takes a
 * slot in mbox_inflight that its delivery gives back.  A control message
 * bypasses the cap and is not counted.  XTC_E_NOMEM: nothing was done,
 * deliver inline.
 */
static int
__mbox_defer(struct xtc_proc *p, struct envelope *e, int control,
    struct mon_entry *mon, int64_t lat)
{
	struct __mbox_deferred *d = NULL;
	struct __mbox_fly *n = NULL, *ready;
	int64_t now = 0;
	uint64_t seq = 0;
	int refused = 0, behind;

	/* Not delayed: only a pending message of the pair holds it back.
	 * Looked at first so an undelayed send allocates nothing. */
	if (lat <= 0) {
		(void)__proc_mtx_lock(&p->mbox_lock);
		behind = __fly_behind_locked(p, __fly_key(e));
		(void)__proc_mtx_unlock(&p->mbox_lock);
		if (!behind)
			return XTC_E_NOSYS;
	}
	if (__os_malloc(sizeof *n, (void **)&n) != XTC_OK)
		return XTC_E_NOMEM;
	if (lat > 0 && __os_malloc(sizeof *d, (void **)&d) != XTC_OK) {
		__os_free(n);
		return XTC_E_NOMEM;
	}
	n->next = NULL;
	n->key = __fly_key(e);
	n->ripe = lat <= 0;
	n->control = control;
	n->e = e;
	n->mon = mon;
	(void)__proc_mtx_lock(&p->mbox_lock);
	/* Re-checked under the lock that links n: a ripe node with nothing
	 * of its pair ahead of it would have no event to deliver it. */
	if (lat <= 0 && !__fly_behind_locked(p, n->key)) {
		(void)__proc_mtx_unlock(&p->mbox_lock);
		__os_free(n);
		return XTC_E_NOSYS;
	}
#if !XTC_DST_BUG(XTC_DST_BUG_SIM_DROP_LATE)
	if (!control) {
		refused = __mbox_refuses_locked(p, 0);
		if (refused)
			p->mbox_drop_total++;
		else
			p->mbox_inflight++;
	}
#endif
	if (!refused) {
		/* The watcher entry must outlive the sender's hold on it: the
		 * delivery marks it later. */
		if (mon != NULL)
			(void)xtc_atomic_fetch_add_i32(&mon->refs, 1,
			    xtc_mo_relaxed);
		n->seq = seq = ++p->fly_seq;
		if (p->fly_tail == NULL)
			p->fly_head = n;
		else
			p->fly_tail->next = n;
		p->fly_tail = n;
	}
	(void)__proc_mtx_unlock(&p->mbox_lock);
	if (refused) {
		__os_free(d);
		__os_free(n);
		return XTC_E_AGAIN;
	}
	/* n is the receiver's once unlocked: named by seq from here on. */
	if (d == NULL)
		return XTC_OK;
	(void)__os_clock_mono(&now);
	d->pid = p->pid;
	d->seq = seq;
	if (__xtc_io_sim_defer_cb(p->loop->io, now + lat, __mbox_deferred_run,
	        __mbox_deferred_drop, d) == XTC_OK)
		return XTC_OK;
	/* No event: the message is due now. */
	__os_free(d);
	(void)__proc_mtx_lock(&p->mbox_lock);
	ready = __fly_ripen_locked(p, seq);
	(void)__proc_mtx_unlock(&p->mbox_lock);
	__fly_deliver(p, ready);
	return XTC_OK;
}

static int
__mbox_deliver(struct xtc_proc *p, struct envelope *e, int control,
    int *queued, struct mon_entry *mon)
{
	/*
	 * DST cross-loop network model (sim only; a single relaxed load
	 * gates it out of production).  Loops are identified by executor
	 * slot + 1 (0 == standalone; see xtc_sim.h).  A partition cut DROPS a
	 * user message via the sender's existing soft-full path (XTC_E_AGAIN);
	 * a net-latency window DEFERS the delivery to now + a seeded latency so
	 * delivery ORDER is part of the replayable schedule.  Off by default.
	 *
	 * A control message (a DOWN, a link EXIT, a reply) crosses the cut:
	 * in a real process it is never dropped (__mbox_refuses_locked), and
	 * no sender retries it, so cutting it would leave a watcher waiting
	 * forever for a death no production build can lose.
	 */
	if (__xtc_sim_active()) {
		xtc_loop_t *src = __xtc_current_loop;
		xtc_loop_t *dst = p->loop;
		int src_id = (src == NULL) ? -1
		    : (src->exec_id < 0 ? 0 : src->exec_id + 1);
		int dst_id = (dst == NULL) ? -1
		    : (dst->exec_id < 0 ? 0 : dst->exec_id + 1);
		int cross = (src != NULL && dst != NULL && src != dst);

		if (cross &&
		    (!control || XTC_DST_BUG(XTC_DST_BUG_PART_SYSDROP)) &&
		    __xtc_sim_partition_blocked(src_id, dst_id)) {
			/* Partitioned: drop like a soft-full mailbox.  The
			 * sender already handles XTC_E_AGAIN, so a partitioned
			 * peer never deadlocks the sim. */
			(void) __proc_mtx_lock(&p->mbox_lock);
			p->mbox_drop_total++;
			(void) __proc_mtx_unlock(&p->mbox_lock);
			*queued = 0;
			__env_reject(e);
			return XTC_E_AGAIN;
		}
		if (dst != NULL && dst->io != NULL) {
			/* One draw per cross-loop message, as through 2.7; an
			 * undelayed send waits only behind its own pair. */
			int64_t lat = cross ? __xtc_sim_net_latency() : 0;
			int drc = __mbox_defer(p, e, control, mon, lat);
			if (drc == XTC_OK) {
				*queued = 1; /* in flight: ours */
				return XTC_OK;
			}
			if (drc == XTC_E_AGAIN) {
				*queued = 0;
				__env_reject(e);
				return XTC_E_AGAIN;
			}
			/* Nothing of the pair in flight and no latency, or
			 * an allocation failed: deliver inline. */
		}
	}
	return __mbox_deliver_locked(p, e, control, queued, mon);
}

/* ---------- spawn entry trampoline ---------- */

/* Forward decls. */
static void __notify_links_and_monitors(struct xtc_proc *p);
static void __run_proc_at_exit(struct xtc_proc *p);
static void __recov_release_all(struct xtc_proc *p);
static void __recov_run_pre(struct xtc_proc *p);

/*
 * 1 while p holds an XTC_RECOV_PRE record: other threads are using its
 * frames, so a fault must not be contained (a siglongjmp would unwind
 * the frames under them before the record could wait for them).  Read
 * by the fault handler on the proc's own thread: plain reads of memory
 * only that thread writes.
 */
static int
__recov_has_pre(const struct xtc_proc *p)
{
	int i;

	for (i = 0; i < p->n_recov; i++)
		if (p->recov[i].kind == XTC_RECOV_PRE)
			return 1;
	return 0;
}
/* A2 mask helpers, defined below but needed by the park paths above them:
 * a cancellable park must release its SCHEDULER resources (fd
 * registration, timeout timer) before the kill unwinds it. */
static void __mask_drain(struct xtc_proc *p);
static inline void __mask_depth_inc(struct xtc_proc *p);
static inline int64_t __mask_deferred(const struct xtc_proc *p);

/*
 * The kill word that kill_pending and mask_deferred hold: bit 32 says a
 * kill is pending and the low 32 bits carry its reason.  One 64-bit
 * value, so xtc_exit_pid's first-wins CAS publishes the flag and the
 * reason together, and no int reason (0, -1, INT_MIN) encodes as the
 * "none pending" 0.
 */
static inline int64_t
__kill_word(int reason)
{
#if XTC_DST_BUG(XTC_DST_BUG_EXITNEG)
	return (int64_t)(int32_t)((uint32_t)reason + 1u); /* 2.1: reason+1 */
#else
	return (int64_t)((UINT64_C(1) << 32) | (uint32_t)reason);
#endif
}

static inline int
__kill_word_reason(int64_t kw)
{
#if XTC_DST_BUG(XTC_DST_BUG_EXITNEG)
	return (int)((uint32_t)kw - 1u);
#else
	return (int)(uint32_t)kw;
#endif
}

static intptr_t
__proc_entry(void *arg)
{
	struct xtc_proc *p = arg;
	int reason;
	__current_proc = p;

	/*
	 * Bind the proc to its task/coro HERE, not in xtc_proc_spawn.  On a
	 * cross-loop spawn the target loop may already be running, so this
	 * coroutine can begin executing the instant xtc_coro_spawn enqueues it --
	 * before the spawning thread runs its next statement.  If the
	 * spawner set p->task afterward, two bugs followed: (1) this proc's
	 * own self->task uses (xtc_proc_sleep, recv, wait_fd) would read an
	 * unset p->task, and (2) a short-lived proc could run to completion
	 * and be reaped/freed before the spawner's "p->task = t", a
	 * use-after-free.  Self-binding from the running coroutine closes
	 * both: we are the task, and p is live for as long as we run.
	 */
	/* Atomic: xtc_proc_info reads it from other threads. */
	xtc_atomic_store_ptr(&p->task, __xtc_current_task(), xtc_mo_relaxed);
	p->coro = __xtc_current_coro;
	xtc_atomic_store_ptr(&p->run_loop, __xtc_current_loop_get(),
	    xtc_mo_relaxed);
	xtc_atomic_store_ptr(&p->run_task, p->task, xtc_mo_relaxed);
	/*
	 * Publish the reverse link too, from the fiber, while it is
	 * unambiguously ours: a primitive that must not act on the wrong
	 * proc recovers this proc from the RUNNING fiber rather than from
	 * __current_proc (see coro->proc in coro_int.h).
	 */
	if (p->coro != NULL)
		p->coro->proc = p;
	XTC_PROBE_PROC_START(XTC_PROBE_PID_ID(p->pid), XTC_PROBE_PID_GEN(p->pid),
	    (uintptr_t)p->task);

	/* L1: apply the spawn-time scheduling class on THIS loop's thread
	 * (the class array is per-loop; the handle was created on this same
	 * loop by the consumer).  Recover the index and tag the task, so
	 * the run queue places it in the class from its first reschedule. */
	if (p->spawn_class != NULL && p->task != NULL &&
	    p->task->loop != NULL) {
		xtc_loop_t *l = p->task->loop;
		ptrdiff_t ci = p->spawn_class - &l->classes[0];
		if (ci >= 0 && ci < l->n_classes && l->classes[ci].in_use)
			p->task->sched_class = (int)ci;
	}

	/*
	 * Auto-arm a DEFAULT fault-recovery frame before running the body,
	 * so a contained fault ANYWHERE in the proc -- including in its very
	 * first statement, before the app calls xtc_proc_recovery_arm() --
	 * still unwinds this one proc and delivers a DOWN to its monitors,
	 * rather than escalating (and, as a carrier team observed, sometimes
	 * delivering no DOWN at all for an early fault).  The app's own
	 * xtc_proc_recovery_arm() simply re-arms this same frame with its
	 * custom cleanup; this default is the floor.  On a fault the handler
	 * siglongjmp's here with the (positive) signal number; we release
	 * the proc's tracked recovery resources and record the fault as the
	 * exit reason (the positive signal, consistent with an app that does
	 * xtc_exit_self(sig)), then fall through to the normal exit +
	 * monitor-notify path.  crit_depth still governs escalation: a fault
	 * inside a critical section is NOT caught here (recovery is gated on
	 * crit_depth == 0 in the handler), preserving PANIC semantics. */
	{
		int fsig = xtc_proc_recovery_arm();   /* POSIX sigsetjmp / Win CONTEXT */
		if (fsig != 0) {
			/* A contained fault fired the default frame.  Mask
			 * for good before the walk, as __run_proc_at_exit
			 * does: a record that parks is a kill point, and a
			 * kill delivered there unwound into the exit path,
			 * which walked the same records again (2.1.1: a
			 * scope freed twice, "double free detected"). */
			p->recovery_armed = 0;
#if !XTC_DST_BUG(XTC_DST_BUG_RECOV_REWALK)
			__mask_depth_inc(p);
#endif
			__recov_release_all(p);
			p->exit_reason = fsig;   /* positive signal / exception code */
			p->exit_kind = 2;        /* XTC_DOWN_KIND_SIGNAL */
			goto proc_exit;
		}
	}

	if (EXIT_SETJMP(p) == 0) {
		int64_t kw;
		p->exit_jb_set = 1;
		p->fn(p->arg);
		p->exit_reason = 0;        /* normal */
		p->exit_kind = 0;          /* XTC_DOWN_KIND_CLEAN */
		/* A kill that landed but was never delivered (its park site
		 * did not poll and the body then returned) is still this
		 * proc's exit reason: a supervisor must see the kill, not a
		 * clean exit. */
		kw = xtc_atomic_load_i64(&p->kill_pending, xtc_mo_acquire);
		if (kw == 0)
			kw = __mask_deferred(p);
		if (kw != 0) {
			p->exit_reason = __kill_word_reason(kw);
			p->exit_kind = 5; /* XTC_DOWN_KIND_KILLED */
		}
	} else {
		p->exit_reason = p->exit_req;
#if XTC_DST_BUG(XTC_DST_BUG_EXITNEG)
		/* 2.1 longjmp'd with reason+1: -1 sent 0, which arrives as 1,
		 * i.e. reason 0. */
		if (p->exit_reason == -1)
			p->exit_reason = 0;
#endif
		/* xtc_exit_self(0) is a clean exit; any nonzero code is an
		 * app EXIT status, kept in a field distinct from a signal so
		 * a monitor never confuses xtc_exit_self(1) with SIGHUP.  An
		 * unwind that delivers an xtc_exit_pid is KILLED, whatever
		 * the reason.  __xtc_exit_self_kind may override that
		 * inference. */
		if (p->exit_kind_override >= 0)
			p->exit_kind = p->exit_kind_override;
		else if (p->exit_killed && !XTC_DST_BUG(XTC_DST_BUG_KILLKIND))
			p->exit_kind = 5; /* XTC_DOWN_KIND_KILLED */
		else
			p->exit_kind = (p->exit_reason == 0) ? 0 : 1;
	}
	/* A contained fault resumed into the app's own recovery frame, and
	 * the frame was not re-armed since: the proc is leaving through its
	 * recovery path, however it leaves (xtc_exit_self with any code, a
	 * return, a kill), and that is a crash.  The DOWN carries one int,
	 * so the fault signal replaces the code the app passed. */
	if (p->fault_sig != 0 && !XTC_DST_BUG(XTC_DST_BUG_FAULTKIND)) {
		p->exit_reason = p->fault_sig;
		p->exit_kind = 2; /* XTC_DOWN_KIND_SIGNAL */
	}
	p->recovery_armed = 0;   /* past the body; no more auto-recovery */

proc_exit:

	xtc_atomic_store_i32(&p->alive, 0, xtc_mo_relaxed);
	/* Senders waiting for room learn the proc is gone (a send to it
	 * now fails), and no new one may wait. */
	__room_fire(p, 1);
	/* Run the proc's at-exit callbacks (release locks, reset memory,
	 * close fds) before anyone observes the exit.  __current_proc is
	 * still this proc, and we are past the fault handler's longjmp,
	 * so callbacks run as ordinary code.  Done before notifying
	 * monitors so a replacement spawned in reaction sees no resource
	 * (e.g. a lock) still held by the dead proc. */
	__run_proc_at_exit(p);
	/* No more parks: stop xtc_exit_pid waking this task (it is about to
	 * complete).  Under mbox_lock, which the killer holds for its read. */
	(void) __proc_mtx_lock(&p->mbox_lock);
	xtc_atomic_store_ptr(&p->run_task, NULL, xtc_mo_relaxed);
	(void) __proc_mtx_unlock(&p->mbox_lock);
	/* __notify_links_and_monitors frees p (releases the slot,
	 * destroys the mailbox lock, frees the struct), so snapshot the
	 * exit reason before the call -- reading p->exit_reason after it
	 * is a use-after-free. */
	reason = p->exit_reason;
	__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_EXIT, p->pid,
	    (uint64_t)(unsigned)reason);
	XTC_PROBE_PROC_EXIT(XTC_PROBE_PID_ID(p->pid), XTC_PROBE_PID_GEN(p->pid),
	    reason);
	__notify_links_and_monitors(p);

	__current_proc = NULL;
	return reason;
}

static int __proc_spawn_core(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
    const xtc_proc_opts_t *opts, xtc_pid_t *out_pid, int rel,
    uint64_t *out_ref);

/*
 * xtc_exec_destroy, for each of its loops before it finalizes the
 * first.  The pool work of the loop's parked fibers ends first, as in
 * xtc_loop_destroy: an fn still running may be deferring into a scope
 * of the proc that waits for it (xtc_scope_defer works on any thread),
 * and the pass frees that scope.
 */
static void
__proc_loop_unwait_early(xtc_loop_t *loop)
{
	__xtc_par_loop_fini(loop);
	__xtc_blocking_loop_fini(loop);
	__proc_loop_unwait(loop);
}

static __os_once_t __proc_hooks_once = XTC_OS_ONCE_INIT;
static void
__proc_hooks_install(void)
{
	__xtc_fiber_ctx_save = __xtc_proc_ctx_save;
	__xtc_fiber_ctx_restore = __xtc_proc_ctx_restore;
	__xtc_fiber_kill_check = __xtc_proc_kill_check;
	__xtc_fiber_kill_poll = __xtc_proc_kill_poll;
	__xtc_loop_fini_hook = __xtc_proc_loop_unregister;
	__xtc_loop_unwait_hook = __proc_loop_unwait_early;
}

/*
 * PUBLIC: int xtc_proc_spawn __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *));
 */
int
xtc_proc_spawn(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
               const xtc_proc_opts_t *opts, xtc_pid_t *out_pid)
{
	return __proc_spawn_core(loop, fn, arg, opts, out_pid, 0, NULL);
}

/*
 * Push a watcher-side monitor entry onto self->monitors (owner only).
 * Entries whose target has exited (refs == 1: only this list holds them)
 * are swept out first once the list has doubled since the last sweep, so
 * the list stays within twice the live monitors plus a constant and each
 * push costs amortized O(1).  A supervisor that monitors every restart
 * used to keep 64 bytes per child ever monitored until it exited.
 */
static void
__mon_watch_push(struct xtc_proc *self, struct mon_entry *w)
{
	struct mon_entry **pp, *e;

	if (self->mon_n >= self->mon_sweep_at) {
		for (pp = &self->monitors; (e = *pp) != NULL; ) {
			if (xtc_atomic_load_i32(&e->refs, xtc_mo_acquire) ==
			    1) {
				*pp = e->next;
				__mon_free(e);
				self->mon_n--;
			} else {
				pp = &e->next;
			}
		}
		self->mon_sweep_at = self->mon_n < 32 ? 64 : 2 * self->mon_n;
	}
	w->next = self->monitors;
	self->monitors = w;
	self->mon_n++;
}

/* Copy src into dst[n] one relaxed byte store at a time, NUL-padded, so
 * a concurrent __str_snap reader never races a plain store. */
static void
__str_publish(char *dst, size_t n, const char *src)
{
	size_t i = 0;
	if (src != NULL)
		for (; i + 1 < n && src[i] != '\0'; i++)
			xtc_atomic_store_u8((uint8_t *)&dst[i], (uint8_t)src[i],
			    xtc_mo_relaxed);
	for (; i < n; i++)
		xtc_atomic_store_u8((uint8_t *)&dst[i], 0, xtc_mo_relaxed);
}

/* Copy a string another thread may be rewriting (__str_publish); the
 * result is always NUL-terminated within n. */
static void
__str_snap(char *dst, const char *src, size_t n)
{
	size_t i;
	for (i = 0; i + 1 < n; i++)
		dst[i] = (char)xtc_atomic_load_u8((const uint8_t *)&src[i],
		    xtc_mo_relaxed);
	dst[n - 1] = '\0';
}

/*
 * Shared spawn core.  `rel` selects the parent<->child relationship
 * established ATOMICALLY, before the child is enqueued and can run:
 *   0 -- none (plain spawn)
 *   1 -- link (bidirectional fate, like Erlang spawn_link)
 *   2 -- monitor (unidirectional DOWN to the caller, like spawn_monitor)
 *   3 -- monitor, and the child acknowledges its start to the caller
 *        (__xtc_proc_start_ack) with the monitor's reference
 * For rel != 0 the caller MUST be a process (__current_proc != NULL);
 * the relationship is installed on both the child's and the parent's
 * lists while we still hold the child `p` and its slot, so there is no
 * window in which the child exists but is not yet linked/monitored --
 * closing the race that a spawn-then-link idiom leaves open.
 * out_ref (rel >= 2) receives the monitor reference.
 */
static int
__proc_spawn_core(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
               const xtc_proc_opts_t *opts, xtc_pid_t *out_pid,
               int rel, uint64_t *out_ref)
{
	struct xtc_proc *p;
	struct xtc_proc_table *tbl;
	xtc_task_t *t;
	xtc_pid_t spawned_pid;
	struct xtc_proc *self = (rel != 0) ? __current_proc : NULL;
	struct link *ln = NULL;
	int rc;
	int pinned;
	xtc_proc_opts_t o;

	if (XTC_UNLIKELY(loop == NULL || fn == NULL)) return XTC_E_INVAL;
	/* link/monitor require a calling process to be the other end. */
	if (rel != 0 && self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE,
		    rel == 1 ? "xtc_proc_spawn_link" : "xtc_proc_spawn_monitor",
		    "PROC");
	/* Read the caller's opts only up to its .size: unset fields default. */
	memset(&o, 0, sizeof o);
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, NULL, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	if (o.stack_size != 0 &&
	    (rc = __xtc_stack_size_norm(o.stack_size, &o.stack_size)) != XTC_OK)
		return rc;

	/* Install the fiber-context preservation hooks (so a yield/await
	 * inside a proc keeps __current_proc pointing at this proc on
	 * resume) exactly once.  Done here because the proc layer has no
	 * other mandatory entry point; once, so a spawn never rewrites a
	 * global every running fiber reads. */
	(void)__os_call_once(&__proc_hooks_once, __proc_hooks_install);

	if (XTC_UNLIKELY((rc = __table_get(loop, &tbl)) != XTC_OK)) return rc;

	if (XTC_UNLIKELY((rc = __os_calloc(1, sizeof *p, (void **)&p)) != XTC_OK))
		return rc;
	__mbox_lock_init(&p->mbox_lock);
	p->loop = loop;
	p->fn = fn;
	p->arg = arg;
	/* NOT left at calloc's 0: 0 is XTC_DOWN_KIND_CLEAN, so a zero here
	 * would silently turn every xtc_exit_self(code) into a clean exit. */
	p->exit_kind_override = -1;
	xtc_atomic_store_i32(&p->alive, 1, xtc_mo_relaxed);
	p->spawn_class = o.sched_class;
	p->stack_size = o.stack_size != 0 ? o.stack_size : xtc_runtime_get_stack_size();
	/* p is not in a table yet, so no reader can see it: a plain copy
	 * (the table lock that publishes it orders the bytes). */
	if (o.name != NULL)
		(void)xtc_strlcpy(p->name, o.name, sizeof p->name);
	xtc_atomic_store_i32(&p->refs, 1, xtc_mo_relaxed); /* owner ref */
	p->mbox_cap = o.mailbox_cap > 0 ? o.mailbox_cap : 4096;
	/* Watermark level: a percent of cap (rounded down), clamped so a
	 * positive percent yields at least 1.  0 percent disables it. */
	if (o.mailbox_watermark_pct > 0 && o.mailbox_watermark_pct <= 100) {
		p->mbox_wm_lvl = (p->mbox_cap * (size_t)
		    o.mailbox_watermark_pct) / 100;
		if (p->mbox_wm_lvl == 0) p->mbox_wm_lvl = 1;
		p->mbox_wm_fn = o.mailbox_watermark_fn;
		p->mbox_wm_user = o.mailbox_watermark_user;
	}

	if ((rc = __table_alloc_slot(tbl, p)) != XTC_OK) {
		(void)pthread_mutex_destroy(&p->mbox_lock);
		__os_free(p);
		return rc;
	}
	/* Capture the pid before the spawn: once xtc_coro_spawn enqueues the
	 * task, p may be reaped on another thread, so reading p->pid for
	 * out_pid afterward would be a use-after-free. */
	spawned_pid = p->pid;

	/*
	 * ATOMIC link/monitor: establish the parent<->child relationship
	 * NOW, before xtc_coro_spawn makes the child runnable.  We hold p and
	 * its slot, and self is the calling process; adding to both lists
	 * here means that even if the child runs and exits the instant it
	 * is enqueued, its __notify_links_and_monitors already sees the
	 * link/monitor and delivers the EXIT/DOWN -- no XTC_DOWN_NOPROC
	 * race, unlike spawn-then-link.
	 *
	 * All-or-nothing on the entry allocs: if either side's entry cannot
	 * be allocated the SPAWN fails with XTC_E_NOMEM and nothing ran.
	 * Before 1.50 this was "best-effort": a NULL alloc left a missing or
	 * one-sided relationship and still returned XTC_OK -- so
	 * xtc_proc_spawn_link could hand back an unlinked child whose death
	 * never reached the parent, the unsupervised child the call exists
	 * to rule out (found by the OOM-injection sweep; xtc_link itself
	 * already returned NOMEM for the same failure).
	 */
	if (rel == 1) {   /* link: symmetric on both link lists */
		ln = __link_alloc(self->pid, spawned_pid);
		if (ln == NULL) {
			rc = XTC_E_NOMEM;
			goto undo_slot;
		}
		/* Under the table lock: a peer's unlink drops from it.  Like
		 * xtc_link, it fails only past the caller's own exit. */
		if (!__peer_push_link(self->pid, &ln->end[0])) {
			__link_put(&ln->end[0]);
			__link_put(&ln->end[1]);
			rc = XTC_E_STATE;
			goto undo_slot;
		}
		/* p is still ours alone. */
		ln->end[1].next = NULL;
		p->links = &ln->end[1];
		p->link_n = 1;
	} else if (rel >= 2) { /* monitor: DOWN flows child -> parent */
		uint64_t ref;
		struct mon_entry *mw = __mon_alloc();  /* on watcher (parent) */
		struct mon_entry *mt = __mon_alloc();  /* on target (child) */
		if (mw == NULL || mt == NULL) {
			if (mw != NULL) __mon_free(mw);
			if (mt != NULL) __mon_free(mt);
			rc = XTC_E_NOMEM;
			goto undo_slot;
		}
		ref = xtc_atomic_fetch_add_u64(&__mon_ref_seq, 1,
		          xtc_mo_relaxed) +
		    1;
		mw->ref = ref;
		mw->target = spawned_pid;
		mw->watcher = self->pid;
		mw->peer = NULL;
		mw->down_queued = mw->cancelled = 0;
		xtc_atomic_store_i32(&mw->refs, 2, xtc_mo_relaxed);
		__mon_watch_push(self, mw);
		mt->ref = ref;
		mt->target = spawned_pid;
		mt->watcher = self->pid;
		mt->peer = mw;
		mt->next = p->monitored_by;
		p->monitored_by = mt;
		if (out_ref) *out_ref = ref;
		if (rel == 3) {
			p->ack_to = self->pid;
			p->ack_ref = ref;
		}
	}

	/* Spawn the underlying coroutine.  Once xtc_coro_spawn enqueues the
	 * task it may run immediately on another loop's thread, so we must
	 * NOT touch p afterward: the proc binds itself to its task/coro in
	 * __proc_entry (see there).  Touching p here would race a reap.
	 *
	 * pinned = !migratable: a migratable proc's coro goes on the
	 * stealable deque so an idle loop can rebalance it (Phase 1 wires
	 * the mechanism; the migration-safety guarantees are proven by the
	 * cross-loop-steal DST test).  Default (opts == NULL or
	 * migratable == 0) stays pinned -- byte-identical to prior
	 * behavior. */
	pinned = o.migratable ? 0 : 1;
	rc = __xtc_async_ex(loop, __proc_entry, p, pinned, o.stack_size, &t);
	if (rc != XTC_OK) {
		/* Undo the parent-side link/monitor we added above (removed
		 * by the child pid, which never got to run), then the
		 * child-side entries on p.  Before 1.50 the comment here said
		 * "the child-side entries die with p", but __os_free(p) does
		 * not free p's lists: each failed spawn leaked one entry. */
		if (rel == 1) {
			if (__peer_take_link(self->pid, spawned_pid, ln) !=
			    NULL)
				__link_put(&ln->end[0]);
			p->links = NULL;
			__link_put(&ln->end[1]);
		} else if (rel >= 2) {
			struct mon_entry **pp = &self->monitors;
			while (*pp != NULL) {
				if (xtc_pid_eq((*pp)->target, spawned_pid)) {
					struct mon_entry *e = *pp;
					*pp = e->next; __mon_free(e);
					self->mon_n--;
					break;
				}
				pp = &(*pp)->next;
			}
		}
		while (p->monitored_by != NULL) {
			struct mon_entry *e = p->monitored_by;
			p->monitored_by = e->next;
			__mon_free(e);
		}
		goto undo_slot;
	}
	(void)t;   /* p->task / p->coro are set by __proc_entry, not here */

	__xtc_tail_emit_str(XTC_TAIL_SCHED, XTC_TAIL_SPAWN, spawned_pid, 0,
	    o.name);
	XTC_PROBE_PROC_SPAWN(XTC_PROBE_PID_ID(spawned_pid),
	    XTC_PROBE_PID_GEN(spawned_pid),
	    __current_proc != NULL ? XTC_PROBE_PID_ID(__current_proc->pid) : 0,
	    __current_proc != NULL ? XTC_PROBE_PID_GEN(__current_proc->pid) : 0);
	if (out_pid) *out_pid = spawned_pid;
	return XTC_OK;

undo_slot:
	/* p was never made runnable: release its slot and free it. */
	__table_release(tbl, spawned_pid.local_id);
	(void)pthread_mutex_destroy(&p->mbox_lock);
	__os_free(p);
	return rc;
}

/* PUBLIC: int xtc_proc_spawn_link __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *)); */
int
xtc_proc_spawn_link(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
                    const xtc_proc_opts_t *opts, xtc_pid_t *out_pid)
{
	return __proc_spawn_core(loop, fn, arg, opts, out_pid, 1, NULL);
}

/* PUBLIC: int xtc_proc_spawn_monitor __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *, uint64_t *)); */
int
xtc_proc_spawn_monitor(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
                       const xtc_proc_opts_t *opts, xtc_pid_t *out_pid,
                       uint64_t *out_ref)
{
	return __proc_spawn_core(loop, fn, arg, opts, out_pid, 2, out_ref);
}

/*
 * xtc_proc_spawn_monitor whose child acknowledges its start: the child's
 * __xtc_proc_start_ack sends the caller {'K', *out_ref} (a sys message,
 * past any mailbox cap), and a child that dies first sends only its
 * DOWN.  The caller must be a process.
 *
 * PUBLIC: int __xtc_proc_spawn_monitor_ack __P((xtc_loop_t *, xtc_proc_fn, void *, const xtc_proc_opts_t *, xtc_pid_t *, uint64_t *));
 */
int
__xtc_proc_spawn_monitor_ack(xtc_loop_t *loop, xtc_proc_fn fn, void *arg,
    const xtc_proc_opts_t *opts, xtc_pid_t *out_pid, uint64_t *out_ref)
{
	return __proc_spawn_core(loop, fn, arg, opts, out_pid, 3, out_ref);
}

/* PUBLIC: xtc_pid_t xtc_self __P((void)); */
XTC_HOT
xtc_pid_t
xtc_self(void)
{
	return __current_proc != NULL ? __current_proc->pid : XTC_PID_NONE;
}

/*
 * xtc_proc_loop --
 *	The loop the calling fiber is running on: the running carrier, which
 *	for a migratable proc can change at a yield, else the task's own.
 *	NULL off a fiber.
 */
/* PUBLIC: xtc_loop_t *xtc_proc_loop __P((void)); */
xtc_loop_t *
xtc_proc_loop(void)
{
	xtc_task_t *t = __xtc_current_task();
	xtc_loop_t *l;

	if (t == NULL)
		return NULL;
	l = __xtc_current_loop_get();
	return l != NULL ? l : t->loop;
}

/*
 * Foreign-thread identities (xtc_thread_register).  A plain thread that
 * registers gets a pseudo-pid {XTC_LOOP_FOREIGN, n, 1}: n counts up from
 * 1 and is never reused, and no proc table holds loop id
 * XTC_LOOP_FOREIGN, so the pid resolves to nothing (a send to it is
 * XTC_E_INVAL, like any dead pid).  It is the sender identity of that
 * thread's xtc_send, xtc_trace and xtc_tail events; xtc_self() stays
 * XTC_PID_NONE off a proc, as every caller of it expects.
 */
static uint32_t __foreign_ids;
static XTC_THREAD_LOCAL xtc_pid_t __foreign_self;

/* The identity a send from this context carries: the proc's pid, a
 * registered thread's pseudo-pid, or XTC_PID_NONE.  tail.c's xtc_tail_app
 * uses it too. */
XTC_HOT
xtc_pid_t
__xtc_sender_pid(void)
{
	if (__current_proc != NULL)
		return __current_proc->pid;
	return __foreign_self;
}

/* PUBLIC: int xtc_thread_register __P((const char *, xtc_pid_t *)); */
int
xtc_thread_register(const char *name, xtc_pid_t *out_pid)
{
	uint32_t n;
	xtc_pid_t pid;

	if (__current_proc != NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_thread_register",
		    "THREAD");
	if (!xtc_pid_is_none(__foreign_self)) {
		if (out_pid != NULL)
			*out_pid = __foreign_self;
		return XTC_OK; /* already registered: same identity */
	}
	n = xtc_atomic_fetch_add_u32(&__foreign_ids, 1, xtc_mo_relaxed) + 1u;
	if (n == 0)
		return XTC_E_RESOURCE; /* 2^32 registrations: wrapped */
	pid.loop_id = XTC_LOOP_FOREIGN;
	pid.local_id = n;
	pid.gen = 1;
	__foreign_self = pid;
	__xtc_tail_thread_name(pid, name);
	__xtc_tail_emit_str(XTC_TAIL_SCHED, XTC_TAIL_SPAWN, pid, 0, name);
	if (out_pid != NULL)
		*out_pid = pid;
	return XTC_OK;
}

/*
 * xtc_atomic_pid_t: a seqlock over the two 64-bit words of a pid.  A
 * writer claims the sequence (even -> odd) with a CAS, so concurrent
 * stores serialize instead of interleaving words; readers retry while it
 * is odd or changed under them.  The writer runs inside the preemption
 * bracket: a fiber preempted between claim and release would leave a
 * reader (or the next writer) on the same thread spinning forever.
 * The publishing store and the first load are seq_cst, so a store
 * followed by a load of another seq_cst flag pairs Dekker-style with the
 * mirror image on another thread (xtc_app's draining handshake).
 */
/* PUBLIC: xtc_pid_t xtc_atomic_pid_load __P((const xtc_atomic_pid_t *)); */
xtc_pid_t
xtc_atomic_pid_load(const xtc_atomic_pid_t *a)
{
	uint64_t *seq = (uint64_t *)(uintptr_t)&a->seq_;
	uint64_t *w = (uint64_t *)(uintptr_t)a->w_;
	uint64_t s1, s2, w0, w1;
	xtc_pid_t p;

	for (;;) {
		s1 = xtc_atomic_load_u64(seq, xtc_mo_seq_cst);
		if (s1 & 1u) {
			__os_pause();
			continue;
		}
		w0 = xtc_atomic_load_u64(&w[0], xtc_mo_relaxed);
		w1 = xtc_atomic_load_u64(&w[1], xtc_mo_relaxed);
		xtc_atomic_thread_fence(xtc_mo_acquire);
		s2 = xtc_atomic_load_u64(seq, xtc_mo_relaxed);
		if (s1 == s2)
			break;
	}
	p.loop_id = (uint32_t)w0;
	p.local_id = (uint32_t)(w0 >> 32);
	p.gen = w1;
	return p;
}

/* PUBLIC: void xtc_atomic_pid_store __P((xtc_atomic_pid_t *, xtc_pid_t)); */
void
xtc_atomic_pid_store(xtc_atomic_pid_t *a, xtc_pid_t p)
{
	uint64_t *seq = (uint64_t *)&a->seq_;
	uint64_t *w = (uint64_t *)a->w_;
	uint64_t s;

	__xtc_unsafe_enter();
	s = xtc_atomic_load_u64(seq, xtc_mo_relaxed);
	for (;;) {
		if ((s & 1u) == 0 &&
		    xtc_atomic_cas_weak_u64(seq, &s, s + 1, xtc_mo_acquire,
		        xtc_mo_relaxed))
			break;
		__os_pause();
		s = xtc_atomic_load_u64(seq, xtc_mo_relaxed);
	}
	xtc_atomic_thread_fence(xtc_mo_release);
	xtc_atomic_store_u64(&w[0],
	    (uint64_t)p.loop_id | (uint64_t)p.local_id << 32, xtc_mo_relaxed);
	xtc_atomic_store_u64(&w[1], p.gen, xtc_mo_relaxed);
	xtc_atomic_store_u64(seq, s + 2, xtc_mo_seq_cst);
	__xtc_unsafe_leave();
}

/* PUBLIC: int   xtc_proc_set_userdata __P((void *)); */
/* PUBLIC: void *xtc_proc_userdata __P((void)); */
/*
 * Consumer-owned opaque per-proc pointer, on the CALLING proc.  Set
 * once, read from any context on that proc; it rides with the proc
 * across work-stealing migration (it lives on the proc struct, like the
 * mailbox and __current_proc), so a migrated proc reading it always
 * sees its own value regardless of which loop it resumed on.  O(1),
 * allocation-free, lock-free (a plain field write/read on the calling
 * proc, which by definition is running on this thread).  The runtime
 * never dereferences or frees the pointer -- same contract as
 * xtc_proc_at_exit's arg.
 */
int
xtc_proc_set_userdata(void *ud)
{
	if (__current_proc == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE,
		    "xtc_proc_set_userdata", "PROC");
	__current_proc->userdata = ud;
	return XTC_OK;
}

void *
xtc_proc_userdata(void)
{
	return __current_proc != NULL ? __current_proc->userdata : NULL;
}

/* PUBLIC: int   xtc_proc_set_label __P((const char *)); */
int
xtc_proc_set_label(const char *label)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_set_label",
		    "PROC");
	__str_publish(p->label, sizeof p->label, label);
	__xtc_tail_emit_str(XTC_TAIL_SCHED, XTC_TAIL_LABEL, p->pid, 0,
	    p->label);
	return XTC_OK;
}

/* PUBLIC: int   xtc_proc_set_class __P((xtc_exec_class_t)); */
/*
 * L1 proportional-share scheduler: place the CALLING proc's task in the
 * scheduling class `cls`.  Recovers the class index as (cls -
 * loop->classes) and stores it on the task, which the run queue reads
 * in __queue_pop / __xtc_loop_enqueue.  The handle must belong to the
 * calling proc's loop (classes are per-loop); a foreign handle is
 * rejected.  A NULL handle resets the proc to the default (implicit)
 * class.  INSPIRED BY Glommio's task-queue placement.
 */
int
xtc_proc_set_class(xtc_exec_class_t cls)
{
	struct xtc_proc *p = __current_proc;
	xtc_loop_t *loop;
	ptrdiff_t idx;

	if (p == NULL || p->task == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_set_class",
		    "PROC");
	loop = p->task->loop;
	if (cls == NULL) {
		p->task->sched_class = -1;
		return XTC_OK;
	}
	if (loop == NULL)
		return XTC_E_INVAL;
	idx = cls - &loop->classes[0];
	if (idx < 0 || idx >= loop->n_classes || !loop->classes[idx].in_use)
		return XTC_E_INVAL;   /* handle not on this proc's loop */
	p->task->sched_class = (int)idx;
	return XTC_OK;
}

/*
 * Save / restore the current-proc TLS across a yield performed by a
 * lower-level primitive (e.g. xtc_amutex parking the fiber).  When a
 * proc yields, the scheduler may run other procs that overwrite
 * __current_proc; on resume the primitive restores it so the proc
 * still sees itself.  Opaque void* so the sync layer need not know
 * the proc struct.
 *
 * PUBLIC: void *__xtc_proc_ctx_save __P((void));
 * PUBLIC: void  __xtc_proc_ctx_restore __P((void *));
 */
XTC_HOT
void *
__xtc_proc_ctx_save(void)
{
	struct xtc_coro *c = __xtc_current_coro_get();
	struct xtc_proc *rp = c != NULL ? (struct xtc_proc *)c->proc : NULL;
	xtc_task_t *t = c != NULL ? c->self : NULL;
	xtc_loop_t *l;
	/*
	 * Record, on the RUNNING fiber's proc, whether this yield is a PARK
	 * and where it is parked: the resume hook must not unwind a woken
	 * park (its waiter may still be linked on a shared queue, or an SQE
	 * may point at its frame), and xtc_exit_pid needs the task + loop to
	 * wake it.  Called on every yield, owner fiber only.
	 */
	if (rp != NULL && t != NULL && rp->task == t &&
	    xtc_atomic_load_i32(&rp->alive, xtc_mo_relaxed)) {
		rp->yield_park = t->park_requested ||
		    xtc_atomic_load_ptr(&t->park_timer, xtc_mo_relaxed) !=
		        NULL ||
		    xtc_atomic_load_i64(&t->park_fd, xtc_mo_relaxed) !=
		        __PARK_TOK_NONE ||
		    c->_parked_on != NULL;
		l = __xtc_current_loop_get();
		if (l != NULL &&
		    xtc_atomic_load_ptr(&rp->run_loop, xtc_mo_relaxed) != l)
			xtc_atomic_store_ptr(&rp->run_loop, l, xtc_mo_relaxed);
	}
	return __current_proc;
}

XTC_HOT
void
__xtc_proc_ctx_restore(void *ctx)
{
	__current_proc = (struct xtc_proc *)ctx;
}

/*
 * Post-resume kill check (installed as __xtc_fiber_kill_check).  Called
 * from xtc_yield's resume point: if the current proc had a kill/cancel
 * requested while it was away from a cooperative point -- notably a
 * pure CPU loop that was involuntarily preempted, whose trampoline
 * yield resumes here -- honor it now by unwinding via xtc_exit_self.
 * This is what lets xtc_launch's deadline cancel a runaway fn: the
 * preemption slice yields, the launcher's xtc_exit_pid set kill_pending,
 * and on the fiber's next resume (which the slice guarantees) this
 * fires.  No-op when nothing is pending or off a proc.  Never called
 * inside a critical section (xtc_yield is not; and a kill inside one is
 * already deferred by the recovery gate).
 */
/*
 * Owner-only accessors for the A2 mask counters.  The fields are atomic
 * only so a supervisor on another thread can SAMPLE them (see
 * __fill_proc_info); every write here is on the proc's own fiber, so
 * relaxed ordering is right and no read-modify-write atomicity is
 * needed.  These keep the mask sites reading like the plain counter
 * bumps they are.
 */
static inline unsigned
__mask_depth(const struct xtc_proc *p)
{
	return xtc_atomic_load_u32(&p->mask_depth, xtc_mo_relaxed);
}

static inline void
__mask_depth_inc(struct xtc_proc *p)
{
	xtc_atomic_store_u32(&p->mask_depth, __mask_depth(p) + 1u,
	    xtc_mo_relaxed);
}

/* Saturating at 0: mirrors the `if (mask_depth > 0) mask_depth--` guard
 * every call site used, so an unbalanced drop cannot wrap to UINT_MAX
 * and mask cancellation forever. */
static inline void
__mask_depth_dec(struct xtc_proc *p)
{
	unsigned d = __mask_depth(p);
	if (d > 0)
		xtc_atomic_store_u32(&p->mask_depth, d - 1u, xtc_mo_relaxed);
}

static inline void
__mask_depth_set(struct xtc_proc *p, unsigned v)
{
	xtc_atomic_store_u32(&p->mask_depth, v, xtc_mo_relaxed);
}

static inline int64_t
__mask_deferred(const struct xtc_proc *p)
{
	return xtc_atomic_load_i64(&p->mask_deferred, xtc_mo_relaxed);
}

static inline void
__mask_deferred_set(struct xtc_proc *p, int64_t kw)
{
	xtc_atomic_store_i64(&p->mask_deferred, kw, xtc_mo_relaxed);
}

/*
 * Deliver a pending asynchronous kill to `self` at a yield/recv point,
 * respecting the A2 cancellation mask.  If kill_pending is set:
 *   - mask_depth == 0: unwind now via xtc_exit_self (does not return).
 *   - mask_depth  > 0: DEFER -- latch the reason into mask_deferred and
 *     return, so a resource acquired in a masked region can still
 *     register its release.  The latched kill fires when the mask drops
 *     to 0 (xtc_uncancelable / xtc_cancel_poll drain it).
 * Owner-only: called on self's own fiber.
 */
XTC_HOT
static void
__xtc_proc_kill_deliver(struct xtc_proc *self)
{
	int64_t kw;
	if (self == NULL)
		return;
	kw = xtc_atomic_load_i64(&self->kill_pending, xtc_mo_acquire);
	if (kw == 0)
		return;
	if (__mask_depth(self) > 0) {
		if (__mask_deferred(self) == 0)
			__mask_deferred_set(self, kw); /* latch the kill */
		return;
	}
	self->exit_killed = 1;
	xtc_exit_self(__kill_word_reason(kw));
}

/*
 * The resume hook.  After a PLAIN or preemption yield it delivers a
 * pending kill (the xtc_launch runaway cancel).  After a PARK yield it
 * does not unwind: the park site still owns state that must be undone
 * first (a stack waiter linked on a shared queue, a grant, an SQE
 * pointing at its frame), so it delivers at its own safe point -- recv,
 * sleep and wait_fd here, xtc_mask_leave / __xtc_proc_kill_poll in the
 * sync layer -- or, for a site that does neither, at the proc's next
 * delivery point.  A masked kill is latched exactly as before.
 */
XTC_HOT
static void
__xtc_proc_kill_check(void)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	if (self == NULL)
		return;
	if (self->yield_park && __mask_depth(self) == 0)
		return;
	__xtc_proc_kill_deliver(self);
}

/* See proc_int.h. */
void
__xtc_proc_kill_poll(void)
{
	__xtc_proc_kill_deliver(__proc_reanchor(__current_proc));
}

/* See proc_int.h. */
int
__xtc_mask_will_unwind(void)
{
	struct xtc_proc *p = __proc_reanchor(__current_proc);
	if (p == NULL || __mask_depth(p) != 1)
		return 0;
	if (xtc_atomic_load_i64(&p->kill_pending, xtc_mo_acquire) != 0)
		return 1;
	return __mask_deferred(p) != 0;
}

/* ---------- A3: async causal trace ---------- */

/*
 * The single runtime toggle.  A relaxed atomic so the hot-path hook
 * (__xtc_trace_causal) is one relaxed load + branch when off; a default
 * build never records, so the per-fiber ring stays untouched.  Mirrors
 * the xtc_tail enable/disable discipline (observability must not tax
 * production).
 */
static int __ct_enabled; /* 0 = off (default), 1 = on */

/* PUBLIC: int xtc_trace_causal_enable __P((int)); */
int
xtc_trace_causal_enable(int on)
{
	return xtc_atomic_exchange_i32(&__ct_enabled, on ? 1 : 0,
	    xtc_mo_release);
}

/*
 * Record one suspend/resume boundary on the calling proc's ring.  A
 * no-op fast path -- one relaxed load + branch -- when the trace is off
 * or we are not on a proc, so a disabled trace writes nothing on the
 * park/resume path.  Single-writer / core-private: called only on the
 * proc's own fiber, so the index bump + store need no atomic and cannot
 * race a reader's snapshot in a way that misreports (a reader may see a
 * torn window, never a corrupt struct).
 */
XTC_HOT
void
__xtc_trace_causal(int kind, const char *site)
{
	struct xtc_proc *self;

	if (xtc_atomic_load_i32(&__ct_enabled, xtc_mo_relaxed) == 0)
		return;                 /* off: one branch, done */
	self = __current_proc;
	if (self == NULL)
		return;                 /* not on a proc */
	self->ct_ring[self->ct_seq % XTC_PROC_CAUSAL_RING].kind = kind;
	self->ct_ring[self->ct_seq % XTC_PROC_CAUSAL_RING].site = site;
	self->ct_seq++;
}

/* PUBLIC: int xtc_trace_causal_dump __P((xtc_pid_t, xtc_causal_fn, void *)); */
int
xtc_trace_causal_dump(xtc_pid_t pid, xtc_causal_fn cb, void *user)
{
	struct xtc_proc *p;
	xtc_causal_rec_t snap[XTC_PROC_CAUSAL_RING];
	unsigned seq, n, start, i;

	if (cb == NULL)
		return XTC_E_INVAL;
	p = __resolve(pid, NULL);
	if (p == NULL)
		return XTC_E_NOTFOUND;

	/*
	 * Snapshot the ring into a local copy, then release the proc
	 * ref and visit outside any hold (like xtc_inspect / xtc_tail).
	 * The writer is the proc's own fiber; a concurrent write can only
	 * make the window we copy slightly stale, never corrupt -- kind and
	 * site are word-sized and the ring is fixed.
	 */
	seq = p->ct_seq;
	n = seq < XTC_PROC_CAUSAL_RING ? seq : XTC_PROC_CAUSAL_RING;
	start = seq < XTC_PROC_CAUSAL_RING ? 0u
	    : seq % XTC_PROC_CAUSAL_RING;
	for (i = 0; i < n; i++) {
		snap[i].kind = p->ct_ring[(start + i) % XTC_PROC_CAUSAL_RING].kind;
		snap[i].site = p->ct_ring[(start + i) % XTC_PROC_CAUSAL_RING].site;
	}
	__proc_release(p);

	for (i = 0; i < n; i++)
		if (cb(&snap[i], user) != 0)
			break;
	return (int)n;
}

/*
 * Recover the proc of the fiber that is ACTUALLY RUNNING.
 *
 * __current_proc is a thread-local that __xtc_proc_ctx_save/restore
 * carries across every yield, and under the multi-loop executor the
 * restored value can name a DIFFERENT proc than the fiber now executing.
 * Any primitive that then registers or cancels PER-TASK state acts on the
 * wrong task: xtc_proc_wait_fd would register another fiber's task as the
 * readiness tag and displace its live fd registration (measured 99.2%
 * wrong there), and xtc_proc_sleep would CANCEL another fiber's live park
 * timer and arm its own in that fiber's slot -- leaving the victim parked
 * with no timer at all.  The victim is typically the fiber holding a lock
 * across its sleep, so everything queued behind it wedges too.
 *
 * __xtc_current_task() is NOT carried across a yield: the loop rebinds it
 * on every step, on the running thread, from the task it is about to run.
 * So when the two disagree, the task is right and the thread-local is
 * stale.  coro->proc is published once by __proc_entry from the fiber
 * itself (see coro_int.h), and is NULL once the proc is freed, in which
 * case there is no better identity available and the caller keeps its own.
 *
 * Re-anchors __current_proc too, so the ctx_save on the following yield
 * stores the corrected value rather than re-propagating the stale one.
 */
static struct xtc_proc *
__proc_reanchor(struct xtc_proc *self)
{
	struct xtc_coro *c;
	xtc_task_t *rt;
	if (self == NULL)
		return NULL;
	/* Out-of-line read: an inlined __xtc_current_coro reuses the TLS
	 * address computed before this function's caller yielded, i.e. the
	 * previous carrier's coro after a migration (see __current_proc). */
	c = __xtc_current_coro_get();
	/* No coroutine running: this is a scheduler or a plain thread, not a
	 * proc, whatever the TLS says (a stale pointer here wrote into a
	 * freed proc: test_sim_stop_tls). */
	if (c == NULL)
		return NULL;
	rt = c->self;
	if (rt != NULL && rt != self->task && c->proc != NULL) {
		self = (struct xtc_proc *)c->proc;
		__current_proc = self;
	}
	return self;
}

/* PUBLIC: int xtc_proc_sleep __P((int64_t)); */
int
xtc_proc_sleep(int64_t ns)
{
	struct xtc_proc *self = __current_proc;
	int64_t deadline = 0, now = 0;

	/* Act on the RUNNING fiber: cancelling and re-arming park_timer on a
	 * stale proc destroys another fiber's timer (see __proc_reanchor). */
	self = __proc_reanchor(self);
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_sleep", "PROC");
	if (ns <= 0)
		return XTC_OK;
	(void)__os_clock_mono(&deadline);
	deadline += ns;
	for (;;) {
		void *ctx;
		/* A kill that arrived before this park (the resume hook does
		 * not deliver after a park) is honored here, not after it. */
		__xtc_proc_kill_deliver(self);
		(void)__os_clock_mono(&now);
		if (now >= deadline)
			return XTC_OK;
		/*
		 * Re-arm on the loop we are CURRENTLY on.  A migratable fiber
		 * can be resumed (work-stolen and dispatched, or spuriously
		 * woken) BEFORE its park timer fires -- so on this iteration
		 * park_timer may still point at a live timer armed on a
		 * DIFFERENT loop than the one now running us.  Leaving it in
		 * place makes xtc_task_park_on_timer reject the re-arm
		 * (park_timer != NULL) and re-park with NO timer of our own,
		 * trusting a timer on a loop we have migrated away from: when
		 * that stale timer fires it wakes us onto the OLD loop, which
		 * may be idle and asleep, and the wake is stranded (the
		 * migratable-fiber sleep/fsync-resume strand, 2026-09-01).
		 * Cancel the stale timer (a race-free flag; the owning loop
		 * reaps it) and arm a fresh one HERE so the fire always wakes
		 * us on the loop we are actually on.
		 */
		__xtc_task_cancel_park_timer(self->task);
		(void)__xtc_task_park_on_timer_at(self->task, deadline);
		ctx = __xtc_proc_ctx_save();
		__xtc_trace_causal(XTC_CAUSAL_PARK_TIMER, __func__);
		XTC_PROBE_FIBER_PARK((uintptr_t)self->task,
		    XTC_PROBE_PARK_SLEEP, 0);
		xtc_yield();
		__xtc_proc_ctx_restore(ctx);
		__current_proc = self;
		XTC_PROBE_FIBER_RESUME((uintptr_t)self->task,
		    XTC_PROBE_PARK_SLEEP, 0);
		__xtc_trace_causal(XTC_CAUSAL_RESUME, __func__);
		/* Woken early (a kill, a spurious wake): release the park
		 * timer before anything else so a kill never leaves it behind;
		 * the next iteration re-arms it. */
		__xtc_task_cancel_park_timer(self->task);
		__xtc_proc_kill_deliver(self);
		/* Spurious / early wake: loop until the deadline. */
	}
}

/* PUBLIC: int xtc_proc_mailbox_stats __P((xtc_pid_t, xtc_mailbox_stats_t *)); */
static struct xtc_proc *__resolve(xtc_pid_t pid, xtc_loop_t **out);
int
xtc_proc_mailbox_stats(xtc_pid_t pid, xtc_mailbox_stats_t *uout)
{
	xtc_mailbox_stats_t full, *out = &full;
	struct xtc_proc *p;
	if (!__XTC_SIZED_OUT_OK(uout) || xtc_pid_is_none(pid))
		return XTC_E_INVAL;
	p = __resolve(pid, NULL);
	if (p == NULL)
		return XTC_E_INVAL;
	(void) __proc_mtx_lock(&p->mbox_lock);
	out->depth = p->mbox_n;
	out->saved = xtc_atomic_load_size(&p->mbox_saved, xtc_mo_relaxed);
	out->peak = p->mbox_peak;
	out->cap = p->mbox_cap;
	out->recv_total = p->mbox_recv_total;
	out->drop_total = p->mbox_drop_total;
	(void) __proc_mtx_unlock(&p->mbox_lock);
	__proc_release(p);
	return __xtc_sized_out(uout, &full, sizeof full);
}

/* ---------- send ---------- */

XTC_HOT
static struct xtc_proc *
__resolve(xtc_pid_t pid, xtc_loop_t **out_loop_for_send)
{
	xtc_loop_t *target_loop;
	struct xtc_proc_table *tbl = NULL;
	struct xtc_proc *p;

	/*
	 * pid.loop_id is the minting loop's process-wide id, so one probe of
	 * the by-id hash finds the loop and its table, from any thread and
	 * any executor.  LOCK-FREE (see __lt_find_id): this is the hot
	 * cross-thread send/wake path and must not serialize on __lt_lock.
	 * Through 2.1 a fast path mapped loop_id onto the SENDER's executor
	 * (slot loop_id - 1), which delivered a send to another executor's
	 * pid to the proc in the same slot of the sender's own.
	 */
	target_loop = __lt_find_id(pid.loop_id, &tbl);
#if XTC_DST_BUG(XTC_DST_BUG_PIDEXEC)
	/* The 2.1 fast path: loop_id read as a slot of the SENDER's exec. */
	if (__xtc_current_loop != NULL && __xtc_current_loop->exec != NULL &&
	    pid.loop_id >= 1 &&
	    (int)pid.loop_id <= xtc_exec_n_loops(__xtc_current_loop->exec)) {
		target_loop = xtc_exec_loop(__xtc_current_loop->exec,
		    (int)pid.loop_id - 1);
		tbl = __table_for(target_loop, 0);
	}
#endif
	if (target_loop == NULL || tbl == NULL)
		return NULL;
	if (out_loop_for_send)
		*out_loop_for_send = target_loop;
	p = __table_lookup(tbl, pid.local_id, pid.gen);
	/* tbl may have been finalized and reused by a NEW loop after the
	 * probe; the proc's own pid names its loop, so compare it. */
	if (p != NULL && !xtc_pid_eq(p->pid, pid)) {
		__proc_release(p);
		p = NULL;
	}
	return p;
}

/*
 * __resolve, but in a KNOWN owner loop's table only (the loop the proc was
 * spawned on -- p->loop, unchanged by migration).  A pid names its owner
 * since 2.2, so this is __resolve without the by-id probe; through 2.1 it
 * was the only exact resolve (every standalone loop encoded loop_id 0, and
 * two execs reused 1..n).  The caller keeps `owner` alive (not finalized).
 * owner == NULL is __resolve.
 */
XTC_HOT
static struct xtc_proc *
__resolve_on(xtc_loop_t *owner, xtc_pid_t pid, xtc_loop_t **out_loop)
{
	struct xtc_proc_table *tbl;
	struct xtc_proc *p;
	if (owner == NULL)
		return __resolve(pid, out_loop);
	if (out_loop != NULL) *out_loop = owner;
	if ((tbl = __table_for(owner, 0)) == NULL) return NULL;
	p = __table_lookup(tbl, pid.local_id, pid.gen);
	if (p != NULL && !xtc_pid_eq(p->pid, pid)) {
		__proc_release(p);
		p = NULL;
	}
	return p;
}

/* The running proc's OWNER loop (see __resolve_on) and, if out_pid is
 * non-NULL, its pid -- both read off the SAME re-anchored proc, never
 * __xtc_current_loop: a migrated fiber runs on a loop that does not hold
 * its slot.  NULL (and XTC_PID_NONE) off a proc. */
xtc_loop_t *
__xtc_proc_self_loop(xtc_pid_t *out_pid)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	if (out_pid != NULL)
		*out_pid = self != NULL ? self->pid : XTC_PID_NONE;
	return self != NULL ? self->loop : NULL;
}

/*
 * What an owned send attaches to its message, passed by pointer, NULL on
 * every ordinary send, so the hot path stores one NULL rather than more
 * arguments.  fd (2.5, report 27): the descriptor an xtc_xproc relay
 * hands the receiver, and whether closing it needs closesocket() rather
 * than CloseHandle() on Windows; -1 for none.  dtor (report 42): the
 * xtc_send_owned_dtor destructor, or NULL.
 */
struct env_fd {
	int fd;
	int sock;
	void (*dtor)(void *buf, void *ud);
	void *ud;
};

static int __send_ex(xtc_loop_t *, xtc_pid_t, const void *, size_t, void *,
    unsigned, struct mon_entry *, const struct env_fd *);
/* __send_ex's `how`: the message's kind (XTC_MK_*, see proc_int.h) or'ed
 * with the admission.  Without SEND_CONTROL it is USER: refused at the
 * cap, by the spurious-full buggify and by a sim partition.
 * SEND_CONTROL is admitted past all three (__mbox_refuses_locked) and
 * holds no mbox_inflight slot.  The delivery path reads only the
 * admission; the kind only goes into the envelope. */
#define SEND_CONTROL 0x100u
#define __send_on(o, t, d, n) __send_ex((o), (t), (d), (n), NULL, 0, NULL, NULL)

/* PUBLIC: int xtc_send __P((xtc_pid_t, const void *, size_t)); */
XTC_HOT
int
xtc_send(xtc_pid_t to, const void *data, size_t size)
{
	return __send_on(NULL, to, data, size);
}

/* PUBLIC: int xtc_send_owned __P((xtc_pid_t, void *, size_t)); */
int
xtc_send_owned(xtc_pid_t to, void *buf, size_t size)
{
	if (buf == NULL)
		return size == 0 ? __send_on(NULL, to, NULL, 0) : XTC_E_INVAL;
	return __send_ex(NULL, to, buf, size, buf, 0, NULL, NULL);
}

/*
 * xtc_send_owned that also hands the receiver a descriptor (2.5, report
 * 27): the xtc_xproc relays' delivery call, not a public one.
 *
 * `buf` moves in as the payload exactly as xtc_send_owned's does, and
 * `fd` becomes the envelope's.  On XTC_OK the message is queued and the
 * fd is the library's: the receiver takes it through xtc_recv_match_info
 * (with an out_info that covers fd), or every other path closes it.  On
 * any error NEITHER is taken: the caller still owns buf and fd, so a
 * relay can close the fd or retry.  NB: a retry must go through this
 * call again -- the refused envelope detached the fd (__env_reject)
 * rather than closing it.
 */
int
__xtc_send_owned_fd(xtc_pid_t to, void *buf, size_t size, int fd, int fd_sock,
    int kind)
{
	struct env_fd a;

	if (buf == NULL && size > 0)
		return XTC_E_INVAL;
	if (fd < 0)
		return XTC_E_INVAL;
	a.fd = fd;
	a.sock = fd_sock;
	a.dtor = NULL;
	a.ud = NULL;
	return __send_ex(NULL, to, buf, size, buf, (unsigned)kind, NULL, &a);
}

/*
 * xtc_send_owned whose payload, if it is ever freed without a receiver
 * taking it, goes to dtor(buf, ud) instead (report 42).  The destructor
 * rides in the envelope (ENV_F_DTOR) and __env_free is the one place
 * that runs it, so every way an untaken message dies reaches it: a dead
 * mailbox or save queue (__proc_free), a finalized loop
 * (__xtc_proc_loop_unregister), a deferred delivery whose target died
 * or whose loop was finalized (__mbox_deferred_run, _drop).  A refused
 * send detaches buf (__env_reject) and never runs it.
 */
/* PUBLIC: int xtc_send_owned_dtor __P((xtc_pid_t, void *, size_t, xtc_msg_dtor_fn, void *)); */
int
xtc_send_owned_dtor(xtc_pid_t to, void *buf, size_t size,
    xtc_msg_dtor_fn dtor, void *ud)
{
	/* XTC_USER_SEND_OK: the public send itself. */
	return __xtc_send_kind_dtor(to, buf, size, dtor, ud, XTC_MK_APP);
}

/* See proc_int.h. */
int
__xtc_send_kind_dtor(xtc_pid_t to, void *buf, size_t size,
    void (*dtor)(void *buf, void *ud), void *ud, int kind)
{
	struct env_fd a;

	if (buf == NULL || dtor == NULL)
		return XTC_E_INVAL;
	a.fd = -1;
	a.sock = 0;
	a.dtor = dtor;
	a.ud = ud;
	return __send_ex(NULL, to, buf, size, buf, (unsigned)kind, NULL, &a);
}

/* A library message with CONTROL admission: the rule and the caller
 * contract are in proc_int.h. */
int
__xtc_send_control(xtc_loop_t *owner, xtc_pid_t to, const void *data,
    size_t size, void *owned, int kind)
{
	return __send_ex(owner, to, data, size, owned,
	    (unsigned)kind | SEND_CONTROL, NULL, NULL);
}

/* A library message with USER admission: see proc_int.h. */
int
__xtc_send_user(xtc_loop_t *owner, xtc_pid_t to, const void *data,
    size_t size, void *owned, int kind)
{
	return __send_ex(owner, to, data, size, owned, (unsigned)kind, NULL,
	    NULL);
}

/* ---------- waiting for mailbox room (2.2) ---------- */

/* The kill-path cleanup of an xtc_send_wait waiter (scope finalizer),
 * and its normal one: unlink from the target, unpin it, free.  The
 * argument is the heap node, never the waiting frame.  NB: it also runs
 * off the waiter's fiber, on the thread that finalizes the waiter's loop
 * (__xtc_scope_defer_own), so it must not need the calling proc. */
static void
__room_wait_drop(void *arg)
{
	struct room_waiter *w = arg;
	(void) __proc_mtx_lock(&w->target->mbox_lock);
	__room_unlink_locked(w->target, w);
	(void) __proc_mtx_unlock(&w->target->mbox_lock);
	__proc_release(w->target);
	xtc_notify_destroy(w->wake);
	__os_free(w);
}

/*
 * One wait for room in p's mailbox (p pinned by the caller's ref, which
 * the waiter takes over).  Returns XTC_OK when woken by a take,
 * XTC_ROOM_NOW when the room was there already (nothing to wait for),
 * XTC_E_INVAL if p exited, XTC_E_AGAIN at the deadline (-1: none), or an
 * allocation error.  The caller retries the send after the first two.
 */
#define XTC_ROOM_NOW 1
static int
__room_wait(struct xtc_proc *p, int64_t deadline)
{
	struct room_waiter *w = NULL;
	xtc_scope_t *sc = NULL;
	int64_t now = 0, wait_ns = -1;
	int rc, gone;

	if ((rc = __os_calloc(1, sizeof *w, (void **)&w)) != XTC_OK) {
		__proc_release(p);
		return rc;
	}
	if ((rc = xtc_notify_create(NULL, &w->wake)) != XTC_OK) {
		__os_free(w);
		__proc_release(p);
		return rc;
	}
	w->target = p;
	(void) __proc_mtx_lock(&p->mbox_lock);
	if (p->room_closed || !xtc_atomic_load_i32(&p->alive,
	        xtc_mo_relaxed)) {
		(void) __proc_mtx_unlock(&p->mbox_lock);
		__room_wait_drop(w);
		return XTC_E_INVAL;
	}
	if (__room_ok_locked(p)) {
		(void) __proc_mtx_unlock(&p->mbox_lock);
		__room_wait_drop(w);
		return XTC_ROOM_NOW;
	}
	__room_link_locked(p, w);
	(void) __proc_mtx_unlock(&p->mbox_lock);
	if (__current_proc != NULL) {
		if ((sc = xtc_scope_enter()) == NULL ||
		    __xtc_scope_defer_own(sc, __room_wait_drop, w) != XTC_OK) {
			xtc_scope_leave(sc);
			__room_wait_drop(w);
			return XTC_E_RESOURCE;
		}
	}
	if (deadline >= 0) {
		(void)__os_clock_mono(&now);
		wait_ns = now < deadline ? deadline - now : 0;
	}
	rc = xtc_notify_wait(w->wake, wait_ns);
	(void) __proc_mtx_lock(&p->mbox_lock);
	__room_unlink_locked(p, w);
	gone = w->gone;
	(void) __proc_mtx_unlock(&p->mbox_lock);
	if (sc != NULL)
		xtc_scope_leave(sc);    /* runs __room_wait_drop */
	else
		__room_wait_drop(w);
	if (gone)
		return XTC_E_INVAL;
	return rc == XTC_OK ? XTC_OK : XTC_E_AGAIN;
}

/* PUBLIC: int xtc_send_wait __P((xtc_pid_t, const void *, size_t, int64_t)); */
/*
 * xtc_send that waits for room instead of failing with XTC_E_AGAIN: from
 * a proc it parks the fiber, from a plain thread it blocks the thread.
 * Woken by the receiver's take that brings its mailbox to half of cap or
 * below, not by a timer.  A dead target is XTC_E_INVAL at once, as for
 * xtc_send, and a target that exits while the sender waits ends the wait
 * with XTC_E_INVAL.  On the simulator's own thread off a fiber during a
 * run (an xtc_sim_external_complete delivery fn) it returns XTC_E_STATE
 * where it would have to wait: nothing can make room while that thread
 * is blocked.
 */
int
xtc_send_wait(xtc_pid_t to, const void *data, size_t size,
              int64_t timeout_ns)
{
	/* XTC_USER_SEND_OK: the public send itself. */
	return __xtc_send_wait_kind(to, data, size, timeout_ns, XTC_MK_APP);
}

/* See proc_int.h. */
int
__xtc_send_wait_kind(xtc_pid_t to, const void *data, size_t size,
    int64_t timeout_ns, int kind)
{
	struct xtc_proc *p;
	int64_t deadline = -1, now = 0;
	int rc;

	if (timeout_ns > 0) {
		(void)__os_clock_mono(&deadline);
		deadline = timeout_ns > INT64_MAX - deadline ? INT64_MAX :
		    deadline + timeout_ns;
	}
	for (;;) {
		rc = __send_ex(NULL, to, data, size, NULL, (unsigned)kind, NULL,
		    NULL);
		if (rc != XTC_E_AGAIN || timeout_ns == 0)
			return rc;
		/* The simulator's thread off a fiber (a delivery fn): the
		 * receiver cannot run while this thread waits, so no room can
		 * come and no virtual time can pass. */
		if (__xtc_sim_offloop_wait())
			return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_send_wait",
			    "FIBER");
		if (deadline >= 0) {
			(void)__os_clock_mono(&now);
			if (now >= deadline)
				return XTC_E_TIMEDOUT;
		}
		if ((p = __resolve(to, NULL)) == NULL)
			return XTC_E_INVAL;
		rc = __room_wait(p, deadline);
		if (rc == XTC_OK || rc == XTC_E_AGAIN)
			continue;       /* woken: retry; deadline: returns above */
		if (rc != XTC_ROOM_NOW)
			return rc;
		/* The send was refused although there is room (the
		 * simulator's spurious-full buggify, a partition): let time
		 * pass rather than spin. */
		(void)__xtc_fiber_sleep(1000LL * 1000);
	}
}

/* PUBLIC: int xtc_send_notify __P((xtc_pid_t, uint64_t *)); */
/*
 * Ask to be told when `to`'s mailbox has room: the calling proc receives
 * one ROOM message (xtc_room_decode) carrying *out_ref when the mailbox
 * is at half of cap or below, at once if it is already, or with gone set
 * when `to` exits first.  For a proc that must not block on one slow
 * receiver: after xtc_send fails with XTC_E_AGAIN, keep the message,
 * call this, and retry the send when the ROOM message arrives.
 */
int
xtc_send_notify(xtc_pid_t to, uint64_t *out_ref)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc), *p;
	struct room_waiter *w;
	int now_room;
	int rc;

	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_send_notify",
		    "PROC");
	if (out_ref == NULL || xtc_pid_is_none(to))
		return XTC_E_INVAL;
	if ((p = __resolve(to, NULL)) == NULL)
		return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *w, (void **)&w)) != XTC_OK) {
		__proc_release(p);
		return rc;
	}
	w->note = 1;
	w->from = self->pid;
	w->ref = xtc_atomic_fetch_add_u64(&__mon_ref_seq, 1,
	             xtc_mo_relaxed) +
	    1;
	*out_ref = w->ref;
	(void) __proc_mtx_lock(&p->mbox_lock);
	if (p->room_closed || !xtc_atomic_load_i32(&p->alive,
	        xtc_mo_relaxed)) {
		(void) __proc_mtx_unlock(&p->mbox_lock);
		__proc_release(p);
		__os_free(w);
		return XTC_E_INVAL;
	}
	__room_link_locked(p, w);
	now_room = __room_ok_locked(p);
	(void) __proc_mtx_unlock(&p->mbox_lock);
	if (now_room)
		__room_fire(p, 0);      /* answers this one at once */
	__proc_release(p);
	return XTC_OK;
}

/* PUBLIC: int __xtc_proc_start_ack_wanted __P((void)); */
/* 1 iff the calling proc's spawner waits for its start acknowledgement. */
int
__xtc_proc_start_ack_wanted(void)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	return self != NULL && !xtc_pid_is_none(self->ack_to);
}

/* PUBLIC: void __xtc_proc_start_ack __P((void)); */
/* Acknowledge the calling proc's start to its spawner, once; a no-op
 * when nobody waits for it. */
void
__xtc_proc_start_ack(void)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	XTC_PACK_PUSH
	struct {
		uint8_t kind;
		uint64_t ref;
	} XTC_PACKED ack;
	XTC_PACK_POP

	if (self == NULL || xtc_pid_is_none(self->ack_to))
		return;
	ack.kind = 'K';
	ack.ref = self->ack_ref;
	/* XTC_CONTROL_BOUND: one per start that asked for an ack; a starter
	 * gone since has nobody to tell. */
	(void)__xtc_send_control(NULL, self->ack_to, &ack, sizeof ack, NULL,
	    XTC_MK_SYS);
	self->ack_to = XTC_PID_NONE;
}

/* PUBLIC: int xtc_room_decode __P((const void *, size_t, xtc_room_info_t *)); */
int
xtc_room_decode(const void *msg, size_t len, xtc_room_info_t *out)
{
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		uint64_t  ref;
		xtc_pid_t pid;
		uint8_t   gone;
	} XTC_PACKED rm;
	XTC_PACK_POP
	xtc_room_info_t info;

	if (msg == NULL || len != sizeof rm || !__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;
	memcpy(&rm, msg, sizeof rm);
	if (rm.kind != 'R')
		return XTC_E_INVAL;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	info.pid = rm.pid;
	info.ref = rm.ref;
	info.gone = rm.gone;
	return __xtc_sized_out(out, &info, sizeof info);
}

/* xtc_send resolved in `owner`'s table (NULL: by pid alone).  how:
 * SEND_CONTROL for a library message the receiver must get (bypasses
 * mailbox_cap, see __mbox_refuses_locked), or'ed with the message's kind
 * (XTC_MK_*, kept in the envelope); every delivery step below reads only
 * the admission.
 * owned != NULL (== data): xtc_send_owned -- the buffer itself becomes the
 * payload; it is the library's only if the message is queued.  mon: a
 * monitor DOWN's watcher entry (the caller holds a ref), else NULL.
 * efd (2.5): a descriptor the message carries, taken on the same "only if
 * queued" terms as owned (see __xtc_send_owned_fd). */
XTC_HOT
static int
__send_ex(xtc_loop_t *owner, xtc_pid_t to, const void *data, size_t size,
    void *owned, unsigned how, struct mon_entry *mon,
    const struct env_fd *efd)
{
	struct xtc_proc *p;
	xtc_loop_t *target;
	struct envelope *e;
	int rc, queued = 0, dtor;
	int control = (how & SEND_CONTROL) != 0;

	if (XTC_UNLIKELY(size > 0 && data == NULL)) return XTC_E_INVAL;
	if (XTC_UNLIKELY(xtc_pid_is_none(to))) return XTC_E_INVAL;

	p = __resolve_on(owner, to, &target);
	if (XTC_UNLIKELY(p == NULL)) return XTC_E_INVAL;
	/* p is pinned by the resolver ref; release on every exit below so a
	 * concurrent exit cannot free it mid-delivery. */
	if (XTC_UNLIKELY(!xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed))) {
		__proc_release(p);
		return XTC_E_INVAL;
	}

	/* Guard against size_t overflow in the envelope allocation:
	 * a size near SIZE_MAX would wrap sizeof *e + size to a small
	 * value, malloc would succeed, and the memcpy below would
	 * overflow the heap.  Reject before allocating. */
	if (XTC_UNLIKELY(size > SIZE_MAX - sizeof *e - 16)) {
		__proc_release(p); return XTC_E_INVAL;
	}

	/* A payload above the inline size travels in a block xtc_recv hands
	 * to the receiver as is: one copy (here) for xtc_send, none for
	 * xtc_send_owned. */
	if (owned != NULL) {
		dtor = efd != NULL && efd->dtor != NULL;
		if ((e = __env_alloc(dtor ? sizeof(struct env_dtor) : 0)) !=
		    NULL) {
			e->flags |= ENV_F_OWNED;
			e->ext = owned;
			if (dtor) {
				struct env_dtor d = { efd->dtor, efd->ud };
				memcpy(e->data, &d, sizeof d);
				e->flags |= ENV_F_DTOR;
			}
		}
	} else if (size > ENV_POOL_PAYLOAD) {
		e = __env_alloc_trail(data, size);
	} else {
		e = __env_alloc(size);
		if (XTC_LIKELY(e != NULL) && size > 0)
			memcpy(e->data, data, size);
	}
	if (XTC_UNLIKELY(e == NULL)) { __proc_release(p); return XTC_E_NOMEM; }
	e->next = NULL;
	e->from = __xtc_sender_pid();
	e->size = size;
	e->flags |= (how & ~SEND_CONTROL) << ENV_KIND_SHIFT;
	if (efd != NULL && efd->fd >= 0) {
		e->fd = efd->fd;
		e->flags |= ENV_F_FD;
		if (efd->sock)
			e->flags |= ENV_F_FDSOCK;
	}

	/* Causal tracing: stamp the envelope with the sender's HLC and
	 * record the send.  Off the hot path entirely when tracing is
	 * disabled (one relaxed load); the stamp is then left 0. */
	if (XTC_UNLIKELY(__trace_active())) {
		e->hlc = __hlc_tick();
		__trace_record(XTC_TRACE_SEND, e->from, to, e->hlc, 0,
		    (uint32_t)size);
	} else {
		e->hlc = 0;
	}

	/* xtc_tail MSG source: record the send (target pid, payload bytes).
	 * One relaxed mask load when the source is off. */
	__xtc_tail_emit(XTC_TAIL_MSG, XTC_TAIL_SEND, to, (uint64_t)size);
	XTC_PROBE_MSG_SEND(XTC_PROBE_PID_ID(e->from), XTC_PROBE_PID_GEN(e->from),
	    XTC_PROBE_PID_ID(to), XTC_PROBE_PID_GEN(to), size);

	rc = __mbox_deliver(p, e, control, &queued, mon);
	__proc_release(p);
	/* xtc_send_owned reports the ownership outcome: XTC_OK iff queued.
	 * (Both wake paths behind a queued message are infallible today, so
	 * this differs from xtc_send only in a case that cannot occur.)
	 * __xtc_send_owned_fd needs the same answer for the same reason: its
	 * caller must know whether the fd became the library's. */
	if ((owned != NULL || efd != NULL) && queued)
		return XTC_OK;
	return rc;
}

/* PUBLIC: int xtc_exit_pid __P((xtc_pid_t, int)); */
/*
 * Asynchronous, cross-process exit signal.  The target proc raises
 * an exit at its next yield/recv/wakeup point with the supplied
 * reason.  Idempotent: a second xtc_exit_pid before the first is
 * processed is a no-op (first one wins).
 *
 * This is the BEAM-style "kill" used by supervisors implementing
 * one_for_all and rest_for_one strategies, where the supervisor
 * needs to terminate sibling children that haven't crashed on
 * their own.
 */
static int __exit_pid_on(xtc_loop_t *, xtc_pid_t, int);
static int __exit_pid_deadline_on(xtc_loop_t *, xtc_pid_t, int, int64_t,
    int *);

int
xtc_exit_pid(xtc_pid_t target, int reason)
{
	return __exit_pid_on(NULL, target, reason);
}

/* xtc_exit_pid resolved in `owner`'s table (NULL: by pid alone). */
static int
__exit_pid_on(xtc_loop_t *owner, xtc_pid_t target, int reason)
{
	struct xtc_proc *p;
	int64_t expected = 0;
	int rc = XTC_OK;
	if (XTC_UNLIKELY(xtc_pid_is_none(target))) return XTC_E_INVAL;
	p = __resolve_on(owner, target, NULL);
	if (XTC_UNLIKELY(p == NULL)) return XTC_E_INVAL;
	if (XTC_UNLIKELY(!xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed))) {
		__proc_release(p);
		return XTC_E_INVAL;
	}

	XTC_PROBE_PROC_KILL(XTC_PROBE_PID_ID(target), XTC_PROBE_PID_GEN(target),
	    reason);
	/* First kill wins: a later one finds the word nonzero. */
	(void)xtc_atomic_cas_i64(&p->kill_pending, &expected,
	    __kill_word(reason), xtc_mo_release, xtc_mo_relaxed);

	/*
	 * Make the target runnable wherever it is parked (sleep, sem,
	 * amutex, future, lock manager, recv, wait_fd), not only when its
	 * recv waker is armed, so it reaches a delivery point now instead of
	 * when its park would have ended.  run_task/run_loop are the task and
	 * loop of its last yield (__xtc_proc_ctx_save); xtc_waker_wake does
	 * the PARKED->SCHEDULED CAS, or latches wake_pending if the target is
	 * still RUNNING.  Done under mbox_lock: the exit path clears run_task
	 * under the same lock before the task can complete, so a non-NULL
	 * run_task names a live task.  xtc_coro_join delivers it once it has
	 * stopped being its target's waiter (AWAIT_KILL_POLL, coro_int.h).
	 * A woken park is never unwound inside xtc_yield (see
	 * __xtc_proc_kill_check), so this wake is safe for every park site.
	 */
	(void) __proc_mtx_lock(&p->mbox_lock);
	if (p->waker_armed) {
		rc = xtc_waker_wake(&p->recv_waker);
		p->waker_armed = 0;
	} else {
		xtc_waker_t wk;
		wk.task = xtc_atomic_load_ptr(&p->run_task, xtc_mo_relaxed);
		wk.loop = xtc_atomic_load_ptr(&p->run_loop, xtc_mo_relaxed);
		if (wk.task != NULL && wk.loop != NULL)
			rc = xtc_waker_wake(&wk);
	}
	(void) __proc_mtx_unlock(&p->mbox_lock);
	__proc_release(p);
	return rc;
}

/* PUBLIC: int xtc_exit_pid_timeout __P((xtc_pid_t, int, int64_t, int *)); */
/*
 * xtc_exit_pid with a bounded wait and a report of what happened.
 *
 * xtc_exit_pid is fire-and-forget: XTC_OK means "flag set", never "kill
 * landed".  A supervisor cannot tell a fiber that is unwinding from one
 * wedged inside an xtc_uncancelable() region, where the kill is deferred
 * with no bound.  This reports which, so escalation is a decision rather
 * than a guess after a fixed timeout.
 *
 * The wait polls: the target acts on the kill on its OWN fiber at a
 * yield/recv point, so there is nothing to wait ON from here -- no
 * condvar the target signals, and a wedged target signals nothing by
 * construction.  Polling is what a wedged fiber permits.  The interval
 * backs off to 1ms so a long deadline costs few wakeups.
 */
int
xtc_exit_pid_timeout(xtc_pid_t target, int reason, int64_t timeout_ns,
    int *out_status)
{
	return __exit_pid_deadline_on(NULL, target, reason, timeout_ns,
	    out_status);
}

/* Owner-qualified xtc_exit_pid_timeout for callers that recorded the
 * target's owner loop (arena groups).  The caller keeps `owner` alive. */
int
__xtc_exit_pid_deadline_on(xtc_loop_t *owner, xtc_pid_t target, int reason,
    int64_t timeout_ns, int *out_status)
{
	if (owner == NULL)
		return XTC_E_INVAL;
	return __exit_pid_deadline_on(owner, target, reason, timeout_ns,
	    out_status);
}

/* Owner-qualified xtc_exit_pid (owner NULL -> XTC_E_INVAL). */
int
__xtc_exit_pid_on(xtc_loop_t *owner, xtc_pid_t target, int reason)
{
	if (owner == NULL)
		return XTC_E_INVAL;
	return __exit_pid_on(owner, target, reason);
}

static int
__exit_pid_deadline_on(xtc_loop_t *owner, xtc_pid_t target, int reason,
    int64_t timeout_ns, int *out_status)
{
	struct xtc_proc *p;
	int64_t start = 0, now = 0, slice = 50000;   /* 50us, backing off */
	int status = XTC_KILL_TIMEOUT, rc;
	xtc_pid_t self_pid;
	xtc_loop_t *self_loop;

	if (XTC_UNLIKELY(xtc_pid_is_none(target)))
		return XTC_E_INVAL;
	/* Killing yourself is xtc_exit_self; waiting for your own unwind
	 * here would deadlock until the deadline.  With a known owner, an
	 * equal pid on ANOTHER loop is not self. */
	self_loop = __xtc_proc_self_loop(&self_pid);
	if (XTC_UNLIKELY(xtc_pid_eq(target, self_pid) &&
	    (owner == NULL || owner == self_loop)))
		return XTC_E_INVAL;

	rc = __exit_pid_on(owner, target, reason);
	if (rc != XTC_OK) {
		/*
		 * xtc_exit_pid refuses a pid that is no longer ALIVE and one
		 * that was never issued alike.  Already dead is the outcome
		 * the caller wanted (DELIVERED); never issued is a caller bug
		 * (XTC_E_INVAL, the same answer xtc_exit_pid gives).  This used
		 * to report DELIVERED for ANY pid that did not resolve --
		 * including one that never existed -- and XTC_E_INVAL for one
		 * still in the table running its at-exit hooks: both backwards.
		 *
		 * "Was issued" is read off the slot generation: a slot's gen
		 * is bumped each time it is handed out, so this loop issued
		 * the pid iff 1 <= pid.gen <= slot.gen.  A pid whose loop has
		 * been finalized cannot be told apart and counts as unknown.
		 * gen is 64 bits per slot, so it does not wrap.
		 */
		xtc_loop_t *tl = NULL;
		struct xtc_proc_table *tbl;
		int issued = 0;
		p = __resolve_on(owner, target, &tl);
		if (p != NULL) {
			__proc_release(p);   /* in the table but !alive: dying */
			issued = 1;
		} else if (tl != NULL && (tbl = __table_for(tl, 0)) != NULL) {
			unsigned st = __pt_stripe(target.local_id);
			(void) __proc_mtx_lock(&tbl->stripes[st]);
			issued = target.gen != 0 &&
			    target.local_id < tbl->cap &&
			    target.gen <= tbl->slots[target.local_id].gen;
			(void) __proc_mtx_unlock(&tbl->stripes[st]);
		}
		if (!issued)
			return XTC_E_INVAL;
		if (out_status != NULL)
			*out_status = XTC_KILL_DELIVERED;
		return XTC_OK;
	}

	(void)__os_clock_mono(&start);
	for (;;) {
		/* Gone => it observed the kill and unwound. */
		p = __resolve_on(owner, target, NULL);
		if (p == NULL ||
		    !xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed)) {
			if (p != NULL)
				__proc_release(p);
			status = XTC_KILL_DELIVERED;
			break;
		}
		/* Alive and masked with the kill already latched: it saw the
		 * kill and cannot act on it.  Report DEFERRED rather than
		 * burning the rest of the deadline -- waiting longer cannot
		 * change the answer while the mask is held. */
		if (__mask_depth(p) > 0 && __mask_deferred(p) != 0) {
			__proc_release(p);
			status = XTC_KILL_DEFERRED;
			break;
		}
		__proc_release(p);

		(void)__os_clock_mono(&now);
		if (timeout_ns == 0 ||
		    (timeout_ns > 0 && now - start >= timeout_ns)) {
			status = XTC_KILL_TIMEOUT;
			break;
		}
		(void)__xtc_fiber_sleep(slice);
		if (slice < 1000000)
			slice *= 2;
	}
	if (out_status != NULL)
		*out_status = status;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_proc_wake __P((xtc_pid_t));
 *
 * Resume a process parked in xtc_proc_wait_fd / xtc_recv, from ANY OS
 * thread -- including a thread libxtc knows nothing about (an embedder's
 * I/O-worker thread, a foreign carrier).  This is the explicit "poke the
 * target loop" primitive: after a foreign thread does something that
 * makes a watched condition true (writes a self-pipe an fd-park watches,
 * sets an embedder latch, completes an async read), calling
 * xtc_proc_wake(pid) guarantees the target proc's loop is nudged out of
 * its I/O wait and the parked proc re-checks its condition.
 *
 * It fires the proc's receive waker, which -- when the caller is not on
 * the owning loop's thread -- posts to that loop's MPSC inbox and pings
 * its I/O backend (the wakeup fd), so a loop blocked in epoll_wait /
 * io_uring / kqueue / IOCP wait returns and re-polls.  It does NOT
 * deliver a message; the woken proc simply resumes and re-evaluates
 * (its wait_fd re-checks fd readiness, its recv re-checks the mailbox).
 * Spurious wakes are therefore always safe.
 *
 * A target that is NOT parked gets a STORED wake instead (2.5): the
 * next park point that arms recv_waker (xtc_recv's mailbox park,
 * xtc_proc_wait_fd) consumes it and returns at once.  Without that, a
 * wake landing between the target's condition check and its park fired
 * nothing and was lost -- so a foreign thread that could not know
 * whether the target had parked yet could not use this call at all, and
 * had to send a payload-free message instead (davros report 29.6; the
 * probe measured the lost wake as a full 2 s timeout).  The store
 * coalesces: N wakes before one park are one wake, and a park consumes
 * at most one spurious return.
 *
 * Relying on fd readiness alone to wake a loop is correct for a
 * condition libxtc itself produces, but when the readiness is produced
 * by a fully foreign thread an embedder should pair it with
 * xtc_proc_wake for a guaranteed, race-free resume.  Returns XTC_OK
 * (including the no-op cases: already runnable, or gone), XTC_E_INVAL
 * for XTC_PID_NONE.
 */
int
xtc_proc_wake(xtc_pid_t target)
{
	struct xtc_proc *p;
	int rc = XTC_OK;

	if (XTC_UNLIKELY(xtc_pid_is_none(target)))
		return XTC_E_INVAL;
	p = __resolve(target, NULL);
	if (p == NULL) return XTC_OK;   /* gone: a wake is a harmless no-op */
	if (!xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed)) {
		__proc_release(p); return XTC_OK;
	}

	(void) __proc_mtx_lock(&p->mbox_lock);
	if (p->waker_armed) {
		/* Fire the waker without asserting a readiness cause: the
		 * woken proc re-evaluates its own condition on resume
		 * (wait_fd re-checks fd readiness + the mailbox; recv
		 * re-checks the mailbox), so a spurious wake simply re-parks.
		 * Setting a false MAILBOX/fd bit here would mislead
		 * out_revents.  XTC_WAIT_WAKE is not false: it names this
		 * call, which is what happened. */
		if (p->task != NULL)
			xtc_atomic_fetch_or_u32(&p->task->wake_revents,
			    XTC_WAIT_WAKE, xtc_mo_relaxed);
		rc = xtc_waker_wake(&p->recv_waker);
	} else if (!XTC_DST_BUG(XTC_DST_BUG_WAKE_NOSTORE)) {
		/* Not parked (running, or between its check and its park):
		 * store the wake for its next park.  Storing on top of a
		 * FIRED wake would only cost that proc's following park a
		 * second spurious return, so the two arms are exclusive. */
		p->wake_stored = 1;
	}
	(void) __proc_mtx_unlock(&p->mbox_lock);
	__proc_release(p);
	return rc;
}

/* ---------- receive ---------- */

XTC_HOT
static int
__match_first(const void *data, size_t size, void *u)
{
	(void)data; (void)size; (void)u;
	return 1;
}

/*
 * The receive mark.  xtc_recv_mark records the end of the save queue
 * and, by draining the mailbox into it, of everything that has arrived:
 * rmark is the last envelope that arrived before the mark (NULL: the
 * queue was empty).  Takes keep it exact, so a receive given the mark
 * starts its walk after rmark and never tests what arrived before it.
 * The mark is not reset per call (as the walk mark in __do_recv is),
 * because it does not depend on the predicate: what the caller promises
 * is that nothing before the mark can match, whatever it receives with.
 */
static uint64_t __rmark_seq;

/*
 * Unlink save-queue envelope e, whose predecessor is prev (NULL: e is
 * the head), from self's save queue at *link.  Keeps the receive mark
 * exact: a take of rmark moves it to prev.
 */
static void
__saveq_unlink(struct xtc_proc *self, struct envelope **link,
    struct envelope *e, struct envelope *prev)
{
	*link = e->next;
	if (self->save_tail == e)
		self->save_tail = prev;
	if (self->rmark == e)
		self->rmark = prev;
	/* seq_cst: the room-waiter handshake (see __room_check). */
	xtc_atomic_fetch_sub_size(&self->mbox_saved, 1, xtc_mo_seq_cst);
}

/*
 * Move every envelope in self's mailbox to the end of its save queue, in
 * arrival order, under mbox_lock (a sender's admission check reads the
 * two counts there, and their sum does not change), and return the save
 * queue's new tail: the last envelope that has arrived, or NULL.
 */
static struct envelope *
__mbox_to_saveq(struct xtc_proc *self)
{
	(void)__proc_mtx_lock(&self->mbox_lock);
	if (self->mbox_head != NULL) {
		if (self->save_tail == NULL)
			self->save_head = self->mbox_head;
		else
			self->save_tail->next = self->mbox_head;
		self->save_tail = self->mbox_tail;
		xtc_atomic_fetch_add_size(&self->mbox_saved, self->mbox_n,
		    xtc_mo_relaxed);
		self->mbox_head = self->mbox_tail = NULL;
		self->mbox_n = 0;
		self->mbox_wm_fired = 0;
	}
	(void)__proc_mtx_unlock(&self->mbox_lock);
	return self->save_tail;
}

/*
 * Put back envelope e, which a receive took and could not copy out, where
 * it was in arrival order.  A take from the save queue (from_save) left
 * e->next pointing at its old successor, still queued, so e goes back in
 * front of it; a take from the mailbox, or of the save queue's last
 * envelope, goes after the tail (a mailbox envelope arrived after
 * everything saved).  The walk to the successor runs only on this
 * XTC_E_NOMEM path, which keeps the position out of the receive loop.
 */
static void
__saveq_putback(struct xtc_proc *self, struct envelope *e, int from_save)
{
	struct envelope *succ = from_save ? e->next : NULL, **link;

	if (succ == NULL) {
		link = self->save_tail != NULL ? &self->save_tail->next :
		                                 &self->save_head;
		self->save_tail = e;
	} else {
		for (link = &self->save_head; *link != succ;
		     link = &(*link)->next)
			;
	}
	e->next = succ;
	*link = e;
}

/*
 * What a receive needs beyond the payload predicate, passed by pointer
 * so __do_recv keeps six register arguments and xtc_recv / xtc_recv_match
 * stay one tail call (a seventh argument on the stack cost xtc_recv 17 ns
 * on x86-64).  NULL means: plain match, no mark, no outputs.
 */
struct __recv_opt {
	__xtc_match_kind_fn fmatch; /* instead of match: also told the kind */
	int sys_only;               /* test only what the library sent */
	uint64_t rmark;             /* a receive mark (xtc_recv_mark), or 0 */
	int *out_kind;              /* the delivered envelope's XTC_MK_* */
	xtc_pid_t *out_from;        /* the delivered envelope's sender */
	const struct envelope **testing; /* set to what fmatch is shown */
	/* 2.5: set only by a receive that can GIVE the caller a carried
	 * descriptor (xtc_recv_match_info with an out_info covering fd).  The
	 * take then detaches the fd into *out_fd instead of closing it, which
	 * is the whole of the ownership rule: a receive that leaves this NULL
	 * closes it.  -1 when the message carried none. */
	int *out_fd;
	/* An xtc_svr server's receive: told the taken message's destructor
	 * (ENV_F_DTOR), which it then owns. */
	struct __xtc_dtor_take *out_dtor;
};

/*
 * Does envelope e match a receive whose options o set fmatch or
 * sys_only.  A sys_only receive skips, untested, every envelope the
 * library did not send (XTC_MK_SYS), so its predicate never sees an
 * xtc_send whose bytes look like a DOWN.  fmatch, when set, replaces
 * match and is told e's kind; o->testing, when set, names e for it
 * (xtc_recv_match_info reports the sender from it).
 */
static int
__env_match_opt(const struct envelope *e, xtc_match_fn match,
    const struct __recv_opt *o, void *u)
{
	int kind = __env_kind(e);

	if (o->sys_only && kind != XTC_MK_SYS)
		return 0;
	if (o->fmatch == NULL)
		return match(__env_payload(e), e->size, u);
	if (o->testing != NULL)
		*o->testing = e;
	return o->fmatch(__env_payload(e), e->size, kind, u);
}

/*
 * The receive core.  match(payload, size, u) picks the envelope.  With
 * o->fmatch set instead, fmatch(payload, size, kind, u) picks it, kind
 * being the envelope's XTC_MK_*, so a user message whose bytes look like
 * one of the library's can be told from it; o->sys_only tests only
 * XTC_MK_SYS envelopes.  o may be NULL (see struct __recv_opt).
 *
 * A STORED xtc_proc_wake (wake_stored, set when a wake found no armed
 * waker) is consumed at the park point below and the park happens
 * anyway, which deserves its reason stated once here rather than four
 * levels in.  A wake means "re-check your condition", and this call's
 * condition is the mailbox -- which the pop just found empty under the
 * very lock that clears the flag.  So a wake visible there was stored
 * before that check and has already been answered.  Returning for it
 * would have to invent either a message (there is none) or XTC_E_TIMEDOUT
 * (which means the caller's deadline passed); both would lie.  Clearing
 * it is what keeps one stored wake from ending every later park.
 * xtc_proc_wait_fd differs, and must: it cannot re-check a caller's
 * condition, so it reports the wake instead of swallowing it.
 */
XTC_HOT
static int
__do_recv(xtc_match_fn match, void *u, const struct __recv_opt *o,
    void **out,
    size_t *out_size, int64_t timeout_ns)
{
	const struct __recv_opt *fo =
	    o != NULL && (o->fmatch != NULL || o->sys_only) ? o : NULL;
	uint64_t rmark = o != NULL ? o->rmark : 0;
	struct xtc_proc *self = __current_proc, *prev_self;
	struct envelope *e, **link, *mark;
	int64_t deadline = -1;
	int from_save = 0, was_mark = 0;

	/*
	 * Act on the RUNNING fiber's proc, not the thread-local, which a
	 * migration can leave naming another proc (see __proc_reanchor; the
	 * same wrong-proc class fixed in xtc_proc_wait_fd and xtc_proc_sleep).
	 * recv was the one left: on FreeBSD it pulled from, armed the waker
	 * of, and parked under ANOTHER proc's mailbox.  Caught natively on
	 * FreeBSD 15.1 as a /m5/exec/Blk4 hang (1 in ~28 runs): gdb showed
	 * two workers running procs 1:1 and 1:18 both inside __do_recv with
	 * self == proc 1:9, blocked on 1:9's mbox_lock.
	 */
	self = __proc_reanchor(self);
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_recv", "PROC");
	if (out == NULL || out_size == NULL) return XTC_E_INVAL;

	/* Defensive zero: the contract is that callers may pass
	 * uninitialised storage and check for non-NULL after a
	 * successful return.  Without this, a recv that returns
	 * XTC_E_TIMEDOUT (timeout) would leave *out as garbage stack
	 * memory, and a caller doing `if (m) free(m)` would crash. */
	*out = NULL;
	*out_size = 0;

	/* Asynchronous kill check.  If another proc has signalled us via
	 * xtc_exit_pid, raise the exit now (longjmp) instead of receiving
	 * any more messages. */
	__xtc_proc_kill_deliver(self);

	if (timeout_ns >= 0) {
		int64_t now;
		(void)__os_clock_mono(&now);
		deadline = now + timeout_ns;
	}

	/*
	 * Save-queue mark, local to THIS call: once the walk and the mailbox
	 * pull below have run, every envelope in the save queue has been
	 * tested against this call's predicate, so a resume after a park only
	 * needs to test what arrives in the mailbox.  It is deliberately not
	 * kept across calls: the predicate's meaning lives in *u, and callers
	 * (xtc_recv_correlate, svr.c) reuse one stack struct with a different
	 * value, so a mark keyed on the (match, u) pointers skipped envelopes
	 * the new value would have matched.  A receive mark the caller names
	 * (xtc_recv_mark) that is still current starts the walk at its
	 * position instead; a stale one is ignored, which costs a full walk
	 * and never skips a message.  Planted bug 76 (RMARK_LATE) starts
	 * after what has arrived by the time of the receive instead, which
	 * skips a reply that arrived between the mark and the receive.
	 */
	mark = NULL;
	if (rmark != 0 && rmark == self->rmark_id)
		mark = XTC_DST_BUG(XTC_DST_BUG_RMARK_LATE) ?
		    __mbox_to_saveq(self) :
		    self->rmark;

	for (;;) {
		struct envelope *prev = mark;
		/*
		 * Walk the save queue after the mark.  A receive with no
		 * filter (fo NULL: xtc_recv, xtc_recv_match) runs a loop of
		 * its own that only calls match: one loop testing fo per
		 * envelope made gcc schedule the walk worse, and it cost a
		 * 10,000-message xtc_recv_match walk 11%.
		 */
		link = (mark != NULL) ? &mark->next : &self->save_head;
		if (fo == NULL) {
			while ((e = *link) != NULL &&
			    !match(__env_payload(e), e->size, u)) {
				prev = e;
				link = &e->next;
			}
		} else {
			while ((e = *link) != NULL &&
			    !__env_match_opt(e, match, fo, u)) {
				prev = e;
				link = &e->next;
			}
		}
		if (e != NULL) {
			was_mark = self->rmark == e;
			__saveq_unlink(self, link, e, prev);
			from_save = 1;
			goto deliver;
		}

		/* Pull from mailbox; for each, match or move to save. */
		(void) __proc_mtx_lock(&self->mbox_lock);
		for (;;) {
			e = __mbox_pop_locked(self);
			if (e == NULL) {
				/*
				 * Mailbox empty.  If we are about to park, arm the
				 * waker HERE, under the same lock that confirmed
				 * empty.  A sender delivering after this point takes
				 * mbox_lock, sees waker_armed, and wakes us.  Arming
				 * AFTER releasing the lock (as before) left a window
				 * in which a cross-thread sender pushed a message and
				 * saw waker_armed == 0, firing no waker -- the
				 * receiver then parked on an already-delivered
				 * message and stalled to its timeout.  Benign on a
				 * single loop (no concurrent sender in the gap),
				 * fatal to throughput across loops.
				 *
				 * Populate recv_waker HERE too, under the SAME lock,
				 * immediately before waker_armed = 1.  The wake side
				 * (__mbox_deliver) reads waker_armed under mbox_lock
				 * and only then, after unlocking, reads recv_waker to
				 * fire it; writing recv_waker before setting the flag
				 * (both under the lock) makes the write happen-before
				 * that read (release on our unlock, acquire on the
				 * sender's lock), so there is no data race on
				 * recv_waker.  (recv_waker's value is always the same
				 * fixed self->task/loop, so the old lockless write was
				 * benign in VALUE, but it was still a C11 data race
				 * TSan rightly flagged.)
				 */
				if (timeout_ns != 0) {
					(void)xtc_task_waker(self->task,
					    &self->recv_waker);
					self->waker_armed = 1;
#if !XTC_DST_BUG(XTC_DST_BUG_FDONLY_STALE)
					self->waker_no_mail = 0;
#endif
					/* A stored wake has already been
					 * answered by the empty-mailbox check
					 * above; see the function header. */
#if !XTC_DST_BUG(XTC_DST_BUG_WAKE_NOCONSUME)
					self->wake_stored = 0;
#endif
				}
				(void) __proc_mtx_unlock(&self->mbox_lock);
				break;
			}
			(void) __proc_mtx_unlock(&self->mbox_lock);
			if (fo == NULL ? match(__env_payload(e), e->size, u) :
			                 __env_match_opt(e, match, fo, u))
				goto deliver;
			/* Append to save queue. */
			e->next = NULL;
			if (self->save_tail == NULL) self->save_head = self->save_tail = e;
			else { self->save_tail->next = e; self->save_tail = e; }
			xtc_atomic_fetch_add_size(&self->mbox_saved, 1,
			    xtc_mo_relaxed);
			(void) __proc_mtx_lock(&self->mbox_lock);
		}

		/* Everything in the save queue has now been tested. */
		mark = self->save_tail;

		/* Nothing to deliver.  Check timeout. */
		if (timeout_ns == 0) return XTC_E_AGAIN;

		if (deadline >= 0) {
			int64_t now;
			(void)__os_clock_mono(&now);
			if (now >= deadline) {
				/* Deadline reached: release any park timer we
				 * armed on a previous iteration before returning,
				 * or it leaks (the caller may not recv again).
				 * The drain frees a FIRED timer, but the wake
				 * that brought us here may have been a sender's
				 * poke, leaving the timer armed-but-unfired. */
				__xtc_task_cancel_park_timer(self->task);
				return XTC_E_TIMEDOUT;
			}
			/* Cancel any stale park timer before re-arming: a
			 * migratable fiber resumed (work-stolen / spuriously) on a
			 * different loop than it armed on would otherwise hit the
			 * park_on_timer INVAL reject and re-park trusting a timer on
			 * a loop it left -- the same stale-timer-across-migration
			 * strand fixed in xtc_proc_sleep and the sync.c timed waits.
			 * Cancel is a race-free flag; the owning loop reaps it. */
			__xtc_task_cancel_park_timer(self->task);
			(void)__xtc_task_park_on_timer_at(self->task, deadline);
		} else {
			/* Infinite wait: park until a sender's waker
			 * re-enqueues us, rather than busy-rescheduling and
			 * burning a core (and starving same-loop peers).
			 * waker_armed is set above under mbox_lock, so a
			 * delivery cannot be lost against this park. */
			self->task->park_requested = 1;
		}
		{
			/* xtc_tail SCHED: record the park, and on resume the
			 * park->run latency (the off-CPU-while-blocked signal
			 * that exposes lost/late wakeups and long stalls).  Gated
			 * on the source being enabled so a disabled tail is one
			 * branch and reads no clock -- keeping the sim recv path
			 * side-effect-free by default. */
			int __tail_sched = __xtc_tail_on(XTC_TAIL_SCHED);
			int64_t __park_ns = 0;
			if (__tail_sched) {
				__xtc_tail_emit(XTC_TAIL_SCHED,
				    XTC_TAIL_PARK_TASK, self->pid,
				    (uint64_t)(uintptr_t)self->task);
				__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_PARK,
				    self->pid, 0);
				(void)__os_clock_mono(&__park_ns);
			}
			__xtc_trace_causal(XTC_CAUSAL_PARK_MAILBOX, __func__);
			XTC_PROBE_FIBER_PARK((uintptr_t)self->task,
			    XTC_PROBE_PARK_MAILBOX, 0);
			xtc_yield();
			XTC_PROBE_FIBER_RESUME((uintptr_t)self->task,
			    XTC_PROBE_PARK_MAILBOX, 0);
			__xtc_trace_causal(XTC_CAUSAL_RESUME, __func__);
			if (__tail_sched) {
				int64_t __run_ns = 0;
				(void)__os_clock_mono(&__run_ns);
				__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_RUN,
				    self->pid,
				    (uint64_t)(__run_ns > __park_ns ?
				    __run_ns - __park_ns : 0));
			}
		}
		/*
		 * On resume we may have run inside another proc's fiber
		 * (which clobbered __current_proc).  Restore our pointer
		 * so post-yield code continues to see itself -- and verify
		 * `self` is still the running fiber's proc (it is, unless the
		 * entry re-anchor above could not tell; reanchor is a no-op
		 * then).
		 */
		__current_proc = self;
		prev_self = self;
		self = __proc_reanchor(self);
		/* A proc resumes on its own coroutine, so the re-anchor finds
		 * one and returns a proc.  NULL here is a broken invariant:
		 * fail-stop rather than go on with no proc. */
		if (self == NULL)
			abort();
		if (self != prev_self)
			mark = NULL;   /* a different proc's save queue */

		/* Re-check kill flag after yielding back; release the park
		 * timer first so an unwind leaves none behind. */
		if (xtc_atomic_load_i64(&self->kill_pending, xtc_mo_acquire) !=
		    0)
			__xtc_task_cancel_park_timer(self->task);
		__xtc_proc_kill_deliver(self);

		(void) __proc_mtx_lock(&self->mbox_lock);
		self->waker_armed = 0;
		(void) __proc_mtx_unlock(&self->mbox_lock);
	}

deliver:
	/* Cancel any pending recv timer.  Safe no-op if it never armed
	 * or has already fired.  Without this, a recv that was woken by
	 * the waker leaves a stale timer in the heap, keeping the loop
	 * alive until the deadline (a needless wait of up to timeout_ns). */
	__xtc_task_cancel_park_timer(self->task);
	/* A take made room: wake senders waiting for it.  Planted bug 48
	 * (ROOM_SAVEQ) skips it for a take from the save queue. */
	if (!from_save || !XTC_DST_BUG(XTC_DST_BUG_ROOM_SAVEQ))
		__room_check(self);
	{
		void *buf = NULL;
		if (e->ext != NULL) {
			/* A separate payload buffer (a large xtc_send, or any
			 * xtc_send_owned): hand it over as is, no copy.  It is a
			 * library-allocator block, as xtc_free requires. */
			buf = e->ext;
			e->ext = NULL;
		} else if (e->size > 0) {
			/* Handed to the caller as *out; the recv contract says free
			 * it with xtc_free (== __os_free == the installed alloc
			 * hook), so it MUST be __os_malloc'd or an embedder with a
			 * custom allocator hits a mismatched free. */
			if (__os_malloc(e->size, &buf) != XTC_OK) {
				__saveq_putback(self, e, from_save);
				if (was_mark)
					self->rmark = e;
				xtc_atomic_fetch_add_size(&self->mbox_saved, 1,
				    xtc_mo_relaxed);
				return XTC_E_NOMEM;
			}
			memcpy(buf, e->data, e->size);
		}
		*out = buf;
		*out_size = e->size;
		if (o != NULL && o->out_kind != NULL)
			*o->out_kind = __env_kind(e);
		if (o != NULL && o->out_from != NULL)
			*o->out_from = e->from;
		if (o != NULL && o->out_dtor != NULL)
			__env_dtor_take(e, o->out_dtor);
		/* Hand a carried descriptor to a receive that can own it, by
		 * detaching it from the envelope so the __env_free below does
		 * NOT close it.  Any other receive leaves out_fd NULL and the
		 * fd attached, and __env_free closes it. */
		if (o != NULL && o->out_fd != NULL &&
		    (e->flags & ENV_F_FD) != 0) {
			*o->out_fd = e->fd;
			e->flags &= ~(ENV_F_FD | ENV_F_FDSOCK);
			e->fd = -1;
		}
		/* Causal tracing: advance past the sender's stamp and record
		 * the receive, linking back to the send via `cause`. */
		if (XTC_UNLIKELY(__trace_active())) {
			uint64_t rs = __hlc_update(e->hlc);
			__trace_record(XTC_TRACE_RECV, self->pid, e->from, rs,
			    e->hlc, (uint32_t)e->size);
		}
		/* xtc_tail MSG source: record the receive (receiver pid, bytes). */
		__xtc_tail_emit(XTC_TAIL_MSG, XTC_TAIL_RECV, self->pid,
		    (uint64_t)e->size);
		XTC_PROBE_MSG_RECV(XTC_PROBE_PID_ID(self->pid),
		    XTC_PROBE_PID_GEN(self->pid), XTC_PROBE_PID_ID(e->from),
		    XTC_PROBE_PID_GEN(e->from), e->size);
		__env_free(e);
	}
	return XTC_OK;
}

/* PUBLIC: int xtc_recv __P((void **, size_t *, int64_t)); */
XTC_HOT
int
xtc_recv(void **out, size_t *out_size, int64_t timeout_ns)
{
	/* Wrapper around __do_recv with the always-match predicate.
	 * Annotated XTC_MUSTTAIL so the compiler emits a jmp, not a
	 * call+ret -- keeps the recv fast path single-frame. */
	return XTC_MUSTTAIL __do_recv(__match_first, NULL, NULL, out, out_size,
	    timeout_ns);
}

/* PUBLIC: int xtc_recv_match __P((xtc_match_fn, void *, void **, size_t *, int64_t)); */
int
xtc_recv_match(xtc_match_fn fn, void *u, void **out, size_t *out_size,
    int64_t timeout_ns)
{
	if (XTC_UNLIKELY(fn == NULL)) {
		if (__proc_reanchor(__current_proc) == NULL)
			return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_recv_match",
			    "PROC");
		return XTC_E_INVAL;
	}
	/* XTC_MUSTTAIL: delegate to __do_recv as a tail call. */
	return XTC_MUSTTAIL __do_recv(fn, u, NULL, out, out_size, timeout_ns);
}

/* See proc_int.h. */
int
__xtc_recv_match_sys(xtc_match_fn fn, void *u, void **out,
    size_t *out_size, int64_t timeout_ns)
{
	struct __recv_opt o = { .sys_only = 1 };

	if (fn == NULL)
		return XTC_E_INVAL;
	return __do_recv(fn, u, &o, out, out_size, timeout_ns);
}

/* See proc_int.h. */
int
__xtc_recv_match_kind(__xtc_match_kind_fn fn, void *u, void **out,
    size_t *out_size, int64_t timeout_ns)
{
	struct __recv_opt o = { .fmatch = fn };

	if (fn == NULL)
		return XTC_E_INVAL;
	return __do_recv(NULL, u, &o, out, out_size, timeout_ns);
}

/* See proc_int.h. */
int
__xtc_recv_dtor(void **out, size_t *out_size, struct __xtc_dtor_take *t,
    int64_t timeout_ns)
{
	struct __recv_opt o = { .out_dtor = t };

	if (t == NULL)
		return XTC_E_INVAL;
	memset(t, 0, sizeof *t);
	o.out_kind = &t->kind;
	o.out_from = &t->from;
	return __do_recv(__match_first, NULL, &o, out, out_size, timeout_ns);
}

/* See proc_int.h. */
int
__xtc_recv_kind(void **out, size_t *out_size, int *out_kind, int *out_fd,
    int64_t timeout_ns)
{
	struct __recv_opt o = { .out_kind = out_kind, .out_fd = out_fd };

	if (out_kind == NULL)
		return XTC_E_INVAL;
	*out_kind = XTC_MK_APP;
	if (out_fd != NULL)
		*out_fd = -1;
	return __do_recv(__match_first, NULL, &o, out, out_size, timeout_ns);
}

/* PUBLIC: int xtc_recv_mark __P((uint64_t *)); */
int
xtc_recv_mark(uint64_t *out_mark)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);

	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_recv_mark", "PROC");
	if (out_mark == NULL)
		return XTC_E_INVAL;
	self->rmark = __mbox_to_saveq(self);
	self->rmark_id =
	    xtc_atomic_fetch_add_u64(&__rmark_seq, 1, xtc_mo_relaxed) + 1;
	*out_mark = self->rmark_id;
	return XTC_OK;
}

/* xtc_recv_match_info's predicate, its cookie, and the envelope it is
 * shown (set by the receive core through __recv_opt.testing). */
struct __ex_match {
	xtc_match_info_fn fn;
	void *u;
	const struct envelope *env;
};

/* xtc_recv_match_info's adapter: the caller's predicate, shown the
 * envelope as an xtc_msg_info_t.  A NULL fn takes the first message.
 * The fd is reported as -1 here even for a message that carries one: a
 * predicate may decline the message, so it never owns the fd, and the
 * take reports the real value through out_info (see xtc_msg_info_t.fd). */
static int
__match_ex(const void *data, size_t size, int kind, void *u)
{
	const struct __ex_match *x = u;
	xtc_msg_info_t mi;

	if (x->fn == NULL)
		return 1;
	mi.size = sizeof mi;
	mi.from = x->env->from;
	mi.flags = kind == XTC_MK_SYS ? XTC_MSG_SYS : 0;
	mi.data = data;
	mi.data_size = size;
	mi.fd = -1;
	return x->fn(&mi, x->u);
}

/* PUBLIC: int xtc_recv_match_info __P((uint64_t, xtc_match_info_fn, void *, void **, size_t *, xtc_msg_info_t *, int64_t)); */
int
xtc_recv_match_info(uint64_t mark, xtc_match_info_fn fn, void *u, void **out,
    size_t *out_size, xtc_msg_info_t *out_info, int64_t timeout_ns)
{
	struct __ex_match x;
	xtc_msg_info_t mi;
	xtc_pid_t from = XTC_PID_NONE;
	int kind = XTC_MK_APP, fd = -1, rc;
	struct __recv_opt o = { .fmatch = __match_ex,
		.rmark = mark,
		.out_kind = &kind,
		.out_from = &from,
		.testing = &x.env };

	if (__proc_reanchor(__current_proc) == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_recv_match_info",
		    "PROC");
	if (out_info != NULL && !__XTC_SIZED_OUT_OK(out_info))
		return XTC_E_INVAL;
	/*
	 * The ownership rule (2.5, report 27): this receive takes over a
	 * carried descriptor only when the caller gave an out_info big enough
	 * to be TOLD about it.  An older caller's 48-byte out_info, or none
	 * at all, leaves out_fd NULL, and the take closes the fd instead of
	 * handing it to a caller that cannot see it.
	 */
	if (out_info != NULL && (XTC_FIELD_OK(out_info, fd) ||
	    /* Planted bug 195 (FDPASS_NARROW_OWNS): hand the descriptor to a
	     * caller whose out_info has no field to report it in. */
	    XTC_DST_BUG(XTC_DST_BUG_FDPASS_NARROW_OWNS)))
		o.out_fd = &fd;
	x.fn = fn;
	x.u = u;
	rc = __do_recv(NULL, &x, &o, out, out_size, timeout_ns);
	if (rc == XTC_OK && out_info != NULL) {
		memset(&mi, 0, sizeof mi);
		mi.size = sizeof mi;
		mi.from = from;
		mi.flags = kind == XTC_MK_SYS ? XTC_MSG_SYS : 0;
		mi.fd = fd;
		(void)__xtc_sized_out(out_info, &mi, sizeof mi);
	}
	return rc;
}

/* Predicate context for xtc_recv_correlate. */
struct corr_ctx {
	const unsigned char *corr;
	size_t               corr_size;
};

static int
__corr_match(const void *data, size_t size, void *u)
{
	struct corr_ctx *c = u;
	if (c == NULL || size < c->corr_size) return 0;
	return memcmp(data, c->corr, c->corr_size) == 0;
}

/* PUBLIC: int xtc_recv_correlate __P((const void *, size_t, int, xtc_msg_t *, int *, int64_t)); */
int
xtc_recv_correlate(const void *corr_value, size_t corr_size,
                   int n_expected, xtc_msg_t *out_msgs,
                   int *out_n, int64_t timeout_ns)
{
	struct corr_ctx ctx;
	int64_t deadline = -1;
	int collected = 0;
	int rc = XTC_OK;

	if (corr_value == NULL || corr_size == 0 ||
	    n_expected <= 0 || out_msgs == NULL || out_n == NULL)
		return XTC_E_INVAL;

	ctx.corr = (const unsigned char *)corr_value;
	ctx.corr_size = corr_size;
	*out_n = 0;

	if (timeout_ns >= 0) {
		int64_t now;
		(void)__os_clock_mono(&now);
		deadline = now + timeout_ns;
	}

	while (collected < n_expected) {
		int64_t per_call_to = -1;
		/* A reply already queued is collected even when the deadline
		 * has passed: an expired deadline only stops the wait, so a
		 * timeout of 0 polls the mailbox instead of returning empty. */
		if (deadline >= 0) {
			int64_t now;
			(void)__os_clock_mono(&now);
			per_call_to = now >= deadline ? 0 : deadline - now;
		}
		rc = __do_recv(__corr_match, &ctx, NULL,
		    &out_msgs[collected].data, &out_msgs[collected].size,
		    per_call_to);
		if (rc == XTC_OK) {
			collected++;
		} else {
			/* The run-out or another error: stop. */
			break;
		}
	}

	*out_n = collected;
	if (collected == n_expected)
		return XTC_OK;
	/* Past the deadline the last receive polled (per_call_to 0), and
	 * its "nothing now" is this call's run-out. */
	if (rc == XTC_E_AGAIN && timeout_ns != 0)
		rc = XTC_E_TIMEDOUT;
	return rc;
}

#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>   /* F_GETFD: wait_fd's closed-fd probe */
#endif

/* PUBLIC: int xtc_proc_wait_fd __P((int, uint32_t, int64_t, uint32_t *)); */
/* Disarm the recv waker wait_fd armed before its fd/timer registration.
 * Used by the registration-failure paths, which return WITHOUT parking:
 * leaving waker_armed set there would advertise a park the proc is not
 * in, so a later send would fire a waker for a fiber that is running.
 * A wake that landed in the window was DELIVERED rather than stored (the
 * waker was armed), so wake_stored cannot be set here -- clear it with
 * its partner anyway, so the pair stays written together. */
static void
__wait_fd_disarm_waker(struct xtc_proc *self)
{
	(void) __proc_mtx_lock(&self->mbox_lock);
	self->waker_armed = 0;
	self->wake_stored = 0;
	(void) __proc_mtx_unlock(&self->mbox_lock);
}

/* 1 iff fd is not an open descriptor (wait_fd's closed-fd verdict).
 * Called only when a registration failed or a park ended in an error or
 * a timeout, never on the common park. */
static int
__wait_fd_closed(int fd)
{
#if !defined(_WIN32)
	return fcntl(fd, F_GETFD) == -1 && errno == EBADF; /* XTC_BLOCKING_OK: fd validity probe */
#else
	(void)fd;
	return 0;
#endif
}

int
xtc_proc_wait_fd(int fd, uint32_t interest, int64_t timeout_ns,
                 uint32_t *out_revents)
{
	struct xtc_proc *self = __current_proc;
	uint32_t revents;
	int had_timer = 0;
	int had_fd = 0;
	xtc_loop_t *wl = NULL;   /* the loop this fiber runs on (not its home) */
	int tail_sched = 0;      /* xtc_tail SCHED enabled? (gates the clock) */
	int64_t park_ns = 0;     /* park instant, for the park->run latency */
	int64_t kp_gap = 0;      /* kill latched in the check/arm window */
	int fd_only = (interest & XTC_WAIT_FD_ONLY) != 0;

	interest &= ~XTC_WAIT_FD_ONLY;
	if (out_revents == NULL || fd < 0 || interest == 0) return XTC_E_INVAL;
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_wait_fd", "PROC");

	/*
	 * Re-anchor onto the fiber that is ACTUALLY RUNNING.
	 *
	 * __current_proc is a thread-local restored by
	 * __xtc_fiber_ctx_restore from whatever this fiber saved on its last
	 * yield.  Under the multi-loop executor that value can name a
	 * DIFFERENT proc than the fiber now executing, and then everything
	 * below acts on the wrong task: we would register ANOTHER fiber's
	 * task as the readiness tag, and the park_fd store below would
	 * DISPLACE that fiber's still-live registration -- orphaning it in
	 * this loop's registry.  On a backend with a userspace fd registry
	 * (kqueue) each orphan leaves one more loop watching that open file,
	 * so several loops race to dispatch its readiness to their own tag,
	 * waking a task that is not the parker.  Measured on FreeBSD: the
	 * displaced-registration count equalled the leaked-registration
	 * count one for one (~700 per run), leaving 107 of 117 live fds
	 * registered in more than one of 12 kqueues, and the real parker
	 * stranded on a completion whose result was already published.
	 *
	 * __xtc_current_task() is not carried across a yield: the loop
	 * rebinds it on every step, on the running thread, from the task it
	 * is about to run.  So when the two disagree, the task is right and
	 * the thread-local is stale.  Recover the proc from the running
	 * fiber and re-anchor __current_proc, so this call AND the ctx_save
	 * on the yield below both see the right proc.
	 */
	self = __proc_reanchor(self);

	*out_revents = 0;

	/* Check kill-pending up front (same convention as xtc_recv). */
	__xtc_proc_kill_deliver(self);

	/* Fast path: if a message is already queued or the fd is already
	 * ready, just return without yielding.  We can answer the mailbox
	 * question without an actual recv call by peeking the queue.
	 *
	 * BUG 4: this observation and the waker arming used to sit in two
	 * SEPARATE lock holds, with the fd/timer registration in between.
	 * Send and kill only wake a proc when they find waker_armed set (they
	 * read it under mbox_lock -- see __mbox_deliver and xtc_exit_pid), so a
	 * foreign sender or killer acting in that gap pushed its message /
	 * latched its kill, saw waker_armed == 0, fired NOTHING, and then we
	 * parked on the already-pending event.  With an unreadable fd and
	 * timeout_ns < 0 there was no other wake source: the proc parked
	 * FOREVER.  MEASURED with an injection point held open in the gap: both
	 * a send and an xtc_exit_pid into the window hung the victim (never
	 * returned from wait_fd, 15s timeout) on epoll.
	 *
	 * The correct pattern is already in this file -- __do_recv couples its
	 * empty-mailbox observation and its waker arming under ONE mbox_lock
	 * hold, for exactly this reason.  Do the same here, and read
	 * kill_pending under that same hold so the kill half is covered too.
	 * That makes the two orders exhaustive and both safe:
	 *   - sender/killer takes mbox_lock BEFORE us: its message is in the
	 *     mailbox, or its kill_pending store (release, sequenced before its
	 *     own lock acquire) is visible to our read under the lock -- either
	 *     way we observe it here and never park on it.
	 *   - sender/killer takes mbox_lock AFTER us: it finds waker_armed == 1
	 *     and fires the waker.  We have not yielded yet, so that wake finds
	 *     the task RUNNING, loses the PARKED->SCHEDULED CAS, and latches
	 *     wake_pending -- which the loop's PENDING verdict consumes to
	 *     re-schedule instead of parking (src/evt/task.c, src/evt/loop.c).
	 * There is no third order, so no lost wake.
	 *
	 * wake_revents is cleared BEFORE the waker is armed, so a wake that
	 * lands in this window keeps its cause bits instead of having them
	 * zeroed out from under it.
	 */
	xtc_atomic_store_u32(&self->task->wake_revents, 0, xtc_mo_relaxed);

	(void) __proc_mtx_lock(&self->mbox_lock);
	if (!fd_only && (self->mbox_n > 0 || self->save_head != NULL)) {
		*out_revents |= XTC_WAIT_MAILBOX;
	} else if (self->wake_stored) {
		/* A stored xtc_proc_wake: consume it and report it, WITHOUT
		 * parking.  Unlike recv, this call cannot re-check the
		 * caller's condition for them -- it is an fd plus whatever
		 * embedder latch the waker just made true -- so swallowing
		 * the wake here would reintroduce exactly the lost wake the
		 * store exists to prevent.  A mail-blind wait consumes it
		 * too: the contract already says xtc_proc_wake ends one. */
#if !XTC_DST_BUG(XTC_DST_BUG_WAKE_NOCONSUME)
		self->wake_stored = 0;
#endif
		*out_revents |= XTC_WAIT_WAKE;
	} else {
		/* Populate recv_waker + set waker_armed together under
		 * mbox_lock so the cross-thread wake (which reads waker_armed
		 * under this lock, then reads recv_waker after unlocking) sees
		 * a fully-written recv_waker with no data race -- see the
		 * matching note in __do_recv's park point.  A mail-blind wait
		 * arms the same waker, which a kill and xtc_proc_wake still
		 * fire and a delivery does not (__mbox_deliver_locked). */
		(void)xtc_task_waker(self->task, &self->recv_waker);
		self->waker_armed = 1;
		self->waker_no_mail = fd_only;
		kp_gap =
		    xtc_atomic_load_i64(&self->kill_pending, xtc_mo_acquire);
	}
	(void) __proc_mtx_unlock(&self->mbox_lock);
	/*
	 * Test hook for the coupling above.  A test attaches here and holds
	 * this loop thread while a FOREIGN thread sends / kills, so the race
	 * this function must survive is driven deterministically instead of
	 * being hoped for: by the time control reaches this point the mailbox
	 * has been checked AND the waker armed, so the foreign wake must find
	 * waker_armed set.  Positioned exactly where the pre-fix gap was (the
	 * mailbox check had happened, the arming had not), so the SAME hook
	 * placed in the pre-fix source parks forever -- which is how
	 * test/m8/test_proc.c's wait_fd_mailbox_wake_not_lost was shown to
	 * fail without the fix.  A no-op with nothing attached (one relaxed
	 * atomic load); see xtc_inject.h.
	 */
	XTC_INJECTION_POINT("proc.wait_fd.armed");
	/* Either fast path returns WITHOUT parking, so neither armed the
	 * waker and neither needs the disarm.  A kill latched meanwhile is
	 * not lost: it is delivered at the caller's next delivery point,
	 * exactly as the mailbox fast path has always left it. */
	if (*out_revents & (XTC_WAIT_MAILBOX | XTC_WAIT_WAKE)) return XTC_OK;

	/*
	 * A kill latched in the window above (or just before it) -- act on it
	 * now rather than parking on it.  Must be outside mbox_lock: this
	 * unwinds via xtc_exit_self's longjmp when unmasked.  Leaving
	 * waker_armed set across that unwind is harmless: p->alive is cleared
	 * before the exit path runs, and every wake source (__mbox_deliver,
	 * xtc_exit_pid, xtc_proc_wake) rejects a !alive proc before it ever
	 * reads waker_armed, while in the brief still-alive window the task is
	 * live and a wake on a RUNNING/DONE task is a documented no-op.
	 * When the kill is MASKED this returns normally, and we park with the
	 * waker already armed -- which is why the arming above is
	 * unconditional.
	 */
	if (kp_gap != 0)
		__xtc_proc_kill_deliver(self);   /* may not return */

	/* Slow path: the recv waker is armed; register the fd, optionally
	 * arm a timeout timer, then yield.  We bypass
	 * xtc_task_park_on_fd / _on_timer because those wrappers reject
	 * having both set; for wait_fd we need fd + timer + waker
	 * simultaneously. */

	/*
	 * Register on the loop this fiber is RUNNING on, not its home loop.
	 * Under the multi-loop executor a proc can run stolen on another
	 * loop, and self->task->loop is the (fixed) home loop; submitting to
	 * its io_uring ring from this thread would race that ring's single
	 * producer and silently drop the POLL_ADD -- a lost wakeup.  The
	 * completion is reaped + dispatched on this same loop, which deletes
	 * park_fd before waking, so the post-yield cleanup never touches
	 * another thread's ring either. */
	wl = __xtc_current_loop != NULL ? __xtc_current_loop : self->task->loop;

	{
		int reg_rc;
		/*
		 * A CLOSED fd is a caller bug; report it as one.  Backends
		 * disagree on it: epoll refuses the add (EBADF, which surfaced
		 * as XTC_E_INTERNAL), io_uring accepts the POLL_ADD and then
		 * completes it with an error CQE (XTC_E_TIMEDOUT + TIMEOUT when
		 * the deadline won the race, else XTC_OK + XTC_IO_ERR), and
		 * select would fail its whole poll set.  None of those says
		 * "bad fd".  The fcntl probe used to run before EVERY
		 * registration: one extra system call per park, on the hot path
		 * of every socket server (1 of rexis's 7 per request).  A
		 * readiness backend reports a closed fd at registration (epoll's
		 * EBADF) or in its readiness (POLLNVAL, select's EBADF); io_uring
		 * accepts the POLL_ADD and fails it, so the error surfaces as an
		 * XTC_IO_ERR wake or -- with a timeout racing it -- a timeout.
		 * Only those outcomes are probed now (__wait_fd_closed below);
		 * the common park pays nothing.  Windows fds here are SOCKETs,
		 * which fcntl cannot probe.
		 */
		reg_rc = xtc_io_reg_fd(wl->io, fd, interest, self->task);
		if (reg_rc != XTC_OK && __wait_fd_closed(fd)) {
			__wait_fd_disarm_waker(self);
			return XTC_E_INVAL;
		}
		if (reg_rc != XTC_OK) {
			/* The waker was armed above (before this registration),
			 * so it must be disarmed on every path that returns
			 * WITHOUT parking -- otherwise the proc advertises a
			 * park it is not in. */
			__wait_fd_disarm_waker(self);
			/*
			 * PROPAGATE THE REAL CAUSE.  This used to flatten every
			 * failure to XTC_E_INTERNAL, which told the caller only
			 * "invariant violation" for causes that are not equal:
			 * a bad fd/interest or a duplicate registration held by
			 * another waiter (XTC_E_INVAL) is an integration error
			 * the caller can act on, while XTC_E_NOMEM /
			 * XTC_E_RESOURCE are resource pressure and XTC_E_NOSYS
			 * is a platform limit.  A consumer that cannot tell
			 * them apart cannot choose between failing the
			 * operation, backing off, and treating it as a bug --
			 * and a consumer that mapped the opaque -6 onto
			 * "spurious wake" retried it forever, which is how a
			 * hard error became a livelock rather than a failure.
			 *
			 * Reserve XTC_E_INTERNAL for an rc we genuinely do not
			 * expect here, so it keeps meaning "a libxtc invariant
			 * broke" instead of "something went wrong".
			 */
			if (reg_rc == XTC_E_INVAL || reg_rc == XTC_E_NOMEM ||
			    reg_rc == XTC_E_NOSYS || reg_rc == XTC_E_RESOURCE)
				return reg_rc;
			return XTC_E_INTERNAL;
		}
	}
	/* park_io first; the release-store publishes it. */
	xtc_atomic_store_ptr(&self->task->park_io, wl->io, xtc_mo_relaxed);
	xtc_atomic_store_i64(&self->task->park_fd, __park_tok(self->task, fd),
	    xtc_mo_release);
	had_fd = 1;

	if (timeout_ns >= 0) {
		/* Inline timer registration matching xtc_task_park_on_timer
		 * but without the mutual-exclusion check. */
		xtc_timer_t *t = NULL;
		int64_t now_ns = 0;
		int trc = __os_calloc(1, sizeof(*t), (void **)&t);
		if (trc != XTC_OK || t == NULL ||
		    __os_clock_mono(&now_ns) != XTC_OK) {
			if (t) __os_free(t);
			(void)xtc_io_del_fd(wl->io, fd);
			xtc_atomic_store_i64(&self->task->park_fd,
			    __PARK_TOK_NONE, xtc_mo_relaxed);
			xtc_atomic_store_ptr(&self->task->park_io, NULL,
			    xtc_mo_relaxed);
			__wait_fd_disarm_waker(self);
			return XTC_E_INTERNAL;
		}
		t->deadline_ns = now_ns + timeout_ns;
		t->cb = NULL;
		t->user = NULL;
		t->waiter = self->task;
		t->heap_idx = -1;
		xtc_atomic_store_i32(&t->cancelled, 0, xtc_mo_seq_cst);
		xtc_atomic_store_i32(&t->fired, 0, xtc_mo_seq_cst);
		t->from_slab = 0;
		xtc_atomic_store_i32(&t->refs, 2,
		    xtc_mo_relaxed); /* heap + park_timer slot */
		t->loop = wl;
		if (__xtc_timer_heap_push(wl, t) != XTC_OK) {
			__os_free(t);
			(void)xtc_io_del_fd(wl->io, fd);
			xtc_atomic_store_i64(&self->task->park_fd,
			    __PARK_TOK_NONE, xtc_mo_relaxed);
			xtc_atomic_store_ptr(&self->task->park_io, NULL,
			    xtc_mo_relaxed);
			__wait_fd_disarm_waker(self);
			return XTC_E_INTERNAL;
		}
		/* Refcounted park timer: not spliced onto all_timers (see
		 * xtc_task_park_on_timer); the heap and the park_timer slot are
		 * its two owners and the last to release frees it. */
		xtc_atomic_store_ptr(&self->task->park_timer, t,
		    xtc_mo_relaxed);
		had_timer = 1;
	}

	/*
	 * xtc_tail SCHED: record the readiness park and, on resume, the
	 * park->run latency.  This is the fd-readiness off-CPU window, and it
	 * is the one a consumer chasing a strand most often lands on: every
	 * xtc_net accept/read/write, xtc_blocking_run's completion pipe, the
	 * osproc pidfd reap, the tnt connector and xtc_accel_wait_fence all
	 * park HERE.  Without the hook, a fiber stranded on an fd produced NO
	 * park/run events at all -- xtc-procs would show it as park=fd while
	 * the tail timeline stayed empty, which is exactly the ambiguity the
	 * PARK/RUN pair exists to remove.
	 *
	 * PARK detail = the fd, so a timeline can be joined against the
	 * xtc-procs park_fd column and against the fd in an strace/ss dump.
	 * RUN detail = the park->run latency in ns (the kind's fixed meaning).
	 *
	 * Gated on the source being enabled: a disabled tail is one relaxed
	 * load + branch and reads NO clock.  That gate is not merely about
	 * cost -- xtc_proc_wait_fd is sim-reachable (io_sim.c), and an
	 * unconditional real-clock read on a sim-reachable path is a
	 * determinism-guard violation.
	 */
	tail_sched = __xtc_tail_on(XTC_TAIL_SCHED);
	if (tail_sched) {
		/* PARK_TASK carries the task pointer (the XTC_TAIL_WAKE join
		 * key); PARK keeps the fd in detail.  See XTC_TAIL_PARK_TASK
		 * in xtc_tail.h for why both are needed. */
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_PARK_TASK, self->pid,
		    (uint64_t)(uintptr_t)self->task);
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_PARK, self->pid,
		    (uint64_t)(uint32_t)fd);
		(void)__os_clock_mono(&park_ns);
	}
	__xtc_trace_causal(XTC_CAUSAL_PARK_FD, __func__);
	/*
	 * BUG 1 (cancellation bypassed the park cleanup below).
	 *
	 * Every xtc_yield RESUME runs the kill hook (__xtc_proc_kill_check ->
	 * __xtc_proc_kill_deliver, installed in coro_uctx.c's universal resume
	 * point).  With the mask at 0 an unmasked pending kill unwinds THERE,
	 * via xtc_exit_self's longjmp -- i.e. INSIDE xtc_yield, before a single
	 * statement of the cleanup below runs.  The fd stayed registered on
	 * wl->io with a dead task as its tag, and the timeout timer stayed in
	 * wl's heap.  Proc exit does NOT cover either: __run_proc_at_exit runs
	 * the recovery registry and the at-exit hooks, neither of which knows
	 * about scheduler park state.  MEASURED (fresh epoll build): after one
	 * killed waiter, the NEXT waiter on the same fd got XTC_E_INTERNAL
	 * (-6) from xtc_io_reg_fd's duplicate rejection instead of its timeout.
	 *
	 * Cleanup cannot simply be moved before the unwind point -- the unwind
	 * point is inside xtc_yield itself.  So MASK the park: with the mask
	 * raised, the resume hook LATCHES the kill into mask_deferred and
	 * returns normally (__xtc_proc_kill_deliver's mask_depth > 0 branch),
	 * the cleanup below runs to completion, and __mask_drain at the very
	 * end honors the latched kill.  This is exactly what the mask is for:
	 * "a resource acquired in a masked region can still register its
	 * release" (xtc_proc.h), the fd registration and the timer BEING that
	 * resource.
	 *
	 * The mask does NOT make a wedged waiter unkillable, which man
	 * xtc_proc.3 warns against: the masked region is this bounded,
	 * non-looping cleanup tail, never the app's wait.  The kill still ends
	 * the park (xtc_exit_pid fires the recv waker), the fiber still exits,
	 * and the window has no park, no loop, and no user code -- so the
	 * DEFERRED report a supervisor sees cannot persist.
	 */
	__mask_depth_inc(self);
	XTC_PROBE_FIBER_PARK((uintptr_t)self->task, XTC_PROBE_PARK_FD,
	    (uintptr_t)fd);
	xtc_yield();
	/* Restore __current_proc -- another fiber may have clobbered it. */
	__current_proc = self;
	XTC_PROBE_FIBER_RESUME((uintptr_t)self->task, XTC_PROBE_PARK_FD,
	    (uintptr_t)fd);
	__xtc_trace_causal(XTC_CAUSAL_RESUME, __func__);
	if (tail_sched) {
		int64_t run_ns = 0;
		(void)__os_clock_mono(&run_ns);
		__xtc_tail_emit(XTC_TAIL_SCHED, XTC_TAIL_RUN, self->pid,
		    (uint64_t)(run_ns > park_ns ? run_ns - park_ns : 0));
	}

	(void) __proc_mtx_lock(&self->mbox_lock);
	self->waker_armed = 0;
	(void) __proc_mtx_unlock(&self->mbox_lock);

	/* NOTE: no __xtc_proc_kill_deliver here.  We are still inside the
	 * mask raised before the yield, so a pending kill is already latched
	 * in mask_deferred and delivering it here would only re-latch it.  The
	 * kill is honored by the __mask_drain below, AFTER the park resources
	 * are released -- that ordering is the whole point of the mask. */

	/* Sample wake_revents.  The dispatcher / mbox_deliver / timer cb
	 * have set the bits we care about. */
	revents =
	    xtc_atomic_load_u32(&self->task->wake_revents, xtc_mo_relaxed);
	xtc_atomic_store_u32(&self->task->wake_revents, 0, xtc_mo_relaxed);

	/* Cleanup: unregister fd if still parked, cancel timer.  Use wl (the
	 * loop we registered on), not the home loop.  If this fiber was woken
	 * via a NON-fd path (timeout / xtc_proc_wake / mailbox -- which do
	 * not clear park_fd, unlike the fd-completion dispatch) and then
	 * work-stolen, it is now resuming on a DIFFERENT OS thread than wl's
	 * owner.  Calling xtc_io_del_fd on wl->io from here would race wl's
	 * single-owner fd registry AND its single-producer SQ ring (the
	 * native-path concurrent-commit collapse, TSan-caught 2026-08-30).
	 * When we have migrated off wl, defer the unregister to wl's owning
	 * thread; when still on wl (the common case), do it directly. */
	/* CLAIM the registration -- a peer loop's dispatch races this cleanup,
	 * and a test-then-use read leaked it when dispatch cleared the field
	 * in between (see park_fd in loop_int.h). */
	{
		int64_t claimed_tok =
		    xtc_atomic_exchange_i64(&self->task->park_fd,
		        __PARK_TOK_NONE, xtc_mo_acq_rel);
		xtc_io_t *claimed_io =
		    xtc_atomic_load_ptr(&self->task->park_io, xtc_mo_relaxed);
		xtc_atomic_store_ptr(&self->task->park_io, NULL,
		    xtc_mo_relaxed);
		if (claimed_tok != __PARK_TOK_NONE) {
			extern int __xtc_io_defer_del_fd(xtc_io_t *, int);
			(void)
			    had_fd; /* documents intent: an fd was registered */
			/*
			 * ALWAYS route the unregister through
			 * __xtc_io_defer_del_fd, never inline, and never gate
			 * it on a loop-identity test here. The only thread that
			 * may touch wl->io's fd registry + SQ ring is wl's own
			 * poll thread (TSan showed one io mutated inline from 6
			 * distinct threads before this routed through the defer
			 * path), and the AUTHORITATIVE owner test is the one
			 * inside the helper: pthread_equal(pthread_self(),
			 * io->owner_tid) against an eagerly-recorded owner_tid.
			 * It dels inline when we really are the owner -- which
			 * it MUST, because deferring a same- thread del would
			 * leave the stale registration in io->fds and make the
			 * immediate re-register fail as a duplicate -- and
			 * queues + nudges otherwise.  Do not second-guess that
			 * here.
			 *
			 * Specifically, do NOT substitute "__xtc_current_loop
			 * == wl" for it.  A loop identity is not a thread
			 * identity: the binding is a plain thread-local rebound
			 * by whichever loop a thread steps (loop.c,
			 * __xtc_loop_step_once), not state carried by the coro.
			 * And wl was latched BEFORE the park, so after a
			 * work-steal migration comparing it answers the wrong
			 * question entirely. Thread identity is the only sound
			 * basis for "may I touch this ring", which is why the
			 * helper uses pthread_equal.
			 *
			 * For a backend whose registry is kernel-synchronized
			 * (epoll) the defer is a safe passthrough. */
			(void)__xtc_io_defer_del_fd(claimed_io != NULL ?
			        claimed_io :
			        wl->io,
			    __park_tok_fd(claimed_tok));
		}
	}
	if (had_timer) {
		/*
		 * Exchange the slot to NULL and release the slot reference; the
		 * heap holds the other, so the last releaser frees it.  Same
		 * shape as __xtc_task_cancel_park_timer.
		 */
		xtc_timer_t *pt =
		    xtc_atomic_exchange_ptr(&self->task->park_timer, NULL,
		        xtc_mo_relaxed);
		if (pt != NULL) {
			(void)xtc_timer_cancel(pt);
			__xtc_timer_park_release(pt);
		}
	}

	/* Check the mailbox again -- a message may have arrived without
	 * tripping the waker race-window.  A mail-blind wait reports no
	 * mail: the bit would turn its timeout into an XTC_OK. */
	(void) __proc_mtx_lock(&self->mbox_lock);
	if (!fd_only && (self->mbox_n > 0 || self->save_head != NULL)) {
		revents |= XTC_WAIT_MAILBOX;
	}
	(void) __proc_mtx_unlock(&self->mbox_lock);

	*out_revents = revents;

	/*
	 * Park resources are all released now: drop the mask raised before the
	 * yield and honor a kill that landed during the park.  __mask_drain
	 * does NOT return when one was latched (it unwinds via xtc_exit_self),
	 * so this is the LAST statement that may not complete -- by design,
	 * since everything above it is the cleanup the kill used to skip.
	 * Also deliver a kill that arrived after the latch window (the drain
	 * only consults mask_deferred), which is the re-check the pre-fix code
	 * did right after the yield.
	 */
	__mask_depth_dec(self);
	__mask_drain(self);            /* may not return */
	__xtc_proc_kill_deliver(self); /* may not return */

	/*
	 * Decide return code: XTC_E_TIMEDOUT means the DEADLINE EXPIRED and
	 * nothing else fired, so it is gated on the TIMEOUT BIT actually
	 * being set -- not merely on a timeout having been SUPPLIED.
	 *
	 * The old test was `no non-timeout bits && timeout_ns >= 0`, which
	 * reported XTC_E_AGAIN for every wake that sets no revents bit at
	 * all, the commonest being xtc_proc_wake (which deliberately asserts
	 * NO cause -- see the comment there -- so the woken proc re-evaluates
	 * its own condition).  A 1s wait explicitly woken at 10ms returned
	 * XTC_E_AGAIN with revents == 0, and a consumer that reads
	 * XTC_E_AGAIN as "my deadline expired" then abandoned the wait ~990ms
	 * early.  The header contract (xtc_proc.h) is explicit: XTC_OK on a
	 * non-timeout wakeup, XTC_E_TIMEDOUT only when "timeout fired with
	 * nothing else" and *out_revents carries XTC_WAIT_TIMEOUT.
	 *
	 * A bit-less wake now returns XTC_OK with *out_revents == 0, which is
	 * exactly what a timeout_ns < 0 wait has always returned for the same
	 * event, so every caller already had to re-check its own condition on
	 * XTC_OK.  timeout_ns is no longer consulted: the timer fire is the
	 * only producer of XTC_WAIT_TIMEOUT, so the bit implies one was armed.
	 */
	/* A closed fd that the backend accepted (io_uring) ends the park in
	 * an error or, when the deadline won the race, a timeout: report it
	 * as the caller bug it is, with no revents (see the registration). */
	if ((revents & (XTC_IO_ERR | XTC_WAIT_TIMEOUT)) != 0 &&
	    (revents & XTC_WAIT_MAILBOX) == 0 && __wait_fd_closed(fd)) {
		*out_revents = 0;
		return XTC_E_INVAL;
	}
	/* XTC_NOWAIT found nothing: "would block now", not a run-out. */
	if (revents == (uint32_t)XTC_WAIT_TIMEOUT)
		return timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
	return XTC_OK;
}

/* ---------- waits for any fiber: a proc or a coroutine ---------- */

/*
 * Park the calling coroutine (a fiber with no proc) until fd is ready
 * for interest or timeout_ns passes (< 0: no limit).  The task-level
 * half of xtc_proc_wait_fd: no mailbox, no kill, no wake to consume, so
 * the only wake sources are the fd and the timer.  XTC_OK when the fd
 * fired, XTC_E_TIMEDOUT at the timeout (XTC_E_AGAIN for a timeout of 0),
 * or the registration's error.
 *
 * Registers on the loop the coroutine runs on.  A coroutine is pinned
 * (xtc_coro_spawn), so it resumes there; the claim on park_fd decides
 * which of this cleanup and the dispatch removes the registration, and
 * the removal goes through __xtc_io_defer_del_fd as xtc_proc_wait_fd's
 * does.
 */
extern int __xtc_io_defer_del_fd(xtc_io_t *, int);

static int
__coro_wait_fd(xtc_task_t *t, int fd, uint32_t interest, int64_t timeout_ns)
{
	xtc_loop_t *wl = __xtc_current_loop != NULL ? __xtc_current_loop :
	                                              t->loop;
	uint32_t revents;
	int64_t tok, now = 0;
	int rc;

	xtc_atomic_store_u32(&t->wake_revents, 0, xtc_mo_relaxed);
	/* The timer first: __xtc_task_park_on_timer_at refuses a task that
	 * already has an fd park, and the fd is registered by hand below. */
	if (timeout_ns >= 0) {
		(void)__os_clock_mono(&now);
		if ((rc = __xtc_task_park_on_timer_at(t, now + timeout_ns)) !=
		    XTC_OK)
			return rc;
	}
	if ((rc = xtc_io_reg_fd(wl->io, fd, interest, t)) != XTC_OK) {
		__xtc_task_cancel_park_timer(t);
		return __wait_fd_closed(fd) ? XTC_E_INVAL : rc;
	}
	xtc_atomic_store_ptr(&t->park_io, wl->io, xtc_mo_relaxed);
	xtc_atomic_store_i64(&t->park_fd, __park_tok(t, fd), xtc_mo_release);
	XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_FD, (uintptr_t)fd);
	xtc_yield();
	XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_FD, (uintptr_t)fd);
	revents = xtc_atomic_exchange_u32(&t->wake_revents, 0, xtc_mo_relaxed);
	tok = xtc_atomic_exchange_i64(&t->park_fd, __PARK_TOK_NONE,
	    xtc_mo_acq_rel);
	xtc_atomic_store_ptr(&t->park_io, NULL, xtc_mo_relaxed);
	if (tok != __PARK_TOK_NONE)
		(void)__xtc_io_defer_del_fd(wl->io, __park_tok_fd(tok));
	__xtc_task_cancel_park_timer(t);
	if ((revents & XTC_IO_ERR) != 0 && __wait_fd_closed(fd))
		return XTC_E_INVAL;
	if (revents != (uint32_t)XTC_WAIT_TIMEOUT)
		return XTC_OK;
	return timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
}

/*
 * Wait for fd on whatever fiber is running: a proc parks in
 * xtc_proc_wait_fd (mail-blind), a coroutine parks its task.  XTC_OK
 * when the fd may be ready (a proc's kill or xtc_proc_wake also ends
 * the wait: re-check and retry), XTC_E_TIMEDOUT at the timeout (XTC_E_AGAIN
 * for a timeout of 0), the wait's
 * error otherwise.  XTC_E_STATE off any fiber, where the caller blocks
 * its own thread (poll(2)).  For the library's own fd waits, which
 * through 2.7 asked for a pid and so made a coroutine poll(2) on its
 * loop thread, stalling every other fiber there.
 */
int
__xtc_fiber_wait_fd(int fd, uint32_t interest, int64_t timeout_ns)
{
	xtc_task_t *t = __xtc_current_task();
	uint32_t rev = 0;

	if (t == NULL)
		return XTC_E_STATE;
	if (__proc_reanchor(__current_proc) != NULL)
		return xtc_proc_wait_fd(fd, interest | XTC_WAIT_FD_ONLY,
		    timeout_ns, &rev);
	return __coro_wait_fd(t, fd, interest, timeout_ns);
}

/*
 * Sleep the caller for at least ns: a proc in xtc_proc_sleep, a
 * coroutine parked on a timer, a plain thread in __os_sleep_ns.  For the
 * library's poll loops that may run on any of the three; through 2.7
 * they asked for a pid and slept the OS thread under a coroutine, and
 * the ones that called xtc_proc_sleep unconditionally spun off a fiber.
 */
int
__xtc_fiber_sleep(int64_t ns)
{
	xtc_task_t *t = __xtc_current_task();
	int64_t now = 0, deadline;

	if (__proc_reanchor(__current_proc) != NULL)
		return xtc_proc_sleep(ns);
	if (t == NULL)
		return __os_sleep_ns(ns); /* XTC_BLOCKING_OK: off a fiber */
	if (ns <= 0)
		return XTC_OK;
	(void)__os_clock_mono(&deadline);
	deadline += ns;
	for (;;) {
		(void)__os_clock_mono(&now);
		if (now >= deadline)
			return XTC_OK;
		__xtc_task_cancel_park_timer(t);
		(void)__xtc_task_park_on_timer_at(t, deadline);
		XTC_PROBE_FIBER_PARK((uintptr_t)t, XTC_PROBE_PARK_SLEEP, 0);
		xtc_yield();
		XTC_PROBE_FIBER_RESUME((uintptr_t)t, XTC_PROBE_PARK_SLEEP, 0);
		__xtc_task_cancel_park_timer(t);
	}
}

/* ---------- exit / link / monitor ---------- */

/* PUBLIC: int xtc_exit_self __P((int)); */
int
xtc_exit_self(int reason)
{
	/* The RUNNING fiber's proc: longjmp'ing to a stale __current_proc's
	 * exit_jb would unwind onto ANOTHER fiber's stack (see
	 * __proc_reanchor). */
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	if (self == NULL || !self->exit_jb_set || self->not_proc > 0)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_exit_self", "PROC");
	__recov_run_pre(self);
	self->exit_req = reason;
	EXIT_LONGJMP(self);
	/* NOTREACHED */
	return XTC_OK;
}

/*
 * Internal: exit the calling proc with `reason` AND an explicit DOWN
 * `kind` (xtc_down_kind_t), instead of the CLEAN/EXIT that xtc_exit_self
 * infers from the code.
 *
 * Exists for the xproc shadow, which reports an OS child's fate as its
 * own.  An OS child killed by SIGSEGV must reach the monitor as
 * XTC_DOWN_KIND_SIGNAL with signal 11 -- but xtc_exit_self(11) can only
 * mean "the app exited with code 11", which is exactly how every signal
 * death used to arrive (kind=EXIT, exit_code=11), leaving a supervisor
 * unable to tell a crash from exit(11).  Not public: a normal proc dies
 * of a signal through the fault path, which already sets kind=SIGNAL.
 *
 * PUBLIC: int __xtc_exit_self_kind __P((int, int));
 */
int
__xtc_exit_self_kind(int reason, int kind)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	if (self == NULL || !self->exit_jb_set || self->not_proc > 0)
		return XTC_E_INVAL;
	if (kind < XTC_DOWN_KIND_CLEAN || kind > XTC_DOWN_KIND_KILLED)
		return XTC_E_INVAL;
	__recov_run_pre(self);
	self->exit_kind_override = kind;
	self->exit_req = reason;
	EXIT_LONGJMP(self);
	/* NOTREACHED */
	return XTC_OK;
}

/* ---------- R1: per-fiber fault containment ---------- */

static XTC_THREAD_LOCAL xtc_recovery_buf_t __recovery_dummy;

/*
 * ASan redzone cleanup after a contained fault (ASan builds only).
 *
 * A contained fault returns to the recovery frame by siglongjmp (POSIX)
 * or a CONTEXT restore (Windows), which skips every frame between the
 * faulting one and the landing one.  Those frames never ran their
 * epilogues, so ASan's shadow still marks their locals' redzones
 * poisoned, and the stack below the landing frame is handed to the next
 * call with that poison on it.  A later write ASan checks through a
 * pointer it has no frame description for -- an intercepted
 * memcpy/memset, a write through a pointer the proc kept -- then reports
 * a stack-buffer-overflow that is not one.  Measured on Linux (clang 18,
 * -O1): 25 stale poisoned bytes and a false report; reported by davros on
 * FreeBSD 15.1 with clang 19.
 *
 * ASan's own siglongjmp interceptor calls __asan_handle_no_return, but on
 * POSIX that unpoisons the sigaltstack and the THREAD's default stack
 * (PlatformUnpoisonStacks -> GetThreadStackAndTls); a fiber runs on an
 * mmap'd stack of ours, which is neither, so the call leaves the fiber's
 * shadow untouched.  We know the bounds, so we clear them here.
 *
 * It unpoisons [the fiber stack's low bound, this function's own frame
 * base), which is exactly the window the skipped frames occupied; the
 * landing frame itself and everything above it keep their shadow.
 * __attribute__((noinline)) keeps the frame base below the caller's
 * locals, and no_sanitize("address") stops this function from poisoning
 * the very window it is clearing.
 */
#if __has_feature(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
__attribute__((noinline, no_sanitize("address")))
static void
__fault_unpoison_stack(void)
{
	const struct xtc_coro *c = __xtc_current_coro;
	char *base = (char *)__builtin_frame_address(0);
	char *lo;

	if (c == NULL || c->stack == NULL)
		return;   /* not on a fiber stack: nothing of ours to clear */
	lo = (char *)c->stack + __xtc_stack_guard();
	if (base <= lo || (size_t)(base - lo) > c->stack_sz)
		return;   /* the frame is not on this fiber's stack */
	__asan_unpoison_memory_region(lo, (size_t)(base - lo));
}
#else
#define __fault_unpoison_stack() ((void)0)
#endif

/*
 * The xtc_proc_recovery_arm() macro's landing hook (see xtc_proc.h): it
 * passes the arm result through, and on the recovered path clears the
 * ASan shadow of the stack the fault unwound past.  Exported because the
 * macro expands in consumer code; XTC_API, but not public API.
 * (Declared in xtc_proc.h with the rest of the recovery seam; no PUBLIC
 * marker here so s_include does not also emit it into ptc_ext.h.)
 */
int
__xtc_recovery_landed(int sig)
{
	if (sig != 0)
		__fault_unpoison_stack();
	return sig;
}

#if !defined(_WIN32)
static volatile sig_atomic_t __fault_guard_installed;

/* The synchronous, thread-directed, fiber-attributable faults we can
 * contain: a bad pointer, a misaligned/again bad access, an
 * arithmetic trap (integer divide-by-zero), and an illegal
 * instruction.  SIGABRT is deliberately excluded -- abort() is an
 * intentional, usually-unrecoverable signal. */
static const int __fault_signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL };
#define XTC_NFAULT_SIGNALS 4

/*
 * What an uncontained fault escalates to, per signal: the action the
 * guard displaced when it was installed (an application's, a
 * sanitizer's, or xtc_crash_handler_install's), or the crash handler
 * installed after the guard (__xtc_fault_sig_install).  Written under
 * __fault_lock by the installers, read by the handler.
 */
static struct sigaction __fault_prev[XTC_NFAULT_SIGNALS];
static pthread_mutex_t __fault_lock = PTHREAD_MUTEX_INITIALIZER;
/*
 * The threads escalating now, by pthread_self(): only a fault inside the
 * displaced handler on the SAME thread must skip it.  Another thread's
 * fault reaches it as well (the crash handler makes it wait for the first
 * thread's dump).  A table, not a thread-local flag: in a shared build a
 * thread-local read can call realloc through __tls_get_addr, and the
 * fault may have happened with the heap lock held.  A slot is claimed
 * with a compare-and-swap and never freed (escalation ends the process);
 * a thread finding the table full skips the displaced handler.  The ids
 * are compared with memcmp (async-signal-safe, where pthread_equal is not
 * on the list): a thread's own pthread_self() is the same every time, and
 * two live threads' ids differ.
 */
#define XTC_NESCALATING 64
static struct {
	int state;	/* 0 free, 1 claimed, 2 tid set */
	pthread_t tid;
} __fault_escalating[XTC_NESCALATING];

/* Mark the calling thread as escalating.  1 if it may run the displaced
 * handler (first time here, a slot was free), 0 if it must not. */
static int
__fault_escalate_enter(void)
{
	pthread_t self = pthread_self();
	int i, expect;

	for (i = 0; i < XTC_NESCALATING; i++)
		if (xtc_atomic_load_i32(&__fault_escalating[i].state,
		    xtc_mo_acquire) == 2 &&
		    memcmp(&__fault_escalating[i].tid, &self,
		    sizeof self) == 0)
			return 0;
	for (i = 0; i < XTC_NESCALATING; i++) {
		expect = 0;
		if (xtc_atomic_cas_i32(&__fault_escalating[i].state, &expect, 1,
		    xtc_mo_acq_rel, xtc_mo_relaxed)) {
			__fault_escalating[i].tid = self;
			xtc_atomic_store_i32(&__fault_escalating[i].state, 2,
			    xtc_mo_release);
			return 1;
		}
	}
	return 0;
}

static int
__fault_sig_index(int sig)
{
	int i;
	for (i = 0; i < XTC_NFAULT_SIGNALS; i++)
		if (__fault_signals[i] == sig)
			return i;
	return -1;
}

/*
 * Hand an uncontained fault to the action the guard displaced, then die
 * with the default action (so a core is produced) if that returns or
 * there is none.  The displaced handler is called directly with the
 * fault's siginfo and context, so a sanitizer or crash reporter sees the
 * real faulting address.  A fault inside that handler, on the same
 * thread, goes straight to the default action.
 */
static void
__fault_escalate(int sig, siginfo_t *si, void *uctx)
{
	struct sigaction sa;
	int i = __fault_sig_index(sig);

	if (i >= 0 && __fault_escalate_enter()) {
		sa = __fault_prev[i];
		if ((sa.sa_flags & SA_SIGINFO) && sa.sa_sigaction != NULL)
			sa.sa_sigaction(sig, si, uctx);
		else if (!(sa.sa_flags & SA_SIGINFO) &&
		    sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN)
			sa.sa_handler(sig);
	}
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = SIG_DFL;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(sig, &sa, NULL);
	(void)raise(sig);
}

/*
 * PUBLIC: int __xtc_fault_sig_install __P((int, const struct sigaction *));
 *
 * Install `act` for `sig`, under the fault guard when the guard owns
 * sig: then `act` becomes what an uncontained fault escalates to, and
 * the guard keeps the signal.  xtc_crash_handler_install uses it, so the
 * two installers compose in either order and on every repeated call.
 * Returns sigaction's result.
 */
int
__xtc_fault_sig_install(int sig, const struct sigaction *act)
{
	int i = __fault_sig_index(sig);
	int rc = 0;

	(void)__xtc_mtx_lock(&__fault_lock);
	if (__fault_guard_installed && i >= 0)
		__fault_prev[i] = *act;
	else
		rc = sigaction(sig, act, NULL);
	(void)__xtc_mtx_unlock(&__fault_lock);
	return rc;
}

/*
 * Process-wide fault handler.  The faulting coroutine is the faulting
 * thread's current proc (__current_proc is thread-local and set while
 * a proc runs), so we identify it with no extra bookkeeping.  If that
 * proc armed a recovery frame and is not inside a critical section or
 * a library lock we contain the fault by siglongjmp'ing back to the frame
 * (async-signal-safe); the proc then runs its cleanup and
 * xtc_exit_self, delivering DOWN to its monitors.  Otherwise the
 * fault escalates (__fault_escalate): the action the guard displaced
 * runs (a crash handler's dump, a sanitizer's report), then the default
 * disposition is restored and the signal re-raised so the whole process
 * dies (a torn critical section cannot be unwound, and a library lock
 * left held would block the next fiber that takes it, and its loop).
 *
 * On macOS the handler does not jump: it points the interrupted
 * context at __fault_landing and returns (__fault_land).
 *
 * Async-signal-safety of the handler->siglongjmp window.  Every
 * operation here is async-signal-safe (POSIX.1 "Signal Concepts"):
 * reads of __current_proc (a thread-local pointer) and of the proc's
 * recovery_armed / crit_depth flags; writes of recovery_armed (the
 * one-shot clear) and fault_sig -- these flags are volatile
 * sig_atomic_t, so each access is single and untearable, and the proc
 * is the only other writer (a synchronous fault interrupts the proc's
 * own instruction stream, so no second agent is mutating them at
 * fault time); siglongjmp(), which is on the async-signal-safe list;
 * and on the escalation path memset() (pure computation),
 * sigemptyset(), sigaction(), and raise() -- all async-signal-safe --
 * after the displaced handler, whose own safety is its owner's.
 * No heap, stdio, or locking is touched.  The proc's cleanup (at-exit
 * hooks, lock release, xtc_exit_self) runs AFTER the siglongjmp, in
 * normal context -- never in the handler.  SA_NODEFER keeps a fault
 * that re-enters before the siglongjmp from looping: recovery_armed
 * is already cleared, so it escalates.
 */
#if defined(XTC_FAULT_LAND)
/*
 * The stack __fault_landing needs below the frame that armed recovery,
 * for itself and the two calls it makes.  Those two calls, measured in
 * a program of their own on macOS arm64, reach 32 bytes below their
 * caller's frame, and 2160 through the sanitizers' interceptors.
 */
#define XTC_FAULT_LAND_ROOM 4096

/*
 * Where a contained fault resumes on macOS: on the faulting fiber's own
 * stack, in ordinary context, after the fault handler has returned.  It
 * puts back the signal mask the thread had when the frame was armed, as
 * a siglongjmp to a sigsetjmp(buf, 1) does, but with pthread_sigmask,
 * which changes this thread only, and jumps to the frame.
 *
 * _longjmp, not siglongjmp: the frame was armed with sigsetjmp(buf, 1),
 * so siglongjmp would restore the mask itself, with sigprocmask, into
 * every thread.  On macOS sigsetjmp fills the buffer _setjmp fills, and
 * _longjmp restores the registers alone.
 */
__attribute__((noinline, noreturn))
static void
__fault_landing(struct xtc_proc *p, int sig)
{
	(void)pthread_sigmask(SIG_SETMASK, &p->recovery_mask, NULL);
	_longjmp(p->recovery_buf.jb, sig);
}

/*
 * Make the fault handler's return resume the fiber in __fault_landing(p,
 * sig) instead of at the faulting instruction.  Returns 1 if the context
 * was changed, 0 if the fault cannot be landed and must escalate.
 *
 * On macOS a jump out of the handler is wrong either way.  siglongjmp
 * with a saved mask restores it with sigprocmask, which there sets the
 * mask of every thread in the process.  A jump that restores no mask
 * leaves the kernel believing the thread is still on its alternate
 * signal stack, so the next fault's handler runs on the fiber's stack
 * (the one a stack overflow has used up) and sigaltstack fails with
 * EPERM.  Returning from the handler does both jobs for this thread
 * alone: sigreturn puts back the mask and the alternate-stack state the
 * context holds.  The mask is the one at the fault; the state is cleared
 * here, because a fault taken inside a handler that already ran on the
 * alternate stack saved it as set, and the landing is off that stack.
 *
 * The landing runs just below the frame that armed recovery, at the
 * address __xtc_proc_recovery_slot recorded, never at the faulting stack
 * pointer: the jump discards everything below that frame anyway, so a
 * fault with a wild stack pointer is contained like any other.  That
 * address must lie in the running fiber's stack with room under it.
 * That refuses a frame armed on any other stack: another fiber's, which
 * a stale current-proc pointer would name (see __proc_reanchor), or one
 * the proc switched to by itself.
 *
 * no_sanitize: the x86-64 store below goes to stack the fault skipped,
 * which may still carry the redzones of the frames that were there.
 */
__attribute__((no_sanitize("address")))
static int
__fault_land(struct xtc_proc *p, const struct xtc_coro *c, int sig,
    void *uctx)
{
#if defined(__aarch64__)
	struct __darwin_arm_thread_state64 ss;
#else
	struct __darwin_x86_thread_state64 ss;
#endif
	struct __darwin_mcontext64 *mc;
	char *ssp;
	int onstack = 0;
	uintptr_t lo, sp = p->recovery_sp & ~(uintptr_t)15;

	if (c == NULL || c->stack == NULL)
		return 0;   /* not on a fiber: no stack of ours to land on */
	lo = (uintptr_t)c->stack + __xtc_stack_guard();
	if (sp < lo + XTC_FAULT_LAND_ROOM || sp > lo + c->stack_sz)
		return 0;

	/*
	 * The thread state is copied out and back.  The kernel puts the
	 * context it passes at an address only 8-byte aligned, where the
	 * C type, which under _XOPEN_SOURCE embeds the vector state, asks
	 * for 16: a member access through the pointer is misaligned.
	 */
	memcpy(&mc, (char *)uctx + offsetof(ucontext_t, uc_mcontext),
	    sizeof mc);
	ssp = (char *)mc + offsetof(struct __darwin_mcontext64, __ss);
	memcpy(&ss, ssp, sizeof ss);
#if defined(__aarch64__)
	/* A function is entered with sp 16-byte aligned.  A zero frame
	 * pointer and return address end a backtrace at the landing. */
	__darwin_arm_thread_state64_set_sp(ss, sp);
	__darwin_arm_thread_state64_set_fp(ss, 0);
	__darwin_arm_thread_state64_set_lr_fptr(ss, NULL);
	__darwin_arm_thread_state64_set_pc_fptr(ss, &__fault_landing);
	ss.__x[0] = (uintptr_t)p;
	ss.__x[1] = (uint64_t)sig;
#else
	/* A function is entered as a call leaves the stack: 8 below a
	 * 16-byte boundary, the return address (none: zero) at rsp, and
	 * the direction flag clear, which a fault inside a backward string
	 * operation would otherwise carry in. */
	sp -= 8;
	*(uintptr_t *)sp = 0;
	ss.__rsp = sp;
	ss.__rbp = 0;
	ss.__rip = (uintptr_t)&__fault_landing;
	ss.__rdi = (uintptr_t)p;
	ss.__rsi = (uint64_t)sig;
	ss.__rflags &= ~(uint64_t)0x400;
#endif
	memcpy(ssp, &ss, sizeof ss);
	memcpy((char *)uctx + offsetof(ucontext_t, uc_onstack), &onstack,
	    sizeof onstack);
	return 1;
}
#endif /* XTC_FAULT_LAND */

static void
__xtc_fault_handler(int sig, siginfo_t *si, void *uctx)
{
	struct xtc_proc *p = __current_proc;
	struct xtc_coro *c = __xtc_current_coro;
	int stack_overflow = 0;

	/*
	 * Stack-overflow detection.  A fault whose address lies in (or just
	 * below) the running fiber's guard is a stack overflow: the stack is
	 * used up, so we must NOT contain it (siglongjmp/cleanup would run on
	 * the broken stack); it escalates like a critical-section fault.
	 * Without this, the default recovery frame auto-armed in __proc_entry
	 * would wrongly swallow a genuine stack overflow.  The guard is the
	 * first __xtc_stack_guard() bytes of the fiber's mmap, and a large frame
	 * can fault anywhere in it; a fault just below it (within a page,
	 * covering a red-zone probe) is an overflow too.  Only SIGSEGV/SIGBUS
	 * carry a meaningful si_addr here. */
	if (c != NULL && c->stack != NULL && si != NULL &&
	    (sig == SIGSEGV || sig == SIGBUS)) {
		long pg = sysconf(_SC_PAGESIZE);
		uintptr_t page = (pg > 0) ? (uintptr_t)pg : 4096u;
		uintptr_t guard_lo = (uintptr_t)c->stack;
		uintptr_t guard_hi = guard_lo + __xtc_stack_guard();
		uintptr_t fa = (uintptr_t)si->si_addr;
		if (fa >= guard_lo - page && fa < guard_hi)
			stack_overflow = 1;
	}

	if (!stack_overflow && p != NULL && p->recovery_armed &&
	    xtc_atomic_load_i32(&p->crit_depth, xtc_mo_relaxed) == 0 &&
	    (__xtc_unsafe_depth() == 0 ||
	        XTC_DST_BUG(XTC_DST_BUG_FAULT_LOCKED)) &&
	    !__recov_has_pre(p)) {
#if defined(XTC_FAULT_LAND)
		if (__fault_land(p, c, sig, uctx)) {
			p->recovery_armed = 0;   /* one-shot, as below */
			p->fault_sig = sig;
			return;
		}
#else
		/* One-shot: a fault during recovery/cleanup must escalate
		 * rather than loop back here. */
		p->recovery_armed = 0;
		p->fault_sig = sig;
		siglongjmp(p->recovery_buf.jb, sig);
		/* NOTREACHED */
#endif
	}
	__fault_escalate(sig, si, uctx);
}
#endif /* !_WIN32 */

#if defined(_WIN32)
#include <windows.h>
static PVOID                 __veh_handle;
static volatile sig_atomic_t __fault_guard_installed_win;

/*
 * Windows fault containment via a Vectored Exception Handler -- the
 * SEH analogue of the POSIX signal path.  The VEH runs on the
 * faulting thread before SEH dispatch, so __current_proc still names
 * the faulting fiber.  For a synchronous, fiber-attributable hardware
 * fault (the parity set of the POSIX SIGSEGV/SIGBUS/SIGFPE/SIGILL) we
 * RESTORE the CONTEXT the proc captured at xtc_proc_recovery_arm()
 * and return EXCEPTION_CONTINUE_EXECUTION: the OS reloads the thread
 * registers and resumes at the capture point, where the arm helper
 * sees recovery_fired set and reports the fault code.  This does no
 * stack unwinding (unlike longjmp, which corrupts the CRT when driven
 * from a VEH on a fiber stack).
 *
 * STACK_OVERFLOW is excluded (the guard page is gone; resuming is
 * unsafe) and escalates, as does any fault with no armed frame, or
 * inside a critical section or a library lock, as on POSIX:
 * EXCEPTION_CONTINUE_SEARCH preserves the
 * process's default crash disposition (PG's PANIC).
 */
/*
 * Map a contained Win32 EXCEPTION_* code to the POSIX signal number
 * the R1 contract publishes.  xtc_proc_recovery_arm() and the DOWN
 * `reason` are documented (xtc_proc.h) as carrying a POSITIVE SIGNAL
 * NUMBER -- "e.g. 11 for SIGSEGV" -- and a supervisor is told it can
 * distinguish a fault reason (1..255) from XTC_DOWN_NOPROC (-100000).
 * A raw EXCEPTION_ACCESS_VIOLATION is 0xC0000005, which as a signed
 * int is -1073741819: NEGATIVE, outside 1..255, and platform-specific,
 * so it broke every one of those promises on Windows.  MSVC's
 * <signal.h> defines SIGSEGV/SIGFPE/SIGILL; SIGBUS is not a Windows
 * signal, so misalignment / in-page-error map to SIGSEGV -- which is
 * what a POSIX kernel reports for the same faults on the architectures
 * libxtc targets.
 */
static int
__xtc_veh_code_to_signo(DWORD code)
{
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_IN_PAGE_ERROR:
		return SIGSEGV;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
		return SIGFPE;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
		return SIGILL;
	default:
		return SIGSEGV;         /* unreachable: filtered by caller */
	}
}

static LONG CALLBACK
__xtc_veh(EXCEPTION_POINTERS *ep)
{
	struct xtc_proc *p;
	DWORD code;

	if (ep == NULL || ep->ExceptionRecord == NULL ||
	    ep->ContextRecord == NULL)
		return EXCEPTION_CONTINUE_SEARCH;
	code = ep->ExceptionRecord->ExceptionCode;
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
		break;
	default:
		return EXCEPTION_CONTINUE_SEARCH;   /* not a contained fault */
	}

	p = __current_proc;
	if (p != NULL && p->recovery_armed &&
	    xtc_atomic_load_i32(&p->crit_depth, xtc_mo_relaxed) == 0 &&
	    __xtc_unsafe_depth() == 0 && !__recov_has_pre(p)) {
		p->recovery_armed = 0;          /* one-shot */
		p->fault_sig = __xtc_veh_code_to_signo(code);
		p->recovery_fired = 1;          /* arm helper reads this */
		/* Resume at the captured arm point: no unwind, just a
		 * register/stack-pointer reload by the kernel. */
		*ep->ContextRecord = p->recovery_buf.ctx;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;       /* escalate */
}

/*
 * The POSIX signal number the crash handler (dump.c) names an exception
 * by: the guard's set, as above, plus a stack overflow, which the guard
 * never contains; 0 for any other exception.
 */
int
__xtc_exception_signo(DWORD code)
{
	switch (code) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
		return __xtc_veh_code_to_signo(code);
	case EXCEPTION_STACK_OVERFLOW:
		return SIGSEGV;
	default:
		return 0;
	}
}
#endif /* _WIN32 */

/* PUBLIC: int xtc_fault_guard_install __P((void)); */
int
xtc_fault_guard_install(void)
{
#if defined(_WIN32)
	/* Containment via a Vectored Exception Handler (SEH).  Process-
	 * wide and installed once; no per-thread alt stack is needed
	 * because the VEH runs on the faulting thread and longjmps from
	 * there. */
	if (__fault_guard_installed_win)
		return XTC_OK;
	__veh_handle = AddVectoredExceptionHandler(1 /* call first */,
	    __xtc_veh);
	if (__veh_handle == NULL)
		return XTC_E_INTERNAL;
	__fault_guard_installed_win = 1;
	return XTC_OK;
#else
	struct sigaction sa;
	int i, rc;

	if ((rc = __os_thread_altstack()) != XTC_OK)
		return rc;

	(void)__xtc_mtx_lock(&__fault_lock);
	if (__fault_guard_installed) {
		(void)__xtc_mtx_unlock(&__fault_lock);
		return XTC_OK;          /* process-wide sigaction: once */
	}
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = __xtc_fault_handler;
	(void)sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	/* What each signal had before is what an uncontained fault on it
	 * escalates to (__fault_escalate). */
	for (i = 0; i < XTC_NFAULT_SIGNALS; i++) {
		if (sigaction(__fault_signals[i], &sa, &__fault_prev[i]) != 0) {
			rc = XTC_E_INTERNAL;
			break;
		}
	}
	if (rc == XTC_OK)
		__fault_guard_installed = 1;
	(void)__xtc_mtx_unlock(&__fault_lock);
	return rc;
#endif
}

/*
 * Arm-slot helper for the xtc_proc_recovery_arm() macro: marks the
 * calling proc's recovery frame armed and returns it, so the macro's
 * sigsetjmp records the caller's frame.  Off a proc it returns a
 * thread-local throwaway (the macro stays well-formed; nothing arms).
 *
 * On macOS it also records what a contained fault's landing needs
 * (__fault_landing): the thread's signal mask and the stack address.
 * NB: there it must be CALLED from the arming frame, never inlined into
 * it: its own frame base is the address just below that frame.
 */
#if defined(XTC_FAULT_LAND)
__attribute__((noinline))
#endif
xtc_recovery_buf_t *
__xtc_proc_recovery_slot(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return &__recovery_dummy;
	p->fault_sig = 0; /* re-armed: the proc left its recovery path */
#if defined(XTC_FAULT_LAND)
	p->recovery_sp = (uintptr_t)__builtin_frame_address(0);
	(void)pthread_sigmask(SIG_SETMASK, NULL, &p->recovery_mask);
#endif
	p->recovery_armed = 1;
	return &p->recovery_buf;
}

#if defined(_WIN32)
/* Windows recovery-arm helpers driving the CONTEXT capture/restore.
 * __xtc_recovery_prep arms and clears the fired flag; __xtc_recovery_ctx
 * is the CONTEXT to RtlCaptureContext into; __xtc_recovery_result is 0
 * on the arming pass and the fault code once the VEH restores the
 * captured context (which resumes execution just after the capture). */
void
__xtc_recovery_prep(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return;
	p->recovery_fired = 0;
	p->fault_sig = 0; /* re-armed: the proc left its recovery path */
	p->recovery_armed = 1;
}

CONTEXT *
__xtc_recovery_ctx(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return &__recovery_dummy.ctx;
	return &p->recovery_buf.ctx;
}

int
__xtc_recovery_result(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return 0;
	return p->recovery_fired ? (int)p->fault_sig : 0;
}
#endif /* _WIN32 */

/* PUBLIC: void xtc_proc_recovery_disarm __P((void)); */
void
xtc_proc_recovery_disarm(void)
{
	if (__current_proc != NULL)
		__current_proc->recovery_armed = 0;
}

/* PUBLIC: void xtc_proc_critical_enter __P((void)); */
void
xtc_proc_critical_enter(void)
{
	/* Re-anchored, as in xtc_mask_enter: a yield may fall between the
	 * enter and the leave (an lrlock writer waits for the readers). */
	struct xtc_proc *p = __proc_reanchor(__current_proc);
	if (p != NULL)
		xtc_atomic_store_i32(&p->crit_depth,
		    xtc_atomic_load_i32(&p->crit_depth, xtc_mo_relaxed) + 1,
		    xtc_mo_relaxed);
}

/* PUBLIC: void xtc_proc_critical_leave __P((void)); */
void
xtc_proc_critical_leave(void)
{
	struct xtc_proc *p = __proc_reanchor(__current_proc);
	int d;
	if (p == NULL)
		return;
	d = xtc_atomic_load_i32(&p->crit_depth, xtc_mo_relaxed);
	if (d > 0)
		xtc_atomic_store_i32(&p->crit_depth, d - 1, xtc_mo_relaxed);
}

/* PUBLIC: int __xtc_proc_crit_depth __P((void)); */
/* The current proc's critical-section depth, or 0 off a proc.  Read from
 * the preemption timer signal handler to decide whether a signal-context
 * involuntary yield is safe (a proc inside a critical section must not
 * be preempted -- same rule the fault handler uses).  A plain read of a
 * sig_atomic_t field, async-signal-safe. */
int
__xtc_proc_crit_depth(void)
{
	return __current_proc != NULL ?
	    xtc_atomic_load_i32(&__current_proc->crit_depth, xtc_mo_relaxed) :
	    0;
}

/* ---------- per-proc at-exit hooks + proc-scoped memory ---------- */

/* PUBLIC: int xtc_proc_at_exit __P((void (*)(void *), void *)); */
int
xtc_proc_at_exit(void (*fn)(void *), void *arg)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_at_exit",
		    "PROC");
	if (fn == NULL)
		return XTC_E_INVAL;
	if (p->n_at_exit >= XTC_PROC_MAX_ATEXIT)
		return XTC_E_RESOURCE;
	p->at_exit[p->n_at_exit].fn = fn;
	p->at_exit[p->n_at_exit].arg = arg;
	p->n_at_exit++;
	return XTC_OK;
}

/* PUBLIC: int __xtc_proc_at_exit_cancel __P((void (*)(void *), void *)); */
/*
 * Remove the calling proc's newest at-exit hook (fn, arg), so a library
 * object the proc destroys while it runs (a batch group it owns) frees
 * its hook slot at once instead of holding one of the
 * XTC_PROC_MAX_ATEXIT slots until the proc exits.  XTC_OK when removed;
 * XTC_E_NOTFOUND when not registered or when the proc is already in its
 * exit walk (then the walk calls the hook as usual); XTC_E_INVAL off a
 * proc.
 */
int
__xtc_proc_at_exit_cancel(void (*fn)(void *), void *arg)
{
	struct xtc_proc *p = __current_proc;
	int i, j;
	if (p == NULL)
		return XTC_E_INVAL;
	if (!xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed))
		return XTC_E_NOTFOUND;
	for (i = p->n_at_exit - 1; i >= 0; i--) {
		if (p->at_exit[i].fn != fn || p->at_exit[i].arg != arg)
			continue;
		for (j = i; j < p->n_at_exit - 1; j++)
			p->at_exit[j] = p->at_exit[j + 1];
		p->n_at_exit--;
		return XTC_OK;
	}
	return XTC_E_NOTFOUND;
}

/* Run a proc's at-exit callbacks (LIFO) and tear down its scoped
 * memory context.  Called once on the exit path, with __current_proc
 * still set and outside signal context. */
static void
__run_proc_at_exit(struct xtc_proc *p)
{
	int i;

	/*
	 * BUG 5: an at-exit hook that PARKS after a KILL re-entered this
	 * function forever.
	 *
	 * On the KILL path we arrive here having unwound via xtc_exit_self,
	 * but kill_pending was still LATCHED -- nothing on the exit path ever
	 * cleared it.  So the moment a hook reached a park point
	 * (xtc_proc_sleep, xtc_recv, xtc_proc_wait_fd), that park's
	 * __xtc_proc_kill_deliver saw the same pending kill, longjmp'd to
	 * exit_jb AGAIN, landed back at __proc_entry's proc_exit, and re-ran
	 * this whole at-exit list from the top.  MEASURED: the hook's "entered"
	 * print repeated unboundedly and its xtc_proc_sleep NEVER returned,
	 * until the supervisor's deadline expired.  The CONTROL isolates it to
	 * the kill: the identical hook parking on a CLEAN exit completes and
	 * its sleep returns XTC_OK, because a clean exit has no pending kill to
	 * re-trigger.
	 *
	 * The kill has ALREADY been honored -- being here IS the unwind it
	 * asked for -- so consume it, and raise the cancellation mask for the
	 * whole hook run so a kill arriving DURING the hooks (a second
	 * xtc_exit_pid, or one latched just before p->alive went 0) is latched
	 * rather than acted on.  Both are needed: clearing alone still loses to
	 * a fresh kill mid-hook, masking alone still sees the old latch.
	 *
	 * The mask is deliberately NEVER dropped or drained: we are past the
	 * point of no return, the only thing a delivered kill could do here is
	 * restart the very list we are running, and xtc_proc_at_exit hooks are
	 * documented to run on an async kill -- which means they must be able
	 * to reach a park point without being unwound out of.  This does not
	 * hide a wedged proc from a supervisor: p->alive is already 0 before we
	 * are called, and xtc_exit_pid_timeout tests !p->alive BEFORE the
	 * mask_depth/mask_deferred pair, so it still reports XTC_KILL_DELIVERED
	 * rather than a spurious DEFERRED.
	 */
	if (p != NULL) {
		__mask_depth_inc(p);
		xtc_atomic_store_i64(&p->kill_pending, 0, xtc_mo_release);
		__mask_deferred_set(p, 0);
	}

	/* Release any resources the proc registered for recovery but did
	 * not explicitly release (LIFO), before the at-exit hooks. */
	__recov_release_all(p);
	for (i = p->n_at_exit - 1; i >= 0; i--)
		p->at_exit[i].fn(p->at_exit[i].arg);
	p->n_at_exit = 0;
	__xtc_pdict_proc_exit(p->pid);
	__xtc_fswatch_proc_exit(p->pid);
	__xtc_cfg_task_exit(p->task);
	if (p->proc_mctx != NULL) {
		xtc_mctx_destroy(p->proc_mctx);
		p->proc_mctx = NULL;
	}
}

/* PUBLIC: struct xtc_mctx *xtc_proc_mctx __P((void)); */
struct xtc_mctx *
xtc_proc_mctx(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return NULL;
	if (p->proc_mctx == NULL)
		(void)xtc_mctx_create(NULL, "proc", 0, &p->proc_mctx);
	return p->proc_mctx;
}

/* ---------- recovery resource registry ----------
 *
 * A contained fault unwinds the faulting fiber's call stack (siglongjmp
 * on POSIX, a CONTEXT restore via the VEH on Windows) but frees NONE of
 * the resources the proc held -- locks stay locked, fds stay open,
 * memory contexts keep their arenas, buffer pins stay pinned -- and a
 * leaked lock can wedge every peer that later contends it.  Before the
 * fix, the recovery block had to remember and release each one by hand.
 *
 * These calls let a proc REGISTER the resources it acquires so the
 * runtime can release them automatically.  xtc_proc_recovery_cleanup()
 * releases everything registered, LIFO, and is:
 *   - the DEFAULT recovery action (xtc_proc_recovery_arm's recovered
 *     branch can just call it, or use the xtc_proc_recovery_arm_clean
 *     convenience that does cleanup + exit), and
 *   - callable from a CUSTOM recovery block to finish the standard
 *     bits after the block's own application-specific unwinding.
 * It also runs automatically on the normal exit path (before the
 * at-exit hooks), so a proc that simply returns still releases what it
 * registered.
 */

static int
__recov_push(struct xtc_proc *p, struct xtc_recov_rec r)
{
	if (p == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE,
		    "xtc_proc_recovery_track", "PROC");
	if (p->n_recov >= XTC_PROC_MAX_RECOVERY)
		return XTC_E_RESOURCE;
	p->recov[p->n_recov++] = r;
	return XTC_OK;
}

/* PUBLIC: int xtc_proc_recovery_track_fd __P((int)); */
int
xtc_proc_recovery_track_fd(int fd)
{
	struct xtc_recov_rec r;
	if (fd < 0)
		return XTC_E_INVAL;
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_FD;
	r.fd = fd;
	return __recov_push(__current_proc, r);
}

/* PUBLIC: int xtc_proc_recovery_track_mctx __P((struct xtc_mctx *)); */
int
xtc_proc_recovery_track_mctx(struct xtc_mctx *mctx)
{
	struct xtc_recov_rec r;
	if (mctx == NULL)
		return XTC_E_INVAL;
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_MCTX;
	r.ptr = mctx;
	return __recov_push(__current_proc, r);
}

/* PUBLIC: int xtc_proc_recovery_track_locks __P((void *, uint64_t, void (*)(void *, uint64_t))); */
int
xtc_proc_recovery_track_locks(void *mgr, uint64_t locker,
                              void (*release_all)(void *, uint64_t))
{
	struct xtc_recov_rec r;
	if (mgr == NULL || release_all == NULL)
		return XTC_E_INVAL;
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_LOCKS;
	r.ptr = mgr;
	r.u64 = locker;
	r.lock_release = release_all;
	return __recov_push(__current_proc, r);
}

/* PUBLIC: int xtc_proc_recovery_track __P((void (*)(void *), void *)); */
int
xtc_proc_recovery_track(void (*fn)(void *), void *arg)
{
	struct xtc_recov_rec r;
	if (fn == NULL)
		return XTC_E_INVAL;
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_CB;
	r.fn = fn;
	r.ptr = arg;
	return __recov_push(__current_proc, r);
}

/* Release one tracked resource. */
static void
__recov_run(const struct xtc_recov_rec *r)
{
	switch (r->kind) {
	case XTC_RECOV_FD:
		/* An xtc_net socket charged to an accountant goes back
		 * through xtc_net, or its XTC_RES_FDS unit stays charged. */
		if (r->fd >= 0 && !__xtc_net_close_charged(r->fd))
			(void)xtc_fs_close(r->fd);
		break;
	case XTC_RECOV_MCTX:
		if (r->ptr != NULL)
			xtc_mctx_reset((struct xtc_mctx *)r->ptr);
		break;
	case XTC_RECOV_LOCKS:
		if (r->lock_release != NULL && r->ptr != NULL)
			r->lock_release(r->ptr, r->u64);
		break;
	case XTC_RECOV_CB:
	case XTC_RECOV_PRE:
		if (r->fn != NULL)
			r->fn(r->ptr);
		break;
	default:
		break;
	}
}

/*
 * Release every tracked resource (LIFO) and forget them.  Shared by
 * the public cleanup call and the proc exit path.  Each record is
 * POPPED before it runs: a record that does not return (it exits, it
 * faults, or a kill unwinds it) is then not run again by the next walk,
 * which starts at the record below it.  Until 2.1.2 the walk indexed
 * the array and zeroed n_recov after the loop, so an unwind out of one
 * record re-ran every record above it.
 */
static void
__recov_release_all(struct xtc_proc *p)
{
#if XTC_DST_BUG(XTC_DST_BUG_RECOV_REWALK)
	int i;
#endif
	if (p == NULL)
		return;
#if XTC_DST_BUG(XTC_DST_BUG_RECOV_REWALK)
	for (i = p->n_recov - 1; i >= 0; i--)
		__recov_run(&p->recov[i]);
	p->n_recov = 0;
#else
	while (p->n_recov > 0) {
		struct xtc_recov_rec r = p->recov[--p->n_recov];
		__recov_run(&r); /* a copy: the record may push another */
	}
#endif
}

/*
 * Before an exit unwinds: run and drop, newest first, every record down
 * to and including the oldest XTC_RECOV_PRE one, on the exiting proc's
 * own stack, and leave the older ones to the walk after the unwind.  A
 * pre-unwind record may still use the frames below it (xtc_par drains
 * its pool threads here, while the dispatch's arg is alive), and the
 * records pushed after it run first, as LIFO says: a pool thread may be
 * waiting for what one of them releases.  Popped before each runs, as
 * in __recov_release_all.  Masked, so a kill latched at a park inside a
 * record does not unwind out of it.  The fault guard does not contain a
 * fault while a pre-unwind record is held (__recov_has_pre), so a
 * contained fault never skips this.
 */
static void
__recov_run_pre(struct xtc_proc *p)
{
	struct xtc_recov_rec r;
	int i, lo = -1;

	for (i = p->n_recov - 1; i >= 0; i--)
		if (p->recov[i].kind == XTC_RECOV_PRE)
			lo = i;
	if (lo < 0)
		return;
	__mask_depth_inc(p);
	while (p->n_recov > lo) {
		r = p->recov[--p->n_recov];
		__recov_run(&r); /* a copy: the record may push another */
	}
	__mask_depth_dec(p);
}

/*
 * The public walk: release every record but the XTC_RECOV_PRE ones,
 * newest first, popping each before it runs.  A pre-unwind record
 * stays: it stands for frames that have not unwound (an xtc_par
 * dispatch still running inside fn), and only that frame's own return
 * or the proc's exit ends it.  A record a release pushes is on top and
 * runs next, as in __recov_release_all.
 */
static void
__recov_release_unwound(struct xtc_proc *p)
{
	struct xtc_recov_rec r;
	int i, j;

	for (;;) {
		for (i = p->n_recov - 1; i >= 0; i--)
			if (p->recov[i].kind != XTC_RECOV_PRE)
				break;
		if (i < 0)
			return;
		r = p->recov[i];
		for (j = i; j < p->n_recov - 1; j++)
			p->recov[j] = p->recov[j + 1];
		p->n_recov--;
		__recov_run(&r);
	}
}

/*
 * PUBLIC: void xtc_proc_recovery_cleanup __P((void));
 *
 * Masked for the walk: a kill delivered at a park inside a record is
 * latched, not acted on, so the rest of the records still run.  The
 * latched kill stays pending in kill_pending and fires at the next
 * delivery point; it is not drained here, so xtc_proc_recovery_arm_clean
 * still exits with the fault's code, not the kill's.
 */
void
xtc_proc_recovery_cleanup(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return;
#if XTC_DST_BUG(XTC_DST_BUG_RECOV_REWALK)
	__recov_release_all(p);
#else
	__mask_depth_inc(p);
	__recov_release_unwound(p);
	__mask_depth_dec(p);
#endif
}

/* PUBLIC: int xtc_proc_recovery_untrack_fd __P((int)); */
int
xtc_proc_recovery_untrack_fd(int fd)
{
	/* Drop the most-recent FD record matching `fd` so a resource the
	 * proc released NORMALLY is not double-released on recovery. */
	struct xtc_proc *p = __current_proc;
	int i;
	if (p == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE,
		    "xtc_proc_recovery_untrack_fd", "PROC");
	for (i = p->n_recov - 1; i >= 0; i--) {
		if (p->recov[i].kind == XTC_RECOV_FD && p->recov[i].fd == fd) {
			int j;
			for (j = i; j < p->n_recov - 1; j++)
				p->recov[j] = p->recov[j + 1];
			p->n_recov--;
			return XTC_OK;
		}
	}
	return XTC_E_NOTFOUND;
}

/*
 * A record of fn(arg) that runs before an exit unwinds the proc's
 * stack (__recov_run_pre), not after.  For a resource other threads use
 * through the proc's frames: the record can wait for them while the
 * frames are still there.  Internal (proc_int.h).
 */
int
__xtc_proc_recovery_track_pre(void (*fn)(void *), void *arg)
{
	struct xtc_recov_rec r;
	if (fn == NULL)
		return XTC_E_INVAL;
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_PRE;
	r.fn = fn;
	r.ptr = arg;
	return __recov_push(__current_proc, r);
}

/*
 * Bracket code the calling fiber runs on behalf of something that is
 * not a proc (an xtc_par virtual worker's fn under the simulator, which
 * on threads runs on a pool thread): xtc_exit_self inside returns
 * XTC_E_INVAL, as it does on that thread.  Nests.  A no-op off a proc.
 * Internal (proc_int.h).
 */
void
__xtc_proc_not_proc(int enter)
{
	struct xtc_proc *p = __proc_reanchor(__current_proc);

	if (p != NULL)
		p->not_proc += enter ? 1 : -1;
}

/*
 * PUBLIC: int xtc_proc_recovery_untrack __P((void (*)(void *), void *));
 *
 * Drop the most recent callback record of (fn, arg), registered with
 * xtc_proc_recovery_track or __xtc_proc_recovery_track_pre, once the
 * resource it guarded was released normally.  The NEWEST match goes, so
 * nested acquisitions of one lock untrack in the order they unwind.
 * XTC_E_INVAL off a proc (as xtc_proc_recovery_untrack_fd reports it),
 * XTC_E_NOTFOUND when the calling proc holds no such record.
 *
 * Callable only on the owning proc's own fiber: the registry is
 * owner-only state, read and written with no lock, and every other call
 * in this family has the same contract.
 */
int
xtc_proc_recovery_untrack(void (*fn)(void *), void *arg)
{
	struct xtc_proc *p = __current_proc;
	int i, j;

	if (p == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE,
		    "xtc_proc_recovery_untrack", "PROC");
	if (fn == NULL)
		return XTC_E_INVAL;
	for (i = p->n_recov - 1; i >= 0; i--)
		if ((p->recov[i].kind == XTC_RECOV_CB ||
		        p->recov[i].kind == XTC_RECOV_PRE) &&
		    p->recov[i].fn == fn &&
		    p->recov[i].ptr == arg) {
			for (j = i; j < p->n_recov - 1; j++)
				p->recov[j] = p->recov[j + 1];
			p->n_recov--;
			return XTC_OK;
		}
	return XTC_E_NOTFOUND;
}

/* ---------- A2: cancellation masking (uncancelable / poll) ----------
 *
 * MonadCancel's masking discipline for C.  A per-proc mask_depth counter
 * (owner-only) makes structured cancellation composable: an asynchronous
 * kill (xtc_exit_pid) delivered at a yield/recv point while mask_depth>0
 * is DEFERRED, latched in mask_deferred, and observed only when the mask
 * drops to 0.  This is the guarantee A1's bracket leans on -- the release
 * acquired in a masked region always gets registered before cancellation
 * unwinds the fiber -- closing the finalizer-eating race a bare abort
 * flag has.
 */

/* Drain a latched-deferred kill once the mask is fully lifted; does not
 * return if one was pending (unwinds via xtc_exit_self). */
static void
__mask_drain(struct xtc_proc *p)
{
	int64_t kw;
	if (p == NULL || __mask_depth(p) > 0)
		return;
	kw = __mask_deferred(p);
	if (kw != 0) {
		__mask_deferred_set(p, 0);
		p->exit_killed = 1;
		xtc_exit_self(__kill_word_reason(kw));
	}
}

/* PUBLIC: int xtc_uncancelable __P((int (*)(void *), void *)); */
int
xtc_uncancelable(int (*body)(void *), void *ud)
{
	struct xtc_proc *p = __current_proc;
	int rc;
	if (body == NULL)
		return XTC_E_INVAL;
	if (p == NULL)
		return body(ud);        /* off a proc: nothing to mask */
	__mask_depth_inc(p);
	rc = body(ud);
	__mask_depth_dec(p);
	/* Fully unmasked now: honor any kill that arrived while masked. */
	__mask_drain(p);
	return rc;
}

/* PUBLIC: int xtc_mask_enter __P((void)); */
int
xtc_mask_enter(void)
{
	/* Re-anchor: enter and leave are separated in time and a yield may
	 * fall between them, so __current_proc can be stale by either call
	 * (see __proc_reanchor).  Bump the mask on the RUNNING fiber. */
	struct xtc_proc *p = __proc_reanchor(__current_proc);
	if (p == NULL)
		return XTC_E_STATE;     /* off a proc: nothing to mask */
	__mask_depth_inc(p);
	return XTC_OK;
}

/* PUBLIC: int xtc_mask_leave __P((void)); */
int
xtc_mask_leave(void)
{
	struct xtc_proc *p = __proc_reanchor(__current_proc);
	if (p == NULL)
		return XTC_E_STATE;
	__mask_depth_dec(p);
	/* Once fully unmasked, honor any kill latched while masked -- this
	 * is the tail of xtc_uncancelable() decomposed, and like it, it may
	 * NOT return (unwinds via xtc_exit_self).  A leave that only drops
	 * an inner nesting level leaves the mask > 0 and drains nothing. */
	__mask_drain(p);
	return XTC_OK;
}

/* PUBLIC: int xtc_cancel_poll __P((int (*)(void *), void *)); */
int
xtc_cancel_poll(int (*body)(void *), void *ud)
{
	struct xtc_proc *p = __current_proc;
	unsigned saved;
	int rc;
	if (body == NULL)
		return XTC_E_INVAL;
	if (p == NULL || __mask_depth(p) == 0)
		return body(ud);       /* unmasked already: just run it */
	/* Temporarily re-admit cancellation for this sub-region: drop the
	 * mask to 0, honoring any already-latched kill BEFORE running the
	 * body (Cats Effect's poll observes cancellation at the poll site),
	 * then restore the caller's mask depth. */
	saved = __mask_depth(p);
	__mask_depth_set(p, 0);
	__mask_drain(p);            /* may not return */
	rc = body(ud);
	__mask_depth_set(p, saved);
	return rc;
}

/* PUBLIC: int xtc_cancel_requested __P((void)); */
int
xtc_cancel_requested(void)
{
	struct xtc_proc *p = __current_proc;
	if (p == NULL)
		return 0;
	if (xtc_atomic_load_i64(&p->kill_pending, xtc_mo_acquire) != 0)
		return 1;
	return __mask_deferred(p) != 0;
}

/* ---------- A1: resource scope / bracket ----------
 *
 * A blessed, runtime-enforced resource scope on top of the recovery
 * registry.  Cats Effect's Resource/bracket was a "paper door": a
 * convention a coding agent barges through.  xtc_scope makes
 * "this WILL be released on every exit path" a MECHANISM: a scope is
 * pushed as a recovery-registry marker (XTC_RECOV_CB), so a proc-level
 * unwind -- normal return, xtc_exit_self, an async kill, OR a
 * fault-guard-contained crash -- runs the same LIFO cleanup that
 * releases fds/locks/mctx, which now includes closing every still-open
 * scope's deferred finalizers.  xtc_scope_leave on the happy path runs
 * them and detaches the marker.  Scopes nest: each is its own marker,
 * so an outer unwind closes inner-then-outer LIFO (the recovery stack
 * is walked high-index-first).
 */

struct xtc_scope {
	struct xtc_proc *owner;      /* proc this scope belongs to */
	int              closed;     /* no more defers */
	int              closing;    /* xtc_scope_leave raised the mask */
#define XTC_SCOPE_MAX_DEFER 32
	struct { xtc_finalizer_fn fn; void *arg; } fin[XTC_SCOPE_MAX_DEFER];
	int              n_fin;
	uint32_t         own;        /* bit i: fin[i] is __xtc_scope_defer_own's */
};
_Static_assert(XTC_SCOPE_MAX_DEFER <= 32, "own holds a bit per finalizer");

/*
 * Run a scope's deferred finalizers LIFO, each once.  Shared by the
 * happy-path close and the recovery-marker unwind.  Each finalizer is
 * popped before it runs, so a run that is cut short (the finalizer
 * exits or faults) leaves exactly the older ones for the next run --
 * the recovery walk, through the scope's marker.  `closed` only stops
 * new defers; it does not stop the remaining finalizers from running.
 */
static void
__scope_run(struct xtc_scope *s)
{
	int i;
	if (s == NULL)
		return;
	s->closed = 1;
	while (s->n_fin > 0) {
		i = --s->n_fin;
		if (s->fin[i].fn != NULL)
			s->fin[i].fn(s->fin[i].arg);
	}
}

/* Recovery-marker trampoline: the registry invokes fn(arg) on an
 * unwind.  Runs the finalizers but does NOT free the scope struct --
 * the marker's presence means the caller never reached xtc_scope_leave,
 * so the struct is freed here too (the recovery path owns it now). */
static void
__scope_recover_cb(void *arg)
{
	struct xtc_scope *s = arg;
	if (s == NULL)
		return;
	/* A finalizer faulted or exited inside xtc_scope_leave: give back
	 * the mask the close raised, so a recovery block that carries on
	 * is not left uncancelable.  The walk running this is masked. */
	if (s->closing)
		__mask_depth_dec(s->owner);
	__scope_run(s);
	__os_free(s);
}

/*
 * Close a scope whose proc is freed with its loop without unwinding
 * (__proc_loop_unwait): run, newest first, only the finalizers the
 * library deferred for its own wait state (__xtc_scope_defer_own), and
 * free the scope.  The others are dropped unrun: they are the caller's,
 * written to run on the proc's fiber, and no fiber is left to run them.
 * Each is popped before it runs, as in __scope_run.  Planted bug 293
 * (FINI_WAIT_LINKED) runs none, which leaves the wait state linked.
 */
static void
__scope_abandon(struct xtc_scope *s)
{
	int i;

	s->closed = 1;
	while (s->n_fin > 0) {
		i = --s->n_fin;
		if ((s->own & ((uint32_t)1 << i)) != 0 &&
		    !XTC_DST_BUG(XTC_DST_BUG_FINI_WAIT_LINKED))
			s->fin[i].fn(s->fin[i].arg);
	}
	__os_free(s);
}

/* Drop the recovery marker that referenced `s` (happy-path close), so a
 * later proc-level unwind does not re-run an already-closed scope.
 * Removes the most-recent matching XTC_RECOV_CB record. */
static void
__scope_drop_marker(struct xtc_proc *p, struct xtc_scope *s)
{
	int i, j;
	if (p == NULL)
		return;
	for (i = p->n_recov - 1; i >= 0; i--) {
		if (p->recov[i].kind == XTC_RECOV_CB &&
		    p->recov[i].fn == __scope_recover_cb &&
		    p->recov[i].ptr == s) {
			for (j = i; j < p->n_recov - 1; j++)
				p->recov[j] = p->recov[j + 1];
			p->n_recov--;
			return;
		}
	}
}

/* PUBLIC: xtc_scope_t *xtc_scope_enter __P((void)); */
xtc_scope_t *
xtc_scope_enter(void)
{
	struct xtc_proc *p = __current_proc;
	struct xtc_scope *s = NULL;
	struct xtc_recov_rec r;
	if (p == NULL)
		return NULL;            /* scopes are per-proc */
	if (__os_calloc(1, sizeof *s, (void **)&s) != XTC_OK)
		return NULL;
	s->owner = p;
	/* Push a recovery-registry marker so a proc-level unwind (fault,
	 * kill, exit) closes this scope LIFO alongside the standard fd/lock
	 * cleanup.  If the registry is full the scope cannot guarantee its
	 * release-on-crash contract, so refuse to open rather than lie. */
	memset(&r, 0, sizeof r);
	r.kind = XTC_RECOV_CB;
	r.fn = __scope_recover_cb;
	r.ptr = s;
	if (__recov_push(p, r) != XTC_OK) {
		__os_free(s);
		return NULL;
	}
	return s;
}

/* PUBLIC: int xtc_scope_defer __P((xtc_scope_t *, xtc_finalizer_fn, void *)); */
int
xtc_scope_defer(xtc_scope_t *s, xtc_finalizer_fn fn, void *arg)
{
	if (s == NULL || fn == NULL)
		return XTC_E_INVAL;
	if (s->closed)
		return XTC_E_INVAL;
	if (s->n_fin >= XTC_SCOPE_MAX_DEFER)
		return XTC_E_RESOURCE;
	s->fin[s->n_fin].fn = fn;
	s->fin[s->n_fin].arg = arg;
	s->n_fin++;
	return XTC_OK;
}

/* See proc_int.h. */
int
__xtc_scope_defer_own(xtc_scope_t *s, void (*fn)(void *), void *arg)
{
	int rc;

	if ((rc = xtc_scope_defer(s, fn, arg)) == XTC_OK)
		s->own |= (uint32_t)1 << (s->n_fin - 1);
	return rc;
}

/*
 * PUBLIC: void xtc_scope_leave __P((xtc_scope_t *));
 *
 * The finalizers run MASKED (Cats Effect runs Resource finalizers
 * uncancelable for the same reason): a kill delivered at a park inside
 * one is latched and fires after the close, once every finalizer has
 * run.  The recovery marker stays attached until they have run, so a
 * finalizer that exits or faults leaves the older ones to the proc's
 * recovery walk, which runs them and frees the scope.  2.1.1 detached
 * the marker first and ran unmasked: a kill in a parking finalizer
 * dropped every older finalizer and leaked the scope.
 */
void
xtc_scope_leave(xtc_scope_t *s)
{
	struct xtc_proc *p;
	if (s == NULL)
		return;
	p = s->owner;
#if XTC_DST_BUG(XTC_DST_BUG_SCOPE_UNMASKED_FIN)
	__scope_drop_marker(p, s);
	__scope_run(s);
	__os_free(s);
#else
	/* Mask only the proc running the close: draining a latched kill
	 * exits the running fiber, which must be the scope's owner. */
	if (p != __proc_reanchor(__current_proc))
		p = NULL;
	if (p != NULL) {
		__mask_depth_inc(p);
		s->closing = 1;
	}
	__scope_run(s);
	__scope_drop_marker(s->owner, s);
	__os_free(s);
	if (p != NULL) {
		__mask_depth_dec(p);
		/* A kill latched in a finalizer fires now: may not return. */
		__mask_drain(p);
	}
#endif
}

/* PUBLIC: int xtc_bracket __P((int (*)(void **, void *), int (*)(void *, void *), void (*)(void *, void *), void *)); */
struct __bracket_rel {
	void  *res;
	void (*release)(void *, void *);
	void  *ud;
};
static void
__bracket_release_cb(void *arg)
{
	struct __bracket_rel *br = arg;
	if (br == NULL)
		return;
	if (br->release != NULL)
		br->release(br->res, br->ud);
	__os_free(br);
}
int
xtc_bracket(int (*acquire)(void **res, void *ud),
            int (*use)(void *res, void *ud),
            void (*release)(void *res, void *ud),
            void *ud)
{
	struct xtc_proc *p = __current_proc;
	void *res = NULL;
	int arc, urc;
	if (acquire == NULL || use == NULL || release == NULL)
		return XTC_E_INVAL;
	if (p == NULL) {
		/* Off a proc there is no scope/kill machinery: still honor the
		 * acquire/use/guaranteed-release contract directly. */
		if ((arc = acquire(&res, ud)) != XTC_OK)
			return arc;
		urc = use(res, ud);
		release(res, ud);
		return urc;
	}
	/* Acquire runs ABORT-MASKED so a kill cannot fire between the
	 * resource becoming live and its release being registered -- the
	 * A1+A2 pairing.  The mask is held across acquire + the defer, then
	 * dropped for use(). */
	__mask_depth_inc(p);
	arc = acquire(&res, ud);
	if (arc != XTC_OK) {
		__mask_depth_dec(p);
		__mask_drain(p);
		return arc;
	}
	{
		struct xtc_scope *s = xtc_scope_enter();
		struct __bracket_rel *br = NULL;
		if (s == NULL) {
			/* Cannot guarantee release via a scope; release now
			 * (still masked) and fail rather than leak. */
			release(res, ud);
			__mask_depth_dec(p);
			__mask_drain(p);
			return XTC_E_RESOURCE;
		}
		if (__os_calloc(1, sizeof *br, (void **)&br) != XTC_OK) {
			xtc_scope_leave(s);
			release(res, ud);
			__mask_depth_dec(p);
			__mask_drain(p);
			return XTC_E_RESOURCE;
		}
		br->res = res;
		br->release = release;
		br->ud = ud;
		(void)xtc_scope_defer(s, __bracket_release_cb, br);
		/* Release is now registered on every exit path.  Drop the mask
		 * (honoring a deferred kill) and run use(). */
		__mask_depth_dec(p);
		__mask_drain(p);        /* if killed, scope unwind releases */
		urc = use(res, ud);
		xtc_scope_leave(s);     /* runs release + frees br */
		return urc;
	}
}

/* PUBLIC: int xtc_down_decode __P((const void *, size_t, xtc_pid_t *, int *)); */
int
xtc_down_decode(const void *msg, size_t len, xtc_pid_t *out_pid,
                int *out_reason)
{
	/* Decode a DOWN signal without the caller hand-rolling the packed
	 * layout (a footgun: an unpacked mirror struct misreads reason).
	 * We read it through the same packed shape used to send it. */
	XTC_PACK_PUSH
	struct {
		uint8_t   kind;
		uint64_t  ref;
		xtc_pid_t pid;
		int       reason;
	} XTC_PACKED d;
	XTC_PACK_POP
	if (msg == NULL || len < sizeof d)
		return XTC_E_INVAL;
	memcpy(&d, msg, sizeof d);
	if (d.kind != 'D')
		return XTC_E_INVAL;     /* not a DOWN message */
	if (out_pid != NULL) *out_pid = d.pid;
	if (out_reason != NULL) *out_reason = d.reason;
	return XTC_OK;
}

/* PUBLIC: int xtc_down_info __P((const void *, size_t, xtc_down_info_t *)); */
int
xtc_down_info(const void *msg, size_t len, xtc_down_info_t *out)
{
	const uint8_t *k = msg;
	XTC_PACK_PUSH
	struct dmsg {
		uint8_t   kind;
		uint64_t  ref;
		xtc_pid_t pid;
		int       reason;
		uint8_t   exit_kind;
	} XTC_PACKED;
	struct emsg {
		uint8_t   kind;
		int       reason;
		xtc_pid_t pid;
		uint8_t   exit_kind;
	} XTC_PACKED;
	XTC_PACK_POP
	xtc_down_info_t info;
	int ek;

	if (msg == NULL || len < 1 || !__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;

	if (*k == 'D') {
		struct dmsg d;
		/* Accept both the current layout (with exit_kind) and an
		 * older/shorter DOWN without it: if the extra byte is absent
		 * we derive the kind from the reason value. */
		size_t base = offsetof(struct dmsg, exit_kind);
		if (len < base) return XTC_E_INVAL;
		memset(&d, 0, sizeof d);
		memcpy(&d, msg, len < sizeof d ? len : sizeof d);
		info.pid    = d.pid;
		info.reason = d.reason;
		info.ref    = d.ref;
		ek = (len >= sizeof d) ? d.exit_kind : -1;
	} else if (*k == 'E') {
		struct emsg e;
		size_t base = offsetof(struct emsg, exit_kind);
		if (len < base) return XTC_E_INVAL;
		memset(&e, 0, sizeof e);
		memcpy(&e, msg, len < sizeof e ? len : sizeof e);
		info.pid    = e.pid;
		info.reason = e.reason;
		info.ref    = 0;   /* a link EXIT carries no monitor ref */
		ek = (len >= sizeof e) ? e.exit_kind : -1;
	} else {
		return XTC_E_INVAL;
	}

	/* Map the on-wire exit_kind byte (or a derived value for an older
	 * sender) to the classified fields. */
	if (xtc_down_is_noproc(info.reason)) {
		info.kind = XTC_DOWN_KIND_NOPROC;
	} else if (ek == 2) {
		info.kind = XTC_DOWN_KIND_SIGNAL;
		info.signal = info.reason;
	} else if (ek == 5) {
		info.kind = XTC_DOWN_KIND_KILLED;
		info.exit_code = info.reason;
	} else if (ek == 4) {
		info.kind = XTC_DOWN_KIND_NOCONNECTION;
	} else if (ek == 1) {
		info.kind = XTC_DOWN_KIND_EXIT;
		info.exit_code = info.reason;
	} else if (ek == 0) {
		info.kind = XTC_DOWN_KIND_CLEAN;
	} else {
		/* No exit_kind byte (older sender): fall back to the legacy
		 * numeric convention so a downgraded peer still classifies. */
		if (info.reason == 0)
			info.kind = XTC_DOWN_KIND_CLEAN;
		else if (info.reason >= 1 && info.reason <= 255) {
			info.kind = XTC_DOWN_KIND_SIGNAL;
			info.signal = info.reason;
		} else {
			info.kind = XTC_DOWN_KIND_EXIT;
			info.exit_code = info.reason;
		}
	}
	return __xtc_sized_out(out, &info, sizeof info);
}

/*
 * Take the entries whose peer has exited off p's list and return them, for
 * the caller to let go once it has dropped p's table lock, which it holds.
 * Acts only when the list has doubled since the last time, so the list stays
 * within twice the live links plus a constant, and each push costs amortized
 * O(1).  (Taking an entry off at its peer's exit would search the list: a
 * proc with many links would pay its length at every exit.)
 */
static struct link_entry *
__link_sweep_locked(struct xtc_proc *p)
{
	struct link_entry **pp = &p->links, *e, *gone = NULL;

	if (p->link_n < p->link_sweep_at)
		return NULL;
	while ((e = *pp) != NULL) {
		if (xtc_atomic_load_i32(&e->link->refs, xtc_mo_acquire) == 1) {
			*pp = e->next;
			e->next = gone;
			gone = e;
			p->link_n--;
		} else {
			pp = &e->next;
		}
	}
	p->link_sweep_at = p->link_n < 32 ? 64 : 2 * p->link_n;
	return gone;
}

/*
 * Cross-loop link/monitor safety.
 *
 * self->links / self->monitors are mutated only by the owning fiber, so
 * they need no lock.  But xtc_link / xtc_monitor also push an entry onto
 * the PEER's list (peer->links / peer->monitored_by), and the peer may
 * live on another loop / OS thread and may be exiting concurrently --
 * __notify_links_and_monitors walks and frees those lists and then frees
 * the proc struct.  Two races follow if the peer push is unlocked: a
 * torn list (concurrent push vs. walk) and a use-after-free of the peer
 * struct itself (push vs. __os_free).
 *
 * The peer's TABLE lock (the per-loop slot table lock, which already
 * guards slot existence + generation) is the serialization point.  A
 * peer push takes that lock, re-validates the slot still holds the same
 * proc (gen match), and pushes -- so it cannot run against a freed or
 * recycled struct.  __notify detaches the peer-visible lists AND releases
 * the slot under the same lock, so a push either lands before that (and is
 * notified) or finds the slot gone.  `alive` is not asked: it goes to 0
 * before the at-exit callbacks run, and a push that lands while they do is
 * notified after them, as every other one is.
 * Only ONE table lock is ever held at a time (never nested with a send,
 * which takes a peer mbox_lock), so there is no lock-order cycle.
 *
 * Returns 1 if the entry was pushed, 0 if the peer is gone:
 * the caller frees the entry, and reports the death or refuses the call,
 * because the peer's exit will not.
 */
static int
__peer_push_link(xtc_pid_t peer_pid, struct link_entry *e)
{
	xtc_loop_t *lp = NULL;
	struct xtc_proc_table *tbl;
	struct xtc_proc *peer;
	struct link_entry *gone = NULL, *next;
	int pushed = 0;
	peer = __resolve(peer_pid, &lp);
	if (peer == NULL || lp == NULL) { if (peer) __proc_release(peer); return 0; }
	tbl = __table_for(lp, 0);
	if (tbl == NULL) { __proc_release(peer); return 0; }
	(void) __proc_mtx_lock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	if (peer_pid.local_id < tbl->cap &&
	    tbl->slots[peer_pid.local_id].proc == peer &&
	    tbl->slots[peer_pid.local_id].gen == peer_pid.gen) {
		gone = __link_sweep_locked(peer);
		e->next = peer->links;
		peer->links = e;
		peer->link_n++;
		pushed = 1;
	}
	(void) __proc_mtx_unlock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	__proc_release(peer);
	for (; gone != NULL; gone = next) {
		next = gone->next;
		__link_put(gone);
	}
	return pushed;
}

/*
 * Take one entry off proc `peer_pid`'s link list, under that proc's table
 * lock, as __peer_push_link puts one on: a proc on another loop adds and
 * takes entries in the same list.  The entry is the one of link `which`, or
 * without one the newest that names `named`.  Returns it, for the caller to
 * let go, or NULL: a proc that is gone (or exiting: __notify detached its
 * lists) has none.
 */
static struct link_entry *
__peer_take_link(xtc_pid_t peer_pid, xtc_pid_t named, const struct link *which)
{
	xtc_loop_t *lp = NULL;
	struct xtc_proc_table *tbl;
	struct xtc_proc *peer;
	struct link_entry **pp, *e = NULL;
	peer = __resolve(peer_pid, &lp);
	if (peer == NULL || lp == NULL) {
		if (peer)
			__proc_release(peer);
		return NULL;
	}
	tbl = __table_for(lp, 0);
	if (tbl == NULL) {
		__proc_release(peer);
		return NULL;
	}
	(void) __proc_mtx_lock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	if (peer_pid.local_id < tbl->cap &&
	    tbl->slots[peer_pid.local_id].proc == peer &&
	    tbl->slots[peer_pid.local_id].gen == peer_pid.gen) {
		for (pp = &peer->links; *pp != NULL; pp = &(*pp)->next) {
			if (which != NULL ? (*pp)->link == which :
			                    xtc_pid_eq((*pp)->peer, named)) {
				e = *pp;
				*pp = e->next;
				peer->link_n--;
				break;
			}
		}
	}
	(void) __proc_mtx_unlock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	__proc_release(peer);
	return e;
}

static int
__peer_push_monitored_by(xtc_pid_t peer_pid, struct mon_entry *m)
{
	xtc_loop_t *lp = NULL;
	struct xtc_proc_table *tbl;
	struct xtc_proc *peer;
	int pushed = 0;
	peer = __resolve(peer_pid, &lp);
	if (peer == NULL || lp == NULL) { if (peer) __proc_release(peer); return 0; }
	tbl = __table_for(lp, 0);
	if (tbl == NULL) { __proc_release(peer); return 0; }
	(void) __proc_mtx_lock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	if (peer_pid.local_id < tbl->cap &&
	    tbl->slots[peer_pid.local_id].proc == peer &&
	    tbl->slots[peer_pid.local_id].gen == peer_pid.gen) {
		m->next = peer->monitored_by;
		peer->monitored_by = m;
		pushed = 1;
	}
	(void) __proc_mtx_unlock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	__proc_release(peer);
	return pushed;
}

/* PUBLIC: int xtc_link __P((xtc_pid_t)); */
int
xtc_link(xtc_pid_t other)
{
	struct xtc_proc *self = __current_proc;
	struct link *l;
	struct link_entry *mine, *theirs;
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_link", "PROC");
	l = __link_alloc(self->pid, other);
	if (l == NULL)
		return XTC_E_NOMEM;
	mine = &l->end[0];
	theirs = &l->end[1];
	/* Our own list under the lock too: a peer's unlink drops from it.
	 * It fails only in a payload destructor that runs as this proc's
	 * mailbox is freed, past the exit that would report the link. */
	if (!__peer_push_link(self->pid, mine)) {
		__link_put(mine);
		__link_put(theirs);
		return XTC_E_STATE;
	}
	/*
	 * This push says, under the peer's table lock, whether the peer's
	 * exit will see the link.  If not, the peer is gone: it was before
	 * the call, or it finished exiting during it.  Checking any earlier
	 * decides nothing.
	 */
	if (!__peer_push_link(other, theirs)) {
		if (__peer_take_link(self->pid, other, l) != NULL)
			__link_put(mine);
		__link_put(theirs);
		return XTC_DST_BUG(XTC_DST_BUG_LINK_UNREPORTED) ? XTC_OK :
		                                                  XTC_E_INVAL;
	}
	return XTC_OK;
}

/* PUBLIC: int xtc_unlink __P((xtc_pid_t)); */
int
xtc_unlink(xtc_pid_t other)
{
	struct xtc_proc *self = __current_proc;
	struct link_entry *e, *theirs;
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_unlink", "PROC");
	/* Both entries of one link, ours and the peer's: with only ours gone
	 * the peer's exit still reached this proc. */
	e = __peer_take_link(self->pid, other, NULL);
	if (e != NULL) {
		theirs = __peer_take_link(other, self->pid, e->link);
		if (theirs != NULL)
			__link_put(theirs);
		__link_put(e);
	}
	return XTC_OK;
}

/* PUBLIC: int xtc_proc_trap_exit __P((int)); */
/*
 * Set whether the CALLING proc traps exits: when on, a linked peer's
 * exit (normal or not) arrives as an 'E' message instead of killing this
 * proc.  Returns the previous setting (0/1), or XTC_E_INVAL off a proc.
 */
int
xtc_proc_trap_exit(int on)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_proc_trap_exit",
		    "PROC");
	return xtc_atomic_exchange_i32(&self->trap_exit, on ? 1 : 0,
	    xtc_mo_relaxed);
}

static int __monitor(struct xtc_proc *, xtc_pid_t, xtc_pid_t, uint64_t *);

/* PUBLIC: int xtc_monitor __P((xtc_pid_t, uint64_t *)); */
int
xtc_monitor(xtc_pid_t target, uint64_t *out_ref)
{
	struct xtc_proc *self = __current_proc;
	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_monitor", "PROC");
	return __monitor(self, self->pid, target, out_ref);
}

/* A monitor whose DOWN goes to another proc: see proc_int.h. */
int
__xtc_monitor_for(xtc_pid_t watcher, xtc_pid_t target)
{
	if (xtc_pid_is_none(watcher))
		return XTC_E_INVAL;
	return __monitor(NULL, watcher, target, NULL);
}

/* Whether the caller's monitor `ref` is yet to fire: see proc_int.h. */
int
__xtc_monitor_pending(uint64_t ref)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	struct mon_entry *w;

	if (self == NULL || ref == 0)
		return 0;
	for (w = self->monitors; w != NULL; w = w->next)
		if (w->ref == ref)
			return xtc_atomic_load_i32(&w->refs, xtc_mo_acquire) > 1;
	return 0;
}

/*
 * Send `watcher` the DOWN for a monitor of a proc that is gone.  Erlang
 * semantics: a monitor of a dead process delivers a DOWN at once rather
 * than failing, which a target spawned on another running loop can meet
 * by finishing first.  The real exit reason is lost with the proc, so the
 * DOWN says XTC_DOWN_NOPROC, which is neither a signal number nor an
 * XTC_E_ code: a supervisor can tell "already gone" from a fault.
 * Returns XTC_E_NOMEM when the DOWN could not be sent, or XTC_OK, also
 * for a watcher that is itself gone.
 */
static int
__mon_noproc(xtc_pid_t watcher, xtc_pid_t target, uint64_t ref)
{
	XTC_PACK_PUSH
	struct {
		uint8_t kind;
		uint64_t ref;
		xtc_pid_t pid;
		int     reason;
		uint8_t exit_kind;
	} XTC_PACKED down = { 'D', ref, target, XTC_DOWN_NOPROC, 3 };
	XTC_PACK_POP

	/* XTC_CONTROL_BOUND: one per monitor of a dead pid, to the watcher
	 * (the caller itself for xtc_monitor). */
	return __xtc_send_control(NULL, watcher, &down, sizeof down, NULL,
	           XTC_MK_SYS) == XTC_E_NOMEM ?
	    XTC_E_NOMEM :
	    XTC_OK;
}

/*
 * Monitor `target` for `watcher`.  With `self` (the caller, and the
 * watcher) the watcher's entry goes on self's list, where xtc_demonitor
 * finds it.  Without one the target's entry is the only holder of the
 * watcher's, so nothing can cancel the monitor and the target's exit
 * frees it.  Either way XTC_OK means that one DOWN was or will be sent.
 */
static int
__monitor(struct xtc_proc *self, xtc_pid_t watcher, xtc_pid_t target,
    uint64_t *out_ref)
{
	struct mon_entry *me, *m2;
	uint64_t ref;
	int rc;

	me = __mon_alloc();
	m2 = __mon_alloc();
	if (me == NULL || m2 == NULL) {
		if (me != NULL)
			__mon_free(me);
		if (m2 != NULL)
			__mon_free(m2);
		return XTC_E_NOMEM;
	}
	ref = xtc_atomic_fetch_add_u64(&__mon_ref_seq, 1, xtc_mo_relaxed) + 1;
	me->ref = m2->ref = ref;
	me->target = m2->target = target;
	me->watcher = m2->watcher = watcher;
	me->peer = NULL;
	m2->peer = me;
	me->down_queued = me->cancelled = 0;
	/* The target holds `me` once m2 is on its list (it may exit and drop
	 * it at once), so that hold is counted before the push. */
	xtc_atomic_store_i32(&me->refs, self != NULL ? 2 : 1, xtc_mo_relaxed);
	xtc_atomic_store_i32(&m2->refs, 0, xtc_mo_relaxed);
	/*
	 * The push says, under the target's table lock, whether the target's
	 * exit will see the monitor.  If not, the target is gone: it was
	 * before the call, or it finished exiting during it.  Checking any
	 * earlier decides nothing.
	 */
	if (!__peer_push_monitored_by(target, m2)) {
		__mon_free(m2);
		__mon_free(me);
		rc = XTC_DST_BUG(XTC_DST_BUG_MON_UNREPORTED) ? XTC_OK :
		    __mon_noproc(watcher, target, ref);
		if (rc != XTC_OK)
			return rc;
	} else if (self != NULL) {
		__mon_watch_push(self, me);
	}
	if (out_ref) *out_ref = ref;
	return XTC_OK;
}

/*
 * Unlink the target-side entry of the watcher entry `w` from the target's
 * monitored_by list, under the target's table lock (as
 * __peer_push_monitored_by pushes it).  Returns the unlinked entry, or
 * NULL if the target has exited (its exit detached the list and will drop
 * the entry itself) or the entry is not there.
 */
static struct mon_entry *
__peer_drop_monitored_by(xtc_pid_t peer_pid, const struct mon_entry *w)
{
	xtc_loop_t *lp = NULL;
	struct xtc_proc_table *tbl;
	struct xtc_proc *peer;
	struct mon_entry **pp, *m = NULL;
	peer = __resolve(peer_pid, &lp);
	if (peer == NULL || lp == NULL) {
		if (peer)
			__proc_release(peer);
		return NULL;
	}
	tbl = __table_for(lp, 0);
	if (tbl == NULL) {
		__proc_release(peer);
		return NULL;
	}
	(void)__proc_mtx_lock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	if (peer_pid.local_id < tbl->cap &&
	    tbl->slots[peer_pid.local_id].proc == peer &&
	    tbl->slots[peer_pid.local_id].gen == peer_pid.gen) {
		for (pp = &peer->monitored_by; *pp != NULL; pp = &(*pp)->next)
			if ((*pp)->peer == w) {
				m = *pp;
				*pp = m->next;
				break;
			}
	}
	(void)__proc_mtx_unlock(&tbl->stripes[__pt_stripe(peer_pid.local_id)]);
	__proc_release(peer);
	return m;
}

/* A DOWN the library sent for monitor `ref`. */
static int
__env_is_down(const struct envelope *e, uint64_t ref)
{
	const unsigned char *d = __env_payload(e);
	uint64_t r;
	if (__env_kind(e) != XTC_MK_SYS || e->size < 1 + sizeof r ||
	    d[0] != 'D')
		return 0;
	memcpy(&r, d + 1, sizeof r);
	return r == ref;
}

/*
 * Remove and free the DOWN for monitor `ref` from the calling proc's save
 * queue and mailbox, if it is there.  Owner only: the save queue is the
 * owner's, the mailbox is walked under mbox_lock.
 */
static void
__mbox_flush_down(struct xtc_proc *self, uint64_t ref)
{
	struct envelope **pp, *e, *prev = NULL, *found = NULL;

	for (pp = &self->save_head; (e = *pp) != NULL; pp = &e->next) {
		if (__env_is_down(e, ref)) {
			__saveq_unlink(self, pp, e, prev);
			__env_free(e);
			__room_check(self);
			return;
		}
		prev = e;
	}
	prev = NULL;
	(void)__proc_mtx_lock(&self->mbox_lock);
	for (pp = &self->mbox_head; (e = *pp) != NULL; pp = &e->next) {
		if (__env_is_down(e, ref)) {
			*pp = e->next;
			if (self->mbox_tail == e)
				self->mbox_tail = prev;
			self->mbox_n--;
			if (self->mbox_wm_lvl > 0 &&
			    self->mbox_n < self->mbox_wm_lvl)
				self->mbox_wm_fired = 0;
			found = e;
			break;
		}
		prev = e;
	}
	(void)__proc_mtx_unlock(&self->mbox_lock);
	__env_free(found);
	__room_check(self);
}

/* PUBLIC: int xtc_demonitor __P((uint64_t, int)); */
/*
 * Turn off a monitor the calling proc created (xtc_monitor,
 * xtc_proc_spawn_monitor).  XTC_OK: it was on and is now off; no DOWN for
 * it reached the mailbox and none will.  XTC_E_NOTFOUND: there is no such
 * monitor on, because its DOWN was already delivered (or ref is not one
 * of the caller's).  XTC_DEMONITOR_FLUSH also removes that DOWN from the
 * mailbox, so after it no DOWN with this ref is or will be in the
 * caller's mailbox, whichever code is returned.
 *
 * The race with the target's exit is decided under the caller's own
 * mbox_lock, which every DOWN delivery takes: either the DOWN was queued
 * first (down_queued, the monitor fired) or the monitor is cancelled
 * first and the delivery drops the DOWN.  The target-side entry is then
 * unlinked, so a long-lived target that is called many times does not
 * keep one entry per finished call until it exits.
 */
int
xtc_demonitor(uint64_t ref, int flags)
{
	struct xtc_proc *self = __proc_reanchor(__current_proc);
	struct mon_entry **pp, *w = NULL, *t;
	int fired = 1;

	if (self == NULL)
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_demonitor", "PROC");
	if (ref == 0 || (flags & ~XTC_DEMONITOR_FLUSH) != 0)
		return XTC_E_INVAL;
	for (pp = &self->monitors; *pp != NULL; pp = &(*pp)->next)
		if ((*pp)->ref == ref) {
			w = *pp;
			*pp = w->next;
			self->mon_n--;
			break;
		}
	if (w != NULL) {
		(void)__proc_mtx_lock(&self->mbox_lock);
		fired = w->down_queued;
		if (!fired)
			w->cancelled = 1;
		(void)__proc_mtx_unlock(&self->mbox_lock);
		if (!fired &&
		    (t = __peer_drop_monitored_by(w->target, w)) != NULL) {
			__mon_free(t);
			__mon_put(w); /* the target's hold */
		}
		__mon_put(w); /* the list's hold */
	}
	if (fired && (flags & XTC_DEMONITOR_FLUSH) != 0)
		__mbox_flush_down(self, ref);
	return fired ? XTC_E_NOTFOUND : XTC_OK;
}

/* On exit: notify links + monitors. */
static void
__notify_links_and_monitors(struct xtc_proc *p)
{
	struct link_entry *le, *next_le;
	struct mon_entry  *me, *next_me;
	XTC_PACK_PUSH
	struct {
		uint8_t kind;
		int     reason;
		xtc_pid_t pid;
		uint8_t exit_kind;
	} XTC_PACKED exit_signal = {
		.kind = 'E', .reason = p->exit_reason, .pid = p->pid,
		.exit_kind = (uint8_t)p->exit_kind
	};
	struct {
		uint8_t kind;
		uint64_t ref;
		xtc_pid_t pid;
		int     reason;
		uint8_t exit_kind;
	} XTC_PACKED down_signal;
	XTC_PACK_POP
	struct link_entry *links;
	struct mon_entry  *monitored_by, *monitors;

	/*
	 * Detach the peer-visible lists (links, monitored_by) AND release
	 * the slot under the table lock, so a concurrent cross-loop
	 * __peer_push_link / __peer_push_monitored_by either landed before
	 * this (and is in the detached list, so it gets notified) or finds
	 * the slot already gone (and drops its entry).  After the slot is
	 * released no __resolve can hand this proc out again.  monitors
	 * (the lists WE hold on others) is owner-only, but detach it here
	 * too for uniformity.  Sends/frees run OUTSIDE the lock (xtc_send
	 * takes a peer mbox_lock; never nest two proc locks).
	 */
	{
		struct xtc_proc_table *tbl = __table_for(p->loop, 0);
		unsigned pst = __pt_stripe(p->pid.local_id);
		if (tbl != NULL) (void) __proc_mtx_lock(&tbl->stripes[pst]);
		links = p->links;               p->links = NULL;
		monitored_by = p->monitored_by; p->monitored_by = NULL;
		monitors = p->monitors;         p->monitors = NULL;
		if (tbl != NULL) {
			if (p->pid.local_id < tbl->cap &&
			    tbl->slots[p->pid.local_id].proc == p)
				__table_vacate_locked(tbl, p->pid.local_id);
			(void) __proc_mtx_unlock(&tbl->stripes[pst]);
		}
	}

	/*
	 * NB: every EXIT and DOWN below must be sent while __current_proc is
	 * still p, so its sender (e->from) is p and the simulator's net
	 * latency queues it behind p's in-flight messages to that peer
	 * (__mbox_defer; DELIVERY rule 2 in xtc_proc.h).
	 *
	 * Link semantics (BEAM): a peer that traps exits gets the 'E'
	 * message for every exit, normal or not.  A peer that does not trap
	 * is KILLED with the same reason when this exit is non-normal, and
	 * hears nothing when it is normal.  A peer already gone is a no-op.
	 */
	for (le = links; le != NULL; le = next_le) {
		struct xtc_proc *peer;
		int trap;
		next_le = le->next;
		peer = __resolve(le->peer, NULL);
		if (peer != NULL) {
			trap = xtc_atomic_load_i32(&peer->trap_exit,
			    xtc_mo_relaxed);
			__proc_release(peer);
			if (trap) {
				/* XTC_CONTROL_BOUND: one per link. */
				if (__xtc_send_control(NULL, le->peer,
				        &exit_signal, sizeof exit_signal, NULL,
				        XTC_MK_SYS) != XTC_OK)
					__xtc_tail_emit(XTC_TAIL_SCHED,
					    XTC_TAIL_LIFECYCLE_DROP, p->pid, 0);
			} else if (p->exit_reason != 0) {
				(void)__exit_pid_on(NULL, le->peer,
				    p->exit_reason);
			}
		}
		/* The peer's next link push sweeps its entry out. */
		__link_put(le);
	}

	for (me = monitored_by; me != NULL; me = next_me) {
		next_me = me->next;
		down_signal.kind = 'D';
		down_signal.ref  = me->ref;
		down_signal.pid  = p->pid;
		down_signal.reason = p->exit_reason;
		down_signal.exit_kind = (uint8_t)p->exit_kind;
		/* XTC_CONTROL_BOUND: one per monitor.  A DOWN bypasses the
		 * watcher's mailbox_cap (a dropped DOWN leaves the watcher
		 * waiting forever for a terminal event).  What can still fail
		 * is a watcher already gone, or an allocation; record it
		 * rather than lose it silently.  The direct __send_ex carries
		 * the watcher's entry (__xtc_send_control has no mon). */
		if (__send_ex(NULL, me->watcher, &down_signal,
		        sizeof down_signal, NULL, SEND_CONTROL | XTC_MK_SYS,
		        me->peer, NULL) != XTC_OK)
			__xtc_tail_emit(XTC_TAIL_SCHED,
			    XTC_TAIL_LIFECYCLE_DROP, p->pid, 0);
		/* The DOWN is sent: release the watcher's entry so the
		 * watcher's next monitor push sweeps it out. */
		__mon_put(me->peer);
		__mon_free(me);
	}

	for (me = monitors; me != NULL; me = next_me) {
		next_me = me->next;
		__mon_put(me);
	}

	/* The slot was already released (under the table lock) above, so no
	 * NEW resolver can find this proc.  Drop the owner ref: if an
	 * in-flight cross-thread send / wake still holds a ref (took one in
	 * __table_lookup before we detached), the actual teardown -- mailbox
	 * drain, mbox_lock destroy, free -- is deferred to __proc_free when
	 * that last ref is released, so the sender never touches freed
	 * memory or a destroyed lock. */
	__proc_release(p);
}

/* Final proc teardown, run when the last reference is dropped (owner +
 * any in-flight resolver refs).  Drains the mailbox, destroys the lock,
 * frees the struct.  See the refcount discussion on struct xtc_proc. */
static void
__proc_free(struct xtc_proc *p)
{
	struct envelope *e, *n, *dead;
	(void) __proc_mtx_lock(&p->mbox_lock);
	dead = p->mbox_head;
	p->mbox_head = p->mbox_tail = NULL;
	(void) __proc_mtx_unlock(&p->mbox_lock);
	/* Freed unlocked: a payload destructor may call back in. */
	for (e = dead; e != NULL; e = n) {
		n = e->next;
		/* Planted bug 193, the other drain of a dead mailbox. */
		if (XTC_DST_BUG(XTC_DST_BUG_FDPASS_MBOX_DRAIN_LEAK))
			e->flags &= ~(ENV_F_FD | ENV_F_FDSOCK);
		__env_free(e);
	}
	for (e = p->save_head; e != NULL; e = n) { n = e->next; __env_free(e); }
	p->save_head = p->save_tail = NULL;
	__fly_free_all(p);

	(void)pthread_mutex_destroy(&p->mbox_lock);
	/*
	 * Do NOT touch p->coro here.  This runs when the LAST reference
	 * drops, which can be a resolver on another thread long after the
	 * fiber finished and the loop reclaimed its coro (and reused it for
	 * another proc), so a write through p->coro would land in freed or
	 * foreign memory.  The coro's back-pointer (coro->proc) is only read
	 * by the fiber itself while it runs (__xtc_proc_ctx_save at a yield,
	 * xtc_proc_wait_fd's re-anchor), never after __proc_entry's final
	 * notify, and the loop uses it at DONE only as "this was a proc"
	 * (coro_uctx.c __xtc_coro_step), without dereferencing it.
	 */
	__os_free(p);
}

/* ---------- live introspection (xtc_inspect.h) ---------- */

/* The half of a proc's info read without a lock (see __fill_proc_info). */
static void
__fill_proc_state(struct xtc_proc *p, xtc_proc_info_t *info)
{
	xtc_task_t *task;

	memset(info, 0, sizeof *info);
	info->size = sizeof *info;
	info->pid = p->pid;
	info->alive = xtc_atomic_load_i32(&p->alive, xtc_mo_relaxed);
	info->kill_pending =
	    xtc_atomic_load_i64(&p->kill_pending, xtc_mo_relaxed) ? 1 : 0;
	/* A2 mask state: the supervisor-side "is this fiber killable now?"
	 * signal.  Sampled, like run_state -- and exact for the case that
	 * matters, a fiber wedged inside a critical section, which by
	 * definition is not running and so cannot be mutating them. */
	info->mask_depth = __mask_depth(p);
	info->mask_deferred = __mask_deferred(p) != 0 ? 1 : 0;
	info->stack_size = p->stack_size;
	info->crit_depth =
	    (unsigned)xtc_atomic_load_i32(&p->crit_depth, xtc_mo_relaxed);
	__str_snap(info->name, p->name, sizeof info->name);
	__str_snap(info->label, p->label, sizeof info->label);
	task = xtc_atomic_load_ptr(&p->task, xtc_mo_relaxed);
	if (task != NULL) {
		int st = xtc_atomic_load_i32(&task->state,
		    xtc_mo_relaxed); /* introspection snapshot */
		info->run_state = st;
		if (st == XTC_TS_PARKED) {
			if (xtc_atomic_load_i64(&task->park_fd,
			        xtc_mo_relaxed) != __PARK_TOK_NONE)
				info->park_reason = XTC_PROC_PARK_FD;
			else if (xtc_atomic_load_ptr(&task->park_timer,
			             xtc_mo_relaxed) != NULL)
				info->park_reason = XTC_PROC_PARK_TIMER;
			/* else: possibly a mailbox park -- decided below from
			 * waker_armed, which is read under mbox_lock.  It CANNOT
			 * be decided from park_requested: that flag is a one-shot
			 * the coro substrate CONSUMES and clears when it turns the
			 * yield into the PENDING verdict (coro_uctx.c /
			 * coro_fctx.c / coro_winfiber.c), so by the time the task
			 * is XTC_TS_PARKED it is always 0 -- the old test here was
			 * dead code and EVERY mailbox park reported
			 * XTC_PROC_PARK_NONE.
			 *
			 * Not a cosmetic mislabel: a fiber blocked in xtc_recv
			 * showed as a bare PARKED with NO park source, which is
			 * also what a LOST WAKE looks like.  A consumer chasing a
			 * hang could not tell "parked in recv, waiting for a
			 * message" (healthy) from "parked with its wake dropped"
			 * (a bug), and a queued mailbox plus a sourceless park
			 * reads as the latter. */
		}
	}
	info->mbox_saved = xtc_atomic_load_size(&p->mbox_saved, xtc_mo_relaxed);
}

/* The mailbox half of a proc's info, read under p->mbox_lock. */
static void
__fill_proc_mbox(struct xtc_proc *p, xtc_proc_info_t *info)
{
	/* Mailbox park: waker_armed is the DURABLE fact (set under this lock
	 * before parking in __do_recv, cleared after resuming), so it means
	 * "parked waiting for a mailbox wake" for the whole park -- unlike
	 * park_requested, which the coro substrate has already consumed. */
	if (info->run_state == XTC_TS_PARKED &&
	    info->park_reason == XTC_PROC_PARK_NONE && p->waker_armed)
		info->park_reason = XTC_PROC_PARK_MAILBOX;
	info->mbox_len = p->mbox_n;
	info->mbox_peak = p->mbox_peak;
	info->mbox_cap = p->mbox_cap;
	info->mbox_recv_total = p->mbox_recv_total;
	info->mbox_drop_total = p->mbox_drop_total;
}

/*
 * Fill *info from a proc.  Called with no lock held by the caller; we
 * take the proc's mbox_lock for the mailbox counters (consistent with
 * push/pop, which hold it).  The run state is sampled from the task
 * without a lock -- a best-effort snapshot, as documented.  Link and
 * monitor lists are deliberately not traversed (the owner mutates them
 * lock-free; a cross-thread walk would race).
 */
static void
__fill_proc_info(struct xtc_proc *p, xtc_proc_info_t *info)
{
	__fill_proc_state(p, info);
	(void) __proc_mtx_lock(&p->mbox_lock);
	__fill_proc_mbox(p, info);
	(void) __proc_mtx_unlock(&p->mbox_lock);
}

int
xtc_inspect_procs(xtc_inspect_proc_fn cb, void *user)
{
	xtc_proc_info_t *buf = NULL;
	size_t n = 0, cap = 0;
	int i, rc = XTC_OK;

	if (cb == NULL)
		return XTC_E_INVAL;

	/*
	 * Hold __lt_lock for the whole collection: it serializes against
	 * loop registration and table teardown (loop_fini), so no table
	 * is freed mid-walk.  Under it we take each table's lock; a
	 * non-NULL slot is a proc that has not reached __table_release
	 * (which needs that same lock), hence not yet freed.  We copy
	 * into a buffer and invoke the callback only AFTER every lock is
	 * dropped, so the callback may call back into the proc/loop APIs.
	 */
	(void) __proc_mtx_lock(&__lt_lock);
	for (i = 0; i < LOOP_TABLE_MAX; i++) {
		struct xtc_proc_table *tbl =
		    xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
		size_t s;
		if (xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed) ==
		        NULL ||
		    tbl == NULL)
			continue;
		(void) __pt_lock_all(tbl);
		for (s = 0; s < tbl->cap; s++) {
			struct xtc_proc *p = tbl->slots[s].proc;
			if (p == NULL)
				continue;
			if (n == cap) {
				size_t ncap = cap ? cap * 2 : 32;
				xtc_proc_info_t *nb;
				if (__os_realloc(buf, ncap * sizeof *nb,
				    (void **)&nb) != XTC_OK) {
					(void) __pt_unlock_all(tbl);
					(void) __proc_mtx_unlock(&__lt_lock);
					__os_free(buf);
					return XTC_E_NOMEM;
				}
				buf = nb;
				cap = ncap;
			}
			__fill_proc_info(p, &buf[n]);
			n++;
		}
		(void) __pt_unlock_all(tbl);
	}
	(void) __proc_mtx_unlock(&__lt_lock);

	for (i = 0; (size_t)i < n; i++)
		if (cb(&buf[i], user) != 0)
			break;
	__os_free(buf);
	(void)rc;
	return (int)n;
}

/*
 * Copy the pid and name of up to cap live named procs into out, for the
 * dial9 dump (tail.c), and return how many.  It walks the tables under
 * the locks xtc_inspect_procs takes and allocates nothing, so a dump
 * from a fault handler is best-effort exactly as the crash dump's proc
 * list is: a fault taken while one of these locks was held blocks here.
 * A name is written before its proc is published and never changes, so
 * a plain copy under the table lock is enough.
 */
size_t
__xtc_proc_names(struct __xtc_tail_name *out, size_t cap)
{
	size_t n = 0, s;
	int i;

	(void) __proc_mtx_lock(&__lt_lock);
	for (i = 0; i < LOOP_TABLE_MAX && n < cap; i++) {
		struct xtc_proc_table *tbl =
		    xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
		if (xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed) ==
		        NULL ||
		    tbl == NULL)
			continue;
		(void) __pt_lock_all(tbl);
		for (s = 0; s < tbl->cap && n < cap; s++) {
			struct xtc_proc *p = tbl->slots[s].proc;
			if (p == NULL || p->name[0] == '\0')
				continue;
			out[n].pid = p->pid;
			(void)xtc_strlcpy(out[n].name, p->name,
			    sizeof out[n].name);
			n++;
		}
		(void) __pt_unlock_all(tbl);
	}
	(void) __proc_mtx_unlock(&__lt_lock);
	return n;
}

/* One loop's snapshot, with its proc count counted by the caller. */
static void
__fill_loop_info(xtc_loop_t *loop, size_t procs, xtc_loop_info_t *info)
{
	info->size = sizeof *info;
	info->loop_id = (int)loop->id;
	info->n_procs = (int)procs;
	info->n_alive = xtc_atomic_load_i32(&loop->n_alive, xtc_mo_relaxed);
	info->tasks_run =
	    xtc_atomic_load_u64(&loop->n_tasks_run, xtc_mo_relaxed);
	info->steals = xtc_atomic_load_u64(&loop->n_steals, xtc_mo_relaxed);
	info->timers_held =
	    xtc_atomic_load_i32(&loop->n_timer_handles, xtc_mo_relaxed);
}

int
xtc_inspect_loops(xtc_inspect_loop_fn cb, void *user)
{
	xtc_loop_info_t *infos = NULL;
	int n = 0, i;

	if (cb == NULL)
		return XTC_E_INVAL;
	if (__os_malloc(sizeof *infos * LOOP_TABLE_MAX,
	    (void **)&infos) != XTC_OK)
		return XTC_E_NOMEM;

	(void) __proc_mtx_lock(&__lt_lock);
	for (i = 0; i < LOOP_TABLE_MAX; i++) {
		struct xtc_proc_table *tbl =
		    xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
		xtc_loop_t *loop =
		    xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed);
		size_t s, procs = 0;
		if (loop == NULL || tbl == NULL)
			continue;
		(void) __pt_lock_all(tbl);
		for (s = 0; s < tbl->cap; s++)
			if (tbl->slots[s].proc != NULL)
				procs++;
		(void) __pt_unlock_all(tbl);
		__fill_loop_info(loop, procs, &infos[n]);
		n++;
	}
	(void) __proc_mtx_unlock(&__lt_lock);

	for (i = 0; i < n; i++)
		if (cb(&infos[i], user) != 0)
			break;
	__os_free(infos);
	return n;
}

/*
 * Take m for the crash dump, or give up: a lock still held after a
 * hundred tries is likely one a faulted thread holds and will never
 * release.  1 if taken.
 */
static int
__crash_trylock(pthread_mutex_t *m)
{
	int i;

	for (i = 0; i < 100; i++) {
		if (pthread_mutex_trylock(m) == 0)
			return 1;
		(void)sched_yield();
	}
	return 0;
}

/*
 * The crash dump's walk of the loops (loop_cb) or the procs (proc_cb),
 * for the crash handlers (dump.c): the walks of xtc_inspect_loops and
 * xtc_inspect_procs, without their heap buffer, and without waiting on a
 * lock.  A loop whose table it cannot lock is left out, and a proc
 * whose mailbox it cannot lock is shown without its mailbox counters
 * (mbox_cap 0, which a live proc's never is); the result counts both, or
 * is -1 when even the loop registry was busy.
 * The callbacks run under the table locks, so they must not call into
 * the proc layer.  One callback per call; the other is NULL.
 */
int
__xtc_proc_crash_walk(xtc_inspect_loop_fn loop_cb, xtc_inspect_proc_fn proc_cb,
    void *user)
{
	xtc_loop_info_t li;
	xtc_proc_info_t pi;
	unsigned st;
	size_t s, procs;
	int i, skipped = 0;

	if (!__crash_trylock(&__lt_lock))
		return -1;
	for (i = 0; i < LOOP_TABLE_MAX; i++) {
		struct xtc_proc_table *tbl =
		    xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
		xtc_loop_t *loop =
		    xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed);
		if (loop == NULL || tbl == NULL)
			continue;
		for (st = 0; st < XTC_PT_NSTRIPES; st++)
			if (!__crash_trylock(&tbl->stripes[st]))
				break;
		if (st < XTC_PT_NSTRIPES) {
			while (st-- > 0)
				(void)pthread_mutex_unlock(&tbl->stripes[st]);
			skipped++;
			continue;
		}
		procs = 0;
		for (s = 0; s < tbl->cap; s++) {
			struct xtc_proc *p = tbl->slots[s].proc;
			if (p == NULL)
				continue;
			procs++;
			if (proc_cb == NULL)
				continue;
			__fill_proc_state(p, &pi);
			if (__crash_trylock(&p->mbox_lock)) {
				__fill_proc_mbox(p, &pi);
				(void)pthread_mutex_unlock(&p->mbox_lock);
			} else {
				skipped++;
			}
			(void)proc_cb(&pi, user);
		}
		if (loop_cb != NULL) {
			__fill_loop_info(loop, procs, &li);
			(void)loop_cb(&li, user);
		}
		for (st = XTC_PT_NSTRIPES; st-- > 0; )
			(void)pthread_mutex_unlock(&tbl->stripes[st]);
	}
	(void)pthread_mutex_unlock(&__lt_lock);
	return skipped;
}

int
xtc_proc_info(xtc_pid_t pid, xtc_proc_info_t *out)
{
	xtc_proc_info_t full;
	int i, found = 0;

	/* Fill a library-sized copy, then hand back only out->size bytes:
	 * an older caller's smaller struct is never written past its end. */
	if (!__XTC_SIZED_OUT_OK(out))
		return XTC_E_INVAL;

	(void) __proc_mtx_lock(&__lt_lock);
	for (i = 0; i < LOOP_TABLE_MAX && !found; i++) {
		struct xtc_proc_table *tbl =
		    xtc_atomic_load_ptr(&__lt[i].tbl, xtc_mo_relaxed);
		size_t s;
		if (xtc_atomic_load_ptr(&__lt[i].loop, xtc_mo_relaxed) ==
		        NULL ||
		    tbl == NULL)
			continue;
		(void) __pt_lock_all(tbl);
		for (s = 0; s < tbl->cap; s++) {
			struct xtc_proc *p = tbl->slots[s].proc;
			if (p != NULL && xtc_pid_eq(p->pid, pid)) {
				__fill_proc_info(p, &full);
				found = 1;
				break;
			}
		}
		(void) __pt_unlock_all(tbl);
	}
	(void) __proc_mtx_unlock(&__lt_lock);
	if (!found)
		return XTC_E_NOTFOUND;
	return __xtc_sized_out(out, &full, sizeof full);
}

/* ---------- process runtime introspection (xtc_runtime.h) ---------- */

int
xtc_runtime_info(xtc_runtime_info_t *uout)
{
	xtc_runtime_info_t full, *out = &full;
	int n;

	if (!__XTC_SIZED_OUT_OK(uout))
		return XTC_E_INVAL;
	memset(&full, 0, sizeof full);
	full.size = sizeof full;

	/* n_loops: the executor the caller runs on.  xtc_shard_count()
	 * returns that executor's loop count on a multi-loop loop, 1 on
	 * a standalone loop, and 0 off any loop -- map the off-loop case
	 * (no thread-local current executor to consult) to 1. */
	n = xtc_shard_count();
	out->n_loops = n > 0 ? n : 1;

	out->n_cpus_online = __os_ncpus();
	out->n_cpus_perf   = __os_ncpus_perf();
	out->n_cpus_effic  = __os_ncpus_effic();
	out->numa_nodes    = __os_numa_nnodes();

	/* Memory: libxtc has no process-global / default resource
	 * accountant, and these fields are not the OS RSS.  Report 0
	 * ("no cap / unknown"); see xtc_runtime.h. */
	out->mem_cap_bytes  = 0;
	out->mem_used_bytes = 0;

	return __xtc_sized_out(uout, &full, sizeof full);
}

/* ---------- causal tracing public API (xtc_trace.h) ---------- */

int
xtc_trace_enable(int on)
{
	return xtc_atomic_exchange_i32(&__trace_on, on ? 1 : 0, xtc_mo_relaxed);
}

int
xtc_trace_reset(void)
{
	(void) __proc_mtx_lock(&__trace_lock);
	__trace_seq = 0;
	(void) __proc_mtx_unlock(&__trace_lock);
	return XTC_OK;
}

uint64_t
xtc_hlc_now(void)
{
	return xtc_atomic_load_u64(&__g_hlc, xtc_mo_relaxed);
}

static int
__trace_rec_cmp(const void *a, const void *b)
{
	uint64_t x = ((const xtc_trace_rec_t *)a)->hlc;
	uint64_t y = ((const xtc_trace_rec_t *)b)->hlc;
	return (x > y) - (x < y);
}

int
xtc_trace_dump(xtc_trace_fn cb, void *user)
{
	xtc_trace_rec_t *snap = NULL;
	uint64_t n, start, i;

	if (cb == NULL)
		return XTC_E_INVAL;

	(void) __proc_mtx_lock(&__trace_lock);
	n = __trace_seq < XTC_TRACE_RING ? __trace_seq : XTC_TRACE_RING;
	if (n > 0) {
		if (__os_malloc((size_t)n * sizeof *snap, (void **)&snap)
		    != XTC_OK) {
			(void) __proc_mtx_unlock(&__trace_lock);
			return XTC_E_NOMEM;
		}
		start = __trace_seq - n;
		for (i = 0; i < n; i++)
			snap[i] = __trace_ring[(start + i) % XTC_TRACE_RING];
	}
	(void) __proc_mtx_unlock(&__trace_lock);

	/* Present in causal (HLC-ascending) order. */
	if (n > 1)
		qsort(snap, (size_t)n, sizeof *snap, __trace_rec_cmp);
	for (i = 0; i < n; i++)
		if (cb(&snap[i], user) != 0)
			break;
	__os_free(snap);
	return (int)n;
}
