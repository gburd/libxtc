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
 *	 20  OCKDROP   -- examples/06_sqlxtc/wal.c's online checkpoint drops
 *	                   the last frame of each catch-up / finish copy, so
 *	                   a commit acked during the checkpoint is missing
 *	                   from the new log (test_sim_sqlxtc_ckpt: a lost
 *	                   or wrong row after crash recovery).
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
 *	 30  EXITNEG   -- proc.c encodes a kill and an exit code as reason+1
 *	                   so that 0 means none, as 2.1.2 did: a kill with -1
 *	                   is dropped and xtc_exit_self(-1) reads CLEAN
 *	                   (test_sim_down_kind: misclassified or missing).
 *	 31  FAULTKIND -- proc.c drops the contained-fault override, so a
 *	                   fault in a user recovery frame reads EXIT
 *	                   (test_sim_down_kind).
 *	 32  INITEXIT  -- svr.c returns normally after a failed init, so the
 *	                   server's DOWN reads CLEAN (test_sim_down_kind).
 *	 92  RCU_EPOCH_STORE -- rcu.c advances the epoch with a load and
 *	                   a store, so concurrent writers lose advances
 *	                   (test_sim_rcu).
 *	 93  RCU_RECLAIM_ALIAS -- rcu.c empties a whole epoch bucket, so a
 *	                   writer that waited frees a newer retirement
 *	                   under its reader (test_sim_rcu).
 *	141  RCU_DEAD_KEEP -- rcu.c keeps the reader slot of a fiber
 *	                   killed inside its read side, so synchronize waits
 *	                   for it forever (test_sim_rcu).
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

/*
 * XTC_DST_BUG(n) is 1 iff the build activated planted bug n.  Zero in
 * every normal build (XTC_DST_INJECT_BUG undefined), so all injection
 * sites vanish.  Exactly one bug is active per injected build.
 */
#if defined(XTC_DST_INJECT_BUG)
# define XTC_DST_BUG(n)  ((XTC_DST_INJECT_BUG) == (n))
#else
# define XTC_DST_BUG(n)  (0)
#endif

/* Symbolic ids (keep in sync with scripts/dst-bug-inject.sh). */
#define XTC_DST_BUG_LOSTWAKE   1   /* proc.c: drop a mailbox waker fire */
#define XTC_DST_BUG_LOCKEXCL   2   /* lock_mgr.c: grant a conflicting lock */
#define XTC_DST_BUG_NODURABLE  3   /* wal.c: skip fdatasync, still ack */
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
#define XTC_DST_BUG_WALKILL    17  /* wal.c: commit not masked against kills */
#define XTC_DST_BUG_IDXSKIP    18  /* xstore.c: an index rebuild skips one index */
#define XTC_DST_BUG_EVICTNOWB  19  /* bufmgr.c: evict a dirty page unwritten */
#define XTC_DST_BUG_OCKDROP    20  /* wal.c: an online-checkpoint copy round drops its last frame */
#define XTC_DST_BUG_PRUNEHZN   21  /* xstore.c: prune-on-write deletes the version at the horizon */
#define XTC_DST_BUG_SHIFTLO    22  /* btree.c: a resumed cursor skips the lo-fence re-check */
#define XTC_DST_BUG_GCBATCH    23  /* xstore.c: version GC forgets its row at a batch boundary */
#define XTC_DST_BUG_UNIQPROBE  72  /* xstore.c: a failed UNIQUE probe reads as "no duplicate" */
#define XTC_DST_BUG_LONGKEY    73  /* xstore.c: a key longer than a B-tree key is not indexed */
#define XTC_DST_BUG_IDREUSE    79  /* xstore.c: a new table / index takes a dropped one's id */
#define XTC_DST_BUG_OVFSKIP    221 /* xstore.c: the GC horizon scan skips the snapshot overflow list */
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
 * 25 SCOPE_UNMASKED_FIN: xtc_scope_close detaches the recovery marker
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

#define XTC_DST_BUG_EXITNEG 30   /* proc.c: reason+1 kill/exit encoding */
#define XTC_DST_BUG_FAULTKIND 31 /* proc.c: user-frame fault reads EXIT */
#define XTC_DST_BUG_INITEXIT 32  /* svr.c: failed init returns CLEAN */

/*
 * 33 FSMCALL_NOLIVE: xtc_fsm_call waits for its reply with no check that
 * the machine is alive, as 2.1.2 did, so a call made just before the
 * machine exits, is killed or stops waits out its whole timeout
 * (test_sim_fsm_call: "a call outlived the machine").
 */
#define XTC_DST_BUG_FSMCALL_NOLIVE 33

/*
 * 34 SIM_DROP_LATE: a send the simulator's net latency puts in flight is
 * admitted without a look at the mailbox (the 2.1.2 shape) and, when it
 * lands in a mailbox that filled meanwhile, dropped although its sender
 * was told XTC_OK (test_sim_net_inflight: "a message sent with XTC_OK
 * was lost").
 */
#define XTC_DST_BUG_SIM_DROP_LATE 34

