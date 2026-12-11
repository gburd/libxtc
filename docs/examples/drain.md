---
title: drain (start, admit, drain)
parent: Examples
nav_order: 22
permalink: /examples/drain/
lede: >-
  A request service that starts only when it is ready and shuts down without dropping a request: the barrier, semaphore, gate, abort source, and thread reader/writer lock, each where a service needs it, with xtc_launch and xtc_dispatch.
---

1. TOC
{:toc}

---

Source:
[`examples/22_drain/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/22_drain)
(one file, about 630 lines of C).  `make check` builds and runs it and
compares its output with `expected.txt`.

## What it is

A small request service with two database connections, a config an
operator can reload, and an operator thread outside the runtime that
decides when to stop.  It answers ten scripted requests: quick lookups,
two long reports rendered page by page on the blocking pool, and a query
with a statement timeout.  The operator's shutdown command arrives after
the eighth request.  The program prints how each request ended and checks
that none was dropped.

| need | primitive ([`xtc_sync(3)`]({{ '/reference/api/xtc_sync/' | relative_url }})) |
|---|---|
| start only when the database and the config are ready | `xtc_barrier`, two procs and an OS thread as parties |
| at most two requests on the database | `xtc_sem` of two permits |
| know what is in flight, refuse new work, wait for the rest | `xtc_gate` |
| stop long work when the grace period runs out | `xtc_abort_source` and its tokens |
| bound a query | `xtc_launch` with a deadline |
| a config that plain threads read and rewrite | `xtc_thrd_rwlock` |
| counters shared by procs and pool threads | a recursive `xtc_amutex` |
| the operator thread waits for its cue | `xtc_notify` created with `spin_ns` 0 |
| run the shutdown on the loop from the operator thread | `xtc_dispatch` |
| every blocking call on one bounded pool, the operator thread's too | `xtc_runtime_set_blocking_threads`, `xtc_blocking_run_off_loop`, `xtc_blocking_shutdown` ([`xtc_blocking(3)`]({{ '/reference/api/xtc_blocking/' | relative_url }})) |

## The shutdown, step by step

The operator thread cannot shut the gate and wait for procs from its own
thread, so it hands the whole shutdown to the loop with `xtc_dispatch`
and waits for the returned future with `xtc_future_wait`, which works on
a plain thread.  On the loop, the shutdown:

1. shuts the gate (`xtc_gate_shutdown`), so every later admission fails
   and is answered "refused";
2. tells the acceptor to stop, which admits the two requests already
   waiting, and the gate refuses them;
3. drains with a grace period (`xtc_gate_drain(gate, 250 ms)`);
4. when the drain times out (`xtc_err_is_timeout`) with a report still
   rendering, reads `xtc_gate_count`, fires the abort source, and drains
   again.  The report checks its token before each page, sees the abort,
   and answers with a partial result and the reason.

The operator keeps a hard limit on the whole shutdown; past it,
`xtc_dispatch_cancel` cancels the dispatched work, and its future resolves
once, with `XTC_E_ABORTED`.  The program shows that path on a cache
warm-up the operator started at boot and cancels at shutdown.

## The shutdown record

When the drain is done the operator thread writes and fsyncs a record
for the next start to read.  The service's blocking calls all run on a
pool fixed at four threads, and the operator thread is not a fiber, so
it uses `xtc_blocking_run_off_loop`: the write runs on a pool thread and
the operator thread blocks until it is done (`xtc_blocking_run` from a
plain thread would run it on that thread instead).  After the loop has
returned and the operator thread is joined, `main` stops the pool with
`xtc_blocking_shutdown`, which joins its threads, so a leak checker or
an embedder that unloads the library finds none left running.

## Which lock where

The config is read by renderer threads of the blocking pool and rewritten
by the operator thread.  No fiber touches it, so `xtc_thrd_rwlock`, which
blocks the OS thread, is correct.  The counters are touched by procs on
the loop and by the renderer threads, so they need `xtc_amutex`, which
parks a fiber that contends and blocks a plain thread.  A lock that
blocks the thread on a loop would stall every fiber on it: on a loop, the
reader/writer lock to use is `xtc_arwlock`.

## What it checks

Every request is answered; the two after the command are refused; exactly
one report was stopped by the grace period, part way; the gate is empty
and both connections are back at the end; the warm-up was cancelled; no
page read half of a config reload; and the shutdown record was synced
and reads back.  The script is fixed, so the output
is the same on every run, idle or on a loaded host.
