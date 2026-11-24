/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_flush2.c
 *	DST: two nursery flushers and commits made while a flush is frozen.
 *	test_sim_sqlxtc_ckpt's tier (included through the reopen harness)
 *	with two flusher fibers on two loops, the smallest WAL segments
 *	(8 KiB), and a flush hook that, on a seeded coin, parks a flush for
 *	2-10 ms of virtual time once its delta is frozen.  Commits then land
 *	past its boundary while the log rolls under them, and the other
 *	flusher asks for a flush meanwhile.  The oracle is the reopen tier's
 *	(every acked op exact after any cut), plus: a flush never fails, as
 *	this tier injects no I/O fault.  It guards the WAL release (the flush
 *	boundary, not the WAL end: plant 112) and one flush at a time
 *	(XS_LK_FLUSH: plant 113).
 *
 *	usage: test_sim_sqlxtc_flush2 [base [count]]   (default 1 6)
 */
#define SIM_CKPT      1
#define SIM_FLUSH2    1
#define SIM_SEG_BYTES (8u << 10)
#define SIM_PAD       200
#define SIM_NAME      "two nursery flushers, commits during a frozen flush"
#define SIM_TEST      "test_sim_sqlxtc_flush2"
#include "test_sim_sqlxtc_reopen.c"
