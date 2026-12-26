---
title: pageio (the I/O layer under a buffer pool)
parent: Examples
nav_order: 25
permalink: /examples/pageio/
lede: >-
  A direct-I/O page file, a write-behind queue, a scan whose read depth tunes itself, a scattered read, and a backup through the block-device layer.
---

1. TOC
{:toc}

---

Source:
[`examples/25_pageio/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/25_pageio)
(about 500 lines of C).

## What it is

`25_pageio` is the part of a database that moves pages between memory
and disk, cut out of the rest of the engine so each call is visible.  It
loads a 256-page file, scans it back six times, reads a run of pages into
scattered frames, and copies the file to a backup image.  Every page
carries its number and a checksum, and every read is verified.  The
[sqlxtc]({{ '/examples/sqlxtc/' | relative_url }}) engine does all of this
inside its buffer manager and log; read this one first.

```sh
make 25_pageio && ./25_pageio      # deterministic output, compared by make check
./25_pageio -v                     # paths, timings, the tuner's choices
./25_pageio --image /dev/loop0     # back up to a block device
```

## The calls, phase by phase

| Phase | Calls | Why |
|---|---|---|
| setup | `xtc_fs_mkstemp`, `xtc_fs_open(XTC_FS_DIRECT)`, `xtc_aio_fallocate` (`xtc_fs_ftruncate` where it fails), `xtc_fs_fdatasync`, `xtc_fs_fstat`, `xtc_fs_dio_alloc` | a unique page file that bypasses the page cache, sized and preallocated durably, with frames aligned for that descriptor |
| load | `xtc_iosched_create`, `_write`, `_flush`, `_get_stats`, `_destroy`, then `xtc_aio_fdatasync` | a write-behind queue on one descriptor; the queue writes, the caller syncs |
| scan | `xtc_aio_preadn`, `xtc_dio_sched_create`, `_current`, `_report`, `_best`, `_generation`, `_mutation_rate` | a batch of reads in flight at once, its size chosen by a genetic tuner from measured pages per second |
| scatter | `xtc_aio_preadv` | consecutive pages into frames that are not adjacent, in one call |
| backup | `xtc_bdev_open`, `_logical_sector`, `_physical_sector`, `_capacity`, `_mem_align`, `_get_fd`, `_pwrite`, `_flush`, `_pread`, `_close` | the same code for a block device and an image file; the geometry decides the transfer unit |

## Design decisions

**Direct I/O, because the program is the cache.**  A buffer pool already
holds the pages it wants; the kernel's copy is a second cache that costs
memory and a copy per transfer.  Direct I/O binds the offset, the length
and the buffer address to the device, and `xtc_fs_dio_alloc(fd, ...)`
answers the address part for the descriptor in hand.  A file and the
device it sits on can need different alignments, so the program asks on
the descriptor the transfer uses.

**A tuner instead of a constant for the read depth.**  How many reads to
keep in flight depends on the device, the file system and what else is
running.  `xtc_dio_sched` is a seeded genetic optimiser over integers:
the caller asks for a candidate, measures, and reports; the tuner breeds
the next generation and raises its mutation rate when fitness drops, so
it follows a shifting optimum.  It does no I/O, so the same loop tunes a
flush interval or a prefetch distance.

**The bdev layer for the image.**  `xtc_bdev` probes a device's sector
sizes and capacity with the host's own query and opens it direct; on a
plain file it reports 512-byte logical and 4096-byte physical sectors.
The program refuses an image that would not fit and checks its copy unit
against the logical sector, which is what any tool that writes raw
devices must do.

## What libxtc made easy or hard

- Easy: every read and write parks only the fiber, so the loop stays
  live; the same file calls work on io_uring, the readiness backends and
  the simulator.
- Easy: `xtc_iosched` issues a batch as one `xtc_aio_submitn`, so the
  batch's writes are in flight together and the batch size is the queue
  depth; `xtc_bdev_get_fd` lends the device's descriptor to such a
  queue, and `xtc_bdev_mem_align` says how to align its buffers.
- Hard: a direct write into a hole makes the file system allocate
  blocks under the file's lock, so the writes of one batch wait for
  each other.  The program preallocates with `xtc_aio_fallocate` for
  that reason; a file sized with `xtc_fs_ftruncate` alone loads at less
  than half the rate.
