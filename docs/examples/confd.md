---
title: confd (a server's settings)
parent: Examples
nav_order: 33
permalink: /examples/confd/
lede: >-
  A server's settings the way PostgreSQL keeps them: registered with a kind, a default and bounds, loaded from a conf file, and shown with SHOW.
---

1. TOC
{:toc}

---

Source:
[`examples/33_confd/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/33_confd).

## What it is

`confd` registers six settings in `xtc_cfg`, one of each kind (bool,
int, int64, double, string, enum), each with a description, a default,
and for the numbers a range.  It writes a postgresql.conf-style file,
loads it with `xtc_cfg_load_file`, and answers `SHOW` for every setting.
`make check` runs it and compares the output with `expected.txt`.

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
`xtc_cfg_kind`, reported as an unrecognized setting.
