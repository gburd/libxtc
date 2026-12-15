---
title: Deprecations
parent: Reference
nav_order: 14
lede: >-
  Every name 2.x deprecated, what replaced it, and its removal in 3.0.
permalink: /reference/deprecations/
---
libxtc 2.2 renamed part of its API so that one verb has one meaning
(the conventions in [ABI stability]({{ '/reference/abi-stability/' |
relative_url }})), and 2.8 and 2.9 renamed more as the conventions
reached them.  Each old name kept working through the rest of 2.x, as
a deprecated bridge to the new one, and **3.0 removed it**: a 3.0 build
of a program that still uses one fails to compile.  Moving a program to
the new names is a search and replace, except where the table says the
arguments changed (see "Moving to 3.0" below).

While 2.x carried them:

- **A function** stayed an exported symbol in its original version node
  (`XTC_2.0` for most), as a thin wrapper that called the new function,
  and its declaration carried `XTC_DEPRECATED("use xtc_new_name")`, so a
  rebuild warned (`-Wdeprecated-declarations` on gcc and clang, C4996 on
  MSVC).
- **A type name** was a `typedef` of the new one.
- **An enumerator** was an alias of the new one with the same value,
  marked `XTC_DEPRECATED_ENUM` (gcc and clang).
- **A macro** was a `#define` of the new one, marked
  `XTC_DEPRECATED_MACRO` (clang only).
- **Frozen** names (the lock layer) got the new spelling as an alias
  and kept the old one with no warning.

`XTC_DEPRECATED`, `XTC_DEPRECATED_ENUM`, `XTC_DEPRECATED_MACRO`, and
`XTC_NO_DEPRECATION_WARNINGS` stay in `xtc_export.h` for names a later
3.x release deprecates.  libxtc's own build compiles with
`-Werror=deprecated-declarations`.

**Destructors.**  A new `*_destroy` returns `void`, and `NULL` is a
no-op: a destructor cannot fail, so there is nothing to check.  The old
`int`-returning `*_fini` returned `XTC_E_INVAL` for `NULL` and `XTC_OK`
otherwise; code that tested its result drops the test when it moves.

## Removed in 3.0

