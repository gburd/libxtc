---
title: discod (service discovery)
parent: Examples
nav_order: 31
permalink: /examples/discod/
lede: >-
  A service-discovery daemon: UDP heartbeats, one proc per live instance with its lease in the registry, a UNIX control socket that authorizes by the peer's kernel credentials, health checks under a deadline, and watchers through a process group.
---

1. TOC
{:toc}

---

Source:
[`examples/31_discod/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/31_discod)
(one program, about 750 lines of C).

## What it is

`discod` keeps track of which services run on a host and where, in the
spirit of a local Consul agent or a sidecar registry.  The program runs
the daemon, three simulated service instances, two load balancers and
the operator's tool in one process over loopback, and checks what each
side saw.  `make check` runs it and compares its output with a recorded
copy.

## What it shows

| part | the calls |
|---|---|
| heartbeats over UDP, accepted only from loopback | `xtc_net_udp_socket`, `xtc_net_udp_sendto`, `xtc_net_udp_recvfrom` |
| an instance is a dynamic supervised proc whose lease is its receive timeout | `xtc_sup_add_child`, `XTC_RESTART_TEMPORARY`, `xtc_sup_n_children` |
| the registry entry dies with the proc | `xtc_reg_put` with `XTC_REG_DUP` and `XTC_REG_MONITOR`, `xtc_reg_reaper`, `xtc_reg_visit`, `xtc_reg_members`, `xtc_reg_count` |
| a control socket that asks the kernel who is calling | `xtc_net_unix_listen`, `xtc_net_unix_dial`, `xtc_net_unix_send_creds`, `xtc_net_unix_recv_creds` |
| one frame per query and per answer, the answer sent from its pieces | `xtc_net_send_frame`, `xtc_net_send_framev`, `xtc_net_recv_frame` |
| health checks that resolve and dial under one deadline | `xtc_dns_resolve`, `xtc_dns_resolve_deadline`, `xtc_net_dial_deadline`, `xtc_net_apply_tcp_opts_ex` |
| load balancers that hear of changes instead of polling | `xtc_pg_subscribe`, `xtc_pg_send`, `xtc_pg_wake`, `xtc_pg_count`, `xtc_pg_members`, `xtc_pg_unsubscribe` |

## Things to know

`xtc_net_unix_recv_creds` reports uid and gid 0 on a platform without
peer credentials, and 0 is also root, so discod never grants anything on
uid 0.  A watcher parks in `xtc_proc_wait_fd` rather than `xtc_recv`,
because a wake from `xtc_pg_wake` ends the former (with `XTC_WAIT_WAKE`)
and is absorbed by the latter.  The example's README has the design
choices and the alternatives (a TTL sweep over a table, polling the
registry, TCP heartbeats).
