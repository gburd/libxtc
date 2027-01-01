/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/tnt.c
 *	tnt scheduler + effect interpreter.  See xtc_tnt.h and
 *	the Tina design (see man xtc_tnt).
 *
 *	ARCHITECTURE.  One long-lived xtc_proc per shard (one per
 *	xtc_exec loop).  That shard proc owns:
 *	  - a dense typed arena per Isolate type (carved from an
 *	    xtc_slab cache at boot; no malloc on the hot path),
 *	  - a per-slot intrusive FIFO mailbox + generation counter,
 *	  - a shard-wide turn-scratch bump arena (reset per handler),
 *	  - a completion ring fed by transient I/O courier fibers,
 *	  - a self-wake pipe so couriers and cross-shard senders can
 *	    rouse the parked shard fiber.
 *
 *	The shard runs Tina's dispatch loop:
 *	    drain inbox -> collect reactor completions
 *	    -> for each ready type, for each dispatchable slot (budgeted):
 *	         call handler -> interpret the returned transition/effect.
 *
 *	Handlers never block.  Actions (send, spawn, submit I/O, arm
 *	timer) are staged via the ambient xtc_tnt_* calls during the
 *	handler; the returned transition tells the shard how to commit
 *	them.  Only the shard is a fiber; Isolates are arena structs.
 *
 *	I/O MODEL.  A handler stages recv/send/close into the current
 *	turn frame.  If it returns XTC_TNT_WAIT_IO, the shard commits each
 *	staged op by handing it to a COURIER fiber that parks on the fd
 *	(xtc_proc_wait_fd), performs the non-blocking syscall, posts a
 *	completion record to the shard's ring, and wakes the shard.  A
 *	courier whose completion the shard has taken waits for the shard's
 *	next op; the shard spawns one only when none waits, and lets those
 *	its recent load has not needed exit (courier_trim).  The courier is
 *	the shard's I/O mechanism -- NOT an Isolate.  The Isolate stays a
 *	stackless arena struct; only the courier (bounded by outstanding
 *	ops) carries a stack.  This uses purely public libxtc APIs.
 *
 *	A courier uses the fd, and for xtc_tnt_io_send the Isolate's slot,
 *	until its completion is taken, so undelivered ops are listed twice:
 *	by slot (slot->ops) and by fd (shard->fd_ops).  A close first
 *	cancels the shard's ops on its fd, whichever Isolates staged them,
 *	and runs once they have been delivered: a descriptor number is free
 *	for the next connection the moment it is closed.  Ops of another
 *	shard are on that shard's lists, and are missed.  For the same
 *	reason the shard makes the close(2), not the courier, and only as
 *	it takes the close off the lists: an op on the next connection
 *	would otherwise count as one on an fd that is closing.  An Isolate
 *	that ends cancels all of its ops, and its slot is free once they
 *	are gone.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * tnt's I/O effect interpreter does raw POSIX socket I/O (recv/send with
 * MSG_DONTWAIT) in its courier fibers, so the implementation is gated on
 * a POSIX target -- matching how the platform-specific I/O backends
 * (io_aix.c, io_solaris.c) are gated.  On a non-POSIX target (MSVC) the
 * public xtc_tnt_* entry points are NOSYS stubs (see the #else at the
 * end of the file).  s_include scans the export markers regardless of
 * the #if, so the generated prototypes stay consistent across platforms.
 */
#include "xtc_int.h"
#include "preempt_int.h"   /* __xtc_unsafe_* / __xtc_mtx_*: internal preemption brackets */
#include "xtc_tnt.h"

#if !defined(_WIN32)

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "xtc.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_proc.h"
#include "sim_int.h"
#include "xtc_dst_inject.h" /* planted bugs 289-292 (no-op in prod) */
#include "xtc_slab.h"
#include "xtc_sync.h"
#include "os_alloc.h"
#include "os_time.h"

/* ---- Tunables for this slice -------------------------------------- */
#define XTC_TNT_MAX_SHARDS       8
#define XTC_TNT_MAX_TYPES        16
#define XTC_TNT_MAX_STAGED_IO    8     /* staged I/O ops per turn frame */
#define XTC_TNT_COMPLETION_CAP   4096  /* per-shard completion ring depth */
/* courier_trim(): the least time between two trims, and the ticks a
 * shard that does not park runs between two tries (a power of two). */
#define XTC_TNT_COURIER_IDLE_NS  (100LL * 1000 * 1000)
#define XTC_TNT_COURIER_TRIM_TICKS 1024
#define XTC_TNT_XSHARD_CAP       1024  /* per-(src,dst) cross-shard ring; pow2 */
#define XTC_TNT_DEFAULT_RECVBUF  65536
/* Chains of a shard's undelivered ops, by fd; a power of two.  Fixed:
 * numbers are dense, and each op holds a fiber stack, so a shard does not
 * get to the number of ops at which its chains would be long. */
#define XTC_TNT_FD_CHAINS        4096

/* ---- Slot states -------------------------------------------------- */
enum xtc_tnt_slot_state {
	XTC_TNT_SLOT_FREE = 0,     /* unused arena slot */
	XTC_TNT_SLOT_WAIT_MESSAGE, /* live, parked until a message arrives */
	XTC_TNT_SLOT_READY,        /* live, has a queued message OR yielded */
	XTC_TNT_SLOT_WAIT_IO       /* live, parked on an outstanding I/O op */
};

/* A queued message envelope (intrusive FIFO node). */
typedef struct xtc_tnt_envelope {
	struct xtc_tnt_envelope *next;
	xtc_tnt_message_t        msg;
} xtc_tnt_envelope_t;

/* Per-slot metadata.  The Isolate struct itself lives in a parallel
 * dense array (so the typed arena stays type-pure and cache-friendly,
 * exactly as Tina batches by type). */
typedef struct xtc_tnt_slot {
	uint32_t          gen;          /* generation counter (handle safety) */
	uint8_t           state;        /* enum xtc_tnt_slot_state */
	uint8_t           type_id;
	/* Intrusive mailbox FIFO. */
	xtc_tnt_envelope_t   *mbox_head;
	xtc_tnt_envelope_t   *mbox_tail;
	uint32_t          mbox_depth;
	/* Its I/O ops whose completions the shard has not taken, newest
	 * first.  The slot goes back to the free list only with none. */
	struct xtc_tnt_courier_arg *ops;
} xtc_tnt_slot_t;

/* Per-type arena on a shard. */
typedef struct xtc_tnt_arena {
	const xtc_tnt_type_t *type;
	xtc_tnt_slot_t       *slots;        /* slot_count metadata records */
	uint8_t          *store;        /* slot_count * stride Isolate bytes */
	uint32_t         *free_list;    /* stack of free slot indices */
	uint32_t          free_top;     /* number of free indices available */
	uint32_t          n_dying;      /* FREE, but held by their ops */
	uint32_t          slot_count;
	/* Round-robin dispatch cursor across READY slots. */
	uint32_t          cursor;
	/* Slots in XTC_TNT_SLOT_READY, so a tick skips an arena with none.
	 * While shard_tick's pass over this arena runs, pass_start is where
	 * it began, pass_scanned the slots it has visited (0 outside a
	 * pass), and pass_behind the visited slots that became READY after
	 * their visit, which this pass will not reach again.  All kept by
	 * slot_set_state().  Owner-thread only, like the slots. */
	uint32_t          n_ready;
	uint32_t          pass_start;
	uint32_t          pass_scanned;
	uint32_t          pass_behind;
} xtc_tnt_arena_t;

/* A completion posted by a courier, drained by the shard. */
typedef struct xtc_tnt_completion {
	xtc_tnt_handle_t target;
	struct xtc_tnt_courier_arg *op; /* the op it ends; NULL: a timer */
	uint16_t     tag;
	int          fd;
	int32_t      result;
	void        *buffer;        /* recv only; freed after delivery unless
	                             * the handler took it (xtc_tnt_recv_take) */
	uint32_t     buffer_len;
} xtc_tnt_completion_t;

/* A staged I/O op, accumulated in the turn frame during a handler and
 * committed after the handler returns XTC_TNT_WAIT_IO. */
typedef struct xtc_tnt_staged_io {
	uint16_t      kind;          /* completion tag the op will produce */
	int           fd;
	const void   *send_buf;      /* for send: points into the Isolate */
	size_t        send_len;
	void         *owned;         /* io_send_owned: freed by the runtime */
	struct xtc_tnt_courier_arg *ca; /* the courier that will run it */
} xtc_tnt_staged_io_t;

/*
 * Cross-shard message ring: single producer (the source shard's thread),
 * single consumer (the destination shard's thread).  A slot mailbox is
 * plain fields owned by its shard, so a message for another shard is
 * never written into the mailbox from the sender's thread (that raced
 * the target's dispatch and lost messages); it goes into the ring for
 * (src, dst) and the destination moves it into the mailbox at the top of
 * its tick.  head/tail are free-running; capacity is a power of two.
 */
typedef struct xtc_tnt_xring {
	_Alignas(64) uint32_t head; /* consumer */
	_Alignas(64) uint32_t tail; /* producer */
	_Alignas(64) xtc_tnt_handle_t to[XTC_TNT_XSHARD_CAP];
	xtc_tnt_message_t msg[XTC_TNT_XSHARD_CAP];
} xtc_tnt_xring_t;

/* Shard: one per loop, owns everything it touches. */
typedef struct xtc_tnt_shard {
	uint8_t            id;
	const xtc_tnt_spec_t  *spec;
	xtc_loop_t        *loop;
	struct xtc_tnt_runtime *rt;

	xtc_tnt_arena_t        arenas[XTC_TNT_MAX_TYPES];
	int                n_arenas;

	/* Slab caches backing this shard's arenas (one per type) plus an
	 * envelope cache shared across types. */
	xtc_slab_t        *slot_cache[XTC_TNT_MAX_TYPES];   /* metadata slabs */
	xtc_slab_t        *store_cache[XTC_TNT_MAX_TYPES];  /* Isolate-struct slabs */
	xtc_slab_t        *env_cache;                   /* message envelopes */

	/* Turn-scratch bump arena: reset before every handler. */
	uint8_t           *scratch;
	uint32_t           scratch_cap;
	uint32_t           scratch_off;

	/* Completion ring (MPSC: many couriers produce, the shard
	 * consumes).  Guarded by a mutex -- couriers run on the same loop
	 * thread as the shard, so contention is nil, but a mutex keeps it
	 * correct under the multi-loop executor where a courier may run
	 * stolen elsewhere. */
	xtc_tnt_completion_t  *comp_ring;
	uint32_t           comp_head;     /* consumer */
	uint32_t           comp_tail;     /* producer */
	pthread_mutex_t    comp_lock;

	/* Self-wake pipe.  Couriers / cross-shard sends write a byte to
	 * wake the parked shard fiber.  Under deterministic simulation the
	 * pipe is not observable by the sim scheduler, so the shard instead
	 * parks on its own proc mailbox and shard_wake sends it a one-byte
	 * message (the sim-modeled cross-loop park/wake path); self_pid is
	 * the shard proc's own pid, captured at shard_main entry. */
	int                wake_rd;
	int                wake_wr;
	xtc_pid_t          self_pid;
	/* Coalesced wake flag: shard_wake sets it, the shard park
	 * checks-and-clears it before parking.  Closes the lost-wakeup
	 * window where a wake (a cross-shard deliver or a courier/timer
	 * completion) arrives while the shard is running a tick, between
	 * two parks.  Used on the sim park path (the production path uses
	 * the self-wake pipe, which is level-triggered and does not have
	 * this window). */
	int pending_wake;

	/* Incoming cross-shard messages, one SPSC ring per source shard
	 * (xin[src]), and one MPSC ring for senders that are not a shard
	 * (xtc_tnt_send_from), serialized by ext_lock.  Drained at the top
	 * of every tick (drain_xshard), on this shard's thread only. */
	xtc_tnt_xring_t   *xin[XTC_TNT_MAX_SHARDS];
	xtc_tnt_xring_t   *ext;
	pthread_mutex_t    ext_lock;
	/* 1 while the shard is about to park or parked on its wake pipe.  A
	 * ring producer writes the wake byte only then (Dekker with the
	 * shard's last ring check, both seq_cst), so a busy shard costs its
	 * cross-shard senders no system call. */
	int sleeping;
	/* Envelopes freed by dispatch, reused by deliver.  Owner-thread
	 * only: every deliver runs on this shard's thread. */
	struct xtc_tnt_envelope *env_free;

	/* Cross-shard / external spawn inbox (handle-less spawn requests).
	 * Guarded by spawn_lock. */
	struct xtc_tnt_spawn_req *spawn_head;
	struct xtc_tnt_spawn_req *spawn_tail;
	pthread_mutex_t    spawn_lock;
	/* Armed timers' args (xtc_tnt_register_timer), so shard_destroy frees
	 * one whose fiber never ran to completion: a loop stopped with a timer
	 * pending frees the fiber, not its arg.  Guarded by comp_lock. */
	struct xtc_tnt_timer_arg *timers;
	/* Every live courier's arg, for the same reason: a courier parked
	 * on its fd or idle when the runtime stops is freed with the loop,
	 * not its arg or its io_send_owned buffer.  Guarded by comp_lock. */
	struct xtc_tnt_courier_arg *couriers;
	/* The ops whose completions the shard has not taken, chained by
	 * fd.  The shard fiber's own. */
	struct xtc_tnt_courier_arg *fd_ops[XTC_TNT_FD_CHAINS];
	/* The couriers that have no op, newest first: the next staged op
	 * goes to one of them instead of a new proc.  idle_low is the
	 * fewest that were idle since the last courier_trim() (at trim_at),
	 * which lets that many exit: an idle courier is kept only while the
	 * shard's recent load has needed it.  All the shard fiber's own. */
	struct xtc_tnt_courier_arg *idle;
	uint32_t           n_idle;
	uint32_t           idle_low;
	int64_t            trim_at;

	int stop;
	uint64_t           ticks;
} xtc_tnt_shard_t;

