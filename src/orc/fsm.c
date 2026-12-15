/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/fsm.c
 *	L4 gen_statem: a finite state machine running as an xtc_proc.
 *	See src/inc/xtc_fsm.h for the contract.  The machine is a
 *	disciplined loop over xtc_recv that dispatches each event to the
 *	user event() callback for the current state and acts on the
 *	returned xtc_fsm_result_t: KEEP / NEXT (with enter() + postponed
 *	replay) / POSTPONE (stash + replay after the next NEXT) / STOP.
 *
 *	Wire format (byte 0 = kind), mirroring xtc_svr's minimal scheme:
 *	  'E' <pad> <payload>                    event (xtc_fsm_send)
 *	  'C' <pad> <reply_pid> <tag:4> <payload> call (xtc_fsm_call)
 *	  'S'                                    stop kick (xtc_fsm_stop)
 *	A call reply is a plain message to reply_pid:
 *	<payload><tag:4><FSM_REPLY_MAGIC:8>, which xtc_fsm_call receives
 *	selectively (by the magic) and correlates (by the tag).
 *
 *	Each header is padded to a multiple of XTC_MSG_ALIGN, so the payload
 *	event() sees starts as aligned as the received block itself (an
 *	allocator block: max_align_t).  The frames never leave the process,
 *	so their layout is free to change.
 */

#include "xtc_int.h"
#include "xtc_fsm.h"
#include "xtc_orc.h"
#include "xtc_sync.h"
#include "proc_int.h"      /* owner-qualified lookup/send for join/stop */
#include "loop_int.h"      /* __xtc_loop_may_wait: wait_init */
#include "xtc_dst_inject.h" /* planted bugs 229 and 243 */

#include <stdint.h>
#include <string.h>

/* An event frame: 'E', padding, the payload at FSM_EVENT_HDR. */
#define FSM_EVENT_HDR XTC_MSG_HDR(1)

/* A call frame: 'C', padding, <xtc_pid_t> <tag:4> ending at
 * FSM_CALL_HDR, then the payload. */
#define FSM_CALL_HDR XTC_MSG_HDR(1 + sizeof(xtc_pid_t) + 4)
#define FSM_CALL_PID (FSM_CALL_HDR - sizeof(xtc_pid_t) - 4)

/* A reply's trailer: <tag:4><FSM_REPLY_MAGIC:8>. */
#define FSM_REPLY_HDR 12
static const uint8_t FSM_REPLY_MAGIC[8] = {
	0xfe, 'x', 't', 'c', 'f', 's', 'm', 0xa5
};

/* A stashed (postponed) event: the raw decoded payload, replayed after
 * the next state transition.  Sync calls are NOT postponable (a caller
 * is blocked waiting) -- POSTPONE of a call replies XTC_E_AGAIN and is
 * not stashed; only async events postpone. */
struct fsm_postponed {
	struct fsm_postponed *next;
	size_t                len;
	/* payload bytes follow at FSM_PP_HDR */
};
#define FSM_PP_HDR XTC_MSG_HDR(sizeof(struct fsm_postponed))

struct xtc_fsm {
	/* Written by the machine's own fiber (fsm_entry) and by
	 * xtc_fsm_start, read from any thread (stop, join, pid). */
	xtc_atomic_pid_t      pid;
	xtc_loop_t *loop; /* owner (exact resolve; see __resolve_on) */
	int stop_requested;
	int                   joined;
	/* wait_init (2.2): signalled after the initial enter(), with its
	 * code in init_rc; NULL when nobody waits. */
	xtc_notify_t *started;
	int init_rc;
	int start_told; /* started has been signalled */
	/* A handle nobody will join (a failed or killed wait_init start):
	 * the machine's exit hook and __fsm_orphan each add one, and
	 * whichever comes second frees it. */
	int orphan;
};

/* svr.c: the synchronous-start wait. */
int __xtc_orc_start_wait(xtc_notify_t *, void (*)(void *), void *);

static void
__fsm_free(struct xtc_fsm *h)
{
	if (h->started != NULL)
		xtc_notify_destroy(h->started);
	__os_free(h);
}

