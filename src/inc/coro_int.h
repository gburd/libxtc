/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/coro_int.h
 *	Internal types for the L2 coroutine substrate.
 */

#ifndef XTC_CORO_INT_H
#define XTC_CORO_INT_H

#include "coro_select.h"   /* XTC_CORO_FCTX: which substrate is live */

#if defined(_WIN32)
# include <windows.h>
#elif !defined(XTC_CORO_FCTX)
# include <ucontext.h>
#endif

#if !defined(_WIN32)
# include <unistd.h>            /* sysconf */
#endif

#include "xtc_async.h"
#include "loop_int.h"

/*
 * Darwin's x86-64 swapcontext keeps neither MXCSR nor the x87 control
 * word per context: with plain getcontext/makecontext/swapcontext and no
 * libxtc, a fresh context starts with its resumer's rounding mode and
 * flush-to-zero, and the resumer comes back with the fresh one's modes
 * and sticky flags.  glibc, FreeBSD and illumos keep both, measured the
 * same way.  coro_uctx.c carries the two registers itself where this is
 * defined.
 */
#if !defined(_WIN32) && !defined(XTC_CORO_FCTX) && defined(__APPLE__) && \
    defined(__x86_64__)
# define XTC_UCTX_FPENV 1
struct xtc_uctx_fpenv {
	uint32_t mxcsr;   /* control and status */
	uint16_t x87cw;   /* control word */
};
#endif

#if !defined(_WIN32)
/*
 * The size of the inaccessible area below a fiber's stack, in the mmap
 * substrates: a fiber's mapping is [stack, stack + guard + stack_sz), and
 * the usable stack is its upper stack_sz bytes.
 *
 * It is over 64 KiB, and not a page, because a compiler does not by default
 * touch every page of a large frame: a local array bigger than what is left
 * of the stack plus the guard is used past the guard, which usually is in
 * the next fiber's stack.  64 KiB is also the guard gcc's
 * -fstack-clash-protection assumes on AArch64.  The page on top keeps
 * default stacks from lying exactly 128 KiB apart, where they compete for
 * the same TLB sets and a fiber switch is measurably slower.  All of it is
 * address space only.
 *
 * One page on an Intel Mac.  Apple's compiler does touch every page, but
 * on a fiber stack Darwin's probe then reads one word more, about the
 * frame's size below the frame (docs/KNOWN_ISSUES.md, "a large frame on a
 * fiber stack probes past the guard page").  A wide guard would turn that
 * harmless read into a crash for more frames, and catch nothing new.
 */
static inline size_t
__xtc_stack_guard(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	size_t page = pg > 0 ? (size_t)pg : 4096u;

#if defined(__APPLE__) && defined(__x86_64__)
	return page;
#else
	return (size_t)64 * 1024 + page;
#endif
}
#endif

/*
 * The fiber context attached to an xtc_task_t when it was spawned
 * via xtc_coro_spawn.  Lives in the per-task arena (currently malloc).
 */
struct xtc_coro {
#if defined(_WIN32)
	LPVOID       fiber;         /* the coroutine's own Win32 fiber */
	LPVOID       loop_fiber;    /* return-to-loop fiber pointer */
#elif !defined(XTC_CORO_FCTX)
	ucontext_t   ctx;          /* the coroutine's own machine state */
	ucontext_t   loop_ctx;     /* return-to-loop context (set on resume) */
#if defined(XTC_UCTX_FPENV)
	struct xtc_uctx_fpenv fp;  /* this fiber's FP control while away */
#endif
#else
	/* fcontext substrate (coro_fctx.c): a single saved stack pointer.
	 * On make_fcontext it is the fresh entry point; each yield/await
	 * overwrites it with the coroutine's current resume point.  The
	 * scheduler's return point is a per-thread cursor in coro_fctx.c,
	 * not stored here, because coroutines always return to the
	 * scheduler, never directly to one another. */
	void        *fctx;
#endif
	void        *stack;
	size_t       stack_sz;
	xtc_coro_fn  fn;
	void        *arg;
	intptr_t     result;
	int          done;          /* 1 once fn has returned */

	xtc_task_t  *self;          /* back-pointer to our task */
	/*
	 * The proc layer's handle for THIS fiber, published once by
	 * __proc_entry from the fiber itself.
	 *
	 * It exists because __current_proc is a thread-local that
	 * __xtc_fiber_ctx_save/restore carries across a yield, and under the
	 * multi-loop executor the restored value can name a DIFFERENT proc
	 * than the fiber now running -- measured on FreeBSD at 48909 wrong
	 * against 511 right, confirmed independently by locating a stack
	 * address (no thread-local involved) inside the registered coro
	 * stack ranges.  A primitive that registers per-task state must not
	 * act on the wrong proc, so it reads its identity from the running
	 * fiber, and this is that link.  void * to keep the proc layer's
	 * struct out of this header.
	 */
	void        *proc;          /* struct xtc_proc * */
	xtc_task_t  *waiter;        /* task awaiting this one (or NULL) */
	int detached; /* no handle was handed out: reclaim at DONE */

	/*
	 * When non-NULL, this coroutine has just registered itself as
	 * the `waiter` of another and is yielding into the loop with
	 * the intent of staying parked rather than rescheduling.  The
	 * step function reads and clears this flag to decide between
	 * RESCHED and PENDING.
	 */
	struct xtc_coro *_parked_on;

