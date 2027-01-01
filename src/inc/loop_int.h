/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/loop_int.h
 *	Internal definitions for the L2 event loop.  Not part of the
 *	public ABI.
 */

#ifndef XTC_LOOP_INT_H
#define XTC_LOOP_INT_H

#include "xtc_atomic.h"
#include <stdint.h>

#include "xtc_loop.h"
#include "xtc_exec.h"   /* xtc_loop_stats_t: the live-loop snapshot */
#include "xtc_io.h"
#include "xtc_res.h"
#include "deque.h"
#include "os_thread.h"
#ifdef XTC_ENABLE_SCHED_POLICY
#include "sched_int.h"
#endif

/*
 * Task state machine.  Transitions:
 *	SCHEDULED -> RUNNING            loop pops from queue
 *	RUNNING   -> SCHEDULED          fn returned RESCHED
 *	RUNNING   -> PARKED             fn returned PENDING
 *	RUNNING   -> DONE               fn returned DONE
 *	PARKED    -> SCHEDULED          waker fired (or timer / fd ready)
 *	PARKED    -> DONE               (not reachable; PENDING tasks
 *	                                 are reaped only after they
 *	                                 next return DONE)
 */
enum xtc_task_state {
	XTC_TS_SCHEDULED = 0,
	XTC_TS_RUNNING   = 1,
	XTC_TS_PARKED    = 2,
	XTC_TS_DONE      = 3
};

struct xtc_task {
	xtc_task_fn  fn;
	void        *user;
	xtc_loop_t  *loop;
	int state; /* xtc_task_state; atomic + CAS on PARKED->SCHEDULED
	            * so a cross-loop XTC_INB_WAKE drained on a peer
	            * loop cannot race the owning loop's dispatch
	            * write (the concurrent-commit task->state race,
	            * TSan-reported 2026-08-30). */
	/* L1 proportional-share scheduler: index into loop->classes of the
	 * run-class this task belongs to, or -1 for the default (implicit,
	 * plain-FIFO) class.  Set at spawn from xtc_proc_opts_t.sched_class
	 * or xtc_proc_set_class; survives a work-steal (a stolen task keeps
	 * its tag and is placed into the same class index on the thief).
	 * -1 by default, so a loop with no classes created is byte-for-byte
	 * the old FIFO+deque path.  INSPIRED BY Glommio's task-queue handle
	 * (executor/mod.rs TaskQueue). */
	int          sched_class;
	/* Monotonic time (ns) this run quantum was dispatched, recorded
	 * by the scheduler when loop->yield_budget_ns > 0.  xtc_yield_check
	 * compares against it; 0 means not yet recorded this quantum. */
	int64_t      run_start_ns;
	/* This task's last run took as long as the time bound between two
	 * polls, so its next one may too (loop.c). */
	int          ran_long;
	/* Pinned tasks run only on their home loop -- they go on the
	 * owner-only FIFO, never the stealable deque.  Used for explicit
	 * placement (xtc_exec_spawn_on) and for processes, which keep a
	 * shard-style affinity to one loop.  Unpinned tasks (the general
	 * pool) go on the Chase-Lev deque and may be work-stolen. */
	int          pinned;
	/* Run-queue intrusive next pointer. */
	struct xtc_task *q_next;

	/* Park bookkeeping.  At most one of these is active at a time
	 * while the task is in PARKED state. */
	/*
	 * The park timer armed for this task, or NULL.  ATOMIC for the same
	 * reason park_fd below is: TWO THREADS WRITE IT.  The parking fiber
	 * arms it and clears it in its post-park cleanup, and the TIMER-
	 * EXPIRY path clears it from the owning loop's thread
	 * (src/evt/loop.c) -- and it does so AFTER xtc_waker_wake has already
	 * made the task runnable, so the woken fiber can be resumed on
	 * another thread and reach its own cleanup while that store is still
	 * in flight.
	 *
	 * Both concurrent stores write NULL (the non-NULL arm only ever runs
	 * on the fiber itself, before it parks), so no wrong or torn value
	 * was ever observable and this was benign in effect -- but it was an
	 * unsynchronized pointer write on a field a peer thread reads, which
	 * is undefined behavior regardless of the values involved, and it is
	 * indistinguishable to a reader from the case that is NOT benign.
	 * Relaxed ordering is sufficient: the field is a "is a timer armed?"
	 * hint, the timer's own `fired`/`cancelled` flags are the arbiter of
	 * whether a cancel does anything, and the wake itself carries the
	 * happens-before for the task's scheduling state.
	 */
	xtc_timer_t *park_timer;
	/*
	 * The fd this task is parked on, or -1.  ATOMIC, and every
	 * unregister CLAIMS it with an exchange rather than testing then
	 * using it.
	 *
	 * Two threads race on this field: the parking fiber (which registers
	 * it, then unregisters in its post-park cleanup) and, for a
	 * MIGRATABLE fiber, a PEER loop's __xtc_loop_dispatch_event, which
	 * clears it when the readiness arrives.  As a plain int the parker's
	 *
	 *     if (park_fd >= 0) ... del(park_fd)
	 *
	 * was a torn test-then-use: dispatch cleared the field in between, so
	 * the del was issued for -1 and the kqueue registration SURVIVED.
	 * Measured on FreeBSD: 596 leaked registrations in one run, all from
	 * this site, leaving 105 of 115 live fds registered in more than one
	 * kqueue at once (one fd in all TWELVE of a 12-loop executor).
	 * Several loops then watch the same open file and whichever polls
	 * first dispatches the readiness to ITS OWN tag, waking a task that
	 * is not the parker -- so the parker stays blocked on a completion
	 * whose result was already published.  That was the
	 * /m5/exec/Blk2_concurrent_commit hang.
	 *
	 * Claiming it with atomic_exchange makes the unregister exactly-once:
	 * whichever side takes the non-negative value owns the del, and the
	 * loser sees -1 and does nothing.
	 *
	 * The word is a PARK TOKEN, not a bare fd: the fd in the low 32 bits
	 * and a per-park generation in the high 32 (__park_tok).  A peer
	 * loop's dispatch claims with a CAS against the token it LOADED; a
	 * bare fd let that CAS succeed against a NEWER park of the same fd
	 * number (the fiber cleaned up, migrated and re-parked between the
	 * dispatch's load and its CAS), which cleared the new park's claim
	 * and orphaned its registration -- found by CBMC
	 * (test/cbmc/fdclaim_harness.c).  The generation makes every park a
	 * distinct value, so that CAS fails.  -1 (no park) is all ones;
	 * __park_tok_fd() reads the fd, __PARK_TOK_NONE tests for none.
	 */
	int64_t park_fd;
	/*
	 * The io that holds park_fd's registration.  Needed because the two
	 * park entry points register on DIFFERENT ios -- xtc_task_park_on_fd
	 * on self->loop->io (the home loop), xtc_proc_wait_fd on the loop the
	 * fiber is RUNNING on -- so the unregister cannot infer the registry.
	 * Written before park_fd is published and read after it is claimed,
	 * so the claim orders it (every access is relaxed; park_fd's
	 * release/acquire carries the ordering).
	 *
	 * Atomic because a PEER loop's dispatch reads it too, before
	 * claiming: a migratable fiber can be woken another way, move to
	 * loop B and park on the same fd NUMBER there before loop A
	 * dispatches the readiness it already reaped.  Same fd is not the
	 * same registration, so the dispatch claims only a park recorded on
	 * the io that delivered the event (__xtc_loop_dispatch_event).
	 */
	struct xtc_io *park_io;
	/* The generation of the next park token (owner fiber only). */
	uint32_t     park_gen;
	/* Voluntary park: when set by a primitive (e.g. xtc_amutex) just
	 * before yielding, the coro step returns PENDING instead of
	 * RESCHED, so the task sleeps until a waker re-enqueues it rather
	 * than busy-spinning.  Read-and-cleared by the step. */
	int          park_requested;

