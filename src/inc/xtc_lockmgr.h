/*-
 * Copyright (c) 2026, The XTC Project
 * @stability stable
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_lockmgr.h
 *	Heavyweight lock manager: per-object queue locks with
 *	deadlock detection and a 9-mode intent (RIW) lattice.
 *
 *	The conflict matrix is configurable at create-time so
 *	callers can supply their own (e.g. a 5-mode subset, a 5-mode
 *	concurrent-data-store set, or an 8-mode set).
 *
 *	Default 9x9 conflict matrix (1 = conflict, 0 = compatible),
 *	verbatim from libdb's `db_riw_conflicts`:
 *
 *	         NL   S   X   WT  IX  IS  IWR RU  WW
 *	    NL    0   0   0   0   0   0   0   0   0
 *	    S     0   0   1   0   1   0   1   0   1
 *	    X     0   1   1   1   1   1   1   1   1
 *	    WT    0   0   0   0   0   0   0   0   0   (waiter placeholder)
 *	    IX    0   1   1   0   0   0   0   1   1
 *	    IS    0   0   1   0   0   0   0   0   1
 *	    IWR   0   1   1   0   0   0   0   1   1
 *	    RU    0   0   1   0   1   0   1   0   0   (read-uncommitted)
 *	    WW    0   1   1   0   1   1   1   0   1   (was-written)
 *
 *	Mode encyclopedia:
 *	  NL  -- no lock granted (placeholder)
 *	  S   -- shared / read
 *	  X   -- exclusive / write
 *	  WT  -- wait placeholder; not granted, doesn't block
 *	  IX  -- intent exclusive (will lock children with X)
 *	  IS  -- intent shared
 *	  IWR -- intent read+write (combo, used by index access)
 *	  RU  -- read-uncommitted (degree-1 isolation; sees dirty writes)
 *	  WW  -- was-written (released X but txn not committed; blocks
 *	        new readers but not other ex-writers in the same view)
 *
 *	Deadlock detection runs periodically by default; callers can
 *	also force a check or configure on-every-conflict mode.  Eight
 *	victim-selection policies and a custom picker are configurable.
 */

#ifndef XTC_LOCKMGR_H
#define XTC_LOCKMGR_H

#include "xtc_export.h"

#include <stddef.h>
#include <stdint.h>

#include "xtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xtc_lockmgr xtc_lockmgr_t;
typedef uint64_t           xtc_locker_t;     /* opaque locker ID */

typedef enum xtc_lock_mode {
	XTC_LOCK_NL   = 0,   /* not granted / no lock */
	XTC_LOCK_S    = 1,   /* shared / read */
	XTC_LOCK_X    = 2,   /* exclusive / write */
	XTC_LOCK_WAIT = 3,   /* wait placeholder */
	XTC_LOCK_IX   = 4,   /* intent exclusive */
	XTC_LOCK_IS   = 5,   /* intent shared */
	XTC_LOCK_IWR  = 6,   /* intent read+write */
	XTC_LOCK_RU   = 7,   /* read-uncommitted / degree-1 */
	XTC_LOCK_WW   = 8,   /* was-written downgrade state */
	XTC_LOCK_NMODES = 9
} xtc_lock_mode_t;

typedef enum xtc_lock_victim_policy {
	XTC_LOCK_VICTIM_DEFAULT   = 0,    /* alias for RANDOM (the default) */
	XTC_LOCK_VICTIM_RANDOM    = 1,
	XTC_LOCK_VICTIM_OLDEST    = 2,
	XTC_LOCK_VICTIM_YOUNGEST  = 3,
	XTC_LOCK_VICTIM_MIN_LOCKS = 4,
	XTC_LOCK_VICTIM_MAX_LOCKS = 5,
	XTC_LOCK_VICTIM_MIN_WRITE = 6,
	XTC_LOCK_VICTIM_MAX_WRITE = 7,
	XTC_LOCK_VICTIM_EXPIRE    = 8,    /* only victims with expired timeouts */
	XTC_LOCK_VICTIM_CUSTOM    = 9     /* opts.victim_pick_fn supplies the choice */
} xtc_lock_victim_policy_t;

