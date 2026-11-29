# libxtc 2026.11.29

libxtc 2026.11.29 is a development release from `main`, published as a
pre-release.  Its ABI level is 2.4.0: the SONAME stays libxtc.so.2 (the
file is libxtc.so.2.4.0), the library exports 2026.11.23's functions at
their old version nodes plus 53 new ones in XTC_2.4, and none was
removed (abidiff against v2026.11.23: status 4, 0 removed, 54 added,
and 5 changed, each an append to a size-first struct; the 54th is
`__xtc_recovery_landed`, which the fault-recovery macro expands
into).  `xtc_version_string()` returns "2026.11.29";
`xtc_version_components()` and the XTC_VERSION_MAJOR, _MINOR, and
_PATCH macros give 2.4.0.

The LTS line is 2.1.x on `lts/2.1`, and its newest release, 2.1.8,
stays "Latest".  A development release ships source artefacts only (the
source tarball, the single-file amalgamation, and the man pages), no
.deb or .rpm, so it never replaces an LTS install.  It is supported
until the next development release.  See docs/abi-stability.md,
"Long-term support and release lines", and SECURITY.md.

The library fixes below that also apply to 2.1 shipped on the LTS line
first: the RCU use-after-free with concurrent writers in 2.1.7; the
blocking pool's fork reset, the configure OpenSSL fallback, and the
release of a dead fiber's read side in 2.1.8.

This release answers every item of the reports a downstream server's
port filed (19 to 25): what each one asked for is in the sections
below or, where we declined it, in docs/KNOWN_ISSUES.md with the
reason.

## Behaviour changes

- `xtc_rcu_synchronize` parks a writer behind a slow reader instead of
  spinning, so a long read side costs the writer no CPU.  A reader that
  ends its read side wakes only the writers waiting for it.
- A fiber that ends inside an RCU read side (a kill, an exit, or a
  contained fault) no longer holds every later grace period open: its
  read side ends when the fiber is done or its loop is destroyed.
- A fork child keeps the RCU read sides of the forking thread and of
  the fibers first registered on it, and nothing else; inherited
  retirements are leaked, not run.  The child handler makes no call.
  On a target without a verified thread key (the keyed targets are
  x86-64 and aarch64, ELF and Darwin, and riscv64 ELF), and in a few
  documented cases, the child keeps none and logs one warning.  See
  xtc_rcu(3), "fork".
- A supervisor's restart counts leave out a restart it refuses, and a
  restart that waits for its group is counted when it runs.
- `xtc_timer_detach` of a handle already detached returns XTC_E_INVAL,
  where it used to succeed and miscount.
- `xtc_tls_enable_ktls(NULL)` and `xtc_tls_sendfile` with a bad
  argument return XTC_E_INVAL on every backend, where an OpenSSL build
  without kTLS returned XTC_E_NOSYS.
- The CPU count and memory limit the library uses come from the
  process's own cgroup (the tightest limit on its path to the root),
  so a systemd slice or scope's CPUQuota or MemoryMax is honoured
  outside a container too.  Inside a container nothing changes.
- The default loggers' over-budget and leaked-timer lines name a loop
  by the id `xtc_inspect_loops` reports.
- `xtc_loop_destroy` waits for the `xtc_par` dispatches of fibers parked
  in it before it frees their stacks.
- Windows: every socket is created non-inheritable
  (`WSA_FLAG_NO_HANDLE_INHERIT`), as POSIX sockets have always been
  close-on-exec, so a child process no longer holds the server's
  listening socket open after the server exits.
- The TCP keepalive fields of `xtc_tcp_opts_t` take effect on every
  platform: before, only Linux applied them, and macOS, Windows, and
  the BSDs ignored them silently.  `xtc_net_apply_tcp_opts_ex` reports
  which ones the platform applied.
