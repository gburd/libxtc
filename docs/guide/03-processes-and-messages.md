---
title: Processes and messages
parent: Guide
nav_order: 3
permalink: /guide/03-processes-and-messages/
lede: >-
  Addressable, mailbox-owning units with private state -- the Erlang/BEAM model, in C.
---
1. TOC
{:toc}

---

A bare coroutine computes and returns. A **process** is a coroutine with
an *identity* (a `xtc_pid_t`) and a *mailbox*: other processes address it
by pid and communicate only by sending it messages. Nothing is shared;
there are no locks on a process's state because no one else can touch it.
This is the Erlang/BEAM model, in C.

## Spawn, send, receive

`xtc_proc_spawn(loop, fn, arg, opts, &pid)` starts `fn(arg)` as a process
and gives you back its pid. Inside a process, `xtc_self()` returns your
own pid, `xtc_send(pid, data, size)` copies `size` bytes into another
process's mailbox, and `xtc_recv(&buf, &size, timeout_ns)` blocks
(suspends the fiber) until a message arrives or the timeout elapses.

Here is a two-process ping/pong. `pong` waits for a number and replies
with one more; `ping` kicks it off and bounces the number back until it
reaches a limit.

```mermaid
sequenceDiagram
    participant P as ping
    participant Q as pong
    P->>Q: {from: ping, n: 0}
    Q->>P: {from: pong, n: 1}
    P->>Q: {from: ping, n: 2}
    Q->>P: {from: pong, n: 3}
    P->>Q: {from: ping, n: 4}
    Note over Q: n >= ROUNDS, done
```

Each arrow is one `xtc_send` into the target's mailbox; each process
sits in `xtc_recv` until a message arrives. No shared memory, no locks.

{% include snippet.html file="03_ping_pong.c" region="full" %}

{% include output.html file="03_ping_pong.out" %}

`pong` adds one to every number it receives and `ping` echoes the reply
back, so ping sees each value; when 4 arrives ping returns, and pong's
next receive times out after a second and it returns too.

## Three things to notice

**Messages are copies.** `xtc_send` copies the bytes into the
recipient's mailbox. The sender and receiver never share the buffer, so
there is nothing to lock and no lifetime to coordinate across processes.

**A received buffer is yours to free.** `xtc_recv` hands you a
heap buffer that you own. Release it with
[`xtc_free`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_free.3)
-- not plain `free`. libxtc may be running under a custom allocator (an
embedder like PostgreSQL installs one), and freeing an
allocator-supplied buffer with the C library `free` is a mismatched-free
bug. Every libxtc call that returns a caller-owned buffer documents
`xtc_free`; that man page lists them.

**There is no sender field.** `xtc_recv` does not tell you who sent the
message. If you need to reply, put your own pid in the payload -- that
is what the `from` field in the example does. This keeps the mailbox a
plain byte queue and lets you design your own protocols on top.

{: .not_chosen }
> **Shared state behind a mutex.** The C default is a struct guarded by a
> `pthread_mutex`. It is faster for a single hot counter, but it does not
> compose: every new invariant adds another lock, lock order becomes a
> global proof obligation, and a thread that dies holding a lock wedges
> everyone. The process model trades a little copy cost for the property
> that state has exactly one owner and failure is contained to that
> owner. libxtc still ships mutexes, rwlocks, RCU, and a lock manager
> ([Locks and synchronization]({{ '/reference/locks/' | relative_url }})) for the cases that genuinely
> want shared memory -- but the *default* unit of concurrency is the
> shared-nothing process.

## Selective receive

