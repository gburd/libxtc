/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 */
#include "xtc_int.h"
#include "xtc_batch.h"

#ifdef XTC_ENABLE_SCHED_POLICY
#include "xtc_dst_inject.h" /* DST bug-injection harness (no-op in prod) */
#include "loop_int.h"
#include "preempt_int.h"
#include "xtc_accel.h"
#include "xtc_async.h"
#include "xtc_blocking.h"
#include "xtc_chan.h"
#include "xtc_future.h"
#include "future_int.h"
#include "proc_int.h"
#include "xtc_proc.h"
#include "xtc_sync.h"
#include "xtc_inject.h"
#include "os_time.h"
#include <pthread.h>
#include <stdio.h> /* sysfs numa_node read in the placement helper */
#include <stdlib.h> /* abort */

/* src/ptc/accel.c (internal): fence wait to an absolute deadline with a
 * stop predicate consulted after every wake. */
int __xtc_accel_fence_wait(int, int64_t, int (*)(void *), void *);

enum batch_slot_state {
	B_FREE,
	B_WAITING,
	B_READY,
	B_BLOCKED,
	B_INFLIGHT,
	B_TERMINAL,
	B_DELIVERING
};
/* Slots live on exactly one index-linked list per state class, so every
 * per-boundary operation is O(members touched), not O(capacity):
 *   free     B_FREE
 *   wait     B_WAITING, in arrival order (FCFS admission takes the head)
 *   active   B_READY / B_BLOCKED / B_INFLIGHT, in admission order (the
 *            vector is built by walking it)
 *   term     B_TERMINAL, in the order outcomes were recorded
 * A B_DELIVERING slot is on no list (b->delivering names it). A cancel that
 * lands on a WAITING/READY/BLOCKED slot also links the slot on the pending-
 * cancel list (cnext) consumed at the next boundary. */
#define B_NIL UINT32_MAX
#define B_NSTATES 7
struct batch_slot {
	uint64_t handle, charge;
	void *request;
	enum batch_slot_state state;
	int outcome, cancel, on_clist, hinted;
	int preempted; /* waiting again after xtc_batch_preempt */
	/* xtc_batch_post_preempt landed while the member's op was in flight:
	 * its units are already released, and its collect puts it back to
	 * waiting unless the collect ends it.  An admitted member with this
	 * set holds no reservation. */
	int mt_preempt;
	uint64_t refused; /* charge of a refused post_recharge, to report */
	uint32_t prev, next, cnext;
};
struct batch_list {
	uint32_t head, tail;
};
/* Open-addressing handle map (linear probing, backward-shift delete, load
 * <= 1/2). val < capacity is a slot index; capacity + k is held record k. */
struct batch_hent {
	uint64_t key; /* 0 = empty (handles are nonzero) */
	uint32_t val;
};
/* At most one offloaded op per group (one per iteration). The frozen vector
 * is b->items/b->results[0..n); `idx` records which slot each vector member
 * belongs to. `valid` is the single token: set when submit succeeds, cleared
 * when batch_collect_inflight consumes it -- so double-terminalize is
 * structurally impossible.
 *
 * FUTURE kind: the device future is chained (xtc_future_map) to a heap
 * token. When the application resolves its promise, from any thread, the
 * token records the status and signals the group notify; the driver parks
 * on that notify, so a device completion, an owner cancel, a cancel-close,
 * a cross-loop cancel and a kill all wake the same single wait. The token
 * is refcounted (the map callback holds one ref, the engine the other) and
 * the engine detaches it under its lock at finalize, so a promise resolved
 * after the group is destroyed touches only the token. `wait` is the
 * mapped future (engine-owned, discarded at finalize); if the map could
 * not be allocated, `wait` is the device future itself and the driver
 * polls it in 1 ms slices instead. */
struct batch_tok {
	pthread_mutex_t lock;
	xtc_batch_t *b; /* NULL once the engine detached */
	int refs, done, status;
};
struct batch_inflight {
	xtc_batch_exec_t exec;
	struct batch_tok *tok;
	xtc_future_t *wait;
	uint32_t *idx;
	size_t n;
	int valid;
};

/* Cross-loop admission (S2). One group-wide bounded MPSC ring carries SUBMIT,
 * CANCEL and RESUME control records in FIFO order to the single driver. The
 * records are preallocated and drawn from free-pool channels (claim =
 * try_recv, release = try_send), so the mt calls are allocation-free and the
 * ABA hazard of a bespoke lock-free free-list is avoided by reusing the
 * already-proven channel. SUBMITs and controls use SEPARATE pools of
 * mt_queue_cap records each: a held SUBMIT keeps its record (backpressure), so
 * with one shared pool, held hand-ins could take every record and starve the
 * post_resume/post_cancel that would free a slot (a group of BLOCKED members
 * then wedged). A control record is never held; the driver returns it at the
 * next drain. The ring holds both kinds, so it never fills while a record is
 * claimed. */
enum batch_mt_op { MT_SUBMIT, MT_CANCEL, MT_RESUME, MT_RECHARGE, MT_PREEMPT };
/* Values of the group's mt.awaiting. */
enum { MT_AWAIT_NONE, MT_AWAIT_OP, MT_AWAIT_FENCE };
struct batch_mt_rec {
	enum batch_mt_op op;
	uint64_t handle, charge;
	void *request;
	struct batch_mt_rec *next; /* held FIFO link (driver only) */
	/* The rest of one xtc_batch_post_change vector: only the first record
	 * goes on the ring, and the driver applies the chain in one drain. */
	struct batch_mt_rec *chain;
	int cancel;                /* post_cancel landed while held */
};
struct batch_mt {
	xtc_chan_mpsc_t *ring;      /* producers -> driver, control records */
	xtc_chan_mpmc_t *pool;      /* free SUBMIT records (recs[0..cap)) */
	xtc_chan_mpmc_t *cpool;     /* free control records (recs[cap..2cap)) */
	struct batch_mt_rec *recs;  /* preallocated record storage, 2 * cap */
	uint32_t cap;               /* mt_queue_cap */
	/* SUBMITs drained while every slot was taken. They were accepted
	 * (the producer holds a handle), so they wait here in arrival order
	 * and are admitted as slots free; their records stay out of the pool,
	 * which is the producer-side backpressure. Driver only. */
	struct batch_mt_rec *held, *held_tail;
	uint32_t n_held;
	/* Producer-side stat counters. xtc_batch_post/post_cancel/post_resume
	 * run on ANY thread and bump these concurrently, so they are atomic;
	 * the driver-only astats fields (offloads/offload_*) stay plain. A
	 * relaxed fetch-add is enough: these are monotonic totals, not
	 * ordering barriers, and a wrap at 2^64 on a lifetime counter is a
	 * non-issue. */
	uint64_t n_queued;
	uint64_t n_rejections;
	int gate;          /* 0 open, 1 closed, 2 driver done */
	uint32_t inflight; /* producers between gate and push */
	/* MT_AWAIT_OP while the driver awaits an offload and will drain
	 * before its collect: a charge change pushed then needs no wake (see
	 * batch_change_push).  MT_AWAIT_FENCE when that await is a FENCE
	 * wait, the one park only xtc_proc_wake ends (batch_mt_fence_wake).
	 * Driver writes, producers read. */
	int awaiting;
};

struct xtc_batch {
	xtc_loop_t *loop;
	xtc_batch_opts_t opts;
	xtc_batch_stats_t stats;
	xtc_notify_t *notify;
	xtc_pid_t driver;
	struct batch_slot *slots;
	xtc_batch_item_t *items;
	xtc_batch_result_t *results;
	uint32_t *indices;
	struct batch_list l_free, l_wait, l_active, l_term;
	uint32_t n_state[B_NSTATES];
	uint32_t clist;      /* pending-cancel list head (slot index) */
	uint32_t delivering; /* the B_DELIVERING slot, or B_NIL */
	struct batch_hent *map;
	size_t map_mask;
	uint32_t live;
	uint64_t last_handle;
	/* Group-global monotonic handle source. Owner-loop submit (under the
	 * bracket) and xtc_batch_post (off-thread) draw from the SAME atomic
	 * space so handles are never reused across the two paths. last_handle
	 * above mirrors the owner-loop view and backs the exhaustion test
	 * hook. */
	uint64_t handle_ctr;
	int closed, cancelling, callback, class_index;
	/* Async offload (xtc_batch_create_async). async == 0 => classic sync
	 * step; the fields below are unused and the engine takes the sync
	 * path verbatim. */
	int async;
	int64_t exec_timeout_ns;
	int (*submit)(const xtc_batch_item_t *, size_t, void *,
	              xtc_batch_exec_t *);
	int (*collect)(const xtc_batch_item_t *, xtc_batch_result_t *, size_t,
	               int, void *);
	void (*cancel_hint)(uint64_t, void *);
	/* 2.4: told of a post_recharge growth that did not fit.  n_refused
	 * counts the live members whose slot->refused is set. */
	void (*charge_refused)(uint64_t, void *, uint64_t, uint64_t, void *);
	uint32_t n_refused;
	struct batch_inflight inflight;
	struct batch_mt mt;
	uint32_t mt_cap_req; /* requested mt_queue_cap; 0 => mt disabled */
	xtc_batch_async_stats_t astats;
	/* A group created by a proc on its running loop belongs to that proc
	 * (see struct batch_owner).  owner_gone is set, from any thread, by
	 * the owner's at-exit hook; the driver reads it at each boundary and
	 * inside an await, and cancel-closes the group. */
	struct batch_owner *owner;
	xtc_pid_t owner_pid;
	int owner_gone;
	/* Set while collect runs, with its exec_status: xtc_batch_preempt
	 * may release an in-flight member only inside a collect that saw
	 * XTC_BATCH_EXEC_OK (otherwise the op may still own its buffers). */
	int collecting, collect_status;
	int submitting;     /* inside an async submit: its vector is frozen */
	int64_t idle_since; /* mono ns of the last collect's return, or -1 */
};

/* The creating proc's xtc_proc_at_exit token.  Refcounted (the hook holds
 * one ref, the group the other) because either may go first: the owner
 * may exit while the group lives (the hook then marks owner_gone and
 * wakes the driver), or the group may be destroyed while the owner lives
 * (destroy detaches b under the lock, so a later hook touches only the
 * token).  The hook may run on another thread than the driver (a
 * migratable owner), hence the lock and the atomic owner_gone. */
struct batch_owner {
	pthread_mutex_t lock;
	xtc_batch_t *b; /* NULL once the group is destroyed */
	int refs;
};

static uint32_t
batch_active(const xtc_batch_t *b)
{
	return b->n_state[B_READY] + b->n_state[B_BLOCKED]
	    + b->n_state[B_INFLIGHT];
}

static void batch_close_locked(xtc_batch_t *, enum xtc_batch_close_mode);

/* Driver side, under the bracket: the owner exited, so close the group
 * with XTC_BATCH_CANCEL (once). */
static void
batch_owner_check(xtc_batch_t *b)
{
	if (b->owner != NULL && !b->cancelling &&
	    xtc_atomic_load_i32(&b->owner_gone, xtc_mo_acquire))
		batch_close_locked(b, XTC_BATCH_CANCEL);
}

/* Publish only committed membership. Called under the owner's short bracket. */
static void
batch_hint(xtc_batch_t *b)
{
	if (b->class_index < 0)
		return;
	__xtc_sched_batch_hint(b->loop, b->class_index, b->n_state[B_READY],
	                       batch_active(b));
}

static struct batch_list *
batch_list_of(xtc_batch_t *b, enum batch_slot_state st)
{
	switch (st) {
	case B_FREE:
		return &b->l_free;
	case B_WAITING:
		return &b->l_wait;
	case B_READY:
	case B_BLOCKED:
	case B_INFLIGHT:
		return &b->l_active;
	case B_TERMINAL:
		return &b->l_term;
	default:
		return NULL;
	}
}

static void
batch_list_push(xtc_batch_t *b, struct batch_list *l, uint32_t i)
{
	b->slots[i].next = B_NIL;
	b->slots[i].prev = l->tail;
	if (l->tail != B_NIL)
		b->slots[l->tail].next = i;
	else
		l->head = i;
	l->tail = i;
}

static void
batch_list_unlink(xtc_batch_t *b, struct batch_list *l, uint32_t i)
{
	struct batch_slot *s = &b->slots[i];
	if (s->prev != B_NIL)
		b->slots[s->prev].next = s->next;
	else
		l->head = s->next;
	if (s->next != B_NIL)
		b->slots[s->next].prev = s->prev;
	else
		l->tail = s->prev;
	s->prev = s->next = B_NIL;
}

/* Put a preempted slot back on the waiting list: ahead of every member
 * never admitted, and among the preempted ones in handle (issue) order,
 * so it is the next FCFS candidate.  O(preempted members ahead). */
static void
batch_wait_push_preempted(xtc_batch_t *b, uint32_t i)
{
	struct batch_list *l = &b->l_wait;
	struct batch_slot *s = &b->slots[i];
	uint32_t at = l->head;
	while (at != B_NIL && b->slots[at].preempted &&
	    b->slots[at].handle < s->handle)
		at = b->slots[at].next;
	if (at == B_NIL) {
		batch_list_push(b, l, i);
		return;
	}
	s->next = at;
	s->prev = b->slots[at].prev;
	if (s->prev != B_NIL)
		b->slots[s->prev].next = i;
	else
		l->head = i;
	b->slots[at].prev = i;
}

/* The one state-transition primitive: keeps lists and counters exact. A
 * move within one list class keeps the slot's position (admission order). */
static void
batch_move(xtc_batch_t *b, struct batch_slot *s, enum batch_slot_state to)
{
	uint32_t i = (uint32_t)(s - b->slots);
	struct batch_list *from = batch_list_of(b, s->state);
	struct batch_list *dst = batch_list_of(b, to);
	b->n_state[s->state]--;
	b->n_state[to]++;
	if (from != dst) {
		if (from != NULL)
			batch_list_unlink(b, from, i);
		if (dst != NULL)
			batch_list_push(b, dst, i);
	}
	s->state = to;
}

/* Move an admitted slot back to B_WAITING through
 * batch_wait_push_preempted.  The caller has released its reservation. */
static void
batch_move_preempted(xtc_batch_t *b, struct batch_slot *s)
{
	uint32_t i = (uint32_t)(s - b->slots);
	batch_list_unlink(b, &b->l_active, i);
	b->n_state[s->state]--;
	b->n_state[B_WAITING]++;
	s->state = B_WAITING;
	s->preempted = 1;
	s->hinted = 0;
	batch_wait_push_preempted(b, i);
}