- Windows: `xtc_fs_rename` replaces a file another process holds
  open, as POSIX does, and `xtc_fs_stat` reports mtime to 100 ns
  where it reported whole seconds.
- FreeBSD: libxtc.so is linked `-z nodelete`, so its fork handlers
  never outlive a dlclose.
- sqlxtc example: storage phase (b), below.  A store written by
  v2026.11.23 or older is refused at the start with a message that
  names the upgrade step.

## New API (XTC_2.4)

- Filesystem: XTC_FS_NOFOLLOW and XTC_FS_NONBLOCK for `xtc_fs_open`;
  `xtc_fs_stat_t.kind` (regular, directory, symlink, other);
  `xtc_fs_lstat` and `xtc_fs_fstat`.
- File AIO namespace operations: `xtc_aio_open`, `xtc_aio_stat`,
  `xtc_aio_rename`, and `xtc_aio_unlink`, submitted natively on
  io_uring when the kernel has all four and on the blocking pool
  otherwise, with one behaviour on both; `xtc_aio_dir_read` always runs
  on the pool.
- `xtc_fs_watch_open`, `_wait`, and `_close`: a proc or thread waits
  for a change in a directory (inotify on Linux, EVFILT_VNODE on the
  BSDs and macOS, a 100 ms signature scan on illumos, AIX, and Windows
  and under the simulator).
- TLS: `xtc_tls_by_fd` finds the session of a connection fd (a
  lock-free lookup), and `xtc_tls_handshake_deadline` bounds a
  handshake.
- Labelled metric families: `xtc_metric_family_create`, `_counter`,
  `_gauge`, `_hist`, `_refused`, and `_destroy`.
- `xtc_par_create`, `_run`, `_stats`, and `_destroy`: a data-parallel
  fork-join pool for compute, with `xtc_inspect_pars`.
- `xtc_topology` lists the usable CPUs with their core, package, cache,
  NUMA node, and relative capacity; `xtc_thread_set_cpus` pins a
  thread.
- `xtc_thrd_wait`: a plain thread waits on fds and xtc_notify objects
  together, with real-time timeouts.
- `xtc_notify_create_opts` and `xtc_barrier_create_opts` take a
  per-object spin budget.
- `xtc_batch_change_mt`, `xtc_batch_recharge_mt`, and
  `xtc_batch_preempt_mt`: change a member's charge, or preempt it, from
  another thread; `xtc_batch_async_opts_t.charge_refused` reports a
  change the group refused.  Experimental tier.
- `xtc_rcu_retire_async`: retire an object without a later
  synchronize; a libxtc reclaimer thread frees it after a grace period.
  It returns XTC_E_AGAIN above 65,536 pending and never waits.
- `xtc_child_spec_t.restart_delay_ns`, `restart_delay_max_ns`, and
  `restart_reset_ns`: a doubling restart backoff for a supervised
  child.
- `xtc_loop_info_t.timers_held`: the `xtc_timer_set` handles a loop
  still holds; a loop destroyed with some logs them at debug level.
- `xtc_mem_max`: the memory the process may use, from its cgroup, else
  the host.  `xtc_mem_avail`: how much more it can take, or
  XTC_E_NOSYS where the platform gives no usable answer, never a guess.
- RCU domains: `xtc_rcu_domain_create` and `_destroy`, and the `_d`
  forms of read_lock, read_unlock, retire, retire_async, synchronize,
  and current_epoch.  A domain has its own epoch, readers, and
  retirements, so a writer waits only for the readers of its own
  domain.  The calls without `_d` use the default domain, as before.
- `xtc_thread_set_qos` puts the calling thread in a power class
  (default, efficient, or performance): EcoQoS on Windows, a QoS
  class on macOS, and XTC_E_NOSYS elsewhere, Linux included.
  `xtc_exec_opts_t.qos` and
  `xtc_par_opts_t.qos` name the class for the threads libxtc starts.
