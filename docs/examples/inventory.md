---
title: inventory (one concurrency control per kind of data)
parent: Examples
nav_order: 28
permalink: /examples/inventory/
lede: >-
  A lock manager for transactions, left-right locks for read-mostly tables, a lightweight lock for counters, and two RCU domains, each where it fits.
---

1. TOC
{:toc}

---

Source:
[`examples/28_inventory/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/28_inventory)
(about 830 lines of C).

## What it is

`28_inventory` is the concurrency control of a small warehouse store.
It gives each kind of data the tool that fits how it is read and
written, and runs every case end to end on one loop with a check on
each outcome.

```sh
make 28_inventory && ./28_inventory   # deterministic output, compared by make check
```

| Data | Tool | Calls |
|---|---|---|
| stock rows, changed by transactions | `xtc_lockmgr` | `xtc_lock_vec`, `xtc_lock_upgrade`, `xtc_lock_downgrade`, `xtc_lockmgr_id_set_timeout`, `xtc_lockmgr_check_deadlocks`, `xtc_lock_release_all`, `xtc_lockmgr_failchk`, `xtc_lockmgr_n_held`, `xtc_lockmgr_n_waiting` |
| prices and tax, read-mostly | `xtc_lrlock` | `xtc_alrlock_create`, `xtc_alrlock_create_ex` (`XTC_LRLOCK_COW`), `xtc_lrlock_apply_op`, `xtc_lrlock_publish` |
| counters | `xtc_lwlock` | `xtc_lwlock_init`, `_acquire`, `_try_acquire`, `_acquire_cond`, `_release`, `_held_by_me`, `_held_by_me_in_mode`, `_track_*`, `_destroy` |
| dashboard and receipts, published | RCU | `xtc_rcu_retire_async`, `xtc_rcu_current_epoch`, `xtc_rcu_domain_create`, `xtc_rcu_*_d`, `xtc_rcu_domain_destroy` |

## Design decisions

**Transactions take everything at once, or nothing.**  An order's locks
(intent-exclusive on the table, exclusive on each row) go in one
`xtc_lock_vec`.  A get that cannot be granted undoes the ones before it,
so a no-wait order that loses to a stocktake holds nothing while it
backs off, and two orders can never each hold half of what the other
needs.

**An upgrade is bounded by the locker's deadline.**  `xtc_lock_upgrade`
takes no timeout, so the stock check sets one on its locker
(`xtc_lockmgr_id_set_timeout`): while a reader shares the row the
upgrade returns `XTC_E_AGAIN` at the deadline instead of waiting
without end.  After correcting the count it downgrades back to shared, so readers are
held off only for the write itself.

**The store runs the deadlock detector.**  With `XTC_LOCK_DETECT_NONE`
there is no detector thread; a watchdog fiber calls
`xtc_lockmgr_check_deadlocks` when two transactions wait, and the
`XTC_LOCK_VICTIM_YOUNGEST` policy aborts the one with less work done.
The victim releases everything and retries.  A client that dies holding
a lock is cleaned up by its supervisor with `xtc_lockmgr_failchk`.

**Readers of the catalog never wait.**  A left-right lock keeps two
copies; the writer changes the hidden one and replays the change on the
other once the old copy's readers are gone.  `xtc_alrlock_create` names
the fiber-aware form: the writer's wait yields its fiber.

**Two RCU domains, so one slow reader holds up one subsystem.**  The
receipts are reclaimed in their own domain, so closing the day frees
them while a dashboard reader is still parked in a long report in the
default domain.

## What libxtc made easy or hard

- Easy: every lock parks a fiber rather than its thread, so the whole
  store, contention and deadlock included, runs on one loop.
- Found: a lock released between a waiter's abort (a deadlock victim, a
  failchk) and the moment that waiter ran was granted to the aborted
  waiter and lost; the next request on the free lock was refused.  Fixed
  in the lock manager (see [Known issues]({{ '/reference/known-issues/' | relative_url }})).
- Hard: `xtc_lwlock`'s held-list (behind `xtc_lwlock_held_by_me` and the
  lock-order tracker) is per thread, so on a loop it sees every fiber's
  holds.  The example uses those diagnostics only on the main thread
  before the loop starts, and every fiber releases the lightweight lock
  before it parks.