typedef struct xtc_tnt_spawn_req {
	struct xtc_tnt_spawn_req *next;
	size_t    args_size;
	uint8_t   type_id;
	/* args is over-aligned (max_align_t) so a typed init-args struct
	 * with a u32/u64/pointer member loads aligned out of it. */
	_Alignas(16) uint8_t args[XTC_TNT_MAX_INIT_ARGS_SIZE];
} xtc_tnt_spawn_req_t;

/* Runtime: the whole system. */
typedef struct xtc_tnt_runtime {
	xtc_tnt_spec_t spec; /* the caller's, copied up to its .size */
	xtc_exec_t       *exec;
	xtc_tnt_shard_t      *shards[XTC_TNT_MAX_SHARDS];
	int               shard_count;
	int stop;
} xtc_tnt_runtime_t;

/* The live runtime (one per process; xtc_tnt_run is not re-entrant).
 * Published and read atomically: xtc_tnt_stop, xtc_tnt_send_from, and
 * xtc_tnt_spawn_on read it from any thread. */
static xtc_tnt_runtime_t *g_rt = NULL;

/* A stop request no run has honored yet.  xtc_tnt_stop sets it before it
 * looks for a runtime, and a run reads it after it has published its
 * own (both seq_cst), so a stop that finds no runtime is seen by the run
 * that is starting; one made with no run at all is kept for the next.
 * The run it stops clears it. */
static int g_stop_req;

/* Calls from outside the system that hold the published runtime: an
 * xtc_tnt_stop, xtc_tnt_send_from, or xtc_tnt_spawn_on between its
 * rt_get() and rt_put().  A run that has unpublished its runtime waits
 * for 0 before it frees it, so such a call on another thread never uses
 * a freed runtime. */
static int g_rt_users;

/* The published runtime, held until rt_put(), or NULL (nothing held)
 * when no system runs.  A call that finds none does not touch the
 * count, so once a run has unpublished its runtime the count only
 * falls, however many threads keep calling.  The second load is the
 * caller's half of a Dekker pair with run_unpublish(): it stores NULL
 * and then reads the count, this counts and then reads the pointer. */
static xtc_tnt_runtime_t *
rt_get(void)
{
	xtc_tnt_runtime_t *rt;

	if (xtc_atomic_load_ptr(&g_rt, xtc_mo_seq_cst) == NULL)
		return NULL;
	xtc_atomic_fetch_add_i32(&g_rt_users, 1, xtc_mo_seq_cst);
	rt = xtc_atomic_load_ptr(&g_rt, xtc_mo_seq_cst);
	if (rt == NULL)
		xtc_atomic_fetch_sub_i32(&g_rt_users, 1, xtc_mo_seq_cst);
	return rt;
}

static void
rt_put(void)
{
	xtc_atomic_fetch_sub_i32(&g_rt_users, 1, xtc_mo_seq_cst);
}

/* The start of a run, common to xtc_tnt_run and __xtc_tnt_run_sim: 1 if
 * a stop was requested before it, which the run honors by not starting
 * (the request is consumed). */
static int
run_stopped_early(void)
{
	return xtc_atomic_exchange_i32(&g_stop_req, 0, xtc_mo_seq_cst);
}

/* Publish a run's runtime, then pass on a stop that was requested since
 * run_stopped_early(): its xtc_tnt_stop found no runtime to tell. */
static void
run_publish(xtc_tnt_runtime_t *rt)
{
	xtc_atomic_store_ptr(&g_rt, rt, xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&g_stop_req, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&rt->stop, 1, xtc_mo_seq_cst);
}

/* The end of a run, before anything of the runtime is freed: unpublish
 * it, so a call from now on finds none (a signal handler on this thread
 * included), and wait for the calls that hold it. */
static void
run_unpublish(void)
{
	xtc_atomic_store_ptr(&g_rt, NULL, xtc_mo_seq_cst);
	while (xtc_atomic_load_i32(&g_rt_users, xtc_mo_seq_cst) != 0)
		__os_thread_yield();
}

/* Thread-local current turn frame.  Set while a handler runs. */
typedef struct xtc_tnt_frame {
	xtc_tnt_shard_t  *shard;
	xtc_tnt_arena_t  *arena;
	uint32_t      slot;
	xtc_tnt_handle_t  self;
	/* Staged I/O accumulated this turn. */
	xtc_tnt_staged_io_t staged[XTC_TNT_MAX_STAGED_IO];
	int             n_staged;
} xtc_tnt_frame_t;

/* Thread-local is correct only because shard procs are PINNED (spawned
 * with migratable == 0): clang keeps &tl_shard live across xtc_yield in
 * xtc_tnt_shard_main, which is safe only while the fiber cannot resume on
 * another carrier.  Making shards migratable requires an out-of-line
 * accessor (see __current_proc in src/ptc/proc.c). */
static _Thread_local xtc_tnt_frame_t *tl_frame = NULL;
static _Thread_local xtc_tnt_shard_t *tl_shard = NULL;

/* ---- Forward decls ------------------------------------------------ */
static void xtc_tnt_shard_main(void *arg);
static void xtc_tnt_courier_main(void *arg);
static xtc_tnt_send_result_t xtc_tnt_deliver(xtc_tnt_shard_t *sh, xtc_tnt_handle_t to,
                                     const xtc_tnt_message_t *m);
static void commit_staged_io(xtc_tnt_shard_t *sh, xtc_tnt_frame_t *fr);
static void frame_drop_staged(xtc_tnt_frame_t *fr);
static void slot_teardown(xtc_tnt_arena_t *ar, uint32_t slot);

/* ---- Small helpers ------------------------------------------------ */

static inline xtc_tnt_arena_t *
shard_arena(xtc_tnt_shard_t *sh, uint8_t type_id)
{
	int i;
	for (i = 0; i < sh->n_arenas; i++)
		if (sh->arenas[i].type->id == type_id)
			return &sh->arenas[i];
	return NULL;
}

static inline void *
slot_isolate(xtc_tnt_arena_t *ar, uint32_t slot)
{
	return ar->store + (size_t)slot * ar->type->stride;
}

/* Change a slot's state.  NB: every write of ->state after arena_init
 * goes through here: it keeps the arena's count of READY slots, and a
 * slot that is READY but not counted is never dispatched. */
static inline void
slot_set_state(xtc_tnt_arena_t *ar, uint32_t slot, uint8_t state)
{
	xtc_tnt_slot_t *meta = &ar->slots[slot];
	int was = meta->state == XTC_TNT_SLOT_READY;
	int is = state == XTC_TNT_SLOT_READY;
	uint32_t dist, behind;

	meta->state = state;
	if (was == is)
		return;
	/* How far past the running pass's start the slot is: behind the
	 * pass when the pass has visited that many slots. */
	dist = slot >= ar->pass_start ? slot - ar->pass_start :
	    slot + ar->slot_count - ar->pass_start;
	behind = dist < ar->pass_scanned;
	if (XTC_DST_BUG(XTC_DST_BUG_TNT_PASS_AHEAD))
		behind = dist > ar->pass_scanned;
	if (is) {
		ar->n_ready++;
		ar->pass_behind += behind;
	} else {
		ar->n_ready--;
		ar->pass_behind -= behind;
	}
}

/* ---- Completion ring ---------------------------------------------- */

static int
comp_push(xtc_tnt_shard_t *sh, const xtc_tnt_completion_t *c)
{
	int ok = 0;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	if (sh->comp_tail - sh->comp_head < XTC_TNT_COMPLETION_CAP) {
		sh->comp_ring[sh->comp_tail % XTC_TNT_COMPLETION_CAP] = *c;
		sh->comp_tail++;
		ok = 1;
	}
	(void)__xtc_mtx_unlock(&sh->comp_lock);
	return ok;
}

static int
comp_pop(xtc_tnt_shard_t *sh, xtc_tnt_completion_t *out)
{
	int ok = 0;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	if (sh->comp_head != sh->comp_tail) {
		*out = sh->comp_ring[sh->comp_head % XTC_TNT_COMPLETION_CAP];
		sh->comp_head++;
		ok = 1;
	}
	(void)__xtc_mtx_unlock(&sh->comp_lock);
	return ok;
}

static void shard_wake(xtc_tnt_shard_t *sh);

/* Post a courier's or a timer's completion, and wake the shard.  A full
 * ring is waited out: a lost completion would leave its Isolate waiting
 * and its slot held for good. */
static void
comp_post(xtc_tnt_shard_t *sh, const xtc_tnt_completion_t *c)
{
	while (!comp_push(sh, c)) {
		shard_wake(sh);
		(void)xtc_proc_sleep(1000 * 1000);
	}
	shard_wake(sh);
}

static void
shard_wake(xtc_tnt_shard_t *sh)
{
	uint8_t b = 1;
	ssize_t r;

	/* Under deterministic simulation the self-wake PIPE is invisible to
	 * the sim scheduler (a byte written to a real fd is not a runnable
	 * event the single-thread stepper can see), so the parked shard
	 * would only re-tick on its next poll -- wedging cross-shard
	 * delivery and timer posts.  Instead wake it via its own proc
	 * mailbox: xtc_send to the shard's pid is the fully sim-modeled
	 * cross-loop park/wake path (see test_sim_pingpong), so the target
	 * shard becomes runnable deterministically on the very next step.
	 * ADDITIVE: gated on __xtc_sim_active(); the production pipe write
	 * below is byte-identical. */
	if (__xtc_sim_active()) {
		/* Record the wake so a park racing this write does not lose
		 * it, then wake a currently-parked shard via its mailbox. */
		xtc_atomic_store_i32(&sh->pending_wake, 1, xtc_mo_seq_cst);
		/* XTC_USER_SEND_OK: pending_wake carries the wake; a refused
		 * byte only leaves the shard to its 50 ms poll, and the cap
		 * bounds the bytes a shard that re-ticks on pending_wake
		 * never takes. */
		if (sh->self_pid.gen != 0)
			(void)xtc_send(sh->self_pid, &b, 1);
		return;
	}

	r = write(sh->wake_wr, &b, 1);  /* XTC_BLOCKING_OK: 1 byte to a nonblocking self-wake pipe */
	(void)r;
}

/* ---- Cross-shard rings -------------------------------------------- */

/* Producer side.  The release store of tail publishes the slot. */
static xtc_tnt_send_result_t
xring_push(xtc_tnt_xring_t *r, xtc_tnt_shard_t *dst, xtc_tnt_handle_t to,
    const xtc_tnt_message_t *m)
{
	uint32_t t = xtc_atomic_load_u32(&r->tail, xtc_mo_relaxed);
	uint32_t h = xtc_atomic_load_u32(&r->head, xtc_mo_acquire);
	uint32_t i;

	if (t - h >= XTC_TNT_XSHARD_CAP)
		return XTC_TNT_SEND_MAILBOX_FULL;   /* drop, with feedback */
	i = t & (XTC_TNT_XSHARD_CAP - 1u);
	r->to[i] = to;
	r->msg[i] = *m;
	/* seq_cst store, then seq_cst load of `sleeping`: paired with the
	 * shard's store of `sleeping` and its seq_cst ring check before it
	 * parks, at least one side sees the other (the push is drained, or
	 * the wake is written).  Under sim, always wake (its own path). */
	xtc_atomic_store_u32(&r->tail, t + 1u, xtc_mo_seq_cst);
	if (__xtc_sim_active() ||
	    xtc_atomic_load_i32(&dst->sleeping, xtc_mo_seq_cst))
		shard_wake(dst);
	return XTC_TNT_SEND_OK;
}

