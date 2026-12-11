/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * test/tnt/test_tnt_courier_stop.c
 *	Stopping the runtime with a staged I/O op still in flight frees the
 *	op's argument block.
 *
 *	A staged I/O op runs in a courier fiber that parks on the fd with
 *	its argument block (48 bytes, and an xtc_tnt_io_send_owned buffer
 *	when there is one).  A runtime stopped while it waited freed the
 *	fiber with its loop and leaked the block.  The Isolate here stages
 *	a recv on a socketpair end nothing is ever written to, so the
 *	courier is parked on it at the stop.
 *
 *	Oracle: under LeakSanitizer (the sanitizer CI builds) the run exits
 *	clean; without one it checks only that the stop returns.  The leak
 *	itself is LSan's to see.
 */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "xtc.h"
#include "xtc_tnt.h"

#if defined(_WIN32)
int
main(void)
{
	printf("SKIP: xtc_tnt is POSIX-only\n");
	return 0;
}
#else

static atomic_int g_staged;
static int g_sv[2] = { -1, -1 };

typedef struct {
	int unused;
} recv_t;

static xtc_tnt_transition_t
recv_init(void *self, const void *a, size_t n)
{
	(void)self;
	(void)a;
	(void)n;
	/* A recv that never completes: nothing is written to g_sv[0]. */
	if (xtc_tnt_submit_recv(g_sv[0]) != XTC_TNT_IO_OK)
		return xtc_tnt_transition_to_crash(XTC_TNT_FAULT_INIT_FAILED);
	atomic_store(&g_staged, 1);
	xtc_tnt_stop();
	return XTC_TNT_TRANSITION_WAIT_IO;
}

static xtc_tnt_transition_t
recv_handler(void *self, xtc_tnt_message_t *msg)
{
	(void)self;
	(void)msg;
	return XTC_TNT_TRANSITION_WAIT_MESSAGE;
}

static const xtc_tnt_type_t types[] = {
	{ 0, "recv", 1, sizeof(recv_t), 0, 4, 1, recv_init, recv_handler },
};

int
main(void)
{
	xtc_tnt_spec_t spec;
	int rc;

	memset(&spec, 0, sizeof spec);
	spec.name = "courierstop";
	spec.types = types;
	spec.n_types = 1;
	spec.shard_count = 1;
	spec.boot_type = 0;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, g_sv) != 0) {
		printf("FAIL: socketpair\n");
		return 1;
	}
	rc = xtc_tnt_start(&spec);
	(void)close(g_sv[0]);
	(void)close(g_sv[1]);
	if (rc == XTC_E_NOSYS)
		return 77;
	if (rc != 0 || atomic_load(&g_staged) != 1) {
		printf("FAIL: rc=%d staged=%d\n", rc, atomic_load(&g_staged));
		return 1;
	}
	printf("PASS: a recv in flight at the stop, its courier's block "
	       "freed\n");
	return 0;
}
#endif
