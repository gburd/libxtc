/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_recovery.h
 *	Per-fiber fault containment: the fault guard, the recovery frame a
 *	proc arms with xtc_proc_recovery_arm(), critical sections, at-exit
 *	hooks, and the registry of resources a contained fault releases.
 *	xtc_proc.h includes this header, so a program that includes either
 *	one (or xtc.h) has all of it.
 *
 *	The recovery frame is an opaque type, so this header compiles under
 *	strict ISO C (-std=c11, no POSIX feature macro) and as C++; only a
 *	translation unit that expands xtc_proc_recovery_arm() needs the
 *	POSIX setjmp surface.  On Windows it includes <windows.h>: the macro
 *	calls RtlCaptureContext in the caller's own frame, so the caller's
 *	translation unit needs its declaration.
 */

#ifndef XTC_RECOVERY_H
#define XTC_RECOVERY_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_base.h"
#include "xtc_proc.h" /* xtc_exit_self, for xtc_proc_recovery_arm_clean */

#if (defined(__sun) || defined(__illumos__)) && !defined(__EXTENSIONS__)
/* illumos/Solaris gate sigjmp_buf / sigsetjmp / siglongjmp behind a
 * feature-test macro; under -std=c11 (strict ISO C) <setjmp.h> hides
 * them.  A consumer that includes this PUBLIC header need not know to
 * set the macro itself, so expose the POSIX setjmp surface here before
 * the include.  No effect on other platforms. */
#define __EXTENSIONS__ 1
#endif
#include <setjmp.h>
#if defined(_WIN32)
#include <windows.h> /* CONTEXT, RtlCaptureContext (recovery) */
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct xtc_mctx;

/* ---- R1: per-fiber fault containment ----
 *
 * Turns a real synchronous fault (SIGSEGV / SIGBUS / SIGFPE / SIGILL
 * on POSIX; the equivalent EXCEPTION_* on Windows) inside one
 * coroutine into an unwind of only that process, leaving siblings on
 * the same loop untouched -- the runtime support PG's "let it crash"
 * session containment needs.
 *
 * POSIX: sigaltstack + sigaction + siglongjmp (on macOS the handler
 * returns and the fiber resumes in a function that makes the jump,
 * because siglongjmp there sets every thread's signal mask).  Windows:
 * a Vectored Exception Handler restores the CONTEXT captured at
 * xtc_proc_recovery_arm() (no stack unwind).  Both paths are
 * runtime-verified on their hosts: a contained fault outside a
 * critical section and the library's own locks (below) unwinds the one
 * proc and delivers DOWN to its monitors; one inside either escalates to
 * process abort (POSIX re-raise; Windows EXCEPTION_CONTINUE_SEARCH ->
 * 0xC0000005), preserving PG's critical-section PANIC semantics.
 */
/*
 * The recovery frame a proc arms.  Opaque: libxtc defines it, inside
 * each proc, around the platform's own buffer (a sigjmp_buf on POSIX, a
 * CONTEXT on Windows), and a program only ever holds the pointer the
 * xtc_proc_recovery_arm() macro passes along.  Windows recovery uses
 * CONTEXT capture/restore rather than setjmp/longjmp: the fault is
 * caught by a Vectored Exception Handler that restores the saved
 * CONTEXT via EXCEPTION_CONTINUE_EXECUTION, so the OS reloads the
 * thread's registers and resumes at the capture point.  longjmp out of
 * (or via) a VEH is unsafe: on a fiber stack it walks unwind tables that
 * no longer match and corrupts the CRT; a context restore does no
 * unwinding at all.
 */
typedef struct xtc_recovery_buf xtc_recovery_buf_t;