	/* Wakeup-cause flags, set by the dispatcher / timer callback /
	 * mbox_deliver when the task is unparked.  Sampled and cleared
	 * by the parker on resume (e.g. xtc_proc_wait_fd).  Encodes
	 * XTC_IO_* flags from the dispatched event plus the synthetic
	 * XTC_WAIT_MAILBOX (set by __mbox_deliver) and XTC_WAIT_TIMEOUT
	 * (set by the timer callback).  Atomic: a cross-thread xtc_send
	 * ORs XTC_WAIT_MAILBOX in from a FOREIGN thread (proc.c) while the
	 * owning loop ORs/reads/zeros it (task.c/loop.c/proc.c), so a plain
	 * uint32_t RMW here is a data race (TSan-reportable).  All accesses
	 * use relaxed atomics -- ordering is provided by the waker/mailbox
	 * lock; the atomic only makes the OR itself race-free. */
	uint32_t wake_revents;

	/* Latched cross-thread wake that arrived while this task was NOT yet
	 * PARKED (the prepare/park race: a foreign xtc_waker_wake fires
	 * between the parker arming its waker and the loop transitioning it
	 * to PARKED on yield).  The WAKE-drain sets this instead of dropping
	 * the wake; the RUNNING->PARKED transition consumes it and
	 * re-schedules rather than parking, so the wake is never lost.
	 * Set cross-thread, consumed on the owning loop's thread. */
	int wake_pending;

	/* Doubly linked into loop->all_tasks so a completed task can be
	 * unlinked in O(1) and recycled to the loop's task_slab (instead of
	 * lingering until loop_fini).  all_prev == NULL means the head. */
	struct xtc_task *all_next;
	struct xtc_task *all_prev;

	/* 1 if this task struct is eligible to be recycled onto the loop's
	 * task free-list when it completes (a plain task on its home loop);
	 * cleared for tasks that must not be recycled.  All task structs
	 * are __os_calloc'd regardless -- this only gates the free-list
	 * push, not the allocation source. */
	int              recyclable;

	/* Optional cleanup hook invoked by xtc_loop_destroy before the task
	 * struct is freed.  The coroutine layer sets this to release the
	 * fiber stack + coro struct that wrap a task; plain tasks leave
	 * it NULL.  Keeps task lifetime owned by the loop while letting
	 * higher layers reclaim what they attached. */
	void       (*cleanup)(void *cleanup_arg);
	void        *cleanup_arg;

	/* --- sched (fix155): intrusive cross-loop inbox link ---
	 * A task enters a loop inbox only as SCHEDULED-and-unqueued: a
	 * cross-thread spawn (PUBLISH) or the waker that won the
	 * PARKED->SCHEDULED transition (WAKE).  It leaves when that loop
	 * drains it.  Nothing else can queue it in between (every other wake
	 * loses the transition and latches wake_pending) and it cannot reach
	 * DONE before it runs, so one link field is enough and the inbox
	 * needs no allocation and cannot fail. */
	struct xtc_task *inbox_next;

	/* --- lifetime (fix155): reclaim at DONE ---
	 * reclaim: set by the coro step when a PROC fiber finishes (a proc's
	 * task handle is never handed out), so the loop releases its stack,
	 * coro and task at DONE instead of at loop_fini.  dead_next links a
	 * task that finished on a thief onto its home loop's dead stack.
	 * Reclaimed task structs are never returned to the allocator while
	 * the loop lives (see __xtc_task_reclaim): a late waker always lands
	 * on a valid task. */
	int              reclaim;
	int              typestable;   /* once reclaimed: never freed before fini */
	struct xtc_task *dead_next;