static size_t
batch_map_home(const xtc_batch_t *b, uint64_t key)
{
	uint64_t h = key * 0x9E3779B97F4A7C15ULL;
	h ^= h >> 29;
	return (size_t)h & b->map_mask;
}

static void
batch_map_put(xtc_batch_t *b, uint64_t key, uint32_t val)
{
	size_t i = batch_map_home(b, key);
	while (b->map[i].key != 0 && b->map[i].key != key)
		i = (i + 1) & b->map_mask;
	b->map[i].key = key;
	b->map[i].val = val;
}

/* Returns 1 and *val, or 0 if absent. */
static int
batch_map_get(const xtc_batch_t *b, uint64_t key, uint32_t *val)
{
	size_t i;
	if (key == 0)
		return 0;
	for (i = batch_map_home(b, key); b->map[i].key != 0;
	     i = (i + 1) & b->map_mask)
		if (b->map[i].key == key) {
			*val = b->map[i].val;
			return 1;
		}
	return 0;
}

static void
batch_map_del(xtc_batch_t *b, uint64_t key)
{
	size_t i, j, k;
	for (i = batch_map_home(b, key); b->map[i].key != key;
	     i = (i + 1) & b->map_mask)
		if (b->map[i].key == 0)
			return;
	/* Backward-shift: pull later probes of the same run into the hole. */
	for (j = i;;) {
		j = (j + 1) & b->map_mask;
		if (b->map[j].key == 0)
			break;
		k = batch_map_home(b, b->map[j].key);
		if (((j - k) & b->map_mask) >= ((j - i) & b->map_mask)) {
			b->map[i] = b->map[j];
			i = j;
		}
	}
	b->map[i].key = 0;
}

static void
batch_inc(uint64_t *n)
{
	if (*n != UINT64_MAX)
		++*n;
}

/* Producer-side counter bump. Relaxed fetch-add from any thread; wrap at
 * 2^64 on a lifetime total is accepted (see struct batch_mt). */
static void
batch_inc_atomic(uint64_t *n)
{
	(void)xtc_atomic_fetch_add_u64(n, 1, xtc_mo_relaxed);
}

/*
 * Reserve or release units of the group's reservation.  Only the owner
 * loop writes it, under the bracket, so each is a plain read-modify-
 * write; the store is atomic because xtc_batch_get_free_units reads the
 * count from any thread.
 */
static void
batch_reserve(xtc_batch_t *b, uint64_t units)
{
	xtc_atomic_store_u64(&b->stats.reserved_units,
	    b->stats.reserved_units + units, xtc_mo_relaxed);
}

static void
batch_release(xtc_batch_t *b, uint64_t units)
{
	xtc_atomic_store_u64(&b->stats.reserved_units,
	    b->stats.reserved_units - units, xtc_mo_relaxed);
}

static int
batch_error(int rc)
{
	return rc <= XTC_E_INVAL && rc >= XTC_E_STATE;
}

/* Stamp the next group-global handle (0 reserved). Returns 0 on exhaustion
 * (the counter already at UINT64_MAX), else a fresh never-reused handle.
 * Atomic so owner-loop submit and off-thread xtc_batch_post share one
 * space. */
static uint64_t
batch_next_handle(xtc_batch_t *b)
{
	/* CAS, not fetch-add: the counter must never pass through a wrapped
	 * value another producer could stamp. */
	uint64_t cur = xtc_atomic_load_u64(&b->handle_ctr, xtc_mo_relaxed);
	do {
		if (cur == UINT64_MAX)
			return 0;
	} while (!xtc_atomic_cas_weak_u64(&b->handle_ctr, &cur, cur + 1,
	    xtc_mo_relaxed, xtc_mo_relaxed));
	return cur + 1;
}

/* NULL TLS is allowed only for externally serialized setup, or explicitly
 * quiescent stats/destroy. It is NOT evidence that another thread is idle. */
static int
batch_owner(xtc_batch_t *b, int quiescent)
{
	if (b == NULL)
		return XTC_E_INVAL;
	if (__xtc_current_loop == b->loop)
		return XTC_OK;
	if (__xtc_current_loop != NULL)
		return XTC_E_INVAL;
	if (quiescent ||
	    xtc_atomic_load_i32(&b->loop->sched.phase, xtc_mo_acquire) == 0)
		return XTC_OK;
	return XTC_E_INVAL;
}

/* Caller holds the short unsafe bracket, never across user code or a park. */
static int
batch_mutable(xtc_batch_t *b)
{
	int rc = batch_owner(b, 0);
	if (rc == XTC_OK && b->callback)
		rc = XTC_E_DEADLK;
	return rc;
}

/* O(1) handle -> live slot. */
static struct batch_slot *
batch_find(xtc_batch_t *b, uint64_t handle)
{
	uint32_t v, i;
#if XTC_DST_BUG(XTC_DST_BUG_BATCHSTALE)
	/* Planted bug: ignore handle identity, take the first live slot. */
	(void)v;
	for (i = 0; handle != 0 && i < b->opts.capacity; ++i)
		if (b->slots[i].state != B_FREE)
			return &b->slots[i];
	return NULL;
#else
	(void)i;
	if (batch_map_get(b, handle, &v) && v < b->opts.capacity
	    && b->slots[v].state != B_FREE)
		return &b->slots[v];
	return NULL;
#endif
}

/* Record a cancel. A not-yet-running member is linked for the next boundary
 * to consume. */
static void
batch_mark_cancel(xtc_batch_t *b, struct batch_slot *s)
{
	s->cancel = 1;
	if (!s->on_clist
	    && (s->state == B_WAITING || s->state == B_READY
	        || s->state == B_BLOCKED)) {
		s->on_clist = 1;
		s->cnext = b->clist;
		b->clist = (uint32_t)(s - b->slots);
	}
}

static void
batch_terminal(xtc_batch_t *b, struct batch_slot *s, int outcome)
{
	if ((s->state == B_READY || s->state == B_BLOCKED ||
	        s->state == B_INFLIGHT)
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_PREEMPT_REREL)
	    && !s->mt_preempt
#endif
	) {
#if !XTC_DST_BUG(XTC_DST_BUG_BATCHRES)
		batch_release(b, s->charge);
#endif
	}
	if (s->refused != 0) {
		s->refused = 0; /* ended: complete tells the application */
		b->n_refused--;
	}
	batch_move(b, s, B_TERMINAL);
	s->outcome = outcome;
	batch_hint(b);
}

/* Consume recorded cancels (and a cancel-close) before any member is
 * exposed. O(cancels) normally; O(live) once when cancelling. */
static void
batch_consume_cancels(xtc_batch_t *b)
{
	struct batch_slot *s;
	uint32_t i, nx;
	for (i = b->clist; i != B_NIL; i = nx) {
		s = &b->slots[i];
		nx = s->cnext;
		s->cnext = B_NIL;
		s->on_clist = 0;
		if (s->cancel
		    && (s->state == B_WAITING || s->state == B_READY
		        || s->state == B_BLOCKED))
			batch_terminal(b, s, XTC_E_ABORTED);
	}
	b->clist = B_NIL;
	if (!b->cancelling)
		return;
	for (i = b->l_wait.head; i != B_NIL; i = nx) {
		nx = b->slots[i].next;
		batch_terminal(b, &b->slots[i], XTC_E_ABORTED);
	}
	for (i = b->l_active.head; i != B_NIL; i = nx) {
		nx = b->slots[i].next;
		if (b->slots[i].state != B_INFLIGHT)
			batch_terminal(b, &b->slots[i], XTC_E_ABORTED);
	}
}

static void batch_mt_admit_held(xtc_batch_t *);
static void batch_mt_drain(xtc_batch_t *);
static int batch_recharge_locked(xtc_batch_t *, struct batch_slot *, uint64_t);
static int batch_preempt_locked(xtc_batch_t *, struct batch_slot *);
static int batch_mt_quiesced(xtc_batch_t *);

static void
batch_retire(xtc_batch_t *b, struct batch_slot *s)
{
	if (s->outcome == XTC_OK)
		batch_inc(&b->stats.completed);
	else if (s->outcome == XTC_E_ABORTED)
		batch_inc(&b->stats.cancelled);
	else
		batch_inc(&b->stats.failed);
	batch_map_del(b, s->handle);
	if (b->delivering == (uint32_t)(s - b->slots))
		b->delivering = B_NIL;
	s->handle = 0;
	s->charge = 0;
	s->request = NULL;
	s->outcome = 0;
	s->cancel = 0;
	s->hinted = 0;
	s->preempted = 0;
	s->mt_preempt = 0;
	batch_move(b, s, B_FREE);
	--b->live;
	batch_mt_admit_held(b);
}

static void
batch_deliver(xtc_batch_t *b)
{
	struct batch_slot *s;
	for (;;) {
		(void)xtc_mask_enter();
		__xtc_unsafe_enter();
		if (b->l_term.head == B_NIL) {
			__xtc_unsafe_leave();
			(void)xtc_mask_leave();
			return;
		}
		s = &b->slots[b->l_term.head];
		/* Persistent delivery-started survives an explicit callback
		 * exit. */
		batch_move(b, s, B_DELIVERING);
		b->delivering = (uint32_t)(s - b->slots);
		b->callback = 1;
		__xtc_unsafe_leave();
		b->opts.complete(s->handle, s->request, s->outcome,
		                 b->opts.user);
		__xtc_unsafe_enter();
		batch_retire(b, s);
		b->callback = 0;
		__xtc_unsafe_leave();
		(void)xtc_mask_leave();
	}
}

static void
batch_tok_unref(struct batch_tok *t)
{
	int left;
	(void)__xtc_mtx_lock(&t->lock);
	left = --t->refs;
	(void)__xtc_mtx_unlock(&t->lock);
	if (left == 0) {
		(void)pthread_mutex_destroy(&t->lock);
		__os_free(t);
	}
}

/* xtc_future_map callback: runs once, on the thread that resolved (or
 * dropped) the application's promise. */
static intptr_t
batch_tok_fire(intptr_t value, int status, void *user)
{
	struct batch_tok *t = user;
	(void)__xtc_mtx_lock(&t->lock);
	t->done = 1;
	t->status = status;
	if (t->b != NULL) {
		(void)xtc_notify_signal(t->b->notify);
		(void)xtc_loop_wake(t->b->loop);
	}
	(void)__xtc_mtx_unlock(&t->lock);
	batch_tok_unref(t);
	return value;
}

/* Fire cancel_hint, once per member, for every in-flight member whose
 * cancel (owner cancel, post_cancel, or cancel-close) has landed -- or, with
 * `all`, for every in-flight member (forced teardown). Runs on the driver
 * as soon as it observes the cancel, while the op may still be running.
 * Caller must not hold the unsafe bracket (the hint is user code; mutators
 * return XTC_E_DEADLK during it, as during collect). */
static void
batch_fire_hints(xtc_batch_t *b, int all)
{
	struct batch_slot *s;
	size_t j;
	if (b->cancel_hint == NULL || !b->inflight.valid)
		return;
	for (j = 0; j < b->inflight.n; ++j) {
		__xtc_unsafe_enter();
		s = &b->slots[b->inflight.idx[j]];
		if (s->hinted || !(all || s->cancel || b->cancelling)) {
			__xtc_unsafe_leave();
			continue;
		}
		s->hinted = 1;
		b->callback = 1;
		__xtc_unsafe_leave();
		b->cancel_hint(s->handle, b->opts.user);
		__xtc_unsafe_enter();
		b->callback = 0;
		__xtc_unsafe_leave();
	}
}

/* A member xtc_batch_post_preempt took back while its op ran: the op is
 * known finished and collect did not end it, so it waits again, first in
 * line.  Its units were released when the record was applied.  A cancel
 * that landed while it was in flight was never on the pending list (as in
 * batch_preempt_locked): link it now, or the member runs again. */
static void
batch_mt_requeue(xtc_batch_t *b, struct batch_slot *s)
{
	s->mt_preempt = 0;
	batch_move_preempted(b, s);
	if (s->cancel)
		batch_mark_cancel(b, s);
}

/* THE SINGLE FINALIZER for an offloaded op. collect() runs exactly once; each
 * in-flight member is finalized by exactly one call to this. Reached from (1)
 * the driver after the token wait returns and (2) batch_cleanup on forced
 * teardown (exec_status XTC_BATCH_EXEC_ABORTED), only when inflight.valid.
 * Caller must NOT hold the unsafe bracket (collect is user code and may yield).
 * The single-token inflight.valid flag, cleared here, makes a second
 * terminalize of the same member structurally impossible.
 *
 * Unless the op is known finished (exec_status OK), no member re-enters a
 * vector: after TIMEOUT a member collect leaves CONTINUE/BLOCKED/UNSET fails
 * with XTC_E_AGAIN, after ABORTED every member is cancelled, and after a
 * negative status (the engine could not await the op) every member fails
 * with that code. The device op may still be running in all three cases,
 * so its buffers are never handed to a new submit. */