/* Install the process-wide fault handler.  On POSIX it registers a
 * SIGSEGV/SIGBUS/SIGFPE/SIGILL handler on an alternate signal stack.
 * One call, from any thread, covers every loop: each thread that runs one
 * has an alternate stack of its own.  A thread that already has one of at
 * least 16 KiB (ASan's, a language runtime's) keeps it.  A fault the
 * guard cannot contain (no proc, a critical section, a stack overflow, or
 * one raised while the thread holds a lock of libxtc's or is inside its
 * allocator, as in a callback documented to run under a lock: xtc_proc(3)
 * lists them) goes to the handler the guard displaced -- an application's, a
 * sanitizer's, or xtc_crash_handler_install's (in either install order)
 * -- and then to the default action.  On Windows it registers a
 * Vectored Exception Handler.  Returns XTC_OK; XTC_E_NOMEM when the
 * alternate stack (64 KiB, unmapped when the thread exits) cannot be
 * mapped; XTC_E_INTERNAL when the system refuses the stack or the handler.
 *
 * @context ANY
 */
XTC_API int xtc_fault_guard_install(void);

/* Internal arm-slot for the xtc_proc_recovery_arm() macro (POSIX).
 *
 * @context PROC
 */
XTC_API xtc_recovery_buf_t *__xtc_proc_recovery_slot(void);

/*
 * Internal landing hook for the xtc_proc_recovery_arm() macro, on every
 * platform: returns `sig` unchanged, and when `sig` is nonzero (a
 * contained fault just resumed here) clears the ASan shadow of the stack
 * the skipped frames occupied.  A no-op outside an ASan build.
 *
 * NB: it must be CALLED from the landing frame, not inlined into it: it
 * reads its own frame base to find the boundary below which the stack is
 * dead.
 *
 * @context PROC
 */
XTC_API int __xtc_recovery_landed(int sig);

#if defined(_WIN32)
/* Windows recovery-arm helpers (used by the macro below).
 * __xtc_recovery_prep arms the frame and clears the fired flag;
 * __xtc_recovery_ctx returns the CONTEXT to capture into;
 * __xtc_recovery_result returns 0 on the arming pass and the fault
 * code when the VEH has restored the context.
 *
 * @context PROC
 */
XTC_API void __xtc_recovery_prep(void);
XTC_API CONTEXT *__xtc_recovery_ctx(void);
XTC_API int __xtc_recovery_result(void);
#endif

/*
 * Arm a recovery frame for the calling process, exactly like
 * sigsetjmp: returns 0 on the normal path and the fault signal number
 * (POSIX) or exception code (Windows) when control returns here via a
 * contained fault.  Use it as:
 *
 *     int sig = xtc_proc_recovery_arm();
 *     if (sig != 0) {                 // recovered from a contained fault
 *         ... release locks, reset the memory context, close fds ...
 *         xtc_exit_self(reason);       // delivers DOWN to the supervisor
 *     }
 *     ... session work ...
 *
 * The frame is disarmed automatically when a fault fires it (so a
 * fault during recovery escalates to process abort); re-arm or
 * xtc_proc_recovery_disarm() as needed.
 *
 * On POSIX a recovery finds the signal mask of the thread that armed
 * the frame, as it was then.  On macOS the frame must be armed on the
 * proc's own stack with 4 KiB of it left below the arming function's
 * frame, or a fault on it is not contained.
 *
 * A proc that leaves after a contained fault without re-arming --
 * xtc_exit_self with any code, a return, a kill -- reports
 * XTC_DOWN_KIND_SIGNAL with the fault's signal: a contained crash is
 * still a crash.  The DOWN carries one int, so the signal replaces the
 * code passed to xtc_exit_self.  Re-arming means the proc recovered and
 * carries on; its later exit is classified as usual.
 *
 * IMPORTANT: containment only unwinds the fiber's CALL STACK.  Any
 * resources the proc held at fault time -- locks, fds, allocations,
 * buffer pins -- are the recovery block's responsibility to release:
 * abort any in-progress transaction and release every held lock and
 * resource before returning.  Hold those under an xtc_mctx you
 * can reset, and release lock-manager locks with the lock manager's
 * release-all; otherwise a contained fault leaks or, worse, leaves a
 * lock held and wedges peers.
 *
 * NB: on POSIX the macro expands to sigsetjmp, so the translation unit
 * that uses it needs the POSIX <setjmp.h> surface: -std=gnu11, or
 * _POSIX_C_SOURCE defined before the first system header.  Including
 * this header needs neither.
 */
