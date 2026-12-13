# Performance regression gate

libxtc guards its performance release over release with three tiers.
Each one catches what the tier below cannot.

| tier | what | where | when | decides by |
| --- | --- | --- | --- | --- |
| 1. work counts | context switches per lock acquire, page fixes and descents per lookup, fsyncs per commit, allocations per message | `make check`, sqlxtc `make test` | every commit, CI | an exact or bounded count (deterministic) |
| 2. micro + 3. macro timings | `scripts/perf-gate.sh`: the hot paths below, built from source for the previous release and the candidate | one dedicated, measurement-grade host | before every release tag | a live A/B, see "The rule" |

## Why work counts gate CI and timings do not

CI runners are small shared virtual machines, where timings vary by more
than any regression worth catching.  A count does not vary.  The 1.59
lock work shows the pairing: `test_sync /offloop_no_herd` asserts the
waiters' summed voluntary context switches (5,811-11,048 before the fix,
207-209 after, bound 800), so a change that brings back the thundering
herd fails `make check` on any machine.  Its throughput consequence
(1.4-12x on a 16-vCPU host) can only be measured on dedicated hardware.
When a change makes something cheaper, add a count test next to its
timing claim, so the saving cannot quietly disappear later.

## Running the release gate

```sh
scripts/perf-gate.sh v1.58.0 HEAD /var/tmp/perf-1.59
```

It builds both refs from `git archive` into the output directory, runs
every cell `REPS` times (default 5), alternating which side goes first
on each repetition, and prints a verdict table.  Exit codes: 0 means no
regression, 1 a regression, 2 a build or setup error, and 3 that the
host is not measurement-grade.  A full run takes about 45 minutes on a
64-vCPU host.  `CELLS="hop_cross_16x64 lock_amutex_w4"` runs a subset.

Results go to the output directory, never into the repository:
`results.csv` (one row per repetition), `summary.txt` (the verdict) and
`host.txt` (CPU model, cores, kernel, compiler, idle states, governor,
the two revisions).  Quote `summary.txt` and `host.txt` in the release
notes' qualification section.

## Why there is no scheduled CI timing job

A weekly "perf-gate-lite" on a CI runner (the micro and hop cells, which
need no idle-state control) was considered and not added.  A runner is
a fresh shared virtual machine each run, so a weekly number compares
two different machines; the same cells moved by up to 5x between hosts
during 1.59's qualification, and a +70% measured on 16 vCPUs was -45%
on 64.  An A/B inside one run (both refs built and interleaved, as
perf-gate.sh does) cancels the host, but on a shared runner its spread
is wider than the 5-10% thresholds, so the job could only ever report,
never decide -- and a number nobody can act on is noise.  The timing
gate stays a release-time manual tier on one measurement-grade host;
CI keeps the work-count tier (exact counts, host-independent).

## The rule

A cell regresses when both of these hold:

1. the candidate's median is worse than the base's by more than the
   cell's threshold (5% for most cells, 10% for the bench_micro cells,
   whose single-threaded nanosecond timings are noisier); and
2. the ranges do not overlap: every candidate repetition is worse than
   every base repetition.

Rule 2 stops one-sided noise (an interrupt, a page fault storm) from
failing the gate.  Rule 1 stops a real but negligible shift from failing
it.  With 5 repetitions an unchanged build passes rule 2 for a given cell
by chance with probability 2/252, about 0.8%, so a regression verdict is
worth investigating every time; rerun the cell (`CELLS=...`) before
calling it.

A regression that is understood and decided on (a trade-off the release
makes on purpose) is passed by name: `PERF_GATE_ACCEPT="CELL ..."`.
The verdict still prints it as `ACCEPTED regression`, and the release
notes must name it with its cause.  There is no way to accept a cell
silently.

The gate compares against the previous release live, never against a
stored number.  A stored baseline goes stale when the host, kernel,
compiler or idle-state settings change, and during the 1.59
qualification those changes moved the same binary's results by up to
5x on one host.  Building and running both sides on the same host
cancels them.

## Layout artefact or code regression?

A cell can move with no change to the code on its path.  A
function's address decides which L1 instruction-cache set its lines
use, and growth anywhere earlier in the image moves every function
after it; when more hot lines share one set than the cache has ways,
they evict each other on every iteration.  2.5's
micro_proc_send_recv step (709 to 738 ns, 0.5% more instructions)
was exactly that, and XTC_HOT (src/inc/xtc_int.h) is the fix: it keeps
the message round trip in one contiguous block.  Before blaming a
commit for a failing cell, three checks tell the two apart in minutes.

1. Count instructions, then misses.  Run the cell under
   `perf stat -e instructions,cycles,L1-icache-load-misses` on both
   sides (or under callgrind for an exact count).  A code regression
   moves instructions per operation; a layout effect leaves them flat
   and moves L1i misses per 1000 instructions instead (0.02 to 3.9 in
   the 2.5 case).