static void
batch_collect_inflight(xtc_batch_t *b, int exec_status)
{
	struct batch_slot *s;
	xtc_batch_result_t *r;
	size_t n, j;
	int rc, aborted;
	/* Apply what producers pushed before the op's completion fired (a
	 * BLOCKING wait never drains, a FENCE or FUTURE one only on a wake),
	 * so collect sees every change made while the op ran.  Clearing
	 * `awaiting` and a full fence before the drain pair with the
	 * producer's push, fence, load (batch_change_push): a change this
	 * drain misses saw 0 and woke the driver. */
	xtc_atomic_store_i32(&b->mt.awaiting, MT_AWAIT_NONE, xtc_mo_relaxed);
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	__xtc_unsafe_enter();
	batch_mt_drain(b);
	__xtc_unsafe_leave();
	batch_fire_hints(b, exec_status == XTC_BATCH_EXEC_ABORTED);
	__xtc_unsafe_enter();
#if defined(XTC_DIAGNOSTIC)
	if (!b->inflight.valid)
		abort(); /* finalizer reached with no outstanding op */
#endif
	n = b->inflight.n;
	b->callback = 1;
	b->collecting = 1;
	b->collect_status = exec_status;
	__xtc_unsafe_leave();
	rc = b->collect(b->items, b->results, n, exec_status, b->opts.user);
	__xtc_unsafe_enter();
	b->collecting = 0;
	for (j = 0; j < n; ++j) {
		s = &b->slots[b->inflight.idx[j]];
		r = &b->results[j];
		aborted = s->cancel || exec_status == XTC_BATCH_EXEC_ABORTED;
		if (s->state != B_INFLIGHT)
			continue; /* preempted inside collect */
		if (aborted)
			batch_terminal(b, s, XTC_E_ABORTED);
		else if (exec_status < 0)
			batch_terminal(b, s, batch_error(exec_status) ?
			                         exec_status : XTC_E_INTERNAL);
		else if (rc != XTC_OK)
			batch_terminal(b, s,
			               batch_error(rc) ? rc : XTC_E_INTERNAL);
#if XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_PREEMPT_DONE)
		else if (s->mt_preempt)
			batch_mt_requeue(b, s);
#endif
		else if (r->state == XTC_BATCH_DONE)
			batch_terminal(b, s, XTC_OK);
		else if (r->state == XTC_BATCH_ERROR)
			batch_terminal(b, s,
			               batch_error(r->error) ? r->error :
			                                       XTC_E_INTERNAL);
		else if (exec_status == XTC_BATCH_EXEC_TIMEOUT)
			batch_terminal(b, s, XTC_E_AGAIN); /* op may be live */
		else if (s->mt_preempt)
			batch_mt_requeue(b, s); /* CONTINUE, BLOCKED or UNSET */
		else if (r->state == XTC_BATCH_BLOCKED)
			batch_move(b, s, B_BLOCKED);
		else if (r->state == XTC_BATCH_CONTINUE)
			batch_move(b, s, B_READY); /* re-enters next vector */
		else
			batch_terminal(b, s, XTC_E_INTERNAL);
	}
	if (exec_status == XTC_BATCH_EXEC_TIMEOUT)
		batch_inc(&b->astats.offload_timeouts);
	else if (exec_status < 0)
		batch_inc(&b->astats.offload_errors);
	/* Reclaim the engine-owned FUTURE state exactly once: detach the token
	 * (a later promise resolution then touches only the token) and discard
	 * the engine's future handle. */
	if (b->inflight.tok != NULL) {
		(void)__xtc_mtx_lock(&b->inflight.tok->lock);
		b->inflight.tok->b = NULL;
		(void)__xtc_mtx_unlock(&b->inflight.tok->lock);
		batch_tok_unref(b->inflight.tok);
		b->inflight.tok = NULL;
	}
	if (b->inflight.wait != NULL) {
		__xtc_future_discard(b->inflight.wait);
		b->inflight.wait = NULL;
	}
	b->inflight.exec.future = NULL;
	b->inflight.valid = 0;
	b->inflight.n = 0;
	b->callback = 0;
	batch_hint(b);
	__xtc_unsafe_leave();
}

/* Installed before the first callback/yield. Proc-table removal happens AFTER
 * this hook and any other (possibly parking) hooks, so this is not a join. */
static void
batch_cleanup(void *arg)
{
	xtc_batch_t *b = arg;
	struct batch_slot *s;
	uint32_t i;
	/* An outstanding op is finalized FIRST (collect still runs, every member
	 * ABORTED exactly once), before the slot loop; that loop then never sees
	 * a B_INFLIGHT slot. */
	if (b->inflight.valid)
		batch_collect_inflight(b, XTC_BATCH_EXEC_ABORTED);
	__xtc_unsafe_enter();
#if defined(XTC_DIAGNOSTIC)
	/* After the finalizer, no slot may be B_INFLIGHT and no record remains. */
	if (b->inflight.valid)
		abort();
	for (i = 0; i < b->opts.capacity; ++i)
		if (b->slots[i].state == B_INFLIGHT)
			abort();
#endif
	b->closed = 1;
	b->callback = 0;
	if (b->delivering != B_NIL)
		batch_retire(b, &b->slots[b->delivering]);
	/* Each delivery round frees slots that held hand-ins then take, and a
	 * producer that passed the admission gate may still push: repeat until
	 * no accepted request is left anywhere. */
	for (;;) {
		batch_mt_drain(b);
		if (b->live == 0 && b->mt.n_held == 0) {
			if (batch_mt_quiesced(b))
				break;
			__xtc_unsafe_leave();
			xtc_yield();
			__xtc_unsafe_enter();
			continue;
		}
		while ((i = b->l_wait.head) != B_NIL || (i = b->l_active.head)
		    != B_NIL) {
			s = &b->slots[i];
			batch_terminal(b, s,
			               b->cancelling || s->cancel ?
			                   XTC_E_ABORTED :
			                   XTC_E_INTERNAL);
		}
		__xtc_unsafe_leave();
		batch_deliver(b);
		__xtc_unsafe_enter();
	}
	__xtc_unsafe_leave();
}

static size_t
batch_vector(xtc_batch_t *b)
{
	struct batch_slot *s;
	uint32_t i;
	size_t n = 0;
#if defined(XTC_DIAGNOSTIC)
	/* The frozen-vector invariant: batch_vector is the ONE call site that
	 * builds b->items/b->results/b->indices, and it must NEVER run between
	 * a submit and its collect (admission into a frozen in-flight vector).
	 * An outstanding inflight record here means exactly that corruption. */
	if (b->inflight.valid)
		abort();
#endif
	/* A peer can run between delivery and vector construction. Consume its
	 * cancellation under this same bracket before exposing any member. */
	batch_consume_cancels(b);
	/* FCFS admission: the wait list is in arrival order, so only its head
	 * is ever a candidate. O(admitted). */
#if XTC_DST_BUG(XTC_DST_BUG_BATCHCAP)
	while (batch_active(b) < b->opts.capacity) {
#else
	while (batch_active(b) < b->opts.max_active) {
#endif
		if (b->l_wait.head == B_NIL)
			break;
		s = &b->slots[b->l_wait.head];
		if (s->charge > b->opts.resource_capacity
		                    - b->stats.reserved_units)
			break;
		batch_move(b, s, B_READY);
		batch_reserve(b, s->charge);
		s->preempted = 0;
	}
	/* The vector is the READY members in admission order: one walk of the
	 * active list, O(max_active). */
	for (i = b->l_active.head; i != B_NIL; i = s->next) {
		s = &b->slots[i];
		if (s->state != B_READY)
			continue;
		b->indices[n] = i;
		b->items[n].handle = s->handle;
		b->items[n].request = s->request;
		b->results[n].state = XTC_BATCH_UNSET;
		b->results[n].error = 0;
		n++;
	}
	batch_hint(b);
	return n;
}

/* ----- cross-loop admission (S2) --------------------------------------- *
 *
 * xtc_batch_post/post_cancel/post_resume run on ANY loop or plain thread and
 * touch ONLY the lock-free ring + free-pool + atomic handle counter + the
 * atomic admission gate (+ a wake of the owner loop). They NEVER read or write
 * b->slots, the handle map, the held FIFO, or any other driver-owned state.
 * The driver (owner loop) is the only mutator of those, so there is no data
 * race between a producer and the driver.
 *
 * Admission gate (closed groups): gate is 0 while open, 1 once the group is
 * closed (SUBMIT refused), 2 once the driver has finished (every mt call
 * refused). A producer announces itself in `inflight` BEFORE reading the
 * gate and leaves AFTER its push; the driver moves the gate BEFORE reading
 * inflight. With seq_cst on both sides (Dekker), a producer that saw the
 * gate open has either finished its push or is still counted, so the
 * driver's final drain, taken after it sees inflight == 0, finds every
 * record that will ever be pushed. A SUBMIT that passed the gate before
 * close is an accepted request: it completes exactly once (DRAIN finishes
 * it, CANCEL aborts it). */

static int batch_alloc(size_t count, size_t size, void **out);

/* Create the ring, the two free-pools and the record storage, and seed each
 * pool with its records. Charged through the group's loop res. mt stays
 * disabled (ring == NULL) when cap == 0. */
static int
batch_mt_init(xtc_batch_t *b, uint32_t cap)
{
	xtc_res_t *res = xtc_loop_res(b->loop);
	uint32_t i;
	int rc;
	if (cap == 0)
		return XTC_OK;
	if (cap > UINT32_MAX / 2)
		return XTC_E_RANGE;
	if ((rc = batch_alloc(2 * (size_t)cap, sizeof(*b->mt.recs),
	                      (void **)&b->mt.recs))
	        != XTC_OK
	    /* Room for every SUBMIT and every control record at once. */
	    || (rc = xtc_chan_mpsc_create(res, 2 * (size_t)cap, &b->mt.ring))
	           != XTC_OK
	    /* The pools only recirculate the preallocated records, so they
	     * are not charged per slot: a release must never fail for want
	     * of a resource unit (see batch_mt_release). */
	    || (rc = xtc_chan_mpmc_create(NULL, cap, &b->mt.pool)) != XTC_OK
	    || (rc = xtc_chan_mpmc_create(NULL, cap, &b->mt.cpool)) != XTC_OK)
		return rc;
	b->mt.cap = cap;
	xtc_atomic_store_u64(&b->mt.n_queued, 0, xtc_mo_relaxed);
	xtc_atomic_store_u64(&b->mt.n_rejections, 0, xtc_mo_relaxed);
	/* Seed each pool. A pool's capacity is cap, so its cap records always
	 * fit. */
	for (i = 0; i < cap; ++i)
		if ((rc = xtc_chan_mpmc_try_send(b->mt.pool, &b->mt.recs[i]))
		        != XTC_OK
		    || (rc = xtc_chan_mpmc_try_send(b->mt.cpool,
		            &b->mt.recs[cap + i])) != XTC_OK)
			return rc;
	return XTC_OK;
}

static void
batch_mt_fini(xtc_batch_t *b)
{
	if (b->mt.ring != NULL) {
		(void)xtc_chan_mpsc_shutdown(b->mt.ring);
		xtc_chan_mpsc_destroy(b->mt.ring);
		b->mt.ring = NULL;
	}
	if (b->mt.pool != NULL) {
		(void)xtc_chan_mpmc_shutdown(b->mt.pool);
		xtc_chan_mpmc_destroy(b->mt.pool);
		b->mt.pool = NULL;
	}
	if (b->mt.cpool != NULL) {
		(void)xtc_chan_mpmc_shutdown(b->mt.cpool);
		xtc_chan_mpmc_destroy(b->mt.cpool);
		b->mt.cpool = NULL;
	}
	__os_free(b->mt.recs);
	b->mt.recs = NULL;
}

/* Producer side: claim a free SUBMIT (op == MT_SUBMIT) or control record
 * (NULL if that pool is empty). A pool is an mpmc channel so concurrent
 * producer claims each pop a distinct record (its try_recv serializes
 * consumers under a lock); an mpsc pool would hand the same record to two
 * racing claimers. */
static struct batch_mt_rec *
batch_mt_claim(xtc_batch_t *b, enum batch_mt_op op)
{
	void *p = NULL;
	if (xtc_chan_mpmc_try_recv(op == MT_SUBMIT ? b->mt.pool : b->mt.cpool,
	        &p) != XTC_OK)
		return NULL;
	return p;
}

/* Return a record to the free-pool it came from (by its index: SUBMIT
 * records are recs[0..cap)).  Conservation invariant: a record is
 * only ever released after it was claimed from this same pool, so
 * claimed + in-pool == cap always and the pool can never be legitimately
 * full here, and the pool is uncharged so no resource limit applies.  A
 * try_send can therefore only fail transiently (a DST buggify spurious-
 * full, a fresh draw per call); retry until it lands so a record is never
 * lost to circulation, which would slowly starve the pool.  2^20
 * consecutive failures cannot happen while the invariant holds, so that
 * is treated as the invariant violation it is: fail-stop, not a silent
 * drop. */
static void
batch_mt_release(xtc_batch_t *b, struct batch_mt_rec *rec)
{
	xtc_chan_mpmc_t *pool = (size_t)(rec - b->mt.recs) < b->mt.cap ?
	                            b->mt.pool : b->mt.cpool;
	int tries = 0;
	while (xtc_chan_mpmc_try_send(pool, rec) != XTC_OK)
		if (++tries >= 1 << 20)
			abort();
}

/* Producer side: wake a driver parked in a FENCE wait.  That wait parks
 * in xtc_proc_wait_fd, which neither the notify nor the loop wake ends,
 * so it takes xtc_proc_wake.  Any other park of the driver is left alone:
 * xtc_proc_wake ends whatever xtc_recv or xtc_proc_wait_fd the driver's
 * fiber is in, and outside a FENCE wait that is an application callback's
 * own wait, which a stray wake would end early (and on an idle group the
 * wake would cost a pid resolve and the mailbox lock per change).
 *
 * The flag is a store-buffer handshake, as in rcu.c and par.c, with a
 * seq_cst fence on both sides.  The driver stores MT_AWAIT_FENCE, fences,
 * then drains (the fence wait's first stop() call) before it parks; the
 * producer pushes its record, fences, then loads the flag here.  One of
 * the two must see the other's store: either the driver's drain finds
 * the record, or the producer sees MT_AWAIT_FENCE and wakes it.  Two
 * windows remain, both harmless.  A wake that lands after the drain and
 * before xtc_proc_wait_fd arms the waker is lost (xtc_proc_wake fires
 * only an armed waker), so the record waits for the next wake or the
 * drain before collect, as a no-wake change does: a post_cancel's hint can
 * come late, never the cancel itself, and a refused call retries and its
 * retry's wake finds the driver parked.  And a producer that loaded the flag
 * just before the driver cleared it (batch_collect_inflight) can wake a
 * wait a collect callback has started since, a rare spurious wake that
 * xtc_proc_wait_fd and xtc_recv permit.
 *
 * NB: the caller has pushed and issued the seq_cst fence before this
 * call (a refused call, which pushed nothing, relies on its retry). */
static void
batch_mt_fence_wake(xtc_batch_t *b)
{
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_FENCE_NOWAKE)
	if (xtc_atomic_load_i32(&b->mt.awaiting, xtc_mo_relaxed) ==
	    MT_AWAIT_FENCE)
		(void)xtc_proc_wake(b->driver);
#else
	(void)b; /* planted bug: a change never wakes a FENCE await */
#endif
}

/* Producer side: wake the driver wherever it waits.  notify ends a
 * boundary or FUTURE wait and loop_wake gets the owner loop out of its
 * poller; batch_mt_fence_wake ends a FENCE wait.  NB: callers are inside
 * the admission gate, so the driver (and its pid) cannot be gone yet. */