/* A handle nobody will join: stop the machine, free the handle once the
 * machine has exited (now, or from its exit hook). */
static void
__fsm_orphan(void *arg)
{
	struct xtc_fsm *h = arg;
	(void)xtc_fsm_stop(h);
	if (xtc_atomic_fetch_add_i32(&h->orphan, 1, xtc_mo_acq_rel) == 1)
		__fsm_free(h);
}

/* Per-call reply handle handed to event(); the caller of xtc_fsm_call
 * blocks on a tagged recv, so reply just sends <tag><payload> back. */
struct xtc_fsm_call {
	xtc_pid_t reply_pid;
	uint32_t  reply_tag;
	int       replied;
};

/* The running machine's private state, owned by its proc fiber. */
struct fsm_run {
	xtc_fsm_callbacks_t cb;  /* the caller's callbacks, copied at start */
	void                      *state;
	int                        cur_state;
	struct xtc_fsm            *handle;   /* shared stop flag */
	struct fsm_postponed      *pq_head;
	struct fsm_postponed      *pq_tail;
	/* a pending state timeout deadline, or -1 if none */
	int64_t                    timeout_ns;   /* relative, armed per result */
	void *inflight;                          /* message being dispatched */
};

/* ---- postponed-event queue -------------------------------------- */

static int
fsm_postpone(struct fsm_run *r, const void *payload, size_t len)
{
	struct fsm_postponed *p;
	if (len > SIZE_MAX - FSM_PP_HDR ||
	    __os_malloc(FSM_PP_HDR + len, (void **)&p) != XTC_OK)
		return XTC_E_NOMEM;
	p->next = NULL;
	p->len = len;
	if (len > 0)
		memcpy((uint8_t *)p + FSM_PP_HDR, payload, len);
	if (r->pq_tail != NULL)
		r->pq_tail->next = p;
	else
		r->pq_head = p;
	r->pq_tail = p;
	return XTC_OK;
}

static void
fsm_pq_free(struct fsm_run *r)
{
	struct fsm_postponed *p, *n;
	for (p = r->pq_head; p != NULL; p = n) {
		n = p->next;
		__os_free(p);
	}
	r->pq_head = r->pq_tail = NULL;
}

/* ---- dispatch one decoded event to the callback ----------------- */

/*
 * Apply the result of an event() call.  Returns 1 to keep running,
 * 0 to stop.  On a NEXT transition runs enter() then replays the
 * postponed queue (oldest first) in the new state until it drains or
 * a replay itself transitions (which re-queues the remainder).
 */
static int
fsm_apply(struct fsm_run *r, xtc_fsm_result_t res, int *out_stop_reason);

static int
fsm_dispatch(struct fsm_run *r, const void *msg, size_t len,
             struct xtc_fsm_call *call, int *out_stop_reason)
{
	xtc_fsm_result_t res;

	res = r->cb.event(r->state, r->cur_state, msg, len, call);

	/* A sync call that is postponed cannot block the caller forever:
	 * reply XTC_E_AGAIN and drop it (do not stash). */
	if (res.action == XTC_FSM_POSTPONE && call != NULL) {
		if (!call->replied)
			(void)xtc_fsm_reply(call, NULL, 0);
		return 1;
	}
	if (res.action == XTC_FSM_POSTPONE) {
		(void)fsm_postpone(r, msg, len);
		r->timeout_ns = -1;   /* postpone does not arm a timeout */
		return 1;
	}
	return fsm_apply(r, res, out_stop_reason);
}

