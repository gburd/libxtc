#!/bin/sh
# Copyright (c) 2026, The XTC Project -- All rights reserved.
# Use of this source code is governed by the ISC License.
#
# scripts/uring-gate.sh -- check how well libxtc's tests and examples use
# io_uring, with uringscope (https://github.com/rch0wdhury/uringscope; it
# is in the nix dev shell).  uringscope traces the kernel's io_uring
# tracepoints and reports, per run: SQEs per io_uring_enter, which
# requests fell off the fast path onto io-wq worker threads ("punts"), CQ
# overflows, errors, requests that never completed, and (with --check)
# overlapping in-flight buffers.
#
# Each workload below runs under `uringscope --json`.  The verdict per
# workload is one of:
#   ok        no finding at WARN or above, and io_uring was observed
#   EXPECTED  only findings this table says the workload is allowed
#   FAIL      any other WARN/CRIT finding (OVERFLOW, LEAK, ERRORS, HAZARD,
#             an unexpected PUNT or WORKERS) -- exit 1
#   NODATA    io_uring was not observed at all: the run proves nothing.
#             A workload that is supposed to use io_uring and shows
#             NODATA is a FAIL (it may have picked another backend, or
#             uringscope attached after it finished: rerun longer)
# INFO findings (BATCH, SHORT-WRITE) are reported, never fail.  Since
# 1.60 producers leave SQEs queued and the loop's poll submits them in
# the enter that waits (docs/io-models.md, xtc_io(3) SUBMISSION), so
# BATCH should be rare; the counters are printed so a release can show
# SQEs per enter moving (1.60 vs 1.59: aio_read 1.00 -> 1.75, rexis
# 0.50 -> 0.97, kaka 0.97 -> 2.42; the WAL and sqlxtc are fsync-bound).
#
# usage: sudo scripts/uring-gate.sh BUILD_DIR [OUTDIR]
#   BUILD_DIR: a configured, built libxtc tree (dist/configure; io_uring
#   backend).  The examples (sqlxtc, kaka) are built against it here.  Needs root (or CAP_BPF + CAP_PERFMON) and a BTF kernel.
#   CHECK=1 also runs each workload under --check (buffer hazards; slower).
#   BDEV=/dev/... names a spare raw block device for the bdev_* rows, which
#   WRITE to it (its contents are destroyed).  It must be a plain disk or
#   partition (not loop, dm, or md), not on the disk that holds /, the
#   build, or OUTDIR, with nothing on it mounted, swapped on, or held, and
#   the kernel must grant an exclusive open of it; unset, the rows print
#   SKIP with the reason, so the gate runs on a host without one.
# exit: 0 clean, 1 a FAIL, 2 setup error.

set -eu

build=${1:?usage: uring-gate.sh BUILD_DIR [OUTDIR]}
out=${2:-${TMPDIR:-/tmp}/uring-gate.$$}
# shellcheck disable=SC1007
build=$(CDPATH= cd -- "$build" && pwd)
# shellcheck disable=SC1007
src=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$out"
scratch="$out/tmp"
mkdir -p "$scratch"

command -v uringscope > /dev/null 2>&1 || {
	echo "uring-gate: uringscope not on PATH (nix develop, or" \
	    "https://github.com/rch0wdhury/uringscope/releases)" >&2
	exit 2
}
command -v jq > /dev/null 2>&1 || { echo "uring-gate: needs jq" >&2; exit 2; }
[ -r /sys/kernel/btf/vmlinux ] || { echo "uring-gate: no BTF kernel" >&2; exit 2; }
[ "$(id -u)" = 0 ] || echo "uring-gate: not root; uringscope needs CAP_BPF + CAP_PERFMON" >&2
grep -q '^#define XTC_IO_BACKEND_URING 1' "$build/xtc_config.h" 2>/dev/null || {
	echo "uring-gate: $build is not built with the io_uring backend" \
	    "(configure --with-io-backend=uring)" >&2
	exit 2
}

