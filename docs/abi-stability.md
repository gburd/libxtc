---
title: ABI stability
parent: Reference
nav_order: 6
lede: >-
  What stays fixed across releases, what is mechanically enforced, and
  what is only a stated intention.
permalink: /reference/abi-stability/
---
This document is the **compatibility contract** for libxtc, and it is
deliberately written in two voices:

- **ENFORCED** -- a gate in `make check` / CI (or the named release
  script) fails if the rule is broken.  Every such rule names the gate.
- **POLICY (not mechanically enforced)** -- the maintainer's stated
  intention.  Nothing in the tree checks it.  Treat it as a promise
  backed by review, not by tooling.

An earlier version of this page described capability strings, a
prior-release compat suite, and a trace-shape diff suite as if they
existed.  They did not, and do not; what remains is what a packager can
verify in the tree.

## Version numbering (POLICY)

Versioning is `MAJOR.MINOR.PATCH`.  On `main` this number is the ABI
level, and a development release is named by its date instead (see
[Long-term support and release lines](#long-term-support-and-release-lines-policy)).
The intent:

- **PATCH** (`2.0.x`).  Bug fixes only.  Same ABI, same on-disk
  formats, same trace shape.  Drop-in replacement.
- **MINOR** (`2.x.0`).  New features, new APIs.  Additive only:
  nothing removed, nothing renamed, no field of a public struct moved or
  resized.  New `XTC_E_*` codes only at the end of the enum; existing
  codes never change value.  New lock modes never inserted in the middle
  of an enum.  New `xtc_down_kind_t` values are appended the same way
  (2.2 added `XTC_DOWN_KIND_KILLED` = 5), so a consumer's switch over a
  DOWN's `kind` needs a default.  A minor may APPEND a field to a
  size-first struct (below): that is binary compatible in both
  directions.
- **MAJOR** (`x.0.0`).  Breaking changes allowed: new SONAME, new base
  symbol version.  Cadence is intentionally slow.

The promise covers headers in the **stable** tier only (see
[Stability tiers](#stability-tiers-enforced)); an experimental header
may change in any minor.

## Caller-allocated structs: size first (ENFORCED)

Every public struct that a caller allocates and the library reads or
writes -- option, spec, callback, info and stats structs -- starts with
`size_t size`, which the caller sets to `sizeof` its own view of the
struct.  Each struct has an initializer that does it
(`XTC_PROC_OPTS_INIT`, `XTC_SUP_OPTS_INIT`, `XTC_TLS_OPTS_INIT`, ...),
or a designated initializer can: `{ .size = sizeof(xtc_proc_opts_t),
.name = "w" }`.

- **Input structs.**  The library copies the caller's first `size`
  bytes over its own defaults, so a field the caller's (older) header
  does not have takes its default -- never the bytes that follow the
  caller's object.  A larger (newer) struct whose unknown tail is all
  zero is accepted; a nonzero tail -- the caller set an option this
  library does not know -- is `XTC_E_VERSION`.  A `size` of 0, or one
  that does not cover the struct's required fields, is `XTC_E_INVAL`.
- **Output structs.**  The library writes at most `size` bytes, and
  zeroes any part of a newer caller's struct beyond what it knows.  A
  `size` of 0 is `XTC_E_INVAL`, and nothing is written.  The `stat(2)`
  idiom, `xtc_fs_stat_t st = { 0 }; xtc_fs_stat(path, &st);`, cannot be
  made safe here: a program built against one minor runs against the
  libxtc.so of a later one, whose struct may have grown, and a library
  that took size 0 to mean "the whole struct" would write its larger
  struct past the caller's object.  Start the struct from its
  initializer instead, which is as short:
  `xtc_fs_stat_t st = XTC_FS_STAT_INIT;`.
- **Structs the library hands out** (an `xtc_proc_info_t` passed to an
  `xtc_inspect_proc_fn`) carry the library's size; check
  `XTC_FIELD_OK(p, field)` (`xtc.h`) before reading a field newer than
  the oldest library you support.
- **Arrays** of size-first structs (`xtc_sup_start`'s children, the
  `xtc_aio_preadn` and `xtc_aio_submitn` requests, the datagram
  batches) stride by element 0's `size`, and every element must carry
  the same `size`.
- **`xtc_aio_t`** is read and written in place for its whole flight, so
  its `size` must cover the whole 2.0 layout; later fields are read only
  when `size` covers them.

This is what makes an append-only minor release safe for a consumer
built against an older or newer minor.  `test/abi/test_abi_sized.c`
(in `make check`) plays an N-1 consumer: each struct cut to an earlier
prefix, heap-allocated at exactly that size, so an AddressSanitizer
build turns any read or write past `size` into a failure; plus a newer
struct with a tail, and `size` 0.

Not size-first, deliberately: element types of arrays the library
strides at its own `sizeof` (`xtc_io_event_t`, `xtc_accel_dev_t`,
`xtc_msg_t`, `xtc_logarg_t`, `xtc_wait_item_t`, the batch item/result
and scheduler lane types) and plain
value types (`xtc_pid_t`, `xtc_pt_t`, `xtc_waker_t`, the trace and tail
record types).  Their layout is frozen by the layout gate; growing one
means a new type and a new function.  Through 2.x the lock layer's
option and stat structs were not size-first either (the layer was
frozen); since 3.0 `xtc_lockmgr_opts_t`, `xtc_lockmgr_stat_t` and
`xtc_lrlock_opts_t` are, like the rest.  The experimental batch and scheduler-policy structs keep their
own `uint32_t size, version` pair with an exact-size check; when one
grows, the library also accepts each earlier exact size (2.2:
`xtc_batch_stats_t` 88 -> 96, `preemptions` appended, and
`xtc_batch_async_stats_t` 48 -> 64, `busy_ns` and `idle_with_work_ns`
appended; a 2.1-sized struct still gets its prefix; 2.4:
`xtc_batch_async_opts_t` 88 -> 96, `charge_refused` appended, a struct
ending at `user` still accepted; sizes on x86-64).

## Struct layout gate (ENFORCED)

`test/abi/layout.txt` records, for every public struct in the installed
headers, its `sizeof`, alignment, and each field's offset and size.  It
is generated, not hand-written -- `test/abi/struct_fields.awk` lists the
structs and their members, a C probe prints the numbers -- and
`test/dist/test_abi_layout.sh` (in `make check`) fails if the headers no
longer match it.  A layout change is therefore a conscious act: rerun
the gate with `XTC_ABI_LAYOUT_UPDATE=1` and commit the new table with
the struct change.  For a stable-tier struct only an APPEND to a
size-first struct is acceptable in a minor; reviewers read the table
diff.  The committed table is the Linux x86-64 one; on any other target
the gate reports SKIP (`pthread_mutex_t` inside `xtc_lwlock_t` differs
by libc and OS).

Release-time, not in `make check` (it needs the previous build):
`scripts/abi-check.sh BASE_TAG [CAND_REF]` builds `libxtc.so` at both
refs and runs libabigail's `abidiff`, limited to the installed headers.
Its exit status is abidiff's: bit 4 means an ABI change (additive is
fine in a minor), bit 8 an INCOMPATIBLE change, which blocks a minor or
patch release and is expected in a major.  Measured at this change:
v1.59.0 to the 2.0 tree reports status 4 (struct size changes on
`xtc_app_create`, `xtc_proc_spawn`, `xtc_inspect_procs`, one added
function) with the 1.x SONAME, because the major bump is a separate
release commit.

v2.1.2 to 2.2.0 reports status 4: 0 functions removed, 101 added (the
`XTC_2.2` node: new calls and the new names of the renamed ones; every
old name keeps its `XTC_2.0` symbol), and 10 changed, all through struct
pointers in their parameters:

| function | struct (bytes, x86-64) | change |
|---|---|---|
| `xtc_proc_spawn` | `xtc_proc_opts_t` 56 -> 64 | appended `stack_size` |
| `xtc_inspect_procs` | `xtc_proc_info_t` 96 -> 208 | appended `stack_size`, `crit_depth`, `name`, `label` |
| `xtc_app_start` | `xtc_child_spec_t` 56 -> 104 | appended the proc knobs, `reg_name`, `stack_size` |
| `xtc_app_create` | `xtc_sup_opts_t` 40 -> 72 (via `xtc_app_opts_t.sup`) | appended `on_child_down`, `registry`, `wait_children` |
| `xtc_svr_start` | `xtc_svr_opts_t` 24 -> 56 | appended the proc knobs, `wait_init` |
| `xtc_fsm_start` | `xtc_fsm_opts_t` 24 -> 32 | appended `wait_init` |
| `xtc_batch_get_stats` | `xtc_batch_stats_t` 88 -> 96 | appended `preemptions` |
| `xtc_batch_get_async_stats` | `xtc_batch_async_stats_t` 48 -> 64 | appended `busy_ns`, `idle_with_work_ns` |
| `xtc_tnt_start` | `xtc_tnt_spec_t` 40 -> 56 | became size-first: a leading `size` moved every field |
| `xtc_lwlock_acquire` | `xtc_lwlock_t` 128 -> 128 | `state` lost its `_Atomic` qualifier; same layout |

The first eight are appends to size-first structs, which a minor may
make (the two batch structs are experimental and keep accepting their
2.1 size).
`xtc_tnt_spec_t` is in the experimental tier, and its change is the one
a 2.1 binary must rebuild for (KNOWN_ISSUES, "CHANGED (2.2):
`xtc_tnt_spec_t` is size-first").  `xtc_lwlock_t` keeps every offset
(the layout gate's table is unchanged); the qualifier went so the header
compiles in C++.  The `xtc_app_create` entry also lists the library's
private `struct xtc_loop`, which the script sees because its header
directory is all of `src/inc`; `xtc_loop_t` is opaque in the installed
headers.  Given only the installed headers, abidiff reports one more
entry of the same kind, `xtc_chan_broadcast_create`, through
`xtc_res_t`: its `_Atomic` counters became plain fields at the same
offsets, as in `xtc_lwlock_t`.  `scripts/compat-check.sh v2.1.2` runs
2.1.2's consumer against 2.2.0's `libxtc.a` and `libxtc.so`.

2.3 to 2.4 grows four stable-tier structs.  abidiff reports a growth
once, against one function that takes the struct, and filters the other
callers as redundant (its "64 filtered out"), so the function column
below names the one it reports and the others in parentheses:

| function | struct (bytes, x86-64) | change |
|---|---|---|
| `xtc_inspect_loops` | `xtc_loop_info_t` 40 -> 48 | appended `timers_held` |
| `xtc_fs_stat` (also taken by the new `xtc_fs_lstat`, `xtc_fs_fstat`, `xtc_aio_stat`) | `xtc_fs_stat_t` 32 -> 40 | appended `kind` |
| `xtc_app_create` (through `xtc_sup_opts_t.on_child_down`; also taken by `xtc_sup_start`, `xtc_sup_add_child`, `xtc_app_start`) | `xtc_child_spec_t` 104 -> 128 | appended `restart_delay_ns`, `restart_delay_max_ns`, `restart_reset_ns` |
| `xtc_exec_create` | `xtc_exec_opts_t` 16 -> 24 | appended `qos` (64 bits, at offset 16) |

Each is an append to a size-first struct, which a minor may make, and
each direction is safe.  `xtc_inspect_loops` hands its struct to a
callback, so the library owns the buffer and a 2.3 consumer reads a
prefix of it; read `timers_held` behind `XTC_FIELD_OK`.  An
`xtc_fs_stat_t` is the caller's buffer, and the library writes only the
`size` bytes the caller set, so a 2.3-sized struct never gets `kind`.
An `xtc_child_spec_t` is the caller's input, and the library reads only
the `size` bytes it carries (an array is strided by `children[0].size`),
so a 2.3-sized spec reads the three new fields as 0, which restarts at
once, as 2.3 did.  The `on_child_down` hook gets the library's own copy
of the spec, a 128-byte struct whose `size` says so, so a 2.3 hook reads
a prefix of it, as an `xtc_inspect_loops` callback does.  An
`xtc_exec_opts_t` is the caller's input too, and `qos` starts at offset
16, past the 2.3 struct's 16 bytes, for the same reason
`xtc_fs_stat_t.kind` is 64 bits: the 2.3 struct ends in 4 bytes of tail
padding, which a 2.3 caller passes with `.size` 16 and leaves unset, so
a field there would read whatever the caller's stack held.  A first cut
put `qos` there and compat-check failed it; the layout gate now refuses
any new field inside a struct's last released size
(test/abi/layout-released.txt).  (2.4's other ABI changes are in the experimental
tier: `xtc_batch_async_opts_t` above, reported against
`xtc_batch_create_async`, and the new experimental headers `xtc_par.h`
and `xtc_thread.h`.)
Measured at this change: v2026.11.23 to the 2.4
tree reports status 4, with 0 functions and 0 variables removed, 54
added, and those 5 changed.  The 54 are the `XTC_2.4` node's 53 plus
`__xtc_recovery_landed`, which the fault-recovery macro expands into
consumer code and which therefore sits under the `XTC_2.0` node's
existing `__xtc_recovery_*` pattern, editing no released node.

2.4 to 2.5 grows three stable-tier structs, each by appending at or
past its 2.4 size, which the layout gate checks against
test/abi/layout-released.txt:

| function abidiff names | struct (bytes, x86-64) | change |
|---|---|---|
| `xtc_recv_match_ex` (through `xtc_match_ex_fn`) | `xtc_msg_info_t` 48 -> 56 | appended `fd` at 48 |
| `xtc_tls_ctx_create` | `xtc_tls_opts_t` 120 -> 136 | appended `session_tickets` (120) and `session_cache_size` (128) |
| (not reported: not a function parameter) | `xtc_xproc_sup_t` 56 -> 64 | appended `forward` at 56 |

`xtc_msg_info_t` is the caller's buffer for `xtc_recv_match_ex`, and the
library writes only the `size` bytes it carries, so a 2.4-sized struct
never gets `fd`; that is also what keeps descriptor ownership safe, since
a receiver that cannot see the field is never handed a descriptor (the
library closes it).  `xtc_tls_opts_t` and `xtc_xproc_sup_t` are the
caller's input, read up to their `size`, so a 2.4-sized one reads the
new fields as 0, which is 2.4's behaviour (no resumption; no
forwarding).  abidiff's third changed function, `xtc_app_create`, is a
private struct reached through a pointer (`struct xtc_loop` gained
`aio_offload`); its size is unchanged and no consumer sees its layout.
The new `xtc_aio_req_t` (40 bytes) is a 2.5 struct with no prior size.
Measured at this change: v2026.11.29 to the 2.5 tree reports status 4,
with 0 functions and 0 variables removed, 15 added (the `XTC_2.5`
node), and 3 changed.

2.5 to 2.6 grows three stable-tier structs, each by appending at or
past its 2.5 size:

| function abidiff names | struct (bytes, x86-64) | change |
|---|---|---|
| `xtc_metric_family_create` | `xtc_metric_family_opts_t` 72 -> 80 | appended `scale` at 72 |
| `xtc_par_create` | `xtc_par_opts_t` 56 -> 72 | appended `contended_ns` (56) and `spin_contended_ns` (64) |
| `xtc_par_stats` | `xtc_par_stats_t` 112 -> 128 | appended `preempts` (112) and `windows` (120) |

The two opts structs are the caller's input, read up to their `size`,
so a 2.5-sized one reads the new fields as 0: a scale of 1.0 (the
integer rendering 2.5 had) and the contended window off (2.5's poll).
`xtc_par_stats_t` is the caller's buffer, filled only to its `size`, so
a 2.5-sized one never gets the two counters.  Measured at this change:
v2026.12.02 to the 2.6 tree reports status 4, with 0 functions and 0
variables removed, 1 added (the `XTC_2.6` node's
`xtc_metrics_set_scale`), and 3 changed.

2.6 to 2.7 changes no public type.  It adds two functions in the
`XTC_2.7` node (`xtc_sim_io_sector_crash_enable` and
`xtc_sim_io_sector_reverted`, the simulator's sector crash model), and
the internal `struct xtc_io` grows by one counter.  That struct is
opaque (callers hold only an `xtc_io_t *`), but abidiff reaches it from
`xtc_app_create` through `xtc_app_opts_t`'s `xtc_loop_t *` and reports
that function as changed.  Measured at this change: v2026.12.03 to the
2.7 tree reports status 4, with 0 functions and 0 variables removed, 2
added, and 1 changed.

2.7 to 2.8 adds five functions in the `XTC_2.8` node
(`xtc_send_owned_dtor` and `xtc_svr_cast_dtor`, the owned-message
destructors, `xtc_exit_pid_timeout`, `xtc_err_is_timeout`, and
`xtc_proc_loop`, the calling fiber's loop), two
enumerators at the end of `xtc_err_t` (`XTC_E_TIMEDOUT` -15 and
`XTC_E_CLOSED` -16; no value moves, but a consumer's `switch` over
`xtc_err_t` with no `default` now warns under `-Wswitch`), and two
installed headers, `xtc_base.h` and
`xtc_recovery.h` (the umbrella split, KNOWN_ISSUES `## CHANGED (2.8)`).
`xtc_recovery_buf_t` changes from a typedef of `sigjmp_buf` to an
opaque struct, which a program can only point to.  That is a source
change for a program that used the type as a `sigjmp_buf`, and none in
the shared library: the struct libxtc defines around the buffer has
its size and alignment, and libabigail reports no change from 2.7
(status 0, one change filtered out as harmless).

2.8 to 2.9 adds functions in the `XTC_2.9` node: `xtc_cpu_quota`, the
CPU quota as a CPU count; `xtc_blocking_stat`, the offload pool's
counters in a new size-first `xtc_blocking_stat_t`;
`xtc_runtime_set_metrics` and `xtc_runtime_get_metrics`, which add the
runtime's per-loop and pool families to the Prometheus page; and
`xtc_fs_set_direct`, `xtc_fs_fadvise`, `xtc_aio_fallocate`,
`xtc_aio_sync_range`, `xtc_aio_submitn`, `xtc_aio_sync_dir`,
`xtc_bdev_mem_align`, and `xtc_bdev_get_fd`, the durable file I/O
calls; `xtc_runtime_set_blocking_cpus` and
`xtc_runtime_get_blocking_cpus`, the offload pool's CPU set;
`xtc_thread_set_sched`, `xtc_runtime_set_blocking_sched`, and
`xtc_runtime_get_blocking_sched`, the Linux scheduling policy of a
thread and of the offload pool; `xtc_thread_spawn` and
`xtc_thread_join`, a placed and registered OS thread for the caller,
with the new size-first `xtc_thread_opts_t`; `xtc_net_send_zc`, a
send the kernel does not copy; `xtc_net_sendfile`, a file range to a
socket; `xtc_net_udp_sendn` and `xtc_net_udp_recvn`, datagram
batches, with `xtc_net_addr_set` and `xtc_net_addr_get` for their
binary peer address (two new structs, `xtc_net_dgram_t` and
`xtc_net_addr_t`); and fourteen new names for calls with a `_d`, `_mt`, or `_ex`
suffix, whose old names stayed as deprecated bridges through 2.x
(KNOWN_ISSUES `## DEPRECATED (2.9)`).  It appends eight fields to `xtc_loop_stats_t` past its 2.8 size
of 24 bytes (`busy_ns` through `cq_overflow`, 88 bytes);
`xtc_exec_loop_stats` fills only what a caller's `.size` covers, so a
2.8-built caller is unaffected.  `xtc_exec_opts_t` grows from 24 to 40
bytes with `cpus` and `place` at its end; a 24-byte opts reads both as
unset (no placement).  `xtc_par_opts_t` grows from 72 to 80 bytes with
`sched` at its end (a 72-byte opts reads it as `XTC_SCHED_NORMAL`).  `xtc_aio_req_t` grows from 40 to 48
bytes with `op` and `flags` at its end.  It is an array element, so the
batch calls step through the caller's array by `reqs[0].size`, as the
datagram batches do: a 40-byte array built against 2.5 to 2.8 still
works with `xtc_aio_preadn`, which reads neither field, and is refused
by `xtc_aio_submitn`.  The open flag `XTC_FS_DSYNC` (0x200) is a new bit
no older library gives a meaning (an older library ignores it and opens
a descriptor whose writes are not durable on return).

From 2.7 that zero `contended_ns` means the window's default, which is
on under Linux (KNOWN_ISSUES `## CHANGED (2.7)`), for a 2.5-, 2.6- or
2.7-sized opts alike; no layout changed, and -1 is the way to ask for
off, as 2.6 documented.

3.0 is a major, so a layout may change in place against 2.x.  The
append rule (`test/abi/layout-released.txt`, which names its major on
its first line) was skipped until the first 3.x development release,
v2026.12.15; from then on the table is that line's newest release, and
a field added since must start at or past the struct's released size.
`xtc_aio_req_t.len` is a `size_t` in 3.0 (it was a `uint32_t` through
2.x), so the struct is 56 bytes: `len` at offset 16 and every later
field 8 further on, with `op` and `flags` still at its end.  A 2.x
caller rebuilds against 3.0.  `xtc_xproc_sup_t` grows from 64 to 72
bytes with `notify_down` at its end, past its v2026.12.18 size, which a
64-byte struct reads as 0 (no DOWN for `recv_to`), and from 72 to 80
bytes with `notify_up`, past its v2026.12.21 size, which a 72-byte
struct reads as 0 (no incarnation start for `recv_to`), and from 80 to
88 bytes with `notify_end`, which an 80-byte struct reads as 0 (no end
notice for `recv_to`).  `xtc_sup_opts_t` grows from 72 to 80 bytes with
`give_up_drain_ns`, an `int64_t` at offset 72, past the tail padding
that follows `wait_children` in the v2026.12.26 struct; a 72-byte
struct reads it as 0 (no drain at a give-up, and `xtc_app_run` returns
`XTC_OK` for one, as before).  `xtc_osproc_opts_t`
grows from 48 to 56 bytes with `no_window`, an `int64_t` at offset 48
so it lies past the 48-byte struct's tail padding; a 48-byte struct
reads it as 0 (a console window as before).  `xtc_svr_callbacks_t`
grows from 56 to 72 bytes with `handle_cast_info` and
`handle_info_info` at its end; a 56-byte struct gets the plain
callbacks.  `xtc_par_opts_t` grows from 80 to 88 bytes with
`contended_pool`, an `int64_t` at offset 80 so it lies past the tail
padding after `sched`; an 80-byte struct reads it as 0 (the per-thread
contended window, as before).

## Symbol versions and the export set (ENFORCED)

`dist/libxtc.map` is an ELF version script whose base node, `XTC_3.0`,
covers every exported `xtc_*` symbol (`nm -D` shows `xtc_foo@@XTC_3.0`).
A 3.x minor release that adds functions names them in a new node,
`XTC_3.N`, that inherits from the one before, so a consumer linked
against 3.N records the node it needs and the dynamic loader refuses a
library that lacks it instead of failing at the first missing function.
3.0 started the nodes over with the new SONAME, libxtc.so.3: the 2.x
library (libxtc.so.2) carried `XTC_2.0` and one node per minor that
added functions, `XTC_2.2` to `XTC_2.9`, which a 2.x consumer still
needs and finds there.  `scripts/shipped-2.x.txt` records the names
v2.9.0 declared, so the convention gates can still tell a name 3.x
added from one 2.x shipped.

POLICY for later releases, written into the map's header:

- A minor release 2.N that adds functions lists them BY NAME in a new
  node `XTC_2.N { global: xtc_new_a; } XTC_2.(N-1);` placed after the
  node it inherits from (GNU ld needs the parent defined first; an
  explicit name still binds before the `xtc_*` glob).
- A symbol never moves out of the node it shipped in, and a released
  node is never edited.  From 3.0.0 on, a changed signature is a new
  name (or a major).  Before 3.0.0, a development release may change a
  signature under the same symbol and node ("Breaks between
  development releases before 3.0.0", under
  [Long-term support and release lines](#long-term-support-and-release-lines-policy)).
- A major release starts over with one `XTC_<MAJOR>.0` node and a new
  SONAME (`libxtc.so.MAJOR`).

Enforced by `test/m0/test_symbols.sh` in `make check` and CI:

- `[C5]` every symbol defined in `libxtc.a` is `xtc_*`, `__xtc_*`, or
  `_`-prefixed.  No stray global names.
- `[C6]` installed public headers do not `#define` standard or bare
  identifiers.
- `[C7]` installed public headers declare no `__`-prefixed internal
  function, except the small allowlist a public *macro* expands to.
- `[C8]` the shared library's dynamic symbol table is exactly `xtc_*`
  plus that same macro-backed allowlist -- so the whole `__os_*`
  substrate and every other internal stays private.
- `[C9]` every exported symbol carries an `XTC_<MAJOR>.N` version, none
  is unversioned, and the map's base node is `XTC_<MAJOR>.0` for the
  major in `dist/version.in`.

Per-platform link recipes (in `dist/configure.ac`):

- **ELF (Linux, the BSDs)**: `-Wl,-soname,libxtc.so.MAJOR`
  plus `-Wl,--version-script=dist/libxtc.map` (export restriction AND
  symbol versions).
- **illumos**: `-Wl,-h,libxtc.so.MAJOR` plus `-Wl,-M,libxtc.mapfile`.
  The illumos link-editor reads a version 2 mapfile, not a version
  script, and a mapfile names every global symbol (it has no glob), so
  `dist/libxtc_mapfile.awk` writes it at build time from
  `dist/libxtc.map` and the objects' symbols.  The export set and the
  version nodes are the Linux build's (935 symbols, the same node for
  each, compared at this change).
- **macOS**: `-install_name`, `-compatibility_version MAJOR.0`,
  `-current_version FULL`, and `-Wl,-exported_symbols_list,libxtc.exp`
  -- the same export SET, generated from the archive by
  `dist/Makefile.in`.  Mach-O has no symbol versions.
- **Windows**: the per-commit build is `xtc.lib` (static).  There is no
  hand-curated `xtc.def` and no ordinal stability commitment.

## Stability tiers (ENFORCED)

Every installed header declares exactly one tier, as a
`@stability stable` or `@stability experimental` line in its opening
comment:

- **stable** -- covered by the promise above: no incompatible change
  within a major, and an LTS release keeps it for the LTS window.
- **experimental** -- may change, or be removed, in any minor release.
  Use it, pin the minor, and read the release notes.

The umbrella `xtc.h` is stable and includes every stable header (2.8).
It includes the experimental ones only when the program defines
`XTC_EXPERIMENTAL` before it, so a program depends on the experimental
tier only by naming a header in it or by asking for all of them.
Including any header alone, without `xtc.h`, stays supported: each one
includes what it needs.  `test/dist/test_umbrella.sh` (in `make check`)
holds `xtc.h` to the tags.

`test/dist/test_stability_tiers.sh` (in `make check`) fails if a header
has no tier or more than one, and if the table below is out of date with
the headers; it regenerates the table with `XTC_TIERS_UPDATE=1`.

Why each experimental header is experimental: `xtc_tnt.h` (the
stackless isolate layer, young),
`xtc_accel.h` (attached-compute bridge, one backend, scope still
moving), `xtc_batch.h` and `xtc_sched.h` (continuous batching and the
scheduler policy hooks; both already carry a size/version pair because
the contract is still moving), `xtc_dio_sched.h` and `xtc_iosched.h`
(self-tuning write schedulers), `xtc_pkey.h` (one-platform
memory-protection keys), `xtc_tailcall.h` (compiler-dependent build
aid), `xtc_preempt_involuntary.h` (involuntary preemption: Linux x86-64
and aarch64 only, and its safe-point contract is new in 2.0), and
`xtc_mem.h` (memory placed on a NUMA node, new in 2.9 and measured on
one two-socket host so far).
`xtc_preempt.h` (the preemption timer and cooperative preemption) is
stable.  3.0 promoted four headers to stable, each with consumers and a
shape that had settled by then, after an audit of every declaration
against the naming and outcome rules: `xtc_sim.h` (the simulator's
application API, installed in 2.2), `xtc_inject.h` (named injection
points), `xtc_thread.h` (CPU topology, placement, and the plain-thread
wait, 2.4), and `xtc_par.h` (the fork-join compute pool, 2.4).  A new
fault knob in `xtc_sim.h` is an addition, as in any stable header.

<!-- tiers:begin (generated by test/dist/test_stability_tiers.sh) -->
| header | tier |
|---|---|
| `xtc.h` | stable |
| `xtc_accel.h` | experimental |
| `xtc_aio.h` | stable |
| `xtc_alloc_audit.h` | stable |
| `xtc_app.h` | stable |
| `xtc_async.h` | stable |
| `xtc_atomic.h` | stable |
| `xtc_base.h` | stable |
| `xtc_batch.h` | experimental |
| `xtc_bdev.h` | stable |
| `xtc_blocking.h` | stable |
| `xtc_cfg.h` | stable |
| `xtc_chan.h` | stable |
| `xtc_chash.h` | stable |
| `xtc_compiler.h` | stable |
| `xtc_credit.h` | stable |
| `xtc_cskip.h` | stable |
| `xtc_dio_sched.h` | experimental |
| `xtc_dispatch.h` | stable |
| `xtc_dump.h` | stable |
| `xtc_exec.h` | stable |
| `xtc_export.h` | stable |
| `xtc_fs.h` | stable |
| `xtc_fsm.h` | stable |
| `xtc_future.h` | stable |
| `xtc_inject.h` | stable |
| `xtc_inspect.h` | stable |
| `xtc_io.h` | stable |
| `xtc_iosched.h` | experimental |
| `xtc_launch.h` | stable |
| `xtc_lockmgr.h` | stable |
| `xtc_log.h` | stable |
| `xtc_loop.h` | stable |
| `xtc_lrlock.h` | stable |
| `xtc_lwlock.h` | stable |
| `xtc_mctx.h` | stable |
| `xtc_mem.h` | experimental |
| `xtc_net.h` | stable |
| `xtc_orc.h` | stable |
| `xtc_osproc.h` | stable |
| `xtc_par.h` | stable |
| `xtc_pdict.h` | stable |
| `xtc_pg.h` | stable |
| `xtc_pkey.h` | experimental |
| `xtc_pool.h` | stable |
| `xtc_preempt.h` | stable |
| `xtc_preempt_involuntary.h` | experimental |
| `xtc_prob.h` | stable |
| `xtc_proc.h` | stable |
| `xtc_rcu.h` | stable |
| `xtc_recovery.h` | stable |
| `xtc_reg.h` | stable |
| `xtc_res.h` | stable |
| `xtc_runtime.h` | stable |
| `xtc_saga.h` | stable |
| `xtc_sched.h` | experimental |
| `xtc_sim.h` | stable |
| `xtc_slab.h` | stable |
| `xtc_stats.h` | stable |
| `xtc_stream.h` | stable |
| `xtc_svr.h` | stable |
| `xtc_sync.h` | stable |
| `xtc_tail.h` | stable |
| `xtc_tailcall.h` | experimental |
| `xtc_thread.h` | stable |
| `xtc_tls.h` | stable |
| `xtc_tnt.h` | experimental |
| `xtc_trace.h` | stable |
| `xtc_xproc.h` | stable |
<!-- tiers:end -->

## Man-page and header agreement (ENFORCED)

The documentation side of the contract is gated:

- `test/m0/test_man_coverage.sh` -- every exported function (each
  `XTC_API` declaration in the installed header set, checked against
  `dist/libxtc.map` and the built `libxtc.a`) is named by a `man3` page:
  its own page, an alias page, or an entry in a page's NAME section.
- `test/m0/test_man_signatures.sh` -- a function's page mentions every
  parameter name from its declaration and documents the return
  contract.
- `test/m0/test_man_lint.sh` -- mdoc lints clean.
- `test/m0/test_docs_abi.sh` -- every tool, path, and gate script this
  page cites exists in the tree, and the page does not claim machinery
  that is absent.
- `test/docs/test_doc_snippets.sh` -- every code snippet in the docs
  compiles and runs against the freshly built library.

## C++ (ENFORCED: coexistence only)

libxtc is a C11 library and has no C++ API.  A C++ program can include
every installed header and link the library: each header declares its
functions inside `extern "C"`, and `test/dist/test_header_cxx.sh` (in
`make check`) compiles each installed header alone as C++11 and C++20
with g++ and clang++ and links and runs a C++ program that includes all
of them and references every function they declare; `dist/build_msvc.bat`
does the same with `cl /TP`.  That is the whole promise.  C-only
conveniences (`xtc_logf`, `xtc_atomic.h`, `xtc_compiler.h`) are not
visible in a C++ translation unit, there are no overloads or templates,
and an `XTC_*_INIT` initializer that uses designated initializers
needs C++20.  For this kind of runtime in C++, use Seastar.

## Deprecation (ENFORCED that it compiles; lifecycle is POLICY)

`XTC_DEPRECATED(msg)` (`src/inc/xtc_export.h`) marks a declaration:

<!-- fragment -->
```c
XTC_DEPRECATED("use xtc_foo_ex") XTC_API int xtc_foo(int);
```

It expands to `__attribute__((deprecated(msg)))` on gcc and clang,
`[[deprecated(msg)]]` in C++14 and later, and
`__declspec(deprecated(msg))` on MSVC; defining
`XTC_NO_DEPRECATION_WARNINGS` before including any header silences it.
`XTC_DEPRECATED_ENUM(msg)` marks one enumerator (gcc and clang) and
`XTC_DEPRECATED_MACRO(clang deprecated(NAME, msg))` marks a `#define`
alias (clang only).  `test/dist/test_deprecated.sh` (in `make check`)
proves a use compiles, warns with the message in C and C++, and can be
silenced.

A renamed function keeps its old symbol for the rest of its major, in
the version node it shipped in, as an out-of-line wrapper that calls
the new one: a binary built against an older release of the major
keeps linking against a newer one, while a rebuild warns.  The library,
its tests and its examples build with
`-Werror=deprecated-declarations`.  3.0 removed every name 2.x
deprecated; [Deprecations]({{ '/reference/deprecations/' | relative_url
}}) lists each one and its replacement.

The lifecycle:

| Stage | Behaviour | Signal |
|---|---|---|
| 1. Live | Documented, supported. | Nothing. |
| 2. Soft-deprecated | Documented, supported; the replacement exists. | Doc note in the man page and release notes. |
| 3. Deprecated | Supported, discouraged.  Marked in minor N. | `XTC_DEPRECATED` compiler warning. |
| 4. Default-off | Not planned: a stable symbol stays callable for the rest of its major. | -- |
| 5. Removed | No earlier than the next MAJOR after the minor that deprecated it. | Symbol absent; build error. |

An experimental-tier symbol may skip straight from live to removed in
any minor.  Nothing was deprecated in 2.0 or 2.1; 2.2 deprecates the
names in the rename map, 2.8 deprecates `xtc_exit_pid_deadline`
(its replacement is `xtc_exit_pid_timeout`), and 2.9 deprecates
fourteen names with a `_d`, `_mt`, or `_ex` suffix (the rcu domain,
cross-loop batch, DOWN decode, and tuning-check calls); 3.0 removed
them all.

## Conventions (ENFORCED for new names)

A name added from 2.8 on follows the API conventions; old names are
brought in line by a rename with a deprecated bridge (above).  The
parts a consumer relies on:

- Every declaration says where it may be called with an `@context`
  tag (ANY, THREAD, LOOP, FIBER, PROC or HANDLER), and every man page
  has a CONTEXT section listing them; `xtc(7)` defines the tags.
- A wait takes a relative `timeout_ns`: `XTC_FOREVER` waits,
  `XTC_NOWAIT` tries once, a positive value bounds the wait.  An
  absolute time is a `deadline_ns` on `xtc_clock_mono`, taken only by
  a function named `_deadline`.
- A new call returns `XTC_E_TIMEDOUT` when its wait runs out and
  `XTC_E_CLOSED` for a closed object; the older calls keep
  `XTC_E_AGAIN`, and `xtc_err_is_timeout` accepts both.  The wrong
  state or calling context is `XTC_E_STATE`.
- A callback type is a typedef ending in `_fn`, and options are a
  size-first `xtc_*_opts_t` with an `XTC_*_OPTS_INIT`.

`test/dist/test_context_tags.sh` and `test/dist/test_api_conventions.sh`
check the mechanical rules in `make check`.

## No capability query API

Applications sometimes want to ask the library what it can do rather
than hard-coding a version.  **libxtc has no such API today** -- there
is no `xtc_have_capability()` and no capability-string table, in any
form.  (An earlier version of this page showed example calls to one.
They never compiled.)

What you can query today, from the public API:

- `xtc_version_string()` / the `XTC_VERSION_*` macros -- the version.
- `xtc_runtime_info()` -- loop count, CPU counts, NUMA node count.
- The installed `xtc_version.h` (included by `xtc_base.h`, and so by
  every header): the version,
  the `XTC_TLS_BACKEND_*` and `XTC_IO_BACKEND_*` the build selected, and
  `XTC_HAVE_UCONTEXT`.  `XTC_TLS_ENABLED` (`xtc_tls.h`) follows from
  the TLS backend.

Because the I/O backend and coroutine substrate are chosen at
**configure** time, not runtime, "which backend am I on" is a
compile-time fact for a statically linked consumer.  A consumer that
swaps a shared libxtc underneath itself has no runtime way to ask, and
should pin the minor.

## On-disk and wire formats

libxtc defines no database format.  It does emit:

- The `xtc_tail` event-trace dump (`xtc_tail_dump`), a 24-byte header
  of magic + version + flags + count + base timestamp, read by
  `tools/xtc-tail.py`.
- The dial9 wire form of the same trace (`xtc_tail_dump_dial9`),
  magic `TRC\0` + version.
- `xtc_dump(fd)` -- a human-readable diagnostic dump, not a parsed
  format, with no compatibility commitment.

Both trace formats carry a version field, so a reader can reject or
adapt.  **POLICY:** a format change bumps that field rather than
silently reinterpreting bytes.  There is no `xtcdump` or `xtcadmin`
tool, no flight-recorder `*.flt` format, and no admin-socket protocol
in this tree; earlier claims about them were removed.

## Trace shape (POLICY)

Dashboards and runbooks bind to event names.  Intended: event names
stable across minors, new event kinds may be added in a minor,
renaming or removing one is a major change.  **No suite captures or
diffs trace shape**, so this rests on review.

## Long-term support and release lines (POLICY)

This section is the support contract for the long-term-support line.
It is POLICY: the dates are commitments, but nothing in the tree
enforces them; the compat job in CI (below) is the one mechanical
piece.  The ABI rules a 2.x release must keep, and the tiers that say
which headers they cover, are in the sections above.

**Release lines.**  libxtc ships from an LTS branch per line and from
`main`:

- `lts/2.9` and `lts/2.1` are the LTS lines, versioned with SemVer:
  2.9.0, 2.9.1, ..., and 2.1.1, ..., 2.1.N.  They get fixes only
  (below), cherry-picked from `main`.  The newest 2.9.N release is the
  one GitHub and Codeberg mark "Latest"; a 2.1.N released beside it is
  published as a normal release, not Latest.
- `main` carries the development releases, ahead of the LTS: new
  features, new API and new error codes land there first.  A
  development release is named by its date, vYYYY.MM.DD (with a .N
  suffix for a second release on one day), and published as a
  pre-release.  It ships source artefacts only, never distro packages,
  so it never replaces an LTS install.  Its XTC_VERSION_MAJOR, _MINOR
  and _PATCH stay numeric and give its ABI level (for example 2.3.0);
  XTC_VERSION_STRING is the release name.  v2.2.0 was the last SemVer
  release cut from `main` before v2.9.0, the first release of the 2.9
  LTS line (tagged on `main`, where `lts/2.9` starts).

A new LTS line is cut from `main`, carrying the development features
chosen to keep; it is announced when it is cut, never retroactively.
2.9 was cut on 2026-12-14 from the first ABI level after the 2026-12
host additions (placement, memory, network, storage, counters).  The
2.x lines keep the SONAME libxtc.so.2 and the 2.x symbol-version nodes
(XTC_2.0, XTC_2.2, ...).

**The 3 line.**  After 2.9.0 `main` moved to ABI level 3.0.0: the
SONAME libxtc.so.3, one base symbol node, XTC_3.0, and the breaking
changes [Upgrading to 3.0]({{ '/reference/upgrading-3.0/' | relative_url
}}) lists (the deprecated 2.x names removed, one code per outcome).
3.0 ships first as development releases from `main` (CalVer, a
pre-release, ABI level 3.0.0); 3.0.0 itself, as a SemVer tag, is the
first LTS release of the 3 line and starts `lts/3.0`.  A 2.x program
keeps running against libxtc.so.2 from an LTS line, and moves to 3.0
by rebuilding (scripts/migrate-3.0.sed does the renames).

**The 2.9 and 2.1 LTS lines.**  An LTS line is supported until the
later of 18 months after the next LTS line's first release and its
first release's date plus 3 years.  "Supported" means security fixes
and fixes for data loss, crashes, hangs and wrong results, released as
patch releases of that line.  2.1.x (2.1.1 released 2026-10-29) is
supported until 2029-10-29, the later of 2028-06-14 (18 months after
2.9.0) and 2029-10-29.  2.9.x (2.9.0 released 2026-12-14) is supported
until at least 2029-12-14; its end date is printed in SECURITY.md's
table once the next LTS line has a date.  2.0.x is superseded by 2.1.x: 2.0.0 was the last 2.0
release, there is no `lts/2.0` branch, and a 2.0.0 consumer moves to
2.1.x without a rebuild (the 2.x ABI promise above).

**Development releases (main only).**  A development release is
supported until the next development release: a fix ships in the next
one, and a fix that qualifies for an LTS line also ships as a patch
release of each line it applies to.  Its
two versions live in two files, and `dist/release_name.sh` is the one
rule every reader applies:

- `dist/version.in` holds the ABI level, MAJOR.MINOR.PATCH (2.3.0 for
  the first CalVer release, 2.4.0 for the second, 3.0.0 for the first
  of the 3 line).  It gives XTC_VERSION_MAJOR, _MINOR and _PATCH,
  `xtc_version_components()`, the SONAME (libxtc.so.MAJOR, so
  libxtc.so.3 from 3.0), the shared library's file name
  (libxtc.so.3.0.0), and the newest symbol node (XTC_3.0).  It moves by the rules under
  "Version numbering" above, as a minor did before.
- dist/release.in, committed only on a development release, holds
  its name, YYYY.MM.DD or YYYY.MM.DD.N.  It gives XTC_VERSION_STRING,
  `xtc_version_string()`, pkg-config's Version and the tag
  (v2026.11.24).  Without it (an LTS tree, or `main` between releases)
  the release name is the ABI level.

pkg-config compares a CalVer name as a version, so 2026.11.24 sorts
above every 2.x: `xtc >= 2.1` and `xtc >= 2.4` accept a development
release, and `xtc < 3` rejects it.  A consumer that needs an ABI level
tests XTC_VERSION_MAJOR/_MINOR at compile time or
`xtc_version_components()` at run time, not the pkg-config version.

The release workflow (`.github/workflows/release.yml`) reads the kind
from the tag: a vYYYY.MM.DD[.N] tag is a development release, published
as a pre-release and never "Latest"; a v2.1.N tag is an LTS release,
published as the normal release and marked "Latest".  Both ship the
same source tarball, amalgamation and man-page bundle, and no distro
packages.  The tag must equal v plus the tree's release name, so an LTS
tree cannot publish a CalVer tag, nor a development tree a SemVer one.
A development release's body is the dist/release-notes.md committed
with it, and the workflow refuses a CalVer tag without one; an LTS
release's body is its debian/changelog entry.

**Breaks between development releases before 3.0.0.**  Until 3.0.0,
the first LTS release of the 3 line, a development release may change
a function's signature or a struct's layout under the same symbol and
the same node, XTC_3.0.  Its release notes and
[Upgrading to 3.0]({{ '/reference/upgrading-3.0/' | relative_url }})
name each such change, and a program built against the earlier
development release must be rebuilt.  An old binary is not refused: the
library is still libxtc.so.3 with the same node, so it loads, calls the
changed function with the old arguments or hands it a struct of the old
layout, and misbehaves (it can crash, get a wrong result, or have the
library store through a garbage pointer).  A function that was renamed
or removed fails with a symbol lookup error instead, at its first call
(or at load, for a binary that binds every symbol at start).  The rule
under "Symbol versions" above, that a changed signature is a new name
or a major, binds from 3.0.0 on.

**What an LTS patch may change.**  Fixes only.  A patch release (a
2.9.x or a 2.1.x):

- adds, removes or renames no exported symbol and changes no function
  signature, enum value, macro value, or struct layout (the layout
  gate's table is unchanged, and the release abidiff, abi-check.sh,
  against the previous release of its line reports status 0);
- keeps every on-disk, wire, trace and probe format byte for byte
  (below);
- changes no documented default, no configuration name, and no error
  code a function returns for a given condition -- unless the old
  behaviour was the bug, and then the release notes say so;
- adds no dependency and raises no minimum compiler, kernel or TLS
  library version;
- may change behaviour that contradicts the documentation, close a
  security hole, fix a leak, a race or a hang, and change performance
  when the fix needs it (the release notes name any such cell from
  scripts/perf-gate.sh).

A fix that needs more than this ships in a development release from
`main`, and only the minimal safe part (if any) is backported.

**Backports.**  The 2.9 line lives on the branch `lts/2.9`, cut from
the 2.9.0 tag, and the 2.1 line on `lts/2.1`, cut from the 2.1.1 tag.
Every fix lands on `main` first, then is cherry-picked (`git
cherry-pick -x`, so the `main` commit is named) to each LTS branch it
applies to; a fix that does not apply cleanly is rewritten on the
branch and its message says why.  Tags `v2.9.N` are cut from `lts/2.9`
only, and `v2.1.N` from `lts/2.1` only.  The
release procedure for a patch release is in `docs/PUBLISHING.md`
("Patch releases on an LTS branch").

**Downgrades.**  A downgrade -- running an older release against data or
state a newer one has written (for example a sqlxtc store) -- is
supported only between LTS releases, and only to the immediately
previous LTS.  Within an LTS line every patch release reads the formats
every other one writes, so moving between any two 2.1.x, or any two
2.9.x, is supported in both directions, except where a release's notes name a case (2.1.5's notes
say what 2.1.4 does with a sqlxtc store 2.1.5 wrote).  Upgrades are
supported: a release reads what earlier releases of the same major
wrote, unless its notes say otherwise.
Before 2.0.0 there is no LTS release, so no downgrade is supported: a
format may change in any 1.x minor or 2.0 pre-release, and the release
that changes it says so in KNOWN_ISSUES.

**Format, trace and probe versions.**  Every format libxtc writes
carries a version: the `xtc_tail` dump header, its dial9 form, and the
USDT probe set (its provider and argument lists).  The rule:

- an LTS patch (2.9.x, 2.1.x) never changes a format's version or its bytes;
- a development release may ADD to a format only in a way an older
  reader of the same major skips (a new event kind, a trailing field),
  and bumps the minor part of the version where the format has one; it
  may add a new probe, never change an existing probe's arguments;
- removing or reinterpreting anything is a major change;
- a reader in any 2.x release accepts every version a 2.x release
  wrote.

**The compat job.**  CI's `compat` job (`scripts/compat-check.sh`)
takes the N-1 consumer from the PREVIOUS 2.x release tag, compiles it
against that release's installed headers, and runs it against the
current `libxtc.a` and `libxtc.so` -- a consumer compiled for 2.0.0 must
keep working against every later 2.x.  It skips, saying why, until a
2.x tag exists (a 1.x consumer is not expected to work against 2.0:
1.x -> 2.0 is the major break).  With the layout gate it is the
mechanical half of this contract; the rest is review.

The previous release is the previous one of the tree's own line.  A
development release takes the newest CalVer tag in its history, or
v2.2.0 (the last SemVer release from `main`) when there is none.  An
LTS tree takes the previous release of its minor (2.1.5 for 2.1.6).
`main` between development releases, and a new LTS line's first
release, take the newest CalVer tag in their history.

A break between development releases before 3.0.0 (above) fails the
previous release's consumer where it tests the old form.  For such a
base, `test/abi/compat-breaks/<tag>.sed` cuts exactly those checks from
the consumer, with a header naming the change and the commit that made
it, and compat-check prints each cut it makes; every other check still
runs.  The file applies only while its tag is the base, and goes once
a later release is.

**Security fixes** follow the process in SECURITY.md: private report,
fix on every supported line, coordinated release.

## See also

- [SECURITY.md](https://codeberg.org/gregburd/libxtc/src/branch/main/SECURITY.md)
  -- supported versions and how to report a vulnerability.

- [Known issues]({{ '/reference/known-issues/' | relative_url }}) --
  the 1.x struct-growth defect (FIXED in 2.0) and the CHANGED (2.0)
  list of every struct that changed.
- [`adr/`](adr/) -- architecture decision records.
- [Testing]({{ '/testing/' | relative_url }}) -- how the enforced gates
  are run.