static int
fsm_apply(struct fsm_run *r, xtc_fsm_result_t res, int *out_stop_reason)
{
	switch (res.action) {
	case XTC_FSM_KEEP:
		r->timeout_ns = res.state_timeout_ns > 0 ? res.state_timeout_ns : -1;
		return 1;

	case XTC_FSM_STOP:
		*out_stop_reason = XTC_FSM_REASON_NORMAL;
		return 0;

	case XTC_FSM_NEXT: {
		int old = r->cur_state;
		struct fsm_postponed *replay, *p, *n;
		r->cur_state = res.next_state;
		if (r->cb.enter != NULL &&
		    r->cb.enter(r->state, old, r->cur_state) != XTC_OK) {
			*out_stop_reason = XTC_FSM_REASON_NORMAL;
			return 0;
		}
		r->timeout_ns = res.state_timeout_ns > 0 ? res.state_timeout_ns : -1;

		/* Replay postponed events (oldest first) in the new state.
		 * Detach the queue first: a replayed event may itself postpone
		 * (re-appending to the now-empty queue) or transition (which
		 * leaves the remaining detached events to be re-queued). */
		replay = r->pq_head;
		r->pq_head = r->pq_tail = NULL;
		for (p = replay; p != NULL; p = n) {
			n = p->next;
			{
				const void *pl = p->len > 0 ?
				    (const uint8_t *)p + FSM_PP_HDR : NULL;
				int keep = fsm_dispatch(r, pl, p->len, NULL,
				    out_stop_reason);
				__os_free(p);
				if (!keep) {
					/* stopped mid-replay: free the rest */
					for (p = n; p != NULL; p = n) {
						n = p->next;
						__os_free(p);
					}
					return 0;
				}
			}
		}
		return 1;
	}

	default:
		return 1;
	}
}

/* ---- the machine proc ------------------------------------------- */

/*
 * Free the machine's run state: an xtc_proc_at_exit hook, so it runs on
 * every exit of the machine's proc -- a stop, an event() that calls
 * xtc_exit_self, an xtc_exit_pid kill, a contained fault.  Until 2.2 it
 * ran inline after the event loop, which a kill or xtc_exit_self unwinds
 * past, so the run state (and any postponed events) leaked: LSan, 80
 * bytes per killed machine.  The same fix svr.c (1.55.1) and sup.c
 * (2.1.2) got.  It also frees the message being dispatched, as svr.c
 * does: an event() that calls xtc_exit_self leaves it in flight.
 */
static void
fsm_exited(void *arg)
{
	struct fsm_run *r = arg;
	struct xtc_fsm *h = r->handle;
	__os_free(r->inflight); /* an event() that exited mid-dispatch */
	fsm_pq_free(r);
	__os_free(r);
	if (h->started == NULL)
		return;
	/* Killed before enter() returned: a waiting xtc_fsm_start fails. */
	if (!h->start_told) {
		h->start_told = 1;
		h->init_rc = XTC_E_NOTFOUND;
		(void)xtc_notify_signal(h->started);
	}
	if (xtc_atomic_fetch_add_i32(&h->orphan, 1, xtc_mo_acq_rel) == 1)
		__fsm_free(h);
}

