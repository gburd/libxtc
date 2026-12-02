# libxtc 2026.12.02

libxtc 2026.12.02 is a development release from `main`, published as
a pre-release.  Its ABI level is 2.5.0: the SONAME stays libxtc.so.2
(the file is libxtc.so.2.5.0), the library exports 2026.11.29's
functions at their old version nodes plus 15 new ones in XTC_2.5, and
none was removed (abidiff against v2026.11.29: status 4, 0 removed, 15
added, and 3 changed, each an append to a size-first struct or a
private struct behind a pointer).  `xtc_version_string()` returns
"2026.12.02"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 2.5.0.

The LTS line is 2.1.x on `lts/2.1`.  2.1.9 ships alongside this
release, with the fixes below marked "also in 2.1.9", and stays
"Latest".  A development release ships source artefacts only (the
source tarball, the single-file amalgamation, and the man pages), no
.deb or .rpm, so it never replaces an LTS install.  It is supported
until the next development release.  See docs/abi-stability.md,
"Long-term support and release lines", and SECURITY.md.

This release answers every item of the reports a downstream server's
port filed (26 to 30): what each one asked for is in the sections
below, and docs/KNOWN_ISSUES.md has the full account of each.

## Behaviour changes

- An `xtc_xproc` child no longer outlives its dead parent.  When the
  control channel closes, the child's pump exits with
  `XTC_DOWN_KIND_NOCONNECTION`, and the root is linked to it: a root
  that does not trap exits dies, and one that calls
  `xtc_proc_trap_exit(1)` gets the exit as a message and may clean up.
  A thread the library starts in every child watches `getppid()` and
  `_exit`s with status 254 two seconds after the parent is gone,
  whatever the runtime is doing.  A child that shut down because its
  channel ended exits with status 240.
- `xtc_proc_wake` that lands before the target parks is stored, and the
  next park consumes it, so the call is now a race-free wake-up.
  `xtc_proc_wait_fd` returns at once with the new `XTC_WAIT_WAKE` bit;
  `xtc_recv` clears it and keeps waiting.  Many wakes before one park
  coalesce into one.  A caller that tested `*out_revents` for zero after
  an explicit wake now sees `XTC_WAIT_WAKE`.
- A host lookup in `xtc_net_listen`, `xtc_net_dial`,
  `xtc_net_dial_deadline`, `xtc_net_udp_sendto`, and `xtc_dns_resolve`
  no longer runs on the loop thread.  A numeric host is parsed in place;
  a name on a fiber is resolved on the blocking pool while the fiber
  parks; and `xtc_net_dial_deadline`'s deadline now covers the lookup.
- `XTC_FS_DIRECT` really opens the file with `O_DIRECT` on Linux with
  glibc, and `xtc_fs_dio_align` reports the kernel's alignment (8, 512,
  512 on ext4 and XFS, where it was a constant 4096), raised to at least
  `sizeof(void *)` for memory.  A program that relied on the page cache
  behind `XTC_FS_DIRECT` now gets direct I/O.  Also in 2.1.9.

## New API (XTC_2.5)

- File descriptors over `xtc_xproc`: `xtc_xproc_send_fd` and
  `xtc_xproc_parent_send_fd` send one descriptor with a message, through
  `SCM_RIGHTS` on POSIX and `DuplicateHandle` or `WSADuplicateSocketW`
  on Windows.  The caller keeps its descriptor; the receiver gets a
  close-on-exec duplicate in the new `xtc_msg_info_t.fd`, and owns it
  only when it takes the message through `xtc_recv_match_ex` with an
  `out_info` that covers the field.  Taken any other way, the library
  closes it.  A message with a descriptor is offered to a full mailbox
  once rather than waiting.
- `xtc_xproc_sup_t.forward`: a supervised child process body passes every
  message it receives, and its descriptor, on to the child, so a
  supervised child can be sent work.  The body also destroys its child
  when it exits.
- `xtc_pg_count` (a group's member count) and `xtc_pg_wake` (a stored
  wake for every member).
- `xtc_proc_recovery_untrack` is public, so a plain mutex can be
  released when a contained fault interrupts its holder: track the
  unlock after taking it, untrack it after the normal unlock.
- `xtc_loop_set_aio_offload` / `_get_aio_offload` and
  `xtc_loop_set_iowq_workers` / `_get_iowq_workers`: a per-loop choice of
  the blocking pool for file I/O, and a per-loop io-wq cap.  The offload
  helps a loop whose buffered reads miss the page cache, and hurts one
  whose reads hit it; it is not automatic.
- `xtc_aio_preadn(reqs, n)`: n positioned reads in one call, with one
  park, each request's result in its own `res`.  Every request is
  validated before any is submitted.  `XTC_AIO_PREADN_MAX` is 256.
- `xtc_dns_resolve_deadline`: a host lookup bounded by a deadline,
  returning `XTC_E_AGAIN` when it passes.
- TLS session resumption, opt-in: `xtc_tls_opts_t.session_tickets` and
  `.session_cache_size`, `xtc_tls_session_get`, `xtc_tls_session_set`,
  `xtc_tls_session_reused`, and `xtc_tls_ctx_set_ticket_keys`, which
  takes one key or two (the second decrypts only, for rotation).  The
  default stays off.  A backend that cannot honour a knob returns
  `XTC_E_NOSYS`; the table is in `xtc_tls(3)`.  Measured on loopback
  with OpenSSL 3.5, a resumed reconnect costs 47% less than a full one.

