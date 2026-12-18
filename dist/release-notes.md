# libxtc 2026.12.18

libxtc 2026.12.18 is a development release from `main`, published as a
pre-release, and the third of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.18"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It carries two changes over 2026.12.17: a fix to `xtc_lrlock` without a
`sync_fn`, and a tail dump that names every live proc and registered
thread after its ring has wrapped.  No signature or struct layout
changed, so a binary built against 2026.12.17 runs on it unchanged.  A
2.x program still moves to 3.0 by rebuilding, as docs/upgrading-3.0.md
explains.  2.9.0 on `lts/2.9` stays the newest LTS release, marked
Latest.

## Fixed

- **An `xtc_lrlock` without a `sync_fn` now copies with `memcpy`.**  A
  lock's first publish and `xtc_lrlock_publish_full_sync` brought the
  writer's copy up to the readers' only through the `sync_fn`, and did
  nothing without one.  So the writer's copy lagged by one publish:
  three rounds of `n++` read back 1, 1, 2 for a writer that changes the
  data directly, and 2, 2, 4 for one that logs each change with
  `xtc_lrlock_apply_op`.  Without a `sync_fn` the copy is now a
  `memcpy`, the rule the lock already followed when its operation log
  could not hold an operation.  A lock with a `sync_fn` behaves as
  before.  `xtc_lrlock_publish` still replays only the logged
  operations, so a writer that changes the data directly publishes with
  `xtc_lrlock_publish_full_sync`; xtc_lrlock(3) says so.  The same fix
  is on `lts/2.9` and `lts/2.1` for their next releases.

## Changed

- **A dial9 dump names every live proc and registered thread, even
  after the ring wrapped.**  A proc's name and an `xtc_thread_register`
  name used to reach the tail only on that proc's or thread's SPAWN
  record.  Once 16384 later records had been written, the dump showed
  its pid with no name.  `xtc_tail_dump_dial9`, and so
  `xtc_tail_spill_dial9`, now writes a TaskSpawnEvent at the trace's
  base time for each live named proc and registered thread whose SPAWN
  is no longer in the ring.  A registered thread's name is kept in a
  table of 512 entries, which is filled whether or not the tail is on
  and cleared when the thread exits; past 512, a thread is named by its
  SPAWN record alone, as before.  `xtc_thread_register` costs about
  160 ns more, once per thread.  A dump still allocates nothing beyond
  its snapshot, so a spill from a fault handler still allocates no
  more; naming the live procs there is best-effort, as the crash
  dump's proc list is.  The XTCL dump (`xtc_tail_dump`) is unchanged
  and carries no names, and labels are not kept.

## Qualification

On the release tree: `make check` on io_uring, epoll, and poll, clang
`-Werror`, AddressSanitizer with UBSan (0 reports), ThreadSanitizer (0
races), `make check-dst` (108 tests), the seed corpus (83), every
planted bug caught, a 100,000-seed swarm (0 failures), meson (136
tests), the sqlxtc suite and its valgrind run (157 of 157 clean), musl,
all four TLS backends, the rexis, kaka, and lorb suites, and the
examples, on x86-64 Linux; abidiff against 2.9.0, which reports the
break of the major (1000 functions removed, 10 added, SONAME
libxtc.so.2 to libxtc.so.3); the compatibility check against
2026.12.17; `make check` on FreeBSD 15.1 x86-64 (TLS, clang and gcc
`-Werror`, shared, diagnostic, the simulator, the examples, and poll);
the MSVC build (0 warnings) and its test subset on Windows on ARM64
(109 passed, 1 skipped); and the performance gate against 2026.12.17
on a 96-vCPU bare-metal x86-64 host, run twice (0 regressions).  macOS
and aarch64 run in CI.  Not run for this release: Windows x64 and
illumos.

On FreeBSD the poll cell failed once, in the 23_quorum example ("a
write that waits for the slow replica was ready at once"), and passed
when the cell was run again; the example passed 70 of 70 runs on its
own, 40 of them with every CPU busy.  The check fails when the
coordinator first polls a write only after the write has finished:
after the slow replica's 20 ms answer, or after the one write's 5 ms
timeout.  The cell runs eight test programs at once on eight CPUs, so
a delay that long is possible.  It reads as a timing assumption in the
example, not a library fault; it was not reproduced.