/* Custom victim-picker.  Called when victim policy is
 * XTC_LOCK_VICTIM_CUSTOM and the deadlock detector finds a cycle.
 * The implementation receives the IDs of every locker on the cycle
 * (n_candidates >= 2, with no upper limit; a locker with two waits on it
 * is there twice) and returns an index in [0, n_candidates).  Any other
 * value leaves the choice to XTC_LOCK_VICTIM_DEFAULT.
 *
 * It runs with the whole lock manager locked.  It must return promptly,
 * must not park (no xtc_recv, no xtc_proc_sleep, no lock that parks),
 * and must not call the manager; xtc_send is allowed.  Parking here
 * stops every user of the manager, and hangs the loop when the other
 * party needs it.  To consult another process, keep its latest advice
 * where the picker can read it.
 *
 * NB it runs on whichever thread drives detection: the manager's own
 * detector thread in XTC_LOCK_DETECT_PERIODIC (the default), and the
 * calling thread in the other two modes.  Since 2.6 the detector
 * thread opens the fault signals, so a fault here reaches
 * xtc_crash_handler_install's dump as it would on a caller's thread. */
typedef int (*xtc_lock_victim_pick_fn)(const uint64_t *candidate_lockers,
                                       int n_candidates,
                                       void *user);

typedef enum xtc_lock_detect_mode {
	XTC_LOCK_DETECT_PERIODIC  = 0,    /* background thread runs every period_ns */
	XTC_LOCK_DETECT_ON_BLOCK  = 1,    /* every conflict triggers detector synchronously */
	XTC_LOCK_DETECT_NONE      = 2     /* no detection; caller must drive */
} xtc_lock_detect_mode_t;

/* NB: XTC_LOCK_DETECT_ON_BLOCK looks for a deadlock only when a request
 * blocks.  While one proc of a locker waits, a lock that another proc of
 * it is granted or upgrades can close a cycle through that wait, and that
 * deadlock is found only when some later request blocks.  Use
 * XTC_LOCK_DETECT_PERIODIC, or call xtc_lockmgr_check_deadlocks as well,
 * if two procs can act for one locker at the same time.  With one proc for
 * each locker it cannot happen.  XTC_LOCK_VICTIM_EXPIRE needs one of the
 * two in any case: a deadline that passes during a deadlock makes no
 * request block. */

/* Creation options, size-first (docs/abi-stability.md): start from
 * XTC_LOCKMGR_OPTS_INIT.  Every field is optional; NULL opts means the
 * defaults. */
typedef struct xtc_lockmgr_opts {
	size_t   size;                    /* sizeof(xtc_lockmgr_opts_t): XTC_LOCKMGR_OPTS_INIT */
	int      n_partitions;            /* hash buckets; 0 = default 64 */
	int64_t  detect_interval_ns;      /* default 100 ms (PERIODIC mode) */
	xtc_lock_victim_policy_t victim;
	xtc_lock_detect_mode_t   detect_mode;

	/* Custom victim picker.  Used only when victim ==
	 * XTC_LOCK_VICTIM_CUSTOM.  May be NULL otherwise. */
	xtc_lock_victim_pick_fn  victim_pick_fn;
	void                    *victim_pick_user;

	/* Optional custom conflict matrix.  If NULL, the 9-mode RIW
	 * default above is used.  If non-NULL, must be n_modes*n_modes
	 * bytes (row-major, [held*n_modes + requested]). */
	const uint8_t *conflicts;
	int            n_modes;           /* 0 = default 9 */
} xtc_lockmgr_opts_t;

#define XTC_LOCKMGR_OPTS_INIT { \
	.size               = sizeof(xtc_lockmgr_opts_t), \
	.n_partitions       = 64, \
	.detect_interval_ns = 100LL * 1000 * 1000, \
	.victim             = XTC_LOCK_VICTIM_DEFAULT, \
	.detect_mode        = XTC_LOCK_DETECT_PERIODIC, \
	.victim_pick_fn     = NULL, \
	.victim_pick_user   = NULL, \
	.conflicts          = NULL, \
	.n_modes            = 0 \
}

