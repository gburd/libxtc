/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_loop.h
 *	The L2 single-thread event loop, run-queue, timer-heap, and
 *	task state machine.  See xtc_loop(3).
 */

#ifndef XTC_LOOP_H
#define XTC_LOOP_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_io.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_loop  xtc_loop_t;
typedef struct xtc_task  xtc_task_t;
typedef struct xtc_timer xtc_timer_t;

/*
 * A task's main function.  Called once per "step" by the loop.
 * Returns one of the XTC_TASK_* codes below to tell the loop what to
 * do next.
 *	XTC_TASK_DONE      The task is finished; the loop reaps it.
 *	XTC_TASK_RESCHED   Re-queue me at the back of the run queue.
 *	XTC_TASK_PENDING   I am waiting on a waker; do not run me again
 *	                   until xtc_waker_wake (or a timer / fd that
 *	                   I parked on) fires.
 */
typedef int (*xtc_task_fn)(xtc_task_t *self, void *user);

#define XTC_TASK_DONE     0
#define XTC_TASK_RESCHED  1
#define XTC_TASK_PENDING  2

/*
 * The waker is a value-type cookie (loop, task) used to re-schedule
 * a parked task.  xtc_waker_wake may be called from any thread.
 */
typedef struct xtc_waker {
	xtc_loop_t *loop;
	xtc_task_t *task;
} xtc_waker_t;

/* Timer callback. */
typedef void (*xtc_timer_fn)(void *user);

/*
 * PUBLIC: int  xtc_loop_create __P((xtc_loop_t **));
 * PUBLIC: void xtc_loop_destroy __P((xtc_loop_t *));
 * PUBLIC: int  xtc_loop_run __P((xtc_loop_t *));
 * PUBLIC: int  xtc_loop_stop __P((xtc_loop_t *));
 * PUBLIC: int  xtc_loop_wake __P((xtc_loop_t *));
 *
 * PUBLIC: int  xtc_task_spawn __P((xtc_loop_t *, xtc_task_fn, void *, xtc_task_t **));
 * PUBLIC: int  xtc_task_waker __P((xtc_task_t *, xtc_waker_t *));
 * PUBLIC: int  xtc_task_park_on_timer __P((xtc_task_t *, int64_t));
 * PUBLIC: int  xtc_task_park_on_fd __P((xtc_task_t *, int, uint32_t));
 *
 * PUBLIC: int  xtc_waker_wake __P((const xtc_waker_t *));
 *
 * PUBLIC: int  xtc_timer_set __P((xtc_loop_t *, int64_t, xtc_timer_fn, void *, xtc_timer_t **));
 * PUBLIC: int  xtc_timer_cancel __P((xtc_timer_t *));
 * PUBLIC: int  xtc_timer_detach __P((xtc_timer_t *));
 *
 * A PROC STILL ON THE LOOP AT xtc_loop_destroy IS FREED, NOT UNWOUND.
 * Its fiber never runs again, so nothing it registered runs: no scope
 * finalizer (xtc_scope_defer, xtc_bracket's release), no recovery record
 * (xtc_proc_recovery_track and friends), no xtc_proc_at_exit hook, and
 * whatever those would have released stays held.  The library frees
 * what is its own (the scopes themselves, queued messages, the wait
 * state of a proc parked in xtc_send_wait or xtc_reg_whereis_wait), and
 * reports the count at debug level.  So end such procs first, while the
 * loop still runs: tell each to return, or xtc_exit_pid_timeout it, and
 * wait until it has left (a DOWN from xtc_monitor, xtc_proc_info no
 * longer finding the pid, a supervisor's xtc_sup_join, or
 * xtc_app_shutdown for an app's static children).  A proc parked in
 * xtc_blocking_run defers a kill until fn returns: wait for it.
 *
 * xtc_loop_run polls for I/O and fires due timers when its run queue is
 * empty.  While tasks keep it busy it does so after 64 runs, sooner when
 * they take long, and at once after a run of 1 ms or more that yields
 * (xtc_loop(3)).  It never interrupts a run, so a completion, a ready fd,
 * or a due timer waits at least for the run in progress.
 *
 * NB: a proc parked on a synchronization object (xtc_notify_wait,
 * xtc_sem_acquire, xtc_amutex_lock, an xtc_arwlock, xtc_barrier_wait,
 * xtc_gate_drain, a channel, a future, an xtc_lwlock, the lock manager;
 * and a coroutine parked in xtc_send_wait or xtc_reg_whereis_wait) is
 * still queued on that object when it is freed.  After the destroy the
 * object may only be destroyed: signalling, posting, unlocking, sending
 * on, or completing it wakes the freed fiber.
 *
 * @context ANY
 * @context THREAD xtc_loop_destroy xtc_loop_run
 */