static void
fsm_entry(void *arg)
{
	struct fsm_run *r = arg;
	int stop_reason = XTC_FSM_REASON_NORMAL;
	int running = 1;
	int init_rc = XTC_OK;
	int hooked;

	xtc_atomic_pid_store(&r->handle->pid, xtc_self());
	hooked = (xtc_proc_at_exit(fsm_exited, r) == XTC_OK);

	/* Initial state entry: enter(initial, initial). */
	if (r->cb.enter != NULL) {
		init_rc = r->cb.enter(r->state, r->cur_state, r->cur_state);
		if (init_rc != XTC_OK)
			running = 0;
	}
	/* A waiting xtc_fsm_start returns now; on failure it orphans the
	 * handle, which stays valid until fsm_exited. */
	if (r->handle->started != NULL) {
		r->handle->start_told = 1;
		r->handle->init_rc = init_rc;
		(void)xtc_notify_signal(r->handle->started);
	}

	while (running &&
	    !xtc_atomic_load_i32(&r->handle->stop_requested, xtc_mo_acquire)) {
		void  *msg = NULL;
		size_t size = 0;
		int64_t to;
		int rc;
		uint8_t kind;

		/* Wait for an event.  If a state timeout is armed, bound the
		 * recv by it; on timeout deliver a synthetic state-timeout
		 * event (msg == NULL, len == 0). */
		to = r->timeout_ns > 0 ? r->timeout_ns : 100LL * 1000 * 1000;
		rc = xtc_recv(&msg, &size, to);
		if (rc == XTC_E_TIMEDOUT) {
			if (r->timeout_ns > 0) {
				/* state timeout fired */
				r->timeout_ns = -1;
				running = fsm_dispatch(r, NULL, 0, NULL, &stop_reason);
			}
			continue;
		}
		if (rc != XTC_OK)
			break;
		if (size == 0) { __os_free(msg); continue; }

		kind = ((uint8_t *)msg)[0];
		r->inflight = msg;

		if (size == 1 && kind == 'S') {   /* stop kick */
			r->inflight = NULL;
			__os_free(msg);
			break;
		}

		if (kind == 'E' && size >= FSM_EVENT_HDR) {
			const void *pl = size > FSM_EVENT_HDR ?
			    (uint8_t *)msg + FSM_EVENT_HDR : NULL;
			running = fsm_dispatch(r, pl, size - FSM_EVENT_HDR,
			    NULL, &stop_reason);
		} else if (kind == 'C' && size >= FSM_CALL_HDR) {
			struct xtc_fsm_call call;
			const void *pl;
			call.replied = 0;
			memcpy(&call.reply_pid, (uint8_t *)msg + FSM_CALL_PID,
			    sizeof call.reply_pid);
			memcpy(&call.reply_tag, (uint8_t *)msg + FSM_CALL_PID +
			    sizeof call.reply_pid, 4);
			pl = size > FSM_CALL_HDR ? (uint8_t *)msg + FSM_CALL_HDR
			    : NULL;
			running = fsm_dispatch(r, pl, size - FSM_CALL_HDR, &call,
			    &stop_reason);
			/* A call that the callback neither replied nor postponed
			 * gets an empty reply so the caller does not hang. */
			if (!call.replied)
				(void)xtc_fsm_reply(&call, NULL, 0);
		}
		/* An event, a call, or malformed: done with it. */
		r->inflight = NULL;
		__os_free(msg);
	}

	if (r->cb.terminate != NULL)
		r->cb.terminate(r->state, stop_reason);
	if (!hooked)
		fsm_exited(r);
	/* A failed initial enter() ends the machine with its code, so a
	 * monitor or supervisor sees why it never ran (xtc_fsm_start
	 * returned before enter() did). */
	if (init_rc != XTC_OK)
		(void)xtc_exit_self(init_rc);
}

/* ---- public API ------------------------------------------------- */

int
xtc_fsm_start(xtc_loop_t *loop, const xtc_fsm_callbacks_t *cb, void *state,
              int initial_state, const xtc_fsm_opts_t *opts,
              xtc_fsm_t **out)
{
	struct xtc_fsm *h;
	struct fsm_run *r;
	xtc_proc_opts_t pop;
	xtc_fsm_callbacks_t c;
	xtc_fsm_opts_t o = XTC_FSM_OPTS_INIT;
	xtc_pid_t pid;
	int rc;

	if (loop == NULL || cb == NULL || out == NULL)
		return XTC_E_INVAL;
	if ((rc = __xtc_sized_in(&c, NULL, sizeof c, cb, 0)) != XTC_OK)
		return rc;
	if (c.event == NULL)
		return XTC_E_INVAL;
	if (opts != NULL &&
	    (rc = __xtc_sized_in(&o, NULL, sizeof o, opts, 0)) != XTC_OK)
		return rc;
	if (o.wait_init && !__xtc_loop_may_wait(loop))
		return XTC_E_STATE; /* enter() could not run while we wait */

	if ((rc = __os_calloc(1, sizeof(*h), (void **)&h)) != XTC_OK)
		return rc;
	if ((rc = __os_calloc(1, sizeof(*r), (void **)&r)) != XTC_OK ||
	    (o.wait_init && (rc = xtc_notify_create(NULL, &h->started)) != XTC_OK)) {
		__os_free(r);
		__fsm_free(h);
		return rc;
	}
	xtc_atomic_store_i32(&h->stop_requested, 0, xtc_mo_relaxed);
	h->joined = 0;
	r->cb = c;
	r->state = state;
	r->cur_state = initial_state;
	r->handle = h;
	r->pq_head = r->pq_tail = NULL;
	r->timeout_ns = -1;

	memset(&pop, 0, sizeof pop);
	pop.size = sizeof pop;
	pop.name = o.name;
	pop.mailbox_cap = o.mailbox_cap;
	h->loop = loop;
	rc = xtc_proc_spawn(loop, fsm_entry, r, &pop, &pid);
	if (rc != XTC_OK) {
		__os_free(r);
		__fsm_free(h);
		return rc;
	}
	/* h->pid is set by fsm_entry via xtc_self(); the spawn out-pid is
	 * the same value and is available synchronously here. */
	xtc_atomic_pid_store(&h->pid, pid);
	if (o.wait_init) {
		if ((rc = __xtc_orc_start_wait(h->started, __fsm_orphan, h)) ==
		    XTC_OK)
			rc = h->init_rc;
		if (rc != XTC_OK) {
			__fsm_orphan(h);
			return rc;
		}
	}
	*out = h;
	return XTC_OK;
}

