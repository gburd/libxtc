/*-
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/inc/xtc_dst_inject.h
 *	DST bug-injection harness (the "bug-detection latency" yardstick).
 *
 *	FoundationDB / TigerBeetle back the claim "deterministic simulation
 *	finds real bugs" by PLANTING a known bug and proving the simulator
 *	catches it within a small number of seeds, deterministically, with
 *	a replayable trace.  That -- not a code-coverage percentage -- is
 *	the metric that inspires confidence: "if you break a safety
 *	invariant, DST catches it fast and hands you the exact seed."
 *
 *	This header defines the injection points.  In a normal build
 *	XTC_DST_INJECT_BUG is undefined and every check compiles to 0, so
 *	the harness is completely absent from production and from the
 *	default test build.  A dedicated build defines
 *	-DXTC_DST_INJECT_BUG=<n> to activate exactly ONE planted bug, and
 *	the DST suite is then expected to FAIL (an invariant fires) within
 *	a bounded seed count -- driven by scripts/dst-bug-inject.sh, which
 *	asserts each planted bug is caught.  A planted bug the sweep does
 *	NOT catch is a hole in the DST coverage of that safety property.
 *
 *	Each bug id targets a DST-reachable safety-critical site whose
 *	violation a specific invariant checker or capstone test detects:
 *
 *	  1  LOSTWAKE   -- proc.c drops a mailbox waker fire.  A parked
 *	                   receiver never wakes; the sim's quiescence /
 *	                   lost-wakeup invariant (a proc still alive but no
 *	                   runnable work and no timer) fires -> XTC_E_DEADLK.
 *	  2  LOCKEXCL   -- lock_mgr.c grants a conflicting lock.  Mutual
 *	                   exclusion breaks; test_sim_compose's lock-held
 *	                   witness (count must stay <= 1) fires.
 *	  3  NODURABLE  -- wal.c skips the fdatasync but still acks the
 *	                   commit.  An acked commit is not durable; the
 *	                   test_sim_compose_crash durability invariant (every
 *	                   acked commit present after recovery) fires.
 *	  4  CREDITWIN  -- credit.c posts the free-credit semaphore twice on
 *	                   release.  The sliding window can then be exceeded;
 *	                   test_sim_credit's window invariant (in-flight
 *	                   never > window) fires.
 *	  5  RESLEAK    -- res.c drops the decrement in xtc_res_release.  The
 *	                   accountant never returns to zero; test_sim_res'
 *	                   conservation invariant (final used == 0) fires.
 *	  6  RESOVER    -- res.c skips the cap check in xtc_res_acquire.  The
 *	                   cap can be blown through; test_sim_res' SAFETY
 *	                   invariant (used never > cap) fires.
 *	  7  CHANDROP   -- chan.c drops a message in xtc_chan_mpmc_try_recv
 *	                   (advances tail without returning it).  An item is
 *	                   lost; test_sim_chan's mpmc exactly-once invariant
 *	                   (no drop/dup) fires.
 *	  8  REGDUP     -- reg.c lets a second pid register a name already
 *	                   held.  At-most-one-holder breaks; test_sim_reg's
 *	                   duplicate-registration invariant fires.
 *	  9  SAGAORDER  -- saga.c compensates the completed prefix FORWARD
 *	                   instead of in reverse.  The undo order is wrong;
 *	                   test_sim_saga's exact-reverse-order invariant
 *	                   fires.
 *
 *	 10  BATCHWAKE -- batch.c drops the submit notification; parked driver
 *	                   fails the logical progress bound.
 *	 11  BATCHCAP  -- batch.c admits beyond max_active; active cap fails.
 *	 12  BATCHRES  -- batch.c retains terminal reservations; conservation fails.
 *	 13  BATCHSTALE -- batch.c ignores handle identity; wrong request cancelled.
 *	 14  BATCHDONE -- batch.c retains DONE members in the next vector.
 *	 15  SCHEDFAIR -- sched.c ignores the mandatory fairness override;
 *	                   the bounded-service invariant fails.
 *	 16  BATCHDROP -- batch.c drops an mt hand-in drained into a full
 *	                   group; an accepted request never completes.
 *	 17  WALKILL   -- examples/06_sqlxtc/wal.c runs a commit without the
 *	                   cancellation mask, so a killed committer leaves a
 *	                   dead waiter (or the leadership) behind; the log
 *	                   wedges (test_sim_wal_kill: LIVENESS).
 *	 18  IDXSKIP   -- examples/06_sqlxtc/xstore.c's index rebuild at an
 *	                   open skips the last index, so after a crash
 *	                   recovery that index misses rows
 *	                   (test_sim_sqlxtc_reopen: INDEX).
 *	 19  EVICTNOWB -- examples/06_sqlxtc/bufmgr.c's evictor drops every
 *	                   4th dirty victim without writing it back; the
 *	                   page reloads stale (test_sim_sqlxtc_evict: a lost
 *	                   or wrong row).
 *	 20  OCKDROP   -- RETIRED, never reuse the id.  It planted into the
 *	                   one-file log's online checkpoint, which sqlxtc's
 *	                   row-log nursery flush replaced and which is
 *	                   deleted; 88-90 guard the flush instead.
 *	 21  PRUNEHZN  -- examples/06_sqlxtc/xstore.c's prune-on-write
 *	                   deletes the version AT the snapshot horizon (the
 *	                   one the oldest snapshot reads) when a newer one
 *	                   exists (test_sim_sqlxtc_gc: SNAPSHOT).
 *	 22  SHIFTLO   -- examples/06_sqlxtc/btree.c's cursor_seek skips the
 *	                   lower-fence re-check when a parked cursor resumes,
 *	                   so after a redistribution moved its position into
 *	                   the LEFT sibling it resumes at the page's first key
 *	                   and skips the keys that moved
 *	                   (test_sim_btree_scan: skipped anchor).
 *	 24..29        reserved (assigned on other 2.2 branches).
 *	 30  PIDEXEC   -- proc.c mints pids with the 2.1 executor-relative
 *	                   loop id (exec slot + 1, 0 standalone), so a send
 *	                   to a pid of another executor reaches the proc in
 *	                   the same slot of the sender's own
 *	                   (test_sim_pid_xexec: MISDELIVERED).
 *	 31  EXITNEG   -- proc.c encodes a kill and an exit code as reason+1
 *	                   so that 0 means none, as 2.1 did: a kill with -1
 *	                   is dropped and xtc_exit_self(-1) reads CLEAN
 *	                   (test_sim_down_kind: misclassified or missing).
 *	 32  FAULTKIND -- proc.c drops the contained-fault override, so a
 *	                   fault in a user recovery frame reads EXIT
 *	                   (test_sim_down_kind).
 *	 33  KILLKIND  -- proc.c reports a death by xtc_exit_pid as EXIT,
 *	                   not KILLED (test_sim_down_kind).
 *	 34  INITEXIT  -- svr.c returns normally after a failed init, so the
 *	                   server's DOWN reads CLEAN (test_sim_down_kind).
 *	 54  RCU_SLOT_GEN -- rcu.c skips the registry-generation check on a
 *	                   fiber's cached reader slot, so a fiber that read
 *	                   through xtc_rcu_fini publishes into a freed slot
 *	                   that synchronize does not scan (test_sim_rcu: a
 *	                   reader saw a freed node).
 *	 63  RCU_NOSLOT -- rcu.c does not count a read-side that got no
 *	                   reader slot, so synchronize frees under it
 *	                   (test_sim_rcu).
 *	 64  RCU_RETIRE_FREE -- rcu.c frees an unrecordable retirement at
 *	                   once, under its readers (test_sim_rcu).
 *	 65  LRLOCK_OPLOG_DROP -- lock_lr.c drops an op the oplog cannot
 *	                   grow to hold (test_sim_lrlock).
 *	160  SVR_STOP_LOSTREPLY -- svr.c drops a reply once a stop has been
 *	                   requested, after the handler applied its update
 *	                   (test_sim_svr_stop_race).
 *	 92  RCU_EPOCH_STORE -- rcu.c advances the epoch with a load and
 *	                   a store, so concurrent writers lose advances
 *	                   (test_sim_rcu).
 *	 93  RCU_RECLAIM_ALIAS -- rcu.c empties a whole epoch bucket, so a
 *	                   writer that waited frees a newer retirement
 *	                   under its reader (test_sim_rcu).
 *	141  RCU_DEAD_KEEP -- rcu.c keeps the reader slot of a fiber
 *	                   killed inside its read side, so synchronize waits
 *	                   for it forever (test_sim_rcu).
 *	140  RCU_RECL_EPOCH -- rcu.c's retire_async reclaimer trusts the
 *	                   epoch's value, not its own synchronize, and frees
 *	                   under a reader other writers wait for
 *	                   (test_sim_rcu).
 *	180  RCU_DOMAIN_CROSS -- rcu.c's synchronize scans the default
 *	                   domain's readers whatever domain it was asked
 *	                   about (test_sim_rcu).
 *	181  RCU_DOMAIN_RECLAIM_CROSS -- rcu.c's reclaimer frees a domain's
 *	                   batch on another domain's grace period
 *	                   (test_sim_rcu).
 *	182  RCU_DOMAIN_SLOT_SHARED -- rcu.c's slot lookup ignores the
 *	                   domain, so two overlapping read sides on two
 *	                   domains share one slot (test_sim_rcu).
 *	183  RCU_DOMAIN_FORK_FIRST_ONLY -- rcu.c's fork child fixes up only
 *	                   domain 0, so a kept read side on another domain
 *	                   hangs the child's grace period (test_sim_rcu).
 *	 94  SUP_BACKOFF_NODELAY -- sup.c ignores a child's restart delay
 *	                   (test_sim_sup_backoff).
 *	 95  SUP_BACKOFF_NORESET -- sup.c never resets a child's backoff
 *	                   (test_sim_sup_backoff).
 *
 *	NOT plantable under DST (an honest gap, recorded so it is not
 *	mistaken for missing coverage): the xtc_amutex mutual-exclusion and
 *	lost-wakeup invariants.  test_sim_latch's critical section is
 *	deliberately yield-free, so the single-threaded cooperative
 *	scheduler runs each section atomically and a double-grant never
 *	interleaves a lost update; and a dropped hand-off wake is invisible
 *	because the sim reschedules a parked fiber from its state (as
 *	test_sim_wake_park documents), not from a wake fd, and unlock sets
 *	w->granted under the lock before waking.  Both amutex bugs were
 *	built and confirmed to pass the test both ways, so they are dropped
 *	rather than shipped as coverage theater.  Mutual exclusion IS proven
 *	by bug 2 (LOCKEXCL) against the heavyweight lock manager.
 *
 *	When you add a new safety invariant, add a planted-bug id here and a
 *	case to scripts/dst-bug-inject.sh so DST must prove it catches it.
 */

