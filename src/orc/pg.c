/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/orc/pg.c
 *	Process groups over the duplicate-key registry (xtc_reg_put
 *	et al).  See src/inc/xtc_pg.h.  This is a thin, single-node layer:
 *	join/leave are registry ops, members walks the key, and send
 *	broadcasts to each member via xtc_send.
 */

#include "xtc_int.h"
#include "xtc_pg.h"

/* reg.c: the member count under one key, with no visitor to run under
 * the registry lock (declared here as sup.c declares __xtc_reg_set). */
int __xtc_reg_key_count(xtc_reg_t *r, const char *key);

int
xtc_pg_subscribe(xtc_reg_t *reg, const char *group, xtc_pid_t pid)
{
	if (reg == NULL || group == NULL) return XTC_E_INVAL;
	return xtc_reg_put(reg, group, pid, NULL, XTC_REG_DUP);
}

int
xtc_pg_unsubscribe(xtc_reg_t *reg, const char *group, xtc_pid_t pid)
{
	if (reg == NULL || group == NULL) return XTC_E_INVAL;
	return xtc_reg_del(reg, group, pid);
}

int
xtc_pg_members(xtc_reg_t *reg, const char *group,
               int (*fn)(xtc_pid_t pid, void *user), void *user)
{
	if (reg == NULL || group == NULL || fn == NULL) return 0;
	return xtc_reg_members(reg, group, fn, user);
}

int
xtc_pg_count(xtc_reg_t *reg, const char *group)
{
	if (reg == NULL || group == NULL) return XTC_E_INVAL;
	return __xtc_reg_key_count(reg, group);
}

/* Broadcast: collect the member pids under the registry lock (via
 * xtc_reg_members' callback), then send OUTSIDE the lock.  Sending
 * inside the members callback would xtc_send while holding the registry
 * lock, which can park the sender (a bounded mailbox) with the lock
 * held -- a latent stall.  So the callback only copies pids into a small
 * heap array, and we send after the walk returns. */
struct pg_collect {
	xtc_pid_t *pids;
	int        n;
	int        cap;
	int        oom;
};

static int
pg_collect_cb(xtc_pid_t pid, void *user)
{
	struct pg_collect *c = user;
	if (c->n == c->cap) {
		int ncap = c->cap == 0 ? 8 : c->cap * 2;
		void *np = NULL;
		if (__os_realloc(c->pids, (size_t)ncap * sizeof(xtc_pid_t), &np)
		    != XTC_OK) {
			c->oom = 1;
			return 1;   /* stop the walk */
		}
		c->pids = np;
		c->cap = ncap;
	}
	c->pids[c->n++] = pid;
	return 0;
}

/* Send to every member; `owned` (== msg) moves to the last member the
 * message reaches instead of being copied for it.  *taken = 1 when it
 * did (else the caller still owns it). */
static int
pg_send(xtc_reg_t *reg, const char *group, const void *msg, size_t size,
    void *owned, int *taken)
{
	struct pg_collect c;
	int i, sent = 0;

	c.pids = NULL;
	c.n = 0;
	c.cap = 0;
	c.oom = 0;
	(void)xtc_reg_members(reg, group, pg_collect_cb, &c);

	for (i = 0; i < c.n; i++) {
		/* Copies for all but the last member; it gets the buffer
		 * itself.  A dead last member refuses the move, so the
		 * buffer stays the caller's (and the previous members
		 * already have their copies). */
		if (owned != NULL && i == c.n - 1) {
			/* XTC_USER_SEND_OK: the caller's message, forwarded;
			 * a refused member is not counted in the result. */
			if (xtc_send_owned(c.pids[i], owned, size) == XTC_OK) {
				*taken = 1;
				sent++;
			}
			continue;
		}
		/* XTC_USER_SEND_OK: as above, a copy for each member. */
		if (xtc_send(c.pids[i], msg, size) == XTC_OK)
			sent++;
		/* a dead or full member's send fails; skip it */
	}
	if (c.pids != NULL)
		__os_free(c.pids);
	return sent;
}

int
xtc_pg_send(xtc_reg_t *reg, const char *group, const void *msg, size_t size)
{
	int taken = 0;

	if (reg == NULL || group == NULL) return 0;
	if (size > 0 && msg == NULL) return 0;
	return pg_send(reg, group, msg, size, NULL, &taken);
}

int
xtc_pg_send_owned(xtc_reg_t *reg, const char *group, void *buf, size_t size)
{
	int taken = 0, sent;

	if (reg == NULL || group == NULL || buf == NULL) {
		if (buf != NULL)
			__os_free(buf);
		return 0;
	}
	sent = pg_send(reg, group, buf, size, buf, &taken);
	if (!taken)
		__os_free(buf);
	return sent;
}

/*
 * Wake every member, no message.  Collects the pids under the registry
 * lock and wakes OUTSIDE it, for the same reason pg_send does:
 * xtc_proc_wake takes the target's mbox_lock, and taking that under the
 * registry lock would order the two locks one way here while any
 * registry call made from a proc holding its own mailbox orders them
 * the other.  Collecting first keeps the registry lock a leaf.
 *
 * A wake needs no payload, so unlike pg_send there is nothing to copy
 * and no last-member move to get right; on an allocation failure the
 * collect stops early and we wake the members we have, which is the
 * same partial-fan-out outcome a group whose member exits mid-walk
 * already produces.
 *
 * NB: the count includes a member that had already exited, because
 * xtc_proc_wake deliberately reports XTC_OK for a gone target (a wake
 * is a harmless no-op there) and so cannot be asked to distinguish
 * one.  Treat the return as "members this reached", not as proof that
 * that many procs will run.
 */
int
xtc_pg_wake(xtc_reg_t *reg, const char *group)
{
	struct pg_collect c;
	int i, woken = 0;

	if (reg == NULL || group == NULL) return XTC_E_INVAL;
	c.pids = NULL;
	c.n = 0;
	c.cap = 0;
	c.oom = 0;
	(void)xtc_reg_members(reg, group, pg_collect_cb, &c);

	for (i = 0; i < c.n; i++)
		if (xtc_proc_wake(c.pids[i]) == XTC_OK)
			woken++;
	if (c.pids != NULL)
		__os_free(c.pids);
	return woken;
}
