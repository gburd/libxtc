/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * Real-driver DST: default picker, two loops, owner-routed command messages.
 * Each seed scripts FCFS reservation pressure, variable lengths, capacity
 * rejection, block/resume, cancellation, slot reuse and shutdown. No shadow
 * batch scheduler: the oracle counts application borrows and vector members.
 * Liveness is bounded by scheduler steps and owner turns, never wall time.
 * argv: <base seed> <count>; defaults to seeds 1..64, each replayed twice.
 */
#include "xtc_config.h"
#include "xtc.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef XTC_ENABLE_SCHED_POLICY
int
main(void)
{
	puts("SKIP: test_sim_batch requires --enable-sched-policy");
	return 0;
}
#else
#include "xtc_async.h"
#include "xtc_atomic.h"
#include "xtc_batch.h"
#include "xtc_exec.h"
#include "xtc_future.h"
#include "xtc_orc.h"
#include "xtc_proc.h"
#include "xtc_sim.h"

#define NREQ 12
#define CAPACITY 4
#define ACTIVE 2
#define RESOURCES 5
#define TURNS 1024
#define STEPS 20000
#define TRACE_WORDS 32768

struct request {
	uint64_t handle, charge;
	unsigned id, left, calls;
	int accepted, active, blocked, block_once, terminal, done_result;
	int expected;
};
struct trace {
	uint64_t words[TRACE_WORDS];
	size_t used;
};
struct fixture {
	xtc_batch_t *batch;
	xtc_pid_t owner, sender;
	uint64_t seed;
	unsigned phase, ticks, accepted, terminals, completed, cancelled;
	struct request req[NREQ];
	struct trace *trace;
};

static void
require(struct fixture *f, int ok, const char *why)
{
	if (!ok) {
		fprintf(stderr, "FAIL: batch seed=%" PRIu64 " phase=%u tick=%u: %s\n",
		    f->seed, f->phase, f->ticks, why);
		exit(1);
	}
}

static void
event(struct fixture *f, uint64_t kind, uint64_t id, uint64_t a, uint64_t b)
{
	struct trace *t = f->trace;
	require(f, t->used + 4 <= TRACE_WORDS, "trace capacity");
	t->words[t->used++] = kind;
	t->words[t->used++] = id;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
}

/* Only at committed boundaries, not within terminal delivery accounting. */
static void
check(struct fixture *f)
{
	xtc_batch_stats_t s = {0};
	uint64_t reserved = 0;
	unsigned i, active = 0, blocked = 0, queued = 0;
	s.size = sizeof(s);
	s.version = XTC_BATCH_VERSION;
	require(f, xtc_batch_get_stats(f->batch, &s) == XTC_OK, "stats");
	for (i = 0; i < NREQ; ++i) {
		struct request *r = &f->req[i];
		if (!r->accepted || r->terminal)
			continue;
		if (r->active) {
			active++;
			reserved += r->charge;
			blocked += r->blocked != 0;
		} else
			queued++;
	}
	require(f, active <= ACTIVE && s.ready + s.blocked <= ACTIVE,
	    "active cap exceeded");
	require(f, reserved <= RESOURCES && s.reserved_units == reserved,
	    "reservation conservation");
	require(f, s.queued == queued && s.blocked == blocked &&
	    s.ready == active - blocked, "membership conservation");
	require(f, f->accepted == f->terminals + queued + active &&
	    queued + active <= CAPACITY, "borrow conservation/capacity");
	require(f, s.completed == f->completed && s.cancelled == f->cancelled &&
	    s.failed == 0, "terminal stats conservation");
	require(f, s.max_vector <= ACTIVE, "vector cap exceeded");
	event(f, 1, s.queued, s.ready, s.blocked);
	event(f, 2, s.reserved_units, s.completed, s.cancelled);
}

static int
step(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    void *arg)
{
	struct fixture *f = arg;
	struct request *r;
	size_t i, j;
	require(f, n > 0 && n <= ACTIVE, "vector cap exceeded");
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		for (j = 0; j < NREQ && r != &f->req[j]; ++j)
			;
		require(f, j < NREQ, "foreign request");
		require(f, r->accepted && !r->terminal && !r->done_result,
		    "completed member retained in vector");
		require(f, r->handle == items[i].handle, "vector handle identity");
		require(f, !r->blocked && r->expected == XTC_OK,
		    "blocked/cancelled member in vector");
		for (j = 0; j < i; ++j)
			require(f, items[j].handle != items[i].handle, "duplicate member");
		r->active = 1;
	}
	check(f);
	event(f, 3, f->phase, n, 0);
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		r->calls++;
		if (r->block_once) {
			r->block_once = 0;
			r->blocked = 1;
			results[i].state = XTC_BATCH_BLOCKED;
		} else {
			require(f, r->left != 0, "request over-executed");
			results[i].state = --r->left == 0 ?
			    XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
			r->done_result = r->left == 0;
		}
		event(f, 4, r->id, results[i].state, r->left);
	}
	return XTC_OK;
}

static void
complete(uint64_t handle, void *request, int outcome, void *arg)
{
	struct fixture *f = arg;
	struct request *r = request;
	unsigned i;
	for (i = 0; i < NREQ && r != &f->req[i]; ++i)
		;
	require(f, i < NREQ, "foreign terminal request");
	require(f, r->accepted && !r->terminal, "terminal delivered twice");
	require(f, handle == r->handle, "terminal handle identity");
	require(f, outcome == r->expected, "terminal outcome");
	require(f, outcome != XTC_OK || (r->done_result && r->left == 0),
	    "premature completion");
	r->terminal = 1;
	f->terminals++;
	if (outcome == XTC_OK)
		f->completed++;
	else
		f->cancelled++;
	event(f, 5, r->id, handle, (uint64_t)(int64_t)outcome);
}

static void
submit(struct fixture *f, unsigned id, unsigned charge, int block)
{
	struct request *r = &f->req[id];
	r->charge = charge;
	r->block_once = block;
	require(f, xtc_batch_submit(f->batch, r, charge, &r->handle) == XTC_OK,
	    "submission");
	require(f, r->handle != 0, "zero handle");
	r->accepted = 1;
	f->accepted++;
	event(f, 6, id, r->handle, charge);
}

static void
cancel(struct fixture *f, unsigned id)
{
	struct request *r = &f->req[id];
	r->expected = XTC_E_ABORTED;
	require(f, xtc_batch_cancel(f->batch, r->handle) == XTC_OK, "cancel");
	event(f, 7, id, r->handle, 0);
}

static void
resume(struct fixture *f, unsigned id)
{
	struct request *r = &f->req[id];
	require(f, r->blocked && !r->terminal, "resume precondition");
	require(f, xtc_batch_resume(f->batch, r->handle) == XTC_OK, "resume");
	r->blocked = 0;
	require(f, xtc_batch_resume(f->batch, r->handle) == XTC_OK,
	    "duplicate ready resume");
	event(f, 8, id, r->handle, 0);
}

static void
tick(struct fixture *f)
{
	require(f, ++f->ticks <= TURNS, "logical turn bound (lost wake/progress)");
	xtc_yield();
	check(f);
}

static void
wait_terminal(struct fixture *f, unsigned total)
{
	while (f->terminals != total)
		tick(f);
	check(f);
}

static void
full(struct fixture *f)
{
	uint64_t h = 0;
	require(f, xtc_batch_submit(f->batch, &f->req[11], 1, &h) == XTC_E_AGAIN,
	    "full admission accepted");
	require(f, h == 0, "rejected submission changed handle");
	event(f, 9, f->phase, 0, 0);
}

static unsigned
receive(struct fixture *f)
{
	void *msg = NULL;
	size_t size = 0;
	unsigned command;
	require(f, xtc_recv(&msg, &size, -1) == XTC_OK &&
	    size == sizeof(command), "command receive");
	memcpy(&command, msg, sizeof(command));
	xtc_free(msg);
	return command;
}