/* Lock-vec compound op kinds. */
typedef enum xtc_lock_op {
	XTC_LOCK_OP_GET     = 0,
	XTC_LOCK_OP_PUT     = 1,
	XTC_LOCK_OP_PUT_ALL = 2,    /* release_all for the locker; obj ignored */
	XTC_LOCK_OP_UPGRADE = 3,    /* atomic mode upgrade (caller must already hold) */
	XTC_LOCK_OP_DOWNGRADE = 4
} xtc_lock_op_t;

typedef struct xtc_lock_req {
	xtc_lock_op_t   op;
	xtc_lock_mode_t mode;
	const void     *obj;
	size_t          obj_size;
	int64_t         timeout_ns;       /* ignored for non-GET ops */
} xtc_lock_req_t;

/* Counters, size-first: set size (XTC_LOCKMGR_STAT_INIT) before
 * xtc_lockmgr_stat fills it, up to that size. */
typedef struct xtc_lockmgr_stat {
	size_t    size;               /* sizeof(xtc_lockmgr_stat_t): XTC_LOCKMGR_STAT_INIT */
	int       n_held;             /* total granted entries */
	int       n_waiting;          /* total waiters */
	int       n_objects;          /* live lock objects */
	int       n_lockers;          /* allocated locker IDs */
	uint64_t  n_acquires;         /* lifetime acquire count */
	uint64_t  n_releases;
	uint64_t  n_deadlocks_found;  /* victim-aborts performed */
	uint64_t  n_timeouts;         /* timed-out waits */
} xtc_lockmgr_stat_t;

#define XTC_LOCKMGR_STAT_INIT { .size = sizeof(xtc_lockmgr_stat_t) }

/*
 * PUBLIC: int  xtc_lockmgr_create __P((const xtc_lockmgr_opts_t *, xtc_lockmgr_t **));
 * PUBLIC: void xtc_lockmgr_destroy __P((xtc_lockmgr_t *));
 *
 * PUBLIC: int  xtc_lockmgr_id __P((xtc_lockmgr_t *, xtc_locker_t *));
 * PUBLIC: int  xtc_lockmgr_id_free __P((xtc_lockmgr_t *, xtc_locker_t));
 * PUBLIC: int  xtc_lockmgr_id_set_timeout __P((xtc_lockmgr_t *, xtc_locker_t, int64_t));
 *
 * PUBLIC: int  xtc_lock_get __P((xtc_lockmgr_t *, xtc_locker_t, const void *, size_t, xtc_lock_mode_t, int64_t));
 * PUBLIC: int  xtc_lock_put __P((xtc_lockmgr_t *, xtc_locker_t, const void *, size_t));
 * PUBLIC: int  xtc_lock_release_all __P((xtc_lockmgr_t *, xtc_locker_t));
 * PUBLIC: int  xtc_lock_upgrade __P((xtc_lockmgr_t *, xtc_locker_t, const void *, size_t, xtc_lock_mode_t));
 * PUBLIC: int  xtc_lock_downgrade __P((xtc_lockmgr_t *, xtc_locker_t, const void *, size_t, xtc_lock_mode_t));
 * PUBLIC: int  xtc_lock_vec __P((xtc_lockmgr_t *, xtc_locker_t, xtc_lock_req_t *, int, int *));
 *
 * PUBLIC: int  xtc_lockmgr_check_deadlocks __P((xtc_lockmgr_t *, int *));
 * PUBLIC: int  xtc_lockmgr_failchk __P((xtc_lockmgr_t *, xtc_locker_t));
 * PUBLIC: int  xtc_lockmgr_stat __P((const xtc_lockmgr_t *, xtc_lockmgr_stat_t *));
 * PUBLIC: int  xtc_lockmgr_n_held __P((const xtc_lockmgr_t *));
 * PUBLIC: int  xtc_lockmgr_n_waiting __P((const xtc_lockmgr_t *));
 */

