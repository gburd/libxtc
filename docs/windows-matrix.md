---
title: Windows toolchain matrix
parent: Reference
nav_order: 12
lede: >-
  Windows toolchains and what is verified on each.
permalink: /reference/windows-matrix/
---
xtc supports multiple Windows toolchains.  This document records
which compile and test combinations are exercised on Windows hosts.

## Native Windows 11 ARM64 verification (2026-06, real ARM64 host)

The following was run on a REAL Windows 11 on ARM64 machine (native,
no x86 emulation; `PROCESSOR_ARCHITECTURE=ARM64`), not on the older
santorini x64-emulation layer.  Four compilers are present:

| Compiler | Version | Target | Native ARM64 |
|----------|---------|--------|:------------:|
| clang.exe | 20.1.7 | aarch64-pc-windows-msvc | yes |
| MSVC cl.exe (VS 17 / 2022) | 19.44.35227 (MSVC 14.44.35207) | ARM64 | yes |
| MSVC cl.exe (VS 18 / 2026) | 19.50.35726 (MSVC 14.50.35717) | ARM64 | yes |
| MinGW-W64 gcc.exe (Strawberry) | 13.2.0 | x86_64-w64-mingw32 | no (x64) |

Note: the Strawberry gcc is an x86_64 cross, not ARM64; it produces
x64 PE objects (still a valid Windows portability compile-check, run
under the ARM64 host's x64 emulation).

### Windows ARM64 fcontext assembly -- RUNTIME VERIFIED

The AArch64 ELF fcontext (`src/os/asm/fctx_aarch64_aapcs.S`) is guarded
`#if defined(__aarch64__) && !defined(_WIN32)` and therefore compiles
to an EMPTY object on Windows ARM64 (where `_WIN32` is defined).  Two
Windows-ARM64 siblings were added and verified on the real host:

  * `src/os/asm/fctx_aarch64_ms_pe.S` -- GNU-assembler (`.S`) syntax
    for Clang's integrated assembler, guarded
    `#if defined(__aarch64__) && defined(_WIN32)`.  Drops the ELF-only
    directives (`.type/.size/.section .note.GNU-stack`).
  * `src/os/asm/fctx_aarch64_ms_pe.asm` -- armasm64 (MASM) syntax for
    the MSVC toolchain, the sibling of `fctx_x86_64_ms_pe.asm`.

Both implement the identical 160-byte frame (d8-d15, x19-x28, x29,
x30) and the identical calling contract, and both DELIBERATELY leave
x18 untouched -- on Windows ARM64 x18 is the reserved platform (TEB)
register and must never be clobbered by application code.

A standalone round-trip harness (transfer-arg threading; callee-saved
x19-x28 + d8-d15 survive a switch; multi-resume) was run NATIVELY on
the ARM64 host:

| Build path | Assembler | C compiler | Harness result |
|------------|-----------|------------|:--------------:|
| `.S` + clang inline-asm harness | clang IAS | clang 20 | PASS |
| `.asm` + churn() harness (VS17) | armasm64 14.44 | cl 19.44 | PASS |
| `.asm` + churn() harness (VS18) | armasm64 14.50 | cl 19.50 | PASS |
| CROSS: `.asm` obj + clang harness | armasm64 14.44 | clang 20 | PASS |
| CROSS: `.S` obj + cl harness | clang IAS | cl 19.44 | PASS |

The two cross-link cases prove the `.S` and `.asm` objects are
ABI-interchangeable: clang's strict register-pinned harness passes
against the armasm64 object, and MSVC's harness passes against the
clang object.

The clang harness pins sentinel values directly into x19-x28 and
d8-d15 (single inline-asm block doing load + `bl __xtc_jump_fcontext`
+ readback, so only the fiber switch can preserve them).  The MSVC
harness -- MSVC has no inline asm for ARM64 -- verifies the same
property indirectly but soundly: the scheduler calls a deep recursive
`churn()` between resumes to spill garbage through the entire
callee-saved register file, and the fiber's long-lived locals must
survive.

CAVEAT: this verifies the fcontext ASSEMBLY in isolation.  The coro
substrate `coro_fctx.c` is itself guarded `#if !defined(_WIN32)`, so
the ACTIVE coroutine substrate on Windows remains `coro_winfiber.c`
(Win32 fibers).  The Windows-ARM64 fcontext asm is ready and correct
should the fctx path ever be enabled on Windows, but it is not on the
live Windows coroutine path today.

### IOCP / SChannel / trivial TU compile-check -- NATIVELY COMPILED

Each file was compiled `-c` against the in-tree headers (`src/inc`,
`__has_include`-optional `xtc_config.h`) on the real ARM64 host.  A
full library link was not attempted (no configure run); the goal was
a clean native compile against the Win32 / SSPI SDK headers.

| File | clang 20 | cl 19.44 (VS17) | cl 19.50 (VS18) | gcc 13.2 (x64) |
|------|:--------:|:---------------:|:---------------:|:--------------:|
| `src/io/io_iocp.c` | OK | OK | OK | OK |
| `src/io/tls_schannel.c` | OK | OK | OK | OK |
| `src/xtc_version.c` | OK | OK | OK | OK |
| `src/os/os_alloc.c` | OK | OK | OK | OK |

All compiled with zero warnings (clang/gcc `-Wall -Wextra`; MSVC
`/W4`).  No portability bugs were found in `io_iocp.c` or
`tls_schannel.c` on the native ARM64 compile -- nothing needed fixing.
The library sources no longer write C11 `_Atomic`: every atomic goes
through `xtc_atomic.h`, which under MSVC uses the Interlocked
intrinsics and ISO-volatile loads and stores on plain fields.  That
MSVC backend is compile-checked for x64 and ARM64 by
`test/dist/test_header_cxx.sh` through clang's MSVC targets; it has
not yet been built with cl and run on a Windows host since the library
moved onto it, so the build still passes `/std:c11
/experimental:c11atomics` (harmless without `_Atomic`) until that run.  clang and gcc accept `-std=c11`
directly.  This CONFIRMS the headers are MSVC-clean on ARM64 (Task C).

What is still NOT verified: `io_iocp.c` and `tls_schannel.c` have only
been COMPILED, never RUN.  The AFD poll path, cancel/re-arm lifetime,
wakeup ordering, and the SChannel handshake state machine all remain
untested at runtime -- see the test plan below.  (Since then, for 2.7,
the SChannel client handshake was run by hand against public servers on
Windows Server 2025; see docs/tls-matrix.md.)

## Earlier santorini matrix (x64 emulation layer)

The table below is from the older santorini build host (Windows 11
ARM64 running the x86_64 emulation layer, MSYS2 toolchains).

| Toolchain   | Version       | Build  | Tests built | Tests pass | Notes |
|-------------|---------------|:------:|:-----------:|:----------:|-------|
| MinGW64 gcc | 16.1.0        | OK     | 50          | 233/233    | Default Windows path; full coverage |
| Clang64     | 22.1.4        | OK     | 50          | 48/48      | LLVM clang with MinGW runtime; 3 POSIX-only tests don't compile |
| MSVC cl.exe | 14.50.35717   | OK     | smoke + 16 munit | 5/5 smoke; 16/16 munit | xtc.lib (45 objs incl. ml64 fcontext); standalone smoke + a POSIX-clean munit subset (16 tests across m0/m1/m10/m11/m14 at the time; build_msvc.bat step 5 now runs 101 munit tests plus test_tnt as a HARD GATE) (test_tls excluded: no TLS backend wired into the MSVC build) |

## Full MSVC test-surface sweep (2026-07, real cloud Windows Server 2022 x64)

Every test in `dist/Makefile.in`'s `TESTS_C` list (111 tests across
`test/m0..m18`, `test/concurrency`, `test/coverage`, `test/otp`,
`test/sim`, `test/tnt`) was built + run individually under MSVC cl.exe
2022 on a real cloud Windows Server 2022 x64 host (`dist/probe_all.bat`,
same CFLAGS/`/WX` as the gate).  The curated 16-test subset grew to a
**100-test HARD GATE** (`build_msvc.bat` step 5 -- 100 pass, 0 fail,
0 warnings under `/WX`).

