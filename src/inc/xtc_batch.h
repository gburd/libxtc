/*-
 * Copyright (c) 2026, The XTC Project
 * @stability experimental
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_batch.h
 *	Bounded continuous batching: a group admits requests to a fixed
 *	unit budget and steps the admitted ones as one vector.  See
 *	xtc_batch(3).
 *
 *	Experimental, as docs/abi-stability.md defines the tier: any minor
 *	release may change or remove what this header declares, so pin the
 *	minor and read its release notes; the stable tier's promise does
 *	not cover it.  The older struct sizes the functions below still
 *	accept show how past changes were made, not a promise about the
 *	next one.
 */
#ifndef XTC_BATCH_H
#define XTC_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include "xtc_exec.h"
#include "xtc_future.h"
#include "xtc_accel.h"

#define XTC_BATCH_VERSION 1

typedef struct xtc_batch xtc_batch_t;
typedef struct xtc_batch_item {
	uint64_t handle;
	void *request;
} xtc_batch_item_t;

typedef enum xtc_batch_state {
	XTC_BATCH_UNSET,
	XTC_BATCH_CONTINUE,
	XTC_BATCH_DONE,
	XTC_BATCH_BLOCKED,
	XTC_BATCH_ERROR
} xtc_batch_state_t;
typedef struct xtc_batch_result {
	enum xtc_batch_state state;
	int error;
} xtc_batch_result_t;

typedef struct xtc_batch_opts {
	uint32_t size, version;
	uint32_t capacity, max_active;
	uint64_t resource_capacity;
	xtc_exec_class_t sched_class;
	int (*step)(const xtc_batch_item_t *, xtc_batch_result_t *, size_t,
	            void *);
	void (*complete)(uint64_t, void *, int, void *);
	void *user;
} xtc_batch_opts_t;

typedef enum xtc_batch_close_mode {
	XTC_BATCH_DRAIN,
	XTC_BATCH_CANCEL
} xtc_batch_close_mode_t;

/* Async offload (--enable-sched-policy). A group may run a split step: submit
 * launches ONE device/pool op over the ready vector, the engine awaits a
 * completion token, then collect reads outputs. See xtc_batch(3). */
typedef enum xtc_batch_exec_kind {
	XTC_BATCH_EXEC_SYNC,    /* done inline in submit; no park */
	XTC_BATCH_EXEC_FENCE,   /* pollable fence fd (native only) */
	XTC_BATCH_EXEC_FUTURE,  /* app resolves an xtc_future (sim-clean) */
	XTC_BATCH_EXEC_BLOCKING /* synchronous closure on the blocking pool */
} xtc_batch_exec_kind_t;
/* exec_status passed to collect: a non-negative engine sentinel below, or a
 * NEGATIVE XTC_E_* when the engine could not await the op (bad/closed fence
 * fd, no accel support, refused blocking closure, failed/dropped device
 * promise); every member then fails with that code. Only EXEC_OK means the
 * op finished: after any other status it may still be running, and no
 * member is resubmitted (see xtc_batch(3)). */
#define XTC_BATCH_EXEC_OK      0
#define XTC_BATCH_EXEC_TIMEOUT 1 /* exec_timeout_ns elapsed (FENCE/FUTURE) */
#define XTC_BATCH_EXEC_ABORTED 2 /* cancel-closed or driver killed mid-op */
typedef struct xtc_batch_exec {
	enum xtc_batch_exec_kind kind;
	int fence_fd;          /* FENCE: borrowed; app closes */
	xtc_future_t *future;  /* FUTURE: app resolves */
	int (*run)(void *);    /* BLOCKING: synchronous closure */
	void *arg;
} xtc_batch_exec_t;

