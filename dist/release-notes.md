# libxtc 2026.12.12

libxtc 2026.12.12 is a development release from `main`, published as
a pre-release.  Its ABI level is 2.8.0: the SONAME stays libxtc.so.2
(the file is libxtc.so.2.8.0), the library exports 2026.12.04's
functions at their old version nodes plus 5 new ones in XTC_2.8, and
none was removed (abidiff against v2026.12.04: status 4, 0 removed, 5
added, 0 changed).  `xtc_version_string()` returns "2026.12.12";
`xtc_version_components()` and the XTC_VERSION_MAJOR, _MINOR, and
_PATCH macros give 2.8.0.

The LTS line is 2.1.x on `lts/2.1`; 2.1.14, released alongside, carries
the fixes below that apply to it.  A development release ships source
artefacts only (the source tarball, the single-file amalgamation, and
the man pages), no .deb or .rpm, so it never replaces an LTS install.
It is supported until the next development release.  See
docs/abi-stability.md, "Long-term support and release lines", and
SECURITY.md.

This release is the 2026-12 API program: one delivery contract, one
vocabulary for waits and outcomes, a map of the API, an umbrella
header, and an example program for every exported function.
docs/KNOWN_ISSUES.md has the full account of every item below.

## Security

- **`xtc_net_unix_recv_creds` fails closed.**  It returned `XTC_OK`
  with uid and gid 0 (root) whenever it could not read the sender's
  credentials: always on Windows, illumos, OpenBSD, NetBSD, and macOS,
  when the kernel refused the query, and on Linux for a descriptor with
  no UNIX peer.  A server that authorized by uid admitted every sender
  there.  It now returns `XTC_E_NOSYS` (no mechanism),
  `XTC_E_SYS(errno)` (the kernel refused), or `XTC_E_SYS(ENOTCONN)` (no
  UNIX peer), and sets uid and gid to `UINT32_MAX`.  The bytes are
  still received.  Fixed in 2.1.14 too.

## Behaviour changes

- **The library's own messages are never refused for a full mailbox.**
  A mailbox's `mailbox_cap` now refuses only the application's own
  traffic.  A DOWN or link EXIT, a ROOM notice, a start
  acknowledgement, an svr, fsm, or add_child reply, the shutdown drain
  request, a stop kick, and the registry reaper's enrolment pass the
  cap, each bounded by its protocol; `xtc_proc(3)` lists them under
  ADMISSION.  A stop against a mailbox at its cap is now prompt, and
  `xtc_sup_add_child` against a full supervisor returns `XTC_E_AGAIN`,
  not `XTC_E_INTERNAL`.
- **Per-pair message order is a contract, and the simulator keeps
  it.**  Messages from one sender to one receiver arrive in the order
  sent, and a proc's DOWN and link EXIT reach a watcher after every
  message that proc sent it (`xtc_proc(3)`, DELIVERY).  Real builds
  always did this; `xtc_sim_net_latency` now does too, so the same
  seeds draw the same numbers and only the per-pair order moves.
- **`#include <xtc.h>` declares the whole stable API.**  The base
  declarations moved to `xtc_base.h` and the fault-containment ones to
  `xtc_recovery.h`; a program that includes subsystem headers compiles
  unchanged.  `xtc_recovery_buf_t` is now an opaque struct (see
  Upgrading).
- **`xtc_unlink` removes both ends of the link.**  Through 2.7 only
  the caller's end went, so the peer's exit still reached the caller.
- **An lwlock's holder is the running fiber, not its thread.**  A
  fiber's first `xtc_lwlock_acquire` or `xtc_lwlock_try_acquire` can
  now return `XTC_E_NOMEM` (the lock is not taken).
- **A killed `xtc_xproc_link` caller ends its child**, as the header
  promised; a normal exit of the caller does not, as with `xtc_link`.
- **A callback's payload is aligned.**  `xtc_svr`, `xtc_fsm`, and
  `xtc_lrlock` handed a callback its payload at an odd offset of their
  own frame (1, 10, 21, or 26, or 4 mod 8), and a selective receive's
  predicate saw a small message at 8 mod 16, so a typed read of the
  payload was a misaligned load.  On a 64-bit target every payload a
  callback, receiver, or predicate is handed now starts aligned for any
  fundamental type.  `xtc_slab_create` raises an `align` below 8 to 8,
  and refuses one that is not a power of two or a shared-memory base
  off that alignment with `XTC_E_INVAL`.  Fixed in 2.1.14 too.
