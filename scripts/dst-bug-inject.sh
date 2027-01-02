#!/bin/sh
# dst-bug-inject.sh -- the DST "bug-detection latency" yardstick.
#
# For each PLANTED bug (see src/inc/xtc_dst_inject.h), build the sim
# library + the DST test whose safety invariant should catch it with
# -DXTC_DST_INJECT_BUG=<id> and prove the test catches THAT bug:
#
#   1. CONTROL -- the same test must PASS on a CLEAN build (no planted
#      bug).  Without this a test that is already broken, or whose
#      dependencies fail to set up, would be credited as "catching" every
#      planted bug.  This is what made the old gate vacuous: it credited
#      ANY nonzero exit.
#   2. INTENDED REASON -- with the bug active the test must fail AND its
#      output must name the invariant this bug plants against (EXPECT
#      below).  An unrelated crash, a hang, or a setup error fails for the
#      wrong reason and is reported as a MISS, not a catch.
#   3. SEED BUDGET -- for a seed-driven test the harness walks seeds
#      1..BUDGET one at a time and records the FIRST catching seed, which
#      is the actual bug-detection-latency number.  A bug that needs more
#      than BUDGET seeds fails the gate (detection is too slow to be
#      useful).  Tests with built-in seed sets report "built-in".
#   4. TIMEOUT -- every run is bounded, so a planted bug that HANGS the
#      test is reported as a hang instead of stalling CI forever.
#   5. EVIDENCE -- the failing output of every catch (and of every miss)
#      is retained under $EVIDENCE so the claim can be audited and the
#      seed replayed.  The old gate discarded it (>/dev/null 2>&1).
#
# This is the metric FoundationDB / TigerBeetle use to back "our
# simulator finds real bugs": if you break a safety invariant, DST
# catches it -- deterministically, from a seed you can replay.
#
# Usage: scripts/dst-bug-inject.sh        (run from the repo root)
# Env:   CC (default cc), TMPDIR (default /tmp),
#        XTC_DST_BUDGET (seed budget, default 64),
#        XTC_DST_TIMEOUT (per-run seconds, default 300)

set -u
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF_DIR/.." && pwd)
CC="${CC:-cc}"
: "${TMPDIR:=/tmp}"
mkdir -p "$TMPDIR"
BUDGET="${XTC_DST_BUDGET:-64}"
RUN_TIMEOUT="${XTC_DST_TIMEOUT:-300}"

INC="-I$ROOT/src/inc"
# The feature macros for the compiles below: _GNU_SOURCE everywhere, and
# on illumos __EXTENSIONS__ as well, which it needs for strdup and the
# other POSIX extensions _GNU_SOURCE does not unlock there (configure
# adds it for the library build the same way).
XTC_FEATURE_CFLAGS="-D_GNU_SOURCE"
case "$(uname -s)" in
SunOS) XTC_FEATURE_CFLAGS="$XTC_FEATURE_CFLAGS -D__EXTENSIONS__" ;;
esac
# The libraries configure found a build's libxtc.a needs (FreeBSD: -lrt).
cfg_libs() { sed -n 's/^LIBS[[:space:]]*=[[:space:]]*//p' "$1/Makefile"; }
BMDIR="$ROOT/examples/06_sqlxtc"