	/* xtc_rcu: the reader slot of the fiber running on this task and
	 * the RCU generation it belongs to (rcu.c), so a read-side bracket
	 * on a fiber finds its slot without the RCU lock.  Only the fiber
	 * running on the task touches them; they survive recycling, as the
	 * slot is keyed on the task pointer anyway. */
	void *rcu_slot;
	/* The RCU domain rcu_slot belongs to: the cached half of the
	 * (domain, slot) pair the read-side fast path compares. */
	void *rcu_slot_dom;
	uint32_t rcu_gen;
	int rcu_noslot; /* read-sides entered without a slot (rcu.c) */
	/* The RCU domain that slotless nesting belongs to (NULL: the
	 * default), carried on the task so a fiber that migrates inside a
	 * slotless bracket gives the count back to the right domain. */
	void *rcu_noslot_dom;
};

/*
 * Timer record.  Kept in a binary min-heap inside the loop: an array of
 * {deadline, node} slots (struct xtc_timer_slot), so a sift compares
 * keys in the array instead of dereferencing two scattered nodes per
 * level.  heap_idx is the node's slot.
 *
 * `fired` decides a cancel racing a fire: it leaves 0 exactly once, to
 * XTC_TIMER_FIRED (the owner's pop claimed it) or XTC_TIMER_CANCELLED.
 * A cancel on the loop's own thread removes the node from the heap at
 * once (O(log n), by heap_idx).  A cancel from any other thread may not
 * touch the heap: it only marks the node, and the owner drops it when it
 * reaches the root or when a full heap is swept before growing
 * (timer.c).  So the heap is bounded by the live timers, and a non-empty
 * heap whose cancelled root has been popped (what
 * __xtc_timer_heap_next_deadline does) holds a live timer.
 */
#define XTC_TIMER_FIRED      1
#define XTC_TIMER_CANCELLED  2
struct xtc_timer_slot {
	int64_t           deadline_ns;   /* == t->deadline_ns while queued */
	struct xtc_timer *t;
};
struct xtc_timer {
	int64_t      deadline_ns;
	xtc_timer_fn cb;
	void        *user;
	xtc_task_t  *waiter;        /* task to wake when fired (NULL if pure cb) */
	int          heap_idx;      /* current position in heap (-1 if not in);
	                             * owner-only */
	int cancelled; /* 1 once a cancel won (fired == CANCELLED) */
	int fired;     /* 0, XTC_TIMER_FIRED or _CANCELLED */
	int          sim_late;      /* DST: 1 once a buggify late-fire bumped
	                             * this timer's deadline (bump at most
	                             * once so a late fire cannot spin);
	                             * always 0 outside sim. */
	int          from_slab;     /* 1: from loop->timer_slab (xtc_timer_set);
	                             * 0: __os_calloc (the park timers of
	                             * xtc_task_park_on_timer / wait_fd). */
	int refs;                   /* owners left: the heap, plus the task's
	                             * park_timer slot (park timers) or the
	                             * caller's handle (xtc_timer_set, until
	                             * xtc_timer_detach).  The last to release
	                             * frees the node.  Either owner may run on a
	                             * different thread (a517a32), so atomic. */
	xtc_loop_t  *loop;          /* back-pointer for cancel-by-handle */
	struct xtc_timer *all_next; /* per-loop linked list for cleanup */
};

/*
 * Inbox message kinds.  All inbox traffic is cross-thread; the loop
 * owner drains its inbox at the top of every step.
 */
enum xtc_inbox_kind {
	XTC_INB_WAKE = 0,        /* re-queue a parked task */
	XTC_INB_PUBLISH = 1,     /* publish a freshly-allocated task */
};

/*
 * Lock-free MPSC inbox: producers push a task onto a LIFO stack with a
 * CAS (no allocation, no lock); the owner takes the whole stack with one
 * exchange and processes it in arrival order.  PUBLISH and WAKE use
 * separate stacks so loop_fini can reclaim unpublished tasks without
 * touching WAKE entries, whose tasks the all_tasks walk already freed.
 */
struct xtc_inbox {
	struct xtc_task *pub_head;
	struct xtc_task *wake_head;
	/* 1 while the owner is in (or entering) a BLOCKING poll: a producer
	 * writes the loop's wakeup fd only then (see __xtc_inbox_push and
	 * __xtc_inbox_sleep_begin).  On the heads' line on purpose: a
	 * producer has just CASed it, so the read is free. */
	int sleeping;
	int                        inited;
};

/*
 * L1 proportional-share (weighted-fair) run class.  INSPIRED BY Glommio
 * (Glauber Costa / ScyllaDB): Glommio's executor keeps a set of task
 * queues, each with SHARES (1..1000) and a virtual runtime, and a
 * min-vruntime pick gives each queue a weighted CPU fraction
 * (executor/mod.rs TaskQueue + account_vruntime; shares.rs
 * reciprocal_shares).
 *
 * A class is a per-loop overlay on the ready set: it carries its own
 * ready FIFO (q_head/q_tail through the task's q_next) alongside the
 * class's shares, virtual runtime, and the precomputed reciprocal used
 * by the account formula.  The default (implicit) class is index -1 on
 * a task and is NOT one of these entries -- it uses the loop's plain
 * q_head/q_tail + deque, so a loop with zero classes runs the exact old
 * path with zero overhead.  The vruntime pick activates only once a
 * class has been created on the loop (loop->n_classes > 0).
 */
struct xtc_run_class {
	int          shares;        /* 1..1000 (Glommio's range) */
	int64_t      latency_ns;    /* optional latency bound; 0 = none */
	uint64_t     reciprocal;    /* (1<<22)/shares, precomputed */
	uint64_t     vruntime;      /* accumulated weighted runtime */
	uint64_t     runs;          /* times a task from this class was run
	                             * (telemetry / CPU-share observability) */
	struct xtc_task *q_head;    /* this class's ready FIFO */
	struct xtc_task *q_tail;
	int          in_use;        /* 1 once created */
};

