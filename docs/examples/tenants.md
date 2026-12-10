---
title: tenants (memory accounted per tenant and per request)
parent: Examples
nav_order: 27
permalink: /examples/tenants/
lede: >-
  Memory contexts per request under per-tenant budgets, slab-offset handles, shared state discarded wholesale when a worker wedges, secrets behind a protection key, and a leak check on every process.
---

1. TOC
{:toc}

---

Source:
[`examples/27_tenants/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/27_tenants)
(about 720 lines of C).

## What it is

`27_tenants` is a multi-tenant request service that keeps its memory
under control the way a database or an API gateway must.  Three tenants
send four rounds of 24 requests; each request is an `xtc_proc` on one
loop.  It shows the libxtc memory layer end to end: what a request
allocates, what a tenant may hold, how shared state is thrown away when
a worker cannot be trusted, and how a test proves nothing leaked.

```sh
make 27_tenants && ./27_tenants    # deterministic output, compared by make check
./27_tenants -v                    # peaks, slab figures, protection-key use
```

## The calls

| Concern | Calls | Why |
|---|---|---|
| request memory | `xtc_mctx_create`, `_alloc`, `_calloc`, `_strdup`, `_free`, `_destroy`, `xtc_pdict_put_with_dtor`, `xtc_pdict_erase` | one context per request, destroyed on every exit path |
| tenant budget | `xtc_res_init`, `xtc_res_attach_mctx`, `xtc_res_set_alert`, `xtc_res_set_alert_fn`, `xtc_res_used`, `xtc_res_high`, `xtc_res_rejects` | a byte cap per tenant that refuses an allocation before it reaches the heap |
| sessions | `xtc_slab_create`, `_alloc`, `_free`, `_offset`, `_resolve`, `_reap`, `_stat`, `xtc_chash_*` with auto-shrink, `xtc_chash_size` | fixed-size objects addressed by compact handles, memory given back as sessions expire |
| background reaping | `xtc_slab_reaper_spawn`, `xtc_slab_pressure_create`, `_destroy` | reap every cache on a timer and under memory pressure |
| shared rollup | `xtc_arena_group_create`, `_add`, `_mctx`, `_discard`, `_size`, `_destroy`, `xtc_mctx_total_chunks` | kill a cohort, wait until all are reaped, reset their shared arena, rebuild from the log |
| secrets | `xtc_pkey_supported`, `_alloc`, `_protect`, `_set_access`, `_free`, `xtc_mctx_register_cleanup` | a page a fiber can read only while it has opened the key |
| audit | `xtc_runtime_set_alloc_audit`, `xtc_alloc_audit_proc_leaks` | every reaped request process holds nothing |

## Design decisions

**Contexts, not frees.**  A request's allocations live in an
`xtc_mctx`, a child of its tenant's context, the way PostgreSQL keeps a
query's memory in a memory context.  The request never frees piece by
piece; the context goes in one call.  It is parked in the process
dictionary with a destructor, so a kill mid-request still destroys it.

**The budget is on the context.**  `xtc_res_attach_mctx` charges every
chunk of the tenant's context, and its children's, to the tenant's
`XTC_RES_MEM_BYTES`.  Past the cap an allocation returns NULL without
reaching the heap, so one tenant's oversized report cannot grow the
process; an alert at 75% gives an operator warning first.

**Offsets as handles.**  The session table stores the slab offset of
each session, not its address.  That is the handle a cache in shared
memory needs (each process maps the region at its own address), and it
works the same in process-local mode.  Writing this example found that
process-local offsets were numbered by a chunk's place in a list that
grows at the front, so an offset named another object once the cache
grew; that is fixed (see [Known issues]({{ '/reference/known-issues/' | relative_url }})).

**Discard, then rebuild.**  Killing a fiber does not undo what it half
wrote.  The rollup's shared totals live in an arena group's arena;
`xtc_arena_group_discard` kills every member, waits until each is
reaped, and only then resets the arena, so nothing alive can touch what
is thrown away.  The totals are rebuilt from the request log, which is
the honest recovery: shared state you cannot rebuild needs a log and a
transaction, not a discard.

**The audit counts only what a process owns.**  The auditor attributes
each allocation to the process current when it was made.  The library's
own caches (the timer heap, the message caches, the task structures a
loop keeps) belong to no process; before 2.8 they were charged to
whichever process grew them, and this example's check failed on the
first request that sent a message.

## What libxtc made easy or hard

- Easy: the budget, the context and the leak check compose; the request
  code does not mention any of them beyond its allocations.
- Easy: an arena-group discard gives a recovery boundary smaller than
  the process, with the "all reaped, then reset" order built in.
- Hard: protection keys exist only on Linux x86 with PKU; elsewhere the
  example keeps the keys in plain memory and says so.  The key guards
  against a stray read, not against code that opens it.
- Hard: the auditor serializes every allocation on one lock, so it is a
  test-run tool.
