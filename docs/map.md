---
title: The map
nav_order: 1.5
permalink: /map/
lede: >-
  What the pieces are, how they nest, and which call to use for what.
---

1. TOC
{:toc}

---

This page is the map of libxtc.  It names the pieces and how they nest,
then answers the question a newcomer asks most often: given a need,
which call, which header, and which manual page.  Each row of the
decision tables reads "if you need X, use Y; not Z, because ...".  The
same map ships as the `xtc(7)` manual page, and every function has an
entry in the [API index]({{ '/reference/api-index/' | relative_url }})
with its header, tier, version, man page, and an example that calls it.

## The mental model

Everything runs on an **event loop**, `xtc_loop_t`: one OS thread with a
run queue, a timer wheel, and an I/O poller (io_uring, epoll, kqueue,
IOCP, event ports, poll, or select, chosen at configure time).  A loop
runs until no work is left or someone stops it.

An **executor**, `xtc_exec_t`, is N loops on N threads.
`xtc_exec_run` starts one thread per loop and blocks its caller until the
executor stops.  A coroutine or proc stays on the loop it was spawned on
unless it is marked migratable (`xtc_proc_opts_t.migratable`); a plain
task on an executor may be stolen by an idle loop.

Four kinds of work run on a loop, in rising order of cost:

| Unit | Spawned by | What it is |
|---|---|---|
| task | `xtc_task_spawn` | A function the loop calls again and again.  It returns `XTC_TASK_RESCHED`, `XTC_TASK_PENDING` (parked until a waker fires), or `XTC_TASK_DONE`.  No stack of its own. |
| coroutine | `xtc_coro_spawn` | A function on its own stack (a *fiber*).  It can park in the middle of a call (a lock, a sleep, an I/O wait) and resume where it was.  No identity, no mailbox. |
| proc | `xtc_proc_spawn` | A fiber plus a pid, a bounded mailbox, links, and monitors: an Erlang process.  Most libxtc programs are written as procs. |
| Isolate | `xtc_tnt_spawn` | Experimental.  A stackless actor driven by a handler, sized to run by the million; a shard proc per loop runs them ([the Isolate layer]({{ '/tnt/' | relative_url }})). |

A *fiber* is any coroutine or proc.  The difference matters for the wait
rules below: a call that needs a mailbox needs a proc, and a call that
only parks needs a fiber.

Procs talk by **messages**: `xtc_send` copies a buffer into the
receiver's mailbox, `xtc_send_owned` moves one, and the receiver takes
them with `xtc_recv` or the selective `xtc_recv_match`.  A proc that
dies sends a DOWN message to each proc that monitors it and an EXIT
signal to each proc linked to it.

**Supervision** builds on that.  A supervisor
([xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}))
is a proc that starts children from specs and restarts them when they
die, by a strategy (one-for-one, one-for-all, rest-for-one, or a pool of
identical children).
[xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) is the
gen_server request/reply process,
[xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) the
gen_statem state machine, and
[xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) the
container that owns an executor, a root supervisor, and a registry, and
drains them on shutdown.

### What runs where

- A loop's tasks, coroutines, and procs all run on that loop's one
  thread, one at a time.  Two fibers on one loop never run at the same
  instant; a fiber runs until it parks, yields, or returns.
- A call that blocks the OS thread (`xtc_thrd_sleep_ns`, `read(2)`, a
  contended `xtc_thrd_rwlock_t`) inside a fiber stops every other fiber
  on that loop.  Blocking work goes to the blocking pool
  (`xtc_blocking_run`), which parks the fiber and runs the function on a
  pool thread.
- The thread that calls `xtc_loop_run` is the loop's thread.  The thread
  that calls `xtc_exec_run` supervises and waits, and each loop has its
  own worker thread.
- A plain thread (one libxtc did not start) may send to any proc, wake
  any waker, set any promise, and spawn onto an executor
  (`xtc_exec_spawn`, `xtc_exec_async`); it cannot receive.
  `xtc_thread_register` gives it a pseudo-pid so traces can name it.
- Process-global facilities have one instance per process: the blocking
  pool, the default logger, the tail and trace rings, the metric
  registry, the configuration registry, the injection registry, the
  global RCU domain, and the Isolate runtime.  Their knobs are
  `xtc_runtime_set_*`
  ([xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }})).

### The ownership tree

