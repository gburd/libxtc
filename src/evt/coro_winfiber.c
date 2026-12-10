/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/evt/coro_winfiber.c
 *	Windows fiber substrate.  Mirror of src/evt/coro_uctx.c using
 *	Win32 fibers (CreateFiberEx/SwitchToFiber/ConvertThreadToFiber)
 *	in place of ucontext.
 *
 *	The fiber model on Windows is fundamentally similar to ucontext:
 *	a fiber is a stack + saved register state owned by an OS thread.
 *	The thread can switch fibers cooperatively.  CreateFiberEx
 *	allocates the stack with proper guard pages so we don't need
 *	mmap+mprotect.
 */

#include "xtc_int.h"

#if defined(_WIN32)

#include "xtc_async.h"
#include "xtc_runtime.h"
#include "loop_int.h"
#include "coro_int.h"

#include <windows.h>
#include <string.h>

/* Per-thread cursor -- the coroutine currently executing on this thread. */
XTC_THREAD_LOCAL struct xtc_coro *__xtc_current_coro = NULL;

/* Default stack size; configurable via xtc_runtime_set_stack_size(). */
static size_t __xtc_stack_size = 64 * 1024;

size_t
xtc_runtime_get_stack_size(void)
{
	return __xtc_stack_size;
}

int
__xtc_stack_size_norm(size_t bytes, size_t *out)
{
	SYSTEM_INFO si;
	size_t page;
	if (bytes < 16 * 1024)
		return XTC_E_INVAL;
	GetSystemInfo(&si);
	page = si.dwPageSize > 0 ? (size_t)si.dwPageSize : 4096u;
	if (bytes % page != 0) {
		if (bytes > SIZE_MAX - page)
			return XTC_E_INVAL;
		bytes += page - (bytes % page);
	}
	*out = bytes;
	return XTC_OK;
}

int
xtc_runtime_set_stack_size(size_t bytes)
{
	int rc = __xtc_stack_size_norm(bytes, &bytes);
	if (rc == XTC_OK)
		__xtc_stack_size = bytes;
	return rc;
}

/* Fiber entry: invoked the first time we SwitchToFiber into the
 * coroutine.  Runs the user function, marks done, and switches back
 * to the loop fiber.  Must NEVER return -- Win32 will terminate the
 * thread. */
static VOID CALLBACK
__coro_entry(LPVOID arg)
{
	struct xtc_coro *c = arg;
	/* A new fiber is not a proc until __proc_entry says so: clear the
	 * proc TLS the previous fiber on this thread left behind, or a bare
	 * xtc_coro_spawn coroutine runs (and yields) as that proc -- xtc_self()
	 * names it, xtc_recv steals its mail, and once it is freed every
	 * yield's kill check reads freed memory (review156 B1). */
	if (__xtc_fiber_ctx_restore) __xtc_fiber_ctx_restore(NULL);
	c->result = (intptr_t)c->fn(c->arg);
	c->done = 1;
	(void)SwitchToFiber(c->loop_fiber);
	for (;;) (void)Sleep(0);          /* unreachable */
}

static void
__coro_destroy(struct xtc_coro *c)
{
	if (c == NULL) return;
	if (c->fiber != NULL) DeleteFiber(c->fiber);
	__os_free(c->lw_held);
	__os_free(c);
}

/* Task cleanup trampoline: xtc_loop_destroy calls this for each coro
 * task so the fiber + coro struct are released with the loop. */
static void
__coro_task_cleanup(void *coro)
{
	__coro_destroy((struct xtc_coro *)coro);
}

/*
 * PUBLIC: int xtc_coro_spawn __P((xtc_loop_t *, xtc_coro_fn, void *, xtc_task_t **));
 */