static void
batch_mt_wake(xtc_batch_t *b)
{
	(void)xtc_notify_signal(b->notify);
	(void)xtc_loop_wake(b->loop);
	batch_mt_fence_wake(b);
}

/* Producer side: push a filled record onto the ring, wake the driver. On a
 * full ring the record is returned to the pool and XTC_E_AGAIN is reported.
 * Closed groups are refused before this, by the admission gate. Freedom
 * from use-after-free rests on the caller's owner-outlives-group obligation
 * (no producer in flight when destroy frees the ring), documented in
 * xtc_batch.3; the group heap and ring are not freed until the driver proc
 * is gone. */
static int
batch_mt_push(xtc_batch_t *b, struct batch_mt_rec *rec)
{
	int rc = xtc_chan_mpsc_try_send(b->mt.ring, rec);
	if (rc != XTC_OK) {
		batch_mt_release(b, rec);
		return XTC_E_AGAIN;
	}
	/* notify makes the parked driver fiber runnable; loop_wake nudges the
	 * owner loop's poller out of its I/O wait (the two together are the
	 * lost-wake-free cross-thread nudge). Both are safe from any thread. */
	(void)xtc_notify_signal(b->notify);
	(void)xtc_loop_wake(b->loop);
	return XTC_OK;
}

/* Note a post_recharge growth that did not fit, for charge_refused.  Only
 * the latest refusal of a member is kept; a later record that applies
 * clears it (the member's charge is then what the application last
 * asked for). */
static void
batch_mt_refuse(xtc_batch_t *b, struct batch_slot *s, uint64_t charge)
{
	if (s->refused == 0)
		b->n_refused++;
	s->refused = charge;
}

static void
batch_mt_unrefuse(xtc_batch_t *b, struct batch_slot *s)
{
	if (s->refused != 0) {
		s->refused = 0;
		b->n_refused--;
	}
}

/* Driver side: xtc_batch_post_preempt of a live, admitted member.  One the
 * owner form could take back now is moved now.  One whose op may still
 * be running (in flight, or in the vector a submit was handed) has its
 * units released now, so a post_recharge behind this record in the ring
 * can grow into them, and goes back to waiting after its collect, unless
 * the collect ends it (see batch_collect_inflight). */
static void
batch_mt_preempt(xtc_batch_t *b, struct batch_slot *s)
{
	if (s->mt_preempt)
		return; /* already taken back */
	/* An in-flight member always waits for its collect, also when this
	 * drain runs inside that collect, so DONE still wins. */
	if (s->state != B_INFLIGHT && batch_preempt_locked(b, s) == XTC_OK)
		return;
	if (s->state != B_INFLIGHT && s->state != B_READY)
		return;
	batch_release(b, s->charge);
	s->mt_preempt = 1;
	batch_inc(&b->stats.preemptions);
}

/* Driver side: apply a RECHARGE/PREEMPT record to a member's slot.  A
 * member that has ended, or whose cancel has landed, ignores it: the
 * cancel wins and its complete callback tells the application.  An ended
 * member is still TERMINAL here when an owner call in a complete callback
 * drains the ring before the member's own delivery (test_batch
 * cm_ended_not_delivered). */
static void
batch_mt_member(xtc_batch_t *b, struct batch_slot *s,
    const struct batch_mt_rec *rec)
{
	if (s->state == B_TERMINAL || s->state == B_DELIVERING || s->cancel)
		return;
	if (rec->op == MT_PREEMPT) {
		if (s->state != B_WAITING)
			batch_mt_preempt(b, s);
	} else if (batch_recharge_locked(b, s, rec->charge) == XTC_OK)
		batch_mt_unrefuse(b, s);
	else
		batch_mt_refuse(b, s, rec->charge);
	batch_hint(b);
}

/* Driver side: apply a CANCEL/RESUME to handle H. H is a live slot, a held
 * SUBMIT, or neither -- and "neither" always means stale (H already
 * completed, the client-disconnect race) or never issued, so the control
 * is discarded in O(1); nothing is retained for it.
 *
 * There is no "cancel arrived before its submit" case to remember. The
 * ring (src/ptc/chan.c, xtc_chan_mpsc_try_send) reserves a slot by CAS on
 * head, and the consumer drains strictly in tail order: on a reserved-but-
 * unwritten slot try_recv stops (AGAIN) rather than skipping it, and the
 * next drain resumes at that slot. xtc_batch_post writes
 * *out only after its push succeeded, so any producer that can name H in
 * post_cancel/post_resume reserves its slot after SUBMIT(H)'s: the control is
 * always drained after the submit. (The private __xtc_batch_mt_inject hook
 * can forge the reverse order; such a control is treated as stale.) */
static void
batch_mt_control(xtc_batch_t *b, const struct batch_mt_rec *rec)
{
	struct batch_slot *s;
	uint32_t v;
	enum batch_mt_op op = rec->op;
	if (!batch_map_get(b, rec->handle, &v))
		return;
	if (v >= b->opts.capacity) {
		/* Held: not yet in a slot. A cancel aborts it before it runs,
		 * a recharge sets the charge it will be admitted at, and a
		 * resume or preempt of a never-run request is a no-op. */
		if (op == MT_CANCEL)
			b->mt.recs[v - b->opts.capacity].cancel = 1;
		else if (op == MT_RECHARGE)
			b->mt.recs[v - b->opts.capacity].charge = rec->charge;
		return;
	}
	s = &b->slots[v];
	if (op == MT_RECHARGE || op == MT_PREEMPT) {
		batch_mt_member(b, s, rec);
		return;
	}
	if (op == MT_CANCEL) {
		if (s->state != B_TERMINAL && s->state != B_DELIVERING)
			batch_mark_cancel(b, s);
	} else if (op == MT_RESUME
	    && (s->state == B_BLOCKED || s->state == B_READY)) {
		batch_move(b, s, B_READY);
		batch_hint(b);
	}
}

/* Driver side: place an accepted SUBMIT into the first free slot (caller
 * has checked live < capacity) and release its record. */
static void
batch_mt_place(xtc_batch_t *b, struct batch_mt_rec *rec)
{
	struct batch_slot *s = &b->slots[b->l_free.head];
	s->handle = rec->handle;
	s->request = rec->request;
	s->charge = rec->charge;
	s->cancel = 0;
	batch_move(b, s, B_WAITING);
	batch_map_put(b, s->handle, (uint32_t)(s - b->slots));
	b->live++;
	if (rec->cancel)
		batch_mark_cancel(b, s);
	rec->next = NULL;
	rec->cancel = 0;
	batch_mt_release(b, rec);
}

/* Driver side: move held SUBMITs into free slots, oldest first. Called
 * after every retire, so held work takes a freed slot before any later
 * submission can (n_held > 0 implies live == capacity). */
static void
batch_mt_admit_held(xtc_batch_t *b)
{
	struct batch_mt_rec *rec;
	while (b->mt.held != NULL && b->live < b->opts.capacity) {
		rec = b->mt.held;
		b->mt.held = rec->next;
		if (b->mt.held == NULL)
			b->mt.held_tail = NULL;
		b->mt.n_held--;
		batch_mt_place(b, rec);
	}
}

/* Producer side: return an unpushed chain's records to their pool. */
static void
batch_mt_apply_none(xtc_batch_t *b, struct batch_mt_rec *rec)
{
	struct batch_mt_rec *nx;
	for (; rec != NULL; rec = nx) {
		nx = rec->chain;
		rec->chain = NULL;
		batch_mt_release(b, rec);
	}
}

/* Driver side: apply a control record and the rest of its vector, in
 * order, and return each record to its pool. */
static void
batch_mt_apply_chain(xtc_batch_t *b, struct batch_mt_rec *rec)
{
	struct batch_mt_rec *nx;
	for (; rec != NULL; rec = nx) {
		nx = rec->chain;
		rec->chain = NULL;
		batch_mt_control(b, rec);
		batch_mt_release(b, rec);
	}
}

/* Driver side: drain the whole admission ring at an iteration boundary, before
 * the next vector is built. A SUBMIT takes a free WAITING slot, or, when the
 * group is full, joins the held FIFO: it was accepted when xtc_batch_post
 * returned its handle, so it is never dropped and never counted as a
 * rejection.  CANCEL/RESUME apply to the slot or held record. Caller holds the
 * unsafe bracket. */
static void
batch_mt_drain(xtc_batch_t *b)
{
	struct batch_mt_rec *rec;
	void *p;
	size_t budget;
#if XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_ORDER)
	struct batch_mt_rec *late = NULL;
#endif
	if (b->mt.ring == NULL)
		return;
	/* Only what was on the ring when the drain started: producers that
	 * refill it as fast as it drains must not keep the driver here
	 * forever (eight threads calling post_change starved every step).
	 * Later records stay, in ring order, for the next drain. */
	budget = xtc_chan_mpsc_len(b->mt.ring);
	while (
	    budget-- > 0 && xtc_chan_mpsc_try_recv(b->mt.ring, &p) == XTC_OK) {
		/* A test pushes a record here, refilling the ring as fast
		 * as the drain takes from it (test_batch cm_drain_bound). */
		XTC_INJECTION_POINT("batch.mt.drain.take");
		rec = p;
		rec->next = NULL;
		rec->cancel = 0;
#if XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_ORDER)
		/* Planted bug: a vector that starts with a preempt is applied
		 * after the rest of the drain, its recharges split from it. */
		if (rec->op == MT_PREEMPT && rec->chain != NULL) {
			batch_mt_apply_chain(b, rec->chain);
			rec->chain = NULL;
			rec->next = late;
			late = rec;
			continue;
		}
#endif
		if (rec->op != MT_SUBMIT) {
			batch_mt_apply_chain(b, rec);
		} else if (b->mt.held != NULL || b->live == b->opts.capacity) {
#if XTC_DST_BUG(XTC_DST_BUG_BATCHDROP)
			/* Planted bug: drop the accepted hand-in (v1.55.0). */
			batch_mt_release(b, rec);
			continue;
#endif
			if (b->mt.held_tail != NULL)
				b->mt.held_tail->next = rec;
			else
				b->mt.held = rec;
			b->mt.held_tail = rec;
			b->mt.n_held++;
			batch_map_put(b, rec->handle,
			    b->opts.capacity + (uint32_t)(rec - b->mt.recs));
		} else {
			batch_mt_place(b, rec);
		}
	}
#if XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_ORDER)
	while ((rec = late) != NULL) {
		late = rec->next;
		rec->next = NULL;
		batch_mt_apply_chain(b, rec);
	}
#endif
}

/* The first member on list l with a refusal to report, or NULL. */
static struct batch_slot *
batch_refused_on(xtc_batch_t *b, const struct batch_list *l)
{
	uint32_t i;
	for (i = l->head; i != B_NIL; i = b->slots[i].next)
		if (b->slots[i].refused != 0)
			return &b->slots[i];
	return NULL;
}

/* Driver side, outside the bracket: tell the application of every
 * post_recharge growth that did not fit (charge_refused), once each.  A
 * member stays where it is while the callback runs; the callback may
 * call xtc_batch_recharge and xtc_batch_preempt, which are allowed on the
 * driver. */
static void
batch_report_refused(xtc_batch_t *b)
{
	struct batch_slot *s;
	uint64_t want, have, handle;
	void *request;
	for (;;) {
		(void)xtc_mask_enter();
		__xtc_unsafe_enter();
		/* A refused member is admitted, or waiting again after a
		 * preempt; one that ended dropped its refusal. */
		s = NULL;
		if (b->n_refused != 0 &&
		    (s = batch_refused_on(b, &b->l_active)) == NULL)
			s = batch_refused_on(b, &b->l_wait);
		if (s == NULL) {
			__xtc_unsafe_leave();
			(void)xtc_mask_leave();
			return;
		}
		want = s->refused;
		have = s->charge;
		handle = s->handle;
		request = s->request;
		batch_mt_unrefuse(b, s);
		b->callback = 1;
		__xtc_unsafe_leave();
		b->charge_refused(handle, request, want, have, b->opts.user);
		__xtc_unsafe_enter();
		b->callback = 0;
		__xtc_unsafe_leave();
		(void)xtc_mask_leave();
	}
}

static int
batch_mt_idle(xtc_batch_t *b)
{
	return xtc_atomic_load_u32(&b->mt.inflight, xtc_mo_seq_cst) == 0 &&
	    xtc_chan_mpsc_len(b->mt.ring) == 0;
}

/* Driver side, closed group (gate >= 1, so no SUBMIT can enter any more):
 * may the driver exit? True once no producer is between the gate and its
 * push and the ring is drained; the gate then moves to 2, refusing every
 * later mt call. The idle check runs before AND after the move: if it held
 * before, every accepted SUBMIT had been drained, so a control refused at
 * gate 2 names a request that has already completed. */
static int
batch_mt_quiesced(xtc_batch_t *b)
{
	if (b->mt.ring == NULL)
		return 1;
	if (xtc_atomic_load_i32(&b->mt.gate, xtc_mo_relaxed) < 1)
		xtc_atomic_store_i32(&b->mt.gate, 1, xtc_mo_seq_cst);
	if (!batch_mt_idle(b))
		return 0;
	xtc_atomic_store_i32(&b->mt.gate, 2, xtc_mo_seq_cst);
	return batch_mt_idle(b);
}

/* Producer side: enter the gate (XTC_OK) or report it shut (XTC_E_AGAIN).
 * `limit` is the first gate value that refuses this call; a refusal counts
 * in mt_rejections when `count` is set. Every producer access to the group
 * happens between enter and leave, so once the driver has seen inflight ==
 * 0 at gate 2 no producer touches the group again. */
static int
batch_mt_enter(xtc_batch_t *b, int limit, int count)
{
	/* Refuse a shut gate BEFORE announcing.  A producer that retries
	 * xtc_batch_post on AGAIN after close() used to bump `inflight` on
	 * every refused attempt, so with enough retrying threads the count
	 * never reached zero and the driver could not finish (close/destroy
	 * hung; 1.56 regression from the "AGAIN after close" fix).  A refused
	 * attempt now never touches `inflight`.  The announce-then-recheck
	 * below still closes the race with a concurrent close. */
	if (xtc_atomic_load_i32(&b->mt.gate, xtc_mo_acquire) >= limit) {
		if (count)
			batch_inc_atomic(&b->mt.n_rejections);
		return XTC_E_AGAIN;
	}
	(void)xtc_atomic_fetch_add_u32(&b->mt.inflight, 1, xtc_mo_seq_cst);
	if (xtc_atomic_load_i32(&b->mt.gate, xtc_mo_seq_cst) >= limit) {
		if (count)
			batch_inc_atomic(&b->mt.n_rejections);
		(void)xtc_atomic_fetch_sub_u32(&b->mt.inflight, 1,
		    xtc_mo_release);
		return XTC_E_AGAIN;
	}
	return XTC_OK;
}