/* Consumer side (dst's own thread): move every pending message into its
 * target's mailbox.  A message for a stale handle or a full mailbox is
 * dropped here (the sender already saw OK: the ring, not the mailbox,
 * was its admission point). */
static uint32_t
xring_drain(xtc_tnt_xring_t *r, xtc_tnt_shard_t *sh)
{
	uint32_t h = xtc_atomic_load_u32(&r->head, xtc_mo_relaxed);
	uint32_t t = xtc_atomic_load_u32(&r->tail, xtc_mo_acquire);
	uint32_t n = t - h;

	for (; h != t; h++) {
		uint32_t i = h & (XTC_TNT_XSHARD_CAP - 1u);
		(void)xtc_tnt_deliver(sh, r->to[i], &r->msg[i]);
	}
	xtc_atomic_store_u32(&r->head, h, xtc_mo_release);
	return n;
}

static void
drain_xshard(xtc_tnt_shard_t *sh)
{
	int i;

	for (i = 0; i < sh->rt->shard_count; i++)
		if (sh->xin[i] != NULL)
			(void)xring_drain(sh->xin[i], sh);
	(void)xring_drain(sh->ext, sh);
}

/* ---- Slot lifecycle ----------------------------------------------- */

/* Allocate a free slot in arena, run init, return the new handle or
 * XTC_TNT_HANDLE_NONE on failure (with *err set). */
static xtc_tnt_handle_t
slot_spawn(xtc_tnt_shard_t *sh, xtc_tnt_arena_t *ar, const void *args,
           size_t args_size, xtc_tnt_spawn_error_t *err)
{
	uint32_t slot;
	xtc_tnt_slot_t *meta;
	void *iso;
	xtc_tnt_frame_t frame;
	xtc_tnt_frame_t *saved_frame = tl_frame;
	xtc_tnt_transition_t tr;

	if (ar->free_top == 0) {
		*err = XTC_TNT_SPAWN_ARENA_FULL;
		return XTC_TNT_HANDLE_NONE;
	}
	slot = ar->free_list[--ar->free_top];
	meta = &ar->slots[slot];
	iso = slot_isolate(ar, slot);

	memset(iso, 0, ar->type->stride);
	slot_set_state(ar, slot, XTC_TNT_SLOT_READY);
	meta->type_id = ar->type->id;
	meta->mbox_head = meta->mbox_tail = NULL;
	meta->mbox_depth = 0;

	/* Run init inside a turn frame so it can use ctx_* calls. */
	memset(&frame, 0, sizeof(frame));
	frame.shard = sh;
	frame.arena = ar;
	frame.slot = slot;
	frame.self = xtc_tnt_handle_make(sh->id, ar->type->id, slot, meta->gen);
	tl_frame = &frame;

	sh->scratch_off = 0;
	if (ar->type->init_fn != NULL)
		tr = ar->type->init_fn(iso, args, args_size);
	else
		tr = XTC_TNT_TRANSITION_WAIT_MESSAGE;

	tl_frame = saved_frame;

	if (tr.kind == XTC_TNT_CRASH) {
		/* init failed: reclaim the slot, bump gen. */
		frame_drop_staged(&frame);
		slot_teardown(ar, slot);
		*err = XTC_TNT_SPAWN_INIT_FAILED;
		return XTC_TNT_HANDLE_NONE;
	}

	*err = XTC_TNT_SPAWN_OK;
	/* The transition from init is interpreted by the same machinery
	 * the dispatch loop uses; record the desired post-init state. */
	switch (tr.kind) {
	case XTC_TNT_DONE:
		/* init says done immediately: torn down below. */
		break;
	case XTC_TNT_WAIT_MESSAGE:
		/* If init queued a message into our own mailbox (a self-send),
		 * we are immediately READY; otherwise park. */
		slot_set_state(ar, slot, (meta->mbox_depth > 0)
		    ? XTC_TNT_SLOT_READY : XTC_TNT_SLOT_WAIT_MESSAGE);
		break;
	case XTC_TNT_WAIT_IO:
		slot_set_state(ar, slot, XTC_TNT_SLOT_WAIT_IO);
		break;
	case XTC_TNT_YIELD:
	default:
		slot_set_state(ar, slot, XTC_TNT_SLOT_READY);
		break;
	}

	/* init's staged I/O is committed whatever init returned, so that an
	 * init that stages a close and is DONE closes its fd. */
	commit_staged_io(sh, &frame);
	if (tr.kind == XTC_TNT_DONE)
		slot_teardown(ar, slot);

	return frame.self;
}

/* ---- I/O commit (spawn couriers) ---------------------------------- */

/* Courier argument: heap-allocated, owned by the courier while it runs,
 * and on shard->couriers until then so a stopped runtime frees it.  The
 * op fields describe the op the courier is running, which is on its
 * slot's list and its fd's chain until the shard has taken its
 * completion; only then is the courier idle, and the shard may write its
 * next op.  The shard and its couriers are pinned to one loop, so these
 * are plain fields. */
typedef struct xtc_tnt_courier_arg {
	struct xtc_tnt_courier_arg *prev, *next; /* on shard->couriers */
	struct xtc_tnt_courier_arg *idle_next;   /* on shard->idle */
	xtc_notify_t     *wake;          /* signalled for go and quit */
	xtc_pid_t         pid;
	int               go;            /* the op may run */
	int               quit;          /* exit */
	xtc_tnt_shard_t  *shard;
	/* The op. */
	struct xtc_tnt_courier_arg *op_prev, *op_next; /* on slot->ops */
	struct xtc_tnt_courier_arg *fd_next;     /* on shard->fd_ops */
	xtc_tnt_arena_t  *arena;
	uint32_t          slot;
	xtc_tnt_handle_t  target;
	uint16_t      kind;
	int           fd;
	const void   *send_buf;
	size_t        send_len;
	void         *owned;         /* io_send_owned buffer: freed at post */
	int           cancel;        /* complete with -ECANCELED */
	/* Ordering on the fd: `then` is the close that runs once this op
	 * has been delivered; a close waits for n_before such ops.  One that
	 * is staged when the close has started counts too, and the close
	 * then starts again.  A close of an fd already closing (again)
	 * closes nothing.  closed: a close that has run. */
	struct xtc_tnt_courier_arg *then;
	int           n_before;
	int           started;
	int           again;
	int           closed;
} xtc_tnt_courier_arg_t;

/* Let ca's courier run its op. */
static void
courier_start(xtc_tnt_courier_arg_t *ca)
{
	ca->go = ca->started = 1;
	(void)xtc_notify_signal(ca->wake);
}

/* End an op soon: its courier completes it with -ECANCELED, unless it
 * has completed already. */
static void
op_cancel(xtc_tnt_courier_arg_t *ca)
{
	ca->cancel = 1;
	(void)xtc_proc_wake(ca->pid);
}

/*
 * End slot's Isolate: every handle to it is stale from here on, and its
 * I/O is cancelled (a close is not: the fd would leak).  The slot goes
 * back to the free list now, or with the completion of its last op
 * (op_done): a courier may still be reading a send buffer in it.
 */
static void
slot_teardown(xtc_tnt_arena_t *ar, uint32_t slot)
{
	xtc_tnt_slot_t *meta = &ar->slots[slot];
	xtc_tnt_envelope_t *e, *n;
	xtc_tnt_courier_arg_t *op;

	/* Drain + free any queued envelopes. */
	for (e = meta->mbox_head; e != NULL; e = n) {
		n = e->next;
		__os_free(e);
	}
	meta->mbox_head = meta->mbox_tail = NULL;
	meta->mbox_depth = 0;
	slot_set_state(ar, slot, XTC_TNT_SLOT_FREE);
	/* Generation bump: any handle to the old generation is now stale. */
	meta->gen = (meta->gen + 1) & XTC_TNT_GEN_MASK;
	if (meta->ops == NULL) {
		ar->free_list[ar->free_top++] = slot;
		return;
	}
	ar->n_dying++;
	for (op = meta->ops; op != NULL; op = op->op_next)
		if (op->kind != XTC_TNT_IO_TAG_CLOSE_COMPLETE)
			op_cancel(op);
}

/* ca has no op: the next staged one may go to it. */
static void
courier_put(xtc_tnt_shard_t *sh, xtc_tnt_courier_arg_t *ca)
{
	ca->idle_next = sh->idle;
	sh->idle = ca;
	sh->n_idle++;
}

/* The handler did not return XTC_TNT_WAIT_IO: its staged ops are never
 * committed.  Give back their couriers, and free the buffers
 * xtc_tnt_io_send_owned handed over. */
static void
frame_drop_staged(xtc_tnt_frame_t *fr)
{
	int i;

	for (i = 0; i < fr->n_staged; i++) {
		courier_put(fr->shard, fr->staged[i].ca);
		if (fr->staged[i].owned != NULL)
			__os_free(fr->staged[i].owned);
	}
	fr->n_staged = 0;
}

/* The chain of sh's undelivered ops that fd is on. */
static xtc_tnt_courier_arg_t **
fd_chain(xtc_tnt_shard_t *sh, int fd)
{
	return &sh->fd_ops[(uint32_t)fd & (XTC_TNT_FD_CHAINS - 1)];
}

/* The shard has taken op's completion.  Returns 0 if op is a close that
 * has to wait for an op staged on its fd since it started: it will
 * complete again.  Otherwise op is over: closes the fd of a close, starts
 * the close that waited for op, frees the slot of an ended Isolate with
 * its last op, makes the courier idle, and returns 1. */
static int
op_done(xtc_tnt_shard_t *sh, xtc_tnt_courier_arg_t *op)
{
	xtc_tnt_arena_t *ar = op->arena;
	xtc_tnt_slot_t *meta = &ar->slots[op->slot];
	xtc_tnt_courier_arg_t **link = fd_chain(sh, op->fd);

	if (op->n_before > 0) {
		op->started = 0;
		return 0;
	}
	while (*link != op)
		link = &(*link)->fd_next;
	*link = op->fd_next;
	if (op->op_prev != NULL)
		op->op_prev->op_next = op->op_next;
	else
		meta->ops = op->op_next;
	if (op->op_next != NULL)
		op->op_next->op_prev = op->op_prev;
	/* Off its chain first: the number may be the next connection's from
	 * here on. */
	if (op->kind == XTC_TNT_IO_TAG_CLOSE_COMPLETE && !op->again) {
		op->closed = 1;
		(void)close(op->fd);
	}
	if (op->then != NULL && --op->then->n_before == 0 &&
	    !op->then->started)
		courier_start(op->then);
	if (meta->ops == NULL && meta->state == XTC_TNT_SLOT_FREE) {
		ar->n_dying--;
		ar->free_list[ar->free_top++] = op->slot;
	}
	courier_put(sh, op);
	return 1;
}

static void
courier_link(xtc_tnt_courier_arg_t *ca)
{
	xtc_tnt_shard_t *sh = ca->shard;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	ca->prev = NULL;
	ca->next = sh->couriers;
	if (sh->couriers != NULL)
		sh->couriers->prev = ca;
	sh->couriers = ca;
	(void)__xtc_mtx_unlock(&sh->comp_lock);
}

static void
courier_unlink(xtc_tnt_courier_arg_t *ca)
{
	xtc_tnt_shard_t *sh = ca->shard;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	if (ca->prev != NULL)
		ca->prev->next = ca->next;
	else
		sh->couriers = ca->next;
	if (ca->next != NULL)
		ca->next->prev = ca->prev;
	(void)__xtc_mtx_unlock(&sh->comp_lock);
}

/* A courier with no op: an idle one, or a new one (NULL: out of memory). */
static xtc_tnt_courier_arg_t *
courier_get(xtc_tnt_shard_t *sh)
{
	xtc_tnt_courier_arg_t *ca;
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;

	if ((ca = sh->idle) != NULL) {
		sh->idle = ca->idle_next;
		if (--sh->n_idle < sh->idle_low)
			sh->idle_low = sh->n_idle;
		return ca;
	}
	if (__os_calloc(1, sizeof(*ca), (void **)&ca) != XTC_OK)
		return NULL;
	ca->shard = sh;
	popts.name = "tnt-io";
	courier_link(ca);
	if (xtc_notify_create(NULL, &ca->wake) != XTC_OK ||
	    xtc_proc_spawn(sh->loop, xtc_tnt_courier_main, ca, &popts,
	        &ca->pid) != XTC_OK) {
		courier_unlink(ca);
		xtc_notify_destroy(ca->wake);
		__os_free(ca);
		return NULL;
	}
	return ca;
}

/*
 * Order op, not yet on its fd's chain, against the shard's other ops on
 * its fd.  A close cancels those before it and waits until each has been
 * delivered.  While a close is undelivered its fd is closing: another
 * close waits for it and closes nothing, and any other op is cancelled
 * before it starts, and the close waits for it as well.  For the handler
 * of a cancelled op often answers the error with a close, which must
 * come while the fd is still closing: afterwards the number may name
 * another connection.
 */