static void
owner(void *arg)
{
	struct fixture *f = arg;
	unsigned p, i;
	uint64_t h = 0;
	for (p = 1; p <= 3; ++p) {
		require(f, receive(f) == p, "command order");
		f->phase = p;
		event(f, 10, p, 0, 0);
		if (p == 1) {
			while (!f->req[0].blocked || !f->req[3].terminal)
				tick(f);
			/* 3,3,2 FCFS: the cheap third request cannot bypass second. */
			for (i = 0; i < 4; ++i)
				tick(f);
			require(f, f->req[1].calls == 0 && f->req[2].calls == 0,
			    "FCFS reservation bypass");
			resume(f, 0);
			wait_terminal(f, 4);
		} else if (p == 2) {
			/* With no live work, allow the real driver to park. */
			require(f, xtc_proc_sleep(1000 + (int64_t)(f->seed % 17)) == XTC_OK,
			    "virtual empty-park timer");
			submit(f, 4, 3, 1);
			submit(f, 5, 2, 1);
			submit(f, 6, 1, 0);
			submit(f, 7, 1, 1);
			full(f);
			/* The old slot has been reused; old identity must not touch it. */
			require(f, xtc_batch_cancel(f->batch, f->req[0].handle) == XTC_E_INVAL,
			    "stale handle cancelled successor");
			require(f, xtc_batch_resume(f->batch, f->req[0].handle) == XTC_E_INVAL,
			    "stale handle resumed successor");
			while (!f->req[4].blocked || !f->req[5].blocked)
				tick(f);
			require(f, f->req[6].calls == 0 && f->req[7].calls == 0,
			    "blocked members did not retain active cap");
			cancel(f, 6);
			cancel(f, 4);
			resume(f, 5);
			while (!f->req[7].blocked)
				tick(f);
			resume(f, 7);
			wait_terminal(f, 8);
			require(f, f->req[6].calls == 0, "cancelled waiting member ran");
		} else {
			submit(f, 8, 2, 1);
			submit(f, 9, 2, 1);
			while (!f->req[8].blocked || !f->req[9].blocked)
				tick(f);
			/* There is resource space but NO active slot. Submit only after
			 * both block: a cap mutant is caught without vector overflow. */
			submit(f, 10, 1, 0);
			require(f, xtc_batch_shutdown(f->batch, XTC_BATCH_DRAIN) == XTC_OK,
			    "drain close");
			for (i = 0; i < 4; ++i)
				tick(f);
			require(f, f->terminals == 8 && f->req[10].calls == 0,
			    "DRAIN discarded blocked work/active cap");
			for (i = 8; i <= 10; ++i)
				f->req[i].expected = XTC_E_ABORTED;
			require(f, xtc_batch_shutdown(f->batch, XTC_BATCH_CANCEL) == XTC_OK &&
			    xtc_batch_shutdown(f->batch, XTC_BATCH_DRAIN) == XTC_OK,
			    "cancel escalation/idempotence");
			require(f, xtc_batch_submit(f->batch, &f->req[11], 1, &h) == XTC_E_AGAIN,
			    "closed admission accepted");
			wait_terminal(f, 11);
		}
		require(f, xtc_send(f->sender, &p, sizeof(p)) == XTC_OK, "ack send");
	}
}

static void
sender(void *arg)
{
	struct fixture *f = arg;
	unsigned p;
	for (p = 1; p <= 3; ++p) {
		require(f, xtc_proc_sleep(100 + (int64_t)((f->seed >> p) % 101)) == XTC_OK,
		    "virtual command timer");
		require(f, xtc_send(f->owner, &p, sizeof(p)) == XTC_OK, "command send");
		require(f, receive(f) == p, "ack order");
	}
}

static void
run(uint64_t seed, struct trace *trace)
{
	struct fixture f = {0};
	xtc_batch_opts_t opts = {0};
	xtc_exec_t *exec = NULL;
	unsigned i;
	f.seed = seed;
	f.trace = trace;
	trace->used = 0;
	for (i = 0; i < NREQ; ++i) {
		f.req[i].id = i;
		f.req[i].left = 1 + (unsigned)((seed * (2 * i + 1) + i) % 7);
	}
	require(&f, xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &exec) == XTC_OK, "exec init");
	opts.size = sizeof(opts);
	opts.version = XTC_BATCH_VERSION;
	opts.capacity = CAPACITY;
	opts.max_active = ACTIVE;
	opts.resource_capacity = RESOURCES;
	opts.step = step;
	opts.complete = complete;
	opts.user = &f;
	require(&f, xtc_batch_create(xtc_exec_loop(exec, 0), &opts, &f.batch) == XTC_OK,
	    "batch create (enabled run mandatory)");
	submit(&f, 0, 3, 1);
	submit(&f, 1, 3, 0);
	submit(&f, 2, 2, 0);
	submit(&f, 3, 1, 0);
	full(&f);
	cancel(&f, 3);
	require(&f, xtc_proc_spawn(xtc_exec_loop(exec, 0), owner, &f, NULL,
	    &f.owner) == XTC_OK, "owner spawn");
	require(&f, xtc_proc_spawn(xtc_exec_loop(exec, 1), sender, &f, NULL,
	    &f.sender) == XTC_OK, "sender spawn");
	require(&f, xtc_sim_exec_run(exec, seed, STEPS) == XTC_OK,
	    "logical scheduler step budget/determinism guard");
	check(&f);
	require(&f, f.phase == 3 && f.accepted == 11 && f.terminals == 11 &&
	    f.completed == 5 && f.cancelled == 6, "final terminal conservation");
	require(&f, xtc_sim_check(exec) == XTC_OK, "sim structural invariants");
	require(&f, xtc_batch_destroy(f.batch) == XTC_OK, "driver did not exit");
	xtc_exec_destroy(exec);
}

/* --------------------------------------------------------------------------
 * Async-offload (FUTURE) sim scenario. A model loop runs an async batch; a
 * producer loop resolves each outstanding future after a seeded virtual sleep.
 * Variable-length completion, one cancel-in-flight, and a cancel-close
 * teardown of the remainder. Everything is virtual-time + seeded RNG, so the
 * event trace replays byte-identically. FENCE ops are driven by frun,
 * through xtc_sim_fd_ready_at. */
#define ANREQ 4
struct areq {
	uint64_t handle;
	unsigned id, left;
	int accepted, done_result, terminal, expect_abort;
};
struct afix {
	xtc_batch_t *batch;
	uint64_t seed;
	unsigned accepted, terminals, completed, cancelled;
	struct areq req[ANREQ];
	/* single outstanding op: the promise the producer resolves */
	xtc_promise_t *prom;
	xtc_future_t *fut;
	int cancel_target; /* id to cancel in flight once, else -1 */
	struct trace *trace;
};

static void
arequire(struct afix *f, int ok, const char *why)
{
	if (!ok) {
		fprintf(stderr, "FAIL: abatch seed=%" PRIu64 ": %s\n",
		    f->seed, why);
		exit(1);
	}
}

static void
aevent(struct afix *f, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{
	struct trace *t = f->trace;
	arequire(f, t->used + 4 <= TRACE_WORDS, "atrace capacity");
	t->words[t->used++] = k;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
	t->words[t->used++] = c;
}

static int
asubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct afix *f = user;
	struct areq *r;
	size_t i;
	arequire(f, n > 0 && n <= ACTIVE, "async vector cap");
	arequire(f, f->prom == NULL && f->fut == NULL, "one op at a time");
	if (xtc_future_create(&f->prom, &f->fut) != XTC_OK)
		return XTC_E_NOMEM;
	exec->kind = XTC_BATCH_EXEC_FUTURE;
	exec->future = f->fut;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		r->done_result = (--r->left == 0);
		aevent(f, 100, r->id, r->left, (uint64_t)r->done_result);
	}
	return XTC_OK;
}

static int
acollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct afix *f = user;
	struct areq *r;
	size_t i;
	aevent(f, 101, n, (uint64_t)(int64_t)exec_status, 0);
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		if (exec_status == XTC_BATCH_EXEC_OK && r->done_result)
			results[i].state = XTC_BATCH_DONE;
		else
			results[i].state = XTC_BATCH_CONTINUE;
	}
	/* The future is consumed by the engine; forget our handle to it. */
	f->fut = NULL;
	return XTC_OK;
}

static void
acomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct afix *f = user;
	struct areq *r = request;
	arequire(f, handle == r->handle, "async handle identity");
	arequire(f, !r->terminal, "async terminal twice");
	r->terminal = 1;
	f->terminals++;
	if (outcome == XTC_OK)
		f->completed++;
	else
		f->cancelled++;
	aevent(f, 102, r->id, handle, (uint64_t)(int64_t)outcome);
}

/* Producer: resolve each outstanding future after a seeded virtual delay,
 * cancelling one member in flight on the way. */
static void
aproducer(void *arg)
{
	struct afix *f = arg;
	int guard = 0;
	while (f->terminals < f->accepted) {
		arequire(f, ++guard < 100000, "async producer bound");
		if (f->prom != NULL) {
			int64_t d = 50 + (int64_t)((f->seed >> (guard % 13)) % 97);
			arequire(f, xtc_proc_sleep(d) == XTC_OK, "virtual delay");
			if (f->cancel_target >= 0) {
				if (!f->req[f->cancel_target].terminal) {
					arequire(f, xtc_batch_cancel(f->batch,
					    f->req[f->cancel_target].handle)
					    == XTC_OK, "async cancel");
					f->req[f->cancel_target].expect_abort = 1;
				}
				f->cancel_target = -1;
			}
			xtc_promise_set(f->prom, 0, XTC_OK);
			f->prom = NULL;
		} else
			xtc_yield();
	}
	arequire(f, xtc_batch_shutdown(f->batch, XTC_BATCH_DRAIN) == XTC_OK,
	    "async drain close");
}