/* Max scheduling classes per loop.  Glommio apps use a handful of task
 * queues; a small fixed array keeps __queue_pop a tiny linear scan (no
 * heap, no alloc on the dispatch path).  Creating more than this many
 * classes on one loop returns XTC_E_AGAIN. */
#define XTC_LOOP_MAX_CLASSES 16

/* Shares weight of the implicit default lane (untagged tasks) when it
 * races the explicit classes in the min-vruntime pick.  Chosen at the
 * top of Glommio's 1..1000 range so untagged/background work gets a
 * fair-but-not-dominant slice against a small set of weighted classes;
 * a class must be created with shares > this to out-run the default. */
#define XTC_DEFAULT_CLASS_SHARES 100
#define XTC_DEFAULT_CLASS_RECIP  (((uint64_t)1 << 22) / XTC_DEFAULT_CLASS_SHARES)

/* Minimum per-run cost charged to a class's vruntime (reduction-style
 * floor).  Guarantees vruntime always advances so the min-vruntime pick
 * cannot degenerate -- essential under the deterministic simulator,
 * where virtual time does not advance within a compute run (elapsed 0).
 * In production a real run's elapsed exceeds this, so the accounting is
 * Glommio-faithful (weighted by measured CPU time). */
#define XTC_VRUNTIME_MIN_QUANTUM_NS 1000

#ifndef XTC_LOOP_STACK_SPARE
#define XTC_LOOP_STACK_SPARE 64
#endif

struct xtc_loop {
#ifdef XTC_ENABLE_SCHED_POLICY
	struct xtc_sched_state sched;
#endif
	xtc_io_t *io;

	/* Local run queue (Chase-Lev deque, owner pushes/pops). */
	xtc_deque_t deque;

	/* Slow-path overflow when the deque is full.  Owner-only. */
	struct xtc_task *q_head;
	struct xtc_task *q_tail;
	/* Tasks on this FIFO and the class FIFOs, for xtc_exec_loop_stats'
	 * runq_len (the deque has its own indices).  Owner-written, read by
	 * any thread; beside q_head so a push or pop touches one line. */
	int              runq_fifo;

	/* Timer min-heap (timer.c). */
	struct xtc_timer_slot *timers;
	int                    n_timers;
	int                    cap_timers;

	/* All tasks ever spawned, for cleanup.  Owner-only after init. */
	struct xtc_task *all_tasks;

	/* Unused since 1.55.1 (always NULL): every timer is refcounted, and
	 * timers still held at fini are freed with timer_slab. */
	xtc_timer_t *all_timers;

	/* M11.5b: per-loop slab cache for xtc_timer_t.  Created lazily
	 * by xtc_timer_set; freed in loop_fini.  Per-loop = single-
	 * threaded ownership = magazine fast path is lock-free. */
	struct xtc_slab *timer_slab;

	/* Handles xtc_timer_set has returned and xtc_timer_detach has not
	 * taken back.  Each one holds its timer's slab block until
	 * xtc_loop_destroy, so a caller that forgets to detach leaks (a
	 * bounded leak, but an invisible one): __xtc_timer_loop_fini
	 * reports a non-zero count, and xtc_inspect_loops publishes it as
	 * timers_held.  Incremented by xtc_timer_set, decremented by
	 * xtc_timer_detach, both of which may run on any thread. */
	int n_timer_handles;

	/* Per-loop task-struct free-list: a plain single-threaded LIFO of
	 * recycled task structs (linked through their q_next while free).
	 * xtc_task_spawn pops from it instead of malloc'ing, and a
	 * completed plain task on its home loop is pushed back instead of
	 * freed -- the spawn-heavy hot path, with no allocator call and no
	 * accumulation.  Only the owning loop thread touches it, so it is
	 * lock-free.  Drained (structs __os_free'd) at loop_fini. */
	struct xtc_task *task_free;
	int              task_free_n;

	/* Live-task counter.  Atomic so cross-thread spawns/completions
	 * can update it without lock. */
	int n_alive;
	/* Of n_alive, the unpinned (stealable) ones; same accounting.  Its
	 * 0 <-> 1 edges move the executor's n_mig_loops; while that is 0
	 * nothing can be stolen, so a run-queue-empty loop blocks until its
	 * own deadline instead of re-checking its peers every 1 ms
	 * (__xtc_exec_steal_recheck_ns).  steal_sleep: set by a loop that
	 * blocked on that basis; any loop's up-edge clears it and wakes the
	 * loop. */
	int n_mig_alive;
	int steal_sleep;

	/* Per-loop work statistics (executor observability).  tasks_run
	 * counts task steps executed on this loop; steals counts tasks
	 * this loop successfully stole from a peer.  Relaxed atomics:
	 * read-mostly counters, exactness across a concurrent read is
	 * not required. */
	uint64_t n_tasks_run;
	uint64_t n_steals;

	/*
	 * Time and depth counters for xtc_exec_loop_stats (2.9).
	 *
	 * st_*: where the loop thread's time goes while a driver
	 * (xtc_loop_run, an executor worker) runs it with the simulator off.
	 * The owner closes the current stretch only around a poll that may
	 * block, so a step that never blocks pays nothing.  st_seq is a
	 * seqlock (odd while the owner writes) so a reader on another thread
	 * gets busy, wait and the open stretch from one instant.  st_state:
	 * 0 not driven, 1 busy, 2 waiting in a poll.
	 *
		 * aio_*: file-AIO ops issued from a fiber on this loop.  inflight is
	 * decremented by the fiber, which may have migrated, so it is the
	 * one read-modify-write the others need not be.
	 */
	uint32_t st_seq;
	int      st_state;
	int64_t  st_mark_ns;
	uint64_t st_busy_ns;
	uint64_t st_wait_ns;
	int64_t  aio_inflight;
	uint64_t aio_native;
	uint64_t aio_offloaded;
	uint64_t aio_sq_full;