sx="$src/examples/06_sqlxtc"
[ -f "$sx/wal.c" ] || {
	echo "uring-gate: examples/ submodule not checked out (its sqlxtc and" \
	    "kaka workloads are gated here); run git submodule update --init" \
	    "--recursive" >&2
	exit 2
}
(
	cd "$build"
	"${MAKE:-make}" bench_aio_fibers bench_exec_scale > "$out/build.log" 2>&1 || true
	# The example Makefiles do not depend on libxtc.a: drop the
	# binaries so they relink against THIS build, never a stale one.
	cd "$sx"
	rm -f test_wal_kill test_crash_oracle test_wal_group_sync \
	    sqlxtc-server ../07_kaka/kaka-broker ../07_kaka/kaka_soak
	"${MAKE:-make}" XTC_BUILD="$build" test_wal_kill test_crash_oracle \
	    test_wal_group_sync sqlxtc-server >> "$out/build.log" 2>&1 || true
	cd "$src/examples/07_kaka"
	"${MAKE:-make}" XTC_BUILD="$build" kaka-broker kaka_soak \
	    >> "$out/build.log" 2>&1 || true
)
dat="$scratch/aio.dat"
dd if=/dev/zero of="$dat" bs=1M count=256 status=none

# The device number (MAJ:MIN, decimal) of block device node $1.
devno() {
	stat -L -c '%t %T' "$1" | {
		read -r _ma _mi
		printf '%d:%d\n' "0x$_ma" "0x$_mi"
	}
}

# The disks (MAJ:MIN, one per line) that block device number $1 sits on,
# found by number through sysfs: a partition's disk, a dm or md device's
# slaves, a loop device's backing file.  A subshell body: it recurses.
disks_of_mm() (
	d=/sys/dev/block/$1
	if [ ! -e "$d" ]; then
		exit 0
	elif [ -r "$d/loop/backing_file" ]; then
		bf=$(cat "$d/loop/backing_file")
		if [ -b "$bf" ]; then
			disks_of_mm "$(devno "$bf")"
		else
			disks_of "$bf"
		fi
	elif [ -e "$d/partition" ]; then
		disks_of_mm "$(cat "$d/../dev")"
	else
		any=0
		for sl in "$d"/slaves/*; do
			[ -r "$sl/dev" ] || continue
			any=1
			disks_of_mm "$(cat "$sl/dev")"
		done
		[ "$any" = 1 ] || echo "$1"
	fi
)

# The disks under the file system that holds path $1.  btrfs reports an
# anonymous device number, so its SOURCE names the device instead.  A
# file system on no block device (tmpfs, overlay) has none.
disks_of() (
	mm=$(findmnt -n -o MAJ:MIN -T "$1" 2>/dev/null) || exit 0
	if [ ! -e "/sys/dev/block/$mm" ]; then
		fs=$(findmnt -n -o SOURCE -T "$1" | sed 's/\[.*//')
		[ -b "$fs" ] || exit 0
		mm=$(devno "$fs")
	fi
	disks_of_mm "$mm"
)

bdev_refuse() {
	echo "uring-gate: BDEV=$BDEV $*; refusing (the bdev rows overwrite it)" >&2
	exit 2
}