static void
arun(uint64_t seed, struct trace *trace)
{
	struct afix f = {0};
	xtc_batch_async_opts_t o = {0};
	xtc_batch_async_stats_t as = { .size = sizeof(as),
		.version = XTC_BATCH_VERSION };
	xtc_exec_t *exec = NULL;
	xtc_pid_t pid;
	unsigned i;
	f.seed = seed;
	f.trace = trace;
	f.cancel_target = (int)(seed % ANREQ);
	trace->used = 0;
	for (i = 0; i < ANREQ; ++i) {
		f.req[i].id = i;
		f.req[i].left = 1 + (unsigned)((seed * (2 * i + 3) + i) % 4);
	}
	arequire(&f, xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &exec) == XTC_OK, "async exec init");
	o.size = sizeof(o);
	o.version = XTC_BATCH_VERSION;
	o.capacity = CAPACITY;
	o.max_active = ACTIVE;
	o.resource_capacity = RESOURCES;
	o.submit = asubmit;
	o.collect = acollect;
	o.complete = acomplete;
	o.user = &f;
	arequire(&f, xtc_batch_create_async(xtc_exec_loop(exec, 0), &o,
	    &f.batch) == XTC_OK, "async create");
	for (i = 0; i < ANREQ; ++i) {
		arequire(&f, xtc_batch_submit(f.batch, &f.req[i], 1,
		    &f.req[i].handle) == XTC_OK, "async submit");
		f.req[i].accepted = 1;
		f.accepted++;
	}
	/* Producer shares the batch loop: cancel/close are owner-loop
	 * mutations (cross-loop admission is S2). Promise resolution is
	 * thread-safe regardless. */
	arequire(&f, xtc_proc_spawn(xtc_exec_loop(exec, 0), aproducer, &f, NULL,
	    &pid) == XTC_OK, "async producer spawn");
	arequire(&f, xtc_sim_exec_run(exec, seed, STEPS) == XTC_OK,
	    "async step budget/determinism guard");
	arequire(&f, f.terminals == ANREQ && f.completed + f.cancelled == ANREQ,
	    "async terminal conservation");
	/* Each offload waits out the producer's virtual delay (>= 50 ns),
	 * which busy_ns, on the virtual clock, must account for. */
	arequire(&f,
	    xtc_batch_get_async_stats(f.batch, &as) == XTC_OK &&
	        as.busy_ns >= 50 * as.offloads,
	    "async busy_ns");
	aevent(&f, 103, as.busy_ns, as.idle_with_work_ns, as.offloads);
	for (i = 0; i < ANREQ; ++i)
		arequire(&f, f.req[i].terminal, "async member finalized");
	arequire(&f, xtc_sim_check(exec) == XTC_OK, "async sim invariants");
	arequire(&f, xtc_batch_destroy(f.batch) == XTC_OK, "async destroy");
	xtc_exec_destroy(exec);
}

/* --------------------------------------------------------------------------
 * Cross-loop admission (S2) sim scenario. A producer on a SIBLING loop feeds a
 * SYNC-step group on the model loop via xtc_batch_post at seeded virtual
 * times, and post_cancel's one member in-stream. req[0] is submitted first and
 * its handle handed (by message) to a canceller on the MODEL loop, a different
 * producer: its post_cancel must abort req[0] before it ever runs, whether
 * req[0] is still in the ring, held behind a full group, or waiting in a slot.
 * The group's capacity is smaller than the hand-in burst, so held hand-ins are
 * exercised on every seed. The ring/free-pool/handle counter read no clock and
 * no unseeded RNG, so the event trace replays byte-identically. */
#define MNREQ 5
struct mreq {
	uint64_t handle;
	unsigned id, left, ran;
	int terminal, expect_abort, aborted;
};
struct mfix {
	xtc_batch_t *batch;
	xtc_pid_t canceller;
	uint64_t seed;
	unsigned accepted, terminals, completed, cancelled;
	struct mreq req[MNREQ];
	int producer_done;
	struct trace *trace;
};

static void
mrequire(struct mfix *f, int ok, const char *why)
{
	if (!ok) {
		fprintf(stderr, "FAIL: mbatch seed=%" PRIu64 ": %s\n",
		    f->seed, why);
		exit(1);
	}
}

static void
mevent(struct mfix *f, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{
	struct trace *t = f->trace;
	mrequire(f, t->used + 4 <= TRACE_WORDS, "mtrace capacity");
	t->words[t->used++] = k;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
	t->words[t->used++] = c;
}

static int
msubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct mfix *f = user;
	struct mreq *r;
	size_t i;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		r->ran++;
		if (r->left > 0)
			r->left--;
		mevent(f, 200, r->id, r->left, 0);
	}
	return XTC_OK;
}

static int
mcollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct mfix *f = user;
	struct mreq *r;
	size_t i;
	(void)exec_status;
	(void)f;
	for (i = 0; i < n; ++i) {
		r = items[i].request;
		results[i].state = r->left == 0 ? XTC_BATCH_DONE :
		                                 XTC_BATCH_CONTINUE;
	}
	return XTC_OK;
}

static void
mcomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct mfix *f = user;
	struct mreq *r = request;
	mrequire(f, !r->terminal, "mt terminal twice");
	(void)handle;
	r->terminal = 1;
	r->aborted = outcome == XTC_E_ABORTED;
	f->terminals++;
	if (outcome == XTC_OK)
		f->completed++;
	else
		f->cancelled++;
	mevent(f, 202, r->id, (uint64_t)(int64_t)outcome, 0);
}

/* Producer on a sibling loop: xtc_batch_post each request after a seeded
 * virtual delay, post_cancel one member mid-stream. The engine stamps the
 * handle, so a handle is known immediately; the member joins at the next
 * boundary. */
static void
mproducer(void *arg)
{
	struct mfix *f = arg;
	unsigned i;
	/* req[0] is the cross-producer case: its handle goes to the canceller
	 * on the model loop. Pick the in-stream cancel from the rest so it
	 * never collides with req[0]. */
	int cancel_id = 1 + (int)(f->seed % (MNREQ - 1));
	for (i = 0; i < MNREQ; ++i) {
		int64_t d = 40 + (int64_t)((f->seed >> (i % 11)) % 73);
		uint64_t h = 0;
		int rc;
		/* Odd seeds: burst the first hand-ins back to back so they
		 * queue behind the full group (held). */
		if (i > 0 && (i > 2 || !(f->seed & 1)))
			mrequire(f, xtc_proc_sleep(d) == XTC_OK,
			    "mt virtual delay");
		for (;;) {
			rc = xtc_batch_post(f->batch, &f->req[i], 1, &h);
			if (rc == XTC_OK)
				break;
			mrequire(f, rc == XTC_E_AGAIN, "mt submit rc");
			xtc_yield();
		}
		f->req[i].handle = h;
		f->accepted++;
		mevent(f, 201, i, h, 0);
		if (i == 0)
			mrequire(f, xtc_send(f->canceller, &h, sizeof h) == XTC_OK,
			    "mt handle to canceller");
		if ((int)i == cancel_id) {
			mrequire(f,
			    xtc_batch_post_cancel(f->batch, h) == XTC_OK,
			    "mt cancel");
			f->req[i].expect_abort = 1;
		}
	}
	(void)xtc_atomic_store_i32(&f->producer_done, 1, xtc_mo_relaxed);
}

/* Canceller on the model loop: a different producer than the submitter. */
static void
mcanceller(void *arg)
{
	struct mfix *f = arg;
	void *msg = NULL;
	size_t size = 0;
	uint64_t h;
	mrequire(f, xtc_recv(&msg, &size, -1) == XTC_OK && size == sizeof h,
	    "mt canceller receive");
	memcpy(&h, msg, sizeof h);
	xtc_free(msg);
	mrequire(f, xtc_batch_post_cancel(f->batch, h) == XTC_OK,
	    "mt cross-producer cancel");
	mevent(f, 203, 0, h, 0);
}

/* Controller on the model loop: wait for every member to terminate then close
 * so the driver exits. */
static void
mcontroller(void *arg)
{
	struct mfix *f = arg;
	unsigned ticks = 0;
	while (f->terminals < MNREQ ||
	    !xtc_atomic_load_i32(&f->producer_done, xtc_mo_relaxed)) {
		/* A clean run needs a few dozen ticks; an accepted hand-in that
		 * never completes keeps this loop going forever. */
		mrequire(f, ++ticks <= 1000,
		    "mt accepted hand-in never completed");
		mrequire(f, xtc_proc_sleep(50) == XTC_OK, "mt controller tick");
	}
	mrequire(f, xtc_batch_shutdown(f->batch, XTC_BATCH_DRAIN) == XTC_OK,
	    "mt drain close");
}