int
xtc_fsm_stop(xtc_fsm_t *fsm)
{
	uint8_t kick = 'S';
	xtc_pid_t pid;
	if (fsm == NULL) return XTC_E_INVAL;
	pid = xtc_atomic_pid_load(&fsm->pid);
	if (xtc_atomic_exchange_i32(&fsm->stop_requested, 1,
	        xtc_mo_acq_rel) == 0 &&
	    !xtc_pid_is_none(pid))
#if XTC_DST_BUG(XTC_DST_BUG_STOPKICKCAP)
		/* XTC_USER_SEND_OK: planted bug 243, the kick capped again. */
		(void)__xtc_send_on(fsm->loop, pid, &kick, 1);
#else
		/* XTC_CONTROL_BOUND: one per stop (only the first request
		 * kicks), so a machine at its cap still wakes from its recv
		 * poll now; a machine gone already has nothing to wake. */
		(void)__xtc_send_control(fsm->loop, pid, &kick, 1, NULL, 0);
#endif
	return XTC_OK;
}

int
xtc_fsm_join(xtc_fsm_t *fsm, int64_t timeout_ns)
{
	if (fsm == NULL) return XTC_E_INVAL;
	/* The proc frees `r` on exit; here we just wait until the proc is
	 * gone (its pid no longer resolves to a live proc), then free the
	 * handle.  Reuse xtc_exit_pid semantics via a bounded poll. */
	{
		int64_t waited = 0;
		const int64_t step = 1000LL * 1000;   /* 1ms */
		for (;;) {
			/* Owner-qualified: a pid-only scan matched an equal
			 * pid on another standalone loop. */
			if (!__xtc_proc_loop_contains(fsm->loop,
			    xtc_atomic_pid_load(&fsm->pid)))
				break;   /* gone */
			if (timeout_ns == 0)
				return XTC_E_AGAIN;
			if (timeout_ns > 0 && waited >= timeout_ns)
				return XTC_E_TIMEDOUT;
			/* Off a proc too: xtc_proc_sleep refuses a plain
			 * thread, and its result was ignored here, so the
			 * join spun and counted 1 ms per failed call. */
			(void)__xtc_fiber_sleep(step);
			waited += step;
		}
	}
	/* A wait_init machine's exit hook added its share: the handle is
	 * the joiner's to free. */
	__fsm_free(fsm);
	return XTC_OK;
}

xtc_pid_t
xtc_fsm_pid(const xtc_fsm_t *fsm)
{
	if (fsm == NULL) return XTC_PID_NONE;
	return xtc_atomic_pid_load(&fsm->pid);
}

