---
title: quorum (futures on an executor)
parent: Examples
nav_order: 23
permalink: /examples/quorum/
lede: >-
  Quorum reads and writes over three replicas on an xtc_exec, each request a future: when_all with per-reply timeouts, when_any then a then step for a read with repair, and a long compute job that shares the loops through the yield budget and a scheduling class.
---

1. TOC
{:toc}

---

Source:
[`examples/23_quorum/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/23_quorum)
(one file, about 600 lines of C).  `make check` builds and runs it and
compares its output with `expected.txt`.

## What it is

Three replicas of a key-value store run on three loops of one executor,
one replica proc per loop, and a coordinator on the fourth loop serves a
script of reads and writes.  One replica answers after 20 ms on purpose;
another is told to go down for one write.  A checksum job with no park in
its inner loop runs beside them, as coroutines and as a proc in a
scheduling class.

## Requests as futures

The coordinator creates a promise/future pair for each request
([`xtc_future(3)`]({{ '/reference/api/xtc_future/' | relative_url }})),
sends the promise in the message, and composes the futures:

| operation | composition |
|---|---|
| write | `when_all` over the three acknowledgements, each through `with_timeout` |
| read | `when_any` for the first answer, `then` to ask all three versions, `map` to decode the value, a repair write to the replica behind |
| refusal | the replica calls `xtc_promise_destroy`; the future completes with `XTC_E_ABORTED` |
| waiting with other work to do | `xtc_future_ready` between steps, then `xtc_future_await` |

A reply message would have to be matched by hand for each of these.  A
future carries the result, the status, and the composition.

The callback given to `xtc_future_then` runs on the thread that completed
the source future: here, a replica's loop.  So it starts the next step
and returns that step's future; it does not wait.  The outer future
completes when the returned one does.

A write that timed out has still been delivered, and the slow replica
applies it later; the program checks that the write failed on its
timeout (`xtc_err_is_timeout`, true for the `XTC_E_AGAIN` a timed-out
future completes with) and that the replica applied it, and the README
says what a real store would do about it.

## Sharing the loops with compute

The checksum calls the yield check every 1024 words.  Each loop has a
200 us yield budget (`xtc_loop_set_yield_budget`), so the job gives its
loop back every quantum and the replicas keep answering on time.  On the
coordinator's loop the job runs as a proc in a scheduling class with 100
shares (`xtc_exec_class_create`), a tenth of the default lane, so the
coordinator runs first whenever both are runnable.  The executor also
sets steal backoff, a preemption tick, and a stall callback; the README
gives the reason for each.

## What it checks

The late write landed on the slow replica; the replica that was down was
repaired by the read; the three checksums agree; the job yielded on its
budget; the class ran and accrued virtual time; the executor's policies
read back; no run went over the stall budget; and a plain task saw its
shard index and the shard count.