static void
mrun(uint64_t seed, struct trace *trace)
{
	struct mfix f = {0};
	xtc_batch_async_opts_t o = {0};
	xtc_exec_t *exec = NULL;
	xtc_pid_t pid;
	unsigned i;
	f.seed = seed;
	f.trace = trace;
	trace->used = 0;
	for (i = 0; i < MNREQ; ++i) {
		f.req[i].id = i;
		f.req[i].left = 1 + (unsigned)((seed * (2 * i + 1) + i) % 3);
	}
	mrequire(&f, xtc_exec_create(&(xtc_exec_opts_t){
	    .size = sizeof(xtc_exec_opts_t), .n_loops = 2 }, &exec) == XTC_OK, "mt exec init");
	o.size = sizeof(o);
	o.version = XTC_BATCH_VERSION;
	o.capacity = ACTIVE;
	o.max_active = ACTIVE;
	o.resource_capacity = RESOURCES + 2;
	o.mt_queue_cap = 8;
	o.submit = msubmit;
	o.collect = mcollect;
	o.complete = mcomplete;
	o.user = &f;
	mrequire(&f, xtc_batch_create_async(xtc_exec_loop(exec, 0), &o,
	    &f.batch) == XTC_OK, "mt create");
	f.req[0].expect_abort = 1;
	/* req[0] blocks once it runs, so it can only finish by the cancel. */
	f.req[0].left = 1000000;
	mrequire(&f, xtc_proc_spawn(xtc_exec_loop(exec, 0), mcanceller, &f,
	    NULL, &f.canceller) == XTC_OK, "mt canceller spawn");
	mrequire(&f, xtc_proc_spawn(xtc_exec_loop(exec, 1), mproducer, &f, NULL,
	    &pid) == XTC_OK, "mt producer spawn");
	mrequire(&f, xtc_proc_spawn(xtc_exec_loop(exec, 0), mcontroller, &f,
	    NULL, &pid) == XTC_OK, "mt controller spawn");
	mrequire(&f, xtc_sim_exec_run(exec, seed, STEPS) == XTC_OK,
	    "mt step budget/determinism guard");
	mrequire(&f, f.terminals == MNREQ, "mt terminal conservation");
	mrequire(&f, f.completed + f.cancelled == MNREQ, "mt terminal split");
	/* req[0] was cancelled by another producer; it must end ABORTED. */
	mrequire(&f, f.req[0].terminal && f.req[0].aborted,
	    "mt cross-producer cancel lost");
	for (i = 0; i < MNREQ; ++i)
		mrequire(&f, f.req[i].terminal, "mt member finalized");
	mrequire(&f, xtc_sim_check(exec) == XTC_OK, "mt sim invariants");
	mrequire(&f, xtc_batch_destroy(f.batch) == XTC_OK, "mt destroy");
	xtc_exec_destroy(exec);
}

/* --------------------------------------------------------------------------
 * 2.2: a supervised engine that owns its group (run-time create), with a
 * growing charge and preemption.  A TRANSIENT engine child of a
 * supervisor on loop 0 creates an async SYNC group on the RUNNING loop,
 * with a 6-unit pool and 4 active slots.  Each member starts at charge 1
 * and grows by one unit per step it runs (to at most 3), the KV-cache
 * shape; when the pool is full, collect preempts another admitted member
 * and grows into its units in the same collect.  At a seeded step a
 * killer on loop 1 kills the engine; the supervisor restarts it, and the
 * new incarnation destroys the old group (its owner died, so it is
 * cancel-closed) and creates a new one, resubmitting every request the
 * old group aborted.  Every request ends XTC_OK in the end.
 *
 * Invariants:
 *   - reserved_units never exceeds the pool ("reservation over capacity");
 *   - preempt frees the units at once: the grow right after it succeeds
 *     ("preempt did not free the units");
 *   - head of line: a preempted member waits ahead of every member never
 *     admitted, so no member runs its first step while a preempted one
 *     is still waiting ("a waiting member was admitted ahead of a
 *     preempted one"), and at a boundary with a free active slot and a
 *     free unit every preempted member (charge 1) is admitted ("a
 *     preempted member was not readmitted with room free");
 *   - progress: a preempted member runs again within PREEMPT_BOUND group
 *     steps ("a preempted member was never readmitted");
 *   - a dead owner's group is closed: the new incarnation's destroy of it
 *     succeeds within OWNER_BOUND turns ("a dead owner's group was not
 *     closed").
 * The victim is never a member readmitted in the same collect, so an
 * application cannot starve one member by preempting it as it returns.
 */
#define ENREQ 6
#define EUNITS 6
#define EACTIVE 4
#define PREEMPT_BOUND 64
#define OWNER_BOUND 4000
struct ereq {
	uint64_t h, charge;
	int done, outcome, runs, need, gen, seen;
	long preempted_at;  /* group step of the preempt, or -1 */
	long readmitted_at; /* group step it came back, or -1 */
};
struct efix {
	uint64_t seed;
	xtc_exec_t *exec;
	xtc_supervisor_t *sup;
	xtc_batch_t *g;
	xtc_pid_t engine;
	struct ereq r[ENREQ];
	long steps, kill_step;
	int incarnations, kill_now, kills, done, preempts, regrows, finished;
	const char *bad;
	struct trace *trace;
};

static void
efail(struct efix *f, const char *why)
{
	if (f->bad == NULL)
		f->bad = why;
}

static void
eevent(struct efix *f, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{
	struct trace *t = f->trace;
	if (t->used + 4 > TRACE_WORDS) {
		efail(f, "etrace capacity");
		return;
	}
	t->words[t->used++] = k;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
	t->words[t->used++] = c;
}

static int
esubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	(void)items;
	(void)n;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	return XTC_OK;
}

static uint64_t
ereserved(struct efix *f)
{
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	if (xtc_batch_get_stats(f->g, &s) != XTC_OK)
		return 0;
	return s.reserved_units;
}

/* Grow items[i] by one unit; when the pool is full, preempt another
 * member of this vector (the youngest that did not just come back) and
 * grow into its units. */
static void
egrow(struct efix *f, const xtc_batch_item_t *items, size_t n, size_t i)
{
	struct ereq *q = items[i].request, *v;
	size_t j, victim = n;
	int rc;
	if (q->charge >= EUNITS / 2)
		return;
	rc = xtc_batch_recharge(f->g, q->h, q->charge + 1);
	if (rc == XTC_OK) {
		q->charge++;
		return;
	}
	if (rc != XTC_E_AGAIN) {
		efail(f, "recharge rc");
		return;
	}
	for (j = 0; j < n; ++j) {
		v = items[j].request;
		if (j != i && v->preempted_at < 0 &&
		    v->readmitted_at != f->steps &&
		    (victim == n || items[j].handle > items[victim].handle))
			victim = j;
	}
	if (victim == n)
		return;
	v = items[victim].request;
	if (xtc_batch_preempt(f->g, v->h) != XTC_OK) {
		efail(f, "preempt rc");
		return;
	}
	v->preempted_at = f->steps;
	v->charge = 1;
	if (xtc_batch_recharge(f->g, v->h, 1) != XTC_OK)
		efail(f, "recharge of a waiting member");
	f->preempts++;
	if (xtc_batch_recharge(f->g, q->h, q->charge + 1) != XTC_OK) {
		efail(f, "preempt did not free the units");
		return;
	}
	q->charge++;
	eevent(f, 300, (uint64_t)(q - f->r), (uint64_t)(v - f->r), q->charge);
}

static int
ein(const xtc_batch_item_t *items, size_t n, const struct ereq *q)
{
	size_t i;
	for (i = 0; i < n; ++i)
		if (items[i].request == q)
			return 1;
	return 0;
}

static int
ecollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct efix *f = user;
	struct ereq *q;
	uint64_t held;
	size_t i;
	int k;
	f->steps++;
	if (exec_status != XTC_BATCH_EXEC_OK)
		efail(f, "exec status");
	/* A first-time member admitted while a preempted one still waits
	 * outside this vector jumped the line. */
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		if (q->seen)
			continue;
		q->seen = 1;
		for (k = 0; k < ENREQ; ++k)
			if (f->r[k].preempted_at >= 0 &&
			    f->r[k].preempted_at < f->steps - 1 &&
			    !ein(items, n, &f->r[k]))
				efail(f,
				    "a waiting member was admitted ahead "
				    "of a preempted one");
	}
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		if (q->preempted_at >= 0) {
			q->preempted_at = -1;
			q->readmitted_at = f->steps;
			f->regrows++;
		}
	}
	/* Head of line, checked before this collect changes anything. */
	held = ereserved(f);
	for (k = 0; k < ENREQ; ++k)
		if (f->r[k].preempted_at >= 0 && n < EACTIVE &&
		    held + f->r[k].charge <= EUNITS)
			efail(f,
			    "a preempted member was not readmitted with "
			    "room free");
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		if (q->preempted_at >= 0)
			continue; /* preempted earlier in this collect */
		q->runs++;
		results[i].state =
		    q->runs >= q->need ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
		if (results[i].state == XTC_BATCH_CONTINUE)
			egrow(f, items, n, i);
	}
	if (ereserved(f) > EUNITS)
		efail(f, "reservation over capacity");
	for (k = 0; k < ENREQ; ++k)
		if (f->r[k].preempted_at >= 0 &&
		    f->steps - f->r[k].preempted_at > PREEMPT_BOUND)
			efail(f, "a preempted member was never readmitted");
	if (f->incarnations == 1 && f->steps == f->kill_step)
		f->kill_now = 1;
	eevent(f, 301, n, ereserved(f), (uint64_t)f->steps);
	return XTC_OK;
}