# The bdev_* rows overwrite $BDEV: refuse anything that is not a spare
# block device before any row runs.  Names prove nothing (a mount, a dm
# table, or a mknod node can give one device any name), so every test
# below goes by device number.  BDEV must be a plain disk or partition,
# on a disk that holds none of /, the build, or OUTDIR (an unmounted
# partition of the root disk passes every other test).  The last word is
# the kernel's: the bench claims the device with O_EXCL, which fails
# with EBUSY while it, or any partition of a whole disk, is mounted,
# swapped on, held by dm, md, or LVM, or claimed by another exclusive
# opener.  It does so once here, and every bdev row's bench holds the
# claim for its whole run.  A loop device claims nothing, so a loop over
# a device on BDEV's disk is looked for by hand.
bdev_skip="BDEV unset (a spare raw block device; its contents are destroyed)"
if [ -n "${BDEV:-}" ]; then
	[ -b "$BDEV" ] || bdev_refuse "is not a block device"
	mm=$(devno "$BDEV")
	ty=$(lsblk -dn -r -o TYPE "$BDEV" 2>/dev/null) ||
	    bdev_refuse "($mm) cannot be checked (lsblk)"
	case $ty in
	disk|part) ;;
	*) bdev_refuse "is a $ty device ($mm), not a plain disk or partition" ;;
	esac
	if [ -n "$(ls "/sys/dev/block/$mm/slaves" 2>/dev/null)" ]; then
		bdev_refuse "($mm) is stacked on other devices"
	fi
	disk=$mm
	if [ -e "/sys/dev/block/$mm/partition" ]; then
		disk=$(cat "/sys/dev/block/$mm/../dev")
	fi
	for p in / "$src" "$build" "$scratch"; do
		if disks_of "$p" | grep -qx "$disk"; then
			bdev_refuse "($mm) is on the disk ($disk) that holds $p"
		fi
	done
	if [ -n "$(lsblk -n -r -o MOUNTPOINT "$BDEV" | tr -d '\n')" ]; then
		bdev_refuse "($mm), or a device on it, is mounted or swap"
	fi
	if lsblk -n -r -o TYPE "$BDEV" | grep -q -v -x -e disk -e part; then
		bdev_refuse "($mm) is held (dm, md, or LVM on it)"
	fi
	for f in /sys/block/loop*/loop/backing_file; do
		[ -r "$f" ] || continue
		bf=$(cat "$f")
		[ -f "$bf" ] && continue
		if [ ! -b "$bf" ] || disks_of_mm "$(devno "$bf")" | grep -qx "$disk"; then
			bdev_refuse "($mm) may back ${f%/loop/backing_file} ($bf)"
		fi
	done
	"$build/bench_aio_fibers" "$BDEV" 1 1 4096 read 0 bdev \
	    > "$out/bdev-check.out" 2>&1 ||
	    bdev_refuse "($mm) cannot be claimed exclusively (see $out/bdev-check.out)"
	bdev_skip=
fi

