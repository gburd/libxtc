/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/tnt/test_tnt_close.c
 *	An Isolate's I/O ends with its descriptor and with its slot.
 *
 *	A descriptor number is free for the next connection the moment it
 *	is closed, and a slot for the next Isolate the moment it is torn
 *	down.  Through 2026.12.31 neither waited for the operations still
 *	using it: a send in flight when the connection was closed went on
 *	to the next client that got the number (epoll; on io_uring that
 *	client's first recv failed with -EIO), and one in flight when its
 *	Isolate ended sent the slot's next occupant's memory.
 *
 *	Checked, each on a fresh runtime:
 *	  - SEND: a connection is closed with a send in flight whose peer
 *	    does not read.  The next connection gets its number, echoes one
 *	    message, and its client reads that echo and nothing else;
 *	  - DUPLEX: the same when the close comes from another Isolate of
 *	    the connection (a reader and a writer), on the same shard;
 *	  - RECV: a connection is closed with a recv in flight; the recv
 *	    completes -ECANCELED, before the close does and sooner than a
 *	    parked courier looks up by itself, and the handler answers it
 *	    with a second close, as an echo server does.  A
 *	    descriptor opened when the first close completes gets the
 *	    number, and the second close leaves it open;
 *	  - AFTER: the same with the recv staged after the close, in one
 *	    turn, when nothing else holds the close up;
 *	  - SLOT: an Isolate ends with an xtc_tnt_io_send of its own memory
 *	    in flight, in an arena of one slot.  Its successor starts, and
 *	    the peer reads only the first Isolate's bytes;
 *	  - STOP: a close staged in the turn that stops the system closes;
 *	  - HUB: one Isolate accepts and serves many connections, every
 *	    other one of which it closes at once, with nothing in flight
 *	    at any close.  Each client gets its echo or the end of its
 *	    connection, and no operation fails: one on a new connection
 *	    does not count as one on the last that had its number;
 *	  - MAIL: a message sent to the shard's procs, a courier in a recv
 *	    and the shard itself, ends no wait of theirs: the timers go
 *	    on, and the recv completes with the peer's byte;
 *	  - NOMEM: the allocation that an operation's start needs fails.
 *	    The call that stages it says so, and the same call then works;
 *	  - LATE: the system stops while a recv is under way (from the
 *	    allocation of its buffer).  Whether or not its completion is
 *	    still delivered, the buffer is freed;
 *	  - TIMERS: more timers than the completion ring holds fire at
 *	    once, and every one is delivered.
 *
 *	Plain main(), exit 0 = pass, 77 = tnt unsupported (Windows).
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_inspect.h"
#include "xtc_tnt.h"
#include "os_alloc.h"

#if defined(_WIN32)
int main(void) { return 77; }
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#define BIG      (4u << 20)   /* more than a socketpair's buffers */
#define PART     (1u << 20)   /* an Isolate's own send buffer */
#define NTIMERS  5000         /* past the ring's 4096 */
#define NHUB     16           /* HUB: clients a round */
#define ROUNDS   200
#define LATE_BUF 12344        /* LATE: a size nothing else allocates */
#define MS       1000000
#define T_BOOT   0
#define T_CONN   1
#define TAG_GO   (XTC_TNT_USER_TAG_BASE + 0)
#define TAG_LATE (XTC_TNT_USER_TAG_BASE + 1)
#define TAG_HOLD (XTC_TNT_USER_TAG_BASE + 2)
#define TAG_STOP (XTC_TNT_USER_TAG_BASE + 3)
#define TAG_SLOW (XTC_TNT_USER_TAG_BASE + 4)

enum { SEND, DUPLEX, RECV, AFTER, SLOT, STOP, HUB, MAIL, NOMEM,
	LATE, TIMERS, NCASES };
static const char *const names[] = { "SEND", "DUPLEX", "RECV", "AFTER",
	"SLOT", "STOP", "HUB", "MAIL", "NOMEM",
	"LATE", "TIMERS" };

static int g_case;
static uint64_t g_ctl;        /* the boot Isolate, once it ran */
static int g_near[2], g_far[2]; /* two connections: our end, its client's */
static int g_closed;          /* CLOSE_COMPLETEs seen */
static int g_canceled;        /* ops that ended with -ECANCELED */
static int g_canceled_first;  /* such an op was delivered before a close */
static int g_slow;            /* no close completed for 500 ms */
static int g_fired;
static int g_lsn;             /* HUB: its listener, and what it did */
static int g_accepted, g_served, g_failed;
static int g_ready;           /* the shard's side is done: the client may
                               * read what it wrote above */
static const char *g_fail;

typedef struct {
	int  nth;             /* the connection's or Isolate's number;
	                       * 2: DUPLEX's second Isolate of connection 0 */
	int  fd;
	char part[PART];
} conn_t;

static int
pair(int i)
{
	int sv[2];

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return -1;
	g_near[i] = sv[0];
	g_far[i] = sv[1];
	return fcntl(sv[0], F_SETFL, O_NONBLOCK);
}

static xtc_tnt_transition_t
conn_init(void *self, const void *args, size_t n)
{
	conn_t *c = xtc_tnt_self_as(conn_t, self);
	void *big = NULL;

	(void)n;
	c->nth = *(const int *)args;
	c->fd = g_near[c->nth == 1];
	if (c->nth == (g_case == DUPLEX ? 2 : 0))
		xtc_tnt_register_timer(50 * MS, TAG_GO);
	memset(c->part, c->nth == 0 ? 'A' : 'S', sizeof c->part);
	if (g_case == SLOT) {
		if (c->nth != 0) {
			xtc_atomic_store_i32(&g_ready, 1, xtc_mo_seq_cst);
			return XTC_TNT_TRANSITION_WAIT_MESSAGE;
		}
		(void)xtc_tnt_io_send(c->fd, c->part, sizeof c->part);
	} else if ((g_case == SEND || g_case == DUPLEX) && c->nth == 0) {
		big = xtc_malloc(BIG);
		memset(big, 'A', BIG);
		(void)xtc_tnt_io_send_owned(c->fd, big, BIG);
	} else if (g_case != AFTER && c->nth != 2) {
		(void)xtc_tnt_submit_recv(c->fd);
	}
	return XTC_TNT_TRANSITION_WAIT_IO;
}

/* The close of connection 0 completed: the next connection gets its
 * number, which is the lowest free one.  Otherwise g_ready stays 0. */
static void
next_conn(const conn_t *c)
{
	int nth = 1;

	if (pair(1) != 0 || g_near[1] != c->fd ||
	    (g_case != SEND && g_case != DUPLEX))
		return;
	(void)xtc_tnt_spawn(T_CONN, &nth, sizeof nth, NULL);
	xtc_atomic_store_i32(&g_ready, 1, xtc_mo_seq_cst);
}

static xtc_tnt_transition_t
conn_done_io(conn_t *c, xtc_tnt_message_t *msg)
{
	void *buf;

	if (msg->tag == XTC_TNT_IO_TAG_CLOSE_COMPLETE) {
		if (++g_closed == 1)
			next_conn(c);
		if (g_case != RECV && g_case != AFTER)
			return XTC_TNT_TRANSITION_DONE;
		/* Time for the second close, and for one too many. */
		if (g_closed == 1)
			xtc_tnt_register_timer(100 * MS, TAG_LATE);
		return XTC_TNT_TRANSITION_WAIT_IO;
	}
	if (msg->body.io.result == -ECANCELED) {
		g_canceled++;
		g_canceled_first |= g_closed == 0;
	}
	if (msg->body.io.result <= 0) {
		(void)xtc_tnt_submit_close(c->fd);
		return XTC_TNT_TRANSITION_WAIT_IO;
	}
	if (msg->tag == XTC_TNT_IO_TAG_RECV_COMPLETE) {
		buf = xtc_tnt_recv_take(msg);
		(void)xtc_tnt_io_send_owned(c->fd, buf,
		    (size_t)msg->body.io.result);
	} else {
		(void)xtc_tnt_submit_recv(c->fd);
	}
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
conn_handler(void *self, xtc_tnt_message_t *msg)
{
	conn_t *c = xtc_tnt_self_as(conn_t, self);
	int nth = 1;

	if (msg->tag == TAG_LATE) {
		xtc_atomic_store_i32(&g_ready, 1, xtc_mo_seq_cst);
		return XTC_TNT_TRANSITION_DONE;
	}
	if (msg->tag == TAG_SLOW) {
		g_slow |= g_closed == 0;
		return XTC_TNT_TRANSITION_WAIT_IO;
	}
	if (msg->tag != TAG_GO)
		return conn_done_io(c, msg);
	if (g_case == SLOT) {
		(void)xtc_tnt_spawn_on(0, T_CONN, &nth, sizeof nth);
		return XTC_TNT_TRANSITION_DONE;
	}
	(void)xtc_tnt_submit_close(c->fd);
	if (g_case == RECV)
		xtc_tnt_register_timer(500 * MS, TAG_SLOW);
	if (g_case == AFTER)
		(void)xtc_tnt_submit_recv(c->fd);
	if (g_case == STOP)
		xtc_tnt_stop();
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static int
wait_for(const int *flag, int want, int ms)
{
	while (xtc_atomic_load_i32((int *)flag, xtc_mo_seq_cst) < want &&
	    ms-- > 0)
		xtc_thrd_sleep_ns(MS);
	return ms > 0;
}

/* HUB: take the connections that wait, and refuse every other one. */
static void
hub_accept(void)
{
	int fd, i;

	for (i = 0; i < 4 && (fd = accept(g_lsn, NULL, NULL)) >= 0; i++) {
		(void)fcntl(fd, F_SETFL, O_NONBLOCK);
		if (g_accepted++ % 2 == 0)
			(void)xtc_tnt_submit_recv(fd);
		else
			(void)xtc_tnt_submit_close(fd);
	}
}

static xtc_tnt_transition_t
hub_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	xtc_tnt_register_timer(MS, TAG_GO);
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
hub_handler(void *self, xtc_tnt_message_t *msg)
{
	int fd = msg->body.io.fd;
	int32_t n = msg->body.io.result;

	(void)self;
	if (msg->tag == TAG_GO) {
		xtc_tnt_register_timer(MS, TAG_GO);
	} else if (msg->tag == XTC_TNT_IO_TAG_RECV_COMPLETE && n > 0) {
		(void)xtc_tnt_io_send_owned(fd, xtc_tnt_recv_take(msg),
		    (size_t)n);
	} else if (msg->tag != XTC_TNT_IO_TAG_CLOSE_COMPLETE) {
		g_served += n > 0;
		g_failed += n <= 0;
		(void)xtc_tnt_submit_close(fd);
	}
	hub_accept();
	return XTC_TNT_TRANSITION_WAIT_IO;
}

/* A listener on loopback, non-blocking. */
static int
hub_listen(struct sockaddr_in *sin)
{
	socklen_t len = sizeof *sin;

	memset(sin, 0, sizeof *sin);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((g_lsn = socket(AF_INET, SOCK_STREAM, 0)) < 0 ||
	    bind(g_lsn, (struct sockaddr *)sin, len) != 0 ||
	    getsockname(g_lsn, (struct sockaddr *)sin, &len) != 0 ||
	    fcntl(g_lsn, F_SETFL, O_NONBLOCK) != 0)
		return -1;
	return listen(g_lsn, NHUB);
}

/* One round of clients: each sends a byte, and reads it back or the end
 * of its connection. */
static const char *
hub_round(const struct sockaddr_in *sin)
{
	struct linger lg = { 1, 0 };   /* no TIME_WAIT */
	struct pollfd p[NHUB];
	const char *bad = NULL;
	char b;
	int i;

	for (i = 0; i < NHUB; i++) {
		p[i].fd = socket(AF_INET, SOCK_STREAM, 0);
		p[i].events = POLLIN;
		if (connect(p[i].fd, (const struct sockaddr *)sin,
		        sizeof *sin) != 0)
			return "a client could not connect";
		(void)setsockopt(p[i].fd, SOL_SOCKET, SO_LINGER, &lg,
		    sizeof lg);
		(void)send(p[i].fd, "B", 1, MSG_NOSIGNAL);
	}
	for (i = 0; i < NHUB; i++) {
		if (poll(&p[i], 1, bad == NULL ? 5000 : 0) <= 0)
			bad = "a client had no answer and no end";
		else if (read(p[i].fd, &b, 1) == 1 && b != 'B')
			bad = "a client read another's byte";
		(void)close(p[i].fd);
	}
	return bad;
}

static const char *
hub_client(void)
{
	struct sockaddr_in sin;
	const char *bad = NULL;
	int i, hub = 0;

	if (hub_listen(&sin) != 0)
		return "the listener";
	(void)xtc_tnt_spawn_on(0, T_CONN, &hub, sizeof hub);
	for (i = 0; i < ROUNDS && bad == NULL; i++)
		bad = hub_round(&sin);
	return bad;
}

/* The allocator.  NOMEM: the next allocation of a thread fails once that
 * thread has set tl_fail.  LATE: that of the recv buffer stops the
 * system, and the free of it is noted. */
static struct __os_alloc_hook g_down;
static _Thread_local int tl_fail;
static void *g_late;
static int g_late_freed;

static int
fails(void)
{
	return tl_fail && tl_fail-- > 0;
}

static void *
c_malloc(size_t n)
{
	void *p = fails() ? NULL : g_down.malloc(n);

	if (n == LATE_BUF) {
		xtc_atomic_store_ptr(&g_late, p, xtc_mo_seq_cst);
		xtc_tnt_stop();
	}
	return p;
}

static void
c_free(void *q)
{
	if (q != NULL && q == xtc_atomic_load_ptr(&g_late, xtc_mo_seq_cst))
		xtc_atomic_store_i32(&g_late_freed, 1, xtc_mo_seq_cst);
	g_down.free(q);
}

static void *c_calloc(size_t k, size_t n)
{ return fails() ? NULL : g_down.calloc(k, n); }
static void *c_realloc(void *q, size_t n)
{ return fails() ? NULL : g_down.realloc(q, n); }
static void *c_aligned(size_t a, size_t n)
{ return fails() ? NULL : g_down.aligned(a, n); }

static xtc_tnt_transition_t
nomem_init(void *self, const void *args, size_t n)
{
	xtc_tnt_io_result_t r;

	(void)self; (void)args; (void)n;
	tl_fail = 1;
	r = xtc_tnt_submit_recv(g_near[0]);
	if (r != XTC_TNT_IO_OK)
		r = xtc_tnt_submit_recv(g_near[0]);
	g_failed = r != XTC_TNT_IO_OK;
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
nomem_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self;
	xtc_atomic_store_i32(&g_ready, msg->body.io.result, xtc_mo_seq_cst);
	return XTC_TNT_TRANSITION_DONE;
}

static const char *
nomem_client(void)
{
	(void)send(g_far[0], "B", 1, MSG_NOSIGNAL);
	return wait_for(&g_ready, 1, 2000) ? NULL :
	    "an operation was staged and never completed";
}

/* MAIL: a tick each ms, and one recv. */
static xtc_tnt_transition_t
mail_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	(void)xtc_tnt_submit_recv(g_near[0]);
	xtc_tnt_register_timer(MS, TAG_GO);
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
mail_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self;
	if (msg->tag == TAG_GO) {
		xtc_atomic_fetch_add_i32(&g_fired, 1, xtc_mo_seq_cst);
		xtc_tnt_register_timer(MS, TAG_GO);
	} else {
		xtc_atomic_store_i32(&g_ready, msg->body.io.result,
		    xtc_mo_seq_cst);
	}
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static int
mail_proc(const xtc_proc_info_t *pi, void *user)
{
	if (strcmp(pi->name, "tnt-io") == 0 ||
	    strcmp(pi->name, "tnt-shard") == 0)
		*(int *)user += xtc_send(pi->pid, "hi", 2) == XTC_OK;
	return 0;
}

static const char *
mail_client(void)
{
	int sent = 0;

	(void)wait_for(&g_fired, 20, 5000);
	(void)xtc_inspect_procs(mail_proc, &sent);
	if (sent != 2)
		return "the courier and the shard were not both found";
	if (!wait_for(&g_fired, xtc_atomic_load_i32(&g_fired,
	        xtc_mo_seq_cst) + 100, 5000)) {
		/* The shard never runs again, to stop or for anything. */
		printf("FAIL MAIL: a message to a proc of the shard stopped "
		    "it\n");
		_exit(1);
	}
	(void)send(g_far[0], "B", 1, MSG_NOSIGNAL);
	return wait_for(&g_ready, 1, 5000) ? NULL : "the recv was lost";
}

static xtc_tnt_transition_t
timer_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	xtc_tnt_register_timer(100 * MS, TAG_GO);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
timer_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self; (void)msg;
	xtc_atomic_fetch_add_i32(&g_fired, 1, xtc_mo_seq_cst);
	return XTC_TNT_TRANSITION_DONE;
}

static xtc_tnt_transition_t
boot_init(void *self, const void *args, size_t n)
{
	int i, nth = 0, closer = 2;

	(void)self; (void)args; (void)n;
	for (i = 0; i < (g_case == TIMERS ? NTIMERS : g_case != HUB); i++)
		(void)xtc_tnt_spawn(T_CONN, &nth, sizeof nth, NULL);
	if (g_case == DUPLEX)
		(void)xtc_tnt_spawn(T_CONN, &closer, sizeof closer, NULL);
	if (g_case == TIMERS)
		xtc_tnt_register_timer(MS, TAG_HOLD);
	xtc_atomic_store_u64(&g_ctl, xtc_tnt_self(), xtc_mo_seq_cst);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
boot_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self;
	/* Hold the loop until every timer is due, so that they all post
	 * before the shard takes a completion again. */
	if (msg->tag == TAG_HOLD)
		xtc_thrd_sleep_ns(200LL * MS);
	else
		xtc_tnt_stop();
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

/* Read fd until it has been quiet for `quiet` ms.  The bytes read, and
 * in *other those that are not `want`. */
static long
drain(int fd, int quiet, char want, long *other)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	static char buf[65536];
	long total = 0;
	ssize_t r, i;

	*other = 0;
	while (poll(&p, 1, quiet) > 0 && (r = read(fd, buf, sizeof buf)) > 0) {
		for (i = 0; i < r; i++)
			*other += buf[i] != want;
		total += r;
	}
	return total;
}

/* The client's side of each case. */
static const char *
client_run(void)
{
	long n, other;

	if (g_case < STOP && !wait_for(&g_ready, 1, 5000))
		return g_case == SLOT ?
		    "the spawn that waited for the slot was lost" :
		    "the close did not complete, or its number was not free";
	switch (g_case) {
	case SEND:
	case DUPLEX:
		if (send(g_far[1], "B", 1, MSG_NOSIGNAL) != 1)
			return "the next connection was closed";
		/* Longer than the 1 s after which a parked courier looks
		 * at its descriptor again: on epoll the stale send went on
		 * then. */
		n = drain(g_far[1], 1500, 'B', &other);
		printf("  %s: the next client read %ld bytes, %ld of them "
		    "not its echo\n", names[g_case], n, other);
		return n == 1 && other == 0 ? NULL :
		    "a closed connection's I/O reached the next one";
	case RECV:
	case AFTER:
		if (fcntl(g_near[1], F_GETFD) < 0 ||
		    fcntl(g_far[1], F_GETFD) < 0)
			return "a second close closed the next descriptor";
		if (g_slow)
			return "the recv waited for its courier's next look";
		return g_canceled == 1 && g_canceled_first && g_closed == 2 ?
		    NULL : "the recv did not end -ECANCELED before the close";
	case SLOT:
		n = drain(g_far[0], 300, 'A', &other);
		printf("  SLOT: the peer read %ld bytes, %ld of them the next "
		    "Isolate's\n", n, other);
		return n > 0 && other == 0 ? NULL :
		    "a send read the slot's next occupant";
	case TIMERS:
		(void)wait_for(&g_fired, NTIMERS, 5000);
		n = xtc_atomic_load_i32(&g_fired, xtc_mo_seq_cst);
		printf("  TIMERS: %ld of %d fired\n", n, NTIMERS);
		return n == NTIMERS ? NULL : "a timer was lost";
	case HUB:
		return hub_client();
	case MAIL:
		return mail_client();
	case LATE:
		(void)send(g_far[0], "B", 1, MSG_NOSIGNAL);
		return NULL;
	case NOMEM:
		return nomem_client();
	default:
		return NULL;
	}
}

static void *
client(void *arg)
{
	const char *f;
	int i;

	(void)arg;
	for (i = 0; xtc_atomic_load_u64(&g_ctl, xtc_mo_seq_cst) == 0 &&
	    i < 10000; i++)
		xtc_thrd_sleep_ns(MS);
	if ((f = client_run()) != NULL)
		g_fail = f;
	if (g_case != STOP && g_case != LATE)
		(void)xtc_tnt_send_from(XTC_TNT_HANDLE_NONE,
		    xtc_atomic_load_u64(&g_ctl, xtc_mo_seq_cst), TAG_STOP,
		    NULL, 0);
	return NULL;
}

static int
run_case(int which)
{
	xtc_tnt_type_t types[] = {
		{ T_BOOT, "boot", 1, 8, 0, 4, 1, boot_init, boot_handler },
		{ T_CONN, "conn", 3, sizeof(conn_t), 0, 4, 2, conn_init,
		  conn_handler },
	};
	xtc_tnt_spec_t spec = XTC_TNT_SPEC_INIT;
	pthread_t th;
	int rc;

	g_case = which;
	g_closed = g_canceled = g_canceled_first = g_fired = g_ready = 0;
	g_accepted = g_served = g_failed = g_slow = 0;
	g_fail = NULL;
	xtc_atomic_store_u64(&g_ctl, 0, xtc_mo_seq_cst);
	if (which == SLOT)
		types[1].slot_count = 1;
	if (which == TIMERS) {
		types[1].slot_count = NTIMERS;
		types[1].stride = 8;
		types[1].init_fn = timer_init;
		types[1].handler_fn = timer_handler;
	}
	if (which == HUB) {
		types[1].init_fn = hub_init;
		types[1].handler_fn = hub_handler;
	}
	if (which == MAIL) {
		types[1].init_fn = mail_init;
		types[1].handler_fn = mail_handler;
	}
	if (which == NOMEM) {
		types[1].init_fn = nomem_init;
		types[1].handler_fn = nomem_handler;
	}
	spec.name = names[which];
	spec.types = types;
	spec.n_types = 2;
	spec.shard_count = 1;
	spec.boot_type = T_BOOT;
	spec.recv_buf_size = 64;
	if (which == LATE)
		spec.recv_buf_size = LATE_BUF;
	if (pair(0) != 0 ||
	    pthread_create(&th, NULL, client, NULL) != 0) {
		printf("FAIL: setup\n");
		return 1;
	}
	rc = xtc_tnt_run(&spec);
	(void)pthread_join(th, NULL);
	if (which == STOP && fcntl(g_near[0], F_GETFD) >= 0)
		g_fail = "a close staged with the stop did not close";
	if (which == LATE && !xtc_atomic_load_i32(&g_late_freed,
	        xtc_mo_seq_cst))
		g_fail = "the buffer of a recv that the stop overtook leaked";
	if (which == HUB) {
		printf("  HUB: %d accepted, %d served, %d operations failed\n",
		    g_accepted, g_served, g_failed);
		if (g_fail == NULL && g_failed != 0)
			g_fail = "an operation on a new connection failed";
		(void)close(g_lsn);
	}
	if (which == SEND || which == DUPLEX || which == RECV ||
	    which == AFTER) {
		(void)close(g_near[1]);
		(void)close(g_far[1]);
	} else if (which != STOP) {
		(void)close(g_near[0]);
	}
	(void)close(g_far[0]);
	if (rc != XTC_OK || g_fail != NULL) {
		printf("FAIL %s: %s (rc=%d)\n", names[which],
		    g_fail != NULL ? g_fail : "run", rc);
		return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	struct __os_alloc_hook hook;
	int i, bad = 0;

	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	(void)__os_alloc_get_hook(&g_down);
	hook = g_down;
	hook.malloc = c_malloc;
	hook.free = c_free;
	hook.calloc = c_calloc;
	hook.realloc = c_realloc;
	hook.aligned = c_aligned;
	(void)__os_alloc_set_hook(&hook);
	for (i = 0; i < NCASES; i++)
		if (argc < 2 || strcmp(argv[1], names[i]) == 0)
			bad += run_case(i);
	if (bad == 0)
		printf("PASS: no operation outlives its descriptor or its "
		    "slot\n");
	return bad != 0;
}
#endif
