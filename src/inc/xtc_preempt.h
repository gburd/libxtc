/*-
 * Copyright (c) 2026, The XTC Project -- All rights reserved.
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_preempt.h
 *	Per-worker preemption timer seam.
 *
 *	A per-thread CPU-time interval timer whose handler records a
 *	tick.  A fiber that calls xtc_yield_if_due() yields at the next
 *	tick; nothing is preempted involuntarily (that is
 *	xtc_preempt_involuntary.h, experimental).  OFF by default
 *	(nothing arms it unless xtc_preempt_arm is called); the
 *	cooperative fast path is unchanged when unused.
 */

#ifndef XTC_PREEMPT_H
#define XTC_PREEMPT_H

#include "xtc_export.h"

#include <stdint.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Arm a per-thread preemption timer that fires every `interval_ns` of
 * THIS thread's CPU time (not wall time), delivering SIGVTALRM to this
 * thread.  Idempotent re-arm re-sets the interval.  Returns XTC_OK, or
 * XTC_E_NOSYS where POSIX per-thread CPU-time timers are unavailable, or
 * XTC_E_INVAL for interval_ns <= 0.  Call from the worker thread it
 * should time.
 *
 * PUBLIC: int      xtc_preempt_arm __P((int64_t));
 * PUBLIC: int      xtc_preempt_disarm __P((void));
 * PUBLIC: int      xtc_preempt_supported __P((void));
 * PUBLIC: uint64_t xtc_preempt_ticks __P((void));
 * PUBLIC: int      xtc_preempt_tick_pending __P((void));
 *
 * @context ANY
 */
XTC_API int      xtc_preempt_arm(int64_t interval_ns);

/* Stop + delete this thread's preemption timer.  Safe if not armed.
 *
 * @context ANY
 */
XTC_API int      xtc_preempt_disarm(void);

/* Involuntary (signal-context) preemption is EXPERIMENTAL and lives in
 * "xtc_preempt_involuntary.h". */

/* 1 if per-thread CPU-time preemption timers are available on this
 * platform, 0 otherwise (arm returns NOSYS then).
 *
 * @context ANY
 */
XTC_API int      xtc_preempt_supported(void);

/* Total timer ticks this thread has observed since arming
 * (telemetry).
 *
 * @context ANY
 */
XTC_API uint64_t xtc_preempt_ticks(void);

/* 1 if a timer tick fired and is unconsumed; consumes (clears) it.
 * xtc_yield_if_due() consults this to decide whether to yield.
 *
 * @context ANY
 */
XTC_API int      xtc_preempt_tick_pending(void);

/*
 * The internal async-signal-unsafe bracket (__xtc_unsafe_enter/leave/
 * depth) and the preemption-safe raw-pthread mutex wrappers
 * (__xtc_mtx_lock/unlock) are library-internal and live in
 * "preempt_int.h" (the __ prefix marks them internal, so they must not
 * appear in this installed public header).
 */

#ifdef __cplusplus
}
#endif

#endif /* XTC_PREEMPT_H */
