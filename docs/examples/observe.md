---
title: observe (a service, instrumented)
parent: Examples
nav_order: 34
permalink: /examples/observe/
lede: >-
  A small request service and the three views an operator needs of it: metrics a dashboard scrapes, an event timeline for the slow request, and the causal chain of one message.
---

1. TOC
{:toc}

---

Source:
[`examples/34_observe/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/34_observe).

## What it is

Three clients, a front end, and two worker processes on one loop; one
request in eight takes a slow path.  The program instruments the
service three ways and then checks what each view says.  `make check`
runs it and compares its output with `expected.txt`.  The latencies are
wall-clock, so the printed output holds only what does not depend on
the host's speed; the rest is checked, not printed.

## Metrics: what is slow

An in-flight gauge (`xtc_gauge_add` up and down, `xtc_gauge_read` 0 at
the end), a labelled family of latency histograms by route
(`xtc_metric_family_hist`, fixed bounds a dashboard keys on, exposed in
seconds), and a family of per-worker queue gauges
(`xtc_metric_family_gauge`).  The program reads them back as an
exporter would: `xtc_metrics_iterate` over the registry, then
`xtc_hist_iterate`, `xtc_hist_sum`, and `xtc_hist_quantiles` per route.
A fixed-bound histogram has no quantiles of its own; use the
log-linear `xtc_hist_create` when the program itself needs a p99.

## The timeline: what happened to the slow request

The workers record their own events into the runtime's event ring with
`xtc_tail_app`, next to the scheduler's.  After the run the program
reads the ring (`xtc_tail_read`), checks it did not wrap
(`xtc_tail_dropped`), and confirms the slow request's worker started
nothing else until it finished.  `XTC_TAIL_ENABLE=all` turns on more
sources without a code change (`xtc_tail_from_env`) and writes the ring
for `tools/xtc-tail.py` (`xtc_tail_dump`).

## The causal chain: what caused what

With `xtc_trace_enable`, each send and receive carries a hybrid logical
clock stamp, and a receive records the stamp of the send that caused
it.  The program follows the slow request's three hops by those links,
not by guessing from who talks to whom, and checks each happened after
its cause.  Per-event wall-clock timestamps cannot promise that order
across threads; the HLC does.

## The loop and the pool

An admin process reads `xtc_inspect_loops` while the service is busy.
The end-of-run report ranks the requests on an `xtc_par` pool, and
`xtc_par_stats` and `xtc_inspect_pars` account for the work.
