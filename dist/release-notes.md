# libxtc 2026.12.25

libxtc 2026.12.25 is a development release from `main`, published as a
pre-release, and the fifth of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.25"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It answers the davros reports filed from 2026-12-20 to 2026-12-24: 43,
59, 60, 61, 62, 63, and 64.  No signature changed and no field moved, so
a binary built against 2026.12.21 runs on it.  Two option structs grew
at their ends (below): a program built against 2026.12.21 passes the old
size and keeps the old behaviour.  2.9.0 on `lts/2.9` stays the newest
LTS release, marked Latest.

## Fixed

- **libxtc did not build on illumos** (davros report 62).  `io_net.c`
  asserted that a whole `struct sockaddr_storage` fits in an
  `xtc_net_addr_t`, which holds 128 bytes; on illumos and OpenBSD it is
  256.  The struct keeps its size: its 128 bytes are now the contract,
  enough for any `AF_INET`, `AF_INET6`, or `AF_UNIX` address, and every
  use is sized by it.  A received sender's address the kernel reports
  longer than that is refused (`XTC_E_INVAL`), never read past.  Since
  2.9.0, every release had the assertion.
- **`test_sim_netbatch` failed on illumos**, where an `AF_UNIX` stream
  takes about 128 KiB whatever `SO_SNDBUF` says, so a writer parked on a
  full socket that the simulator never woke.  Each reader now wakes its
  writer after every read, and the buffers are small, so the park path
  runs on Linux too.
- **An offloaded read or write on Windows could move another's bytes**
  (report 60).  The blocking pool's read was a seek and then a read on
  the shared C runtime descriptor, so two jobs on one descriptor read at
  each other's offsets: davros measured 38 and 51 wrong requests in 270
  under `XTC_AIO_FORCE_OFFLOAD=1`.  The pool now reads and writes with
  `ReadFile` and `WriteFile` at the request's own offset.  An offloaded
  write on an `XTC_FS_APPEND` descriptor now writes at its offset, as
  the native Windows path always did.
- **On Windows `xtc_fs_dio_align` answered 4096 where the volume says
  512** (report 61).  No direct read parked: davros sized its expert
  cache's slots by that answer, and at 4096 the slots it could afford
  were fewer than one batched prefill pins.  The call now asks the
  volume (its logical sector size, and the file's buffer alignment), as
  Linux asks `statx`, and falls back to 4096 only when it cannot.
  `XTC_FS_DIRECT` is still not honoured on Windows.
- **An unpinned `xtc_par` pool lost about 4% on a core shared with a
  busy process** (report 43).  Since 2.7 the contended window has been
  per thread, and in an unpinned pool the scheduler moves other threads
  onto the busy core with their windows closed.  The new
  `xtc_par_opts_t.contended_pool` opens every thread's window when one
  arms, in an unpinned pool, as 2.6 did; davros's decode on a shared
  core then gains 3.8% over the default, within about 1% of 2.6.  It is
  off by default: on a host busy with load across the pool's own CPUs it
  costs more than the default does (at a 1 s window, median -19.9%
  against -10.1% in the bench's harshest mode), and at the default lease
  it gains nothing.  A pinned pool ignores it.
- **A supervised child's `recv_to` could not learn an incarnation's pid
  before its first message** (report 59).  The new
  `xtc_xproc_sup_t.notify_up` sends `recv_to` a start notice naming the
  pid each incarnation's messages will come from, before any of them;
  `xtc_xproc_up_info` decodes it.  With it set, a killed body waits (up
  to 4 s) for the old incarnation's last messages and DOWN to reach
  `recv_to` before the next start notice.
- **A child's crash reached its parent only after its core was written**
  (report 63).  The kernel keeps a dumping process's descriptors open
  until the core is out: davros saw 66 to 126 s for a 360 MB engine
  process.  The crash handler, and `xtc_panic`, now shut the child's
  side of its xproc channel before the dump.  A parent that asks
  (`xtc_xproc_notify_end`, or `xtc_xproc_sup_t.notify_end`) gets an end
  notice after the child's last message and before its DOWN;
  `xtc_xproc_end_info` decodes it.  The DOWN still comes at the reaping,
  with the real signal.  A forked process of the child that crashes does
  not end the child's channel.
- **A crash on Windows wrote no crash dump** (report 64).
  `xtc_crash_handler_install` returned `XTC_E_NOSYS` there.  It now
  installs an unhandled-exception filter and a `SIGABRT` handler that
  write the banner, the backtrace, and the loop and proc listing to
  stderr, then let the process end with the status it would have had
  (0xC0000005, 0xC0000409, 0xC0000094), so `xtc_xproc` still maps it.
  When several threads fault at once, the first writes the dump and the
  others wait.  libxtc's own threads get room to dump a stack overflow;
  fibers and other threads do not.  The filter is installed once.  The
  DOWN of a Windows child that calls `abort()` now carries 6 (it was 9),
  as an exit code: a Windows crash DOWN has kind `XTC_DOWN_KIND_EXIT`.
  Threads that call `abort()` at the same instant may cut the dump short
  and may exit 3, because the C runtime resets `SIGABRT` to its default
  before it calls the handler.

## Added

- `xtc_par_opts_t.contended_pool` (above).
- `xtc_xproc_sup_t.notify_up` and `notify_end`, `xtc_xproc_notify_end`,
  `xtc_xproc_up_info`, and `xtc_xproc_end_info` (above).  The 30_sandbox
  example's ocrd routes its engines' replies through a `recv_to` that is
  told of each engine as it starts and as it crashes.

The two option structs grow at their ends: `xtc_par_opts_t` 80 to 88
bytes and `xtc_xproc_sup_t` 72 to 88.  A caller built against 2026.12.21
passes the old size and gets the old behaviour.

## Qualification

On the release tree: `make check` on io_uring and poll, and on epoll
apart from one run of `test_stack_reclaim`'s `monitor_entries_200k`,
whose resident growth read 2148 kB against its 2048 kB bound once and 12
to 2040 kB in 48 reruns, under load and without transparent huge pages;
clang `-Werror`; AddressSanitizer with UBSan (0 reports);
ThreadSanitizer (0 races); `make check-dst` (108 tests); the seed corpus
(83); every planted bug caught (156); a 100,000-seed swarm (0 failures);
meson (136 tests); the sqlxtc suite and its valgrind run (157 of 157
clean); musl; all four TLS backends; the rexis, kaka, and lorb suites;
and the examples, on x86-64 Linux.  The abidiff run against 2.9.0
reports the break of the major (1000 functions removed, 14 added, SONAME
libxtc.so.2 to libxtc.so.3), and the compatibility check against
2026.12.21 passes.  On FreeBSD 15.1 x86-64, `make check` (TLS, clang and
gcc `-Werror`, shared, diagnostic, the simulator, the examples, and
poll); the MSVC build and its test subset on Windows Server 2025 x64
(109 passed, 1 skipped), the new crash dump and xproc end-notice tests
among them; and the performance gate against 2026.12.21 on a 96-vCPU
bare-metal x86-64 host, run twice (0 regressions).  On OmniOS r151060,
during development and not on the final tree, the library built with 0
warnings and `make check-dst` passed; its `make check` there has
failures that predate this release (in `test_accel`, two shell gates,
and two examples).  Each fix was reviewed by a second agent, which ran
its test against the unfixed library.  macOS and aarch64 run in CI.  Not
run for this release: Windows on ARM64 and the io_uring use gate.