int
xtc_fsm_send(xtc_pid_t target, const void *ev, size_t len)
{
	uint8_t *buf;
	int rc;
	if (len > 0 && ev == NULL) return XTC_E_INVAL;
	if (len > SIZE_MAX - FSM_EVENT_HDR) return XTC_E_INVAL;
	if (__os_malloc(len + FSM_EVENT_HDR, (void **)&buf) != XTC_OK)
		return XTC_E_NOMEM;
	memset(buf, 0, FSM_EVENT_HDR);
	buf[0] = 'E';
	if (len > 0) memcpy(buf + FSM_EVENT_HDR, ev, len);
	/* XTC_USER_SEND_OK: the caller's own event; a refusal is its
	 * XTC_E_AGAIN. */
	rc = xtc_send_owned(target, buf, len + FSM_EVENT_HDR); /* moved */
	if (rc != XTC_OK)
		__os_free(buf);
	return rc;
}

/* Any fsm reply (by its trailing magic); the tag is checked by the caller. */
static int
__fsm_is_reply(const void *data, size_t size)
{
	const uint8_t *p = data;
	if (size < FSM_REPLY_HDR)
		return 0;
	p += size - sizeof FSM_REPLY_MAGIC;
	return memcmp(p, FSM_REPLY_MAGIC, sizeof FSM_REPLY_MAGIC) == 0;
}

/* Any fsm reply, or the DOWN of this call's monitor of the machine (u:
 * the ref, NULL for replies only), the DOWN only when the library sent
 * it (sys). */
static int
__match_fsm_reply(const void *data, size_t size, int sys, void *u)
{
	xtc_down_info_t di = XTC_DOWN_INFO_INIT;
	if (__fsm_is_reply(data, size))
		return 1;
	return sys && u != NULL && size > 0 && *(const uint8_t *)data == 'D' &&
	    xtc_down_info(data, size, &di) == XTC_OK &&
	    di.ref == *(const uint64_t *)u;
}

static int __fsm_wait_reply(uint32_t tag, uint64_t mref, int64_t timeout_ns,
    void **out_reply, size_t *out_size);

int
xtc_fsm_call(xtc_pid_t target, const void *req, size_t req_size,
             void **out_reply, size_t *out_size, int64_t timeout_ns)
{
	static uint32_t g_tag = 1;
	uint8_t *buf;
	uint32_t tag;
	xtc_pid_t self;
	size_t msg_size;
	uint64_t mref = 0;
	int rc;

	if (req_size > 0 && req == NULL) return XTC_E_INVAL;
	if (req_size > SIZE_MAX - FSM_CALL_HDR) return XTC_E_INVAL;
	self = xtc_self();
	if (xtc_pid_is_none(self))
		return __XTC_CTX_REFUSED(XTC_E_STATE, "xtc_fsm_call", "PROC");

	tag = xtc_atomic_fetch_add_u32(&g_tag, 1, xtc_mo_relaxed);
	msg_size = FSM_CALL_HDR + req_size;
	if (__os_malloc(msg_size, (void **)&buf) != XTC_OK)
		return XTC_E_NOMEM;
	memset(buf, 0, FSM_CALL_HDR);
	buf[0] = 'C';
	memcpy(buf + FSM_CALL_PID, &self, sizeof self);
	memcpy(buf + FSM_CALL_PID + sizeof self, &tag, 4);
	if (req_size > 0) memcpy(buf + FSM_CALL_HDR, req, req_size);
	/* Monitor the machine for the call: its DOWN ends the wait (through
	 * 2.2 a machine that stopped mid-call left the caller waiting out
	 * its whole timeout, forever with -1). */
	if ((rc = xtc_monitor(target, &mref)) != XTC_OK) {
		__os_free(buf);
		return rc;
	}
	/* XTC_USER_SEND_OK: the caller's own request; a refusal is its
	 * XTC_E_AGAIN. */
	rc = xtc_send_owned(target, buf, msg_size);
	if (rc != XTC_OK) {
		__os_free(buf);
		(void)xtc_demonitor(mref, XTC_DEMONITOR_FLUSH);
		return rc;
	}
	rc = __fsm_wait_reply(tag, mref, timeout_ns, out_reply, out_size);
	(void)xtc_demonitor(mref, XTC_DEMONITOR_FLUSH);
	return rc;
}