/* Leave the gate, counting the call as queued or rejected first. */
static void
batch_mt_leave(xtc_batch_t *b, int queued)
{
	batch_inc_atomic(queued ? &b->mt.n_queued : &b->mt.n_rejections);
	(void)xtc_atomic_fetch_sub_u32(&b->mt.inflight, 1, xtc_mo_release);
}

/* FUTURE kind: chain the device future to a completion token (see struct
 * batch_inflight). On allocation failure the device future itself is kept
 * and polled. Called on the driver fiber. */
static void
batch_future_arm(xtc_batch_t *b)
{
	struct batch_tok *t;
	xtc_future_t *mapped = NULL;
	b->inflight.wait = b->inflight.exec.future;
	b->inflight.exec.future = NULL;
	if (b->inflight.wait == NULL
	    || __os_calloc(1, sizeof(*t), (void **)&t) != XTC_OK)
		return;
	(void)pthread_mutex_init(&t->lock, NULL);
	t->b = b;
	t->refs = 2; /* the map callback + the engine */
	if (xtc_future_map(b->inflight.wait, batch_tok_fire, t, &mapped)
	    != XTC_OK) {
		(void)pthread_mutex_destroy(&t->lock);
		__os_free(t);
		return; /* not consumed: poll the device future */
	}
	b->inflight.wait = mapped;
	b->inflight.tok = t;
}

/* After every wake of an await: apply cross-loop controls that landed
 * meanwhile (a post_cancel on an in-flight member must reach cancel_hint
 * now, not at the boundary), fire hints, and report a cancel-close. */
static int
batch_await_stop(void *arg)
{
	xtc_batch_t *b = arg;
	__xtc_unsafe_enter();
	batch_owner_check(b);
	batch_mt_drain(b);
	__xtc_unsafe_leave();
	batch_fire_hints(b, 0);
	return b->cancelling;
}

static int
batch_exec_error(int rc)
{
	return batch_error(rc) ? rc : XTC_E_INTERNAL;
}

static int64_t
batch_deadline(xtc_batch_t *b)
{
	int64_t now = 0;
	if (b->exec_timeout_ns <= 0)
		return -1;
	(void)__os_clock_mono(&now);
	return b->exec_timeout_ns > INT64_MAX - now ? INT64_MAX :
	                                             now + b->exec_timeout_ns;
}

/* FUTURE await: one notify wait against an absolute deadline (the
 * simulator virtualizes __os_clock_mono), re-evaluated after every wake, so
 * stray wakes never shorten it. Builds with the kill-wake proc layer run it
 * unmasked: a kill wakes the notify wait, which unlinks its waiter and
 * delivers, and batch_cleanup finalizes the op. Otherwise it runs masked
 * and a kill seen at a wake ends it as ABORTED (delivered at the leave). */
static int
batch_await_future(xtc_batch_t *b)
{
	int64_t deadline = batch_deadline(b), now = 0, wait_ns;
	intptr_t val;
	int rc, ready, st;
#ifndef XTC_HAVE_PROC_KILL_WAKE
	(void)xtc_mask_enter();
#endif
	for (;;) {
		if (batch_await_stop(b)) {
			rc = XTC_BATCH_EXEC_ABORTED;
			break;
		}
#ifndef XTC_HAVE_PROC_KILL_WAKE
		if (xtc_cancel_requested()) {
			rc = XTC_BATCH_EXEC_ABORTED;
			break;
		}
#endif
		if (b->inflight.tok != NULL) {
			(void)__xtc_mtx_lock(&b->inflight.tok->lock);
			ready = b->inflight.tok->done;
			st = b->inflight.tok->status;
			(void)__xtc_mtx_unlock(&b->inflight.tok->lock);
		} else if (b->inflight.wait == NULL) {
			ready = 1; /* submit handed over no future */
			st = XTC_E_INVAL;
		} else {
			ready = 0;
			st = XTC_OK;
			(void)xtc_future_ready(b->inflight.wait, &ready);
			if (ready) {
				st = xtc_future_wait(b->inflight.wait, &val, 0);
				b->inflight.wait = NULL; /* consumed */
			}
		}
		if (ready) {
			rc = st == XTC_OK ? XTC_BATCH_EXEC_OK :
			                    batch_exec_error(st);
			break;
		}
		wait_ns = -1;
		if (deadline >= 0) {
			(void)__os_clock_mono(&now);
			if (now >= deadline) {
				rc = XTC_BATCH_EXEC_TIMEOUT;
				break;
			}
			wait_ns = deadline - now;
		}
		if (b->inflight.tok == NULL
		    && (wait_ns < 0 || wait_ns > 1000000))
			wait_ns = 1000000; /* polling fallback */
		(void)xtc_notify_wait(b->notify, wait_ns);
	}
#ifndef XTC_HAVE_PROC_KILL_WAKE
	(void)xtc_mask_leave();
#endif
	return rc;
}

/* Await the offload token. Returns the exec_status to hand collect: OK on
 * completion, TIMEOUT if exec_timeout_ns elapsed first, ABORTED if the
 * group was cancel-closed (or the driver killed) while the op was
 * outstanding, or a NEGATIVE XTC_E_* when the engine could not await the
 * op at all (bad or closed fence fd, no accel support, the blocking pool
 * refused the closure, a dropped or failed device promise, an unknown
 * exec kind). Not reached for SYNC (no park). */
static int
batch_await(xtc_batch_t *b)
{
	int rc, result = 0;
	switch (b->inflight.exec.kind) {
	case XTC_BATCH_EXEC_FENCE:
		/* Interruptible fd park; the app owns fence_fd. close(CANCEL)
		 * and cancels wake it (xtc_proc_wake); a kill unwinds out of
		 * it and batch_cleanup finalizes. */
		rc = __xtc_accel_fence_wait(b->inflight.exec.fence_fd,
		    batch_deadline(b), batch_await_stop, b);
		if (rc == XTC_OK)
			return XTC_BATCH_EXEC_OK;
		if (xtc_err_is_timeout(rc))
			return XTC_BATCH_EXEC_TIMEOUT;
		if (rc == XTC_E_ABORTED)
			return XTC_BATCH_EXEC_ABORTED;
		return batch_exec_error(rc);
	case XTC_BATCH_EXEC_FUTURE:
		return batch_await_future(b);
	case XTC_BATCH_EXEC_BLOCKING:
		/* The pool call runs to completion; no engine timeout applies
		 * to a blocking closure (it holds a pool thread for its whole
		 * run). A closure the pool refused never ran. */
		rc = xtc_blocking_run(b->inflight.exec.run,
		                      b->inflight.exec.arg, &result);
		return rc == XTC_OK ? XTC_BATCH_EXEC_OK : batch_exec_error(rc);
	default:
		return XTC_E_INVAL; /* unknown exec kind */
	}
}

/* Add now - *since to *total (saturating) and clear *since; no-op when
 * *since is -1 (nothing was being timed). */
static void
batch_time(uint64_t *total, int64_t *since)
{
	int64_t now = 0;
	uint64_t d;
	if (*since < 0)
		return;
	(void)__os_clock_mono(&now);
	d = now > *since ? (uint64_t)(now - *since) : 0;
	*total = UINT64_MAX - *total < d ? UINT64_MAX : *total + d;
	*since = -1;
}

static void
batch_driver(void *arg)
{
	xtc_batch_t *b = arg;
	struct batch_slot *s;
	xtc_batch_result_t *r;
	size_t n, j;
	int rc, finished, pending, exec_status;
	int64_t busy_since;
	xtc_batch_exec_t exec;
	if (xtc_proc_at_exit(batch_cleanup, b) != XTC_OK) {
		batch_cleanup(b);
		return;
	}
	for (;;) {
		__xtc_unsafe_enter();
		batch_owner_check(b);
		/* Drain cross-loop hand-ins FIRST: create WAITING slots for
		 * SUBMITs and apply CANCEL/RESUME control records, so a cancel
		 * is consumed below before batch_vector exposes any member. */
		batch_mt_drain(b);
		batch_consume_cancels(b);
		__xtc_unsafe_leave();
		batch_deliver(b);
		batch_report_refused(b);
		(void)xtc_mask_enter();
		__xtc_unsafe_enter();
		batch_mt_drain(b);
		n = batch_vector(b);
		/* A closed group finishes only once no producer can still hand
		 * in a request it was promised (see the admission gate). */
		finished = b->closed && b->live == 0 && b->mt.n_held == 0
		    && batch_mt_quiesced(b);
		pending = b->l_term.head != B_NIL || b->n_refused != 0 ||
		    (b->mt.ring != NULL && xtc_chan_mpsc_len(b->mt.ring) != 0);
		if (n != 0) {
			b->callback = 1;
			batch_inc(&b->stats.iterations);
			if (n > b->stats.max_vector)
				b->stats.max_vector = n;
			if (UINT64_MAX - b->stats.total_members < n)
				b->stats.total_members = UINT64_MAX;
			else
				b->stats.total_members += n;
		}
		__xtc_unsafe_leave();
		if (n == 0) {
			b->idle_since =
			    -1; /* nothing ready: not idle with work */
			/* A non-empty ring that did not drain holds a record
			 * reserved but not yet written (try_recv stops there
			 * with AGAIN): yield so its producer can finish rather
			 * than spin the loop. */
			if (!finished && b->l_term.head == B_NIL
			    && (pending
			        || (b->closed && b->live == 0
			            && b->mt.n_held == 0)))
				xtc_yield(); /* a producer is mid-push: brief */
			else if (!finished && !pending)
				(void)xtc_notify_wait(b->notify, -1);
			/* Wait has unlinked its stack waiter before kill may
			 * unwind. */
			(void)xtc_mask_leave();
			if (finished)
				return;
			continue;
		}
		if (b->async) {
			/* Split step. submit runs here (callback held), then the
			 * driver parks on the token OUTSIDE the mask so the loop
			 * serves others; batch_collect_inflight is the single
			 * finalizer for every member of this frozen vector. */
			exec = (xtc_batch_exec_t){ 0 };
			batch_time(&b->astats.idle_with_work_ns,
			    &b->idle_since);
			b->submitting = 1;
			rc = b->submit(b->items, n, b->opts.user, &exec);
			__xtc_unsafe_enter();
			b->submitting = 0;
			if (rc != XTC_OK) {
				batch_inc(&b->astats.offload_errors);
				for (j = 0; j < n; ++j)
					if (b->slots[b->indices[j]].state ==
					    B_READY)
						batch_terminal(b,
						    &b->slots[b->indices[j]],
						    batch_error(rc) ?
						        rc :
						        XTC_E_INTERNAL);
				b->callback = 0;
				batch_hint(b);
				__xtc_unsafe_leave();
				(void)xtc_mask_leave();
				batch_deliver(b);
				xtc_yield();
				continue;
			}
			for (j = 0; j < n; ++j)
				batch_move(b, &b->slots[b->indices[j]],
				    B_INFLIGHT);
			b->inflight.exec = exec;
			b->inflight.idx = b->indices; /* frozen vector order */
			b->inflight.n = n;
			b->inflight.valid = 1;
			batch_inc(&b->astats.offloads);
			b->callback = 0;
			__xtc_unsafe_leave();
			(void)xtc_mask_leave();
			b->inflight.tok = NULL;
			b->inflight.wait = NULL;
			if (exec.kind == XTC_BATCH_EXEC_FUTURE)
				batch_future_arm(b);
			busy_since = -1;
			if (exec.kind != XTC_BATCH_EXEC_SYNC)
				(void)__os_clock_mono(&busy_since);
			if (b->mt.ring != NULL &&
			    exec.kind == XTC_BATCH_EXEC_FENCE) {
				/* The driver's half of the handshake in
				 * batch_mt_fence_wake: the fence wait's
				 * first stop() drains after this fence. */
				xtc_atomic_store_i32(&b->mt.awaiting,
				    MT_AWAIT_FENCE, xtc_mo_relaxed);
				xtc_atomic_thread_fence(xtc_mo_seq_cst);
			} else if (b->mt.ring != NULL)
				xtc_atomic_store_i32(&b->mt.awaiting,
				    MT_AWAIT_OP, xtc_mo_relaxed);
			exec_status = exec.kind == XTC_BATCH_EXEC_SYNC ?
			                  XTC_BATCH_EXEC_OK :
			                  batch_await(b);
			batch_time(&b->astats.busy_ns, &busy_since);
			batch_collect_inflight(b, exec_status);
			(void)__os_clock_mono(&b->idle_since);
			batch_deliver(b);
			xtc_yield();
			continue;
		}
		rc = b->opts.step(b->items, b->results, n, b->opts.user);
		__xtc_unsafe_enter();
		for (j = 0; j < n; ++j) {
			s = &b->slots[b->indices[j]];
			r = &b->results[j];
			if (s->state != B_READY)
				continue; /* preempted inside step */
			if (rc != XTC_OK)
				batch_terminal(b, s,
				               batch_error(rc) ?
				                   rc :
				                   XTC_E_INTERNAL);
			else if (r->state == XTC_BATCH_DONE)
#if XTC_DST_BUG(XTC_DST_BUG_BATCHDONE)
				batch_move(b, s, B_READY);
#else
				batch_terminal(b, s, XTC_OK);
#endif
			else if (r->state == XTC_BATCH_BLOCKED)
				batch_move(b, s, B_BLOCKED);
			else if (r->state == XTC_BATCH_ERROR)
				batch_terminal(b, s,
				               batch_error(r->error) ?
				                   r->error :
				                   XTC_E_INTERNAL);
			else if (r->state != XTC_BATCH_CONTINUE)
				batch_terminal(b, s, XTC_E_INTERNAL);
		}
		b->callback = 0;
		batch_hint(b);
		__xtc_unsafe_leave();
		(void)xtc_mask_leave();
		batch_deliver(b);
		xtc_yield();
	}
}

/* Close the group (xtc_batch_shutdown, or the owner's exit).  Caller
 * holds the bracket and has validated mode. */