	/* Live-loop list for the runtime metrics (xtc_runtime_set_metrics):
	 * linked at create, unlinked at destroy, under __loop_live_lock. */
	struct xtc_loop *live_prev;
	struct xtc_loop *live_next;

	/* I/O fairness: what has passed since the last I/O poll.  When the
	 * run queue never empties (busy-yielding fibers, e.g. a buffer
	 * manager spinning on eviction), the loop would otherwise never
	 * poll I/O and parked completions would starve.  The step polls,
	 * without blocking, after IO_FAIRNESS_QUANTUM runs or about
	 * IO_FAIRNESS_NS, whichever comes first (loop.c __poll_due).
	 *
	 * poll_ns is when the last poll ended, and poll_look when the clock
	 * was last read after a run.  Under the simulator both are on a clock
	 * that counts only the virtual time inside runs, because the virtual
	 * clock also jumps between them.  poll_slow is above 0 while some
	 * runs are long, so that the clock is read after each.
	 *
	 * poll_turn is how many runs after a poll it takes until all that was
	 * queued then has had its turn.  Another poll before that would pile
	 * up work in front of what a timer or a message wakes next. */
	unsigned int     runs_since_poll;
	unsigned int     poll_turn;
	int              poll_slow;
	int64_t          poll_ns;
	int64_t          poll_look;

	/* --- sched (fix155): owner-written, kept off the producer-written
	 * inbox line ---
	 * pop_flip alternates the two default lanes (owner FIFO, stealable
	 * deque) when both hold work, so neither starves the other.
	 * n_timers_pub is n_timers as last published by the owner (after
	 * each step), for the executor supervisor's idle check, which must
	 * not read the owner-only n_timers. */
	unsigned int     pop_flip;
	int n_timers_pub;

	/* Cooperative yield watchdog (opt-in).  When yield_budget_ns > 0
	 * the scheduler records each quantum's start time on the task and
	 * xtc_yield_check reports a task over budget; n_yield_due counts
	 * over-budget reports (telemetry). */
	int64_t          yield_budget_ns;
	uint64_t n_yield_due;

	/* L1 proportional-share scheduler (opt-in).  n_classes == 0 (the
	 * default) means no class was ever created and the scheduler uses
	 * the plain q_head/q_tail FIFO + deque -- byte-for-byte the old
	 * path.  Once a class exists, __queue_pop picks the min-vruntime
	 * in-use class and pops its FIFO.  Owner-only (no lock): classes
	 * are created and picked only on the loop's own thread. */
	struct xtc_run_class classes[XTC_LOOP_MAX_CLASSES];
	int              n_classes;
	/* Virtual runtime of the IMPLICIT default lane (the plain
	 * q_head/q_tail FIFO + deque, for tasks with sched_class == -1).
	 * When classes exist, the default lane races in the same
	 * min-vruntime pick as a class with fixed default shares, so
	 * untagged/background work is never starved by always-ready class
	 * work -- it just gets a default weight.  Unused (stays 0) until a
	 * class is created.  INSPIRED BY Glommio's default task queue. */
	uint64_t         default_vruntime;
	/* Effective per-loop latency bound: the smallest latency_ns over
	 * all in-use classes (0 = none).  Shrinks the yield/preempt
	 * interval so a latency class is checked often, like Glommio's
	 * reevaluate_preempt_timer.  Recomputed on class create. */
	int64_t          class_latency_ns;

	/* L3 over-budget stall watchdog (opt-in, off by default).  When
	 * stall_budget_ns > 0 the run-end boundary in __xtc_loop_step
	 * compares the elapsed run time against it and, on an overrun,
	 * invokes stall_cb (or logs).  A single branch on stall_budget_ns
	 * == 0 when off, so zero cost unless enabled.  INSPIRED BY
	 * Glommio's stall detector (executor/stall.rs). */
	int64_t          stall_budget_ns;
	void           (*stall_cb)(xtc_loop_t *loop, xtc_task_t *task,
	                          int64_t ran_ns, int64_t budget_ns,
	                          void *user);
	void            *stall_cb_user;
	uint64_t n_stalls; /* over-budget reports (telemetry) */

	/* Set by xtc_loop_stop, read by xtc_loop_run's condition.  ATOMIC
	 * because xtc_loop_stop is a cross-thread call by construction: it
	 * pairs the flag with xtc_io_wakeup, whose whole purpose is to nudge
	 * a loop running on ANOTHER thread out of its I/O wait.  A plain int
	 * here is a real data race (TSan flags it as soon as any test stops a
	 * loop from a foreign thread), and relaxed ordering is sufficient:
	 * the wakeup's own release/acquire provides the ordering, this flag
	 * only has to be seen eventually and its store must not tear. */
	int stop_requested;

	/* A thread is running this loop now (xtc_loop_run, an executor
	 * worker, or the simulator's xtc_sim_exec_run), so another thread
	 * may block waiting for a fiber on it.  Atomic; written by that
	 * thread, read by any (__xtc_loop_may_wait). */
	int running;

	/* Cross-thread inbox: wakers and remote spawns deposit here;
	 * the owner drains in __xtc_loop_drain_inbox. */
	struct xtc_inbox inbox;


	/* For the multi-loop executor: 0-based index in xtc_exec; -1 if
	 * this loop is standalone (M3 single-thread mode). */
	int exec_id;

	/* Process-wide loop id, 1.., set by xtc_loop_create and never reused
	 * in the process: pid.loop_id, xtc_loop_info.loop_id, the xtc_tail
	 * and USDT loop label.  Through 2.1 a pid carried exec_id + 1, which
	 * two executors (or two standalone loops) shared.  See
	 * __xtc_loop_id_take. */
	uint32_t id;

	/* Back-pointer to the executor (NULL if standalone). */
	struct xtc_exec *exec;