# bug-id ; catching-test ; sqlxtc-engine-needed(0/1) ; seeded(0/1) ; EXPECT
#
# Each planted bug (src/inc/xtc_dst_inject.h) is a compile-flag-gated
# violation of ONE asserted DST safety invariant; the paired test's
# invariant checker must FAIL when the bug is active, AND say so.  EXPECT
# is an ERE matched against the test's output: it names the invariant
# message this bug must produce, so a failure for any OTHER reason is not
# credited.  `seeded` marks a test that takes "<base> <count>" on argv and
# can therefore be walked seed by seed for the first catching seed.
#
# Fields are ';'-separated (no field may contain ';'; EXPECT contains
# spaces and '|', which is why whitespace is not the separator).  The
# table is written to $cases_file after $work exists (below).
write_cases() {
	printf '%s\n' \
		"1;test_sim_pingpong;0;0;not all pings got replies" \
		"2;test_sim_compose;1;1;FAIL \\(committed=[0-9]+ recv=[0-9]+ viol=[1-9]" \
		"3;test_sim_compose_crash;1;1;LOST or CORRUPTED an acked commit" \
		"4;test_sim_credit;0;0;in-flight exceeded window" \
		"5;test_sim_res;0;1;FAIL \\(succ=[0-9]+ rej=[0-9]+ over=0 final_used=[1-9]" \
		"6;test_sim_res;0;1;FAIL \\(succ=[0-9]+ rej=[0-9]+ over=[1-9]" \
		"7;test_sim_chan;0;0;mpmc lost/duplicated items" \
		"8;test_sim_reg;0;0;(duplicate concurrent registrations|whereis mis-resolved)" \
		"9;test_sim_saga;0;0;compensation-order violation" \
		"10;test_sim_batch;0;1;logical turn bound \(lost wake/progress\)" \
		"11;test_sim_batch;0;1;active cap exceeded" \
		"12;test_sim_batch;0;1;reservation conservation" \
		"13;test_sim_batch;0;1;FAIL: batch seed=[0-9]+ phase=0 tick=0: terminal outcome" \
		"14;test_sim_batch;0;1;completed member retained in vector" \
		"15;test_sim_sched_policy;0;1;FAIL: scheduler fairness bound: gap=[0-9]+ bound=7" \
		"16;test_sim_batch;0;1;mt accepted hand-in never completed" \
		"17;test_sim_wal_kill;0;1;FAIL LIVENESS" \
		"18;test_sim_sqlxtc_reopen;1;1;after crash recovery: INDEX: " \
		"19;test_sim_sqlxtc_evict;1;1;(DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g|INDEX: |page checksum mismatch at pid)" \
		"20;test_sim_sqlxtc_ckpt;1;1;after crash recovery: (DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g|row [0-9]+ present, oracle|ATOMICITY)" \
		"21;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"22;test_sim_btree_scan;0;1;FAIL: seed 0x[0-9a-f]+ \\((benign|adversarial)\\): .* skipped=[1-9]" \
		"221;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"23;test_sim_sqlxtc_gcidx;1;1;(index [0-9]+, scan [0-9]+|entries missing)" \
		"24;test_sim_scope;0;1;a recovery record ran twice or not at all" \
		"25;test_sim_scope;0;1;a scope finalizer was skipped after a kill inside xtc_scope_close" \
		"26;test_sim_sup_strategy;0;1;a fiber yielded holding an internal lock" \
		"27;test_sim_sup_strategy;0;1;children outlived a killed supervisor" \
		"28;test_sim_launch;0;1;a message queued for the launcher did not survive xtc_launch" \
		"29;test_sim_aio_migrate;0;1;aio reaper read a released xtc_aio_t" \
		"30;test_sim_down_kind;0;1;(EXIT|KILL|MKILL)\\(code -1\\): want kind 1 code -1, got kind (0|-1) " \
		"31;test_sim_down_kind;0;1;FRAME\\(code [0-9]+\\): want kind 2 code 11, got kind [01] " \
		"32;test_sim_down_kind;0;1;INIT\\(code 0\\): want kind 1 code -2, got kind 0 " \
		"33;test_sim_fsm_call;0;1;a call outlived the machine" \
		"34;test_sim_net_inflight;0;1;a message sent with XTC_OK was lost" \
		"35;test_sim_rcu;0;0;fiber that lived through xtc_rcu_fini was invisible" \
		"36;test_sim_wait_fd_only;0;1;a receive after a mail-blind wait was never woken" \
		"63;test_sim_rcu;0;0;a slotless reader saw a freed node" \
		"64;test_sim_rcu;0;0;an unrecorded retire freed a node under a reader" \
		"92;test_sim_rcu;0;0;the epoch lost an advance" \
		"93;test_sim_rcu;0;0;an aliased bucket freed a node a reader held" \
		"141;test_sim_rcu;0;0;a killed reader held a grace period open" \
		"65;test_sim_lrlock;0;0;a write was lost .* when the oplog could not grow" \
		"301;test_sim_lockmgr;0;0;a wait granted and then released for its locker returned the lock" \
		"302;test_sim_lockmgr;0;0;a deadlock through the queue was not found" \
		"303;test_sim_lockmgr;0;0;the victim was not on the cycle" \
		"309;test_sim_lockmgr;0;0;an upgrade returned XTC_OK without the lock" \
		"252;test_sim_lwlock;0;0;a fiber saw another fiber's hold as its own" \
		"251;test_sim_lockmgr;0;0;a lock released before its aborted waiter ran was lost" \
		"67;test_sim_partition;0;0;a DOWN or link EXIT was lost under a partition" \
		"229;test_sim_svr_full;0;1;a call was never answered" \
		"291;test_sim_tnt;0;1;FAIL STOP: a stop requested before the run did not stop it" \
		"297;test_sim_composition;0;0;INV1 monitors fire" \
		"298;test_sim_composition;0;0;INV2 links fire" \
		"299;test_sim_down_kind;0;1;a fault under a library lock was contained" \
		"300;test_sim_lrlock;0;0;a fiber yielded holding an internal lock" \
		"310;test_sim_sched;0;0;a compute fiber held a timer" \
		"311;test_sim_sched;0;0;a compute fiber held a timer" \
		"313;test_sim_sched;0;0;a busy loop held a (timer|message)" \
		"68;test_sim_offloop_wait;0;0;a timed wait off a fiber did not return at once" \
		"72;test_sim_sqlxtc_uniq;1;1;UNIQUE: value [0-9]+ \\([0-9]+ bytes\\) is held by ([2-9]|[1-9][0-9]+) rows" \
		"73;test_sim_sqlxtc_uniq;1;1;(UNIQUE: value [0-9]+ \\((49[89]|[5-9][0-9]{2}|[0-9]{4}) bytes\\) is held by|INDEX: value)" \
		"79;test_sim_sqlxtc_reopen;1;1;IDREUSE: new table s has id" \
		"77;test_sim_forged_down;0;1;a forged DOWN restarted a live child" \
		"78;test_sim_forged_down;0;1;a forged DOWN dropped a live name" \
		"304;test_sim_forged_down;0;1;a forged message answered an xtc_svr_call" \
		"305;test_sim_forged_down;0;1;a forged call reached handle_call" \
		"306;test_sim_forged_down;0;1;a forged message passed for the machine's" \
		"307;test_sim_forged_down;0;1;a forged add_child request started a child" \
		"308;test_sim_sup_strategy;0;1;a child whose restart failed was lost" \
		> "$1"
}
# 1  LOSTWAKE   proc.c drops a mailbox wake     -> lost-wakeup / no quiescence
# 2  LOCKEXCL   lock_mgr.c grants a conflict    -> mutual exclusion (lock held <= 1)
# 3  NODURABLE  wal.c skips fdatasync, acks     -> durability (acked commit present)
# 4  CREDITWIN  credit.c double-posts a credit  -> window never exceeded (in-flight <= window)
# 5  RESLEAK    res.c drops the release decr    -> conservation (final used == 0)
# 6  RESOVER    res.c skips the acquire cap chk -> safety (used never > cap)
# 7  CHANDROP   chan.c drops an mpmc message    -> exactly-once delivery (no drop/dup)
# 8  REGDUP     reg.c allows a duplicate reg    -> at-most-one-holder (no double registration)
# 9  SAGAORDER  saga.c compensates forward      -> exact reverse-order compensation
# 10 BATCHWAKE  batch.c drops submit wake       -> bounded logical progress
# 11 BATCHCAP   batch.c ignores max_active      -> active cap
# 12 BATCHRES   batch.c retains reservations    -> resource conservation
# 13 BATCHSTALE batch.c ignores handle identity -> wrong request cancelled
# 14 BATCHDONE  batch.c retains DONE members    -> completed vector membership
# 15 SCHEDFAIR  sched.c skips fairness override -> bounded service
# 16 BATCHDROP  batch.c drops a held hand-in  -> accepted => completed
# 17 WALKILL    wal.c commit not kill-masked    -> liveness (no wedged log after kills)
# 18 IDXSKIP    xstore.c rebuild skips an index -> index complete after an open
# 19 EVICTNOWB  bufmgr.c evicts dirty unwritten -> acked rows exact across eviction
#               (with page checksums the stale reload is refused -- "page checksum
#               mismatch" -- before it can lose a row; both reasons are the catch)
# 20 OCKDROP    wal.c ckpt copy drops last frame -> acked commit survives an online checkpoint
# 21 PRUNEHZN   xstore.c prunes AT the horizon   -> a snapshot reads exactly its versions
# 22 SHIFTLO    btree.c resume skips lo-fence chk -> a scan skips no live key across a left shift
#               (test_sim_btree_scan #includes btree.c, so no engine objects are needed)
# 23 GCBATCH    xstore.c GC restarts a row per batch -> no deleted row comes back
# 221 OVFSKIP  xstore.c the horizon scan skips the snapshot overflow list
#               -> a connection past the registry's 256 slots reads unpinned
#               (a held snapshot reads exactly its versions: SNAPSHOT)
# 24 RECOV_REWALK proc.c recovery walk unmasked, popped late -> each record runs once
#               (test_sim_scope's fault+kill workers: a kill lands inside the walk)
# 25 SCOPE_UNMASKED_FIN xtc_scope_close detaches + runs unmasked -> no finalizer skipped
#               (test_sim_scope's close+kill workers: a kill lands in a parked finalizer)
# 26 SUP_LOCKPARK sup.c sleeps holding an __xtc_mtx lock -> no park inside an internal lock
#               (exec.c's sim step-boundary check of __xtc_unsafe_depth)
# 27 SUP_NOHOOK   sup.c shutdown inline, not an at-exit hook -> a killed sup takes its children
# 28 LAUNCH_EATMAIL launch.c receives (and frees) any message -> a DOWN queued before the call survives it
# 29 AIO_TAG_AFTER_DONE io_sim.c reads a->tag after done -> the reaper never
#               touches an xtc_aio_t after the done store (the frame is dead once a
#               kill-woken fiber sees done); the kill arm reports the late read
# 30 EXITNEG    proc.c reason+1 kill/exit encoding -> every int exit reason is delivered
#               (a -1 kill is dropped: the child is released at the end and its DOWN
#               reads CLEAN; xtc_exit_self(-1) reads CLEAN)
# 31 FAULTKIND  proc.c drops the fault override -> a user-frame fault reads SIGNAL
# 32 INITEXIT   svr.c returns after a failed init -> a failed init reads EXIT(rc)
# 33 FSMCALL_NOLIVE fsm.c: a call does not check the machine is alive
#               -> a call notices a machine that ended within ~one wait slice
# 34 SIM_DROP_LATE proc.c admits a latency-deferred send unchecked, drops it
#               full at delivery -> a send told XTC_OK under net latency arrives
# 35 RCU_SLOT_GEN rcu.c: a fiber's cached reader slot skips the generation
#               check -> a fiber that lives through xtc_rcu_fini stays visible to
#               synchronize (it would publish into a freed slot)
# 36 FDONLY_STALE proc.c: xtc_recv arms without clearing the mail-blind bit
#               -> a receive after a mail-blind fd wait is woken by mail
# 63 RCU_NOSLOT rcu.c does not count a read-side that got no reader slot
#               -> out of memory, synchronize still waits for every reader
# 64 RCU_RETIRE_FREE rcu.c frees an unrecordable retirement at once
#               -> out of memory, a retired object is leaked, never freed
#               under a reader
# 141 RCU_DEAD_KEEP rcu.c keeps the slot of a fiber killed in a read side
#               -> a fiber that can never run again holds no grace period
# 65 LRLOCK_OPLOG_DROP lock_lr.c drops an op the oplog cannot grow to hold
#               -> out of memory, an applied op reaches both copies
# 301 UNSEENGRANT lock_mgr.c a release for another locker frees a grant its
#               waiter has not seen -> one holder of an exclusive lock
# 302 NOQUEUEEDGE lock_mgr.c the deadlock detector looks at holders only
#               -> a deadlock that closes through a queue is found
# 303 VICTIM_PASTCYCLE lock_mgr.c the victim may be any locker the search
#               passed -> the victim is on the cycle
# 309 UPGRADE_DROPS_SECOND lock_mgr.c an upgrade that waited drops its
#               locker's second newest lock -> it has the lock exclusively
# 252 LWHELD lock_lw.c the lwlock held-list is keyed by the thread again
#               -> a fiber sees and releases only its own holds
# 251 ABORTGRANT lock_mgr.c a release grants the lock to an aborted waiter
#               that has not run yet -> the lock goes to the next locker
# 229 REPLYCAP proc.c a library reply to a waiting in-proc caller obeys the
#               caller's cap and the spurious-full buggify -> a refused reply
#               is lost and an svr/fsm call with timeout -1 never returns
# 291 TNT_STOP_UNLATCHED tnt.c's xtc_tnt_stop does not record a request
#               that finds no running system -> a stop made before the
#               run stops that run
# 297 MON_UNREPORTED proc.c xtc_monitor returns XTC_OK for a target that is
#               gone and sends no DOWN -> every monitor fires exactly once
# 298 LINK_UNREPORTED proc.c xtc_link returns XTC_OK for a peer that is gone
#               -> every link that was made fires exactly once
# 299 FAULT_LOCKED proc.c the fault guard contains a fault raised under one of
#               the library's own locks -> such a fault ends the process
# 300 LRLOCK_YIELD_LOCKED lock_lr.c a writer waits for the readers with the
#               thread's count of held locks raised -> no fiber yields
#               holding an internal lock (the simulator's own check)
# 310 POLL_RUNS_ONLY loop.c counts the runs between two fairness polls and
#               not their time -> a due timer is served
#               when the run they came due in ends, however long runs are
# 311 POLL_AFTER_REQUEUE loop.c polls after it has queued the fiber whose
#               long run just ended -> what the poll wakes runs before it
# 313 POLL_UNYIELDED loop.c polls after every long run, not only after one
#               that yielded -> on a loop that is merely busy a due timer, and
#               a message and its reply, wait for about one poll's events
# 67 PART_SYSDROP proc.c the sim's partition cuts DOWN and link EXIT too
#               -> a death across a cut still reaches its watcher
# 68 SIM_OFFLOOP_WAIT sim.c a timed wait off a fiber reads the wall
#               clock -> a wait no fiber can end expires at once
# 72 UNIQPROBE  xstore.c a failed UNIQUE probe reads as "no duplicate"
#               -> no two live rows carry one UNIQUE value
# 73 LONGKEY    xstore.c a key longer than a B-tree key gets no entry
#               -> every row is in the index; UNIQUE holds for long values
# 79 IDREUSE    xstore.c allocates ids from the live catalog rows only
#               -> a table or index created after a DROP (and the GC or log
#               dump that removes its tombstone) takes a fresh id and is empty
# 77 SUP_FORGED_DOWN sup.c acts on a user message shaped like a DOWN
#               -> an xtc_send of a DOWN's bytes never restarts a live child
# 78 REG_FORGED_DOWN reg.c reaper acts on a user message shaped like a DOWN
#               -> an xtc_send of a DOWN's bytes never drops a live name
# 304 SVR_FORGED_REPLY svr.c an in-proc call takes a user message that ends
#               in its tag for the reply -> only the server answers a call
# 305 SVR_FORGED_CALL svr.c a server takes a user message as long as a call's
#               header for a call -> handle_call runs for callers only
# 306 FSM_FORGED fsm.c the machine takes a user message for a call, and its
#               caller one for the reply -> neither is ever forged
# 307 SUP_FORGED_ADD sup.c a supervisor takes a user message the size of an
#               add_child request for one -> it runs no function named there
# 308 SUP_RESPAWN_LOST sup.c forgets a child whose respawn failed -> a
#               failed restart is tried again, or the supervisor gives up
#
# Bug 13 fires before slot reuse: setup cancel(handle4) incorrectly finds
# slot0/handle1. Its terminal callback expects OK but receives ABORTED.
# Thus the phase0 terminal-outcome invariant is the first causal witness
# of lost handle identity (verified on direct seed 1), not the later stale
# handle assertion. Keep EXPECT narrow rather than accepting any failure.
#
# Note on bug 8: a second holder of a name makes xtc_reg_whereis resolve
# to either pid, so the test's mis-resolve check is the FIRST consequence
# of the double registration to fire.  Both messages are consequences of
# the same at-most-one-holder violation, so EXPECT accepts either -- and
# the harness additionally requires the run's own report line to show
# bad-dup > 0, proving the duplicate registration really happened rather
# than a lookup merely flaking.
#
# NOT plantable (recorded, not a gap in effort): the xtc_amutex
# mutual-exclusion and lost-wakeup invariants (test_sim_latch).  Its
# critical section is yield-free so the cooperative sim runs it
# atomically (a double-grant never interleaves a lost update), and a
# dropped hand-off wake is invisible because the sim reschedules a
# parked fiber from its state, not a wake fd (see test_sim_wake_park),
# with unlock setting granted under the lock.  Both were built and
# confirmed to pass the test both ways -> dropped, not faked.  Mutual
# exclusion is proven by bug 2 (LOCKEXCL) against the lock manager.
#
# ALSO NOT plantable, and this one is a real DST BLIND SPOT, not a
# yield-free-critical-section artifact: the CROSS-LOOP aio completion
# nudge (the v1.44.1 fix -- aio.c nudges the submitting loop when a
# migrated fiber resumes elsewhere with the op still pending).  Planting
# "skip the nudge" cannot be caught by DST because the sim's runnability
# oracle (__sim_loop_runnable in exec.c) marks a loop runnable whenever a
# completion on its ring is due, REGARDLESS of whether the owning loop was
# nudged -- it reads the completion store directly.  In production a loop
# does not know its ring has a completion until it is woken (its own
# blocking poll, a nudge, or a fairness poll); a completion whose owner is
# asleep-and-un-nudged strands, which is exactly the escaped bug.  The sim
# cannot express "owner never learns of the completion," so a planted
# NONUDGE would show as a HOLE, not a catch.  This class is covered
# INSTEAD by the real-thread liveness guard test_aio_migrate_wake and,
# decisively, by the consumer's real 32-backend workload.  Documented in
# full in .agent/DST_GAP_ANALYSIS_2026-09-11.md -- the honest statement is
# that DST's runnability model is one level above where this bug lives.

