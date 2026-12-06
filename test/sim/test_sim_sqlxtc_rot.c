/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_rot.c
 *	DST: sqlxtc crash recovery when a durable log frame is damaged at
 *	rest.  test_sim_sqlxtc_sector's tier (the out-of-order sector crash,
 *	1024-byte zero and zero-padded BLOB rows, the fsync / fdatasync
 *	interposer it needs because the engine syncs some files outside
 *	xtc_aio), plus, after each crash, one bit flipped in one log frame
 *	the writer had fsync-confirmed (test_sim_sqlxtc_reopen.c, SIM_ROT,
 *	says how the frame and the bit are drawn).  The open must serve every
 *	acknowledged row or refuse the store: a log that ends silently at
 *	the damaged frame is a DURABILITY failure.  A refused open ends the
 *	seed.  The sweep reports how many flips landed in a frame whose
 *	extent holds an all-zero sector (the case the log reader's torn-tail
 *	rule cannot tell from a torn write) and how many did not.
 *
 *	On the log format of examples 8484024 (version 1) a flip in a frame
 *	with an all-zero sector reads as a torn tail; on version 2 a flip in
 *	the newest durable frame does, since nothing whole follows it (16
 *	of seeds 1..400 fail on examples 1acc648).  Version 3 reads a whole
 *	stamped frame that does not check as damage, and the tier's failing
 *	seeds are pinned in the corpus.
 *
 *	usage: test_sim_sqlxtc_rot [base [count]]   (default 1 6)
 */
#define SIM_ROT    1
#define SIM_NAME   "crash recovery with a durable frame damaged at rest"
#define SIM_TEST   "test_sim_sqlxtc_rot"
#include "test_sim_sqlxtc_sector.c"