- `xtc_net_dial_deadline`: a connect with an absolute deadline, on a
  fiber or off one; the deadline returns XTC_E_AGAIN.
  `xtc_net_apply_tcp_opts_ex` (above).
- `xtc_xproc_parent_send` and `xtc_xproc_recv_from`: a child process
  sends messages to its parent.  `xtc_xproc_child_body`: an
  `xtc_child_spec_t` body that runs the child in its own process, so a
  supervisor restarts it with its usual policy and backoff.
- `xtc_osproc` runs a program on Windows (the `opts.argv` path; a
  function body and a control socket stay POSIX-only), and the
  Windows `alarm` shim can be cancelled.
- `xtc_fs_sync_dir` makes a rename, create, or unlink durable;
  `xtc_fs_mkdir_mode` creates a directory with a mode.
- Simulator: `xtc_sim_io_ns_enable`, `xtc_sim_io_ns_crash`, and
  `xtc_sim_io_ns_eio_applied_enable` model the namespace operations'
  durability: a crash keeps only what was fsynced, by name.

## Library fixes

- `xtc_exec_opts_t.qos` is 64 bits at offset 16, so the struct grows
  from 16 to 24 bytes.  Release qualification failed a first cut that
  put it in the 2.3 struct's tail padding, where a 2.3 caller's
  uninitialised bytes would have been read as a class.  A new gate
  fails any new field inside a struct's last released size.