#if defined(_WIN32)
/* Capture the proc fn's own frame inline (like setjmp), so the VEH can
 * restore it; the comma expression returns 0 while arming and the
 * fault code after a contained fault resumes execution here. */
#define xtc_proc_recovery_arm() \
	(__xtc_recovery_prep(), \
	 RtlCaptureContext(__xtc_recovery_ctx()), \
	 __xtc_recovery_landed(__xtc_recovery_result()))
#else
#define xtc_proc_recovery_arm() \
	__xtc_recovery_landed( \
	    sigsetjmp(*(sigjmp_buf *)(void *)__xtc_proc_recovery_slot(), 1))
#endif

/* Disarm the calling process's recovery frame.
 *
 * @context PROC
 */
XTC_API void xtc_proc_recovery_disarm(void);

/* Critical section: while crit_depth > 0, a fault is NOT contained --
 * it escalates to process abort, because shared state may be torn.
 * Nestable.  Mirrors PG's START_CRIT_SECTION / END_CRIT_SECTION.
 *
 * @context PROC
 */
XTC_API void xtc_proc_critical_enter(void);
XTC_API void xtc_proc_critical_leave(void);

/* Register a callback to run when the calling process exits -- on a
 * normal return OR a contained-fault recovery (after
 * xtc_proc_recovery_arm -> xtc_exit_self).  Callbacks run LIFO,
 * outside signal context, with the proc still current, BEFORE its
 * monitors observe DOWN.  This is where an embedder guarantees a
 * faulted session releases what it held -- e.g. register
 * xtc_lock_release_all so no lock-manager lock outlives the proc, or
 * a memory-context reset.  Up to a small fixed number per proc;
 * returns XTC_E_RESOURCE past the limit, XTC_E_STATE off a proc.
 *
 * @context PROC
 */
XTC_API int xtc_proc_at_exit(void (*fn)(void *), void *arg);

/* A memory context scoped to the calling process: created lazily on
 * first call, destroyed automatically on proc exit (a backstop so a
 * faulted session's allocations are reclaimed even if its recovery
 * block itself faults).  Returns NULL off a proc.  See xtc_mctx.h.
 *
 * @context PROC
 */
XTC_API struct xtc_mctx *xtc_proc_mctx(void);

