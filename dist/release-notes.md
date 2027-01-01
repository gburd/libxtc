# libxtc 2026.12.31

libxtc 2026.12.31 is a development release from `main`, published as a
pre-release, and the seventh of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.31"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It fixes a defect on macOS that blocked signals in every thread of the
embedding process, and it answers davros reports 68 and 69.  One struct
grew: `xtc_sup_opts_t` gained a field at its end.  It carries its own
size, so a binary built against 2026.12.26 runs on this release.  No
function was added, removed, or changed.

## Fixed

- **On macOS, a proc that exited blocked signals in every thread of the
  process.**  There `longjmp` puts the signal mask back with
  `sigprocmask`, which on macOS sets the mask of every thread and not
  only the caller's.  libxtc ends a proc with that jump, and its own
  threads block nearly every signal, so the first proc that ended
  through `xtc_exit_self` or a kill left the whole process deaf: a
  server that embeds libxtc could no longer be stopped with SIGTERM. The
  exit now uses `_setjmp` and `_longjmp`, which leave the mask alone.
- **On macOS, a contained fault did the same.**  Recovery has to restore
  the mask of the thread that faulted, and now restores only that one.
  The fault handler returns to a landing function that makes the jump,
  so two things differ on macOS.  A recovery frame armed with less than
  4 KiB of stack below it is refused, and the fault then ends the
  process with a dump.  And an application's own handler that calls the
  one libxtc installed gets control back, and must then return.
- **`xtc_app_destroy` waited 5 seconds for a supervisor that could not
  exit, and then leaked it** (davros report 69).  It happened when the
  app's loop had never run or had been stopped under the supervisor. The
  supervisor is now freed at once in those states.

- **A kill of the proc that runs `xtc_app_shutdown` left the app
  running.**  Such a proc, for example a request ended by its own
  listener when the drain message arrived, stopped the shutdown half
  way: the supervisor was never stopped and `xtc_app_run` did not
  return.  The shutdown now masks the proc that calls it, so the kill
  takes effect as the call ends.  Call it from a proc outside the
  supervision tree; the man page says what a caller inside it waits for.

## Added

- **A supervisor that gives up can let its children finish** (davros
  report 68).  When a root supervisor exceeded its restart intensity it
  killed its remaining children, and requests they were serving went
  unanswered.  With `xtc_sup_opts_t.give_up_drain_ns` set, it first
  sends each live child `XTC_APP_SHUTDOWN_MSG`, the message an ordinary
  drain sends, and waits up to that long for them to end; `xtc_app_run`
  then returns `XTC_E_RESOURCE`, so the caller can tell a give-up from a
  stop.  An `xtc_app_shutdown` or a drain signal that arrives meanwhile
  brings its own time limit.  The default, 0, is the behavior of earlier
  releases, return code included.

## Known limits

- **An Intel Mac still has the signal defect.**  There, and in any macOS
  build configured with `--with-coro=ucontext` and in the single-file
  amalgamation, fibers switch with `swapcontext`, which sets every
  thread's mask at each switch.  A signal handler in such a process
  stops running once a fiber has run.  `sigwait` on a thread of the
  application's own and a kqueue `EVFILT_SIGNAL` filter both still
  receive the signal.  docs/KNOWN_ISSUES.md has the details.

## Upgrading

Relink, or replace the shared library.  The macOS fixes are in the
library, so a program built against older headers gets them without a
rebuild.  Rebuild to set `give_up_drain_ns`.

## Qualification

The Linux gates ran on the tree of this release without its release
commit, which changes the version string and these notes: `make check`
on io_uring, epoll, and poll; clang `-Werror`; AddressSanitizer with
UBSan (0 reports); ThreadSanitizer (0 races); `make check-dst` (108
tests); the seed corpus (85); every planted bug caught (164); a
100,000-seed swarm (0 failures); meson (136 tests); the sqlxtc suite and
its valgrind run (157 of 157 clean); musl; all four TLS backends; the
rexis, kaka, and lorb suites; and the examples, on x86-64.  The abidiff
run against 2.9.0 reports the break of the major (1000 functions
removed, 14 added), and the compatibility check against 2026.12.26
passes.

The other hosts ran the tree one commit earlier; the commit after it
changed comments and a man page.  They are `make check` on macOS 26.7 on
Apple silicon; FreeBSD 15.1 x86-64 in eight configurations; the MSVC
build and its test subset on Windows Server 2025 x64 (109 passed, 1
skipped: `xtc_tnt` is POSIX only); and the performance gate against
2026.12.26 on a 96-vCPU bare-metal x86-64 host, run twice (0
regressions).  Each change was reviewed by a second agent, which ran its
tests against the unfixed library and wrote mutants of the fix.

Not covered.  No Intel Mac was available outside CI.  Not run for this
release: Windows on ARM64, illumos, and the io_uring use gate.  The
macOS defect and the 5-second wait of report 69 are also in 2.9.1 and
2.1.15, and no LTS release has the fixes yet.