typedef struct xtc_batch_async_opts {
	uint32_t size, version;
	uint32_t capacity, max_active;
	uint64_t resource_capacity;
	/* Cross-loop admission (xtc_batch_post, _post_cancel, _post_resume).
	 * 0 disables mt submission for this group (xtc_batch_post returns
	 * XTC_E_NOSYS). When set, it bounds BOTH the pending hand-in ring and
	 * its preallocated record pool; distinct from `capacity` (admitted
	 * live requests). */
	uint32_t mt_queue_cap;
	int64_t exec_timeout_ns; /* 0 = none; FENCE/FUTURE wait only */
	xtc_exec_class_t sched_class;
	int (*submit)(const xtc_batch_item_t *, size_t, void *,
	              xtc_batch_exec_t *);
	int (*collect)(const xtc_batch_item_t *, xtc_batch_result_t *, size_t,
	               int, void *);
	void (*complete)(uint64_t, void *, int, void *);
	/* Optional: fires once per in-flight member when its cancel lands,
	 * while the op is still outstanding. */
	void (*cancel_hint)(uint64_t, void *);
	void *user;
	/* 2.4 (a 2.3-sized struct, ending at user, is still accepted and
	 * leaves it NULL).  Optional: runs on the driver, at an iteration
	 * boundary, once for each xtc_batch_post_change recharge that could
	 * not grow the member (no free units): handle, request, the charge
	 * asked for, the charge the member keeps, user.  NULL makes every
	 * recharge change return XTC_E_NOSYS.  See xtc_batch(3)
	 * CROSS-LOOP CHARGE CHANGES. */
	void (*charge_refused)(uint64_t, void *, uint64_t, uint64_t, void *);
} xtc_batch_async_opts_t;

/* 2.4: one change for xtc_batch_post_change. */
typedef enum xtc_batch_change_op {
	XTC_BATCH_CHANGE_RECHARGE, /* set the member's charge to `charge` */
	XTC_BATCH_CHANGE_PREEMPT   /* take the member back (charge unused) */
} xtc_batch_change_op_t;
typedef struct xtc_batch_change {
	enum xtc_batch_change_op op;
	uint64_t handle, charge;
} xtc_batch_change_t;

typedef struct xtc_batch_async_stats {
	uint32_t size, version;
	uint64_t offloads, offload_timeouts, offload_errors;
	/* mt_queued: hand-ins pushed through the admission ring over the
	 * group's life (monotonic; one post_change vector counts once).
	 * mt_rejections: xtc_batch_post and the other post calls rejected
	 * because the ring or record pool was full, or xtc_batch_post refused
	 * because the group was closed. */
	uint64_t mt_queued, mt_rejections;
	/* 2.2 (a caller's 2.1-sized struct is still accepted and gets the
	 * prefix), monotonic clock ns, virtual under the simulator.
	 * busy_ns: an offload outstanding, from submit's return to
	 * collect's start (0 for SYNC).  idle_with_work_ns: no offload
	 * outstanding while members were ready, from a collect's return to
	 * the next submit -- the driver's own share of keeping a device
	 * busy. */
	uint64_t busy_ns, idle_with_work_ns;
} xtc_batch_async_stats_t;

typedef struct xtc_batch_stats {
	uint32_t size, version;
	uint32_t queued, ready, blocked;
	uint64_t reserved_units, iterations, completed, cancelled, failed;
	uint64_t rejections, max_vector, total_members;
	/* 2.2 (a caller's 2.1-sized struct is still accepted and gets the
	 * prefix): xtc_batch_preempt calls that took a member back. */
	uint64_t preemptions;
} xtc_batch_stats_t;