static void
batch_close_locked(xtc_batch_t *b, enum xtc_batch_close_mode mode)
{
	b->closed = 1;
	b->cancelling |= mode == XTC_BATCH_CANCEL;
	if (b->mt.ring != NULL &&
	    xtc_atomic_load_i32(&b->mt.gate, xtc_mo_relaxed) == 0)
		xtc_atomic_store_i32(&b->mt.gate, 1, xtc_mo_seq_cst);
	/* The notify wakes an idle driver and a FUTURE await; the proc wake
	 * ends a FENCE await, which then sees b->cancelling and reports
	 * ABORTED. */
	(void)xtc_notify_signal(b->notify);
	if (mode == XTC_BATCH_CANCEL && b->inflight.valid)
		(void)xtc_proc_wake(b->driver);
}

static void
batch_owner_unref(struct batch_owner *t)
{
	int left;
	(void)__xtc_mtx_lock(&t->lock);
	left = --t->refs;
	(void)__xtc_mtx_unlock(&t->lock);
	if (left == 0) {
		(void)pthread_mutex_destroy(&t->lock);
		__os_free(t);
	}
}

/* The owner's xtc_proc_at_exit hook: whatever ended the owner (a return,
 * xtc_exit_self, a kill, a contained fault), its group is cancel-closed.
 * Runs on the owner's thread; the driver applies it at its next boundary
 * or wake (batch_owner_check). */
static void
batch_owner_exited(void *arg)
{
	struct batch_owner *t = arg;
	xtc_batch_t *b;
	(void)__xtc_mtx_lock(&t->lock);
	b = t->b;
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_OWNER_KEEP)
	if (b != NULL) {
		xtc_atomic_store_i32(&b->owner_gone, 1, xtc_mo_release);
		(void)xtc_notify_signal(b->notify);
		(void)xtc_proc_wake(b->driver);
		(void)xtc_loop_wake(b->loop);
	}
#else
	(void)b; /* planted bug: the owner's death leaves the group open */
#endif
	(void)__xtc_mtx_unlock(&t->lock);
	batch_owner_unref(t);
}

/* Destroy side: detach the group from its owner token, so a later hook
 * touches only the token, and drop the owner's hook slot when the owner
 * itself destroys its group. */
static void
batch_owner_detach(xtc_batch_t *b)
{
	struct batch_owner *t = b->owner;
	if (t == NULL)
		return;
	b->owner = NULL;
	(void)__xtc_mtx_lock(&t->lock);
	t->b = NULL;
	(void)__xtc_mtx_unlock(&t->lock);
	if (xtc_pid_eq(xtc_self(), b->owner_pid) &&
	    __xtc_proc_at_exit_cancel(batch_owner_exited, t) == XTC_OK)
		batch_owner_unref(t); /* the hook's reference */
	batch_owner_unref(t);
}

/* recharge / preempt: the owner loop outside callbacks, or the driver's
 * own fiber inside one (step, submit, collect, complete, cancel_hint).
 * A peer proc that runs while a callback is suspended gets
 * XTC_E_DEADLK, as for every other mutator.  Caller holds the bracket. */
static int
batch_member_mutable(xtc_batch_t *b)
{
	int rc = batch_owner(b, 0);
	if (rc == XTC_OK && b->callback && !xtc_pid_eq(xtc_self(), b->driver))
		rc = XTC_E_DEADLK;
	return rc;
}

/* Wake the driver after a change that may let a waiting member in, unless
 * the caller is the driver itself (it reaches the boundary anyway). */
static void
batch_member_changed(xtc_batch_t *b)
{
	batch_hint(b);
	if (!b->callback)
		(void)xtc_notify_signal(b->notify);
}

static int
batch_recharge_locked(xtc_batch_t *b, struct batch_slot *s, uint64_t charge)
{
	uint64_t delta;
	if (s->state == B_TERMINAL || s->state == B_DELIVERING)
		return XTC_E_INVAL;
	if (s->state == B_WAITING || s->mt_preempt) {
		s->charge = charge; /* nothing reserved */
		return XTC_OK;
	}
	if (charge > s->charge) {
		delta = charge - s->charge;
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_RECHARGE_OVER)
		if (delta > b->opts.resource_capacity - b->stats.reserved_units)
			return XTC_E_AGAIN;
#endif
		batch_reserve(b, delta);
	} else
		batch_release(b, s->charge - charge);
	s->charge = charge;
	return XTC_OK;
}

static int
batch_preempt_locked(xtc_batch_t *b, struct batch_slot *s)
{
	if (s->mt_preempt) {
		/* A post_preempt already released its units and counted it;
		 * the member goes back once its op is known finished. */
		if (s->state == B_INFLIGHT && b->collecting &&
		    b->collect_status == XTC_BATCH_EXEC_OK)
			batch_mt_requeue(b, s);
		return XTC_OK;
	}
	switch (s->state) {
	case B_READY:
		/* A READY member is in the vector an async submit is handed;
		 * the op it launches may use the member's buffers. */
		if (b->submitting)
			return XTC_E_AGAIN;
		break;
	case B_BLOCKED:
		break;
	case B_INFLIGHT:
		/* Only once the op is known finished: inside its collect
		 * with XTC_BATCH_EXEC_OK. */
		if (!b->collecting || b->collect_status != XTC_BATCH_EXEC_OK)
			return XTC_E_AGAIN;
		break;
	default:
		return XTC_E_INVAL; /* waiting (holds nothing) or terminal */
	}
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_PREEMPT_KEEP)
	batch_release(b, s->charge);
#endif
	batch_move_preempted(b, s);
	batch_inc(&b->stats.preemptions);
	/* A cancel that already landed still ends it at the boundary: an
	 * in-flight member's cancel was never on the pending list. */
	if (s->cancel)
		batch_mark_cancel(b, s);
	return XTC_OK;
}

static void
batch_free(xtc_batch_t *b)
{
	batch_mt_fini(b);
	xtc_notify_destroy(b->notify);
	__os_free(b->map);
	__os_free(b->indices);
	__os_free(b->results);
	__os_free(b->items);
	__os_free(b->slots);
	__os_free(b);
}

static int
batch_alloc(size_t count, size_t size, void **out)
{
	if (count > SIZE_MAX / size)
		return XTC_E_RANGE;
	return __os_calloc(count, size, out);
}

/* Handle map sized for every live slot plus every held record at load
 * <= 1/2: the next power of two >= 2 * (capacity + mt_queue_cap). */
static int
batch_map_init(xtc_batch_t *b)
{
	size_t want = 2 * ((size_t)b->opts.capacity + b->mt_cap_req), n = 4;
	while (n < want) {
		if (n > SIZE_MAX / 2)
			return XTC_E_RANGE;
		n <<= 1;
	}
	b->map_mask = n - 1;
	return batch_alloc(n, sizeof(*b->map), (void **)&b->map);
}

/* Shared tail of create / create_async: allocate per-group storage, attach the
 * class, and spawn the pinned driver. b->opts and the async fields must be set
 * by the caller. On any failure b is freed and *out is untouched. */
/* Register the calling proc as the group's owner (see struct
 * batch_owner).  On failure nothing is registered. */
static int
batch_owner_attach(xtc_batch_t *b)
{
	struct batch_owner *t;
	int rc;
	if ((rc = __os_calloc(1, sizeof(*t), (void **)&t)) != XTC_OK)
		return rc;
	(void)pthread_mutex_init(&t->lock, NULL);
	t->b = b;
	t->refs = 2; /* the hook + the group */
	if ((rc = xtc_proc_at_exit(batch_owner_exited, t)) != XTC_OK) {
		(void)pthread_mutex_destroy(&t->lock);
		__os_free(t);
		return rc;
	}
	b->owner = t;
	b->owner_pid = xtc_self();
	return XTC_OK;
}

/* Create is allowed before the loop's first run (externally serialized
 * setup) and, once it runs, only from code running on it: lane attach,
 * storage and the driver spawn then happen on the loop's own thread
 * between two of its scheduler steps, which is where the scheduler reads
 * the lane arrays.  Returns XTC_E_AGAIN for a loop that has run but is
 * not the caller's (a stopped loop driven from outside, or another
 * thread), and sets *running for the on-loop case. */
static int
batch_create_allowed(xtc_loop_t *loop, int *running)
{
	*running = 0;
	if (__xtc_current_loop != NULL && __xtc_current_loop != loop)
		return XTC_E_INVAL;
	if (xtc_atomic_load_i32(&loop->sched.phase, xtc_mo_acquire) == 0)
		return XTC_OK;
	if (__xtc_current_loop != loop)
		return XTC_E_AGAIN;
	*running = 1;
	return XTC_OK;
}

static int
batch_finish_create(xtc_batch_t *b, xtc_loop_t *loop, int lane, int running,
    xtc_batch_t **out)
{
	xtc_proc_opts_t po = XTC_PROC_OPTS_INIT;
	uint32_t i;
	int rc;
	if ((rc = batch_alloc(b->opts.capacity, sizeof(*b->slots),
	                      (void **)&b->slots))
	        != XTC_OK
	    || (rc = batch_alloc(b->opts.max_active, sizeof(*b->items),
	                         (void **)&b->items))
	           != XTC_OK
	    || (rc = batch_alloc(b->opts.max_active, sizeof(*b->results),
	                         (void **)&b->results))
	           != XTC_OK
	    || (rc = batch_alloc(b->opts.max_active, sizeof(*b->indices),
	                         (void **)&b->indices))
	           != XTC_OK
	    || (rc = batch_map_init(b)) != XTC_OK
	    || (rc = xtc_notify_create(NULL, &b->notify)) != XTC_OK
	    || (rc = batch_mt_init(b, b->mt_cap_req)) != XTC_OK) {
		batch_free(b);
		return rc;
	}
	b->l_wait.head = b->l_wait.tail = B_NIL;
	b->l_active.head = b->l_active.tail = B_NIL;
	b->l_term.head = b->l_term.tail = B_NIL;
	b->l_free.head = b->l_free.tail = B_NIL;
	b->clist = B_NIL;
	b->delivering = B_NIL;
	b->idle_since = -1;
	for (i = 0; i < b->opts.capacity; ++i) {
		b->slots[i].cnext = B_NIL;
		batch_list_push(b, &b->l_free, i);
	}
	b->n_state[B_FREE] = b->opts.capacity;
	if (lane >= 0 && (rc = __xtc_sched_batch_attach(loop, lane)) != XTC_OK) {
		batch_free(b);
		return rc;
	}
	/* Created by a proc on its running loop: the group is that proc's,
	 * and its exit cancel-closes the group.  The hook is registered
	 * before the driver exists, so a failure here publishes nothing. */
	if (running && !xtc_pid_is_none(xtc_self()) &&
	    (rc = batch_owner_attach(b)) != XTC_OK) {
		if (lane >= 0)
			__xtc_sched_batch_detach(loop, lane);
		batch_free(b);
		return rc;
	}
	po.name = "batch";
	po.sched_class = b->opts.sched_class;
	/* Last fallible operation: only now publish the borrowed group
	 * argument. */
	rc = xtc_proc_spawn(loop, batch_driver, b, &po, &b->driver);
	if (rc != XTC_OK) {
		batch_owner_detach(b);
		if (lane >= 0)
			__xtc_sched_batch_detach(loop, lane);
		batch_free(b);
		return rc;
	}
	*out = b;
	return XTC_OK;
}

/* Resolve an optional sched_class to its lane on `loop`. Returns XTC_OK with
 * *lane set (-1 for the default class) or XTC_E_INVAL for a foreign class. */
static int
batch_class_lane(xtc_loop_t *loop, xtc_exec_class_t cls, int *lane)
{
	int i, found = cls == NULL;
	*lane = -1;
	for (i = 0; i < loop->n_classes; ++i)
		if (loop->classes[i].in_use && cls == &loop->classes[i]) {
			found = 1;
			*lane = i;
		}
	return found ? XTC_OK : XTC_E_INVAL;
}

/* Test-only (not PUBLIC): position the handle counter so a test reaches
 * UINT64_MAX exhaustion without 2^64 submissions. Pre-run setup only. */
void
__xtc_batch_set_last_handle(xtc_batch_t *b, uint64_t last)
{
	b->last_handle = last;
	xtc_atomic_store_u64(&b->handle_ctr, last, xtc_mo_relaxed);
}

/* Test-only (not PUBLIC): push a raw control/submit record onto the mt ring
 * with a CALLER-CHOSEN handle (bypassing the atomic stamp and the admission
 * gate), so a test can place exact records in the ring -- e.g. SUBMIT(H)
 * then CANCEL(H) in one boundary. A forged CANCEL ahead of its SUBMIT is
 * treated as stale (see batch_mt_control). Returns XTC_OK, XTC_E_AGAIN (ring/pool full), or XTC_E_NOSYS (mt disabled).
 * Setup-time only; the record is drained by the driver at the next boundary. */
int
__xtc_batch_mt_inject(xtc_batch_t *b, int op_cancel_resume_submit,
    uint64_t handle, void *request, uint64_t charge)
{
	struct batch_mt_rec *rec;
	if (b == NULL || b->mt.ring == NULL)
		return XTC_E_NOSYS;
	rec = batch_mt_claim(b, (enum batch_mt_op)op_cancel_resume_submit);
	if (rec == NULL)
		return XTC_E_AGAIN;
	rec->op = (enum batch_mt_op)op_cancel_resume_submit;
	rec->handle = handle;
	rec->request = request;
	rec->charge = charge;
	rec->chain = NULL;
	return batch_mt_push(b, rec);
}

/* ----- placement helpers (S3) ------------------------------------------ *
 *
 * ADVISORY GLUE, not a scheduler. No automatic migration of a live group.
 * loop_for_device is a static-topology query (sysfs); the router is N
 * independent caller-owned groups + a modulo. Neither touches a group's
 * slots or a sim-nondeterministic source. */

/* A host the placement test describes (__xtc_batch_place_host): its
 * NUMA node count and every device's node, or 0 nodes for the real one. */
static int g_place_nodes, g_place_dev_node;

/* Test-only (not PUBLIC): make xtc_batch_loop_for_device see a host of
 * `nodes` NUMA nodes whose every device is on `dev_node`, so a test on a
 * one-node host reaches the matching code; 0 nodes restores the real
 * host.  Pre-run setup only. */
void __xtc_batch_place_host(int nodes, int dev_node);

void
__xtc_batch_place_host(int nodes, int dev_node)
{
	g_place_nodes = nodes;
	g_place_dev_node = dev_node;
}

