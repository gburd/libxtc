---
title: confd (a server's settings)
parent: Examples
nav_order: 33
permalink: /examples/confd/
lede: >-
  A server's settings the way PostgreSQL keeps them: a typed registry loaded from a conf file, per-client sessions with SET and ROLLBACK, reload on SIGHUP, restart-only runtime knobs, and the log floor.
---

1. TOC
{:toc}

---

Source:
[`examples/33_confd/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd).

## What it is

`confd` is the configuration half of a database server, in one file of
about 900 lines.  It registers thirteen settings in `xtc_cfg`, loads a
postgresql.conf-style file, serves two clients whose sessions each
`SET`, `BEGIN`, `COMMIT`, `ROLLBACK`, and `RESET` their own values,
takes `SET GLOBAL` from an admin port, reloads the file on SIGHUP, feeds
its restart-only settings to the `xtc_runtime_set_*` knobs, and keeps
its log's floor equal to `log_min_messages`.  `make check` runs it and
compares the output with `expected.txt`; the README in the example's
directory walks through each part.

Choose `xtc_cfg` when settings must be checked, scoped per session, or
changed while the server runs.  For a handful of constants read once at
startup, a struct filled from `getopt` is simpler and enough.

## Why a registry and not a struct of globals

A global answers "what is the value".  A server also needs to know
whether a new value is allowed, what kind a name is, and, once sessions
exist, what one session sees.  `xtc_cfg_register` records the kind and
the range once, and every way of setting the value (the file, a direct
set, a session) goes through the same checks.

## Loading a file that is partly wrong

The file has two bad lines: `shared_buffers`, which this server does
not have, and `max_connections = 0`, below its minimum of 1.
`xtc_cfg_load_file` skips both and returns the number of lines it
applied, so the server comes up and can say what it ignored.  Exiting
on the first bad line is the alternative it does not take: one typo in
a config file should not keep a server down.

## SHOW

A name does not say how to read it, so `SHOW` calls `xtc_cfg_kind`, then
the getter of that kind.  An unknown name is `XTC_E_INVAL` from
`xtc_cfg_kind`, reported as an unrecognized setting.  Strings are read
with `xtc_cfg_get_string_copy`: the lent buffer of `xtc_cfg_get_string`
is freed by the next set of that setting, which another client may do
at any moment.

## Sessions

Each client is an `xtc_proc` on one loop with its own
`xtc_cfg_session`, bound to its fiber.  A session's `SET` changes only
what that session reads; `BEGIN`, `COMMIT`, and `ROLLBACK` are
`xtc_cfg_session_push`, `_commit`, and `_abort`, and `RESET` is
`xtc_cfg_session_reset`.  `SHOW` reports the value's source
(`xtc_cfg_session_source`), as `pg_settings.source` does.  The query
path reads through `xtc_cfg_ref` handles, resolved once, which still
see the bound session's values.  The two clients take turns on one
thread, which is the case a thread-local "current session" would get
wrong.

## Reload, restart settings, and the log

The SIGHUP handler only sets a flag; `xtc_cfg_reload` runs outside it,
because it is not async-signal-safe.  It re-reads only the file loaded
last, which matters to a server with a second, `auto.conf`-style file:
that server reloads by loading both files again.  A setting's
`on_change` runs for every value applied, changed or not, so the server
finds what changed by comparing values before and after.

Restart settings (fiber stack, blocking pool, io_uring workers,
involuntary preemption, the allocation auditor) are applied once before
the loop exists and read back from the runtime; a reload that changes
one is refused and the registry set back to the value in force.  With
the auditor on, `xtc_alloc_audit_proc_leaks` checks that each client's
process freed what it allocated.

The log is an `xtc_log` ring installed with `xtc_log_swap_default`.
`log_min_messages`'s `on_change` calls `xtc_log_set_floor`, and a burst
larger than the ring drops the oldest records, which
`xtc_log_drop_count` reports.  Startup checks the ABI
(`xtc_version_components`), installs the crash handler, and sizes
`work_mem`'s default from `xtc_mem_avail`; `DEBUG DUMP` writes
`xtc_dump` to a file.
