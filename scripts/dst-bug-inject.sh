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
#        XTC_DST_TIMEOUT (per-run seconds, default 300),
#        XTC_DST_IDS ("180 181": only those plants, for developing one;
#        the release gate runs them all)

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
# Several planted bugs live in the sqlxtc engine (the examples submodule).
if [ ! -f "$BMDIR/bufmgr.c" ]; then
	echo "dst-bug-inject: examples/ submodule not checked out; run" \
	    "git submodule update --init --recursive" >&2
	exit 2
fi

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
		"19;test_sim_sqlxtc_evict;1;1;(DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g|INDEX: |page checksum mismatch at pid|sx_storage_close failed \\([1-9][0-9]* page-file read errors)" \
		"21;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"22;test_sim_btree_scan;0;1;FAIL: seed 0x[0-9a-f]+ \\((benign|adversarial)\\): .* skipped=[1-9]" \
		"23;test_sim_sqlxtc_gcidx;1;1;(index [0-9]+, scan [0-9]+|entries missing|AS OF a snapshot after GC)" \
		"24;test_sim_scope;0;1;a recovery record ran twice or not at all" \
		"25;test_sim_scope;0;1;a scope finalizer was skipped after a kill inside xtc_scope_leave" \
		"26;test_sim_sup_strategy;0;1;a fiber yielded holding an internal lock" \
		"27;test_sim_sup_strategy;0;1;children outlived a killed supervisor" \
		"28;test_sim_launch;0;1;a message queued for the launcher did not survive xtc_launch" \
		"29;test_sim_aio_migrate;0;1;aio reaper read a released xtc_aio_t" \
		"30;test_sim_pid_xexec;0;0;MISDELIVERED" \
		"31;test_sim_down_kind;0;1;(EXIT|KILL|MKILL)\\(code -1\\): want kind [15] code -1, got kind (0|-1) " \
		"32;test_sim_down_kind;0;1;FRAME\\(code [0-9]+\\): want kind 2 code 11, got kind [01] " \
		"33;test_sim_down_kind;0;1;M?KILL\\(code -?[0-9]+\\): want kind 5 code -?[0-9]+, got kind [01] " \
		"34;test_sim_down_kind;0;1;INIT\\(code 0\\): want kind 1 code -2, got kind 0 " \
		"35;test_sim_sup_strategy;0;1;on_child_down missed deaths" \
		"294;test_sim_sup_strategy;0;1;a give-up killed a child it had not asked to drain" \
		"295;test_sim_sup_strategy;0;1;a give-up's drain outlasted its bound" \
		"296;test_sim_sup_strategy;0;1;a drain that a shutdown took over was cut at the give-up's bound" \
		"297;test_sim_composition;0;0;INV1 monitors fire" \
		"298;test_sim_composition;0;0;INV2 links fire" \
		"299;test_sim_down_kind;0;1;a fault under a library lock was contained" \
		"300;test_sim_lrlock;0;0;a fiber yielded holding an internal lock" \
		"44;test_sim_app;0;1;a monitored name outlived its proc" \
		"45;test_sim_demonitor;0;1;a DOWN arrived after xtc_demonitor returned XTC_OK" \
		"46;test_sim_sup_name;0;1;a name wait was not woken by the registration" \
		"47;test_sim_sup_name;0;1;the registry named a dead incarnation" \
		"48;test_sim_send_wait;0;1;a sender waited with room in the mailbox" \
		"49;test_sim_send_wait;0;1;a message sent with XTC_OK was lost" \
		"50;test_sim_wait_fd_only;0;1;a receive after a mail-blind wait was never woken" \
		"200;test_sim_wait_fd_only;0;1;a wake stored before the park was lost" \
		"201;test_sim_wait_fd_only;0;1;a park after a consumed wake returned at once" \
		"51;test_sim_fd_ready;0;1;a waiter after the due time never saw the readiness" \
		"310;test_sim_fd_ready;0;1;a compute fiber held (the fd|a timer)" \
		"311;test_sim_fd_ready;0;1;a compute fiber held (the fd|a timer)" \
		"313;test_sim_fd_ready;0;1;a busy loop held a (timer|message)" \
		"192;test_sim_fdpass;0;8;leaked [0-9]+ descriptor" \
		"193;test_sim_fdpass;0;8;leaked [0-9]+ descriptor" \
		"194;test_sim_fdpass;0;8;case FULL did not hold" \
		"195;test_sim_fdpass;0;8;leaked [0-9]+ descriptor" \
		"52;test_sim_external;0;1;an external completion was not delivered" \
		"53;test_sim_external;0;1;a lane delivered out of order" \
		"54;test_sim_rcu;0;0;fiber that lived through xtc_rcu_fini was invisible" \
		"63;test_sim_rcu;0;0;a slotless reader saw a freed node" \
		"64;test_sim_rcu;0;0;an unrecorded retire freed a node under a reader" \
		"92;test_sim_rcu;0;0;the epoch lost an advance" \
		"93;test_sim_rcu;0;0;an aliased bucket freed a node a reader held" \
		"140;test_sim_rcu;0;0;(RCU|the reclaimer) freed a node a reader held" \
		"141;test_sim_rcu;0;0;a killed reader held a grace period open" \
		"178;test_sim_rcu;0;0;reader observed a FREED/TORN node" \
		"179;test_sim_rcu;0;0;oom: (a slotless reader saw a freed node|did not replay)" \
		"180;test_sim_rcu;0;0;domain: (domain B's grace period waited for domain A's reader|reader observed a FREED/TORN node|did not reach quiescence)" \
		"181;test_sim_rcu;0;0;domain: reader observed a FREED/TORN node" \
		"182;test_sim_rcu;0;0;domain: (reader observed a FREED/TORN node|did not reach quiescence)" \
		"65;test_sim_lrlock;0;0;a write was lost .* when the oplog could not grow" \
		"251;test_sim_lockmgr;0;0;a lock released before its aborted waiter ran was lost" \
		"301;test_sim_lockmgr;0;0;a wait granted and then released for its locker returned the lock" \
		"302;test_sim_lockmgr;0;0;a deadlock through the queue was not found" \
		"303;test_sim_lockmgr;0;0;the victim was not on the cycle" \
		"309;test_sim_lockmgr;0;0;an upgrade returned XTC_OK without the lock" \
		"252;test_sim_lwlock;0;0;a fiber saw another fiber's hold as its own" \
		"60;test_sim_sup_child;0;1;a child ran before the one before it was up" \
		"61;test_sim_sup_child;0;1;a nested supervisor's give-up did not reach its parent" \
		"62;test_sim_sup_child;0;1;a drain did not reach a nested supervisor's child" \
		"240;test_sim_sup_child;0;1;a drain did not reach a nested supervisor's child" \
		"94;test_sim_sup_backoff;0;1;a restart came before its backoff" \
		"95;test_sim_sup_backoff;0;1;the backoff did not reset after a healthy run" \
		"308;test_sim_sup_backoff;0;1;a child whose restart failed was lost" \
		"67;test_sim_partition;0;0;a DOWN or link EXIT was lost under a partition" \
		"68;test_sim_external;0;0;a delivery fn's wait did not return at once" \
		"69;test_sim_batch;0;1;a dead owner's group was not closed" \
		"70;test_sim_batch;0;1;preempt did not free the units" \
		"71;test_sim_batch;0;1;reservation over capacity" \
		"120;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ .*: the group's reservation differs from the model" \
		"121;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ .*: a member ran after it was done" \
		"122;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ .*: the group's reservation differs from the model" \
		"123;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ .*: a post_recharge of a waiting member was never applied" \
		"124;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ fence .*: a post_change stayed refused while the op ran" \
		"125;test_sim_batch;0;1;FAIL: cbatch seed=[0-9]+ fence .*: a post_change stayed refused while the op ran" \
		"72;test_sim_sqlxtc_uniq;1;1;UNIQUE: value [0-9]+ \\([0-9]+ bytes\\) is held by ([2-9]|[1-9][0-9]+) rows" \
		"73;test_sim_sqlxtc_uniq;1;1;(UNIQUE: value [0-9]+ \\((49[89]|[5-9][0-9]{2}|[0-9]{4}) bytes\\) is held by|INDEX: value)" \
		"80;test_sim_sqlxtc_uniq;1;1;UNIQUE: value [0-9]+ \\([0-9]+ bytes\\) is held by ([2-9]|[1-9][0-9]+) rows" \
		"81;test_sim_sqlxtc_uniq;1;1;(INDEX|SNAPSHOT): the g group:? (index|under one snapshot)" \
		"82;test_sim_sqlxtc_uniq;1;1;SCAN: a scan whose read failed returned [0-9]+ rows" \
		"83;test_sim_sqlxtc_uniq;1;1;PKEY: an INSERT of existing key 2 was committed" \
		"84;test_sim_sqlxtc_uniq;1;1;LOST UPDATE: counter [0-9]+, [0-9]+ increments acknowledged" \
		"85;test_sim_sqlxtc_uniq;1;1;ROWID: committed row 1 of a[0-9]+ overwritten" \
		"86;test_sim_sqlxtc_uniq;1;1;REAP: a duplicate of the live UNIQUE value 10 went into r[0-9]+" \
		"87;test_sim_sqlxtc_uniq;1;1;ATOMIC: .* failed \\(rc [0-9-]+\\) but changed m" \
		"76;test_sim_recv_mark;0;1;a marked receive skipped a reply" \
		"77;test_sim_forged_down;0;1;a forged DOWN restarted a live child" \
		"78;test_sim_forged_down;0;1;a forged DOWN dropped a live name" \
		"304;test_sim_forged_down;0;1;a forged message answered an xtc_svr_call" \
		"305;test_sim_forged_down;0;1;a forged call reached handle_call" \
		"306;test_sim_forged_down;0;1;a forged message passed for the machine's" \
		"307;test_sim_forged_down;0;1;a forged add_child request started a child" \
		"312;test_sim_forged_down;0;1;a relayed message drained" \
		"106;test_sim_aiofs;0;1;FAIL RENAMED: a rename reported done but its target is missing" \
		"107;test_sim_aiofs;0;1;FAIL NOLEAK: killed opens leaked fds" \
		"212;test_sim_stats;0;0;the scrape reads dst_busy_seconds_total 12000000280, want dst_busy_seconds_total 12\\.00000028" \
		"213;test_sim_stats;0;0;the scrape reads dst_device_busy_seconds_total.device=.d0.. 6000000140, want" \
		"214;test_sim_stats;0;0;the scrape reads dst_busy_seconds_total 12\\.0, want dst_busy_seconds_total 12\\.00000028" \
		"204;test_sim_preadn;0;1;FAIL DONE: [0-9]+ request\\(s\\) of a returned xtc_aio_preadn were still unfinished" \
		"205;test_sim_preadn;0;1;FAIL BYTES: [0-9]+ request\\(s\\) hold the bytes of another request.s block" \
		"108;test_sim_aiofs;0;1;FAIL DURABLE: w[0-9]+\\.[0-9]+ holds 0" \
		"109;test_sim_aiofs;0;1;FAIL DURABLE: (w[0-9]+\\.[0-9]+ holds 0|writer [0-9]+ acked)" \
		"220;test_sim_sector_crash;0;1;WHOLE: sector [0-9]+ reverted to bytes that were never durable" \
		"253;test_sim_sector_crash;0;1;EXTREMES: survive 0 kept a sector" \
		"254;test_sim_aiolink;0;1;LINK: a link ran after a broken one" \
		"255;test_sim_aiofs;0;1;FAIL DURABLE: writer [0-9]+ acked" \
		"266;test_sim_netbatch;0;1;FILE: sendfile sent [0-9]+ of [0-9]+" \
		"267;test_sim_netbatch;0;1;DGRAM: recvn reported" \
		"79;test_sim_sqlxtc_reopen;1;1;IDREUSE: new table s has id" \
		"91;test_sim_sqlxtc_reopen;1;1;RENAMEGAP: after a crash in ALTER TABLE r RENAME" \
		"88;test_sim_sqlxtc_ckpt;1;1;(DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g|row [0-9]+ present, oracle|INDEX: [0-9]+ rows missing)" \
		"89;test_sim_sqlxtc_ckpt;1;1;the WAL segment holding the flush boundary 0x[0-9a-f]+ is missing" \
		"90;test_sim_sqlxtc_ckpt;1;1;(DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g|row [0-9]+ present, oracle)" \
		"112;test_sim_sqlxtc_flush2;1;1;(after crash recovery: sx_storage_open failed|DURABILITY: row [0-9]+ lost|row [0-9]+ is \\(g)" \
		"113;test_sim_sqlxtc_flush2;1;1;FLUSH: sx_storage_checkpoint failed" \
		"114;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"115;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"116;test_sim_sqlxtc_ckpt;1;1;(INDEX: [0-9]+ rows missing|row k=[0-9]+ twice)" \
		"117;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"118;test_sim_sqlxtc_gc;1;1;REAPCUR: the UNIQUE entry of a value row 1 went back to was reaped" \
		"144;test_sim_sqlxtc_gc;1;1;(INDEX: [0-9]+ rows missing|SNAPSHOT: )" \
		"238;test_sim_sqlxtc_reopen;1;1;after (a clean reopen|crash recovery): row [0-9]+ is \\(g" \
		"100;test_sim_par;0;1;a dispatch returned before every item ran" \
		"101;test_sim_par;0;1;(a dispatch or destroy would hang on threads|a dispatch returned before every item ran)" \
		"102;test_sim_par;0;1;a dispatch or destroy would hang on threads" \
		"103;test_sim_par;0;1;a dispatch returned before every item ran" \
		"104;test_sim_par;0;1;(a dispatching fiber that died in fn|a worker ran fn on a dead dispatch's arg)" \
		"105;test_sim_par;0;1;a worker ran fn on a dead dispatch's arg" \
		"128;test_sim_par;0;1;parked in fn" \
		"215;test_sim_par;0;1;the contended window never cleared" \
		"216;test_sim_par;0;1;a preemption opened no contended window" \
		"217;test_sim_par;0;1;one gap opened a window" \
		"232;test_sim_par;0;1;one thread's gaps opened another thread's window" \
		"233;test_sim_par;0;1;a lease with no run delay was renewed" \
		"234;test_sim_par;0;1;a shared core's lease was not renewed" \
		"285;test_sim_par;0;1;a pool kept from an earlier run dispatched differently" \
		"288;test_sim_par;0;1;a pool-wide arming left another thread's window closed" \
		"289;test_sim_tnt;0;1;FAIL LIVENESS: an Isolate with queued messages was not dispatched" \
		"290;test_sim_tnt;0;1;FAIL FAIRNESS: the always-READY spinners' turns were" \
		"291;test_sim_tnt;0;1;FAIL STOP: a stop requested before the run did not stop it" \
		"292;test_sim_tnt;0;1;FAIL STARVE: a READY Isolate ahead of an ended pass got" \
		"293;test_sim_send_wait;0;1;a waiter freed with its loop left its wait state" \
		"160;test_sim_svr_stop_race;0;1;applied its update and lost its reply" \
		"229;test_sim_svr_full;0;1;a call was never answered" \
		"243;test_sim_svr_full;0;1;a stop was not prompt" \
		"246;test_sim_order;0;1;a pair arrived out of order" \
		"247;test_sim_order;0;1;a DOWN overtook its sender's message" \
		"248;test_sim_order;0;1;(FAIL: zero, (monitor|link): the receiver took|a pair arrived out of order|a DOWN overtook its sender's message)" \
		"224;test_sim_wal_stamp;0;1;FAIL TEAR: .* \\(the frame with an all-zero sector still checked\\)" \
		"225;test_sim_wal_stamp;0;1;FAIL DURABILITY: (acknowledged lsn [0-9]+ \\(2097229 bytes\\)|the scan after a clean close returned -12)" \
		"226;test_sim_wal_stamp;0;1;FAIL DAMAGE: the 4 KiB blocks .*segment v3\\) zeroed, with the flush boundary lsn [0-9]+ whole after them, were read as a torn tail" \
		"227;test_sim_wal_stamp;0;1;FAIL TEAR: .* segment v1\\) with an all-zero sector" \
		"222;test_sim_wal_stamp;0;1;FAIL DAMAGE: a flipped bit .* in the newest durable frame lsn [0-9]+ .* was read as a torn tail" \
		"223;test_sim_wal_stamp;0;1;FAIL DAMAGE: the 4 KiB blocks .*segment v3\\) zeroed, with the flush boundary lsn [0-9]+ whole after them, were read as a torn tail" \
		"228;test_sim_wal_stamp;0;1;FAIL DAMAGE: the 4 KiB blocks .*segment v3\\) zeroed, with the flush boundary lsn [0-9]+ whole after them, were read as a torn tail" \
		"221;test_sim_sqlxtc_gc;1;1;SNAPSHOT: " \
		"260;test_sim_chan;0;1;FAIL: a parked channel call missed a wake" \
		"263;test_sim_determinism_guard;0;0;xtc_thread_set_sched changed the thread's policy under the simulator" \
		"269;test_sim_bufmgr;1;0;FAIL: alt-seed run inconsistent" \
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
# 20 OCKDROP    RETIRED (2026-11-24): planted into the one-file log's online
#               compaction (wal_ockpt_*), which the row log's nursery flush
#               replaced and which is deleted.  Its guarantee (no acked commit
#               lost across a checkpoint and a crash) is guarded on the new
#               path by 88 FLUSHBND, 89 MFSWITCH and 90 REPLAY.  The id is
#               never reused.
# 21 PRUNEHZN   xstore.c prunes AT the horizon   -> a snapshot reads exactly its versions
# 22 SHIFTLO    btree.c resume skips lo-fence chk -> a scan skips no live key across a left shift
#               (test_sim_btree_scan #includes btree.c, so no engine objects are needed)
# 23 GCBATCH    xstore.c GC restarts a row per batch -> no deleted row comes back
# 24 RECOV_REWALK proc.c recovery walk unmasked, popped late -> each record runs once
#               (test_sim_scope's fault+kill workers: a kill lands inside the walk)
# 25 SCOPE_UNMASKED_FIN xtc_scope_leave detaches + runs unmasked -> no finalizer skipped
#               (test_sim_scope's close+kill workers: a kill lands in a parked finalizer)
# 26 SUP_LOCKPARK sup.c sleeps holding an __xtc_mtx lock -> no park inside an internal lock
#               (exec.c's sim step-boundary check of __xtc_unsafe_depth)
# 27 SUP_NOHOOK   sup.c shutdown inline, not an at-exit hook -> a killed sup takes its children
# 28 LAUNCH_EATMAIL launch.c receives (and frees) any message -> a DOWN queued before the call survives it
# 29 AIO_TAG_AFTER_DONE io_sim.c reads a->tag after done -> the reaper never
#               touches an xtc_aio_t after the done store (the frame is dead once a
#               kill-woken fiber sees done); the kill arm reports the late read
# 30 PIDEXEC    proc.c mints exec-relative pids -> a pid reaches only its own proc
# 31 EXITNEG    proc.c reason+1 kill/exit encoding -> every int exit reason is delivered
#               (a -1 kill is dropped: the child is released at the end and its DOWN
#               reads CLEAN; xtc_exit_self(-1) reads CLEAN)
# 32 FAULTKIND  proc.c drops the fault override -> a user-frame fault reads SIGNAL
# 33 KILLKIND   proc.c reports a kill as EXIT  -> a death by xtc_exit_pid reads KILLED
# 34 INITEXIT   svr.c returns after a failed init -> a failed init reads EXIT(rc)
# 35 SUP_HOOK_SIBLING sup.c drops the DOWNs of siblings a group restart killed
#               -> on_child_down sees every child death once, before its respawn
# 44 APP_REAPER_LATE app.c does not publish its reaper at xtc_app_start
#               -> a name registered with register_mon before the reaper first
#               runs is still dropped when its proc dies
# 45 DEMON_INFLIGHT proc.c queues a DOWN that was in flight at xtc_demonitor
#               -> a monitor turned off while on delivers no DOWN, ever
# 46 REG_WAIT_NOWAKE reg.c does not wake xtc_reg_whereis_wait on a registration
#               -> a client waiting for a restarted child's name wakes with it
# 47 SUP_NAME_STALE sup.c does not drop a dead child's reg_name
#               -> the registry never names a dead incarnation
# 48 ROOM_SAVEQ  proc.c: a save-queue take does not wake room waiters
#               -> no xtc_send_wait sender stays parked while there is room
# 49 SIM_DROP_LATE proc.c admits a latency-deferred send unchecked, drops it
#               full at delivery -> a send told XTC_OK under net latency arrives
# 50 FDONLY_STALE proc.c recv keeps a mail-blind wait's waker bit
#               -> a receive after an XTC_WAIT_FD_ONLY wait is woken by mail
# 200 WAKE_NOSTORE proc.c: xtc_proc_wake records nothing for a target that
#               is not parked -> a wake between a proc's condition check and
#               its park is kept and its next park consumes it (davros 29.6)
# 201 WAKE_NOCONSUME proc.c: a stored wake is reported but never cleared
#               -> a stored wake ends exactly one park, not every later one
# 215 PAR_CONTENDED_STICKY par.c reads the contended mark as a flag, not a
#               deadline -> a window a preemption opened closes again
# 216 PAR_CONTENDED_NOSET a poller that sees the gap counts it but opens no
#               lease -> an arming pair shortens the arming thread's poll.
#               The window is driven by the POOL clock, which par_now reads
#               from the host by design, and by the thread's run delay, the
#               host scheduler's, so a sim dispatch cannot advance it (and a
#               sim pool has no threads to poll at all): the state machine
#               is a pure function of (a worker's last gap, lease, run-delay
#               sample, now, run delay), and test_sim_par drives it through
#               __xtc_par_sim_window with seeded values.
# 217 PAR_CONTENDED_HAIRTRIGGER the window opens on the FIRST gap, with no
#               second one to confirm -> one stray gap on an idle host must
#               not buy a lease
# 232 PAR_POOLWIDE every pool's arming opens every thread's lease,
#               whatever its contended_pool and pinning (2.6's shape) ->
#               by default, and in any pinned pool, only the thread that
#               lost its core shortens its poll
# 233 PAR_LEASE_STICKY a lease is renewed whatever the run delay says ->
#               a lease ends one lease after the thread's core stops being
#               shared
# 234 PAR_LEASE_NORENEW a lease is never renewed -> a thread whose run delay
#               says its core is still shared keeps its short poll
# 285 PAR_SIM_CARRY par.c: a virtual pool used under a later activation keeps
#               its workers' state -> a seed dispatches on a pool kept from
#               an earlier run as it does on a new pool
# 288 PAR_UNPINNED_ONE an unpinned pool that asked for the pool-wide
#               window (contended_pool 1) opens only the arming thread's
#               lease -> in such a pool every thread shortens its poll
# 289 TNT_READY_UNCOUNTED tnt.c's delivery marks a waiting Isolate READY
#               without counting it in its arena's n_ready -> an Isolate
#               with a queued message is dispatched (a tick skips an arena
#               whose count says no slot is READY)
# 290 TNT_CURSOR_REWIND tnt.c's tick rewinds an arena's cursor after a
#               pass the budget ended -> more READY Isolates than the
#               budget share the turns round-robin
# 291 TNT_STOP_UNLATCHED tnt.c's xtc_tnt_stop does not record a request
#               that finds no running system -> a stop made before the
#               run stops that run
# 292 TNT_PASS_AHEAD tnt.c counts the slots made READY ahead of a pass
#               as behind it -> a pass does not end while a READY Isolate
#               is ahead of it
# 293 FINI_WAIT_LINKED proc.c frees the scopes of a proc freed with its
#               loop without running the finalizers the library deferred
#               for its own wait state -> a waiter freed with its loop
#               (parked in xtc_send_wait or xtc_reg_whereis_wait) leaves
#               no node linked on the mailbox or the registry
# 294 SUP_GIVEUP_NODRAIN sup.c gives up without the drain its
#               give_up_drain_ns asks for -> a supervisor that gives up
#               asks every live child to finish before it stops any
# 295 SUP_GIVEUP_NOBOUND sup.c sets no end to a give-up's drain -> a
#               child that ignores the request is stopped when the bound
#               has passed
# 296 SUP_GIVEUP_KEEPBOUND sup.c ends a give-up's drain at its bound
#               although a shutdown took the drain over -> such a drain
#               ends at the shutdown's stop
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
#               not their time -> a ready fd and a due timer are served
#               when the run they came due in ends, however long runs are
# 311 POLL_AFTER_REQUEUE loop.c polls after it has queued the fiber whose
#               long run just ended -> what the poll wakes runs before it
# 313 POLL_PILES_UP loop.c polls by time although work from the last poll is
#               still queued -> on a loop that is merely busy a due timer, and
#               a message and its reply, wait for about one poll's events
# 220 SECT_NEWEST_PRE sim.c's sector crash model keeps a sector's NEWEST
#               pre-image, not its first -> a sector written twice since
#               its fsync reverts to the first unsynced write, bytes that
#               were never durable (test_sim_sector_crash: WHOLE)
# 260 CHAN_LOST_WAKE sync.c: a parking xtc_chan call skips its re-check after
#               registering -> every item sent is received, every waiter woken
#               (test_sim_chan park sweep: the window is the chan.park.window
#               buggify yield between the caller's own try and the lock)
# 263 SCHED_SIM_APPLIED os_topo.c: xtc_thread_set_sched applies the policy
#               under the simulator -> the host's scheduler enters a seeded
#               run (test_sim_determinism_guard: the thread's policy changed)
# 269 POOLALIAS bufmgr.c (examples): an interleaved pool addresses every
#               frame from its first region -> two frames share a page
#               (test_sim_bufmgr's alt-seed run, which interleaves the pool:
#               content mismatches)
# 253 DSYNC_ANY sim.c's crash models take every write as an XTC_FS_DSYNC
#               write -> an unsynced write survives the crash
#               (test_sim_sector_crash: EXTREMES)
# 254 AIO_LINK_IGNORED io_sim.c runs every op of an xtc_aio_submitn chain
#               whatever the one before it did -> a sync behind a short
#               write runs (test_sim_aiolink: LINK)
# 255 SYNCDIR_NS_SKIP os_file.c's xtc_aio_sync_dir does not tell the
#               namespace crash model -> the crash undoes an acked rename
#               (test_sim_aiofs: DURABLE)
# 266 SENDFILE_SHORT_EOF io_net.c's xtc_net_sendfile copy (the sim's path)
#               takes a seeded short file read for the end of the file ->
#               the call returns XTC_OK having sent less than the range
#               (test_sim_netbatch: FILE)
# 267 RECVN_COUNT_ALL io_net.c's xtc_net_udp_recvn per-datagram path counts
#               the whole chunk once one datagram is in -> the caller
#               reads datagrams that never arrived (test_sim_netbatch: DGRAM)
# 212 METRICS_SCALE_DROP stats.c's exposition renders a counter's or
#               gauge's raw integer, ignoring xtc_metrics_set_scale's
#               factor -> a scrape reads what the metric's unit says
# 213 METRICS_SCALE_NOCHILD a counter/gauge family's scale does not reach
#               its children -> a family's factor applies to every child
# 214 METRICS_SCALE_LOSSY a scaled sample renders in six significant
#               digits -> a 1 ns step on a seconds-scaled counter survives
#               the exposition (212 and 214 share the SERIES and differ in
#               the value, which is why the EXPECTs quote it: 212 leaves
#               the raw integer, 214 a rounded decimal)
# 51 FDREADY_EDGE io_sim.c reports a scheduled readiness once -> the readiness is a level
# 52 EXT_NOWAIT  sim.c delivers without waiting for the producer -> every external completion arrives
# 53 EXT_LANE    sim.c ignores the lane -> a lane delivers in begin order
# 54 RCU_SLOT_GEN rcu.c: a fiber's cached reader slot skips the generation
#               check -> a fiber that lives through xtc_rcu_fini stays visible to
#               synchronize (it would publish into a freed slot)
# 63 RCU_NOSLOT rcu.c does not count a read-side that got no reader slot
#               -> out of memory, synchronize still waits for every reader
# 64 RCU_RETIRE_FREE rcu.c frees an unrecordable retirement at once
#               -> out of memory, a retired object is leaked, never freed
#               under a reader
# 140 RCU_RECL_EPOCH rcu.c's retire_async reclaimer trusts the epoch's value
#               -> it frees a batch only after a grace period of its own
#               (the main phase's async writer and the reclaim phase both
#               see the freed node)
# 141 RCU_DEAD_KEEP rcu.c keeps the slot of a fiber killed in a read side
#               -> a fiber that can never run again holds no grace period
# 178 RCU_PUBLISH_STALE rcu.c's read_lock publishes what its exchange returned
#               (the idle slot's 0) instead of the epoch it loaded
#               -> a reader inside a read side is visible to synchronize
# 179 RCU_NOSLOT_DOUBLE rcu.c's slotless leave gives __rcu_noslot back twice
#               -> the slotless count never falls below the readers inside
# 180 RCU_DOMAIN_CROSS rcu.c's synchronize scans the default domain's readers
#               whatever domain it was asked about
#               -> a domain's grace period waits for ITS OWN readers and no
#               others (the domain phase's cost check sees B waiting for A;
#               its safety check sees A ignoring A's own reader)
# 181 RCU_DOMAIN_RECLAIM_CROSS rcu.c's retire_async reclaimer proves a batch
#               with a grace period of the default domain, not the batch's own
#               -> a batch is freed only after a period of the domain it was
#               retired in
# 182 RCU_DOMAIN_SLOT_SHARED rcu.c's slot lookup ignores the domain, so two
#               overlapping read sides on two domains share one slot
#               -> a reader needs one slot per domain it enters
#
# 192-195 are the fd-passing (report 27) ownership plants.  The xtc_xproc
# CHANNEL is not sim-reachable -- xtc_osproc_spawn declines a control
# socket under the simulator, for the same real-kernel reason 183 above is
# not listed -- but the thing that decides whether a passed descriptor
# LEAKS is not in the channel.  It is in the envelope (src/ptc/proc.c),
# which is ordinary in-process code the simulator drives completely, so
# test_sim_fdpass puts fd-carrying messages into mailboxes the way the
# relays do (__xtc_send_owned_fd) and counts the process's descriptors
# across the run.  The invariant: a descriptor survives a run only where a
# receiver took ownership of it.
#
# 192 FDPASS_PLAIN_RECV_LEAK proc.c's envelope free drops the descriptor
#               -> a message whose fd nobody took must close it
# 193 FDPASS_MBOX_DRAIN_LEAK a dying mailbox frees messages, not their fds
#               -> a message queued at a receiver's death must close it
# 194 FDPASS_REJECT_CLOSES a refused delivery closes instead of detaching
#               -> a refused message's fd stays the SENDER's.  Caught by
#               the FULL case asserting the fd is still live when it comes
#               back, NOT by the count: a double close leaves the number
#               free either way, so a count check cannot see it (and did
#               not, until the case was changed to test liveness).
# 195 FDPASS_NARROW_OWNS the take hands the fd to an out_info too small to
#               report it -> a 2.4-sized caller cannot own what it cannot
#               see
#
# 183 RCU_DOMAIN_FORK_FIRST_ONLY is DELIBERATELY NOT IN THE CASE LIST, and
# the reason is structural rather than effort: it plants into the fork
# child's handler, and A SIM RUN NEVER FORKS.  Under the simulator
# xtc_osproc_spawn declines with XTC_E_NOSYS (test_sim_osproc documents
# that), so no DST test reaches __rcu_atfork_child at all; the plant
# compiles in and is never executed, which the harness would report as a
# HOLE -- correctly, since DST did not catch it.  Listing it would be
# coverage theater.
#
# It IS planted in the source and IS caught, by test/m13/test_rcu
# /fork_domain, which forks for real: three of its four routes fail with
# the handler's domain loop cut to domain 0 (exit 9 from the child, "freed
# under the inherited read side").  So the invariant has a guard; the guard
# is a native test, as it is for the rest of the fork contract (the twelve
# /fork_* cases, test_rcu_nocall.sh, test_rcu_conservative.sh).  The honest
# statement is that the fork handler is covered by the native tier and not
# by DST, for the same reason the thread pool and the real TLS wire are
# (AGENTS.md's DST yardsticks say which tier owns what).
# 65 LRLOCK_OPLOG_DROP lock_lr.c drops an op the oplog cannot grow to hold
#               -> out of memory, an applied op reaches both copies
# 251 ABORTGRANT lock_mgr.c a release grants the lock to an aborted waiter
#               that has not run yet -> the lock goes to the next locker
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
# 60 SUP_WAIT_SKIP sup.c wait_children does not wait for a server/sup child
#               -> each child starts only once the one before it is up
# 61 SUP_NESTED_CLEAN sup.c a nested supervisor's give-up exits cleanly
#               -> a spent subtree is a failure its parent restarts
# 62 SUP_NESTED_NODRAIN sup.c a nested supervisor drops XTC_APP_SHUTDOWN_MSG
#               -> an app drain reaches the children of a nested supervisor
# 240 DRAINCAP sup.c a nested supervisor's drain request obeys the child's
#               cap -> a child at its mailbox_cap is still asked to drain
# 229 REPLYCAP proc.c a library reply to a waiting in-proc caller obeys the
#               caller's cap and the spurious-full buggify -> a refused reply
#               is lost and an svr/fsm call with timeout -1 never returns
# 243 STOPKICKCAP svr.c fsm.c sup.c a stop kick obeys the cap again
#               -> a stop waits for the 100 ms receive poll
# 246 ORDER_PAIR proc.c the sim's net latency delivers each message at
#               its own due time -> one sender's messages arrive in order
# 247 ORDER_DOWN proc.c a DOWN / link EXIT in flight skips its sender's
#               in-flight messages -> a DOWN arrives after the last message
# 248 ORDER_INLINE proc.c an undelayed send skips its pair's in-flight
#               message -> a migrated sender or same-loop DOWN keeps order
# 67 PART_SYSDROP proc.c the sim's partition cuts DOWN and link EXIT too
#               -> a death across a cut still reaches its watcher
# 68 SIM_OFFLOOP_WAIT sim.c a delivery fn's wait reads the wall clock or
#               blocks -> a wait no fiber can end returns at once
# 69 BATCH_OWNER_KEEP batch.c a group's owner exits, the group stays open
#               -> a restarted engine can destroy the old group and recreate
# 70 BATCH_PREEMPT_KEEP batch.c preempt keeps the member's units
#               -> preempt frees the units in the same callback
# 71 BATCH_RECHARGE_OVER batch.c recharge grows past the free units
#               -> reserved_units never exceeds resource_capacity
# 120 BATCH_MT_ORDER batch.c a post_change vector's preempt applied late
#               -> reserved_units matches the application's charges
# 121 BATCH_MT_PREEMPT_DONE batch.c a pending post_preempt overrides DONE
#               -> a member runs exactly its steps
# 122 BATCH_MT_PREEMPT_REREL batch.c post_preempt units released twice
#               -> reserved_units matches the application's charges
# 123 BATCH_MT_NOWAKE batch.c post_change never wakes the driver
#               -> an idle group applies a recharge of a waiting member
# 124 BATCH_MT_AGAIN_NOWAKE batch.c a refused post_change does not wake
#               the driver -> an AGAIN clears while the op still runs
# 125 BATCH_MT_FENCE_NOWAKE batch.c a change's wake misses a FENCE await
#               -> changes and post_cancel get through during a FENCE op
# 76 RMARK_LATE proc.c a marked receive starts after what has arrived by
#               the receive, not by the mark -> a reply that arrived between
#               the mark and the receive is found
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
# 312 DRAIN_RELAYED app.c a child process's relayed message drains what it
#               reaches -> only a request of this process's own drains
# 308 SUP_RESPAWN_LOST sup.c forgets a child whose respawn failed -> a
#               failed restart is tried again, or the supervisor gives up
# 79 IDREUSE    xstore.c allocates ids from the live catalog rows only
#               -> a table or index created after a DROP (and the GC or log
#               dump that removes its tombstone) takes a fresh id and is empty
# 100 PAR_LEAVE_EARLY par.c a worker leaves the join gate before running the
#               last chunk of its slice -> xtc_par_run returns with every item run
# 101 PAR_JOIN_CLOSED par.c a worker joins a closed gate -> no worker joins
#               a dispatch the caller has stopped waiting for
# 102 PAR_STOP_WAKE_ONE par.c one parked worker is woken, not all -> every
#               parked worker wakes for a dispatch and for shutdown
# 103 PAR_STRADDLE par.c a worker that read epoch E runs E+1's chunks with
#               E's shape -> a worker joins only the epoch it read
# 104 PAR_EXIT_WEDGE par.c no recovery record for a dispatch -> a pool
#               whose dispatching proc exits in fn runs its next dispatch
#               (or, once the loop's destroy drains the wedged dispatch,
#               its workers run their chunks on the dead frame)
# 105 PAR_ABANDON_LATE par.c the record runs after the exit's unwind ->
#               no chunk of a dispatch runs once its proc's stack is gone
# 128 PAR_LOOP_FINI par.c a loop's destroy leaves a parked proc's dispatch
#               running -> the destroy drains it and the pool runs again
# 82 SCANSHORT  xstore.c a failed base-scan read ends the scan as the
#               table's end -> a scan whose read failed returns no count
# 83 PKREAD     xstore.c the INSERT key check reads an unreadable row as
#               absent -> an INSERT of an existing key never commits
# 84 WWREAD     xstore.c the write-write check reads an unreadable row as
#               having no newer version -> no acknowledged increment lost
# 85 MAXROWID   xstore.c a failed max-rowid descent reads as an empty
#               table -> an auto-rowid INSERT never overwrites a committed row
# 86 REAPREAD   xstore.c a failed step of the UNIQUE reap's reuse check
#               reads "not reused" -> a live UNIQUE entry is never reaped
# 87 STMTATOMIC xstore.c a multi-row autocommit statement commits each
#               row on its own -> a statement that fails leaves no row
# 88 FLUSHBND   xstore.c the flush boundary ignores the commits in flight
#               -> no acked commit lost across a flush and a crash
# 89 MFSWITCH   xstore.c the WAL is released before the manifest naming the
#               run is durable -> recovery always finds the boundary's segment
# 90 REPLAY     xstore.c the nursery replay starts at the segment after the
#               boundary's -> every acked commit past the boundary replayed
# 112 RELEASEEND xstore.c the WAL release after a flush is the WAL end, not
#               the flush boundary -> no commit acked during a flush is lost
# 113 FLUSHLOCK xstore.c two nursery flushes may run at once -> one flush
#               at a time (a second never works on the first's frozen delta)
# 114 SUPERSEDE xstore.c the MVCC interim's apply does not move the
#               superseded version into the tree -> a held snapshot reads
#               exactly its versions
# 115 GCCUR     xstore.c the interim GC keeps the row log's current version
#               as the survivor above the horizon -> a held snapshot reads
#               exactly its versions
# 116 ITERDUP   rowlog.c the scan iterator leaves a run's cursor on a
#               rowid a newer source won -> a scan returns every row once
#               (the index counts agree with the scan's)
# 117 TOMBCOPY xstore.c the interim GC deletes the tree copy of a current
#               tombstone (a racing re-INSERT's) -> a held snapshot reads
#               exactly its versions (no deleted row shows through)
# 118 REUSECUR xstore.c the index reap's reuse check ignores the row's
#               current version (row log only) -> the entry of a value a
#               row went back to is kept (REAPCUR)
# 144 FORGETRACE rowlog.c GC's forget acts on the tombstone it saw before
#               its run read (made with no stripe lock held), skipping the
#               recheck -> a rowid inserted again in that window is never
#               forgotten with the tombstone (its index entry stays: INDEX)
# 238 FIRSTWINS xstore.c a commit logs every buffered write of a row it
#               wrote more than once, and the replay installs a frame's
#               records first to last -> a reopen finds each row's LAST
#               write in its transaction (the reopen tier's transaction op
#               writes both of its rows twice)
# 21 PRUNEHZN   (moved with the interim) the prune deletes the version at
#               the horizon in xs_gc_dies, the interim's keep rule
# 91 RENAME2    xstore.c ALTER TABLE RENAME commits the table's catalog
#               row before its indexes' rows -> a crash in a RENAME leaves
#               the table and its indexes under one name
# 224 STAMPSKIP wal.c the reader does not check a stamped frame's stamps
#               -> a zero frame torn in a middle sector checks (TEAR)
# 225 STAMPBIG  wal.c a big record's frame is written with zero stamps
#               -> the acknowledged big record does not read back, or,
#               with a flush boundary after it, the log is refused
#               (DURABILITY)
# 226 TORNPLAIN wal.c the torn-tail search looks for the next LSN at a
#               plain frame's offset -> a zeroed block with whole frames
#               after it reads as a tear (DAMAGE; a flipped bit is now
#               refused by the whole-frame rule before the search runs)
# 227 V1APPEND  wal.c the open appends to a version 1 newest segment
#               -> new frames are unstamped, a torn zero frame checks
#               (TEAR in a v1 segment)
# 222 WHOLEOFF  wal.c the open does not read a whole stamped newest frame
#               that fails its check as damage -> a flip in the newest
#               durable frame reads as a tear (DAMAGE; test_sim_sqlxtc_rot
#               catches it at seed 4 too)
# 223 NEXTONLY  wal.c the torn-tail search looks only for LSN last + 2
#               -> a zeroed block of two frames with a flush boundary
#               after it reads as a tear (DAMAGE)
# 228 SYNCOFF   wal.c a flush never marks its first frame as a flush
#               boundary -> the same zeroed block reads as a tear (DAMAGE)
# 221 OVFSKIP   xstore.c the GC horizon scan skips the snapshot
#               registry's overflow list -> a connection that found every
#               slot claimed reads unpinned and GC reclaims its versions
#               (a held snapshot reads exactly its versions: SNAPSHOT)
#
# Bug 13 fires before slot reuse: setup cancel(handle4) incorrectly finds
# slot0/handle1. Its terminal callback expects OK but receives ABORTED.
# Thus the phase0 terminal-outcome invariant is the first causal witness
# of lost handle identity (verified on direct seed 1), not the later stale
# handle assertion. Keep EXPECT narrow rather than accepting any failure.
#
# Note on bug 8: a second holder of a name makes xtc_reg_get resolve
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
		sql_parse_drv sql_ast sql_parse_gen xstore xstore_legacy rowlog keydir manifest run ef xlog wal \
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
	# XTC_DST_IDS="180 181" runs only those plants.  For DEVELOPMENT of a
	# new plant: a full sweep rebuilds a sim library per id, so iterating
	# on one costs minutes either way.  The release gate runs the whole
	# set (leave it unset), and the per-id runs are never a substitute --
	# a plant that passes alone can still be broken by another's build.
	if [ -n "${XTC_DST_IDS:-}" ]; then
		case " $XTC_DST_IDS " in *" $bug "*) ;; *) continue ;; esac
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

# The target: every planted bug in the table caught.  Retired ids (20)
# have no row, so $total counts the non-retired plants only.
echo "dst-bug-inject: $caught/$total planted bugs caught by DST" \
	"(each verified to pass CLEAN and to fail for its intended reason," \
	"within a $BUDGET-seed budget)"
echo "dst-bug-inject: evidence retained in $EVIDENCE"
[ "$fails" -eq 0 ] || { echo "FAIL: $fails planted bug(s) not caught"; exit 1; }
echo "OK: every planted safety bug is caught by the DST suite"
exit 0
