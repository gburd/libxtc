/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_pg.h
 *	Process groups: named, membership sets of pids for pub/sub and
 *	fan-out (the Erlang :pg / Phoenix.PubSub / Discord-presence
 *	pattern).  A group is a duplicate-key registry key; join adds the
 *	caller's pid, leave removes it, and xtc_pg_send broadcasts a
 *	message to every current member.
 *
 *	Single-node only.  Cross-node process groups need the (unbuilt)
 *	distributed module; this is the local substrate.
 *
 *	A group set is backed by an xtc_reg_t (see xtc_reg_put),
 *	so it composes with the app registry: pass xtc_app_registry(app)
 *	to share one namespace, or a dedicated xtc_reg_t for isolation.
 */

#ifndef XTC_PG_H
#define XTC_PG_H

#include "xtc_export.h"

#include <stddef.h>

#include "xtc_base.h"
#include "xtc_proc.h"
#include "xtc_reg.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PUBLIC: int xtc_pg_subscribe __P((xtc_reg_t *, const char *, xtc_pid_t));
 * PUBLIC: int xtc_pg_unsubscribe __P((xtc_reg_t *, const char *, xtc_pid_t));
 * PUBLIC: int xtc_pg_members __P((xtc_reg_t *, const char *, int (*)(xtc_pid_t, void *), void *));
 * PUBLIC: int xtc_pg_count __P((xtc_reg_t *, const char *));
 * PUBLIC: int xtc_pg_send __P((xtc_reg_t *, const char *, const void *, size_t));
 * PUBLIC: int xtc_pg_send_owned __P((xtc_reg_t *, const char *, void *, size_t));
 * PUBLIC: int xtc_pg_wake __P((xtc_reg_t *, const char *));
 */

/* Add `pid` to group `group` (idempotent).  Typically the caller joins
 * itself with xtc_self().
 *
 * @context ANY
 */
XTC_API int xtc_pg_subscribe(xtc_reg_t *reg, const char *group, xtc_pid_t pid);

/* Remove `pid` from `group`.  XTC_E_NOTFOUND if not a member.
 *
 * @context ANY
 */
XTC_API int xtc_pg_unsubscribe(xtc_reg_t *reg, const char *group, xtc_pid_t pid);

/* Visit every member pid of `group` (callback runs under the registry
 * lock -- keep it brief; do not re-enter the registry).  A nonzero
 * callback return stops the walk.  Returns the member count.
 *
 * @context ANY
 */
XTC_API int xtc_pg_members(xtc_reg_t *reg, const char *group,
                           int (*fn)(xtc_pid_t pid, void *user), void *user);

/* The member count of `group` (2.5), without a callback: the same walk
 * xtc_pg_members does, with nothing to run under the registry lock.
 * For a cap on group size, which otherwise needs a do-nothing visitor.
 * Returns the count (0 for a group with no members, which is
 * indistinguishable from a group that was never subscribed to -- join
 * is idempotent and leaves no other trace), or XTC_E_INVAL for a NULL
 * argument.  A member that exits stays counted until something removes
 * it (xtc_pg_unsubscribe, xtc_reg_drop_pid, or the registry reaper for
 * a pid put with XTC_REG_MONITOR), exactly as xtc_pg_members reports
 * it.
 *
 * @context ANY
 */
XTC_API int xtc_pg_count(xtc_reg_t *reg, const char *group);

/* Broadcast `msg` (a copy) to every current member of `group`.  Returns
 * the number of members the message was sent to.  A send to an
 * already-dead member is a harmless no-op (its DOWN reaping is the
 * embedder's responsibility until the registry monitor lands).
 *
 * @context ANY
 */
XTC_API int xtc_pg_send(xtc_reg_t *reg, const char *group,
                        const void *msg, size_t size);

/* xtc_pg_send of an xtc_malloc'd buffer the caller gives away: every
 * member but the last gets a copy, the last gets `buf` itself
 * (xtc_send_owned), so a group of one member costs no copy and a group
 * of N costs N - 1.  `buf` is the library's on return whatever happens
 * (moved, or freed when no member took it); do not touch it after the
 * call.  Returns the number of members the message was sent to.
 *
 * @context ANY
 */
XTC_API int xtc_pg_send_owned(xtc_reg_t *reg, const char *group,
                              void *buf, size_t size);

/* Wake every current member of `group` (2.5) with no message: an
 * xtc_proc_wake per member, so each one's next (or current)
 * xtc_proc_wait_fd returns and re-checks its own condition.  An xtc_recv
 * absorbs the wake and keeps waiting (see xtc_proc_wake), so a member
 * that must see it parks in xtc_proc_wait_fd, not xtc_recv.  For a
 * "something changed, look again" nudge that would otherwise cost a
 * payload-free xtc_pg_send: a copy and a mailbox entry per member per
 * event, and a message kind that carries nothing.
 *
 * Race-free whether or not a member has parked yet, because
 * xtc_proc_wake stores a wake it cannot deliver (see xtc_proc_wake);
 * a group form built on the pre-2.5 wake would have dropped the wake
 * for every member that was still running.  Returns the number of
 * members it reached, or XTC_E_INVAL for a NULL argument.  That count
 * includes a member that had already exited: xtc_proc_wake reports
 * XTC_OK for a gone target by design, so it is "members reached", not
 * a promise that that many procs will run.
 *
 * Note that a wake carries no indication of WHAT changed, so members
 * must be able to re-derive that themselves; when they cannot, send
 * them the change.
 *
 * @context ANY
 */
XTC_API int xtc_pg_wake(xtc_reg_t *reg, const char *group);

/*
 * Deprecated names (docs/deprecations.md): removed in 3.0.
 *
 * @context ANY
 */
XTC_DEPRECATED("use xtc_pg_subscribe")
XTC_API int xtc_pg_join(xtc_reg_t *reg, const char *group, xtc_pid_t pid);
XTC_DEPRECATED("use xtc_pg_unsubscribe")
XTC_API int xtc_pg_leave(xtc_reg_t *reg, const char *group, xtc_pid_t pid);

#ifdef __cplusplus
}
#endif

#endif /* XTC_PG_H */