## ABI

Three stable-tier structs grow, each by appending at or past its 2.4
size: `xtc_msg_info_t` 48 to 56 bytes (`fd`), `xtc_tls_opts_t` 120 to
136 (`session_tickets`, `session_cache_size`), and `xtc_xproc_sup_t` 56
to 64 (`forward`).  A 2.4-sized struct gets 2.4's behaviour: no
descriptor, no resumption, no forwarding.  The new `xtc_aio_req_t` is 40
bytes.  See docs/abi-stability.md.

## Library fixes

- `xtc_dns_resolve` started Winsock on Windows, so a process whose first
  network call it was no longer gets `XTC_E_INVAL`.  Also in 2.1.9.
- `--with-tls=libressl` compiles again; it had not since 1.30.  CI
  gains a LibreSSL job.  Also in 2.1.9.
- `xtc_bdev` on a real block device now opens it with `O_DIRECT`, as
  the same glibc fix revives that path, and screens each buffer against
  the device's memory alignment: a buffer that misses it returns
  `XTC_E_INVAL` rather than the kernel's `EINVAL`.  A caller that
  passed a `malloc`'d buffer worked through the page cache before, and
  needs `xtc_fs_dio_alloc` now.  Also in 2.1.9.
- The amalgamation compiles on illumos, which needs the X/Open level set
  before the first system header.
- Tests: `test_thrd_wait`'s exactly-once case no longer counts on signals
  that the kernel may merge, `test_rcu`'s `retire_async` no longer
  compares joined thread ids, which failed once on Windows x64,
  `test_abi_sized` expects mbedTLS to refuse a client with no CA file,
  `test_xproc`'s `send_fd_socket` writes only after the parent has the
  socket (see the macOS limitation below), and the sqlxtc example's
  `test_ckpt_bound` runs long enough for the checkpoints it counts.

## Known limitations

A process that receives descriptors should keep fd headroom.  On
FreeBSD 15.1, sending a descriptor to a process at its `RLIMIT_NOFILE`
wedges the receiver in the kernel (docs/KNOWN_ISSUES.md).

On macOS, bytes written into a socket whose other end is in flight to
another process, by a writer that then closes, are lost: the receiver
reads end-of-file.  Write into a passed socket only after the receiver
has it, or keep the writing end open until it has read.  This is the
kernel's behaviour, measured with no libxtc involved; Linux and FreeBSD
deliver the bytes.

## Qualification

On the release candidate (the p171 integration tree, before this
release commit), on Linux x86-64: make check on the io_uring, epoll,
and poll backends; a clang -Werror build; AddressSanitizer with
UndefinedBehaviorSanitizer (0 reports) and ThreadSanitizer (0 races)
over make check; check-dst (100 OK), the pinned-seed corpus (56 of
56), every planted bug caught by the DST suite, and the 100,000-seed
swarm with 0 failures; meson test (132 OK); the sqlxtc test suite;
musl's C tests; CI's valgrind job (70 runs, 0 errors) and sqlxtc's
test-valgrind (153 of 154 clean, the same one test failing on
2026.11.29 under valgrind on that host, with 0 memcheck errors); the C
suite on the OpenSSL, GnuTLS, wolfSSL, and mbedTLS backends and
without TLS; and abidiff and compat-check against v2026.11.29.

On other platforms: Windows 11 ARM64 and x64 (MSVC, IOCP) passed the
build_msvc.bat gate and its munit subset (108 passed, 0 failed, 1
skipped) with 0 warnings; FreeBSD 15.1 (kqueue) passed a -Werror build
and make check, a shared build, and check-dst; illumos passed make
check and check-dst; aarch64 Linux passed make check and check-dst
(100 OK) with 0 warnings.  No riscv64 or macOS host ran this
candidate; CI's macOS job covers the final tree.

On a one-socket x86-64 bare-metal host: perf-gate against v2026.11.29
passed twice with 0 regressions in 19 cells and no accepted
regression.  Two cells are worth naming.  `micro_proc_send_recv`
measured -3.7% in both passes (711 to 738 ns), the cost of the stored
wake and the descriptor check on the send and receive path, inside its
threshold.  `hop_cross_2x64` measured -7.3% and -7.2%, with
overlapping ranges, and -6.4% in an 11-repetition A/B of that cell
alone, again overlapping, while the same path at 16 loops measured
-0.6%; it is the noisiest cell in the suite, and this release does not
claim it is noise.  The io_uring release gate passed its plain and
hazard passes with 0 hazards and the previous release's tags on every
workload, plus a new direct-I/O read row.

Known, not a libxtc defect: under AddressSanitizer with OpenSSL 3.3.3
and the kernel TLS module loaded, `test_tls_ktls` reports leaks inside
OpenSSL's record layer.  2026.11.29 reports the same, and OpenSSL 3.5.9
reports none.

On the release commit itself: make check (autotools) and meson test,
abidiff and compat-check against v2026.11.29, the amalgamation, and
CI.  On that commit CI failed in two tests: `test_xproc`'s
`send_fd_socket` on macOS (the limitation above, which the test had
hit) and the sqlxtc example's `test_ckpt_bound`, whose run was too
short on a fast runner for the checkpoint count it asserts.  The tag is
on the commit that carries both test fixes, and CI passed on it.
