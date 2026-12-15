# libxtc 2026.12.15

libxtc 2026.12.15 is a development release from `main`, published as a
pre-release, and the first release of the 3 line.  Its ABI level is
3.0.0: the SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), every
export carries the one symbol node XTC_3.0, and the release breaks the
2.x ABI and API on purpose, as a major does.  `xtc_version_string()`
returns "2026.12.15"; `xtc_version_components()` and the
XTC_VERSION_MAJOR, _MINOR, and _PATCH macros give 3.0.0.

A 2.x program keeps running against libxtc.so.2 from an LTS line: 2.9.x
on `lts/2.9` (2.9.0 is the newest LTS release, marked Latest) and 2.1.x
on `lts/2.1`.  It moves to 3.0 by rebuilding: `scripts/migrate-3.0.sed`
rewrites the renamed names (`sed -E -i -f scripts/migrate-3.0.sed
FILE...`), `scripts/migrate-3.0.txt` lists the calls to move by hand,
and docs/upgrading-3.0.md explains each change.  3.0.0 itself, a
SemVer release, will be the first LTS release of the 3 line; until then
the 3 line ships as development releases, source artefacts only, each
supported until the next.

## Breaking changes

- **The deprecated 2.x names are removed.**  The 98 names 2.x marked
  deprecated are gone from the headers and from libxtc.so.3, with their
  bridges: the 2.2 renames, `xtc_exit_pid_deadline`, the 2.9 `_d`,
  `_mt`, and `_ex` renames, the five `xtc_aio` calls that returned a
  count or a descriptor in the int (`xtc_aio_pread` and the rest), and
  the `xtc_rwlock_*` bridges.  The thread lock is `xtc_thrd_rwlock_*`;
  the `xtc_rwlock` name is not reused in 3.0.
- **One code per outcome.**  Every timed wait returns `XTC_E_TIMEDOUT`
  when its `timeout_ns` or `deadline_ns` runs out (38 calls returned
  `XTC_E_AGAIN`), and `XTC_E_AGAIN` means only that an `XTC_NOWAIT`
  attempt found nothing; every negative timeout waits
  (`xtc_arena_group_discard` checked once).  Every call refused for its
  calling context returns `XTC_E_STATE` (36 returned `XTC_E_INVAL`,
  `xtc_recv_correlate` `XTC_E_AGAIN`), so `XTC_E_INVAL` means a bad
  argument value only.  `xtc_err_is_timeout(rc)` accepts both codes in
  2.8 and later, the portable test across the two lines.
- **The lock layer is unfrozen.**  `xtc_lockmgr_opts_t`,
  `xtc_lockmgr_stat_t`, and `xtc_lrlock_opts_t` start with `size_t
  size` and have one initializer each (`XTC_LOCKMGR_OPTS_INIT`, and the
  new `XTC_LOCKMGR_STAT_INIT` and `XTC_LRLOCK_OPTS_INIT`); a struct
  zeroed by hand is refused.  The `XTC_LW_*` aliases,
  `xtc_lwlock_acquire_cond`, and `XTC_LOCKMGR_OPTS_DEFAULT` are gone.
- **Six calls take their twin's arguments.**  `xtc_notify_create` and
  `xtc_barrier_create` take their options; `xtc_recv_match` takes the
  receive mark, the `xtc_msg_info_t` predicate, and `out_info`;
  `xtc_net_apply_tcp_opts` takes `out_applied`; `xtc_lrlock_create` and
  `xtc_alrlock_create` take a size-first options struct.  The
  `_create_opts`, `_ex`, and `_since` twins are gone.  The names stay,
  so the compiler finds each call to change.
- **Four headers are stable.**  `xtc_sim.h`, `xtc_inject.h`,
  `xtc_thread.h`, and `xtc_par.h` move to the stable tier, and
  `<xtc.h>` includes them.  Each was checked against the naming and
  outcome rules first: 22 names changed (the scheduling policies are
  `XTC_THREAD_SCHED_*`, `xtc_topo_cpu_t` is `xtc_topology_cpu_t`,
  `xtc_inject_check` is `xtc_inject_has_attachment`, `xtc_sim_active`
  is `xtc_sim_is_active`, and the rest in docs/deprecations.md,
  "Renamed in 3.0"), and six calls changed a type or a code under their
  own names (`xtc_sim_exec_run` takes an `int64_t` step budget;
  `xtc_inject_detach` and `_wakeup` return `XTC_E_NOTFOUND` for an
  unknown name).
- **`xtc_aio_req_t.len` is a `size_t`**, as the scalar calls take it
  (the struct is 56 bytes), capped at `XTC_AIO_MAX_LEN` like them.

## Since 2.9.0

Everything in 2.9.0 (placement, NUMA memory, zero-copy and batched
network calls, durable file I/O calls, loop and pool counters, the
parking channel calls) is in this release.  Fixed on `main` since, and
on `lts/2.9` for 2.9.1:

- **sqlxtc could lose commits on a restart right after a kill -9.**  A
  process killed with an io_uring write in flight is reaped before the
  write lands, and the example's open could read the WAL, truncate its
  torn tail and append there in that window; the dead process's last
  frame then landed on top of the new one.  Every fd that writes a
  store file now holds a shared `flock`, and the open waits for an
  exclusive one on the page file and each WAL segment before it reads
  them.  `test_crash_oracle` found it in CI; on a disk with a 25 ms
  write latency it failed nearly every run before the fix and none of
  9 after.  The library is not affected.
- `test_kill_late` checks the order of the DOWN and the awaited task,
  not a time, and `test_io_events` uses an atomic stop flag.

## Qualification

On the release candidate: `make check` on io_uring, epoll, and poll,
clang `-Werror`, AddressSanitizer with UBSan (0 reports),
ThreadSanitizer (0 races), `make check-dst` (108 tests), the seed
corpus (83), every planted bug caught, a 100,000-seed swarm (0
failures), meson (136 tests), the sqlxtc suite and its valgrind run
(157 of 157 clean), musl, all four TLS backends, the rexis, kaka, and
lorb suites, and the examples, on x86-64 Linux; abidiff against 2.9.0,
which reports the intended break (1000 functions removed, 9 added,
SONAME libxtc.so.2 to libxtc.so.3; the compatibility check starts with
the first release of the 3 line); `make check` on FreeBSD 15.1 x86-64;
the MSVC build and its test subset on Windows on ARM64 (109 passed, 1
skipped); and the performance gate against 2.9.0 on a 96-vCPU
bare-metal x86-64 host, run twice (0 regressions).  The sqlxtc fix was
checked after those runs: `make check-dst` (108), the seed corpus (83),
the sqlxtc suite, and `test_crash_oracle` on a 25 ms disk (9 of 9
runs, against 3 of 3 failing before it).  macOS, FreeBSD, and aarch64
run in CI.  Not run for this release: Windows x64 and illumos.