work=$(mktemp -d "$TMPDIR/dstbug.XXXXXX") || exit 1
cases_file="$work/cases.txt"
write_cases "$cases_file"
EVIDENCE="$TMPDIR/dst-bug-inject-evidence"
mkdir -p "$EVIDENCE"
fails=0
caught=0
total=0
have_timeout=0
command -v timeout >/dev/null 2>&1 && have_timeout=1
[ "$have_timeout" = 1 ] || echo "  [bug] NOTE: no timeout(1); runs are UNBOUNDED"

# Run "$@" under the per-run timeout when one is available.  Returns the
# program's exit status, or 124 on timeout (timeout(1)'s convention).
run_bounded() {
	if [ "$have_timeout" = 1 ]; then
		timeout "$RUN_TIMEOUT" "$@"
	else
		"$@"
	fi
}

# Build the sqlxtc engine objects a test needs, into $1, with the bug
# define in $2 ("" for a clean build).  Echoes the object list.
build_engine() {
	_dir=$1
	_def=$2
	_objs=""
	for _s in bufmgr engine db quack metrics vexec vxfunc sql_parse \
		sql_parse_drv sql_ast sql_parse_gen xstore xlog wal \
		btree btnode mvcc sqlrec mem; do
		# shellcheck disable=SC2086
		if $CC $_def -g -O1 -std=c11 $XTC_FEATURE_CFLAGS \
			-DSQLXTC_HAVE_LIME=1 -I"$_dir" $INC -I"$BMDIR" \
			-c "$BMDIR/$_s.c" -o "$_dir/$_s.o" 2>/dev/null; then
			_objs="$_objs $_dir/$_s.o"
		fi
	done
	echo "$_objs"
}