# ---- workloads -------------------------------------------------------
# name | allowed findings (tags, comma-separated) | command
# The allowances are the documented, understood cases (each measured with
# plain liburing as a control, on Linux 6.12 / XFS):
#   aio_fsync: FSYNC always runs on io-wq (an io_uring property), hence
#     PUNT.  WORKERS: the row's 16 migratable fibers start on 16 loops, and
#     when work-stealing stacks two or more on one loop, that ring has
#     several fdatasyncs in flight and its io-wq grows toward its cap of 4.
#     Usually 16-29 distinct workers; 33 and 38 in 2 of about 80 runs (32
#     CPUs), past uringscope's threshold, and the 2.6 release has the same
#     spread.  Control, plain liburing, Linux 6.12, 16 rings capped at 4
#     bounded workers, 200 fdatasyncs each: one in flight per ring made
#     16-17 workers in 40 of 40 runs, two or more made 64 and WORKERS in
#     15 of 15.
#   aio_read_direct: the aio_read workload through XTC_FS_DIRECT, the
#     path report 30 fixed (no other row opens a file direct: the WAL
#     sets O_DIRECT with fcntl).  On XFS a direct read completes inline
#     but now and then goes to io-wq (0.15% of reads; 63 distinct
#     workers over the run with 16 rings), hence WORKERS.  On ext4 a
#     direct read punts much more (17.6% measured), hence PUNT, so the
#     row passes on either file system.  The bench reports the fd's
#     F_GETFL, so a run that got a buffered fd says so.
#   aio_write: buffered writes to ONE file from several rings punt when
#     they contend on the inode lock.  One ring writing an existing file
#     punts 0.4%; 4 threads with a ring each 36%; 16 threads 97% -- and
#     bench_aio_fibers runs 16 loops on one file.  Hence PUNT and WORKERS.
#   crash_oracle: buffered page writes punt when they extend or fill a
#     hole in the page file (XFS allocates on io-wq).  WORKERS: uringscope
#     counts DISTINCT io-wq threads over the run, and each round's rings
#     exit before the next round's are made, so their workers do too.
#     bpftrace on create_io_thread: 35 created, at most 1 alive at once
#     (the same probe shows 38 alive for 40 concurrent rings).  Control,
#     plain liburing, Linux 7.2: 40 rings made one after another, one
#     IOSQE_ASYNC write each, also report WORKERS (40, 1 alive).
#   wal_kill_mid: on XFS an in-place O_DIRECT write cannot update the
#     file's c/mtime under IOCB_NOWAIT, so the first write after each
#     timestamp tick punts: before Linux 7.0 the VFS refuses any such
#     update (file_modified_flags), lazytime or not; from 7.0 XFS does
#     unless mounted lazytime (xfs_vn_update_time returns -EAGAIN).  The
#     log's 1 MiB preallocation writes extend the file and punt for the
#     allocation.
#     Control, plain liburing, Linux 7.2, XFS: O_DIRECT|O_DSYNC writes
#     into a zero-filled file punt 599 of 600 at a 2 ms cadence (22 of
#     600 back to back), 0 of 600 with lazytime; extending direct writes
#     punt 2000 of 2000.  Under lazytime the WAL's WRITEV punts 5 of 536.
#     Linux 6.12 (HZ=250), the same control: 493-503 of 600 at 2 ms,
#     159-181 back to back, lazytime the same.  Linux 6.12 had shown <1%
#     for the WAL's own commits.
#   bdev_*: xtc_bdev on the raw device BDEV names (O_DIRECT, the buffer
#     check of 2.1.9), 64 fibers on 16 loops, 4 KiB and 128 KiB ops at
#     random aligned offsets.  Measured on Linux 6.12.  Direct reads do not
#     punt (0 of 128000 measured, plain liburing 0 of 2000 at depth 16).
#     A direct write punts when the range has a page in the DEVICE's page
#     cache (kiocb_invalidate_pages refuses under IOCB_NOWAIT), and udev
#     puts some there: its blkid probe reads the device after every close
#     of a writable descriptor (8 pages at the start and end; cachestat).
#     0 to 2 of 128000 writes landed on one, under the PUNT threshold, so
#     bdev_write allows nothing.  Two more causes, both plain liburing,
#     neither reached by these rows: an op larger than the device's
#     max_sectors_kb punts every time (512 KiB and 1 MiB on a 256 KiB
#     device: 2000 of 2000), and so does a NOWAIT submit that finds the
#     device's request tags exhausted (63 tags: 0 of 20000 at depth 63,
#     648 at 64, 12942 at 128 on one ring; libxtc spreads the 64 fibers
#     over 16 rings).  So a device whose max_sectors_kb is under 128 fails
#     the *128k rows: that names the device, not libxtc.  bdev_flush: FSYNC
#     always runs on io-wq (plain liburing: 800 of 800), hence PUNT.  It is
#     aio_fsync's shape (16 migratable fibers on 16 loops, one fdatasync
#     each at a time), so WORKERS is allowed by analogy with aio_fsync,
#     not from a WORKERS finding on this row: it made 16-17 distinct
#     workers in 3 gate runs.
#   kaka_soak, sqlxtc_iosoak: the concurrent network + storage soaks.  A
#     command starting with "@wrap " is a test script that runs its
#     SERVER under $SOAK_WRAP, so uringscope traces the server only (the
#     clients' own socket and disk I/O stay out of the report).  kaka:
#     FSYNC always punts, segment appends extend a new file (WRITE punts),
#     and kaka raises the bounded io-wq cap to 64 on purpose
#     (MAX_SYNC_WORKERS in examples/07_kaka/main.c), hence WORKERS.
#     sqlxtc: its evicting buffer pool writes pages back and extends the
#     page file (WRITE/WRITEV punt).  The server runs one loop per CPU,
#     each ring capped at 4 bounded io-wq workers (XTC_IOWQ_BOUND_DEFAULT;
#     bpftrace on io_wq_max_workers shows [4,0] on every ring), so the
#     punts fan out to up to 4 x CPUs workers in all: 33 on a 64-CPU host,
#     past uringscope's fixed WORKERS threshold, hence WORKERS.
#     Control, plain liburing (no libxtc), Linux 6.12, XFS, 32 CPUs, the
#     same caps: 1 ring at bound 64 doing writes + fdatasync over 64 files
#     made 121 distinct io-wq workers (64 alive at once); 32 rings at
#     bound 4 made 128.  The fan-out is the kernel's, not libxtc's.
#     sqlxtc LEAK: the server runs -t <CPUs> loops, and each idle loop
#     keeps libxtc's single-shot wakeup-pipe POLL_ADD armed on
#     io->wakeup_rfd (re-armed on every reap).  The script SIGTERMs the
#     server after its clients disconnect (bpftrace on accept / close:
#     35 accepts, 35 closes, 0 accepted fds open at exit), so the polls
#     left at exit are the idle loops' (32 of 96 loops on a 96-CPU host,
#     all on pipe read ends).  The server tears down in order, and the
#     kernel's ring exit work ends those polls -ECANCELED on kworker
#     threads 53-95 ms after the process is gone.  uringscope stops at
#     its child's exit and traces only that process tree, so it never
#     sees the cancels and reports each poll armed more than 2 s before
#     as never completed.  The count is the number of idle loops at exit,
#     not leaked requests: LEAK in 22 of 30 runs on v2.1.2, 2.1.3 and
#     2.2.0 alike (Linux 6.12, XFS), every soak correct.
#   rexis OVERFLOW: test_rexis_budgets /idle_conns_hold_no_buffers closes
#     800 idle connections at once.  Their single-shot POLL_ADDs
#     (POLLIN | POLLRDHUP) complete together, and when more than 512 land
#     between two reaps the loop's 512-entry CQ overflows.  The kernel
#     keeps them (IORING_FEAT_NODROP) and the next io_uring_peek_cqe
#     flushes them (GETEVENTS when IORING_SQ_CQ_OVERFLOW is set): bpftrace
#     on __io_cqring_overflow_flush and io_uring_release shows every
#     overflowed CQE reaped and the overflow list empty when the ring is
#     closed.  The batch one enter posts is 340-484 CQEs on v2.1.2 and
#     390-558 on 2.2.0, which overflows only past 512.  Control, plain
#     liburing, Linux 6.12, the same ring (256 SQ / 512 CQ,
#     DEFER_TASKRUN | SINGLE_ISSUER): 512 polls completing at once do not
#     overflow, 513 do, and all are reaped exactly once.
#   rexis LEAK: the same run's flushed CQEs.  The kernel copies an
#     overflowed CQE into the ring without the io_uring_complete
#     tracepoint, so uringscope never sees those requests complete: the
#     completions it misses equal the OVERFLOW count (67 of 67, 1 of 1 in
#     the runs measured), and the ones still in its table at the end are
#     reported as never completed, so LEAK is at most the OVERFLOW count
#     (2 for those 67, 0 for that 1).
# wal_kill runs one mode per process.  All six modes in one process build
#   and tear down an 8-loop executor six times, and uringscope 0.3.0 then
#   reported REAP-LAG in 11 of 32 runs (1/16 on v1.59.0 too) with a p99 of
#   4-8.6 s -- longer than any ring in the run lived (each mode's executor
#   exists 0.6-1.5 s; the whole run spans 11 s), so it is not a CQE left
#   unreaped.  The likely cause is uringscope's own bookkeeping: its
#   CQE-position stamps (cqe_pos_ts) are keyed by the kernel ring address
#   and never cleared at ring exit, so a ring at a reused address may be
#   measured against an older ring's stamps.  Unconfirmed: plain-liburing
#   controls that recreate 8 rings 6 times (with NOP, armed-poll and
#   submit_and_get_events reaps) did not reproduce it, 0 of 52.  One mode
#   per process: 0 of 92 (72 at 1.5 s per mode, 20 at the default 600 ms).
#   wal_kill_big: its 3 MiB records go to the log directly, past the
#   preallocated end, so they extend the file and XFS allocates on io-wq
#   (WRITE punts ~60%; 6.4% of the mode's few requests).  The same punts
#   were always in the combined run (v1.59.0: WRITE 864 of 1312 punted),
#   diluted below the threshold by the other modes.  Control, plain
#   liburing, O_DSYNC on XFS, 1 in 61 writes a 3 MiB extending record and
#   the rest 512 B into preallocated zeros: 73-75 of 4066 punted, i.e.
#   the extending writes, and no in-place write.  Hence PUNT.
# ERRORS is judged per opcode: a cancelled POLL_ADD completes -ECANCELED
# and uringscope counts it as an error; libxtc cancels polls routinely
# (one-shot re-arm, unregister).  Errors on any other opcode fail.
# Anything else at WARN or above fails.
workloads() {
	cat <<EOF
aio_read||$build/bench_aio_fibers $dat 64 4000 4096
aio_read_direct|PUNT,WORKERS|$build/bench_aio_fibers $dat 64 4000 4096 read 0 direct
aio_write|PUNT,WORKERS|$build/bench_aio_fibers $dat 64 4000 4096 write
aio_fsync|PUNT,WORKERS|$build/bench_aio_fibers $dat 16 200 4096 fdatasync
exec_scale||$build/bench_exec_scale 8 2000000 spawn
wal_kill_exit||$sx/test_wal_kill exit
wal_kill_any||$sx/test_wal_kill any
wal_kill_link||$sx/test_wal_kill link
wal_kill_big|PUNT|$sx/test_wal_kill big
wal_kill_mid|PUNT|$sx/test_wal_kill mid
wal_kill_writer||$sx/test_wal_kill writer
crash_oracle|PUNT,WORKERS|$sx/test_crash_oracle 4 1
rexis|OVERFLOW,LEAK|make -C $build check-rexis
kaka_soak|PUNT,WORKERS|@wrap env KAKA_BROKER=$src/examples/07_kaka/kaka-broker KAKA_SOAK=$src/examples/07_kaka/kaka_soak SECS=15 bash $src/examples/07_kaka/test_kaka_soak.sh
sqlxtc_iosoak|PUNT,WORKERS,LEAK|@wrap env SQLXTC_SERVER=$sx/sqlxtc-server SECS=20 CLIENTS=32 bash $sx/test/test_sqlxtc_iosoak.sh
bdev_read||@bdev $build/bench_aio_fibers ${BDEV:-} 64 2000 4096 read 0 bdev
bdev_read128k||@bdev $build/bench_aio_fibers ${BDEV:-} 64 500 131072 read 0 bdev
bdev_write||@bdev $build/bench_aio_fibers ${BDEV:-} 64 2000 4096 write 0 bdev
bdev_write128k||@bdev $build/bench_aio_fibers ${BDEV:-} 64 500 131072 write 0 bdev
bdev_flush|PUNT,WORKERS|@bdev $build/bench_aio_fibers ${BDEV:-} 16 200 4096 fdatasync 0 bdev
EOF
}

