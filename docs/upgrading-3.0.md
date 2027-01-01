---
title: Upgrading to 3.0
parent: Reference
nav_order: 15
lede: >-
  What 3.0 changes, and how to prepare a 2.x program for it now.
permalink: /reference/upgrading-3.0/
---
libxtc 3.0 is the first release since 2.0 allowed to break a program
that builds against 2.x.  This page lists the names it removes, the
lock-layer structs and the folded calls whose signatures change, what it
changes in how calls report a timeout and a wrong calling context, and
what a 2.x program can do today so the move is a rebuild.  Every 2.x release keeps the codes
described here as they are.  The removed names are listed in
[Deprecations]({{ '/reference/deprecations/' | relative_url }}).

The tables below are generated from the installed headers by
`scripts/wait_census.py`, and `make check` fails when they fall behind
the headers (test/dist/test_wait_census.sh), when a timed call returns
`XTC_E_AGAIN` at its deadline or checks once for a negative timeout,
and when a call refuses a wrong calling context with anything but
`XTC_E_STATE`.  The census reads the comment directly above each
declaration, so a call whose codes are documented in a block further up
its header (`xtc_demonitor`, and `xtc_send_notify`, for example, both
`XTC_E_STATE` off a proc) is listed as naming no code.  The "Changed
from 2.x" column comes from the 2.9 census, and the "3.0 test" column
names the test that asserts the call's 3.0 code: it is written against
`XTC_VERSION_MAJOR`, so it checks the 2.x code in a 2.x build and the
3.0 code in a 3.0 build, and the gate fails when a call whose code
changed has none.

## Removed names

3.0 removed every name in the
[Deprecations]({{ '/reference/deprecations/' | relative_url }}) table
except its `changed` rows:
the 2.2 renames, `xtc_exit_pid_deadline` (2.8), the 2.9 `_d`, `_mt`,
and `_ex` renames, `xtc_aio_open`, the `xtc_rwlock_*` bridges, the
lock layer's aliases, and the twins of the folded calls (below).  Their symbols
are gone from libxtc.so.3 and their declarations from the headers, so a
program that still uses one fails to compile.  Most of them are
renames that keep their arguments and their result, and
`scripts/migrate-3.0.sed` rewrites those as whole words:

<!-- fragment -->
```sh
sed -E -i -f scripts/migrate-3.0.sed $(git ls-files '*.c' '*.h')
```

The rest change their arguments or what they return (a count or a
descriptor through an out-parameter, a destructor that returns
`void`), so a regular expression cannot move them safely.
`scripts/migrate-3.0.txt` lists each one with how to call its
replacement; a line marked `[also check]` is a rename the sed script
does make, but whose failure codes differ, so read the caller's error
handling.  A 3.0 build then finds anything left as an undeclared name
(or build against 2.9 with `-Werror=deprecated-declarations`, which
names the replacement).  Both files are generated from the table by
`scripts/gen_migrate.py`, and `make check` fails when they fall behind
it (test/dist/test_deprecated.sh).

- `xtc_rwlock_t` and `xtc_rwlock_*` are not reused in 3.0: a program
  that still calls them does not build, rather than getting a different
  kind of lock.  Use `xtc_thrd_rwlock_*`, the same thread lock (on a
  loop, the fiber lock `xtc_arwlock_*`).  Its struct tag is now
  `struct xtc_thrd_rwlock`; code that spelled `struct xtc_rwlock` uses
  the typedef.
- The `XTC_PARK_*` enumerators are gone; `XTC_PROC_PARK_*` have the
  same values.
- `xtc_aio_pread`, `xtc_aio_pwrite`, `xtc_aio_preadv`, and
  `xtc_aio_pwritev` keep their names and take the 2.9 out-parameter
  form: a `size_t` length and the bytes moved in a fifth argument,
  `xtc_aio_pread(fd, buf, len, off, &n)` returning `XTC_OK`, where the
  2.x call returned the count.  The 2.9 names of that form,
  `xtc_aio_read`, `_write`, `_readv`, and `_writev`, are gone, and
  `scripts/migrate-3.0.sed` renames them; a 2.x call of a p-name is a
  hand move (`scripts/migrate-3.0.txt`).