/*
 * The reply wait of xtc_fsm_call: the reply tagged `tag`, or the
 * machine's DOWN (mref) -- then XTC_E_NOTFOUND, after one non-blocking
 * look for a reply queued ahead of it (per-pair order, which the
 * simulator keeps too: xtc_proc.h DELIVERY).
 */
static int
__fsm_wait_reply(uint32_t tag, uint64_t mref, int64_t timeout_ns,
    void **out_reply, size_t *out_size)
{
	int64_t deadline = 0;
	int rc, gone = 0;

	/*
	 * Wait for the reply with a selective receive, under ONE deadline.
	 * Until 2.1.2 this was a plain xtc_recv that freed every message
	 * that was not its reply (the caller's other mail, a monitor DOWN
	 * included).  A reply whose tag is not ours answers an earlier
	 * call that timed out, and is dropped.
	 */
	if (timeout_ns >= 0) {
		(void)__os_clock_mono(&deadline);
		deadline += timeout_ns;
	}
	for (;;) {
		void *rmsg = NULL;
		size_t rsize = 0;
		uint32_t rtag;
		int64_t to = -1, now = 0;
		if (timeout_ns >= 0) {
			(void)__os_clock_mono(&now);
			if (now >= deadline)
				return gone ? XTC_E_NOTFOUND :
				    timeout_ns == 0 ? XTC_E_AGAIN : XTC_E_TIMEDOUT;
			to = deadline - now;
		}
		if (gone)
			to = 0;
		rc = __xtc_recv_match_flag(__match_fsm_reply,
		    gone ? NULL : &mref, &rmsg, &rsize, to);
		if (rc == XTC_E_AGAIN && gone)
			return XTC_E_NOTFOUND;
		if (rc != XTC_OK)
			return rc; /* XTC_E_TIMEDOUT on timeout */
		if (!__fsm_is_reply(rmsg, rsize)) {
			__os_free(rmsg); /* the machine's DOWN */
			gone = 1;
			continue;
		}
		memcpy(&rtag, (uint8_t *)rmsg + rsize - FSM_REPLY_HDR, 4);
		if (rtag != tag) {
			__os_free(rmsg); /* a late reply: drop */
			continue;
		}
		/* Hand the received block over as is (no strip copy). */
		if (out_size != NULL)
			*out_size = rsize - FSM_REPLY_HDR;
		if (out_reply != NULL && rsize > FSM_REPLY_HDR) {
			*out_reply = rmsg;
			rmsg = NULL;
		} else if (out_reply != NULL) {
			*out_reply = NULL;
		}
		__os_free(rmsg);
		return XTC_OK;
	}
}

int
xtc_fsm_reply(xtc_fsm_call_t *call, const void *reply, size_t size)
{
	uint8_t *buf;
	size_t msg_size;
	int rc;

	if (call == NULL) return XTC_E_INVAL;
	if (call->replied) return XTC_E_INVAL;
	if (xtc_pid_is_none(call->reply_pid)) { call->replied = 1; return XTC_OK; }
	if (size > SIZE_MAX - FSM_REPLY_HDR)
		return XTC_E_INVAL;

	msg_size = FSM_REPLY_HDR + size;
	if (__os_malloc(msg_size, (void **)&buf) != XTC_OK) return XTC_E_NOMEM;
	if (size > 0) memcpy(buf, reply, size);
	memcpy(buf + size, &call->reply_tag, 4);   /* trailer: see fsm_call */
	memcpy(buf + size + 4, FSM_REPLY_MAGIC, sizeof FSM_REPLY_MAGIC);
#if XTC_DST_BUG(XTC_DST_BUG_REPLYCAP)
	/* XTC_USER_SEND_OK: planted bug 229, the reply capped again. */
	rc = xtc_send_owned(call->reply_pid, buf, msg_size);
#else
	/* XTC_CONTROL_BOUND: one per call; the caller waits for one at a
	 * time and drops a stale tag's reply as it waits. */
	rc = __xtc_send_control(NULL, call->reply_pid, buf, msg_size, buf, 0);
#endif
	if (rc != XTC_OK)
		__os_free(buf);
	call->replied = 1;
	return rc;
}