/* Read a drm/accel device's NUMA node from sysfs. `name` is e.g.
 * "renderD128" (class "drm") or "accel0" (class "accel"); the node lives
 * at /sys/class/<cls>/<name>/device/numa_node. Returns the node (>= 0),
 * or -1 if the file is absent/unreadable or reports -1 (single-node). A
 * static host-topology read -- never on a sim hot path. */
static int
batch_device_node(const char *name)
{
#if defined(__linux__)
	const char *cls;
	char path[128];
	char buf[32];
	FILE *f;
	long node;
	char *end;
#endif
	if (g_place_nodes > 0)
		return g_place_dev_node;
#if defined(__linux__)
	if (name == NULL || name[0] == '\0')
		return -1;
	if (strncmp(name, "renderD", 7) == 0)
		cls = "drm";
	else if (strncmp(name, "accel", 5) == 0)
		cls = "accel";
	else
		return -1;
	if ((size_t)snprintf(path, sizeof path,
	    "/sys/class/%s/%s/device/numa_node", cls, name) >= sizeof path)
		return -1;
	f = fopen(path, "r"); /* XTC_BLOCKING_OK: one-shot static topology probe */
	if (f == NULL)
		return -1;
	if (fgets(buf, (int)sizeof buf, f) == NULL) { /* XTC_BLOCKING_OK: one-shot */
		(void)fclose(f);
		return -1;
	}
	(void)fclose(f);
	node = strtol(buf, &end, 10);
	if (end == buf || node < 0)
		return -1;
	return (int)node;
#else
	(void)name;
	return -1;
#endif
}

/* An N-group + modulo router. Borrows the groups array BY COPY; never
 * owns the groups. */
struct xtc_batch_router {
	xtc_batch_t **groups;
	int n;
};
#endif

/* PUBLIC: int xtc_batch_create __P((xtc_loop_t *, const xtc_batch_opts_t *, xtc_batch_t **)); */
int
xtc_batch_create(xtc_loop_t *loop, const xtc_batch_opts_t *o, xtc_batch_t **out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	xtc_batch_t *b;
	int rc, lane = -1, running;
	if (loop == NULL || o == NULL || out == NULL || o->size != sizeof(*o))
		return XTC_E_INVAL;
	if (o->version != XTC_BATCH_VERSION)
		return XTC_E_VERSION;
	if (o->capacity == 0 || o->max_active == 0
	    || o->max_active > o->capacity || o->resource_capacity == 0
	    || o->step == NULL || o->complete == NULL)
		return XTC_E_INVAL;
	if ((rc = batch_create_allowed(loop, &running)) != XTC_OK)
		return rc;
	if ((rc = batch_class_lane(loop, o->sched_class, &lane)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof(*b), (void **)&b)) != XTC_OK)
		return rc;
	b->loop = loop;
	b->opts = *o;
	b->class_index = lane;
	return batch_finish_create(b, loop, lane, running, out);
#else
	(void)loop;
	(void)o;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_create_async __P((xtc_loop_t *, const xtc_batch_async_opts_t *, xtc_batch_t **)); */
int
xtc_batch_create_async(xtc_loop_t *loop, const xtc_batch_async_opts_t *o,
    xtc_batch_t **out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	xtc_batch_t *b;
	int rc, lane = -1, running, full;
	/* 2.4 appended charge_refused; a 2.3 struct ends before it. */
	if (loop == NULL || o == NULL || out == NULL ||
	    (o->size != sizeof(*o) &&
	        o->size != offsetof(xtc_batch_async_opts_t, charge_refused)))
		return XTC_E_INVAL;
	full = o->size == sizeof(*o);
	if (o->version != XTC_BATCH_VERSION)
		return XTC_E_VERSION;
	if (o->capacity == 0 || o->max_active == 0
	    || o->max_active > o->capacity || o->resource_capacity == 0
	    || o->exec_timeout_ns < 0 || o->submit == NULL || o->collect == NULL
	    || o->complete == NULL)
		return XTC_E_INVAL;
	if ((rc = batch_create_allowed(loop, &running)) != XTC_OK)
		return rc;
	if ((rc = batch_class_lane(loop, o->sched_class, &lane)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof(*b), (void **)&b)) != XTC_OK)
		return rc;
	b->loop = loop;
	/* Map the overlapping fields into the classic opts so every shared
	 * path (hint, stats, close, destroy, admission) reads them unchanged;
	 * the async-only fields live beside them. step stays NULL -- the async
	 * driver takes the submit/collect path on b->async. */
	b->opts.size = sizeof(b->opts);
	b->opts.version = XTC_BATCH_VERSION;
	b->opts.capacity = o->capacity;
	b->opts.max_active = o->max_active;
	b->opts.resource_capacity = o->resource_capacity;
	b->opts.sched_class = o->sched_class;
	b->opts.complete = o->complete;
	b->opts.user = o->user;
	b->async = 1;
	b->exec_timeout_ns = o->exec_timeout_ns;
	b->mt_cap_req = o->mt_queue_cap;
	b->submit = o->submit;
	b->collect = o->collect;
	b->cancel_hint = o->cancel_hint;
	b->charge_refused = full ? o->charge_refused : NULL;
	b->class_index = lane;
	return batch_finish_create(b, loop, lane, running, out);
#else
	(void)loop;
	(void)o;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_submit __P((xtc_batch_t *, void *, uint64_t, uint64_t *)); */