2. Look for one hot set.  Sample the misses precisely and fold the
   addresses onto the set index (bits 6-11 for a 32 KiB, 8-way, 64-set
   L1i):

   ```sh
   perf record -e frontend_retired.l1i_miss:pp -c 503 -- ./bench_micro 1
   perf script -F ip,sym | awk '{s = int(strtonum("0x" $1) / 64) % 64;
       n[s]++} END {for (k in n) print n[k], "set", k}' | sort -rn | head
   ```

   A layout conflict puts most misses in one or two sets (70% in one
   set in the 2.5 case); a healthy build has none above the noise of
   the kernel's timer interrupt.  The event name is Intel's; on another
   core use its precise L1i-miss event.

3. Sweep the layout.  Relink the same library objects with padding:
   N bytes of never-run code appended to a cold object in the middle
   of the image (it moves the functions after it relative to those
   before it), at about eight values of N between 0 and 4 KiB, and
   measure the cell at each.  A layout effect makes the cell wander
   across the sweep on BOTH sides, and the base's own range is the
   comparison that counts: in 2.5 the base ranged 706-734 ns and the
   candidate 708-733 ns, so the "regression" was one lucky and one
   unlucky layout.  A code regression shifts the candidate's whole
   range.

A cross-loop cell can also move by layout through a second route:
when a loop's iteration slows, two threads contending on one mutex
fall into its futex slow path more often, and every slow-path wait
and wake costs a kernel round trip.  Count it with
`perf stat -e syscalls:sys_enter_futex` per operation.  In 2.5's
hop_cross_2x64 step the fast and slow builds ran the same instructions
and differed by 2x in futex calls per hop, all on the receiving
proc's mailbox lock; an adaptive mailbox lock (src/ptc/proc.c,
__mbox_lock_init) took those calls to almost none.

## A measurement-grade host

The gate refuses to run (exit 3) unless:

- every CPU idle state deeper than C1 is disabled.  A wake that lands
  on a CPU in C6 costs 80-130 us instead of 2-3 us.  On one 64-vCPU host
  this made a lock change look 35-50% slower when it was 24-46% faster:

  ```sh
  for s in /sys/devices/system/cpu/cpu*/cpuidle/state[2-9]/disable; do
      echo 1 | sudo tee "$s" > /dev/null
  done
  ```

- the cpufreq governor, where the host has one, is `performance`;
- the 1-minute load average is below 1.

`PERF_GATE_FORCE=1` runs anyway and marks every result `unqualified`.
Use that only to debug the gate itself.

## The guarded cells

| cell | path | why it is guarded |
| --- | --- | --- |
| `micro_fiber_switch`, `micro_proc_send_recv` | fiber switch, same-loop message | the scheduler's cost floor; glibc ucontext versus fcontext changed it 3.7x |
| `micro_timer_set_fire`, `micro_slab_alloc_free`, `micro_amutex_lock`, `micro_chan_mpsc`, `micro_deque_steal`, `micro_chash_get` | the bench_micro hot paths | each a primitive every program uses |
| `hop_same_2x64`, `hop_cross_2x64`, `hop_cross_16x64` | `bench_hop`: request/reply between loops | cross-loop messaging; per-slab statistics on one cache line capped it at 3.3M hops/s, and a fix moved the cost onto a kernel lock instead |
| `lock_amutex_w4`, `lock_amutex_w64`, `lock_arwlock_mix16`, `lock_arwlock_r64` | `bench_sync_offloop`: plain threads on one lock | off-loop locks at low and high thread counts; one 1.59 change won at 64 threads and lost 4-9% at 4, another halved `lock_amutex_w64` (fixed in 2.0) |
| `timer_scale_8` | `bench_timer_scale`: 8 loops arming and cancelling | the timer heap under load |
| `exec_spawn_8` | `bench_exec_scale`: spawn throughput, 8 loops | task creation and work stealing |
| `wal_fiber_c8`, `wal_thread_c1` | sqlxtc `bench_wal`: group commit | the durable-commit path |

A bench that the base release predates (for example `bench_hop` before
1.59) is reported as "only one side measured this cell: not judged", and so
is a cell whose bench reads zero on one side (for example the WAL
cells against 1.58, whose WAL has no thread-mode commit path).

The gate does not cover `xtc_batch`.  It configures both sides without
`--enable-sched-policy`, so the batch API returns `XTC_E_NOSYS` there,
and building a sched-policy variant of each release for one cell would
double the gate's build.  Before a release that touches `src/ptc/batch.c`,
run `bench_batch_mt` by hand on both releases (`make bench_batch_mt` in a
`--enable-sched-policy` build, then `./bench_batch_mt`).  It prints the
owner-loop `xtc_batch_recharge`, and `xtc_batch_post_recharge` and
`xtc_batch_post_change` from a plain thread, with an op in flight and on an
idle group, in ns per change.

To guard a new path, add one line to `cells()` in `scripts/perf-gate.sh`:
the name, 1 if higher is better (throughput) or 0 if lower is better
(latency), its threshold, the command, and an awk program that prints the
one number to compare.