- A thread-exit destructor read or wrote its own thread's
  `_Thread_local` (the fiber stack pool, the slab magazines, and the
  lock manager's slot).  macOS frees that block first, so each was a
  use-after-free at thread exit there.  Each destructor now uses only
  the value its key passes.
- After a contained fault, AddressSanitizer's poison for the skipped
  frames outlived the recovery, so a later call reported an overflow
  that had not happened.  The recovery now unpoisons the fiber's
  stack.
- `xtc_osproc` and `test_osproc` on Windows handle a PATH of any
  length, up to the OS limit of 32,767 characters.
- musl: the host's online CPU count is read from the kernel, because
  musl's sysconf counts the calling thread's affinity mask, so an own
  spin budget no longer vanishes when the first thread to size one is
  pinned; and the futex wait builds without kernel headers.

- `xtc_rcu_synchronize` freed objects under readers when writers ran
  concurrently (davros report 22): the epoch now advances with a
  fetch-add, each retired record carries its own epoch, and three
  fences order the read side against the writer.  DST planted bugs 92
  and 93.  Cost, accepted: `micro_chash_get` 17.5 to 20.0 ns on x86-64.
  Shipped in 2.1.7.
- The blocking pool in a forked child: the child's pool was the
  parent's, with threads that do not exist, so a child's first offload
  hung.  A child-only fork handler, registered when the library loads,
  resets it with plain stores and calls nothing.  Shipped in 2.1.8.
- `xtc_accel_wait_fence` on FreeBSD waits as on Linux, and illumos waits
  on fence kinds known to poll honestly and refuses a DRM fd with
  XTC_E_NOSYS (its driver reports sync_files ready at once).
- KNOWN_ISSUES items closed this release: a leak in the lorb example's
  cancel path; x86-64 musl's involuntary preemption, now enabled, and
  its libunwind backtraces, now confirmed; `test_proc_wait_fd` on
  Windows; a DST test for a call racing `xtc_svr_stop`; and an
  allocation-failure sweep over the xtc_io lifecycle.  The rest of
  docs/KNOWN_ISSUES.md is reconciled: one dated status for the Windows
  backend, and deliberate limits filed as design notes rather than
  open defects.

## sqlxtc example: storage phase (b)

Rows now live in a log-structured row store, and the store is durable
through a segmented write-ahead log and a MANIFEST.

- Current row versions live in the row log: an in-memory nursery
  flushed into immutable on-disk runs.  Every current-version read goes
  there; the B-tree page file holds the secondary indexes and the
  superseded versions a snapshot reads.
- The store is a directory beside the page file, holding 64 MiB WAL
  segments, the MANIFEST, and the run files.  Every open replays the
  nursery from the MANIFEST's flush boundary, so the memory an open
  needs is bounded by the nursery, not the table.  A clean close
  flushes when the nursery holds a sixteenth of its bound, or when the
  next open would replay 4 MiB of log or more (then it starts a new
  segment first), so a restart does not add a run each time.
- A crash's torn write is cut off; damage at rest refuses the start.
  The log tells them apart by the sectors of the failing frame: a frame
  with an all-zero 512-byte sector is a torn write, else damage.  A
  bit flip in a frame that holds an all-zero sector (zero-padded binary
  values over about 1 KiB, 81 to 99.5% of such frames; none of 115,268
  text frames measured) still reads as a tear and drops the commits
  after it, as the old format did for every frame; the start logs the
  frames it discarded.  A per-sector marker is planned for a later
  phase.
- Every refused start changes no file, refuses again the next time,
  and names its reason and recovery step in docs/examples/sqlxtc.md.
  A full disk fail-stops the server.  A clean SIGTERM stop closes every
  connection first.
- The buffer pool sizes itself without --storage-frames: a quarter of
  the store's page and run files, at most a quarter of the memory the
  process may use (`xtc_mem_max`) and at most 1 GiB, and never fewer
  than 256 frames.  An explicit --storage-frames below the store's page
  count logs a warning naming the value to pass.
- `SHOW STORAGE` reports the row log's nursery rows, its runs on disk,
  and the nursery flushes since the open.
- Upgrading: there is no migration.  A store from v2026.11.23 or older
  is refused by name and left as it was; read its tables out with the
  older server and load them into a new store, as sqlxtc.md describes.
- Measured cost, 8 loops by 64 connections, against the pre-phase
  store, medians of 5 interleaved runs on a quiet 32-vCPU x86-64 host:
  point reads -4.2%, 100-row range scans -27.8% (-36.8% on a 96-vCPU
  bare-metal host), UPDATE -5.9%, INSERT
  -0.9%, DELETE -5.8%, the mixed workload -3.6 to -4.8% with its p99
  latency 9.4 ms against 17.8 to 18.3 ms; over 10 minutes -17%, flat,
  at half the disk.  The range scan's per-run seek and the run count
  are a later phase's work.
- Tests: 320 model-checked crash and clean cycles (351,454 operations,
  0 mismatches); 2,000 random power-cut images and 1,000 bit flips;
  the crash oracle; DST tiers for the flush, GC, reopen, and
  checkpoint; planted bugs 88 to 91, 112 to 118, and 144.

## Other examples

- lorb: a cancel's retired chash nodes are reclaimed; the README states
  what the synchronize in begin_op costs (about 7% of throughput, 8%
  of the median op, for a p999 about 39% better).

## Tests, build, and docs

- DST: check-dst runs 98 tiers; the 56 pinned seeds and 111 planted
  bugs pass.  New tiers: aiofs, par, svr_stop_race, sup_backoff, and
  the sqlxtc flush, plus phases in test_sim_rcu for the domains.
- Gates: `test_rcu_nocall.sh` disassembles the RCU fork handler from
  the built `.a` and `.so` and fails on any call or tail branch;
  `test_rcu_conservative.sh` builds and runs the conservative fork
  path; `test_tls_noktls.sh` builds the no-kTLS arm on any host;
  `test_tls_dtor.sh` fails a thread-exit destructor that reads a
  thread-local; `test_abi_layout.sh` fails a new field inside a
  struct's released size (test/abi/layout-released.txt).
- Build: every library object depends on every header under src/inc,
  so a header change rebuilds the library under GNU and BSD make.
  The DST scripts build on illumos.
- macOS: the first native `make check` and `make check-dst`, on arm64,
  and the fixes it needed in the tests and in two gates' link flags.
- CI: the TSan job runs test_batch under a scheduling policy; the musl
  job checks for libunwind before it requires it.
- Docs: docs/KNOWN_ISSUES.md has a CHANGED (2.4) or FIXED (2.4.0)
  entry for each change above; docs/abi-stability.md lists the four
  stable-tier structs 2.4 grows; the man pages cover every new call
  and field; and the release-docs audit's corrections.

## Qualification

On the candidate before the release commit (libxtc 7dbe1a52, examples
fd1a593), on a 48-core x86-64 Linux host, these passed: make check on
the io_uring, epoll, and poll backends with gcc, a clang -Werror build,
ASan with UBSan, and TSan on 14 tests; the API, C++ coexistence, and
doc-snippet gates; abidiff against v2026.11.23; make check-dst (98
tests), the 56 pinned DST seeds, the 111 planted bugs, and a
100,000-seed swarm with 0 failures; the sqlxtc suite on io_uring and
epoll, with clang, and under valgrind (154 of 154 clean), plus
test-latched and the 232-case test-compat; the crash oracle over 100
seeds (0 violations); the rexis suite with one and two loops; meson
(131 tests); an x86-64 musl build with libunwind; and a fresh clone's
make check.  The sqlxtc suite under ASan failed only the 5 tests with
known leaks on the connection-kill path.  compat-check against
v2026.11.23 failed, on the `xtc_exec_opts_t.qos` layout described
under Library fixes; on the fixed tree (9ada2358) it passed, with
abidiff, make check, the shared build, check-dst, and the sqlxtc
suite, and on the release candidate's tree the 56 pinned seeds and a
second 100,000-seed swarm with 0 failures.

On 7dbe1a52 and again on 9ada2358, on other platforms: Windows Server
2025 x64, and Windows 11 ARM64 and x64 (MSVC, IOCP), passed the
build_msvc.bat gate and its munit subset with 0 warnings; FreeBSD 15.1
(kqueue) passed a -Werror build and make check, and on 7dbe1a52 a
shared build and check-dst.  On 7dbe1a52: illumos passed make check
and, once its DST scripts were given __EXTENSIONS__ (a fix this
release carries), check-dst; riscv64 passed make check and, for the
first time, check-dst; aarch64 Linux passed make check and check-dst.
No macOS host ran these candidates.  The last native qualification
run on macOS (arm64), on bac1b927, an earlier candidate of this
release before the RCU domains, the report 25 work, and the xproc
messages, passed make check and check-dst; CI's macOS job (below)
covers the final tree.

On a one-socket x86-64 bare-metal host: perf-gate against v2026.11.23
passed twice on 7dbe1a52 and once on 9ada2358, with 0 regressions in
19 cells and no accepted regression.  `micro_chash_get` measured -9.1,
-9.0, and -8.0%, the read side's share of waking a parked writer
(see `xtc_rcu_synchronize` under Behaviour changes), and
`micro_slab_alloc_free` -6.8%, the cost of the thread-exit fix, both
inside their thresholds.  The io_uring release gate passed its plain
and hazard passes, with 0 hazards.

CI on the first release commit failed in five jobs that the runs above
did not cover: the musl build and its aarch64 test run, macOS's
-Werror build of one test, the examples job (a stale sqlxtc target,
then a test that read the log directory as a file, which only ext4
exposes), and the informational style job.  This release carries the
fixes, and skips one RCU fork test on musl, whose fork() deadlocks
against threads that are starting and exiting at the same moment with
no libxtc in the process.  On the fixed tree: a musl build's C tests,
a glibc make check, and CI's full list of sqlxtc tests on ext4 passed,
and CI's macOS job passed a -Werror build, make check, the shared
library, and the sqlxtc load test.

On the release commit itself: make check (autotools) and meson test,
abidiff and compat-check against v2026.11.23, the amalgamation, and
CI.