#ifndef XTC_DST_INJECT_H
#define XTC_DST_INJECT_H

/* XTC_DST_BUG(n) is 1 iff the build activated planted bug n (xtc_sim.h,
 * where an application's planted bugs get it too). */
#include "xtc_sim.h"

/* Symbolic ids (keep in sync with scripts/dst-bug-inject.sh).  The
 * sqlxtc engine's ids (3, 17-23, 72-73, 79-81) live in examples/06_sqlxtc/sx_dst.h. */
#define XTC_DST_BUG_LOSTWAKE   1   /* proc.c: drop a mailbox waker fire */
#define XTC_DST_BUG_LOCKEXCL   2   /* lock_mgr.c: grant a conflicting lock */
#define XTC_DST_BUG_CREDITWIN  4   /* credit.c: double-post the free-credit sem */
#define XTC_DST_BUG_RESLEAK    5   /* res.c: drop the release decrement */
#define XTC_DST_BUG_RESOVER    6   /* res.c: skip the acquire cap check */
#define XTC_DST_BUG_CHANDROP   7   /* chan.c: drop an mpmc message on recv */
#define XTC_DST_BUG_REGDUP     8   /* reg.c: allow a duplicate registration */
#define XTC_DST_BUG_SAGAORDER  9   /* saga.c: compensate forward, not reverse */

#define XTC_DST_BUG_BATCHWAKE  10  /* batch.c: omit submit notification */
#define XTC_DST_BUG_BATCHCAP   11  /* batch.c: ignore max_active admission cap */
#define XTC_DST_BUG_BATCHRES   12  /* batch.c: retain terminal reservation */
#define XTC_DST_BUG_BATCHSTALE 13  /* batch.c: ignore handle identity */
#define XTC_DST_BUG_BATCHDONE  14  /* batch.c: retain completed vector member */
#define XTC_DST_BUG_SCHEDFAIR  15  /* sched.c: bypass mandatory fairness override */
#define XTC_DST_BUG_BATCHDROP  16  /* batch.c: drop a held mt hand-in */
/*
 * 29 AIO_TAG_AFTER_DONE: src/io/io_sim.c's AIO reaper publishes done and
 * only then reads a->tag, the order every native reaper had until 2.1.2.
 * The xtc_aio_t is on the parked fiber's stack, and a kill-woken fiber
 * that sees done leaves the wait and dies, so the late read is of a dead
 * frame.  With the io.aio.wake_after_done buggify (the reaper stalls
 * between the two stores) test_sim_aio_migrate's kill arm reports "aio
 * reaper read a released xtc_aio_t".
 */
#define XTC_DST_BUG_AIO_TAG_AFTER_DONE 29

/*
 * 24 RECOV_REWALK: proc.c walks the recovery registry the 2.1.1 way
 * (indexed, n_recov zeroed after the loop, unmasked on the fault branch
 * and in xtc_proc_recovery_cleanup), so a kill that lands while a record
 * parks unwinds into the exit path, which runs the records above it a
 * second time (test_sim_scope: a recovery record ran twice).
 */
#define XTC_DST_BUG_RECOV_REWALK 24

/*
 * 25 SCOPE_UNMASKED_FIN: xtc_scope_leave detaches the recovery marker
 * first and runs the finalizers unmasked (2.1.1), so a kill delivered
 * while a finalizer parks drops every older finalizer of that scope
 * (test_sim_scope: a scope finalizer was skipped).
 */
#define XTC_DST_BUG_SCOPE_UNMASKED_FIN 25

/*
 * 26 SUP_LOCKPARK: sup.c's group-restart wait sleeps holding a pthread
 * mutex taken with __xtc_mtx_lock, as 2.1.1 held sup->lock there.  Any
 * fiber that parks inside an internal-lock bracket trips the sim's
 * step-boundary check (exec.c: "a fiber yielded holding an internal
 * lock"), which is what test_sim_sup_strategy's one_for_all case reports.
 */
#define XTC_DST_BUG_SUP_LOCKPARK 26

/*
 * 27 SUP_NOHOOK: sup.c runs its shutdown (kill the children, wait for
 * them, signal `stopped`) inline after its receive loop, as 2.1.1 did,
 * instead of from an xtc_proc_at_exit hook, so a supervisor that is
 * killed leaves its children running and never reports stopped
 * (test_sim_sup_strategy: "children outlived a killed supervisor").
 */
#define XTC_DST_BUG_SUP_NOHOOK 27

/*
 * 28 LAUNCH_EATMAIL: xtc_launch receives ANY message while it waits for
 * its child's DOWN and frees what is not that DOWN, as 2.1.1 did, so a
 * DOWN or other mail queued for the caller is lost (test_sim_launch: "a
 * message queued for the launcher did not survive xtc_launch").
 */
#define XTC_DST_BUG_LAUNCH_EATMAIL 28