int
__xtc_async_ex(xtc_loop_t *loop, xtc_coro_fn fn, void *arg, int pinned,
    size_t stack_sz, xtc_task_t **out_task)
{
	struct xtc_coro *c;
	xtc_task_t *t;
	int rc;

	if (loop == NULL || fn == NULL) return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof *c, (void **)&c)) != XTC_OK) return rc;
	c->stack_sz = stack_sz != 0 ? stack_sz : __xtc_stack_size;
	c->fn = fn;
	c->arg = arg;
	c->detached = (out_task == NULL);
	/*
	 * CreateFiberEx(dwStackCommitSize, dwStackReserveSize, ...).
	 * Commit only a small initial amount and let the OS grow the stack
	 * on demand up to the reserve.  This matters at scale: completed
	 * coros are not freed until loop_fini (see __xtc_coro_step /
	 * loop.c), so a spawn-heavy workload of short-lived procs
	 * accumulates live fibers; committing the full working size per
	 * fiber (64 KiB x hundreds of thousands) exhausts the process
	 * commit charge (measured: ~422 K fibers -> ~27 GiB commit ->
	 * spawn failures on a 30 GiB box).  A small commit keeps the charge
	 * proportional to actual stack use.  Reserve must still exceed a
	 * deep call chain + a Win32 API callback (a proc's exit teardown
	 * -> xtc_send -> slab, plus the ~360-byte ntdll memset seen under
	 * ASan) so the auto-grow never hits the reserve limit and faults;
	 * reserve >= 1 MiB (the default thread reserve) or 16x the working
	 * size. */
	{
		SIZE_T work = (SIZE_T)c->stack_sz;
		SIZE_T commit = 16u * 1024;               /* small initial commit */
		SIZE_T reserve = work * 16;
		if (commit > work) commit = work;
		if (reserve < (1u << 20)) reserve = (1u << 20);   /* >= 1 MiB */
		c->fiber = CreateFiberEx(commit, reserve, 0, __coro_entry, c);
	}
	if (c->fiber == NULL) {
		/* Commit-charge / address-space exhaustion (the ~422 K-fiber
		 * case above) is memory exhaustion, like the mmap substrates'
		 * ENOMEM -- not an internal error. */
		DWORD e = GetLastError();
		__os_free(c);
		return (e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_OUTOFMEMORY ||
		    e == ERROR_COMMITMENT_LIMIT) ? XTC_E_NOMEM : XTC_E_INTERNAL;
	}
	/* cleanup is stored before the task is published (it may run at
	 * once on another loop); __xtc_coro_step binds c->self each step. */
	if ((rc = __xtc_task_spawn_cleanup(loop, __xtc_coro_step, c, pinned,
	    __coro_task_cleanup, c, &t)) != XTC_OK) {
		__coro_destroy(c);
		return rc;
	}
	if (out_task) *out_task = t;
	return XTC_OK;
}

/*
 * PUBLIC: int xtc_coro_spawn __P((xtc_loop_t *, xtc_coro_fn, void *, xtc_task_t **));
 *
 * Public entry: spawns a PINNED coroutine (default, unchanged).
 * Internal callers wanting a migratable coro use __xtc_async_ex.
 */
int
xtc_coro_spawn(xtc_loop_t *loop, xtc_coro_fn fn, void *arg, xtc_task_t **out_task)
{
	return __xtc_async_ex(loop, fn, arg, 1, 0, out_task);
}

/* Step function: called by the loop runtime to give the coroutine
 * CPU time.  Mirrors the ucontext path's behaviour. */
int
__xtc_coro_step(xtc_task_t *self, void *user)
{
	struct xtc_coro *c = user;
	struct xtc_coro *saved;
	c->self = self;   /* bind on the running thread; see coro_uctx.c */

	/* Convert this thread to a fiber on first entry; subsequent
	 * calls return the existing fiber pointer. */
	{
		LPVOID lf = GetCurrentFiber();
		/* Win32 returns a sentinel (0x1e00) when the thread is
		 * not yet a fiber.  Convert it. */
		if (lf == NULL || (uintptr_t)lf == 0x1e00ul)
			lf = ConvertThreadToFiber(NULL);
		c->loop_fiber = lf;
	}

	saved = __xtc_current_coro;
	__xtc_current_coro = c;
	(void)SwitchToFiber(c->fiber);
	__xtc_current_coro = saved;
	/* The scheduler has control again: the per-thread current-proc TLS
	 * still names the fiber that just yielded (or stopped the executor
	 * and yielded).  Give it back to whoever runs here -- the outer
	 * coroutine's proc when this step is nested, else NO proc -- or
	 * xtc_self() / xtc_mask_enter / xtc_proc_critical_enter on this
	 * thread act on that fiber's proc, which a later xtc_exec_destroy
	 * frees (test_sim_stop_tls; the heap corruption in
	 * test_sim_compose_crash). */
	if (__xtc_fiber_ctx_restore)
		__xtc_fiber_ctx_restore(saved != NULL ? saved->proc : NULL);

	if (c->done) {
		if (c->waiter != NULL) {
			xtc_waker_t w = { c->waiter->loop, c->waiter };
			(void)xtc_waker_wake(&w);
			c->waiter = NULL;
		}
		/* lifetime: a finished PROC fiber, and an xtc_coro_spawn
		 * fiber spawned without a handle, are reclaimed by the loop's
		 * DONE handler (task.c __xtc_task_reclaim): nobody can join
		 * them.  An xtc_coro_spawn task whose handle was handed out
		 * stays until xtc_loop_destroy.  c->proc is set by __proc_entry
		 * before the body runs and never cleared. */
		if (c->proc != NULL || c->detached)
			self->reclaim = 1;
		/* Do NOT destroy here: the task's cleanup
		 * (__coro_task_cleanup) releases the fiber + coro struct
		 * once, at loop_fini.  Destroying eagerly here too left the
		 * task's cleanup pointing at freed memory -> a double
		 * DeleteFiber + double free (heap corruption at fini).
		 * Mirrors the ucontext path. */
		return XTC_TASK_DONE;
	}
	if (c->_parked_on != NULL) {
		c->_parked_on = NULL;
		return XTC_TASK_PENDING;
	}
	/* Parked on a timer or fd via xtc_task_park_on_*?  Stay parked.
	 * See coro_uctx.c for the rationale. */
	if (c->self != NULL &&
	    (xtc_atomic_load_ptr(&c->self->park_timer, xtc_mo_relaxed) !=
	            NULL ||
	        xtc_atomic_load_i64(&c->self->park_fd, xtc_mo_relaxed) !=
	            __PARK_TOK_NONE)) {
		return XTC_TASK_PENDING;
	}
	if (c->self != NULL && c->self->park_requested) {
		c->self->park_requested = 0;
		return XTC_TASK_PENDING;
	}
	return XTC_TASK_RESCHED;
}

