# libxtc 2026.12.04

libxtc 2026.12.04 is a development release from `main`, published as
a pre-release.  Its ABI level is 2.7.0: the SONAME stays libxtc.so.2
(the file is libxtc.so.2.7.0), the library exports 2026.12.03's
functions at their old version nodes plus 2 new ones in XTC_2.7, and
none was removed (abidiff against v2026.12.03: status 4, 0 removed, 2
added, and 1 changed, where the change is an internal struct that
abidiff reaches through an opaque pointer).  `xtc_version_string()`
returns "2026.12.04"; `xtc_version_components()` and the
XTC_VERSION_MAJOR, _MINOR, and _PATCH macros give 2.7.0.

The LTS line is 2.1.x on `lts/2.1`.  A development release ships source
artefacts only (the source tarball, the single-file amalgamation, and
the man pages), no .deb or .rpm, so it never replaces an LTS install.
It is supported until the next development release.  See
docs/abi-stability.md, "Long-term support and release lines", and
SECURITY.md.

docs/KNOWN_ISSUES.md has the full account of every item below.

## Data loss in the sqlxtc example (v2026.11.29 to v2026.12.03)

The sqlxtc example engine of v2026.11.29, v2026.12.02 and v2026.12.03
lost the later writes of a row that one transaction wrote more than
once (two UPDATEs of it, an INSERT and then an UPDATE, an UPDATE and
then a DELETE).  Queries saw the right value until the store closed;
an open that replayed the commit from the log brought back the
transaction's first write instead.  The loss became permanent once that
session flushed (a checkpoint, a large nursery, a clean close with a
large nursery).  v2026.11.23, 2.2.0 and every 2.1.x are not affected.

This release logs each row once and replays a commit last write
first, so it also reads the old commits correctly, and it repairs a
store whose affected commits were not yet flushed.  It rebuilds every
index once, and before that it checks the indexes a clean close kept
against the rows: an ERROR names each table and index that disagree,
and `sx_storage_index_mismatches()` returns the count.  A count of 0 is
not proof that nothing was lost.  For a store one of the affected
releases opened after such a transaction, restore from a backup taken
before that release first opened it, or re-run those transactions.

## Security

- **SChannel (Windows): a verifying client checks the server's chain
  itself.**  Since 1.51 every SChannel client that verified the server
  (the default) failed every handshake, because SChannel's own
  validation refuses a connection with no target name and the backend
  passed none.  This failed closed: no connection was made to an
  unverified server.  A verifying client now builds the chain against
  the Windows trust store and applies the SSL policy (a trusted root,
  certificates in date, the server-auth usage, and the host name), and
  `xtc_tls_set_hostname` sends the name as SNI.  Tested against public
  test servers: an expired, wrong-host, self-signed, or untrusted-root
  certificate is refused.

## Behaviour changes

- **The `xtc_par` contended poll window is on by default on Linux.**
  It is now per thread, held as a 50 ms lease that the thread's own run
  delay (`/proc/thread-self/schedstat`) renews.  It affects only a pool
  that sets `spin_ns` above the default 100 us.  Set `contended_ns =
  -1` to turn it off.  Off elsewhere, and off where the schedstat file
  is missing.
- **`xtc_app_drain_on_signal` works on Windows.**  Ctrl-C, Ctrl-Break,
  closing the console, a system shutdown, and the C runtime's `SIGTERM`
  start the same bounded drain POSIX gets.
- **io_uring hands large cached reads to io-wq when the ring is busy.**
  A buffered `xtc_aio_pread` of 64 KiB or more goes to the ring's
  workers when three other reads are in flight on it.  32 fibers on one
  loop reading 1 MiB of cached data went from 15.5 to 55.8 GiB/s.
  Streaming cold reads in 64 KiB pieces lose about 17%; see
  KNOWN_ISSUES.
- **An SChannel server loads `cert_file` and `key_file`, and a client
  honours `ca_file`**, as the other backends do.  The key goes into the
  machine key store under a random name and is deleted with the
  context; a process that dies first leaves it there.  Created by an
  administrator, the key's file grants SYSTEM and Administrators only;
  the file a non-administrator creates was not measured.

## New API (XTC_2.7)

- `xtc_sim_io_sector_crash_enable(on, survive_per_1000)` and
  `xtc_sim_io_sector_reverted(path, &dirty)`: a simulator crash model
  that keeps any subset of the 512-byte sectors written since a file's
  last fsync, as a real device can after a power cut, where the older
  models kept only a prefix.

## Fixes