- **The kqueue backend is level-triggered**, as every other backend
  is: an fd that is still readable is reported by every `xtc_io_poll`
  until the caller drains it.  It registered its filters `EV_CLEAR`, so
  on FreeBSD and macOS a program that drives `xtc_io` itself and
  deferred an event never saw the fd again.  Fixed in 2.1.14 too.
- **A signal ends an `xtc_io_poll` wait.**  The epoll, poll, kqueue,
  event-port, and AIX backends restarted an interrupted wait with the
  whole timeout, so a thread signalled more often than its timeout
  never timed out; on macOS the wall-clock preemption tick does exactly
  that to an idle loop thread.  The call now returns `XTC_OK` with no
  events, and the loop polls again with what is left of its deadline.
  Fixed in 2.1.14 too.

## New API (XTC_2.8)

- `xtc_send_owned_dtor` and `xtc_svr_cast_dtor`: an owned message
  whose destructor runs if no receiver takes it (davros report 42).
- `xtc_exit_pid_timeout`, which replaces `xtc_exit_pid_deadline`
  (deprecated): the same relative wait under the name that says so.
- `xtc_err_is_timeout(rc)`, and two error codes at the end of
  `xtc_err_t`: `XTC_E_TIMEDOUT` and `XTC_E_CLOSED`.  New calls return
  them; no existing call changes its codes.
- `xtc_proc_loop()`, the loop the calling fiber runs on.
- `XTC_FOREVER` and `XTC_NOWAIT`, and one sentence form for every
  timeout in the headers and man pages.
- An `@context` tag (ANY, THREAD, LOOP, FIBER, PROC, or HANDLER) on
  every declaration, and a CONTEXT section on every man page.
- xtc(7) is a map of the API: its layers, which call to use for what,
  and the delivery and admission rules; docs/map.md is the same on the
  site, and docs/API.md indexes every exported function.
- Examples 21 to 36, so every exported function has a use in a
  program: channels, synchronization, futures, sessions, page I/O, a
  durable spool, memory budgets, lock managers, a TLS front end, a
  sandbox of child processes, service discovery, a relay on raw
  `xtc_io`, settings, observability, a key-value log with its own
  simulation test, and CPU and device work beside a loop.

## Fixes

- `xtc_blocking_run` from a coroutine ran fn on the loop thread.
- The network, TLS, and other library waits blocked a coroutine's
  loop, or spun off a fiber; `xtc_accel_wait_fence` refused a
  coroutine.
- A lock released before an aborted waiter ran was granted to it, and
  lost.
- `xtc_xproc_send` returned success for messages the child then
  dropped.
- A drain did not ask a child whose mailbox was full.
- A finished task's park woke the next task spawned on the loop.
- A process-local slab offset named another object once the cache
  grew.
- The allocation auditor charged a process for the library's own
  caches.
- A staged `xtc_tnt` I/O op in flight at the stop leaked its argument
  block.
- `xtc_pg_wake` was documented to end a member's `xtc_recv`; it ends
  `xtc_proc_wait_fd`.

## Upgrading

- A program that used `xtc_recovery_buf_t` as a `sigjmp_buf` (passed
  one to `sigsetjmp`, or declared one) no longer compiles; arm the
  frame with `xtc_proc_recovery_arm()`.
- A `switch` over `xtc_err_t` with no `default` warns under
  `-Wswitch` for the two new codes.
- `xtc_exit_pid_deadline` warns as deprecated; use
  `xtc_exit_pid_timeout`.

## Qualification

On the release candidate: `make check` on io_uring, epoll, and poll,
clang `-Werror`, AddressSanitizer with UBSan (0 reports),
ThreadSanitizer on 33 suites (0 races), `make check-dst` (106 tests),
the seed corpus (80), every planted bug caught, a 100,000-seed swarm
(0 failures), abidiff and the compatibility check against 2026.12.04,
meson (133 tests), the sqlxtc suite and its valgrind run (157 of 157
clean), musl, all four TLS backends, the rexis, kaka and lorb suites,
and the io_uring gate with its hazard pass and a raw block device, on
x86-64 Linux; `make check` on FreeBSD 15.1 x86-64; the MSVC build (0
warnings) and its test subset on Windows Server 2025 x64 (108 passed,
1 skipped); and the performance gate against 2026.12.04 on a 96-vCPU
bare-metal x86-64 host (0 regressions, before the alignment, kqueue,
and signal fixes and again after them).  The payload alignment fix also
ran under UBSan's alignment check on a riscv64 host that traps
unaligned access.  macOS, FreeBSD, and aarch64 run in CI.  Not run for
this release: Windows on ARM64 and illumos.
