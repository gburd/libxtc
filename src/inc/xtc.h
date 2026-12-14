/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 *
 * Use of this source code is governed by the ISC License,
 * a copy of which is in the file LICENSE in the top-level directory
 * of this distribution.
 *
 * src/inc/xtc.h
 *	The header a program includes.  `#include <xtc.h>` declares the
 *	whole stable API: xtc_base.h (version, error codes, the allocator,
 *	clocks, environment, random numbers, strings and topology) and
 *	every stable subsystem header after it, in the order the layers
 *	build on each other (I/O, event loop, fibers, executor, processes,
 *	then everything else).  Including a subsystem header alone, with or
 *	without this one, in any order, stays supported: each one includes
 *	what it needs.
 *
 *	The experimental headers (docs/abi-stability.md, "Stability tiers")
 *	may change in any minor release, so this header does not include
 *	them unless asked: a program names each one it uses
 *	(`#include <xtc_tnt.h>`), or defines XTC_EXPERIMENTAL before this
 *	header to get all of them.  Naming the header is the better habit:
 *	the include line then records which unstable surface the program
 *	depends on.
 */

#ifndef XTC_H
#define XTC_H

#include "xtc_base.h"

/* The layers, lowest first. */
#include "xtc_io.h"
#include "xtc_loop.h"
#include "xtc_async.h"
#include "xtc_exec.h"
#include "xtc_proc.h"

/* Everything else that is stable. */
#include "xtc_aio.h"
#include "xtc_alloc_audit.h"
#include "xtc_app.h"
#include "xtc_bdev.h"
#include "xtc_blocking.h"
#include "xtc_cfg.h"
#include "xtc_chan.h"
#include "xtc_chash.h"
#include "xtc_credit.h"
#include "xtc_cskip.h"
#include "xtc_dispatch.h"
#include "xtc_dump.h"
#include "xtc_fs.h"
#include "xtc_fsm.h"
#include "xtc_future.h"
#include "xtc_inspect.h"
#include "xtc_launch.h"
#include "xtc_lockmgr.h"
#include "xtc_log.h"
#include "xtc_lrlock.h"
#include "xtc_lwlock.h"
#include "xtc_mctx.h"
#include "xtc_net.h"
#include "xtc_orc.h"
#include "xtc_osproc.h"
#include "xtc_pdict.h"
#include "xtc_pg.h"
#include "xtc_pool.h"
#include "xtc_preempt.h"
#include "xtc_prob.h"
#include "xtc_rcu.h"
#include "xtc_recovery.h"
#include "xtc_reg.h"
#include "xtc_res.h"
#include "xtc_runtime.h"
#include "xtc_saga.h"
#include "xtc_slab.h"
#include "xtc_stats.h"
#include "xtc_stream.h"
#include "xtc_svr.h"
#include "xtc_sync.h"
#include "xtc_tail.h"
#include "xtc_tls.h"
#include "xtc_trace.h"
#include "xtc_xproc.h"

#if defined(XTC_EXPERIMENTAL)
#include "xtc_accel.h"
#include "xtc_batch.h"
#include "xtc_dio_sched.h"
#include "xtc_inject.h"
#include "xtc_iosched.h"
#include "xtc_mem.h"
#include "xtc_par.h"
#include "xtc_pkey.h"
#include "xtc_preempt_involuntary.h"
#include "xtc_sched.h"
#include "xtc_sim.h"
#include "xtc_tailcall.h"
#include "xtc_thread.h"
#include "xtc_tnt.h"
#endif

#endif /* XTC_H */