	/*
	 * Resource accountant.  Either owned by the loop (allocated and
	 * freed at init/fini) or borrowed from the executor.  Tracks
	 * tasks-alive, inbox messages, channels, etc.
	 */
	xtc_res_t *res;
	int        owns_res;

	/*
	 * Per-loop file-I/O offload policy (2.5).  1 = this loop's xtc_aio
	 * file ops take the blocking pool even where the backend has a native
	 * completion engine; 0 (the default) = native where available.  An
	 * atomic int: set from any thread at any time, read on the aio submit
	 * path.  See xtc_loop_set_aio_offload for why it is a knob and not a
	 * rule the library infers.
	 */
	int        aio_offload;

#if defined(XTC_DIAGNOSTIC)
	/*
	 * DIAGNOSTIC owner-thread guard.  A loop's owner-only structures
	 * (the Chase-Lev deque, the q_head/q_tail slow FIFO, the timer
	 * min-heap + all_timers, the task_slab free-list) must be mutated
	 * ONLY by the OS thread that runs this loop.  Four bugs in the
	 * v1.40.1..v1.40.4 arc were exactly a cross-loop mutation of one of
	 * these from a work-stolen fiber resuming on the wrong thread.
	 * owner_tid is recorded when the loop begins running on its thread
	 * (the exec worker, or xtc_loop_run); XTC_ASSERT_LOOP_OWNER aborts
	 * the instant a non-owner touches an owner-only structure, turning
	 * that whole race category from a probabilistic eventual wedge into
	 * a deterministic, immediate, located abort in the first offending
	 * run.  Compiled out entirely in a normal build (zero cost). */
	pthread_t  owner_tid;
	int        owner_set;
#endif

	/* --- lifetime (fix155): reclaimed-task bookkeeping ---
	 * dead_head: lock-free MPSC stack of this loop's tasks that reached
	 * DONE on another loop (pushed by the thief, drained by this loop's
	 * owner).  task_free_mig: the free list for reclaimed MIGRATABLE task
	 * structs, kept apart from task_free (pinned) so a stale waker naming
	 * a thief loop can never re-queue a pinned task there. */
	struct xtc_task *dead_head;
	struct xtc_task           *task_free_mig;

	/* --- rr3 (fix155): bounded task-struct retention across threads ---
	 * The owner-only free lists hold at most XTC_TASK_FREELIST_LOCAL
	 * structs (task_free_n); the owner pushes the rest onto task_spare,
	 * which ANY thread may pop under task_spare_lock (a spinlock), so a
	 * spawn from another loop reuses this loop's recycled structs instead
	 * of always mallocing.  Indexed by pinned (0 migratable, 1 pinned),
	 * kept apart like the free lists.  task_spare_n is written under the
	 * lock and read relaxed for the plain-task cap.  See __task_alloc. */
	int task_spare_lock;
	struct xtc_task           *task_spare[2];
	int task_spare_n;

	/* --- fu156: fiber stacks shared across threads ---
	 * Stacks of this loop's finished tasks that the finishing thread's
	 * own pool had no room for, handed to the next spawn onto this loop
	 * from any thread (coro_common.h __stack_spare_*).  Locked like
	 * task_spare; stack_spare_n is written under the lock and read
	 * relaxed as an empty/full hint.  Unmapped at xtc_loop_destroy.
	 * stack_spare_want: spawns onto this loop from another thread,
	 * counted up to XTC_LOOP_STACK_SPARE; the spare is filled only once
	 * it gets there, so a loop only its own thread spawns onto (startup
	 * spawns from main aside) keeps exactly the per-thread pool. */
	int stack_spare_want;
	int stack_spare_lock;
	int stack_spare_n;
	size_t                     stack_spare_sz;
	void                      *stack_spare[XTC_LOOP_STACK_SPARE];
};

#if defined(XTC_DIAGNOSTIC)
/*
 * Abort if the calling thread is not this loop's owner.  `site` names the
 * owner-only structure being mutated, for a legible message.  A loop with
 * no recorded owner yet (owner_set == 0: before it has started running on
 * a thread, e.g. spawn-time init) is exempt -- there is no concurrent
 * owner to race.  __xtc_current_loop is deliberately NOT used to decide
 * ownership: it is the fiber's LOGICAL loop binding, preserved across a
 * work-steal migration, so it does not identify the physical OS thread
 * (this is the exact trap that caused a regression in the v1.40.3 fix).
 * pthread_self() is the authoritative physical-thread identity.
 */
void __xtc_loop_owner_violation(const struct xtc_loop *loop, const char *site);
extern XTC_THREAD_LOCAL struct xtc_loop *__xtc_current_loop;
extern int __xtc_sim_active(void);
#define XTC_ASSERT_LOOP_OWNER(loop, site)                                    \
	do {                                                                 \
		const struct xtc_loop *_l = (loop);                          \
		if (_l == NULL)                                              \
			break;                                               \
		if (__xtc_sim_active()) {                                    \
			/* Single-thread DST: the physical-thread check can   \
			 * never fire (one thread drives all loops), but the  \
			 * VIOLATION still executes -- a fiber mutating a loop \
			 * other than the one currently being stepped is the  \
			 * exact cross-loop bug, just serialized so it cannot  \
			 * corrupt.  __xtc_current_loop is the loop being      \
			 * stepped, i.e. the only legitimate mutation target.  \
			 * This makes the whole category DETERMINISTICALLY     \
			 * reproducible under a seed. */                       \
			if (__xtc_current_loop != NULL &&                    \
			    __xtc_current_loop != _l)                        \
				__xtc_loop_owner_violation(_l, (site));      \
		} else if (_l->owner_set &&                                  \
		    !pthread_equal(pthread_self(), _l->owner_tid)) {         \
			__xtc_loop_owner_violation(_l, (site));              \
		}                                                            \
	} while (0)
