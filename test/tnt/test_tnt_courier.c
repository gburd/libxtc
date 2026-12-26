/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * test/tnt/test_tnt_courier.c
 *	A shard reuses its I/O couriers, and lets the idle ones go.
 *
 *	Every staged recv, send, and close used to spawn a courier proc
 *	that exited after the one op.  A courier now waits for the shard's
 *	next op.  NCONN echo connections make NCONN ops in flight at once,
 *	more than the fiber stacks a thread keeps for reuse, which is where
 *	a proc per op also mapped and unmapped a stack for each.
 *
 *	Checked, with the couriers seen through xtc_inspect_procs (they are
 *	the procs named "tnt-io"):
 *	  - every echo arrives intact (an op never reaches a courier that
 *	    is running another);
 *	  - REUSE: over ROUNDS rounds the distinct courier pids stay under
 *	    2 * NCONN (a courier per op makes NCONN new ones a round);
 *	  - IDLE: once the connections close and the shard has nothing to
 *	    do, no courier is left;
 *	  - BUSY: the same on a shard that never parks (an Isolate that
 *	    yields on every tick keeps it running): the couriers its load
 *	    has stopped needing exit;
 *	  - a stop with idle couriers and couriers parked on their fds
 *	    frees them all (LeakSanitizer's to see, as in
 *	    test_tnt_timer_stop).
 *
 *	Plain main(), exit 0 = pass, 77 = tnt unsupported (Windows).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "xtc.h"
#include "xtc_inspect.h"
#include "xtc_tnt.h"

#if defined(_WIN32)
int main(void) { return 77; }
#else
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#define NCONN   96            /* past the 64 stacks a thread keeps */
#define ROUNDS  30
#define T_ECHO  0
#define T_SPIN  1
#define T_CTL   2
#define TAG_STOP (XTC_TNT_USER_TAG_BASE + 0)

static int g_cli[NCONN];
static uint64_t g_ctl;        /* the boot Isolate's handle, once it ran */
static int g_client_out;      /* the client made its last library call */
static int g_spin;            /* the spinner yields while this is set */
static int64_t g_spin_turns;
static const char *g_fail;

/* ---- the echo Isolate: recv, send the same block back, repeat ------ */
typedef struct { int fd; } echo_t;

static xtc_tnt_transition_t
echo_init(void *self, const void *args, size_t n)
{
	echo_t *e = xtc_tnt_self_as(echo_t, self);

	(void)n;
	e->fd = *(const int *)args;
	(void)xtc_tnt_submit_recv(e->fd);
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
echo_handler(void *self, xtc_tnt_message_t *msg)
{
	echo_t *e = xtc_tnt_self_as(echo_t, self);
	void *buf;

	switch (msg->tag) {
	case XTC_TNT_IO_TAG_RECV_COMPLETE:
		if (msg->body.io.result <= 0) {
			(void)xtc_tnt_submit_close(e->fd);
			return XTC_TNT_TRANSITION_WAIT_IO;
		}
		buf = xtc_tnt_recv_take(msg);
		(void)xtc_tnt_io_send_owned(e->fd, buf,
		    (size_t)msg->body.io.result);
		return XTC_TNT_TRANSITION_WAIT_IO;
	case XTC_TNT_IO_TAG_SEND_COMPLETE:
		(void)xtc_tnt_submit_recv(e->fd);
		return XTC_TNT_TRANSITION_WAIT_IO;
	default:
		return XTC_TNT_TRANSITION_DONE;
	}
}

/* ---- the spinner: READY on every tick while g_spin is set ---------- */
static xtc_tnt_transition_t
spin_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	return XTC_TNT_TRANSITION_YIELD;
}

static xtc_tnt_transition_t
spin_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self; (void)msg;
	if (!xtc_atomic_load_i32(&g_spin, xtc_mo_seq_cst))
		return XTC_TNT_TRANSITION_DONE;
	xtc_atomic_fetch_add_i64(&g_spin_turns, 1, xtc_mo_relaxed);
	return XTC_TNT_TRANSITION_YIELD;
}

