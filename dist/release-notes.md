# libxtc 2026.12.26

libxtc 2026.12.26 is a development release from `main`, published as a
pre-release, and the sixth of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.26"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It carries what a round of measuring the examples at size found in the
library, and it answers davros reports 65 and 67.  No signature changed,
no field moved, no struct grew, and no function was added, so a binary
built against 2026.12.25 runs on it.  2.9.1 on `lts/2.9`, released with
it, is the newest LTS release, marked Latest.

## Fixed

- **A stop requested while an `xtc_tnt` system started was lost.**
  `xtc_tnt_run` blocks, so a program installs its signal handler first,
  and the handler's `xtc_tnt_stop` can come at any point of the start.
  Until the runtime was published the stop found nothing and returned,
  and for a stretch after that the executor cleared it: a stop made at
  each allocation of the start in turn was lost at 45 of 45 points
  before the publication and 2 of 4 after, and the system ran until
  another stop.  A stop request is now kept until a run honors it.  One
  case that was a silent no-op behaves differently, and it is the fix: a
  stop made while no system runs makes the next `xtc_tnt_run` return
  `XTC_OK` at once, having started nothing.  The man page had named
  "main before `xtc_tnt_run`" as a place to call `xtc_tnt_spawn_on`
  from, which never worked; the first Isolates are spawned from the boot
  Isolate's init.
- **A call from another thread could use an `xtc_tnt` system after
  `xtc_tnt_run` freed it.**  `xtc_tnt_stop`, `xtc_tnt_send_from`, and
  `xtc_tnt_spawn_on` read the running system from any thread, and a call
  still in progress when the run returned went on in freed memory: with
  four callers sharing one CPU, AddressSanitizer reported a use after
  free in 12 of 12 tries.  Each call now holds the system while it uses
  it, and `xtc_tnt_run` waits for the holders.
- **A waiter freed with its loop was woken after the free** (davros
  report 67, and what its probe found).  A proc still parked when its
  loop is destroyed is freed without unwinding.  The report was the leak
  of its scopes.  For `xtc_send_wait` and `xtc_reg_whereis_wait` it was
  worse: the node each links outside the proc stayed linked, and the
  next wake of it reached the freed fiber (a heap-use-after-free in 5 of
  5 runs under AddressSanitizer, also in 2.9).  Loop and executor
  teardown now run the library's own wait finalizers for each proc they
  free, for every loop of an executor before the first is finalized, and
  a registry destroyed with waiters still listed lives until the last
  unlinks.  No finalizer, recovery record, or at-exit hook of the
  application's runs at a destroy, as before, and the headers and man
  pages now state that contract: end such procs before the loop stops.
  Still open, and documented: a proc freed while parked on a
  synchronization object of the application's own (a notify, a
  semaphore, a mutex, a channel, and the others) stays queued on it, so
  signalling that object after the destroy is a use after free.
- **A crash with the allocator's lock held wrote no backtrace on
  Linux.**  glibc's first `backtrace()` in a process loads libgcc_s and
  allocates, and libxtc's crash handler made that first call: with a
  fault delivered inside `malloc` or `free`, the dump had its frames in
  19 of 200 runs and hung before the first in the other 181.
  `xtc_crash_handler_install` now takes one backtrace before it installs
  the handler (200 of 200).  Every release with the crash handler had
  this.  Still open, and documented: after its backtrace the handler
  lists loops and procs, which allocates, so a crash under the
  allocator's lock can leave the process stopped in its handler, with no
  core, until something kills it.
- **A gcc `-fsanitize=address` build on FreeBSD could not be linked**
  (davros report 65).  configure took the execinfo backtrace tier when
  `backtrace()` linked, which under a sanitizer it does, and the code
  then called `backtrace_symbols_fd()`, which lives in libexecinfo.
  FreeBSD's `backtrace_symbols_fd` allocates (13 `malloc`, 42 `calloc`,
  and 56 `free` calls for three frames), which a crash handler must not,
  so libxtc does not search that library: configure and meson take the
  tier only where both functions link, and never on the BSDs, which stay
  on the compiler's unwinder in plain and sanitizer builds alike.  A
  static consumer needs no new library.  What a FreeBSD dump does
  without is names for static functions and for executables not linked
  `-rdynamic`.