**Tally: 100 pass / 10 POSIX-only / 1 real bug open (out of 111).**

### Real Windows bugs found and fixed on the host

| Bug | Symptom (test) | Fix |
|-----|----------------|-----|
| pthread compat shim discarded the thread return value | `m1/test_thread` T1/T2: `__os_thread_join` returned NULL instead of the worker's `void*` | `pthread_t` is now a heap thunk carrying a retval slot the trampoline writes and join reads; `pthread_self` uses a per-thread TLS thunk for stable identity (`src/inc/compat/pthread.h`) |
| `xtc_io_poll` ignored its timeout across AFD repoll slices | `m2/test_io_events` E1/E3/E5: readable/HUP/many-ready never fired (poll returned 0 events after one 8 ms slice even with a 1 s timeout and data ready) | wrapped the dequeue+process in a deadline-bounded loop that sweeps + re-arms between slices until an event fires or the caller's real deadline elapses (`src/io/io_iocp.c`) |
| `__os_thread_set_affinity` was `XTC_E_NOSYS` on Windows | `m1/test_cpu` affinity_enforced asserted `XTC_OK` | implemented via `SetThreadAffinityMask` (hard pin, the Linux-equivalent; cpu < 64) (`src/os/os_thread.c`) |
| test_slab's Windows mmap shim used `malloc` (uninitialized) | `m11/test_slab` shm_reclaim: `xtc_slab_create` returned `XTC_E_VERSION` on a reused heap block carrying stale slab metadata | `calloc` -- matches `mmap(MAP_ANONYMOUS)`'s zero-fill, which the shm-create path relies on to detect a fresh region (`test/m11/test_slab.c`) |
| test_blocking stored a 64-bit clock in `_Atomic long` | `m9/test_blocking` liveness/pool_grows: LLP64 truncated the timestamp to garbage (worked on LP64 by luck) | `_Atomic int64_t` (`test/m9/test_blocking.c`) |