int
xtc_batch_submit(xtc_batch_t *b, void *request, uint64_t charge, uint64_t *out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_slot *s;
	int rc;
	__xtc_unsafe_enter();
	rc = batch_mutable(b);
	if (rc == XTC_OK) {
		if (out == NULL || charge == 0)
			rc = XTC_E_INVAL;
		else if (charge > b->opts.resource_capacity ||
		    xtc_atomic_load_u64(&b->handle_ctr, xtc_mo_relaxed) ==
		        UINT64_MAX)
			rc = XTC_E_RANGE;
		else if (b->closed || b->live == b->opts.capacity
		         || b->mt.n_held != 0)
			rc = XTC_E_AGAIN; /* held hand-ins are older: FCFS */
		if (rc != XTC_OK)
			batch_inc(&b->stats.rejections);
		else {
			s = &b->slots[b->l_free.head];
			b->last_handle = batch_next_handle(b);
			s->handle = b->last_handle;
			s->request = request;
			s->charge = charge;
			batch_move(b, s, B_WAITING);
			batch_map_put(b, s->handle, (uint32_t)(s - b->slots));
			b->live++;
			*out = b->last_handle;
#if !XTC_DST_BUG(XTC_DST_BUG_BATCHWAKE)
			(void)xtc_notify_signal(b->notify);
#endif
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)request;
	(void)charge;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_cancel __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_cancel(xtc_batch_t *b, uint64_t handle)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_slot *s;
	int rc;
	uint32_t v;
	__xtc_unsafe_enter();
	rc = batch_mutable(b);
	if (rc == XTC_OK) {
		/* An mt handle may still be in the ring or held for a slot: it
		 * was accepted, so drain (as the driver would at its next
		 * boundary) and cancel a held record in place. If the drain
		 * stopped at a slot another producer has not finished writing,
		 * an issued H may be behind it: report AGAIN (retry), never
		 * INVAL for a live handle. */
		s = batch_find(b, handle);
		if (s == NULL)
			batch_mt_drain(b);
		if (s == NULL && (s = batch_find(b, handle)) == NULL
		    && batch_map_get(b, handle, &v)
		    && v >= b->opts.capacity) {
			b->mt.recs[v - b->opts.capacity].cancel = 1;
			(void)xtc_notify_signal(b->notify);
		} else if (s == NULL && b->mt.ring != NULL &&
		    xtc_chan_mpsc_len(b->mt.ring) != 0 && handle != 0 &&
		    handle <=
		        xtc_atomic_load_u64(&b->handle_ctr, xtc_mo_relaxed))
			rc = XTC_E_AGAIN;
		else if (s == NULL)
			rc = XTC_E_INVAL;
		else {
			/* A committed terminal result wins; never rewrite it.
			 */
			if (s->state != B_TERMINAL && s->state != B_DELIVERING)
				batch_mark_cancel(b, s);
			else
				s->cancel = 1;
			(void)xtc_notify_signal(b->notify);
			/* In flight: wake the await so cancel_hint fires now. */
			if (s->state == B_INFLIGHT)
				(void)xtc_proc_wake(b->driver);
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)handle;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_resume __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_resume(xtc_batch_t *b, uint64_t handle)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_slot *s;
	int rc;
	__xtc_unsafe_enter();
	rc = batch_mutable(b);
	if (rc == XTC_OK) {
		s = batch_find(b, handle);
		if (s == NULL || (s->state != B_BLOCKED && s->state != B_READY))
			rc = XTC_E_INVAL;
		else {
			batch_move(b, s, B_READY);
			batch_hint(b);
			(void)xtc_notify_signal(b->notify);
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)handle;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_recharge __P((xtc_batch_t *, uint64_t, uint64_t)); */
int
xtc_batch_recharge(xtc_batch_t *b, uint64_t handle, uint64_t charge)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_slot *s;
	uint32_t v;
	int rc;
	__xtc_unsafe_enter();
	rc = batch_member_mutable(b);
	if (rc == XTC_OK) {
		if (charge == 0)
			rc = XTC_E_INVAL;
		else if (charge > b->opts.resource_capacity)
			rc = XTC_E_RANGE;
		else {
			/* An xtc_batch_post handle may still be on the ring:
			 * drain it, as xtc_batch_cancel does. */
			if ((s = batch_find(b, handle)) == NULL) {
				batch_mt_drain(b);
				s = batch_find(b, handle);
			}
			if (s != NULL) {
				rc = batch_recharge_locked(b, s, charge);
				if (rc == XTC_OK)
					batch_member_changed(b);
			} else if (batch_map_get(b, handle, &v) &&
			    v >= b->opts.capacity)
				/* A hand-in held for a slot. */
				b->mt.recs[v - b->opts.capacity].charge =
				    charge;
			else if (b->mt.ring != NULL &&
			    xtc_chan_mpsc_len(b->mt.ring) != 0 && handle != 0 &&
			    handle <= xtc_atomic_load_u64(&b->handle_ctr,
			                  xtc_mo_relaxed))
				rc = XTC_E_AGAIN; /* an unwritten record */
			else
				rc = XTC_E_INVAL;
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)handle;
	(void)charge;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_preempt __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_preempt(xtc_batch_t *b, uint64_t handle)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_slot *s;
	int rc;
	__xtc_unsafe_enter();
	rc = batch_member_mutable(b);
	if (rc == XTC_OK) {
		if ((s = batch_find(b, handle)) == NULL)
			rc = XTC_E_INVAL;
		else if ((rc = batch_preempt_locked(b, s)) == XTC_OK)
			batch_member_changed(b);
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)handle;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_post __P((xtc_batch_t *, void *, uint64_t, uint64_t *)); */
int
xtc_batch_post(xtc_batch_t *b, void *request, uint64_t charge,
    uint64_t *out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	struct batch_mt_rec *rec;
	uint64_t handle;
	/* Callable from ANY loop or plain thread: touches only the lock-free
	 * ring + free-pool + atomic handle counter, never b->slots. No unsafe
	 * bracket, no batch_mutable. */
	if (b == NULL || out == NULL)
		return XTC_E_INVAL;
	if (b->mt.ring == NULL)
		return XTC_E_NOSYS; /* mt_queue_cap == 0: not enabled */
	if (charge == 0 || charge > b->opts.resource_capacity)
		return XTC_E_RANGE;
	/* Closed (or closing) group: refused here, before any handle is
	 * issued, so an XTC_OK always means a completion will follow. */
	if (batch_mt_enter(b, 1, 1) != XTC_OK)
		return XTC_E_AGAIN;
	rec = batch_mt_claim(b, MT_SUBMIT);
	if (rec == NULL) {
		batch_mt_leave(b, 0);
		return XTC_E_AGAIN;
	}
	handle = batch_next_handle(b);
	if (handle == 0) {
		batch_mt_release(b, rec);
		batch_mt_leave(b, 0);
		return XTC_E_RANGE; /* handle space exhausted */
	}
	rec->op = MT_SUBMIT;
	rec->handle = handle;
	rec->request = request;
	rec->charge = charge;
	if (batch_mt_push(b, rec) != XTC_OK) {
		/* Ring full (push released the record). The handle is burned
		 * -- handles are never reused, so this only advances the
		 * counter; no slot was created and no leak occurs. */
		batch_mt_leave(b, 0);
		return XTC_E_AGAIN;
	}
	batch_mt_leave(b, 1);
	*out = handle;
	return XTC_OK;
#else
	(void)b;
	(void)request;
	(void)charge;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* Shared body of post_cancel/post_resume: push a control record onto the SAME
 * ring as the submits, so the driver drains it after the SUBMIT for the same
 * handle (see batch_mt_control) and applies it to the slot or held record.  A
 * control for a handle that has already completed is discarded. Accepted until
 * the driver has finished (a cancel during DRAIN still matters). */
#ifdef XTC_ENABLE_SCHED_POLICY
static int
batch_mt_control_submit(xtc_batch_t *b, uint64_t handle, enum batch_mt_op op)
{
	struct batch_mt_rec *rec;
	if (b == NULL)
		return XTC_E_INVAL;
	if (b->mt.ring == NULL)
		return XTC_E_NOSYS;
	if (handle == 0)
		return XTC_E_INVAL;
	if (batch_mt_enter(b, 2, 0) != XTC_OK)
		return XTC_E_INVAL; /* driver finished: the handle is stale */
	rec = batch_mt_claim(b, op);
	if (rec == NULL) {
		/* The control records are out: have the driver drain the
		 * ring now, so they come back while an op still runs. */
		batch_mt_wake(b);
		batch_mt_leave(b, 0);
		return XTC_E_AGAIN;
	}
	rec->op = op;
	rec->handle = handle;
	rec->request = NULL;
	rec->charge = 0;
	rec->chain = NULL;
	if (batch_mt_push(b, rec) != XTC_OK) {
		batch_mt_leave(b, 0);
		return XTC_E_AGAIN;
	}
	/* A FENCE await parks on the fd, not the notify: wake it so a cancel
	 * reaches cancel_hint at once and every control record comes back
	 * before the fence signals.  The fence is the producer's half of the
	 * handshake (batch_mt_fence_wake). */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
	batch_mt_fence_wake(b);
	batch_mt_leave(b, 1);
	return XTC_OK;
}
#endif

/* PUBLIC: int xtc_batch_post_cancel __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_post_cancel(xtc_batch_t *b, uint64_t handle)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	return batch_mt_control_submit(b, handle, MT_CANCEL);
#else
	(void)b;
	(void)handle;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_post_resume __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_post_resume(xtc_batch_t *b, uint64_t handle)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	return batch_mt_control_submit(b, handle, MT_RESUME);
#else
	(void)b;
	(void)handle;
	return XTC_E_NOSYS;
#endif
}

#ifdef XTC_ENABLE_SCHED_POLICY
/* Producer side: check one change of an xtc_batch_post_change vector.
 * resource_capacity and charge_refused are set at create and never
 * change, so any thread may read them. */
static int
batch_change_check(xtc_batch_t *b, const xtc_batch_change_t *c)
{
	if (c->handle == 0)
		return XTC_E_INVAL;
	if (c->op == XTC_BATCH_CHANGE_PREEMPT)
		return XTC_OK;
	if (c->op != XTC_BATCH_CHANGE_RECHARGE || c->charge == 0)
		return XTC_E_INVAL;
	if (c->charge > b->opts.resource_capacity)
		return XTC_E_RANGE;
	if (b->charge_refused == NULL)
		return XTC_E_NOSYS; /* a refusal would have nobody to tell */
	return XTC_OK;
}

/* Producer side: claim one control record per change, chain them, and
 * push the first: all or nothing, one ring slot and one wake. */
static int
batch_change_push(xtc_batch_t *b, const xtc_batch_change_t *v, size_t n)
{
	struct batch_mt_rec *head = NULL, *tail = NULL, *rec;
	size_t i;
	for (i = 0; i < n; ++i) {
		if ((rec = batch_mt_claim(b, MT_CANCEL)) == NULL) {
			/* Too few free: the ones out may be records no wake
			 * has drained yet (below), so wake the driver to
			 * return them, or the call stays refused until the
			 * op ends. */
			batch_mt_apply_none(b, head);
#if !XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_AGAIN_NOWAKE)
			batch_mt_wake(b);
#endif
			return XTC_E_AGAIN;
		}
		rec->op = v[i].op == XTC_BATCH_CHANGE_PREEMPT ? MT_PREEMPT :
		                                                MT_RECHARGE;
		rec->handle = v[i].handle;
		rec->charge = v[i].charge;
		rec->request = NULL;
		rec->chain = NULL;
		if (tail != NULL)
			tail->chain = rec;
		else
			head = rec;
		tail = rec;
	}
	if (xtc_chan_mpsc_try_send(b->mt.ring, head) != XTC_OK) {
		/* The ring has 2 * cap slots for at most 2 * cap records, so
		 * it is never full, but the push also charges a slot to the
		 * loop's XTC_RES_CHAN_SLOTS (and DST buggifies it), so it can
		 * still fail.  The wake has the driver drain the ring, which
		 * gives back the slots of no-wake changes, or a retry stays
		 * refused until the op ends. */
		batch_mt_apply_none(b, head);
		batch_mt_wake(b);
		return XTC_E_AGAIN;
	}
	/* While the driver awaits an offload it drains before the collect,
	 * and no change can admit anyone before the boundary after it, so
	 * the change needs no wake: that saves the loop wake (a syscall) and
	 * a notify per call in a plan loop that runs while the op runs.  The
	 * fence pairs with the one in batch_collect_inflight (store-buffer
	 * pattern): either this load sees the driver's clear, or the
	 * driver's drain sees the record. */
	xtc_atomic_thread_fence(xtc_mo_seq_cst);
#if XTC_DST_BUG(XTC_DST_BUG_BATCH_MT_NOWAKE)
	return XTC_OK; /* planted bug: a change never wakes the driver */
#endif
	/* Once half the control records are out, wake anyway: an op that
	 * runs long must not let a planner use them all up and get
	 * XTC_E_AGAIN until the op ends.  The wake drains the ring and
	 * returns them (the await drains after every wake). */
	if (xtc_atomic_load_i32(&b->mt.awaiting, xtc_mo_relaxed) !=
	        MT_AWAIT_NONE &&
	    xtc_chan_mpmc_len(b->mt.cpool) * 2 > b->mt.cap)
		return XTC_OK;
	batch_mt_wake(b);
	return XTC_OK;
}
#endif

/* PUBLIC: int xtc_batch_post_change __P((xtc_batch_t *, const xtc_batch_change_t *, size_t)); */
int
xtc_batch_post_change(xtc_batch_t *b, const xtc_batch_change_t *v, size_t n)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	size_t i;
	int rc;
	if (b == NULL || (v == NULL && n != 0))
		return XTC_E_INVAL;
	if (b->mt.ring == NULL)
		return XTC_E_NOSYS;
	if (n == 0)
		return XTC_OK;
	if (n > b->mt.cap)
		return XTC_E_RANGE; /* more than the control records */
	for (i = 0; i < n; ++i)
		if ((rc = batch_change_check(b, &v[i])) != XTC_OK)
			return rc;
	if (batch_mt_enter(b, 2, 0) != XTC_OK)
		return XTC_E_INVAL; /* driver finished: every handle stale */
	rc = batch_change_push(b, v, n);
	batch_mt_leave(b, rc == XTC_OK);
	return rc;
#else
	(void)b;
	(void)v;
	(void)n;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_post_recharge __P((xtc_batch_t *, uint64_t, uint64_t)); */
int
xtc_batch_post_recharge(xtc_batch_t *b, uint64_t handle, uint64_t charge)
{
	xtc_batch_change_t c = { XTC_BATCH_CHANGE_RECHARGE, handle, charge };
	return xtc_batch_post_change(b, &c, 1);
}

/* PUBLIC: int xtc_batch_post_preempt __P((xtc_batch_t *, uint64_t)); */
int
xtc_batch_post_preempt(xtc_batch_t *b, uint64_t handle)
{
	xtc_batch_change_t c = { XTC_BATCH_CHANGE_PREEMPT, handle, 0 };
	return xtc_batch_post_change(b, &c, 1);
}

/* PUBLIC: int xtc_batch_shutdown __P((xtc_batch_t *, enum xtc_batch_close_mode)); */
int
xtc_batch_shutdown(xtc_batch_t *b, enum xtc_batch_close_mode mode)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int rc;
	__xtc_unsafe_enter();
	rc = batch_mutable(b);
	if (rc == XTC_OK) {
		if (mode != XTC_BATCH_DRAIN && mode != XTC_BATCH_CANCEL)
			rc = XTC_E_INVAL;
		else
			batch_close_locked(b, mode);
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)mode;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_destroy __P((xtc_batch_t *)); */
int
xtc_batch_destroy(xtc_batch_t *b)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int rc;
	__xtc_unsafe_enter();
	rc = batch_owner(b, 1);
	if (rc == XTC_OK) {
		if (b->callback)
			rc = XTC_E_DEADLK;
		else if (!b->closed || b->live != 0)
			rc = XTC_E_AGAIN;
		else if (__xtc_proc_loop_contains(b->loop, b->driver))
			rc = XTC_E_AGAIN;
		else {
			if (b->class_index >= 0)
				__xtc_sched_batch_detach(b->loop, b->class_index);
			batch_owner_detach(b);
			batch_free(b);
			rc = XTC_OK;
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_get_stats __P((xtc_batch_t *, xtc_batch_stats_t *)); */
int
xtc_batch_get_stats(xtc_batch_t *b, xtc_batch_stats_t *out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int rc;
	xtc_batch_stats_t snap;
	uint32_t want;
	__xtc_unsafe_enter();
	rc = batch_owner(b, 1);
	if (rc == XTC_OK) {
		/* The 2.1 layout (up to total_members) or the current one. */
		want = out == NULL ? 0 : out->size;
		if (out == NULL ||
		    (want != sizeof(*out) &&
		        want != offsetof(xtc_batch_stats_t, preemptions)))
			rc = XTC_E_INVAL;
		else if (out->version != XTC_BATCH_VERSION)
			rc = XTC_E_VERSION;
		else {
			snap = b->stats;
			snap.size = want;
			snap.version = XTC_BATCH_VERSION;
			snap.queued = b->mt.n_held + b->n_state[B_WAITING];
			snap.ready =
			    b->n_state[B_READY] + b->n_state[B_INFLIGHT];
			snap.blocked = b->n_state[B_BLOCKED];
			memcpy(out, &snap, want);
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_get_async_stats __P((xtc_batch_t *, xtc_batch_async_stats_t *)); */
int
xtc_batch_get_async_stats(xtc_batch_t *b, xtc_batch_async_stats_t *out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int rc;
	xtc_batch_async_stats_t snap;
	uint32_t want;
	__xtc_unsafe_enter();
	rc = batch_owner(b, 1);
	if (rc == XTC_OK) {
		/* The 2.1 layout (up to mt_rejections) or the current one. */
		want = out == NULL ? 0 : out->size;
		if (out == NULL ||
		    (want != sizeof(*out) &&
		        want != offsetof(xtc_batch_async_stats_t, busy_ns)))
			rc = XTC_E_INVAL;
		else if (out->version != XTC_BATCH_VERSION)
			rc = XTC_E_VERSION;
		else {
			snap = b->astats;
			/* mt_queued/mt_rejections live in b->mt as atomics (the
			 * producer path bumps them off-thread); read them with a
			 * relaxed load rather than from the plain astats mirror. */
			snap.mt_queued = xtc_atomic_load_u64(&b->mt.n_queued,
			    xtc_mo_relaxed);
			snap.mt_rejections =
			    xtc_atomic_load_u64(&b->mt.n_rejections,
			        xtc_mo_relaxed);
			snap.size = want;
			snap.version = XTC_BATCH_VERSION;
			memcpy(out, &snap, want);
		}
	}
	__xtc_unsafe_leave();
	return rc;
#else
	(void)b;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_get_free_units __P((xtc_batch_t *, uint64_t *)); */
/*
 * resource_capacity less the units the group has reserved, from any
 * thread.  The reservation has one writer, the owner loop, and is read
 * here with a relaxed load: the answer is a snapshot, already old when
 * the caller looks at it, and nothing else it reads is ordered with it.
 * The group's own fields read here are set at create and kept until
 * destroy, so the caller's obligation is the one every cross-loop call
 * has: the group outlives the call.
 */
int
xtc_batch_get_free_units(xtc_batch_t *b, uint64_t *out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	uint64_t held;
	if (b == NULL || out == NULL)
		return XTC_E_INVAL;
	held = xtc_atomic_load_u64(&b->stats.reserved_units, xtc_mo_relaxed);
	*out = held < b->opts.resource_capacity ?
	    b->opts.resource_capacity - held :
	    0;
	return XTC_OK;
#else
	(void)b;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_loop_for_device __P((xtc_exec_t *, const xtc_accel_dev_t *, int *)); */
int
xtc_batch_loop_for_device(xtc_exec_t *exec, const xtc_accel_dev_t *dev,
    int *out_loop_idx)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	int n_loops, dev_node, i;
	if (exec == NULL || dev == NULL || out_loop_idx == NULL)
		return XTC_E_INVAL;
	/* Loop 0 is the documented best-effort fallback for every
	 * absence case (absence is not an error -- matches xtc_accel). */
	*out_loop_idx = 0;
	n_loops = xtc_exec_n_loops(exec);
	if (n_loops <= 1)
		return XTC_OK;
	/* Device NUMA node from sysfs (static topology). -1 => unknown. */
	dev_node = batch_device_node(dev->name);
	if (dev_node < 0 ||
	    (g_place_nodes > 0 ? g_place_nodes : __os_numa_nnodes()) <= 1)
		return XTC_OK;
	/* First loop whose node is known and is the device's wins.  A loop's
	 * node is -1 until its carrier records it as it starts, unless the
	 * executor's placement plan named it at create, so a loop of an
	 * unplaced executor that has not started never matches, and a
	 * placed one answers before the run.  Note that a loop's having run
	 * is not the test: a placed loop's node is known before it does. */
	for (i = 0; i < n_loops; ++i) {
		extern int __xtc_exec_loop_node(xtc_exec_t *, int);
		if (__xtc_exec_loop_node(exec, i) == dev_node) {
			*out_loop_idx = i;
			return XTC_OK;
		}
	}
	return XTC_OK;
#else
	(void)exec;
	(void)dev;
	if (out_loop_idx != NULL)
		*out_loop_idx = 0;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: int xtc_batch_router_create __P((xtc_batch_t **, int, xtc_batch_router_t **)); */
int
xtc_batch_router_create(xtc_batch_t **groups, int n, xtc_batch_router_t **out)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	xtc_batch_router_t *r;
	int rc, i;
	if (groups == NULL || n <= 0 || out == NULL)
		return XTC_E_INVAL;
	for (i = 0; i < n; ++i)
		if (groups[i] == NULL)
			return XTC_E_INVAL;
	if ((rc = __os_calloc(1, sizeof(*r), (void **)&r)) != XTC_OK)
		return rc;
	/* Borrow the groups array BY COPY; the router never owns the groups. */
	if ((rc = batch_alloc((size_t)n, sizeof(*r->groups),
	                      (void **)&r->groups)) != XTC_OK) {
		__os_free(r);
		return rc;
	}
	for (i = 0; i < n; ++i)
		r->groups[i] = groups[i];
	r->n = n;
	*out = r;
	return XTC_OK;
#else
	(void)groups;
	(void)n;
	(void)out;
	return XTC_E_NOSYS;
#endif
}

/* PUBLIC: void xtc_batch_router_destroy __P((xtc_batch_router_t *)); */
void
xtc_batch_router_destroy(xtc_batch_router_t *r)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	if (r == NULL)
		return;
	/* Frees ONLY the router. The groups are the caller's to destroy. */
	__os_free(r->groups);
	__os_free(r);
#else
	(void)r;
#endif
}

/* PUBLIC: xtc_batch_t *xtc_batch_route __P((xtc_batch_router_t *, uint64_t)); */
xtc_batch_t *
xtc_batch_route(xtc_batch_router_t *r, uint64_t key)
{
#ifdef XTC_ENABLE_SCHED_POLICY
	if (r == NULL || r->n <= 0)
		return NULL;
	return r->groups[key % (uint64_t)r->n];
#else
	(void)r;
	(void)key;
	return NULL;
#endif
}