static void
op_order(xtc_tnt_shard_t *sh, xtc_tnt_courier_arg_t *op)
{
	xtc_tnt_courier_arg_t *chain = *fd_chain(sh, op->fd), *o;

	for (o = chain; o != NULL; o = o->fd_next)
		if (o->fd == op->fd && !o->again &&
		    o->kind == XTC_TNT_IO_TAG_CLOSE_COMPLETE)
			break;                  /* fd is closing */
	if (op->kind != XTC_TNT_IO_TAG_CLOSE_COMPLETE) {
		if (o != NULL) {
			op->cancel = 1;
			op->then = o;
			o->n_before++;
		}
		return;
	}
	if (o != NULL) {
		while (o->then != NULL)
			o = o->then;
		o->then = op;
		op->n_before = 1;
		op->again = 1;
		return;
	}
	for (o = chain; o != NULL; o = o->fd_next)
		if (o->fd == op->fd && o->then == NULL) {
			o->then = op;
			op->n_before++;
			op_cancel(o);
		}
}

/* Commit a single staged op of slot: hand it to its courier. */
static void
xtc_tnt_commit_one_io(xtc_tnt_shard_t *sh, xtc_tnt_arena_t *ar, uint32_t slot,
    xtc_tnt_handle_t target, xtc_tnt_staged_io_t *s)
{
	xtc_tnt_slot_t *meta = &ar->slots[slot];
	xtc_tnt_courier_arg_t *ca = s->ca, **chain;

	ca->arena = ar;
	ca->slot = slot;
	ca->target = target;
	ca->kind = s->kind;
	ca->fd = s->fd;
	ca->send_buf = s->send_buf;
	ca->send_len = s->send_len;
	ca->owned = s->owned;
	ca->cancel = ca->again = ca->closed = 0;
	ca->n_before = ca->started = 0;
	ca->then = NULL;
	op_order(sh, ca);
	chain = fd_chain(sh, ca->fd);
	ca->fd_next = *chain;
	*chain = ca;
	ca->op_prev = NULL;
	if ((ca->op_next = meta->ops) != NULL)
		meta->ops->op_prev = ca;
	meta->ops = ca;
	if (ca->n_before == 0)
		courier_start(ca);
}

/* Let the idle couriers the shard's load has stopped needing exit:
 * those that have had no op since the last trim, which are the oldest
 * idle_low of the list.  At most one trim per XTC_TNT_COURIER_IDLE_NS;
 * the shard calls this before each park and every
 * XTC_TNT_COURIER_TRIM_TICKS ticks, so the couriers a burst needed
 * outlive it by two such periods at most on a parking shard. */
static void
courier_trim(xtc_tnt_shard_t *sh)
{
	xtc_tnt_courier_arg_t *ca, **link;
	uint32_t keep;
	int64_t now = 0;

	(void)__os_clock_mono(&now);
	if (now - sh->trim_at < XTC_TNT_COURIER_IDLE_NS)
		return;
	sh->trim_at = now;

	keep = sh->n_idle - sh->idle_low;
	sh->idle_low = sh->n_idle = keep;
	for (link = &sh->idle; keep > 0; keep--)
		link = &(*link)->idle_next;
	ca = *link;
	*link = NULL;
	while (ca != NULL) {
		xtc_tnt_courier_arg_t *next = ca->idle_next;

		ca->quit = 1;
		(void)xtc_notify_signal(ca->wake);
		ca = next;
	}
}

/* Park until ca's fd is ready.  Returns 0, or the result that ends the
 * op: -ECANCELED once it is cancelled or the shard stops, -EIO when the
 * fd cannot be waited for. */
static int32_t
courier_wait(xtc_tnt_courier_arg_t *ca, uint32_t interest)
{
	uint32_t revents;
	int rc;

	for (;;) {
		if (ca->cancel || xtc_atomic_load_i32(&ca->shard->stop,
		        xtc_mo_seq_cst))
			return -ECANCELED;
		/* Bounded, to look at the stop flag again.  Mail-blind: a
		 * courier reads no mail, so a message any proc sent it would
		 * end every later wait at once. */
		rc = xtc_proc_wait_fd(ca->fd, interest | XTC_IO_HUP |
		    XTC_IO_ERR | XTC_WAIT_FD_ONLY, 1000LL * 1000 * 1000,
		    &revents);
		if (rc != XTC_OK && rc != XTC_E_TIMEDOUT)
			return -EIO;
		/* A wake alone is op_cancel's, or a late one for an op this
		 * courier has already ended. */
		if (rc == XTC_OK && revents != XTC_WAIT_WAKE && !ca->cancel)
			return 0;
	}
}

