/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/sync_int.h
 *	Internal (NOT public): the seam between xtc_notify (src/ptc/sync.c)
 *	and xtc_thrd_wait (src/ptc/thrd_wait.c).  A thread in xtc_thrd_wait
 *	links a waiter on each notify it waits for; a signal no fiber takes
 *	goes to the oldest such waiter, which sync.c unlinks and grants.
 */
#ifndef XTC_SYNC_INT_H
#define XTC_SYNC_INT_H

#include "xtc_sync.h"

/* The link a notify keeps; first member of thrd_wait.c's waiter record. */
struct __xtc_thrd_waiter {
	struct __xtc_thrd_waiter *next;
};

/*
 * Register w on n, or take a stored signal: 1 when a stored signal was
 * taken (w is not linked), 0 when w was linked.
 */
int  __xtc_notify_thrd_add(xtc_notify_t *n, struct __xtc_thrd_waiter *w);

/* Unlink w from n: 1 when a signal granted w first (sync.c already
 * unlinked it), 0 otherwise. */
int  __xtc_notify_thrd_del(xtc_notify_t *n, struct __xtc_thrd_waiter *w);

/* thrd_wait.c: hand w the signal (called under n's lock). */
void __xtc_thrd_waiter_grant(struct __xtc_thrd_waiter *w);

#endif /* XTC_SYNC_INT_H */
