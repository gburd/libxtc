---
title: Examples
nav_order: 6
has_children: true
permalink: /examples/
lede: >-
  Complete, buildable programs -- each explained, with the software that inspired it, how it differs, and what libxtc made easy or hard.
---

1. TOC
{:toc}

---

The [`examples/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main)
directory ships complete, buildable programs. The small ones isolate a
single idea; the large ones are real servers modelled on well-known
systems -- Redis, SQLite, Kafka, Seastar/Tina, PostgreSQL -- rebuilt on
libxtc. Each server has its own page below covering **the software that
inspired it**, how the libxtc version is **similar and different**, **how
it works**, and the **advantages and challenges** of building it on
libxtc.  The standalone teaching examples (01 to 04, 10, 15, and 17 to
19), 16 l2book, 20 jobq, and 21 to 32 are built **and run** by `make check` itself
(12 to 14 too, in a `--enable-sched-policy` build), and the larger
systems (05 rexis, 06 sqlxtc, 07 kaka, 11 lorb) are built and exercised
by the CI `examples` job -- so none of it rots.
(08 tnt binds a fixed TCP port, so `make check` builds it and checks its
`--help` but does not serve with it; see its target comment in
`dist/Makefile.in`.)

Build them against a configured tree:

```sh
cd build && make examples      # small ones -> ./01_hello, ./02_pingpong, ...
# the larger examples build in their own directories, e.g.
cd examples/05_rexis && make XTC_BUILD=../../build
```

## The server examples

| Example | Modelled on | What it shows |
|---|---|---|
| [rexis]({{ '/examples/rexis/' | relative_url }}) | Redis / Valkey | A drop-in RESP server with hard resource budgets; connection-per-process. |
| [sqlxtc]({{ '/examples/sqlxtc/' | relative_url }}) | SQLite | A from-scratch SQL engine: parser, vectorized executor, B-link/buffer-pool/WAL storage. |
| [kaka]({{ '/examples/kaka/' | relative_url }}) | Apache Kafka / Redpanda | A partitioned append-only log broker with TCP backpressure (one request in flight per connection). |
| [tnt]({{ '/examples/tnt/' | relative_url }}) | Seastar / Tina | The stackless Isolate layer -- the deliberate alternative to fibers. |
| [pgmock]({{ '/examples/pgmock/' | relative_url }}) | PostgreSQL | A mock PG backend proving the no-fork runtime seam, with zero PG source. |

[rexis vs DragonFly and Valkey]({{ '/examples/rexis-vs-dragonfly/' | relative_url }})
compares rexis with a shard-per-thread server and a single-executor one,
measured on the same host, and sketches the shard-per-loop shape on
libxtc.

## The teaching programs (01--04)

These four are small and map directly onto the [Guide]({{ '/guide/' | relative_url }})
chapters; read them side by side.

### 01_hello_async -- the core contract

A ~30-line program that spawns one coroutine, yields once, and awaits
the result. It exists to prove the async/await contract end to end and
to be the first thing a newcomer reads. It is the basis of
[Getting started]({{ '/guide/01-getting-started/' | relative_url }}).
Source:
[`examples/01_hello_async.c`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/01_hello_async.c).

### 02_proc_pingpong -- message passing

Two processes bounce a counter back and forth. It shows that the
`xtc_send` / `xtc_recv` surface is enough to build request/reply RPC,
and it establishes the idiom of encoding the reply-to pid in the payload
(libxtc deliberately does not attach an implicit sender --
[why]({{ '/guide/03-processes-and-messages/' | relative_url }})). Source:
[`examples/02_proc_pingpong.c`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/02_proc_pingpong.c).

### 03_supervised_app -- an OTP application

An `xtc_app` with a root supervisor (`one_for_all`), two workers, and an
external watcher that can request an orderly shutdown. It demonstrates
that the supervisor stack composes: the app owns the loop, registry, and
root supervisor; the supervisor owns children with a restart policy.
This is the skeleton of a real service. Source:
[`examples/03_supervised_app.c`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/03_supervised_app.c).

### 04_lockmgr_demo -- deadlock detection

Two transactions deadlock on a heavyweight lock manager, six times over;
the detector finds the circular wait and aborts the transaction a custom
victim picker chooses (a card from a shuffled, randomly seeded deck), so
the victim differs from run to run.  A separate `xtc_proc` deals cards
for the quicksort that follows.  It is the
counterpoint to the process model: when you *do* want shared,
lock-ordered state, [the lock manager]({{ '/reference/locks/' | relative_url }})
provides it -- with deadlock detection, which hand-rolled
`pthread_mutex` ordering does not. Source:
[`examples/04_lockmgr_demo.c`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/04_lockmgr_demo.c).

## Continuous batching

[12_continuous_batching]({{ '/examples/continuous-batching/' | relative_url }})
compares static cohorts with continuous refill using the same numerical
vector kernel. Two groups share a loop with a heartbeat; the self-test
checks exact results, bounded admission, cancellation, BLOCKED/resume, and
late-short completion order under both scheduling policies. It requires
`--enable-sched-policy`; in an enabled build, root `make check` and the
CI `sched-policy` job run its self-test.

## Finding a lock convoy and a lost reply with probes

`examples/15_usdt/convoy.c` is buggy on purpose. In `convoy` mode eight fibers
sleep while holding one `xtc_amutex`; `fixed` does the same work with the sleep
outside the lock; `lostwake` has a server that drops one reply in ten. Each
mode exits 0 and differs only in how long it takes, which is the kind of bug a
tracer finds and a debugger does not. The
[tracing guide]({{ '/guide/12-tracing/' | relative_url }}) runs
`tools/dtrace/xtc_lock_contention.d` and `xtc_park_latency.d` against it.
Source:
[`examples/15_usdt/convoy.c`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/15_usdt/convoy.c).

## Concurrency patterns in small services (17--19)

[Three small services]({{ '/examples/patterns/' | relative_url }}) put
building blocks no large example uses to work:
`17_checkout` runs each order as an `xtc_saga` over connections from an
`xtc_pool`, with the request context in the process dictionary
(`xtc_pdict`); `18_clickstream` counts distinct users across four front
ends with `xtc_stream` pipelines, a Bloom filter that drops redelivered
log lines, and HyperLogLog sketches merged at the end; `19_edgeacl` serves
an IP access table from an `xtc_cskip` read under RCU on four loops while a
feed rewrites it, with per-session `xtc_cfg` settings.  Each prints
deterministic output that `make check` compares with a recorded copy.

## Simulation testing your own program (20)

[20_jobq]({{ '/examples/jobq/' | relative_url }}) is a job queue with
leases and fencing tokens, plus the deterministic simulation test that
hunts its bugs, built on the installed `xtc_sim.h` alone.  The same
service runs on real threads and under the simulator.  The harness draws
a fault mix per seed, runs a nemesis that kills processes and cuts loops
off the network, checks the service's invariants at quiescence, and runs
every seed twice to prove the replay.  Three planted bugs are each caught
within seven seeds.  It is the template for testing your own program the
way libxtc tests itself.

## Messaging and concurrency (21--24)

<!-- p174 ex-msg -->
[21_logship]({{ '/examples/logship/' | relative_url }}) ships the logs of
three request handlers to a slow collector with one channel per hop, each
of a different kind: an mpsc queue to the shipper, an mpmc free list of
record buffers, a watch for the log level, a broadcast for alerts to a
pager and a dashboard that is told what it missed, a demand channel whose
credit paces the shipper, and a oneshot for the final report.  Its README
says when to choose a channel over a process mailbox.

[22_drain]({{ '/examples/drain/' | relative_url }}) runs a request service
from start to a clean shutdown: a barrier whose parties are procs and an
OS thread, a semaphore of database connections, a gate that refuses new
requests and drains the rest, an abort source that stops long work when
the grace period runs out, `xtc_launch` for a statement timeout, and
`xtc_dispatch` to run the shutdown on the loop from an operator thread.

[23_quorum]({{ '/examples/quorum/' | relative_url }}) runs three
replicas on the loops of an executor and composes every request as a
future: `when_all` with per-reply timeouts for a write, `when_any` then a
`then` step for a read with read repair, `map` to decode, and a destroyed
promise for a replica that refuses.  A compute job shares the loops
through the yield budget and a scheduling class.

[24_sessions]({{ '/examples/sessions/' | relative_url }}) runs a session
server's processes from birth to a stuck one: sessions spawned linked to a
listener that traps exits, request and reply under a monitor with a
receive mark, a correlated fan-out, waiting for room in a full mailbox, a
contained crash whose socket, lock, and memory the recovery registry
releases, and a masked session stopped with `xtc_exit_pid_timeout`.

## Storage and memory (25--28)

[25_pageio]({{ '/examples/pageio/' | relative_url }}) is the I/O layer
under a buffer pool: a direct-I/O page file, a write-behind queue
(`xtc_iosched`), scans whose read depth an `xtc_dio_sched` tuner sizes,
one vectored read into scattered frames, and a backup image written
through `xtc_bdev`.
[26_spool]({{ '/examples/spool/' | relative_url }}) is a durable spool in
the maildir layout: deliveries that survive a crash (write, sync, rename,
sync the directory), a consumer that wakes on an `xtc_fs_watch`, and the
`XTC_FS_NOFOLLOW` checks that keep a planted symlink out, all with the
`xtc_aio` namespace calls so only the fiber waits.
[27_tenants]({{ '/examples/tenants/' | relative_url }}) keeps every byte
of a multi-tenant service accounted for: a memory context per request
under a per-tenant `xtc_res` budget, a session table of slab offsets, a
shared rollup in an arena group discarded wholesale when a worker
wedges, API keys behind a memory-protection key, and the allocation
auditor checking every request process for leaks.
[28_inventory]({{ '/examples/inventory/' | relative_url }}) gives each
kind of data in a small store the concurrency control that fits it: a
lock manager for stock transactions (all-or-none requests, an upgrade
under a deadline, a detected deadlock and its retry, a failed client
cleaned up), left-right locks for prices, a lightweight lock for the
counters, and two RCU domains that reclaim independently.

## Network and processes (29--32)

Four programs give every network and process call a use.
[29_tlsfront]({{ '/examples/tlsfront/' | relative_url }}) is a TLS front
end: tenants by SNI, client certificates, ALPN, channel binding, a
handshake deadline, session resumption across two instances with key
rotation, and one port for plaintext or TLS.
[30_sandbox]({{ '/examples/sandbox/' | relative_url }}) runs untrusted
parsers in child processes (`xtc_osproc`, `xtc_xproc`) and survives their
crashes and hangs, and `ocrd` supervises an OCR engine as a child process.
[31_discod]({{ '/examples/discod/' | relative_url }}) is a service-discovery
daemon on UDP heartbeats, the registry, UNIX credentials and process
groups.  [32_relay]({{ '/examples/relay/' | relative_url }}) polls `xtc_io`
from the host program's own loop and forwards with credits.  `make check`
runs all four and compares their output with a recorded copy.

## Configuration, observability, and testing (33--36)

Programs for the operational side of a server.

- [confd]({{ '/examples/confd/' | relative_url }}) (33): a server's
  settings in `xtc_cfg`: a conf file, per-client sessions with SET and
  ROLLBACK, reload on SIGHUP, restart-only runtime knobs, and the log
  floor.
- [observe]({{ '/examples/observe/' | relative_url }}) (34): a small
  service, instrumented: metrics families, an `xtc_tail` timeline of
  the slow request, and its `xtc_trace` causal chain.
- [kvlog]({{ '/examples/kvlog/' | relative_url }}) (35): a crash-safe
  key-value log, an injection test that stops it inside the
  write-to-fsync window, and a deterministic simulation that crashes it
  at seeded points and replays each seed.
- [compute]({{ '/examples/compute/' | relative_url }}) (36): placing CPU
  and device work next to a loop, admitting it to a device budget with
  `xtc_batch`, and testing a service with a real compute thread under
  the simulator.

## Reading suggestion

Read **01--04** alongside the [Guide]({{ '/guide/' | relative_url }}) --
each maps to a chapter. Then read [rexis]({{ '/examples/rexis/' | relative_url }})
for a complete, approachable server, and
[sqlxtc]({{ '/examples/sqlxtc/' | relative_url }}) when you want to see
libxtc under real storage-engine pressure.