/*
 * Recovery resource registry.
 *
 * A contained fault unwinds the faulting fiber's call stack but frees
 * NONE of the resources the proc held -- locks stay locked, fds stay
 * open, memory arenas stay live -- and a leaked lock can wedge every
 * peer.  Register the resources a proc acquires so the runtime can
 * release them automatically:
 *
 *   xtc_proc_recovery_track_fd(fd);          // close(fd) on cleanup
 *   xtc_proc_recovery_track_mctx(mctx);      // xtc_mctx_reset(mctx)
 *   xtc_proc_recovery_track_locks(mgr, locker, release_all);
 *   xtc_proc_recovery_track(fn, arg);        // generic fn(arg)
 *
 * A tracked fd that xtc_net created while an accountant was attached
 * (xtc_res_attach_net) is closed with xtc_net_close, so its XTC_RES_FDS
 * unit is refunded; any other fd is closed with xtc_fs_close.
 *
 * xtc_proc_recovery_cleanup() releases everything registered (LIFO),
 * except an xtc_par_run dispatch the call is made inside: that ends
 * when the dispatch returns, or when the proc exits.
 * It is the DEFAULT recovery action and is ALSO callable from a custom
 * recovery block to finish the standard bits after the block's own
 * application-specific unwinding:
 *
 *   int sig = xtc_proc_recovery_arm();
 *   if (sig != 0) {                 // recovered from a contained fault
 *       my_app_abort_txn();          // custom unwinding first
 *       xtc_proc_recovery_cleanup();  // then the registered standard bits
 *       xtc_exit_self(sig);
 *   }
 *
 * Or use xtc_proc_recovery_arm_clean(), which performs the cleanup and
 * xtc_exit_self automatically on the recovered branch (no custom block).
 *
 * Registered resources are ALSO released automatically on a NORMAL
 * proc exit (before the at-exit hooks), so a proc that simply returns
 * without explicitly releasing still cleans up.  Use
 * xtc_proc_recovery_untrack_fd() when the proc releases an fd itself,
 * to avoid a double close on a later recovery, and
 * xtc_proc_recovery_untrack(fn, arg) (2.5) for the generic form.
 *
 * That pair is what makes a plain mutex releasable on a contained
 * fault, with no allocation: track the unlock when the lock is taken,
 * untrack it when the lock is released normally.
 *
 *   pthread_mutex_lock(&hub->lock);
 *   xtc_proc_recovery_track(unlock_hub, hub);
 *   ... work the fault might interrupt ...
 *   xtc_proc_recovery_untrack(unlock_hub, hub);
 *   pthread_mutex_unlock(&hub->lock);
 *
 * Without the untrack the record would also run on the proc's NORMAL
 * exit and unlock a mutex the proc no longer holds.  The untrack drops
 * the NEWEST matching record, so nested regions unwind in order.
 *
 * NB: releasing a lock does not undo a half-finished mutation.  The
 * fault interrupted the critical section somewhere, and the next
 * reader sees whatever state that left.  This fits a lock around state
 * a reader can validate (or rebuild), and does NOT fit a lock held
 * across a multi-step invariant repair -- there, let the fault take the
 * process (xtc_proc_critical_enter) rather than hand a peer a
 * half-updated structure.  The same caveat applies to a killed proc
 * (see the note on xtc_exit_pid).
 *
 * NB: the records run when the proc exits or recovers.  A proc still
 * on its loop when the loop is finalized (xtc_loop_destroy,
 * xtc_exec_destroy, xtc_app_destroy) does neither: it is freed, and its
 * records, like its xtc_proc_at_exit hooks, do NOT run.  End the proc
 * before its loop stops if a record must run (xtc_loop.h).
 *
 * Each registration returns XTC_OK, XTC_E_RESOURCE past the per-proc
 * limit, XTC_E_INVAL on a bad argument, or XTC_E_STATE off a proc.  An
 * untrack returns XTC_OK, XTC_E_NOTFOUND when no such record is held, or
 * XTC_E_STATE off a proc.  All of these act on the CALLING proc only.
 *
 * @context PROC
 */
XTC_API int xtc_proc_recovery_track_fd(int fd);
XTC_API int xtc_proc_recovery_track_mctx(struct xtc_mctx *mctx);
XTC_API int xtc_proc_recovery_track_locks(void *mgr, uint64_t locker,
    void (*release_all)(void *, uint64_t));
XTC_API int xtc_proc_recovery_track(void (*fn)(void *), void *arg);
XTC_API int xtc_proc_recovery_untrack_fd(int fd);
XTC_API int xtc_proc_recovery_untrack(void (*fn)(void *), void *arg);
XTC_API void xtc_proc_recovery_cleanup(void);

/*
 * Arm a recovery frame whose default recovered action is to release
 * all tracked resources and exit the proc with the fault code.  On the
 * normal (arming) pass it returns 0 and execution continues into the
 * session work; on a contained fault it does NOT return -- it runs
 * xtc_proc_recovery_cleanup() then xtc_exit_self(sig).  Use this when
 * the registered resources are the whole cleanup story; use the bare
 * xtc_proc_recovery_arm() + a custom block when they are not.
 */
#define xtc_proc_recovery_arm_clean()                       \
	do {                                                \
		int __xtc_rsig = xtc_proc_recovery_arm();   \
		if (__xtc_rsig != 0) {                      \
			xtc_proc_recovery_cleanup();        \
			(void)xtc_exit_self(__xtc_rsig);    \
		}                                           \
	} while (0)

#ifdef __cplusplus
}
#endif

#endif /* XTC_RECOVERY_H */