/* One recv into a new buffer, given to c. */
static int32_t
courier_recv(xtc_tnt_courier_arg_t *ca, xtc_tnt_completion_t *c)
{
	const xtc_tnt_spec_t *spec = ca->shard->spec;
	uint32_t cap = spec->recv_buf_size ? spec->recv_buf_size :
	    XTC_TNT_DEFAULT_RECVBUF;
	void *buf = NULL;
	int32_t rc;
	ssize_t n;

	do {
		if ((rc = courier_wait(ca, XTC_IO_READABLE)) != 0) {
			__os_free(buf);
			return rc;
		}
		if (buf == NULL && __os_malloc(cap, &buf) != XTC_OK)
			return -ENOMEM;
		n = recv(ca->fd, buf, cap, MSG_DONTWAIT);  /* XTC_BLOCKING_OK: MSG_DONTWAIT, re-parks on EAGAIN */
	} while (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
	if (n > 0) {
		c->buffer = buf;
		c->buffer_len = (uint32_t)n;
	} else {
		__os_free(buf);
	}
	return (int32_t)n;
}

/* The whole send buffer. */
static int32_t
courier_send(xtc_tnt_courier_arg_t *ca)
{
	const uint8_t *p = ca->send_buf;
	size_t total = 0;
	int32_t rc = courier_wait(ca, XTC_IO_WRITABLE);
	ssize_t n;

	while (rc == 0 && total < ca->send_len) {
		n = send(ca->fd, p + total, ca->send_len - total, MSG_DONTWAIT);  /* XTC_BLOCKING_OK: MSG_DONTWAIT, re-parks on EAGAIN */
		if (n > 0)
			total += (size_t)n;
		else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			rc = courier_wait(ca, XTC_IO_WRITABLE);
		else
			return (int32_t)n;
	}
	return rc != 0 ? rc : (int32_t)total;
}

/* Run a courier's op and post its completion.  NB: from the post on, the
 * op fields are the shard's. */
static void
courier_run_op(xtc_tnt_courier_arg_t *ca)
{
	xtc_tnt_completion_t c;

	memset(&c, 0, sizeof(c));
	c.target = ca->target;
	c.op = ca;
	c.fd = ca->fd;
	c.tag = ca->kind;
	if (ca->kind == XTC_TNT_IO_TAG_RECV_COMPLETE)
		c.result = courier_recv(ca, &c);
	else if (ca->kind == XTC_TNT_IO_TAG_SEND_COMPLETE)
		c.result = courier_send(ca);
	/* A close is op_done()'s to make. */
	if (ca->owned != NULL) {
		__os_free(ca->owned);              /* io_send_owned: sent */
		ca->owned = NULL;
	}
	comp_post(ca->shard, &c);
}

/* Courier fiber: run each op the shard hands it, until it says to quit.
 * A proc per op costs a spawn and an exit, and a stack mapped and
 * unmapped for each op once more are in flight than the thread keeps
 * stacks for. */
static void
xtc_tnt_courier_main(void *arg)
{
	xtc_tnt_courier_arg_t *ca = arg;

	for (;;) {
		while (!ca->go && !ca->quit)
			(void)xtc_notify_wait(ca->wake, XTC_FOREVER);
		if (ca->quit)
			break;
		ca->go = 0;
		courier_run_op(ca);
	}
	courier_unlink(ca);
	xtc_notify_destroy(ca->wake);
	__os_free(ca);
}

/* ---- Ambient ctx_* API -------------------------------------------- */

/*
 * PUBLIC: int xtc_tnt_run __P((const xtc_tnt_spec_t *));
 * PUBLIC: void xtc_tnt_stop __P((void));
 * PUBLIC: xtc_tnt_spawn_error_t xtc_tnt_spawn_on __P((uint8_t, uint8_t, const void *, size_t));
 *
 * PUBLIC: xtc_tnt_send_result_t xtc_tnt_send __P((xtc_tnt_handle_t, uint16_t, const void *, size_t));
 * PUBLIC: xtc_tnt_spawn_error_t xtc_tnt_spawn __P((uint8_t, const void *, size_t, xtc_tnt_handle_t *));
 * PUBLIC: xtc_tnt_io_result_t xtc_tnt_submit_recv __P((int));
 * PUBLIC: xtc_tnt_io_result_t xtc_tnt_io_send __P((int, const void *, size_t));
 * PUBLIC: xtc_tnt_io_result_t xtc_tnt_io_send_owned __P((int, void *, size_t));
 * PUBLIC: void *xtc_tnt_recv_take __P((xtc_tnt_message_t *));
 * PUBLIC: xtc_tnt_io_result_t xtc_tnt_submit_close __P((int));
 * PUBLIC: void xtc_tnt_register_timer __P((uint64_t, uint16_t));
 * PUBLIC: xtc_tnt_handle_t xtc_tnt_self __P((void));
 * PUBLIC: uint8_t xtc_tnt_shard_id __P((void));
 * PUBLIC: void *xtc_tnt_scratch_arena __P((size_t));
 */

xtc_tnt_handle_t
xtc_tnt_self(void)
{
	return tl_frame ? tl_frame->self : XTC_TNT_HANDLE_NONE;
}

/* The shard for the current ambient call.  Prefer the per-turn frame's
 * shard (a STACK-LOCAL value, correct for the handler currently running)
 * over the thread-local tl_shard.  Under deterministic simulation all
 * shard fibers share one OS thread, so tl_shard -- set once per shard at
 * shard_main entry and not restored on yield -- can read STALE (a peer
 * shard that ran and yielded left tl_shard pointing at itself).  A
 * cross-shard xtc_tnt_send that runs a peer fiber can therefore leave a
 * following xtc_tnt_register_timer / xtc_tnt_spawn reading the wrong
 * shard and misrouting its courier onto the peer's loop and completion
 * ring.  The frame is stack-local and restored on return, so it is
 * always right inside a handler; fall back to tl_shard only outside one
 * (couriers etc., which never share the ambient API).  In production
 * (one thread per shard) frame->shard == tl_shard, so this is a no-op
 * there. */
static xtc_tnt_shard_t *
cur_shard(void)
{
	return tl_frame ? tl_frame->shard : tl_shard;
}

uint8_t
xtc_tnt_shard_id(void)
{
	return tl_shard ? tl_shard->id : 0;
}

void *
xtc_tnt_scratch_arena(size_t size)
{
	xtc_tnt_shard_t *sh = cur_shard();
	void *p;
	if (sh == NULL)
		return NULL;
	/* 16-byte align. */
	sh->scratch_off = (sh->scratch_off + 15u) & ~15u;
	if (sh->scratch_off + size > sh->scratch_cap)
		return NULL;
	p = sh->scratch + sh->scratch_off;
	sh->scratch_off += (uint32_t)size;
	return p;
}

xtc_tnt_send_result_t
xtc_tnt_send(xtc_tnt_handle_t to, uint16_t tag, const void *payload,
         size_t payload_size)
{
	xtc_tnt_shard_t *sh = cur_shard();
	xtc_tnt_message_t m;

	if (sh == NULL)
		return XTC_TNT_SEND_STALE_HANDLE;
	if (tag < XTC_TNT_USER_TAG_BASE)
		return XTC_TNT_SEND_STALE_HANDLE; /* reject system tags */
	if (payload_size > XTC_TNT_MAX_PAYLOAD_SIZE)
		payload_size = XTC_TNT_MAX_PAYLOAD_SIZE;

	memset(&m, 0, sizeof(m));
	m.tag = tag;
	m.body.user.source = xtc_tnt_self();
	m.body.user.payload_size = (uint16_t)payload_size;
	if (payload && payload_size)
		memcpy(m.body.user.payload, payload, payload_size);

	/* Intra-shard: straight into the arena mailbox (we own it). */
	if (xtc_tnt_handle_shard(to) == sh->id)
		return xtc_tnt_deliver(sh, to, &m);

	/* Cross-shard: never touch the target's mailbox from this thread.
	 * Push into the (this shard -> target shard) ring; the target moves
	 * it into the mailbox on its own thread.  A full ring drops, with
	 * feedback, exactly like a full mailbox. */
	{
		xtc_tnt_runtime_t *rt = sh->rt;
		uint8_t dst = xtc_tnt_handle_shard(to);
		if (dst >= rt->shard_count || rt->shards[dst] == NULL)
			return XTC_TNT_SEND_STALE_HANDLE;
		return xring_push(rt->shards[dst]->xin[sh->id],
		    rt->shards[dst], to, &m);
	}
}

/*
 * PUBLIC: xtc_tnt_send_result_t xtc_tnt_send_from __P((xtc_tnt_handle_t, xtc_tnt_handle_t, uint16_t, const void *, size_t));
 *
 * Send from OUTSIDE any handler: a proc, a plain thread, a signal-free
 * context.  Thread-safe.  `source` is what the receiver sees as
 * msg->body.user.source (XTC_TNT_HANDLE_NONE if none).  Results as for
 * xtc_tnt_send; a full external ring drops (XTC_TNT_SEND_MAILBOX_FULL).
 */
xtc_tnt_send_result_t
xtc_tnt_send_from(xtc_tnt_handle_t source, xtc_tnt_handle_t to,
    uint16_t tag, const void *payload, size_t payload_size)
{
	xtc_tnt_runtime_t *rt;
	xtc_tnt_shard_t *dst;
	xtc_tnt_message_t m;
	xtc_tnt_send_result_t r;
	uint8_t d;

	if (tag < XTC_TNT_USER_TAG_BASE || (rt = rt_get()) == NULL)
		return XTC_TNT_SEND_STALE_HANDLE;
	d = xtc_tnt_handle_shard(to);
	if (d >= rt->shard_count || (dst = rt->shards[d]) == NULL) {
		rt_put();
		return XTC_TNT_SEND_STALE_HANDLE;
	}
	if (payload_size > XTC_TNT_MAX_PAYLOAD_SIZE)
		payload_size = XTC_TNT_MAX_PAYLOAD_SIZE;
	memset(&m, 0, sizeof(m));
	m.tag = tag;
	m.body.user.source = source;
	m.body.user.payload_size = (uint16_t)payload_size;
	if (payload && payload_size)
		memcpy(m.body.user.payload, payload, payload_size);
	(void)__xtc_mtx_lock(&dst->ext_lock);
	r = xring_push(dst->ext, dst, to, &m);
	(void)__xtc_mtx_unlock(&dst->ext_lock);
	rt_put();
	return r;
}

/* Deliver a message into a target slot's mailbox.  Drop-on-full with
 * sender feedback (Tina's .mailbox_full semantics). */
static xtc_tnt_send_result_t
xtc_tnt_deliver(xtc_tnt_shard_t *sh, xtc_tnt_handle_t to, const xtc_tnt_message_t *m)
{
	xtc_tnt_arena_t *ar = shard_arena(sh, xtc_tnt_handle_type(to));
	uint32_t slot;
	xtc_tnt_slot_t *meta;
	xtc_tnt_envelope_t *e = NULL;

	if (ar == NULL)
		return XTC_TNT_SEND_STALE_HANDLE;
	slot = xtc_tnt_handle_slot(to);
	if (slot >= ar->slot_count)
		return XTC_TNT_SEND_STALE_HANDLE;
	meta = &ar->slots[slot];
	if (meta->state == XTC_TNT_SLOT_FREE)
		return XTC_TNT_SEND_STALE_HANDLE;
	if (meta->gen != xtc_tnt_handle_gen(to))
		return XTC_TNT_SEND_STALE_HANDLE;
	if (meta->mbox_depth >= ar->type->mailbox_capacity)
		return XTC_TNT_SEND_MAILBOX_FULL;   /* drop-on-full */

	if ((e = sh->env_free) != NULL)
		sh->env_free = e->next;
	else if (__os_malloc(sizeof(*e), (void **)&e) != XTC_OK)
		return XTC_TNT_SEND_POOL_EXHAUSTED;
	e->next = NULL;
	e->msg = *m;
	if (meta->mbox_tail)
		meta->mbox_tail->next = e;
	else
		meta->mbox_head = e;
	meta->mbox_tail = e;
	meta->mbox_depth++;

	/* A parked WAIT_MESSAGE slot becomes READY. */
	if (meta->state == XTC_TNT_SLOT_WAIT_MESSAGE) {
		if (XTC_DST_BUG(XTC_DST_BUG_TNT_READY_UNCOUNTED))
			meta->state = XTC_TNT_SLOT_READY;
		else
			slot_set_state(ar, slot, XTC_TNT_SLOT_READY);
	}

	/* If the target is on another shard's thread, wake it. */
	if (sh != tl_shard)
		shard_wake(sh);
	return XTC_TNT_SEND_OK;
}

xtc_tnt_spawn_error_t
xtc_tnt_spawn(uint8_t type_id, const void *args, size_t args_size,
          xtc_tnt_handle_t *out_handle)
{
	xtc_tnt_shard_t *sh = cur_shard();
	xtc_tnt_arena_t *ar;
	xtc_tnt_spawn_error_t err;
	xtc_tnt_handle_t h;

	if (sh == NULL)
		return XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED;
	ar = shard_arena(sh, type_id);
	if (ar == NULL)
		return XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED;
	h = slot_spawn(sh, ar, args, args_size, &err);
	if (out_handle)
		*out_handle = h;
	return err;
}

/* Stage an op into the current frame.  It gets its courier here, and not
 * at the commit, so that the handler hears of it when there is none to be
 * had: an op the commit could not start would never complete. */
static xtc_tnt_io_result_t
stage_io(uint16_t kind, int fd, const void *buf, size_t len)
{
	xtc_tnt_frame_t *fr = tl_frame;
	xtc_tnt_staged_io_t *s;
	xtc_tnt_courier_arg_t *ca;

	if (fr == NULL || fd < 0)
		return XTC_TNT_IO_BAD_FD;
	if (fr->n_staged >= XTC_TNT_MAX_STAGED_IO ||
	    (ca = courier_get(fr->shard)) == NULL)
		return XTC_TNT_IO_TOO_MANY;
	s = &fr->staged[fr->n_staged++];
	s->kind = kind;
	s->fd = fd;
	s->send_buf = buf;
	s->send_len = len;
	s->owned = NULL;
	s->ca = ca;
	return XTC_TNT_IO_OK;
}

xtc_tnt_io_result_t
xtc_tnt_submit_recv(int fd)
{
	return stage_io(XTC_TNT_IO_TAG_RECV_COMPLETE, fd, NULL, 0);
}

xtc_tnt_io_result_t
xtc_tnt_io_send(int fd, const void *buffer, size_t len)
{
	return stage_io(XTC_TNT_IO_TAG_SEND_COMPLETE, fd, buffer, len);
}

xtc_tnt_io_result_t
xtc_tnt_io_send_owned(int fd, void *buffer, size_t len)
{
	xtc_tnt_io_result_t r;

	if (buffer == NULL && len > 0)
		return XTC_TNT_IO_BAD_FD;
	r = xtc_tnt_io_send(fd, buffer, len);
	if (r == XTC_TNT_IO_OK)
		tl_frame->staged[tl_frame->n_staged - 1].owned = buffer;
	return r;
}

void *
xtc_tnt_recv_take(xtc_tnt_message_t *msg)
{
	void *b;

	if (msg == NULL || msg->tag != XTC_TNT_IO_TAG_RECV_COMPLETE)
		return NULL;
	b = msg->body.io.buffer;
	msg->body.io.buffer = NULL;            /* the shard no longer frees it */
	return b;
}

xtc_tnt_io_result_t
xtc_tnt_submit_close(int fd)
{
	return stage_io(XTC_TNT_IO_TAG_CLOSE_COMPLETE, fd, NULL, 0);
}

/* Timer: arm a one-shot timer that delivers `tag` back to this Isolate.
 * Implemented with a courier-like fiber that sleeps then posts. */
typedef struct xtc_tnt_timer_arg {
	struct xtc_tnt_timer_arg *prev, *next; /* on shard->timers */
	xtc_tnt_shard_t  *shard;
	xtc_tnt_handle_t  target;
	uint64_t      duration_ns;
	uint16_t      tag;
} xtc_tnt_timer_arg_t;

static void
timer_link(xtc_tnt_timer_arg_t *ta)
{
	xtc_tnt_shard_t *sh = ta->shard;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	ta->prev = NULL;
	ta->next = sh->timers;
	if (sh->timers != NULL)
		sh->timers->prev = ta;
	sh->timers = ta;
	(void)__xtc_mtx_unlock(&sh->comp_lock);
}

static void
timer_unlink(xtc_tnt_timer_arg_t *ta)
{
	xtc_tnt_shard_t *sh = ta->shard;
	(void)__xtc_mtx_lock(&sh->comp_lock);
	if (ta->prev != NULL)
		ta->prev->next = ta->next;
	else
		sh->timers = ta->next;
	if (ta->next != NULL)
		ta->next->prev = ta->prev;
	(void)__xtc_mtx_unlock(&sh->comp_lock);
}

static void
xtc_tnt_timer_main(void *arg)
{
	xtc_tnt_timer_arg_t *ta = arg;
	xtc_tnt_completion_t c;

	(void)xtc_proc_sleep((int64_t)ta->duration_ns);
	memset(&c, 0, sizeof(c));
	c.target = ta->target;
	c.tag = ta->tag;
	c.fd = -1;
	c.result = 0;
	comp_post(ta->shard, &c);
	timer_unlink(ta);
	__os_free(ta);
}

void
xtc_tnt_register_timer(uint64_t duration_ns, uint16_t tag)
{
	xtc_tnt_shard_t *sh = cur_shard();
	xtc_tnt_timer_arg_t *ta = NULL;
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;

	if (sh == NULL)
		return;
	if (__os_calloc(1, sizeof(*ta), (void **)&ta) != XTC_OK)
		return;
	ta->shard = sh;
	ta->target = xtc_tnt_self();
	ta->duration_ns = duration_ns;
	ta->tag = tag;
	popts.name = "tnt-timer";
	timer_link(ta);
	if (xtc_proc_spawn(sh->loop, xtc_tnt_timer_main, ta, &popts, &pid) !=
	    XTC_OK) {
		timer_unlink(ta);
		__os_free(ta);
	}
}

/* External / cross-thread spawn: enqueue a request onto the target
 * shard's spawn inbox and wake it. */
xtc_tnt_spawn_error_t
xtc_tnt_spawn_on(uint8_t shard, uint8_t type_id, const void *args,
             size_t args_size)
{
	xtc_tnt_runtime_t *rt = rt_get();
	xtc_tnt_shard_t *sh;
	xtc_tnt_spawn_req_t *req = NULL;

	if (rt == NULL)
		return XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED;
	if (shard >= rt->shard_count || (sh = rt->shards[shard]) == NULL) {
		rt_put();
		return XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED;
	}
	if (args_size > XTC_TNT_MAX_INIT_ARGS_SIZE)
		args_size = XTC_TNT_MAX_INIT_ARGS_SIZE;

	if (__os_calloc(1, sizeof(*req), (void **)&req) != XTC_OK) {
		rt_put();
		return XTC_TNT_SPAWN_ARENA_FULL;
	}
	req->type_id = type_id;
	req->args_size = args_size;
	if (args && args_size)
		memcpy(req->args, args, args_size);

	(void)__xtc_mtx_lock(&sh->spawn_lock);
	req->next = NULL;
	if (sh->spawn_tail)
		sh->spawn_tail->next = req;
	else
		sh->spawn_head = req;
	sh->spawn_tail = req;
	(void)__xtc_mtx_unlock(&sh->spawn_lock);
	shard_wake(sh);
	rt_put();
	return XTC_TNT_SPAWN_OK;
}

/* ---- Dispatch -- run one handler for a READY slot ----------------- */

/* Commit the staged I/O recorded in `fr` after a handler returned
 * XTC_TNT_WAIT_IO. */
static void
commit_staged_io(xtc_tnt_shard_t *sh, xtc_tnt_frame_t *fr)
{
	int i;
	for (i = 0; i < fr->n_staged; i++)
		xtc_tnt_commit_one_io(sh, fr->arena, fr->slot, fr->self,
		    &fr->staged[i]);
}

/* Run the handler for one slot with `msg`, then interpret the
 * transition.  Returns 1 if the slot was torn down. */
static int
dispatch_slot(xtc_tnt_shard_t *sh, xtc_tnt_arena_t *ar, uint32_t slot,
              xtc_tnt_message_t *msg)
{
	xtc_tnt_slot_t *meta = &ar->slots[slot];
	void *iso = slot_isolate(ar, slot);
	xtc_tnt_frame_t frame;
	xtc_tnt_frame_t *saved = tl_frame;
	xtc_tnt_transition_t tr;

	memset(&frame, 0, sizeof(frame));
	frame.shard = sh;
	frame.arena = ar;
	frame.slot = slot;
	frame.self = xtc_tnt_handle_make(sh->id, ar->type->id, slot, meta->gen);
	tl_frame = &frame;

	sh->scratch_off = 0;
	tr = ar->type->handler_fn(iso, msg);

	tl_frame = saved;
	if (tr.kind != XTC_TNT_WAIT_IO)
		frame_drop_staged(&frame);

	switch (tr.kind) {
	case XTC_TNT_DONE:
	case XTC_TNT_CRASH:
		/* Level-1 voluntary teardown (a real segfault would unwind
		 * the shard fiber -- Level-2 -- and is layer-future work). */
		slot_teardown(ar, slot);
		return 1;
	case XTC_TNT_WAIT_IO:
		slot_set_state(ar, slot, XTC_TNT_SLOT_WAIT_IO);
		commit_staged_io(sh, &frame);
		return 0;
	case XTC_TNT_WAIT_MESSAGE:
		slot_set_state(ar, slot, (meta->mbox_depth > 0)
		    ? XTC_TNT_SLOT_READY : XTC_TNT_SLOT_WAIT_MESSAGE);
		return 0;
	case XTC_TNT_YIELD:
	default:
		slot_set_state(ar, slot, XTC_TNT_SLOT_READY);
		return 0;
	}
}

/* Drain external spawn requests for this shard.  One that finds its
 * arena full while a slot is dying waits for that slot, which comes back
 * with a completion and so with a tick: xtc_tnt_spawn_on has already
 * told the caller that the request was taken. */
static void
drain_spawns(xtc_tnt_shard_t *sh)
{
	xtc_tnt_spawn_req_t *head, *req, *n, *keep = NULL, *last = NULL;

	(void)__xtc_mtx_lock(&sh->spawn_lock);
	head = sh->spawn_head;
	sh->spawn_head = sh->spawn_tail = NULL;
	(void)__xtc_mtx_unlock(&sh->spawn_lock);

	for (req = head; req != NULL; req = n) {
		xtc_tnt_arena_t *ar = shard_arena(sh, req->type_id);
		n = req->next;
		if (ar != NULL && ar->free_top == 0 && ar->n_dying > 0) {
			if (keep == NULL)
				keep = req;
			else
				last->next = req;
			last = req;
			continue;
		}
		if (ar != NULL) {
			xtc_tnt_spawn_error_t err;
			(void)slot_spawn(sh, ar, req->args, req->args_size,
			    &err);
		}
		__os_free(req);
	}
	if (keep == NULL)
		return;
	/* Ahead of the requests that came meanwhile. */
	(void)__xtc_mtx_lock(&sh->spawn_lock);
	last->next = sh->spawn_head;
	sh->spawn_head = keep;
	if (sh->spawn_tail == NULL)
		sh->spawn_tail = last;
	(void)__xtc_mtx_unlock(&sh->spawn_lock);
}

/* Drain completions: deliver each as an I/O message to its target. */
static void
drain_completions(xtc_tnt_shard_t *sh)
{
	xtc_tnt_completion_t c;

	while (comp_pop(sh, &c)) {
		xtc_tnt_arena_t *ar = shard_arena(sh, xtc_tnt_handle_type(c.target));
		uint32_t slot;
		xtc_tnt_slot_t *meta;
		xtc_tnt_message_t m;

		if (c.op != NULL && !op_done(sh, c.op))
			continue;
		if (ar == NULL) {
			if (c.buffer)
				__os_free(c.buffer);
			continue;
		}
		slot = xtc_tnt_handle_slot(c.target);
		if (slot >= ar->slot_count) {
			if (c.buffer)
				__os_free(c.buffer);
			continue;
		}
		meta = &ar->slots[slot];
		/* Stale target (torn down while I/O was in flight): drop. */
		if (meta->state == XTC_TNT_SLOT_FREE ||
		    meta->gen != xtc_tnt_handle_gen(c.target)) {
			if (c.buffer)
				__os_free(c.buffer);
			continue;
		}

		memset(&m, 0, sizeof(m));
		m.tag = c.tag;
		if (c.tag == XTC_TNT_TAG_TIMER) {
			m.body.user.source = c.target;
		} else {
			m.body.io.fd = c.fd;
			m.body.io.result = c.result;
			m.body.io.buffer = c.buffer;
			m.body.io.buffer_len = c.buffer_len;
		}

		/* The I/O completion drives the slot directly (it was
		 * WAIT_IO).  Dispatch the handler synchronously with this
		 * message, then free the recv buffer. */
		{
			void *iso = slot_isolate(ar, slot);
			xtc_tnt_frame_t frame;
			xtc_tnt_frame_t *saved = tl_frame;
			xtc_tnt_transition_t tr;

			memset(&frame, 0, sizeof(frame));
			frame.shard = sh;
			frame.arena = ar;
			frame.slot = slot;
			frame.self = xtc_tnt_handle_make(sh->id, ar->type->id,
			    slot, meta->gen);
			tl_frame = &frame;
			sh->scratch_off = 0;
			tr = ar->type->handler_fn(iso, &m);
			tl_frame = saved;
			if (tr.kind != XTC_TNT_WAIT_IO)
				frame_drop_staged(&frame);

			/* NULL when the handler kept it (xtc_tnt_recv_take). */
			if (m.body.io.buffer != NULL)
				__os_free(m.body.io.buffer);

			switch (tr.kind) {
			case XTC_TNT_DONE:
			case XTC_TNT_CRASH:
				slot_teardown(ar, slot);
				break;
			case XTC_TNT_WAIT_IO:
				slot_set_state(ar, slot, XTC_TNT_SLOT_WAIT_IO);
				commit_staged_io(sh, &frame);
				break;
			case XTC_TNT_WAIT_MESSAGE:
				slot_set_state(ar, slot, (meta->mbox_depth > 0)
				    ? XTC_TNT_SLOT_READY : XTC_TNT_SLOT_WAIT_MESSAGE);
				break;
			default:
				slot_set_state(ar, slot, XTC_TNT_SLOT_READY);
				break;
			}
		}
	}
}

#if defined(XTC_DIAGNOSTIC)
/*
 * DIAGNOSTIC: recount an arena's READY slots, and those of them among
 * the first `scanned` slots from pass_start, and compare with n_ready
 * and with `behind`.  A difference means some write of a slot's state
 * did not go through slot_set_state(); abort at the tick that shows it
 * rather than leave a READY slot that no tick will dispatch.  Compiled
 * out in a normal build.
 */
static void
arena_check_ready(const xtc_tnt_shard_t *sh, const xtc_tnt_arena_t *ar,
    uint32_t scanned, uint32_t behind)
{
	uint32_t i, ready = 0, visited = 0;

	for (i = 0; i < ar->slot_count; i++) {
		uint32_t dist = i >= ar->pass_start ? i - ar->pass_start :
		    i + ar->slot_count - ar->pass_start;

		if (ar->slots[i].state != XTC_TNT_SLOT_READY)
			continue;
		ready++;
		if (dist < scanned)
			visited++;
	}
	if (ready != ar->n_ready || visited != behind) {
		fprintf(stderr,
		    "XTC DIAGNOSTIC: tnt shard %u arena \"%s\": n_ready %u "
		    "with %u behind the pass, but %u slots are READY and %u "
		    "of them behind it\n", (unsigned)sh->id, ar->type->name,
		    (unsigned)ar->n_ready, (unsigned)behind, (unsigned)ready,
		    (unsigned)visited);
		abort();
	}
}
#endif

/* One scheduler tick: drain external inputs, then for each type, for
 * each READY slot (budgeted), pop the head message and dispatch.
 * Returns the number of handlers run. */
static int
shard_tick(xtc_tnt_shard_t *sh)
{
	int ran = 0;
	int ai;

	drain_xshard(sh);
	drain_completions(sh);
	drain_spawns(sh);   /* after: a completion can free a slot */

	for (ai = 0; ai < sh->n_arenas; ai++) {
		xtc_tnt_arena_t *ar = &sh->arenas[ai];
		uint32_t budget = ar->type->budget_weight
		    ? ar->type->budget_weight : ar->slot_count;
		uint32_t scanned = 0;
		uint32_t dispatched = 0;
		uint32_t again = 0;   /* dispatched, and READY again */
		uint32_t cursor = ar->cursor;

		/* A pass visits each slot once, from the cursor, and ends
		 * at the budget or once no slot it has yet to visit is
		 * READY: the READY ones it has passed are those it left
		 * READY (again) and those made READY behind it since
		 * (pass_behind).  The slot_count bound keeps a count that
		 * is too high to the cost of the full circle. */
		ar->pass_start = cursor;
		while (dispatched < budget &&
		    ar->n_ready > again + ar->pass_behind &&
		    scanned < ar->slot_count) {
			uint32_t slot = cursor;
			xtc_tnt_slot_t *meta = &ar->slots[slot];

			if (++cursor == ar->slot_count)
				cursor = 0;
			if (meta->state != XTC_TNT_SLOT_READY) {
				scanned++;
				continue;
			}
			/* The slots before this one are behind the pass
			 * for whatever its handler does. */
			ar->pass_scanned = scanned++;

			if (meta->mbox_depth > 0) {
				/* Pop head message, dispatch. */
				xtc_tnt_envelope_t *e = meta->mbox_head;
				xtc_tnt_message_t msg = e->msg;
				meta->mbox_head = e->next;
				if (meta->mbox_head == NULL)
					meta->mbox_tail = NULL;
				meta->mbox_depth--;
				e->next = sh->env_free;
				sh->env_free = e;
				(void)dispatch_slot(sh, ar, slot, &msg);
			} else {
				/* READY with no message: a YIELD re-run with a
				 * synthetic empty message (tag 0). */
				xtc_tnt_message_t msg;
				memset(&msg, 0, sizeof(msg));
				(void)dispatch_slot(sh, ar, slot, &msg);
			}
			if (meta->state == XTC_TNT_SLOT_READY)
				again++;
			ran++;
			dispatched++;
		}
#if defined(XTC_DIAGNOSTIC)
		arena_check_ready(sh, ar, scanned, again + ar->pass_behind);
#endif
		/* Only the budget moves the cursor: a pass that ran out of
		 * READY slots would have come round to where it began. */
		if (dispatched == budget &&
		    !XTC_DST_BUG(XTC_DST_BUG_TNT_CURSOR_REWIND))
			ar->cursor = cursor;
		ar->pass_scanned = 0;
		ar->pass_behind = 0;
	}
#if defined(XTC_DIAGNOSTIC)
	for (ai = 0; ai < sh->n_arenas; ai++)
		arena_check_ready(sh, &sh->arenas[ai], 0, 0);
#endif
	return ran;
}

/* Is there any work left (live slots that are READY, or pending I/O)? */
static int
xring_pending(const xtc_tnt_xring_t *r)
{
	/* seq_cst tail load: the shard's half of the Dekker pair (see
	 * xring_push). */
	return r != NULL &&
	    xtc_atomic_load_u32(&((xtc_tnt_xring_t *)r)->tail,
	        xtc_mo_seq_cst) !=
	    xtc_atomic_load_u32(&((xtc_tnt_xring_t *)r)->head, xtc_mo_relaxed);
}

static int
shard_has_ready(xtc_tnt_shard_t *sh)
{
	int ai;

	for (ai = 0; ai < sh->rt->shard_count; ai++)
		if (xring_pending(sh->xin[ai]))
			return 1;
	if (xring_pending(sh->ext))
		return 1;
	for (ai = 0; ai < sh->n_arenas; ai++)
		if (sh->arenas[ai].n_ready > 0)
			return 1;
	return 0;
}

/* ---- Shard main fiber --------------------------------------------- */

static void
xtc_tnt_shard_main(void *arg)
{
	xtc_tnt_shard_t *sh = arg;
	uint8_t drain[256];

	tl_shard = sh;

	/* Boot isolate: shard 0 auto-spawns one instance of spec.boot_type
	 * (Tina's boot spec spawns a root).  boot_type < 0 disables it, and
	 * a system stopped before this shard started does not boot. */
	if (sh->id == 0 && sh->spec->boot_type >= 0 &&
	    !xtc_atomic_load_i32(&sh->rt->stop, xtc_mo_seq_cst)) {
		xtc_tnt_arena_t *ar = shard_arena(sh,
		    (uint8_t)sh->spec->boot_type);
		if (ar != NULL) {
			xtc_tnt_spawn_error_t err;
			(void)slot_spawn(sh, ar, NULL, 0, &err);
		}
	}

	for (;;) {
		(void)shard_tick(sh);
		/* For a shard that never parks. */
		if ((++sh->ticks & (XTC_TNT_COURIER_TRIM_TICKS - 1)) == 0)
			courier_trim(sh);

		if (xtc_atomic_load_i32(&sh->stop, xtc_mo_seq_cst) ||
		    xtc_atomic_load_i32(&sh->rt->stop, xtc_mo_seq_cst)) {
			xtc_atomic_store_i32(&sh->stop, 1, xtc_mo_seq_cst);
			break;
		}

		/* If there is still READY work, loop again without parking. */
		if (shard_has_ready(sh)) {
			xtc_yield();   /* let couriers / peers run */
			continue;
		}

		/* Busy-poll (spec->spin_ns): look for ring input without
		 * parking, yielding so couriers and timers on this loop run.
		 * A message that arrives in the window costs no wake. */
		if (sh->spec->spin_ns > 0 && !__xtc_sim_active()) {
			int64_t now = 0, until;
			int got = 0;
			(void)__os_clock_mono(&now);
			until = now + sh->spec->spin_ns;
			while (now < until &&
			    !xtc_atomic_load_i32(&sh->rt->stop,
			        xtc_mo_seq_cst)) {
				if (shard_has_ready(sh)) {
					got = 1;
					break;
				}
				xtc_yield();
				(void)__os_clock_mono(&now);
			}
			if (got)
				continue;
		}

		/* Under deterministic simulation the shard parks on its own
		 * proc mailbox (a sim-modeled cross-loop park/wake) instead of
		 * the real wake pipe: shard_wake sends a one-byte message here,
		 * so a cross-shard deliver or a timer/courier completion makes
		 * this shard runnable deterministically on the next step.  A
		 * bounded timeout still lets the shard re-check the stop flag
		 * and any ready work if no wake arrives.  All a pure function of
		 * the seed.  ADDITIVE: gated on __xtc_sim_active(); the
		 * production path below is byte-identical. */
		if (__xtc_sim_active()) {
			void *wm = NULL;
			size_t wn = 0;
			/* A wake that arrived while we were ticking (or in the
			 * window before this park) is recorded in pending_wake;
			 * consume it and re-tick immediately instead of parking,
			 * so no wake is lost. */
			if (xtc_atomic_exchange_i32(&sh->pending_wake, 0,
			        xtc_mo_seq_cst))
				continue;
			/* Otherwise park on our own mailbox until shard_wake
			 * sends a byte or the bounded timeout lets us re-check
			 * the stop flag.  Drain the wake message (coalesced --
			 * one tick handles all ready work). */
			if (xtc_recv(&wm, &wn, 50LL * 1000 * 1000) == XTC_OK &&
			    wm != NULL)
				__os_free(wm);
			xtc_atomic_store_i32(&sh->pending_wake, 0,
			    xtc_mo_seq_cst);
			continue;
		}

		/* Park on the wake pipe (couriers, timers, cross-shard sends,
		 * and external spawns all write a byte).  Bounded timeout so
		 * we re-check the stop flag.  Announce the park first and look
		 * at the rings once more: a ring producer that pushed before
		 * the store is seen here, one that pushes after it sees
		 * sleeping == 1 and writes the wake byte. */
		xtc_atomic_store_i32(&sh->sleeping, 1, xtc_mo_seq_cst);
		if (shard_has_ready(sh)) {
			xtc_atomic_store_i32(&sh->sleeping, 0, xtc_mo_seq_cst);
			continue;
		}
		courier_trim(sh);
		{
			uint32_t revents = 0;
			/* Mail-blind, as courier_wait() is. */
			(void)xtc_proc_wait_fd(sh->wake_rd,
			    XTC_IO_READABLE | XTC_WAIT_FD_ONLY,
			    200LL * 1000 * 1000, &revents);
			/* Drain the pipe (coalesced wakeups). */
			while (read(sh->wake_rd, drain, sizeof(drain)) > 0)  /* XTC_BLOCKING_OK: nonblocking pipe drain after a ready wait */
				;
		}
		xtc_atomic_store_i32(&sh->sleeping, 0, xtc_mo_seq_cst);
	}

	/* Stop the executor from inside its run: xtc_exec_run starts by
	 * clearing a stop that reached the executor before it, which is
	 * where a stop made while the system was starting went. */
	(void)xtc_exec_stop(sh->rt->exec);
	tl_shard = NULL;
}

/* ---- Boot --------------------------------------------------------- */

static int
arena_init(xtc_tnt_shard_t *sh, int idx, const xtc_tnt_type_t *type)
{
	xtc_tnt_arena_t *ar = &sh->arenas[idx];
	uint32_t i;
	xtc_slab_opts_t mopts = XTC_SLAB_OPTS_INIT;
	xtc_slab_opts_t sopts = XTC_SLAB_OPTS_INIT;
	char nbuf[64];

	memset(ar, 0, sizeof(*ar));
	ar->type = type;
	ar->slot_count = type->slot_count;
	ar->cursor = 0;

	/* Defense-in-depth: slot_count and stride are caller-supplied type
	 * config (not wire input, so this is a misconfiguration guard, not
	 * a remote CVE).  Reject a type whose arena-sizing product
	 * slot_count * per_slot_bytes would overflow size_t before we hand
	 * it to the allocator, where the wrap would under-allocate and
	 * every subsequent slot index become an out-of-bounds write.  The
	 * largest per-slot multiplier is max(stride, sizeof(slot_t),
	 * sizeof(uint32_t)); guarding against that one bound covers all
	 * three products.  (On a 64-bit size_t a uint32_t * a small const
	 * cannot overflow, so only the stride term is live there; on a
	 * 32-bit size_t all three matter.) */
	if (ar->slot_count == 0)
		return -1;
	{
		size_t per_slot = type->stride;
		if (sizeof(xtc_tnt_slot_t) > per_slot)
			per_slot = sizeof(xtc_tnt_slot_t);
		if (sizeof(uint32_t) > per_slot)
			per_slot = sizeof(uint32_t);
		if (per_slot != 0 &&
		    (size_t)ar->slot_count > SIZE_MAX / per_slot)
			return -1;
	}

	/* Carve the metadata + Isolate-store arrays from boot-time slab
	 * caches sized for the whole arena.  We allocate the arrays as one
	 * big object each (chunk_size grown to fit) so it is a single
	 * boot-time allocation per array -- no per-slot malloc. */
	snprintf(nbuf, sizeof(nbuf), "tnt.meta.%u.%s", sh->id, type->name);
	mopts.name = nbuf;
	mopts.obj_size = (size_t)ar->slot_count * sizeof(xtc_tnt_slot_t);
	mopts.chunk_size = mopts.obj_size + 4096;
	mopts.align = 64;
	if (xtc_slab_create(&mopts, &sh->slot_cache[idx]) != XTC_OK)
		return -1;
	ar->slots = xtc_slab_alloc(sh->slot_cache[idx]);
	if (ar->slots == NULL)
		return -1;
	memset(ar->slots, 0, mopts.obj_size);

	snprintf(nbuf, sizeof(nbuf), "tnt.store.%u.%s", sh->id, type->name);
	sopts.name = nbuf;
	sopts.obj_size = (size_t)ar->slot_count * type->stride;
	sopts.chunk_size = sopts.obj_size + 4096;
	sopts.align = 64;
	if (xtc_slab_create(&sopts, &sh->store_cache[idx]) != XTC_OK)
		return -1;
	ar->store = xtc_slab_alloc(sh->store_cache[idx]);
	if (ar->store == NULL)
		return -1;

	/* Free list (a boot allocation; small). */
	if (__os_malloc((size_t)ar->slot_count * sizeof(uint32_t),
	    (void **)&ar->free_list) != XTC_OK || ar->free_list == NULL)
		return -1;
	ar->free_top = 0;
	for (i = 0; i < ar->slot_count; i++) {
		ar->slots[i].gen = 1;        /* gen 0 reserved for NONE */
		ar->slots[i].state = XTC_TNT_SLOT_FREE;
		/* push in reverse so slot 0 is allocated first */
		ar->free_list[ar->free_top++] = ar->slot_count - 1 - i;
	}
	return 0;
}

static int
shard_init(xtc_tnt_runtime_t *rt, uint8_t id, xtc_tnt_shard_t **out)
{
	xtc_tnt_shard_t *sh = NULL;
	const xtc_tnt_spec_t *spec = &rt->spec;
	int i;
	int pfd[2];
	uint32_t scratch_cap;

	if (__os_calloc(1, sizeof(*sh), (void **)&sh) != XTC_OK)
		return -1;
	sh->id = id;
	sh->spec = spec;
	sh->rt = rt;
	xtc_atomic_store_i32(&sh->stop, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&sh->pending_wake, 0, xtc_mo_relaxed);
	xtc_atomic_store_i32(&sh->sleeping, 0, xtc_mo_relaxed);
	pthread_mutex_init(&sh->comp_lock, NULL);
	pthread_mutex_init(&sh->spawn_lock, NULL);
	pthread_mutex_init(&sh->ext_lock, NULL);
	/* One ring per possible source shard (a shard never sends to itself
	 * through a ring), plus the external one.  Boot-time allocations;
	 * the hot path never allocates for a cross-shard message. */
	for (i = 0; i < rt->shard_count; i++) {
		if (i == id)
			continue;
		if (__os_aligned_alloc(64, sizeof(xtc_tnt_xring_t),
		    (void **)&sh->xin[i]) != XTC_OK)
			goto fail;
		xtc_atomic_store_u32(&sh->xin[i]->head, 0, xtc_mo_relaxed);
		xtc_atomic_store_u32(&sh->xin[i]->tail, 0, xtc_mo_relaxed);
	}
	if (__os_aligned_alloc(64, sizeof(xtc_tnt_xring_t),
	    (void **)&sh->ext) != XTC_OK)
		goto fail;
	xtc_atomic_store_u32(&sh->ext->head, 0, xtc_mo_relaxed);
	xtc_atomic_store_u32(&sh->ext->tail, 0, xtc_mo_relaxed);

	if (__os_calloc(XTC_TNT_COMPLETION_CAP, sizeof(xtc_tnt_completion_t),
	    (void **)&sh->comp_ring) != XTC_OK || sh->comp_ring == NULL)
		goto fail;

	scratch_cap = spec->scratch_size ? spec->scratch_size : 65536;
	sh->scratch_cap = scratch_cap;
	if (__os_malloc(scratch_cap, (void **)&sh->scratch) != XTC_OK ||
	    sh->scratch == NULL)
		goto fail;

	if (pipe(pfd) != 0)
		goto fail;
	sh->wake_rd = pfd[0];
	sh->wake_wr = pfd[1];
	(void)fcntl(sh->wake_rd, F_SETFL, O_NONBLOCK);  /* XTC_BLOCKING_OK: fd flag set */
	(void)fcntl(sh->wake_wr, F_SETFL, O_NONBLOCK);  /* XTC_BLOCKING_OK: fd flag set */

	for (i = 0; i < spec->n_types; i++) {
		if (arena_init(sh, i, &spec->types[i]) != 0)
			goto fail;
		sh->n_arenas++;
	}

	*out = sh;
	return 0;

fail:
	if (sh) {
		for (i = 0; i < XTC_TNT_MAX_SHARDS; i++)
			if (sh->xin[i] != NULL)
				__os_aligned_free(sh->xin[i]);
		if (sh->ext != NULL)
			__os_aligned_free(sh->ext);
		if (sh->comp_ring)
			__os_free(sh->comp_ring);
		if (sh->scratch)
			__os_free(sh->scratch);
		__os_free(sh);
	}
	return -1;
}

/* The xtc_exec task that establishes the shard fiber on its loop.  It
 * runs once on the target loop, spawns the long-lived shard proc on
 * that loop, and completes (XTC_TASK_DONE). */
static int
shard_bootstrap(xtc_task_t *self, void *arg)
{
	xtc_tnt_shard_t *sh = arg;
	xtc_proc_opts_t popts = XTC_PROC_OPTS_INIT;
	xtc_pid_t pid;
	xtc_loop_t *loop;

	(void)self;
	loop = xtc_exec_loop(sh->rt->exec, sh->id);
	sh->loop = loop;
	popts.name = "tnt-shard";
	(void)xtc_proc_spawn(loop, xtc_tnt_shard_main, sh, &popts, &pid);
	/* Record the shard proc's own pid so shard_wake can wake it via its
	 * mailbox under sim.  Captured here (not in shard_main) so it is set
	 * before any peer shard's fiber can send to it. */
	sh->self_pid = pid;
	return XTC_TASK_DONE;
}

/* Release a shard's arenas and backing memory.  Called after the
 * executor has stopped (no shard fiber is running). */
static void
shard_destroy(xtc_tnt_shard_t *sh)
{
	int i;
	xtc_tnt_spawn_req_t *req, *n;
	xtc_tnt_completion_t c;

	if (sh == NULL)
		return;

	/* Drain + free any queued mailbox envelopes still in arenas. */
	for (i = 0; i < sh->n_arenas; i++) {
		xtc_tnt_arena_t *ar = &sh->arenas[i];
		uint32_t s;
		for (s = 0; s < ar->slot_count; s++) {
			xtc_tnt_envelope_t *e, *en;
			for (e = ar->slots[s].mbox_head; e != NULL; e = en) {
				en = e->next;
				__os_free(e);
			}
		}
		if (ar->free_list)
			__os_free(ar->free_list);
		/* slots + store live in slab caches destroyed below. */
		if (sh->slot_cache[i])
			xtc_slab_destroy(sh->slot_cache[i]);
		if (sh->store_cache[i])
			xtc_slab_destroy(sh->store_cache[i]);
	}

	while (sh->env_free != NULL) {
		xtc_tnt_envelope_t *e = sh->env_free;
		sh->env_free = e->next;
		__os_free(e);
	}

	/* Recvs that completed after the shard's last tick. */
	while (comp_pop(sh, &c))
		if (c.buffer != NULL)
			__os_free(c.buffer);

	/* Timers still armed when the runtime stopped: their fibers were
	 * freed with the loop, before they could free their args. */
	while (sh->timers != NULL) {
		xtc_tnt_timer_arg_t *ta = sh->timers;
		sh->timers = ta->next;
		__os_free(ta);
	}
	/* Couriers parked on their fds or idle when it stopped, likewise.
	 * A close the stop came ahead of still closes its fd. */
	while (sh->couriers != NULL) {
		xtc_tnt_courier_arg_t *ca = sh->couriers;
		sh->couriers = ca->next;
		if (ca->kind == XTC_TNT_IO_TAG_CLOSE_COMPLETE && !ca->again &&
		    !ca->closed)
			(void)close(ca->fd);
		if (ca->owned != NULL)
			__os_free(ca->owned);
		xtc_notify_destroy(ca->wake);
		__os_free(ca);
	}

	/* Drain pending external spawn requests. */
	for (req = sh->spawn_head; req != NULL; req = n) {
		n = req->next;
		__os_free(req);
	}

	for (i = 0; i < XTC_TNT_MAX_SHARDS; i++)
		if (sh->xin[i] != NULL)
			__os_aligned_free(sh->xin[i]);
	if (sh->ext != NULL)
		__os_aligned_free(sh->ext);
	if (sh->comp_ring)
		__os_free(sh->comp_ring);
	if (sh->scratch)
		__os_free(sh->scratch);
	if (sh->wake_rd >= 0)
		close(sh->wake_rd);
	if (sh->wake_wr >= 0)
		close(sh->wake_wr);
	pthread_mutex_destroy(&sh->comp_lock);
	pthread_mutex_destroy(&sh->spawn_lock);
	pthread_mutex_destroy(&sh->ext_lock);
	__os_free(sh);
}

/*
 * Copy the caller's spec into *dst, reading no further than its .size (a
 * field past it is 0), and validate the copy.  The runtime keeps the copy,
 * so the caller's struct need not outlive the call; its types table is
 * still borrowed for the run.
 */
static int
spec_in(xtc_tnt_spec_t *dst, const xtc_tnt_spec_t *spec)
{
	int rc;

	if (spec == NULL)
		return XTC_E_INVAL;
	if ((rc = __xtc_sized_in(dst, NULL, sizeof *dst, spec, 0)) != XTC_OK)
		return rc;
	if (dst->n_types <= 0 || dst->n_types > XTC_TNT_MAX_TYPES)
		return XTC_E_INVAL;
	if (dst->shard_count <= 0 || dst->shard_count > XTC_TNT_MAX_SHARDS)
		return XTC_E_INVAL;
	return XTC_OK;
}

int
xtc_tnt_run(const xtc_tnt_spec_t *uspec)
{
	xtc_tnt_runtime_t *rt = NULL;
	xtc_tnt_spec_t spec;
	int i;
	int rc;

	if ((rc = spec_in(&spec, uspec)) != XTC_OK)
		return rc;
	if (run_stopped_early())
		return XTC_OK;

	if (__os_calloc(1, sizeof(*rt), (void **)&rt) != XTC_OK)
		return XTC_E_NOMEM;
	rt->spec = spec;
	rt->shard_count = spec.shard_count;
	xtc_atomic_store_i32(&rt->stop, 0, xtc_mo_relaxed);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = spec.shard_count }, &rt->exec) != XTC_OK) {
		__os_free(rt);
		return XTC_E_INTERNAL;
	}
	xtc_exec_set_service_mode(rt->exec, 1);

	for (i = 0; i < spec.shard_count; i++) {
		if (shard_init(rt, (uint8_t)i, &rt->shards[i]) != 0) {
			xtc_exec_destroy(rt->exec);
			__os_free(rt);
			return XTC_E_NOMEM;
		}
	}

	run_publish(rt);

	/* Place one shard bootstrap task on each loop.  Each bootstrap
	 * runs on its target loop and spawns that loop's long-lived shard
	 * proc, then completes. */
	for (i = 0; i < spec.shard_count; i++) {
		xtc_task_t *t = NULL;
		if (xtc_exec_spawn_on(rt->exec, i, shard_bootstrap,
		    rt->shards[i], &t) != XTC_OK) {
			xtc_tnt_stop();
			break;
		}
	}

	/* Run.  Blocks until xtc_tnt_stop / exec stop. */
	rc = xtc_exec_run(rt->exec);

	run_unpublish();
	xtc_exec_destroy(rt->exec);
	for (i = 0; i < rt->shard_count; i++)
		shard_destroy(rt->shards[i]);
	__os_free(rt);
	xtc_atomic_store_i32(&g_stop_req, 0, xtc_mo_seq_cst);
	return rc;
}