```text
process (xtc_runtime_set_*/get_* knobs, process-global facilities)
 |-- xtc_app_t ......... executor + root supervisor + registry
 |-- xtc_exec_t ........ N loops on N threads (xtc_exec_create)
 |    +-- xtc_loop_t ... one thread: run queue, timers, poller
 |         +-- xtc_task_t ...... task or coroutine
 |         +-- xtc_pid_t ....... proc: fiber + mailbox + links
 |              +-- xtc_supervisor_t / xtc_svr_t / xtc_fsm_t
 |                  (procs with a handle; join frees it)
 |-- Isolate runtime ... xtc_tnt_run: its own executor, one shard per loop
 +-- free-standing: channels, futures, sync, lock manager, lwlock,
     lrlock, rcu, mctx, slab, chash, cskip, tls ctx, log, metrics
```

A handle the library hands out has one release: destroy, join, or
detach.  A loop outlives every task and proc on it; destroying a loop
with procs still on it frees them without running their at-exit hooks.

## Run a function concurrently

Grouped by cost and contract, cheapest first.

| Use | Header | When, and why not the others |
|---|---|---|
| `xtc_task_spawn` | `xtc_loop.h` | A state machine that never needs a stack: the cheapest unit.  Not a coroutine if you never park mid-call.  [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) |
| `xtc_coro_spawn`, `xtc_coro_join` | `xtc_async.h` | Straight-line code that parks (locks, sleeps, file I/O) and returns a value.  Not a proc when nobody sends it messages or watches it die.  [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) |
| `xtc_exec_spawn[_on]`, `xtc_exec_async[_on]` | `xtc_exec.h` | A task or coroutine on an executor, on the next loop by round robin or on a named one.  [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) |
| `xtc_proc_spawn[_link\|_monitor]` | `xtc_proc.h` | Anything with an identity: a mailbox, links, monitors, a supervisor.  The default unit.  On an executor, pass `xtc_exec_loop(ex, i)` as the loop.  [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_svr_start`, `xtc_fsm_start`, `xtc_sup_start`, `xtc_app_start` | `xtc_svr.h`, `xtc_fsm.h`, `xtc_orc.h`, `xtc_app.h` | A proc whose loop is written for you: request/reply, a state machine, a supervisor, or a whole application.  Not a bare proc when the shape fits. |
| `xtc_launch` | `xtc_launch.h` | Work that must finish by a deadline or be cancelled at it, with its cleanup run.  From a proc.  [xtc_launch(3)]({{ '/reference/api/xtc_launch/' | relative_url }}) |
| `xtc_dispatch` | `xtc_dispatch.h` | Start work *on* a loop from a foreign thread or a C library callback, and get a future and a cancel handle back.  [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) |
| `xtc_blocking_run`, `xtc_blocking_submit` | `xtc_blocking.h` | A call that blocks the OS thread (a C library with no async API, a slow syscall): the fiber parks while a pool thread runs it.  `xtc_blocking_submit` does not wait for the result; `xtc_blocking_run_off_loop` is the same for a plain thread.  [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) |
| `xtc_par_run` | `xtc_par.h` | Data-parallel compute split over pinned threads, a few microseconds per dispatch; blocks its caller.  Not the blocking pool, which takes one call per thread.  [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) |
| `xtc_batch_submit` | `xtc_batch.h` | Experimental.  Requests a device serves in batches (continuous batching).  [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) |
| `xtc_tnt_spawn[_on]` | `xtc_tnt.h` | Experimental.  Millions of small actors with a 96-byte message limit.  Not procs when a stack per actor costs too much.  [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) |
| `xtc_xproc_spawn[_entry]` | `xtc_xproc.h` | A libxtc child process that speaks messages, linked and monitored like a proc: fault isolation by address space.  [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) |
| `xtc_osproc_spawn` | `xtc_osproc.h` | Run another program, or a forked worker with a framed call (`xtc_osproc_isolated_spawn`).  [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) |

`xtc_accel_run_blocking` is `xtc_blocking_run` under another name.

## Wait for something

A wait follows one of three rules, the `@context` tag of its declaration
([Conventions](#conventions)), and the rule decides where you may call it.

- **FIBER.**  On a fiber (coroutine or proc) the call parks the fiber and
  the loop keeps running; on a plain thread it blocks the thread, or, for
  `xtc_future_await` and `xtc_accel_wait_fence`, refuses.  A wait that
  runs out returns `XTC_E_AGAIN`.
- **PROC.**  The call needs a proc: a mailbox, or the proc's own wait
  machinery.  Anywhere else it returns `XTC_E_INVAL` at once (the 2.3
  receive-mark calls return `XTC_E_STATE`).  A coroutine is not a proc.
- **THREAD.**  The call blocks the OS thread.  Never from a fiber; some
  refuse with `XTC_E_STATE`.

| Call | Rule | Page |
|---|---|---|
| `xtc_recv`, `xtc_recv_match`, `xtc_recv_correlate` | PROC | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_proc_sleep`, `xtc_proc_wait_fd` | PROC | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_launch` | PROC | [xtc_launch(3)]({{ '/reference/api/xtc_launch/' | relative_url }}) |
| `xtc_accel_wait_fence` | FIBER | [xtc_accel(3)]({{ '/reference/api/xtc_accel/' | relative_url }}) |
| `xtc_notify_wait`, `xtc_sem_acquire`, `xtc_barrier_wait`, `xtc_gate_drain` | FIBER | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) |
| `xtc_amutex_lock`, `xtc_arwlock_rdlock`, `xtc_arwlock_wrlock` | FIBER | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) |
| `xtc_lwlock_acquire`, `xtc_lock_get` | FIBER | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}), [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) |
| `xtc_credit_acquire`, `xtc_pool_checkout` | FIBER | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}), [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) |
| `xtc_future_wait`, `xtc_future_await` | FIBER | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) |
| `xtc_coro_join` | FIBER | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) |
| `xtc_reg_whereis_wait`, `xtc_reg_send_wait`, `xtc_send_wait` | FIBER | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}), [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_svr_call` | FIBER | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) |
| `xtc_fsm_call` | PROC | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) |
| `xtc_aio_pread` and the other `xtc_aio_*` | FIBER | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) |
| `xtc_net_recv_frame`, `xtc_net_dial_deadline`, `xtc_tls_handshake_deadline` | FIBER | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}), [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) |
| `xtc_osproc_wait`, `xtc_fs_watch_wait`, `xtc_exit_pid_timeout` | FIBER | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}), [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}), [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_svr_join`, `xtc_sup_join`, `xtc_fsm_join` | FIBER | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}), [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}), [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) |
| `xtc_thrd_wait`, `xtc_thrd_sleep_ns`, `xtc_thrd_rwlock_rdlock` | THREAD | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}), [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}), [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) |
| `xtc_loop_run`, `xtc_exec_run`, `xtc_app_run`, `xtc_tnt_run` | THREAD | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}), [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) |

Timeouts are relative `int64_t` nanoseconds: `XTC_FOREVER` waits,
`XTC_NOWAIT` tries once, a positive value bounds the wait.  The calls named `*_deadline` in
`xtc_net.h` and `xtc_tls.h` take an absolute `xtc_clock_mono` time
instead.  `xtc_exit_pid_timeout` was `xtc_exit_pid_deadline` through 2.7,
a name that said deadline for a relative timeout (removed in 3.0).

**The cross-thread case.**  A plain thread waits for a fiber with
`xtc_future_wait`, `xtc_notify_wait`, `xtc_thrd_wait` (an fd or a
notify), or a call to a server.  A fiber waits for a plain thread the
same ways: the thread sets the promise, signals the notify, or sends to
the proc, and every one of those wakes the fiber from any thread.  A
task (not a fiber) parks by returning `XTC_TASK_PENDING` and is woken by
`xtc_waker_wake`, which also works from any thread.

## Protect shared state

The test is whether the critical section parks.  A lock held across a
park must park its waiters too; a lock never held across one may be a
plain mutex.  [Locks and synchronization]({{ '/reference/locks/' | relative_url }})
has the long form and the decision trees.

| Use | Header | When, and why not the others |
|---|---|---|
| `xtc_amutex_t` | `xtc_sync.h` | Mutual exclusion, held across a park, with a timeout.  Waiters park in FIFO order.  [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) |
| `xtc_arwlock_t` | `xtc_sync.h` | Shared and exclusive, held across a park, FIFO so readers cannot starve a writer, with a timeout. |
| `xtc_thrd_rwlock_t` | `xtc_sync.h` | Shared and exclusive between plain threads only: a contended acquire blocks the OS thread, so two procs on one loop can deadlock. |
| `xtc_lwlock_t` | `xtc_lwlock.h` | A short read-mostly section that never parks while held: one compare-exchange uncontended.  No timeout, and readers can starve a writer.  Caller storage.  [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) |
| `xtc_lrlock_t` | `xtc_lrlock.h` | Wait-free reads of data you can keep two copies of; writers publish.  `xtc_alrlock_create` is the same lock.  [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) |
| `xtc_rcu_read_lock` | `xtc_rcu.h` | Readers that never block over a linked structure; writers retire old versions and epochs reclaim them.  [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) |
| `xtc_chash_t`, `xtc_cskip_t` | `xtc_chash.h`, `xtc_cskip.h` | A concurrent hash map or ordered map built on RCU: no lock to write.  [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}), [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) |
| `xtc_lockmgr_t` | `xtc_lockmgr.h` | Many named locks taken in an order you do not control (transactions): modes, lock vectors, deadlock detection with a victim.  [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) |
| `xtc_atomic_*` | `xtc_atomic.h` | One word, no lock.  [xtc_atomic(3)]({{ '/reference/api/xtc_atomic/' | relative_url }}) |

To signal rather than exclude: one edge, `xtc_notify_t`; a count,
`xtc_sem_t`; N parties, `xtc_barrier_t`; in-flight work to drain,
`xtc_gate_t`; cancellation, `xtc_abort_source_t`.  State owned by one
proc and reached only by messages needs no lock at all.

## Move data between workers

| Use | Header | When, and why not the others |
|---|---|---|
| `xtc_send`, `xtc_recv` | `xtc_proc.h` | Proc to proc: copied or moved (`xtc_send_owned`), selective receive, bounded mailbox.  The default.  [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) |
| `xtc_svr_call`, `xtc_svr_cast` | `xtc_svr.h` | Request/reply to a server proc, with a timeout and the server's death noticed at once.  [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) |
| `xtc_future_t` | `xtc_future.h` | One value, once, from one producer to one waiter; settable from any thread.  Not a proc when the work has no identity.  [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) |
| `xtc_chan_*_t` | `xtc_chan.h` | A typed queue between tasks with no proc: oneshot, mpsc, mpmc, watch, broadcast, demand.  A task registers a waker and parks itself; a coroutine or proc waits in the parking forms (2.9: `xtc_chan_mpsc_send`, `xtc_chan_mpmc_recv`, ...).  [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) |
| `xtc_pg_send` | `xtc_pg.h` | One message to every member of a named group (publish/subscribe).  [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) |
| `xtc_reg_put`, `xtc_reg_get` | `xtc_reg.h` | Find a proc by name instead of by pid.  [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) |
| `xtc_tnt_send` | `xtc_tnt.h` | Isolate to Isolate, up to 96 bytes, refused when full.  [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) |
| `xtc_xproc_send`, `xtc_xproc_parent_send` | `xtc_xproc.h` | To and from a child process, framed over a socket, optionally with an fd.  [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) |
| `xtc_stream_t`, `xtc_credit_t`, `xtc_pool_t` | `xtc_stream.h`, `xtc_credit.h`, `xtc_pool.h` | Pull-based streams, an in-flight window, a checkout pool. |

## Talk to the outside

| Page | Header | What |
|---|---|---|
| [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | `xtc_net.h` | TCP, UDP, and Unix sockets, framed messages, DNS (`xtc_dns_resolve`); a proc parks on partial I/O. |
| [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | `xtc_tls.h` | TLS over a socket or a custom transport, one of five backends ([TLS support]({{ '/reference/tls/' | relative_url }})). |
| [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | `xtc_aio.h` | File reads, writes, syncs, and metadata from a fiber, on io_uring or the offload pool. |
| [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | `xtc_fs.h` | Synchronous open, stat, rename, directory walks, directory watches. |
| [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | `xtc_bdev.h` | A raw block device, sector-aligned. |
| [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | `xtc_io.h` | The poller itself, for code that drives one by hand. |
| [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}), [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | `xtc_osproc.h`, `xtc_xproc.h` | Other programs; forked libxtc children. |

## Observe and tune

| Use | Header | What |
|---|---|---|
| `xtc_counter_create` and kin | `xtc_stats.h` | Counters, gauges, histograms, Prometheus text.  [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) |
| `xtc_tail_enable` | `xtc_tail.h` | A ring of individual scheduler events, dumped on demand.  [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) |
| `xtc_trace_enable` | `xtc_trace.h` | Causal message tracing.  [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) |
| `xtc_inspect_procs`, `xtc_proc_info` | `xtc_inspect.h` | Every proc and loop, live.  [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) |
| `xtc_dump`, `xtc_crash_handler_install` | `xtc_dump.h` | Runtime state on a crash or on request.  [xtc_dump(3)]({{ '/reference/api/xtc_dump/' | relative_url }}) |
| `xtc_runtime_tuning_check` | `xtc_stats.h` | Read-only host checks (power, kernel settings) at startup. |
| `xtc_loop_set_stall_budget` | `xtc_exec.h` | Report a fiber that holds its loop too long; off by default. |
| `xtc_log_write` | `xtc_log.h` | A ring-buffer logger.  [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) |
| USDT probes | none | Static probes for DTrace, bpftrace, perf, and SystemTap (`--enable-dtrace`).  [xtc_usdt(3)]({{ '/reference/api/xtc_usdt/' | relative_url }}) |
| `xtc_runtime_info` | `xtc_runtime.h` | What the process was given: loops, CPUs, memory.  [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) |

## Test

- [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}):
  a library configured `--with-io-backend=sim` installs
  as `libxtc-sim.a` (pkg-config `xtc-sim`).  Spawn the program's procs
  on an executor and call `xtc_sim_exec_run(exec, seed, steps)`: one
  thread, virtual time, and seeded scheduling and faults (disk, network
  partition and latency, crashes), the same run for the same seed.  A
  sim-reachable read of the real clock, the environment, or the raw
  thread id fails the run.
- Mark decision points with `XTC_SIM_BUGGIFY("name")` and plant a known
  bug behind `XTC_DST_BUG(n)` to measure how fast a seed sweep finds it;
  pin every seed that fails.
- [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}):
  named fault points a test attaches to in any build.
- [xtc_alloc_audit(3)]({{ '/reference/api/xtc_alloc_audit/' | relative_url }}):
  per-proc leak checks.

[Testing]({{ '/testing/' | relative_url }}) has a whole program run under
the simulator, and the [jobq example]({{ '/examples/jobq/' | relative_url }})
takes it all the way.

## The delivery contract

What a message send promises in this release:

- **Wake.**  A send that returns `XTC_OK` makes a parked receiver
  runnable, from any thread.  It does not run the receiver before the
  sender continues.
- **Order within a mailbox.**  `xtc_recv` takes messages in arrival
  order; `xtc_recv_match` takes the oldest that matches.
- **Order per pair.**  Two messages from one sender to one receiver
  arrive in the order sent, and a DOWN or link EXIT arrives after every
  message the dead proc sent the watcher.  A sender is a proc (wherever
  it runs, migrated or not) or a plain thread; a DOWN counts as sent by
  the proc that died, a reply by the server.  There is no order across
  senders.  The simulator keeps the same order: its network latency
  (`xtc_sim_net_latency_enable`) never moves a message past a later one
  of the same pair.  The full rule is in
  [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) under
  DELIVERY.
- **Loss.**  A message accepted with `XTC_OK` is delivered unless the
  receiver dies first; then it is freed, or its destructor runs
  (`xtc_send_owned_dtor`).
- **Backpressure.**  A mailbox is bounded (`mailbox_cap`, default 4096).
  A user send to a full mailbox returns `XTC_E_AGAIN`, and the sender
  must decide: retry, wait for room (`xtc_send_wait`,
  `xtc_send_notify`), or shed.

### Which messages a full mailbox can refuse

Every message has one of two admissions, chosen by what it is, never by
the call site.  An application's own traffic is refused at the
receiver's `mailbox_cap`; the sender decides what to do.  Every message
the library sends on its own account, for a receiver that must get it,
passes the cap, and its protocol bounds it instead.

| Message | Bound | Refused at the cap? |
|---|---|---|
| `xtc_send`, `xtc_send_owned`, `xtc_send_owned_dtor` | the sender's | yes, `XTC_E_AGAIN` |
| requests the library carries for a caller: `xtc_svr_call`, `xtc_svr_cast`, `xtc_fsm_call`, `xtc_fsm_cast`, `xtc_sup_add_child` | the caller's | yes, back to the caller |
| `xtc_pg_send` | the caller's | yes; a full member is skipped and not counted |
| frames an `xtc_xproc_send` relays | channel back-pressure | the relay waits for room |
| DOWN, link EXIT | one per link or monitor | never |
| ROOM notice | one per `xtc_send_notify` | never |
| start acknowledgement | one per start | never |
| `xtc_xproc` incarnation start (`notify_up`) | one per incarnation | never |
| `xtc_xproc` end notice (`xtc_xproc_notify_end`, `notify_end`) | one per child | never |
| svr, fsm, and add_child replies | one per call | never |
| drain request (`XTC_APP_SHUTDOWN_MSG`) | one per child per shutdown | never |
| svr, fsm, and sup stop kick | one per stop | never |
| registry reaper enrolment | one per monitored entry | never |

Only a dead receiver, or an allocation failure, loses a message the
library sends on its own account.  The full rule is in
[xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) under
ADMISSION.

`XTC_MSG_SYS` on a received message (`xtc_recv_match_info`'s `out_info`) means the
library sent it: a DOWN, a link EXIT, a ROOM, or a start
acknowledgement.

## Conventions

The rules every name follows.  The full list, for contributors, is
"API conventions" in the source tree's `AGENTS.md`; `make check`
checks the mechanical ones.

| Topic | Rule |
|---|---|
| Names | A function is `xtc_<handle>_<verb>`, where the handle is its first argument's type.  The Erlang verbs (`xtc_self`, `xtc_send`, `xtc_recv`, `xtc_link`, `xtc_monitor`, `xtc_exit_pid`, `xtc_yield`) and the process-global facilities are the exceptions.  A callback type is a typedef that ends in `_fn`.  A name that ends in `_timeout` takes a relative wait, and one that ends in `_deadline` an absolute time. |
| Lifecycle | create/destroy: the library allocates the handle.  init/fini: caller storage.  open/close: an external resource.  start: begin a proc-backed handle and return.  run: block the calling thread driving it.  stop: ask it to end, from any thread.  join: wait for it to end, then free it.  shutdown: stop taking new work.  detach: let go while it continues. |
| Options | A creation-time options struct is size-first and starts from its `XTC_*_INIT` macro; NULL means the defaults. |
| Waits | Every `int64_t timeout_ns` means the same: `XTC_FOREVER` (-1) waits until the event, `XTC_NOWAIT` (0) tries once and does not park, and a positive value is a relative wait in nanoseconds on `xtc_clock_mono`.  An absolute time is a parameter named `deadline_ns`, an `xtc_clock_mono` time, taken only by a function named `_deadline`; a negative one means no deadline. |
| Outcomes | A call that can fail returns `int`: `XTC_OK` (0) or a negative `XTC_E_*` code, and writes its out-parameters only on success.  A call added in 2.8 or later returns `XTC_E_TIMEDOUT` when its wait runs out and `XTC_E_CLOSED` when the object it uses was shut down; the older calls return `XTC_E_AGAIN` for a wait that runs out, each page says so, and `xtc_err_is_timeout` is true for both.  `XTC_E_STATE` means the wrong lifecycle state or calling context; `XTC_E_INVAL` a bad argument, and for the older proc calls also "not a proc".  An operating-system error the codes do not name is `XTC_E_SYS(errno)`, recovered with `xtc_err_errno`.  `xtc_strerror` names any of them. |
| Ownership | `_owned` means the library takes the buffer on `XTC_OK` and the caller keeps it on any error.  A returned pointer is borrowed unless the page says to free it with `xtc_free`. |
| Context | Every declaration carries one `@context` tag in the comment above it, and every man page lists its functions by tag in its CONTEXT section (the table below). |
| Stability | Every installed header is stable (no incompatible change within a major version) or experimental (may change in any minor release); see [ABI stability]({{ '/reference/abi-stability/' | relative_url }}). |

| Tag | Where the call may run |
|---|---|
| `ANY` | any thread, on or off a loop; does not wait long. |
| `THREAD` | blocks the calling OS thread; not from a fiber, where it would stall every other fiber on the loop. |
| `LOOP` | on the loop's own thread (its tasks, coroutines and procs, or the thread that will run it); does not park. |
| `FIBER` | parks the calling fiber (a coroutine or a proc); off a fiber it blocks the OS thread, unless its page says it refuses. |
| `PROC` | needs the calling proc's identity (mailbox, links, cancellation, recovery); off a proc it is refused (`XTC_E_INVAL` for the names before 2.3, `XTC_E_STATE` after) or does nothing, as its page says. |
| `HANDLER` | only inside the callback or handler its page names; must not park. |

## Every installed header

Tier S is stable, X experimental.

`xtc.h` includes `xtc_base.h` and every stable header; the experimental headers (tier X) are included only when the program defines `XTC_EXPERIMENTAL` before it, or by name.  Each module header still includes what it needs, so including one alone works.

| Header | Tier | Page | Purpose |
|---|---|---|---|
| `xtc.h` | S | none | the umbrella: `xtc_base.h` and every stable header |
| `xtc_base.h` | S | [xtc_free(3)]({{ '/reference/api/xtc_free/' | relative_url }}) | errors, version, allocation, clocks, environment, CPUs, and memory |
| `xtc_export.h` | S | none | the export and deprecation macros |
| `xtc_compiler.h` | S | [xtc_atomic(3)]({{ '/reference/api/xtc_atomic/' | relative_url }}) | compiler directives |
| `xtc_atomic.h` | S | [xtc_atomic(3)]({{ '/reference/api/xtc_atomic/' | relative_url }}) | atomics on plain storage |
| `xtc_runtime.h` | S | [xtc_runtime(3)]({{ '/reference/api/xtc_runtime/' | relative_url }}) | process-global knobs and the runtime summary |
| `xtc_io.h` | S | [xtc_io(3)]({{ '/reference/api/xtc_io/' | relative_url }}) | the I/O poller |
| `xtc_loop.h` | S | [xtc_loop(3)]({{ '/reference/api/xtc_loop/' | relative_url }}) | event loop, tasks, wakers, timers |
| `xtc_async.h` | S | [xtc_async(3)]({{ '/reference/api/xtc_async/' | relative_url }}) | coroutines and protothreads |
| `xtc_exec.h` | S | [xtc_exec(3)]({{ '/reference/api/xtc_exec/' | relative_url }}) | multi-loop executor, scheduling classes, stall watchdog |
| `xtc_sched.h` | X | [xtc_sched(3)]({{ '/reference/api/xtc_sched/' | relative_url }}) | lane scheduling policies |
| `xtc_preempt.h` | S | [xtc_preempt(3)]({{ '/reference/api/xtc_preempt/' | relative_url }}) | the cooperative preemption timer |
| `xtc_preempt_involuntary.h` | X | [xtc_preempt_involuntary(3)]({{ '/reference/api/xtc_preempt_involuntary/' | relative_url }}) | preemption from a signal |
| `xtc_proc.h` | S | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | procs, mailboxes, links, monitors |
| `xtc_recovery.h` | S | [xtc_proc(3)]({{ '/reference/api/xtc_proc/' | relative_url }}) | fault containment: the recovery frame, critical sections, at-exit hooks |
| `xtc_pdict.h` | S | [xtc_pdict(3)]({{ '/reference/api/xtc_pdict/' | relative_url }}) | per-proc dictionary |
| `xtc_sync.h` | S | [xtc_sync(3)]({{ '/reference/api/xtc_sync/' | relative_url }}) | notify, semaphore, mutex, reader-writer locks, barrier, gate, abort |
| `xtc_lwlock.h` | S | [xtc_lwlock(3)]({{ '/reference/api/xtc_lwlock/' | relative_url }}) | lightweight shared/exclusive lock |
| `xtc_lrlock.h` | S | [xtc_lrlock(3)]({{ '/reference/api/xtc_lrlock/' | relative_url }}) | left-right lock |
| `xtc_lockmgr.h` | S | [xtc_lockmgr(3)]({{ '/reference/api/xtc_lockmgr/' | relative_url }}) | lock manager with deadlock detection |
| `xtc_rcu.h` | S | [xtc_rcu(3)]({{ '/reference/api/xtc_rcu/' | relative_url }}) | read-copy-update |
| `xtc_chash.h` | S | [xtc_chash(3)]({{ '/reference/api/xtc_chash/' | relative_url }}) | concurrent hash map |
| `xtc_cskip.h` | S | [xtc_cskip(3)]({{ '/reference/api/xtc_cskip/' | relative_url }}) | concurrent ordered map |
| `xtc_chan.h` | S | [xtc_chan(3)]({{ '/reference/api/xtc_chan/' | relative_url }}) | channels |
| `xtc_future.h` | S | [xtc_future(3)]({{ '/reference/api/xtc_future/' | relative_url }}) | futures and promises |
| `xtc_dispatch.h` | S | [xtc_dispatch(3)]({{ '/reference/api/xtc_dispatch/' | relative_url }}) | work onto a loop from outside |
| `xtc_blocking.h` | S | [xtc_blocking(3)]({{ '/reference/api/xtc_blocking/' | relative_url }}) | the blocking pool |
| `xtc_par.h` | S | [xtc_par(3)]({{ '/reference/api/xtc_par/' | relative_url }}) | fork-join compute pool |
| `xtc_accel.h` | X | [xtc_accel(3)]({{ '/reference/api/xtc_accel/' | relative_url }}) | park on an accelerator fence |
| `xtc_batch.h` | X | [xtc_batch(3)]({{ '/reference/api/xtc_batch/' | relative_url }}) | continuous batching |
| `xtc_thread.h` | S | [xtc_thread(3)]({{ '/reference/api/xtc_thread/' | relative_url }}) | CPU topology, placement, plain-thread wait |
| `xtc_res.h` | S | [xtc_res(3)]({{ '/reference/api/xtc_res/' | relative_url }}) | resource caps |
| `xtc_mctx.h` | S | [xtc_mctx(3)]({{ '/reference/api/xtc_mctx/' | relative_url }}) | memory contexts |
| `xtc_slab.h` | S | [xtc_slab(3)]({{ '/reference/api/xtc_slab/' | relative_url }}) | slab allocator |
| `xtc_alloc_audit.h` | S | [xtc_alloc_audit(3)]({{ '/reference/api/xtc_alloc_audit/' | relative_url }}) | per-proc leak audit |
| `xtc_pkey.h` | X | [xtc_pkey(3)]({{ '/reference/api/xtc_pkey/' | relative_url }}) | memory protection keys |
| `xtc_prob.h` | S | [xtc_prob(3)]({{ '/reference/api/xtc_prob/' | relative_url }}) | Bloom filter, HyperLogLog |
| `xtc_orc.h` | S | [xtc_supervisor(3)]({{ '/reference/api/xtc_supervisor/' | relative_url }}) | supervisors |
| `xtc_svr.h` | S | [xtc_svr(3)]({{ '/reference/api/xtc_svr/' | relative_url }}) | request/reply server |
| `xtc_fsm.h` | S | [xtc_fsm(3)]({{ '/reference/api/xtc_fsm/' | relative_url }}) | state-machine proc |
| `xtc_app.h` | S | [xtc_app(3)]({{ '/reference/api/xtc_app/' | relative_url }}) | application container |
| `xtc_reg.h` | S | [xtc_reg(3)]({{ '/reference/api/xtc_reg/' | relative_url }}) | name registry |
| `xtc_pg.h` | S | [xtc_pg(3)]({{ '/reference/api/xtc_pg/' | relative_url }}) | process groups |
| `xtc_launch.h` | S | [xtc_launch(3)]({{ '/reference/api/xtc_launch/' | relative_url }}) | work under a deadline |
| `xtc_saga.h` | S | [xtc_saga(3)]({{ '/reference/api/xtc_saga/' | relative_url }}) | steps with compensation |
| `xtc_stream.h` | S | [xtc_stream(3)]({{ '/reference/api/xtc_stream/' | relative_url }}) | pull-based streams |
| `xtc_pool.h` | S | [xtc_pool(3)]({{ '/reference/api/xtc_pool/' | relative_url }}) | checkout pool |
| `xtc_credit.h` | S | [xtc_credit(3)]({{ '/reference/api/xtc_credit/' | relative_url }}) | in-flight window |
| `xtc_tnt.h` | X | [xtc_tnt(3)]({{ '/reference/api/xtc_tnt/' | relative_url }}) | stackless Isolates |
| `xtc_xproc.h` | S | [xtc_xproc(3)]({{ '/reference/api/xtc_xproc/' | relative_url }}) | forked libxtc children |
| `xtc_osproc.h` | S | [xtc_osproc(3)]({{ '/reference/api/xtc_osproc/' | relative_url }}) | other programs |
| `xtc_net.h` | S | [xtc_net(3)]({{ '/reference/api/xtc_net/' | relative_url }}) | sockets and DNS |
| `xtc_tls.h` | S | [xtc_tls(3)]({{ '/reference/api/xtc_tls/' | relative_url }}) | TLS |
| `xtc_aio.h` | S | [xtc_aio(3)]({{ '/reference/api/xtc_aio/' | relative_url }}) | file I/O from a fiber |
| `xtc_fs.h` | S | [xtc_fs(3)]({{ '/reference/api/xtc_fs/' | relative_url }}) | synchronous file system calls |
| `xtc_bdev.h` | S | [xtc_bdev(3)]({{ '/reference/api/xtc_bdev/' | relative_url }}) | block devices |
| `xtc_iosched.h` | X | [xtc_iosched(3)]({{ '/reference/api/xtc_iosched/' | relative_url }}) | adaptive write batching |
| `xtc_dio_sched.h` | X | [xtc_dio_sched(3)]({{ '/reference/api/xtc_dio_sched/' | relative_url }}) | self-tuning parameters |
| `xtc_cfg.h` | S | [xtc_cfg(3)]({{ '/reference/api/xtc_cfg/' | relative_url }}) | typed configuration registry |
| `xtc_log.h` | S | [xtc_log(3)]({{ '/reference/api/xtc_log/' | relative_url }}) | logger |
| `xtc_stats.h` | S | [xtc_stats(3)]({{ '/reference/api/xtc_stats/' | relative_url }}) | metrics, tuning check |
| `xtc_tail.h` | S | [xtc_tail(3)]({{ '/reference/api/xtc_tail/' | relative_url }}) | scheduler event ring |
| `xtc_trace.h` | S | [xtc_trace(3)]({{ '/reference/api/xtc_trace/' | relative_url }}) | causal tracing |
| `xtc_inspect.h` | S | [xtc_inspect(3)]({{ '/reference/api/xtc_inspect/' | relative_url }}) | live introspection |
| `xtc_dump.h` | S | [xtc_dump(3)]({{ '/reference/api/xtc_dump/' | relative_url }}) | crash dumps |
| `xtc_sim.h` | S | [xtc_sim(3)]({{ '/reference/api/xtc_sim/' | relative_url }}) | the deterministic simulator |
| `xtc_inject.h` | S | [xtc_inject(3)]({{ '/reference/api/xtc_inject/' | relative_url }}) | fault-injection points |
| `xtc_tailcall.h` | X | none | a must-tail-call marker for build checks |

`xtc_version.h` is generated by configure and holds the version macros
([xtc_version_string(3)]({{ '/reference/api/xtc_version_string/' | relative_url }})).
Today each module header includes what it needs, and `xtc.h` alone
declares only the base.
