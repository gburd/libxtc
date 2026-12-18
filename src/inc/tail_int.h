/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/tail_int.h
 *	Internal xtc_tail hook-point primitives.  __xtc_tail_emit records
 *	one event from a runtime hook point; __xtc_tail_on reports whether
 *	a source is enabled (so a hook guards extra work).  These are
 *	library-internal (the __ prefix) -- consumers use the public
 *	xtc_tail_* API (enable + read/dump/count) in xtc_tail.h and never
 *	call these directly.  Split out of xtc_tail.h so no __-prefixed
 *	symbol leaks into an installed public header.
 */

#ifndef XTC_TAIL_INT_H
#define XTC_TAIL_INT_H

#include "xtc_base.h"

/* Record one event from a runtime hook point (proc spawn/exit, etc.).
 * A no-op fast path (one branch) when `source` is disabled. */
void __xtc_tail_emit(unsigned source, unsigned kind, xtc_pid_t pid,
                     uint64_t detail);

/* __xtc_tail_emit with a string the record carries (a SPAWN's name, a
 * LABEL's label), copied and truncated; NULL for none. */
void __xtc_tail_emit_str(unsigned source, unsigned kind, xtc_pid_t pid,
    uint64_t detail, const char *str);

/* The identity the calling context's events and sends carry: its proc's
 * pid, its xtc_thread_register pseudo-pid, or XTC_PID_NONE (proc.c). */
xtc_pid_t __xtc_sender_pid(void);

#define XTC_TAIL_STR_MAX 48u /* a record's name or label, NUL included */

/* A live proc's or registered thread's name, kept outside the ring so a
 * dial9 dump can name it after the ring overwrote its SPAWN. */
struct __xtc_tail_name {
	xtc_pid_t pid;
	char name[XTC_TAIL_STR_MAX];
};

/* Keep a registered thread's name until the thread exits (tail.c, called
 * by xtc_thread_register). */
void __xtc_tail_thread_name(xtc_pid_t pid, const char *name);

/* Copy up to cap live named procs into out; the number copied (proc.c). */
size_t __xtc_proc_names(struct __xtc_tail_name *out, size_t cap);

/* 1 if `source` is currently enabled.  A hook point uses this to guard
 * extra work (e.g. a clock read) so a disabled tail costs one branch
 * and has no side effects. */
int  __xtc_tail_on(unsigned source);

#endif /* XTC_TAIL_INT_H */