/*
 * DST harness entry (internal, test-only).  Bring up exactly the same
 * shard runtime as xtc_tnt_run, but drive the loops with the seeded
 * deterministic simulator (xtc_sim_exec_run) instead of the production
 * xtc_exec_run.  This exercises tnt's deterministic actor core -- spawn
 * / arena allocation, mailbox delivery (drop-on-full, stale-handle,
 * pool-exhausted), generational slot reuse, cross-shard send, handler
 * transitions, budget fairness, timers (via the sim virtual clock) and
 * crash transitions -- as a pure function of the seed, with replay.
 *
 * The socket courier I/O (raw recv/send) is deliberately NOT simulated:
 * it needs a real kernel and is documented not-coverable-by-design.  A
 * spec used with this harness must not stage real fd I/O.
 *
 * Returns the xtc_sim_exec_run result (XTC_OK on clean quiescence).
 * out_stop_at, if non-NULL, receives 1 when the run stopped via
 * xtc_tnt_stop / exec stop rather than natural quiescence.
 *
 * PUBLIC-TEST: int __xtc_tnt_run_sim __P((const xtc_tnt_spec_t *, uint64_t, long));
 */
int
__xtc_tnt_run_sim(const xtc_tnt_spec_t *uspec, uint64_t seed, long max_steps)
{
	xtc_tnt_runtime_t *rt = NULL;
	xtc_tnt_spec_t spec;
	int i;
	int rc;

	if ((rc = spec_in(&spec, uspec)) != XTC_OK)
		return rc;
	if (run_stopped_early())
		return XTC_OK;

	if (__os_calloc(1, sizeof(*rt), (void **)&rt) != XTC_OK)
		return XTC_E_NOMEM;
	rt->spec = spec;
	rt->shard_count = spec.shard_count;
	xtc_atomic_store_i32(&rt->stop, 0, xtc_mo_relaxed);

	if (xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = spec.shard_count }, &rt->exec) != XTC_OK) {
		__os_free(rt);
		return XTC_E_INTERNAL;
	}
	xtc_exec_set_service_mode(rt->exec, 1);

	for (i = 0; i < spec.shard_count; i++) {
		if (shard_init(rt, (uint8_t)i, &rt->shards[i]) != 0) {
			xtc_exec_destroy(rt->exec);
			__os_free(rt);
			return XTC_E_NOMEM;
		}
	}

	run_publish(rt);

	for (i = 0; i < spec.shard_count; i++) {
		xtc_task_t *t = NULL;
		if (xtc_exec_spawn_on(rt->exec, i, shard_bootstrap,
		    rt->shards[i], &t) != XTC_OK) {
			xtc_atomic_store_i32(&rt->stop, 1, xtc_mo_seq_cst);
			break;
		}
	}

	rc = xtc_sim_exec_run(rt->exec, seed, max_steps);

	run_unpublish();
	xtc_exec_destroy(rt->exec);
	for (i = 0; i < rt->shard_count; i++)
		shard_destroy(rt->shards[i]);
	__os_free(rt);
	xtc_atomic_store_i32(&g_stop_req, 0, xtc_mo_seq_cst);
	return rc;
}