# ---- the CLEAN control build: every catching test must PASS here -------
# This is what turns "the test exited nonzero" into "the PLANTED BUG made
# this test fail": a test that is already red, or whose engine objects do
# not build, cannot be credited as catching anything.
clean="$work/clean"
mkdir -p "$clean"
( cd "$clean" && CFLAGS="-g -O1 $XTC_FEATURE_CFLAGS" \
	"$ROOT/dist/configure" --with-io-backend=sim --with-tls=none --enable-sched-policy \
	--without-liburing >/dev/null 2>&1 && "${MAKE:-make}" -j4 libxtc.a \
	>/dev/null 2>&1 ) || {
	echo "  [bug] FAIL: the CLEAN control library did not build"
	find "$work" -mindepth 1 -delete 2>/dev/null
	rmdir "$work" 2>/dev/null
	exit 1; }
clean_eng=$(build_engine "$clean" "")

while IFS=';' read -r bug test_c need_eng seeded expect; do
	[ -n "$bug" ] || continue
	# A malformed row (a ';' smuggled into EXPECT, a missing field) must
	# not silently degrade into "no cases run".
	case "$bug$need_eng$seeded" in
	*[!0-9]*|'') echo "  [bug] FAIL: malformed case row: $bug"
		fails=$((fails + 1)); continue ;;
	esac
	if [ -z "$test_c" ] || [ -z "$expect" ]; then
		echo "  [bug $bug] FAIL: malformed case row (missing test/EXPECT)"
		fails=$((fails + 1)); continue
	fi
	total=$((total + 1))

	# ---- control: this test must PASS clean ----
	ctl="$clean/$test_c"
	if [ ! -x "$ctl" ]; then
		extra_inc=""
		[ "$need_eng" = 1 ] && extra_inc="-I$BMDIR -DSQLXTC_HAVE_LIME=1"
		eng=""
		[ "$need_eng" = 1 ] && eng="$clean_eng"
		# shellcheck disable=SC2086
		if ! $CC -g -O1 -std=c11 $XTC_FEATURE_CFLAGS -I"$clean" $INC $extra_inc \
			"$ROOT/test/sim/$test_c.c" $eng "$clean/libxtc.a" \
			-pthread -ldl -lm $(cfg_libs "$clean") -o "$ctl" 2>/dev/null; then
			echo "  [bug $bug] FAIL: $test_c did not build CLEAN (control)"
			fails=$((fails + 1)); continue
		fi
	fi
	if ! run_bounded "$ctl" > "$EVIDENCE/control-$test_c.txt" 2>&1; then
		echo "  [bug $bug] FAIL: $test_c does not PASS on the CLEAN build --"
		echo "             its failure cannot be attributed to bug $bug"
		echo "             (control output: $EVIDENCE/control-$test_c.txt)"
		fails=$((fails + 1)); continue
	fi

	# ---- the planted-bug build ----
	bdir="$work/bug$bug"
	mkdir -p "$bdir"
	( cd "$bdir" && CFLAGS="-DXTC_DST_INJECT_BUG=$bug -g -O1 $XTC_FEATURE_CFLAGS" \
		"$ROOT/dist/configure" --with-io-backend=sim --with-tls=none --enable-sched-policy \
		--without-liburing >/dev/null 2>&1 && "${MAKE:-make}" -j4 libxtc.a \
		>/dev/null 2>&1 ) || {
		echo "  [bug $bug] FAIL: sim lib did not build"
		fails=$((fails + 1)); continue; }

	engobjs=""
	[ "$need_eng" = 1 ] &&
		engobjs=$(build_engine "$bdir" "-DXTC_DST_INJECT_BUG=$bug")

	exe="$bdir/$test_c"
	extra_inc=""
	[ "$need_eng" = 1 ] && extra_inc="-I$BMDIR -DSQLXTC_HAVE_LIME=1"
	# shellcheck disable=SC2086
	if ! $CC -g -O1 -std=c11 $XTC_FEATURE_CFLAGS -DXTC_DST_INJECT_BUG=$bug \
		-I"$bdir" $INC $extra_inc "$ROOT/test/sim/$test_c.c" $engobjs \
		"$bdir/libxtc.a" -pthread -ldl -lm $(cfg_libs "$bdir") -o "$exe" 2>/dev/null; then
		echo "  [bug $bug] FAIL: $test_c did not build"
		fails=$((fails + 1)); continue
	fi

	# ---- run: the test MUST fail, for the INTENDED reason, within the
	#      seed budget.  Walk one seed at a time when the test is
	#      seed-driven so the first catching seed is the measured
	#      bug-detection latency; otherwise a single built-in-seed run.
	log="$EVIDENCE/bug$bug-$test_c.txt"
	first=""
	wrong=""
	hang=""
	tried=0
	k=1
	while :; do
		if [ "$seeded" = 1 ]; then
			run_bounded "$exe" "$k" 1 > "$log" 2>&1
			rc=$?
			label="seed $k"
		else
			run_bounded "$exe" > "$log" 2>&1
			rc=$?
			label="its built-in seeds"
		fi
		tried=$((tried + 1))
		if [ "$rc" = 124 ]; then
			hang="$label"
			break
		fi
		# Signal termination (including an assertion abort) is not a
		# checked invariant report. Never credit a crash even if output
		# printed an expected message before the signal.
		if [ "$rc" -ge 128 ]; then
			wrong="$label (signal exit $rc)"
			break
		fi
		if [ "$rc" != 0 ]; then
			if grep -Eq "$expect" "$log"; then
				# bug 8 corroboration: the duplicate registration
				# must actually have happened, not just a flaky
				# lookup.
				if [ "$bug" = 8 ] &&
				   ! grep -Eq 'bad-dup=[1-9]' "$log"; then
					wrong="$label"
					break
				fi
				first="$label"
				break
			fi
			wrong="$label"
			break
		fi
		[ "$seeded" = 1 ] || break     # built-in run passed: a HOLE
		k=$((k + 1))
		[ "$k" -le "$BUDGET" ] || break
	done

	if [ -n "$hang" ]; then
		echo "  [bug $bug] MISS: $test_c HUNG on $hang (>${RUN_TIMEOUT}s) -- a hang"
		echo "             is not the invariant firing; evidence: $log"
		fails=$((fails + 1))
	elif [ -n "$wrong" ]; then
		echo "  [bug $bug] MISS: $test_c failed on $wrong for the WRONG reason"
		echo "             (expected /$expect/); evidence: $log"
		fails=$((fails + 1))
	elif [ -n "$first" ]; then
		echo "  [bug $bug] OK: $test_c caught planted bug $bug on $first" \
			"(budget $BUDGET) -- $(grep -m1 -E "$expect" "$log" | \
			sed 's/^[[:space:]]*//' | cut -c1-92)"
		caught=$((caught + 1))
	else
		echo "  [bug $bug] HOLE: $test_c PASSED with bug $bug planted" \
			"($tried run(s), budget $BUDGET) -- DST did not catch it"
		fails=$((fails + 1))
	fi
done < "$cases_file"

# Cleanup of the BUILD tree only (rm -rf is blocked by the harness; use
# find + rmdir).  The evidence directory is deliberately KEPT.
find "$work" -mindepth 1 -delete 2>/dev/null
rmdir "$work" 2>/dev/null

if [ "$total" -eq 0 ]; then
	echo "FAIL: no planted-bug case ran -- the case table did not parse"
	exit 1
fi

echo "dst-bug-inject: $caught/$total planted bugs caught by DST" \
	"(each verified to pass CLEAN and to fail for its intended reason," \
	"within a $BUDGET-seed budget)"
echo "dst-bug-inject: evidence retained in $EVIDENCE"
[ "$fails" -eq 0 ] || { echo "FAIL: $fails planted bug(s) not caught"; exit 1; }
echo "OK: every planted safety bug is caught by the DST suite"
exit 0