### Portability gaps closed (compat shims / test guards, no POSIX change)

* `src/inc/compat/sched.h`: added `nanosleep` (Sleep, ms granularity);
  `pthread.h` now includes it so a `<pthread.h>`-only test links.
* `src/inc/compat/unistd.h`: added `usleep`, `mkstemp` (`_mktemp_s` +
  `_O_CREAT|_O_EXCL`), `getpid`, `pread`/`pwrite` (seek-then-read),
  `off_t` (UCRT), `unlink`->`_unlink`, `fdopen`->`_fdopen`, and
  `alarm` as a Win32 watchdog thread (the hang-guard the standalone
  concurrency tests use).
* Temp paths via the public `xtc_fs_tmpdir()` instead of hardcoded
  `/tmp` (test_bdev, test_aio, test_cfg, test_blocking,
  test_observability).
* `<winsock2.h>`/`<ws2tcpip.h>` on `_WIN32` (test_net_udp).
* Vectored AIO (`preadv`/`pwritev`/`struct iovec`) guarded `!_WIN32`
  (POSIX-only by `xtc_aio.h`'s own design); the scalar AIO cases run.
* Two timing-fragile asserts (test_blocking liveness ordering,
  pool_grows ms budget) guarded `!_WIN32` -- Windows's ~15.6 ms default
  timer coarsens the sleeps; the load-bearing correctness proofs run
  everywhere.
* `/WX` fixes: explicit `(int)` casts on `socket()`/`accept()`
  (C4244 SOCKET->int), `(uintptr_t)` a 32-bit sentinel (C4312),
  `(void *)` casts dropping `_Atomic` qualifiers (C4090).

### Legitimately POSIX-only -- cannot run on Windows (7)

| Test | Blocker |
|------|---------|
| `m2/test_net_frame` | `socketpair(AF_UNIX)` -- Winsock has no `socketpair` |
| `m3/test_task` | `getrusage(RUSAGE_SELF)` -- no clean Win32 equivalent for the stats checked |
| `m12/test_dump` | `fork()` |
| `m1/test_thread_sigmask` | `sigaction`/`SIGUSR1`/`pthread_sigmask` -- POSIX signals |
| `m16/test_pgmock_smoke` | raw sockets + `MSG_NOSIGNAL` + `errno`/`EINTR`; a Winsock port (WSAStartup/closesocket/WSAGetLastError) is future work |
| `m18/test_tls_basic` | references TLS symbols the MSVC build wires no backend for |
| `concurrency/test_proc_wake_crossthread` | intentionally exits 77 (SKIP) on Windows; its wake path is covered by `test/msvc` |

### Resolved 2026-11-28 (`xtc_osproc`, the `alarm` shim, and three `xtc_fs` gaps)

From davros's port (report 25).  `xtc_osproc`'s exec path is implemented
on Windows: `CreateProcess` with a
`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` holding nothing but the three
standard handles (so the child inherits no socket of the parent's, the
Windows counterpart of the POSIX pre-exec descriptor sweep), the argv
joined into a command line `CommandLineToArgvW` parses back, the
program resolved in the parent (PATH only, so `CreateProcess` never
splits an unquoted path at a space and the current directory is searched
only when PATH asks for it), `RegisterWaitForSingleObject` on
the process handle for a wait that parks instead of polling, and
`TerminateProcess` for a terminating signal.  `opts.fn` and
`opts.ctrl_socket` decline with `XTC_E_NOSYS`: a child that starts as a
copy of this address space has no Windows form, and the control socket
exists to talk to one.  `m10/test_osproc` now runs seven Windows cases
instead of asserting the decline.

`src/inc/compat/unistd.h`'s `alarm` shim is a real hang guard: one
waitable timer that `alarm(0)` cancels and `alarm(n)` re-arms, watched
by one thread.  It used to start a thread per call that `_exit(3)`d
after its own sleep, so `alarm(0)` cancelled nothing and a test that
armed a guard, finished the guarded part and disarmed it died anyway.
`test/msvc/test_alarm_shim.c` (in the gate) checks the cancel, the
re-arm and that an undisarmed guard still fires.

`xtc_fs` on Windows: `xtc_fs_rename` replaces a destination another
process holds open (`SetFileInformationByHandle(FileRenameInfoEx)` with
POSIX semantics, `MoveFileEx` before Windows 10 1607), every open takes
`FILE_SHARE_DELETE`, and a modification time has 100 ns resolution
(`FILETIME`) rather than the CRT's whole seconds.  `m1/test_fs` gains
`/rename_open` and `/mtime_res`, both of which failed on Windows
before.

### Resolved 2026-11-27 (santorini, MSVC 19.4x native ARM64 + emulated x64, and clang64)

* `m8/test_proc_wait_fd`: **now BUILDS AND RUNS, 4/4 pass + 1 SKIP**, and
  is in the gate (102 munit tests, up from 101).  Three test-side
  portability defects blocked it, all with a precedent already in the
  tree: `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` for the idle-CPU proof
  (`GetProcessTimes`, exactly as `m8/test_proc` does it), `pipe(2)` for
  the fd under test (`test/include/io_pipe_compat.h`, whose Windows half
  is a loopback socket pair, because anonymous Windows pipes do not
  compose with IOCP), and `pthread_create` for the writer thread
  (`__os_thread_create`).  Only `/no_probe_per_park` skips, and that one
  is Linux-only everywhere: it counts `fcntl` calls through an
  interposed definition.  The same change makes the test LINK under
  clang64, where it was one of the three listed failures; it passes
  there too.  The idle-CPU assertion is worth more on Windows than
  anywhere else, since the IOCP backend's 8 ms AFD repoll sweep is just
  the kind of thing a regression turns into a spin.

### Resolved 2026-09-09 (interactive cloud Windows Server 2022, MSVC 19.44)

* `tnt/test_tnt`: **was NOT a bug.**  The "all-zero counters =
  cross-shard-wake bug" reading was wrong: `src/orc/tnt.c` is wrapped in
  `#if !defined(_WIN32)` and its Windows half is `XTC_E_NOSYS` stubs, so
  there is no tnt runtime on Windows to have a bug in (probe on the host:
  `xtc_tnt_run rc=-3`).  It also did not COMPILE under MSVC after
  `53e6ea1` added a file-scope `<sys/socket.h>`.  The POSIX body is now
  `_WIN32`-guarded with a Windows `main()` that reports 77/SKIP, and
  `tnt:test_tnt` is IN the gate (`MUNIT_PLAIN`, the standalone-driver
  set) reporting SKIP.  See KNOWN_ISSUES.md.

* `m8/test_proc`: **now BUILDS AND RUNS, 18/18 pass + 1 SKIP**, and is
  in the gate.  It was never a munit GCC-ism problem; four test-side
  portability defects blocked it (file-scope `<sys/wait.h>`, three
  hand-rolled `__attribute__((packed))` structs where the portable
  `XTC_PACK_PUSH`/`XTC_PACKED` trio was needed,
  `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` where `GetProcessTimes` is
  the clean Win32 equivalent, and an `8L * 1024^3` LLP64 overflow).
  Only `/fault_escalate` skips (needs `fork()`).  `/selective_receive`
  -- the historically suspect case -- PASSES.
  Getting it to run found TWO real bugs: an 8th LIBRARY bug (the SEH
  handler recorded the raw `EXCEPTION_ACCESS_VIOLATION` = `-1073741819`
  as the contained-fault DOWN `reason`, violating the documented
  positive-signal-number contract; now mapped to `SIGSEGV`/`SIGFPE`/
  `SIGILL`) and a TEST-HARNESS bug (`close(fd) == -1` as a
  "was it closed?" probe `__fastfail`s under the MSVC CRT; fixed with
  `test/include/fd_probe_compat.h`).

* `m1/test_alloc` M7: **un-skipped on Windows.**  The documented reason
  was stale -- the allocator vtable has had a matched
  `aligned()`/`aligned_free()` pair since `d10c257`.  The real blocker
  was that the test released with `__os_free` instead of
  `__os_aligned_free`.  Now 8/8, 0 skipped.

`m8/test_proc` was removed from the POSIX-only table above (its count
went 10 -> 9): only ONE of its cases needs `fork()`, and munit can skip a
single case.


## IOCP backend: round-2 native overlapped (RUNTIME-VERIFIED 2026-06)

**Update 2026-06 (santorini, Windows 10.0.26200 ARM64, MinGW gcc 13.2.0
x86_64 under x64 emulation):** the IOCP backend has now been RUNTIME-
verified on a real Windows host.  Built libxtc.a with MinGW
(-DXTC_IO_BACKEND_IOCP=1, real winpthreads/winsock, no compat shim) and
ran the IOCP-exercising munit suites + a standalone file-AIO driver:

  - PASS: test_loop, test_task, test_timer, test_waker (4/4),
    test_io_wakeup (3/3), test_io_lifecycle (3/3), test_net (3/3 -- the
    AFD-poll socket path on real TCP sockets), and a standalone
    file-AIO round-trip driver (write+fsync+read 8192 bytes, peer fiber
    ran during the I/O).
  - Three real bugs found and fixed this round (see below).
  - CI ADVISORY STATUS (2026-08): `m2/test_io_events` passes 100/100 on
    a dedicated cloud Windows Server 2022 host, but the AFD
    async-completion path is timing-sensitive (the documented
    \Device\Afd driver defect + 8 ms re-poll workaround), so it can
    flap on the shared GitHub Windows CI runner.  It is therefore in
    build_msvc.bat's ADVISORY set: built + run + reported every CI
    build, but a failure does NOT fail the gate (the other 99 munit
    tests are must-pass).  Runtime-verified on the real host; advisory
    in shared CI.
  - BY CONTRACT (not a bug): test_io_events / test_io_register /
    test_io_integration register a POSIX pipe fd; a Windows anonymous
    pipe is not AFD-pollable, so xtc_io_reg_fd returns XTC_E_INTERNAL.
    On Windows only SOCKETS are pollable via AFD -- these tests encode
    a POSIX readiness assumption and need socket-based variants or a
    Windows skip.  The m4 test_aio failed only because it uses a
    /tmp/XXXXXX mkstemp template (a POSIX-ism); the standalone driver
    using GetTempFileNameA exercises the same path and passes.

### Bugs found and fixed by running on the host

  1. Wakeup did not coalesce at POST time: every xtc_io_wakeup did a
     PostQueuedCompletionStatus, so N wakeups queued N completions and
     GetQueuedCompletionStatusEx only drained `max` per poll, leaving
     residue that later polls re-reported (W3_coalesce failed).  Fixed
     with an atomic wakeup_pending flag so at most one completion is in
     flight (the epoll self-pipe / kqueue EVFILT_USER coalesce the same
     way); the poll clears it on drain.
  2. File AIO hung on a synchronous handle: a file opened with _open
     (or CreateFile without FILE_FLAG_OVERLAPPED) completes ReadFile/
     WriteFile synchronously and posts NO port completion, so the
     parked fiber waited forever.  Fixed by setting
     FILE_SKIP_COMPLETION_PORT_ON_SUCCESS on association and finishing
     the op inline when the call returns TRUE (only ERROR_IO_PENDING is
     tracked for a port completion).
  3. blocking.c used POSIX pipe(), which does not link on Windows;
     added a _pipe()-based wrapper (works under both MinGW and MSVC,
     no compat-shim dependency).

### Original round-2 design (now verified)

`src/io/io_iocp.c` was rewritten from the round-1 WSAEventSelect +
WaitForMultipleObjects readiness emulation (hard-capped at 64 handles)
to a native completion-port design:

  - A single `CreateIoCompletionPort` is the only wait primitive;
    `GetQueuedCompletionStatusEx` dequeues completions in batch.  The
    64-handle cap is GONE -- any number of sockets and file AIOs
    associate with the one port.
  - Socket readiness uses the AFD poll fast path the round-2 plan
    called for: `\Device\Afd` is opened with `NtCreateFile`,
    associated with the port, and one `IOCTL_AFD_POLL`
    (`NtDeviceIoControlFile`) is armed per registered socket and
    re-armed after each completion (level-triggered, matching the
    epoll/kqueue contract).  This is the wepoll/libuv approach.
  - The cross-thread wakeup is `PostQueuedCompletionStatus` with
    completion-key `XTC_IOCP_KEY_WAKEUP`.
  - File AIO (`pread`/`pwrite`) is an overlapped `ReadFile`/`WriteFile`
    whose file HANDLE is associated with the port, so its completion
    is dequeued like any socket event.  `fsync`/`fdatasync` return
    `XTC_E_NOSYS` and are offloaded (FlushFileBuffers is synchronous).
  - OVERLAPPED ownership rule: an OVERLAPPED belongs to the kernel
    from the moment a request is accepted until its completion is
    dequeued; it is never freed or reused while in flight.
    Deregistering an armed socket issues `NtCancelIoFileEx` and defers
    the free to the (canceled) completion's reap.  Registration nodes
    are separately heap-allocated with stable addresses so the
    kernel-held back-pointer never dangles across a table grow or
    swap-remove.

### What is verified on the Linux dev host (this round)

  - **Cross-compiles clean** with mingw-w64 gcc 14.3.0
    (`nix-shell -p pkgsCross.mingwW64.buildPackages.gcc`),
    `-std=c11 -Wall -Wextra`, against `<winsock2.h>` / `<windows.h>` /
    `<winternl.h>` / `<ntstatus.h>` / `<mswsock.h>`.
  - **Links** into a PE32+ binary against `-lntdll -lws2_32`
    (`NtCreateFile`, `NtDeviceIoControlFile`, `NtCancelIoFileEx`,
    `WSAIoctl(SIO_BASE_HANDLE)`, `CreateIoCompletionPort`,
    `GetQueuedCompletionStatusEx`, `PostQueuedCompletionStatus` all
    resolve).  `dist/configure.ac` now adds `-lntdll` to the Windows
    `LIBS`; `dist/build_msvc.bat` links `ntdll.lib`.
  - `io_common.c`, `io_net.c`, and `io_iocp.c` all cross-compile
    together with the IOCP backend selected.
  - The Linux build is **unaffected**: `io_iocp.c` is `#if
    defined(XTC_IO_BACKEND_IOCP)` only, so it compiles to an empty TU
    on Linux; the full C munit suite stays green there.

### What is NOT verified (must run on santorini / a Windows host)

The backend has NOT executed on Windows.  The following must be
validated before calling it production quality (mirrors the
reviewed-but-untested status of `src/io/io_aix.c`):

  1. **AFD poll correctness.**  That `IOCTL_AFD_POLL` with the
     `XTC_AFD_POLL_*` event mask reports FD_READ/FD_WRITE/FD_ACCEPT/
     FD_CLOSE-equivalent readiness for connected TCP, listening, and
     UDP sockets, and that `SIO_BASE_HANDLE` yields the right base
     socket through any layered service providers.
  2. **Re-arm/level-triggered semantics.**  That re-arming after each
     completion does not busy-loop on a persistently-ready socket and
     does not drop edges, i.e. that the m2 `io_events` contract
     (E1..E7) passes through this backend exactly as it does on epoll.
  3. **Cancel/lifetime under churn.**  `mod_fd` and `del_fd` on an
     armed poll: that the canceled completion is reaped exactly once,
     the dead node is freed exactly once, and no OVERLAPPED is freed
     while the kernel still owns it (run under Application Verifier /
     Dr. Memory if available).
  4. **Wakeup ordering.**  That `PostQueuedCompletionStatus` wakeups
     coalesce into one `XTC_IO_WAKEUP` event per poll (m2 W3) and do
     not race the AFD completions -- this is the suspected home of the
     `test_proc::selective_receive` flake (see KNOWN_ISSUES.md).
  5. **File AIO round-trip** through the port (the MSVC smoke test
     already exercised the round-1 hEvent variant; it must be re-run
     against the port-associated variant).
  6. The full m2 suite (`test_io_register`, `test_io_events`,
     `test_io_wakeup`, `test_io_integration`) over a tcp-socketpair
     (`test/include/io_pipe_compat.h`), since IOCP/AFD work on sockets,
     not anonymous CRT pipes.

Run on santorini via `dist/santorini-matrix.sh`; there is no
non-interactive Windows CI job yet, so this is a hand-run gate.

### Cross-compile commands used (Linux dev host)

    nix-shell -p pkgsCross.mingwW64.buildPackages.gcc
    x86_64-w64-mingw32-gcc -c -std=c11 -DXTC_IO_BACKEND_IOCP=1 \
        -I<config-dir-with-XTC_IO_BACKEND_IOCP> -Isrc/inc \
        -Wall -Wextra -o io_iocp.o src/io/io_iocp.c
    # link check (against a stub allocator + drain_wakeup):
    x86_64-w64-mingw32-gcc -o drv.exe drv.c io_iocp.o -lntdll -lws2_32

## MinGW64 (msys2 mingw64)

The reference Windows toolchain.  Configure auto-detects the IOCP
backend; no extra flags required.

    export PATH=/mingw64/bin:/usr/bin:$PATH
    cd /c/scratch/xtc
    cd dist && autoreconf -i && cd ..
    mkdir -p build_mingw && cd build_mingw
    ../dist/configure --with-tls=none
    make -j4

All 50 test binaries build.  The two TLS-handshake tests SKIP
because TLS is disabled in this configuration.  The remaining 48
report 233 munit assertions, 0 failures.

## Clang64 (msys2 clang64)

The clang frontend with the MinGW runtime.  Same configure path as
MinGW64 with `CC=clang`:

    export PATH=/c/msys64/clang64/bin:/usr/bin:$PATH
    pacman -S --needed mingw-w64-clang-x86_64-clang
    cd /c/scratch/xtc/build_clang64
    CC=clang ../dist/configure --with-tls=none
    make -j4

48 of 50 test binaries compile.  The two that fail to link are:

  * `test_net_udp` -- uses POSIX-only `nanosleep` semantics.
  * `test_slab_shm` -- uses `mmap(MAP_SHARED)` cross-process state
    that has no Windows equivalent in xtc yet.

(`test_proc_wait_fd` was a third until 2026-11-27; it now links and
passes here, 4/4 with the Linux-only `/no_probe_per_park` skip.)

The 48 that build pass 48/48 (the 2 TLS handshake cases SKIP, same
reason as MinGW64).  Tracking the two remaining Windows ports in
[PLAN.md](https://codeberg.org/gregburd/libxtc/src/branch/main/PLAN.md).

## MSVC cl.exe

`C:\\Program Files\\Microsoft Visual Studio\\18\\Community` provides
cl.exe 14.50 and ml64.exe; `...\\17\\Community` provides the VS2022
cl.  libxtc builds with either via `dist\\build_msvc.bat`, run inside
an x64 Native Tools environment (or after calling `vcvars64.bat`):

    set XTC_SRC=C:\\scratch\\xtc
    call "...\\VC\\Auxiliary\\Build\\vcvars64.bat"
    C:\\scratch\\xtc\\dist\\build_msvc.bat

This assembles `fctx_x86_64_ms_pe.asm` with ml64, compiles every
`src/` translation unit with cl (`/std:c11 /experimental:c11atomics`),
archives `xtc.lib`, and builds `test\\msvc\\smoke.c`.  The smoke test
passes on both VS2022 (17) and VS2026 (18): version, strerror, the
Win32 clocks, a slab alloc/free round-trip, an lwlock acquire/release,
SEH fault containment, and native IOCP file AIO (an overlapped
ReadFile/WriteFile round-trip through xtc_aio on an OVERLAPPED handle).

What made the MSVC build work:

  * The GAS context-switch asm was ported to MASM
    (`fctx_x86_64_ms_pe.asm`).
  * `__thread` was replaced by the portable `XTC_THREAD_LOCAL`
    (`__declspec(thread)` on MSVC).
  * `__attribute__((format))` and `__attribute__((packed))` were
    wrapped in portable macros (`XTC_PRINTF_FMT`, `XTC_PACK_*`).
  * MSVC lacks winpthreads, so `src/inc/compat/` provides Win32
    shims for the pthread / semaphore / sched / unistd / sys.time
    surface the code uses, plus a hand-authored `xtc_config.h`.
  * `os_time.c` gained a Win32 branch (QueryPerformanceCounter /
    GetSystemTimePreciseAsFileTime).

The munit harness is not used for the MSVC test because its
`MUNIT_ARRAY_PARAM(argc + 1)` expands to a VLA array parameter that
cl rejects; the standalone smoke test covers the Win32-specific
paths instead.  Wiring the full munit suite for MSVC (a
harness-only fix) is the remaining MSVC work.

## Unix domain sockets on Windows (COMPILED, NOT RUNTIME-VERIFIED)

Windows 10 (build 17063+) supports `AF_UNIX` with `SOCK_STREAM` via
`<afunix.h>`, so `src/io/io_net.c` no longer returns `XTC_E_NOSYS`
for the four UDS entry points on Windows.  `xtc_net_unix_listen` /
`xtc_net_unix_dial` mirror the POSIX path with `DeleteFileA` standing
in for the `unlink` of a stale socket path and `WSA_INIT_ONCE()` for
Winsock startup.

The credential path differs by design: Windows `AF_UNIX` has NO
ancillary credential channel (no `SO_PEERCRED`/`LOCAL_PEERCRED`
analogue), so `xtc_net_unix_send_creds` is a plain `send` and
`xtc_net_unix_recv_creds` returns the received bytes with
`XTC_E_NOSYS` and `uid`/`gid` set to `UINT32_MAX` (through 2.7 it
returned `XTC_OK` with both 0, which is root).  Callers that need peer identity on Windows must use a
different mechanism (e.g. a named-pipe `GetNamedPipeClientProcessId`
path, not yet wired).

Verified on the Linux dev host only: cross-compiles clean with
mingw-w64 against `<afunix.h>` (`-Wall -Wextra`).  Not yet run on a
Windows host -- the listen/dial round-trip and the no-creds contract
must be exercised on santorini, and a `test_net_unix` Windows case
added, before this is trusted.

## Reproducing on santorini

Push a tarball (gitignored junk excluded):

    cd $XTC_SRC_ROOT
    git ls-files | tar cz --files-from=- > /tmp/xtc-snap.tgz
    scp /tmp/xtc-snap.tgz santorini:xtc-snap.tgz

Land it under c:\scratch and extract:

    ssh santorini 'cmd /c "move %USERPROFILE%\xtc-snap.tgz c:\scratch\"'
    ssh santorini 'cmd /c "C:\msys64\usr\bin\bash.exe -lc \
        \"mkdir -p /c/scratch/xtc && cd /c/scratch/xtc && \
          tar xzf /c/scratch/xtc-snap.tgz\""'

Run the matrix script (see `dist/santorini-matrix.sh`).

## Windows vs POSIX: the model gaps and how libxtc bridges them (2026-07)

This section is the honest, consolidated statement of where the Windows
model differs from POSIX, what libxtc does about each, and what is a
deliberate decline vs a real port.  No cover-ups.

### fork() -- there is none; xtc_xproc uses re-exec

Windows has no `fork()`.  A child is created with `CreateProcess`, which
loads a FRESH image (spawn semantics), not a clone of the parent's
address space.  So a child cannot run an in-memory function pointer the
parent passed -- the pointer is meaningless in a fresh image.

libxtc's cross-process spawn/monitor (`xtc_xproc`) bridges this the way
libuv and the BEAM do:

  - The portable `xtc_xproc_register_entry(name, fn)` + `xtc_xproc_spawn_entry`
    address the child body by a REGISTERED NAME the identical binary
    resolves the same way in parent and child.  This is the form that
    works on Windows (and portably).  The pointer form `xtc_xproc_spawn`
    stays POSIX-only and returns `XTC_E_NOSYS` on Windows.
  - Windows spawn re-execs `GetModuleFileNameW(NULL)` with a sentinel
    argv; the embedder wires `xtc_xproc_win_child_maybe(argc, argv)` as
    the first statement of `main()` (a no-op on POSIX) to detect it.
  - Exit monitoring: `RegisterWaitForSingleObject` on the process HANDLE
    -> `GetExitCodeProcess`.  There are no signals; an unhandled-exception
    exit (an NTSTATUS like `0xC0000005` ACCESS_VIOLATION) is mapped to a
    POSIX signal number via the Cygwin de-facto table.  The DOWN's kind is
    `XTC_DOWN_KIND_EXIT` with that number as its `exit_code` (and as the
    legacy `reason`), not the SIGNAL kind a POSIX `WIFSIGNALED` gives.

Prior art consulted: Cygwin's WriteProcessMemory fork emulation
(rejected -- rebase/ASLR fragility), libuv's uv_spawn +
RegisterWaitForSingleObject, and the BEAM's CreateProcess +
WaitForMultipleObjects port driver.

### socketpair(AF_UNIX) -- Winsock has none; loopback-TCP with a nonce

Winsock has no `socketpair()`, and even Windows-10 AF_UNIX offers no
`socketpair` and no `SCM_RIGHTS`.  The xtc_xproc control channel uses the
hardened loopback-TCP pair (the ZeroMQ make_fdpair technique): listen on
`127.0.0.1:0`, the child connects, and both ends exchange a per-spawn
random nonce so a local process cannot hijack the ephemeral port between
`listen` and `accept`.  `TCP_NODELAY` is set.

### int fd in the public API -- a Unix-ism (documented, not yet abstracted)

`xtc_net_*` and `xtc_proc_wait_fd` expose a raw `int fd`.  On Windows a
socket is a `SOCKET` (an opaque `UINT_PTR`, not a small int) and a kernel
object is a `HANDLE`.  The IOCP backend bridges this internally, and
xtc_xproc casts its control SOCKET to int for the framing helpers, but
the PUBLIC `int fd` contract is a Unix assumption.  A future `xtc_fd_t`
abstraction would close this; for now it is a known, documented Unix-ism,
not a hidden one.

### Shared-library (DLL) symbol export -- a real gap

Every function an installed header declares carries `XTC_API`
(xtc_export.h): `__declspec(dllexport)` while the library builds with
`XTC_BUILDING_DLL`, `__declspec(dllimport)` in a consumer that defines
`XTC_DLL`, and nothing elsewhere.  `test/dist/test_header_api.sh` (in
`make check`) fails if a declaration lacks it, on the host's branch of
the headers and on the `_WIN32`, `__APPLE__` and `__FreeBSD__` ones.
The build itself is still static only: neither `dist/build_msvc.bat`
nor the santorini matrix links a `.dll`, so no Windows run has loaded
the library as one.  Today the honest statement is "Windows = static
lib; the export annotations a DLL needs are complete and gated."

### unlink() of a file with open handles

POSIX lets you `unlink()` a file another handle still has open and
readers keep reading (the WAL / rename-over pattern relies on this).
Windows requires `FILE_SHARE_DELETE` (+ `FILE_FLAG_POSIX_SEMANTICS` /
`FILE_DISPOSITION_POSIX_SEMANTICS` on recent Windows) to approximate it;
a plain open blocks deletion.  libxtc's file layer is Unix-first (the
DST/sqlxtc storage runs on POSIX); the one place it already handles a
Windows delete is a stale AF_UNIX path (`DeleteFileA` before rebind, see
io_net.c).  A general Windows file layer honoring POSIX unlink semantics
is future work, not a shipped guarantee.

## AFD socket-poll async-completion bug: root-caused and worked around (2026-07)

The loopback socket echo (`smoke_sock_server`/`smoke_sock_client` in
test/msvc/smoke.c) was the one remaining SKIP in the round-2 IOCP
verification above.  Root cause: this AFD driver/version reliably
answers a socket's CURRENT readiness synchronously (confirmed correct
every time -- accept/connect and the sync-arm path all work) but never
posts a completion for an async (`STATUS_PENDING`) poll when the socket
LATER becomes ready, and cancelling a stuck poll also does not post a
completion.  Isolated in 8 standalone reproducers with zero libxtc code
(no other explanation fit: base-handle resolution, the IOSB/OVERLAPPED
aliasing, and the reap loop were all independently verified correct).

Fix: `__xtc_iocp_repoll_sweep` in src/io/io_iocp.c bounds every pending
poll's readiness latency to XTC_IOCP_REPOLL_NS (8 ms) via a single
BATCHED zero-timeout throwaway probe per sweep (up to 64 overdue
sockets per syscall -- AFD_POLL_INFO.Handles[] genuinely supports
batching independent sockets, confirmed to N=256), canceling and
re-arming only the sockets the probe actually flags ready.  Measured
0.00% CPU at 1,000-10,000 idle pending sockets (a naive per-socket,
non-batched first draft measured 50-98% CPU at the same scale -- the
batching is not an optimization, it is required for this to be usable).
The loopback socket echo is now a HARD GATE in smoke.c, not a SKIP.

Full experiment log, the cloud recipe, and the batching proofs are in
.agent/AFD_ASYNC_COMPLETION_2026-07.md.  Latency/CPU tradeoff, the
pre-existing unrelated ASan thread-startup flake found while verifying
this, and the design rationale for not calling timeBeginPeriod from
inside the library are in docs/KNOWN_ISSUES.md.
