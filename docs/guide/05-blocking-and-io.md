---
title: Blocking work and I/O
parent: Guide
nav_order: 5
permalink: /guide/05-blocking-and-io/
lede: >-
  Files, sockets, timers, and blocking C libraries -- without ever stalling the loop.
---
1. TOC
{:toc}

---

The event loop's one rule is: **never block the thread that runs it.**
A fiber that calls a slow synchronous function -- `read()` on a cold
file, a CPU-bound compression pass, a legacy C library that does its own
blocking I/O -- stalls *every other fiber* on that loop until it
returns. This chapter is about the three ways libxtc lets you do slow
work without breaking that rule.

## 1. Suspending I/O the loop already understands

For sockets and timers, libxtc suspends the fiber and lets the OS poller
wake it. You do not manage readiness yourself:

- **Timers:** `xtc_proc_sleep(ns)` parks the fiber; the loop wakes it
  when the timer fires (see [chapter 2]({{ '/guide/02-fibers-and-the-loop/' | relative_url }})).
- **Sockets:** the `xtc_net_*` API
  ([`xtc_net(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_net.3))
  does non-blocking connect / accept / read / write and suspends the
  fiber until the socket is ready, driven by io_uring / epoll / kqueue /
  IOCP under the hood.
- **Arbitrary fds:** `xtc_proc_wait_fd(fd, events, timeout, &revents)`
  parks the fiber until `fd` is readable/writable -- the building block
  for wrapping any fd-based protocol.

## 2. Async file I/O

File reads and writes do not have a clean readiness model on every OS,
so libxtc presents one portable async file API, `xtc_aio_*`
([`xtc_aio(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_aio.3)):
`xtc_aio_pread`, `xtc_aio_pwrite`, `xtc_aio_fsync`, `xtc_aio_fdatasync`.
Where the platform has a native completion mechanism (io_uring on Linux,
IOCP on Windows, kqueue AIO on FreeBSD and DragonFly, event-port AIO on illumos) the
operation completes with **zero extra threads**. Everywhere else it
transparently falls back to the blocking pool (below) -- so you write
storage code once, as if async file I/O is always available, and it is
always correct.

The names around the data park the fiber the same way (2.4):
`xtc_aio_open_fd`, `xtc_aio_stat`, `xtc_aio_rename`, `xtc_aio_unlink` and
`xtc_aio_dir_read`. On io_uring the first four are native
(`IORING_OP_OPENAT`, `STATX`, `RENAMEAT`, `UNLINKAT`); the directory read,
and every op on the other backends, runs on the blocking pool. An open
never blocks in the open itself, so a FIFO with no writer cannot hold the
pool. The checkpoint pattern -- write a temporary, fsync it, rename it into
place, fsync the directory -- is then one fiber that never stalls its
loop, and the simulator can crash it at any point (`xtc_sim_io_ns_crash`).

To notice another process's changes to a shared directory,
`xtc_fs_watch_open` and `xtc_fs_watch_wait` park the fiber until something
in the directory changed (inotify on Linux, kqueue on the BSDs and macOS, a
100 ms poll elsewhere). Every change since the last wait is one wake, so
rescan after each; a removed directory gives `XTC_E_NOTFOUND`.

## 3. The blocking pool: escaping to a thread, on purpose

When you must call something that will block and has no async form -- a
third-party library, a CPU-bound kernel -- hand it to the **blocking
pool** with `xtc_blocking_run(fn, arg, &result)`
([`xtc_blocking(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_blocking.3)).
libxtc runs `fn(arg)` on a dedicated worker thread, **suspends the
calling fiber** (so the loop keeps serving everyone else), and resumes
the fiber with the result when the worker finishes. The blocking is real
-- but it happens on a pool thread, not the loop thread.

<!-- fragment -->
```c
/* inside a fiber: compute a slow hash without stalling the loop */
int result;
xtc_blocking_run(hash_a_big_buffer, buf, &result);
/* the fiber resumes here once the pool thread is done */
```

{: .rationale }
> **Why an explicit pool call instead of auto-detecting blocking?** A
> library cannot know which of your function calls will block. Making
> the escape hatch *explicit* means the one place a thread hop happens
> is visible in the code and in a profile -- you can see, and budget,
> every departure from the single-threaded model. It is the same
> philosophy as `unsafe` in Rust: not forbidden, but marked.

## 4. Attached compute: GPUs and NPUs

An accelerator -- a GPU, or an NPU (the neural/vision engine on a
modern laptop or server) -- is, from the loop's point of view, just
another async device: you submit opaque work, it runs on a coprocessor,
and it signals completion through a **fence**. On Linux a fence is a
pollable file descriptor (a `sync_file` / dma-fence), which is exactly
the kind of readiness event the loop already waits on for sockets. So
libxtc parks a fiber on a GPU/NPU completion the same way it parks one
on a socket read
([`xtc_accel(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_accel.3)):

<!-- fragment -->
```c
/* inside a fiber: the consumer's runtime submitted work and gave us a
 * completion fence fd; park until the device is done -- no OS thread
 * held while we wait. */
int fence_fd = submit_inference(model, input);   /* your runtime */
if (xtc_accel_wait_fence(fence_fd, -1) == XTC_OK)
	use_result();
```

`xtc_accel_probe` enumerates the GPUs and NPUs present; GPU and NPU are
the **same abstraction** here (both DRM devices whose completions are
the same kind of fence fd), so one API covers both and the device kind
is just a tag. For a runtime that only offers a blocking
submit-and-wait, `xtc_accel_run_blocking` routes it through the pool
above instead.

{: .rationale }
> **The abstraction stops at the fence.** libxtc links no GPU/NPU
> runtime -- not Level Zero, CUDA, Vulkan, or OpenVINO -- and owns no
> tensors, no device memory, no model format. Your code (or the vendor
> runtime it links) submits the work and produces the fence;
> libxtc's job is only to park a fiber on that fence and wake it. Under
> the [simulator]({{ '/testing/' | relative_url }}) the same fence path
> runs: a simulated device hands out an fd it owns and makes it ready at
> a seeded virtual time with `xtc_sim_fd_ready_at` (`xtc_sim(3)`).
> That boundary is what keeps this a concurrency primitive rather than
> a compute-runtime shim. Built on Linux (where the DRM uapi header is
> present), FreeBSD and illumos (auto-detected; `--without-accel` to
> force off).

On FreeBSD a DRM `sync_file` works as on Linux, through kqueue. On
illumos the solnix DRM ports report a `sync_file` ready before its
fence signals, and the fd looks like any other character device, so
`xtc_accel_wait_fence` waits only on an eventfd or an fd that is not a
character device (a pipe or socket, for example) there and refuses any
other character device with `XTC_E_NOSYS`; wait for a
DRM fence with `xtc_accel_run_blocking` and `DRM_IOCTL_SYNCOBJ_WAIT`
instead (see the CAVEATS in `xtc_accel(3)` and the
[known issues]({{ '/reference/known-issues/' | relative_url }})).

## Scaling across cores: the executor

One loop uses one core. To use all of them, run an **executor** -- N
loops, one per core, with work-stealing between them
([`xtc_exec(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_exec.3)).
A process spawned on a busy loop can be stolen and run on an idle one;
messages and completions cross loops safely. Your process code does not
change -- it is still spawn / send / recv -- it just runs on more cores.

{: .not_chosen }
> **A thread pool per subsystem.** The mainstream C server design gives
> each subsystem its own thread pool and synchronizes with locks and
> queues between them. It works, but the thread count grows with the
> number of subsystems, context switches dominate under load, and the
> lock graph becomes the system's hardest correctness problem. The
> executor model uses one thread per core regardless of how many
> subsystems you have; concurrency comes from fibers, not threads, and
> the only threads are the N loop threads plus the blocking pool. Fewer
> threads, no cross-subsystem lock graph.

## One computation across cores: the fork-join pool

The executor scales *independent* work. A single computation that must
finish before the caller goes on (a matmul's rows, a set of attention
heads, a million-element pass) wants the opposite shape: split it, run
the pieces at once, and return when the last one is done. That is
`xtc_par` (2.4,
[`xtc_par(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_par.3)):
`n_workers` participants, of which the thread that calls `xtc_par_run`
is worker 0 and the pool owns the other `n_workers - 1`. Worker `w`
gets the same slice every dispatch, so per-worker scratch indexed by `w`
needs no lock; two calls with one worker index never overlap.

{% include snippet.html file="28_par_sum.c" region="full" %}

It prints:

{% include output.html file="28_par_sum.out" %}

It is built for dispatches of a few microseconds, where starting the
workers and noticing the last one finishing are the whole cost. Between
dispatches a pool thread polls for `spin_ns` (100 us by default) before
it sleeps, and the join waits only for the workers that took part: one
that has not woken when the work runs out is not waited for, and the
others steal its chunks. So a worker whose core another process holds
costs its share of the step, not the step.

**`xtc_par_run` blocks its caller**, which is the one sharp edge: on a
loop thread it stalls every fiber of that loop for the dispatch, and
`xtc_par_stat` counts those dispatches as `loop_dispatches`. Dispatch
from a plain thread, or accept the stall deliberately. One dispatch at a
time per pool; a second while one runs is `XTC_E_STATE`. Under the
simulator there are no threads at all: the caller steps itself and
`n_workers - 1` virtual workers through the same join, claim and steal
code in an order drawn from the seed, so a DST test of your partitioning
replays.

To decide where the workers run, `xtc_topology` describes the usable
CPUs (`core`, `package`, `l2`, `l3`, `node`, and a `capacity` and
`perf_class` for a big.LITTLE host), and `opts.cpus` pins each pool
thread to one; `xtc_thread_set_cpus` does the same for any thread the
caller owns ([`xtc_thread(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_thread.3)).
A topology call costs milliseconds and its answer can change under CPU
hotplug, so make it at start-up and cache it. Neither is available
everywhere: `xtc_topology` is `XTC_E_NOSYS` on macOS, which exposes no
per-CPU topology, and `xtc_thread_set_cpus` is `XTC_E_NOSYS` where the
platform has no hard affinity (macOS) or takes only one CPU (illumos).

## The other direction: bridging INTO the runtime

The blocking pool sends work *out* of a loop. Sometimes you need the
inverse: something *outside* the runtime -- a C library's completion
callback, a signal handler's follow-up, an embedder's own I/O thread --
needs to run an effect *on* a loop and get its result back. That is the
**dispatcher**
([`xtc_dispatch(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_dispatch.3)),
libxtc's answer to Cats Effect's `Dispatcher`.

`xtc_dispatch(loop, fn, arg, &fut, &handle)` spawns a fiber on `loop`
that runs `fn(arg)`, and hands back a future for the result plus an
optional cancel handle. It is safe to call from **any** OS thread,
including one libxtc knows nothing about -- the effect body itself:

{% include snippet.html file="09_dispatch.c" region="effect" %}

and the submit-and-await, from a foreign thread:

{% include snippet.html file="09_dispatch.c" region="submit" %}

The future always resolves **exactly once**: with `fn`'s value on a
normal return, or `XTC_E_ABORTED` if you `xtc_dispatch_cancel` the
handle or the fiber crashes -- never lost, never doubled, never a hang.
Cancellation is cooperative and composes with
[`xtc_uncancelable(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_scope.3)
and
[`xtc_scope(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_scope.3),
so a resource acquired under a scope is still released on the
cancellation path.

{: .rationale }
> **Why a blessed one-call front door?** Nothing here is new machinery:
> a cross-thread `xtc_proc_spawn` already posts to the target loop's
> MPSC inbox and pings its poller, and `xtc_promise_set` is already safe
> from any thread. Consumers kept re-assembling exactly that pair by
> hand at every callback boundary. `xtc_dispatch` is that composition,
> packaged with the cancellation core so the common bridge is one call
> that falls into the pit of success.

The embedder's thread sometimes has to wait, too, on a mix of its own
fds and a signal from a fiber. On a fiber that is `xtc_proc_wait_fd` and
`xtc_notify_wait`, but a plain thread cannot use the loop's poller.
`xtc_thrd_wait(items, n, timeout_ns, &ready)` (2.4) is the plain-thread
form: a vector of `XTC_WAIT_FD` and `XTC_WAIT_NOTIFY` items, and it
returns when one of them fires, so a device worker waits on its own
descriptor and on `xtc_notify_signal` from a fiber in one call instead
of a poll loop with a self-pipe. Each signal goes to one waiter, a
parked fiber before a waiting thread. It refuses from a fiber
(`XTC_E_STATE`), and the timeout is real time even while a simulation
runs on another thread.

## Determinism: testing the whole thing

Because all concurrency flows through the loop, libxtc can replace the
real scheduler and I/O with a **deterministic simulation** driven by a
seed -- the FoundationDB / TigerBeetle approach. The same process code
runs, but scheduling, timers, message ordering, and injected faults
(partitions, latency, disk errors, crashes) are reproducible from the
seed. This is how libxtc finds concurrency bugs before they ship; see
the `test/sim/` suite and the deterministic-testing notes.

## What you have learned

- Never block the loop thread; suspend instead.
- Sockets/timers/fds suspend via the OS poller; files and path
  operations via `xtc_aio_*`; everything else via the explicit
  `xtc_blocking_run` pool.
- The executor scales the same process code across cores with
  work-stealing; `xtc_par` splits one computation across them and joins.
- Deterministic simulation replays the whole concurrent system from a
  seed.

That completes the guide. For the mental-model shift from
threads-and-locks thinking, read
[Thinking in libxtc]({{ '/guide/transitioning/' | relative_url }}); to see it all assembled into real
programs, read the [Examples]({{ '/examples/' | relative_url }}).

---

&larr; [Links, monitors, and supervisors]({{ '/guide/04-supervision/' | relative_url }}) &middot;
Next: [Resource limits]({{ '/guide/06-resource-limits/' | relative_url }}) &rarr;
