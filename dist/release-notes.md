# libxtc 2026.12.17

libxtc 2026.12.17 is a development release from `main`, published as a
pre-release, and the second of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.17"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It follows a review of the 3.0 API against 2.9 and the C library's
conventions: where 2026.12.15 had moved a call away from the shape a
reader who knows libc expects, this release moves it back, and where a
struct's name did not match the function that fills it, the struct
takes the function's name.  A 2.x program still moves to 3.0 by
rebuilding: `scripts/migrate-3.0.sed` rewrites the renamed names (`sed
-E -i -f scripts/migrate-3.0.sed FILE...`), `scripts/migrate-3.0.txt`
lists the calls to move by hand, and docs/upgrading-3.0.md explains
each change.  2.9.0 on `lts/2.9` stays the newest LTS release, marked
Latest.

## Rebuild a program built against 2026.12.15

The library is still libxtc.so.3 with the one node XTC_3.0, so a
binary built against 2026.12.15 loads it, but some calls it makes take
different arguments now.  Rebuild it; do not only recompile where the
compiler stops.  Before 3.0.0, the first LTS release of the 3 line, a
development release may make such a change (docs/abi-stability.md,
"Breaks between development releases before 3.0.0"); from 3.0.0 on, a
changed signature is a new name.

- **Four functions keep their names and take different arguments:**
  `xtc_barrier_create`, `xtc_lrlock_create`, `xtc_alrlock_create`, and
  `xtc_recv_match` (with its predicate type `xtc_match_fn`).  An old
  binary calls them with the 2026.12.15 arguments: a marked
  `xtc_recv_match` calls the mark as its predicate and crashes, and
  the creates read their options from where the old call passed its
  out pointer.
- **Two structs changed layout:** `xtc_barrier_opts_t` lost `parties`
  (24 bytes to 16), and `xtc_lrlock_opts_t` lost `data_size` (64 bytes
  to 56).
- **Renamed calls fail to link:** `xtc_aio_read`, `_write`, `_readv`,
  and `_writev` are gone (an old binary that calls one fails with a
  symbol lookup error).

## Changes

- **The `xtc_aio` offset calls are `xtc_aio_pread`, `_pwrite`,
  `_preadv`, and `_pwritev` again,** with the same arguments as the
  2026.12.15 `xtc_aio_read` and the rest: `(fd, buf, len, off, &n)`,
  returning `XTC_OK` with the count in `n`.  They take an offset, as
  `pread(2)` and `xtc_fs_pread` do.  The sed script renames the 2.9 and
  2026.12.15 names.
- **`xtc_barrier_create(parties, opts, &b)`** takes the count first and
  the options after it (NULL for the defaults), as
  `pthread_barrier_init` keeps its count apart from its attributes.
- **`xtc_lrlock_create(data_size, opts, &l)`** and `xtc_alrlock_create`
  take the data size first and the options after it (NULL for the
  defaults).
- **`xtc_recv_match` has its 2.x shape again:** `(match_fn, user, &out,
  &out_size, timeout_ns)` with the payload predicate `xtc_match_fn`,
  `(const void *data, size_t size, void *user)`, so a 2.x selective
  receive compiles unchanged.  The 2026.12.15 form, with a receive mark,
  an `out_info`, and a predicate shown an `xtc_msg_info_t`, is
  `xtc_recv_match_info`, with the predicate type `xtc_match_info_fn`.
  Build that move with `-Werror=incompatible-pointer-types`: gcc 13 and
  older and clang 15 and older only warn when a predicate's type does
  not match, and the call then never matches.
- **A stats struct takes the name of the function that fills it:**
  `xtc_par_stat` fills an `xtc_par_stat_t` (`XTC_PAR_STAT_INIT`), and
  `xtc_slab_stat` fills an `xtc_slab_stat_t` (`XTC_SLAB_STAT_INIT`),
  as `xtc_blocking_stat_t`, `xtc_lockmgr_stat_t`, and `xtc_fs_stat_t`
  already did.  The layouts are the same; the sed script renames
  `xtc_par_stats_t`, `xtc_slab_stats_t`, and their `_INIT` macros.
- **`xtc_reg_register(r, name, pid)`** is kept, as the short form of
  `xtc_reg_put(r, name, pid, NULL, 0)`; a taken name is `XTC_E_EXIST`
  (2.x: `XTC_E_INVAL`).

## Kept as they were, with the reason written down

- `xtc_runtime_set_stack_reclaim(0)` turns stack reclaim off, as it has
  since 2.2: changing what 0 means would silently change every 2.2 to
  2.9 caller.  The migration note for the 2.0 name
  `xtc_stack_reclaim_enable(0)`, whose 0 meant a one-page margin, says
  to pass the page size.
- An output struct whose `size` is 0 is still refused with
  `XTC_E_INVAL`.  Filling it to the library's size would overflow a
  caller built against an older 3.x header once a later 3.x release
  grows the struct, and a program does not rebuild when its shared
  library is replaced.  Start an output struct from its `XTC_*_INIT`
  macro.

## Fixed and documented

- `scripts/migrate-3.0.sed` no longer rewrites `#include "xtc_async.h"`
  when it renames `xtc_async` to `xtc_coro_spawn`.
- `xtc_lrlock`'s pages said that without a `sync_fn` a copy is a
  `memcpy`.  It is not: without one, the lock copies one copy over the
  other only when its operation log could not hold an operation, so a
  writer that changes the data directly needs a `sync_fn`.  The pages
  now say so; the behaviour is the same as in 2.9.
- `scripts/compat-check.sh` takes a per-release file of documented
  breaks (`test/abi/compat-breaks/<tag>.sed`); the one for 2026.12.15
  cuts its consumer's `xtc_lrlock_create` check, and every other check
  still runs against 2026.12.15.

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
2026.12.15, with its one documented break cut (`xtc_lrlock_create`);
`make check` on FreeBSD 15.1 x86-64 (TLS, clang and gcc `-Werror`,
shared, diagnostic, the simulator, the examples, and poll); the MSVC
build (0 warnings) and its test subset on Windows on ARM64 (109
passed, 1 skipped); and the performance gate against 2026.12.15 on a
96-vCPU bare-metal x86-64 host, run twice (0 regressions).  macOS and
aarch64 run in CI.  Not run for this release: Windows x64 and illumos.
