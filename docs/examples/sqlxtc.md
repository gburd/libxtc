---
title: sqlxtc (SQLite)
parent: Examples
nav_order: 2
permalink: /examples/sqlxtc/
lede: >-
  A SQL engine built from scratch on libxtc -- parser, vectorized executor, and B-link/buffer-pool/WAL storage -- rather than embedding SQLite.
---

1. TOC
{:toc}

---

Source:
[`examples/06_sqlxtc/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/06_sqlxtc)
(about 122,000 lines of C: 59,000 of engine and server, 45,000 of
tests, 13,000 of generated parser tables, and the benchmarks). This is
the most demanding use of the library and the one that drove much of
its hardening.

## The software that inspired it

[SQLite](https://www.sqlite.org/) is the most-deployed database engine
in the world: a compact, embeddable, single-file SQL engine. Its
concurrency model is deliberately conservative -- by default a database
connection serializes through a single big mutex
(`SQLITE_CONFIG_SERIALIZED`), and even in WAL mode writers are
serialized. SQLite's own I/O is synchronous through a VFS shim. This is
exactly right for an embedded engine on one device; it is a poor fit for
a server that wants to use many cores and keep latency flat under
concurrency.

`sqlxtc` asks: *if you started a server-class SQL engine today, with a
fiber runtime in hand, what would each layer look like?* Rather than
embed SQLite and fight its threading model, sqlxtc builds the whole
stack fresh so every layer is fiber-aware and deterministically
testable.

## Similar, and different

```mermaid
flowchart TD
    subgraph SQLite
        Q1["SQL text"] --> P1["lemon parser"]
        P1 --> V1["bytecode VDBE<br/>(row-at-a-time)"]
        V1 --> B1["B-tree + pager"]
        B1 --> VFS["synchronous VFS"]
        L1["big connection mutex"] -.->|serializes| V1
    end
    subgraph sqlxtc
        Q2["SQL text"] --> P2["Lime parser"]
        P2 --> AST["AST"]
        AST --> VX["vectorized executor<br/>(batch-at-a-time)"]
        VX --> BM["buffer pool + B-link tree"]
        BM --> WAL["WAL + double-write"]
        WAL --> AIO["xtc_aio<br/>(parks a fiber, not a thread)"]
        LT["page latches (xtc_arwlock)<br/>+ commit lock (xtc_amutex)"] -.->|concurrency| BM
    end
```

**Similar:** it is a SQL engine -- parse, plan, execute against a
transactional, crash-safe, page-based store with a write-ahead log. The
storage concepts (B-tree pages, a buffer pool, WAL, recovery) are the
textbook ones SQLite also uses.

**Different in three big ways:**

1. **Parser.** SQLite uses the lemon parser generator; sqlxtc uses
   [**Lime**](https://codeberg.org/gregburd/lime), a parser generator,
   to produce its grammar-driven parser (`sql_parse.c` from
   `sql_grammar` via Lime).
2. **Executor.** SQLite's VDBE interprets bytecode one row at a time;
   sqlxtc's `vexec.c` is **vectorized** -- it processes batches of rows,
   which is the modern analytic-engine shape and far friendlier to the
   CPU.
3. **Concurrency and I/O.** SQLite serializes on a mutex and does
   synchronous I/O; sqlxtc uses libxtc's parking latches
   (`xtc_arwlock` per buffer-pool frame, `xtc_amutex` for the catalog
   and the commit critical section) and MVCC versions, so readers never
   block writers, and routes every disk operation through
   [`xtc_aio(3)`](https://codeberg.org/gregburd/libxtc/src/branch/main/man/man3/xtc_aio.3)
   so a slow read **parks a fiber, not a thread**.

## How it works

- **`conn.c` / `main.c`** -- a connection process per client, speaking a
  small JSON protocol ("Quack") over TCP; many concurrent clients.
- **`sql_parse.c`** -- the
  [Lime](https://codeberg.org/gregburd/lime)-generated parser, driven by
  `sql_parse_drv.c`, producing an AST (`sql_ast.c`).
- **`vexec.c`** -- the vectorized executor and its planner: one
  access-path chooser (rowid range, longest-equality-prefix index seek,
  index order instead of a sort, MIN/MAX from the first or last key,
  index nested-loop joins) shared by SELECT, aggregates, ORDER BY,
  UPDATE and DELETE, and a per-statement plan cache. `vxfunc.c` holds
  the date/time, printf, math and random()/randomblob() functions.
- **`bufmgr.c`** -- the buffer pool: pinning, eviction (CLOCK with
  HOT/COOL retention), per-page checksums, and the pin-accounting that
  DST and ASan hardened (see
  [Known issues]({{ '/reference/known-issues/' | relative_url }}) for
  the pin-race history).
- **`btree.c` / `btnode.c` / `btovf.h`** -- a B-link tree with
  latch-free optimistic reads, leaf-only write latching, page-bounded
  entries and out-of-line large values (see below).
- **`rowlog.c` / `keydir.c` / `run.c` / `ef.c` / `manifest.c`** -- the
  row log, which holds every row's current version: its in-memory
  nursery over a key directory, the sorted run files it flushes them
  into with their Elias-Fano rowid index, and the manifest that names
  the runs and the log's flush boundary.
- **`wal.c` / `xlog.c`** -- write-ahead logging in 64 MiB segments,
  group commit, and crash recovery (redo/undo), validated under the
  deterministic simulator and by kill -9 torture of the server.
- **`xstore.c`** -- the catalog and MVCC record store: per-connection
  transactions, snapshot reads, row write intents with deadlock
  detection, composite primary keys and UNIQUE constraints as
  order-preserving tuple indexes, and SSI for SERIALIZABLE.

## The B-tree, and what it borrows from RethinkDB

`btree.c` is a B-link tree (Lehman-Yao): every node carries fence keys
and a right-sibling link, so a descent that loses a race with a split
walks right instead of restarting. Readers take no latch at all on the
common path -- an optimistic descent validated by each frame's version
seqlock (OLC) -- and inserts latch only the leaf; splits and merges
serialize on a per-tree structure-modification lock and post separators
bottom-up. Nodes are slotted pages with prefix compression derived from
the fences and a 4-byte cached key head per slot.

**Internal nodes route on short keys (2.0).**  A split's separator is
the shortest key between the last key it keeps and the first key it
moves (suffix truncation, Bayer and Unterauer's simple prefix B-tree),
usually a few bytes of the right half's first key, not the left half's
whole 20-byte key.  Internal nodes carry real fences -- the range their
parent routes to them -- and store their separators as suffixes of the
fences' common prefix, as leaves do, and a child id takes 4 bytes.
Until 1.60 an internal node held about 66 children at 4 KiB and every
separator of one table's region began with the same table id, so every
binary-search step fell through to a 20-byte `memcmp`; now about 150
children, separators averaging 12 bytes (2.5 stored), and a head that
tells keys apart (`test_btree_inner`).  The B-link invariants are
unchanged: a key that reaches a node is inside its fences once the
descent has passed the checks it already makes (move right while
beyond the upper fence, restart when at or below the lower one).

**Redistribution is a build option.**  `-DBT_SHIFT_PCT=80` makes a full
leaf first move entries into a sibling below 80% full instead of
splitting (leaf fill about 70% -> 81-83% on random inserts; the ledger's
page file 10% smaller).  It is off by default: it holds the parent for
two page rebuilds where a split holds it for one separator insert, and
cost the 16- and 64-connection write shapes 5-14% on a 64-vCPU host.
A shift into the left sibling moves keys out of a leaf's bottom, which
readers that only chase right cannot follow; every descent, optimistic
read, cursor hop and parked-cursor resume re-checks the leaf's lower
fence and re-descends (DST planted bug 22 removes the resume's check;
`test_sim_btree_scan` catches it).

1.57 compared this design against RethinkDB's B-tree
(`src/btree/`, `src/buffer_cache/`) and borrowed six things.

**Every entry is bounded by the page.** RethinkDB caps a leaf entry at
1/8 of a page (`leaf_epsilon`), and every split and merge guarantee
follows from that bound. sqlxtc had no bound: a 2 KB row could make a
4 KiB leaf unsplittable, and an indexed TEXT value over 1 KB overflowed
the split's separator buffer. Now `bt_max_key()` and `bt_max_inline()`
derive the limits from the page size (4 KiB pages: 497-byte keys, 1008
bytes of key plus value inline), every call checks them before touching
anything, and leaves split **by bytes**, choosing the cut nearest half
that leaves room for the row being inserted (`btnode_split_ex`).

**Large values live out of line.** RethinkDB's blob stores a small
value inline and a large one in dedicated blocks referenced from the
leaf. sqlxtc does the same in one level: a value above the inline bound
is written to data pages first, and the leaf keeps a bounded reference
(flagged by the high bit of the slot's length field, so inline pages are
unchanged). Lookups and cursors reassemble it, checksum-verified; a
replace or delete frees the old pages only after the reference is gone,
while splits and merges only move the reference. B-tree values go up to
65535 bytes (the API's 16-bit length); the SQL engine above it stores at
most 4096 bytes per row and refuses a longer one with "row too large"
(see KNOWN_ISSUES).

**Index keys of any length.** Keys do not go out of line: every
separator, fence and cursor position is a whole key, so a key stays
within `bt_max_key()`. An index key tuple has no such bound (a TEXT
value takes its own length), so the engine stores a long one truncated:
its first `bt_max_key() - 21` bytes (476 on 4 KiB pages) and a keyed
SipHash-1-3 of the whole tuple (see "Keys" below). Every row is indexed
whatever the length of its key, a lookup by a 3000-byte value finds its
row, and a UNIQUE column refuses a second copy of it. An entry match is
only a candidate: the row's whole key decides, so two values that share
their first 476 bytes are different keys. Until 2.3.0 a key longer than
`bt_max_key()` was not indexed at all; see KNOWN_ISSUES.

**Writers do not hold the root.** RethinkDB's write descent keeps the
root write-locked across a child read, which serializes every later
operation (it compensates with page snapshots and eight shards per
table). sqlxtc's delete did the same; it now descends with shared
latches and takes only the leaf exclusive, which multiplied concurrent
delete throughput across four loops by eight.

**Questions about the whole tree are answered from the tree.**
RethinkDB keeps a population block and samples separator keys for
split points. sqlxtc's INSERT used to scan the whole table for the
largest rowid; `bt_seek_lt` answers it in one descent, so a single
INSERT takes the same 0.2 ms at 100k rows as at 1k (it was 9.6 ms).

**Split points come from the tree's own separators.** RethinkDB's
`get_distribution` samples the separator keys of the top levels to
estimate a key distribution in a handful of page reads. sqlxtc's
`bt_sample_keys` does the same, and the morsel-parallel scan cuts its
rowid range at those points instead of uniformly, so a table with
skewed rowids still splits into even morsels (1M rows, 90% of them in
the top 1% of the rowid space: the largest morsel went from 14.5x the
mean to 1.09x, and the 8-worker scan from 197 ms to 59 ms).

**Every node is checked after every change, in test builds.** RethinkDB
validates nodes after each mutation in debug builds. `btnode_check`
verifies a node's layout, space accounting, key order, fence
containment and out-of-line references; `-DBT_CHECK`, which is on
automatically under the deterministic simulator, runs it at every
mutation point, so a structural bug is reported at the operation that
caused it and pinned by a replayable seed.

What was deliberately *not* borrowed: per-entry replication timestamps
and in-page tombstones (backfill for replicas; the WAL is sqlxtc's
change stream), top-down proactive split/merge with root write locks
(strictly less concurrent than B-link), page-level copy-on-write
snapshots (sqlxtc has row-level MVCC), the log-structured serializer
(sqlxtc has a WAL with page LSNs), and the 250-byte key cap (sqlxtc's
16-bit keys with prefix compression are better; the page-derived bound
replaces it).

## Transactions and isolation

Every client connection has its own transaction (whatever `--threads`
is): its uncommitted writes are buffered privately and are invisible to
other connections until COMMIT, and ROLLBACK discards only its own
writes.

A statement outside BEGIN ... COMMIT is atomic too.  One that writes a
single row commits it directly, unless one of its reads failed (a
correlated subquery that could not read its table): then it commits
nothing.  One that writes more (a multi-row
UPDATE, DELETE, INSERT ... SELECT or INSERT VALUES, or an UPDATE that
moves a primary key) runs as an implicit transaction at SNAPSHOT
isolation on the statement's own snapshot, and commits all of its rows
at one timestamp or none of them: a read error, a UNIQUE violation, a
row too large, or a kill of the connection partway leaves the tables as
they were.  An INSERT that loses a key race to another session is
re-run and reports `UNIQUE constraint failed`, as PostgreSQL does.  Two
multi-row statements that take the same rows in opposite orders can
deadlock; the youngest fails with `could not serialize access`.  The
commit costs one fsync while the statement's buffered rows stay under
256 KiB; a larger statement spills, and each spilled row then waits for
its own fsync, about the speed of one commit per row.  An UPDATE,
DELETE, INSERT ... SELECT or INSERT VALUES changes at most 100,000 rows;
one over that fails with `too many rows` and changes nothing.

| Level | Reads | Write-write conflicts | Selected by |
| --- | --- | --- | --- |
| SNAPSHOT (default), REPEATABLE READ | one snapshot per transaction | the second writer of a row waits for the first; if the first commits, the second's statement fails | default / `BEGIN ISOLATION LEVEL REPEATABLE READ` |
| READ COMMITTED (READ UNCOMMITTED is the same) | a fresh snapshot per statement | the second writer waits, then re-runs its statement on a fresh snapshot (up to 8 times) | `SET TRANSACTION ISOLATION LEVEL READ COMMITTED` |
| SERIALIZABLE | one snapshot per transaction | as SNAPSHOT, plus SSI: a dangerous read-write pivot (write skew) fails the COMMIT | `BEGIN ISOLATION LEVEL SERIALIZABLE` |

The statements accepted over the wire are
`BEGIN [TRANSACTION] ISOLATION LEVEL <level>`,
`SET TRANSACTION ISOLATION LEVEL <level>` (inside a transaction, before
its first query) and
`SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL <level>`
(the connection default).

Since 1.58 every write takes a *row write intent* before it touches the
row, much as PostgreSQL takes a tuple lock. A second transaction that
writes the same row parks its fiber until the holder commits or rolls
back. Then it either proceeds (the row did not change, or READ COMMITTED
re-runs the statement), or fails the statement with `could not serialize
access due to concurrent update`. A wait-for cycle (A holds r1 and wants
r2, B the reverse) fails exactly one of them, the youngest, within
microseconds. After such a failure the transaction is aborted, as in
PostgreSQL: later statements fail with `current transaction is aborted`
until ROLLBACK, and a COMMIT reports the failure rather than committing
the rest. The commit-time first-committer-wins check stays as a backstop
and is the only conflict check SSI adds to. Before 1.58 conflicts were
found only at COMMIT, so a TPROC-C client lost its whole transaction
after doing all of its work; finding them at the statement made 8 and
32 connections faster than 1, not slower.

The intent waits are fiber naps counted in nap time, with no clock read
and no random backoff, so they replay deterministically under the
simulator.

Snapshots are taken from a *read horizon* that trails commits still
writing their log record or applying their versions, so a snapshot
never sees part of a transaction, and a row never appears inside a
running snapshot. COMMIT returns once the commit is durable and visible.

## Durability and I/O errors

A commit is acknowledged only after its log record is written and
`fdatasync`'d (group commit amortizes the fsync across concurrent
committers). If a log write or fsync fails -- ENOSPC, EIO, a file-size
limit -- every commit in that batch gets an `I/O error` reply and the
log **fail-stops**: the server refuses every later write with the same
error (reads still work) until it is restarted. After a failed fsync the
kernel may have dropped the dirty pages it could not write, so retrying
cannot make the earlier writes durable; restarting replays the log,
which holds exactly the acknowledged commits.  A failed fsync of the
log's directory counts the same when a commit depends on the name it
makes durable (a new log segment, or the rename that installs a
compacted log): the log fail-stops before any frame goes into a file
whose name a crash could lose, and the server logs the directory and
the error at WARN.  A clean shutdown whose flush fails does not mark
the store clean, so the next start rebuilds the page file rather than
trust it.

The page file can fill first.  The buffer manager writes dirty pages
back to make room long before the log segment is full, so a disk that
fills shows up there first.  The first page write-back that fails
(ENOSPC, EIO) fail-stops the log in the same way: the server writes
`sqlxtc: a page
write-back failed (page N of file F): the store is read-only until
restart, which replays the log` to stderr, every later write gets the
`I/O error` reply, reads keep working, and the shutdown does not mark the
store clean.  No dirty page is written back again (a retry cannot make
an earlier failed write durable, and a full disk does not drain by
retrying), so a statement that needs a page the pool cannot free fails
with the error instead of waiting.  A restart replays the log and has
every acknowledged row; it needs no space to start (its page file starts
empty after the unclean close), and writes fail again once the disk is
full again.

A commit whose log record is durable has happened, even if writing its
superseded version into the page file then fails.  The client is told
the commit succeeded, the server fail-stops as above, and every later
write, and any read of an older snapshot that needs that page file,
gets `I/O error: a committed change could not be written to the page
file; the change is committed (a restart recovers it) and the database
is read-only until restart`.  The restart replays the commit.

**Page checksums (1.60).**  After a clean shutdown the next start trusts
the page file's indexes rather than rebuild them, so the page file must
not lie.  Every page carries a CRC32C of its bytes and the low 32 bits of
its own page id, in 8 bytes of the node header (PostgreSQL's
`data_checksums`, InnoDB's page checksum).  The buffer manager writes
them into the image it writes out and checks them on every read from
disk, before the page is used for anything, including routing a B-tree
descent.  So a flipped bit, a torn write, or a page written at another
page's offset (a misdirected write) is refused, never served.  The
statement gets an error, `page checksum mismatch at pid N`, never the
data, and the engine fail-stops its log exactly as for a failed log
write: later writes are refused, no checkpoint replaces the log, and the
shutdown does not mark the store clean.  The page file holds only the
indexes and superseded versions: every start replays the log from the
flush boundary, and the start after the damage discards the page file
and rebuilds the indexes from the row log, so the restart repairs it.
A commit is logged before it is applied, so a commit whose apply reached
the damaged page reports the error but is in the log, and it is there
after the restart (an error that is not a "not committed" answer, as
with a failed log fsync).  Run files carry the same checksum, but a run
is the only copy of its rows, so a damaged run page is not repaired by
a restart: its message names the run file (see the refusals under
"On-disk format").
The CRC32C is the log's (hardware-accelerated on x86-64 SSE4.2 and
ARMv8).  A header checksum does not catch a *lost* write, a page that
still holds an older, intact image of itself.  That would take a
checksum held by the parent (TigerBeetle, ZFS), which an update-in-place
tree pays for with a parent write on every page write-back.
`test_page_checksum` and `test_page_cksum_more` cover a bad byte, a
torn write, a misdirected write, a damaged fence and right link, a
damaged superblock, the restart that repairs it, and a 1.59 store.

The row log keeps its newest rows (the nursery) in memory and in the
write-ahead log, and a background checkpoint flushes them into a run
file once the log written since the last flush passes `--checkpoint-mb`
(default 64 MiB) or the nursery passes 65536 rows or 32 MiB of records.
Commits keep running during a flush, and the log segments below the new
flush boundary are unlinked at the next segment roll.

**Every start replays the log from the flush boundary**, after a clean
close as after a crash, so nothing the start does rests on what the
close managed to write: a close whose flush failed leaves a store that
is still clean, and the start reads the nursery back out of the log.
That replay is one nursery of log, not the whole database.  A clean
close keeps it short rather than skips it: when the nursery holds a
sixteenth of its bound (4096 rows or 2 MiB by default) or the replay
would read 4 MiB of log or more, the close flushes the nursery first,
rolling the log first in the second case so the boundary lands at a
fresh segment's start.  The next start then replays one checkpoint
frame and no row.  Below both thresholds the nursery stays in the log,
where the replay is already short, because a flush at every shutdown
would add a run file per restart and every lookup probes each run until
phase (d) merges them.  The page file holds the secondary indexes and,
until phase (c) of the storage redesign replaces them with
before-images in the log, the superseded versions of rows that older
snapshots read; every current version is in the row log.  After a
crash the page file starts empty (no snapshot survives a crash) and
the indexes are rebuilt from the row log, which takes time
proportional to the table and to the number of indexes on it; a clean
close lets the next start trust them instead.

Measured on a 48-CPU x86-64 host at 1-minute load average 9.7-11.0
(shared with other work, so these are not best-case figures), with a
4096-frame pool and a store of 1,000,000 rows of about 230 bytes:

| indexes on the table | crash open |
| ---: | --- |
| none (the primary key only) | 200-205 ms |
| two secondary (one single-column, one composite) | 1,511-1,582 ms |

So the start's fixed work (opening the runs and replaying the nursery)
is about 0.2 s per million rows, and each secondary index adds about
0.65 s per million rows on top.  Both scale with the table: a 250,000-row
store of the same shape took 249 ms with no index and 585 ms with the
same two.  Budget a crash restart of a 10-million-row table with two
indexes at about 15 s, and size the supervisor's start timeout for it.
Phase (f) of the storage redesign replaces the rebuild with index redo,
which makes the restart O(nursery) like the rows.

A clean close drops every superseded version too, so no snapshot
survives a restart of either kind: an `AS OF` read at a time from
before the restart reads the rows as they are now (a deleted row as
absent), with no error.
(The in-place recovery path that would trust the page file and its
double-write buffer exists and is tested, but the server does not use
it.)

### Seeing the row log's shape: SHOW STORAGE

A number from this store means one thing when the rows it touched are
in the nursery and another when they are in a run file, so the server
answers one request about the store itself.  `SHOW STORAGE` (like `SHOW
PROCESSES`, answered by the connection before the SQL engine sees it,
and matched without regard to case) returns a single row:

| column | what it is |
| --- | --- |
| `nursery_rows` | the rows in the row log's nursery now |
| `runs` | the run files on disk |
| `flushes` | the nursery flushes since this start |

All three read 0 while no store is open.  The concurrency bench
(`bench/run_concurrency.sh`) prints the row before and after every
shape it times, so no measurement is read without the store's shape
beside it.

### What this release's store is slower at

Phase (b) moved every current version out of the B-tree into the row
log, and two costs of that are left for the phases after it.  Measured
against the last release's store on a dedicated 32-vCPU x86-64 host
(nothing else running, performance governor, transparent hugepages and
NUMA balancing off), 5 interleaved rounds, 8 loops and 64 connections,
a fresh 200,000-row store per round, 20 s per shape; medians:

| shape | median change |
| --- | ---: |
| point read | -4.2% |
| 100-row range scan | **-27.8%** |
| UPDATE, fsync each | -5.9% |
| INSERT, fsync each | -0.9% |
| DELETE, fsync each | -5.8% |
| the mixed shape's five parts | -3.6 to -4.8% |

The mixed shape's p99 is better, not worse (9.4 ms against 17.8-18.3
ms), and each shape's run-to-run spread is tighter.  Over a 10-minute
mixed run the whole throughput settles about 17% below the old store's
and stays there, on less than half the disk (3.5 GiB against 7.8 GiB).

The range scan is the one shape well outside the rest, and the two
reasons are known.  Every lookup probes every run file, and this release
merges none of them, so the cost grows with the run count (the
10-minute run ends at 191 runs); phase (d) of the storage redesign
merges runs.  And a row read from the nursery costs about twice the
instructions of a row read from a run, because the scan takes a stripe
lock per nursery row; phase (c)/(d) changes those frames' lifetime so a
scan takes none.  Both are deliberate for this release, and the only
shapes they slow are read shapes: a commit costs what it did before
(measured separately, with the same wall time per commit and fewer
instructions).

## Stopping the server

SIGTERM or SIGINT starts a clean stop.  The server stops accepting
connections, then closes every open one before it touches the store:

- A statement that is running finishes, and its reply is sent.
- Every request the connection has not started yet, including one the
  client already sent, gets `{"err":"server shutting down"}`, and then
  the connection is closed.
- An open transaction is rolled back, as when a client disconnects.  A
  `COMMIT` sent after the signal is refused like any other request, so
  its transaction did not commit.  A `COMMIT` or an autocommit write
  whose reply the client never got may or may not have committed, as
  after any lost connection: check after reconnecting.
- An idle connection closes at once.

A connection still running a statement 5 s after the signal is
cancelled.  A statement runs with cancellation deferred, but its scans
and joins check for a pending cancel every few hundred rows, so a long
SELECT stops within a few milliseconds and the client gets `{"err":
"statement cancelled: the connection was killed"}`.  A write that has
not reached its commit by then commits nothing.  A statement that does
no row work for that long (sorting rows it already has) finishes before
the cancel takes effect.  Once every connection is closed the storage procs
stop, the store is flushed and closed, and the process exits 0.  If any
connection is still running 10 s after the signal (a statement that runs
that long), the server writes `sqlxtc: the drain timed out: N
connection(s) still running; exiting without closing the store` to
stderr and exits 1 without closing the store.  The next start recovers it as after a crash:
every acknowledged commit is in the log, and the indexes are rebuilt
from the row log.  A supervisor should allow a stop 15 s before it
escalates to SIGKILL, which has the same outcome.

A storage proc that exits while the server runs stops it the same way
(see "How libxtc concepts are applied"), and the exit status is 1.

## On-disk format (2.0)

A store is a page file (`NAME.xstore`, or the path given) and a
directory beside it, `NAME-wal`, that holds the write-ahead log's
segments (`wal-NNNNNNNN.log`), the row log's `MANIFEST` and its run files
(`rl-N.run`).  The rows live in the directory: never delete or move it
apart from the page file.  It holds the log segments (64 MiB each) back
to the flush boundary, plus the one that holds it, and every run file:
the runs hold every row version flushed since the store was made, and
this release never merges them (phase (d) of the storage redesign
does), so the directory grows with the write volume rather than the
live data.  Size the disk for it.  A start refuses a page file that has been
written beside a directory with no `MANIFEST` or no log segment, and
refuses it again at every later start; it does not open an empty store
over it.  A store from before the row log (sqlxtc as shipped in libxtc
v2026.11.23, 2.1.x, and earlier: a page file and a one-file log at
`NAME-wal`) is refused by name and not converted; see "Upgrading from
an older store" below.

A refused start changes no file, so each of these steps can be tried
and undone:

- **`NAME-wal` missing, or without a `MANIFEST`.**  Put the directory
  back, from wherever it went or from a backup, and the store opens
  with every row.  To accept the loss instead, move the page file AND
  the directory aside together and start a new store.  Removing the
  page file alone is enough only when the directory is gone: one left
  holding run files its `MANIFEST` no longer names is refused in its own
  right (`sqlxtc row log: DIR/MANIFEST is missing but the directory
  holds N run files`), since those runs hold rows nothing can reach
  without it.
- **The log ends short of the clean close's tail** (below).  Restore
  the missing segments.  To accept losing the commits they held,
  truncate the page file to 0 bytes: the start then rebuilds it from
  the row log that is left and runs with what that log holds.
- **The segment that holds the flush boundary is missing** (after a
  crash, or with every segment gone and the `MANIFEST` kept).  Only
  restoring that segment opens the store; removing or truncating the
  page file does not.  The run files cannot be opened without it, so
  the alternative is to move the store aside and start a new one.
- **A run file the `MANIFEST` names cannot be opened**: `sqlxtc row
  log: DIR/rl-N.run, named by the MANIFEST, cannot be opened (REASON)`.
  A run holds the only copy of the rows flushed into it, so restore
  that file from a backup.  There is no salvage without it, as for a
  lost boundary segment.
- **A run page fails its checksum.**  If the page holds catalog rows,
  the start is refused: `sqlxtc row log: page P of DIR/rl-N.run fails
  its checksum or cannot be read`.  Otherwise the store opens, and the
  first read of a row on that page gets `page checksum mismatch at page
  P of DIR/rl-N.run: the row log is damaged ... a restart does not
  repair it`, also written to stderr.  From then on every read fails
  and the store is read-only until restart, and every start fails the
  same way.  Restore `rl-N.run` from a backup.
- **A frame in the middle of the newest segment does not check**:
  `sqlxtc wal: DIR/wal-N.log: a frame that does not check with whole
  frames of the log after it: the damage is inside the log, not a torn
  tail`.  A crash, a `SIGKILL` or a power cut leaves a partly written
  frame, which the start cuts the log at: the frame's own bytes hold a
  512-byte sector of zeros, so the write never reached it and nothing
  past it was acknowledged.  This refusal is the other case, a frame
  whose bytes were all written and then changed (a bad block, a flipped
  bit, a lost write), the newest frame included, whose commits the
  store acknowledged, so the start refuses rather than drop them.  Restore the
  segment from a backup.  To accept losing every commit from the damaged
  frame on, there is no supported step: move the store aside and start a
  new one.

  When the start CUTS the log instead (the first case), and whole frames
  follow the cut, it says so at `WARN`:

  ```
  sqlxtc wal: DIR/wal-N.log ends at 0x1e00c: 99 whole frames (117513
  bytes) past it were discarded as an interrupted write
  ```

  An operator can then compare that count with what the application
  believes it committed, which matters for the limit described under
  **Log** below: after an ordinary crash those frames were never
  acknowledged, but for a row carrying sector-aligned runs of zeros they
  may have been.  Nothing follows the cut after a plain crash or a clean
  close (the log ends in the preallocated zeros), so that case is silent
  and the line does not appear at every start.
- **A page file of the older format beside a row-log directory**
  (`NAME.xstore was written by an older sqlxtc`): the page file and the
  directory are from different stores.  Put back the page file that
  belongs to the directory, or remove it, and the start rebuilds the
  indexes from the row log.

### Upgrading from an older store

There is no migration.  A store written by sqlxtc as shipped in libxtc
v2026.11.23, 2.1.x, or earlier keeps its rows in the page file and its
log in one file at `NAME-wal`.  This build refuses it by name and
leaves both files as they were.  To move the data, run the older
server on the old store, read every table out, and load it into a new
store with this server:

1. Start the older server on the old store, read-only in practice (send
   it no writes).
2. List the tables.  The older server cannot: it has no `sqlite_master`,
   `sqlite_schema` or `PRAGMA table_list`.  Take the names from the
   application's own schema (its `CREATE TABLE` statements).
3. For each table, `PRAGMA table_info(NAME)` gives the columns and the
   primary key, and `SELECT * FROM NAME` gives the rows.
4. Start this server on a new path, run the application's `CREATE TABLE`
   and `CREATE INDEX` statements, and insert the rows (in transactions
   of a few thousand rows; a request carries at most 32 parameters).

Keep the old store until the new one has every row (`SELECT count(*)`
per table on both).

The page file's format below is the one 2.0 writes and reads.  It is
frozen: a change to anything below bumps the version field named with
it, and an older page file is rebuilt from the row log rather than read
in a format it was not written in.  All integers are little-endian unless
marked BE; keys compare as unsigned bytes (`memcmp`).

**Page file.**  Fixed-size pages, 4096 bytes by default (`page_size`
in the superblock; 512 to 65535).  Page *n* is at offset *n* x
page size.  A store holds at most 2^32 - 1 pages: child and sibling
page ids are 32 bits.

*Page 0, the superblock* (`btree.c` `struct bt_super`):

| offset | bytes | field |
| ---: | ---: | --- |
| 0 | 4 | magic `XBT3` (0x58425433) -- **the page-format version** |
| 4 | 4 | page size |
| 8 | 8 | root page id |
| 16 | 8 | height (levels; 1 = the root is a leaf) |
| 24 | 8 | clean: 1 if the page file was flushed and closed cleanly |
| 32 | 8 | commit clock at the clean close |
| 40 | 64 | 8 engine words: index trust tag (`XS_IDX_FORMAT`, **the index-entry version**) at word 0, the log's end at the clean close (a log address: segment number and offset) at word 1, words 2 to 4 unused (they held the one-file log's tail through 2.2, and word 4 set is how an older page file is told apart), stale index entries at word 5 |
| size - 40 | 8 | page checksum: CRC32C of the page with these 4 bytes as zero, then the page id (0) |
| size - 32 | 32 | freelist trailer (a clean close only): magic `XFL1` (4), page size (4), first chain page (8), free page ids (8), chain pages (8) |

A start trusts the page file only if the magic is `XBT3`, the checksum
holds and *clean* is 1; anything else (a crash, a 1.59 `XBT1` or 1.60
`XBT2` store, a damaged page 0) discards the page file and rebuilds it
from the row log.  After a clean close the log must end where the close
recorded; a log that ends anywhere else has lost segments, and the start
is refused (see above for what to do).

*B-tree node* (every other page that is not out-of-line value data):
a 48-byte header, a slot array growing up, and cells growing down from
the end of the page.

| offset | bytes | header field |
| ---: | ---: | --- |
| 0 | 8 | page LSN (the log record that last changed it) |
| 8 | 4 | page size |
| 12 | 4 | right sibling page id (0 = none) |
| 16 | 2 | slot count |
| 18 | 1 | 1 = leaf, 0 = internal |
| 19 | 1 | 1 = unlinked by a merge (dead) |
| 20 | 2 | heap bytes in use |
| 22 | 2 | lowest cell offset |
| 24 | 2 | prefix length *P* |
| 26 | 8 | lower fence offset and length, upper fence offset and length (length 0 = infinite) |
| 34 | 4 | insert history (slot after the last insert, run length) |
| 40 | 4 | CRC32C of the page with these 4 bytes as zero |
| 44 | 4 | low 32 bits of the page's own id |

A node owns the keys in (lower fence, upper fence].  *P* is the length
of the fences' common prefix; every key in the node starts with those
*P* bytes (taken from the lower fence) and stores only the rest.  A
10-byte slot per entry, sorted by key:

| bytes | slot field |
| ---: | --- |
| 2 | offset of the cell (the key suffix, then the value) |
| 2 | key suffix length |
| 2 | value length; bit 15 set = the value is an out-of-line reference |
| 4 | first 4 bytes of the key suffix, BE, zero-padded (the search head) |

Every byte of a node page outside the header, the slots, the fences and
the live cells is zero (2.0; `test_page_bytes`).

A leaf maps a key to its value.  An internal node maps separators to
4-byte child page ids: slot 0 is the child for keys at or below the
first separator and is stored with an empty suffix; slot *i* holds
separator *k_i* and the child for keys in (*k_i*, *k_i+1*].  A
separator is the shortest key between the last key of the left child
and the first key of the right one (suffix truncation) and is the
left child's upper fence and the right child's lower fence.

*Out-of-line value page* (`btovf.h`): page LSN (8), magic `OVF1` (4),
payload length (4), the checksum and page id at offset 40 as above,
payload from offset 48.  The leaf holds a reference: tag 0x5F, page
count, 2 reserved bytes, total length (4), checksum (4), then the page
ids (8 bytes each).

*Freelist chain page* (free pages that hold the saved freelist; read
only at a trusted start, after the trailer named them): LSN slot (all
ones, 8), magic `XFL1` (4), count (4), next chain page (8), page ids (8
bytes each).  A malformed chain loads nothing (the pages stay unused).

**Log.**  A run of segment files `wal-NNNNNNNN.log` (64 MiB each by
default), numbered consecutively.  Each begins with a 4096-byte header
block: magic `SXWALSEG` (8), version (4), segment number (4), the first
LSN its frames carry (8), its offset in the log (8), CRC32C of those 32
bytes (4), zeros.  A log address is the segment number (32 bits) and the
byte offset in it (32 bits) of a frame's body.  The frames follow the
header.  A frame is `[LSN:8][length:4][body][checksum:8]`; the checksum
is `0x43524332` ("2CRC") in the high 32 bits and the CRC32C of the LSN,
length and body in the low 32.  In a segment of version 2 or 3 the
frame's bytes are cut into 512-byte blocks counted from the frame's
first byte, byte 0 of each block is the stamp `0xA5`, and the other 511
carry the frame; the checksum is written little-endian, so the frame's
last byte is `0x43`.  In version 3 a frame's first stamp is `0x5A`
instead when the flush that wrote it started once everything before it
was durable (a flush boundary); every other stamp stays `0xA5`.  A frame
of a 100-byte body takes 121 bytes, one of 2048 bytes 2073.  A segment
of version 2 (written by v2026.12.04 and the main branch before it)
holds the same frames with no flush boundary marked; one of version 1
(libxtc v2026.12.03 and earlier) holds them without the stamps, and a
frame whose checksum is the 64-bit FNV-1a of the same bytes is a 1.58
frame.  All are still read, and the open writes new frames only to a
version 3 segment (it starts one when the newest is older).

The first frame that does not check ends the newest segment, but only
when nothing acknowledged follows it.  A failing frame whose stamps and
last byte are all present, by the length it carries, was written whole
(a write cut short leaves a sector of zeros where a stamp or the last
byte should be), so it changed at rest and the start is refused.
Otherwise a frame carrying any later LSN is searched for past that
point; with none, nothing whole follows and the log ends there.  With
one at offset `h`, the start walks the whole frames from `h` on, and a
flush boundary among them (version 3) means the failing frame was
durable before it, so the start is refused.  Otherwise the failing
frame's extent is the bytes from its start to `h`, and the start asks
whether some 512-byte sector of the FILE has its bytes inside that
extent all zero.  One such sector means the write that should have put
the frame there did not reach it, which is a torn write: the log ends
there, and none of the frames after the hole was acknowledged, because
the write they belong to never returned.  **So a power cut does not
cause this refusal**, even though it can leave a later sector of one
group-commit write durable and an earlier one not: a write that was cut
short has no boundary after its hole, since the next boundary is
written only once the write is durable.  With no zeroed sector the
frame's bytes were written and then changed, which is damage at rest (a
flipped bit, a bad block), so the start is refused (`the damage is
inside the log, not a torn tail`) rather than drop the acknowledged
commits behind it.  The rule holds because a device persists a sector
all or nothing, no byte past the log's durable end is ever non-zero
(the zero fill ahead of the end, and a segment file zero-filled before
its first frame), at most one write is in flight over that end, and
every sector a written frame reaches holds a non-zero byte of it: a
file sector's share of a frame is the frame's start (a stamp), its end
(the `0x43`), or 512 bytes of its middle (one stamp).  The reader also
checks every stamp, so a frame of zeros whose middle sector was never
written does not check either.

**What the stamp closed.**  Before it (version 1 segments) the last of
those properties did not hold, so a frame that legitimately held an
all-zero sector answered "torn" however it was damaged, and one flipped
bit in it, after a crash, ended the log there and dropped every commit
after it, silently.  A frame that started in the last 1 to 7 bytes of a
sector with the low bytes of its LSN zero did the same, whatever its
row.  Measured over the logs of 200-row stores of each shape, after a
crash, by walking every frame and counting the frames whose extent has
an all-zero sector, and by flipping one bit 25, 50 and 75% of the way
through the log and opening the store:

| the store's rows | frames | frames the rule misreads, version 1 | version 2 | a flipped bit at 25/50/75%, version 1 | version 2 |
| --- | ---: | ---: | ---: | --- | --- |
| text and integers, 20-300 bytes a row | 201 | 0 | 0 | refused, refused, refused | refused, refused, refused |
| 24 mostly-zero INTEGER columns a row | 201 | 0 | 0 | refused, refused, refused | refused, refused, refused |
| an all-zero BLOB of 700-1300 bytes a row | 201 | 164 (81.6%) | 0 | refused, opened with 100 of 200 rows, opened with 150 | refused, refused, refused |
| a 1024-byte zero-padded binary record a row | 201 | 200 (99.5%) | 0 | opened with 50, refused, opened with 151 | refused, refused, refused |
| a 2048-byte zero-padded binary record a row | 201 | 200 (99.5%) | 0 | opened with 50, 100, 151 | refused, refused, refused |

(A version 1 store that refused a flip on a misread shape had the bit
land in one of the few frames whose extent held no zero sector.)  The
frames of a version 1 segment keep that limit when this build reads
them, since their bytes are what they are; every frame this build
writes is stamped.  The open also logs at `WARN` how many frames and
bytes it discarded whenever whole frames follow the stop, so a
truncated history is visible rather than looking like a clean start.

**What the whole-frame rule and the boundary closed.**  In v2026.12.04
(version 2) three kinds of damage at rest still read as a tear, and the
open dropped acknowledged commits without a word.  On a 60-commit log: a
flipped bit in the newest durable frame, with nothing whole after it,
opened with 59 commits; flips in two adjacent frames, whose second was
the one the search looked for, opened with 29; the aligned 4 KiB block
holding frame 30 zeroed (a lost write) left a zero sector and opened
with 18.  All three are refused now.  What still reads as a tear is
damage that leaves a zero sector in the frames of the last group commit
(no boundary follows it) and a flipped bit in the newest frame's length
field that makes it claim more than was written; each loses at most the
frames from the damage to the end, which the `WARN` line counts when
whole frames are among them.  A version 2 segment has no boundary to
read, so a zeroed block in it still reads as a tear.

The stamp costs one byte per frame and one per 511 bytes of it (0.8% of
the log at 100-byte bodies, 0.26% at 2 KiB), and no measurable commit
throughput: within the run-to-run spread on ext4 and XFS, 1 to 64
committers, text and zero records.  A build older than the stamp
refuses a version 2 segment, and a build older than the boundary a
version 3 segment, as damaged (`no valid segment header`) rather than
misread it.

A frame that does not check in an
older segment is damage too, and so is a missing segment or a header
that does not check.  A body is a
run of records, each `[type:1][txn id:8][previous LSN:8]` and then:

| type | record | after the header |
| ---: | --- | --- |
| 1, 3, 4, 7 | begin, commit, abort, end | nothing |
| 2 | update | page id (4), table id (4), rowid (8), commit stamp (8), flags (1), redo length (2), redo, undo length (2), undo |
| 5 | compensation | undo-next LSN (8), then as update without the undo |
| 6 | checkpoint | commit clock (8), start LSN (8) (a flush logs one so the clock survives the segments it deletes) |
| 8 | page image | page id (4), image length (2), the page (in the page-file format) |

The log carries rows, not pages (page images are written only by the
in-place recovery path, which the server does not use), so it is
independent of the page format.  The record types and their layouts are
the log format; a new type or field is a log-format change and needs a
new segment-header version with it.

**Row log.**  `MANIFEST` is a short text file: `sqlxtc-manifest 1`, then
`next <next run id>`, `boundary <flush boundary, a log address, hex>`,
one `run <id> <level> <slot> <rows> <header crc>` line per run, and
`crc <CRC32C of every byte before it, hex>`.  It is replaced whole:
`MANIFEST.tmp` written and fsynced, renamed over it, the directory
fsynced.  A start opens every run it names, deletes run files it does
not name, and replays every committed frame of the log from the
boundary.  A run file holds the current versions of a set of rows,
sorted by table id and rowid, in pages of the page file's size, each
sealed with the same page checksum (`run.h`): a header page (magic
`XRUN`, version 1), data pages of one table each, and a footer with the
table directory and the Elias-Fano rowid index.  A run is written once
and never changed.

**Keys.**  A row version is `[table id:4 BE][rowid:8 BE, sign bit
flipped][~commit stamp:8 BE]`, value `[flags:1][record]` (the record in
SQLite's record format).  An index entry is `[0xFE][index id:4
BE][column elements][rowid:8]` with an empty value; its encoding is
versioned by `XS_IDX_FORMAT` (4), stored in the superblock's trust tag:
a different value rebuilds every index from the rows at the next start.
Format 4 has format 3's entries.  It moved so that a store whose
indexes a v2026.11.29 to v2026.12.03 close kept is checked against its
rows once, then rebuilt (see the known issue on rows written twice in
one transaction).

The column elements are an order-preserving, self-delimiting encoding
of the values (`xs_tup_elem`: SQLite's cross-class order, 3 and 3.0
alike, TEXT and BLOB with 0x00 escaped and a 0x00 0x00 terminator), so
memcmp order over entries is the index order.  When the elements take
more than P = `bt_max_key()` - 21 bytes the entry is truncated:

| form | key |
| --- | --- |
| whole | `[0xFE][index id:4][elements, at most P bytes][rowid:8]` |
| truncated | `[0xFE][index id:4][first P bytes of the elements][SipHash-1-3 of all the elements:8 BE][rowid:8]` |

A truncated entry is exactly `bt_max_key()` bytes long and a whole one
at most 8 bytes shorter, so the length tells them apart.  The hash key
is 128 random bits per index, drawn at CREATE INDEX and kept in the
index's catalog row (`<k0>,<k1>` in hex after the kind); an index made
before format 3 has key 0, 0.  The order is exact except among
truncated entries that share their first P bytes: readers re-check
every candidate against its row, and an index scan re-sorts each such
group by whole key.  The HASH index planned for a later release hashes
the same element encoding with the same keyed SipHash-1-3.

What to bump: the superblock magic for anything in the page file
(header, slot, cells, fences, separators, child ids, the out-of-line
and freelist pages); `XS_IDX_FORMAT` for the index-entry encoding,
the truncation rule, or the hash; the segment header's version for the
log, `MANIFEST`'s first line for the manifest, `RUN_VERSION` for a run.

## Buffer replacement: HOT/COOL and CLOCK

### Sizing the pool

The pool's size decides whether reads come from memory or from disk, so
it is the one setting worth getting right first.  The buffer manager's
own default is 256 pages (1 MiB), which is far too small for a store of
any real size: a 10-warehouse TPROC-C run (about 7 GB) measured six
times the throughput on a pool that held its working set, and spent most
of its CPU in the CLOCK sweep at the default because every allocation
had to evict first.

So a server given no `--storage-frames` sizes the pool from the store it
opens AND from the memory it may use: a quarter of the bytes of the page
file and the run files, but never more than a quarter of the process's
memory cap nor 1 GiB of frames, and never below 256 pages.  Those files
are every
byte a read can touch (the nursery is in memory, and the log segments
are read only by the start's replay, once, in order), so a pool holding
all of them never evicts.  A quarter, not all of it, because a server
must not claim memory in proportion to a disk that may be much larger
than RAM; an operator who wants the whole store resident passes
`--storage-frames` and is told the number to pass.

The memory bound matters because the store is not the only limit.  The
cap comes from `xtc_mem_max()`, which is the cgroup v2 `memory.max` of
the server's own cgroup when one is set and the host's physical memory
otherwise, so a container or a systemd unit with `MemoryMax=` is
honoured.  Without it a 275 MiB store chose a 68 MiB pool on every host,
and under `MemoryMax=64M` the start SUCCEEDED and the first table scan
was killed by the OOM killer: the pool is allocated but not touched until
a read needs a frame, so the server reports itself ready, accepts
connections, and dies under the first query that scans.  A quarter again,
because the nursery, the connections' buffers and the statements' arenas
are not in the pool.  Measured on that store, scanning 600,000 rows:

| `MemoryMax` | sized from the store alone | sized from both |
| --- | --- | --- |
| unconstrained | 68 MiB pool, scan completes | 68 MiB pool, scan completes |
| 512 MiB | 65 MiB pool, scan completes | 65 MiB pool, scan completes |
| 128 MiB | 68 MiB pool, scan completes | 32 MiB pool, scan completes |
| 64 MiB | 68 MiB pool, **OOM-killed on the scan** | 16 MiB pool, scan completes |
| 48 MiB | **OOM-killed** | 12 MiB pool, scan completes |

The 256-page floor is applied last, so a cgroup too small for even a
quarter of 1 MiB still gets a working store rather than a pool of no
frames.

The server logs what it chose, what the store needs, and which bound
decided:

```
xstore buffer pool: 662 pages (2 MiB), a quarter of the store; store pages and runs 10 MiB
xstore buffer pool: 4096 pages (16 MiB), a quarter of this host's memory; store pages and runs 275 MiB
```

The other two bounds read `the 1 GiB cap` and `the 256-page floor`.

An explicit `--storage-frames` is used exactly as given, with one
warning line when it is below the store, which names the value to pass:

```
sqlxtc: --storage-frames=256 (1024 KiB) is below this store's 2650 pages
of rows and indexes (10600 KiB): reads will evict; pass
--storage-frames=2650 to hold the store
```

Note that an explicit value is NOT bounded by memory: it is the
operator's deliberate choice, and the server does not second-guess it.

The size is chosen once, at the start, and does not change while the
store runs: the pool and its page table are one allocation, and growing
them would mean re-hashing the table under every reader and moving every
resident page, for a store that grows by a few MiB per nursery flush.  A
store that outgrows its pool by a lot does so over a session long enough
that a restart is reasonable, and a restart re-sizes.

### Placing the pool

On a host with more than one NUMA node, where the frames' memory sits
decides what a read costs.  The pool is one allocation that nothing
touches until a read needs a frame, so by default its pages land on the
node of whichever thread first touches each one, and the kernel's
automatic NUMA balancing may move them later.  `--storage-numa` takes
the choice instead, through
[`xtc_mem_map(3)`]({{ '/reference/api/xtc_mem/' | relative_url }}):

| `--storage-numa` | where the frames are |
| --- | --- |
| `off` (the default) | wherever the first touch put them |
| `local` | all on the NUMA node of the thread that opens the store |
| `interleave` | an equal run of frames on every node |

`--storage-huge` adds huge pages (transparent huge pages where the
kernel has no reserved pool).  A bound pool is not moved by NUMA
balancing.

The default stays `off`, because on the one two-socket host measured no
setting was a win and `interleave` was a loss.  The workload was an
8-million-key read-only tree that fits the pool, with every arm run in
turn within each repetition so all of them saw the same background
load (one run of four repetitions):

| loops | pool | lookups a second, 4 repetitions (millions) |
| --- | --- | --- |
| 16 on one node | `off`, first touched on that node | 6.4, 8.0, 6.9, 5.5 |
| 16 on one node | `off`, first touched on the other node | 6.7, 7.5, 7.0, 6.4 |
| 16 on one node | `local` | 9.0, 9.3, 4.7, 3.5 |
| 16 on one node | `interleave` | 7.3, 6.9, 6.9, 6.2 |
| 32 on both nodes | `off`, first touched on one node | 7.6, 6.7, 5.3, 7.5 |
| 32 on both nodes | `interleave` | 5.0, 4.4, 3.3, 2.5 |

`local` led `off` by 16 to 40% in the first two repetitions and trailed
it by a third in the last two, while another process took about 20 GB
of the host's memory.  A pool first touched on the other node (under a
local-allocation policy, so the kernel did not move it) read about as
fast as a local one, which suggests these lookups are bound by the
tree's latches and comparisons more than by memory latency.  An interleaved pool lost to
the default at 32 loops in every repetition.  The memory itself is not
in doubt: on the same host a dependent load from the other node's memory
took 1.6 times as long and a copy ran at 40% of the speed
([`xtc_mem(3)`]({{ '/reference/api/xtc_mem/' | relative_url }}) has the
figures), so a workload that misses in cache more than this one may
measure differently.

### Replacement policy

The default replacement policy combines a CLOCK hand, HOT/COOL retention
states, and a separate one-bit reference flag. These are complementary:
CLOCK determines which frame to inspect; HOT/COOL expresses retention
preference; the reference flag grants another chance to a recently used
page. With scan resistance enabled, a demand-loaded page enters COOL and
a second resident access promotes it to HOT. A scan need not promote
every page it reads into the hot working set.

`bm_opts_t.claim_threshold` controls an optional protection-work governor.
After that many HOT passes/demotions or reference-bit second chances in
one eviction call, the sweep stops honoring those preferences for its
next eligible victim. Pins, in-flight I/O, and reservation checks still
apply; dirty candidates require writeback. Zero preserves legacy
selection. The default is zero; 128 is a measured opt-in value, not a
universal recommendation. This option applies to CLOCK, not the optional
sampled-eviction implementation.

The governor limits time spent protecting candidates, **not total
allocation latency**. Pinned pages, writeback, competing allocators, and
retries can exceed the nominal budget. The cost is evicting useful pages
sooner. A near-full sequential hot-set fixture demonstrates sustained
churn with a small budget; a shorter individual sweep does not imply
less total work.

### Measuring the trade-off

The standalone `bm_sweep_bench` Makefile target compares thresholds in
one binary. Its positional arguments are threshold, duration in seconds,
disposable store path, frame count, page count, loop count, fiber count,
Zipf exponent multiplied by 100, direct-I/O flag, and seed. It validates
read-back page ids, requires sustained eviction during warm-up, and
reports one CSV row. It does not start the provider or trickler.

A FreeBSD 15.1 run on a 32-vCPU host on local NVMe used 4 KiB pages, 16 loops,
128 fibers, Zipf exponent 1.10, and a dataset 1.125 times the pool.
Thresholds 0 and 128 alternated over three repetitions each; measured
windows lasted 20 seconds after eviction warm-up. These measurements
precede the subsequent writeback-pinning and stale-load publication fixes;
they motivate the governor but are not qualification numbers for the
final release tree. Medians:

| Pool frames | Ops/s, 0 | Ops/s, 128 | Hit %, 0 | Hit %, 128 | p99.9 ms, 0 | p99.9 ms, 128 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16,384 | 2,954,644 | 3,869,069 | 99.0534 | 98.9779 | 5.888 | 4.864 |
| 65,536 | 2,268,189 | 5,103,385 | 99.2586 | 99.1795 | 8.704 | 4.096 |
| 262,144 | 1,669,002 | 6,330,307 | 99.4441 | 99.3374 | 11.776 | 3.584 |

At 16K frames, p99 **worsened from 2 us to 608 us** as misses crossed
one percent, despite higher throughput and lower p99.9. These are
read-only buffer-manager measurements, not SQL transaction results.
They do not establish write-heavy performance or device-level read
amplification. Quantiles in this table are histogram bucket lower
bounds, sampled in microseconds (the 1.59 benchmark; it now reports
bucket upper bounds in nanoseconds and the exact maximum). Independent fixed-duration arms execute different request
counts, not a lockstep request trace.

The added `bm_stats_t` counters describe successful CLOCK reclamations:
`allocs` counts successful eviction calls, `advances` their frame visits,
`adv_max` the largest such visit count, and `forced_claims` reclaims after
the budget expired. Failed calls and allocation retries are excluded;
`advances / allocs` is scan work per successful reclaim, not total I/O
amplification. The benchmark's sweep maximum includes warm-up.

### Checkpoint LSN continuity

This applies to the one-file log's compaction (`wal_checkpoint`), which
the in-place recovery path and its tests use; the server's segmented log
is never compacted, and its segment headers carry the LSN on (see the
on-disk format).  Compacting the WAL must not restart its log sequence numbers. Data-page
LSNs survive compaction, and in-place recovery compares each image's
record LSN against the page LSN before applying it. Restarting at one
can incorrectly suppress newer images. The compaction emitter continues
above the old log's highest issued LSN; rebinding resumes from the
compacted file's maximum. The LSN monotonicity regression and the fuzzy
checkpoint test exercise this rule, including forced eviction.

## Concurrent page publication and writeback

A miss loads a page into a private frame before publishing it in the
page table. Checking only whether that pid is resident at publication
is insufficient: another loader can publish it, a writer can change it,
and eviction can flush and remove it before the first read completes.
Publishing that delayed read would restore an obsolete image, including
keys that a successful B-tree delete removed.

The buffer manager validates page-table generation across the read. A
mapping change invalidates a private image when no resident winner is
available; the reader releases its frame and retries. No page-table
mutex spans the I/O. A regression pauses the original loader while a
second loader completes a delete, checkpoint, and eviction, then verifies
that resuming the delayed read cannot resurrect the key.

Eviction also rechecks dirty and I/O state after reserving an unpinned
frame: a writer can dirty and unpin between the initial checks and the
reservation. Writeback itself holds a pin through completion so that
snapshotting and disk I/O cannot race frame recycling. Releasing that
internal pin does not mark the page recently accessed. Page-ID quarantine
also waits for old frame owners, including writeback: a live old snapshot
must not overwrite a newly allocated page using the same id. Draining
quarantine makes an id reusable, not readable: retired-id membership
continues to reject disk loads until allocation publishes an initialized
replacement. Otherwise a delayed descent can delete from an obsolete
pre-merge image while the live key remains in the merged sibling.
Publication establishes the loader's pin before exposing the frame and never resets
the count after readers can increment it. Private page-in frames stay
unpinnable until their data is ready. These are storage correctness
requirements independent of the optional sweep governor.

The server sets the runtime fiber stack size to 512 KiB before creating
fibers. SQL parsing and execution, especially with sanitizer instrumentation,
need more headroom than the runtime's 64 KiB default. Budget this larger
per-fiber virtual reservation when choosing the connection limit; it is
not a claim that each connection immediately consumes 512 KiB of RSS.

## How libxtc concepts are applied

The SQLite-vs-sqlxtc diagram above is drawn as boxes, but every box is
really libxtc machinery. Here is the runtime shape:

```mermaid
flowchart TD
    APP(["xtc_app + root supervisor"]):::sup --> SVR["listener proc<br/>(supervised, xtc_net_accept)"]
    SVR -->|xtc_proc_spawn per client| C1["conn proc (fiber)"]
    SVR -->|xtc_proc_spawn per client| C2["conn proc (fiber)"]
    EX["xtc_exec: one loop per core,<br/>work-stealing"]:::run -.->|runs| C1 & C2
    C1 -->|parse + plan| VX["vectorized executor<br/>(runs on the conn fiber)"]
    VX -->|descend, fix pages| BT["B-link tree<br/>(latch-coupled on the fiber)"]
    BT --> BM["buffer pool"]
    BM -->|per-frame latches| LT["xtc_arwlock<br/>(parks the fiber)"]:::lock
    VX -->|COMMIT| CL["commit lock + in-flight set<br/>(xtc_amutex)"]:::lock
    BM -->|page I/O| AIO["xtc_aio: a miss parks<br/>the fiber, not the thread"]:::run
    C1 -->|memory budget| RES["xtc_res caps"]
    classDef sup fill:#e8f0ff,stroke:#36b;
    classDef run fill:#e6f6ec,stroke:#2e9e57;
    classDef lock fill:#fff3e0,stroke:#e08a00;
```

- **Supervision.** The server is an `xtc_app` with a root supervisor; the
  connection front door is a supervised listener proc (one_for_one,
  permanent, at most 10 restarts a minute) that accepts with
  `xtc_net_accept` (backing off on EMFILE). The four storage procs (WAL
  writer, checkpoint, page provider, trickler) run on loop 0 under a
  small `storage-watch` proc that holds a monitor on each. The provider
  and trickler are pure background work and are restarted when they
  exit, at most 10 times a minute each. The WAL writer and checkpoint
  are not restarted -- one that died mid-flight cannot be trusted to
  resume -- so their exit, like a provider or trickler past its budget,
  stops the server: it logs `storage proc <name> exited` and drains
  exactly as on SIGTERM (stop accepting, close every connection,
  quiesce the storage procs in order, close the store; see "Stopping
  the server"), then exits 1. This is not an `xtc_sup` tree:
  exhausting its restart intensity exits with nothing to escalate from,
  and its stop kills children that need their graceful stop. Shutdown
  stops the watcher first, so nothing is restarted mid-drain.
  Connection procs are not restarted (a client reconnects), but a
  connection proc killed with `xtc_exit_pid` cleans up like a client
  disconnect: its teardown is an `xtc_proc_at_exit` hook, so the socket,
  buffers, `--max-clients` slot and engine handle are released, and
  with the handle the open transaction is rolled back, freeing its
  snapshot (the version-GC horizon) and row intents. Each request runs
  with cancellation masked, so the kill takes effect between
  statements, never with a page latch held, and a write statement whose
  connection has a kill pending commits nothing, whether it changes one
  row or many. A DDL statement that waits on another's schema lock
  when the storage engine stops fails with `cannot change the schema:
  the storage engine is shutting down` instead of waiting out the
  shutdown. Faults are not contained:
  sqlxtc installs no `xtc_fault_guard`, so a fault in any fiber ends the
  process. That is deliberate for a storage engine -- a fault taken while
  holding a page latch or the commit lock leaves shared state that cannot
  be unwound safely -- and recovery is a restart that replays the log.
  (Contrast [let it crash]({{ '/philosophy/let-it-crash/' | relative_url }}),
  which fits stateless connection handlers, not a shared page cache.)
  `test_conn_sup`, `test_storage_sup` and `examples/06_sqlxtc/test/test_sqlxtc_kill.sh`
  check each of these.
- **The executor and the B-tree run on fibers, not threads.** Each
  connection is a fiber (`xtc_proc_spawn`) on the multi-loop `xtc_exec`
  executor; the vectorized executor and the B-link-tree descent run
  *on that fiber*. A page fix that misses does not block a thread -- it
  parks the fiber via `xtc_aio` and the loop serves other connections
  until the read completes. This is the whole reason to build on libxtc:
  storage-engine code reads like straight-line synchronous C yet never
  stalls a core.
- **Data sharing.** The buffer pool and B-link tree are the *shared*
  structures (the deliberate
  [compromise]({{ '/philosophy/message-passing/' | relative_url }}) away
  from pure message passing, because copying pages through mailboxes
  would be absurd). Readers do not lock rows: MVCC gives each one a
  snapshot. Connection *state* -- the open transaction, its write buffer
  and snapshot -- is private to each connection, shared-nothing where it
  can be, shared-with-discipline where it must be. (The catalog uses an
  `lrlock` for its read-mostly table count; sqlxtc does not use RCU or
  the deadlock-detecting lock manager -- `04_lockmgr_demo` in
  [the examples index]({{ '/examples/' | relative_url }}) shows those.)
- **Locking.** Latch-coupling on the B-link tree uses short per-frame
  `xtc_arwlock` latches that park the fiber instead of blocking the
  thread, taken in a fixed top-down order so they cannot deadlock. One
  `xtc_amutex` commit lock makes the write-write check, SSI validation,
  timestamp assignment and in-flight registration a single atomic step;
  the log write and the apply run outside it, so group commit still
  batches concurrent committers.
- **Resource limits.** `xtc_res` caps bound memory and in-flight work so
  a query storm degrades instead of OOMing.

## Advantages of building it on libxtc

- **Every layer is fiber-aware.** A page miss parks the requesting fiber
  and the loop keeps serving others; there is no thread blocked on a
  read, and no callback soup.
- **Deterministic testing of the whole engine.** Because all I/O and
  scheduling flow through libxtc, the simulator can replay a full
  transaction workload -- with injected torn writes, crashes, and
  fsync-loss -- from a seed. Crash safety is tested at three levels: the
  simulator (seeded crashes, torn writes, lost fsyncs), the server under
  repeated kill -9 with every acknowledged commit checked after restart
  (`test_crash_oracle` also kills multi-row autocommit statements, at a
  random time and at planned points before and after each kind's commit
  record is durable, and checks that each one is all there or not
  there),
  and injected log-write failures (a file-size limit makes every write
  past it fail) where every acknowledged commit must survive and every
  failed one must have returned an error. See
  [Testing]({{ '/testing/' | relative_url }}).
- **Parking primitives.** `xtc_arwlock` / `xtc_amutex` let a latch holder
  park on I/O without wedging the loop, which is what lets the engine
  hold a page latch across a page read.

## Challenges (warts and all)

- **It is a lot of code.** The engine and server are about 59,000 lines
  (35,000 of them the storage layer alone), with another 45,000 of
  tests; embedding SQLite would have been a fraction of that.  The
  payoff is fiber-awareness and testability an off-the-shelf engine
  with its own threading cannot give, but the cost is real and worth
  stating plainly.
- **Buffer-manager pin accounting is genuinely hard.** The concurrent
  demand-load / eviction path had real races (a stale swip clobbering a
  fresh pin, a load publishing a frame before pinning it) that only the
  deterministic simulator plus ASan pinned down. Those fixes -- and the
  one residual epoll lost-wakeup shape -- are documented honestly in
  [Known issues]({{ '/reference/known-issues/' | relative_url }}).
- **Cross-thread wakeups under a multi-loop executor** were where sqlxtc
  found real library bugs (a proc parking its wait fd on the wrong
  loop's ring). The engine's pressure is precisely what made those
  bugs reproducible -- an argument for building the hard example.

## Benchmark: TPROC-C against SQLite and Turso

### The numbers (2.1, all engines in process)

Measured 2026-11 on libxtc 2.1.1-37 (`a2134a08`, examples `7748ab9`),
on a bare-metal host: two Ice Lake Xeon sockets (64 cores, 128 threads),
1 TiB, and eight local NVMe drives in mdadm RAID-0 under XFS
(`su=64k,sw=8`, `noatime,largeio`), Debian 13, kernel 6.12.  The OS was
tuned for measurement: the performance governor, the C1E and C6 idle
states disabled, transparent hugepages and NUMA balancing off, swap
off, irqbalance and timers stopped.  On that array a 4 KiB write plus
`fdatasync` takes 24 us (97 us the first time a block is written).

Every engine ran the same driver, in the same process as the engine:
Turso's own `perf/tpc-c` (a tpcc-mysql derivative, 35 prepared
statements, the standard 45/43/4/4/4 mix with no think time) through
the sqlite3 C API.  For sqlxtc that API is a binding over its `sx_*`
calls, linked into the driver the way SQLite and Turso are.  The
driver was patched so that retries are real transactions: COMMIT runs
inside the retry loop, the transaction is re-opened before a retry,
every statement is reset before a retry, and Payment no longer calls
`exit()` on a conflict.  With more than one connection the SQLite and
Turso WAL runs begin with `BEGIN IMMEDIATE` (a deferred transaction's
upgrade to a writer fails at once with `SQLITE_BUSY`, without waiting).

The setup: 10 warehouses, each engine's store loaded once by its own
loader and copied fresh for every run, the page cache dropped before
the run, 120 s of ramp, 60 s measured.  SQLite has a 16 GB page cache
per connection; sqlxtc's pool is 1.25x its page file.  The driver
process is pinned to 56 of the 64 vCPUs of NUMA node 0, memory on
node 0.  3 passes, the engines interleaved inside each pass; the table
shows New-Order transactions per minute (tpmC), the median of 3.

| Engine, mode | 1 conn | 8 conns | 32 conns | 64 conns |
| --- | ---: | ---: | ---: | ---: |
| SQLite 3.53.4, WAL, `synchronous=NORMAL` (no fsync per commit) | 111,800 | 108,500 | 109,100 | 104,100 |
| SQLite 3.53.4, WAL, `synchronous=FULL` (fsync per commit) | 94,300 | 90,300 | 92,600 | 93,100 |
| **sqlxtc 2.1** (fdatasync before every commit returns) | 76,700 | **331,400** | **437,300** | **436,700** |
| Turso 0.8.3, WAL, `synchronous=NORMAL` | 5,060 | 5,160 | fails in 2 of 3 runs: no commit after "not an error" (the run that completed: 5,040) | fails in 3 of 3 runs: no commit after "not an error" |
| Turso 0.8.3, MVCC, `BEGIN CONCURRENT` | 1,360 | 5,580 | 10,100 | 9,220 |

Every run of a cell is within 2% of its median, except SQLite NORMAL at
8 connections (104,965-108,909, 3.2%).

What the numbers say:

- **sqlxtc carries 4.7x SQLite's durable rate from 32 connections up**
  (3.7x at 8).
  SQLite takes one database-wide write lock, so it does about 93k tpmC
  at every connection count, on about one core (0.9-1.1 cores busy).
  sqlxtc goes from 76.7k at one connection to 331k at 8 and
  437k at 32, on 18 cores.  Its rows lock per row and its
  commits group into shared log flushes.  Past 32 the hot rows of
  TPC-C bound it: Payment and New-Order update one district row per
  transaction, and under snapshot isolation first-committer-wins rolls
  the loser back.  The driver retried about 0.4 New-Orders per committed
  New-Order at 32 and 64 connections, and no run had a failed
  transaction.  Compared with SQLite NORMAL, which does not sync at
  commit, sqlxtc is 3.0x at 8 connections and 4.0-4.2x at 32 and 64.
- **At one connection SQLite is still faster**, 1.23x over sqlxtc
  with both syncing every commit (1.46x for SQLite NORMAL).
- **Turso 0.8.3 is the slowest, and its WAL mode does not survive 32
  connections.**  WAL mode does about 5k tpmC at 1 and at 8
  connections (with 8 connections it keeps 8 cores busy for the same
  rate).  At 32 connections it failed in 2 of 3 runs and at 64 in all
  3, the same way: during the 120 s ramp, 5-28 of the connections ended
  with an error whose text is "not an error", and the rest kept
  running (each on a full core) without committing a single
  transaction in any 10 s interval of the window or after it, until
  the run's time limit stopped it.  Stack samples of a wedged run show
  every live connection inside `BEGIN IMMEDIATE`, spinning in Turso's
  wait for the write lock, which nothing released.  The run at 32 that
  survived did 5,039 tpmC.  MVCC mode
  scales to 10.2k at 32 connections, but conflict retries dominate
  (4.3-4.5 million retried Payments in the minute at 32), and 418-494
  Payments a minute fail after their retries run out.
- **SQLite NORMAL against FULL** is 1.12-1.20x: the price of an
  `fdatasync` per commit on this array.

Tail latency, New-Order p99, the median of the 10 s intervals (the
driver's percentiles have a 1 ms floor): sqlxtc 1.0-1.8 ms at every
connection count, SQLite FULL 3.7-4.8 ms, Turso MVCC 116 ms at 32
connections.  These are closed-loop service times; the open-loop
numbers further down are the tail under a fixed offered load.

**The ledger.**  The same binaries also run a double-entry ledger
(TigerBeetle-style accounts and transfers, ported from a PostgreSQL
ledger benchmark to the sqlite3 API): 100k accounts, 2M seeded
transfers, ten transaction shapes.  Each cell runs 10 s after a 5 s
warm-up on a fresh copy of the engine's own store, and an audit after
every run checks that posted debits equal posted credits and the sum
of posted transfers, and that pending balances match the open pending
transfers.  SQLite runs with WAL, `synchronous=FULL` and `BEGIN
IMMEDIATE` above one connection; both engines `fdatasync` every
commit.  Transactions per second, median of 3 interleaved runs; every
audit passed (240 runs):

| Shape | What a transaction does | 1 conn SQLite / sqlxtc | 8 conns | 32 conns | 64 conns |
| --- | --- | ---: | ---: | ---: | ---: |
| transfer | debit + credit 2 accounts, insert a transfer | 5,302 / **14,934** | 8,499 / **75,702** | 8,771 / **115,267** | 8,730 / **100,190** |
| lifecycle | a pending transfer, then post (80%) or void | 3,454 / **9,668** | 5,961 / **53,295** | 6,334 / **62,586** | 6,441 / **58,448** |
| batch | 10 transfers in one transaction | 894 / **2,292** | 1,384 / **14,062** | 1,506 / **14,297** | 1,473 / **14,139** |
| insert | append one event row, autocommit | 21,638 / **32,960** | 21,425 / **133,394** | 21,130 / **185,586** | 20,864 / **209,020** |
| mixed | 60% transfer, 20% lifecycle, 20% reads | 5,343 / **15,322** | 9,816 / **87,968** | 9,937 / **119,506** | 9,962 / **107,133** |
| blend | 40% transfer, 25% balance, the rest spread over five shapes | 5,171 / **9,446** | 11,014 / **67,186** | 11,417 / **199,862** | 11,559 / **130,928** |
| balance | read one account | 279,029 / **519,779** | 353,683 / **3,405,182** | 347,793 / **8,681,504** | 346,849 / **6,579,018** |
| history | an account's last 20 transfers (two index ranges) | **25,273** / 18,996 | **152,546** / 145,776 | 140,797 / **522,192** | 36,046 / **741,334** |
| statement | count and sum an account's debits | **47,782** / 37,446 | 274,934 / **289,720** | 244,944 / **1,046,729** | 70,838 / **1,505,928** |
| analytic | group the last 5,000 transfers | 822 / **877** | 6,782 / **6,945** | 23,887 / **24,862** | 29,804 / **31,921** |

What the ledger shows:

- **Writes scale with connections; SQLite's do not.**  SQLite's write
  shapes stay on about one core at every connection count (one writer).
  sqlxtc's are 1.5-2.9x SQLite at one connection and 6-10x at 8;
  `transfer` reaches 115k a second at 32 connections (13x), and
  `insert` 209k at 64 (10x).  Every write shape but `insert` peaks at
  32 connections and gives back 1-34% at 64 (`blend` 200k -> 131k);
  why was not measured in this run.
- **Reads scale with connections in sqlxtc, and in SQLite only to 8.**
  `balance` is 1.9x SQLite at one connection; SQLite's stays near 350k
  from 8 connections up while sqlxtc's reaches 8.7M at 32 (25x).
  `history` and `statement` are SQLite's best shapes at one connection
  (sqlxtc 0.75x and 0.78x) and level at 8; at 32 and 64 SQLite falls
  back (history 36k at 64, on 3.4 busy cores out of 56, its connection
  threads mostly off CPU) while sqlxtc keeps every connection on a
  core (741k and 1.5M at 64, 21x).
- **`analytic` is even** (1.02-1.07x at every connection count): both
  engines spend the run on CPU, aggregating the same 5,001 rows.

The sections that follow are the history of how sqlxtc got here, with
the numbers each release measured at the time.  They are kept because
the prose explains what each change bought; the table above is the
current measurement.  Compare across them with care: they ran on three
different hosts, through two different bindings (Quack over TCP, then
in process), at 1.58, 1.59, 1.60 and 2.0.

### History: 1.58, over the network

Measured 2026-10 for 1.58 on the same bare-metal host shape (two Xeon
Ice Lake sockets, 128 threads, 1 TiB, eight local NVMe drives in mdadm
RAID-0 under XFS, `su=64k,sw=8`, `noatime,largeio`).  The OS was
tuned for measurement: the performance governor, C-states held shallow through
`/dev/cpu_dma_latency`, transparent hugepages and NUMA balancing off,
swap off, irqbalance and timers stopped.  On that array a 4 KiB write
plus `fdatasync` takes 95 us.

All three engines ran the same driver: Turso's own `perf/tpc-c` (a
tpcc-mysql derivative, 35 prepared statements, the standard 45/43/4/4/4
mix with no think time) through the sqlite3 C API.  For sqlxtc that API
is a small client shim speaking Quack over loopback TCP, so every
sqlxtc statement is a network round trip; SQLite and Turso run
in-process.  The setup was 10 warehouses (about 7 GB in SQLite), 30 s of
ramp, 120 s measured, 3 passes per cell.  The engine was pinned to NUMA
node 0 and, for sqlxtc, the client to node 1.  The driver was patched in
three places so that retries are real transactions: COMMIT runs inside
the retry loop, the transaction is re-opened before a retry, and
Payment no longer calls `exit()` on a conflict.

New-Order transactions per minute (tpmC), median of 3:

| Engine, mode | 1 conn | 8 conns | 32 conns | 64 conns |
| --- | ---: | ---: | ---: | ---: |
| SQLite 3.53.4, WAL, `synchronous=NORMAL` (no fsync per commit) | 95,400 | 99,400 | 95,300 | not run in 1.58 (2.1: 104,100, above) |
| SQLite 3.53.4, WAL, `synchronous=FULL` (fsync per commit) | 81,000 | 84,500 | 84,400 | not run in 1.58 (2.1: 93,100, above) |
| **sqlxtc 1.58** (fdatasync before every ack, 32 loops) | 13,900 | **54,600** | 47,200 | 39,700 |
| Turso 0.8.3, WAL, `synchronous=NORMAL` | 4,830 | 4,970 | not run in 1.58 (2.1: fails in 2 of 3, above) | not run in 1.58 (2.1: fails in 3 of 3, above) |
| Turso 0.8.3, MVCC, `BEGIN CONCURRENT` | 1,320 | 5,790 | 10,500 | 9,200 |

What those 1.58 numbers said:

- **SQLite wins, by a wide margin, at every connection count.**  It does
  about 95k tpmC on one core: an in-process B-tree with no network hop,
  under one database-wide write lock.  Connections add nothing (CPU stays
  near 1% of the box) because every write serializes, but each one is
  very cheap.
- **sqlxtc scales where SQLite cannot, but from a much lower base.**  At
  one connection a New-Order costs about 2.9 ms.  That is one TCP round
  trip per statement (about 38 per committed transaction across the mix,
  from the server's counters) plus one `fdatasync`; the server spends a
  median 9.7 us per statement.  At 8 connections group commit and row-level concurrency
  give 3.9x.  Past that the hot rows of TPC-C bound it: Payment holds its
  warehouse row until COMMIT, and the run includes periodic log
  checkpoints that pause commits.  sqlxtc is durable per commit in every
  configuration; the comparable SQLite line is FULL.
- **Turso 0.8.3 is the slowest here.**  In WAL mode it is CPU-bound in
  B-tree seeks and plans some TPC-C lookups on a prefix or secondary index
  where SQLite uses the full primary key (`EXPLAIN QUERY PLAN` on the same
  file).  Its MVCC mode scales to 10.5k at 32 connections, but conflict
  retries dominate: about 13 million write-write conflicts in 120 s.

Tail latency, New-Order p99, per-10 s-interval median: SQLite 5.5-7.7 ms;
sqlxtc 3.8 ms at 1 connection and 15 ms at 8; Turso MVCC 120 ms at 32.
At 32 and 64 connections a sqlxtc run that catches a checkpoint shows a
1.4 s p99 for that interval (see [Known
issues]({{ '/reference/known-issues/' | relative_url }})).

Configuration mattered as much as code.  These runs pass
`--storage-frames=65536` (256 MiB); since 2.4 a server given no
`--storage-frames` sizes the pool from the store and from the memory it
may use (below), so a run like this needs the flag only to pin the pool
at a stated size.  The 1.58 server also bounds the CLOCK sweep by
default (`--storage-claim=128`;
without it the 8-connection run spent 78% of the server in `evict_one`
and did 8.4k), and the page provider walks a bounded slice per tick
(the full-pool walk halved one-connection throughput at a 1 GiB pool).

### History: in-process, after the 1.59 fixes

The numbers above measure the network binding as much as the engine:
at one connection about 70% of a transaction was Quack round trips.
For 1.59 the same driver was linked against the engine directly (a
sqlite3-API binding over `sx_*`, the way SQLite and Turso run), and
five bottlenecks that the in-process profile exposed were fixed:

1. **The catalog was re-read on every statement.**  The in-process table
   cache was filled only by `CREATE` in the same process, so on any
   reopened store each statement scanned the catalog B-tree and re-parsed
   the column list: 19% of a connection's CPU.
2. **The periodic log checkpoint stopped commits for the whole dump**
   (1-3.5 s at 1 warehouse, about 16 s at 10).  It now runs online: commits
   wait only while it takes its start point and swaps the files.
3. **Off-loop commits did not group.**  A committer on a plain thread
   wrote and fsynced its record alone under a mutex.  It now joins a
   leader/follower group commit, the deferred-durable commit of
   PostgreSQL's async WAL series.
4. **Row intents did not wait on plain threads**, and a transaction's
   first UPDATE checked for a newer version before waiting for the row's
   holder, so a hot row (TPC-C's warehouse) failed after eight re-runs.
   At 32 connections that was 2.8 million Payment retries a minute.
5. **A recursive libxtc mutex won on its contended path by a plain
   thread could not be re-entered** (a core libxtc bug; the server never
   hit it because its callers are fibers).

Same host, same tuning, 10 warehouses, both engines in-process
through the same driver binary, both `fdatasync` before every commit
returns.  sqlxtc with a 4 GiB pool, SQLite with a 16 GB page cache;
60 s ramp, 120 s measured, 3 passes alternating the engines; tpmC,
median of 3; no commit failures in any run:

| Engine | 1 conn | 8 conns | 32 conns | 64 conns |
| --- | ---: | ---: | ---: | ---: |
| SQLite 3.53.4, WAL, `synchronous=FULL` | 84,500 | 85,400 | 86,400 | 84,600 |
| **sqlxtc 1.59, in-process** | 43,900 | **98,600** | 71,700 | 64,200 |
| sqlxtc 1.58, Quack over TCP (above) | 13,900 | 54,600 | 47,200 | 39,700 |

sqlxtc passes SQLite at 8 connections and
stays at 0.76-0.83x of it at 32 and 64, where SQLite's single writer
is flat.  At one connection it reaches half of SQLite.  Each commit
costs one WAL `fdatasync` (58 us on this array) in both engines, but
sqlxtc also writes evicted pages back through its double-write ring:
one ring `fdatasync` per page, about 1,000 a second, on the same disks.
SQLite's only per-commit sync is the WAL frame; its checkpoint writes
the database file in batches.  The double-write ring was then removed
(below): in this recovery mode it protected nothing.  The remaining
retries at 32 and 64 connections are New-Order and Payment updating
the district row after reading it under snapshot isolation, where
first-committer-wins rolls one of them back.  SQLite has no such
conflict because it serializes writers.

### History: the rest of the 1.59 work: the log, the B-tree, the version GC

A second round compared sqlxtc's write path with Berkeley DB, BDB JE,
WiredTiger, LMDB, LeanStore, InnoDB and PostgreSQL's async WAL series,
and measured it on in-process workloads of many shapes, against SQLite
on the same disk.

* **The log buffer is a ring with parallel insert.**  A committer
  reserves its LSN and a byte range under a small lock, copies and
  checksums its record outside it, and publishes completion in the LSN's
  slot.  The first committer to find no flush running leads: it writes
  and syncs the completed prefix and wakes exactly the waiters it
  covered, plus one as the next leader (Berkeley DB's commit queue,
  JE's copy outside the latch, InnoDB's completion links).  At 16
  threads the group factor went from 2.7 to 8.8 commits per fsync.
* **The log is preallocated.**  Each commit's `fdatasync` had also been
  making the file's new size durable.  On the test host's XFS NVMe that
  cost 104 us against 34 us for the same write into blocks already
  written, so the log now keeps zeros 4 MiB ahead of its end (WiredTiger
  does the same; InnoDB's redo files are fixed-size).  This one change
  doubled single-connection commit throughput.
* **The double-write ring is gone.**  The page file is trusted only
  after a clean close, and after a crash it is rebuilt from the log, so
  a torn page is never read.  The ring cost an `fdatasync` per page and
  protected nothing.
* **Pages fill under sequential inserts.**  An insert at the end of a
  leaf splits at the end (LMDB's `MDB_APPEND`, InnoDB's
  `PAGE_LAST_INSERT`), so ascending keys fill pages to 94% instead of
  47%.  Interior levels are read optimistically (version-checked, no
  latch), as in LeanStore.
* **Old row versions are pruned on write by default**, and every
  statement pins its snapshot so pruning can never take a version a
  reader is about to use.  A ledger store of 100k accounts after 2M
  transfers went from 1.17 GB to 685 MB.

Three bugs surfaced on the way, each now with a test that failed
before the fix: a transaction larger than 16 MiB, and every commit after
it, was lost in crash recovery (test_wal_bigtxn); a transaction's
spilled rows were never deleted (test_steal_reclaim); and a direct-I/O
store never reopened trusted (test_dio_restart).
[Known issues]({{ '/reference/known-issues/' | relative_url }}) has the details.

**A ledger benchmark.**  The driver ports the schema and workload shapes
of a PostgreSQL double-entry ledger benchmark (TigerBeetle-style
accounts and transfers) to the sqlite3 API and runs them in one
process: 100k accounts, 2M seeded transfers, ten shapes.  Each shape
runs for 10 s.  An audit after every run checks that posted debits
equal posted credits and the sum of posted transfers, and that pending
balances match the open pending transfers.  SQLite 3.53.4 runs with WAL, `synchronous=FULL` and
`BEGIN IMMEDIATE` above one connection; both engines `fdatasync` every
commit.  The table shows transactions per second, median of two
interleaved runs, on a 32-vCPU host with local NVMe; every audit passed.

| Shape | What a transaction does | 1 conn SQLite / sqlxtc | 8 conns | 32 conns |
| --- | --- | ---: | ---: | ---: |
| transfer | debit + credit 2 accounts, insert a transfer | 3,119 / **13,477** | 4,926 / **46,031** | 4,929 / **36,801** |
| lifecycle | a pending transfer, then post (80%) or void | 2,140 / **9,861** | 3,709 / **28,282** | 3,729 / **21,280** |
| batch | 10 transfers in one transaction | 490 / **2,709** | 790 / **8,055** | 764 / **6,406** |
| insert | append one event row, autocommit | 19,037 / **24,474** | 18,357 / **64,485** | 18,034 / **46,817** |
| mixed | 60% transfer, 20% lifecycle, 20% reads | 2,780 / **13,850** | 5,584 / **48,037** | 5,687 / **37,884** |
| blend | 40% transfer, 25% balance, the rest spread over five shapes | 2,982 / **6,959** | 6,753 / **39,098** | 7,101 / **47,339** |
| balance | read one account | **376,010** / 340,653 | 391,075 / **2,182,646** | 294,696 / **3,800,567** |
| history | an account's last 20 transfers (two index ranges) | **17,559** / 11,448 | **133,390** / 59,098 | 43,915 / **74,241** |
| statement | count and sum an account's debits | **35,682** / 26,451 | **248,187** / 152,574 | 82,574 / **174,880** |
| analytic | group the last 5,000 transfers | **1,160** / 603 | **9,259** / 3,336 | **17,986** / 5,392 |

Writes are where sqlxtc leads: 4-10x on every write shape, because
commits group across connections where SQLite has one writer.  Point
reads match SQLite at one connection and scale with connections.  Range
reads still lose at low concurrency.  `analytic` visits exactly the
5,001 rows it needs, but each row costs about twice SQLite's:
decoding 9-byte integers, advancing the cursor, and evaluating the
expression tree.  That per-row cost is the next target.

**TPROC-C in process, warm.**  The same harness on the same host, 10
warehouses, 120 s ramp so the 4 GiB pool holds the store, 60 s
measured, two passes alternating the engines:

| Engine | 1 conn | 8 conns |
| --- | ---: | ---: |
| SQLite 3.53.4, WAL, `synchronous=FULL` | **93,900** | 86,700 |
| sqlxtc 1.59 | 75,700 | **150,000** |

With a 30 s ramp the pool is still filling from the cold page file, and
sqlxtc reads 54,000 at one connection.  Count the warm-up when comparing
with the 1.59 in-process table above, which used a 60 s ramp.

### History: in-process at 1.60, on a 64-vCPU host

The ledger and TPROC-C numbers above were taken on a 32-vCPU host.  For
1.60 the whole matrix ran again on a 64-vCPU x86-64 host (one socket),
local NVMe (two devices in RAID 0), XFS, Debian 13, deep CPU idle states
off: SQLite 3.53.4 against sqlxtc, both in-process through the same
driver binaries, both `fdatasync` before every commit returns.  The
driver is pinned to 56 of the 64 vCPUs, the page cache is dropped
before every run, and each engine runs on a fresh copy of its own
store.  Ledger cells run 10 s after a 5 s warm-up (every audit passed);
TPROC-C cells run 60 s after a 120 s ramp.  Each cell ran twice with
the engines interleaved; the tables show the median, transactions per
second for the ledger and New-Order transactions per minute for
TPROC-C.

| Shape | What a transaction does | 1 conn SQLite / sqlxtc | 8 conns | 32 conns | 64 conns |
| --- | --- | ---: | ---: | ---: | ---: |
| transfer | debit + credit 2 accounts, insert a transfer | 5,721 / **15,521** | 8,530 / **70,512** | 9,056 / **107,728** | 9,045 / **95,109** |
| lifecycle | a pending transfer, then post (80%) or void | 3,758 / **11,309** | 6,156 / **52,224** | 6,808 / **60,972** | 6,709 / **54,356** |
| batch | 10 transfers in one transaction | 984 / **2,912** | 1,498 / **16,355** | 1,595 / **13,928** | 1,574 / **12,777** |
| insert | append one event row, autocommit | 19,786 / **28,508** | 19,687 / **114,246** | 19,290 / **161,253** | 19,292 / **166,597** |
| mixed | 60% transfer, 20% lifecycle, 20% reads | 5,320 / **16,764** | 9,891 / **86,558** | 10,190 / **114,233** | 10,167 / **101,149** |
| blend | 40% transfer, 25% balance, the rest spread over five shapes | 5,927 / **11,682** | 11,092 / **77,880** | 12,132 / **197,283** | 11,754 / **136,844** |
| balance | read one account | 377,094 / **726,336** | 391,841 / **4,449,227** | 326,407 / **7,815,686** | 283,022 / **6,092,968** |
| history | an account's last 20 transfers (two index ranges) | **29,038** / 23,958 | 167,917 / **180,759** | 143,244 / **616,784** | 40,540 / **692,210** |
| statement | count and sum an account's debits | **53,951** / 48,076 | 302,135 / **360,833** | 230,465 / **1,218,139** | 73,926 / **1,401,540** |
| analytic | group the last 5,000 transfers | 1,134 / **1,242** | 9,280 / **9,738** | 31,964 / **33,140** | 31,078 / **33,471** |

| Warehouses | Engine | 1 conn | 8 conns | 32 conns | 64 conns |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | SQLite 3.53.4 | 75,485 | 100,581 | 105,531 | 105,867 |
| 1 | sqlxtc 1.60 | **95,723** | **147,854** | **146,809** | **139,844** |
| 10 | SQLite 3.53.4 | **100,689** | 92,804 | 98,406 | 98,576 |
| 10 | sqlxtc 1.60 | 87,858 | **329,254** | **387,536** | **383,718** |
| 50 | SQLite 3.53.4 | 93,907 | 91,228 | 93,708 | 93,989 |
| 50 | sqlxtc 1.60 | **94,076** | **439,746** | **739,450** | **667,183** |

What the 64-vCPU matrix shows:

* **Writes scale with connections; SQLite's do not.**  SQLite's write
  shapes stay on about two-thirds of a core at every connection count
  (one writer).  sqlxtc's transfer uses 7 cores at 8 connections and 29
  at 64, for 8-12x SQLite's rate; TPROC-C at 50 warehouses reaches 7.9x
  at 32 connections.
* **`blend` at 32 and 64 connections was a lock.**  Until 1.60 every
  SELECT prepare in the process ran under one lock, because a prepare
  kept its correlated-subquery state in four file-scope variables.
  `analytic`'s query keeps a scalar subquery's value in its plan, so its
  plan is rebuilt at every execution, and the subquery ran inside the
  prepare, under the lock.  The statement's snapshot is taken before it
  waits for the lock, and every row inserted while it waits is one more
  row the subquery has to skip, so the longer the queue, the longer each
  holder held it.  At 64 connections 299 of 320 sampled client stacks
  were waiting for that lock and the mix ran at 34k transactions a
  second on four cores; at 32 connections it settled at either 70k or
  197k from one run to the next.  The state is now per prepare and the
  lock is gone: 137k at 64 connections, 197k at 32 in every run.
* **One connection still loses on range reads and on TPROC-C at 10
  warehouses** (history 0.83x, statement 0.89x, TPROC-C 0.87x; even at
  50 warehouses).  Both engines' connection threads are on CPU 90-95%
  of the time there, so the difference is path length.  sqlxtc keeps
  every table and index in one B-tree, four levels for this store
  against SQLite's three, and an index walk spends a quarter of its time
  comparing keys (node searches and fence checks).  Closing it needs a change to the
  tree's layout, which 1.60 does not make (2.0 does: below).  A write no
  longer computes the version-GC horizon when it is not going to prune,
  which was 4.5% of a TPROC-C connection's CPU.

### History: the 2.0 page format, measured

2.0's B-tree routes on truncated separators and prefix-compresses its
internal nodes (above, "Internal nodes route on short keys").  The same
host, the same drivers, three interleaved runs, each build on its own
freshly loaded store; medians:

| Cell | 1.60 | 2.0 | SQLite 3.53.4 |
| --- | ---: | ---: | ---: |
| history, 1 / 2 / 4 conns | 24.0k / 47.5k / 92.4k | 26.4k / 51.7k / 100.9k | 29.1k / 50.6k / 92.8k |
| statement, 1 / 2 / 4 | 48.7k / 94.7k / 184.8k | 53.3k / 104.3k / 201.6k | 53.5k / 95.0k / 173.1k |
| TPROC-C 10 warehouses, 1 / 8 | 90.5k / 374.8k | 96.9k / 393.4k | 100.5k / 91.2k |
| transfer, 1 / 16 / 64 | 15.8k / 102.1k / 95.1k | 16.2k / 103.2k / 94.9k | 5.7k / 8.7k / 9.0k |
| insert, 1 / 16 / 64 | 28.3k / 155.0k / 166.1k | 28.6k / 154.5k / 163.8k | 19.7k / 19.4k / 19.0k |

At one connection the range reads went from 0.82x to 0.91x of SQLite
(history) and from 0.91x to 1.00x (statement), TPROC-C from 0.90x to
0.96x; the write shapes moved within their run-to-run spread.  The
ledger is 4 levels deep either way (100k leaves need more than the
~150 children an internal node of a 4 KiB page now holds, squared);
what changed is the cost of each level: internal binary searches settle
on the 4-byte slot head instead of comparing 20-byte keys.

Three more changes were measured for 2.0 and left out of the default:
redistribution before a split (ledger page file 9.6% smaller, but the
16- and 64-connection writes 7-10% slower: it is a build option), 8 KiB
pages (TPROC-C at 8 connections 3.3% faster, ledger inserts at 64
connections 3.5% slower), and an 8-byte slot (the page file 5% smaller,
the range reads 2.3-2.8% slower).  One B-tree per table, which would
cut the ledger's height to 3, was assessed and not done.

### History: latency at a fixed offered load (1.60 and 2.0)

The ledger numbers above are closed loop: each connection starts its
next transaction when the previous one returns.  A closed loop stops
sending while the engine stalls, so it never measures the stall
(*coordinated omission*), and its percentiles are service times.  The
tables below come from the same driver in open-loop mode: each
connection has a schedule of start times, evenly spaced, and a
transaction's latency runs from its scheduled start, not from when it
was actually sent.  If the engine falls behind, the queue it builds
shows up in the latency.

**Method.**  A 64-vCPU x86-64 host (one socket), local NVMe (two
devices in RAID 0), XFS, Debian 13, deep CPU idle states off; the 1.60
tree, measured after the write-tail fixes described below.  The
ledger store of 100k accounts and 2M seeded transfers is copied fresh
for every run; an audit after every run passed.  SQLite 3.53.4 runs
with WAL, `synchronous=FULL`, a 4 GB page cache per connection and
`BEGIN IMMEDIATE` with its default busy handler.  The same SQLite with
writers serialized by the application (a mutex around each write
transaction, the usual way to run SQLite with several writers) is a
third engine, for writes only.  sqlxtc runs in process with a 1 GiB
pool.  First, three closed-loop runs per engine, shape and connection
count; the median is that engine's maximum.  Then each engine is offered
25, 50, 75 and 90% of its own maximum.  Each cell runs 30 s after a
warm-up (5 s for transfer, 20 s for history), three repetitions
interleaved across engines; the tables show medians, and the maximum as
median (range), in milliseconds.  Other values are microseconds unless
marked ms.

The driver's own lateness against its schedule, about 55 us at light
load (the default 50 us timer slack of its sleep), is included in every
open-loop number: it is why a light-load open-loop p50 for history is
about 100 us where the closed loop shows 45-50.  To check the tool, on
a 16-vCPU host of the same kind the process was stopped for 200 ms of
every second for 10 s (10% of the window).  Open loop at 10k/s
reported p99 186 ms, as it should; closed loop reported p99 167 us for
the same stalls, which showed only in its maximum.

**transfer** (debit and credit two accounts, insert a transfer; one
`fdatasync` per commit, grouped across connections in sqlxtc):

| Engine | Conns | Load | Offered/s | p50 | p99 | p99.9 | max, ms: median (range) |
| --- | ---: | --- | ---: | ---: | ---: | ---: | --- |
| SQLite | 8 | closed loop | 8,790 | 80 | 3,263 | 129 ms | 3,231 (2,030-3,731) |
| SQLite | 8 | 25% | 2,197 | 143 | 1,647 | 2,303 | 3.3 (2.5-31) |
| SQLite | 8 | 50% | 4,394 | 283 | 40 ms | 93 ms | 129 (104-329) |
| SQLite | 8 | 75% | 6,592 | 20 ms | 451 ms | 705 ms | 829 (729-835) |
| SQLite | 8 | 90% | 7,910 | 85 ms | 1,130 ms | 1,475 ms | 1,530 (1,530-1,772) |
| SQLite, serialized writers | 8 | closed loop | 7,066 | 82 | 607 | 3,615 | 11,796 (11,504-12,224) |
| SQLite, serialized writers | 8 | 25% | 1,766 | 143 | 3,039 | 3,487 | 25 (3.7-27) |
| SQLite, serialized writers | 8 | 50% | 3,532 | 143 | 3,775 | 4,095 | 4.6 (4.5-4.7) |
| SQLite, serialized writers | 8 | 75% | 5,299 | 149 | 4,479 | 5,695 | 6.1 (6.1-27) |
| SQLite, serialized writers | 8 | 90% | 6,359 | 161 | 5,311 | 6,271 | 7.4 (7.1-30) |
| sqlxtc | 8 | closed loop | 70,166 | 118 | 163 | 507 | 2.8 (2.7-28) |
| sqlxtc | 8 | 25% | 17,541 | 123 | 153 | 535 | 34 (1.8-59) |
| sqlxtc | 8 | 50% | 35,083 | 145 | 279 | 631 | 4.7 (4.7-4.9) |
| sqlxtc | 8 | 75% | 52,624 | 141 | 439 | 3,967 | 8.8 (7.8-9.1) |
| sqlxtc | 8 | 90% | 63,149 | 135 | 15 ms | 31 ms | 39 (35-70) |
| SQLite | 32 | closed loop | 9,380 | 77 | 3,551 | 1,130 ms | 4,334 (4,332-4,632) |
| SQLite | 32 | 25% | 2,345 | 149 | 1,695 | 2,335 | 8.4 (8.3-8.4) |
| SQLite | 32 | 50% | 4,690 | 193 | 27 ms | 79 ms | 206 (182-229) |
| SQLite | 32 | 75% | 7,035 | 41 ms | 950 ms | 1,409 ms | 1,929 (1,630-2,336) |
| SQLite | 32 | 90% | 8,442 | 203 ms | 2,097 ms | 2,851 ms | 3,344 (2,786-4,632) |
| SQLite, serialized writers | 32 | closed loop | 6,819 | 83 | 695 | 3,551 | 29,443 (27,613-30,010) |
| SQLite, serialized writers | 32 | 25% | 1,704 | 151 | 3,071 | 3,551 | 3.8 (3.7-24) |
| SQLite, serialized writers | 32 | 50% | 3,409 | 151 | 3,391 | 3,615 | 4.9 (4.9-30) |
| SQLite, serialized writers | 32 | 75% | 5,114 | 149 | 3,487 | 4,543 | 6.2 (5.9-24) |
| SQLite, serialized writers | 32 | 90% | 6,136 | 165 | 3,583 | 5,247 | 7.3 (7.2-18) |
| sqlxtc | 32 | closed loop | 107,045 | 311 | 583 | 839 | 4.4 (3.5-28) |
| sqlxtc | 32 | 25% | 26,761 | 149 | 199 | 567 | 2.0 (2.0-31) |
| sqlxtc | 32 | 50% | 53,522 | 151 | 403 | 831 | 4.6 (3.5-33) |
| sqlxtc | 32 | 75% | 80,283 | 161 | 655 | 3,711 | 9.5 (7.2-35) |
| sqlxtc | 32 | 90% | 96,340 | 167 | 3,327 | 22 ms | 37 (34-39) |

How to read it:

* **sqlxtc's write tail is now below serialized SQLite's up to half
  load.**  sqlxtc's p99.9 is 535-631 us at 25-50% at 8 connections and
  567-831 us at 32, where serialized SQLite holds 3.5-4.1 ms; at 75% it
  is 3.7-4.0 ms against 4.5-5.7 ms, at 8-16x the load.  At 90% sqlxtc's
  p99.9 rises to 22-31 ms; serialized SQLite stays at 5.2-6.3 ms, at a
  tenth of the rate.  At 25% load sqlxtc's p99 (153-199 us) is 8-20x
  lower than either SQLite's.
* **How the 1.59 write tail was fixed.**  In 1.59 sqlxtc's p99.9 was
  13-14 ms at half load and 79-88 ms at 90%.  It had three causes,
  found by tracing the kernel's writeback, the engine's log writes and
  the scheduler against each run's 10 ms series:
  1. *A writeback burst every 30 s.*  The page provider cooled pages and
     wrote them out whenever its clean cool supply was below target,
     with the free list full.  With a pool larger than the store, where
     nothing is ever evicted, it rewrote the whole store through the
     page cache: 7k-42k page writes a second that nothing needed.  The
     kernel's 30 s dirty expiry wrote about 550 MB of them back in one
     160 ms burst, and the log's synchronous writes queued behind it.
     Turning the provider off, or opening the page file with direct
     I/O, removed the dip; now the provider does nothing while the free
     list holds its target.
  2. *A 3 ms pause every 0.6-0.9 s.*  The log leader kept the file
     zero-filled ahead of its end 8 MiB at a time, inside its flush, so
     every commit queued behind it waited for eight 1 MiB synchronous
     writes.  It now writes 1 MiB at a time.
  3. *Late timer wake-ups on the host*, still present.  A transaction
     that waits 20-200 us for a row another transaction holds, or for
     the checkpoint gate, sleeps.  A few times a minute this host woke
     such a sleep about 27 ms late, and the commits queued behind it
     waited too.  The same late wake-ups show in a plain
     `clock_nanosleep` loop with no engine running, on two of the 64
     vCPUs.  This is the 24-59 ms in some runs' maximum; serialized
     SQLite shows single 24-30 ms maxima in the same runs.
* **SQLite's busy handler makes its tail.**  With several writers and
  no application lock, waiting writers sleep 1, 2, 5, 10 ... 100 ms.  At
  half its maximum that is a p99 of 27-40 ms, at 90% 1.1-2.1 s.
  Serializing the writers removes it and costs 20-27% of closed-loop
  throughput.  Its closed-loop maximum (12-29 s) is starvation: a plain
  mutex is not fair, so one connection can lose every handoff while the
  rest run.
* **A closed-loop p99 hides all of this.**  sqlxtc's closed-loop p99
  is 163 us at 8 connections; offered 90% of that rate, its p99 is
  15 ms.

**history** (an account's last 20 transfers: two index range scans,
read only):

| Engine | Conns | Load | Offered/s | p50 | p99 | p99.9 | max, ms: median (range) |
| --- | ---: | --- | ---: | ---: | ---: | ---: | --- |
| SQLite | 8 | closed loop | 166,930 | 48 | 64 | 71 | 0.7 (0.5-3.7) |
| SQLite | 8 | 25% | 41,732 | 101 | 114 | 123 | 0.6 (0.6-35) |
| SQLite | 8 | 50% | 83,465 | 93 | 111 | 118 | 1.0 (1.0-33) |
| SQLite | 8 | 75% | 125,197 | 79 | 111 | 120 | 2.2 (1.6-4.7) |
| SQLite | 8 | 90% | 150,237 | 78 | 113 | 16 ms | 23 (3.0-26) |
| sqlxtc | 8 | closed loop | 181,480 | 44 | 58 | 64 | 27 (0.6-28) |
| sqlxtc | 8 | 25% | 45,370 | 98 | 110 | 116 | 0.6 (0.6-0.7) |
| sqlxtc | 8 | 50% | 90,740 | 85 | 107 | 123 | 1.0 (0.9-1.0) |
| sqlxtc | 8 | 75% | 136,110 | 75 | 107 | 807 | 13 (3.9-40) |
| sqlxtc | 8 | 90% | 163,332 | 74 | 129 | 47 ms | 57 (3.1-60) |
| SQLite | 32 | closed loop | 211,873 | 145 | 311 | 379 | 27 (1.0-27) |
| SQLite | 32 | 25% | 52,968 | 106 | 121 | 131 | 1.6 (1.6-33) |
| SQLite | 32 | 50% | 105,936 | 107 | 123 | 135 | 28 (1.3-35) |
| SQLite | 32 | 75% | 158,904 | 107 | 129 | 145 | 27 (1.5-35) |
| SQLite | 32 | 90% | 190,685 | 108 | 135 | 159 | 1.6 (1.6-28) |
| sqlxtc | 32 | closed loop | 644,159 | 50 | 66 | 77 | 27 (0.8-27) |
| sqlxtc | 32 | 25% | 161,039 | 100 | 114 | 131 | 1.2 (0.9-4.5) |
| sqlxtc | 32 | 50% | 322,079 | 96 | 115 | 135 | 1.8 (1.7-7.7) |
| sqlxtc | 32 | 75% | 483,119 | 80 | 16 ms | 29 ms | 46 (40-69) |
| sqlxtc | 32 | 90% | 579,743 | 78 | 54 ms | 126 ms | 158 (87-170) |

* **Up to 50% load both engines are flat**: p99 107-123 us, p99.9
  116-135 us, at 8 and at 32 connections.  sqlxtc carries 1.1x
  SQLite's rate at 8 connections and 3.0x at 32.
* **sqlxtc's read tail rises first.**  At 75% of its maximum its p99.9
  is 807 us at 8 connections and 29 ms at 32, where SQLite's is 120 and
  145 us; at 90% sqlxtc's p99.9 is 47 ms and 126 ms.  SQLite at 8
  connections also pauses at 90% (p99.9 16 ms); at 32 it keeps p99.9 at
  or under 159 us at every load.  Single 23-35 ms maxima in both
  engines' runs at every load are the host's late timer wake-ups (see
  transfer).  sqlxtc's service time does not move: its throughput dips
  for 200-600 ms about every 4 s at 32 connections and 75% load (650-
  1,500 ms at 90%), and the queue drains after each dip.  The dips are
  periodic, absent from the closed-loop runs, and not the log
  checkpoint; their cause is not found yet (a trace of page faults, TLB
  flushes, involuntary switches, futex and memory-map calls found no
  event that precedes every dip).  At 75% load and 32 connections
  sqlxtc is serving 3.0x SQLite's 75% rate.
* SQLite at 32 connections needs 10-15 s after opening before it
  reaches full speed (each connection fills its own page cache), hence
  the 20 s warm-up for this shape.

**TPROC-C** (all five transaction types in the standard mix, 10
warehouses, 8 connections).  The same method on the TPROC-C driver: each
connection gets an even share of the offered rate, waits for its next
scheduled start (the keying time), and each of the five transaction
drivers measures latency from that scheduled start, retries included.
Measured on a 32-vCPU x86-64 host, local NVMe, XFS, Debian 13, the 2.0
tree: SQLite with WAL, `synchronous=FULL`, a 16 GB page cache and
`BEGIN IMMEDIATE`; sqlxtc in process with a pool of 1.25x its page
file.  A fresh copy of each engine's store per run; 30 s windows after a
60 s warm-up at the same rate, and the window opens only once every
connection has run a transaction (sqlxtc's first connections replay the
store's log, which took up to 70 s).  Three runs per cell, interleaved;
medians, all transactions together, microseconds unless marked:

| Engine | Load | Offered/s | New-Order/min | p50 | p99 | p99.9 | max, ms: median (range) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |
| SQLite | closed loop | 3,518 | 91,781 | 201 | 34 ms | 532 ms | 2,931 (2,531-3,431) |
| SQLite | 25% | 879 | 22,930 | 323 | 2,879 | 4,351 | 5.0 (4.9-5.2) |
| SQLite | 50% | 1,759 | 45,888 | 615 | 19 ms | 79 ms | 231 (79-429) |
| SQLite | 75% | 2,638 | 68,522 | 34 ms | 860 ms | 1,114 ms | 1,230 (1,130-1,956) |
| sqlxtc | closed loop | 17,992 | 468,915 | 371 | 2,399 | 3,551 | 11 (11-14) |
| sqlxtc | 25% | 4,497 | 117,283 | 347 | 1,615 | 2,143 | 7.2 (6.4-7.7) |
| sqlxtc | 50% | 8,995 | 234,583 | 391 | 1,727 | 2,911 | 14 (14-17) |
| sqlxtc | 75% | 13,493 | 351,747 | 479 | 7,423 | 29 ms | 57 (31-81) |

* **At a quarter of its own maximum sqlxtc carries 5.1x SQLite's rate
  with a lower tail** (p99 1.6 ms against 2.9 ms).  At half load
  sqlxtc's p99 barely moves (1.7 ms) while SQLite's is 19 ms; at three
  quarters SQLite's queue grows faster than it drains (p50 34 ms, p99
  860 ms, 150-660 starts still owed at the end of the window) and
  sqlxtc's p99.9 reaches 29 ms.
* **Retries are in the latency.**  sqlxtc validates at commit (first
  committer wins), and a New-Order that lost is retried by the driver:
  at 75% load 0.12 retries per New-Order (20,709-21,862 retries for
  176,569-176,574 New-Orders).  SQLite takes
  the write lock at `BEGIN IMMEDIATE`, so it waits instead, in its busy
  handler, which is where its tail comes from (see transfer above).
* These cells ran a 30 s window on a different host than the TPROC-C
  table above (60 s after a 120 s ramp, 64 vCPUs); compare within this
  table only.

The open-loop modes, the stall check and the sweeps are part of the
benchmark kit that produced these tables; they are not shipped in this
tree.

### History: feature by feature (1.58, over the network)

Measured for 1.58 on the bare-metal host of the 1.58 table, with sqlxtc
reached over Quack/TCP as there.  The same data set (10 warehouses),
the same sqlite3-API binary per engine, one prepared statement per row
with random keys, 10 s each.
Operations per second, 1 thread / 16 threads:

| Statement shape | SQLite (WAL, NORMAL) | sqlxtc | Turso WAL | Turso MVCC |
| --- | ---: | ---: | ---: | ---: |
| point read, integer PK | 439k / 1.53M | 34k / 507k | 524k / 1.47M | 181k / 451k |
| point read, 3-column PK | 255k / 1.56M | 27k / 421k | 573 / 8.1k | 110 / 974 |
| secondary index equality + ORDER BY | 236k / 1.58M | 26k / 338k | 168k / 1.44M | 50k / 365k |
| count(*) with an index predicate | 233k / 1.60M | 25k / 332k | 882 / 12k | 210 / 1.5k |
| MIN over an index prefix | 420k / 1.56M | 35k / 509k | 363k / 1.46M | 142k / 441k |
| `= (SELECT max(...))` subquery | 337k / 1.52M | 25k / 50k | 2.8k / 45k | 668 / 3.5k |
| SUM over a PK range | 184k / 1.59M | 33k / 503k | 114k / 1.39M | 35k / 234k |
| join on PKs (customer x warehouse) | 284k / 1.56M | 24k / 323k | 580 / 8.4k | 111 / 968 |
| DISTINCT over a range | 14k / 223k | 35k / 521k | 7.1k / 96k | 2.6k / 21k |
| ORDER BY ... DESC LIMIT 1 | 434k / 1.50M | 34k / 534k | 369k / 1.46M | 144k / 449k |
| GROUP BY over 10 rows | 199k / 1.54M | 18k / 137k | 122k / 1.47M | 42k / 259k |
| UPDATE by PK in a transaction | 91k / 61k | 3.8k / 21k | 22k / 12k | 2.1k / 45k |
| INSERT in a transaction | 113k / 108k | 4.6k / 38k | 69k / 61k | 8.6k / 59k |

At one thread, sqlxtc's floor is about 25-40 us per statement: one
loopback TCP round trip and JSON encoding, which the in-process engines
do not pay.  It is the only engine whose writes get faster with more
threads (5.6x for UPDATE and 8.4x for INSERT at 16), because SQLite
and Turso WAL take a database-wide write lock.  DISTINCT is faster than
SQLite at every thread count (a hash set against SQLite's temporary
B-tree).  Turso's very low rows come from its planner: for
`c_w_id = ? AND c_d_id = ? AND c_id = ?` it seeks only the two-column
prefix of an index, a 3000-row range, where SQLite seeks the full
primary key (`EXPLAIN QUERY PLAN` on the same file).

## Run it

```sh
cd examples/06_sqlxtc && make XTC_BUILD=../../build sqlxtc-server
# the store is /var/tmp/demo.db.xstore (the page file) and
# /var/tmp/demo.db.xstore-wal (the log, the manifest and the rows)
./sqlxtc-server -d /var/tmp/demo.db &
# then talk the Quack JSON protocol, or run the in-process test suite:
make XTC_BUILD=../../build test-wal-fail test-ww-conflict test-clean-restart test-flush-fail test-close-kill
```

---

&larr; [rexis (Redis)]({{ '/examples/rexis/' | relative_url }}) &middot;
Next: [kaka (Kafka)]({{ '/examples/kaka/' | relative_url }}) &rarr;