static void
ecomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct efix *f = user;
	struct ereq *q = request;
	(void)handle;
	q->outcome = outcome;
	q->preempted_at = -1;
	if (outcome == XTC_OK) {
		q->done = 1;
		f->done++;
	} else if (outcome != XTC_E_ABORTED)
		efail(f, "a member failed");
	eevent(f, 302, (uint64_t)(q - f->r), (uint64_t)(int64_t)outcome,
	    (uint64_t)q->gen);
}

/* Destroy f->g once its driver has ended; 0, or -1 after OWNER_BOUND. */
static int
edestroy(struct efix *f)
{
	int turns = 0;
	while (xtc_batch_destroy(f->g) == XTC_E_AGAIN) {
		if (++turns > OWNER_BOUND)
			return -1;
		xtc_yield();
	}
	f->g = NULL;
	return 0;
}

/* The supervised engine: destroy a dead incarnation's group, create its
 * own on the running loop, (re)submit what is not done, wait, close. */
static void
engine(void *arg)
{
	struct efix *f = arg;
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = ENREQ,
		.max_active = EACTIVE,
		.resource_capacity = EUNITS,
		.submit = esubmit,
		.collect = ecollect,
		.complete = ecomplete,
		.user = f };
	int i;
	f->engine = xtc_self();
	f->incarnations++;
	if (f->g != NULL && edestroy(f) != 0) {
		efail(f, "a dead owner's group was not closed");
		(void)xtc_sup_stop(f->sup);
		return;
	}
	if (xtc_batch_create_async(xtc_exec_loop(f->exec, 0), &o, &f->g) !=
	    XTC_OK) {
		efail(f, "run-time create");
		(void)xtc_sup_stop(f->sup);
		return;
	}
	for (i = 0; i < ENREQ; ++i) {
		if (f->r[i].done)
			continue;
		f->r[i].charge = 1;
		f->r[i].runs = 0;
		f->r[i].seen = 0;
		f->r[i].preempted_at = -1;
		f->r[i].readmitted_at = -1;
		f->r[i].gen = f->incarnations;
		if (xtc_batch_submit(f->g, &f->r[i], 1, &f->r[i].h) != XTC_OK)
			efail(f, "engine submit");
	}
	while (f->done < ENREQ && f->bad == NULL)
		(void)xtc_proc_sleep(100 * 1000);
	(void)xtc_batch_shutdown(f->g, XTC_BATCH_DRAIN);
	if (edestroy(f) != 0)
		efail(f, "the engine's own group did not finish");
	f->finished = 1;
	(void)xtc_sup_stop(f->sup);
}

/* Kills the first engine incarnation at the seeded step collect flags. */
static void
ekiller(void *arg)
{
	struct efix *f = arg;
	while (!f->kill_now && !f->finished)
		xtc_yield();
	if (f->kill_now && !f->finished && f->done < ENREQ) {
		f->kills++;
		(void)xtc_exit_pid(f->engine, 9);
	}
}

static int
erun(uint64_t seed, struct trace *trace, int *out_restarted)
{
	static struct efix f;
	xtc_sup_opts_t so = XTC_SUP_OPTS_INIT;
	xtc_child_spec_t kid = XTC_CHILD_SPEC_INIT;
	int i, rc;
	memset(&f, 0, sizeof f);
	f.seed = seed;
	f.trace = trace;
	trace->used = 0;
	f.kill_step = 2 + (long)(seed % 5);
	for (i = 0; i < ENREQ; ++i) {
		f.r[i].need = 3 + (int)((seed * (2 * (uint64_t)i + 5)) % 6);
		f.r[i].preempted_at = -1;
		f.r[i].readmitted_at = -1;
	}
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 2 },
	        &f.exec) != XTC_OK)
		return -1;
	kid.name = "engine";
	kid.fn = engine;
	kid.arg = &f;
	kid.policy = XTC_RESTART_TRANSIENT;
	so.max_restarts = 5;
	if (xtc_sup_start(xtc_exec_loop(f.exec, 0), &so, &kid, 1, &f.sup) !=
	    XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(f.exec, 1), ekiller, &f, NULL, NULL);
	rc = xtc_sim_exec_run(f.exec, seed, 4000000);
	if (f.bad == NULL && rc != XTC_OK)
		f.bad = "the run did not quiesce";
	if (f.bad == NULL && f.done != ENREQ)
		f.bad = "a request did not finish";
	if (f.bad == NULL && f.kills > 0 && f.incarnations < 2)
		f.bad = "the killed engine was not restarted";
	for (i = 0; f.bad == NULL && i < ENREQ; ++i)
		if (f.r[i].outcome != XTC_OK)
			f.bad = "a request ended without XTC_OK";
	if (f.sup != NULL)
		(void)xtc_sup_join(f.sup, 0);
	xtc_exec_destroy(f.exec);
	if (f.bad != NULL) {
		fprintf(stderr,
		    "FAIL: ebatch seed=%" PRIu64 " steps=%ld "
		    "incarnations=%d kills=%d preempts=%d: %s\n",
		    seed, f.steps, f.incarnations, f.kills, f.preempts, f.bad);
		return -1;
	}
	*out_restarted = f.incarnations >= 2;
	eevent(&f, 303, (uint64_t)f.preempts, (uint64_t)f.regrows,
	    (uint64_t)f.incarnations);
	return f.preempts;
}

/* --------------------------------------------------------------------------
 * 2.4: charge changes from another loop (xtc_batch_post_change), davros's
 * shape.  The group runs FUTURE ops on loop 0; a "device" proc on loop 1
 * plays the device thread: while an op is in flight it plans the next
 * step, growing each member it runs by one unit (to at most CMAX) and,
 * when the pool is full, preempting another member of the vector in the
 * same change vector ("preempt V, recharge V to 1, recharge A"), then
 * resolves the op after a seeded virtual delay.  The device keeps its own
 * model of every member's charge; the driver's callbacks check it.
 *
 * Invariants:
 *   - a growth the model says fits is never refused, and one it says does
 *     not is refused once ("a recharge after the preempt that made room
 *     was refused", "an unexpected recharge refusal");
 *   - at every collect the group's reservation is the sum of the charges
 *     of the vector members not preempted in it ("the group's reservation
 *     differs from the model"), and never above the pool;
 *   - a member runs exactly `need` steps ("a member ran after it was
 *     done"), every member ends XTC_OK once, and a preempted member runs
 *     again within CPREEMPT_BOUND ops.
 * Victims include members on their last step, so "DONE wins over a
 * preempt in flight" is exercised on most seeds. */
#define CNREQ 6
#define CUNITS 6
#define CACTIVE 4
#define CMAX 3
#define CPREEMPT_BOUND 64
struct creq {
	uint64_t h, charge;
	int need, runs, done, completions, inop, preempted, expect_refuse;
	long preempted_at;
};
struct cfix {
	uint64_t seed;
	xtc_batch_t *g;
	struct creq r[CNREQ];
	struct creq *vec[CACTIVE];
	size_t nvec;
	xtc_promise_t *prom;
	long ops;
	int done, preempts, refusals, finished;
	const char *bad;
	struct trace *trace;
};

static void
cfail(struct cfix *f, const char *why)
{
	if (f->bad == NULL)
		f->bad = why;
}

static void
cevent(struct cfix *f, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{
	struct trace *t = f->trace;
	if (t->used + 4 > TRACE_WORDS) {
		cfail(f, "ctrace capacity");
		return;
	}
	t->words[t->used++] = k;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
	t->words[t->used++] = c;
}

static int
csubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct cfix *f = user;
	xtc_future_t *fut = NULL;
	struct creq *q;
	size_t i;
	if (n > CACTIVE || f->prom != NULL) {
		cfail(f, "vector or op count");
		return XTC_E_INTERNAL;
	}
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		q->inop = 1;
		q->preempted = 0;
		q->preempted_at = -1;
		f->vec[i] = q;
	}
	f->nvec = n;
	if (xtc_future_create(&f->prom, &fut) != XTC_OK)
		return XTC_E_NOMEM;
	exec->kind = XTC_BATCH_EXEC_FUTURE;
	exec->future = fut;
	f->ops++;
	cevent(f, 400, n, (uint64_t)f->ops, 0);
	return XTC_OK;
}

static int
ccollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct cfix *f = user;
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	struct creq *q;
	uint64_t model = 0;
	size_t i;
	int k;
	if (exec_status != XTC_BATCH_EXEC_OK)
		cfail(f, "exec status");
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		if (!q->preempted)
			model += q->charge;
	}
	if (xtc_batch_get_stats(f->g, &s) != XTC_OK)
		cfail(f, "stats");
	if (s.reserved_units != model)
		cfail(f, "the group's reservation differs from the model");
	if (s.reserved_units > CUNITS)
		cfail(f, "reservation over capacity");
	for (i = 0; i < n; ++i) {
		q = items[i].request;
		q->inop = 0;
		if (++q->runs > q->need)
			cfail(f, "a member ran after it was done");
		results[i].state =
		    q->runs >= q->need ? XTC_BATCH_DONE : XTC_BATCH_CONTINUE;
	}
	for (k = 0; k < CNREQ; ++k)
		if (f->r[k].preempted_at >= 0 && !f->r[k].done &&
		    f->ops - f->r[k].preempted_at > CPREEMPT_BOUND)
			cfail(f, "a preempted member was never readmitted");
	cevent(f, 401, n, s.reserved_units, (uint64_t)f->ops);
	return XTC_OK;
}