Sometimes a process wants the *next message that matches a predicate*,
leaving others in the mailbox for later. `xtc_recv_match(0, match_fn,
user_data, &buf, &size, NULL, timeout)` scans the mailbox and returns
the first message for which `match_fn` returns non-zero, preserving the
arrival order of the rest. This is how you implement a request/response
correlation (pull the reply with *your* request id) without draining
unrelated traffic. See
[`xtc_proc(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_proc.3).

### Waiting for two messages that belong together

A join waits for several messages and acts only when all of them are
there: an A and a B with the same key from the same sender, in either
order. The code everyone writes first takes an A, then waits for the B
that goes with it:

{% include snippet.html file="23_recv_join.c" region="wrong" %}

It is wrong in two ways. It commits to the first A in the mailbox, so
an A whose B never comes blocks a complete pair queued behind it: on the
mailbox `[A(s1) A(s2) N B(s2)]` it waits for s1's B and times out with
s1's A consumed and s2's pair still queued. And the A is consumed
before the B arrives, so a kill delivered in the second receive unwinds
the proc with the A in a local variable: no cleanup that looks at the
mailbox sees it.

The correct join makes one selective receive with a predicate that
remembers the parts it has been shown. One call of `xtc_recv_match`
shows its predicate the save queue and then each new arrival, in arrival
order, so the first message that completes a pair is accepted, and its
partner is then in the save queue. A second receive with a zero timeout
takes the partner without parking. That receive is masked
(`xtc_mask_enter`): every receive delivers a pending kill at entry, and
masked, the kill waits for `xtc_mask_leave` and unwinds with both parts
in hand. The same predicate also accepts the DOWN of a monitor, so the
death of a sender ends a wait that would otherwise last forever:

{% include snippet.html file="23_recv_join.c" region="join" %}

{% include output.html file="23_recv_join.out" %}

A timeout consumes nothing, so there is nothing to put back. Two costs
remain. The parts of incomplete pairs stay in the save queue and count
against `mailbox_cap`, so a join whose partial matches can grow without
bound refuses its own senders; the snippet sizes its table to the cap.
And if copying the partner out fails (`XTC_E_NOMEM`), the first part is
already taken.

## Resource scope: release on every exit path

A process holds resources -- a file descriptor, a buffer, a lock. The
awkward question is *what releases them when the process does not exit
the way you drew on the whiteboard*: an early error return, an
`xtc_exit_self`, an asynchronous kill from a supervisor, or a contained
fault. In plain C the answer is a maze of `goto out` labels, and every
new exit path is a chance to leak.

`xtc_scope` turns "this will be released" from a convention you have to
remember into a mechanism the runtime enforces. Open a scope, *defer* a
finalizer into it, and the finalizer runs in LIFO order on **every** exit
path while the scope is open -- normal close, error, exit, abort, or a
fault-guard-contained crash. (A scope is a marker on the same per-process
recovery registry that already releases fds and locks on an unwind, so it
rides the same cleanup.)

{% include snippet.html file="07_resource_scope.c" region="scope" %}

Most of the time you want the acquire/use/release shape, and
`xtc_bracket` is the sugar for it. The acquire runs *cancellation-masked*
so the release is registered before an abort can ever be observed, and
the release then runs on every exit path of the use step:

{% include snippet.html file="07_resource_scope.c" region="bracket" %}

{: .not_chosen }
> **The "paper door" this closes.** For years, effect systems shipped
> resource lifecycles as a *convention*: the API carrots you toward
> acquire/use/release, but nothing stops you walking past it and leaking
> a socket on the cancellation path. A human respects the paper door; a
> coding agent barges straight through it. `xtc_bracket` is a real door:
> the release is wired to the unwind, so there is no exit path that
> skips it.

### A plain mutex a contained fault would otherwise leave locked

Fault containment unwinds the faulting fiber and releases nothing the
process held, so a `pthread_mutex_t` it was holding stays locked. That
is worse than the failed request it came from: the next contender is
usually an OS thread rather than a fiber, so it blocks for good, and one
contained fault becomes a hung service. A scope per locked region fixes
it but costs a heap allocation and a recovery record for every lock
taken, and a critical section (`xtc_proc_critical_enter`) fixes it by
turning any fault there into a process abort -- which throws away the
containment you wanted.

The cheap form is to track the unlock when you take the lock and untrack
it when you release it. No allocation, two calls:

{% include snippet.html file="29_recovery_untrack.c" %}

{% include output.html file="29_recovery_untrack.out" %}

The `xtc_proc_recovery_untrack` before the normal unlock is not
optional. Recovery records also run on a *normal* process exit, so a
record left tracked would unlock a second time, releasing a mutex this
process no longer holds -- and if another thread has taken it since,
releasing someone else's.

{: .warning }
> **Releasing a lock does not undo a half-finished mutation.** The fault
> interrupted the critical section *somewhere*, and the next reader sees
> whatever state that left. This pattern fits a lock around state a
> reader can validate or rebuild (a cache, a generation counter, a
> subscriber list). It does not fit a lock held across a multi-step
> invariant repair: there, let the fault take the process and come back
> from a known state. The same caveat applies to a process killed
> mid-mutation.

## Cancellation masking

Cancellation in libxtc is *cooperative*: a running fiber observes an
asynchronous kill (from `xtc_exit_pid`, a supervisor, or a deadline)
only at a park point -- a `xtc_yield`, `xtc_recv`, or `xtc_proc_sleep`.
That is usually what you want, but it leaves one race: if a kill lands
*between* acquiring a resource and registering its release, the release
is never registered. `xtc_uncancelable` closes it. It runs a body with
cancellation **masked**: a kill delivered inside the region is deferred
and only observed once the region returns. `xtc_bracket` uses it for you
around the acquire; you can use it directly for any acquire-then-register
critical step. `xtc_cancel_poll` is the escape hatch that re-admits
cancellation for a sub-region, and `xtc_cancel_requested` lets a masked
region notice a pending kill and unwind early and cleanly. See
[`xtc_scope(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_scope.3).

## What you have learned

- A process is an addressable, mailbox-owning coroutine with private
  state.
- `xtc_send` copies; `xtc_recv` / `xtc_recv_match` receive; received
  buffers are freed with `xtc_free`.
- Replies carry the sender pid in the payload by convention.
- `xtc_scope` / `xtc_bracket` release resources on every exit path;
  `xtc_uncancelable` masks cancellation so a release is never lost to a
  mid-acquire abort.

Processes let things run independently. The next chapter is about what
happens when one of them *fails*, and how to build systems that recover:
[links, monitors, and supervisors]({{ '/guide/04-supervision/' | relative_url }}).

---

&larr; [Fibers and the event loop]({{ '/guide/02-fibers-and-the-loop/' | relative_url }}) &middot;
Next: [Links, monitors, and supervisors]({{ '/guide/04-supervision/' | relative_url }}) &rarr;