- **The crash dump survives several threads faulting at once.**  A
  second faulting thread used to kill the process while the first was
  still writing the dump, so a data-parallel kernel that faulted on
  every `xtc_par` worker got a banner and nothing else.  The handler
  now waits for the first dump, and it touches no thread-local storage,
  so a fault with the heap lock held (a glibc double free) still
  dumps.  The fault guard's own handler still reads one thread-local;
  see KNOWN_ISSUES.
- **macOS x86-64**: the floating-point environment (MXCSR and the x87
  control word) is per fiber; `xtc_aio_preadn` no longer crashes a
  fiber, and `xtc_osproc_spawn` from a fiber no longer crashes the
  child.  The cause of the last two was Apple's stack probe, which
  touches about twice a frame's size below the stack pointer.  Library
  frames are now held under 4 KiB at build time (`make
  XTC_FRAME_GATE=` turns the check off).  CI now runs macOS on x86-64
  as well as arm64.
- **macOS**: a socket passed over an `xtc_xproc` channel could arrive
  empty, because the system's unix socket collector never scanned the
  channel's queue.  It is fixed for a child sending to its parent and
  a parent sending to a running child.  The 2.5 caller rule was wrong;
  the rule that holds is to pass a socket to a child only after its
  first message.
- **FreeBSD and illumos**: a process at its fd limit that was sent a
  descriptor lost that one message, not its whole channel.  On FreeBSD
  before the fix for FreeBSD-SA-26:57.unix the receive could also wedge
  the kernel; update FreeBSD.
- **illumos**: `--enable-shared` links (it exports the same 937
  functions as Linux), and `xtc_ncpus` costs about 1 us instead of 130.
- **wolfSSL**: a server with no certificate fails at the handshake, as
  the other backends do.
- **FreeBSD**: `xtc_topology` and `xtc_ncpus` stop at CPU 1023, the
  last CPU `xtc_thread_set_cpus` can pin, on a kernel built for more
  than 1024 CPUs.
- `xtc_rcu_synchronize` sleeps as soon as its spin ends, instead of
  yielding once more first (on a busy CPU that yield could last 94 ms).
- Two cross-loop messaging slowdowns from 2.5 are gone: on a 96-vCPU
  x86-64 host, `hop_cross_2x64` is 15 to 18% faster than 2026.12.03 and
  `hop_cross_16x64` 11 to 13% faster.  The fix (an adaptive mailbox
  lock, glibc only) costs about 26 ns a message in a single-threaded
  process and up to 3% throughput with more loops than CPUs.
- The sqlxtc example's log frames carry a stamp that tells a torn write
  from damage at rest in a frame of zeros (a zero BLOB, a zero-padded
  record), where one flipped bit used to drop every commit after it.
  A flip in the newest frame of the log still reads as a torn tail;
  see KNOWN_ISSUES.  A store an earlier release wrote opens, and moves
  to the new frame format at its first open.
- The sqlxtc example makes the next log segment ahead of its roll,
  which cuts the roll's worst commit latency from about 49 to 33 ms.

## Upstream

docs/KNOWN_ISSUES.md has a new "Upstream" section for defects that
live in an operating system or a dependency, with what libxtc does
about each: FreeBSD-SA-26:57.unix, macOS's unix socket collector and
x86-64 stack probe, stale AddressSanitizer poison on a fiber stack
after a recovered fault, LeakSanitizer reports when OpenSSL declines
kernel TLS (fixed in OpenSSL 3.2.5, 3.3.4, 3.4.2, and 3.5.0), and an
MSVC AddressSanitizer false report at thread start.

## Qualification

On the release candidate: `make check` on io_uring, epoll, and poll,
clang `-Werror`, AddressSanitizer with UBSan (0 reports),
ThreadSanitizer (0 races; two `test_xproc` cases fail under it, as on
2026.12.03), `make check-dst` (103 tests), the seed
corpus (59), every planted bug caught, a 100,000-seed swarm (0
failures), abidiff and the compatibility check against 2026.12.03,
meson (133 tests), the sqlxtc suite and its valgrind run (155 of 155
clean), musl, all four TLS backends, and the io_uring gate with its
hazard pass, on x86-64 Linux; `make check`, `check-dst`, and the
corpus on aarch64 Linux, FreeBSD 15.1, and illumos; the MSVC build and
its test subset on Windows Server 2025 x64 (108 passed, 1 skipped);
and the performance gate against 2026.12.03 on a 96-vCPU bare-metal
x86-64 host (0 regressions in two runs).  macOS runs in CI.  Not run
for this release: Windows on ARM64, and a raw block device under the
io_uring gate.