- **The doc gate failed when two builds ran on one host.**  It lists
  `/tmp` before and after each snippet, and saw the other build's files.
  A name now counts only if it is still there after the snippet has
  ended.

## Faster

- **`xtc_tnt` no longer examines every Isolate slot on every tick.**  A
  shard walked each arena whole, 4096 slots for the echo example, once
  to run the ready Isolates and again to decide whether to park, which
  set a floor of about 99 microseconds a round trip on one connection.
  An arena now counts its ready Isolates.  On a shard whose Isolates are
  all ready every tick the count costs about a nanosecond a handler call
  (3 to 4% on a benchmark that only yields) and saves nothing.
- **An `xtc_tnt` I/O operation no longer makes and frees a fiber.**
  Each staged operation was carried by a courier proc that exited; past
  64 in flight on a thread, that was a stack mapped and unmapped per
  operation.  A courier now waits for its shard's next operation.
  Together with the count, the 08_tnt echo server went from 9.9k to
  43.7k round trips a second on one connection, from 29.3k to 75.1k at
  512 connections on one shard, and from 36.5k to 625k at 4096
  connections on 8 shards, on a 112-core host with other work running.
  A shard now keeps its peak number of couriers for about a fifth of a
  second after a burst.

## Examples

The examples moved by 79 commits; their READMEs carry the measurements.
05_rexis keys its table hash, so chosen keys cannot flood a bucket
(12.5k to 1.34M SETs a second on colliding keys), and feeds its latency
histogram from a sample.  07_kaka sums records eight bytes at a time,
lets one fdatasync acknowledge up to 256 produces, and shares a sync
among queued offset commits (1,220 a second at any client count before;
44,200 at 256 clients).  09_pgmock sends each reply with one send.
11_lorb caches each price level's subtree height.  16_l2book busy-polls
by default only when the process has a CPU for every polling thread.
18_clickstream, 25_pageio, 26_spool, 27_tenants, and 35_kvlog each got
faster where it shows at size.  06_sqlxtc's and several examples' tests
no longer leave files in `/tmp`.

## Qualification

The Linux gates ran on the tree one commit before the last two test and
document commits; those two changed one test file and one man page, and
the tests they touch were run again on the release tree.  `make check`
on io_uring, epoll, and poll; clang `-Werror`; AddressSanitizer with
UBSan (0 reports); ThreadSanitizer, the six tnt tests among its suites
(0 races); `make check-dst` (108 tests); the seed corpus (84, with the
new pinned seed); every planted bug caught (161); a 100,000-seed swarm
(0 failures); meson (136 tests); the sqlxtc suite and its valgrind run
(157 of 157 clean); musl; all four TLS backends; the rexis, kaka, and
lorb suites; and the examples, on x86-64 Linux.  The abidiff run against
2.9.0 reports the break of the major (1000 functions removed, 14 added,
SONAME libxtc.so.2 to libxtc.so.3), and the compatibility check against
2026.12.25 passes.  On FreeBSD 15.1 x86-64, `make check` (TLS, clang and
gcc `-Werror`, shared, diagnostic, the simulator, the examples, and
poll), and by hand the four builds of davros report 65 with a faulting
program in each.  The MSVC build and its test subset on Windows Server
2025 x64 (109 passed, 1 skipped: `xtc_tnt` is POSIX only).  The
performance gate against 2026.12.25 on a 96-vCPU bare-metal x86-64 host,
run twice (0 regressions); it has no `xtc_tnt` cell.  CI on the pushed
tree passed its 33 jobs (macOS and aarch64 among them).  Each change was
reviewed by a second agent, which ran its test against the unfixed
library and wrote mutants of the fix.

Not covered.  The examples' numbers were taken with other measurements
running on the same host, and none is from a quiet one.  The teardown
fix's pass over every loop of an executor is guarded by one test, and
only under AddressSanitizer.  A fault on FreeBSD under the allocator's
lock in gcc-built code can still lose its backtrace.  Not run for this
release: Windows on ARM64, illumos, and the io_uring use gate.