	/*
	 * Sanitizer fiber-switch save token (ASan/TSan/LSan).  Holds this
	 * coro's "fake stack" across a park so __sanitizer_start/finish_
	 * switch_fiber can track the user-space stack switch and stop
	 * mis-attributing stack memory.  Unused (always NULL) in a
	 * non-sanitized build.  See XTC_FIBER_SWITCH_ANNOTATE in
	 * coro_fctx.c / coro_uctx.c.
	 */
	void        *san_fake_stack;

	/*
	 * TSan fiber-IDENTITY token (clang ThreadSanitizer only).  TSan
	 * does NOT implement __sanitizer_*_switch_fiber; it needs each
	 * coroutine represented as a TSan "fiber object" (__tsan_create_
	 * fiber at the first switch into it, __tsan_switch_to_fiber at every
	 * switch, __tsan_destroy_fiber at teardown) so it can carry per-fiber
	 * happens-before across cooperative switches instead of seeing
	 * them as one confused thread.  Distinct from san_fake_stack (the
	 * two sanitizer models are mutually exclusive per build).  NULL
	 * until the coroutine first runs: clang 21's runtime faults in
	 * __tsan_destroy_fiber on a fiber that was never switched to, once
	 * a process has made about 8,000 of them, and a loop destroyed
	 * before it runs leaves exactly such fibers.  Always NULL unless
	 * built with clang -fsanitize=thread.  See
	 * XTC_TSAN_FIBERS in coro_fctx.c / coro_uctx.c.
	 */
	void        *tsan_fiber;

	/* Valgrind stack id from VALGRIND_STACK_REGISTER for this coro's
	 * stack, set whenever `stack` is (coro_common.h). */
	unsigned     vg_stack_id;

	/* The lwlocks this fiber holds (lock_lw.c's struct held_list), or
	 * NULL until its first acquire.  Kept on the coro, not the thread,
	 * because a loop runs many fibers on one thread and a migratable
	 * fiber may release on another; freed with the coro. */
	void        *lw_held;
};

/* Shared by loop.c -- the currently-running coroutine on this loop.  */
extern XTC_THREAD_LOCAL struct xtc_coro *__xtc_current_coro;

/* Forward declarations for the dispatch glue.  */
int  __xtc_coro_step(xtc_task_t *self, void *user);

/*
 * Internal spawn with an explicit pin flag and stack size.  The public
 * xtc_coro_spawn wraps this with pinned=1 (the long-standing default: a
 * coro's task is not work-stealable) and stack_sz=0.  pinned=0 places
 * the task on the stealable deque so it can migrate across loops --
 * used by the proc layer when xtc_proc_opts_t.migratable is set.
 * stack_sz is the fiber's usable stack in bytes, already normalized by
 * __xtc_stack_size_norm; 0 is the process default (xtc_runtime_get_stack_size()).
 * Every coro backend (coro_fctx/uctx/winfiber) defines both.
 */
int  __xtc_async_ex(xtc_loop_t *loop, xtc_coro_fn fn, void *arg, int pinned,
                    size_t stack_sz, xtc_task_t **out_task);

/*
 * Validate a requested fiber stack size and round it up to a whole page:
 * the size xtc_runtime_set_stack_size and xtc_proc_opts_t.stack_size accept.
 * XTC_E_INVAL below the 16 KiB minimum (or when rounding overflows).
 */
int  __xtc_stack_size_norm(size_t bytes, size_t *out);

/* The task wrapping the currently-running coroutine on this thread,
 * or NULL when not running inside a coroutine.  Lets lower-level
 * primitives (e.g. xtc_amutex) find the current task to park it. */
xtc_task_t *__xtc_current_task(void);

/* xtc_loop_destroy: unmap the loop's spare fiber stacks (a no-op for the
 * winfiber substrate, which does not mmap its stacks). */
void __xtc_coro_stack_spare_fini(xtc_loop_t *loop);

/* __xtc_current_coro read through an out-of-line call on the CURRENT
 * thread.  Use this, not the variable, in code that may run after a
 * stack switch on a migratable fiber: compilers keep a thread-local's
 * address live across calls, so a direct read after the fiber resumed
 * on another carrier sees the previous thread's slot. */
struct xtc_coro *__xtc_current_coro_get(void);

/*
 * xtc_coro_join's kill point, at the top of each park round (all three
 * substrates).  The first round has nothing pending unless the kill came
 * first, and a later round runs only after a wake: if that wake was not
 * the target's completion and a kill is pending, stop being the target's
 * waiter (the target's DONE path reads target->waiter on this loop, so
 * this is single-threaded with it) and deliver.  __xtc_fiber_kill_poll
 * unwinds (does not return), or latches the kill under a mask and
 * returns, and the await then re-registers and waits on.
 */
#define AWAIT_KILL_POLL(me, target) do {                                 \
	if (__xtc_fiber_kill_poll != NULL) {                             \
		if ((target)->waiter == (me)->self)                      \
			(target)->waiter = NULL;                         \
		__xtc_fiber_kill_poll();                                 \
	}                                                                \
} while (0)

#endif /* XTC_CORO_INT_H */
