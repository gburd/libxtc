---
title: sessions (processes, links, recovery)
parent: Examples
nav_order: 24
permalink: /examples/sessions/
lede: >-
  A session server's processes: born linked to a listener that traps exits, asking neighbours under a monitor and a receive mark, waiting for room in a full mailbox, a contained crash whose resources the recovery registry releases, and a masked session stopped with a bounded kill.
---

1. TOC
{:toc}

---

Source:
[`examples/24_sessions/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/24_sessions)
(one file, about 860 lines of C).  `make check` builds and runs it and
compares its output with `expected.txt`.

## What it is

A listener proc and one proc per client session on a loop; an auditor
proc with a two-message mailbox that answers "may this card log in?" and
files audit records; three shard procs; and a card reader, a plain OS
thread standing in for a device driver.  Six cards arrive.  Card 3's
session writes through a wild pointer, card 4 is on the deny list, and
card 5's session gets stuck in an update that must not be interrupted.

## What each part shows

| need | the calls ([`xtc_proc(3)`]({{ '/reference/api/xtc_proc/' | relative_url }})) |
|---|---|
| a session dies with the listener; the listener learns how each ended | `xtc_proc_spawn_link`, `xtc_proc_trap_exit`, `xtc_link`, `xtc_down_info` |
| ask and wait for exactly that answer, or the asked proc's death | `xtc_monitor`, `xtc_recv_mark`, `xtc_recv_match_info` from the mark, `xtc_demonitor` with FLUSH |
| take mail only from a known sender, and never a forged DOWN | `xtc_recv_match_info` (the predicate sees the sender and `XTC_MSG_SYS`) |
| fan a query out, collect one reply from each | `xtc_recv_correlate` |
| a receiver's mailbox is full | a proc: `xtc_send_notify`, `xtc_room_decode`; a plain thread: `xtc_send_wait` |
| hand a buffer over; get it back if the receiver dies first | `xtc_send_owned_dtor` |
| per-session state; a name in dumps | `xtc_proc_set_userdata`, `xtc_proc_userdata`, `xtc_proc_set_label` |
| a crash releases the session's socket, lock, and memory | `xtc_fault_guard_install`, `xtc_proc_recovery_arm`, `_track_fd`, `_track_locks`, `_track_mctx` with `xtc_proc_mctx`, `_untrack_fd`, `_cleanup`, `_disarm` |
| stop a session that is masked, and know that it is | `xtc_uncancelable`, `xtc_cancel_poll`, `xtc_exit_pid_timeout` |
| a device thread with a sender identity | `xtc_thread_register` |
| readiness produced on another thread | `xtc_task_park_on_fd` and `xtc_loop_wake` |
| idle sessions hold only the stack they use | `xtc_runtime_set_stack_reclaim`, `xtc_stack_reclaim_count` |

## Stopping a stuck session

`xtc_exit_pid_timeout` waits a bounded time and reports what happened.
For card 5 it reports `XTC_KILL_DEFERRED`: the session is inside
`xtc_uncancelable`, the kill is latched, and asking again would not help.
When the listener frees what the update is waiting for, the update
finishes, the mask drops, and the latched kill takes the session.  The
listener waits for a monitor's DOWN to know the session has released
everything; a DELIVERED status says only that it stopped running.

## A libxtc bug it found

The listener unlinks card 5's session before stopping it, so that only
the monitor reports its end.  `xtc_unlink` used to remove only the
caller's end of the link, so the session's EXIT still arrived.  The
example's check "no EXIT for the unlinked session" fails against that
library; it is fixed on main (see
[Known issues]({{ '/reference/known-issues/' | relative_url }})).

## What it checks

Every session's socket is closed, including the crashed one's; no lock
outlived its session; a session waited for room in the auditor's mailbox;
the bell rang for every card; the reader thread had a sender identity;
the unread buffer came back to its dtor; the masked session stopped after
its update; the linked auditor's clean exit was reported; no EXIT came
for the unlinked session; and parked sessions returned stack pages.