<!-- renames:begin -->
| Old (deprecated in 2.2 unless noted, removed in 3.0) | New (2.2 unless noted) | Kind | Notes |
|---|---|---|---|
| `xtc_aio_open()` | `xtc_aio_open_fd()` | function | 2.9: the fd in a third argument: xtc_aio_open_fd(path, flags, &fd) returns XTC_OK (rule E1; the old name returned the fd) |
| `xtc_aio_pread()` | `xtc_aio_read()` | function | 2.9: a size_t len, and the count in a fifth argument: xtc_aio_read(fd, buf, len, off, &n) returns XTC_OK (rule E1; the old name returned the count) |
| `xtc_aio_preadv()` | `xtc_aio_readv()` | function | 2.9: the count in a fifth argument: xtc_aio_readv(fd, iov, iovcnt, off, &n) returns XTC_OK |
| `xtc_aio_pwrite()` | `xtc_aio_write()` | function | 2.9: a size_t len, and the count in a fifth argument: xtc_aio_write(fd, buf, len, off, &n) returns XTC_OK |
| `xtc_aio_pwritev()` | `xtc_aio_writev()` | function | 2.9: the count in a fifth argument: xtc_aio_writev(fd, iov, iovcnt, off, &n) returns XTC_OK |
| `xtc_alloc_audit_enable()` | `xtc_runtime_set_alloc_audit()` | function |  |
| `xtc_alrlock_create()` | `xtc_alrlock_create()` | changed | 3.0: arguments changed, as xtc_lrlock_create |
| `xtc_alrlock_create_ex()` | `xtc_alrlock_create()` | function | 3.0: same arguments; xtc_lrlock_opts_t is size-first, so a zeroed one is XTC_E_INVAL under the new name: start it from XTC_LRLOCK_OPTS_INIT |
| `xtc_amutex_create_ex()` | `xtc_amutex_create_flags()` | function | arguments reordered: (flags, out) |
| `XTC_APP_OPTS_DEFAULT` | `XTC_APP_OPTS_INIT` | macro |  |
| `xtc_async()` | `xtc_coro_spawn()` | function |  |
| `xtc_await()` | `xtc_coro_join()` | function |  |
| `xtc_barrier_create()` | `xtc_barrier_create()` | changed | 3.0: arguments changed: a 2.x call xtc_barrier_create(n, &b) takes an xtc_barrier_opts_t from XTC_BARRIER_OPTS_INIT with parties = n (a NULL opts is XTC_E_INVAL) |
| `xtc_barrier_create_opts()` | `xtc_barrier_create()` | function | 3.0: the base name takes the options; same arguments |
| `xtc_batch_cancel_mt()` | `xtc_batch_post_cancel()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_batch_change_mt()` | `xtc_batch_post_change()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_batch_close()` | `xtc_batch_shutdown()` | function |  |
| `xtc_batch_preempt_mt()` | `xtc_batch_post_preempt()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_batch_recharge_mt()` | `xtc_batch_post_recharge()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_batch_resume_mt()` | `xtc_batch_post_resume()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_batch_submit_mt()` | `xtc_batch_post()` | function | 2.9 (experimental header): a cross-loop call posts a record for the owner loop; same arguments |
| `xtc_blocking_pool_size()` | `xtc_runtime_set_blocking_threads()` | function | "too late" is XTC_E_STATE under the new name, XTC_E_INVAL under the old |
| `xtc_bloom_fini()` | `xtc_bloom_destroy()` | function |  |
| `xtc_bloom_init()` | `xtc_bloom_create()` | function | arguments reordered: (n_expected, fp_rate, out) |
| `xtc_cfg_ssn_set_bool()` | `xtc_cfg_session_set_bool()` | function |  |
| `xtc_cfg_ssn_set_double()` | `xtc_cfg_session_set_double()` | function |  |
| `xtc_cfg_ssn_set_enum()` | `xtc_cfg_session_set_enum()` | function |  |
| `xtc_cfg_ssn_set_int()` | `xtc_cfg_session_set_int()` | function |  |
| `xtc_cfg_ssn_set_int64()` | `xtc_cfg_session_set_int64()` | function |  |
| `xtc_cfg_ssn_set_string()` | `xtc_cfg_session_set_string()` | function |  |
| `xtc_chan_demand_close()` | `xtc_chan_demand_shutdown()` | function |  |
| `xtc_chan_mpmc_close()` | `xtc_chan_mpmc_shutdown()` | function |  |
| `xtc_chan_mpsc_close()` | `xtc_chan_mpsc_shutdown()` | function |  |
| `xtc_dispatch_handle_free()` | `xtc_dispatch_detach()` | function |  |
| `xtc_down_decode_ex()` | `xtc_down_info()` | function | 2.9: info fills one entity's struct (rule N5); same arguments |
| `xtc_exec_fini()` | `xtc_exec_destroy()` | function | the new name returns void; the old one returns XTC_E_INVAL for NULL, else XTC_OK |
| `xtc_exec_init()` | `xtc_exec_create()` | function | arguments changed: (const xtc_exec_opts_t *opts, out), n_loops is opts->n_loops |
| `xtc_exit_pid_deadline()` | `xtc_exit_pid_timeout()` | function | 2.8: the name said deadline for a relative timeout; the old name checks once for a negative timeout, the new one waits (XTC_FOREVER) |
| `xtc_future_new_pair()` | `xtc_future_create()` | function |  |
| `xtc_gate_close()` | `xtc_gate_shutdown()` | function |  |
| `xtc_hll_fini()` | `xtc_hll_destroy()` | function |  |
| `xtc_hll_init()` | `xtc_hll_create()` | function | arguments reordered: (precision, out) |
| `xtc_io_fini()` | `xtc_io_destroy()` | function | the new name returns void; the old one returns XTC_E_INVAL for NULL, else XTC_OK |
| `xtc_io_init()` | `xtc_io_create()` | function |  |
| `xtc_io_set_iowq_max_workers()` | `xtc_runtime_set_iowq_workers()` | function |  |
| `XTC_LOCKMGR_OPTS_DEFAULT` | `XTC_LOCKMGR_OPTS_INIT` | frozen | frozen lock layer: an alias, no warning; 3.0 keeps only XTC_LOCKMGR_OPTS_INIT |
| `xtc_lockmgr_opts_t` | `xtc_lockmgr_opts_t` | changed | 3.0: size-first: start it from XTC_LOCKMGR_OPTS_INIT (a zeroed one is XTC_E_INVAL) |
| `xtc_lockmgr_stat_t` | `xtc_lockmgr_stat_t` | changed | 3.0: size-first: start it from XTC_LOCKMGR_STAT_INIT before xtc_lockmgr_stat fills it |
| `XTC_LOG_OPTS_DEFAULT` | `XTC_LOG_OPTS_INIT` | macro |  |
| `xtc_loop_fini()` | `xtc_loop_destroy()` | function | the new name returns void; the old one returns XTC_E_INVAL for NULL, else XTC_OK |
| `xtc_loop_init()` | `xtc_loop_create()` | function |  |
| `xtc_lrlock_create()` | `xtc_lrlock_create()` | changed | 3.0: arguments changed: a 2.x call xtc_lrlock_create(size, apply, sync, name, &lr) takes an xtc_lrlock_opts_t from XTC_LRLOCK_OPTS_INIT with data_size, apply_fn, sync_fn and name set |
| `xtc_lrlock_create_ex()` | `xtc_lrlock_create()` | function | 3.0: same arguments; xtc_lrlock_opts_t is size-first, so a zeroed one is XTC_E_INVAL under the new name: start it from XTC_LRLOCK_OPTS_INIT |
| `xtc_lrlock_opts_t` | `xtc_lrlock_opts_t` | changed | 3.0: size-first: start it from XTC_LRLOCK_OPTS_INIT (a zeroed one is XTC_E_INVAL) |
| `XTC_LW_EXCLUSIVE` | `XTC_LWLOCK_EXCLUSIVE` | frozen | frozen lock layer: an alias, no warning; 3.0 keeps only XTC_LWLOCK_EXCLUSIVE |
| `XTC_LW_SHARED` | `XTC_LWLOCK_SHARED` | frozen | frozen lock layer: an alias, no warning; 3.0 keeps only XTC_LWLOCK_SHARED |
| `xtc_lwlock_acquire_cond` | `xtc_lwlock_try_acquire` | frozen | frozen lock layer: an alias, no warning; 3.0 keeps only xtc_lwlock_try_acquire |
| `xtc_match_ex_fn` | `xtc_match_fn` | type | 3.0: the xtc_msg_info_t predicate is named xtc_match_fn |
| `xtc_match_fn` | `xtc_match_fn` | changed | 3.0: the predicate takes (const xtc_msg_info_t *msg, void *user) and reads msg->data and msg->data_size |
| `xtc_net_apply_tcp_opts()` | `xtc_net_apply_tcp_opts()` | changed | 3.0: arguments changed: a 2.x call xtc_net_apply_tcp_opts(fd, opts) is xtc_net_apply_tcp_opts(fd, opts, NULL) |
| `xtc_net_apply_tcp_opts_ex()` | `xtc_net_apply_tcp_opts()` | function | 3.0: the base name takes out_applied; same arguments, but a NULL out_applied succeeds (the old name: XTC_E_INVAL) |
| `xtc_notify_create()` | `xtc_notify_create()` | changed | 3.0: arguments changed: a 2.x call xtc_notify_create(&n) is xtc_notify_create(NULL, &n) |
| `xtc_notify_create_opts()` | `xtc_notify_create()` | function | 3.0: the base name takes the options; same arguments |
| `XTC_PARK_FD` | `XTC_PROC_PARK_FD` | enum | same value |
| `XTC_PARK_MAILBOX` | `XTC_PROC_PARK_MAILBOX` | enum | same value |
| `XTC_PARK_NONE` | `XTC_PROC_PARK_NONE` | enum | same value |
| `XTC_PARK_TIMER` | `XTC_PROC_PARK_TIMER` | enum | same value |
| `xtc_pg_join()` | `xtc_pg_subscribe()` | function |  |
| `xtc_pg_leave()` | `xtc_pg_unsubscribe()` | function | a non-member is XTC_E_NOTFOUND (the old name: XTC_E_INVAL) |
| `xtc_preempt_set_involuntary()` | `xtc_runtime_set_preempt_involuntary()` | function |  |
| `xtc_promise_drop()` | `xtc_promise_destroy()` | function |  |
| `xtc_rcu_current_epoch_d()` | `xtc_rcu_domain_current_epoch()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_rcu_read_lock_d()` | `xtc_rcu_domain_read_lock()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_rcu_read_unlock_d()` | `xtc_rcu_domain_read_unlock()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_rcu_retire_async_d()` | `xtc_rcu_domain_retire_async()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_rcu_retire_d()` | `xtc_rcu_domain_retire()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_rcu_synchronize_d()` | `xtc_rcu_domain_synchronize()` | function | 2.9: the handle names the call first (rule N1); same arguments |
| `xtc_recv_match()` | `xtc_recv_match()` | changed | 3.0: arguments changed: a 2.x call xtc_recv_match(fn, user, &m, &n, timeout_ns) is xtc_recv_match(0, fn, user, &m, &n, NULL, timeout_ns), and fn takes (const xtc_msg_info_t *msg, void *user) |
| `xtc_recv_match_ex()` | `xtc_recv_match()` | function | 3.0: the base name takes the mark, the predicate and out_info; same arguments |
| `xtc_recv_match_since()` | `xtc_recv_match()` | function | 3.0: call it as xtc_recv_match(mark, fn, user, &m, &n, NULL, timeout_ns); fn takes (const xtc_msg_info_t *msg, void *user) |
| `xtc_reg_register()` | `xtc_reg_put()` | function | call it as xtc_reg_put(r, name, pid, NULL, 0); a taken name is XTC_E_EXIST (the old name: XTC_E_INVAL) |
| `xtc_reg_register_dup()` | `xtc_reg_put()` | function | call it as xtc_reg_put(r, key, pid, NULL, XTC_REG_DUP) |
| `xtc_reg_register_mon()` | `xtc_reg_put()` | function | call it as xtc_reg_put(r, name, pid, NULL, XTC_REG_MONITOR) |
| `xtc_reg_unregister()` | `xtc_reg_del()` | function | call it as xtc_reg_del(r, name, XTC_PID_NONE); a miss is XTC_E_NOTFOUND (the old name: XTC_E_INVAL) |
| `xtc_reg_unregister_pid()` | `xtc_reg_del()` | function | same arguments; a miss is XTC_E_NOTFOUND (the old name: XTC_E_INVAL) |
| `xtc_reg_whereis()` | `xtc_reg_get()` | function | same arguments; a miss is XTC_E_NOTFOUND (the old name: XTC_E_INVAL) |
| `XTC_RES_CAPS_DEFAULT` | `XTC_RES_CAPS_INIT` | macro |  |
| `xtc_runtime_tuning_check_ex()` | `xtc_runtime_tuning_visit()` | function | 2.9: call it as xtc_runtime_tuning_visit(fn, user, &n); it returns XTC_OK and stores the count in n (the old name returned the count) |
| `xtc_rwlock_create()` | `xtc_thrd_rwlock_create()` | function | same arguments; blocks the OS thread (on a loop use xtc_arwlock_create) |
| `xtc_rwlock_destroy()` | `xtc_thrd_rwlock_destroy()` | function |  |
| `xtc_rwlock_rdlock()` | `xtc_thrd_rwlock_rdlock()` | function | same arguments; blocks the OS thread (on a loop use xtc_arwlock_rdlock) |
| `xtc_rwlock_t` | `xtc_thrd_rwlock_t` | type | 3.0 gives the xtc_rwlock_t name to the fiber lock (xtc_arwlock_t today) |
| `xtc_rwlock_unlock()` | `xtc_thrd_rwlock_unlock()` | function |  |
| `xtc_rwlock_wrlock()` | `xtc_thrd_rwlock_wrlock()` | function | same arguments; blocks the OS thread (on a loop use xtc_arwlock_wrlock) |
| `xtc_scope_close()` | `xtc_scope_leave()` | function |  |
| `xtc_scope_open()` | `xtc_scope_enter()` | function |  |
| `xtc_set_stack_size()` | `xtc_runtime_set_stack_size()` | function |  |
| `XTC_SLAB_OPTS_DEFAULT` | `XTC_SLAB_OPTS_INIT` | macro |  |
| `xtc_slab_pressure_listen()` | `xtc_slab_pressure_create()` | function | the handle is now returned: pass an out pointer and keep (or never destroy) it |
| `xtc_slab_pressure_listen_ex()` | `xtc_slab_pressure_create()` | function | same arguments |
| `xtc_slab_pressure_stop()` | `xtc_slab_pressure_destroy()` | function | the new name returns void; the old one returns XTC_E_INVAL for NULL, XTC_E_NOSYS without PSI, else XTC_OK |
| `xtc_sleep_ns()` | `xtc_thrd_sleep_ns()` | function | same arguments; blocks the OS thread (in a fiber use xtc_proc_sleep) |
| `xtc_stack_reclaim_disable()` | `xtc_runtime_set_stack_reclaim()` | function | call it with 0 |
| `xtc_stack_reclaim_enable()` | `xtc_runtime_set_stack_reclaim()` | function | keep_bytes 0 now means off; the old 0 (one page) is the page size |
| `xtc_stack_reclaim_enabled()` | `xtc_runtime_get_stack_reclaim()` | function | nonzero (the keep margin) when on |
| `xtc_stack_size()` | `xtc_runtime_get_stack_size()` | function |  |
| `xtc_stall_cb` | `xtc_stall_fn` | type |  |
| `XTC_SUP_OPTS_DEFAULT` | `XTC_SUP_OPTS_INIT` | macro |  |
| `XTC_TCP_OPTS_DEFAULT` | `XTC_TCP_OPTS_INIT` | macro |  |
| `xtc_timer_release()` | `xtc_timer_detach()` | function |  |
| `xtc_tls_passphrase_cb_t` | `xtc_tls_passphrase_fn` | type |  |
| `xtc_tls_sni_cb_t` | `xtc_tls_sni_fn` | type |  |
| `xtc_tnt_start()` | `xtc_tnt_run()` | function | same arguments; it blocks until the system stops, as before |
| `xtc_tuning_check()` | `xtc_runtime_tuning_check()` | function |  |
| `xtc_xlink()` | `xtc_xproc_link()` | function |  |
| `xtc_xmonitor()` | `xtc_xproc_monitor()` | function |  |
| `xtc_xsend()` | `xtc_xproc_send()` | function |  |
| `xtc_xspawn()` | `xtc_xproc_spawn()` | function |  |
| `xtc_xspawn_entry()` | `xtc_xproc_spawn_entry()` | function |  |
| `xtc_yield_set_budget()` | `xtc_loop_set_yield_budget()` | function | the new name has a getter, xtc_loop_get_yield_budget |
<!-- renames:end -->

