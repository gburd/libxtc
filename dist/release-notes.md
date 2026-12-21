# libxtc 2026.12.21

libxtc 2026.12.21 is a development release from `main`, published as a
pre-release, and the fourth of the 3 line.  Its ABI level is 3.0.0: the
SONAME is libxtc.so.3 (the file libxtc.so.3.0.0), and every export
carries the one symbol node XTC_3.0.  `xtc_version_string()` returns
"2026.12.21"; `xtc_version_components()` and the XTC_VERSION_MAJOR,
_MINOR, and _PATCH macros give 3.0.0.

It answers every davros report open on 2026-12-20, with fixes,
additions, or documentation.  No signature changed and no field moved,
so a binary built against 2026.12.18 runs on it.  Three option structs
grew at their ends (below): a program built against 2026.12.18 passes
the old size and keeps the old behaviour.  2.9.0 on `lts/2.9` stays the
newest LTS release, marked Latest.

## Fixed

- **An `xtc_xproc` send from a fiber failed on a full channel** (davros
  report 57).  `xtc_xproc_parent_send` returned `XTC_E_INTERNAL` once
  the parent stopped reading and about 220 kB was queued, and the
  parent's `xtc_xproc_send` did the same while the relay was reading.
  The sender's wait for room collided with the reader's registration of
  the same descriptor on the same loop.  Each side's senders now write
  through their own close-on-exec duplicate of the channel, and a send
  from a fiber waits for room as the header promised.  The fd-carrying
  sends return `XTC_E_AGAIN` on a full channel, as before; the pages now
  say so.
- **A child's reply could wait 20 ms in the parent** (report 44).  The
  relay alternated a 20 ms read of the channel with a 20 ms wait for the
  child's exit that did not watch it, so a reply due 20 to 40 ms after
  the request arrived at 40 ms.  The relay now waits on the channel only
  and checks for the exit after every read: every reply arrives within
  0.1 ms of being sent.  A wait for the exit that cannot register the
  pidfd (one past `FD_SETSIZE` on the select backend) now polls instead
  of failing.
- **A supervised child's `recv_to` never learned that it died** (report
  56).  The new `xtc_xproc_sup_t.notify_down` sends `recv_to` the DOWN
  of each incarnation's relay, after that incarnation's last message, so
  a receiver knows when it has seen everything a dead child sent.
- **The memory-pressure listener reported pressure when nothing
  stalled** (report 38).  On a host whose stall total since boot was
  past the threshold, an unprivileged listener reported one to three
  events in its first seconds; the kernel seeds such a trigger's window
  from the wrong total.  The listener now reads the total at create and
  at each kernel event and passes an event on only when the total grew
  by the threshold (150 ms) since the previous reading.  Stall already
  counted at one event is not counted again, so a second burst within
  about 2 s of a reported one is passed on only if its own stall reaches
  150 ms.
- **A virtual `xtc_par` pool kept its workers' state across simulator
  runs** (report 51).  A pool used under one activation and then the
  next replayed a seed differently depending on the seeds run before it;
  a pool's first dispatch or destroy under a new activation now starts
  its workers afresh, so the same seed replays the same run.
- **`xtc_batch_loop_for_device` answered loop 0 before a placed executor
  ran** (found while answering report 47; since 2.9).  A group made
  before the run could not be placed on its device's node, though
  xtc_batch(3) said it could.
- **Windows.**
  - A parent received a live child's `xtc_xproc_parent_send` only when
    the child exited, and the parent's loop ran nothing meanwhile
    (report 50).  The parent's channel is non-blocking, the Windows
    readers and senders read Winsock's error code instead of `errno`,
    and the relay polls without registering the socket.  The same
    `errno` test had made the public `xtc_net_recv_frame` and
    `xtc_net_send_frame` fail at the first would-block on any socket on
    Windows.
  - `xtc_xproc_destroy` freed the handle while a monitor's relay still
    read it.  The handle and the relay now share a counted owner.
  - `xtc_aio_preadn` and `xtc_aio_submitn` parked for good when every
    read finished at submit, as a cached read does on Windows (report
    45; the simulator with faults off showed it on Linux too).
  - The default `reuseaddr` let a second listener bind a port already in
    use (report 46).  On Windows it now sets `SO_EXCLUSIVEADDRUSE`, so a
    second bind fails as it does on POSIX; a port held by connections in
    TIME_WAIT still rebinds.
  - A child root that exited at once was reported with exit code 96.
  - clang-cl warned about five unused statics (report 48).
- **gcc 12 and later warned at `-O3` in libxtc's own build** (report
  52), so a build with `-O3 -Werror` failed.  CI now builds the library
  at `-O3 -Werror` with gcc and clang.

## Added

- `xtc_xproc_sup_t.notify_down` (above).
- `xtc_osproc_opts_t.no_window`: on Windows a console child starts with
  no console window (`CREATE_NO_WINDOW`); ignored elsewhere (report 49).
- `xtc_svr_callbacks_t.handle_cast_info` and `handle_info_info`: a cast
  or info callback that also receives the message's envelope, including
  its sender (report 39).  A server that sets one gets it instead of the
  plain callback of that kind.
- `xtc_batch_get_free_units`: the group's free units, readable from any
  thread (report 47).  The 36_compute example plans a request's growth
  with it.

The three option structs grow at their ends: `xtc_xproc_sup_t` 64 to 72
bytes, `xtc_osproc_opts_t` 48 to 56, and `xtc_svr_callbacks_t` 56 to 72.
A caller built against 2026.12.18 passes the old size and gets the old
behaviour.

## Documented

- `xtc_barrier`: each wait takes the barrier's mutex to arrive and again
  on release, so a round's cost grows with the number of parties; the
  pages point fork-join compute on OS threads at `xtc_par` (report 58).
- `xtc_par`'s contended lease is tuned and measured for pinned pools; an
  unpinned pool can keep less of its gain (report 43).
- `xtc_batch`: what the experimental tier promises, that the group does
  not count shared units, and where a group made at run time is placed
  (report 47).
- A proc's wait on a descriptor another proc on the same loop waits on
  is refused (one descriptor, one waiter); give the second waiter a
  `dup(2)`.

## Qualification

On the release tree: `make check` on io_uring, epoll, and poll, clang
`-Werror`, AddressSanitizer with UBSan (0 reports), ThreadSanitizer (0
races), `make check-dst` (108 tests), the seed corpus (83), every
planted bug caught (one more than in 2026.12.18), a 100,000-seed swarm
(0 failures), meson (136 tests), the sqlxtc suite and its valgrind run
(157 of 157 clean), musl, all four TLS backends, the rexis, kaka, and
lorb suites, and the examples, on x86-64 Linux; abidiff against 2.9.0,
which reports the break of the major (1000 functions removed, 11 added,
SONAME libxtc.so.2 to libxtc.so.3); the compatibility check against
2026.12.18; `make check` on FreeBSD 15.1 x86-64 (TLS, clang and gcc
`-Werror`, shared, diagnostic, the simulator, the examples, and poll);
the MSVC build (0 warnings) and its test subset on Windows on ARM64 (109
passed, 1 skipped); and the performance gate against 2026.12.18 on a
96-vCPU bare-metal x86-64 host, run twice (0 regressions).  Each fix was
also reviewed by a second agent, which ran its test against the unfixed
library.  macOS and aarch64 run in CI.  Not run for this release:
Windows x64, illumos, and the io_uring use gate.