/* opts: NULL for the defaults.  XTC_E_INVAL for a NULL out or an opts
 * whose size is 0; XTC_E_VERSION for a larger opts with a nonzero tail
 * this library does not know.
 *
 * @context ANY
 */
XTC_API int  xtc_lockmgr_create(const xtc_lockmgr_opts_t *opts, xtc_lockmgr_t **out);
/* @context ANY */
XTC_API void xtc_lockmgr_destroy(xtc_lockmgr_t *mgr);

/* @context ANY */
XTC_API int  xtc_lockmgr_id(xtc_lockmgr_t *mgr, xtc_locker_t *out);
/* @context ANY */
XTC_API int  xtc_lockmgr_id_free(xtc_lockmgr_t *mgr, xtc_locker_t l);

/* Set a deadline for this locker.  When DETECT_PERIODIC fires, lockers
 * past their timeout are considered "expired" and get higher victim
 * priority under VICTIM_EXPIRE policy.  timeout_ns: XTC_FOREVER never
 * expires; otherwise the locker expires timeout_ns after it was created
 * (XTC_NOWAIT: at once).
 *
 * @context ANY
 */
XTC_API int  xtc_lockmgr_id_set_timeout(xtc_lockmgr_t *mgr, xtc_locker_t l,
                                        int64_t timeout_ns);

/* Single acquire.  timeout_ns: XTC_FOREVER waits until granted,
 * XTC_NOWAIT tries once, a positive value bounds the wait.  Returns
 * XTC_OK, XTC_E_TIMEDOUT (not granted when the wait runs out), XTC_E_AGAIN
 * (XTC_NOWAIT and not grantable now), XTC_E_DEADLK,
 * XTC_E_INVAL, or XTC_E_NOMEM.
 *
 * A locker that already holds a lock on obj and asks for another mode
 * (a CONVERSION) is checked against every OTHER holder, exactly like a
 * fresh request; a mode its held one already dominates is a no-op; a
 * dominating mode raises the held lock in place; any other mode is
 * granted as an additional lock if compatible.  A conversion is never
 * queued behind waiters (they may be waiting for this locker).  Before
 * 1.50 a conversion was checked only against the locker's own mode --
 * granting past a conflicting holder -- and could silently WEAKEN the
 * held lock (S re-requested as IS became IS).
 *
 * @context FIBER
 */
XTC_API int  xtc_lock_get(xtc_lockmgr_t *mgr, xtc_locker_t locker,
                          const void *obj, size_t obj_size,
                          xtc_lock_mode_t mode, int64_t timeout_ns);

/* @context ANY */
XTC_API int  xtc_lock_put(xtc_lockmgr_t *mgr, xtc_locker_t locker,
                          const void *obj, size_t obj_size);

/* Release every lock the locker holds and abort its waits, which return
 * XTC_E_DEADLK.  A wait that was granted but has not returned yet is
 * aborted as well, and its lock is free at once.  Returns the number of
 * locks released, or XTC_E_INVAL for a NULL mgr.
 *
 * @context ANY
 */
XTC_API int  xtc_lock_release_all(xtc_lockmgr_t *mgr, xtc_locker_t locker);

/* Atomic mode change on a held lock.  "Stronger" and "weaker" come from
 * the conflict MATRIX, not the enum's numeric order: new_mode must
 * dominate (upgrade) or be dominated by (downgrade) the held mode --
 * exclude at least / at most what it excludes -- else XTC_E_INVAL.
 * Upgrade waits if another holder conflicts.  The API has no timeout
 * argument, so the wait is bounded by the locker's deadline
 * (xtc_lockmgr_id_set_timeout): past it, XTC_E_TIMEDOUT; with none it waits
 * until granted or chosen as a deadlock victim (XTC_E_DEADLK).  A
 * granted upgrade replaces the held lock (one xtc_lock_put releases it).
 * Downgrade is always non-blocking and promotes any waiters that the new
 * mode no longer conflicts with.  Before 1.50 both used enum order (so
 * IX -> IS was refused and IX -> S allowed), and upgrade ignored the
 * deadline and left the old lock held beside the new one.
 *
 * @context ANY
 * @context FIBER xtc_lock_upgrade
 */