static void
ccomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct cfix *f = user;
	struct creq *q = request;
	if (handle != q->h || ++q->completions != 1)
		cfail(f, "complete identity or count");
	if (outcome != XTC_OK)
		cfail(f, "a member failed");
	q->done = 1;
	q->preempted_at = -1;
	f->done++;
	cevent(f, 402, (uint64_t)(q - f->r), (uint64_t)(int64_t)outcome,
	    (uint64_t)q->runs);
}

static void
crefused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	struct cfix *f = user;
	struct creq *q = request;
	(void)handle;
	f->refusals++;
	if (q->expect_refuse) {
		q->expect_refuse = 0;
		if (kept != q->charge)
			cfail(f, "a refusal changed the charge");
	} else if (q->preempted_at >= 0 || f->preempts > 0)
		cfail(f,
		    "a recharge after the preempt that made room was "
		    "refused");
	else
		cfail(f, "an unexpected recharge refusal");
	cevent(f, 403, (uint64_t)(q - f->r), want, kept);
}

/* Plan one step while the op runs: grow each member of the vector by one
 * unit, preempting another member of the vector when the pool is full. */
static void
cplan(struct cfix *f)
{
	xtc_batch_change_t v[3];
	struct creq *a, *w;
	uint64_t held = 0;
	size_t i, j, victim, nv;
	for (i = 0; i < f->nvec; ++i)
		if (!f->vec[i]->preempted)
			held += f->vec[i]->charge;
	for (i = 0; i < f->nvec; ++i) {
		a = f->vec[(i + f->seed) % f->nvec];
		if (a->preempted || a->charge >= CMAX)
			continue;
		nv = 0;
		if (held == CUNITS) {
			/* The youngest other member, on most seeds also one
			 * on its last step. */
			victim = f->nvec;
			for (j = 0; j < f->nvec; ++j) {
				w = f->vec[j];
				if (w == a || w->preempted)
					continue;
				if (victim == f->nvec ||
				    w->h > f->vec[victim]->h)
					victim = j;
			}
			if (victim == f->nvec ||
			    ((f->seed >> (f->ops % 7)) & 3) == 0) {
				/* No victim, or this seed's turn to ask for a
				 * growth that cannot fit. */
				a->expect_refuse = 1;
				v[0] = (xtc_batch_change_t) {
					XTC_BATCH_CHANGE_RECHARGE, a->h,
					a->charge + 1
				};
				if (xtc_batch_post_change(f->g, v, 1) != XTC_OK)
					cfail(f, "post_change rc");
				continue;
			}
			w = f->vec[victim];
			v[nv++] =
			    (xtc_batch_change_t) { XTC_BATCH_CHANGE_PREEMPT,
				    w->h, 0 };
			v[nv++] =
			    (xtc_batch_change_t) { XTC_BATCH_CHANGE_RECHARGE,
				    w->h, 1 };
			held -= w->charge;
			w->charge = 1;
			w->preempted = 1;
			w->preempted_at = f->ops;
			f->preempts++;
			cevent(f, 404, (uint64_t)(w - f->r),
			    (uint64_t)(a - f->r), (uint64_t)f->ops);
		}
		v[nv++] = (xtc_batch_change_t) { XTC_BATCH_CHANGE_RECHARGE,
			a->h, a->charge + 1 };
		if (xtc_batch_post_change(f->g, v, nv) != XTC_OK)
			cfail(f, "post_change rc");
		a->charge++;
		held++;
	}
}

/* The device: plan while each op runs, then resolve it. */
static void
cdevice(void *arg)
{
	struct cfix *f = arg;
	xtc_promise_t *p;
	long guard = 0;
	while (f->done < CNREQ && f->bad == NULL) {
		if (++guard > 200000) {
			cfail(f, "device bound");
			break;
		}
		if (f->prom == NULL) {
			xtc_yield();
			continue;
		}
		cplan(f);
		(void)xtc_proc_sleep(
		    20 + (int64_t)((f->seed >> (f->ops % 11)) % 50));
		p = f->prom;
		f->prom = NULL;
		(void)xtc_promise_set(p, 0, XTC_OK);
	}
	f->finished = 1;
}

/* Owner on loop 0: close once every member is done. */
static void
cowner(void *arg)
{
	struct cfix *f = arg;
	while (!f->finished)
		(void)xtc_proc_sleep(100);
	(void)xtc_batch_shutdown(f->g, XTC_BATCH_CANCEL);
}

static int
crun(uint64_t seed, struct trace *trace)
{
	static struct cfix f;
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = CNREQ,
		.max_active = CACTIVE,
		.resource_capacity = CUNITS,
		.mt_queue_cap = 8,
		.submit = csubmit,
		.collect = ccollect,
		.complete = ccomplete,
		.charge_refused = crefused,
		.user = &f };
	xtc_exec_t *exec = NULL;
	int i, rc;
	memset(&f, 0, sizeof f);
	f.seed = seed;
	f.trace = trace;
	trace->used = 0;
	for (i = 0; i < CNREQ; ++i) {
		f.r[i].need = 2 + (int)((seed * (2 * (uint64_t)i + 7)) % 6);
		f.r[i].charge = 1;
		f.r[i].preempted_at = -1;
	}
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 2 },
	        &exec) != XTC_OK ||
	    xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &f.g) != XTC_OK)
		return -1;
	for (i = 0; i < CNREQ; ++i)
		if (xtc_batch_submit(f.g, &f.r[i], 1, &f.r[i].h) != XTC_OK)
			cfail(&f, "submit");
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 1), cdevice, &f, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 0), cowner, &f, NULL, NULL);
	rc = xtc_sim_exec_run(exec, seed, 4000000);
	if (f.bad == NULL && rc != XTC_OK)
		f.bad = "the run did not quiesce";
	if (f.bad == NULL && f.done != CNREQ)
		f.bad = "a request did not finish";
	for (i = 0; f.bad == NULL && i < CNREQ; ++i)
		if (f.r[i].runs != f.r[i].need || f.r[i].completions != 1)
			f.bad = "a member did not run exactly its steps";
	if (f.bad == NULL && xtc_batch_destroy(f.g) != XTC_OK)
		f.bad = "destroy";
	xtc_exec_destroy(exec);
	if (f.bad != NULL) {
		fprintf(stderr,
		    "FAIL: cbatch seed=%" PRIu64 " ops=%ld preempts=%d "
		    "refusals=%d: %s\n",
		    seed, f.ops, f.preempts, f.refusals, f.bad);
		return -1;
	}
	cevent(&f, 405, (uint64_t)f.preempts, (uint64_t)f.refusals,
	    (uint64_t)f.ops);
	return f.preempts;
}

/* The idle-group case: no op outstanding, so a change must wake the
 * driver.  Pool 2: A (charge 2) runs once and stays BLOCKED; B (charge 2)
 * waits.  A device proc on loop 1 shrinks A and B to 1 with one change
 * vector; B must then run within WBOUND virtual ms, with nothing else to
 * wake the driver.  Then post_resume lets A finish. */
#define WBOUND 1000
struct wfix {
	xtc_batch_t *g;
	uint64_t ha, hb;
	int a_runs, b_runs, done, a_blocked;
	const char *bad;
};

static int
wsubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	(void)items;
	(void)n;
	(void)user;
	exec->kind = XTC_BATCH_EXEC_SYNC;
	return XTC_OK;
}

static int
wcollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct wfix *f = user;
	size_t i;
	(void)exec_status;
	for (i = 0; i < n; ++i) {
		if (items[i].handle == f->ha) {
			results[i].state = f->a_runs++ == 0 ?
			    XTC_BATCH_BLOCKED :
			    XTC_BATCH_DONE;
			f->a_blocked = 1;
		} else {
			f->b_runs++;
			results[i].state = XTC_BATCH_DONE;
		}
	}
	return XTC_OK;
}

static void
wcomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct wfix *f = user;
	(void)handle;
	(void)request;
	if (outcome != XTC_OK && f->bad == NULL)
		f->bad = "a member failed";
	f->done++;
}

static void
wrefused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	struct wfix *f = user;
	(void)handle;
	(void)request;
	(void)want;
	(void)kept;
	if (f->bad == NULL)
		f->bad = "an unexpected recharge refusal";
}

static void
wdevice(void *arg)
{
	struct wfix *f = arg;
	xtc_batch_change_t v[2] = {
		{ XTC_BATCH_CHANGE_RECHARGE, f->ha, 1 },
		{ XTC_BATCH_CHANGE_RECHARGE, f->hb, 1 },
	};
	int t;
	while (!f->a_blocked)
		(void)xtc_proc_sleep(1000);
	/* Let the driver park first. */
	(void)xtc_proc_sleep(1000 * 1000);
	if (xtc_batch_post_change(f->g, v, 2) != XTC_OK && f->bad == NULL)
		f->bad = "post_change rc";
	for (t = 0; f->b_runs == 0 && t < WBOUND; ++t)
		(void)xtc_proc_sleep(1000 * 1000);
	if (f->b_runs == 0 && f->bad == NULL)
		f->bad = "a post_recharge of a waiting member was never "
		    "applied";
	(void)xtc_batch_post_resume(f->g, f->ha);
}