/* ---- the boot Isolate: tells the client the runtime runs (the calls
 * the client makes are valid only then), and stops it once the client
 * has asked and is out of its last library call (polled each 1 ms): a
 * client still inside xtc_tnt_send_from or xtc_tnt_stop when xtc_tnt_run
 * returns would touch a runtime that is being freed. */
static xtc_tnt_transition_t
ctl_init(void *self, const void *args, size_t n)
{
	(void)self; (void)args; (void)n;
	xtc_atomic_store_u64(&g_ctl, xtc_tnt_self(), xtc_mo_seq_cst);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static xtc_tnt_transition_t
ctl_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self;
	if (msg->tag != TAG_STOP)
		return XTC_TNT_TRANSITION_WAIT_MESSAGE;
	if (xtc_atomic_load_i32(&g_client_out, xtc_mo_seq_cst))
		xtc_tnt_stop();
	else
		xtc_tnt_register_timer(1000 * 1000, TAG_STOP);
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static const xtc_tnt_type_t types[] = {
	{ T_ECHO, "echo", NCONN, sizeof(echo_t), 0, 4, NCONN, echo_init,
	  echo_handler },
	{ T_SPIN, "spin", 1, 8, 0, 4, 1, spin_init, spin_handler },
	{ T_CTL, "ctl", 1, 8, 0, 4, 1, ctl_init, ctl_handler },
};

/* ---- the couriers, as xtc_inspect_procs shows them ----------------- */
#define SEEN 8192             /* open addressing; a power of two */
static xtc_pid_t g_seen[SEEN];
static int g_distinct;

struct census { int live; };

static int
on_proc(const xtc_proc_info_t *pi, void *user)
{
	struct census *c = user;
	uint32_t h;

	if (strcmp(pi->name, "tnt-io") != 0)
		return 0;
	c->live++;
	h = (uint32_t)(pi->pid.gen * 0x9E3779B1u + pi->pid.local_id);
	for (h &= SEEN - 1; g_seen[h].gen != 0; h = (h + 1) & (SEEN - 1))
		if (xtc_pid_eq(g_seen[h], pi->pid))
			return 0;
	if (g_distinct < SEEN / 2) {
		g_seen[h] = pi->pid;
		g_distinct++;
	}
	return 0;
}

static int
couriers_live(void)
{
	struct census c = { 0 };

	(void)xtc_inspect_procs(on_proc, &c);
	return c.live;
}

/* Wait up to ms for exactly `want` couriers; the count it ended with. */
static int
couriers_settle(int want, int ms)
{
	int n;

	while ((n = couriers_live()) != want && ms-- > 0)
		xtc_thrd_sleep_ns(1000 * 1000);
	return n;
}

/* ---- the client thread --------------------------------------------- */

/* Connect n echo Isolates: socketpairs whose far ends go to shard 0. */
static int
conns_open(int n)
{
	int i, sv[2];

	for (i = 0; i < n; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
			return -1;
		g_cli[i] = sv[0];
		if (xtc_tnt_spawn_on(0, T_ECHO, &sv[1], sizeof sv[1]) !=
		    XTC_TNT_SPAWN_OK)
			return -1;
	}
	return 0;
}

static void
conns_close(int from, int n)
{
	int i;

	for (i = from; i < n; i++)
		(void)close(g_cli[i]);
}

/* One round: a message to each of n connections, then each echo. */
static int
round_trip(int n, int round)
{
	uint32_t out[4], in[4];
	int i;

	for (i = 0; i < n; i++) {
		out[0] = (uint32_t)i; out[1] = (uint32_t)round;
		out[2] = ~out[0]; out[3] = ~out[1];
		if (write(g_cli[i], out, sizeof out) != (ssize_t)sizeof out)
			return -1;
	}
	for (i = 0; i < n; i++) {
		out[0] = (uint32_t)i; out[1] = (uint32_t)round;
		out[2] = ~out[0]; out[3] = ~out[1];
		if (read(g_cli[i], in, sizeof in) != (ssize_t)sizeof in ||
		    memcmp(in, out, sizeof in) != 0)
			return -1;
	}
	return 0;
}

static const char *
client_run(void)
{
	int r;

	for (r = 0; xtc_atomic_load_u64(&g_ctl, xtc_mo_seq_cst) == 0; r++) {
		if (r == 10000)
			return "the runtime did not start";
		xtc_thrd_sleep_ns(1000 * 1000);
	}

	/* REUSE.  Between rounds every connection waits in a recv, so
	 * each has a courier parked on its fd: count them then. */
	if (conns_open(NCONN) != 0)
		return "could not connect the echo Isolates";
	for (r = 0; r < ROUNDS; r++) {
		if (round_trip(NCONN, r) != 0)
			return "an echo came back wrong";
		if (couriers_settle(NCONN, 10000) != NCONN)
			return "the connections' recvs did not settle";
	}
	printf("couriers: %d distinct over %d rounds of %d connections\n",
	    g_distinct, ROUNDS, NCONN);
	if (g_distinct > 2 * NCONN)
		return "REUSE: the shard spawned a courier per op";

	/* IDLE. */
	conns_close(0, NCONN);
	if ((r = couriers_settle(0, 10000)) != 0) {
		printf("couriers left on an idle shard: %d\n", r);
		return "IDLE: idle couriers outlived an idle shard";
	}

	/* BUSY: the spinner keeps the shard from ever parking. */
	xtc_atomic_store_i32(&g_spin, 1, xtc_mo_seq_cst);
	if (conns_open(NCONN) != 0 || round_trip(NCONN, ROUNDS) != 0 ||
	    xtc_tnt_spawn_on(0, T_SPIN, NULL, 0) != XTC_TNT_SPAWN_OK)
		return "could not set up the busy shard";
	conns_close(0, NCONN);
	r = couriers_settle(0, 30000);
	xtc_atomic_store_i32(&g_spin, 0, xtc_mo_seq_cst);
	if (r != 0) {
		printf("couriers left on a busy shard: %d\n", r);
		return "BUSY: idle couriers outlived their load";
	}
	if (xtc_atomic_load_i64(&g_spin_turns, xtc_mo_relaxed) < 1024)
		return "the spinner did not keep the shard busy";

	/* Stop with 4 couriers parked on their fds and the rest idle. */
	if (conns_open(8) != 0 || round_trip(8, 0) != 0)
		return "could not set up the stop";
	conns_close(4, 8);
	(void)couriers_settle(8, 1000);
	return NULL;
}

static void *
client(void *arg)
{
	(void)arg;
	g_fail = client_run();
	if (xtc_atomic_load_u64(&g_ctl, xtc_mo_seq_cst) == 0)
		xtc_tnt_stop();   /* never started: nothing to race */
	else
		(void)xtc_tnt_send_from(XTC_TNT_HANDLE_NONE,
		    xtc_atomic_load_u64(&g_ctl, xtc_mo_seq_cst), TAG_STOP,
		    NULL, 0);
	xtc_atomic_store_i32(&g_client_out, 1, xtc_mo_seq_cst);
	return NULL;
}

int
main(void)
{
	xtc_tnt_spec_t spec = XTC_TNT_SPEC_INIT;
	pthread_t th;
	int rc;

	spec.name = "courier";
	spec.types = types;
	spec.n_types = 3;
	spec.shard_count = 1;
	spec.boot_type = T_CTL;
	spec.recv_buf_size = 64;
	if (pthread_create(&th, NULL, client, NULL) != 0) {
		printf("FAIL: pthread_create\n");
		return 1;
	}
	rc = xtc_tnt_run(&spec);
	(void)pthread_join(th, NULL);
	conns_close(0, 4);
	if (rc != XTC_OK || g_fail != NULL) {
		printf("FAIL: %s (rc=%d)\n", g_fail != NULL ? g_fail : "run",
		    rc);
		return 1;
	}
	printf("PASS: couriers reused, idle ones released, all freed at "
	    "the stop\n");
	return 0;
}
#endif