- `xtc_aio_req_t.len` is a `size_t` (it was a `uint32_t`), as the
  scalar calls take it, and the struct's layout changed with it (56
  bytes, was 48): rebuild.  A request longer than `XTC_AIO_MAX_LEN` is
  a short transfer, as with `xtc_aio_pread`; `xtc_aio_submitn` refuses
  one with `XTC_AIO_LINK` (`XTC_E_INVAL`), since it could never move
  all its bytes.
- `xtc_reg_register(r, name, pid)`, deprecated in 2.2, stays in 3.0 as
  the short form of `xtc_reg_put(r, name, pid, NULL, 0)`.  Its arguments
  are the 2.x ones, but a taken name is `XTC_E_EXIST`, as from
  `xtc_reg_put` (2.x: `XTC_E_INVAL`); `scripts/migrate-3.0.txt` lists it
  as a `[same name]` line.  `xtc_reg_register_dup` and
  `xtc_reg_register_mon` are gone: they are `xtc_reg_put` with
  `XTC_REG_DUP` or `XTC_REG_MONITOR`.
- `XTC_DEPRECATED` and `XTC_NO_DEPRECATION_WARNINGS` stay, for names a
  later 3.x release deprecates.

## Promoted headers

`xtc_sim.h`, `xtc_inject.h`, `xtc_thread.h` and `xtc_par.h` are stable
in 3.0: no incompatible change within the 3 line, and `<xtc.h>`
includes them, so a program that named one of them after `<xtc.h>`
can drop that line.  Before the promotion every declaration in them was
checked against the naming and outcome rules, and the names that
failed were changed then, since a stable name can only change in a
major.  They were experimental in 2.x, so none of them was deprecated
first: a 2.x program that uses one fails to build against 3.0, and
`scripts/migrate-3.0.sed` rewrites it.  The
[Deprecations]({{ '/reference/deprecations/' | relative_url }}) page
lists them under "Renamed in 3.0":

- `xtc_thread.h`: the scheduling policies `XTC_SCHED_NORMAL`, `_BATCH`
  and `_IDLE` are `XTC_THREAD_SCHED_*` (`XTC_SCHED_*` is `xtc_sched.h`'s
  family), `xtc_qos_class_t` is `xtc_qos_t`, and `xtc_topo_cpu_t` with
  `XTC_TOPO_CPU_INIT` is `xtc_topology_cpu_t` with
  `XTC_TOPOLOGY_CPU_INIT`.
- `xtc_par.h`: `xtc_par_stats` is `xtc_par_stat`, and it fills an
  `xtc_par_stat_t` from `XTC_PAR_STAT_INIT` (2.x: `xtc_par_stats_t`
  and `XTC_PAR_STATS_INIT`); `XTC_PAR_IDLE`, `_PARKED` and `_RUNNING`
  are `XTC_PAR_STATE_*`.
- `xtc_inject.h`: `xtc_inject_check` is `xtc_inject_has_attachment`,
  and `xtc_inject_n_attached` is `xtc_inject_attached_count`.
- `xtc_sim.h`: `xtc_sim_active` and `xtc_sim_clock_active` are
  `xtc_sim_is_active` and `xtc_sim_clock_is_active`;
  `xtc_sim_fault_point_fires` and `xtc_sim_fault_points_seen` are
  `xtc_sim_fault_point_fire_count` and
  `xtc_sim_fault_point_reached_count`; `xtc_sim_net_latency` and
  `xtc_sim_sched_pessimal` are `xtc_sim_net_latency_enable` and
  `xtc_sim_sched_pessimal_enable`; `xtc_sim_ext_t` is
  `xtc_sim_external_t`.

One stable 2.x header has a rename of the same kind, so that a struct
takes the name of the function that fills it: `xtc_slab.h`'s
`xtc_slab_stats_t` and `XTC_SLAB_STATS_INIT` are `xtc_slab_stat_t` and
`XTC_SLAB_STAT_INIT` (the layout is the same).  A stable name changes
only in a major, so this is the one chance; the sed script renames it.

A few calls keep their names and change a type or a code.  The sed
script cannot see those, so `scripts/migrate-3.0.txt` lists each as a
`[same name]` line; read the caller at each one:

- `xtc_inject_detach` on a name nothing attached to, and
  `xtc_inject_wakeup` on a name with no wait attachment, return
  `XTC_E_NOTFOUND` (2.x: `XTC_E_INVAL`, which stays the code for a
  `NULL` name).