#define XTC_DST_BUG_PIDEXEC 30     /* proc.c: 2.1 exec-relative pids */
#define XTC_DST_BUG_EXITNEG 31     /* proc.c: reason+1 kill/exit encoding */
#define XTC_DST_BUG_FAULTKIND 32   /* proc.c: user-frame fault reads EXIT */
#define XTC_DST_BUG_KILLKIND 33    /* proc.c: a kill reads EXIT */
#define XTC_DST_BUG_INITEXIT 34    /* svr.c: failed init returns CLEAN */

/*
 * 35 SUP_HOOK_SIBLING: a one_for_all / rest_for_one restart never
 * reports the siblings it killed to on_child_down (their DOWNs match no
 * live child and are dropped, as every DOWN of a killed sibling was before
 * 2.2), so the hook misses deaths (test_sim_sup_strategy: "on_child_down
 * missed").
 */
#define XTC_DST_BUG_SUP_HOOK_SIBLING 35

/*
 * 44 APP_REAPER_LATE: xtc_app_start spawns the registry's reaper but does
 * not publish its pid; the reaper publishes it when it first runs, as a
 * hand-spawned reaper does.  A child on another loop that calls
 * xtc_reg_put before loop 0 runs the reaper gets a plain,
 * unmonitored registration, and its name outlives it (test_sim_app: "a
 * monitored name outlived its proc").
 */
#define XTC_DST_BUG_APP_REAPER_LATE 44

/*
 * 45 DEMON_INFLIGHT: a DOWN that is in flight (sent, not yet queued: the
 * simulator's cross-loop latency) when the watcher calls xtc_demonitor is
 * still queued afterwards: the delivery ignores the cancel.  The watcher
 * then holds a DOWN for a monitor it turned off (test_sim_demonitor: "a
 * DOWN arrived after xtc_demonitor").
 */
#define XTC_DST_BUG_DEMON_INFLIGHT 45

/*
 * 46 REG_WAIT_NOWAKE: a registration does not wake xtc_reg_whereis_wait
 * callers, so a client waiting for a restarted child's name finds it only
 * when its timeout expires (test_sim_sup_name: "a name wait timed out
 * with the name registered").
 */
#define XTC_DST_BUG_REG_WAIT_NOWAKE 46

/*
 * 47 SUP_NAME_STALE: the supervisor does not drop a child's name when the
 * child dies (the 2.1 shape, where nothing did unless a reaper was
 * running), so between the death and the next registration the name
 * names a dead pid (test_sim_sup_name: "the registry named a dead
 * incarnation").
 */
#define XTC_DST_BUG_SUP_NAME_STALE 47

/*
 * 48 ROOM_SAVEQ: a receive that takes its message from the selective-
 * receive save queue does not wake the senders waiting for room, so a
 * sender blocked in xtc_send_wait on a receiver that drains with
 * xtc_recv_match stays parked (test_sim_send_wait: "a sender waited with
 * room in the mailbox").
 */
#define XTC_DST_BUG_ROOM_SAVEQ 48

/*
 * 49 SIM_DROP_LATE: a send the simulator's net latency puts in flight is
 * admitted without a look at the mailbox (the 2.1 shape) and, when it
 * lands in a mailbox that filled meanwhile, dropped although its sender
 * was told XTC_OK (test_sim_send_wait: "a message sent with XTC_OK was
 * lost").
 */
#define XTC_DST_BUG_SIM_DROP_LATE 49

/*
 * 50 FDONLY_STALE: xtc_recv arms its waker without clearing the
 * mail-blind bit an earlier XTC_WAIT_FD_ONLY wait set, so a receive
 * after such a wait is never woken by mail (test_sim_wait_fd_only: "a
 * receive after a mail-blind wait was never woken").
 */
#define XTC_DST_BUG_FDONLY_STALE 50

/*
 * 51 FDREADY_EDGE: io_sim.c reports a scheduled readiness
 * (xtc_sim_fd_ready_at) once and forgets it, an edge where the contract
 * is a level, so a proc that waits on the fd after the first waiter
 * consumed it never wakes (test_sim_fd_ready: "a waiter after the due
 * time never saw the readiness").
 */
#define XTC_DST_BUG_FDREADY_EDGE 51

/*
 * 52 EXT_NOWAIT: an external completion's due event runs without waiting
 * for xtc_sim_external_complete, so a slow producer's delivery is lost
 * (test_sim_external: "an external completion was not delivered").
 */
#define XTC_DST_BUG_EXT_NOWAIT 52

/*
 * 53 EXT_LANE: xtc_sim_external_begin ignores the lane, so a FIFO lane's
 * later completion can be delivered before an earlier one
 * (test_sim_external: "a lane delivered out of order").
 */
#define XTC_DST_BUG_EXT_LANE 53

/* rcu.c: a fiber's cached reader slot, no generation check. */
#define XTC_DST_BUG_RCU_SLOT_GEN 54

/*
 * 63 RCU_NOSLOT: a read-side that could not get a reader slot (out of
 * memory) is not counted, so synchronize does not wait for it and a
 * writer frees a node under it (test_sim_rcu: "a slotless reader saw a
 * freed node").
 */
#define XTC_DST_BUG_RCU_NOSLOT 63

/*
 * 64 RCU_RETIRE_FREE: a retirement that cannot be recorded (out of
 * memory) frees the object at once instead of leaking it, under the
 * readers that still hold it (test_sim_rcu: "an unrecorded retire freed
 * a node under a reader").
 */
#define XTC_DST_BUG_RCU_RETIRE_FREE 64

/*
 * 65 LRLOCK_OPLOG_DROP: xtc_lrlock_apply_op returns without applying an
 * op the oplog cannot grow to hold, so the write is lost from both
 * copies (test_sim_lrlock: "a write was lost").
 */
#define XTC_DST_BUG_LRLOCK_OPLOG_DROP 65

/*
 * 60 SUP_WAIT_SKIP: a supervisor started with wait_children does not wait
 * for a server or supervisor child's start: it spawns the next child at
 * once and reports the start as done, so a child whose init fails is not
 * a start failure, and a later child runs before an earlier one is up
 * (test_sim_sup_child: "a child ran before the one before it was up").
 */
#define XTC_DST_BUG_SUP_WAIT_SKIP 60

/*
 * 61 SUP_NESTED_CLEAN: a nested supervisor (xtc_sup_child_main) that
 * spends its restart budget exits cleanly, so a TRANSIENT parent spec
 * never restarts the subtree and the service stays down
 * (test_sim_sup_child: "a nested supervisor's give-up did not reach its
 * parent").
 */
#define XTC_DST_BUG_SUP_NESTED_CLEAN 61

/*
 * 62 SUP_NESTED_NODRAIN: a nested supervisor drops XTC_APP_SHUTDOWN_MSG
 * instead of passing it to its children, so an app drain force-cancels
 * the subtree (test_sim_sup_child: "a drain did not reach a nested
 * supervisor's child").
 */
#define XTC_DST_BUG_SUP_NESTED_NODRAIN 62

/*
 * 67 PART_SYSDROP: the simulator's partition cuts system messages too, so
 * a monitor's DOWN or a link's EXIT from a proc on an isolated loop is
 * dropped for good (test_sim_partition: "a DOWN or link EXIT was lost
 * under a partition").
 */
#define XTC_DST_BUG_PART_SYSDROP 67

/*
 * 68 SIM_OFFLOOP_WAIT: a wait on the simulator's own thread off a fiber
 * (an xtc_sim_external_complete delivery fn) behaves as in 2.2.0: a
 * timed wait takes its deadline from the wall clock and xtc_send_wait
 * waits for room no fiber can make, so a delivery fn that meets a full
 * mailbox trips the determinism guard (timed) or blocks the run for
 * good (-1) (test_sim_external: "a delivery fn's wait did not return
 * at once").
 */
#define XTC_DST_BUG_SIM_OFFLOOP_WAIT 68

/*
 * 69 BATCH_OWNER_KEEP: the at-exit hook of a proc that created a batch
 * group on its running loop does nothing, so the dead owner's group stays
 * open: its members never end and its driver never finishes
 * (test_sim_batch: "a dead owner's group was not closed").
 */
#define XTC_DST_BUG_BATCH_OWNER_KEEP 69