#else
#define XTC_ASSERT_LOOP_OWNER(loop, site)  ((void)0)
#endif

/* Internal helpers shared between loop.c, task.c, timer.c. */
int  __xtc_loop_enqueue(xtc_loop_t *loop, xtc_task_t *t);
/* L1: create a run class on `loop`.  shares in 1..1000; latency_ns >= 0
 * (0 = none).  Returns the class index in *out_idx (>= 0), or an error
 * (XTC_E_INVAL bad args, XTC_E_AGAIN if the per-loop class cap is hit).
 * Owner-only. */
int  __xtc_loop_class_create(xtc_loop_t *loop, int shares,
                            int64_t latency_ns, int *out_idx);
/* Spawn with explicit pinned-ness: pinned tasks stay on `loop` (FIFO,
 * never work-stolen); unpinned tasks may migrate via the deque. */
int  __xtc_task_spawn_ex(xtc_loop_t *loop, xtc_task_fn fn, void *user,
                         int pinned, xtc_task_t **out_task);
/* lifetime (fix155): reclaim a finished proc fiber (task.c). */
void __xtc_task_reclaim(xtc_loop_t *loop, xtc_task_t *t);
void __xtc_task_reclaim_drain(xtc_loop_t *loop);
/* rr3 (fix155): move the cross-thread spares onto the free lists (fini). */
void __xtc_task_spare_fini(xtc_loop_t *loop);
int  __xtc_task_spawn_cleanup(xtc_loop_t *loop, xtc_task_fn fn, void *user,
         int pinned, void (*cleanup)(void *), void *cleanup_arg,
         xtc_task_t **out_task);
int  __xtc_timer_heap_push(xtc_loop_t *loop, xtc_timer_t *t);
xtc_timer_t *__xtc_timer_heap_pop_due(xtc_loop_t *loop, int64_t now_ns);
/*
 * Drop one reference to a timer and free it at zero.  Its two owners --
 * the timer heap, and the task's park_timer slot or the caller's
 * xtc_timer_set handle -- each call this exactly once when they let go,
 * so the node is reclaimed as soon as it has fired/cancelled AND been let
 * go, not retained until loop_fini.  Defined in timer.c.
 */
void __xtc_timer_park_release(xtc_timer_t *t);
/* Cancel; 1 if this call stopped the fire, else 0.  Any thread; the
 * caller holds a reference.  Defined in timer.c. */
int  __xtc_timer_try_cancel(xtc_timer_t *t);
int64_t      __xtc_timer_heap_next_deadline(xtc_loop_t *loop);
/*
 * Timer-side teardown, called once from xtc_loop_destroy AFTER the timer
 * slab is destroyed.  Reports the handles xtc_timer_set returned that
 * xtc_timer_detach never took back: each held its slab block for the
 * loop's life, which is a bounded but silent leak, so a non-zero count
 * reaches the debug log where a caller can see it.  It reads only the
 * loop's counter, never a timer block -- NB: a per-handle walk added
 * here would walk freed memory.  Defined in timer.c.
 */
void __xtc_timer_loop_fini(xtc_loop_t *loop);
void __xtc_task_cancel_park_timer(xtc_task_t *self);
/* Drop a finished task's timer or fd park (task.c). */
void __xtc_task_drop_parks(xtc_task_t *t);
/* xtc_task_park_on_timer on an absolute mono deadline (task.c). */
int  __xtc_task_park_on_timer_at(xtc_task_t *self, int64_t deadline_ns);
int  __xtc_loop_dispatch_event(xtc_loop_t *loop, xtc_io_event_t *ev);

/*
 * L2 io_uring ring-pointer preempt seam (INSPIRED BY Glommio's
 * need_preempt).  Real on the io_uring backend (src/io/io_uring.c),
 * portable no-op stubs elsewhere, so loop.c/exec.c call them
 * unconditionally.  _arm returns XTC_OK only when the ring is now the
 * preempt trigger (uring backend); _due is the two-load Glommio check
 * (1 = a preempt slice elapsed); _disarm tears the ring down. */
int  __xtc_io_uring_preempt_arm(xtc_io_t *io, int64_t interval_ns);
int  __xtc_io_uring_preempt_due(xtc_io_t *io);
void __xtc_io_uring_preempt_disarm(xtc_io_t *io);
/* The calling thread stops running loop->io's loop (io_int.h). */
void __xtc_io_owner_leave(xtc_io_t *io);
/* Reap the io's in-flight file AIO before its memory goes (io_int.h). */
void __xtc_io_aio_drain(xtc_io_t *io);
/* io_uring only (submission is deferred to the poll): submit the io's
 * queued SQEs now.  Owner thread only; a no-op otherwise.  The loop calls
 * it after a yield, every few runs, and before a run that may be long
 * (io_uring.c __submit_wait). */
void __xtc_io_flush(xtc_io_t *io);

/* Implemented in proc.c.  Called from loop_fini to release the
 * proc-table side struct hashed against this loop pointer.  Must be
 * idempotent. */
void __xtc_proc_loop_unregister(xtc_loop_t *loop);
/* Implemented in par.c.  Called from loop_fini, before any task is
 * freed: abandon the xtc_par dispatches the loop's parked fibers hold. */
void __xtc_par_loop_fini(xtc_loop_t *loop);
/* Inbox API.  Producer-side functions are thread-safe and cannot fail.
 * __xtc_inbox_push queues the task and nudges the loop's poller. */
int  __xtc_inbox_init(struct xtc_inbox *ib);
void __xtc_inbox_fini(struct xtc_inbox *ib);
int  __xtc_inbox_push(xtc_loop_t *loop, enum xtc_inbox_kind k, xtc_task_t *t);
int  __xtc_inbox_nonempty(const struct xtc_inbox *ib);
int  __xtc_inbox_drain(xtc_loop_t *loop);  /* owner-only; drains into local queue */
/* Owner-only bracket around a BLOCKING xtc_io_poll: begin returns 1 if
 * the inbox already holds work (do not block; the bracket is closed),
 * else 0 (block, then call end). */