## Enums given a type name in 2.2

These enums had a tag and no typedef (or a typedef and no tag).  2.2
adds the missing half; the old spelling keeps working with no warning,
because `enum xtc_x` and `xtc_x_t` name the same type:
`xtc_kill_status_t`, `xtc_proc_run_state_t`, `xtc_proc_park_t`,
`xtc_batch_state_t`, `xtc_batch_close_mode_t`, `xtc_batch_exec_kind_t`,
`xtc_sched_verdict_t`, `xtc_tail_kind_t`, `xtc_trace_kind_t`,
`xtc_causal_kind_t`, and the tag `enum xtc_down_kind` for
`xtc_down_kind_t`.

## The `_thrd_` names

A call named `xtc_thrd_*` blocks the calling OS thread.  It has a fiber
twin that parks instead, and code on a loop uses the twin.  2.2 gives
the qualifier to the two such calls that lacked it:
`xtc_thrd_rwlock_*` (twin: `xtc_arwlock_*`) and `xtc_thrd_sleep_ns`
(twin: `xtc_proc_sleep`).  Calls that park a fiber and block only when
called off one (`xtc_osproc_wait`, the `xtc_lockmgr_*` waits,
`xtc_lwlock_acquire`, `xtc_barrier_wait`, `xtc_future_wait`) keep their
names, and so do the calls whose purpose is to be a thread's body
(`xtc_loop_run`, `xtc_exec_run`, `xtc_app_run`, `xtc_tnt_run`).