- `xtc_sim_io_ns_crash` returns `XTC_E_RESOURCE` (2.x: `XTC_E_RANGE`)
  when a change was past the crash model's bounds.
- `xtc_sim_exec_run` takes an `int64_t max_steps` (2.x: a `long`, 32
  bits on Windows), `xtc_sim_clock_skew` an `int64_t jitter_ns` (2.x:
  `int`), and `xtc_sim_io_durable_end` returns an `int64_t` offset
  (2.x: `uint64_t`).  An int or long argument converts, so the first
  two need no edit; compare the third against a signed offset.
- `xtc_sim_external_complete` takes an `xtc_sim_external_fn`, the
  same type as its 2.x `void (*)(void *)`, so a call needs no edit.

One name was checked and kept against a rule.  Rule N3 puts a
callback's cookie last, and `xtc_par_fn` is `void (*)(void *arg, int
worker, int start, int end)`, cookie first.  Moving it would make every
pool user rewrite every chunk function, and the compiler's only defence
is a pointer-type diagnostic at the call: a program that casts its
callback to `xtc_par_fn`, or a compiler that only warns, would run with
its arguments in the wrong places.  `xtc_par_fn` keeps its order in
3.x.

## Lock layer

Through 2.x the lock layer (`xtc_lwlock`, `xtc_lrlock`, `xtc_lockmgr`)
was frozen: its option and stat structs kept the 1.0 layout, and a
better name could only be added beside the old one.  3.0 unfreezes it.

- `xtc_lockmgr_opts_t`, `xtc_lockmgr_stat_t`, and `xtc_lrlock_opts_t`
  start with `size_t size`, like every other caller-allocated struct
  ([ABI stability]({{ '/reference/abi-stability/' | relative_url }}),
  "Caller-allocated structs").  Start each from its initializer:
  `XTC_LOCKMGR_OPTS_INIT`, `XTC_LOCKMGR_STAT_INIT` (new), and
  `XTC_LRLOCK_OPTS_INIT` (new).  A struct zeroed by hand (`= { 0 }`,
  `memset`) has a `size` of 0 and is refused with `XTC_E_INVAL`.  The
  layouts changed: rebuild.
- One name per verb: `XTC_LW_EXCLUSIVE`, `XTC_LW_SHARED`,
  `xtc_lwlock_acquire_cond`, and `XTC_LOCKMGR_OPTS_DEFAULT` are gone.
  Use `XTC_LWLOCK_EXCLUSIVE`, `XTC_LWLOCK_SHARED`,
  `xtc_lwlock_try_acquire`, and `XTC_LOCKMGR_OPTS_INIT`;
  `scripts/migrate-3.0.sed` rewrites all four.
- `xtc_lrlock_create` and `xtc_alrlock_create` take the data size and
  then the options (below); `xtc_lrlock_opts_t` holds the optional
  fields only.

<!-- fragment -->
```c
xtc_lockmgr_stat_t st = XTC_LOCKMGR_STAT_INIT;
xtc_lrlock_opts_t o = XTC_LRLOCK_OPTS_INIT;

