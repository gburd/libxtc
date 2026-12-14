---
title: logship (the six channel kinds)
parent: Examples
nav_order: 21
permalink: /examples/logship/
lede: >-
  A log shipper with one channel per hop, each of a different kind: where mpsc, mpmc, watch, broadcast, demand, and oneshot channels belong in a real program, and when to use a channel instead of a process mailbox.
---

1. TOC
{:toc}

---

Source:
[`examples/21_logship/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/21_logship)
(one file, about 640 lines of C).  `make check` builds and runs it and
compares its output with `expected.txt`.

## What it is

Three request handlers write log records.  A shipper forwards them to a
slow collector (the sink, standing in for a remote log service).  ERROR
records also raise an alert, which an on-call pager and a dashboard both
receive, and the first error turns on DEBUG logging for a while so the
records around an incident carry more detail.  Each hop is an
[`xtc_chan`]({{ '/reference/api/xtc_chan/' | relative_url }}), and each
hop uses a different kind:

| hop | kind | why this kind |
|---|---|---|
| handlers to shipper | mpsc | many writers, one reader, FIFO; the reader parks on its waker |
| free record buffers | mpmc | a pool: the handlers take, the sink gives back |
| current log level | watch | a reader wants the latest value, never the history |
| alerts to pager and dashboard | broadcast | every subscriber sees every alert; a slow one is told what it missed |
| shipper to sink | demand | the sink grants credit and the shipper sends only against it |
| sink to reporter | oneshot | exactly one final report |

The request handlers are coroutines (`xtc_coro_spawn`) that wait in the
channel calls: `xtc_chan_mpmc_recv` for a buffer and `xtc_chan_mpsc_send`
for room in the queue, each with `XTC_FOREVER`, park the handler until
the buffer or the room is there (2.9).  The other stages are plain tasks
(`xtc_task_spawn`): step functions that return `XTC_TASK_DONE`,
`XTC_TASK_RESCHED`, or `XTC_TASK_PENDING`.  A task that finds its channel
empty registers its waker on the channel and returns PENDING; the next
send runs it again.

## Channels or mailboxes

A process (`xtc_proc`) has a mailbox, a pid, links and monitors, and a
stack of its own, so it can block in `xtc_recv` like straight-line code.
A task has none of these and costs less.  Use processes for the parts of a
program that are supervised, addressed by name or pid, or restarted on
their own.  Use channels inside one component whose stages are created
and torn down together, where you want a bound on each hop and a choice of
semantics per hop.  The channels are safe across threads, so the same
stages work when the handlers run on other loops of an `xtc_exec`.

## How the kinds differ

**Bounded queue against granted credit.**  The mpsc queue's bound is the
channel's: a handler whose `xtc_chan_mpsc_try_send` returns `XTC_E_AGAIN`
waits for room in `xtc_chan_mpsc_send`.  The demand channel's bound is the consumer's: the
sink calls `xtc_chan_demand_ask` to keep six records of credit
outstanding, and `xtc_chan_demand_send` succeeds only against it.  A sink
having a slow minute asks for less, and the shipper slows without either
side sizing a buffer for the worst case.  The shipper's one waker is
registered on both of its channels, so either a record arriving or credit
granted brings it back.

**History or the latest value.**  The watch channel keeps one value; a
handler reads the log level before formatting a record and drops it at the
source.  A broadcast channel keeps the last eight alerts for every
subscriber, each with its own cursor.  The pager, woken by its
subscription's waker (`xtc_chan_broadcast_recv_set_waker`) on each alert,
reads all of them; the dashboard samples on a timer,
falls behind during an outage, and `xtc_chan_broadcast_recv` reports how
many it lost instead of making the shipper wait.

**Closing.**  The last handler calls `xtc_chan_mpsc_shutdown`; the shipper
drains, gets `XTC_E_INVAL`, and passes the close on with
`xtc_chan_demand_shutdown`.  The sink drains and sends one report with
`xtc_chan_oneshot_send`.  The buffer pool is an mpmc channel holding
pointers to fourteen preallocated buffers; after the run, closing it and
draining it proves every buffer came back.

## What it checks

Every record produced is either dropped at the source or indexed at the
sink; each handler's records arrive in the order written; every alert was
paged; the dashboard saw or counted every alert; the queue never exceeded
its bound; and every record buffer is back in the pool.  The run is on one
loop with no real I/O, so the output, including how often each kind of
backpressure applied, is the same every time.

## A loop defect it found

Writing this example found a libxtc bug: a plain task woken early from
`xtc_task_park_on_timer` (here, the dashboard, woken at shutdown) kept its
timer after it finished, so the loop waited a second for it, and the timer
would have woken whichever task got the struct next.  It is fixed on main;
see [Known issues]({{ '/reference/known-issues/' | relative_url }}).