#ifdef __cplusplus
extern "C" {
#endif
/* Before the loop's first run/step (externally serialized setup), or, once
 * it runs, from code running on that loop (2.2).  A group a proc creates
 * on its running loop belongs to that proc: its exit, of any kind,
 * cancel-closes the group.  See xtc_batch(3) RUN-TIME CREATION.
 *
 * @context LOOP
 */
XTC_API int
xtc_batch_create(xtc_loop_t *loop, const xtc_batch_opts_t *opts,
    xtc_batch_t **out);
/* Mutations: pre-run or actual owner loop only; callbacks in flight => DEADLK.
 * Requests are borrowed through completion. Handles belong to one group.
 *
 * @context LOOP
 */
XTC_API int xtc_batch_submit(xtc_batch_t *b, void *request, uint64_t charge,
    uint64_t *out);
XTC_API int xtc_batch_cancel(xtc_batch_t *b, uint64_t handle);
XTC_API int xtc_batch_resume(xtc_batch_t *b, uint64_t handle);
XTC_API int xtc_batch_shutdown(xtc_batch_t *b, enum xtc_batch_close_mode mode);
/* Destroy/stats also permit externally synchronized quiescent post-run calls.
 * Close -> run until driver ends -> destroy -> loop/exec fini. Stop is not
 * drain. Initialize output size/version; unknown version => VERSION, wrong size
 * => INVAL. Feature-disabled builds return NOSYS for every batch operation.
 *
 * @context LOOP
 */
XTC_API int xtc_batch_destroy(xtc_batch_t *b);
XTC_API int xtc_batch_get_stats(xtc_batch_t *b, xtc_batch_stats_t *out);
/* 2.2.  Variable charge.  xtc_batch_recharge sets a live member's charge
 * (1..resource_capacity): a waiting member's for its admission, an
 * admitted one's reservation, growing only into free units (else
 * XTC_E_AGAIN, nothing changed) or shrinking at once.  xtc_batch_preempt
 * takes an admitted member back: its whole reservation is released at
 * once and it waits again at the head of the waiting list, keeping its
 * handle and request.  Both are allowed on the owner loop and inside
 * the group's own callbacks (a preempt then a recharge in one collect
 * makes room for another member), and return XTC_E_DEADLK to a peer
 * proc while a callback is in flight.  See xtc_batch(3) VARIABLE CHARGE
 * AND PREEMPTION.
 *
 * @context LOOP
 */
XTC_API int xtc_batch_recharge(xtc_batch_t *b, uint64_t handle,
    uint64_t charge);
XTC_API int xtc_batch_preempt(xtc_batch_t *b, uint64_t handle);
/* Async-offload group. Same lifecycle as xtc_batch_create; the step is the
 * submit/collect pair in opts. xtc_batch_post/placement are NOT part of this.
 * Disabled builds return NOSYS.
 *
 * @context LOOP
 */
XTC_API int
xtc_batch_create_async(xtc_loop_t *loop, const xtc_batch_async_opts_t *opts,
    xtc_batch_t **out);
XTC_API int xtc_batch_get_async_stats(xtc_batch_t *b,
    xtc_batch_async_stats_t *out);
/* 3.0.  The units free for admission, resource_capacity less the
 * group's reservation (xtc_batch_stats_t.reserved_units), into *out:
 * the count every admission and every recharge growth tests.  From any
 * thread, a planner's included, while the group exists.  A snapshot: the
 * driver may admit a member, apply another change or release a member's
 * units the moment after, so a growth it says fits can still be refused
 * (charge_refused reports that).  XTC_OK; XTC_E_INVAL for a NULL
 * argument; XTC_E_NOSYS without --enable-sched-policy.  See xtc_batch(3)
 * STATISTICS.
 *
 * @context ANY
 */
XTC_API int xtc_batch_get_free_units(xtc_batch_t *b, uint64_t *out);
/* Cross-loop admission (--enable-sched-policy, mt_queue_cap > 0 in
 * xtc_batch_create_async opts).  xtc_batch_post and xtc_batch_post_<verb> post
 * a record for the owner loop: they are callable from ANY loop or a plain OS
 * thread and touch only a lock-free admission ring + record pool + the group's
 * monotonic handle counter, never the group's slots.  The driver (owner loop)
 * drains the ring at each iteration boundary.  xtc_batch_post stamps and
 * returns a handle immediately; admission into the active set happens at the
 * next boundary (a hand-in that finds the group full waits, in order, for a
 * slot).  Every XTC_OK is followed by exactly one complete callback.  A
 * post_cancel for a handle the caller was given is always applied; one for a
 * completed handle is discarded.  Returns XTC_E_NOSYS if mt_queue_cap == 0 (mt
 * not enabled) or the build lacks --enable-sched-policy; XTC_E_AGAIN if the
 * ring/pool is full or the group is closed (no handle issued; retry after a
 * short sleep, there is no blocking variant); XTC_E_RANGE on an impossible
 * charge or handle exhaustion.  post_cancel/post_resume return XTC_E_INVAL
 * once the driver has finished.  These were xtc_batch_submit_mt, _cancel_mt
 * and _resume_mt through 2.8.  See xtc_batch(3).
 *
 * @context ANY
 */
XTC_API int xtc_batch_post(xtc_batch_t *b, void *request, uint64_t charge,
    uint64_t *out);
XTC_API int xtc_batch_post_cancel(xtc_batch_t *b, uint64_t handle);
XTC_API int xtc_batch_post_resume(xtc_batch_t *b, uint64_t handle);
/* 2.4.  xtc_batch_recharge and xtc_batch_preempt from any loop or a plain
 * thread, on an mt-enabled async group.  post_change queues n changes as ONE
 * record on the cross-loop ring: all are accepted or none (XTC_E_AGAIN,
 * the control records are taken; XTC_E_RANGE, n > mt_queue_cap), and the
 * driver applies them together, in vector order, at its next drain, in
 * ring order with every other post call.  So "preempt V, recharge A" in
 * one vector grows A into V's units.  A preempt of an admitted member
 * releases its units at once, also while its op runs (the member then
 * waits again after its collect, unless the collect ends it).  A recharge
 * that does not fit leaves the charge as it was and is reported to the
 * charge_refused callback; recharge changes need that callback
 * (XTC_E_NOSYS without).  A change for a member that has ended, or whose
 * cancel has landed, is discarded.  post_recharge and post_preempt are
 * post_change with one change.  These were xtc_batch_change_mt,
 * _recharge_mt and _preempt_mt through 2.8.  See xtc_batch(3).
 *
 * @context ANY
 */
XTC_API int
xtc_batch_post_change(xtc_batch_t *b, const xtc_batch_change_t *v, size_t n);
XTC_API int xtc_batch_post_recharge(xtc_batch_t *b, uint64_t handle,
    uint64_t charge);
XTC_API int xtc_batch_post_preempt(xtc_batch_t *b, uint64_t handle);

/* ----- Placement helpers (--enable-sched-policy) -----------------------
 * Advisory glue, NOT a scheduler: there is no automatic migration of a
 * live group. A group stays on its creation loop; these only help a
 * consumer CHOOSE a loop at create time and shard across a fixed set of
 * groups it created. Disabled builds return XTC_E_NOSYS. */

/* Map a probed accelerator device to the executor loop index whose
 * carrier thread is on the same NUMA node as the device (best-effort).
 * Reads the device's NUMA node from sysfs (static topology, no sim-
 * nondeterministic source): for a renderD* node from
 * /sys/class/drm/<name>/device/numa_node, for an accel* node from
 * /sys/class/accel/<name>/device/numa_node. On success writes a loop
 * index in [0, xtc_exec_n_loops) to *out_loop_idx and returns XTC_OK.
 * Falls back to loop 0 (still XTC_OK -- absence is not an error, matching
 * xtc_accel's convention) when the device numa_node is -1/unknown, the
 * executor's loops record no known node, or numa_nodes <= 1. A loop's node
 * is known before the run when the executor was created with a placement
 * (xtc_exec_opts_t.cpus or XTC_EXEC_PLACE_CORES), and otherwise once its
 * carrier has started, so a group created at run time is placed as well
 * as one created before the run on a placed executor.  Returns
 * XTC_E_INVAL on a NULL argument. See xtc_batch(3) PLACEMENT.
 *
 * @context ANY
 */
XTC_API int xtc_batch_loop_for_device(xtc_exec_t *exec,
    const xtc_accel_dev_t *dev, int *out_loop_idx);

/* Keyed-shard router: N groups + a modulo, nothing more. The caller creates
 * one group per shard loop (xtc_batch_create[_async] per loop, typically
 * placed with xtc_batch_loop_for_device); the router is pure glue over those N
 * independent groups and adds NO cross-group runtime coupling. It does not
 * submit -- the caller passes xtc_batch_route(r, key) to xtc_batch_submit or
 * xtc_batch_post. _create BORROWS the groups array by copy (does not own the
 * groups); _destroy frees ONLY the router, never the groups (caller owns their
 * lifetime).  _route returns groups[key % n] (stable key -> shard). _create
 * returns XTC_E_INVAL on NULL/n<=0, XTC_E_NOMEM on allocation failure,
 * XTC_E_NOSYS in disabled builds. */
typedef struct xtc_batch_router xtc_batch_router_t;
/* @context ANY */
XTC_API int xtc_batch_router_create(xtc_batch_t **groups, int n,
    xtc_batch_router_t **out);
/* @context ANY */
XTC_API void xtc_batch_router_destroy(xtc_batch_router_t *r);
/* @context ANY */
XTC_API xtc_batch_t *xtc_batch_route(xtc_batch_router_t *r, uint64_t key);

#ifdef __cplusplus
}
#endif
#endif