XTC_API int  xtc_lock_upgrade(xtc_lockmgr_t *mgr, xtc_locker_t locker,
                              const void *obj, size_t obj_size,
                              xtc_lock_mode_t new_mode);
XTC_API int  xtc_lock_downgrade(xtc_lockmgr_t *mgr, xtc_locker_t locker,
                                const void *obj, size_t obj_size,
                                xtc_lock_mode_t new_mode);

/* Compound request, ALL-OR-NONE for acquires.  Every op is validated
 * first (a bad op / NULL obj / zero obj_size / un-GETable mode returns
 * XTC_E_INVAL with nothing executed), then the ops run in order.
 *
 * On success returns XTC_OK and *out_executed == n_reqs.
 *
 * If an op fails (a GET that would block past its timeout_ns ->
 * XTC_E_TIMEDOUT, or XTC_E_AGAIN for one with XTC_NOWAIT, deadlock victim -> XTC_E_DEADLK, XTC_E_NOMEM, or a
 * PUT/UPGRADE/DOWNGRADE that is rejected) the call ROLLS BACK: every
 * GET this call performed AFTER the last non-GET op is undone, newest
 * first -- a newly granted lock is released, a mode this call raised on
 * a lock the locker already held is lowered back -- and the failing
 * op's rc is returned.  So a vector of only GETs leaves NO partial
 * state and *out_executed == 0.
 *
 * PUT, PUT_ALL, UPGRADE and DOWNGRADE are NOT reversible (a released
 * lock may already have been granted to another locker), so each is a
 * rollback barrier: it and everything before it stay applied, and
 * *out_executed is the length of that retained prefix (the index of the
 * op after the last barrier that ran).  Put the releases/mode changes
 * FIRST and the GETs after them if you need the GETs to be atomic.
 * A deadlock victim has had ALL its locks released by the detector,
 * including ones held before the call; *out_executed still reports the
 * retained prefix, but nothing is held.
 *
 * @context FIBER
 */
XTC_API int  xtc_lock_vec(xtc_lockmgr_t *mgr, xtc_locker_t locker,
                          xtc_lock_req_t *reqs, int n_reqs, int *out_executed);

/* Break every deadlock there is now: abort one locker of each cycle, by
 * the victim policy.  That locker's waits return XTC_E_DEADLK and its
 * locks are released.  A locker is on a cycle when it waits for a holder
 * of the lock, or for a waiter queued ahead of it that a holder keeps
 * out, and the chain leads back to it.  A locker that only waits for
 * deadlocked ones is not aborted.  *n_aborted (may be NULL) is the number
 * of lockers aborted.  Uses little stack, however many lockers wait, so a
 * fiber may call it, and no memory but the list a custom picker is given;
 * without that XTC_LOCK_VICTIM_DEFAULT chooses.
 *
 * @context ANY
 */
XTC_API int  xtc_lockmgr_check_deadlocks(xtc_lockmgr_t *mgr, int *n_aborted);

/* Mark a locker as "failed" (typically because the owning thread
 * died).  Releases all its locks and aborts any waits.
 *
 * @context ANY
 */
XTC_API int  xtc_lockmgr_failchk(xtc_lockmgr_t *mgr, xtc_locker_t locker);

/* Fill *out (its size set first) with the manager's counters.
 * XTC_E_INVAL for a NULL mgr or out, or an out whose size is 0.
 *
 * @context ANY
 */
XTC_API int  xtc_lockmgr_stat(const xtc_lockmgr_t *mgr, xtc_lockmgr_stat_t *out);
/* @context ANY */
XTC_API int  xtc_lockmgr_n_held(const xtc_lockmgr_t *mgr);
/* @context ANY */
XTC_API int  xtc_lockmgr_n_waiting(const xtc_lockmgr_t *mgr);

#ifdef __cplusplus
}
#endif

#endif /* XTC_LOCKMGR_H */