static void
wowner(void *arg)
{
	struct wfix *f = arg;
	while (f->done < 2)
		(void)xtc_proc_sleep(1000 * 1000);
	(void)xtc_batch_shutdown(f->g, XTC_BATCH_DRAIN);
}

static int
wrun(uint64_t seed)
{
	struct wfix f = { 0 };
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 2,
		.max_active = 2,
		.resource_capacity = 2,
		.mt_queue_cap = 8, /* the 2-change vector leaves 6 free */
		.submit = wsubmit,
		.collect = wcollect,
		.complete = wcomplete,
		.charge_refused = wrefused,
		.user = &f };
	xtc_exec_t *exec = NULL;
	int rc;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 2 },
	        &exec) != XTC_OK ||
	    xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &f.g) !=
	        XTC_OK ||
	    xtc_batch_submit(f.g, NULL, 2, &f.ha) != XTC_OK ||
	    xtc_batch_submit(f.g, NULL, 2, &f.hb) != XTC_OK)
		return -1;
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 1), wdevice, &f, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 0), wowner, &f, NULL, NULL);
	rc = xtc_sim_exec_run(exec, seed, 4000000);
	if (f.bad == NULL && (rc != XTC_OK || f.done != 2 || f.b_runs != 1))
		f.bad = "the idle-group run did not finish";
	if (f.bad == NULL && xtc_batch_destroy(f.g) != XTC_OK)
		f.bad = "destroy";
	xtc_exec_destroy(exec);
	if (f.bad != NULL) {
		fprintf(stderr, "FAIL: cbatch seed=%" PRIu64 " idle: %s\n",
		    seed, f.bad);
		return -1;
	}
	return 0;
}

/* FENCE ops and a planner that retries on XTC_E_AGAIN (davros's shape on
 * a FENCE group).  The group runs FENCE ops on loop 0, each on a pipe the
 * test owns; a device proc on loop 1 plays the device thread that
 * completes each op: while the op runs it pushes changes, backing off
 * 1 virtual ms on each XTC_E_AGAIN, and only then schedules the fence
 * (xtc_sim_fd_ready_at).  Per op, a seeded mode:
 *   singles  FSINGLES one-change post_recharge calls, more than the
 *            control records: once they run out, a call gets through
 *            only if a change reaches the driver parked in its FENCE
 *            wait (xtc_proc_wait_fd, which a notify does not end);
 *   vector   one post_recharge (3 of 4 records free: no wake), then a
 *            vector of all 4: it gets through only if the refused call
 *            woke the driver to return the record;
 *   cancel   the singles, then a post_cancel of B (the control records
 *            are shared, so a starved pool starves the cancel too).
 * Then one last recharge of A to a seeded charge, pushed with no wake:
 * the drain before collect must apply it.
 * Invariants: no call stays refused for FBOUND backoffs ("a post_change
 * stayed refused while the op ran"); at each collect the reservation is
 * A's last charge plus B's ("the group's reservation at a FENCE collect
 * differs from the model"); A ends XTC_OK after its steps, B XTC_OK or,
 * after a cancel, XTC_E_ABORTED. */
#if defined(XTC_HAVE_ACCEL)
#define FSINGLES 9
#define FBOUND 1000
struct ffix {
	uint64_t seed;
	xtc_batch_t *g;
	uint64_t ha, hb, charge_a, charge_b;
	int fd[2], ops, collects, a_need, a_runs, cancelled, finished;
	int outcome_a, outcome_b;
	const char *bad;
	struct trace *trace;
};

static void
ffail(struct ffix *f, const char *why)
{
	if (f->bad == NULL)
		f->bad = why;
}

static void
fevent(struct ffix *f, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{
	struct trace *t = f->trace;
	if (t->used + 4 > TRACE_WORDS) {
		ffail(f, "ftrace capacity");
		return;
	}
	t->words[t->used++] = k;
	t->words[t->used++] = a;
	t->words[t->used++] = b;
	t->words[t->used++] = c;
}

static int
fsubmit(const xtc_batch_item_t *items, size_t n, void *user,
    xtc_batch_exec_t *exec)
{
	struct ffix *f = user;
	(void)items;
	/* The last op's fence is still readable: withdraw it. */
	(void)xtc_sim_fd_ready_at(f->fd[0], 0, 0);
	exec->kind = XTC_BATCH_EXEC_FENCE;
	exec->fence_fd = f->fd[0];
	f->ops++;
	fevent(f, 500, n, (uint64_t)f->ops, 0);
	return XTC_OK;
}

static int
fcollect(const xtc_batch_item_t *items, xtc_batch_result_t *results, size_t n,
    int exec_status, void *user)
{
	struct ffix *f = user;
	xtc_batch_stats_t s = { .size = sizeof(s),
		.version = XTC_BATCH_VERSION };
	uint64_t model = 0;
	size_t i;
	/* A cancelled B still holds its unit at this collect: it is
	 * released when the collect ends it. */
	for (i = 0; i < n; ++i)
		model += items[i].handle == f->ha ? f->charge_a : f->charge_b;
	if (exec_status != XTC_BATCH_EXEC_OK)
		ffail(f, "exec status");
	if (xtc_batch_get_stats(f->g, &s) != XTC_OK)
		ffail(f, "stats");
	if (s.reserved_units != model)
		ffail(f,
		    "the group's reservation at a FENCE collect differs "
		    "from the model");
	for (i = 0; i < n; ++i) {
		if (items[i].handle == f->ha)
			results[i].state = ++f->a_runs >= f->a_need ?
			    XTC_BATCH_DONE :
			    XTC_BATCH_CONTINUE;
		else
			results[i].state = f->a_runs >= f->a_need ?
			    XTC_BATCH_DONE :
			    XTC_BATCH_CONTINUE;
	}
	f->collects++;
	fevent(f, 501, n, s.reserved_units, (uint64_t)f->collects);
	return XTC_OK;
}

static void
fcomplete(uint64_t handle, void *request, int outcome, void *user)
{
	struct ffix *f = user;
	(void)request;
	if (handle == f->ha)
		f->outcome_a = outcome;
	else
		f->outcome_b = outcome;
	fevent(f, 502, handle == f->ha, (uint64_t)(int64_t)outcome, 0);
}

static void
frefused(uint64_t handle, void *request, uint64_t want, uint64_t kept,
    void *user)
{
	(void)handle;
	(void)request;
	(void)want;
	(void)kept;
	ffail(user, "an unexpected recharge refusal"); /* every growth fits */
}

/* Push one vector, backing off on XTC_E_AGAIN as a planner on the
 * device thread must: it cannot complete the op while it waits. */
static void
fpush(struct ffix *f, const xtc_batch_change_t *v, size_t n, int cancel)
{
	int rc, t;
	for (t = 0; t < FBOUND; ++t) {
		rc = cancel ? xtc_batch_post_cancel(f->g, f->hb) :
		              xtc_batch_post_change(f->g, v, n);
		if (rc == XTC_OK)
			return;
		if (rc != XTC_E_AGAIN) {
			ffail(f, "post_change rc");
			return;
		}
		(void)xtc_proc_sleep(1000 * 1000);
	}
	ffail(f, "a post_change stayed refused while the op ran");
}

/* One op's plan: the seeded mode, then the last, no-wake recharge. */
static void
fplan(struct ffix *f)
{
	xtc_batch_change_t v[4];
	int mode = (int)((f->seed >> (f->ops % 13)) % 3), i;
	for (i = 0; i < 4; ++i)
		v[i] = (xtc_batch_change_t) { XTC_BATCH_CHANGE_RECHARGE, f->ha,
			f->charge_a };
	if (mode == 1) {
		fpush(f, v, 1, 0);
		fpush(f, v, 4, 0);
	} else {
		for (i = 0; i < FSINGLES; ++i)
			fpush(f, v, 1, 0);
		if (mode == 2 && !f->cancelled) {
			fpush(f, NULL, 0, 1);
			f->cancelled = 1;
		}
	}
	/* Let the driver drain and return every record, so the last change
	 * is one the driver is not woken for. */
	(void)xtc_proc_sleep(1000 * 1000);
	f->charge_a = 1 + (f->seed + (uint64_t)f->ops) % 3;
	v[0].charge = f->charge_a;
	fpush(f, v, 1, 0);
	fevent(f, 503, (uint64_t)mode, f->charge_a, (uint64_t)f->ops);
}

static void
fdevice(void *arg)
{
	struct ffix *f = arg;
	int planned = 0;
	long guard = 0;
	while (f->outcome_a == 1 && f->bad == NULL) {
		if (++guard > 200000) {
			ffail(f, "device bound");
			break;
		}
		if (f->ops == planned || f->collects != planned) {
			(void)xtc_proc_sleep(100 * 1000);
			continue;
		}
		/* The op is in flight: let the driver park in its fence
		 * wait, plan, then complete the op. */
		(void)xtc_proc_sleep(
		    1000 * (int64_t)(1 + (f->seed >> (f->ops % 7)) % 5));
		fplan(f);
		planned = f->ops;
		(void)xtc_sim_fd_ready_at(f->fd[0],
		    xtc_clock_mono() + 1000 * 1000, XTC_IO_READABLE);
	}
	f->finished = 1;
}

static void
fowner(void *arg)
{
	struct ffix *f = arg;
	while (!f->finished)
		(void)xtc_proc_sleep(1000 * 1000);
	(void)xtc_batch_shutdown(f->g, XTC_BATCH_CANCEL);
}

static int
frun(uint64_t seed, struct trace *trace)
{
	static struct ffix f;
	xtc_batch_async_opts_t o = { .size = sizeof(o),
		.version = XTC_BATCH_VERSION,
		.capacity = 2,
		.max_active = 2,
		.resource_capacity = 4,
		.mt_queue_cap = 4,
		.submit = fsubmit,
		.collect = fcollect,
		.complete = fcomplete,
		.charge_refused = frefused,
		.user = &f };
	xtc_exec_t *exec = NULL;
	int rc;
	memset(&f, 0, sizeof f);
	f.seed = seed;
	f.trace = trace;
	trace->used = 0;
	f.charge_a = f.charge_b = 1;
	f.a_need = 3 + (int)(seed % 5);
	f.outcome_a = f.outcome_b = 1;
	if (pipe(f.fd) != 0)
		return -1;
	if (xtc_exec_create(&(xtc_exec_opts_t) { .size =
	                                             sizeof(xtc_exec_opts_t),
	                        .n_loops = 2 },
	        &exec) != XTC_OK ||
	    xtc_batch_create_async(xtc_exec_loop(exec, 0), &o, &f.g) !=
	        XTC_OK ||
	    xtc_batch_submit(f.g, NULL, 1, &f.ha) != XTC_OK ||
	    xtc_batch_submit(f.g, NULL, 1, &f.hb) != XTC_OK) {
		if (exec != NULL)
			xtc_exec_destroy(exec);
		(void)close(f.fd[0]);
		(void)close(f.fd[1]);
		return -1;
	}
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 1), fdevice, &f, NULL, NULL);
	(void)xtc_proc_spawn(xtc_exec_loop(exec, 0), fowner, &f, NULL, NULL);
	rc = xtc_sim_exec_run(exec, seed, 4000000);
	(void)xtc_sim_fd_ready_at(f.fd[0], 0, 0);
	if (f.bad == NULL && rc != XTC_OK)
		f.bad = "the FENCE run did not quiesce";
	if (f.bad == NULL && (f.outcome_a != XTC_OK || f.a_runs != f.a_need))
		f.bad = "A did not run exactly its steps";
	if (f.bad == NULL &&
	    f.outcome_b != (f.cancelled ? XTC_E_ABORTED : XTC_OK))
		f.bad = "B did not end as its cancel says";
	if (f.bad == NULL && xtc_batch_destroy(f.g) != XTC_OK)
		f.bad = "destroy";
	xtc_exec_destroy(exec);
	(void)close(f.fd[0]);
	(void)close(f.fd[1]);
	if (f.bad != NULL) {
		fprintf(stderr,
		    "FAIL: cbatch seed=%" PRIu64 " fence ops=%d: %s\n", seed,
		    f.ops, f.bad);
		return -1;
	}
	fevent(&f, 504, (uint64_t)f.ops, (uint64_t)f.cancelled, 0);
	return f.cancelled;
}
#else
/* No fence support on this platform (macOS): a FENCE op fails with
 * XTC_E_NOSYS, so there is nothing for the FENCE planner to run. */
