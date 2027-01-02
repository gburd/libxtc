# libxtc 2027.01.02

libxtc 2027.01.02 is a development release from `main`, published as a
pre-release, and the eighth of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2027.01.02"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It fixes security defects and several bugs that lose work, hang, or
crash, found in a review of the whole library.  It also answers two
reports from PostgreSQL: a fiber that computes and yields no longer
starves its neighbors, and a wait on an idle loop costs less.  One
struct grew: `xtc_osproc_opts_t` gained two fields at its end and
carries its own size, so a binary built against 2026.12.31 runs on this
release.  No function was added or removed.  docs/KNOWN_ISSUES.md has an
entry for each item, with the measurements.

## Security

- **TLS: a resumed session skipped the checks of the context that
  accepted it.**  With `session_tickets` or `session_cache_size` set, a
  client could save a session at one server context and resume it at
  another that requires a client certificate, trusts other authorities,
  or has a newer revocation list, and was let in unchecked.  On wolfSSL
  this needed no shared key, only two contexts in one process.  A
  session now resumes only where the same checks would be made again,
  for clients and servers, and after a switch by server name.
- **TLS: GnuTLS and wolfSSL accepted versions below the minimum.**  TLS
  1.0 and 1.1 are refused now unless asked for.
- **TLS: backends other than OpenSSL ignored options.**  `crl_file`,
  `cipher_list`, and others had no effect and gave no error.  An option
  that a backend does not implement is now `XTC_E_NOSYS`.
- **TLS: a handshake started by a read or a write skipped a check** on
  wolfSSL (the host name) and mbedTLS (a bad client certificate).
- **A child process could answer a call made in its parent, or stop a
  server there.**  The library now tells its own messages from others by
  the envelope and not by their bytes.
- **A forked "isolated" child shared too much with its parent:** its
  sockets, other children's channels, and, on io_uring, the rings
  themselves, through which it could crash the parent.
- **After a timeout, `xtc_osproc_call` returned the previous request's
  reply.**  A handle whose call timed out now refuses further calls:
  replace the worker.
- **`xtc_tnt`: a send still in flight after a close went to the next
  connection.**  One client's reply could reach another.
- **A large local array on a fiber could write into another fiber's
  stack.**  The guard below each stack is now 64 KiB.  Build fiber code
  with `-fstack-clash-protection` to cover arrays larger than that.

## Fixed

- **Beside a fiber that computes, I/O and timers waited for 64 of its
  runs.**  With a fiber that yields every 10 ms, each wait of its
  neighbors took 0.64 s, and a write, a socket, or a timer beside it was
  served about twice a second.  After a run of 1 ms or more that ends in
  a yield the loop now polls at once, and they are served once per run,
  about 99 times a second.  A loop where no fiber yields after a long
  run behaves as before.  The LTS lines do not have this change.  See
  "What changes for a program" for the loads that get slower.
- **`xtc_monitor` and `xtc_link` could return `XTC_OK` and never report
  the death** of a target that was just exiting.
- **A fault raised under one of libxtc's own locks was contained, and
  the lock stayed held,** so the loop stopped for good.  Such a fault
  now ends the process, with a dump.
- **A supervised child whose restart failed was gone, and nothing said
  so.**
- **The lock manager missed deadlocks, aborted lockers that were in
  none, and could leave an exclusive lock with two holders.**
- **A thread that outlived a slab cache could be handed memory from
  it,** and destroying a cache could run a destructor twice.
- **A second `xtc_lrlock` writer on a loop could block the loop for
  good.**
- **On 32-bit Linux, file I/O past 2 GiB went to the wrong offset.**
- **On an Intel Mac every fiber switch blocked signals in every
  thread.**  macOS on x86-64 now switches fibers as arm64 does.  A build
  configured with `--with-coro=ucontext` and the single-file
  amalgamation still have the defect.
- **A crash on a loop thread could end the process with no dump.**  One
  call of `xtc_fault_guard_install` now covers every loop.