/*
 * 70 BATCH_PREEMPT_KEEP: xtc_batch_preempt moves the member back to the
 * waiting list but keeps its reservation, so the units it was taken back
 * for are not free (test_sim_batch: "preempt did not free the units").
 */
#define XTC_DST_BUG_BATCH_PREEMPT_KEEP 70

/*
 * 71 BATCH_RECHARGE_OVER: xtc_batch_recharge grows a reservation without
 * checking the free units, so the group reserves more than
 * resource_capacity (test_sim_batch: "reservation over capacity").
 */
#define XTC_DST_BUG_BATCH_RECHARGE_OVER 71

/*
 * 120 BATCH_MT_ORDER: the batch driver applies an xtc_batch_post_change
 * vector that starts with a preempt out of order: its recharges first,
 * the preempt after the rest of the drain, so the growth the preempt was
 * to make room for is refused and the group's units no longer match what
 * the application asked for (test_sim_batch: "the group's reservation
 * differs from the model", seed 1).
 */
#define XTC_DST_BUG_BATCH_MT_ORDER 120

/*
 * 121 BATCH_MT_PREEMPT_DONE: a pending xtc_batch_post_preempt of an
 * in-flight member overrides its collect's DONE, so a finished member
 * waits again and runs once more (test_sim_batch: "a member ran after it
 * was done", seed 5).
 */
#define XTC_DST_BUG_BATCH_MT_PREEMPT_DONE 121

/*
 * 122 BATCH_MT_PREEMPT_REREL: a member whose units xtc_batch_post_preempt
 * released while its op ran releases them again when it ends, so the
 * group's reservation drifts below the units its members hold
 * (test_sim_batch: "the group's reservation differs from the model",
 * seed 5).
 */
#define XTC_DST_BUG_BATCH_MT_PREEMPT_REREL 122

/*
 * 123 BATCH_MT_NOWAKE: xtc_batch_post_change never wakes the driver (the
 * wake it skips while an offload is outstanding is skipped always), so a
 * recharge that would let a waiting member in is never applied while the
 * group is idle (test_sim_batch: "a post_recharge of a waiting member was
 * never applied").
 */
#define XTC_DST_BUG_BATCH_MT_NOWAKE 123

/*
 * 124 BATCH_MT_AGAIN_NOWAKE: an xtc_batch_post_change that finds too few
 * free control records returns XTC_E_AGAIN without waking the driver, so
 * the records earlier changes left on the ring (pushed with no wake while
 * an op runs) stay out until the op ends, and a planner that retries on
 * the thread that completes the op waits on itself (test_sim_batch: "a
 * post_change stayed refused while the op ran").
 */
#define XTC_DST_BUG_BATCH_MT_AGAIN_NOWAKE 124

/*
 * 125 BATCH_MT_FENCE_NOWAKE: the wake a cross-loop change or cancel gives
 * the driver misses a FENCE await (no xtc_proc_wake), so once a planner
 * has used up the control records during a FENCE op every later change
 * and post_cancel gets XTC_E_AGAIN until the fence signals
 * (test_sim_batch: "a post_change stayed refused while the op ran").
 */
#define XTC_DST_BUG_BATCH_MT_FENCE_NOWAKE 125

/*
 * 76 RMARK_LATE: a marked xtc_recv_match_info starts after what has
 * arrived by the time of the receive, not by the time of xtc_recv_mark,
 * so a reply that arrived after the mark and before the receive is
 * skipped (test_sim_recv_mark: "a marked receive skipped a reply").
 */
#define XTC_DST_BUG_RMARK_LATE 76

/*
 * 77 SUP_FORGED_DOWN: a supervisor acts on any message shaped like a
 * DOWN, not only one the library sent, so an xtc_send of a DOWN's bytes
 * naming a live child restarts it while the first copy runs on
 * (test_sim_forged_down: "a forged DOWN restarted a live child").
 */
#define XTC_DST_BUG_SUP_FORGED_DOWN 77

/*
 * 78 REG_FORGED_DOWN: the registry reaper acts on any message shaped like
 * a DOWN, so an xtc_send of a DOWN's bytes naming a live proc drops its
 * names (test_sim_forged_down: "a forged DOWN dropped a live name").
 */
#define XTC_DST_BUG_REG_FORGED_DOWN 78

/*
 * 106 AIO_RENAME_EIO_LOST: xtc_aio_rename reports a rename that failed
 * with EIO as done, so a writer acknowledges a checkpoint whose name
 * never appeared, and unlinks the one before it (test_sim_aiofs:
 * "FAIL RENAMED: a rename reported done but its target is missing").
 */
#define XTC_DST_BUG_AIO_RENAME_EIO_LOST 106

/*
 * 107 AIO_OPEN_KILL_LEAK: xtc_aio_open_fd keeps the fd of an open that a
 * kill interrupted, so the killed fiber's unwind leaks it
 * (test_sim_aiofs: "killed opens leaked fds").
 */
#define XTC_DST_BUG_AIO_OPEN_KILL_LEAK 107

/*
 * 108 AIO_FSYNC_FILE_SKIP: xtc_aio_fsync of a regular file reports
 * success without syncing it (a directory still syncs), so a checkpoint
 * renamed into place after its "fsync" can come back empty after a crash
 * (test_sim_aiofs, write-back model armed: "FAIL DURABLE: ... holds 0").
 */
#define XTC_DST_BUG_AIO_FSYNC_FILE_SKIP 108

/*
 * 109 AIO_FSYNC_EIO_LOST: xtc_aio_fsync reports an fsync that failed
 * with EIO as done, so a writer acknowledges a checkpoint (or a rename)
 * the failed sync never made durable (test_sim_aiofs, write-back and
 * namespace models armed: "FAIL DURABLE").
 */
#define XTC_DST_BUG_AIO_FSYNC_EIO_LOST 109

/*
 * 204 AIO_PREADN_EARLY: xtc_aio_preadn returns while its last request is
 * still in flight (the park loop stops when ONE completion has landed),
 * so the caller reads a buffer the kernel has not filled and -- worse --
 * a frame the kernel still owns (test_sim_preadn: "FAIL BYTES: request i
 * of seed s holds the wrong bytes").
 */
#define XTC_DST_BUG_AIO_PREADN_EARLY 204

/*
 * 205 AIO_PREADN_RES_SHIFT: xtc_aio_preadn publishes each completion's
 * result on the NEXT request's res, so every caller reads a result that
 * belongs to a different read -- the batched form of a lost result, and
 * the class a per-request out field exists to make impossible
 * (test_sim_preadn: "FAIL RES: request i reports N for a read of M").
 */
#define XTC_DST_BUG_AIO_PREADN_RES_SHIFT 205

/*
 * 100 PAR_LEAVE_EARLY: an xtc_par worker leaves the join gate when it
 * claims the last chunk of its own slice, before it runs it, so
 * xtc_par_run can return with that chunk not yet run (test_sim_par:
 * "a dispatch returned before every item ran").
 */
#define XTC_DST_BUG_PAR_LEAVE_EARLY 100

/*
 * 101 PAR_JOIN_CLOSED: an xtc_par worker's join ignores the gate's
 * closed bit, so a worker that read epoch E joins after the caller
 * closed E and stopped waiting for joiners (test_sim_par: a dispatch
 * returned early, or a later one "would hang").
 */
#define XTC_DST_BUG_PAR_JOIN_CLOSED 101

/*
 * 102 PAR_STOP_WAKE_ONE: xtc_par wakes one parked worker instead of all
 * of them, at a dispatch's open and at shutdown, so xtc_par_destroy
 * waits forever on the others (test_sim_par: "destroy would hang").
 */
#define XTC_DST_BUG_PAR_STOP_WAKE_ONE 102

/*
 * 103 PAR_STRADDLE: an xtc_par worker takes the dispatch's shape when
 * it reads the epoch, not after it joins, and joins whatever epoch is
 * open; a worker that read epoch E and joins E+1 runs E+1's chunks with
 * E's n and chunk (test_sim_par: an item ran twice or not at all).
 */