static int
frun(uint64_t seed, struct trace *trace)
{
	(void)seed;
	trace->used = 0;
	return 0;
}
#endif

static uint64_t
number(const char *text)
{
	char *end;
	unsigned long long n;
	errno = 0;
	n = strtoull(text, &end, 0);
	if (errno || *text == '-' || *text == '\0' || *end != '\0') {
		fprintf(stderr, "invalid seed/count: %s\n", text);
		exit(2);
	}
	return (uint64_t)n;
}

int
main(int argc, char **argv)
{
	static struct trace first, replay;
	static struct trace afirst, areplay;
	static struct trace mfirst, mreplay;
	static struct trace efirst, ereplay;
	static struct trace cfirst, creplay;
	static struct trace ffirst, freplay;
	uint64_t base = 1, count = 64, i, epreempts = 0, erestarts = 0;
	uint64_t cpreempts = 0, fcancels = 0;
#if defined(XTC_HAVE_ACCEL)
	const int have_fence = 1;
#else
	const int have_fence = 0;
#endif
	int ep, er = 0, cp, fc;
	if (argc > 3) {
		fprintf(stderr, "usage: %s [base-seed [count]]\n", argv[0]);
		return 2;
	}
	if (argc > 1)
		base = number(argv[1]);
	if (argc > 2)
		count = number(argv[2]);
	if (count == 0 || count - 1 > UINT64_MAX - base)
		return 2;
	for (i = 0; i < count; ++i) {
		run(base + i, &first);
		run(base + i, &replay);
		if (first.used != replay.used || memcmp(first.words, replay.words,
		    first.used * sizeof(first.words[0])) != 0) {
			fprintf(stderr, "FAIL: batch seed=%" PRIu64 " event replay differs\n",
			    base + i);
			return 1;
		}
		arun(base + i, &afirst);
		arun(base + i, &areplay);
		if (afirst.used != areplay.used || memcmp(afirst.words,
		    areplay.words,
		    afirst.used * sizeof(afirst.words[0])) != 0) {
			fprintf(stderr, "FAIL: abatch seed=%" PRIu64
			    " event replay differs\n", base + i);
			return 1;
		}
		mrun(base + i, &mfirst);
		mrun(base + i, &mreplay);
		if (mfirst.used != mreplay.used || memcmp(mfirst.words,
		    mreplay.words,
		    mfirst.used * sizeof(mfirst.words[0])) != 0) {
			fprintf(stderr, "FAIL: mbatch seed=%" PRIu64
			    " event replay differs\n", base + i);
			return 1;
		}
		if ((ep = erun(base + i, &efirst, &er)) < 0 ||
		    erun(base + i, &ereplay, &er) != ep)
			return 1;
		if (efirst.used != ereplay.used ||
		    memcmp(efirst.words, ereplay.words,
		        efirst.used * sizeof(efirst.words[0])) != 0) {
			fprintf(stderr,
			    "FAIL: ebatch seed=%" PRIu64
			    " event replay differs\n",
			    base + i);
			return 1;
		}
		epreempts += (uint64_t)ep;
		erestarts += (uint64_t)er;
		if ((cp = crun(base + i, &cfirst)) < 0 ||
		    crun(base + i, &creplay) != cp)
			return 1;
		if (cfirst.used != creplay.used ||
		    memcmp(cfirst.words, creplay.words,
		        cfirst.used * sizeof(cfirst.words[0])) != 0) {
			fprintf(stderr,
			    "FAIL: cbatch seed=%" PRIu64
			    " event replay differs\n",
			    base + i);
			return 1;
		}
		cpreempts += (uint64_t)cp;
		if (wrun(base + i) != 0)
			return 1;
		if ((fc = frun(base + i, &ffirst)) < 0 ||
		    frun(base + i, &freplay) != fc)
			return 1;
		if (ffirst.used != freplay.used ||
		    memcmp(ffirst.words, freplay.words,
		        ffirst.used * sizeof(ffirst.words[0])) != 0) {
			fprintf(stderr,
			    "FAIL: cbatch seed=%" PRIu64
			    " fence event replay differs\n",
			    base + i);
			return 1;
		}
		fcancels += (uint64_t)fc;
	}
	/* The sweep must reach every path it is there to check (no fence
	 * cancels without fence support: see frun). */
	if (count >= 8 &&
	    (epreempts == 0 || erestarts == 0 || cpreempts == 0 ||
	        (have_fence && fcancels == 0))) {
		fprintf(stderr,
		    "FAIL: ebatch sweep reached preempts=%" PRIu64
		    " restarts=%" PRIu64 " cross-loop preempts=%" PRIu64
		    " fence cancels=%" PRIu64 "\n",
		    epreempts, erestarts, cpreempts, fcancels);
		return 1;
	}
	printf("OK: batch seeds=%" PRIu64 "..%" PRIu64
	       " replayed twice; real driver + async offload (FUTURE) + "
	       "cross-loop admission (mt), two-loop, bounded progress; "
	       "supervised engine: run-time group per incarnation, %" PRIu64
	       " restarts, %" PRIu64
	       " preempts; cross-loop charge changes: %" PRIu64 " preempts; "
	       "FENCE planner: %" PRIu64 " cancels\n",
	    base, base + count - 1, erestarts, epreempts, cpreempts, fcancels);
	return 0;
}
#endif