- **Linking libxtc added 64 KiB to every thread of the program.**  It
  adds about 2 KiB now.

## Faster

- **A wait on an idle loop no longer looks for work to steal when there
  is none:** 1,645 to 1,375 ns for a wait and its wake on an executor of
  64 loops.
- **`--enable-initial-exec`** (meson: `-Dinitial_exec=true`) builds a
  libxtc.so with cheaper thread-local access: a fiber switch through the
  shared library went from 102 to 69 ns.  It is off by default, because
  such a library cannot be counted on to open with `dlopen()`.

## What changes for a program

- A TLS option the backend does not implement is an error at
  `xtc_tls_ctx_create`.  Tickets and saved sessions from earlier
  releases get a full handshake once.  The GnuTLS backend needs GnuTLS
  3.6.3.
- A forked callback (`xtc_osproc_isolated_spawn`, `xtc_xproc_spawn`)
  holds only its control channel and standard descriptors.  Name others
  in `xtc_osproc_opts_t.keep_fds`.
- A call or a cast passed on by its bytes with `xtc_send` is an ordinary
  message at the receiver.
- A fault in a callback that runs under a library lock ends the process;
  `xtc_proc(3)` lists them.
- On a saturated loop whose requests compute for milliseconds and yield,
  messages between its procs can wait longer than before, and with
  several long runs per request so do sleeps: with 200 connections whose
  requests each compute 2 x 2 ms, a message with its reply took 0.1 ms
  and now takes 381.  In exchange the connections are served sooner.  A
  yield between two fibers that do nothing else costs 3 to 7 ns more (4
  to 7.5%), depending on the host. docs/KNOWN_ISSUES.md has the table
  and the alternative, a wait on a descriptor that is always ready.
- A program that hung in a deadlock through a lock's queue now gets
  `XTC_E_DEADLK`.

## Examples

The network servers among the examples check what a client sends.  One
order, one SQL statement, or one nested JSON value could end `16_l2book`
or `06_sqlxtc`.  sqlxtc now limits the depth and the size of a statement
(06_sqlxtc/PROTOCOL.md).  `35_kvlog` refuses a damaged log; one written
by an earlier release that holds a put with an out-of-range key does not
open.

## Notices

Two lock implementations and their headers now carry PostgreSQL's
copyright notice, which they lacked.  The packages' license fields say
ISC and PostgreSQL.

## Qualification

The gates ran on the tree of this release without its last four commits,
which change docs/KNOWN_ISSUES.md, an example in `xtc_tls(3)`, the
version string, and these notes.  On x86-64 Linux: `make check` on
io_uring, epoll, and poll; clang `-Werror`; AddressSanitizer with UBSan
(0 reports); ThreadSanitizer (0 races in 51 suites); `make check-dst`
(108 tests); the seed corpus (91); every planted bug caught (181); a
100,000-seed swarm (0 failures); meson (135 tests passed, 1 skipped);
the sqlxtc suite and its valgrind run (157 of 157 clean); musl; the C
tests on four TLS backends; the rexis, kaka, and lorb suites; and the
examples.  The abidiff run against 2.9.0 reports the break of the major
(1000 functions removed, 14 added), and the compatibility check against
2026.12.31 passes.

On FreeBSD 15.1 x86-64, `make check` in eight configurations.  The MSVC
build and its test subset on Windows Server 2025 x64 (109 passed, 1
skipped: `xtc_tnt` is POSIX only).  The performance gate against
2026.12.31 on a 96-vCPU bare-metal x86-64 host, run twice (0
regressions; a bare fiber switch is 7.5% slower, within the gate's limit
of 10%).  Each change was reviewed by a second agent, which ran its
tests against the unfixed library and wrote mutants of the fix; the
change to the loop's polling had five such reviews.

Not covered.  macOS runs in CI only, on arm64 and x86-64, without a TLS
backend.  SChannel was compiled and not run.  Not run for this release:
Windows on ARM64, illumos, and the io_uring use gate on the final tree.