#define XTC_DST_BUG_PAR_STRADDLE 103

/*
 * 104 PAR_EXIT_WEDGE: xtc_par_run holds no recovery record for the
 * dispatch, so a proc that exits inside fn leaves the pool marked
 * running, and every later run is XTC_E_STATE (test_sim_par: "a
 * dispatching fiber that died in fn").
 */
#define XTC_DST_BUG_PAR_EXIT_WEDGE 104

/*
 * 105 PAR_ABANDON_LATE: xtc_par_run's recovery record runs after an
 * xtc_exit_self inside fn has unwound the proc's stack, not before, so
 * the workers still in fn use the dead frames arg points into
 * (test_sim_par: "a worker ran fn on a dead dispatch's arg").
 */
#define XTC_DST_BUG_PAR_ABANDON_LATE 105

/*
 * 128 PAR_LOOP_FINI: a loop's destroy does not end the xtc_par
 * dispatches its procs hold while parked inside fn, so the pool threads
 * keep running fn on the freed fiber's frames and the pool stays
 * "running" for good (test_sim_par: "parked in fn").
 */
#define XTC_DST_BUG_PAR_LOOP_FINI 128

/*
 * 160 SVR_STOP_LOSTREPLY: xtc_svr_reply drops the reply once a stop has
 * been requested.  The handler has already applied its update by then,
 * so the caller times out believing nothing happened and retries,
 * double-applying (test_sim_svr_stop_race: "a call racing the stop
 * applied its update and lost its reply").
 */
#define XTC_DST_BUG_SVR_STOP_LOSTREPLY 160

/*
 * 92 RCU_EPOCH_STORE: xtc_rcu_synchronize advances the epoch with a load
 * and a store, not a fetch-add, and (on the simulator) yields between
 * them, the preemption a thread can take there.  Two writers' advances
 * collapse into one (test_sim_rcu: "the epoch lost an advance").
 */
#define XTC_DST_BUG_RCU_EPOCH_STORE 92

/*
 * 93 RCU_RECLAIM_ALIAS: xtc_rcu_synchronize empties the whole bucket
 * (epoch % 4) instead of the records two or more epochs old, so while
 * one writer waits for a long reader, others advance the epoch four past
 * it and an object retired then, still held by a newer reader, is freed
 * with the bucket (test_sim_rcu: "an aliased bucket freed a node").
 */
#define XTC_DST_BUG_RCU_RECLAIM_ALIAS 93

/*
 * 140 RCU_RECL_EPOCH: the xtc_rcu_retire_async reclaimer synchronizes
 * until the global epoch reads two past its batch, instead of until one
 * of its own calls returns that new_e.  Other writers advance the epoch
 * before they drain, so the reclaimer frees the batch under a reader
 * they still wait for (test_sim_rcu: "the reclaimer freed a node a
 * reader held").
 */
#define XTC_DST_BUG_RCU_RECL_EPOCH 140

/*
 * 141 RCU_DEAD_KEEP: a fiber that ends inside an RCU read side (a kill
 * or an exit unwinds past its read_unlock) keeps its reader slot, so
 * every later synchronize waits for a reader that can never leave
 * (test_sim_rcu: "a killed reader held a grace period open").
 */
#define XTC_DST_BUG_RCU_DEAD_KEEP 141

/*
 * 178 RCU_PUBLISH_STALE: xtc_rcu_read_lock's x86-64 publish keeps the
 * value its exchange RETURNED (the slot's previous content, 0 for an
 * idle slot) instead of the epoch it loaded, the way an exchange is
 * mis-written when it replaces a store.  The reader then publishes 0,
 * which synchronize reads as "not inside", so it frees a node the
 * reader holds (test_sim_rcu: "reader observed a FREED/TORN node").
 */
#define XTC_DST_BUG_RCU_PUBLISH_STALE 178

/*
 * 179 RCU_NOSLOT_DOUBLE: a slotless read-side's leave gives __rcu_noslot
 * back twice, the way a decrement and a wake are mixed up when one call
 * takes an argument the other does not.  The count then falls below the
 * slotless readers that are still inside, so synchronize stops waiting
 * for one and frees a node under it.  test_sim_rcu's oom phase names it
 * either way: the lost count frees a node under a slotless reader, and
 * the extra decrement also makes the run diverge from its own replay, so
 * whichever the seed reaches first is a catch ("oom: a slotless reader
 * saw a freed node", or "oom: did not replay").
 */
#define XTC_DST_BUG_RCU_NOSLOT_DOUBLE 179

/*
 * 180 RCU_DOMAIN_CROSS: xtc_rcu_domain_synchronize scans the DEFAULT domain's
 * reader registry rather than the one it was asked about, so a domain's grace
 * period waits for the wrong set of readers.  Both directions are wrong: a
 * synchronize of B then waits out A's readers, which is the COST bug the
 * feature exists to remove, and a synchronize of A ignores A's own readers,
 * which is a use-after-free (test_sim_rcu's domain phase: "domain B's grace
 * period waited for domain A's reader", or "reader observed a FREED/TORN
 * node").
 */
#define XTC_DST_BUG_RCU_DOMAIN_CROSS 180

/*
 * 181 RCU_DOMAIN_RECLAIM_CROSS: the xtc_rcu_retire_async reclaimer proves
 * a batch safe with a grace period of the DEFAULT domain instead of the
 * domain the batch was retired in.  Another domain's readers are not this
 * domain's, so that period waited for nobody who could hold the record:
 * the reclaimer frees it under a reader (test_sim_rcu's domain phase:
 * "reader observed a FREED/TORN node").  It is the per-domain form of the
 * blocker 140 covers for one domain.
 */
#define XTC_DST_BUG_RCU_DOMAIN_RECLAIM_CROSS 181

/*
 * 182 RCU_DOMAIN_SLOT_SHARED: the read side's slot lookup ignores the
 * domain and returns whatever slot this reader already has, so two
 * overlapping read sides on different domains share one slot.  The inner
 * read side then publishes into a slot on the OUTER domain's registry, so
 * the inner domain's grace period sees no reader and frees under it, and
 * the inner unlock clears a nesting that is not its own (test_sim_rcu's
 * domain phase: "reader observed a FREED/TORN node").
 */
#define XTC_DST_BUG_RCU_DOMAIN_SLOT_SHARED 182

/*
 * 183 RCU_DOMAIN_FORK_FIRST_ONLY: a fork child's handler fixes up only
 * domain 0, leaving every other domain's registry naming the parent's
 * threads and its parking state as the parent left it.  The child's first
 * grace period on such a domain then waits for a thread the child does not
 * have, so it never returns (test_sim_rcu's domain phase, by the run's own
 * step budget: "did not reach quiescence").
 */
#define XTC_DST_BUG_RCU_DOMAIN_FORK_FIRST_ONLY 183

/*
 * 94 SUP_BACKOFF_NODELAY: a supervisor restarts a child with a restart
 * backoff at once, ignoring spec.restart_delay_ns (test_sim_sup_backoff:
 * "a restart came before its backoff").
 */
#define XTC_DST_BUG_SUP_BACKOFF_NODELAY 94

/*
 * 95 SUP_BACKOFF_NORESET: the backoff never starts over, however long an
 * incarnation stayed up (test_sim_sup_backoff: "the backoff did not
 * reset after a healthy run").
 */
#define XTC_DST_BUG_SUP_BACKOFF_NORESET 95

/*
 * 192 FDPASS_PLAIN_RECV_LEAK: __env_free drops an envelope without
 * closing the descriptor it carried, so every message whose fd no
 * receiver took ownership of leaks one -- the exact failure the
 * ownership rule exists to prevent, and the one a consumer never sees
 * until it runs out of descriptors (test_sim_fdpass: "leaked N
 * descriptor(s)", on the PLAIN and NARROW cases).
 */
#define XTC_DST_BUG_FDPASS_PLAIN_RECV_LEAK 192