## Moving to 3.0

`scripts/migrate-3.0.sed` rewrites every row of the table whose call
keeps its arguments and result; `scripts/migrate-3.0.txt` lists the
others with how to call the new name.  See
[Upgrading to 3.0]({{ '/reference/upgrading-3.0/' | relative_url }}).

## The `xtc_rwlock` name

3.0 removed the `xtc_rwlock_*` bridges and the `xtc_rwlock_t` typedef
with the rest of the table, and does not reuse the name: a 2.x program
that still calls them fails to build against 3.0, instead of silently
changing from a thread lock to a fiber lock.  The blocking OS-thread
lock is `xtc_thrd_rwlock_*`, and its struct tag is now
`struct xtc_thrd_rwlock` (it was `struct xtc_rwlock`).  3.1 gives the
name to the fiber-parking reader/writer lock, `xtc_arwlock_*` today.

## Planned for 3.0 (not done in 2.x)

- The frozen lock-layer aliases (`XTC_LWLOCK_*`, `xtc_lwlock_try_acquire`,
  `XTC_LOCKMGR_OPTS_INIT`) become the only names.
- `xtc_notify_create` and `xtc_barrier_create` take their options:
  `xtc_notify_create(const xtc_notify_opts_t *opts, xtc_notify_t **out)`
  and `xtc_barrier_create(const xtc_barrier_opts_t *opts,
  xtc_barrier_t **out)`, a NULL `opts` meaning the defaults (for the
  barrier, `parties` is required, so NULL is `XTC_E_INVAL`).
  `xtc_notify_create_opts` and `xtc_barrier_create_opts` go.  2.x keeps
  both pairs undeprecated: the one name the conventions allow for the
  options form is the plain create, which the no-options form holds
  until 3.0, so there is no replacement to point a warning at.
- The remaining `_ex` names fold into their base, for the same reason
  (the base name is the only one the conventions allow, and its 2.x
  signature cannot take the extra argument):
  - `xtc_recv_match_ex` becomes `xtc_recv_match`: one selective receive
    taking the start mark, the `xtc_msg_info_t` predicate, and
    `out_info`.  `xtc_recv_match_since` and the `xtc_match_ex_fn`
    spelling go.
  - `xtc_net_apply_tcp_opts_ex` becomes `xtc_net_apply_tcp_opts`, which
    gains the `out_applied` mask as its last argument (`NULL`: not
    wanted).
  - `xtc_lrlock_create_ex` and `xtc_alrlock_create_ex` become
    `xtc_lrlock_create` and `xtc_alrlock_create`, taking a size-first
    `xtc_lrlock_opts_t` with an `XTC_LRLOCK_OPTS_INIT` when the lock
    layer is unfrozen; the positional creates go.  In 2.x the lock
    layer is frozen, and a new name could only be the plain create.