XTC_API int  xtc_loop_create(xtc_loop_t **out);
XTC_API void xtc_loop_destroy(xtc_loop_t *loop);
XTC_API int  xtc_loop_run(xtc_loop_t *loop);
XTC_API int  xtc_loop_stop(xtc_loop_t *loop);

/*
 * xtc_loop_wake --
 *	Nudge a loop's poller out of its I/O wait from ANY OS thread, so
 *	it re-polls its registered fds and re-checks runnability.  This is
 *	the loop-level companion to xtc_proc_wake(): use it when a foreign
 *	thread has made a condition true for a task parked on THIS loop
 *	(e.g. written a self-pipe / eventfd the loop's poll watches, or set
 *	an embedder latch a task re-checks on resume) and the consumer
 *	holds a loop handle rather than a pid -- as an xtc_exec carrier
 *	scheduler does when it marks a session runnable on a sibling loop.
 *
 *	CONTRACT (important): relying on raw fd readiness alone to wake a
 *	loop is only safe for a condition libxtc itself produces on that
 *	loop's thread.  When the readiness is produced by a DIFFERENT
 *	thread, that write races the target loop's park/re-arm window and
 *	can be missed -- the loop sleeps in xtc_io_poll while the fd is
 *	ready.  The producer MUST pair the readiness with an explicit
 *	nudge: xtc_loop_wake(target_loop) (or xtc_proc_wake(pid) for a
 *	parked proc).  The nudge is lost-wake-free against the pre-sleep
 *	window -- it writes the loop's wakeup fd, which the backends keep
 *	armed across the drain (io_uring re-arm-before-drain; epoll/kqueue
 *	level-triggered) -- so a wake issued at any time surfaces on the
 *	next poll.  It delivers no event; the woken loop just re-polls, so
 *	a spurious wake is always safe.
 *
 *	Returns XTC_OK (including when the loop is already awake/running),
 *	XTC_E_INVAL for a NULL loop.  Safe to call from any thread.
 *
 * @context ANY
 */
XTC_API int  xtc_loop_wake(xtc_loop_t *loop);

/*
 * PER-LOOP FILE-I/O POLICY (2.5).  Both knobs follow the xtc_exec policy
 * convention (xtc_exec.h): set/get pairs, effective immediately, safe to
 * call from any thread at any time.  They cover a bare xtc_loop_create
 * loop and an executor's loops alike -- for an executor, pass
 * xtc_exec_loop(exec, i).
 *
 * xtc_loop_set_aio_offload --
 *	Choose, for THIS loop, whether xtc_aio's file ops take the
 *	blocking thread pool instead of the backend's native completion
 *	engine.  on = 1 selects the pool, 0 (the default) the native engine
 *	where there is one.  The observable behavior is identical either
 *	way (the fiber parks, the loop keeps running, the call returns the
 *	byte count); only who waits for the device differs.
 *
 *	WHY A CONSUMER WOULD SET IT.  On Linux, io_uring issues a file read
 *	INLINE on the submitting thread and only hands it to an io-wq
 *	worker when it cannot finish it there.  A BUFFERED read that misses
 *	the page cache gets as far as submitting its bio and then sleeps in
 *	the block layer -- in the loop thread's own context, so the loop
 *	runs nothing else until it returns, and the reads queued behind it
 *	are not even submitted.  Measured on btrfs over dm-crypt (local NVMe,
 *	Linux 6.12, one loop, 24 reads in flight, 2.9 MiB each, cold cache):
 *	2269 MiB/s native against 3392 MiB/s on the pool, p50 33 ms against
 *	20 ms.  A DIRECT read is always handed to a worker, so it does not
 *	have the problem (3341 against 3387 MiB/s, within noise).
 *
 *	WHY IT IS NOT AUTOMATIC.  The right choice depends on whether the
 *	bytes are in the page cache, which nothing can know before issuing
 *	the read.  On the same fd and size, a WARM buffered read is 412k
 *	iops native against 10k on the pool (one fiber, 4 KiB): the pool's
 *	thread hop costs more than the whole read.  So this is a knob the
 *	consumer sets from what it knows about its own file, not a rule the
 *	library can infer.  Give a cold-read workload its own loop and set
 *	it there; leave the loops that serve cached reads and sockets alone.
 *
 *	The process-wide XTC_AIO_FORCE_OFFLOAD=1 (a test switch) still
 *	forces the pool everywhere, whatever a loop says.
 *
 * xtc_loop_set_iowq_workers --
 *	Cap THIS loop's io_uring io-wq worker pool, overriding the process
 *	default (xtc_runtime_set_iowq_workers, xtc_runtime.h): bound =
 *	bounded-work workers (file I/O; the class that scales with nr_cpus),
 *	unbound = unbounded-work workers, 0 for either leaving the kernel's
 *	default for that class.  A loop owns one ring, so this is the cap on
 *	the workers that loop's file I/O may use.
 *
 *	It exists so a consumer can give a file-read loop a different cap
 *	from its socket loops WITHOUT the process-wide knob's race: that one
 *	is read when a ring is created, so setting it around one
 *	xtc_loop_create and putting it back also changes any ring another
 *	thread creates meanwhile.  Note that on a device that a few workers
 *	already saturate the cap buys no throughput (measured: 4 against 64
 *	workers, 2.9 MiB direct reads, 3341 against 3338 MiB/s); it is about
 *	placement and thread count, not speed.
 *
 *	It applies to the loop's ring at once when the caller is the
 *	loop's own thread or the loop is not running, and otherwise is
 *	recorded and applied by the loop's next poll -- so the natural
 *	call sites (before xtc_loop_run / xtc_exec_run, or from a fiber
 *	on that loop) both work.  XTC_E_NOSYS where the backend has no
 *	io-wq (every backend but io_uring, and a kernel before 5.15); the
 *	value is still recorded, so the getter reads it back.
 *
 * Both return XTC_OK, or XTC_E_INVAL for a NULL loop (or, for the
 * getters, no out pointer at all; either out pointer may be NULL).
 *
 * PUBLIC: int  xtc_loop_set_aio_offload __P((xtc_loop_t *, int));
 * PUBLIC: int  xtc_loop_get_aio_offload __P((xtc_loop_t *, int *));
 * PUBLIC: int  xtc_loop_set_iowq_workers __P((xtc_loop_t *, unsigned, unsigned));
 * PUBLIC: int  xtc_loop_get_iowq_workers __P((xtc_loop_t *, unsigned *, unsigned *));
 *
 * @context ANY
 */