/*
 * 193 FDPASS_MBOX_DRAIN_LEAK: a dying proc's mailbox drain frees its
 * queued envelopes without closing their descriptors.  So a message that
 * arrived but was never read -- the shape a crashed or exiting receiver
 * leaves -- loses its fd, while a message taken normally does not: the
 * leak appears only on the failure path, which is where nobody looks
 * (test_sim_fdpass: "leaked N descriptor(s)", on the ABANDON case).
 */
#define XTC_DST_BUG_FDPASS_MBOX_DRAIN_LEAK 193

/*
 * 194 FDPASS_REJECT_CLOSES: a refused delivery CLOSES the carried
 * descriptor instead of detaching it, although the contract leaves a
 * refused message's fd with the sender.  The sender then closes a
 * descriptor the library already closed: harmless in isolation, but a
 * double close of a number the kernel has since REUSED closes an
 * unrelated descriptor of the same process, which is how this class of
 * bug corrupts something far away from itself (test_sim_fdpass: the FULL
 * case does not hold, and the count moves).
 */
#define XTC_DST_BUG_FDPASS_REJECT_CLOSES 194

/*
 * 195 FDPASS_NARROW_OWNS: the take hands the descriptor to a receiver
 * whose out_info is too small to hold the fd field (a caller built
 * against 2.4, where xtc_msg_info_t ended at 48 bytes).  That caller has
 * no field to read it from and no way to know it owns anything, so the
 * descriptor is lost for good -- an ABI-compatibility leak that an
 * up-to-date caller's tests cannot see (test_sim_fdpass: "leaked N
 * descriptor(s)", on the NARROW case).
 */
#define XTC_DST_BUG_FDPASS_NARROW_OWNS 195

/*
 * 200 WAKE_NOSTORE: xtc_proc_wake stores nothing when its target is not
 * parked, so a wake that lands between a proc's condition check and its
 * park fires no waker and is lost -- the pre-2.5 behaviour (davros
 * report 29.6).  The victim then sleeps to its deadline
 * (test_sim_proc_wake: "a wake stored before the park was lost").
 */
#define XTC_DST_BUG_WAKE_NOSTORE 200

/*
 * 201 WAKE_NOCONSUME: a stored wake is reported but never cleared, so
 * every later park of that proc returns at once forever -- the busy loop
 * a latched-and-never-consumed flag makes (test_sim_proc_wake: "a park
 * after a consumed wake returned at once").
 */
#define XTC_DST_BUG_WAKE_NOCONSUME 201

/*
 * 212 METRICS_SCALE_DROP: the Prometheus exposition renders a counter's
 * or gauge's raw integer and ignores the exposition factor
 * xtc_metrics_set_scale gave it, so a counter of nanoseconds named
 * *_seconds_total scrapes as nanoseconds -- a silent unit error, which
 * is worse than no scale at all because every dashboard reads it as
 * seconds (test_sim_stats: "the scrape dropped an exposition scale").
 */
#define XTC_DST_BUG_METRICS_SCALE_DROP 212

/*
 * 213 METRICS_SCALE_NOCHILD: a counter or gauge family's scale does not
 * reach the children it makes, so the family's own factor is silently
 * 1.0 for every labelled series while a plain metric's works -- the half
 * of the contract a consumer that moved its hand-written blocks onto
 * families depends on (test_sim_stats: the same check, on the family's
 * children).
 */
#define XTC_DST_BUG_METRICS_SCALE_NOCHILD 213

/*
 * 214 METRICS_SCALE_LOSSY: a scaled sample renders through a form that
 * keeps six significant digits instead of the shortest round-trip one,
 * so a 1 ns step on a seconds-scaled counter disappears and the series
 * stops moving while the counter does -- the precision half of the
 * scale's contract (test_sim_stats: the scrape check, whose counter
 * carries a nanosecond tail no 6-digit form can show).
 */
#define XTC_DST_BUG_METRICS_SCALE_LOSSY 214

/*
 * 215 PAR_CONTENDED_STICKY: an xtc_par pool marked contended never
 * leaves the window -- the state machine reads the mark as a flag
 * instead of comparing its deadline to now -- so one lost core at any
 * point in the process's life pins every later wait of that pool to the
 * SHORT poll, and a quiet host silently runs the shared-core policy
 * (test_sim_par: "the contended window never cleared").
 */
#define XTC_DST_BUG_PAR_CONTENDED_STICKY 215

/*
 * 216 PAR_CONTENDED_NOSET: a poller that sees the arming gap counts the
 * preemption but never marks the pool, so the window never opens and
 * only the thread that lost its core shortens anything -- 2.5's
 * behaviour with a counter bolted on, which is exactly the half of the
 * report that a per-thread reaction does not fix (test_sim_par: "a
 * preemption opened no contended window").
 */
#define XTC_DST_BUG_PAR_CONTENDED_NOSET 216

/*
 * 217 PAR_CONTENDED_HAIRTRIGGER: the window opens on the FIRST gap a
 * poller sees, with no second one to confirm the core is really shared.
 * An idle host's stray gaps (an interrupt, a kernel thread) then buy a
 * whole window of short polls each: measured on an idle 32-vCPU x86-64 host,
 * one run in seven opened a window for nothing and lost 16% of its
 * throughput (test_sim_par: "one gap opened a window").
 */
#define XTC_DST_BUG_PAR_CONTENDED_HAIRTRIGGER 217

/*
 * 232 PAR_POOLWIDE: one thread's arming opens EVERY thread's lease in
 * every pool, whatever its contended_pool and its pinning, instead of
 * only the thread that lost its core (2.6's shape, as davros's own pool
 * did).  A pinned pool's other threads are on cores nobody wants, and a
 * short poll there costs a futex wake per dispatch: measured, a
 * pool-wide window kept half the shared-core gain of a per-thread one
 * and LOST 15% below 50 us of work per dispatch, where a per-thread one
 * gains 16%; and an unpinned pool on a busy host pays every false
 * opening on every thread (test_sim_par: "one thread's gaps opened
 * another thread's window", on a default pool, and "a pinned pool's
 * arming opened another thread's window", on a pinned one that asked).
 */
#define XTC_DST_BUG_PAR_POOLWIDE 232

/*
 * 233 PAR_LEASE_STICKY: an open lease is renewed at every wait whatever
 * the run delay says, so it never closes while the thread keeps
 * polling: the fixed-length window again, with no end.  A false opening
 * (an interrupt burst, a competitor that came and went) then costs the
 * thread its long poll for as long as it runs, which is the tail the
 * lease exists to bound (test_sim_par: "a lease with no run delay was
 * renewed").
 */
#define XTC_DST_BUG_PAR_LEASE_STICKY 233

/*
 * 234 PAR_LEASE_NORENEW: a lease is never renewed, so on a core that IS
 * shared the thread goes back to the long poll after one lease and must
 * re-arm from two fresh gaps, which its own short polls rarely see:
 * measured, a lease renewed on gaps alone kept about half the gain
 * (test_sim_par: "a shared core's lease was not renewed").
 */
#define XTC_DST_BUG_PAR_LEASE_NORENEW 234

/*
 * 220 SECT_NEWEST_PRE: the sector crash model re-reads a dirty sector's
 * pre-image on every write instead of keeping the first, so a sector
 * written twice since its last fsync reverts to the FIRST unsynced write
 * rather than the durable bytes: a crash image no device produces
 * (test_sim_sector_crash: "reverted to bytes that were never durable").
 */
#define XTC_DST_BUG_SECT_NEWEST_PRE 220

/*
 * 229 REPLYCAP: the reply of xtc_svr_reply, xtc_fsm_reply and the
 * supervisor's add_child to a waiting in-proc caller obeys the caller's
 * mailbox_cap and the spurious-full buggify again, so a refused reply is
 * lost and a caller with timeout -1 waits forever on a live server
 * (davros report 41; test_sim_svr_full: "a call was never answered").
 */
#define XTC_DST_BUG_REPLYCAP 229

