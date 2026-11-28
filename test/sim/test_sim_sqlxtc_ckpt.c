/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_ckpt.c
 *	DST: the row log's nursery flush (xstore_rowlog_flush: freeze, run
 *	file, MANIFEST install, WAL release) while commits continue, with
 *	crash cuts landing in and after it.  test_sim_sqlxtc_reopen's harness
 *	(included) plus a flusher fiber that flushes back to back on the
 *	writer's loop while the lanes commit, over 64 KiB WAL segments that
 *	roll and are deleted below each flush boundary.  Buggify yields in
 *	the flush (rowlog.flush.*) let commits and the seeded crash land
 *	between the boundary, the freeze, the run write and the install.  The
 *	oracle is the reopen tier's: after any cut, recovery (the manifest's
 *	runs plus the nursery replayed from the WAL) must restore every acked
 *	op exactly.
 *
 *	usage: test_sim_sqlxtc_ckpt [base [count]]   (default 1 6)
 */
#define SIM_CKPT   1
#define SIM_PAD    200
#define SIM_NAME   "nursery flush under commits"
#define SIM_TEST   "test_sim_sqlxtc_ckpt"
#include "test_sim_sqlxtc_reopen.c"
