---
title: spool (a durable maildir-style spool)
parent: Examples
nav_order: 26
permalink: /examples/spool/
lede: >-
  Deliveries that survive a crash, a consumer that wakes when one arrives, and the checks that keep a planted symlink out, with only the fiber waiting on the file system.
---

1. TOC
{:toc}

---

Source:
[`examples/26_spool/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/26_spool)
(about 470 lines of C).

## What it is

`26_spool` keeps a spool the way Postfix, qmail and Dovecot keep mail.
A delivery writes its file in `tmp/`, syncs it, and renames it into
`new/`; a consumer claims a message by renaming it into `cur/`,
processes it, and deletes it.  One loop runs a producer process that
delivers twelve messages and a consumer process that wakes on each
arrival.  Start-up recovery removes the partial delivery a crash left,
and the consumer refuses a symlink planted in `new/`.

```sh
make 26_spool && ./26_spool        # deterministic output, compared by make check
./26_spool -v                      # the spool path and the watch wakes
```

## The calls

| Step | Calls | Why |
|---|---|---|
| setup | `xtc_fs_mkdir_mode(path, 0700)`, `xtc_fs_stat` | a spool private to its owner |
| recovery | `xtc_fs_dir_open`/`_next`/`_close`, `xtc_fs_lstat`, `xtc_fs_unlink` | remove what a crash left in `tmp/`, a link itself and never its target |
| deliver | `xtc_aio_open_fd(XTC_FS_EXCL)`, one `xtc_aio_submitn` of each file's write linked (`XTC_AIO_LINK`) to its fsync, `xtc_aio_rename`, then one `xtc_aio_sync_dir` | a group of four files is whole before any has its name, and the names are durable before the group is acknowledged; the group shares its syncs |
| wake | `xtc_fs_watch_open`, `_wait`, `_close` | park until `new/` changes instead of polling |
| consume | `xtc_aio_dir_read`, `xtc_aio_stat(XTC_FS_NOFOLLOW)`, `xtc_aio_rename`, `xtc_aio_open_fd(XTC_FS_NOFOLLOW)`, `xtc_aio_unlink` | list, refuse what is not a regular file, claim, read, delete |

## Design decisions

**The rename is the commit, and the directory sync makes it durable.**
`xtc_aio_rename` replaces a name atomically, so a consumer never sees a
partial message.  But a rename lives in the directory, not in the file:
a crash before the directory reaches disk can undo it although the
file's own fsync returned.  The producer counts a delivery as
acknowledged only after `xtc_aio_sync_dir(new/)`.  This is the step
[sqlxtc]({{ '/examples/sqlxtc/' | relative_url }})'s log once got wrong
(a failed directory fsync was ignored), which lost acknowledged commits
on a crash.

**A watch, then a full listing.**  `xtc_fs_watch_wait` coalesces every
change since the last wait into one wake and says nothing about what
changed, so the consumer lists the directory after each wake.  The
watch is opened before the first listing, so an arrival between the two
is caught by one or the other.

**`XTC_FS_NOFOLLOW` twice.**  The stat refuses an entry that is not a
regular file; the open of a claimed file refuses a symlink as well,
which closes the window between the two calls.

**Only the fiber waits.**  The `xtc_aio` namespace calls are native ring
operations on io_uring (open, stat, rename, unlink) and blocking-pool
jobs elsewhere; the directory read is always a pool job.
`xtc_aio_sync_dir` parks the producer while a pool thread opens and
syncs the directory; recovery, which runs before the loop, uses the
blocking `xtc_fs_sync_dir`.

## What libxtc made easy or hard

- Easy: the same calls run on io_uring, the readiness backends and the
  simulator, which gives the namespace calls seeded latency and `EIO` so
  a crash test can reach their error paths.
- Hard: a taken name comes back from `xtc_fs_mkdir_mode` (and from an
  `XTC_FS_EXCL` open) as `XTC_E_INVAL`, the same code as a bad path,
  although `XTC_E_EXIST` exists for exactly this.  The setup bounds its
  retries instead of retrying on that code.