/*
 * 243 STOPKICKCAP: the stop kicks of xtc_svr_stop, xtc_fsm_stop and
 * xtc_sup_stop are ordinary capped messages again, so a kick the
 * spurious-full buggify (or a full mailbox) refuses leaves the stop to
 * the server's 100 ms receive poll (test_sim_svr_full: "a stop was not
 * prompt").
 */
#define XTC_DST_BUG_STOPKICKCAP 243

/*
 * 240 DRAINCAP: the drain request (XTC_APP_SHUTDOWN_MSG) a nested
 * supervisor passes to each child obeys the child's mailbox_cap again, so
 * a child at its cap is never asked (API audit D2; test_sim_sup_child: "a
 * drain did not reach a nested supervisor's child").  xtc_app_shutdown's
 * own request takes the same admission but is not reachable under the
 * simulator (it needs xtc_app_run); test_app covers it.
 */
#define XTC_DST_BUG_DRAINCAP 240

/*
 * 246 ORDER_PAIR: the simulator's net latency delivers each deferred
 * message at its own due time again, so a later message of one sender
 * overtakes an earlier one (davros report 40; test_sim_order: "a pair
 * arrived out of order").
 */
#define XTC_DST_BUG_ORDER_PAIR 246

/*
 * 247 ORDER_DOWN: a DOWN or link EXIT in flight is not queued behind its
 * dying sender's in-flight messages, so it can reach the watcher first
 * (test_sim_order: "a DOWN overtook its sender's message").
 */
#define XTC_DST_BUG_ORDER_DOWN 247

/*
 * 248 ORDER_INLINE: a send the simulator does not delay (same loop, or
 * zero latency) is queued at once, ahead of an earlier message of its
 * pair still in flight (a migrated sender, a DOWN from the watcher's
 * loop; test_sim_order: "zero, monitor: the receiver took").
 */
#define XTC_DST_BUG_ORDER_INLINE 248

/*
 * 251 ABORTGRANT: a release grants the lock to an aborted waiter (a
 * deadlock victim, or a locker failchk'd while it waits) that has not run
 * yet, and an aborted waiter holds new requests back, so the lock ends up
 * held by nobody and the next request is refused (test_sim_lockmgr:
 * "a lock released before its aborted waiter ran was lost").
 */
#define XTC_DST_BUG_ABORTGRANT 251

/*
 * 252 LWHELD: the lwlock held-list is keyed by the thread again, not by
 * the running fiber, so a fiber that never took a lock sees another
 * fiber's hold as its own (test_sim_lwlock: "a fiber saw another
 * fiber's hold").
 */
#define XTC_DST_BUG_LWHELD 252

/*
 * 253 DSYNC_ANY: the crash models take every write as an XTC_FS_DSYNC
 * write, durable when it returns, so a write nobody synced survives the
 * crash and a missing fdatasync goes unseen (test_sim_sector_crash:
 * "survive 0 kept a sector").
 */
#define XTC_DST_BUG_DSYNC_ANY 253

/*
 * 254 AIO_LINK_IGNORED: the sim backend runs every op of an
 * xtc_aio_submitn chain whatever the one before it did, so a sync linked
 * behind a failed or short write still runs and reports success
 * (test_sim_aiolink: "a link ran after a broken one").
 */
#define XTC_DST_BUG_AIO_LINK_IGNORED 254

/*
 * 255 SYNCDIR_NS_SKIP: xtc_aio_sync_dir syncs the directory but does not
 * tell the simulator's namespace crash model, so the crash undoes a
 * rename the caller made durable and acknowledged (test_sim_aiofs:
 * "FAIL DURABLE: writer N acked").
 */
#define XTC_DST_BUG_SYNCDIR_NS_SKIP 255

/*
 * 260 CHAN_LOST_WAKE: a parking xtc_chan call (sync.c __xtc_waitq_wait)
 * does not re-check the channel after registering on its first pass, so
 * a send, receive or close made between the caller's own try and the
 * registration is never seen and the waiter parks past it (test_sim_chan
 * park: "a parked channel call missed a wake").
 */
#define XTC_DST_BUG_CHAN_LOST_WAKE 260

/*
 * 263 SCHED_SIM_APPLIED: xtc_thread_set_sched applies the policy to the
 * real thread under the simulator instead of only validating it, so the
 * host's scheduler becomes part of a seeded run
 * (test_sim_determinism_guard: "xtc_thread_set_sched changed the
 * thread's policy under the simulator").
 */
#define XTC_DST_BUG_SCHED_SIM_APPLIED 263

/*
 * 266 SENDFILE_SHORT_EOF: xtc_net_sendfile's copying path (the one the
 * simulator runs) takes a short read for the end of the file and stops,
 * so a seeded short transfer sends less than the file holds and the call
 * still returns XTC_OK (test_sim_netbatch: "sendfile sent").
 */
#define XTC_DST_BUG_SENDFILE_SHORT_EOF 266

/*
 * 267 RECVN_COUNT_ALL: xtc_net_udp_recvn's per-datagram path (the one the
 * simulator runs) reports the whole chunk it asked for once one datagram
 * is in, so the caller reads datagrams that were never received
 * (test_sim_netbatch: "recvn reported").
 */
#define XTC_DST_BUG_RECVN_COUNT_ALL 267

/*
 * 285 PAR_SIM_CARRY: a virtual xtc_par pool used under a later simulator
 * activation keeps the machines its workers had at the end of the last
 * run (parked, late, half way through a dispatch), so a seed dispatches
 * differently on a pool kept from an earlier run than on a new one
 * (test_sim_par: "a pool kept from an earlier run dispatched
 * differently").
 */
#define XTC_DST_BUG_PAR_SIM_CARRY 285

/*
 * 288 PAR_UNPINNED_ONE: an UNPINNED pool that asked for the pool-wide
 * window (contended_pool 1) opens only the arming thread's lease, the
 * default rule.  The scheduler moves an unpinned pool's threads, so the
 * one that lands beside the other process next polls the full spin_ns
 * against it until two gaps of its own arm it: measured, about 4% of an
 * unpinned decode on a shared core (davros report 43; test_sim_par:
 * "a pool-wide arming left another thread's window closed").
 */
#define XTC_DST_BUG_PAR_UNPINNED_ONE 288

/*
 * 289 TNT_READY_UNCOUNTED: tnt.c's delivery marks a waiting Isolate
 * READY without counting it in its arena's n_ready.  A tick visits an
 * arena's slots only while the count says a READY one is ahead, so the
 * Isolate is never dispatched and its messages are never handled: a
 * lost wakeup (test_sim_tnt: "LIVENESS").
 */
#define XTC_DST_BUG_TNT_READY_UNCOUNTED 289

/*
 * 290 TNT_CURSOR_REWIND: tnt.c's tick puts an arena's dispatch cursor
 * back where the pass began even when the budget ended the pass, so
 * every tick starts at the same slot and the READY Isolates past the
 * first budget_weight of them never get a turn (test_sim_tnt:
 * "FAIRNESS").
 */
#define XTC_DST_BUG_TNT_CURSOR_REWIND 290

/*
 * 291 TNT_STOP_UNLATCHED: xtc_tnt_stop does not record a request that
 * finds no running system, so a stop made before xtc_tnt_run (a signal
 * during start-up) is lost and the system runs (test_sim_tnt: "STOP").
 */
#define XTC_DST_BUG_TNT_STOP_UNLATCHED 291

/*
 * 292 TNT_PASS_AHEAD: tnt.c's count of the slots made READY behind a
 * running pass counts the ones made READY ahead of it instead.  A pass
 * ends once every READY slot is accounted for as behind it, so one that
 * miscounts ends with a READY Isolate still ahead, on every tick, and
 * that Isolate never runs (test_sim_tnt: "STARVE").
 */
#define XTC_DST_BUG_TNT_PASS_AHEAD 292

