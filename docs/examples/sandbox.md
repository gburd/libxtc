---
title: sandbox (untrusted work in child processes)
parent: Examples
nav_order: 30
permalink: /examples/sandbox/
lede: >-
  A document service whose parsers crash and hang in child processes instead of in the service, an external tool behind a control socket, a thumbnailer that is a libxtc program of its own, and an OCR engine that a supervisor restarts as a process.
---

1. TOC
{:toc}

---

Source:
[`examples/30_sandbox/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/30_sandbox)
(two programs, `sandbox` and `ocrd`, about 1,000 lines of C together).

## Why a process

A fiber cannot be stopped from outside while it runs C code, and a fault
in it corrupts the address space every other connection shares.  A parser
that dereferences NULL on a crafted file, or loops on one, takes the whole
service down.  In a child process the same bug costs one request: the
service notices, reaps the child, and starts another.

## sandbox

| part | what it shows | the calls |
|---|---|---|
| parser pool | a forked worker behind framed calls; a crash and a hang survived | `xtc_osproc_isolated_spawn`, `xtc_osproc_serve`, `xtc_osproc_call`, `xtc_osproc_try_wait`, `xtc_osproc_signal`, `xtc_osproc_wait` |
| external tool | an exec'd program reading and writing its control socket | `xtc_osproc_spawn` (argv, `ctrl_socket`), `XTC_CTRL_FD`, `xtc_osproc_ctrl_fd` |
| archive expander | a worker that needs timers and a mailbox inside | `xtc_xproc_child_main`, `xtc_xproc_parent_send` |
| thumbnailer | a whole runtime in a re-exec'd child, sent images by descriptor, whose end the service hears before a crash's core is written | `xtc_xproc_register_entry`, `xtc_xproc_win_child_maybe`, `xtc_xproc_spawn_entry`, `xtc_xproc_notify_end`, `xtc_xproc_recv_from`, `xtc_xproc_monitor`, `xtc_xproc_end_info`, `xtc_crash_handler_install`, `xtc_xproc_send_fd`, `xtc_xproc_parent_send_fd` |
| preview renderer | a forked renderer per session, linked, ended with its session | `xtc_xproc_spawn`, `xtc_xproc_link`, `xtc_proc_at_exit`, `xtc_xproc_destroy` |

## ocrd

The OCR engine is a supervised child whose body is
`xtc_xproc_child_body`, so the child is a process and the supervisor's
restart policy and backoff apply to it unchanged.  The client finds the
engine by its registered name (`xtc_reg_send_wait`), a crash restarts it,
the client waits for the next incarnation (`xtc_reg_whereis_wait` with
the dead pid), and an operator drains the service (`xtc_app_shutdown`),
which the body forwards to the process as `XTC_APP_SHUTDOWN_MSG`.  The
supervisor's counters come from `xtc_app_supervisor`.  The answers go to
a router proc (`recv_to`) that learns each incarnation's pid as it starts
(`notify_up`, decoded with `xtc_xproc_up_info`), that it has stopped
answering (`notify_end`, which the engine's crash handler sends before
its dump and core), and its end after its last answer (`notify_down`),
so it can count every answer against the engine that gave it.

## Limits it shows

A received descriptor belongs to the receiver only when it takes the
message with `xtc_recv_match_info` and a full `xtc_msg_info_t`; otherwise the
library closes it.  A proc has no public way to learn its own loop, so the
root of `xtc_xproc_child_main` cannot spawn helper procs.  And the
renderer's process is ended by the session's at-exit hook rather than by
the link alone.  The example's README explains each and the alternatives
(a thread per call, seccomp or a container).