o.apply_fn = apply;
o.sync_fn = sync;
rc = xtc_lrlock_create(sizeof(struct config), &o, &lr);
rc = xtc_lockmgr_stat(mgr, &st);
```

## Folded names

Six 2.x calls had an `_ex` or `_create_opts` twin because the base name
held a signature that could not take the extra argument, and the
conventions allow no such suffix.  In 3.0 five base names take it, and
their twins are gone; the base names keep their spelling, so
`scripts/migrate-3.0.sed` cannot find the calls to change:
`scripts/migrate-3.0.txt` lists each one (marked `changed`), and a 3.0
build reports every call left with the old arguments.  The sixth,
`xtc_recv_match_ex`, is renamed instead: `xtc_recv_match` keeps its 2.x
arguments, and the receive that takes a mark and shows the envelope is
`xtc_recv_match_info`, which `scripts/migrate-3.0.sed` renames.

| 2.x | 3.0 |
|---|---|
| `xtc_notify_create(&n)` | `xtc_notify_create(NULL, &n)` (or an `xtc_notify_opts_t`) |
| `xtc_notify_create_opts(&o, &n)` | `xtc_notify_create(&o, &n)` |
| `xtc_barrier_create(k, &b)` | `xtc_barrier_create(k, NULL, &b)` (or an `xtc_barrier_opts_t`) |
| `xtc_barrier_create_opts(&o, &b)` | `xtc_barrier_create(k, &o, &b)`, the count out of `o` |
| `xtc_recv_match(fn, u, &m, &n, t)` | unchanged |
| `xtc_recv_match_since(mark, fn, u, &m, &n, t)` | `xtc_recv_match_info(mark, fn', u, &m, &n, NULL, t)`, `fn'` an `xtc_match_info_fn` |
| `xtc_recv_match_ex(mark, fn, u, &m, &n, &info, t)` | `xtc_recv_match_info(mark, fn, u, &m, &n, &info, t)` |
| `xtc_net_apply_tcp_opts(fd, &o)` | `xtc_net_apply_tcp_opts(fd, &o, NULL)` |
| `xtc_net_apply_tcp_opts_ex(fd, &o, &mask)` | `xtc_net_apply_tcp_opts(fd, &o, &mask)` |
| `xtc_lrlock_create(size, apply, sync, name, &lr)` | `xtc_lrlock_create(size, &o, &lr)`, `o` from `XTC_LRLOCK_OPTS_INIT` (or `NULL`) |
| `xtc_lrlock_create_ex(&o, &lr)` | `xtc_lrlock_create(size, &o, &lr)`, the size out of `o` |
| `xtc_alrlock_create`, `xtc_alrlock_create_ex` | as `xtc_lrlock_create` |

Three of them change more than the argument list:

- `xtc_match_info_fn`, the predicate of `xtc_recv_match_info`, is the
  2.x `xtc_match_ex_fn`: it takes `(const xtc_msg_info_t *msg, void
  *user)`.  A 2.x `xtc_recv_match_since` predicate, an `xtc_match_fn`,
  reads `msg->data` and `msg->data_size` where it took `data` and
  `size`.  `xtc_match_fn` itself is unchanged.  Off a proc,
  `xtc_recv_match` returns `XTC_E_STATE` (2.x: `XTC_E_INVAL`).  Build
  the move with `-Werror=incompatible-pointer-types`, since gcc 13 and
  older and clang 15 and older only warn when a predicate's type does
  not match (and the call then never matches).
- A NULL `out_applied` is not an error: the 2.x `_ex` name refused it
  with `XTC_E_INVAL`.
- A NULL notify or barrier opts takes the defaults.  The barrier's
  count is its first argument, as `pthread_barrier_init` takes it, and
  `xtc_barrier_opts_t` holds only `spin_ns`: its `parties` field is
  gone (the layout changed).

## Timed waits

A wait takes `int64_t timeout_ns` (relative) or `int64_t deadline_ns`
(absolute, on `xtc_clock_mono`), with the meaning `xtc_base.h` gives
them: `XTC_FOREVER` waits until the event, `XTC_NOWAIT` tries once, and
a positive value bounds the wait.  Through 2.x a call that predates
`XTC_E_TIMEDOUT` (added in 2.8) returns `XTC_E_AGAIN` when its wait runs
out, the same code a `try_` call returns for "would block now".

In 3.0:

- every timed wait returns `XTC_E_TIMEDOUT` when its timeout or deadline
  runs out, including a call that clamps the time left to 0 once its
  deadline has passed;
- `XTC_E_AGAIN` means only "would block now": a `try_` call, an
  `XTC_NOWAIT` attempt that found nothing, a full mailbox;
- every negative `timeout_ns` waits like `XTC_FOREVER`.
  `xtc_arena_group_discard` checked each member once for one in 2.x;
  with `XTC_FOREVER` it now waits until every member is gone, a member
  whose kill is deferred by a mask included.

What to change in a 2.x caller: a test of a timed call's result against
`XTC_E_AGAIN` that means "the wait ran out" becomes
`xtc_err_is_timeout(rc)`, which is true for both codes in every 2.8 and
later release, so the program behaves the same on 2.x and on 3.0; or,
for 3.0 only, `rc == XTC_E_TIMEDOUT`.  A test that means "nothing was
there" after an `XTC_NOWAIT` attempt keeps `XTC_E_AGAIN`.  A program
that printed `xtc_strerror` of a run-out now prints "timed out" where
it printed "resource temporarily unavailable".  Pass `XTC_NOWAIT`, not
a negative value, where you want a call to check once.

<!-- census:timed:begin (generated by scripts/wait_census.py --write) -->

52 calls take a `timeout_ns` or a `deadline_ns`.  47 return `XTC_E_TIMEDOUT` when the wait runs out, 37 of them `XTC_E_AGAIN` in 2.x, and 5 report it another way (a status, or no wait at all).  Every negative timeout waits; 1 checked once in 2.x.

| Function | Header | Context | When the wait runs out | Negative value | Changed from 2.x | 3.0 test |
|---|---|---|---|---|---|---|
| `xtc_accel_wait_fence` | xtc_accel.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m13/test_accel.c |
| `xtc_amutex_lock` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_arena_group_discard` | xtc_mctx.h | FIBER | XTC_OK, *out_all_gone 0 (the verdict says what happened) | waits | a negative timeout checked once | test/m8/test_v3_outcomes.c |
| `xtc_arwlock_rdlock` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_arwlock_wrlock` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_chan_broadcast_recv_timeout` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_demand_recv` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_demand_send_timeout` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_mpmc_recv` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_mpmc_send` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_mpsc_recv` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_mpsc_send` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_chan_oneshot_recv` | xtc_chan.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_credit_acquire` | xtc_credit.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_dns_resolve_deadline` | xtc_net.h | FIBER | `XTC_E_TIMEDOUT` | no deadline | was `XTC_E_AGAIN` | test/m2/test_net_resolve.c |
| `xtc_exit_pid_timeout` | xtc_proc.h | FIBER | XTC_OK, XTC_KILL_TIMEOUT (the status says what happened) | waits | no change |  |
| `xtc_fs_watch_wait` | xtc_fs.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_fsm_call` | xtc_fsm.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_fsm_join` | xtc_fsm.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_future_wait` | xtc_future.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_future_with_timeout` | xtc_future.h | LOOP | the future completes with XTC_E_AGAIN (the call itself does not wait) | waits | no change |  |
| `xtc_gate_drain` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_io_poll` | xtc_io.h | THREAD | XTC_OK, *n_out 0 (a poll: no event is not an error, as poll(2)) | waits | no change |  |
| `xtc_launch` | xtc_launch.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_lock_get` | xtc_lockmgr.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_lockmgr_id_set_timeout` | xtc_lockmgr.h | ANY | not a wait (sets when a locker expires) | waits | no change |  |
| `xtc_net_dial_deadline` | xtc_net.h | FIBER | `XTC_E_TIMEDOUT` | no deadline | was `XTC_E_AGAIN` | test/m2/test_net_dial_deadline.c |
| `xtc_net_recv_frame` | xtc_net.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m2/test_net_frame.c |
| `xtc_net_udp_recvn` | xtc_net.h | FIBER | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_notify_wait` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_osproc_call` | xtc_osproc.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m10/test_isolated.c |
| `xtc_osproc_wait` | xtc_osproc.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m10/test_osproc.c |
| `xtc_pool_checkout` | xtc_pool.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_proc_wait_fd` | xtc_proc.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_recv` | xtc_proc.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_recv_correlate` | xtc_proc.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_recv_match` | xtc_proc.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_recv_match_info` | xtc_proc.h | PROC | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_reg_send_wait` | xtc_reg.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_reg_whereis_wait` | xtc_reg.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_sem_acquire` | xtc_sync.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_send_wait` | xtc_proc.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_sup_join` | xtc_orc.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m10/test_sup.c |
| `xtc_svr_call` | xtc_svr.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_svr_call_abortable` | xtc_svr.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_svr_call_name` | xtc_reg.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_svr_join` | xtc_svr.h | FIBER | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_thrd_rwlock_rdlock` | xtc_sync.h | THREAD | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_thrd_rwlock_wrlock` | xtc_sync.h | THREAD | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_thrd_wait` | xtc_thread.h | THREAD | `XTC_E_TIMEDOUT` | waits | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_thread_join` | xtc_thread.h | THREAD | `XTC_E_TIMEDOUT` | waits | no change |  |
| `xtc_tls_handshake_deadline` | xtc_tls.h | FIBER | `XTC_E_TIMEDOUT` | no deadline | was `XTC_E_AGAIN` | test/m18/test_tls_server.c |

<!-- census:timed:end -->

## Calling context

Every declaration carries an `@context` tag (ANY, THREAD, LOOP, FIBER,
PROC, or HANDLER; see the man pages' CONTEXT sections).  A call made
where its tag does not allow it is refused, and through 2.x the code
depends on when the call was added: the names before 2.3 return
`XTC_E_INVAL`, the later ones `XTC_E_STATE`.  So `XTC_E_INVAL` means
either a bad argument or the wrong place, and a caller cannot branch on
it.

In 3.0 every refusal of a wrong calling context returns `XTC_E_STATE`,
and `XTC_E_INVAL` means a bad argument value only.  A call checks its
context before its arguments, so an off-context call is `XTC_E_STATE`
whatever it was passed.  `xtc_recv_correlate` off a proc returned
`XTC_E_AGAIN` in 2.x and returns `XTC_E_STATE` too.

What to change in a 2.x caller: do not make the call off context.  A
program that only calls a PROC function from a proc, and a FIBER
function from a fiber when it must not block its thread, sees no
change.  Code that tested for `XTC_E_INVAL` to learn it was off a proc
tests for `XTC_E_STATE`.  To find the calls that are off context, build
libxtc with the strict-context report (below) and run the program's
tests against it; the report works on 2.x and 3.x alike.

### Finding off-context calls: the strict-context build

Configure libxtc with `--enable-strict-context` (meson:
`-Dstrict_context=true`; a `--enable-diagnostic` build has it too) and
install a default logger before the calls you want checked:

<!-- fragment -->
```c
xtc_log_opts_t o = XTC_LOG_OPTS_INIT;  /* sink_fd 2: stderr */
xtc_log_t *log;

xtc_log_create(&o, &log);
xtc_log_set_default(log);
/* ... run the program ... */
xtc_log_drain(log);
```

Each call refused for its context then logs one `WARN` line, once per
call site, and returns the code it returns in any other build:

```
xtc strict-context: xtc_proc_sleep refused a call outside @context PROC (from 0x4a1f3c): XTC_E_STATE
```

A 2.x build names the code that call returns there; for the calls that
3.0 moved it says `XTC_E_INVAL, which 3.0 makes XTC_E_STATE`.

The address is the caller's return address in the running process:
`info symbol 0x4a1f3c` in gdb names the function, and `addr2line` names
the line once the program's load address is subtracted (a
position-independent executable loads at a random base).  For a call
made through a library function (a supervisor's restart, for example),
the address is inside libxtc and names the libxtc function that made
the call.  The parking channel calls share one wait queue, so they
report as `xtc_chan`.

The build also logs a `FIBER` call that blocks a thread that is running
a loop outside any fiber, in a step task or a callback (`xtc_task_spawn`,
an `xtc_timer_set` callback), where the wait stalls every other task on
that loop:

```
xtc strict-context: xtc_notify_wait (@context FIBER) blocked a loop thread outside a fiber (from 0x4a2210)
```

A `FIBER` call made from a plain thread blocks that thread, which is what
its tag documents, and is not logged.  The report is a debugging aid:
the reports go through the logger's ring, so a slow drain can drop them
(xtc_log_drop_count says how many), and it stops after 512 distinct
call sites.  A default build compiles every report out.

<!-- census:context:begin (generated by scripts/wait_census.py --write) -->

49 calls say in their header that they refuse a wrong calling context, all with `XTC_E_STATE`; 37 of them returned another code in 2.x.  8 more are tagged PROC, return an int code, and do not name one for a call off a proc.

| Function | Header | Context | Refused | Code | Changed from 2.x | 3.0 test |
|---|---|---|---|---|---|---|
| `xtc_accel_wait_fence` | xtc_accel.h | FIBER | off a fiber | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m13/test_accel.c |
| `xtc_arena_group_add` | xtc_mctx.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_arena_group_discard` | xtc_mctx.h | FIBER | caller is a member | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_blocking_run_off_loop` | xtc_blocking.h | THREAD | called from a fiber | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_demonitor` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | no change |  |
| `xtc_exit_self` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_fsm_call` | xtc_fsm.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_future_await` | xtc_future.h | FIBER | call outside a fiber | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_launch` | xtc_launch.h | PROC | not called from a process | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_link` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_mask_enter` | xtc_proc.h | PROC | off one, off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_mask_leave` | xtc_proc.h | PROC | off one, off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_monitor` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_pdict_clear` | xtc_pdict.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_pdict_erase` | xtc_pdict.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_pdict_get` | xtc_pdict.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_pdict_put` | xtc_pdict.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_pdict_put_with_dtor` | xtc_pdict.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_at_exit` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_track` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_track_fd` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_track_locks` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_track_mctx` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_untrack` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_recovery_untrack_fd` | xtc_recovery.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_set_class` | xtc_proc.h | PROC | called off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_set_label` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_set_userdata` | xtc_proc.h | PROC | called off a proc, off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_sleep` | xtc_proc.h | PROC | not called from a process | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_spawn_link` | xtc_proc.h | PROC | MUST be a process | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_spawn_monitor` | xtc_proc.h | PROC | MUST be a process | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_trap_exit` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_proc_wait_fd` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_recv` | xtc_proc.h | PROC | outside a process | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_recv_correlate` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_AGAIN` | test/m8/test_v3_outcomes.c |
| `xtc_recv_mark` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | no change |  |
| `xtc_recv_match` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_recv_match_info` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | no change |  |
| `xtc_reg_whereis_wait` | xtc_reg.h | FIBER | simulator's own thread, off a proc | `XTC_E_STATE` | no change |  |
| `xtc_send_notify` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | no change |  |
| `xtc_sup_add_child` | xtc_orc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_svr_call` | xtc_svr.h | FIBER | off a proc, simulator's own thread | `XTC_E_STATE` | no change |  |
| `xtc_thrd_wait` | xtc_thread.h | THREAD | from a fiber, simulator's own thread | `XTC_E_STATE` | no change |  |
| `xtc_thread_join` | xtc_thread.h | THREAD | from a fiber, simulator's own thread | `XTC_E_STATE` | no change |  |
| `xtc_thread_register` | xtc_proc.h | THREAD | on a proc | `XTC_E_STATE` | no change |  |
| `xtc_unlink` | xtc_proc.h | PROC | off a proc | `XTC_E_STATE` | was `XTC_E_INVAL` | test/m8/test_v3_outcomes.c |
| `xtc_xproc_parent_send` | xtc_xproc.h | FIBER | in a process that is not | `XTC_E_STATE` | no change |  |
| `xtc_xproc_parent_send_fd` | xtc_xproc.h | FIBER | in a process that is not | `XTC_E_STATE` | no change |  |
| `xtc_xproc_recv_from` | xtc_xproc.h | PROC | in a process that is not, off a proc | `XTC_E_STATE` | no change |  |

Tagged PROC, an int result, and no code named for a call off a proc: `xtc_bracket`, `xtc_cancel_poll`, `xtc_cancel_requested`, `xtc_pdict_count`, `xtc_scope_defer`, `xtc_uncancelable`, `xtc_xproc_link`, `xtc_xproc_monitor`.

<!-- census:context:end -->

## Changed since 2026.12.15

The development release 2026.12.15 is the first of the 3 line.  These
changes came after it, from a review of the 3.0 API against 2.9 and
the C library's conventions.  A program built against 2026.12.15 must
be rebuilt, not only recompiled where the compiler stops it: the
library is still libxtc.so.3 with the one node XTC_3.0, so an old
binary loads, and the calls below that kept their names take different
arguments.  Before 3.0.0 a development release may make such a change
([ABI stability]({{ '/reference/abi-stability/' | relative_url }}),
"Breaks between development releases before 3.0.0").

- Four functions keep their names and take different arguments:
  `xtc_barrier_create`, `xtc_lrlock_create`, `xtc_alrlock_create`, and
  `xtc_recv_match`, whose predicate type `xtc_match_fn` changed with
  it.  An old binary calls them with the 2026.12.15 arguments: a
  marked `xtc_recv_match` calls the mark as its predicate and crashes,
  and the creates read their options from where the old call passed
  its out pointer, and can store the handle through a garbage pointer.
- Two structs changed layout: `xtc_barrier_opts_t` lost `parties` (24
  bytes to 16), and `xtc_lrlock_opts_t` lost `data_size` (64 bytes to
  56, every field after `name` 8 bytes earlier).
- The renames: `xtc_aio_read`, `_write`, `_readv`, and `_writev` are
  gone from the library, so an old binary that calls one fails with a
  symbol lookup error.  `xtc_recv_match_info` is the 2026.12.15
  `xtc_recv_match` under a new name, which an old binary never calls:
  it calls `xtc_recv_match` (above).  `xtc_par_stats_t` and
  `XTC_PAR_STATS_INIT` keep their layout under their new names, so
  only the source changes, and so do `xtc_slab_stats_t` and
  `XTC_SLAB_STATS_INIT`.

The changes, one by one:

- `xtc_aio_read`, `_write`, `_readv`, and `_writev` are
  `xtc_aio_pread`, `_pwrite`, `_preadv`, and `_pwritev`, with the same
  arguments: the calls take an offset, as `pread(2)` and
  `xtc_fs_pread` do.  `scripts/migrate-3.0.sed` renames them.
- `xtc_par_stat` fills an `xtc_par_stat_t` (it was `xtc_par_stats_t`),
  started from `XTC_PAR_STAT_INIT` (it was `XTC_PAR_STATS_INIT`): the
  struct takes its function's name.  Same layout.
- `xtc_slab_stat` fills an `xtc_slab_stat_t` (it was `xtc_slab_stats_t`
  in 2.x and in 2026.12.15), started from `XTC_SLAB_STAT_INIT` (it was
  `XTC_SLAB_STATS_INIT`), for the same reason.  Same layout;
  `scripts/migrate-3.0.sed` renames both.
- `xtc_barrier_create(parties, opts, &b)` takes the count as its first
  argument and the options (NULL for the defaults) after it; the
  2026.12.15 form `xtc_barrier_create(&o, &b)` with `o.parties` is
  gone, and so is the field.  A call in the old form fails to compile.
- `xtc_lrlock_create(data_size, opts, &lr)` and `xtc_alrlock_create`
  take the data size as their first argument and the options (NULL
  for the defaults) after it; `xtc_lrlock_opts_t` lost its `data_size`
  field (the layout changed).  A call in the 2026.12.15 form fails to
  compile.
- `xtc_recv_match` takes its 2.x arguments again, `(match_fn, user,
  &out, &out_size, timeout_ns)`, with the payload predicate
  `xtc_match_fn` of 2.x, `(const void *data, size_t size, void *user)`.
  The 2026.12.15 form, with a mark and an `out_info` and a predicate
  shown an `xtc_msg_info_t`, is `xtc_recv_match_info` with the same
  arguments, and its predicate type is `xtc_match_info_fn`.  A call in
  the 2026.12.15 form fails to compile; rename it, and rename its
  predicate's type.  Build the move with
  `-Werror=incompatible-pointer-types`, since gcc 13 and older and
  clang 15 and older only warn when a predicate's type does not match
  (and the call then never matches).
- A child process that runs a callback (`xtc_osproc_opts_t.fn`,
  `xtc_osproc_isolated_spawn`, `xtc_xproc_spawn`) no longer has the
  parent's descriptors above 2.  If yours uses one, name it in
  `xtc_osproc_opts_t.keep_fds`; for an `xtc_xproc` child, send it with
  `xtc_xproc_send_fd`.  A loop that the parent made needs its
  descriptors, so a callback can destroy an inherited one but not run
  it: create a loop in the callback.
- `xtc_osproc_call` on a handle whose earlier call timed out or failed
  returns `XTC_E_STATE`.  Replace the worker after any failed call.
- A call, a cast, or a machine's event is told from other messages by
  its envelope, no longer by its bytes, so it loses its meaning when its
  bytes are passed on.  A process that takes one with `xtc_recv` and
  sends the bytes to the real server with `xtc_send` now reaches
  `handle_info`, and the caller times out.  Make such a router a server
  whose `handle_call` calls the real one.  The same holds for
  `xtc_xproc_sup_t.forward`: an `xtc_svr_cast` to the pid of a
  supervised child process reaches a server at that process's root in
  `handle_info`, not in `handle_cast`.  Send such a child plain
  messages.  (An `xtc_svr_call` to that pid always timed out.)
- `xtc_reg_register(r, name, pid)` is back, as the short form of
  `xtc_reg_put(r, name, pid, NULL, 0)`.  Nothing to change; a program
  may use it where it puts a unique name with no value.