/*
 * 35 RCU_SLOT_GEN: a fiber's read-side uses the reader slot cached in its
 * task without checking the registry generation, so after an
 * xtc_rcu_fini + xtc_rcu_init it publishes into a freed, unregistered
 * slot and synchronize frees a node under it (test_sim_rcu reinit phase:
 * "a fiber that lived through xtc_rcu_fini was invisible").
 */
#define XTC_DST_BUG_RCU_SLOT_GEN 35

/*
 * 36 FDONLY_STALE: xtc_recv arms its waker without clearing the
 * mail-blind bit an earlier __xtc_proc_wait_fd_only set, so a receive
 * after such a wait is never woken by mail (test_sim_wait_fd_only: "a
 * receive after a mail-blind wait was never woken").
 */
#define XTC_DST_BUG_FDONLY_STALE 36

/*
 * 37..62 are main's (2.2) ids; these keep main's numbers so a planted
 * bug means the same thing on both branches.
 *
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
 * 67 PART_SYSDROP: the simulator's partition cuts system messages too, so
 * a monitor's DOWN or a link's EXIT from a proc on an isolated loop is
 * dropped for good (test_sim_partition: "a DOWN or link EXIT was lost
 * under a partition").
 */
#define XTC_DST_BUG_PART_SYSDROP 67

/*
 * 68 SIM_OFFLOOP_WAIT: a timed wait on the simulator's own thread off a
 * fiber behaves as in 2.1.2: it takes its deadline from the wall clock,
 * so a test's xtc_notify_wait, xtc_future_wait or timed lock between
 * xtc_sim_activate and xtc_sim_deactivate trips the determinism guard
 * (test_sim_offloop_wait: "a timed wait off a fiber did not return at
 * once").
 */
#define XTC_DST_BUG_SIM_OFFLOOP_WAIT 68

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
 * 141 RCU_DEAD_KEEP: a fiber that ends inside an RCU read side (a kill
 * or an exit unwinds past its read_unlock) keeps its reader slot, so
 * every later synchronize waits for a reader that can never leave
 * (test_sim_rcu: "a killed reader held a grace period open").
 */
#define XTC_DST_BUG_RCU_DEAD_KEEP 141

/*
 * 229 REPLYCAP: the reply of xtc_svr_reply, xtc_fsm_reply and the
 * supervisor's add_child to a waiting in-proc caller obeys the caller's
 * mailbox_cap and the spurious-full buggify again, so a refused reply is
 * lost and a caller with timeout -1 waits forever on a live server
 * (davros report 41; test_sim_svr_full: "a call was never answered").
 */
#define XTC_DST_BUG_REPLYCAP 229

/*
 * 252 LWHELD: the lwlock held-list is keyed by the thread again, not by
 * the running fiber, so a fiber that never took a lock sees another
 * fiber's hold as its own (test_sim_lwlock: "a fiber saw another
 * fiber's hold").
 */
#define XTC_DST_BUG_LWHELD 252

/*
 * 251 ABORTGRANT: a release grants the lock to an aborted waiter (a
 * deadlock victim, or a locker failchk'd while it waits) that has not run
 * yet, and an aborted waiter holds new requests back, so the lock ends up
 * held by nobody and the next request is refused (test_sim_lockmgr:
 * "a lock released before its aborted waiter ran was lost").
 */
#define XTC_DST_BUG_ABORTGRANT 251

/*
 * 291 TNT_STOP_UNLATCHED: xtc_tnt_stop does not record a request that
 * finds no running system, so a stop made before xtc_tnt_start (a signal
 * during start-up) is lost and the system runs (test_sim_tnt: "STOP").
 */
#define XTC_DST_BUG_TNT_STOP_UNLATCHED 291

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
 * failed.  test_sim_sup_strategy's "a child whose restart failed was
 * lost" check fires.
 */
#define XTC_DST_BUG_SUP_RESPAWN_LOST 308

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
 * 310 POLL_RUNS_ONLY: loop.c counts runs between two fairness polls and
 * not the time they take, so beside a fiber that computes for 10 ms at a
 * time a ready fd and a due timer wait for 64 runs, 0.64 s
 * (test_sim_sched: "a compute fiber held a timer").
 */
#define XTC_DST_BUG_POLL_RUNS_ONLY 310

/*
 * 311 POLL_AFTER_REQUEUE: loop.c makes the fairness poll that is due by
 * time after it has queued the fiber whose run just ended, so whatever
 * the poll wakes waits for one more of that fiber's runs, every time
 * (test_sim_sched: "a compute fiber held a timer").
 */
#define XTC_DST_BUG_POLL_AFTER_REQUEUE 311

/*
 * 313 POLL_UNYIELDED: loop.c polls after every long run and not only after
 * one that yielded, so on a loop that is merely busy with requests of 1 ms
 * the queue grows to every ready connection in front of each timer and
 * message (test_sim_sched: "a busy loop held").
 */
#define XTC_DST_BUG_POLL_UNYIELDED 313

#endif /* XTC_DST_INJECT_H */