/* NB: a signal handler calls this.  It takes no lock and allocates
 * nothing: atomic stores, and one system call per shard and per loop to
 * wake them (a write(2); a kevent(2) for a loop of the kqueue backend).
 * Under the simulator, where no signal comes, the shard's wake is a
 * message instead.  It leaves errno as it found it. */
void
xtc_tnt_stop(void)
{
	xtc_tnt_runtime_t *rt;
	int saved_errno = errno;
	int i;

	/* Record the request before looking for a runtime: see g_stop_req. */
	if (!XTC_DST_BUG(XTC_DST_BUG_TNT_STOP_UNLATCHED))
		xtc_atomic_store_i32(&g_stop_req, 1, xtc_mo_seq_cst);
	if ((rt = rt_get()) != NULL) {
		xtc_atomic_store_i32(&rt->stop, 1, xtc_mo_seq_cst);
		for (i = 0; i < rt->shard_count; i++) {
			if (rt->shards[i]) {
				xtc_atomic_store_i32(&rt->shards[i]->stop, 1,
				    xtc_mo_seq_cst);
				shard_wake(rt->shards[i]);
			}
		}
		(void)xtc_exec_stop(rt->exec);
		rt_put();
	}
	errno = saved_errno;
}

#else  /* _WIN32: tnt is a POSIX feature (raw socket I/O in the couriers) */