rm -f "$out/.fail"
printf '%-14s %-9s %10s %10s %8s %7s  %s\n' workload verdict sqes enters \
    sqe/enter punt% findings
workloads | while IFS='|' read -r name allow cmd; do
	j="$out/$name.json"
	case $cmd in
	"@bdev "*)
		if [ -n "$bdev_skip" ]; then
			printf '%-14s %-9s (%s)\n' "$name" SKIP "$bdev_skip"
			continue
		fi
		cmd=${cmd#@bdev }
		;;
	esac
	case $cmd in
	"@wrap "*)
		# the script wraps its own server: trace that process tree only;
		# a failing soak (bad data, a crash) fails the gate
		# shellcheck disable=SC2086
		( cd "$scratch" && TMPDIR="$scratch" \
		    SOAK_WRAP="uringscope -f --json=$j --" ${cmd#@wrap } \
		    > "$out/$name.out" 2>&1 ) || {
			printf '%-14s %-9s (the soak itself failed; see %s)\n' \
			    "$name" FAIL "$out/$name.out"
			echo 1 > "$out/.fail"
		}
		;;
	*)
		# shellcheck disable=SC2086
		( cd "$scratch" && TMPDIR="$scratch" uringscope -f --json="$j" \
		    -- $cmd > "$out/$name.out" 2>&1 ) || true
		;;
	esac
	if [ ! -s "$j" ]; then
		printf '%-14s %-9s (no report; see %s)\n' "$name" ERROR "$out/$name.out"
		echo 1 > "$out/.fail"
		continue
	fi
	sub=$(jq '.counters.submissions // 0' "$j")
	ent=$(jq '.counters.enter_calls // 0' "$j")
	pun=$(jq '.counters.punted // 0' "$j")
	tags=$(jq -r '[.findings[]? | "\(.severity):\(.tag)"] | unique | join(",")' "$j")
	bad=$(jq -r --arg allow ",$allow," '[.findings[]?
	    | select(.severity == "WARN" or .severity == "CRIT") | .tag as $t
	    | select(($allow | contains("," + $t + ",")) | not) | $t]
	    | unique | join(",")' "$j")
	allowed=$(jq -r --arg allow ",$allow," '[.findings[]?
	    | select(.severity == "WARN" or .severity == "CRIT") | .tag as $t
	    | select($allow | contains("," + $t + ",")) | $t] | length' "$j")
	# ERRORS only from cancelled polls is not a failure (see above)
	nperr=$(jq '[.ops[]? | select(.op != "POLL_ADD") | .errors] | add // 0' "$j")
	if [ "$nperr" = 0 ]; then
		bad=$(printf '%s' "$bad" | tr ',' '\n' | grep -v '^ERRORS$' | paste -sd, -)
	fi
	if jq -e '[.findings[]? | select(.tag == "NODATA")] | length > 0' "$j" > /dev/null; then
		verdict=NODATA
		echo 1 > "$out/.fail"
	elif [ -n "$bad" ]; then
		verdict=FAIL
		echo 1 > "$out/.fail"
	elif [ "$allowed" -gt 0 ]; then
		verdict=EXPECTED
	else
		verdict=ok
	fi
	ratio=$(awk -v s="$sub" -v e="$ent" 'BEGIN{ if (e > 0) printf "%.2f", s / e; else print "-" }')
	ppct=$(awk -v p="$pun" -v s="$sub" 'BEGIN{ if (s > 0) printf "%.1f", 100 * p / s; else print "-" }')
	printf '%-14s %-9s %10s %10s %8s %7s  %s\n' "$name" "$verdict" "$sub" "$ent" \
	    "$ratio" "$ppct" "${tags:-none}"
	if [ "${CHECK:-0}" = 1 ]; then
		cj="$out/$name.check.json"
		case $cmd in
		"@wrap "*)
			# shellcheck disable=SC2086
			( cd "$scratch" && TMPDIR="$scratch" \
			    SOAK_WRAP="uringscope -f --check --json=$cj --" \
			    ${cmd#@wrap } > "$out/$name.check.out" 2>&1 ) || true
			;;
		*)
			# shellcheck disable=SC2086
			( cd "$scratch" && TMPDIR="$scratch" uringscope -f --check \
			    --json="$cj" -- $cmd > "$out/$name.check.out" 2>&1 ) || true
			;;
		esac
		h=$(jq -r '[.findings[]? | select(.tag | startswith("HAZARD")) | .tag] | unique | join(",")' \
		    "$out/$name.check.json" 2>/dev/null || echo "?")
		if [ -n "$h" ]; then
			printf '%-14s %-9s %s\n' "$name" FAIL "--check: $h"
			echo 1 > "$out/.fail"
		fi
	fi
done
find "$scratch" -mindepth 1 -delete 2>/dev/null || true
if [ -f "$out/.fail" ]; then
	echo "uring-gate: FAIL (reports in $out)"
	exit 1
fi
echo "uring-gate: ok (reports in $out)"