int  __xtc_inbox_sleep_begin(xtc_loop_t *loop);
void __xtc_inbox_sleep_end(xtc_loop_t *loop);

/* The loop thread's time accounting (st_* in struct xtc_loop): a driver
 * opens it with LOOP_ST_BEGIN and closes it with LOOP_ST_OFF; inside the
 * sleep bracket above, a blocking poll moves it to WAIT and back to
 * BUSY. */
#define LOOP_ST_OFF   0
#define LOOP_ST_BUSY  1
#define LOOP_ST_WAIT  2
#define LOOP_ST_BEGIN 3
void __xtc_loop_time_mark(xtc_loop_t *loop, int next);

/* Ready the calling thread to run a loop (loop.c): signals and the
 * alternate signal stack.  Once per thread. */
void __xtc_loop_thread_init(void);
/* One loop's xtc_loop_stats_t, library-sized (exec.c). */
void __xtc_loop_stats_fill(xtc_loop_t *loop, xtc_loop_stats_t *full);
/* Every live loop's id and stats, for a metrics scrape: *out is an
 * __os_malloc'd array of *n_out (free it with __os_free; NULL when 0). */
struct __xtc_loop_snap {
	uint32_t         id;
	xtc_loop_stats_t st;
};
int __xtc_loop_live_snapshot(struct __xtc_loop_snap **out, int *n_out);
void __xtc_loop_time_read(xtc_loop_t *loop, int64_t *busy_ns,
    int64_t *wait_ns);

/* Whether the caller may wait for a fiber on `loop` (a synchronous
 * start): it is itself a fiber (it parks, and the loop runs on), or the
 * loop is running on another thread.  0 on a plain thread whose loop
 * nobody runs, or that runs the loop itself between steps. */
int __xtc_loop_may_wait(xtc_loop_t *loop);

/* Per-thread cursor: which loop the calling thread is running.
 * NULL on threads that aren't loop owners. */
extern XTC_THREAD_LOCAL xtc_loop_t *__xtc_current_loop;

/* The same cursor read out of line on the CURRENT thread.  Fiber code
 * that reads it after xtc_yield (or any call that can switch stacks) must
 * use this: a migratable fiber can resume on another carrier, and
 * compilers keep a thread-local's address live across calls, so a direct
 * read would see the previous thread's loop. */
xtc_loop_t *__xtc_current_loop_get(void);

/*
 * Fiber-context preservation hook.  The L3 process layer keeps a
 * per-thread "current proc" pointer that must survive a yield (the
 * scheduler runs other fibers in between, which overwrite it).  The
 * L2 coro layer cannot depend on L3, so every yield/await jump saves
 * the opaque context before jumping to the scheduler and restores it
 * on resume through these hooks.  proc.c installs them on first
 * spawn; while NULL (no process layer in use) the calls are no-ops.
 * Set once to stable function addresses, so a plain pointer load is
 * safe without synchronization.
 */
extern void *(*__xtc_fiber_ctx_save)(void);
extern void  (*__xtc_fiber_ctx_restore)(void *);

/* Post-resume cancellation hook.  Installed by the process layer
 * (proc.c).  Called at the universal fiber resume point (after a yield
 * returns) so a fiber that had a kill/cancel requested while it was
 * NOT at a cooperative point -- e.g. a pure CPU loop that was
 * involuntarily preempted -- honors the kill the instant the scheduler
 * resumes it, by unwinding via xtc_exit_self.  NULL when no process
 * layer is present (bare coroutine use).  Returns without effect if no
 * kill is pending. */
extern void  (*__xtc_fiber_kill_check)(void);

/* Deliver a pending kill now, at a park site that has undone its own
 * state (xtc_coro_join, after unregistering as the target's waiter): unwinds
 * via xtc_exit_self, or latches the kill if the proc is masked and
 * returns.  Installed by proc.c (__xtc_proc_kill_poll); NULL without a
 * process layer. */
extern void  (*__xtc_fiber_kill_poll)(void);

/* Loop-fini hook.  Installed by the process layer (proc.c) on first
 * spawn; lets xtc_loop_destroy release the loop's per-loop proc table
 * without the L2 loop depending on the L3 proc layer directly (the
 * loop calls the hook, proc.c points it at __xtc_proc_loop_unregister).
 * NULL when no process layer is in use, so a bare-coroutine loop has
 * nothing to clean up. */
extern void  (*__xtc_loop_fini_hook)(xtc_loop_t *loop);
/* Its companion (proc.c __proc_loop_unwait_early): xtc_exec_destroy
 * calls it for every loop before it finalizes the first, to unlink the
 * wait state of procs that will be freed without unwinding. */
extern void  (*__xtc_loop_unwait_hook)(xtc_loop_t *loop);

/* Forward declaration for back-pointer in xtc_loop. */
struct xtc_exec;

/*
 * Park tokens (struct xtc_task, park_fd).  A token is the fd in the low
 * 32 bits and a generation in the high 32; no park is -1.  Every park
 * takes a fresh generation, so two parks on the same fd are different
 * values and a claim CAS against an older one fails.
 */
#define __PARK_TOK_NONE ((int64_t)-1)

static inline int64_t
__park_tok(xtc_task_t *t, int fd)
{
	uint32_t g = ++t->park_gen;

	/* The high word must never make the token -1 (all ones). */
	if (g == UINT32_MAX)
		g = t->park_gen = 0;
	return (int64_t)(((uint64_t)g << 32) | (uint32_t)fd);
}

static inline int
__park_tok_fd(int64_t tok)
{
	return tok == __PARK_TOK_NONE ? -1 : (int)(uint32_t)tok;
}

#endif /* XTC_LOOP_INT_H */