/*
 * NOSYS stubs so the library links on a non-POSIX target.  The
 * stackless-Isolate layer requires POSIX socket I/O; a Windows port
 * would route the courier I/O through the IOCP-backed xtc_net instead.
 */
#include <stddef.h>

int
xtc_tnt_run(const xtc_tnt_spec_t *spec)
{ (void)spec; return XTC_E_NOSYS; }

void
xtc_tnt_stop(void) { }

xtc_tnt_spawn_error_t
xtc_tnt_spawn_on(uint8_t shard, uint8_t type_id, const void *args,
    size_t args_size)
{ (void)shard; (void)type_id; (void)args; (void)args_size;
  return XTC_TNT_SPAWN_INIT_FAILED; }

xtc_tnt_send_result_t
xtc_tnt_send(xtc_tnt_handle_t to, uint16_t tag, const void *payload,
    size_t payload_size)
{ (void)to; (void)tag; (void)payload; (void)payload_size;
  return XTC_TNT_SEND_STALE_HANDLE; }

xtc_tnt_send_result_t
xtc_tnt_send_from(xtc_tnt_handle_t source, xtc_tnt_handle_t to,
    uint16_t tag, const void *payload, size_t payload_size)
{ (void)source; (void)to; (void)tag; (void)payload; (void)payload_size;
  return XTC_TNT_SEND_STALE_HANDLE; }

xtc_tnt_spawn_error_t
xtc_tnt_spawn(uint8_t type_id, const void *args, size_t args_size,
    xtc_tnt_handle_t *out_handle)
{ (void)type_id; (void)args; (void)args_size;
  if (out_handle != NULL) *out_handle = XTC_TNT_HANDLE_NONE;
  return XTC_TNT_SPAWN_INIT_FAILED; }

xtc_tnt_io_result_t
xtc_tnt_submit_recv(int fd) { (void)fd; return XTC_TNT_IO_BAD_FD; }

xtc_tnt_io_result_t
xtc_tnt_io_send(int fd, const void *buffer, size_t len)
{ (void)fd; (void)buffer; (void)len; return XTC_TNT_IO_BAD_FD; }

xtc_tnt_io_result_t
xtc_tnt_io_send_owned(int fd, void *buffer, size_t len)
{ (void)fd; (void)buffer; (void)len; return XTC_TNT_IO_BAD_FD; }

void *
xtc_tnt_recv_take(xtc_tnt_message_t *msg) { (void)msg; return NULL; }

xtc_tnt_io_result_t
xtc_tnt_submit_close(int fd) { (void)fd; return XTC_TNT_IO_BAD_FD; }

void
xtc_tnt_register_timer(uint64_t duration_ns, uint16_t tag)
{ (void)duration_ns; (void)tag; }

xtc_tnt_handle_t
xtc_tnt_self(void) { return XTC_TNT_HANDLE_NONE; }

uint8_t
xtc_tnt_shard_id(void) { return 0; }

void *
xtc_tnt_scratch_arena(size_t size) { (void)size; return NULL; }

#endif /* !_WIN32 */