/*
 * 293 FINI_WAIT_LINKED: proc.c's __scope_abandon, which closes the
 * scopes of a proc freed with its loop without unwinding, frees them
 * without running the finalizers the library deferred for its own wait
 * state.  The heap node of a proc parked in xtc_send_wait or
 * xtc_reg_whereis_wait then stays linked on the target's mailbox or on
 * the registry, where a later wake follows it to the freed fiber
 * (davros report 67; test_sim_send_wait: "a waiter freed with its loop
 * left its wait state").
 */
#define XTC_DST_BUG_FINI_WAIT_LINKED 293

/*
 * 294 SUP_GIVEUP_NODRAIN: a supervisor with opts.give_up_drain_ns set
 * gives up as one without it does: it kills its children at once and
 * never asks them to finish, so a child that would have ended the procs
 * it owns never gets the chance (davros report 68;
 * test_sim_sup_strategy: "a give-up killed a child it had not asked to
 * drain").
 */
#define XTC_DST_BUG_SUP_GIVEUP_NODRAIN 294

/*
 * 295 SUP_GIVEUP_NOBOUND: a give-up's drain is not held to
 * opts.give_up_drain_ns, so a child that ignores the request keeps the
 * supervisor, and the app whose root it is, from stopping
 * (test_sim_sup_strategy: "a give-up's drain outlasted its bound").
 */
#define XTC_DST_BUG_SUP_GIVEUP_NOBOUND 295

/*
 * 296 SUP_GIVEUP_KEEPBOUND: a give-up's drain that an xtc_app_shutdown
 * took over still ends at the give-up's bound, so the supervisor kills
 * children the shutdown is still waiting for, and the shutdown's report
 * counts them as drained (test_sim_sup_strategy: "a drain that a
 * shutdown took over was cut at the give-up's bound").
 */
#define XTC_DST_BUG_SUP_GIVEUP_KEEPBOUND 296

/*
 * 297 MON_UNREPORTED: xtc_monitor returns XTC_OK when its entry did not
 * reach the target's list, and sends no DOWN, so the watcher waits for a
 * death nobody will report (test_sim_composition: "INV1 monitors fire").
 * The simulator does not preempt a call, so there the target is gone
 * before it; one that exits during the call takes the same branch, which
 * test_proc_link_race checks with threads.
 */
#define XTC_DST_BUG_MON_UNREPORTED 297

/*
 * 298 LINK_UNREPORTED: the same for xtc_link, which returns XTC_OK when
 * its entry did not reach the peer's list (test_sim_composition: "INV2
 * links fire").
 */
#define XTC_DST_BUG_LINK_UNREPORTED 298

/*
 * 299 FAULT_LOCKED: the fault guard contains a fault raised while the
 * thread holds one of the library's own locks, which then stays held: the
 * next fiber to take it blocks its loop for good (test_sim_down_kind: "a
 * fault under a library lock was contained").
 */
#define XTC_DST_BUG_FAULT_LOCKED 299

/*
 * 300 LRLOCK_YIELD_LOCKED: an lrlock writer holds its lock the way a short
 * internal critical section is held, with the thread's unsafe count raised,
 * and then yields in publish to wait for the readers (test_sim_lrlock: "a
 * fiber yielded holding an internal lock").
 */
#define XTC_DST_BUG_LRLOCK_YIELD_LOCKED 300

/*
 * 301 UNSEENGRANT: xtc_lock_release_all frees a lock entry that was
 * granted to a waiter which has not run since, as it frees one the
 * locker owns.  The waiter then returns XTC_OK for a lock that another
 * locker can take as well (test_sim_lockmgr: "a wait granted and then
 * released for its locker returned the lock").
 */
#define XTC_DST_BUG_UNSEENGRANT 301

/*
 * 302 NOQUEUEEDGE: the deadlock detector follows a wait to the lockers
 * that hold the lock and not to the waiter queued ahead of it, so a
 * deadlock that closes through a queue is never found
 * (test_sim_lockmgr: "a deadlock through the queue was not found").
 */
#define XTC_DST_BUG_NOQUEUEEDGE 302

/*
 * 303 VICTIM_PASTCYCLE: the detector picks its victim on the whole path
 * of its search, which starts outside the cycle when a locker that only
 * waits for the deadlocked ones was looked at first, so that bystander
 * can lose its locks (test_sim_lockmgr: "the victim was not on the
 * cycle").
 */
#define XTC_DST_BUG_VICTIM_PASTCYCLE 303

/*
 * 309 UPGRADE_DROPS_SECOND: an upgrade that waited keeps the lock it was
 * granted and drops its locker's second newest lock on the object for the
 * old one.  When another proc of the locker took a lock there after the
 * grant, the second newest is the grant itself, so the upgrade returns
 * XTC_OK and its locker holds only shared locks (test_sim_lockmgr: "an
 * upgrade returned XTC_OK without the lock").
 */
#define XTC_DST_BUG_UPGRADE_DROPS_SECOND 309

/*
 * 304 SVR_FORGED_REPLY: an in-proc xtc_svr_call takes any application
 * message long enough to end in a tag for a reply, whatever its
 * envelope says, so a sender that guesses the tag answers for the
 * server.  test_sim_forged_down's "a forged message answered an
 * xtc_svr_call" check fires.
 */
#define XTC_DST_BUG_SVR_FORGED_REPLY 304

/*
 * 305 SVR_FORGED_CALL: a server takes an application message as long as a
 * call's header for a call, so a sender that is no xtc_svr_call reaches
 * handle_call and names the proc the reply goes to.
 * test_sim_forged_down's "a forged call reached handle_call" check
 * fires.
 */
#define XTC_DST_BUG_SVR_FORGED_CALL 305

/*
 * 306 FSM_FORGED: fsm.c takes an application message for an xtc_fsm_call
 * request (the machine) or its reply (the caller) by its size alone.
 * test_sim_forged_down's "a forged message passed for the machine's"
 * check fires.
 */
#define XTC_DST_BUG_FSM_FORGED 306

/*
 * 307 SUP_FORGED_ADD: a supervisor takes an application message of the
 * right size for an xtc_sup_add_child request, and so runs the function
 * pointer in it.  test_sim_forged_down's "a forged add_child request
 * started a child" check fires.
 */
#define XTC_DST_BUG_SUP_FORGED_ADD 307

/*
 * 308 SUP_RESPAWN_LOST: a supervisor forgets a child whose respawn
 * failed.  test_sim_sup_backoff's "a child whose restart failed was
 * lost" check fires.
 */
#define XTC_DST_BUG_SUP_RESPAWN_LOST 308

/*
 * 312 DRAIN_RELAYED: a message an xtc_xproc relay forwarded from a child
 * process is a drain request when it has that request's bytes, so the
 * child ends a server, a nested supervisor, or a registry reaper in its
 * parent.  test_sim_forged_down's "a relayed message drained" check
 * fires.
 */
#define XTC_DST_BUG_DRAIN_RELAYED 312

/*
 * 310 POLL_RUNS_ONLY: loop.c counts runs between two fairness polls and
 * not the time they take, so beside a fiber that computes for 10 ms at a
 * time a ready fd and a due timer wait for 64 runs, 0.64 s
 * (test_sim_fd_ready: "a compute fiber held").
 */
#define XTC_DST_BUG_POLL_RUNS_ONLY 310

/*
 * 311 POLL_AFTER_REQUEUE: loop.c makes the fairness poll that is due by
 * time after it has queued the fiber whose run just ended, so whatever
 * the poll wakes waits for one more of that fiber's runs, every time
 * (test_sim_fd_ready: "a compute fiber held").
 */
#define XTC_DST_BUG_POLL_AFTER_REQUEUE 311

/*
 * 313 POLL_UNYIELDED: loop.c polls after every long run and not only after
 * one that yielded, so on a loop that is merely busy with requests of 1 ms
 * the queue grows to every ready connection in front of each timer and
 * message (test_sim_fd_ready: "a busy loop held").
 */
#define XTC_DST_BUG_POLL_UNYIELDED 313

#endif /* XTC_DST_INJECT_H */