XTC_API int  xtc_loop_set_aio_offload(xtc_loop_t *loop, int on);
XTC_API int  xtc_loop_get_aio_offload(xtc_loop_t *loop, int *out_on);
XTC_API int  xtc_loop_set_iowq_workers(xtc_loop_t *loop, unsigned bound,
                                       unsigned unbound);
XTC_API int  xtc_loop_get_iowq_workers(xtc_loop_t *loop, unsigned *out_bound,
                                       unsigned *out_unbound);

/*
 * Borrow the loop's resource accountant.  Non-NULL after init.
 * The pointer is owned by the loop and must not be freed by the
 * caller; it is reset on xtc_loop_destroy.
 *
 * PUBLIC: struct xtc_res *xtc_loop_res __P((xtc_loop_t *));
 */
struct xtc_res;
/* @context ANY */
XTC_API struct xtc_res *xtc_loop_res(xtc_loop_t *loop);

/*
 * Spawn fn(task, user) as a plain task.  *out_task (may be NULL) names
 * the task until it returns XTC_TASK_DONE: the struct is then recycled,
 * and a later spawn on the loop may return the same pointer.
 *
 * @context ANY
 * @context LOOP xtc_task_waker
 */
XTC_API int  xtc_task_spawn(xtc_loop_t *loop, xtc_task_fn fn, void *user,
                            xtc_task_t **out_task);
XTC_API int  xtc_task_waker(xtc_task_t *task, xtc_waker_t *out);

/*
 * Park the calling task on a timer.  The task's fn returned PENDING
 * (or is about to); after delay_ns elapses, the loop will re-run fn.
 *
 * @context LOOP
 */
XTC_API int  xtc_task_park_on_timer(xtc_task_t *self, int64_t delay_ns);

/*
 * Park the calling task on fd readiness.  When the fd becomes ready
 * for any of the requested interest bits, the loop unregisters the
 * fd and re-runs the task fn.
 *
 * A task may have at most one outstanding park (timer or fd) at any
 * moment; a second park while the first is in flight returns
 * XTC_E_INVAL.
 *
 * @context LOOP
 */
XTC_API int  xtc_task_park_on_fd(xtc_task_t *self, int fd, uint32_t interest);

/* @context ANY */
XTC_API int  xtc_waker_wake(const xtc_waker_t *w);

/* @context LOOP */
XTC_API int  xtc_timer_set(xtc_loop_t *loop, int64_t delay_ns,
                           xtc_timer_fn fn, void *user, xtc_timer_t **out_timer);
/* @context ANY */
XTC_API int  xtc_timer_cancel(xtc_timer_t *timer);
/*
 * xtc_timer_detach --
 * Give up the handle xtc_timer_set returned.  The timer is unaffected (a
 * pending one still fires unless cancelled first); its memory is
 * reclaimed once it has fired or been cancelled and the handle is
 * released.  The handle must not be used afterwards.  A handle that is
 * never released stays valid until xtc_loop_destroy, as before 1.55.1.
 * Pass NULL as xtc_timer_set's out_timer to need no handle at all.
 * Returns XTC_OK, or XTC_E_INVAL for NULL and for a handle already
 * detached.  Any thread.
 *
 * @context ANY
 */
XTC_API int  xtc_timer_detach(xtc_timer_t *timer);

#ifdef __cplusplus
}
#endif

#endif /* XTC_LOOP_H */
