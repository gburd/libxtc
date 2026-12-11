---
title: relay (xtc_io in someone else's loop)
parent: Examples
nav_order: 32
permalink: /examples/relay/
lede: >-
  A log relay that polls libxtc's I/O layer once per frame of the host program's own loop, then forwards upstream with a credit window, a pull stream over a demand channel, owned casts, and a cancellable flush.
---

1. TOC
{:toc}

---

Source:
[`examples/32_relay/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/32_relay)
(one program, about 650 lines of C).

## What it is

Some programs already own their main loop: a game engine, a GUI toolkit,
a plugin host.  They cannot hand control to `xtc_loop_run`, but they can
call a poller once per frame.  `relay` collects log lines from three
producers that way, with `xtc_io` alone, and then forwards the spool
upstream with ordinary loops and procs.  `make check` runs it and
compares its output with a recorded copy; the same output comes from an
epoll build (spool written with `pwrite`) and an io_uring build (native
asynchronous writes).

## The collecting half

| what | the calls |
|---|---|
| one registration per producer, tagged with its record | `xtc_io_create`, `xtc_io_reg_fd` |
| a producer over its share sits out a frame | `xtc_io_mod_fd` |
| a closed producer is forgotten | `xtc_io_del_fd` |
| another thread asks for a stop | `xtc_io_wakeup`, `XTC_IO_WAKEUP` |
| one frame | `xtc_io_poll` with a timeout |
| spool appends completed by the backend where it can | `xtc_io_aio_submit`, `XTC_IO_AIO`; `XTC_E_NOSYS` on a readiness backend |

## The forwarding half

| what | the calls |
|---|---|
| a collector that warms up after init returns | `xtc_svr_start`, `xtc_svr_continue` |
| lines read only when asked for | `xtc_chan_demand_create`, `xtc_stream_from_demand`, `xtc_stream_next` |
| at most eight lines unacknowledged | `xtc_credit_acquire`, `xtc_credit_in_flight`, `xtc_credit_window` |
| lines cast in the forwarder's own buffer; undelivered ones handed back | `xtc_svr_cast_dtor` |
| a flush an operator can cancel | `xtc_svr_call_abortable`, `xtc_abort_source_fire` |

The example's README explains why the producer is paused with a
WRITABLE interest (a pipe's read end never reports it, and registrations
are level-triggered, so nothing is lost), and the alternatives: a thread
running a loop beside the host's, reading the spool into memory, and an
unbounded number of casts.
