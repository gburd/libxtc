---
title: compute (placing work next to a loop)
parent: Examples
nav_order: 36
permalink: /examples/compute/
lede: >-
  Where CPU and device work runs next to a server's loop, how the loop waits for it, how an inference-style scheduler admits it to a fixed device budget, and how to test all of it under the simulator.
---

1. TOC
{:toc}

---

Source:
[`examples/36_compute/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/36_compute).

## What it is

A loop runs many fibers on one thread, so a fiber that computes for
milliseconds holds all of them up.  Three programs: `offload.c` places
one workload five ways and gives its file reads loops with a policy
each, `batch.c` admits requests to a fixed device budget from another
loop, and `dst.c` tests a service with a real compute thread under the
simulator.  `make check` runs all three.

## Placing the work: offload.c

| Placement | Calls | Choose it when |
|---|---|---|
| On the loop, yielding on ticks | `xtc_preempt_arm`, `_tick_pending`, `_ticks`, `_disarm` | the work is yours to edit and short enough to share the core |
| On the loop, never yielding | `XTC_PREEMPTIBLE`, `xtc_preempt_region_add`, `xtc_runtime_set_preempt_involuntary` | the inner loop is not yours, on Linux x86-64 or aarch64 |
| On a pinned thread, behind a fence | `xtc_topology`, `xtc_thread_set_cpus`, `xtc_thread_set_qos`, `xtc_thrd_wait`, `xtc_accel_wait_fence` | the work needs its own core and the loop must not hold a thread waiting |
| On the blocking pool | `xtc_accel_run_blocking` | a library offers only a blocking call |
| On a device | `xtc_accel_probe` | a GPU or NPU is present; it completes through the same fence wait |
| File reads on loops of their own | `xtc_loop_set_aio_offload`, `xtc_loop_set_iowq_workers`, `xtc_loop_get_aio_offload`, `xtc_loop_get_iowq_workers` | cold buffered reads would stall a loop on io_uring (pool), or large cached reads want their own io-wq cap |

The involuntary row needs the function marked: without the mark, in a
statically linked binary, the loop is never preempted.

The file-read row is a policy per loop, set through
`xtc_exec_loop(exec, i)` before `xtc_exec_run`: the cold-read loop takes
the blocking pool, the hot-read loop keeps the native engine with a cap
of its own on io-wq workers, and the front loop keeps the defaults.
Only the program knows whether its file is cold, which is why the
library leaves it to a knob.

## Admitting it to a budget: batch.c

Two device groups of 8 units on their own loops; a front-end loop hands
requests in across loops (`xtc_batch_post`) to the group a router
picks by key.  A charge that outgrows the budget preempts the youngest
member, which starts over: the oldest requests keep running, as in
vLLM.  The front end changes running requests from its own loop (an
all-or-nothing `xtc_batch_post_change`, `_post_preempt`, `_post_recharge`,
`_post_cancel`, `_post_resume`), and each loop runs an `xtc_sched` policy
that prefers ready batch lanes.  It needs `--enable-sched-policy`.

## Testing it: dst.c

A real compute thread is outside a simulation.
`xtc_sim_external_begin` fixes when its completion is delivered, at a
seeded virtual time, and the thread calls `xtc_sim_external_complete`;
a simulated device's fence is a pipe made ready with
`xtc_sim_fd_ready_at`.  A nemesis cuts the network between two loops
for a seeded window.  Each seed runs twice and must replay, and a
planted bug that drops the device queue's ordering fails at seed 1.
