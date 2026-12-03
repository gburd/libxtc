# libxtc 2026.12.03

libxtc 2026.12.03 is a development release from `main`, published as
a pre-release.  Its ABI level is 2.6.0: the SONAME stays libxtc.so.2
(the file is libxtc.so.2.6.0), the library exports 2026.12.02's
functions at their old version nodes plus 1 new one in XTC_2.6, and
none was removed (abidiff against v2026.12.02: status 4, 0 removed, 1
added, and 3 changed, each an append to a size-first struct).
`xtc_version_string()` returns "2026.12.03";
`xtc_version_components()` and the XTC_VERSION_MAJOR, _MINOR, and
_PATCH macros give 2.6.0.

The LTS line is 2.1.x on `lts/2.1`.  2.1.10 ships alongside this
release, with the fixes below marked "also in 2.1.10", and is "Latest".
A development release ships source artefacts only (the source tarball,
the single-file amalgamation, and the man pages), no .deb or .rpm, so
it never replaces an LTS install.  It is supported until the next
development release.  See docs/abi-stability.md, "Long-term support
and release lines", and SECURITY.md.

This release answers the reports a downstream server's port filed
(31 to 35); docs/KNOWN_ISSUES.md has the full account of each.

## Behaviour change

- Every file descriptor libxtc returns is close-on-exec: those from
  `xtc_fs_open`, `xtc_fs_mkstemp`, `xtc_aio_open` and `xtc_bdev_open`,
  and the ones the library keeps for itself.  Sockets always were.  A
  child process the program spawns no longer inherits an open file, so
  it cannot read or write it, and an unlinked file's blocks are freed
  when the program closes it rather than when the child exits.  A
  program that relied on a child inheriting one of these descriptors
  now finds it closed there; clear `FD_CLOEXEC` with `fcntl` after the
  open to keep the old behaviour.  Windows uses `_O_NOINHERIT`.  Also
  in 2.1.10.

## New API (XTC_2.6)

- `xtc_metrics_set_scale(metric, scale)` and
  `xtc_metric_family_opts_t.scale`: an exposition factor for a counter
  or a gauge, as histograms already had.  A counter kept in
  nanoseconds renders as Prometheus seconds, with enough digits that a
  1 ns step survives.  An unscaled metric renders exactly as before.

## xtc_par: an opt-in contended poll window

- `xtc_par_opts_t.contended_ns` and `.spin_contended_ns`: when a pool
  thread sees it lost its core twice, 5 to 50 ms apart, every thread of
  the pool polls a short budget for `contended_ns`, which helps a pool
  whose cores another process shares.  Off by default.
- `xtc_par_stats_t.preempts` and `.windows` say whether a pool's cores
  are shared; read `windows` with the window off to decide whether to
  turn it on.
- Measured on a 32-vCPU x86-64 host with a busy process sharing one of
  the pool's CPUs: a 1 s window is worth +23.7% at 100 us of work per
  dispatch and +38.7% at 200 us.  But the trigger cannot tell a shared
  core from a single stray gap well enough to be free: with one 2 ms
  stray burst injected every 1.1 s on an otherwise idle host, a 1 s
  window opened in 19 of 50 runs and those runs lost 14.6%.  A 20 ms
  window bounds that to 0.4% and keeps under half the gain.  Neither
  cleared the bar for a default, so the window is a setting for a
  caller who knows its cores are shared.  The table is in `xtc_par(3)`.
- A 2.5-sized `xtc_par_opts_t` gets the window off, which is 2.5's
  poll; measured against 2.5, within 0.1% quiet and shared.

## Library fixes

- A fault inside caller code on a library thread now reaches
  `xtc_crash_handler_install`'s handler and writes its dump: on
  `xtc_par` workers, blocking-pool workers, the RCU reclaimer (it runs
  the caller's free function), the lock manager's deadlock detector
  (it runs the caller's victim picker), and the slab's PSI listener.
  Those threads start with every signal blocked, so the kernel killed
  the process with no dump.  The fault is still not contained there:
  containment is a proc construct.  Also in 2.1.10, for the threads
  2.1 has.
- `xtc_ncpus` and `xtc_topology` honour a FreeBSD cpuset and an
  illumos processor set, and on illumos they now agree when a CPU is
  offline.  A process confined to some CPUs planned threads onto CPUs
  it may not use, and `xtc_thread_set_cpus` refused them.  On illumos
  `xtc_ncpus` now asks the kernel about every CPU id (about 170 us a
  call); call it at start-up, as the header says.  Also in 2.1.10, for
  `xtc_ncpus`.
- A huge CPU quota in a cgroup's `cpu.max` no longer overflows the
  quota arithmetic in `xtc_ncpus`.  Also in 2.1.10.
- `xtc_par_create` refuses a `contended_ns` or `spin_contended_ns`
  over an hour, and the pool's deadline arithmetic saturates, so no
  option overflows it; `spin_ns = INT64_MAX` had overflowed since 2.4.
- Tests: `test_cpu` compares the count and the topology through a
  cgroup quota, and its CPU-pinning cases pick a CPU from the usable
  set, so it passes inside a cpuset.

## Qualification

On the release candidate (the p172 integration tree), on Linux
x86-64: make check on the io_uring, epoll, and poll backends, and once
with TMPDIR on XFS; a clang -Werror build; AddressSanitizer with
UndefinedBehaviorSanitizer (0 reports) and ThreadSanitizer (0 races)
on the suites this release touches; check-dst (100 OK), the
pinned-seed corpus (56 of 56), all 125 planted bugs caught, and the
100,000-seed swarm with 0 failures; meson test (133 OK); the sqlxtc
test suite; musl's C tests; the C suite on the OpenSSL, GnuTLS,
wolfSSL, and mbedTLS backends; sqlxtc's test-valgrind (153 of 154
clean, the one test that fails the same way on 2026.12.02 under
valgrind, with 0 memcheck errors); and abidiff and compat-check
against v2026.12.02.

On other platforms: Windows Server 2025 x64 (MSVC 19.44, IOCP) passed
the build_msvc.bat gate and its munit subset (108 passed, 0 failed, 1
skipped) with 0 warnings; FreeBSD 15.1 (kqueue) passed a -Werror build
with 0 warnings, check-dst (100 OK), and make check apart from
`test_rcu`'s `/synchronize_parks`, whose 50 ms bound on a parked
writer's wake fails there about 1 run in 15 on 8 CPUs and about half
the runs on 2, on this release and on 2026.12.02 alike (rcu.c is
unchanged); illumos passed make check and check-dst.  The Windows 11
ARM64 host and the aarch64 and riscv64 Linux hosts did not run this
candidate, and there was no macOS host; CI's macOS job covers the
final tree.

No bare-metal performance gate ran for this release.  The one change
on a hot path is the clock read `xtc_par`'s poll now makes on its way
out of a long poll, which an A/B of the window-off pool against
2026.12.02 measured within 0.1%, quiet and shared, over 40 runs each.

On the release commit itself: make check (autotools) and meson test,
the amalgamation, and CI.
