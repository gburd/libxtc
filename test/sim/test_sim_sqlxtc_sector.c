/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * Use of this source code is governed by the ISC License.
 *
 * SPDX-License-Identifier: ISC
 *
 * test/sim/test_sim_sqlxtc_sector.c
 *	DST: sqlxtc crash recovery under the out-of-order sector crash
 *	model.  test_sim_sqlxtc_reopen's harness (included), with the crash
 *	cut replaced: instead of keeping each log segment's frames up to the
 *	durable LSN (a prefix), the segment arms
 *	xtc_sim_io_sector_crash_enable with a survival rate drawn from its
 *	seed, and the crash keeps a seeded subset of the 512-byte sectors
 *	each file was written since its last fsync, each sector whole or
 *	not at all, and reverts the rest, as a power cut can leave a device.
 *	Every acknowledged commit must survive the reopen, or the open must
 *	refuse the store; a log silently shortened past an acknowledged
 *	commit is a DURABILITY failure.
 *
 *	The rows hold 1024-byte BLOBs, all zeros for an even key and an
 *	8-byte number then zeros (a zero-padded fixed-width record) for an
 *	odd one: the payloads whose log frames hold an all-zero sector, which
 *	the log reader's torn-tail rule cannot tell from a write that never
 *	reached the disk (docs/examples/sqlxtc.md, "The rule's limit").
 *
 *	A failing seed prints, before its corpus row, what the last crash
 *	did: each file it decided sectors of, reverted/dirty.
 *
 *	usage: test_sim_sqlxtc_sector [base [count]]   (default 1 6)
 */
#define SIM_SECTOR 1
#define SIM_PAD    1024
#define SIM_NAME   "crash recovery under the sector crash model"
#define SIM_TEST   "test_sim_sqlxtc_sector"
#include "test_sim_sqlxtc_reopen.c"