/*
 * PUBLIC: int xtc_coro_join __P((xtc_task_t *, intptr_t *));
 */
int
xtc_coro_join(xtc_task_t *t, intptr_t *result)
{
	struct xtc_coro *me, *target;

	if (t == NULL) return XTC_E_INVAL;
	target = (struct xtc_coro *)t->user;

	if (target->done) {
		if (result) *result = target->result;
		return XTC_OK;
	}

	me = __xtc_current_coro;
	if (me == NULL) {
		while (!target->done) {
			int rc = xtc_loop_run(t->loop);
			if (rc != XTC_OK) return rc;
		}
		if (result) *result = target->result;
		return XTC_OK;
	}

	/* Re-park until the target is done; a kill wake delivers the kill
	 * (see coro_uctx.c). */
	while (!target->done) {
		void *pctx;
		AWAIT_KILL_POLL(me, target);
		target->waiter = me->self;
		me->_parked_on = target;
		pctx = __xtc_fiber_ctx_save ? __xtc_fiber_ctx_save() : NULL;
		(void)SwitchToFiber(me->loop_fiber);
		if (__xtc_fiber_ctx_restore) __xtc_fiber_ctx_restore(pctx);
	}
	if (result) *result = target->result;
	return XTC_OK;
}

/*
 * PUBLIC: void xtc_yield __P((void));
 */
void
xtc_yield(void)
{
	struct xtc_coro *c = __xtc_current_coro;
	void *pctx;
	if (c == NULL) return;
	/* Preserve the process layer's per-fiber TLS across the yield --
	 * see the coro_fctx.c xtc_yield for the rationale. */
	pctx = __xtc_fiber_ctx_save ? __xtc_fiber_ctx_save() : NULL;
	(void)SwitchToFiber(c->loop_fiber);
	if (__xtc_fiber_ctx_restore) __xtc_fiber_ctx_restore(pctx);
	if (__xtc_fiber_kill_check) __xtc_fiber_kill_check();
}

/* Lever S1 (stack reclaim on park): a no-op on the Win32-fiber
 * substrate -- fiber stacks are owned by the OS, not mmap'd by us, so
 * there is no unused tail we may madvise away.  The API is present so
 * callers need not ifdef. */
int
xtc_runtime_set_stack_reclaim(size_t k)
{
	return k == 0 ? XTC_OK : XTC_E_NOSYS;
}
size_t
xtc_runtime_get_stack_reclaim(void)
{
	return 0;
}
uint64_t xtc_stack_reclaim_count(void) { return 0; }

/* PUBLIC: int __xtc_coro_preempt __P((void *)); */
/* Windows-fiber substrate declines signal-context preemption (Windows
 * has no POSIX signal timer; a later phase adds a timer-queue variant).
 * See coro_uctx.c for the resumable ucontext version. */
int
__xtc_coro_preempt(void *uctx)
{
	(void)uctx;
	return 0;
}

/* PUBLIC: int __xtc_coro_preempt_effective __P((void)); */
/* The Windows-fiber substrate declines the involuntary redirect. */
int
__xtc_coro_preempt_effective(void)
{
	return 0;
}

#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
struct xtc_coro *
__xtc_current_coro_get(void)
{
	/* volatile round-trip: never folded into a caller's cached TLS
	 * address, even under LTO (see coro_int.h). */
	struct xtc_coro **volatile slot = &__xtc_current_coro;
	return *slot;
}

/* Fibers own their stacks (CreateFiberEx): no loop spare to unmap. */
void
__xtc_coro_stack_spare_fini(xtc_loop_t *loop)
{
	(void)loop;
}

xtc_task_t *
__xtc_current_task(void)
{
	struct xtc_coro *c = __xtc_current_coro_get();
	return c != NULL ? c->self : NULL;
}


#endif /* _WIN32 */

typedef int __xtc_coro_winfiber_unused;
