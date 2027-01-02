---
title: kvlog (testing a storage engine)
parent: Examples
nav_order: 35
permalink: /examples/kvlog/
lede: >-
  A crash-safe key-value log and the two ways to test it that a random test cannot replace: injection points that stop it inside the write-to-fsync window, and a deterministic simulation that crashes it at every point and replays the seed.
---

1. TOC
{:toc}

---

Source:
[`examples/35_kvlog/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/35_kvlog).

## What it is

`kvlog.c` is a small storage engine: an append-only file of fixed-size
records (key, value, sequence number, checksum) and an in-memory table.
A put fsyncs before it acknowledges; an open replays the file and stops
at the first record that does not check out.  Every file call is an
`xtc_aio_*` call from a proc, so the same engine runs on a real loop and
under the deterministic simulator.  Three programs use it: `main.c`
(the plain use), `inject.c`, and `dst.c`.  `make check` runs all three.

## Injection points: inject.c

The window between a record's write and its fsync is where durability
bugs live, and a random test almost never stops in it.
`XTC_INJECTION_POINT("kvlog.put.before_sync")` marks it.  The test holds
a put there (`xtc_inject_attach_wait`, released by `xtc_inject_wakeup`
from a controller thread) and checks the record is in the file while
the put has not returned.  Then it makes the fsync fail
(`xtc_inject_has_attachment` plus `xtc_inject_trigger` in the engine),
and checks the put reports EIO and the store refuses further puts until
reopened: after a failed fsync a retried one can succeed without
writing what the kernel dropped.

## Deterministic simulation: dst.c

Each seed runs two writers under `xtc_sim_exec_run` with seeded I/O
latency, crashes them at a seeded virtual time, applies the power cut
(`xtc_sim_io_ns_crash` with the write-back, namespace, and sector
models), reopens each log in a second run, and checks that the log is
a prefix of the attempted puts covering every acknowledged one.  Swarm
style, each seed turns on its own mix of failing fsyncs, torn writes,
a full disk, stale reads, buggify, a fault point inside the window, and
reordered completions.  Every seed runs twice and must replay.

Three planted bugs show it catches what it is for: acknowledging without
the fsync, creating the log without fsyncing its directory, and opening
a log that is damaged in the middle.  Each fails within the first seeds.  While it was being written, the harness
also found a real bug in the engine: the first `kv_open` took a short
read for the end of the log.

Choose this shape for any engine whose correctness depends on fsync
ordering: the simulator makes a crash at every point cheap, and a
failing seed is a reproducer.  A test that kills a real process at a
random moment is the alternative it replaces; it rarely lands in the
window and cannot replay what it found.
