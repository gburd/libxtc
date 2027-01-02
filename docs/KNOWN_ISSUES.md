---
title: Known issues
parent: Reference
nav_order: 7
lede: >-
  Honest caveats, workarounds, and the platform-verification status.
permalink: /reference/known-issues/
---
## FIXED (2.1.16): a client could end a server copied from the documentation

Three texts in the documentation were wrong in a way that a remote peer
decides.  Anyone who started a server from them should compare.

The echo server of `docs/getting-started.md` did not ignore `SIGPIPE`, so
clients that sent 8 KB and closed without reading ended it, in 5 of 5
runs of 8,000 clients on io_uring and on epoll.  It took a short write for
the end of the connection, so a client that read slowly lost its data.
And it did not compile as printed: `accept` had no header, and it used a
name that is not public.  It now ignores the signal, writes the rest when
the socket has room, accepts with `xtc_net_accept`, and waits 10 ms when
there are no descriptors left.  The same clients end it in none of 20
runs on each.  The page and the README now take the compile flags from
pkg-config, since a bare `-lxtc -lpthread` does not link with the static
library of an io_uring build.

`docs/M_TLS.md` and xtc_tls(3) showed a handshake loop that called
`abort()` on any result but `XTC_OK` and `XTC_E_AGAIN`, which a peer that
does not speak TLS produces.  The first now shows the tested
`14_tls_echo.c`, which closes that one connection, and the second returns
the error.

## FIXED (2.1.16): two lock files and two headers did not carry PostgreSQL's notice

`src/ptc/lock_lw.c` and `src/ptc/lock_lr.c` said in their headers that
they were ported from PostgreSQL code, and `AUTHORS` said that each such
file carries the upstream notice.  Neither file did, and neither did
`xtc_lwlock.h` or `xtc_lrlock.h`, which are installed.  All four now carry
PostgreSQL's copyright lines and license text, and a sentence that says
what was taken: the state word's layout, two of its three flag names, and
the sequence of an acquire for the lwlock, and the algorithm for the
left-right lock.

`debian/copyright` lists the four files, and also what it left out: munit
(MIT, in the tests), `install-sh`, `config.guess`, `config.sub`, and
`configure`.

## FIXED (2.1.16): on 32-bit Linux, file I/O past 2 GiB went to the wrong offset

`configure` did not ask for large files, so on a 32-bit glibc host whose
compiler does not ask by itself `off_t` was 32 bits in the library.
Every offset is an `int64_t` in the API and was cast to `off_t` for the
system call, which kept its low 32 bits.  A read or write at 4 GiB or
more went to that offset modulo 4 GiB and reported the full count, so a
write there damaged other data of the same file.  One between 2 and 4
GiB became negative and was refused.  It concerned `xtc_aio_*`,
`xtc_fs_pread`, `xtc_fs_pwrite`, `xtc_fs_ftruncate`, and
`xtc_tls_sendfile`.  The single-file amalgamation did the same.  A
64-bit host, musl, and a meson build (meson asks for large files itself)
were not affected.

Measured on a 32-bit ARM build run under qemu: with "AAAA" at offset
4096, a write of "BBBB" at 4 GiB + 4096 succeeded, offset 4096 then read
"BBBB", and the file was 4100 bytes long.

`configure` now runs `AC_SYS_LARGEFILE`, the amalgamation's `xtc.c`
defines `_FILE_OFFSET_BITS`, and the library does not compile where
`off_t` is not 8 bytes.  No installed header uses `off_t`, so the ABI
did not change, and a program built with either size links with the
library.  `xtc_tls_sendfile` passes an `off_t` to OpenSSL, so a 32-bit
OpenSSL must have been built with large files too, as Debian's is.
`test_aio` `/far_offset` and `/far_offset_offload` write and read on
both sides of 4 GiB; on the 32-bit build they fail without the change
and pass with it.  On a 64-bit host they passed before.

## OPEN: a large local array on a fiber can write into another fiber's stack

**Status:** open on this line, with a compiler flag that closes it; main has
a wider guard after 2026.12.31.

Below each fiber's stack libxtc keeps one page that no one may touch, so
that an overflow faults.  A compiler does not by default touch every page
of a large frame, so a function whose array is larger than what is left
of the stack and that page uses memory beyond it, which usually is the
next fiber's stack, and nothing faults.  Found in a review of the whole
library; every release has it.

Measured on Linux with 2.1.15 and the default 64 KiB stack: of eight sizes
from 66,000 to 200,000 bytes, only the smallest faulted, and a 71,000-byte
array of which only the low end was used overwrote 64 bytes of another
fiber's array.

Build the code that runs on fibers with `-fstack-clash-protection`: with
it, all eight sizes faulted.  The guide (Sharp edges) and `xtc_async(3)`
say which compilers have it.  The largest frame in the library itself is
8,400 bytes, and three are over a page, so build libxtc with the flag too
if its calls run near the end of a stack.
Windows is not affected, because its compilers touch every page.

## FIXED (2.1.16): a fault raised under one of libxtc's own locks was contained, and the lock stayed held

The fault guard (`xtc_fault_guard_install`) unwinds a process that
faults, unless it is in a critical section.  It did not ask whether the
fault came while the thread held one of the library's own locks.  Such a
fault was contained, the supervisor got its DOWN, and the lock stayed
held, so the next process that needed it blocked its loop for good.  An
application meets it in a callback that runs under a lock (the visitor of
`xtc_reg_members`, a process-dictionary destructor, a
`xtc_cfg` validator, an allocator hook) and in a fault inside the
allocator.  Found in a review of the whole library.  Every release with
the guard through 2.1.15 has it.

Measured on 2.1.15: with a fault in an allocator hook that holds a mutex,
the next allocation never returned.

Such a fault now goes the way of one in a critical section: to the crash
handler or whatever action the guard displaced, and then it ends the
process.  This is a change of behaviour.  A fault that used to be
"contained" there ends the process, and a supervisor of processes, not of
fibers, has to restart it.  `xtc_proc(3)` lists the callbacks.

The guard reads the count of held locks that the preemption timer has
always used, and seven places did not count: `xtc_aligned_alloc` and
`xtc_aligned_free`, the log drain (whose sink is the application's), the
shared-memory slab's free list, `xtc_app_drain_on_signal`'s lock, the
illumos AIO submission lock, and the environment lock on Windows.  They
count now, which also keeps the preemption timer from stopping a fiber
that holds one of them.

The crash handler had to follow: its listing of the loops and processes
takes those same locks.  After such a fault it now makes one that
allocates nothing and waits on no lock, and says what it left out, so the
process ends and leaves a core.

`test_proc` `/m8/proc/fault_escalate` faults in a registry visitor, in
`xtc_malloc`, and in `xtc_aligned_alloc`; `test_dump`
`/dump/library_lock_held` checks the dump (on the old code it never
ends); `test_unsafe_depth` checks the count in all six allocator hooks;
and `test_sim_down_kind` checks under the simulator that the process ends
(planted as 299).

## FIXED (2.1.16): a second `xtc_lrlock` writer on a loop could block the loop for good

`xtc_lrlock_publish` waits for the readers that are still in, and in a
fiber it waits by giving the loop back.  The writer held a
`pthread_mutex_t` meanwhile.  A second writer on the same loop then
blocked the loop's thread on that mutex, the first one never ran again to
see that the readers had left, and the loop was gone for good.  Two more
things followed from the same mutex: a process killed while it waited left
the lock held, and a migratable one that moved to another loop unlocked
the mutex on a thread that had not locked it, which POSIX leaves
undefined.

Found while fixing the faults of the entry on libxtc's own locks.
Measured on 2.1.15: with a reader that leaves after 100 ms and two writers
on one loop, the loop never ran again.

The writer's lock is now an `xtc_amutex`: a fiber parks for it, and a
plain thread blocks.  From `xtc_lrlock_write_begin` to
`xtc_lrlock_write_end` the writer's process is in a critical section, so a
fault there is no longer contained and ends the program, and a kill waits
until the lock is released.  A fault or a kill there used to leave the
lock held.  Both are the process's own and say nothing about its
neighbours.  A write with no reader and no other writer went from 65 to
103 ns on a 32-CPU x86-64 host; reads are unchanged.
`xtc_proc_critical_enter` and `xtc_proc_critical_leave`, which now look
the running process up as `xtc_mask_enter` does, went from 6.8 to 8.1 ns
for the pair.

`test_lrlock` has two writers on one loop, a fault and a kill beside a
waiting writer, and a writer that migrates while it waits.
`test_sim_lrlock`'s readers now yield inside their read sections, which
none did, so its writers wait; the simulator refuses a run in which a
fiber yields holding an internal lock (planted as 300).

## FIXED (2.1.16): `xtc_monitor` and `xtc_link` could return `XTC_OK` and never report the death

`xtc_monitor` and `xtc_link` looked the target up, and then put an entry
on the target's list.  A target on another loop that exited between the
two had no list left to put it on.  The entry was dropped, the call
returned `XTC_OK`, and no DOWN or EXIT ever came, so a caller that waited
for one without a timeout waited for good.  Found in a review of the
whole library; every 2.1 release through 2.1.15 has it.

Measured on a 32-CPU Linux host with 2.1.15, with a target that exits at
a random moment around the call: 120 of 20,000 deaths lost by
`xtc_monitor`, and 167 of 20,000 by `xtc_link`.

The registry was hit through the same call.  A name registered with
`xtc_reg_register_mon` is dropped when the reaper gets the DOWN for its
process, so a DOWN that never came left the name of a dead process in
the registry (288 of 100,000), and a restarted server was refused its
own name.

`xtc_proc_spawn_monitor` and `xtc_proc_spawn_link` make the relationship
before the child can run, so the child's exit was always reported.  The
caller's was not, if it called `xtc_proc_spawn_link` in an at-exit
callback of its own (`xtc_proc_at_exit`), and the same held for
`xtc_link` there: both returned `XTC_OK`, and the other process never
heard of the caller's exit, which was about to come.

Now the one test that counts is the one made under the target's table
lock as the entry goes on its list: whether the target's exit has still to
report to that list.  If it has reported already, `xtc_monitor` sends the
caller the `XTC_DOWN_NOPROC` DOWN it has always sent for a target already
gone, and `xtc_link` removes the caller's entry and returns
`XTC_E_INVAL`, as it always did for one.  A failed allocation of the
target's entry, or of that DOWN, is now `XTC_E_NOMEM` instead of
`XTC_OK`.

Change to note: a process that is running its at-exit callbacks has still
to report, so it can link and monitor, and be linked and monitored.  A
monitor taken then used to get `XTC_DOWN_NOPROC` at once, before the last
messages those callbacks send, and while the process still held what they
release.  It now gets the DOWN after them, with the real exit code.

`test_proc_link_race` and `test_reg` race the exit with threads,
`test_proc` `/m8/proc/proc_at_exit` links, spawns, and is monitored during
an at-exit callback, `test_oom_sweep` fails each allocation, and
`test_sim_composition` counts every DOWN and EXIT under the simulator
(planted as 297 and 298).

## FIXED (2.1.16): a process that outlived many links kept an entry for each

A link is an entry on each of the two processes.  When one of them
exited, the other's entry stayed until that one exited too, so a
long-lived process that links many short-lived ones, or is linked by
them, grew by an entry a link for as long as it ran.  Every release
through 2.1.15 has it.  Found in a review of the next one.

Measured: of 200,000 links, each ended by the other process's exit, the
second half left 98 blocks with the allocator, and now leaves none.

The two entries are now one block, and each process's next link clears
out the ones whose other end is gone, once their number has doubled.
Clearing an entry at the exit itself was tried first: it searches the
list, and on main, for a process with 30,000 links, it took an exit from
5 to 62 microseconds.  `test_proc_link_race` `/link_ended` counts the blocks.

## OPEN: a monitor can leave an entry behind on a long-lived process

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

A process that monitors another and exits first leaves its entry, 64
bytes, on the target until the target exits.  200,000 short-lived watchers
of one process, one after another: the second half left 195 blocks with
the allocator.

What to do today: let one long-lived process do the monitoring, and not a
short-lived one for each question.  From 2.2 on a watcher can call
`xtc_demonitor` before it exits; this line cannot add that symbol.

## OPEN: an `xtc_lrlock` writer uses a whole CPU while it waits for a reader

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

`xtc_lrlock_publish` waits until the readers that were in have left.  In
a fiber it yields and looks again each time around its loop, and off one
it calls `sched_yield`, so it polls.  Other work on the loop runs
meanwhile, but a loop with nothing else to do does not sleep: 1.00 s of
CPU for a reader that stayed 1.00 s.  The wait for another writer does
not poll.

Sleeping between looks would cure that and was tried: under contention it
cut the writes to a quarter (about 1,000,000 to 240,000 in 5 s).  A wake
from the last reader would be right, and costs something in
`xtc_lrlock_read_end`, which is the path the lock exists for.  Keep read
sections short; the lock is not for a reader that waits for I/O.

## OPEN: a migratable process that yields inside an `xtc_lrlock` read can block every later writer

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

The reader slot of `xtc_lrlock_read_begin` belongs to the thread.  A
migratable process that yields between it and `xtc_lrlock_read_end`, and
is moved to another loop there, ends the read on the wrong thread.  The
slot of the first thread stays active, and the next `xtc_lrlock_publish`
waits for ever.  Seen with 12 such readers on 4 loops, 8 to 12 of which
moved.

What to do today: do not yield inside a read, or do not make a process
that does so migratable.  `xtc_lrlock(3)` says so now.

## FIXED (2.1.16): under kTLS, a fault in the application's SNI callback would have ended the program

The OpenSSL backend brackets each call that can write to the socket of a
connection with `xtc_tls_enable_ktls`, to keep a `SIGPIPE` from it away
from the application, and counts that as holding a lock.  The callback of
`xtc_tls_ctx_set_sni_cb` ran inside the bracket.  Since a fault under a
lock is no longer contained (above), a fault in it would have ended the
program, and the client chooses the name that the callback reads.  No
release has that.

The callback now runs outside the bracket, as it always has without kTLS:
a fault in it ends the one process, and it sees the thread's own signal
mask.  `test_tls_ktls` `/sni_callback` checks all three.

## FIXED (2.1.16): a crash with the allocator's lock held wrote no backtrace on Linux

The crash handler `xtc_crash_handler_install` installs takes its C
backtrace with `backtrace()` on glibc.  The first `backtrace()` call
in a process loads libgcc_s with `dlopen`, and `dlopen` allocates.
When that first call was the handler's, on a thread that held the
allocator's lock, the handler waited for the lock for good: the dump
ended at its banner, with no frame, and the process stayed until
something else killed it.  Those are the crashes a backtrace is most
wanted for: a fault inside `malloc` or `free` on a corrupted heap, and
the `abort()` glibc makes from one of `free`'s own checks (a double
free).  Every release with the crash handler through 2.1.15 had this.

`xtc_crash_handler_install` now takes one backtrace itself before it
installs the handler, so the library is loaded by then and the
handler's capture allocates nothing.  The install can therefore open a
file.  A program that first entered a seccomp filter which kills on
`open(2)` and then installed the handler ran on 2.1.15, and ends with
`SIGSYS` at the install now: install the handler before the filter.

`test_dump` `/dump/allocator_lock_held` frees a chunk twice in a process
with two threads, so that glibc aborts inside `free` with the arena's
lock held, and requires one line for each frame the dump counts.  It
runs on glibc only, and not under a sanitizer, which has a `free` of its
own.

Not fixed: after the backtrace the handler lists the loops and the
processes, which allocates and takes locks, and it can block there in the
same way.  It has written its frames then, but the process neither exits
nor leaves a core until something else ends it (`xtc_dump(3)`, SIGNAL
SAFETY).

## FIXED (2.1.16): a lock manager that could not be created leaked its slab

`xtc_lockmgr_create` makes the slab for its lock entries and then
allocates the array of partitions.  When that allocation failed it
returned `XTC_E_NOMEM` and left the slab behind, in the process's list
of caches, for as long as the process ran.  2.1.15 has it.  It now
destroys the slab.  `test_oom_sweep` (`/coverage/oom_sweep/lockmgr`)
fails each allocation of a create, a locker, and a first lock in turn,
and requires that nothing is left.

## FIXED (2.1.16): an upgrade could return XTC_OK and leave the locker without the new mode

When `xtc_lock_upgrade` has to wait, its grant is a second lock of the
locker on the object, and the call then dropped the older of the two.
It took the locker's next-newest lock for that one.  Two procs may share
a locker, as two procs of one transaction do.  If the other proc took
another lock on the object after the grant and before the upgrade
returned, the next-newest was the upgrade's own.  The call returned
`XTC_OK`, the locker was left with two shared locks, and another locker
could share what the caller thought it held exclusively.  2.1.15 has it.
A program in which each locker belongs to one proc or thread could not
meet it.

An upgrade now raises the very lock it was called for, and drops the one
it waited with.  `test_lockmgr` (`/m13/lockmgr/upgrade_shared_locker`)
covers it, and two upgrades of one lock at once.  `test_sim_lockmgr`
covers it on a seeded schedule, with planted bug 309.

## FIXED (2.1.16): the lock manager missed deadlocks, aborted lockers in none, and could overflow a fiber's stack

The deadlock detector had five faults.  2.1.15 has them.

- It saw that a waiter waits for the holders of a lock, and not that it
  waits for the waiters queued ahead of it.  T1 shares k1, T2 waits for
  k1 exclusively, T3 holds k2 and queues behind T2 to share k1, and T1
  waits for k2.  It was never found, and with no timeout all three
  waited for good.
- It chose the victim among all lockers its search had passed on the way
  to the cycle.  A locker that only waited for a deadlocked one could be
  aborted and lose its locks for nothing: that broke no deadlock, and
  the same pass then aborted a second locker to break it.  It happened
  in 99 of 200 rounds under `XTC_LOCK_VICTIM_OLDEST` when that locker
  was the oldest.
- It recursed once per locker, so a pass over about 1,000 chained
  waiters ran off a fiber's stack.  With `XTC_LOCK_DETECT_ON_BLOCK` a
  plain `xtc_lock_get` runs a pass.
- It kept at most 32,768 wait-for edges and 4,096 lockers and dropped
  the rest without a word.  200 holders and 200 waiters on one lock hid
  a deadlock over two others.
- `xtc_lockmgr.h` said that a custom victim picker might call
  `xtc_recv`.  The picker runs with the whole manager locked, so that
  hung the loop when the other process used the manager.  A picker was
  also shown at most 64 candidates.

The detector now follows the queue as well, chooses among the lockers on
the cycle alone, and keeps its search in the waiting entries, so the
search needs no memory, no recursion, and has no limit.  The header and
xtc_lockmgr(3) say what a picker may do.  A program that hung in the
first case now gets `XTC_E_DEADLK` from one of its waits, which it must
handle as for any other deadlock.

`test_lockmgr` covers each fault but the last
(`/m13/lockmgr/deadlock_through_queue`, `deadlock_bystander`,
`deadlock_beside_crowd`, and `deadlock_long_cycle`).  `test_sim_lockmgr`
adds seeded storms of lockers that wait without a timeout, so a deadlock
that is missed stops the run, with planted bugs 302 and 303.

## FIXED (2.1.16): releasing another locker's locks could leave an exclusive lock with two holders

`xtc_lock_release_all` and `xtc_lockmgr_failchk` may be called for a
locker that is waiting in `xtc_lock_get` somewhere else.  If the lock
had just been granted to that wait, and the waiter had not run yet, the
call released the lock and freed the waiter's entry.  The waiter then
ran, read the freed entry, and returned `XTC_OK`, while the lock was
free for the next locker to take as well.  `xtc_lock_put` for another
locker did the same.  2.1.15 has it.

A lock is now the locker's only once the call that waited for it
returns.  Until then, releasing the locker's locks aborts the wait,
which returns `XTC_E_DEADLK`, as it does for a wait not yet granted,
and the lock is free at once.  `xtc_lock_put` finds no lock there and
returns `XTC_E_INVAL`.  `test_lockmgr` (`/m13/lockmgr/grant_not_seen`)
and `test_sim_lockmgr` cover it, the latter with planted bug 301.

## FIXED (2.1.16): destroying a slab cache could run a destructor twice, or on a damaged object

`xtc_slab_destroy` runs the cache's destructor on every object still
allocated.  It took every slot that was on no free list for one, but a
slot freed by another thread sits in that thread's magazine and is on
none.  Its destructor had run at the free and ran again, so one that
closes a descriptor closed it twice.  And to tell the slots apart,
destroy wrote a marker into the second word of every slot, live ones
too: a live object that held descriptor 7 reached its destructor holding
0.  2.1.15 has it.

In a cache with a destructor, a free slot now carries a mark, written
when the object is freed and cleared when it is allocated, and destroy
runs the destructor on the slots without one.  A cache without a
destructor does nothing new.  `test_slab`
(`/m11/slab/destroy_live_objects`) covers it.

`xtc_slab.h` and xtc_slab(3) said that the constructor and destructor
run once in an object's lifetime.  They run on every allocation and
every free, as they always did; both now say so.

## FIXED (2.1.16): a thread that exited stranded the slab slots in its magazines

A thread's exit freed its magazines and not the free slots in them, so
each thread that had used a cache took up to `magazine_size` slots with
it.  Their chunks never counted as empty and no reap could release them.
10,000 short threads that each allocated and freed 16 objects of 1 KiB
left 160,000 KiB in a cache with nothing in use.  The message envelopes
come from such a cache, and creating and destroying 2,000 executors of 4
loops grew the process to 45 MiB.  On Windows a magazine belongs to a
fiber, so there each fiber that ended did the same (read in the code,
not run).  2.1.15 has it.

An exiting thread now gives its slots back to every cache that still
exists.  The first program above holds nothing after a reap, and the
second ends at 5 MiB.  The exit takes the lock of the list of caches
for that.  In a fork child the slots of a cache the child inherited
are still stranded, because the child does not keep the list.

The same destructor freed the table of magazines at once.  A key
destructor of the application's own that ran later and used a slab then
used the freed table (AddressSanitizer: heap use after free).  Such a
destructor now finds an empty table and takes the locked path, however
many rounds of destructors it runs in.  `test_slab`
(`/m11/slab/thread_exit_returns_slots`) covers both.

What is left: on macOS a thread's exit may not write the pointer to the
table, so there the table is freed in libxtc's second run, and a
destructor that uses a slab after that, in the second round or a later
one, still uses freed memory.  On Windows the table is freed when its
fiber ends, and a fiber-local-storage callback of the application's that
runs later may find it freed too (not run).

## FIXED (2.1.16): a thread that outlived a slab cache could be handed the next cache's memory from the old one

Each thread keeps a small magazine of free slots for a cache it uses,
and found it by the cache's address.  `xtc_slab_destroy` emptied only
the calling thread's magazine.  A thread that lived on kept its
magazine for the dead cache, with slots in chunks that were unmapped,
and when the next cache was given the same address its
`xtc_slab_alloc` returned one of those slots.

Every lock manager has a slab for its lock entries, so the public lock
API was enough: a worker that takes and drops 8 locks in each of a
series of managers that another thread creates and destroys died with
SIGSEGV in the second manager, 3 runs of 3.  When the worker itself
destroyed each manager, 2,000 passed.  2.1.15 has it.

A cache now has a number that is never used again, and a magazine is
found by that number, so one that outlives its cache matches nothing.
A thread's table holds 8 magazines; when it is full, the ones of
destroyed caches are dropped to make room.  The fast path compares a
number where it compared an address, and costs no more.  `test_slab`
(`/m11/slab/magazine_outlives_cache`) gives every cache one address,
and on the old library a long-lived thread's second cache hands it
four objects that are not the cache's.

## FIXED (2.1.16): a reap of every slab cache could walk into one being destroyed

`xtc_slab_reap_all` walks the list of live caches and reaps each one.
`xtc_slab_destroy` freed the cache's chunks and its lock first and took
the cache off that list last.  A reap on another thread in between found
the cache, released its chunks a second time, and the process died on
the double free.  `xtc_slab_reaper_spawn`'s proc and the memory-pressure
listener (`xtc_slab_pressure_listen`) both call `xtc_slab_reap_all`, so
a program that uses either and destroys a cache, a loop, or a lock
manager could meet it.  2.1.15 has it.

Destroy now leaves the list first, under the list's lock, which a reap
of every cache holds for its whole walk.  So a destroy can wait for a
reap in progress.  The list runs through the caches themselves now, so
a cache can no longer miss it because memory ran out.  `test_slab`
(`/m11/slab/destroy_vs_reap_all`) creates and destroys 5,000 caches
beside a thread that reaps in a loop; it aborts on the old library.

## FIXED (2.1.16): a forked child could hang when it created or destroyed a slab cache

The list of live slab caches has a lock, which a create, a destroy, and
a reap of every cache take.  If another thread held it when a process
forked, the child inherited it locked, and the thread that would unlock
it does not exist there.  The child then hung at the first cache it
created or destroyed, or at the first loop or lock manager, which have
caches of their own.  A process that runs `xtc_slab_reaper_spawn` or the
memory-pressure listener is the likely one.  2.1.15 has it, and 2.9 and
later do not.

A child now starts with a fresh lock and an empty list.  So a reap of
every cache in the child reaches only the caches the child created;
caches it inherited still work.  `test_slab`
(`/m11/slab/fork_while_reaping`) covers it.

## FIXED (2.1.16): an `xtc_tnt` send went on after the close, to the next connection

A security fix, in the experimental `xtc_tnt`.  `xtc_tnt_submit_close`
closed the descriptor at once, whatever else the Isolate had in flight
on it.  The kernel gives the lowest free number to the next connection,
so an operation that had not finished went on there.  A server that
times a connection out while a send waits for its client sent the rest
of that client's reply to the next client.  Measured on epoll: 1 MiB of
one client's reply reached a client that had asked for nothing, every
time.  On io_uring the next connection's first recv failed with `-EIO`
in the same test, and in a test that timed out half of its connections
at random, 400,000 bytes crossed in one 8-second run there and 2 to 10
million on epoll.  `examples/08_tnt` closes only after the operation has
completed and was not affected.

The same held for the Isolate's memory.  An Isolate that returned
`XTC_TNT_DONE` with an `xtc_tnt_io_send` in flight gave its slot back at
once, and the send went on reading it: the peer received 829,312 bytes
of the next Isolate's state.

A close now cancels the shard's other operations on the descriptor,
whichever Isolates staged them, which complete with `-ECANCELED`, and
closes it once each has been delivered.  A handler that answers such a
completion with another close is common, and by then the number may be
someone else's, so a second close of a descriptor that is closing closes
nothing.  An operation staged on it meanwhile is cancelled and delivered
before the close as well, for the same reason.  An Isolate that ends has
its operations cancelled, and its slot is free once they are over.  What
a program can see: completions with `-ECANCELED` where there were none
or `-EIO`, a send staged in one turn with the close is cancelled
(before, the close won that race as well: the peer read nothing), and
`xtc_tnt_spawn` may report a full arena for the moment that a dying
Isolate's operations need.  A request of `xtc_tnt_spawn_on` waits that
moment out instead.

Three smaller losses went with it.  A close staged in the turn that
stops the system never ran, and the descriptor stayed open; the stop now
closes it.  The buffer of a recv that completed after the shard had
looked for completions for the last time was not freed; it now is,
unless more than 4096 receives are due on the shard at that moment.  A
completion that found the ring of 4096 full was dropped, and its Isolate
waited for good; it now waits for room.

NOT fixed: an operation of an Isolate on another shard.  The close does
not see it, and it goes on with the next connection that gets the
number, as above: measured with a reader that closes on one shard while
a writer's send waits on another, 4 MB of one client's reply reached the
next, on io_uring and epoll.  Only a program that shares one connection
between shards can meet this.  Give each Isolate that shares a
connection a `dup(2)` of its descriptor, to use and to close: the same
test then sends the next client nothing.

`test_tnt_close` covers each of these but the last, and fails before on
io_uring and epoll alike.  kqueue was not run.

## OPEN: an `xtc_tnt` operation that gets no memory never completes

`xtc_tnt_submit_recv`, `xtc_tnt_io_send`, `xtc_tnt_io_send_owned`, and
`xtc_tnt_submit_close` note the operation, and the shard makes a process
for it once the handler has returned.  If there is no memory for that
process the operation is dropped: the call had returned `XTC_TNT_IO_OK`,
no completion comes, and the Isolate waits for good.  A close lost that
way leaves its descriptor open.  Measured with one failed allocation, a
recv whose byte was there and a close, on io_uring and epoll: no
completion in 2 s, and the descriptor still open.  2.1.15 does the same.
`xtc_tnt_register_timer`, which returns nothing, drops its timer in the
same case.

A program that has to go on after memory ran out can arm a timer before
it stages an operation, and stage a close of the descriptor if the timer
comes first.  Measured: that close completes after a lost recv and after
a lost close, and it ends a recv that is only slow with `-ECANCELED`.
Development releases from 2027.01.02 on return `XTC_TNT_IO_TOO_MANY`
from the call that stages the operation.  That is a new result for a
call that had returned `XTC_TNT_IO_OK`, so this line keeps what it does.

## FIXED (2.1.16): one message to an `xtc_tnt` shard's process stopped the shard

A shard and each of its I/O couriers is a process, and waits for a
descriptor with `xtc_proc_wait_fd`, which returns at once while the
process has mail.  Neither reads its mail.  So one `xtc_send` to a
shard's process made every later wait of it return at once without
yielding, and its loop ran nothing else again: 0 timer messages in the
next second where there had been about 950.  One to a courier ended its
recv with -1, as if the connection had failed.  The library sends
neither anything, but `xtc_inspect_procs` shows both, so a program that
messages every process it finds could do it.  Mail no longer ends their
waits.  `test_tnt_close`'s `MAIL` fails before.

## FIXED (2.1.16): a supervised child whose restart failed was gone, and nothing said so

Under `XTC_SUP_ONE_FOR_ONE` and `XTC_SUP_SIMPLE_OFO`, when a child died
and the spawn of its replacement failed for want of memory, the
supervisor dropped the error.  It stayed alive with the child missing
for good.  Measured with one permanent child and one failed allocation:
a second later the supervisor was alive, no child was running, and
`xtc_sup_n_restarts` read 1.

A failed restart now counts as another death of that child.  It takes
its place in the restart budget (`max_restarts` within `period_ns`) and
in `xtc_sup_n_restarts`, and is tried again after 100 to 200 ms.  The
child comes back once there is memory, or the supervisor gives up, which
its parent or `xtc_app_run` sees.  So under lasting memory pressure a
supervisor now ends where it used to go on without the child.  Group
restarts (`one_for_all`, `rest_for_one`) already stopped the supervisor
on a failed spawn and still do.

`test_sup` `/respawn_fails` and `test_sim_sup_strategy` (planted bug 308)
fail before.

## FIXED (2.1.16): on io_uring a forked "isolated" child could crash its parent

A security fix, for the io_uring backend (the default on Linux with
liburing).  A child of `xtc_osproc_spawn` that runs a callback
(`opts.fn`, `xtc_osproc_isolated_spawn`) or of `xtc_xspawn` is a
fork, and a fork copies private memory but not shared mappings.  The
submission and completion rings of every loop are shared mappings, so
the child wrote in the same rings as its parent.  A completion holds an
address that the loop follows.  Measured: a child that filled those
areas with one byte value and exited ended its parent with a `SIGSEGV`
at the loop's next wait, 3 of 3 times.  The entry on inherited
descriptors below does not cover it, because a mapping stays when its
descriptor is closed.

The child now puts blank private memory over each ring, and closes the
ring's descriptor, before the callback runs.  It does so whether or not
`XTC_OSPROC_CLOSE_FDS` is set.  The child can create and run loops of
its own, and can destroy one that came with the fork, before or after
that.  With the variable set it cannot run an inherited one, whose
descriptors it no longer has.  (Through 2.1.15 a child that destroyed a
loop on which the parent had file I/O in flight aborted.)  A program
that calls `fork(2)` itself is not changed: its child shares the rings
until it execs, so it must not use the parent's loops.  Memory that the
program itself maps shared is still shared with a callback.

`test_osproc` `/fn_no_ring_share` counts the rings a child holds, for a
running executor with preemption and while other threads create and
destroy loops, and fails before.  `/fn_old_loop` and `/fn_old_loop_aio`
destroy inherited loops in both orders.

## FIXED (2.1.16): a forked "isolated" child held the parent's sockets and other children's channels

A security fix.  A child of `xtc_osproc_spawn` that runs a callback
(`opts.fn`, `xtc_osproc_isolated_spawn`) or of `xtc_xspawn` kept every
descriptor the parent had open; only a child that execs closed them.
`xtc_osproc(3)` recommends these calls for untrusted work and did not
say so.  Measured with two children of one parent: the second found the
parent's listening socket and the first child's control channel, sent
the first child a request on it, and read the answer.

On this line the child still does that by default, because a callback
may use a descriptor it inherited.  With the environment variable
`XTC_OSPROC_CLOSE_FDS` set to 1 in the parent it closes every descriptor
above 2 but its control socket before the callback runs.  A program that
runs code it does not trust in such a child should set it, or use the
exec form.  The 3.0 library always closes them.  A default logger whose
`sink_fd` the child closed writes to standard error there, and the
library forgets the descriptors of inherited loops and `xtc_osproc_t`
handles.

One part is fixed without the variable.  An app armed with
`xtc_app_drain_on_signal` passed its handler and its pipe to the child,
so a `SIGTERM` for the child drained the parent's app and left the child
running.  `xtc_xproc_destroy` ends a child with that signal, so in such
an app destroying one live child shut the whole app down.  The child now
has the disposition from before.

What a fork always shares is memory: the child has a copy of all of it,
keys included.  Both man pages now say so and name the forms whose child
is a fresh image (`opts.argv`, `xtc_xspawn_entry`).

`test_osproc` `/fn_no_fd_leak` and `/fn_fd_reuse`, and `test_app`
`/drain_child_sigterm`, fail before.

## FIXED (2.1.16): after a timeout, `xtc_osproc_call` returned the previous request's reply

A security fix.  `xtc_osproc_call` sends a request to a worker process
and takes the next frame from the channel as its reply.  A call that
timed out left its reply on the way, so the next call got that one, the
call after it got the second request's, and so on: a caller asking
about "bob" was told `XTC_OK` and "record of alice".  The man page did
not say that a worker must be replaced after a timeout.  The timeout
also did not bound the send: a 1 MiB request with a 100 ms timeout to a
worker that had stopped reading was still waiting after 5 seconds.

A call that fails once it has begun to send now ends the handle's use
for calls.  Every later call returns `XTC_E_INVAL`, and the program
replaces the worker.  That covers a caller killed in its wait, a reply
longer than `max_reply`, and a second fiber that calls while the first
is waiting, which used to share the channel and could take the other's
reply.  The timeout bounds the whole
call.  Request numbers in the frames would have let a handle live on,
but a worker may write these frames by hand, and such a worker would
stop working.

`test_isolated` `/call_after_timeout` and `/call_timeout_covers_send`
fail before.

## FIXED (2.1.16): a server, a machine, and a supervisor took an ordinary message for one of the library's

An `xtc_svr_call` from a process took for its reply any message in the
caller's mailbox that ended in a constant eight-byte marker and the
call's tag, and tags count up from 1.  A server told a call, a cast, and
its stop kick from other messages by the first byte.  `xtc_fsm` did the
same with its own marker, and a supervisor took any message that began
with `'A'` for an `xtc_sup_add_child` request, whose bytes hold the
function to run.

So an ordinary message could go astray.  A plain `xtc_send` of "Cancel
order 42" to a server reached no callback, a message of one byte `'S'`
neither, and "Xylophone solo in the third act" arrived in `handle_cast`
as "n the third act".  `xtc_svr(3)` promises `handle_info` such a
message as it was sent.  And a message from another process of the same
program, or bytes that the program passes on from a peer, could answer a
call or run a request.  (From 2.4 on a child process's messages reach a
mailbox as the child wrote them, which makes this a security fix there;
on 2.1 a child cannot send to its parent.)

What a message is now travels in its envelope, where a DOWN's mark has
been since 2.1.4, and only the library's own call, cast, reply, and
request functions set it.  The library's receivers decide by that and
never read it from the payload, the registry's reaper included.  (The
drain request, `XTC_APP_SHUTDOWN_MSG`, is public and any process may
send it, so it is still told by its bytes.)  The markers and kind bytes
are gone from the frames: a program that built these frames by hand to
talk to a server (never documented) now reaches `handle_info`.  A server
with no `handle_cast` gets an `xtc_svr_cast` in `handle_info`, now as
the caller's bytes alone; through 2.1.15 the library's frame came with
them.

One thing that used to work does not any more: passing a call or a cast
on by its bytes.  A router that took an `xtc_svr_call` with `xtc_recv`
and sent the bytes to the real server with `xtc_send` got its caller an
answer; now the server's `handle_info` gets them and the call times out.
A router has to be a server whose `handle_call` calls the real one.

`test_svr` `/raw_send_verbatim` is the plain sends and
`/inproc_reply_not_spoofed` the forged reply; each fails before.
`test_sim_forged_down` sends forged replies, calls, and requests across
three loops; planted bugs 304 to 307 each take one of them again and
are caught at the first seed.

## OPEN: a forked callback that makes a loop can spin for good if the parent was starting loops

**Status:** open on main, lts/2.9, and lts/2.1; documented, not fixed.

The library keeps a table of the loops that host procs, and a counter
that is odd while a thread changes it.  A lookup that finds it odd tries
again until the change is done.  When one thread of a program forks
while another is in such a change (a loop's first proc, or the
destruction of a loop that had one), the child gets the odd counter but
not the thread, so its first `xtc_proc_spawn` never returns and uses a
whole CPU.  It concerns a child of `xtc_osproc_spawn` that runs a
callback and a child of `xtc_xspawn`, which always makes a loop, and
the child of a program's own `fork(2)`.  A parent whose loops all have
their first proc before it forks, and that destroys none meanwhile, does
not meet it.

Measured with 4 threads that do nothing but start and destroy loops: 3
of 24,000 children of a plain `fork(2)` hung, and none of 4,000 callback
children.  On lts/2.9 4 of 1,670 callback children hung on io_uring and
1 of 2,000 on epoll.  Each of the 8 stacks taken, on main and lts/2.1,
was in that lookup (`__lt_find`).  By reading, the table's lock can be
copied held in the same way.

What to do today: start the loops before the first such child, or use a
form whose child is a fresh image (`opts.argv`,
`xtc_xspawn_entry`), which has none of this.  Where neither is
possible, bound the wait for the child's first message and replace a
child that does not send it.

## FIXED (2.1.16): a TLS handshake started by a read or a write skipped a check

On two backends part of the peer's check was in `xtc_tls_handshake`
only, and a program that called `xtc_tls_write` or `xtc_tls_read` on a
new connection ran the handshake without it.  The header did not say that
`xtc_tls_handshake` has to come first.

- On wolfSSL the name given to `xtc_tls_set_hostname` was neither sent
  nor checked, so a client set to one name completed with a server whose
  certificate was for another.  The chain was still checked.
- On mbedTLS a server with `XTC_TLS_VERIFY_REQUEST` accepted a client
  whose certificate did not verify, which that mode refuses.
  `XTC_TLS_VERIFY_REQUIRE` was not affected.

Both were measured at TLS 1.2 and 1.3.  Reads and writes now go through
the same steps.  On OpenSSL, LibreSSL, and BoringSSL they always did, and
GnuTLS and SChannel fail a read or a write before the handshake is done
(SChannel read in the code, not run).  A wolfSSL name that could not be
applied is also no longer skipped when the call is repeated.

`xtc_tls_set_hostname` itself returned `XTC_OK` in the middle of a
handshake on OpenSSL, LibreSSL, BoringSSL, GnuTLS, and mbedTLS, and the
new name could decide the handshake (OpenSSL at TLS 1.2 and 1.3, mbedTLS
at 1.2).  It is `XTC_E_INVAL` there now, as it was on wolfSSL; SChannel
does not have the call on this line.  2.9.1 and 2.1.15 have the defect.

`test_tls_client` `/first_io_checks_name` fails on the old code on
wolfSSL, `test_tls_server` `/first_io_checks_client` on mbedTLS, and
`test_tls_client` `/name_fixed_at_start` on all but wolfSSL.

## FIXED (2.1.16): an OpenSSL context from NULL opts missed part of the hardening

`xtc_tls_ctx_create(role, NULL, ...)` returned a context without two of
the defaults that `xtc_tls.h` says every context has: renegotiation was
not disabled, and a write that returned `XTC_E_AGAIN` could not be
retried from another address.  Such a retry failed with
`XTC_E_INTERNAL`, which a client that moves its buffer between attempts
could not tell from a broken connection.  The code for NULL opts jumped
over the lines that set them.  They now come first.  BoringSSL and
LibreSSL builds had the same code; the other backends do not have these
two settings.  2.9.1 and 2.1.15 have the defect.

`test_tls_client` `/null_opts_moved_write` fails on the old code on
OpenSSL and BoringSSL.

## FIXED (2.1.16): a context chosen by SNI did not keep its own TLS version limits

A server context with `min_version` `XTC_TLS_VER_13` refused a TLS 1.2
client that connected to it directly, and accepted the same client when
the listener's `xtc_tls_ctx_set_sni_cb` callback chose it.  A
`max_version` was ignored in the same way.  OpenSSL's `SSL_set_SSL_CTX`
leaves the connection's version range as it was.  The header listed only
the certificate, key, CA, and verify mode as following the swap, so this
was also a gap in what it said.

The connection now takes the chosen context's limits where they are
stricter than the listener's.  They cannot loosen the listener's: with a
listener at 1.3 and a tenant that sets no minimum, 1.2 stays refused, as
before.  xtc_tls(3) lists what follows a swap and what does not; `groups`
does not (measured on OpenSSL 3.5).  Only OpenSSL has the callback.
2.9.1 and 2.1.15 have the defect.

`test_tls_server` `/sni_version` fails on the old code on OpenSSL.

## FIXED (2.1.16): an encrypted key with no `passphrase_cb` stopped a server at a prompt

`xtc_tls.h` says that an encrypted `key_file` with no `passphrase_cb`
fails to load and never prompts.  On the OpenSSL backend
`xtc_tls_ctx_create` printed "Enter PEM pass phrase:" on the terminal and
waited, so a server started from a shell did not start and reported
nothing.  The backend installed its callback, which answers "no
passphrase" when the caller has none, only when the caller had one.  It
always installs it now, and the create fails with `XTC_E_INVAL`.
LibreSSL prompted too.  BoringSSL has no prompt, and the other backends
do not prompt either.  2.9.1 and 2.1.15 have the defect.

`test_tls_server` `/encrypted_key_no_prompt` loads such a key in a
process whose terminal is a pty.  On the old code it fails on OpenSSL
and LibreSSL.

## FIXED (2.1.16): every TLS backend but OpenSSL ignored `crl_file` and `crl_dir`

On GnuTLS, mbedTLS, and wolfSSL a client whose `crl_file` revoked the
server's certificate connected to it, and so did one whose `crl_file` did
not exist.  Those backends never read `crl_file` or `crl_dir`, and
neither does SChannel (read in the code, not run).  The header said that
either one enables revocation checking.

`xtc_tls_ctx_create` now returns `XTC_E_NOSYS` when one of the two is set
on a backend other than OpenSSL.  Revocation checking itself is still on
the OpenSSL backend only.  A program that sets one on another backend now
fails at startup, where before it ran without the check it had asked for.
2.9.1 and 2.1.15 have the defect.

Other options are ignored too by a backend that does not implement them.
That has not changed on this line, and the header and xtc_tls(3) now list
them; the development releases refuse them.

`test_tls_server` `/crl_not_ignored` fails on the old code on GnuTLS,
mbedTLS, and wolfSSL.

## FIXED (2.1.16): on wolfSSL a session from one server context resumed on another

wolfSSL keeps one session cache for the whole process, and a server
resumes from it by session ID without being asked.  So a TLS 1.2 client
that connected to one server context, and saved the session, resumed it
on any other server context in the process.  When the second context
required a client certificate (`XTC_TLS_VERIFY_REQUIRE`), it accepted
the client without one.  Any TLS client can do this: it was measured
with `openssl s_client -tls1_2 -no_ticket` and no shared ticket keys.

It happened with the default options.  xtc_tls(3) says that the session
cache and tickets are off, and the wolfSSL backend had turned neither
off.  The other backends refused the session in the same test.  2.1.15
has the defect; 2.9.1 has it where `session_tickets` is above 0.

A wolfSSL server context now uses neither.  A client that resumed on one
gets a full handshake.

`test_tls_server` `/session_id_scope` runs that client against two
contexts.  On the old code it fails on wolfSSL.

## FIXED (2.1.16): GnuTLS and wolfSSL accepted TLS versions below the minimum

`xtc_tls_opts_t.min_version` was not a minimum on two backends.

On GnuTLS, a server with `min_version` `XTC_TLS_VER_12` completed a
handshake with a TLS 1.0 client and with a TLS 1.1 one, and so did a
server with `min_version` 0.  A client with `min_version`
`XTC_TLS_VER_13` completed a TLS 1.1 handshake with a server whose
maximum was 1.2.  The backend started from GnuTLS's `NORMAL` priority,
which includes TLS 1.0 and 1.1, and removed only 1.2 or 1.3.  A value
`xtc_tls.h` does not name was accepted without an error.

On wolfSSL, a `min_version` of 0 left wolfSSL's own floor, which took a
TLS 1.1 client in the build measured (5.7.2), and `max_version` was
never read, so a server limited to TLS 1.2 negotiated 1.3.

Both now keep the window.  A `min_version` of 0 means TLS 1.2, and a
value that is not `XTC_TLS_VER_12` or `XTC_TLS_VER_13`, or a minimum
above the maximum, is `XTC_E_INVAL` from `xtc_tls_ctx_create`.  SChannel
makes the same check; there a minimum above the maximum had selected the
system's default versions (read in the code, not run).  OpenSSL,
LibreSSL, BoringSSL, and mbedTLS refuse such a window too now; they had
made a context that refused every peer.

The GnuTLS backend takes the versions out of the library's default
priority, so what a system's GnuTLS policy has disabled stays disabled,
in an allowlist policy file as well.  `test_tls_server` `/system_policy`
checks the allowlist, because GnuTLS's call for appending to the default
ignores it (3.8.9).

A GnuTLS older than 3.6.3 cannot append to its default priority, and this
line still builds with one.  There the priorities are what they were, and
the defect stays: TLS 1.0 and 1.1 are accepted whatever `min_version` is,
and with `max_version` `XTC_TLS_VER_12` `xtc_tls_create` fails, as before
(measured with 3.5.19 and 3.6.2).  Build with 3.6.3 or later to have the
fix.  The development releases refuse an older one.

A peer that speaks only TLS 1.0 or 1.1 can no longer connect, and a
GnuTLS server with a `min_version` of TLS 1.3 now accepts a client that
speaks only 1.3, which it refused.  OpenSSL, LibreSSL, BoringSSL, and
mbedTLS passed the same test before the change.  2.9.1 and 2.1.15
have both defects.

`test_tls_server` `/version_floor` sends a server a TLS 1.0, 1.1, and
1.2 ClientHello and pairs a 1.2-only server with a 1.3-only client.  On
the old code it fails on GnuTLS at the 1.0 hello and on wolfSSL at the
1.1 one.

## FIXED (2.1.16): beside a fiber that computes, I/O and timers waited for 64 of its runs

Reported from PostgreSQL running on libxtc, where a query that computes
calls `xtc_yield` when its 10 ms budget is used up, as xtc_async.h
recommends.  One such query made the other sessions on its loop answer
about 2 queries per second instead of 34,000, and a query that wrote a
temporary file there could not be cancelled within 40 s.

A loop polls for I/O and fires due timers when its run queue is empty.
A fiber that computes and yields keeps the queue from being empty, and
then the loop polled after every 64 runs, however long those took: 64
runs of 10 ms are 0.64 s.  What the poll woke also waited behind the
computing fiber, which had been queued again before the poll.

After a run of 1 ms or more that ends in a yield, the loop now polls at
once, before it queues that fiber again: it fires its due timers, takes
in the wakes of other threads, and takes ready fds and completions, 16
of them, or up to 256 if the fiber's run before that one was long and
yielded too.  It takes no more events before it has made as many runs as
the last poll returned events.  On io_uring it also submits what is
queued before the fiber runs again.  In every other case the loop polls
as it always did, after 64 runs, so nothing changes on a loop where no
fiber yields after a long run.

Measured on one loop, on an x86-64 Linux host, before and after, on
main; this line gives the same:

| beside one fiber that yields every | 10 ms | 1 ms |
|---|---|---|
| 8 kB writes per second, io_uring | 1.8, 99 | 16, 977 |
| 8 kB writes per second, epoll | 50, 99 | 499, 985 |
| kill of the writer to its DOWN, io_uring, ms | 620, 10 | |
| a 1 ms sleep ends late by at most, ms | 629, 9 | 62, 0 |
| a ready socket is served after at most, ms | 626, 10 | |

A yield between two fibers that do nothing else takes 4 ns more on
io_uring and 5 to 6 on epoll (6 and 8%, about 68 ns before; median of 11
rounds), and 3 to 4 ns more with a yield budget set (3 to 5%).  A loop
that never yields does not read the clock for this.

What gets worse.  On a saturated loop whose requests compute for long
and yield, messages between its procs wait longer than before, and so do
sleeps in some loads.  Before, such a loop polled only when its queue
was empty or after 64 runs, so a message found few tasks ahead of it and
ready connections waited instead.  Means in ms, before and after, on
main on io_uring, over 20 s (three runs each; the first two rows also
here); on epoll, in shorter runs, the first two rows are the same and
the mixed ones similar:

| load on one loop | message and reply | 1 ms sleep late | what else changes |
|---|---|---|---|
| 200 connections, each request 2 x 2 ms with a yield | 0.1, 381 | 63, 189 | a request waits 766, 575 |
| 200 connections, each request 3 x 1.5 ms, two yields | 0.9, 549 | 71, 293 | a request waits 850, 299 |
| 50 connections, each request 10 ms and a yield | 177 to 272, 471 | 356, 297 | requests per second 99, 98 |
| 200 connections, each request 10 ms and a yield | 1268, 1564 | 1174, 1108 | requests per second 95, 90 |
| 195 short requests, 5 of 10 x 10 ms | 31, 113 | 76, 58 | short ones per second 990, 2768 |
| 40 short requests, 10 of 10 x 10 ms | 84, 166 | 205, 94 | short ones per second 173, 419 |
| 48 short requests, 2 of 10 x 10 ms | 2.0, 21 | 69, 17 | short ones per second 409, 1961 |
| 48 short requests with a file read and write, 2 of 5 x 10 ms | 0.5, 29 | 91, 13 | short ones per second 11, 48 |
| 200 short requests beside a fiber that never ends | 25, 45 | 74, 18 | short ones per second 1235, 4607 |

A short request computes 100 us.  In the rows with short and long
requests the long ones take up to 27% more time.  A fiber that computes
gives way to a steady stream of events: beside 200 connections that
always had a byte in flight it kept 97% of the CPU with 10 ms runs, and
with 1 ms runs 80% on io_uring and 74% on epoll, where it had 99.8%.

One load is much worse than before: epoll, with the loop, the blocking
pool, and the program's client all on one CPU, as in a container with
one.  Beside a fiber with 10 ms runs a fiber wrote 8 kB 52,000 to 56,000
times per second there, and now does 290 to 700 times.  In exchange a
client that echoes a byte makes 40,000 to 96,000 round trips per second
where it made 4 to 180, and a 1 ms sleep ends 63 to 83 times per second
where it ended twice.  Why the writes fall that far was not looked into.
With two or more CPUs, and on io_uring, writes go up as in the first
table.

What remains.  A run is never interrupted, so each file operation still
takes one run of the computing fiber, or one of each when there are
several: 10,000 writes take 100 s beside one fiber with 10 ms runs and
400 s beside four.  When runs turn from short to long the first poll can
come 9 runs late: 90 ms in the worst case seen with 10 ms runs (200 ms
before), and 20 ms with a yield budget.  Two cases are as they were.
Fibers that yield after runs just under 1 ms can hold I/O and timers for
64 of them, at most 64 ms.  And two procs that only message each other
and compute 10 ms for each message, without a yield, keep the queue from
being empty and hold timers for 64 runs.  Pinned and migratable fibers
still delay each other; see the next entry.

A loop with migratable fibers only, preemption ticks, involuntary
preemption, and a build with `--enable-sched-policy` were starved in the
same way and are served now (each run on io_uring and on epoll).  A
program that waits on an fd that is always ready, instead of calling
`xtc_yield`, parks and does not yield, so this change does not touch it.
That remains the better way to give up the loop where many short
requests run beside a few that compute: in the rows with 195 and 48
short requests above it gives 2,950 and 2,040 of them per second, before
and after, and a message waits 0.02 and 0.00 ms.  `xtc_yield` is the
better way beside file operations that are submitted one at a time:
twice as many on io_uring beside 10 ms runs.

`test_aio` `/busy_runs` counts the runs that ten writes and ten sleeps
take beside 10 ms runs, with and without a yield budget.  Before the fix
the sleeps took 605 on io_uring and 604 on epoll, against a bound of 30;
now they take 10 or 11.  `/busy_wide` counts them for what one poll has
to take in at once: a wake from a plain thread, 80 pipes, and four
direct writes.  `/busy_served_timer`, `/busy_served_msg`, and
`/busy_served_yield` count the requests that a due timer, or a message
with its reply, waits for on a busy loop, one case with another thread
that sends.  `test_sim_sched` checks under the simulator that a fiber
that computes does not hold a timer, and that a busy loop does not hold
a timer or a message (planted bugs 310, 311, and 313).  A simulation on
a native library, which this line allows, keeps the old rule, so that a
seed keeps its schedule.  No other simulator test's output changed.
2.1.15 and every release of this line before it have the defect.

## OPEN: a pinned fiber that computes delays migratable fibers on its loop, and the reverse

A loop keeps its pinned fibers in one queue and its migratable fibers in
another, and takes from the two in turn when both hold work.  If a fiber
in one queue computes for 10 ms at a time, and an event wakes many
fibers in the other, one of them runs after each of its runs.  Ten
sleepers that were due at the same instant beside such a fiber, on an
executor of one loop, ended late by, at the median and at most:

| computing fiber, sleepers | late by, ms |
|---|---|
| both pinned, or both migratable | 1 to 9, 1 to 9 |
| one pinned, the other migratable | 54 to 69, 100 to 110 |

The turns are as old as the two queues, and keep either kind from
starving the other.  The poll after a long run (the entry above) does
not help here: the fibers have been woken, and wait in their queue.  A
program avoids it by keeping the fibers of a loop that computes of one
kind; procs are pinned unless `xtc_proc_opts_t.migratable` is set.  main
has the same order.

## FIXED (2.1.16), fcontext builds only: on macOS a proc's exit blocked every signal in every thread

A proc that ended through `xtc_exit_self` or a kill (`xtc_exit_pid`, a
link) unwound to its entry with `setjmp` and `longjmp`.  On macOS
those two save and restore the signal mask, `longjmp` restores it with
`sigprocmask`, and `sigprocmask` there sets the mask of every thread
of the process, not only the caller's.  A loop thread blocks every
signal but the faults, `SIGABRT`, and the preemption signal, so the
first such exit blocked `SIGTERM`, `SIGINT`, `SIGQUIT`, `SIGCHLD`, and
the rest in every thread, the embedder's own signal-handling thread
included.  It was reported from PostgreSQL running on libxtc: the
server started and answered queries, and could not be stopped.  The
unwind has been `setjmp` and `longjmp` since 0.1.0, and libxtc's own
threads have blocked every signal since 1.4.2; before that an exit
spread whatever mask the loop's thread had.  2.1.15 and every
release before it had it.

This entry is about a build whose fibers run on fcontext, which on
macOS is arm64 by default.  On a ucontext build, which is every Intel
Mac, the OPEN entry below applies and the masks are still lost.

Measured on macOS 26.7 on arm64, with the main thread's `SIGTERM` open
and one loop on a second thread: the main thread's mask became the
loop thread's after `xtc_exit_self(0)`, after `xtc_exit_self(7)`,
after the proc's own `xtc_exit_pid` took effect at a receive, and
after a kill from another proc.  A proc that returned from its
function did not change it, and neither did a hundred yields (on the
fcontext substrate, the default there, which touches no mask).
Checked with a program that uses no libxtc: `sigprocmask` on one
thread changes another thread's mask there, `pthread_sigmask` does
not; `setjmp` with `longjmp` and `sigsetjmp(buf, 1)` with `siglongjmp`
change it, `_setjmp` with `_longjmp` and `sigsetjmp(buf, 0)` with
`siglongjmp` do not.

The unwind is now `_setjmp` and `_longjmp` on every POSIX platform,
which save and restore no mask.  The buffer is still a `jmp_buf`, so
a proc's size did not change.  Under ThreadSanitizer on x86-64 it
stays the compiler's builtin pair, which saves no mask either, and
Windows, which has no mask, keeps `setjmp`.

Elsewhere the old unwind was not wrong.  glibc's `setjmp` is
`_setjmp` and musl's is the same function, so Linux is unchanged.
FreeBSD's `setjmp` and `longjmp` call `sigprocmask` as macOS's do, but
its `sigprocmask` changes the calling thread only, so there the old
unwind cost a system call for every proc and a second for each one
that unwound, and broke nothing (read in FreeBSD's source, not run).
On macOS the same calls cost time too.  Measured on main, not on
2.1: 200,000 procs spawned and ended on one loop took 3.89 to 3.94
us each before and 3.62 to 3.70 after when they returned, and 4.20
to 4.26 before and 3.65 to 3.72 after when they called
`xtc_exit_self` (an 8-CPU arm64 host that was not otherwise idle, the
best of five rounds in each run, six runs of each build
interleaved).

`sigsetjmp(buf, 0)` with `siglongjmp` was the other choice.  It is
the same code as `_setjmp` on glibc, musl, macOS, and FreeBSD, and it
is in POSIX, which marked `_setjmp` obsolescent in 2008 and left it
out in 2024.  It lost on illumos, read in its source and not run:
on amd64 a `sigjmp_buf` there is 1024 bytes against a `jmp_buf`'s 64
(152 against 96 on sparcv9), and `siglongjmp` is `setcontext`, a
system call, so every proc would have grown and every unwinding exit
would have made a system call.  The libcs libxtc builds on all still
have `_setjmp`; on one that does not, the build fails at this line.

`test_proc` `/exit_keeps_signal_mask` opens `SIGTERM` on the main
thread, runs a loop on a thread that has every signal blocked, ends
one proc on it each of five ways, and requires both threads' masks
unchanged after each.  On macOS it fails on the old library every
time (30 of 30, at the first `xtc_exit_self`) and passes 200 of 200
with the fix; both were run on 2.1.  On glibc the old library passes
it (30 of 30, run on main): its `setjmp` saved no mask, so there was
nothing to tell apart.  So that the test holds the property on Linux
as well, the proc also opens `SIGUSR2` before it ends and a hook that
runs after the unwind requires it to be open still.  An unwind made
of `sigsetjmp(buf, 1)` and `siglongjmp`, which puts back the mask
saved at the proc's entry, fails that on glibc 30 of 30 (run on
main).  The test is skipped, with the reason, on a macOS ucontext
build.

Not fixed by this change: a contained fault, which did the same (the
next entry), and a macOS ucontext build (the entry after it).

## FIXED (2.1.16), fcontext builds only: on macOS a contained fault blocked every signal in every thread

A fault the guard contains (`xtc_fault_guard_install`) returns to the
proc's recovery frame, the one `xtc_proc_recovery_arm` arms or the one
every proc is given.  The frame is `sigsetjmp(buf, 1)`, and the fault
handler reached it with `siglongjmp`, which restores the signal mask
the frame saved.  On macOS it does so with `sigprocmask`, which sets
the mask of every thread there (the entry above).  So one contained
fault on a loop thread blocked `SIGTERM`, `SIGINT`, `SIGQUIT`,
`SIGCHLD`, and the rest in every thread.  The frame and the jump
date from 0.4.0, and libxtc's own threads have blocked every signal
since 1.4.2; before that a contained fault spread whatever mask the
loop's thread had at the arm.  2.1.15 and every release before it
had it.

Measured on macOS 26.7 on arm64 as in the entry above: the main
thread's mask became the loop thread's after a fault contained on the
frame every proc is given, and after one contained on the proc's own
frame, whether the proc then called `xtc_exit_self` or returned.

On macOS the handler no longer jumps.  It changes the context it was
given so that, when it returns, the fiber resumes in a small function
of libxtc's, on its own stack just below the frame that armed
recovery, and that function jumps to the frame with `_longjmp`.  The
return from the handler is what puts the thread right, for that
thread alone: the kernel sets the thread's mask, and whether it
counts as on its alternate signal stack, from the context the handler
returns with.  The mask there is the one the thread had at the fault.
The handler writes "not on the alternate stack" into it, because the
fiber resumes on its own stack whatever the fault interrupted.  The
function then sets the mask the thread had when the frame was armed,
which `xtc_proc_recovery_arm` now records, with `pthread_sigmask`, so
a recovery finds the same mask as on every other platform.

Two frames that were honoured before are not honoured on macOS now,
and a fault that would have been contained on them ends the process,
with the crash dump if the crash handler is installed:

- A frame armed with less than 4 KiB of the fiber's stack under it.
  The function the fiber resumes in needs room below the frame, and
  the handler refuses to resume it without.  Measured on main: a
  frame with 4168 bytes left is honoured and one with 4104 is not,
  where the release before honoured one with about 1300.  A proc that
  arms deep in a small stack (the minimum is 16 KiB) can meet this.
- A frame armed while the proc runs on a stack other than the one
  libxtc gave it.  No test reaches this one.

Every other platform keeps `sigsetjmp(buf, 1)` and the jump from the
handler.
Where it was checked, `siglongjmp` changes the calling thread's mask
only: run on glibc, read for musl, FreeBSD, and illumos, and not
checked for the other BSDs.

The header's macro did not change, and the fix is in the library
alone: a program compiled against an older `xtc_proc.h` gets it from
the new library without being recompiled.  Checked with a program
compiled against 2.1.15's headers and linked, statically, with the
fixed library: no contained fault changes another thread's mask.

An application's own fault handler, installed over the guard's, sees
one difference on macOS.  The guard's handler used never to return
from a fault it contained; now it does.  A handler that calls the
guard's and then simply returns works as before.  One that calls it
and takes its return to mean "not handled" (and then exits, aborts,
or re-raises) now ends a process whose fault had been contained:
measured on main, exit where the release before contained.  Such a
handler must return after calling the guard's.

The change the report asked for, `sigsetjmp(buf, 0)` with the jump
still made from the handler, was measured and rejected.  A jump out
of a handler that restores no mask leaves the macOS kernel treating
the thread as still on its alternate signal stack.  `sigaltstack`
then reports `SS_ONSTACK` and refuses a new stack with `EPERM`, and
the next fault's handler runs on the stack that faulted.  When that
fault is a stack overflow there is no stack to run on: with a jump
of that kind in the handler, a proc that overflowed its stack after a
contained fault killed the process with `SIGILL` and no crash dump,
where it now ends with the fault's signal and the dump.  Of the jumps
macOS has, only the one that restores a saved mask clears that state,
and it is the one that sets every thread's mask.

Cost on macOS: recording the mask is one `pthread_sigmask` call at
each arm, and every proc arms the frame it is given.  Measured on
main, not on 2.1: with 200,000 procs spawned and ended on one loop,
a proc that returned took 3.88 to 3.93 us before either fix, 3.63 to
3.65 with the exit fix alone, and 3.77 to 3.86 with this (the same
host and method as the entry above, six runs of each build
interleaved, on a host that was not idle).  So this gives back most
of what the exit fix gained for a proc that returns; one that calls
`xtc_exit_self` took 4.19 to 4.24 before and 3.79 to 3.88 after.  A
macro that expanded to `sigsetjmp(buf, 0)` on macOS would drop the
two system calls `sigsetjmp(buf, 1)` makes there, and measured about
0.27 us less.  It is not done, because a program compiled with it and
run against an older library would make the rejected jump.

`test_proc` `/fault_keeps_signal_mask` takes two contained faults in
a row on a proc's own frame, the first of them inside a handler that
runs on the alternate stack, and one on the given frame, on a loop
thread with every signal blocked while the main thread has `SIGTERM`
open.  It requires both threads' masks unchanged, the armed mask in
place at each recovery, each handler to have run on the thread's
alternate stack, and the thread to be off that stack at each
recovery.  On macOS it fails on the library before this change every
time (30 of 30: the main thread's mask) and with the rejected change
every time (30 of 30: the thread still on its alternate stack at the
first recovery, the second and third handlers on the fiber's stack),
and passes 200 of 200 with the fix.  On Linux, where
nothing changed, it passes before and after.  `test_dump`
`/dump/uncontained_after_contained` is the overflow after a contained
fault, and a fault on a loop thread that is not on a fiber; it fails
with the rejected change (20 of 20) and passes otherwise.
`/dump/contained_fault_landing` is about where a fault is recovered
and when it is not: a fault taken with a wild stack pointer must be
contained; a frame armed well above the 4 KiB limit must be honoured,
and one armed below it must be refused on macOS, with a dump, and
honoured elsewhere; and a fault in the recovery path of another must
not be contained.  It fails on macOS with the recovery moved to the
faulting stack pointer, with the limit's check removed, and with the
frame left armed after it fires (10 of 10 each), and the last of
those fails it on Linux too.  Under AddressSanitizer the fault tests
are skipped as before.

The x86-64 half of the macOS change was run only under Rosetta 2 on
an arm64 host, where the fault tests pass; an Intel Mac has the next
entry's defect in any case.

On 2.1 the first of those was measured again: the library before
this change fails `/fault_keeps_signal_mask` 30 of 30 on macOS and
the fix passes 200 of 200, with `/dump/uncontained_after_contained`
and `/dump/contained_fault_landing` passing 30 of 30 each.  The runs
with the rejected change, with the three changes that fail
`/dump/contained_fault_landing`, under AddressSanitizer, and under
Rosetta 2 were made on main.  2.1's `proc.c` change is main's but for
one line (its frame is the `sigjmp_buf` itself, where main wraps it
in a struct), and 2.1 has no `/fault_recovery_unpoisons` test.

## OPEN: on a macOS ucontext build every fiber switch blocks every signal in every thread

**Status:** open on 2.1 and 2.9.  After v2026.12.31 a default macOS
build of main uses fcontext on x86-64 too, and no longer has it.

A build whose fibers run on the ucontext substrate switches them with
`swapcontext`.  On macOS `swapcontext` puts the incoming context's
signal mask in place through `setcontext`, which calls `sigprocmask`,
and `sigprocmask` there sets the mask of every thread of the process
(the entry above).  Both sides of a switch block the signals an
application handles: a fiber's context blocks every signal but the
faults, `SIGABRT`, and the preemption signal, and the loop's own
context, restored on the way back, has its thread's mask.  So the
first fiber to run blocks `SIGTERM`, `SIGINT`, `SIGQUIT`, `SIGCHLD`,
and the rest in every thread, the embedder's signal-handling thread
included.  No proc has to exit or fault, and the two fixes above do
not help.

The builds that have it: macOS on x86-64 by default, so every Intel
Mac (2.1 has no fcontext for Mach-O on x86-64); macOS on arm64 when
configured `--with-coro=ucontext`; and the single-file amalgamation on
macOS, which always uses ucontext.  A default build on Apple silicon
has used fcontext since 1.23.1 and does not have it.

Measured on macOS 26.7 on arm64, with the main thread's `SIGTERM` open
and one loop on a second thread that has every signal blocked.  On a
`--with-coro=ucontext` build the main thread ended with every signal
blocked after a proc that only returned, after one that yielded a
hundred times and returned, and after each kind of exit.  An x86-64
build of the same tree, which takes ucontext by default, did the same
when run under Rosetta 2 on that host.  It was not run on an Intel
Mac.  Both were measured on main; 2.1 has the same substrate code and
the same default on macOS.

Nothing libxtc does after `swapcontext` can put the other threads'
masks back.  The cure is to not switch fibers with it: an fcontext
for Mach-O on x86-64, which this line does not have.  Until then an
application on such a build cannot keep a signal open in any thread
once a fiber has run, so a signal handler does not run.  Two ways of
taking a signal do not need it open, and both received a
process-directed `SIGTERM` on the arm64 ucontext build after a fiber
had run, where a handler on the main thread did not: `sigwait` on a
thread of the application's own, and a kqueue `EVFILT_SIGNAL` filter.

`test_thread_sigmask` printed "SKIP: no signals were delivered
(timing)" when none of its 200 signals reached the main thread.  On
the arm64 ucontext build that is what this defect produces every
time, and timing has nothing to do with it.  The test now fails in
that case, except on a macOS ucontext build, where it skips and says
why.

## FIXED (2.1.16): a kill of the process that runs xtc_app_shutdown left the app running

`xtc_app_shutdown` may be called from a process on the app's loop (on
a single-loop app, from any process that is not one of its children).
It parks while it waits for the children.  A kill of the caller during
that wait unwound it out of the shutdown: the supervisor was never
stopped, the loop never halted, and a second shutdown is refused, so
`xtc_app_run` did not return.  A child that ends the processes it owns
when it takes `XTC_APP_SHUTDOWN_MSG`, so as to leave none behind, kills
a request process that called the shutdown in just that way: on 2.1.15
the app ran on for good, 3 of 3 runs.

`xtc_app_shutdown` now masks a calling process from the moment it is
admitted until it is done, as `xtc_mask_enter` does.  A kill meanwhile
is deferred and takes effect as the call ends: the shutdown completes,
the report is written, `xtc_app_run` returns, and the call itself does
not return.  A child that waits for the caller to leave before it
finishes is no longer seen to drain, and is force-cancelled after
`drain_ns`; before, it could not be seen to drain either, since the
shutdown that would have seen it was gone.

`/m10.5/app/shutdown_caller_killed` is that listener and its request,
with the listener returning at once and with it waiting for the
request.  It fails before (the run does not return within 10 seconds)
and passes now.

## FIXED (2.1.16): xtc_app_destroy waited 5 seconds for a supervisor that could not exit, then leaked it

davros report 69.  `xtc_app_destroy` joined the root supervisor for up
to 5 seconds before it freed the loop.  The supervisor exits on its own
fiber, only that exit ends the join, and only a join that succeeds
frees the supervisor's handle.  When no thread ran the app's loop any
more and the supervisor had not exited, the join could not end: the
destroy took its whole 5 seconds, then freed the loop, and the
supervisor's process with it, and left the handle allocated (424 bytes
in 4 allocations with one child, which LeakSanitizer reports).  That is
every app destroyed without a completed run: one started and never run
(a caller whose next step after `xtc_app_start` failed), with or without an
`xtc_app_stop`, on one loop or on an executor; one run on a loop that
was stopped before its first step; and one whose loop was stopped
under the live supervisor with `xtc_loop_stop`.  The report's probe
has three of these (never run, stopped and never run, a loop stopped
before its first step); a variant of it has the other two.

When the app owns its loop or executor and no thread is running it,
`xtc_app_destroy` now tries the join once and, if the supervisor has
not exited, frees it after the loop.  Nothing else can hold it: its
process is freed with the loop, unrun, like any other still there.  A
supervisor frozen inside a child-cleanup wait also holds the list of
the children it is waiting for.  A group restart already kept that
list on the handle; a stop kept it in a local variable, and now keeps
it on the handle too, so that the destroy frees it.

Unchanged: an app that ran and stopped (the join succeeds at once), a
failed `xtc_app_start` (there is no supervisor), an owned loop that
another thread is still running (the 5 seconds), and an app on a
borrowed loop, where a supervisor that has not exited can still run
when the embedder runs the loop again, so the destroy waits 5 seconds
and then leaves the app allocated.

`/m10.5/app/destroy_unrun` destroys an app in each of seven such
states, bounds each destroy at 1 second, and requires the allocation
auditor to find nothing left.  It fails before (5000 ms in all seven;
4 allocations left in five of them, and 5 in the two whose loop was
stopped inside a child-cleanup wait) and passes now.

## FIXED (2.1.16): `xtc_tnt_stop` was lost until the system was fully up

`xtc_tnt_start` blocks, so a program installs its signal handler before
it calls it, and the handler's `xtc_tnt_stop` can come at any point
from then on.  Two stretches lost it.  Until `xtc_tnt_start` had built
its shards and published the runtime, `xtc_tnt_stop` found no runtime
and returned.  From there until the executor's threads ran, the stop
reached the executor, and `xtc_exec_run` begins by clearing its stop
flag.  Either way the system came up and ran until the next stop.
Measured on 2.1.15 by making the stop at each allocation of
`xtc_tnt_start`'s start in turn: all 41 points before the publication
lost it, and 2 of the 4 after; and examples/08_tnt's echo server, sent
SIGTERM the moment its port accepted, kept running in 17 of 20 starts.
xtc_tnt(3) called `xtc_tnt_stop` safe from a signal handler and said
nothing of this.

A stop request is now kept until a run honors it.  `xtc_tnt_stop`
records the request before it looks for a runtime, and `xtc_tnt_start`
looks for a request after it has published one, so one of the two
sees the other.  A request made while the system starts stops it as
soon as it is up; one that comes before the shards have started also
keeps the boot Isolate from being spawned.  The shard, not only the
caller of `xtc_tnt_stop`, now stops the executor, from inside its run,
which is what closes the second stretch.  `xtc_tnt_start` also waits
for a stop in progress on another thread before it frees the runtime
that stop is using.  `xtc_tnt_stop` takes no lock and allocates nothing
(atomic stores and a `write` per shard and per loop) and preserves
`errno`.

One case that was a silent no-op behaves differently, and it is the
fix: a stop made while no system runs is no longer dropped.  The next
`xtc_tnt_start` returns `XTC_OK` at once, having started nothing; that
run uses the request up, so the call after it starts.  A run that
started clears, as it ends, any request made during it.  So a program
that calls `xtc_tnt_stop` after `xtc_tnt_start` has returned (a late
signal, a second shutdown path) and then runs a system again in the
same process gets `XTC_OK` from that call without a system, where
2.1.15 started one.

The same echo server on the new library: SIGTERM at start-up stops it
in 20 of 20 starts.  `test/tnt/test_tnt_stop.c` raises a signal whose
handler stops, before `xtc_tnt_start`, and then makes a stop at every
allocation of the start in turn (45 points on Linux with io_uring, 41
of them before the runtime is published); it fails on the old `tnt.c`
at the first of each.  Planted bug 291 (`TNT_STOP_UNLATCHED`) is caught
by `test_sim_tnt` at its first seed.

`xtc_tnt_spawn_on` has the same window and is NOT changed: with no
system it spawns nothing and returns
`XTC_TNT_SPAWN_TYPE_NOT_ALLOCATED`.  xtc_tnt(3) and xtc_tnt.h gave
"main before xtc_tnt_start" as a place to call it from, which was
never true; they now say it is valid only while the system runs, and
that the place to spawn the first Isolates, and to start whatever will
call `xtc_tnt_spawn_on`, is the init of the boot Isolate
(`spec.boot_type`), which runs once every shard exists.

## FIXED (2.1.16): a call from another thread could use an `xtc_tnt` system after `xtc_tnt_start` freed it

`xtc_tnt_stop` and `xtc_tnt_spawn_on` read the running system from any
thread, and `xtc_tnt_start` frees it when it returns, so a call still
in progress then went on in freed memory: it takes a shard's lock,
queues on it, and wakes it.  A caller is only at risk while it is off
its CPU inside the call.  Measured on 2.1.15 with four threads that
share one CPU calling `xtc_tnt_spawn_on` across 20 short runs:
AddressSanitizer reported a use after free in 12 of 12 tries, and a
plain build failed in 12 of 12.  The same threads calling
`xtc_tnt_stop` died of SIGPIPE in 12 of 12 (the stop wrote a shard's
wake pipe after the run had closed it), and with SIGPIPE ignored
AddressSanitizer reported a use after free in 11 of 12.

Both calls now hold the system while they use it, and `xtc_tnt_start`
waits for the holders before it frees anything.  A call that finds no
system holds nothing, so callers that keep calling cannot delay the
return.  `xtc_tnt_stop` stays free of locks and allocation.
`test_tnt_stop` holds an `xtc_tnt_spawn_on` at the allocation it makes
and stops the system there; `xtc_tnt_start` must not return meanwhile.
xtc_tnt(3) and xtc_tnt.h now say that such a call is safe.

## FIXED (2.1.16): an `xtc_lrlock` without a `sync_fn` lost or doubled updates

`xtc_lrlock_publish_full_sync` and a lock's first publish copied one of
its two copies over the other only through the lock's `sync_fn`, and
copied nothing when it had none.  The writer's copy then lagged the
readers' by one publish: a writer that changed the data directly and
published with `xtc_lrlock_publish_full_sync` read back 1, 1, 2 over
three rounds of `n++`, and one that logged each change with
`xtc_lrlock_apply_op` read back 2, 2, 4, the first op applied twice.
A lock without a `sync_fn` now copies with `memcpy`, as the path for an
operation log that could not grow already did, and both read back 1,
2, 3.  A lock with a `sync_fn` is unchanged.  `xtc_lrlock_publish`
still replays the logged operations and copies nothing else, so a
writer that changes the data directly publishes with
`xtc_lrlock_publish_full_sync`.

## FIXED (2.1.15): a timed wait on Windows could time out early

On Windows a timed off-loop wait (`xtc_amutex`, `xtc_arwlock`,
`xtc_notify`, `xtc_sem`, `xtc_wg` and the other `sync.c` waits with a
`timeout_ns`, and the futex stand-in under them) could return its
timeout code before its timeout had passed: the condition-variable
sleep it rests on is timed on the scheduler tick, and returned early (a
2 ms wait ended after 1.39 ms).  The wait now checks the clock after a
timeout and sleeps again for what is left, so it returns its timeout
code only once the deadline has passed.  Other platforms are not
affected.

## FIXED (2.1.15): sqlxtc did not stop on SIGTERM under a scan load

The sqlxtc example's page provider topped the buffer pool's free list up
to its target in each tick, and that last pass had no bound.  When
fixers on the other loops took frames as fast as it freed them (three
full scans on a 4-loop server), the pass never ended: the provider held
its loop for the whole scan, and the server's drain, parked on that
loop, waited behind it, so SIGTERM did not stop the server within its
bound (`test_sqlxtc_stop`: 3 to 4 failing runs in 8 on a 224-thread
host, on 2.9 and on v2026.12.12 alike).  The pass now evicts at most
PP_SLICE frames per tick, as the provider's other two passes do; a miss
that finds the free list empty evicts for itself.  12 of 12 runs (288
stops) passed after, the slowest 0.72 s.  The library is not affected:
this is the example's buffer manager.

## FIXED (2.1.14): a signal restarted an `xtc_io_poll` wait with its whole timeout

The epoll, poll, kqueue, event-port and AIX backends retried an
interrupted wait with the caller's whole timeout, so a thread signalled
more often than its timeout never timed out.  On macOS the preemption
tick (`xtc_exec_set_preempt`) is wall-clock time and signals every
armed loop thread, idle or not, so a loop parked on a timer longer than
the tick interval slept until a tick happened to miss it.  A signal now
ends the wait (`XTC_OK`, no events) and the loop polls again with what
is left of its deadline, as select and io_uring already did;
`test_io_events` (`/m2/io_events/E9_signal_ends_wait`) covers it.

## FIXED (2.1.14): the kqueue backend reported a readable fd only once

`xtc_io`'s readiness backends report an fd that is still readable on
every `xtc_io_poll` until the caller drains it (level-triggered), as
epoll with `EPOLLIN`, poll, select and io_uring do.  The kqueue backend
(FreeBSD, macOS, the other BSDs) registered its filters `EV_CLEAR`,
which made them edge-triggered: a readiness event the caller did not
act on was never reported again.  A program that drives `xtc_io`
itself and defers an event (holds the registration across polls, as
`examples/32_relay` does while it waits for a spool write) then never
saw the fd again and waited forever.  The library's own fd waits
(`xtc_proc_wait_fd`, the net and TLS waits) register per park, so they
were not affected.  The filters are now plain `EV_ADD`;
`test_io_events` (`/m2/io_events/E8_level_triggered`) covers it.

## FIXED (2.1.14): a callback's payload sat at an odd address

`xtc_svr`, `xtc_fsm` and `xtc_lrlock` hand user code a pointer into a
frame of their own, and the frame put a header ahead of the payload: an
fsm event at offset 1, an fsm call at 21, an svr call at 10 (from a
plain thread) or 26 (from a proc), an svr cast at 1, and an lrlock op
replayed at publish at 4 (mod 8).  A selective receive's predicate saw a
small message inside its envelope, at 8 (mod 16).  A callback that read
its payload the natural way, `*(const int *)msg`, made a misaligned
load: undefined behaviour in C, which UBSan's alignment check reports,
a fault on a strict-alignment host, and a misaligned atomic if the
callback used one.  Nothing documented the payload as unaligned.

The frames never leave the process, so their layout changed (no ABI
change): each header is padded to 16 bytes, the lrlock log's entries
are 16-aligned, and the envelope's inline payload sits at offset 64.  On
a 64-bit target every payload a callback, a receiver or a predicate is
handed now starts aligned for any fundamental type, whatever address
the sender passed, and xtc_proc(3) (ALIGNMENT), xtc_svr(3), xtc_fsm(3)
and xtc_lrlock(3) say so.  A type stricter than `max_align_t` is still
never guaranteed.  `test_fsm` (`/fsm_payload_aligned`), `test_svr`
(`/payload_aligned`), `test_lrlock` (`/lrlock_replay_aligned`) and
`test_proc` (`/recv_payload_aligned`) send from every source offset
0..7 and read a `uint64_t` and a `long double` from the pointer they
are given.

`xtc_slab_create` also took an `align` below 8, or one that is not a
power of two, and then linked free slots through misaligned pointers;
it now raises one below 8 to 8 and refuses the other with
`XTC_E_INVAL`, as it does a shared-memory `shm_base` off that alignment.

## FIXED (2.1.14): a staged `xtc_tnt` I/O op in flight at the stop leaked its argument block

A staged I/O op (`xtc_tnt_submit_recv`, `xtc_tnt_io_send`,
`xtc_tnt_io_send_owned`, `xtc_tnt_submit_close`) runs in a courier
fiber that parks on the fd with a 48-byte argument block, and with the
buffer of an `xtc_tnt_io_send_owned`.  A runtime stopped while a courier
waited (`xtc_tnt_stop` with a recv outstanding, the normal state of a
server's connection) freed the fiber with its loop and leaked the block
and the buffer.  LeakSanitizer reported it on main for an example's
self-test.  The shard now keeps its couriers' blocks on a list and frees
what is left when it is destroyed.  `test_tnt_courier_stop` stops with a
recv in flight; it failed under LeakSanitizer before.  A timer still
armed by `xtc_tnt_register_timer` at the stop leaked its argument block
(32 bytes) the same way; that one is fixed in 2.1.16.

## FIXED (2.1.14): the allocation auditor charged a process for the library's own caches

`xtc_alloc_audit_proc_leaks` attributes each live allocation to the
process that was current when it was made.  The library grows its own
tables and caches on whatever fiber happens to be running, so a process
that freed everything of its own was still reported holding memory after
it was reaped: the first process to sleep grew the loop's timer heap, a
process that spawned children was charged their task structures and the
process table's growth, and the first process to send was charged the
message caches (49 allocations, 22,120 bytes for a process that spawns
40 children, sends 100 messages, and sleeps).  A leak check over a real
program failed for no leak.

Those allocations are now the library's: a thread-local bracket around
each site makes the auditor record them under the none pid.  What a
process owns and must free (a received message, its memory contexts) is
still charged to it.  xtc_alloc_audit(3) lists both.  `test_alloc_audit`
(`/m9/alloc_audit/library_caches_unowned`) covers it.

## FIXED (2.1.14): a lock released before an aborted waiter ran was granted to it, and lost

A lock-manager waiter that is aborted (a deadlock victim of
`xtc_lockmgr_check_deadlocks`, or a locker passed to
`xtc_lockmgr_failchk` or `xtc_lock_release_all` while it waits) is only
marked; it leaves the queue when its own fiber or thread runs.  If the
lock was released before then, the release granted the lock to the
aborted entry.  That grant was counted nowhere, the victim returned
`XTC_E_DEADLK` and unlinked the entry from the waiting list it was no
longer on, and the lock stayed held by nobody: every later request got
`XTC_E_AGAIN` (or waited forever) on a free lock, and
`xtc_lockmgr_n_held` went to -1 after the victim's
`xtc_lock_release_all`.  An aborted entry also held a new request back
while it sat in the queue, so a no-wait request for the free lock was
refused.  Found on main by an example whose two transfers deadlock on
one loop.

A release now skips an aborted waiter, a new request is not held back by
one, and the waiters behind it are promoted when it leaves the queue.
`test_lockmgr` (`/m13/lockmgr/aborted_waiter_not_granted`) and the DST
tier `test_sim_lockmgr` (planted bug 251) cover it.

## FIXED (2.1.14): `xtc_unlink` left the other end of the link

A link is two entries, one in each proc, and `xtc_link` and
`xtc_proc_spawn_link` add both.  `xtc_unlink` removed only the caller's.
So after a proc unlinked a peer, the peer's exit still reached it: a
proc that does not trap exits was killed by the peer's abnormal exit,
and a proc that traps exits got an EXIT message for it.  Found on main
while writing an example whose listener unlinks a session it is about
to stop so that only the monitor's DOWN reports it.

`xtc_unlink` now drops both entries, each under its proc's table lock
(the lock `xtc_link` already took for the peer's list; it now takes it
for the caller's list too, since a peer's unlink edits that list from
the peer's loop).  An EXIT already queued for the caller stays queued.
`test_proc` covers it (`/m8/proc/link_semantics`, cases d), and
`test_proc_link_race` unlinks across loops while the peer exits.

## FIXED (2.1.14), security: `xtc_net_unix_recv_creds` reported an unknown sender as root

`xtc_net_unix_recv_creds` returned `XTC_OK` with uid and gid 0 whenever
it could not read the peer's credentials: always on Windows, illumos,
OpenBSD, NetBSD, and (because the macOS branch tested a FreeBSD-only
macro) macOS; when the kernel refused the query; and on Linux for a
descriptor with no UNIX peer, where the kernel answers -1 and the call
passed it through.  0 is root, so a server that authorized a request by
comparing the uid against 0 or an allow list containing root admitted
every sender on those platforms.  xtc_net(3) documented the 0.

The call now fails closed.  When it cannot name the sender it returns
`XTC_E_NOSYS` (no mechanism on the platform) or `XTC_E_INTERNAL` (the
kernel refused, or the descriptor has no UNIX peer, which on FreeBSD
and macOS also covers an IP socket, where the same option number reads
`IP_OPTIONS`), and sets the uid and gid to `UINT32_MAX`.  The bytes were
still received: `*out_n` and the buffer are valid, the sender is
unknown.  A caller that reads the data on any return other than
`XTC_E_AGAIN` keeps working; one that granted on `XTC_OK` alone is now
safe.  `test_net` (`/m2/net/uds_creds_fail_closed`, a UDP socket) covers
it, and `/m2/net/uds_listen_dial` now checks the uid and gid it gets on
Linux, FreeBSD, and macOS against the process's own.

## FIXED (2.1.14): an lwlock's holder was the thread, not the fiber

`xtc_lwlock_release`, `xtc_lwlock_held_by_me`,
`xtc_lwlock_held_by_me_in_mode`, and the lock-order tracker read a
held-list kept per thread, but a loop runs many fibers on one thread
and a contended acquire parks the fiber, so every fiber on a loop
shared one list.  A fiber that never took a lock saw another fiber's
hold as its own (`held_by_me` returned 1), and its release popped the
other fiber's entry and dropped that fiber's exclusive hold, so a third
fiber then took the lock exclusive while the first still held it.  The
tracker reported inversions no fiber made, from one fiber's hold and
another's acquire.  A migratable process that acquired on one loop and
released on another found no entry in the second thread's list, so the
release did nothing and the lock stayed held: the next acquire waited
forever.

The held-list now belongs to the running fiber (a plain thread keeps
its own), moves with a migrating fiber, and a release of a lock the
caller does not hold leaves every other holder alone.  A fiber's first
acquire allocates its list, so `xtc_lwlock_acquire` and
`xtc_lwlock_acquire_cond` can now return `XTC_E_NOMEM` there, without
taking the lock.  `test_lwlock` covers it (`/m13/lwlock/fiber_holder`,
`/fiber_track`, `/fiber_migrate`).

## FIXED (2.1.14): a finished task's park woke the next task spawned on the loop

A plain task (`xtc_task_spawn`) that parked with `xtc_task_park_on_timer`
or `xtc_task_park_on_fd`, was run early by an `xtc_waker_wake` (a channel
send, another task), and then returned `XTC_TASK_DONE` left the park
armed.  The loop recycles a finished plain task's struct for the next
`xtc_task_spawn`, and the old park still named it: when the timer came
due, or the fd became ready, it woke the new task, which had parked on
something else.  A timer park also kept `xtc_loop_run` from returning
until its deadline (a one-second park in examples/21_logship held the
loop a second past the end of the work).  Coroutines and processes
were not affected: they leave a park only through code that disarms it.

A task that finishes now drops its timer and fd park first.
`test_timer` covers both (`/m3/timer/Tm18_done_drops_park`).  Note that
a task woken early still holds its park until it finishes, so parking
again on the next step returns `XTC_E_INVAL` (one park in flight, as
xtc_loop(3) says).

## FIXED (2.1.14): a process-local slab offset named another object once the cache grew

`xtc_slab_offset` in the default process-local mode numbered a chunk by
its place in the cache's chunk list, and `xtc_slab_resolve` walked the
list to that place.  A new chunk goes to the front of the list and a
reap unlinks empty ones, so after the cache grew by one chunk, or
reaped one, an offset taken earlier resolved to a slot in a different
chunk: another object, or memory no longer in the cache.  Nothing
reported it.  Shared-memory mode, whose offsets are region-relative,
was not affected.

A chunk now carries an id fixed when it is made, and the offset is the
id times the chunk size plus the slot's place in the chunk, so it names
its object for the object's life.  Both calls now hold the cache lock
for their walk, which they did not before.  `test_slab`
(`/m11/slab/offset_stable_across_growth`) covers it.

## FIXED (2.1.14): network and other library waits blocked a coroutine's loop, or spun off a fiber

The library's own fd waits and poll loops decided whether to park the
caller by asking whether it had a pid, as `xtc_blocking_run` did
(below).  A coroutine (`xtc_async`, `xtc_exec_async`) is a fiber with
no pid, so from a coroutine `xtc_net_recv_frame`, `xtc_net_send_frame`,
and `xtc_net_send_framev` blocked the loop thread in poll(2) on a
non-blocking fd, and `xtc_exit_pid_deadline`, the arena-group reap
wait, and the app drain waits slept the loop thread.  A 300 ms
`xtc_net_recv_frame` wait from a coroutine gave another coroutine on
the loop 0 turns; from a process, 4,068,160.  The poll loops that
called `xtc_proc_sleep` whatever the caller was spun on a plain thread
instead, because it refuses one: `xtc_fsm_join` off a process burned a
CPU for as long as it waited and returned a timed join at once, and
`xtc_osproc_wait` off a fiber did the same (a child that ran 1 s cost
992 ms of CPU).

A coroutine now parks on the fd, or on a timer, like a process, and a
plain thread sleeps.  No symbol, layout, or error code changes.
`test_net_frame` (`/m2/net_frame/coroutine`), `test_fsm`
(`/m10.5/fsm/fsm_join_off_proc`), and `test_osproc`
(`/m10/osproc/wait_off_fiber`) cover it.

## FIXED (2.1.14): `xtc_blocking_run` from a coroutine ran fn on the loop thread

`xtc_blocking_run` decided whether its caller was a fiber by asking
whether it had a pid.  A coroutine (`xtc_async`) is a fiber with no
pid, so from a coroutine the call ran fn inline on the loop thread,
which its header and xtc_blocking(3) say it never does.  Every
`xtc_aio_*` call that takes the blocking pool from a coroutine (a
backend with no native file I/O, an io_uring submission that falls
back) then stalled every other fiber on its loop for the length of the
system call.  Measured with 4 KiB direct random reads from 128 fibers
on one epoll loop: 8,102 reads per second as coroutines, one at a time,
against 163,086 as processes.

The test is now whether there is a running fiber, and a coroutine parks
on the pool like a process.  `xtc_blocking_run_off_loop` refuses a
coroutine with `XTC_E_INVAL`, as it refuses a process.  No symbol,
layout, or error code changes.  `test_blocking` covers it
(`/m9/blocking/coroutine`).

## FIXED (2.1.14): `xtc_app_shutdown` did not ask a child whose mailbox was full

`xtc_app_shutdown` asks each static child to finish by sending it
`XTC_APP_SHUTDOWN_MSG`.  It sent the request as an ordinary message
under the child's `mailbox_cap` and discarded the result, so a child at
its cap when the drain began never got it: the call waited out
`drain_ns` and then force-cancelled the child.  A probe with a child at
a cap of 4 kept full by a sender was forced in 5 of 5 runs.

The request now takes the admission of a library reply (above): it
passes a full mailbox and the simulator's spurious-full buggify, and
only a child that has exited refuses it.  It is bounded at one per
child, since an app has one shutdown.  No symbol, layout, or error code
changes.  `test_app` covers it (`/m10.5/app/shutdown_full_mailbox`).

## FIXED (2.1.14): `xtc_xsend` returned success for messages the child then dropped

The child side of an `xtc_xproc` channel runs a pump that reads each
frame the parent sent and puts it in the child root's mailbox.  It
offered each frame once, as an ordinary send under the root's
`mailbox_cap`, and freed it when the mailbox was full, after the
parent's `xtc_xsend` had returned `XTC_OK`: 6000 one-byte messages sent
to a root that was busy for a moment arrived as 4096, the default cap.

The pump now waits while the root's mailbox is full, on POSIX and on
Windows.  Waiting, it stops reading the channel, the channel fills, and
the parent's `xtc_xsend` blocks until the root catches up.  A root that
exits ends the wait, and the child process exits as before.  No symbol,
layout, or error code changes.  `test_xproc` covers it
(`/m10.10/xproc/to_child_backpressure`).

## FIXED (2.1.14): a server's reply to a caller with a full mailbox was lost

davros report 41.  `xtc_svr_reply`, `xtc_fsm_reply` and the
supervisor's reply to `xtc_sup_add_child` sent the reply to an
in-process caller as an ordinary message, under the caller's
`mailbox_cap` and the simulator's `proc.mbox.spurious_full` buggify.
When the caller's mailbox was full the reply was refused, freed, and
lost.  The caller waits on the reply's tag, so it saw neither the reply
nor an error: a call with a timeout failed with `XTC_E_AGAIN` after it,
which reads as a slow server, and a call with no timeout (-1) waited
forever.  `xtc_sup_add_child` returned a spurious `XTC_E_AGAIN` after
its 5 s wait.

The three replies now bypass the cap and the buggify, as a DOWN does:
only a caller that has exited refuses one.  The bound is the caller's,
not the traffic's: a proc waits for one call at a time, and each wait
drops replies with a stale tag.  Under the simulator a reply also
crosses a partition and takes the net latency without a mailbox slot,
as a DOWN.  The reply is not marked as a message the library sent,
so the library's own DOWN receivers never take one.  No symbol, layout,
or error code changes.  `test_svr_edge`, `test_fsm`,
and the DST tier `test_sim_svr_full` (planted bug 229) cover it.

## FIXED (2.1.13): a failed fsync of the sqlxtc log's directory after a checkpoint lost acknowledged commits

The sqlxtc example compacts its one-file log at every checkpoint (the
periodic online checkpoint, `sx_storage_checkpoint`, the open that
rebuilds the page file, and the clean close) by writing a new file and
renaming it over the log, then fsyncs the directory so the rename is
durable.  It ignored that fsync's result (and a failure to open the
directory), so a checkpoint whose fsync failed returned success and the
log kept taking commits in the new file.  A crash that then undid the
rename brought the old log back, and every commit acknowledged after
the checkpoint was gone, with no message: 100 of 100 in a probe that
failed the directory fsync with EIO at one checkpoint and committed 100
more.

A failed directory fsync after the rename now fails the checkpoint with
an I/O error and fail-stops the log, as a failed log write does: the
next commit is refused, the server reports the I/O error to clients,
and stderr names the directory and the error.  A restart opens the
store from whichever log the rename left.
`examples/06_sqlxtc/test_wal_dirsync` covers both the offline and the
online checkpoint.  The same defect, in the main line's segmented log,
is fixed there too.

## FIXED (2.1.12): sqlxtc readers past 256 connections read unpinned, and GC reclaimed versions under them

The sqlxtc example's version GC frees a version once no live snapshot
can reach it, and it learns the live snapshots from a registry of 256
slots.  Since 1.59.0 a connection claims a slot at its first statement
and keeps it until it closes, and the server admits up to 1000
connections by default (`--max-clients`).  The connection that found all
256 slots claimed read without a pin, so the GC and the inline
autovacuum could reclaim a version the statement was about to read: a
SELECT missed rows, and an autocommit UPDATE could find no row to change
and report success.  Measured with 256 idle connections holding the
slots: autocommit SELECTs on another connection missed rows in 393 to
610 of their reads in 2 s, every run.  A store with fewer than 257
connections open at once that had each run a statement was not affected.

Such a connection now pins its snapshot on an overflow list that the
horizon scan reads as well as the slots; the scan stays lock-free until
the registry first fills.  `examples/06_sqlxtc/test_snap_full` covers
it, and planted bug 221 (the scan skips the list) is caught by
`test_sim_sqlxtc_gc`.

## FIXED (2.1.11): a wolfSSL server with no certificate fails at the handshake, like the others

A SERVER context created without `cert_file` and `key_file` cannot
complete a handshake.  OpenSSL, mbedTLS and GnuTLS create its connections
and fail the handshake with `XTC_E_INTERNAL`.  wolfSSL refused
`xtc_tls_create` instead, with `XTC_E_NOMEM`, in any wolfSSL build
without PSK (a plain `./configure` build; Debian's `--enable-distro`
build has PSK and deferred like the others).  The wolfSSL backend now
makes no wolfSSL session for such a connection, and its handshake, read,
write and shutdown return `XTC_E_INTERNAL`, so the four backends agree on
every build.  The new `test_tls_server /no_cert` checks it on each.

---

## FIXED (2.1.11): `xtc_ncpus` costs about 1 us on illumos, not 130

On illumos `xtc_ncpus` found the usable CPUs by asking the kernel about
every CPU id up to `_SC_CPUID_MAX` (`p_online` and `pset_assign`, two
system calls per id, about 130 us a call on a 20-CPU host).  It now makes
one `pset_info(PS_MYID)` call, which returns the calling thread's CPU
partition without its offline CPUs, about 1 us, and it counts the same
CPUs as before in every processor-set and offline state measured.

---

## FIXED (2.1.11): `--enable-shared` links on illumos

`configure --enable-shared` built `libxtc.a` on illumos and then failed
to link `libxtc.so`.  The link line handed the illumos link-editor (what
gcc drives there) GNU ld's `--version-script`, which it rejects, and the
x86-64 preemption trampoline's bare `call xtc_yield` became a PC32 text
relocation that the `-z text` link refuses.  The trampoline now calls
`xtc_yield@PLT` (the same bytes and relocation on Linux), and on illumos
configure links with `-h` and a version 2 mapfile (`-M`), which the
build writes from `dist/libxtc.map` and the objects' symbols
(`dist/libxtc_mapfile.awk`).  The shared library exports the same
761 symbols on the same version node as the Linux build.
`test/m0/test_symbols.sh` uses `gnm` and `greadelf` where the system
tools take no GNU options, so its shared-library checks run on illumos
too.

---

## FIXED (2.1.11): the crash dump survives several threads faulting at once

Backported from 2.7.0 (davros, report 37).  `xtc_crash_handler_install`'s
handler guarded against a fault inside the dump with one process-wide
flag.  When two threads faulted together the first set it and started
writing, and the second found it set and re-raised with the default
action, which killed the process while the first was still in its
backtrace: the dump stopped after its banner, with no backtrace and no
`loops:` or `procs:`.  That is the common case for a data-parallel
kernel, where a bad index or weight faults on every worker thread within
microseconds.  The fault guard's escalation (`xtc_fault_guard_install`)
had the same process-wide flag, so with the guard installed a second
thread's fault skipped the crash handler altogether.

Both places now tell threads apart by `pthread_self()`.  The first faulting
thread claims the dump with one compare-and-swap; any other thread that
faults while it writes sleeps in the handler (an async-signal-safe
`poll` with no descriptors) until the first thread's re-raise ends the
process, and the dump's last line counts them: `*** 6 more thread(s)
faulted while this dump was written ***`.  The wait is bounded at 10
seconds, after which the waiting thread re-raises its own signal, so a
dump that hangs (a loop lock a faulted thread held, a stderr nobody
reads) still ends in a core.  A second fatal signal on the thread that is
writing the dump still ends the process at once, as before.

The handler touches no thread-local storage, so a crash inside the
allocator (glibc's double-free abort, a fault with an allocator's lock
held) still prints the dump in a process that loaded TLS-using modules
with `dlopen` after its threads started.  The fault guard's own handler
(`xtc_fault_guard_install`) still reads thread-local storage to find the
faulting proc before it escalates, so with the guard installed such a
`SIGSEGV` can still hang before the dump in a shared build, as it did
before this release; `SIGABRT` does not go through the guard.

Measured on 2.7.0 with davros's probe (8 `xtc_par` workers, every one
faulting), 20 runs each: a full dump (one banner, the backtrace and
`procs:`) in 0 of 20 before and 20 of 20 after, both without and with
the fault guard.  2.1 has no `xtc_par`, so its `test_dump` gained
`/concurrent_faults` with 8 plain threads faulting together (20 runs
without the guard and 20 with it, each must show the whole dump) and
`/stalled_dump` (with stderr blocked, the process must still die by its
signal after the 10-second bound, and a `SIGABRT` to the writing thread
must end it at once); both fail before the change.

---

## FIXED (2.1.11): `xtc_fs_mkstemp` is close-on-exec from the moment it exists on macOS

Backported from 2.7.0.  2.1.10 made every libxtc descriptor
close-on-exec, and `xtc_fs_mkstemp` takes the flag from `mkostemp(tmpl,
O_CLOEXEC)`.  macOS's SDK declares no `mkostemp` under any feature macro
(macOS 15, arm64 and x86-64), so `configure` answers no there, and the
fallback called `mkstemp` and then set `FD_CLOEXEC`: a `fork` + `exec` on
another thread between the two calls inherited the temporary file.

Where the headers have no `mkostemp`, `xtc_fs_mkstemp` now generates the
name itself and opens it `O_CREAT | O_EXCL | O_CLOEXEC`, mode 0600,
retrying with a new name while one exists, with `mkstemp`'s template
rules (at least six trailing `X`s, rewritten in place).  The flag is part
of the open, as with `mkostemp`.

`test_fs /mkstemp_fork_race` forks in a loop on one thread while another
creates temporary files, and fails if any child holds a new descriptor
an exec would keep.

## FIXED (2.1.11): `xtc_osproc_spawn` of a program from a fiber crashed the child on macOS x86-64

Backported from 2.7.0.  A program spawned with `xtc_osproc_spawn`
(`argv`, not `fn`) from a proc died of `SIGBUS` before it ran, on every
spawn, so the parent's `xtc_osproc_wait` reported a signalled child
(`test_osproc /wait_with_mail` failed 8 runs in 8).  The fork child runs
on the parent fiber's stack until it execs, and it built the new
program's environment in a 32 KB array on that stack (4096 entries).  On
macOS x86-64 the compiler probes a frame that large on entry through
`___chkstk_darwin`, and Darwin's x86-64 probe, on any stack that is not
the thread's own, touches one more word about the frame's size BELOW the
last page it probed: about 61 KB below the stack pointer for this frame,
which on a 64 KiB fiber stack is the stack's guard page.  arm64 macOS
probes correctly and Linux does not probe at all, so only macOS x86-64
saw it.

The parent now allocates the array before the fork (the child still
fills it from its own `environ`, and still allocates nothing), so the
child's frame is a few dozen bytes.

## FIXED (2.1.11): the floating-point environment is per fiber on macOS x86-64

Backported from 2.7.0.  A fiber's rounding mode, flush-to-zero and
denormals-are-zero settings, and the sticky exception flags it raised,
leaked to whichever fiber ran next on the thread, and the fiber came back
with that fiber's modes.  On macOS x86-64 libxtc runs fibers on
`swapcontext` (there is no Mach-O x86-64 fcontext), and Darwin's x86-64
`swapcontext`, unlike glibc's, keeps neither MXCSR nor the x87 control
word: a plain `getcontext`/`makecontext`/`swapcontext` program with no
libxtc shows a fresh context starting with its resumer's modes.  So
`test_async /C10_fp_env_per_fiber` failed there; CI's macOS job runs on
arm64 only, where fibers use fcontext, which saves FPCR and FPSR.

The ucontext substrate now saves MXCSR and the x87 control word on each
side of every switch on macOS x86-64, and a new fiber starts from its
creator's, as `fctx_x86_64_sysv.S` and glibc's `swapcontext` do.  FreeBSD
and illumos keep both registers in `swapcontext` (measured the same way)
and are unchanged.

## Upstream: bugs in other projects that libxtc users can hit

Each entry here is a defect in an operating system, a compiler runtime
or a library that libxtc depends on, and not in libxtc.  Each says what
a libxtc user sees, what was measured, what libxtc does about it, what
you do, and where the fix is.

### FreeBSD 15.0 and 15.1: a process at its fd limit sent a descriptor wedges in the kernel

**Affects** FreeBSD 15.0 before 15.0-RELEASE-p13 and 15.1 before
15.1-RELEASE-p3.  **Symptom:** a process whose descriptor table is full
and that is sent a descriptor over a unix socket hangs in `recvmsg` for
good: one thread spins in `soreceive` in R state, `SIGKILL` stays
pending, and only a reboot ends the process.  libxtc 2.1.x never passes
descriptors itself, but an application that does over its own sockets
is affected.  **Evidence:** seen on a 15.1-RELEASE-p2 host, and
reproduced on a 15.1-RELEASE-p8 VM with the upstream fix reverted.
**What you do:** update the base system (`pkg upgrade -r FreeBSD-base`
or `freebsd-update`, then reboot), and keep descriptor headroom in any
process that receives descriptors.  **Upstream status:** fixed by
FreeBSD-SA-26:57.unix (CVE-2026-58090): releng/15.1 commit 0e4c26a82cb1,
releng/15.0 21de91422ca2, stable/15 06833c3e9813.  The advisory
describes a use-after-free in the same code and does not mention the
hang.

### macOS: a socket passed while its sender has closed it can lose its data

**Affects** macOS 15 (measured, x86-64 and arm64); the code involved is
the same in the macOS 26 kernel sources.  **Symptom:** a process passes
one end of a socket pair with `SCM_RIGHTS`, writes into the other end and
closes it; the receiver takes the descriptor and reads end-of-file.
Linux and FreeBSD deliver the bytes.  A pipe, a file and shared memory
are not affected.  libxtc 2.1.x never passes descriptors itself, but an
application that passes sockets over its own unix sockets is affected.
**Cause (from the kernel source, confirmed by measurement):** the unix
socket garbage collector starts from descriptors that are themselves in
flight, so a socket that sits only in a message queued on the receiver's
channel looks unreachable once the sender closes its copy, and the
collector empties it.  It runs whenever any unix socket on the system is
freed, by any process.  **What you do:** have the receiving process send
its own end of the channel over a private socket pair it keeps, and leave
that message queued for as long as the channel is open.  The end is then
in flight while still held, so the collector reaches its queue and every
socket waiting there.  Writing only after the receiver has the socket,
or keeping its other end open, does not avoid the loss: with an
unrelated socket pair freed while the passed socket was in flight, both
delivered 0 of 900 in a plain-socket probe on macOS 15, and the anchored
end delivered 1789 of 1800 (the probe anchors after the sender has
started, which accounts for the losses).  **Upstream status:** not yet
reported to Apple.

### Apple libpthread, macOS x86-64: a large frame on a fiber stack probes past the guard page

**Affects** macOS on x86-64 (the code is the same in libpthread-519 and
libpthread-539.100.4, the newest published); arm64 is correct.
**Symptom:** a function whose frame is 4 KiB or more, called on a fiber
stack, dies with `SIGBUS` in `____chkstk_darwin` although the stack has
room for the frame.  **Cause:** the compiler calls `____chkstk_darwin`
to probe a frame of a page or more.  On a stack that is not the thread's
own (a fiber stack, a `sigaltstack`), the x86-64 version probes it a
page at a time, then restores the ORIGINAL frame size before its last
probe and subtracts it again, so the last probe lands about twice the
frame size below the stack pointer.  The arm64 version subtracts what is
left after the loop, which is right.  **Evidence:** on a 64 KiB fiber
stack a 30,808-byte frame faulted at 59,480 bytes below the caller's
stack pointer (7 pages plus the frame), on the final probe instruction.
**What libxtc does:** the one library frame on a 2.1 fiber path large
enough to reach the guard page, the fork child's 32 KB environment array
in `xtc_osproc_spawn`, moved to the parent in 2.1.11 (the FIXED (2.1.11) entry above); before
2.1.11 a spawn from a fiber on macOS x86-64 crashed the child.  The
largest library frames left on a fiber path outside Linux-only code are
about 4.3 KiB (`xtc_xspawn_entry` and the exec preparation in the
parent, measured with gcc `-fstack-usage` on Linux), so their last probe
lands about 9 KiB below the stack pointer.
**What you do:** on macOS x86-64, keep any frame of 4 KiB or more of your
own off a fiber (put large buffers on the heap), or give the fiber a
stack with at least twice that frame's size free below the call.
**Upstream status:** not yet reported upstream.

### LLVM AddressSanitizer: stale poison on a fiber stack after a recovered fault

**Affects** libxtc 2.1.x built with `-fsanitize=address` (clang or gcc)
when the application arms its own `xtc_proc_recovery_arm()`.
**Symptom:** after a contained fault, ASan reports a
`stack-buffer-overflow` on a local variable that was never overflowed.
On FreeBSD the runtime also prints "ASan is ignoring requested
__asan_handle_no_return".  **Cause:** the fault unwinds the fiber's
stack by `siglongjmp` without running ASan's frame cleanup, so the
shadow for the skipped frames stays poisoned, and the recovered branch
then reads a local in that window.  ASan's `siglongjmp` interceptor
calls `__asan_handle_no_return()`, which clears only the signal stack
and the thread's own stack, not the mmap'd stack a fiber runs on, and
refuses any stack over 64 MiB (FreeBSD's default thread stack is
512 MiB).  Measured on this line: 133 poisoned bytes of a 400-byte
skipped window, the same figure `main` reports.

**libxtc 2.1.x cannot work around it, and the obvious fix was tried and
measured.**  The frame that reads the stale poison is the
APPLICATION's landing frame, so unpoisoning from the library's own
default landing in `__proc_entry` leaves the report exactly as it was
(built both ways with clang and ASan, identical failure).  libxtc 2.4
and later fix it by making the `xtc_proc_recovery_arm()` macro call an
exported hook, so the cleanup runs in the consumer's frame where the
locals are, and that needs a new exported symbol, which a patch release
of an LTS line cannot add without breaking its ABI promise.

**What you do on 2.1.x:** call `__asan_unpoison_memory_region` yourself
at the top of your recovered branch, over the locals you read there,
under `#if defined(__SANITIZE_ADDRESS__)` so a normal build is
unaffected; or move to 2.4 or later.  Only ASan builds are involved:
nothing is actually corrupted, and a release build of the same code is
correct.  The library's own default landing path is clean (a proc that
faults without arming its own recovery runs the whole at-exit and
monitor walk on that stack with no report), and `test_proc` under ASan
is 42 of 42 with no ASan report, so this affects only consumer-armed
recovery.

**Upstream status:** a limit of the runtime rather than a reported bug.
libxtc tells it each fiber's bounds through
`__sanitizer_start_switch_fiber` on every switch, but on the
`siglongjmp` path, which runs on the signal stack, the runtime asks the
operating system for the thread's stack instead and never looks at the
fiber's.  The warning's own text points at
https://github.com/google/sanitizers/issues/189 (swapcontext support,
closed in 2018), and the request to silence it is
https://github.com/google/sanitizers/issues/980 (open since 2018).

### OpenSSL 3.2 to 3.4: LeakSanitizer reports leaks when kernel TLS is declined

**Affects** OpenSSL 3.2.0 to 3.2.4, 3.3.0 to 3.3.3, and 3.4.0 to 3.4.1
(the code is not in 3.1 and earlier).  **Symptom:** a libxtc program
that calls `xtc_tls_enable_ktls` before a TLS 1.3 handshake, on a host
where the kernel declines kernel TLS (no `tls` module loaded, or a
cipher the kernel cannot do), fails under LeakSanitizer with about
9 KiB leaked in 14 allocations, every frame inside libssl and libcrypto
(`BIO_new_ex` from `ssl_set_new_record_layer` from
`tls13_change_cipher_state`, and `ssl_init_wbio_buffer`).
`test_tls_ktls /roundtrip` and `/declined` show it.  **Evidence:** one
ASan build of `test_tls_ktls` run against each library: OpenSSL 3.3.3
and 3.4.1 leak, 3.4.3 and 3.5.9 do not.  Without a sanitizer nothing is
visible; the leak is per connection that asked for kernel TLS and was
declined.  **libxtc cannot work around it:** OpenSSL's kernel-TLS record
layer frees its failed state with the wrong call, inside the handshake.
**What you do:** use OpenSSL 3.2.5, 3.3.4, 3.4.2, 3.5.0 or later; or do
not call `xtc_tls_enable_ktls` where the kernel cannot take the
connection.  **Upstream status:** fixed by
https://github.com/openssl/openssl/pull/27111 ("Memory leak fix
ktls_meth.c", for https://github.com/openssl/openssl/issues/27028),
merged 2025-03-25 to master and the 3.2, 3.3, 3.4 and 3.5 branches.

### MSVC AddressSanitizer: a rare false stack-buffer-overflow at thread start

**Affects** MSVC builds with `/fsanitize=address` (measured on Windows
Server 2022, x64).  **Symptom:** about one run in six to eight of the
smoke test reports `stack-buffer-overflow ... WRITE of size 360` in
`_asan_wrap_memset` called from `RtlInitializeResource` during a new
OS thread's startup (`BaseThreadInitThunk`, `RtlUserThreadStart`),
before any libxtc code runs on that thread.  **Evidence:** the same
rate and the same stack with every libxtc change of that round reverted.
Builds without ASan, including the `/WX` gate, never show it, and a
re-run passes.  **libxtc cannot work around it:** the write is in the
Windows loader's thread initialization, under the ASan runtime's
interceptor.  **What you do:** treat it as a flake in MSVC ASan runs
only, and re-run.  **Upstream status:** no public report found on the
Visual Studio Developer Community or GitHub; not yet reported upstream.
The full measurement is in "MSVC ASan: pre-existing, rare
thread-startup flake" below.

## CHANGED (2.1.10): every file descriptor libxtc returns is close-on-exec

Backported from 2.6.0 (davros, report 32).  A descriptor from
`xtc_fs_open`, `xtc_fs_mkstemp` or `xtc_bdev_open` carried no
`FD_CLOEXEC`, so a child this process spawned while one was open
inherited it.  Sockets have had the flag since 0.1, so files were the one
kind of libxtc descriptor that crossed an exec: a `posix_spawn` of
`curl` from a server holding open config, store and cache files handed
`curl` every one of them for the length of the call, which kept a deleted
file's blocks allocated until the child exited.

On POSIX the flag is part of the open: `O_CLOEXEC` in `xtc_fs_open`'s
flags and on `xtc_bdev_open`'s device, `mkostemp(tmpl, O_CLOEXEC)` for
`xtc_fs_mkstemp`, plus the slab's PSI descriptors.  On Windows all three
go through the CRT's `_open`, whose handle IS inheritable, so they now
pass `_O_NOINHERIT` -- measured on Windows ARM64, where `xtc_bdev_open`'s
descriptor was the one that leaked.  `configure` and `meson` probe for
`mkostemp` rather than assume it (it is not in POSIX); every libc
measured -- glibc, musl, FreeBSD, illumos -- declares it under the
feature macros `xtc_int.h` sets.  macOS does not, and the fallback there
left a window, closed in 2.1.11 (FIXED (2.1.11) above).

**THIS IS A BEHAVIOUR CHANGE, in a patch release.**  A program that
relied on a child inheriting a descriptor from one of these calls now
finds it closed in the child (its reads fail `EBADF`).  It is here rather
than held for a feature release because the old behaviour hands a child
process read and write access it was never meant to have, which is a
security property, not a convenience.  A caller that WANTS a child to
inherit a descriptor clears the flag itself after the open:
`fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) & ~FD_CLOEXEC)`, or
`SetHandleInformation` on Windows.  There is no flag to opt out.

`test_fs`'s `/cloexec` case asserts it on each kind of descriptor
(through `GetHandleInformation` on Windows, where `FD_CLOEXEC` has no
meaning).

## FIXED (2.1.10): a fault on a thread that runs caller code writes its crash dump

Backported from 2.6.0 (davros, report 34).  libxtc creates every thread
of its own with all signals blocked, which is right for process-directed
signals, but a SYNCHRONOUS fault whose signal is blocked is
force-delivered with the DEFAULT action: on a thread that never unblocked
them a `SIGSEGV` killed the process outright and
`xtc_crash_handler_install`'s handler never ran, so no "xtc fatal signal"
dump or backtrace was written.  The loop threads have opened them since
2.2.  Three threads that run the CONSUMER's own code never did, and a
consumer whose code faults there got no diagnosis at all:

| thread | the caller code it runs |
|---|---|
| blocking-pool workers | the `fn` of `xtc_blocking_run` / `_off_loop` (a GPU wait, a decode, a third-party library) |
| lock-manager deadlock detector | `opts.victim_pick_fn`: in the DEFAULT detect mode (`XTC_LOCK_DETECT_PERIODIC`, what `XTC_LOCKMGR_OPTS_DEFAULT` sets) this thread is itself the caller of `xtc_lockmgr_check_deadlocks`, so the picker runs here |
| slab PSI listener | the pressure `fn`, after a reap |

The criterion is "does consumer code run on this thread", nothing
narrower.  The other threads libxtc creates stay blocked because they
run library code only: the `xtc_app` signal drainer (`xtc_app_shutdown`),
the `xtc_xproc` parent-gone watcher (`getppid` plus `_Exit`), and the
macOS kqueue preempt helper (`kevent` plus `pthread_kill`).

All three now open `SIGSEGV`, `SIGBUS`, `SIGFPE`, `SIGILL` and
`SIGABRT` at the top of their bodies, through a new internal helper
(`__os_thread_open_fault_signals`) that the loop threads use as well so
the set cannot drift between them.  **The fault is still not contained**:
containment is a proc construct (`xtc_fault_guard_install` turns a fault
on a proc's fiber into that proc's death) and a pool thread carries no
proc even when the parked caller is one, so the guard has nothing to
unwind there, armed or not.  What changes is that the dump gets written
before the process dies.  The pool does NOT open the preemption signal
(`SIGVTALRM`): its handler redirects the interrupted FIBER's context and
a pool thread runs no fiber, and a thread that explicitly arms its own
timer gets the signal unblocked by `xtc_preempt_arm` itself.

`test_dump`'s `/pool_thread_crash_handler` forks a child that faults
inside an `xtc_blocking_run_off_loop` fn and another that faults inside
a `victim_pick_fn` the detector calls, and requires the dump in each
child's stderr.  The PSI listener has no in-suite case: real cgroup
memory pressure cannot be produced on demand from inside the process, so
the listener thread's own signal mask was measured instead (SIGSEGV
blocked before the fix, open after, SIGTERM blocked in both).

## FIXED (2.1.10): `xtc_ncpus` honours a FreeBSD cpuset and an illumos processor set

Backported from 2.6.0 (davros, report 35).  On Linux `xtc_ncpus` counts
only the CPUs the caller may run on, but on FreeBSD and illumos it
returned `sysconf(_SC_NPROCESSORS_ONLN)`, every ONLINE CPU.  A process in
a cpuset then sized a pool by a number larger than the CPUs it could use,
and pinning those threads failed.

FreeBSD intersects with `cpuset_getaffinity(CPU_LEVEL_WHICH,
CPU_WHICH_PID, -1)`; the level is the one that answers "what may run
now", measured against what the kernel accepts for a pin (under a plain
`cpuset -l` thread mask, `CPU_LEVEL_CPUSET` reports the whole machine and
`CPU_LEVEL_WHICH` reports the mask, which is what Linux's
`sched_getaffinity` does under `taskset`).  illumos had the same defect
with a second direction: a CPU is usable when its processor set is the
one the process is in, so both a process bound into a set (which saw
every CPU) and a process in NO set (which saw CPUs belonging to someone
else's set) were wrong.  The predicate was verified against
`processor_bind` over every CPU id in both states.

Two further defects in the same code, found while reviewing the first
version of this backport:

- The illumos count UNDERCOUNTED whenever a CPU was offline.  It walked
  `p_online(id, P_STATUS)` and bounded the walk by
  `sysconf(_SC_NPROCESSORS_ONLN)` -- the ONLINE count -- while counting
  an offline CPU against that bound, because `P_OFFLINE` is `0x0001`, a
  non-negative value, and the test was `>= 0`.  So each offline CPU cost
  one usable CPU: 17 reported where 18 were pinnable, measured on a
  20-CPU host.  The predicate is now the STATE (`P_ONLINE` or
  `P_NOINTR`) and the walk's bound is `sysconf(_SC_CPUID_MAX)`, the
  kernel's own largest CPU id (255 on that host), which also replaces an
  `n * 4 + 64` guess that would have undercount silently on a host with
  sparse ids.
- FreeBSD treated an `ERANGE` from `cpuset_getaffinity` as "no cpuset"
  and fell back to the whole machine.  `ERANGE` means the mask did not
  fit the size passed, which happens when the running kernel's `MAXCPU`
  exceeds the `CPU_SETSIZE` libxtc compiled against; the buffer now
  doubles until it fits (to at most 1 MiB of mask) and reports failure
  beyond that rather than a wrong number.  No host here can produce the
  case, so that path is reasoned from the man page, not measured.

`test_cpu`'s `/ncpus_usable` case asserts that `xtc_ncpus` EQUALS the
number of CPUs the kernel accepts a pin to.  Equality, not an upper
bound: the first version asserted only `n > usable` and so could not see
the undercount above.  The exception is a cgroup v2 CPU quota, which is
a share of time rather than a set of CPUs and legitimately caps the
count while every CPU of the mask stays pinnable; under one the
assertion is against the quota's own figure, read through
`__os_cpu_quota_ncpus` -- the same code `xtc_ncpus` uses, so the test
cannot drift from what it checks.  2.1 has no `xtc_topology`, so the
count is the assertion; 2.6 also checks the reported CPU identities.

`test_cpu`'s `/affinity` and `/affinity_enforced` pinned to CPU 0 on
every non-Linux platform, which a FreeBSD cpuset of {1,3,5,7} or an
illumos processor set of {1,3} refuses; they now pin to a CPU the kernel
accepts.

## FIXED (2.1.9): `XTC_FS_DIRECT` opened a buffered file on Linux, and the alignment was a constant

From davros report 30.  On Linux with the GNU C Library, an
`xtc_fs_open(XTC_FS_DIRECT)` returned a descriptor with no `O_DIRECT`,
and `xtc_fs_dio_align` answered 4096 on every axis without asking the
kernel.  Both had one cause: glibc declares `O_DIRECT`, `statx()` and
`STATX_DIOALIGN` only under `__USE_GNU`, and libxtc's internal umbrella
header asks for `_XOPEN_SOURCE 700` plus `_DEFAULT_SOURCE`, neither of
which sets it.  So every `#if defined(O_DIRECT)` in `os_file.c`
compiled to nothing, `__xtc_dio_is_direct` reported 0 for every
descriptor (which also disarmed the `XTC_DIAGNOSTIC` alignment assert
in `xtc_aio`), and the alignment query tested `STATX_DIO_ALIGN`, a name
no header defines, so the `statx` branch never compiled either.

Nothing failed.  Reads and writes worked, through the page cache, while
the API said they bypassed it.  davros measured the cost on an LLM
expert-streaming decode at 13% to 29% of throughput, plus a second copy
of every byte read held in the page cache its own cache was sized to
avoid.  `xtc_bdev_open` never reopened a real block device `O_DIRECT`
for the same reason (`io_bdev.c` carries the same prologue).  Every
2.1.x release is affected, on Linux with glibc only; musl defines
`O_DIRECT` unconditionally and was always getting direct I/O, and the
BSDs, macOS and illumos expose their own spelling by default.

Both files now define `_GNU_SOURCE` on Linux ahead of every system
header, and the query uses `STATX_DIOALIGN`.

**The alignment values a Linux caller sees change.** They were
4096/4096/4096 and are now what the kernel reports for that file: on
ext4 and XFS over a 512-byte-logical NVMe, a memory alignment of 8 and
an offset and length granularity of 512.  A caller that honours what
`xtc_fs_dio_align` returns needs no change, and one that hardcoded 4096
still works, because 4096 satisfies a 512-byte requirement; a caller
that widens every read to 4096 can now read less.  This is a behaviour
change in a patch release, taken deliberately: reporting a constant
that the kernel contradicts is the defect, and over-reporting 4096 is
wrong on any device that needs more.  The 4096 fallback remains for
kernels before 6.1, for file systems that report no alignment, and for
a C library whose header predates the constant (musl 1.2.5 defines
neither `STATX_DIOALIGN` nor the `stx_dio_*` members).

Asking the kernel exposed a second defect, fixed in the same change.
ext4 and XFS report `stx_dio_mem_align` 4, which is below
`sizeof(void *)`; `xtc_fs_dio_alloc` rejected it with `XTC_E_INVAL`,
where `xtc_fs.h` promises only `XTC_OK` or `XTC_E_NOMEM`, because C11
`aligned_alloc` requires at least that much.  Setting `O_DIRECT`
without this would have turned a silently-buffered open into a hard
allocation failure for every Linux caller.  `xtc_fs_dio_align` now
reports a memory alignment of at least `sizeof(void *)`: a stricter
alignment always satisfies a looser one.

**A `xtc_bdev` buffer on a real device must be aligned too, and the
library now says so before the kernel does.**  Reviving `O_DIRECT` also
revived `xtc_bdev_open`'s reopen of a real block device, which binds the
caller's buffer ADDRESS to the device's DMA alignment
(`/sys/block/<d>/queue/dma_alignment`) on top of the offset and length
rules `xtc_bdev.h` already stated.  A `malloc` buffer need not meet it:
on a loop device whose alignment is 511, a `xtc_bdev_pread` through one
failed `EINVAL` where 2.1.8 (whose reopen never compiled) read the bytes
through the page cache.  On an NVMe reporting 3 every buffer passes, so
the failure depends on the host's device and no CI runner sees it.
`xtc_bdev_open` therefore asks `xtc_fs_dio_align` once, when the direct
reopen succeeds, and `xtc_bdev_pread` / `xtc_bdev_pwrite` screen the
buffer address against it, returning `XTC_E_INVAL` -- the code the two
existing rules use -- rather than letting the kernel answer `EINVAL` for
a length it happens not to tolerate (Linux 6.12 refuses a misaligned
direct read of any length on a loop device; 6.18 accepts 512 bytes and
refuses 4096).  `xtc_fs_dio_alloc` gives a buffer that passes.  The
buffered path a regular file takes is unchanged: nothing was reopened,
so a `malloc` buffer at any address still works.  `test/m2/test_bdev`
gained `/dev_buffer_alignment`, which runs against the device
`XTC_BDEV_TEST_DEV` names and skips otherwise, and
`/file_buffer_any_address`, which pins the buffered path.

This is the second deliberate behaviour change in the patch release, and
it arrives with the reopen rather than after it: shipping a reopen that
makes a documented buffer fail, and documenting the rule in a later
release, would leave 2.1.9 with a failure mode and no rule.  It needs no
new symbol, because `xtc_fs_dio_align` is already public on 2.1.

No new symbol, no layout change and no new error code: 2.1.9 stays ABI
identical to 2.1.8.

## FIXED (2.1.8): a fiber that died inside an RCU read side held every grace period

**What it was.**  A proc that was killed (`xtc_exit_pid`), exited
(`xtc_exit_self`), or took a contained fault inside `xtc_rcu_read_lock`
unwound past its `xtc_rcu_read_unlock`, and `xtc_loop_fini` freed the
fibers parked on a loop without their reader slots.  Either way the
slot stayed in its read side for good, and every later
`xtc_rcu_synchronize` in the process waited forever; a recycled task
struct inherited the open read side too.  A server whose clean shutdown
killed or abandoned a connection fiber inside a read side hung in its
store's close.  Every release with fiber reader slots is affected,
through 2.1.7.

**Fix.**  The loop ends such a fiber's read side when the fiber
finishes (however it ends) and when its loop is finalized.  A loop
that has stopped but still exists keeps its parked fibers' read sides,
since it may run them again: stop those readers, or finalize the loop,
before synchronizing.  `test/m13/test_rcu` `/dead_fiber_read_side`
(exit, kill, fini, and recycle) hung on each route before and passes
after; `test_sim_rcu`'s dead phase catches planted bug 141.

Two cases stay as they were.  A proc that recovers from a contained
fault and carries on still holds the read side it faulted in, until
its recovery block calls `xtc_rcu_read_unlock` or the proc exits.  And
the read side of a proc that exits ends after its `xtc_proc_at_exit`
callbacks run, so a callback of a proc that exited inside a read side
must not call `xtc_rcu_synchronize`: it waits for itself forever.

## FIXED (2.1.8): a forked child hung or crashed in the blocking pool

**What it was.**  A child made by `fork` has only the forking thread,
but it inherited the pool's whole state: the started flag, the idle
count, the queue, and the list of fibers parked in `xtc_blocking_run`.
Three symptoms followed.  Since 2.1.3, a child that finalized an
inherited loop (`xtc_loop_fini`, so also `xtc_exec_fini` and
`xtc_app_destroy`) while a fiber of that loop was parked in
`xtc_blocking_run` waited forever for an offload that only the parent's
threads could finish.  In every release with the pool, a child's own
`xtc_blocking_run` hung once the parent had started the pool (the item
was queued behind idle threads the child does not have), and a child's
`xtc_blocking_shutdown` crashed in `pthread_join` on the parent's thread
ids once the parent had three or more pool threads.  A fork could also
copy a pool lock held by a parent thread, and the child then hung on
its first use of the pool.

**What to do.**  Upgrade to 2.1.8.  On older releases, a child that
must not hang can avoid the pool (no `xtc_blocking_*` call, no
finalizing an inherited loop) and leave with `_exit` or `exec`.

**Fix.**  A `pthread_atfork` child handler, registered when the
library is loaded, re-initializes the pool's locks and condition
variables in the child and gives it an empty pool that keeps the
configured size: the child's first offload starts its own threads, and
`xtc_blocking_shutdown` there stops only those.  Offloads in flight or
queued at the fork are the parent's, and the child never runs or
completes them: a fiber of an inherited loop parked in
`xtc_blocking_run` stays parked, finalizing that loop no longer waits
for it, and an inherited `xtc_blocking_submit` item is dropped.  There
is no prepare or parent handler, so the parent runs nothing of the
pool's at a fork, takes no lock, and never waits for a thread inside
the pool.  A prepare handler that took the pool lock would deadlock
the parent inside `fork` against an allocator whose fork handlers were
registered after libxtc's (handlers run newest first, and the pool
allocates while it holds its lock).  On FreeBSD the shared library is
linked with `-z nodelete`: there a `dlclose`d library's fork handlers
are not dropped when the program did not link libthr itself, and the
next fork would call into unmapped code.  `test/m9/test_blocking`
`/loop_fini_fork`, `/fork_own`, `/fork_run_started`, `/fork_shutdown`,
`/fork_race` (200 forks while another thread takes the pool lock,
before any offload), and `/fork_race_done` (200 forks while two
threads wait for offloads off the loop) fail on 2.1.7 (the child dies
of its 5 s alarm, or of SIGSEGV in the shutdown case) and pass on
2.1.8; `/fork_run_cold` passes on both.  With the handler registered at the first offload
instead of at load, `/fork_race` still hangs a child within the first
few forks.

## FIXED (2.1.9): `xtc_dns_resolve` did not start Winsock

Every other Winsock-using entry in `src/io/io_net.c` starts Winsock on
its first call, so a program linked against libxtc never calls
`WSAStartup` itself.  `xtc_dns_resolve` went straight to `getaddrinfo`,
so a process whose FIRST network call it was got `WSANOTINITIALISED`
and saw `XTC_E_INVAL` -- the code an unknown name returns, which left
the caller unable to tell a resolver failure from an un-started
library.  The consumer that found it (davros, report 29.2) resolves its
`--host` argument before it binds, to decide whether the address is
loopback, and on Windows fell back to judging the configured text.
Every release through 2026.11.29 and 2.1.8 is affected.
`xtc_dns_resolve` now calls the same once-only start-up as its
neighbours, and `xtc_net_udp_sendto` does too for symmetry (its `fd`
argument meant Winsock was already up there).  Only Windows was
affected; on POSIX the start-up is a no-op.
`test/msvc/test_dns_winsock.c` is a standalone MSVC driver that
resolves `localhost` as a fresh process's first network call, which
Winsock's process-wide one-shot start-up requires: it fails before the
fix and passes after.

## FIXED (2.1.7): `xtc_rcu_synchronize` freed objects under readers

**What it was.**  `xtc_rcu_synchronize` advanced the global epoch with a
load and then a store.  Two threads calling it at once could both store
E+1, so an advance was lost, and a thread preempted between the load and
the store moved the epoch backwards.  Each grace period then waited on
the wrong epoch, and an object retired since was freed while a reader
still held it.  A second defect hid behind the first: the reclaim emptied
the whole retirement bucket (epoch % 4).  While one caller waited out a
long reader, others could advance the epoch four or more, and an object
retired into that same bucket, still held by a newer reader, was freed
with the bucket.  So a fetch-add alone does not fix it.  A third, in
the memory ordering, affects even one writer: a reader published its
epoch with a release store and then loaded the protected pointer, and a
release store may be reordered after a later load (x86 does it, through
its store buffer).  The writer's scan could miss a reader whose pointer
load had already found the object the writer just retired.

Every release since 0.1 is affected.  The first two need two or more
`xtc_rcu_synchronize` calls in flight at once: from two or more
threads, or from two or more fibers, on one loop or several (a fiber's
call yields while it waits, so another fiber can call it meanwhile).
A program that makes every call from one thread or one fiber, or that
serializes its calls with its own mutex, is not exposed to them.  The
third needs only a reader and a writer on different OS threads, even
with a single writer, so every multi-threaded use is exposed, though
the window is a few instructions wide.  libxtc
itself never calls `xtc_rcu_synchronize` (`xtc_chash` and `xtc_cskip`
leave it to the caller).

**What to do.**  Upgrade to 2.1.7.  Serializing every
`xtc_rcu_synchronize` call behind one mutex avoids the first two
defects on older releases, but no workaround covers the third.

**Fix.**  The epoch advances with a fetch-add, so each caller gets its
own grace period, and every retirement is stamped with the epoch it was
retired in.  A caller frees only the records two or more epochs older
than its own advance, and leaves newer ones in the bucket for the caller
whose grace period covers them.  A reader runs a sequentially
consistent fence after it publishes its epoch, `xtc_rcu_retire` one
before it reads the epoch, and `xtc_rcu_synchronize` one between its
advance and its scan; the comment above `xtc_rcu_synchronize` gives the
argument under the C11 model.  The fence costs the read side about 9 ns
on x86-64 (a lock+unlock pair, measured on a 48-core host: 7.0 ns
before, 16.0 ns after on one thread; 13.4 and 21.3 ns on each of 32),
and about 1.4 ns on aarch64 (12.4 to 13.8 ns).  It is the one
performance regression 2.1.7 accepts: `xtc_chash` lookups and every
outermost `xtc_rcu_read_lock` cost one more fence, about +2.5 ns per
chash get on x86 (17.5 -> 20.0 ns, the perf-gate cell
`micro_chash_get` against 2.1.6), about +1.4 ns on aarch64.
`test/m13/test_rcu`
`/concurrent_synchronize` (8 threads, 20,000 calls each) rose by
156,883 to 156,985 instead of 160,000 before and rises by exactly
160,000 after.  `/concurrent_stress` (6 reader threads, 4 writer threads,
3,000 swaps each, a poisoned free) saw 3,436 to 4,792 reads of a freed
node per run before, 483 to 774 with a fetch-add but the old bucket
reclaim, and 0 after.  At one writer, or four writers behind a mutex, it
passed 40 of 40 runs before the fix.  `/publish_order` (a writer and a
reader thread on two cores, 10,000,000 grace periods, a reader that saw
the writer's old flag must not see the writer's done mark inside its read
side) failed in 10 of 20 runs with only the reader's fence removed, and
passes with it; with one writer on the old code (no fetch-add involved)
a litmus of the same shape failed in 9 of 10 runs.  It is
probabilistic and x86 evidence alone: the test does not catch the
missing fence on aarch64 (ARMv8 orders a release store before a later
acquire load), and on riscv64 only rarely (1 run in 20 with a 100x
longer reader window); the argument is the guarantee.  The simulator,
which runs one fiber at a time, cannot see this class.  `test_sim_rcu` runs the first two under
DST: planted bugs 92 (load and store) and 93 (whole-bucket reclaim) are
caught on both built-in seeds.

## FIXED (2.1.6): a custom deadlock-victim picker got node indices, not locker IDs

`xtc_lock_victim_pick_fn` is documented as receiving the locker IDs of
the lockers in a deadlock cycle.  The detector passed it its own
internal node indices instead (0, 1, 2, ...), so a picker that looked a
candidate up, logged it, or chose by ID saw the wrong values.  The
victim it returned was mapped back the same way, so the lock manager
still aborted one locker of the cycle; it was the picker's view that
was wrong.  The picker now gets the lockers' IDs, and its choice maps
back to the right locker.  The default and the other built-in policies
never went through this path and are unchanged.
`test/m13/test_lockmgr.c` `/victim_cycle` builds a cycle of lockers 6,
7 and 8 and a picker that chooses 7 by ID; it fails on 2.1.5 (the
picker sees 0, 1 and 2) and passes now.

## FIXED (2.1.6): an `xtc_xproc` child whose fate is unknowable reported exit code 4

When the shadow proc of an `xtc_xproc` child cannot wait for the child
(`xtc_osproc_wait` fails), its DOWN and link EXIT carried kind
`XTC_DOWN_KIND_EXIT` with exit code 4: the value of
`XTC_DOWN_KIND_NOCONNECTION`, passed as an exit code.  They now carry
kind `XTC_DOWN_KIND_NOCONNECTION`, which xtc_xproc(3) documents for a
child whose end the parent cannot see.  On Windows the shadow had no
such path: when the child's exit code cannot be read it now reports
NOCONNECTION instead of an exit code, and when the wait for the child
cannot be registered `xtc_xproc_monitor` and `xtc_xproc_link` no longer
return `XTC_E_IO` with the shadow parked forever; they succeed and the
shadow reports NOCONNECTION.  `test/m10/test_xproc.c`
`/wait_fail_noconnection` (injection point `xproc.shadow.wait_fail`)
fails on 2.1.5 with kind EXIT and passes now; the MSVC smoke test
checks the same on Windows.  The Windows failures of the real calls
are not tested: neither call fails on demand.

## FIXED (2.1.6): an RNG draw outside a sim run depended on the address layout

An un-seeded thread's first `xtc_rand_u64` draw seeds the thread from
the monotonic clock XORed with the address of its own state cell.  A
DST harness also draws between `xtc_sim_clock_enable` and
`xtc_sim_exec_run`, with the virtual clock on but no run active; there
the address carried the process's ASLR layout into the draw, and the
determinism guard sees neither.  With the virtual clock on, the seed is
now the virtual time XORed with a constant.  Off the virtual clock
nothing changes, so real threads still get distinct streams.
`test_sim_determinism_guard` gains a case: two concurrent threads must
draw the same value there; it fails on 2.1.5 and passes now.  On this
line no pinned seed changes: the six sqlxtc DST tests give the same
output with 2.1.5's and 2.1.6's library, in every process tried.

## FIXED (2.1.5): sqlxtc handed a dropped table's id, and its rows, to a new table

**What it was.**  The sqlxtc example allocated a table id as one past
the largest id in its catalog.  DROP TABLE wrote a tombstone over the
table's catalog row and left the table's rows in place.  Version GC at
a clean close, and the log compaction of a crash recovery, both remove
a tombstone no snapshot needs, so after either one the catalog no
longer named the dropped id.  The next CREATE TABLE took that id and
read the dropped table's rows as its own: drop a table that holds a
row, close (or crash), reopen, create a new table, and the new table
already holds the old row.  Index ids were reused the same way (DROP
INDEX clears its entries, so a reused index id showed no stale
entries).

**Fix.**  Each catalog keeps a high-water row at rowid 0: the largest
id a DROP removed, written before the DROP's tombstone.  A new table or
index takes an id past the largest catalog rowid and the high-water
row, and a new table also skips the largest table id that still has
rows in the tree.  Version GC and the log compaction keep a tombstone
the high-water row does not cover (a DROP by an older release), in both
catalogs.  So 2.1.5 never hands out again an id it dropped itself.

A store an older release already damaged is covered for tables: a
table dropped there keeps its rows, so a new table skips its id even
when the tombstone is gone.  It is covered for an index whose tombstone
is still in the store.  It is not covered for an index whose tombstone
the older release already collected (2.1.4 did that at a clean close
of a store with no index entries): 2.1.5 can hand that index id out
again.  That is harmless, because DROP INDEX cleared the index's
entries.

2.1.5 does not reclaim a dropped table's rows: they stay in the store,
unreachable, as in every earlier release.  (2.3.0 reclaims them.)

2.1.4 opens a 2.1.5 store (the high-water row has an empty name, so no
lookup matches it), but it ignores the row, so it reuses ids again,
including those of tables and indexes dropped under 2.1.5.  Since 2.1.5
leaves a dropped table's rows in place, a table 2.1.4 then creates on
a reused id can show the dropped table's rows, as on 2.1.4 itself.

`examples/06_sqlxtc/test_drop_id.c` drops a table and an index, then
reopens after a clean close, after a crash past a log compaction, and
after a crash with the whole log; the new table and index must take
fresh ids, the new table must be empty, and once the store has closed
cleanly both tombstones must be gone.  It also writes tombstones with
no high-water row, as an older release would, with and without index
entries in the store, and both ids must stay handed out.  On 2.1.4 it
fails in every case but the crash with the whole log (which replays
the tombstone).  `test_sim_sqlxtc_reopen` drops a table with a row and an index
on every open (its IDREUSE check), and crashes a DROP between the
high-water row and the tombstone (its DROPGAP check, buggify sites
`xstore.drop.table_gap` and `xstore.drop.index_gap`).  Planted bug 79
ignores the high-water row and is caught on seed 1;
`test_sim_sqlxtc_reopen 1 1` is pinned in the seed corpus.

## FIXED (2.1.5): xtc_recv lost its tail call in 2.1.4

2.1.4's check that a DOWN came from the library gave the receive core
a seventh argument, which x86-64 passes on the stack, so `xtc_recv` and
`xtc_recv_match` stopped being a single jump into it, and the save-queue
walk tested per message which predicate the receive used.  2.1.5 passes
the receive's options by pointer and walks the queue with a loop that
only calls the predicate, so `xtc_recv` is one jump again.  The forged
DOWN check is unchanged.  No API, symbol or layout change.

## FIXED (2.1.4): a user message shaped like a DOWN was taken for a death

**What it was.**  A DOWN and a link EXIT are mailbox messages with a
public byte layout (`{'D', ref, pid, reason, exit_kind}`, packed).  The
library's own receivers of those messages recognized them by their
bytes alone, so any proc that could send to them could fake one with an
ordinary `xtc_send`:

* **A supervisor restarted a live child.**  One 30-byte message naming
  a running child, sent to its supervisor, made the supervisor record
  the child as dead and start a second copy while the first kept
  running.  Two copies of one supervised child then ran, each holding
  whatever that child owns (a listening socket, a registered name, a
  lock).
* **The registry reaper dropped a live name.**  The same message naming
  a running proc, sent to the reaper (`xtc_reg_reaper`, the app's
  registry), dropped every name that proc held with `XTC_REG_MONITOR`,
  so lookups of a live service failed.
* **A launch ended early.**  `xtc_launch` monitors its child and waits
  for its DOWN in the caller's mailbox, matched by the monitor
  reference; a message there with the right reference in bytes 1 to 8
  ended the wait as if the child had died.

No message from outside the process could do this; it took a send from
code in the same process.  A program whose procs send only their own
message formats, none starting with `'D'`, was not affected by
accident, but a protocol whose messages start with `'D'` (a "data" tag,
a "delete" verb) and that sends them to a supervisor or the reaper was.

**Fix.**  The library's receivers act only on messages the library sent:
the mailbox marks each DOWN and link EXIT when it is queued, and the
supervisor's main loop, the registry reaper and `xtc_launch` check that
mark.  An ordinary message with the same bytes is handled as an
ordinary message (a supervisor and the reaper drop it).  No API, symbol
or layout changes.  `test/m10/test_sup.c` `/forged_down_ignored` sends
one forged DOWN to a supervisor and one to the reaper; on 2.1.3 the
child starts twice and the name is gone.  `test_sim_forged_down` sends
seeded bursts of them across three loops while one child crashes for
real; planted bugs 77 and 78 take the forged ones again and are caught.
In 2.1.4 the check cost a request-reply round trip about 50 ns
(perf-gate `micro_proc_send_recv` against 2.1.3, bare metal: 712 to 762
ns, -6.5% to -7.1%, under the cell's 10% threshold); no other cell moved
outside its noise.  2.1.5 gives back about 21 ns of it (see "xtc_recv
lost its tail call" above): on a bare-metal x86-64 host,
`proc_send_recv` measured 713 ns on 2.1.3, 760 on 2.1.4 and 739 on
2.1.5, so 2.1.5 is about 26 ns (3.7%) above 2.1.3.

## FIXED (2.1.4): a receive that ran out of memory reordered the mailbox

When a receive cannot allocate the caller's copy of an inline payload
(256 bytes or less) it returns `XTC_E_NOMEM` and puts the message back.
It put it back at the head of the save queue, so the next plain
`xtc_recv` returned it ahead of messages that arrived before it: queue
a, b, c, fail the copy of c, and the receives then returned c, a, b.
2.1.4 puts it back where it was in arrival order; the caller still sees
`XTC_E_NOMEM` and can retry.  `test/m8/test_proc.c`
`/recv_nomem_keeps_order` fails on 2.1.3.

## FIXED (2.1.4): a NOCONNECTION DOWN decoded as signal 4

An `xtc_xproc` shadow proc whose child's wait status is neither an exit
nor a signal ends with kind `XTC_DOWN_KIND_NOCONNECTION`.
`xtc_down_decode_ex` had no case for that kind's byte and read the DOWN
as `XTC_DOWN_KIND_SIGNAL` with signal 4, so a monitor saw "killed by
SIGILL".  It now decodes as NOCONNECTION, for a DOWN and a link EXIT;
the wire format does not change.  `xtc_down_decode` still returns only
the reason.  `test/m8/test_proc.c` `/down_decode_noconnection` fails on
2.1.3.

## FIXED (2.1.4): sqlxtc indexes missed long keys, and UNIQUE let them repeat

An index key longer than one B-tree key (497 bytes on 4 KiB pages; a
TEXT value of about 490 bytes) got no index entry, at INSERT, UPDATE,
CREATE INDEX or a rebuild.  A UNIQUE column then accepted two identical
long values (the probe for the duplicate failed and its error read as
"no duplicate"), CREATE UNIQUE INDEX over two such values succeeded,
and a query through a plain index did not return the row.  Base rows
were never lost.  2.1.4 stores a long key as its first 476 bytes plus a
keyed hash of the whole key and checks every match against the row, so
every row is indexed and UNIQUE holds at any length; a UNIQUE probe that
cannot finish (a page read error) now fails the statement with "index
error: cannot check UNIQUE t.c: ...".  The index format moves from 2 to
3: a store closed cleanly by 2.1.3 rebuilds its indexes once at the
first 2.1.4 open.  `examples/06_sqlxtc/test_uniq_long` and the DST tier
`test_sim_sqlxtc_uniq` (planted bugs 72 and 73) fail on 2.1.3.

## CHANGED (2.1.3): the `__os_*.3` man pages are no longer installed

`make install` and `meson install` installed the ten man pages of the
internal OS layer (`__os_alloc.3`, `__os_atomic.3`, `__os_cpu.3`,
`__os_crypto.3`, `__os_errno.3`, `__os_mutex.3`, `__os_thread.3`,
`__os_time.3`, `__os_tls.3`, `__os_tuning.3`), which document functions
a consumer may not call (API rule 3).  They stay in the source tree for
the library's own developers, and the three public pages that cited
them (`xtc_alloc_audit`, `xtc_io`, `xtc_loop`) now point at public
pages.  `test/dist/test_install_headers.sh` fails if any `__*`
page is installed: before, all ten were.

## FIXED (2.1.3): an installed consumer saw version 0.0.0 and no TLS

**What it was.**  `xtc.h` took `XTC_VERSION_MAJOR` and friends from the
build's `xtc_config.h`, and `xtc_tls.h` derived `XTC_TLS_ENABLED` from
its `XTC_TLS_BACKEND_*`; neither build system installed that header.  So
a program built against an installed libxtc read `XTC_VERSION_STRING`
as "0.0.0-unconfigured" and `XTC_VERSION_MAJOR` as 0, while
`xtc_version_string()` returned the real version, and
`XTC_TLS_ENABLED` was undefined even for a library with TLS.

**Fix.**  configure and meson generate `xtc_version.h` from
`dist/xtc_version.h.in` and install it next to `xtc.h`, which includes
it.  It defines the four version macros, the one `XTC_TLS_BACKEND_*`
and the one `XTC_IO_BACKEND_*` the build selected, and
`XTC_HAVE_UCONTEXT` when the platform has `swapcontext`; the private
`xtc_config.h` stays uninstalled.  The only macro values that change
are the sentinels becoming true values.  `test/dist/test_install_headers.sh`
builds a consumer against the installed headers: before it saw
"0.0.0-unconfigured tls=0 io=0 same=0", after "2.1.2 tls=1 io=1
same=1" (before the 2.1.3 version bump).  A `meson install` ships it
too.

**An exception to the 2.1.x rule, approved by the maintainer.**  This
is a new installed header in a patch release.  It adds no symbol and
no type; the only macro values a consumer sees change are the
sentinels above becoming the library's true values.

## FIXED (2.1.3): 81 installed declarations lacked `XTC_API`

**What it was.**  `XTC_API` marks a declaration for export from a
Windows DLL (xtc_export.h); 81 functions in the installed headers had
none: 24 in xtc.h (`xtc_strerror`, `xtc_malloc`, `xtc_free`,
`xtc_clock_mono`, ...), 22 in xtc_fs.h, 15 in xtc_proc.h (with the
recovery-frame hook `__xtc_proc_recovery_slot`), 14 in xtc_tnt.h, 2 in
xtc_net.h, and one each in xtc_exec.h, xtc_slab.h, xtc_dio_sched.h and
xtc_orc.h (`xtc_sup_join`).  The three Windows recovery hooks
(`__xtc_recovery_prep`, `_ctx`, `_result`) had none either.  A DLL
build would not have exported them, and a consumer would have failed
to link.  xtc.h, xtc_fs.h and xtc_tnt.h did not include xtc_export.h.

**Fix.**  Every declaration carries `XTC_API`, and the three headers
include xtc_export.h.  `test/dist/test_header_api.sh` (in `make check`)
prints every declaration the installed headers make, on the host's,
the `_WIN32`, the `__APPLE__` and the `__FreeBSD__` branches, and fails
on one without `XTC_API`: 81 names before (84 on `_WIN32`), none after
(719 declarations).  The Windows build is still a static `xtc.lib`; see
docs/M_WINDOWS_MATRIX.md.

**An exception to the 2.1.x rule, approved by the maintainer.**  On
ELF and Mach-O `XTC_API` expands to nothing, and every one of these
functions was already exported from 2.1.2's libxtc.so (version node
`XTC_2.0`, through the `xtc_*` glob of dist/libxtc.map), so the shared
library's symbol set does not change; abidiff against 2.1.2 reports no
change.  The exception matters only for a Windows DLL build.

## FIXED (2.1.3): `XTC_AIO_FORCE_OFFLOAD` could change a simulation run

**What it was.**  The `xtc_aio_*` calls read `XTC_AIO_FORCE_OFFLOAD`
with a raw `getenv` on first use, even inside a simulation run, which
bypassed the determinism guard (API rule 1).  With the variable set, a
sim run sent every operation down the offload path, which the simulator
runs inline, so no completion was deferred or faulted: the run depended
on how the process was launched, not on the seed.

**Fix.**  The variable is read through `__os_env_get`, and only off the
simulator; inside a run the offload is forced only when a test asks for
it explicitly.  A plain replacement of `getenv` would have been wrong:
`__os_env_get` trips the guard under the simulator, and strict mode
aborts.  The API-discipline gate now flags a raw `getenv` in library
code.  `test_sim_iofault` sets `XTC_AIO_FORCE_OFFLOAD=1` before its
runs: before, the seeded run saw 0 injected faults and failed; after,
it sees 5 and replays.

## FIXED (2.1.3): a fire-and-forget `xtc_async` coroutine was kept until `xtc_loop_fini`

**What it was.**  A coroutine spawned with `xtc_async(loop, fn, arg,
NULL)` has no handle, so nobody can await it, but its task and its
coroutine state stayed on the loop until `xtc_loop_fini`, as a handed-out
handle's must.  400,000 such coroutines on one loop held 129 MB of RSS
at the end of the run; 400,000 procs, which are reclaimed when they
finish, held 4.4 MB.

**Fix.**  A coroutine spawned without a handle is reclaimed when it
returns, by the same path a proc's fiber takes.  A handle that was
handed out keeps its lifetime, so `xtc_await` can still read its result
until `xtc_loop_fini`.  The 400,000-coroutine run now holds 4.2 MB (on a
48-core x86-64 host, io_uring build, three runs each: 129,220-129,228
KiB before, 4,248 KiB after).  `test/m4/test_async`
`/C12_async_detached_reclaimed` (20,000 fire-and-forget coroutines,
allocations counted through the allocator hook) left 40,001
allocations before and passes after.

## FIXED (2.1.3): out of memory, `xtc_lrlock_apply_op` lost the write

**What it was.**  When the operation log could not grow to hold a new
operation, `xtc_lrlock_apply_op` returned without applying it, so the
write was lost from both copies and the caller, which gets no return
code, could not know.

**Fix.**  The operation is applied to the writer's copy, the rest of
that write is not logged, and the next publish copies the whole data
block to the other copy (the lock's `sync_fn`, or `memcpy` without one).
Before the lock's first publish the writer's copy is first rebuilt
from the read copy and the log, as that publish would have done.
`test/m13/test_lrlock` `/lrlock_oplog_oom` (16 ops into a two-op log
with realloc failing, before and after the first publish, both copies
checked) failed before (`rd->n == 16 (2 == 16)`) and passes after.
`test_sim_lrlock`'s out-of-memory phase runs it under DST, and planted
bug 65 (drop the op) is caught on both built-in seeds.

## FIXED (2.1.3): out of memory, `xtc_rcu` freed objects under their readers

**What it was.**  `xtc_rcu_retire` records a retirement in a slab.  When
that slab could not be created, or had no free record and could not
grow, it called the free function at once, under any reader still
holding the object: a use-after-free under memory pressure.  A reader
whose first `xtc_rcu_read_lock` could not get a reader slot was ignored,
so `xtc_rcu_synchronize` did not wait for it and freed objects under it
too.

**Fix.**  A record the slab cannot give comes from the heap.  When the
heap fails as well, the retirement is leaked, counted, and reported as
an `XTC_TAIL_LIFECYCLE_DROP` tail event (detail `XTC_E_NOMEM`): the
object is never freed, rather than freed early.  Retire does not wait
for a grace period instead, because `xtc_chash` retires while holding
the stripe locks its readers take, so a wait there deadlocks.  A reader
that gets no slot is counted, and `xtc_rcu_synchronize` waits until
every such read-side has ended; that context stays slotless until its
outermost read-side ends.  `test/m13/test_rcu` `/retire_oom` (6,000
retirements under a reader with the slab and then the heap failing) and
`/reader_oom` (a slotless reader) failed before (6,000 and 1 objects
freed under the reader) and pass after.  `test_sim_rcu`'s out-of-memory
phase runs the same two cases under DST; planted bugs 63 (an uncounted
slotless reader) and 64 (an unrecorded retirement freed at once) are
both caught on every seed.

## FIXED (2.1.3): xtc_exec_run could fail to return after the last task finished

The executor's supervisor stops the run when every loop is idle, and
for a loop's timers it reads a count the loop publishes (it may not
read the owner-only heap).  The loop published that count only when a
step returned.  A step that dropped the heap's last timer -- here a
cancelled park timer popped by the next-deadline peek -- and then
blocked in its poll with no timeout, because one of its tasks was still
alive, left the old count published while it slept.  When that task
then finished on a peer loop without waking this one, every loop read
idle except for the stale count, and `xtc_exec_run` never returned.
The loop now publishes the count before it blocks.

Seen as `/m5/exec/Blk3_cross_loop_del_fd` hanging about 1 run in 1,000
under riscv64 qemu-user (the 2.1.2 CI riscv64-qemu job hung there for
four hours), where the last fiber of the spawning loop finishes on a
peer.  2.1.1 hangs at the same rate, so it predates 2.1.2.  An
instrumented copy of the test showed the state at the hang: all 32
fibers done, every loop `n_alive=0` with empty queues and inboxes, and
the spawning loop's published timer count 1-7 against an empty heap.
`/m5/exec/Ex5_quiesce_after_timer_drop` builds that state
deterministically and checks the published count while the loop is
blocked: 1 before the fix (3 of 3 runs), 0 after.  The riscv64 hammer:
81 hangs in 75,689 runs before, 0 in 76,359 after.  On real riscv64
hardware (an 8-core riscv64 board) the hang did not occur in 104,000
runs before the fix: the window is a few instructions wide.

## FIXED (2.1.3): a contained crash in a user recovery frame was reported as EXIT

`xtc_proc.h` documents `XTC_DOWN_KIND_SIGNAL` as the kind of a contained
fault.  A fault caught by the default frame got it, but a fault resumed
into the app's own frame (`xtc_proc_recovery_arm()` returned the signal,
the app cleaned up and called `xtc_exit_self(sig)` as the header says
to) reached the monitor as `XTC_DOWN_KIND_EXIT` with `exit_code` 11.  An
embedder that treats a SIGNAL DOWN as a crash could not see the crash.

A proc that leaves after a contained fault without re-arming its frame
now reports `XTC_DOWN_KIND_SIGNAL` with the fault's signal, however it
leaves (`xtc_exit_self` with any code, a return, a kill).  The DOWN
carries one int, so the signal replaces the code the app passed, and a
legacy `xtc_down_decode` reader gets the signal too.  Re-arming the frame
means the proc recovered and carries on; its later exit is classified as
usual.

Behaviour change: a TRANSIENT supervised child that recovers from a
contained fault and then calls `xtc_exit_self(0)` is now restarted (its
reason is 11, not 0).  An app that means to recover and stay up re-arms
its frame.  `/m8/proc/fault_user_frame_kind` and `/m8/proc/fault_contain`
fail on 2.1.2 (kind 1 for 2; reason 42 for 11) and pass on 2.1.3.

## FIXED (2.1.3): an exit or a kill with reason -1 was lost

Through 2.1.2 the kill flag, the latch for a kill that lands while the
target is masked, and the `xtc_exit_self` unwind all stored the reason
as reason + 1, so that 0 could mean "none".  Reason -1 (`XTC_E_INVAL`,
and what most error-code exits pass) then encoded as 0:
`xtc_exit_self(-1)` reached the monitor as `XTC_DOWN_KIND_CLEAN` reason
0, and `xtc_exit_pid(p, -1)` returned `XTC_OK` but recorded no kill, so
the target ran on.  Every int is now a deliverable reason: -1 reads as
`XTC_DOWN_KIND_EXIT` `exit_code` -1, and a -1 kill unwinds the target
whether or not it is masked.  `/m8/proc/exit_reason_negative` fails on
2.1.2 in each of its three cases and passes on 2.1.3.

## FIXED (2.1.3): a server whose init failed looked like a clean stop

`xtc_svr_start` returns before `init` runs.  When `init` failed, the
server proc returned normally, so its DOWN was `XTC_DOWN_KIND_CLEAN`
reason 0, the same as a server stopped on request.  An `xtc_fsm` whose
first `enter()` failed did the same.  The server now ends with
`xtc_exit_self` of init's code after `terminate` runs, so a monitor sees
`XTC_DOWN_KIND_EXIT` with that code in `exit_code` (for example -2,
`XTC_E_NOMEM`); the fsm does the same with the code of its first
`enter()`.  `xtc_svr_join` and `xtc_fsm_join` are unchanged.

Behaviour change: a TRANSIENT supervised server whose init fails is now
restarted, bounded by the supervisor's restart intensity; before, its
CLEAN DOWN meant no restart.  `/m10.5/svr/init_fail_exits` and
`/m10.5/fsm/fsm_enter_fail_exits` fail on 2.1.2 (kind 0 for 1) and pass
on 2.1.3.

All three change behaviour in a patch release.  `docs/abi-stability.md`
allows that for behaviour that contradicts the documentation, and each
did: the header names SIGNAL as a contained fault's kind, a kill and an
exit code are documented as delivered, and a DOWN reason of 0 means a
clean end.  No symbol, enum value, error code or struct layout changed;
2.1 has no `XTC_DOWN_KIND_KILLED`, so a kill still reads as EXIT with
the kill's reason (CLEAN for 0).  `test/sim/test_sim_down_kind` checks
every ending under the simulator, and planted bugs 30 to 32 put each
fault back and are caught on seed 1.

## FIXED (2.1.3): a recovery-tracked socket kept its XTC_RES_FDS unit

A proc that tracks an fd with `xtc_proc_recovery_track_fd` has the
recovery registry close it at exit or on a contained fault.  The registry
closed every fd with a raw close, so a socket `xtc_net` had charged to an
accountant (`xtc_res_attach_net`) kept its `XTC_RES_FDS` unit until the
kernel handed the same fd number to another `xtc_net` socket.  A server
that sets `caps.fds` to its connection cap lost one connection slot per
faulted request until then.  The registry now closes a socket `xtc_net`
charged with `xtc_net_close`, which refunds the unit; any other fd is
closed as before.  `/m7/res_meter/net_recovery_close` fails on 2.1.2
(1 unit still charged) and passes on 2.1.3.

## FIXED (2.1.3): finalizing a loop freed fibers parked in xtc_blocking_run

`xtc_blocking_run` keeps its work item on the parked fiber's stack; the
pool worker writes the result there and wakes the fiber's task when `fn`
returns.  `xtc_loop_fini` (and so `xtc_exec_fini` and `xtc_app_destroy`)
freed the tasks and stacks of every fiber still on the loop without
looking at the pool, so a fiber parked in `xtc_blocking_run` was freed
under the worker: the result store and the wake landed in freed memory
(AddressSanitizer: heap-use-after-free in `xtc_waker_wake`).  The
finalize now waits until no fiber of the loop is parked on the pool, so
it can take as long as the loop's longest offload; nothing is cancelled.
`/m9/blocking/loop_fini_waits` fails on 2.1.2 (`xtc_loop_fini` returned
with `fn` still running) and passes on 2.1.3.

## FIXED (2.1.3): stack reclaim never fired under AddressSanitizer

A parking fiber returned the unused tail of its stack using the address
of a local as its stack pointer.  AddressSanitizer's use-after-return
detection (on by default in current gcc and clang runtimes) moves locals
to a heap fake stack, so the reclaim declined every time and
`xtc_stack_reclaim_count` stayed 0 in sanitizer builds.  The reclaim now
takes the address of its own frame, which is always on the fiber's
stack, and refuses an address outside it.
`/m14/stack_reclaim/reclaim_correct` under ASan with
`detect_stack_use_after_return=1` fails on 2.1.2 (count 0) and passes on
2.1.3.

## FIXED (2.1.3): the PSI pressure listener failed unprivileged, and every failure read as NOSYS

`xtc_slab_pressure_listen` registered the trigger "some 150000 1000000"
(a 1 s window), which the kernel refuses to a process without
`CAP_SYS_RESOURCE`: it accepts only windows that are a multiple of 2 s.
Every failure, that one included, returned `XTC_E_NOSYS`, so an
unprivileged process on a kernel with PSI was told it had none.  The
trigger is now "some 150000 2000000" (150 ms of stall in 2 s).  With
`psi_path` NULL the listener tries the calling process's cgroup v2
`memory.pressure` first (the pressure a `memory.max` limit produces),
then `/proc/pressure/memory`; an explicit path is used alone.
`XTC_E_NOSYS` now means no PSI (no such file, or not Linux);
`XTC_E_INVAL` means the kernel refused the trigger and `XTC_E_IO` that
the file cannot be opened for writing.  These are existing codes.
`/m11/slab/pressure_listen_ex_stop` fails on 2.1.2 on a host with PSI
(NOSYS although `/proc/pressure/memory` exists) and passes on 2.1.3.

## FIXED (2.1.3): the fault guard and the crash handler overwrote each other

`xtc_fault_guard_install` and `xtc_crash_handler_install` each installed
their SIGSEGV, SIGBUS, SIGFPE and SIGILL handlers over whatever was
there, so the last one called won.  With the crash handler last, a
fault in a proc was not contained and the process died; with the guard
last, a fault it cannot contain (on a plain thread, in a critical
section, a stack overflow) died with no dump.  The guard also replaced
any alternate signal stack the thread already had, which made
AddressSanitizer abort at thread exit.  Now the guard keeps those four
signals, hands a fault it cannot contain to the action it displaced (an
application's handler, a sanitizer's, or the crash handler, installed
before or after it), then dies with the default action so a core is
still written.  A thread's own alternate stack of at least 16 KiB is
kept.  `/dump/guard_and_crash_handler` and
`/m8/proc/fault_guard_altstack` fail on 2.1.2 and pass on 2.1.3.

## FIXED (2.1.3): xtc_log printed records a writer had not finished

A writer claimed a slot with a fetch-add of the ring's tail and then
filled it; `xtc_log_drain` printed every slot below the tail.  A slot
claimed but not yet filled went to the sink as whatever it held before
(an empty body, level TRACE, timestamp 0, or an older record's text),
and the drain then moved past it, so the real record was never printed.
On overflow the writer moved the head with a CAS it did not retry, so
the drain could re-read overwritten slots.  Now each slot carries a
sequence word (D. Vyukov's bounded queue): a writer claims a position
only when its slot is free for that lap and publishes it when filled,
and the drain stops at the first slot not yet published.  A full ring
still drops the oldest record; if that record is mid-write or mid-read,
the writer drops its own instead of waiting.  Both are counted, so
printed plus `xtc_log_drop_count` equals written.  Records are formatted
before a slot is claimed, so no caller code runs while one is held.
`/log/mpsc` in `test/m12/test_observability` (4 writers, 1 drain, rings
of 4, 64 and 65,536) fails on 2.1.2 and passes on 2.1.3, and
`test/cbmc/logring_harness.c` checks the ring over every interleaving of
two writers and the drain on a ring that overflows.

## FIXED (2.1.3): xtc_net_listen refused port 0

`xtc_net_listen` and `xtc_net_listen_backlog` returned `XTC_E_INVAL`
for port 0, while `xtc_net_udp_socket` accepts it as kernel-assigned
the way bind(2) does.  A program that runs several servers in parallel
had to bind a raw socket to port 0, read the port, close it and listen
on it again, which races with every other process on the host.  Port 0
now asks the kernel for a free port; read it back with getsockname(2).
Negative ports and ports above 65535 are still `XTC_E_INVAL`, and
`xtc_net_dial` still requires a real port.  `/m2/net/tcp_listen_dial`
fails on 2.1.2 (-1 for 0) and passes on 2.1.3.

## FIXED (2.1.3): a single-loop xtc_app_run did not return when the supervisor exited

`xtc_app.h` says `xtc_app_run` runs until the root supervisor exits.
On a multi-loop app the supervisor stops the executor as it exits, so
that held.  A single-loop app ran `xtc_loop_run`, which returns only
when no process is left on the loop, and nothing stopped the loop when
the supervisor gave up (restart intensity), was killed, or stopped after
`xtc_app_stop`.  Any other process parked on the loop, a registry reaper
spawned as `xtc_reg.h` says for one, kept `xtc_app_run` from returning,
forever.  The supervisor's exit now stops an app-owned loop while
`xtc_app_run` drives it; a loop the app borrowed (`opts.loop`) is left
to the embedder, and an `xtc_app_shutdown` in progress still stops the
loop itself.  `xtc_app_destroy` frees the registry after the loops,
since a process freed with them may hold it.
`/m10.5/app/giveup_returns` fails on 2.1.2 (`xtc_app_run` still running
after 3 s) and passes on 2.1.3.

## FIXED (2.1.3): a killed xtc_fsm leaked its run state and postponed events

A machine freed its run state and its queue of postponed events inline
after its event loop.  A kill (`xtc_exit_pid`), an `event()` that calls
`xtc_exit_self`, or a contained fault unwinds past that code, so each
such exit leaked the state and every postponed event.  The free is now
an `xtc_proc_at_exit` hook, which runs on every exit, as `xtc_svr` and
the supervisor already did.  `/m10.5/fsm/fsm_killed_frees` fails on
2.1.2 (a postponed event still allocated after the join) and passes on
2.1.3.

## FIXED (2.1.3): xtc_fsm_call waited out its timeout on a machine that had stopped

`xtc_fsm_call` waited for its reply with no check that the machine was
still alive, so a machine that stopped, was killed or faulted before it
replied left the caller waiting out its whole timeout, forever with -1.
The wait now checks the machine's liveness between 25 ms slices, as
`xtc_svr_call` does, and returns `XTC_E_NOTFOUND` (an existing code)
within about one slice of the machine's exit; a reply sent just before
the exit is still taken.  A machine whose `event()` exits while it
dispatches a message also frees that message now.
`/m10.5/fsm/fsm_call_machine_stops` fails on 2.1.2 (`XTC_E_AGAIN` after
the 2 s timeout) and passes on 2.1.3, and `test/sim/test_sim_fsm_call`
(a machine that exits, is killed or stops while calls wait on it, under
net latency) fails 22 of its 24 seeds on 2.1.2; planted bug 33 puts the
old wait back.  On main (2.2) the call monitors the machine instead,
with the new `xtc_demonitor`; 2.1 cannot add that symbol, so
`xtc_svr_call` keeps its 25 ms poll here too.

## FIXED (2.1.3): the simulator's net latency dropped sends it had accepted

Under `xtc_sim_net_latency` a cross-loop `xtc_send` returned `XTC_OK` at
once and the mailbox decided at delivery, when the seeded latency ran
out.  A capped mailbox that filled in the meantime dropped the message,
and so did the simulator's spurious-full buggify, whose coin was drawn at
delivery; either way the sender had been told `XTC_OK` for a message
that never arrived.  A DST run that combined net latency with mailbox
caps or buggify could report a lost message that no real build loses.
A message still in flight when a loop was finalized also leaked.  Only
simulator runs were affected: net latency does not exist outside them.
The mailbox now admits a deferred send when it is sent, under its lock,
as it admits an inline one: a full mailbox refuses it with
`XTC_E_AGAIN`, and an admitted one holds its room until it lands.  At
delivery only the receiver's death can drop it, and a message dropped in
flight is freed.  `test/sim/test_sim_net_inflight` (a cap-2 burst across
loops, a receiver gone in flight, a run cut short by its step budget,
sends under buggify) fails all 16 of its seeds on 2.1.2 and passes on
2.1.3; planted bug 34 restores the old admission and is caught at seed 1.

## FIXED (2.1.3): a timed wait off a fiber read the wall clock in a simulation run

A plain-thread wait with a timeout (`xtc_notify_wait`, `xtc_sem_acquire`,
`xtc_amutex_lock`, `xtc_arwlock_*lock`, `xtc_rwlock_*lock`,
`xtc_gate_drain`, `xtc_future_wait`, `xtc_lock_get`) took its deadline
from the wall clock.  Made on the simulator's own thread outside any
fiber while a run was active (a test's code between `xtc_sim_activate`
and `xtc_sim_deactivate`, or a plain task the run steps), that read
tripped the determinism guard, which aborts the run in strict mode, and
the wait slept its whole timeout in real time although nothing could
end it: no fiber runs and no virtual time passes while the only thread
is blocked.  Such a wait now expires at once with `XTC_E_AGAIN` and
reads no clock.  `test_sim_offloop_wait` makes one timed wait on each of
the eight primitives in both places: before the fix the guard counts 8
violations in each case and the run fails; fixed, it counts none.
Planted bug 68 (`SIM_OFFLOOP_WAIT`) restores the wall-clock deadline and
is caught.  Only simulator runs were affected.

## FIXED (2.1.3): DST runs that partitioned loops could lose DOWN and EXIT signals

The simulator's partition (`xtc_sim_partition_set`,
`xtc_sim_partition_isolate`) cut every message between the loops it
separated, system messages included.  A monitor's DOWN or a link's EXIT
from a proc on the far side of the cut was dropped, and nothing sends
one again, so the watcher never learned of the death, even after the
partition healed.  No real build can do this: inside a process a DOWN
or an EXIT is never dropped, and a real network that loses a link
reports it.  A DST run with a supervisor on another loop than its child
could then report a child that was never restarted, or `XTC_E_DEADLK`
from a watcher waiting for the DOWN, none of them a bug in the code
under test.  Only simulator runs were affected.  A system message now
crosses a partition; a user message is still dropped and its sender
still gets `XTC_E_AGAIN`.  `test_sim_partition` adds a monitor and a
trapped link across an isolated loop, inline and under net latency: on
2.1.3 before the fix the DOWN and the EXIT never arrive, fixed both do.
Planted bug 67 restores the old cut and is caught at the test's seed.
The partition does not report a lost link as
`XTC_DOWN_KIND_NOCONNECTION`; the simulator models one process.

## FIXED (2.1.3): pdict entries were never released at proc exit

`xtc_pdict.h` and xtc_pdict(3) say a proc's entries are freed when it
exits and that a destructor registered with `xtc_pdict_put_with_dtor`
runs then.  Nothing called into the dictionary on the exit path, so
every entry a proc did not clear itself stayed in the side table for the
life of the process and its destructor never ran.  The proc exit path
now releases the proc's entries after its `xtc_proc_at_exit` hooks (so a
hook can still read them), running each destructor once, however the
proc ends (return, `xtc_exit_self`, a kill, a contained fault).
`xtc_loop_fini` does the same for a proc it tears down while parked;
those destructors run on the finalizing thread.  An exit costs one
relaxed load when no proc holds entries.
`/m12/observability/pdict/exit_cleanup` fails on 2.1.2 (0 of 6
destructors) and passes on 2.1.3.  xtc_pdict(3) also gave the wrong
`xtc_pdict_get` signature and a 3-argument `xtc_pdict_put` in its
example; both are corrected, and it says a destructor must not call
`xtc_pdict_*` (it runs under the dictionary's lock).

## FIXED (2.1.3): a demand stream granted demand on every empty pull

`xtc_stream_from_demand` granted one unit of demand on every
`xtc_stream_next`, including a pull that found the channel empty.
`xtc_stream_for_each` retries an empty pull once per yield, so while the
producer was idle the outstanding demand grew by one per consumer
wakeup, and the producer was then held back only by the channel's
capacity, not by the consumer.  A pull now grants one unit only when the
channel has none outstanding, so the producer runs at most one item
ahead of the consumer however often an empty stream is pulled.  Demand
the application grants itself with `xtc_chan_demand_ask` still adds to
that unit.  `/m10.8/stream/from_demand` (10 empty pulls, then
`outstanding == 1`) fails on 2.1.2 (10) and passes on 2.1.3.

## FIXED (2.1.3): an RCU read-side on a fiber took a global lock

`xtc_rcu_read_lock` and `xtc_rcu_read_unlock` on a fiber (any fiber, in
every build) looked the fiber's reader slot up in a table under the RCU
subsystem's one mutex, twice per bracket.  So `xtc_cskip` and
`xtc_chash` readers on fibers serialized on that lock, contrary to
xtc_rcu.h ("no atomic compare-exchange on the fast path") and
xtc_cskip(3).  On a 48-core x86-64 host an empty bracket on 2.1.2 cost,
with one fiber per loop, 45 ns with one reader, 530-570 ns with four and
1,770-1,940 ns with eight.  A fiber now caches its reader slot in its
task the first time it enters a read-side, so later brackets take no
lock: 8.3-8.9 ns for one to eight readers.  The slot stays per fiber,
not per thread, because a fiber may yield, park or migrate to another
loop inside a read-side; the simulator takes the same path.
`xtc_rcu_fini` bumps a generation that retires every cached slot, so a
fiber that lives through a fini and an init registers again
(`test_sim_rcu`'s reinit phase; planted bug 35 makes the fiber keep the
freed slot, and DST catches it as a reader seeing a freed node).
`/m13/rcu/fiber_readers_migrate` runs eight migratable reader fibers
holding read-sides across yields on four loops against a synchronizing
writer.

The same generation now covers OS threads.  `xtc_rcu_fini` freed every
thread's reader slot but cleared only its caller's pointer to it, so
another thread that had read before the fini kept writing the freed slot
after an `xtc_rcu_init`, synchronize did not scan it, and an object that
thread held was freed under it.  `/m13/rcu/thread_reader_after_fini`
fails on 2.1.2 and passes on 2.1.3.

## FIXED (2.1.3): the library's own fd waits spun while the caller had mail

`xtc_proc_wait_fd` returns at once, without parking, while the caller's
mailbox holds a message, as documented.  The library's fd waits that are
not receives used it too, so a proc with an unread message spun in them:
`xtc_net_send_frame` (and the other frame and TLS transfers) to a peer
on the same loop retried without yielding, so the peer never ran and the
loop hung; `xtc_osproc_wait` on a 300 ms child burned 0.30 s of CPU; and
`xtc_accel_wait_fence` slept 50 us to 1 ms between `poll(2)` probes
while mail was queued.  These waits are now mail-blind: they park on the
fd whatever the mailbox holds, a message arriving during the park does
not wake them, and the messages are left for the caller.  A kill and
`xtc_proc_wake` still end them.  `xtc_proc_wait_fd` itself is unchanged;
2.2 adds `XTC_WAIT_FD_ONLY` for an application's own mail-blind wait,
which 2.1 does not have.  `/m2/net_frame/with_mail` hangs on 2.1.2 and
passes on 2.1.3, and `/m10/osproc/wait_with_mail` fails on 2.1.2 (0.30 s
of CPU for a 300 ms child) and passes on 2.1.3.

## FIXED (2.1.3): a C++ program could not link against most headers

libxtc is a C library; what a C++ program gets is coexistence: it may
include the installed headers and link the library.  Through 2.1.2, 53
of the 61 installed headers declared their functions without
`extern "C"`, so a C++ compiler mangled the names and `libxtc.a` had no
such symbols: a C++ unit that takes the address of every function the
installed headers declare failed to link with 620 of 718 names
unresolved.  Every installed header now opens `extern "C"` after its
includes and closes it before its include guard ends; three headers
(`xtc_net.h`, `xtc_proc.h`, `xtc_bdev.h`) move a system include up so
it stays outside the block.  The C view of every header is unchanged.

Not fixed on 2.1, by design: six headers do not compile as C++ with g++
because they declare `_Atomic` struct members, which is not C++:
`xtc_res.h`, `xtc_lwlock.h`, and `xtc_chan.h`, `xtc_slab.h`,
`xtc_svr.h` and `xtc_stream.h`, which include `xtc_res.h`.  clang++
accepts `_Atomic` as an extension and compiles all 61.  On 2.1 those six
are C only with g++; 2.2 removes the `_Atomic` members, which changes
the headers too much for a patch release.

## FIXED (2.1.2): a cross-shard xtc_tnt_send could lose messages

**What it was.**  Through 2.1.1 an `xtc_tnt_send` to an Isolate on
another shard appended to that Isolate's mailbox from the sender's
thread.  The mailbox is plain state owned by the target shard, so the
append raced the target's own dispatch.  With two shards each flooding a
sink on the other (`test/tnt/test_tnt_xshard`, 200,000 sends), 2.1.1
delivered 198,073 to 199,055 and reported none dropped, and the run
never reached its end; ThreadSanitizer reported 14 races, in
`xtc_tnt_deliver` against `shard_tick`.

**Fix.**  A cross-shard message goes into a single-producer,
single-consumer ring for its (source shard, destination shard) pair, and
the destination moves it into the mailbox at the top of its own tick.
Order is kept per (sender shard, receiver), a full ring is reported as
`XTC_TNT_SEND_MAILBOX_FULL` like a full mailbox, and a busy destination
costs its senders no system call (a sender writes the wake byte only to a
shard that announced it is parking).  Envelopes are reused from a
per-shard free list instead of allocated per send.  No public symbol,
type or error code changed.  `test_tnt_xshard` now accounts for every
message (delivered plus reported dropped equals sent, per-pair FIFO) in
20 of 20 runs, and passes clean under TSan.  `test/cbmc/tntring_harness.c`
proves the ring and its park handshake (no lost wake, FIFO, nothing lost
or doubled) and fails on each of three planted bugs.

**Not in 2.1.x.**  `xtc_tnt_send` is an ambient call: from a thread
that runs no shard it returns `XTC_TNT_SEND_STALE_HANDLE`, as before.
The thread-safe send for senders that are not Isolates,
`xtc_tnt_send_from`, is new API and ships in 2.2 (symbol version
`XTC_2.2`), not in a 2.1.x patch.

## FIXED (2.2): ThreadSanitizer aborted every proc exit on glibc 2.44

**What it was.**  glibc 2.44 changed how `setjmp` mangles the saved
stack pointer, and TSan's `longjmp` interceptor (clang 22 and 23) can
no longer match the buffer: any `longjmp` aborts with "can't find
longjmp buf" (llvm-project issue 228263, reproduced with a plain
`setjmp`/`longjmp` in `main`).  A proc's exit and kill unwind is a
`longjmp`, so under TSan every `xtc_exit_self`, kill or link exit
aborted the run: on Fedora 45, `test_proc` had 15 failing cases,
`test_sync` 22, `test_svr` 2.

**Fix.**  Under TSan on x86-64 the exit unwind uses
`__builtin_setjmp`/`__builtin_longjmp`, which TSan does not intercept;
other builds keep the libc pair.  `test_proc`, `test_svr`, `test_sync`
and the CI TSan set pass on Fedora 45 (clang 23.1.2, glibc 2.44) and on
Ubuntu 24.04 (clang 18.1.3, glibc 2.39).  Not covered: aarch64 clang
has no `__builtin_longjmp`, so aarch64 keeps the libc pair (TSan on
aarch64 with glibc 2.44 was not tested), and an application's own
`longjmp` under TSan on glibc 2.44 still hits the upstream bug.

## FIXED (2.1.9): `--with-tls=libressl` had not compiled since 1.30

The LibreSSL backend did not BUILD on this line either, and
docs/tls.md called it verified the whole time.  `configure` accepts
`--with-tls=libressl` by name and no CI job builds it, so nothing
caught it.  Two independent causes, both guards that asked "is this
BoringSSL?" where they meant "does this API exist?".  LibreSSL is
neither OpenSSL 3 nor BoringSSL, so each guard chose the arm it cannot
compile:

* `src/os/os_crypto.c`, from 1.30 (the release that added HKDF): the
  `EVP_KDF` / `OSSL_PARAM` provider arm, including
  `<openssl/core_names.h>`.  LibreSSL ships `<kdf.h>` with no `EVP_KDF`
  in it and no `core_names.h` at all.  HKDF now selects on
  `XTC_CRYPTO_HAVE_EVP_KDF`, and the other arm needed no change:
  LibreSSL provides the same one-shot `HKDF` / `HKDF_extract` /
  `HKDF_expand` from `<openssl/hkdf.h>` that BoringSSL does.
* `src/io/tls_openssl.c`, from 1.34.0: the ClientHello SNI selector
  (`SSL_CTX_set_client_hello_cb`, `SSL_client_hello_get0_ext`,
  `SSL_CLIENT_HELLO_SUCCESS`), none of which LibreSSL 4.2 has.
  `xtc_tls_ctx_set_sni_cb` now answers `XTC_E_NOSYS` there, as it does
  on BoringSSL.

Building it exposed a run-time defect of the same vintage:
`xtc_tls_set_hostname` returned `XTC_E_NOMEM` for every name, so a
client on this backend got no peer-name check at all.
`tls_set1_peername` clears both verify lists before setting one, and
LibreSSL's `X509_VERIFY_PARAM_set1_ip(vp, NULL, 0)` rejects a NULL
address where OpenSSL accepts it, then sets the parameters' `poisoned`
flag -- which `X509_verify_cert` tests first and fails with
`X509_V_ERR_INVALID_CALL`, so nothing could have verified afterwards
even had the caller ignored the error.  The IP list is now cleared only
when a previous call armed one, which is equivalent on every backend.

**What 2.1.9 ran**, against a from-source LibreSSL 4.2.1: the library
builds with no warnings, `test_tls_basic` 10/10, `test_tls_client` 4/4
(including the name check, which could not pass before), and
`test_tls_server` 12/12 with 3 skipped.  The skips are behaviours
LibreSSL does not implement, each measured against the plain library:
no ClientHello callback, no `X509_get_signature_info` for a PSS
certificate's digest, and no fatal alert written for a rejected
handshake (so the transport-yield case has no suspension to isolate and
detects that from its own control run).

No new symbol, no layout change and no new error code: these are guard
changes plus one field in an internal, library-allocated struct, so
2.1.9 stays ABI identical to 2.1.8.

## 2.1.x under ASan: a false stack-buffer-overflow after a recovered fault

Moved to the Upstream section above ("LLVM AddressSanitizer: stale
poison on a fiber stack after a recovered fault"), with the workaround.

## Linux/XFS: io_uring WAL writes go to io-wq once per timestamp tick

On XFS an in-place `O_DIRECT` write that must update the file's mtime
and ctime cannot do it without blocking, so io_uring's non-blocking
first attempt fails with `EAGAIN` and the write is redone on an io-wq
worker thread (a punt).  The update is needed once per timestamp tick
(the kernel's coarse clock: 4 ms at HZ=250, 1 ms at HZ=1000), so a file
written continuously punts its first write of every tick.  sqlxtc's log
writes in place into preallocated zeros with `O_DIRECT|O_DSYNC`, so it
does.  The writes are correct either way; a punt costs a thread
hand-off.

Measured with plain liburing (no libxtc) on Linux 6.12, HZ=250, XFS on a
block device with about 1.1 ms per synchronous write: 600
in-place 4 KiB `O_DIRECT|O_DSYNC` writes, one in flight, punt 493-503
times at a 2 ms cadence and 159-181 times back to back, with or without
`lazytime`; ext4 punts none (it updates the time inline instead).  A punt
added 115 us to the median write at the 2 ms cadence and 35 us back to
back, against the same file opened so that it takes no timestamp
update.  On a device with 20 us writes the same hand-off is a larger
share.

Whether `lazytime` helps depends on the kernel.  Before Linux 7.0 the
VFS returns `EAGAIN` for any non-blocking write whose timestamps need
updating, before the file system is asked (`file_modified_flags` in
fs/inode.c), so the mount option changes nothing.  Linux 7.0 passes the
non-blocking flag down to the file system ("fs: add support for
non-blocking timestamp updates", commit 85c871a02b03), and XFS then
records a `lazytime` update in memory without blocking: plain liburing
on Linux 7.2 punts 599 of 600 writes at a 2 ms cadence without
`lazytime` and 0 of 600 with it.  Without `lazytime` XFS still punts on
every kernel to date, because its timestamp update is a log transaction.
So on Linux 7.0 and later, mount the log's file system with `lazytime`;
before 7.0 there is no setting that avoids it.

There is no library-side fix.  The only ways to skip the update are
privileged (XFS's open-by-handle sets `FMODE_NOCMTIME` and needs
`CAP_SYS_ADMIN`) or would stop mtime from changing at all.  Touching
the timestamps with `futimens` on the loop thread at each tick removes
the punts but logs the whole inode, so the next `O_DSYNC` write must
force the log: its median doubled (1.27 to 2.43 ms).  Group commit
already bounds the cost to one punt per tick per log file.
`scripts/uring-gate.sh` allows PUNT for `wal_kill_mid` on this basis.

## CHANGED (2.1): an `xtc_amutex` release no longer hands the mutex to a parked fiber

**What changed.**  Through 2.0 `xtc_amutex_unlock` with a fiber parked on
the mutex handed it to the oldest waiter: the mutex stayed held until
that fiber ran.  Since 2.1 a release frees the mutex and wakes the
oldest waiter, which re-competes when it runs; a fiber or thread that
gets there first takes it (barging).  A waiter that loses 4 such races
in a row is handed the next release, so it is not starved.  Mutual
exclusion, timeouts, kill delivery and the plain-thread path are
unchanged.

**Why.**  With the waiters on another loop the hand-off left the mutex
held but idle for that loop's whole wake latency on every release:
`bench_amutex_fibers` on a 32-vCPU x86-64 host went from 157k to 2.12M
acquires/s with fibers on 4 loops (16 loops x 256 fibers: 167k ->
1.63M); on one loop the two are equal (2.31M vs 2.29M).

**What to check.**  Code that relied on strict FIFO order between
parked fibers of one amutex now gets at most a bounded (4) number of
overtakes per waiter.  `/m9/sync/amutex_no_starve` pins the bound.

## CHANGED (2.0): every caller-allocated public struct is size-first

**What changed.**  Source and binary incompatible with 1.x, by design
(libxtc 2.0 is the first LTS candidate; nothing consumes 1.x structs in
the wild).  Each struct below now starts with `size_t size`; initialize
it with the named macro (or a designated initializer that sets `.size =
sizeof(T)`).  A zeroed struct (`= { 0 }`, `memset`) is now REJECTED with
`XTC_E_INVAL` -- set the size.  Sizes are x86-64, v1.59.0 -> 2.0:

| struct | initializer | bytes | also |
|---|---|---|---|
| `xtc_proc_opts_t` | `XTC_PROC_OPTS_INIT` | 56 -> 56 | `link_to` removed (never read); regrouped |
| `xtc_proc_info_t` | `XTC_PROC_INFO_INIT` | 80 -> 96 | 16-byte pid (below) |
| `xtc_mailbox_stats_t` | `XTC_MAILBOX_STATS_INIT` | 48 -> 56 | |
| `xtc_down_info_t` | `XTC_DOWN_INFO_INIT` | 32 -> 48 | now has a struct tag; 16-byte pid (below) |
| `xtc_runtime_info_t` | `XTC_RUNTIME_INFO_INIT` | 40 -> 48 | |
| `xtc_loop_info_t` | (library-sized) | 32 -> 40 | read newer fields under `XTC_FIELD_OK` |
| `xtc_loop_stats_t` | `XTC_LOOP_STATS_INIT` | 16 -> 24 | |
| `xtc_sup_opts_t` | `XTC_SUP_OPTS_DEFAULT` | 32 -> 40 | |
| `xtc_child_spec_t` | `XTC_CHILD_SPEC_INIT` | 48 -> 56 | arrays stride by element 0's size; all elements equal |
| `xtc_app_opts_t` | `XTC_APP_OPTS_DEFAULT` | 64 -> 40 | `sup` is now `const xtc_sup_opts_t *` (NULL = defaults), not embedded |
| `xtc_svr_callbacks_t` | `XTC_SVR_CALLBACKS_INIT` | 48 -> 56 | `terminate` before `handle_continue` again |
| `xtc_svr_opts_t` | `XTC_SVR_OPTS_INIT` | 16 -> 24 | |
| `xtc_fsm_callbacks_t` | `XTC_FSM_CALLBACKS_INIT` | 24 -> 32 | copied at start (1.x borrowed the pointer) |
| `xtc_fsm_opts_t` | `XTC_FSM_OPTS_INIT` | 16 -> 24 | |
| `xtc_launch_opts_t` | `XTC_LAUNCH_OPTS_INIT` | 24 -> 24 | `loop` removed (never read) |
| `xtc_tls_opts_t` | `XTC_TLS_OPTS_INIT` | 120 -> 120 | regrouped |
| `xtc_tls_transport_t` | `XTC_TLS_TRANSPORT_INIT` | 24 -> 32 | |
| `xtc_tcp_opts_t` | `XTC_TCP_OPTS_DEFAULT` | 32 -> 40 | |
| `xtc_aio_t` | `XTC_AIO_INIT` | 64 -> 64 | size must cover the whole 2.0 layout; regrouped |
| `xtc_fs_stat_t` | `XTC_FS_STAT_INIT` | 24 -> 32 | file size renamed `size` -> `bytes` |
| `xtc_slab_opts_t` | `XTC_SLAB_OPTS_DEFAULT` | 104 -> 112 | size must cover `name`, `obj_size` |
| `xtc_slab_stats_t` | `XTC_SLAB_STATS_INIT` | 96 -> 104 | |
| `xtc_res_caps_t` | `XTC_RES_CAPS_DEFAULT` | 48 -> 56 | `xtc_res_t` embeds it: 280 -> 288 |
| `xtc_log_opts_t` | `XTC_LOG_OPTS_DEFAULT` | 32 -> 40 | |
| `xtc_cfg_spec_t` | `XTC_CFG_SPEC_INIT` | 104 -> 112 | size must cover `name`, `kind` |
| `xtc_osproc_opts_t` | `XTC_OSPROC_OPTS_INIT` | 40 -> 48 | |

Unchanged on purpose: the frozen lock-layer structs, array element types
the library strides at its own `sizeof` (`xtc_io_event_t`,
`xtc_accel_dev_t`, `xtc_msg_t`, batch items/results, scheduler lanes),
value types (`xtc_pid_t` -- widened to 16 bytes, see the next entry --
`xtc_pt_t`, `xtc_waker_t`, the trace/tail records), and the experimental
batch / scheduler-policy structs, which already carry `size, version`.

**Also new in 2.0** (`docs/abi-stability.md`): `XTC_FIELD_OK(p, field)`
in `xtc.h`; the `XTC_2.0` symbol version on every export
(`dist/libxtc.map`, gated by `test/m0/test_symbols.sh [C9]`); a
`@stability stable|experimental` tier on every installed header (gated
by `test/dist/test_stability_tiers.sh`; 9 headers are experimental); the
`XTC_DEPRECATED(msg)` macro (`xtc_export.h`); the struct-layout gate
`test/dist/test_abi_layout.sh` with its table `test/abi/layout.txt`; and
`scripts/abi-check.sh BASE_TAG` for release-time abidiff.

**Migrating.**  Replace `T v = { 0 };` / `memset(&v, 0, sizeof v)` by
`T v = T_INIT;` (or add `v.size = sizeof v;` after the memset); add
`.size = sizeof(T),` to designated initializers and to each element of a
child-spec array; rewrite positional callback initializers as designated
ones; `opts.sup.X = ...` becomes a separate `xtc_sup_opts_t` and
`opts.sup = &it;`; `st.size` of an `xtc_fs_stat_t` becomes `st.bytes`.

---

## CHANGED (2.0): involuntary preemption is EXPERIMENTAL, in its own header, and yields only at safe points

**What changed.**  `xtc_preempt_set_involuntary` moved from
`xtc_preempt.h` (stable) to `xtc_preempt_involuntary.h` (`@stability
experimental`), and now returns `int`.  New in that header:
`xtc_preempt_involuntary_supported()`, `xtc_preempt_region_add()` and the
`XTC_PREEMPTIBLE` function attribute.  See `xtc_preempt_involuntary(3)`.

**Safe points.**  A tick now yields a fiber only at a PC inside a
preemptible range: the main executable's code (when libc is a shared
object), `XTC_PREEMPTIBLE` functions, and added regions.  Never libc,
other shared libraries or libxtc.  Before, any instruction was fair game,
and code compiled for a thread broke when a loop-mate ran in the middle of
it: 4 fibers doing plain `malloc`/`free` under a 5 us forced tick aborted
("malloc(): unaligned tcache chunk detected") or crashed within a second,
every run, on both substrates; 4 fibers `fprintf`-ing to one `FILE` tore
936 of 600,000 lines.  Both are clean now (`test_preempt_safe
/libc_malloc`, `/libc_stdio`).  A runaway that spends most of its time in
`memset` is still sliced (`/fairness`).  The check costs about 3 ns per
tick (`/tick_cost`), against microseconds for the signal itself; compute
throughput with the timer at 20 us is unchanged (5 interleaved runs each,
before 980,535 [980,229-982,727] iterations, after 980,668
[980,361-981,071]; the CPU-time timer fired about 250 times a second, the
host's scheduler tick).

**Static builds must mark their preemptible code.**  When libxtc
(`libxtc.a`) or libc is linked statically, its code lies inside the main
executable's text and cannot be told apart from the program's by segment,
so the main executable is not preemptible by default; only
`XTC_PREEMPTIBLE` functions and `xtc_preempt_region_add` ranges are.  With
neither, enabling returns `XTC_E_NOSYS` and says why on stderr
(`test_preempt_static.sh`).  The main executable's own code is
preemptible by default only when libxtc and libc are both shared objects.
libxtc's own test programs link `libxtc.a`, so their spin loops carry
`XTC_PREEMPTIBLE`.

**What to do.**  Check the return of `xtc_preempt_set_involuntary(1)`.
Include `xtc_preempt_involuntary.h`.  A fiber whose hot loop lives in a
shared library is sliced only by the ticks that land in its own code; mark
its own compute functions `XTC_PREEMPTIBLE` or keep a yield point in the
loop.

## FIXED (2.0): an involuntary yield leaked machine state between fibers

The preemption trampoline restored the interrupted state exactly, but
the scheduler and every fiber it ran in the slice inherited whatever the
interrupted code had live in the state the ABI fixes at a call, and the
interrupted code lost per-thread state a loop-mate changed.  Each case is
forced by a tick at a chosen instruction (`test_preempt_p2 /tick_*`,
`/a64_tick_*`, 64 ticks each):

* **x86-64 DF.**  A tick inside a backward copy (`std; rep movsb`, glibc's
  `memmove`) left DF set for the scheduler and its fibers: their forward
  `memcpy`/`memset` ran backwards from the destination (64 of 64 ticks).
* **x86-64 AC.**  AC set at the tick made the scheduler's first misaligned
  access a SIGBUS.
* **x86-64 x87 stack (fcontext).**  `jump_fcontext` reloads only the x87
  control word, so the next fiber started with the interrupted code's
  loaded x87 slots and its x87 math overflowed to NaN (64 of 64).
* **errno (x86-64 and aarch64).**  A loop-mate's `errno` replaced the
  preempted code's own between its failed call and its errno test (64 of
  64).
* **x86-64 PKRU.**  The preempted code resumed with the protection-key
  rights (`xtc_pkey`) a loop-mate set (64 of 64): PKRU is now in the
  XSAVE mask.
* **aarch64 SME.**  A tick in streaming mode or with ZA live ran the
  scheduler and its fibers in streaming mode; their first Advanced SIMD
  instruction faults without FEAT_SME_FA64.  The trampoline now leaves
  streaming mode and turns ZA off before yielding (tested under qemu-user
  only: no SME hardware was available).
* Clean AVX upper halves (`vzeroupper`) are handed to the scheduler too:
  not an ABI rule, but dirty upper state taxes SSE code.

## CHANGED (2.0): late kills -- xtc_await at once, aio after the op in flight

**What changed.**  Where a killed proc dies (`xtc_proc(3)` KILL
DELIVERY):

* **`xtc_await`: at once.**  `xtc_exit_pid` used to skip a proc parked in
  `xtc_await`, and the await re-parked on any wake, so the kill landed
  only when the awaited task finished: a proc awaiting a task that ran
  2 s more got its DOWN 1,980 ms after the kill.  Now 0.1 ms.  The awaited
  task is not touched and can be awaited by another task; under
  `xtc_mask_enter` the kill is latched until the mask is left, as for
  every other park (`test_kill_late /await`, `/await_masked`, both
  substrates).
* **`xtc_aio_*`: when the operation in flight completes, then at once.**
  Before, a proc doing back-to-back operations was never killed: the
  woken park re-parked until its op was done, nothing delivered the kill
  after it, and the next op parked again (no DOWN in 10 s,
  `test_kill_late /aio`).  The frame cannot unwind earlier because the
  kernel owns the buffer and the request until the completion, and
  `IORING_OP_ASYNC_CANCEL` does not help for files: a plain-liburing
  control on the same host (Linux 6.12, XFS on NVMe) got `-EALREADY` for
  an fsync of 1 GiB of dirty data (365-540 ms) and for a 64 MiB O_DIRECT
  write (22-55 ms).  The delay is the operation's own latency: 0.1-0.2 ms
  for a 1 MiB write+fsync loop, 11 ms for 64 MiB.  The result of the
  interrupted operation is lost.
* **`xtc_blocking_run`: unchanged, when the function returns** (380 ms
  for a 400 ms offload killed 20 ms in).  The window is masked by design:
  the pool worker writes the caller's frame until then, and
  `xtc_exit_pid_deadline` reports the proc as `XTC_KILL_DEFERRED`.

## CHANGED (2.0): the pid is 16 bytes; trace and probe formats versioned

**What changed.**  `xtc_pid_t` is `{ uint32_t loop_id; uint32_t
local_id; uint64_t gen; }`, 16 bytes (1.x: `{ uint16_t, uint16_t,
uint32_t }`, 8 bytes).  Source compatible for code that treats a pid as
an opaque value and compares it with `xtc_pid_eq`; positional
initializers `{ loop, local, gen }` keep their order.  Binary
incompatible, and so is everything that embeds a pid: `xtc_proc_info_t`
88 -> 96 bytes, `xtc_down_info_t` 40 -> 48, `xtc_tail_rec_t` 32 -> 40,
`xtc_trace_rec_t`, `xtc_xpid_t` (sizes x86-64; `test/abi/layout.txt`).

- **A pid no longer fits one 64-bit word.**  Code that published a pid
  through an `_Atomic uint64_t` (packing `loop << 48 | local << 32 |
  gen`) or declared `_Atomic xtc_pid_t` must use the new
  `xtc_atomic_pid_t` with `xtc_atomic_pid_load` / `xtc_atomic_pid_store`
  (a seqlock; a load never sees a torn pid; sequentially consistent; see
  xtc_proc(3)).  `_Atomic xtc_pid_t` is a 16-byte C11 atomic: a call
  into libatomic, so it fails to link without `-latomic`, and MSVC C
  has none.  The library's own publication sites (`xtc_app` children,
  the supervisor, gen_server) and rexis's per-fd wake table use it.
- **USDT probes: every pid is two arguments,** `id = loop_id << 32 |
  local_id`, then the 64-bit `gen`.  `proc-spawn(pid, gen, parent,
  parent_gen)`, `proc-start(pid, gen, task)`, `proc-exit(pid, gen,
  reason)`, `proc-kill(target, gen, reason)`, `msg-send(from, from_gen,
  to, to_gen, bytes)`, `msg-recv(pid, gen, from, from_gen, bytes)`,
  `sup-restart(sup, child, child_gen, reason)`.  A D or bpftrace script
  that read `arg1` of `msg-send` as the destination now reads the
  sender's generation; see xtc_usdt(3).
- **xtc_tail binary dump: version 3** (`XTC_TAIL_VERSION`).  The stream
  layout is the same LEB128 sequence; the values are wider, and
  `XTC_TAIL_LOOP_NONE` is `0xFFFFFFFF` (was `0xFFFF`).
  `tools/xtc-tail.py` reads versions 2 and 3 and refuses others; the gdb
  `xtc-tail-dump` labels the dump by the inferior's pid width.  The
  dial9 export keeps dial9's container version 1 and adds
  `xtc_format = 3` to its `SegmentMetadataEvent`; its 64-bit `task_id`
  is a grouping key, `(gen & 0xFFFF) << 48 | (loop_id & 0xFFFF) << 32 |
  local_id`, not a pid (xtc_tail(3)).
- `xtc_dump` and the sqlxtc admin view print the generation with
  `%llu`.

**Why.**  The two limits below.  The cost was measured before deciding:
the same tree with the 8-byte and the 16-byte pid, 5 interleaved
repetitions on one 32-vCPU x86-64 host, changed bench_micro
`proc_send_recv` by +1.0% (843 -> 852 ns per round trip) and the
bench_hop cells by -1.9% to +5.2% with overlapping ranges, the same
size as `fiber_switch`, which carries no pid.

## FIXED (2.0): at most 65,536 live processes per loop

**Was.**  `xtc_pid_t` named a process by its loop and a 16-bit slot on
that loop (`local_id`), so one loop held at most 65,536 live processes
and `xtc_proc_spawn` on a full loop returned `XTC_E_RESOURCE`.  Every
process counted, supervisors included, so a server that ran one process
per connection stopped accepting at about 65,500 clients per loop.
rexis 1.59 stopped at exactly 65,532 clients (65,536 minus its
supervisor, listener, expiry and metrics procs) and closed each
connection after that without a reply, where Valkey held 70,002 with
the same client harness on the same host.  The 1.x workaround was to
spread the processes over the loops of an `xtc_exec` executor (rexis
`--loops=N`).

**Now.**  `local_id` is 32 bits.  A loop holds as many live processes as
memory and its `xtc_res` caps allow (`XTC_RES_TASKS`, 100,000 by
default); each costs a fiber stack.  `test_proc /pid_local_id_ceiling`
holds 100,000 parked processes on one loop and sends each its own index
(v1.59: `XTC_E_RESOURCE` at 65,536; 2.0: all 100,000 delivered; with
16 KiB stacks 0.95 s and 651 MB peak RSS on a 32-vCPU x86-64 host).
One million parked processes on one loop took 6.5 GB (6,651 bytes each,
16 KiB stacks) and every one received its own message.  rexis on ONE
loop held 100,000 idle connections (7.3 KB of RSS each, PING answered),
where the 1.x build refused every client past 65,520.  A fiber stack is
two memory mappings, so a process with more than about 32,000 live
fibers needs `vm.max_map_count` raised above the Linux default of
65,530.

## FIXED (2.0): a pid held across 2^32 reuses of its slot named the new occupant

**Was.**  A slot's generation was 32 bits.  The free list is LIFO, so
under churn one slot takes every spawn: at a million spawns a second it
wrapped in 72 minutes, and a pid kept that long (a cached worker pid, a
registry entry, a message's sender) then compared equal to the process
in that slot, so a send, link, monitor or kill reached the wrong process.

**Now.**  The generation is 64 bits per slot and does not wrap.
`test_proc /pid_gen_no_wrap` advances a free slot by 2^32 - 1
generations through a test seam and spawns into it: on 1.x the new pid
equals the stale one; on 2.0 they differ and a send to the stale pid
fails with `XTC_E_INVAL`.

## CHANGED (2.0): `xtc_pg_send_owned`, process-group fan-out with one copy fewer

`xtc_pg_send` copies a `const` buffer once per member, so rexis
PUBLISH, which built the frame in a heap buffer, copied it again even
for a channel with one subscriber.  `xtc_pg_send_owned(reg, group, buf,
size)` takes an `xtc_malloc`'d buffer and moves it to the last member
(`xtc_send_owned`): N - 1 copies for N members, none for one.  The
buffer is the library's on return (moved, or freed if nobody took it).
Measured on a 32-vCPU x86-64 host, one loop, 100,000 messages, 5 runs:
one subscriber at 64 KiB 338k -> 685k messages/s, at 4 KiB 1.74M ->
1.94M; four subscribers at 64 KiB 121k -> 147k (with glibc's trim
threshold pinned; with the defaults the copying publisher's
allocate-free cycle page-faults on every message and runs at 15k).
rexis PUBLISH uses it.

## CHANGED (2.0): a kernel-TLS `xtc_tls_write` is one system call, not one per record

**Before.**  With kernel TLS TX active, `xtc_tls_write` went through
OpenSSL, whose kernel-TLS record layer issues one `write(2)` per 16 KiB
record: 16 system calls for a 256 KiB write, and 0.71x the user-space
TLS rate for plain writes (1329 vs 1837 MiB/s, `bench_tls_sendfile`,
32-vCPU x86-64 host, Linux 6.12, OpenSSL 3.5.7).  The kernel's AES-GCM
was not the cost (it uses the same vector instructions OpenSSL does),
nor the SIGPIPE bracket (0.1% of the sender's samples).

**Now.**  When OpenSSL has nothing of its own to send (handshake done,
no close_notify sent, no KeyUpdate pending, no `SSL_write` waiting to
be retried), `xtc_tls_write` writes the plaintext to the socket itself
and the kernel frames the records: one `write(2)` for 256 KiB
(`test_tls_ktls` /roundtrip asserts at most 4; before: 16).  Measured,
5 runs interleaved: 1593 MiB/s (1523..1681), sender CPU 0.639 s/GiB
(0.769 before), 0.87x user-space TLS.  A `write(2)` of the same
plaintext to the kernel-TLS socket with neither libxtc nor OpenSSL in
the path measures the same (1525 MiB/s, 1503..1796), so the remaining
gap is the kernel's.  A dead peer is reported as before (`XTC_E_IO`).
`xtc_tls_sendfile` is unchanged (2106 MiB/s) and remains the reason to
enable kernel TLS.

## CHANGED (2.0): `xtc_rand_u64` replays under the simulator; sqlxtc `random()`, `randomblob()`

**Before.**  A thread that never called `xtc_rand_seed` seeded its
stream from the clock and the address of its state cell, which no seed
reproduces, so under the deterministic simulator the determinism guard
trapped every such draw and a sim-reachable path could not use the
RNG.  sqlxtc declined `randomblob()` and `random()` for that reason.

**Now.**  Under the simulator an un-seeded thread draws from the run's
own stream (`XTC_SIM_RNG_RAND`, reset by every `xtc_sim_activate`), so
its values are a function of the run's seed and replay, the way
`xtc_clock_mono` is virtualized.  A thread that called
`xtc_rand_seed` keeps the sequence it asked for.  Off the simulator
nothing changed.  The RNG is no longer a guarded class:
`test_sim_determinism_guard` now asserts that an un-seeded draw does
not trip the guard and replays, and `test_sim_rand` checks replay over
8 seeds x 4 fibers on 2 loops.

sqlxtc implements `random()` (a 64-bit value, never -2^63, as SQLite)
and `randomblob(N)` (N random bytes, at least 1; N must be a constant
of at most 1 MiB, as for `zeroblob`).  A `random()` in a WHERE clause is
evaluated per row, never used as an index seek bound.  Both replay
under the simulator (`test_sim_sql_now`).  They are not cryptographic.

## FIXED (2.0): one hot `xtc_amutex` shared by many plain threads

**The problem (1.59).**  With 16-128 OS threads (not fibers) contending
for one `xtc_amutex`, throughput was up to 52% below 1.58 (perf gate
cell `lock_amutex_w64`, accepted for 1.59).  1.59 woke a sleeper on
every release, so the lock never sat free while a woken thread left a
deep CPU idle state (that had cost the sqlxtc ledger 35-50%), but on a
hot mutex the woken thread lost it to a spinning thread and slept again:
3.2 context switches per acquire.

**The fix.**  A release that frees the mutex while another thread is
spinning on it no longer wakes a sleeper: the spinner takes the mutex
within its spin, so the mutex is not left free.  At most 8 releases in
a row skip the wake, so a sleeper still gets a turn on a mutex that
always has a spinner.  `xtc_arwlock` is unchanged.  Measured on a
64-vCPU x86-64 host, 3 reps x 3 s interleaved, median acquires/s
(`bench_sync_offloop amutex w N`, the perf gate's arguments):

| threads | 1.58 | 1.59 | 2.0 | 2.0, C1E+C6 on |
| --- | --- | --- | --- | --- |
| 4 | 794k | 947k | 989k | 1,018k |
| 16 | 484k | 252k | 519k | 512k |
| 64 | 486k | 247k | 523k | 411k |
| 128 | 485k | 243k | 538k | 427k |

The first three columns ran with the deep idle states C1E and C6
disabled, as the perf gate requires; the last with them enabled (1.58
there: 491k / 383k / 326k at 16 / 64 / 128, 1.59: 252k / 213k / 204k).
Context switches per 1,000 acquires at 64 threads: 1.58 1,814, 1.59
3,249, 2.0 678.  The arwlock cells did not move.

**What it costs.**  The sqlxtc ledger (transfer and blend, 8 and 64
clients) is unchanged with the deep idle states off (every cell within
1%, ranges overlapping).  With C1E and C6 on, transfer at 64 clients is
4.5% lower (45.0k vs 47.1k txn/s, median of 10 runs each, ranges
overlapping) and blend at 64 2% lower: a sleeper whose wake was skipped
later needs ~100 us to come out of C6.  Acquire p99 at 64 threads is
1.2 ms (1.59: 1.4 ms, 1.58: 0.75 ms).

**If many plain threads must share one mutex, fibers are still faster.**
Fibers never block an OS thread: a contended fiber parks on its loop
(1.59, same host: 2.45-2.49M acquires/s at 4-64 fibers on one loop,
`bench_amutex_fibers`).  Until 2.1 a release handed the mutex to the
parked head waiter, so with the fibers spread over several loops the
mutex sat held-but-idle for the head loop's whole wake latency on every
release.  Since 2.1 a release frees the mutex and wakes the head, which
re-competes; a head that loses 4 races in a row is handed the next
release, so it cannot be starved.  `bench_amutex_fibers L 64` on a
32-vCPU x86-64 host, 5 interleaved runs, median acquires/s: 4 loops
157k -> 2.12M, 8 loops (longer critical section) 185k -> 944k, 16 loops
x 256 fibers 167k -> 1.63M; one loop 2.31M -> 2.29M.

## FIXED (1.60): sqlxtc SELECT prepares serialized on one lock; write-tail stalls

**Prepares.**  Every SELECT prepare ran under one process-wide lock, because a prepare's
correlated-subquery state lived in four file-scope variables.  A plan that keeps a scalar
subquery's value (`WHERE seq > (SELECT max(seq) FROM t) - 5000`) is prepared at every execution
and runs the subquery inside the prepare, so one such query at a time could run.  The ledger
blend mix fell from 135k to 34k transactions/s at 64 connections and swung between 70k and 197k
at 32.  The state is now per prepare and the lock is gone (test_prepare_concurrent).

**Write tail.**  Two sources of sqlxtc's open-loop write tail are fixed.  The page provider
cooled and wrote pages while the free list held its target, so with a pool larger than the
store it rewrote the whole store through the page cache, and the kernel's 30 s dirty expiry
flushed about 550 MB in one burst that the log's synchronous writes queued behind
(test_pp_idle_writes).  The flush leader zero-filled the log 8 MiB at a time inside its flush, a
roughly 3 ms pause once per 8 MiB of log; it is now 1 MiB (test_wal_zero_step).  Open-loop transfer at
half load, 64-vCPU host: p99.9 13-18 ms -> 0.6-0.8 ms.

**Still open.**  A thread that naps inside the commit path (a row-intent or checkpoint-gate
wait, 20-200 us) and is woken late by the host (measured: about 27 ms timer wake-ups on 2 of 64
vCPUs of a virtualized host, reproduced by a plain clock_nanosleep loop with no engine) stalls
the commits queued behind it: a 25-35 ms spike in some 30 s runs.

## FIXED (1.60): sqlxtc served a damaged page as committed data; CHANGED: page format

**What was wrong.**  After a clean shutdown sqlxtc trusts its page file
and skips the log, and data pages carried no checksum.  One bad byte in
the page file -- a latent sector error, a torn or misdirected write --
was returned as committed data (`test_page_checksum`: `ROW00123-AAAAAAAB...`).
A damaged right link or fence could also send a read into a loop:
`test_page_cksum_more`'s misdirected-write case hung on 1.59 until it
was killed (40 minutes and 2 h 11 min, in `move_right` <- `cursor_descend`).

**The fix.**  Every page carries a CRC32C and its own page id, written
on every write-back and checked on every read from disk, before the
page is used.  A page that fails is refused: the statement gets
`page checksum mismatch at pid N`, never the data, and the log
fail-stops as for a failed log write (later writes are refused; reads of
other pages work), so the damaged page file is never trusted again.
Restart the server: it rebuilds the page file from the log, which after
a clean shutdown holds the whole live tree.  A write that got this error
may still have committed (its log record is written before it is
applied): after the restart, read it back before retrying it.  A damaged superblock is
rebuilt the same way at open.  See the
[sqlxtc durability notes]({{ '/examples/sqlxtc/' | relative_url }}).
Not caught: a lost write (a page that still holds an older, intact
image of itself).

**CHANGED: the page format.**  The B-tree node header grew from 40 to
48 bytes, and the superblock says `XBT2` (was `XBT1`).  The largest value
kept inline on a 4 KiB page is 2 bytes smaller (1008 bytes of key and
value).  **Upgrade:** the first start of 1.60 on a 1.59 store rebuilds
the page file from the log (as slow as crash recovery, once); the log
format is unchanged.  **Downgrade:** 1.59 on a 1.60 store does the same
in reverse.  Downgrades are not supported (see
[ABI stability]({{ '/reference/abi-stability/' | relative_url }}),
"Downgrades"), but nothing is misread either way.  `sx_size` refuses
a 1.59 page file.

## FIXED (1.60): a damaged sqlxtc B-tree made readers spin forever

A descent through the B-tree restarts from the root when it meets a node
that a concurrent merge changed, and follows right links while the key
is past a node's upper fence.  Neither loop had a bound.  Concurrent
splits and merges finish, so on a sound tree both loops end.  On a
damaged one (a right-link cycle, a leaf whose fences no longer match its
parent, a page with one corrupted byte) they never ended: every reader
and writer routed to that page spun at 100% CPU and reported nothing.
Both loops are now bounded.  Past the bound the statement fails with an
internal error, and the first failure in the process prints the key,
the root page, the reason for the last restart and the page it was on
(id, flags, fences) to stderr.  A scan that hits the damage also fails,
with an error rather than an early end, so the online checkpoint does not
write a log image that is missing the rest of the tree.  No measurable
cost.  Test: test_btree_bounded_descent.

Seen once in about 400 runs of a ledger benchmark in the 1.59 cycle
(lifecycle mix, 16 clients, on an experimental lock build that was never
released): 12 client threads spun inside the descent for 537 s.  It did
not reproduce in about 2,300 further runs of that build or in 249 runs of
1.59 (with the new bound) at 16, 32 and 64 clients, and the cause is NOT
known.  The stack
traces need a page that was damaged and stayed damaged.  A single
flipped byte in the page file produces the same livelock.  If you see
the stderr report ("sqlxtc btree: ... gave up"), keep the store and the
report and file an issue: the page id in the report is where to look.
New DST coverage of scans racing merges and page-id reuse:
test_sim_btree_scan.

## FIXED (2.0): sqlxtc ALTER TABLE RENAME could corrupt the table's schema

Since ALTER TABLE RENAME was added (1.x, 2026-06), the rename read the
old catalog value into a stack buffer that was not NUL-terminated and
took the column list with strlen, so stale stack bytes could be
appended to the renamed table's schema.  When that happened, every
INSERT into the renamed table failed with "unsupported SQL (native
engine)", and the damaged schema was persisted.  Whether it happened
depended on the stack's contents (`test_cat_reopen` failed about 1 run
in 200 under CPU contention).  Fixed; the test now poisons the stack
before the rename and fails deterministically without the fix.  The
fix does not repair a schema an affected build already persisted (the
row data itself was never touched); such a table must be recreated.

## CHANGED (2.0): the sqlxtc page format (XBT3) -- short separators, internal prefixes

**What changed.**  A B-tree split's separator is now the shortest key
between the two halves (suffix truncation) instead of the left half's
whole largest key, internal nodes carry real fences and store their
separators prefix-compressed as leaves do, and a child page id takes 4
bytes (the width the right-sibling link already had; a store holds at
most 2^32 - 1 pages, 16 TiB at 4 KiB, and an allocation past that fails
instead of wrapping).  An internal node of a 4 KiB page holds about
150 children (1.60: about 66), and a tree of 400k version keys is 3
levels (1.60: 4).  The superblock says `XBT3`.  The leaf slot (10
bytes) and the page size (4 KiB) are unchanged.

**Measured** on a 64-vCPU x86-64 host, in-process, three interleaved
runs, medians (ops/s; TPROC-C New-Order per minute), against 1.60's
format:

| cell | 1.60 | 2.0 | SQLite 3.53.4 |
| --- | ---: | ---: | ---: |
| ledger history, 1 / 2 / 4 conns | 24.0k / 47.5k / 92.4k | 26.4k / 51.7k / 100.9k | 29.1k / 50.6k / 92.8k |
| ledger statement, 1 / 2 / 4 | 48.7k / 94.7k / 184.8k | 53.3k / 104.3k / 201.6k | 53.5k / 95.0k / 173.1k |
| TPROC-C W=10, 1 / 8 | 90.5k / 374.8k | 96.9k / 393.4k | 100.5k / 91.2k |
| ledger transfer, 1 / 16 / 64 | 15.8k / 102.1k / 95.1k | 16.2k / 103.2k / 94.9k | 5.7k / 8.7k / 9.0k |
| ledger insert, 1 / 16 / 64 | 28.3k / 155.0k / 166.1k | 28.6k / 154.5k / 163.8k | 19.7k / 19.4k / 19.0k |

The range reads are 9-10% faster, TPROC-C 5-7%, the write shapes
within their run-to-run spread.  Store size: the ledger page file
459.6 -> 454.5 MB (allocated), TPROC-C W=10 1,221.7 -> 1,215.7 MB.

**Measured and not adopted:**
* **Redistribution before a split** (`-DBT_SHIFT_PCT=80`, off by
  default).  A full leaf moves entries into a sibling below 80% full
  instead of splitting: leaf fill on random inserts about 70% -> 81-83%,
  the ledger page file 9.6% smaller.  It holds the parent for two page
  rebuilds where a split holds it for one separator insert, and cost
  transfer 7.4% at 16 connections and 9.9% at 64, insert 6.7% at 16.
  The option, its test (`test_btree_shift`) and its DST coverage stay
  (the simulator builds turn it on; planted bug 22 removes the lower-
  fence check a parked cursor needs after a shift into the left
  sibling, and `test_sim_btree_scan` catches it).
* **8 KiB pages**: TPROC-C at 8 connections 3.3% faster, but ledger
  insert at 64 connections 3.5% slower, so the default stays 4 KiB.
* **An 8-byte slot** (a 2-byte key head): ledger page file 5% smaller
  (454.5 -> 431.9 MB), but the range reads 2.3-2.8% slower.

**Upgrade:** the first start of 2.0 on a 1.60 store (`XBT2`) rebuilds
the page file from the log, as 1.60 did with 1.59 stores; the log format
is unchanged.  `sx_size` refuses `XBT1` and `XBT2` page files.  The 2.0
format is described in the
[sqlxtc notes]({{ '/examples/sqlxtc/' | relative_url }}), "On-disk
format (2.0)".

## FIXED (2.0): sqlxtc wrote uninitialised memory into the page file and the log

Every B-tree node rebuild -- compaction, a split, a merge -- built the
new page in a stack buffer, and only its 48-byte header was zeroed.  The
gap between the page's slot array and its cell heap was therefore
whatever that stack held, and it was written to the page file and the
log with the page: bytes of other rows' keys and values, and pointers.
A deleted entry's bytes also stayed in its page until the page was
rebuilt.  Present since the slotted node format; on a 1.60 store,
37 of 37 node pages carried 28,292 such bytes after a 6,000-row
workload with an index, updates and deletes.  Nothing read them, so no
result was wrong, but a store file or log could leak data of rows other
than the ones it holds, and two builds of one page could differ.
Fixed: a node page is zeroed whole before it is built and a removed
cell is cleared.  `test_page_bytes` scans a closed store's every node
page (0 stray bytes now) and `test_btnode` builds the same pages from
two differently filled stacks and compares them; memcheck over the
B-tree and sqlxtc simulator tests is clean (it reported
"pwrite64(buf) points to uninitialised byte(s)" before).

## FIXED (2.0): sqlxtc commit stamps under the simulator carried real time

The commit clock's physical half (hlc_phys_ms) is the monotonic clock
plus a wall-clock offset sampled once.  Under the simulator the
monotonic clock is virtual, but the offset had been sampled from the
real clock before the run, so every stamp of a simulated run carried
real time, and two runs of one seed minted different stamps.  Nothing
in the guard could see it (the real clock was read outside the run).
It became visible with the 2.0 B-tree format, whose separators depend
on where two version keys first differ (the stamp is part of the key):
about 5% of `test_sim_sqlxtc_ckpt`'s replays failed, more when several
ran at once.  Under the virtual clock the physical half is now the
virtual milliseconds alone, for commit stamps and for SQL 'now'
(`xtc_sim_clock_active`, new), and the tests' commits all run under the
virtual clock.  The sqlxtc DST tiers now hash every commit stamp into
their replay check, and `test_sim_sqlxtc_ckpt 1 6 sleep` lets real time
pass between runs, which made every replay fail before the fix.
Production stamps are unchanged.

## FIXED (2.0): the clean-close version GC could bring back a deleted sqlxtc row

Never in a release: introduced by the 1.60 candidate's clean-close
version GC (31d1ef8) and fixed before 2.0.  The version GC (xs_gc)
collects dead version keys in batches of 512 and restarted its per-row
state at every batch, so a batch that ended right after a deleted row's
tombstone treated that row's older versions as a new row and kept one:
the deleted row came back, without its secondary-index entries.  The
GC had always had the flaw; a GC pass rarely held 512 dead keys until
the clean close ran it over a whole store.  `test_crash_oracle` caught
it under CPU contention ("rows missing from an index" after an open);
unloaded it passed.  Fixed by keeping the row state across batches;
`test_close_prune` and `test_sim_sqlxtc_gcidx` (now with small GC
batches) fail without the fix, planted bug 23 (GCBATCH) is caught by
DST, and `test_sim_sqlxtc_gcidx 2 1` is pinned in the seed corpus.

## FIXED (2.0): a fired park timer could release a newer timer of a migrated fiber

**What was wrong.**  When a park timer fired, the loop cleared the
waiting fiber's timer slot unconditionally and dropped the reference it
found there.  A migratable fiber woken and stolen by another loop in the
window between the fire and that clear had already cancelled the fired
timer and armed a new one on the thief loop, so the firing loop dropped
the NEW timer's reference: that timer lost its owner (it was never
cancelled and woke the fiber spuriously later), and the firing loop read
its reference count with nothing ordering the read after its allocation
on the other thread.  ThreadSanitizer reported it in
`/m5/exec/Blk4_cross_loop_state_timer` under load: 14 of 40 and 40 of
100 runs on a 32-vCPU host.

**The fix.**  The fire clears the slot only if it still holds the fired
timer (a compare-and-swap) and otherwise leaves it to the fiber, which
already released it.  0 of 100 TSan runs.  `/m3/timer/Tm16_fire_clears_own_slot`
reproduces the interleaving deterministically on one loop.  It is not
reachable under DST: the simulator runs no fiber inside a timer drain.

## CHANGED (1.60): involuntary preemption on musl/aarch64; platform checks

* **musl on aarch64 now has involuntary preemption.**  1.59 compiled
  the aarch64 signal-context redirect only for glibc, so on musl (where
  fcontext is the only substrate) `xtc_preempt_set_involuntary(1)`
  silently fell back to cooperative ticks: a fiber that never reached a
  yield point was not sliced.  Nothing in the redirect is glibc-specific
  (it rewrites the kernel's own signal frame, whose layout musl's
  `<ucontext.h>` matches, and the trampoline makes raw system calls), so
  the gate is gone.  On a 16-vCPU aarch64 host with SVE, Alpine (musl
  1.2.6, gcc 15.2), `test_preempt`, `_p1`, `_p2` and `_ring` ran 200
  times each with no failure, `/a64_sve_state` and `/a64_x16_preserved`
  included; they used to skip.  `test_preempt_p2` now fails, rather than
  skips, on an aarch64 Linux build without the redirect.  x86-64 musl
  still declines (not yet verified there).
* **DTrace, verified on FreeBSD 15.1.**  An `--enable-dtrace` build's
  `gmake check` passes, and `test_probes` there checks the real thing
  (as root, or through passwordless `sudo`): `dtrace -l` lists all 30
  probes in a statically linked program, a D script counts the
  workload's events exactly, and every `tools/dtrace/*.d` script runs.
  Also checked by hand: the probes in `libxtc.so` (`--enable-shared`),
  `dtrace -p` on a program already running, and the numbers in the
  tracing guide's two worked examples.
* **Apple Silicon runs fcontext in CI.**  The `macos` job's runner is
  arm64, so `fctx_aarch64_aapcs_macho.S` is assembled and linked and
  the full test suite runs on it on every push.  The job now fails if
  the build selects anything else.

## CHANGED (1.60): io_uring submission is deferred to the loop's poll

**Status:** behavior change, io_uring backend only; measured on a 32-vCPU
x86-64 host, local NVMe, XFS, Debian 13 (Linux 6.12, liburing 2.9).

* `xtc_io_reg_fd`, `_mod_fd`, `_del_fd` and `xtc_io_aio_submit` used to
  enter the kernel once per submission queue entry.  They now leave the
  entry queued, and the next `xtc_io_poll` submits everything in the
  same `io_uring_enter` that waits (liburing 2.4 or later; with older
  liburing the poll submits, then waits).  A file AIO submit with none
  of its ring's AIO in flight still goes in at once, and a loop submits
  what is queued after a fiber yields and every 8 runs.  A zero-timeout
  poll with nothing queued and no file AIO in flight no longer enters
  the kernel.  See `xtc_io(3)` SUBMISSION.
* Who must change: only a caller that drives an `xtc_io_t` itself and
  waits for `xtc_aio_t.done` without calling `xtc_io_poll`.  That never
  worked portably (only a poll delivers the completion), and it can
  now hang on io_uring when other AIO of the same ring is in flight,
  because the operation is not submitted until the poll.
  `xtc_aio_*` and every library path poll; nothing in the tree did
  this.
* Measured against 1.59.0 (5 interleaved runs each, medians): the
  fiber switch (`bench_micro fiber_switch`) 156 -> 83 ns, because the
  loop's every-64-runs poll no longer enters the kernel when nothing is
  pending; spawn throughput (`bench_exec_scale 8`) +8%; 64 fibers of
  page-cache reads on 16 loops +12% IOPS at 10% less CPU per op;
  64 O_DIRECT readers on one loop with 5 us of work per read +11% IOPS,
  p99 -7%; 16 loops each doing an fdatasync, p99 79 -> 57 us.  SQEs
  per `io_uring_enter` (`scripts/uring-gate.sh`): aio_read 1.00 -> 1.75,
  rexis 0.50 -> 0.97, kaka 0.97 -> 2.42.
* Unchanged: WAL group commit (`bench_wal`), the sqlxtc I/O soak, the
  kaka soak and single-loop rexis throughput are within run-to-run
  spread: they are bound by the device and fsync, not by system calls.
* Cost: a fiber whose AIO is queued behind other AIO in flight waits up
  to 8 runs of other fibers to be submitted.  One loop with 32-64
  readers that compute 10-20 us between reads: p99 +2.5% to +4%.

## CHANGED (1.59): fcontext is the default on Linux aarch64 (glibc) too; aarch64 fixes

**What changed.**  Linux aarch64 with glibc now defaults to the fcontext
substrate, as Linux x86-64 does from 1.59 (`--with-coro=ucontext` keeps
ucontext).  glibc's aarch64 `swapcontext` costs more than on x86-64 (the
`rt_sigprocmask` call plus the FP/SIMD file): on a 16-vCPU aarch64 host
(Neoverse-V1) one fiber switch is 1091 ns on ucontext and 136 ns on fcontext,
and 16 loops of cross-loop request/reply run 2.08M round trips/s on ucontext
(down from 2.45M at 8 loops: the same process-wide signal-lock wall) against
8.91M on fcontext.

This is the first release qualified on aarch64.  Fixed on the way, each with a
test that fails before the fix:

* *FPCR / FPSR per fiber* (fcontext): `jump_fcontext` did not save them, so a
  fiber's `fesetround` or flush-to-zero leaked to the next fiber on the thread,
  as MXCSR did on x86-64 (`test_async /C10_fp_env_per_fiber`).
  Also on musl/aarch64 and Apple Silicon, where fcontext was already the
  default.
* *Migrating fibers* (fcontext): a migratable fiber that finished on another
  OS thread jumped to the first thread's scheduler, because the compiler kept
  the thread pointer in a register across the fiber body (`test_exec /Blk*`,
  `test_steal /M9` crashed).  Also live on musl/aarch64.
* *Involuntary preemption* (both substrates): the preemption trampoline lost
  x16 and the upper SVE register state (z, p, FFR) of a preempted fiber; glibc
  runs SVE `memcpy` / `memset` on SVE cores.  A preempted fiber now resumes
  through the kernel's own signal frame (`test_preempt_p2 /a64_x16_preserved`,
  `/a64_sve_state`).  aarch64 fcontext gained the preemption redirect too.
* *Off-loop spin* (`xtc_amutex`, `xtc_arwlock`, `xtc_notify`): the spin budget
  counted hint instructions, and the aarch64 `yield` hint is about 0.4 ns
  against x86 `pause` at 11-20 ns, so a waiter spun for a fraction of a
  microsecond and parked.  The budget is now time-calibrated.
* *Backtraces in a fiber* (fcontext): a fiber's outermost frame claimed its
  own entry as the return address, and the DWARF unwinder walked off the stack
  (`xtc_dump` crashed on clang builds).  A CFI-terminated start trampoline
  ends the unwind (`test_fctx /fctx_unwind_ends`).

Not verified: big-endian or 32-bit Arm.  (Apple Silicon: see 1.60 above.)

## CHANGED (1.59): io_uring ring modes and one-shot polls

**Status:** behavior change, measured on a 64-vCPU x86-64 host, Linux 6.12.

* A loop's ring is created with `IORING_SETUP_COOP_TASKRUN` (Linux 5.19+;
  a plain ring on older kernels), and when a thread starts RUNNING the loop
  it is rebuilt on that thread with `DEFER_TASKRUN` + `SINGLE_ISSUER`
  (6.1+).  A later run on a different thread (a second `xtc_exec_run`, a
  loop created on one thread and run on another) rebuilds it again; file
  AIO still in flight when a run ends is reaped by the leaving thread and
  delivered to the next run.  Single-loop rexis, requests/s: COOP +10.4%
  (pipeline 1) / +7.0% (pipeline 16) over a plain ring, DEFER a further
  +4.3% / +2.5%.
* Cost to know about: the kernel frees a `DEFER_TASKRUN` ring only after
  an RCU grace period.  Creating and destroying RUNNING loops at more than
  ~1,000 rings/s grows unreclaimable kernel memory (4,000/s: +152 MB;
  unpaced: +3 GB in 8 s, still +2.4 GB a minute later).  A loop that is
  created and destroyed without running stays on `COOP_TASKRUN` and does
  not pay this.  Keep executors alive across operations rather than
  creating one per request.
* Readiness polls are one-shot, and a timed-out socket's poll is kept
  armed for the waiter's next park.  The idle-connection collapse is gone
  (each re-park used to cancel a poll, and a cancel walks a 16-bucket
  kernel hash: at 30k idle connections rexis served 199 requests/s, now
  173k).  A registration that is not deleted is now re-reported while the
  fd stays ready (level-triggered, as on epoll); before, a multishot poll
  reported it once.

## CHANGED (1.59): fcontext is the default coroutine substrate on Linux x86-64 (glibc)

**What changed.**  The hand-written fcontext substrate (`src/evt/coro_fctx.c`,
already the default on musl and Apple Silicon) is now the default on Linux
x86-64 with glibc; `--with-coro=ucontext` (or `-DXTC_CORO_FORCE_UCONTEXT`)
keeps ucontext, and CI tests both.  ucontext's `swapcontext` makes a
`rt_sigprocmask` system call on every switch, and on Linux that call takes the
process-wide signal-handler lock, so with many loops every fiber switch in the
process serializes on one kernel spinlock.  Measured on a 64-vCPU x86-64 host:
16 loops of cross-loop request/reply 2.2M round trips/s on ucontext (56% of
cycles spinning on that lock) against 12.1M on fcontext; one fiber switch 550
-> 145 ns.

**Behaviour differences, and what was done about them:**

* *Signal mask.*  ucontext restored each fiber's saved mask on every switch;
  fcontext does not touch it, so a fiber runs with its thread's mask.  An
  `xtc_exec` worker blocks everything except the synchronous faults, SIGABRT
  and the preemption signal -- the same set a ucontext fiber unblocked.  A fiber
  on a loop the application runs on its own thread runs with that thread's
  mask.  See `xtc_preempt(3)`.
* *Fault containment on executor workers* (a latent fcontext bug, also on musl
  and Apple Silicon before this release): workers start with every signal
  blocked, and a SIGSEGV raised while blocked is delivered with the default
  action, so a contained fault (`xtc_fault_guard_install`) in a proc on an
  `xtc_exec` worker killed the process.  The fcontext substrate now unblocks
  the synchronous fault signals on each scheduler thread.
* *Floating-point control state.*  `jump_fcontext` now saves and restores MXCSR
  and the x87 control word (callee-saved in the System V ABI), as
  `swapcontext` does; before, a fiber's `fesetround` leaked to the next fiber on
  the thread.
* *Involuntary preemption* works on fcontext there too (the same signal-context
  redirect and trampoline; `test_preempt_p2` passes on both substrates).  It
  remains opt-in, with known residual hangs on BOTH substrates (about 1 run in
  2000 of the `test_wal_kill` preempt sweep: a woken task lost from a loop's
  run queue, a fiber parked in a notification wait with no wake source, and an
  example's `pthread_once` called from a fiber).

## FIXED (1.59): sqlxtc durability and snapshot bugs found by the 1.59 review

* **A large transaction, and every commit after it, was lost in crash
  recovery.**  See the next section.
* **An autocommit statement could lose an update or skip a row.**  Its
  snapshot was not registered with the version GC, so once a newer
  version committed, a prune could reclaim the version the statement was
  about to read.  The UPDATE then changed nothing and reported success,
  and a SELECT missed the row.  Pruning was off by default, so this needed
  `xstore_autovacuum(1)` or a concurrent `xstore_gc()`.  Every statement
  now pins its snapshot for its duration (test_snap_registry).
* **A transaction's spilled rows were never deleted.**  A transaction
  that buffers more than 256 KiB of rows spills the older ones into the
  tree; they stayed after COMMIT and ROLLBACK, so a bulk load kept a
  second copy of its rows in the page file until the next crash rebuild
  (test_steal_reclaim).
* **A direct-I/O store (`--storage-direct`) never reopened trusted.**  Its
  superblock write was unaligned, which Linux refuses under O_DIRECT, so
  every open rebuilt from the log (test_dio_restart).

## FIXED (1.59): sqlxtc lost a large transaction, and every commit after it, in crash recovery

Through 1.58, a transaction whose log record was larger than 16 MiB
committed and was acknowledged, but crash recovery treated the record as a
torn tail.  Recovery lost that transaction and every commit logged after
it, and the reopen truncated the log at that point.  A transaction is one
log record, so a bulk load in one transaction (TPC-C's loader commits
100k Stock rows at once, about 33 MB) produced such a record.  A clean
shutdown hid the bug, because the shutdown compacts the log into small
records; only a crash before the next log checkpoint lost data.  1.59
verifies each frame against the file size and a streamed checksum instead
of a length cap, and writes a record bigger than the log buffer directly
(test_wal_bigtxn).

## FIXED (1.59): sqlxtc silent wrong results found during the 1.59 work

Each of these returned a wrong answer with no error.  All were present
in 1.58.0.

* **Secondary-index entries were lost at every storage open.**  The open
  rebuilt every index, and inserting an index entry next to a range that
  deletes had emptied could fail in the leaf split on prefix-compressed
  leaves; the failure was discarded, so the entry was silently dropped.
  Base rows were never lost, but a query through the index returned too
  few rows and a UNIQUE check could miss a duplicate, until the next open
  rebuilt -- and lost again.  On a 10-warehouse TPROC-C store one open
  dropped 4,567 index entries; TPROC-C's Delivery, which picks the oldest
  new order through such an index, then skipped the lost orders forever.
  1.59 fixes the split, never trusts an index build that saw a failed
  insert, and clears every index before building any
  (test_btree_limits, test_crash_oracle).
* **A range scan could skip rows or return them out of order** under
  concurrent merges.  A forward scan released the leaf it had finished
  before it fixed the page id in that leaf's right link; a delete could
  merge the sibling away in the gap and the page id be reissued to
  another key range, and the scan carried on from the first slot of that
  page.  Every forward scan used this path: SELECT range and full scans,
  the row selection of UPDATE and DELETE, version garbage collection, the
  unique-constraint check and the online checkpoint's dump.  A scan from
  the first key had a related hole through a stale root page id.  The
  scan now accepts the next page only if it is the live leaf whose lower
  fence equals the upper fence of the one it left, and a scan from the
  first key only on the leftmost leaf; otherwise it re-descends
  (test_btree_cursor_hop, test_btree_smo_stress).
* **`ORDER BY ... LIMIT` kept the last of tied rows, not the first.**
  SQLite returns the first K rows of the unlimited query, ties in scan
  order; sqlxtc differed on 9 of 19 such query shapes.  The comparison
  oracle sorted both results before comparing, so it could not see this;
  it now compares ORDER BY results row by row (test_order_limit).
* **Fifteen SELECT shapes returned wrong answers**: a bound parameter
  inside a derived table or CTE read NULL; GROUP BY output columns were
  mapped to the wrong key; HAVING over a computed output never matched;
  derived-table, HAVING, join and CASE comparisons applied the wrong type
  affinity against a string literal; `GROUP BY 1` grouped by the constant
  1; a correlated subquery inside an aggregate query read past the end of
  a buffer; and a two-table join ordered by a column it did not output
  wrote past the end of one.  1.59 runs every aggregate through one
  operator over any row source (test_sql_results).
* **Two servers could open one store.**  Nothing stopped a second
  `sqlxtc-server` (or one with `SO_REUSEPORT` on the same port) from
  opening a store a running server held, and the two then overwrote each
  other's pages.  The store is now locked for the life of the open
  (test_sqlxtc_exclusive.sh).

## FIXED (1.59): involuntary preemption could hang, corrupt or lose work

Involuntary preemption is opt-in (`xtc_preempt_set_involuntary(1)`).
With it on, a preemption tick hands the OS thread to the scheduler in
the middle of whatever the fiber was doing, so every per-loop structure
a fiber updates must be bracketed against it.  1.58 missed several:

* **io_uring SQE reservation.**  A tick between reserving a submission
  slot and filling it let the next submitter publish the half-filled
  slot: the preempted fiber's own operation never reached the kernel (a
  hang), and the kernel could re-execute a stale earlier write at an old
  file offset into a buffer that no longer belonged to it.
* **The run queue and the timer heap.**  A tick inside a same-loop wake's
  two-pointer enqueue lost the woken task; one inside a timer-heap sift
  lost a timer another fiber armed.
* **The slab magazine.**  A tick inside the per-thread magazine's pop or
  push gave one object two owners.
* **aarch64 registers.**  The preemption trampoline used x16 for its final
  branch and saved only the low 128 bits of the vector registers, so a
  preempted fiber could lose x16 and its SVE state (glibc's memcpy uses
  SVE on current Arm cores).  It now resumes through the kernel's own
  signal frame.
* **The sqlxtc WAL's CRC table init**, built with `pthread_once` from
  whichever fiber checksummed first, wedged the whole loop if that fiber
  was preempted inside it.

Each has a test that raises the real preemption signal inside the
window (test_preempt_p2, test_slab, test_wal_crc_once).  The
test_wal_kill preemption sweep went from 8 hangs in 4,000 runs to none
in 28,000.

* **The x86-64 trampoline clobbered the condition flags** (a98816b6).  Its
  first instruction was `subq $128, %rsp`, BEFORE the `pushfq` that saved
  RFLAGS, and its last was `addq $128, %rsp`, AFTER the `popfq`: the
  preempted code resumed with the flags of an add/sub of 128 (ZF, CF, SF,
  OF all clear) instead of its own.  A tick between a flag-setting
  instruction and its conditional jump took the wrong branch.  This was the
  "busy same-loop pair" of 1.55/1.56 (an mpsc producer and consumer on one
  loop, both preempted): no shared structure was corrupted; the stalls were
  a producer re-sending after a successful `try_send` (its rc test flipped)
  or a consumer not counting a received message, and the "stack smashing
  detected" aborts were the canary epilogue's `sub %fs:0x28,%reg; jne
  __stack_chk_fail` taking the jump.  Proven on the v1.56.0 tag with a
  kicker thread forcing a tick every 5 us (4 rounds x 30 runs x 100
  iterations): v1.56.0 18/120 runs failed, v1.56.0 with only those two
  instructions made flag-neutral (`leaq`) 0/120; with
  `-fstack-protector-strong` 30/120 (18 "stack smashing") against 0/120.
  The parent of a98816b6 failed 17/120, a98816b6 0/120.
  `/m7/chan/mpsc_involuntary_preempt` stays opt-in only because its natural
  CPU-time ticks almost never land between a flag set and its jump;
  `test_preempt_p2 /red_zone_flags` and the forced-tick guards below are the
  sensitive checks, in `make check`.

## OPEN (1.59): known costs of the 1.59 performance work

* **The store is larger than SQLite's on disk.**  Measured on stores
  each engine built from the same load (allocated blocks, XFS):

  | store | SQLite | sqlxtc page file | sqlxtc page file + log |
  | --- | --- | --- | --- |
  | ledger, 100k accounts, 2M transfers | 267 MB | 455 MB (1.70x) | 728 MB (2.73x) |
  | TPROC-C, 10 warehouses | 899 MB | 1,216 MB (1.35x) | 2,303 MB (2.56x) |
  | TPROC-C, 50 warehouses | 4,498 MB | 6,040 MB (1.34x) | 11,413 MB (2.54x) |

  (2.0 for the ledger and 10 warehouses; 1.60: 460 MB and 1,222 MB.
  1.58: 2.56x and 3.61x for the page file; 1.59: 488 MB, 1.83x, for the
  ledger.  The 50-warehouse row is 1.59's, not re-measured.)  Where the
  rest goes:
  * **The log.**  SQLite in WAL mode checkpoints its log back into the
    database and truncates it; sqlxtc keeps a compacted log of the live
    rows next to the page file (crash recovery replays it).  It is
    rewritten, not grown, once it passes `--checkpoint-mb` (default
    64 MiB) and twice its size after the last checkpoint, so the
    steady-state log is about the size of the live data.
  * **Per-entry overhead.**  Every table row carries a 20-byte version
    key (table id, rowid, inverted commit timestamp; about 9 bytes
    stored after prefix compression) and every entry a 10-byte slot,
    against about 4-6 bytes of cell overhead in SQLite.  An 8-byte slot
    was measured for 2.0 (23 MB less on the ledger) and not adopted: its
    shorter key head made the range reads 2.3-2.8% slower.
  * **Index fill.**  Index leaves split at about 70% full (SQLite's
    redistribute-before-split keeps about 90%).  2.0 has redistribution
    as a build option (`-DBT_SHIFT_PCT=80`: 81-83% fill, the ledger page
    file 9.6% smaller), off by default because it cost the 16- and
    64-connection write shapes 7-10%.
  * **Old versions.**  Versions no snapshot can see are reclaimed by
    autovacuum while the server runs, and the rest at a clean close (it
    leaves one version per live row): a load used to leave about 5 per
    updated row (the ledger's accounts table: 512k versions for 100k
    rows, 31 MB).  A store that crashes keeps them until the rows are
    written again or the next clean close.  The pages freed are holes
    on the saved freelist: allocated size drops, the file's apparent
    size does not until they are reused.
  * **Growth steps.**  An open store's page file is grown ahead of its
    pages, an eighth of its size at a time (1 to 8 MiB), so a page
    write-back never extends the file (an io_uring write that extends
    a file runs on an io-wq worker).  A clean close trims the unused
    tail; a store that crashes keeps it (at most one step) until its
    next clean close.
* **The WAL frame checksum is now CRC32C.**  1.59 reads logs written by
  1.58 (FNV-1a frames) and mixed logs, but 1.58 cannot read a 1.59 log.
  That is expected: a downgrade is supported only between LTS releases,
  and only to the immediately previous LTS.  2.1 is the first LTS line,
  so within it every 2.1.x reads what every other 2.1.x writes, in both
  directions, except where a release's notes name a case.  There is no
  supported downgrade from any 1.x to an earlier 1.x: 1.x predates the
  LTS lines entirely.  See
  [ABI stability]({{ '/reference/abi-stability/' | relative_url }}),
  "Long-term support" and "Downgrades".

## OPEN (1.58): sqlxtc buffer-pool sizing and the hot-row hold

* **The default buffer pool is 256 pages (1 MiB); size it.**  Pass
  `--storage-frames`.  For TPROC-C at 10 warehouses (about 7 GB) on a
  128-vCPU host, 262144 pages (1 GiB) measured best (49.8k tpmC at 8
  connections).  Smaller pools spend most of their CPU in the CLOCK
  sweep (65536 pages: `evict_one` 78% of the server at 8 connections,
  8.4k tpmC).  Since 1.59 the trickler visits at most 16384 frames a
  pass, so a large pool no longer costs a full-pool walk every 5 ms; in
  process, TPROC-C at 10 warehouses runs best with a pool that holds the
  store (1048576 pages, 4 GiB).
* **A log checkpoint costs CPU and write bandwidth while it runs.**
  When the log passes `--checkpoint-mb` (default 64 MiB, then twice its
  last post-checkpoint size) the live rows are dumped into a new log.
  Since 1.59 commits keep running during the dump (they used to wait
  for all of it: about 16 s on a 10-warehouse TPROC-C store); they are
  held only to take its start point and to swap the files.  The dump
  itself runs on a blocking-pool thread and reads every live row.
* **Restart after an unclean stop replays the whole log.**  A 10-warehouse
  TPROC-C store killed after 150 s of load at 8 connections takes 47 s to
  reopen (1.58: 71 s; 1.59 scans the log once instead of twice and builds
  the indexes in parallel); after a clean SIGTERM drain it reopens in
  0.12 s (1.58: 24.7 s), because the page file and its indexes are
  trusted.
* **TPROC-C scaling is bounded by hot rows.**  A Payment holds its
  warehouse row from its first UPDATE to COMMIT (about 9 ms at 32
  connections), so throughput per warehouse levels off; connections
  beyond a few per warehouse wait on row intents.
* **Conflicts are reported, not hidden.**  SNAPSHOT and stronger fail a
  conflicting write at the statement with "could not serialize"; the
  transaction is then aborted (later statements fail until ROLLBACK).
  READ COMMITTED, autocommit, and a transaction's first statement re-run
  on a fresh snapshot (at most 8 times), waiting for the row's holder
  first.
* **Rows over about 1,000 bytes go out of line.**  Since 1.59 an inline
  entry on 4 KiB pages holds up to 1,010 bytes (1.58: 506), so TPROC-C's
  662-byte customer row stays inline; a larger value goes out of line on
  its own pages.
* **A crash rebuilds the indexes.**  After an unclean stop the store
  replays its (compacted) log and rebuilds every secondary index (see
  above).  Since 1.59 the engine keeps no double-write ring (it protected
  nothing in this mode and cost about 1,000 fdatasyncs a second under
  TPROC-C).

## RESOLVED (1.58): sqlxtc SQL compatibility and TPROC-C, and a bare-coroutine UAF

An audit of SQLite 3.53.4 against sqlxtc, run as differential tests
against Python's sqlite3, found (and 1.58 fixes):

* **libxtc: a bare `xtc_async` coroutine ran as the last proc on its
  thread.**  The proc TLS was not cleared on fiber entry, so the
  coroutine's `xtc_self()` named that proc, its `xtc_recv` took that
  proc's mail, and once the proc exited every later yield read freed
  memory (and `xtc_svr_call` from such a coroutine hung).  Fixed on
  ucontext, fcontext and Windows fibers.
* **libxtc: `xtc_async.h`, `xtc_exec.h` and `xtc_sim.h` did not compile
  as a consumer's first include** (`size_t` without `<stddef.h>`).  The
  install gate now compiles every installed header on its own.
* **sqlxtc returned wrong results** for: `LIMIT a, b` (offset and limit
  swapped); `''` inside a string literal; hex literals (`SELECT 0x10`
  gave 0); REAL to text (`%g`, six digits, so 1.23456789 was stored as
  "1.23457"); REAL/INTEGER column affinity; ORDER BY / LIMIT on a
  compound SELECT (applied to its last arm only); composite PRIMARY KEY
  and UNIQUE (parsed and ignored, so duplicates were accepted); an index
  seek or a join inside a transaction (missed the transaction's own
  writes, or read the latest commit instead of its snapshot); a row
  inserted into a rowid gap inside a transaction (invisible to that
  transaction).
* **sqlxtc rejected** bound parameters in UPDATE SET expressions, joins
  and subqueries; multi-column indexes; quoted identifiers, keywords as
  names, `?NNN` / `:name` parameters, mixed-case names; NOT LIKE, NOT
  BETWEEN, IS / IS NOT / IS DISTINCT FROM, LIKE ... ESCAPE, NULLS
  FIRST/LAST; the date/time functions, printf/format and the common
  scalar and math functions.  The SQLite compatibility corpus grew from
  82 to 163 cases, plus 4 expected-unsupported (all pass; 1.57.0 passes
  90 of the first 159).
* **sqlxtc could not run TPROC-C** under a standard sqlite3-API driver
  (Turso's perf/tpc-c), and every lookup was a full scan.  It now runs
  all five transactions with one access-path chooser (primary-key and
  index seeks for SELECT, aggregates, ORDER BY, UPDATE and DELETE;
  MIN/MAX from the first or last key; index nested-loop joins), a plan
  cache, O(1) in-transaction bulk INSERT, row write intents (a
  write-write conflict fails or waits at the statement, with deadlock
  detection, instead of failing COMMIT), and no global lock on the
  per-statement catalog lookups.

## RESOLVED (1.57): sqlxtc large rows, B-tree limits, and the 1.56 regressions

The 1.56.0 re-review and a study of RethinkDB's B-tree found, and 1.57
fixes:

* **sqlxtc lost acknowledged rows of about 800 bytes or more** after a
  crash, in tables that mixed small and large rows, and reported "commit
  failed; transaction rolled back" for a transaction that was partly
  durable (rows of about 2 KB).  The B-tree had no entry-size bound: a
  count-based split could fail after it was linked, a one-entry leaf could
  not split, and recovery ignored the failed insert.  Every entry is now
  bounded by the page, leaves split by bytes, and larger values are stored
  out of line (up to 65535 bytes); the mixed-size crash harness keeps every
  acked row, and the transfer commits whole.
* **B-tree limits:** an optimistic lookup returned values over 1 KiB
  truncated; keys over 1 KiB overflowed a split buffer; pages over 8 KiB
  could not split internal nodes.  Keys above `bt_max_key()` are now
  refused cleanly.
* **Every INSERT scanned the whole table** for the next rowid (9.6 ms per
  INSERT at 100k rows); it is now one descent (0.2 ms at any size).
* **A delete held the B-tree root exclusive** across its descent, which
  serialized concurrent deletes and readers (47k delete+insert/s on four
  loops, now 390k).
* **1.56 performance regressions**, each bisected and fixed: cross-loop
  spawn (TLB-shootdown storm from freeing stacks on the target thread;
  now faster than 1.55), two-loop io_uring ping-pong (self-feeding
  wakeup re-arm), idle CPU (a 1 ms steal tick on every loop even with
  nothing stealable), off-proc `xtc_svr_call` (one global slot lock),
  rexis SET with large values, kaka default-mode produce (helper-thread
  cap and group commit).
* **kaka `--fsync-interval-ms` lost acknowledged records on a process
  crash** (they were acked from a userspace buffer); it now writes before
  every ack, as documented.
* **kqueue (FreeBSD, macOS, BSDs):** deleting a write-only registration
  left the write filter armed (spurious wakeups, `XTC_E_INVAL` with
  migratable procs), and fd lookup was linear (82% throughput loss at
  30k idle connections); both fixed.
* **Batch:** producers retrying `xtc_batch_submit_mt` after close kept
  the driver from finishing.

## RESOLVED (1.56): the 1.55.0 production-readiness review

An adversarial review of 1.55.0 (five areas, every BLOCKER/MAJOR
reproduced on a 32-vCPU host) found 11 BLOCKERs and ~37 MAJORs; 1.56
fixes them, each with a regression test shown to fail on 1.55.0.  The
ones a consumer is most likely to have hit:

* `xtc_sem_acquire` / `xtc_notify_wait` stranded a second fiber waiter
  forever; `xtc_recv_correlate` / `xtc_recv_match` skipped replies already
  in the save queue when the predicate's value changed behind the same
  pointer.
* A killed proc parked in a sync, future, lwlock or lockmgr wait left its
  stack waiter linked (use-after-return on the next post) or kept a lock
  grant; `xtc_exit_pid` could not interrupt `xtc_proc_sleep` or those
  waits at all.
* Finished procs were never reclaimed (see below); cancelled timers and
  every `xtc_timer_set` / `xtc_future_with_timeout` timer were retained
  until `xtc_loop_fini`.
* A yielding migratable fiber starved every other migratable fiber on its
  loop, and a loop with any pending timer never stole work.
* OpenSSL: one client's TLS error made the next TLS call on that thread
  fail for every healthy connection.
* io_uring: on completion-queue overflow the kernel ends multishot polls;
  the backend did not notice, so registrations leaked and readiness was
  lost.  fd lookup was a linear scan on io_uring, poll and select.
* `xtc_blocking_run` used a pipe per call and, at EMFILE, silently ran the
  work on the loop thread.
* `xtc_batch_submit_mt` returned `XTC_OK` and a handle for requests it
  later dropped; `xtc_accel_wait_fence` spun at 100% CPU with an unread
  message pending.
* `xtc_svr_call` from a plain thread let a late reply write into the
  timed-out caller's freed stack frame.

The 1.56.0 platform gates (Linux GPU/NPU, Windows ARM64/x64 MSVC,
FreeBSD, real riscv64) then found, and 1.56.0 fixes:

* Windows IOCP: a migratable fiber's fd cleanup running on another loop
  corrupted the heap (`/m5/exec/Blk3_cross_loop_del_fd`, also in
  1.55.0).  The MSVC test gate counted crashed tests as passes, which is
  how it stayed hidden; it now checks exact exit codes.
* `xtc_ncpus` counted CPUs outside the process's affinity mask (riscv64
  SoCs with fenced-off cores; also 1.55.0).
* FreeBSD: the native kqueue file-AIO path was compiled out (1.55.0
  too); every `xtc_aio_*` went to the blocking pool.
* io_uring: back-to-back ring create/destroy could fail with a transient
  `ENOMEM`; a persistent one is now `XTC_E_NOMEM`.

The full list, with before/after measurements, is in the 1.56.0 release
notes (`debian/changelog`).  Behaviour changes a consumer must act on:

* **Links have BEAM semantics.**  A linked proc's NON-normal exit kills
  every linked peer that does not trap exits; a normal exit is silent to
  it.  Call `xtc_proc_trap_exit(1)` to receive an `E` message instead
  (`XTC_HAVE_PROC_TRAP_EXIT` is defined when available).
* DOWN and EXIT messages bypass `mailbox_cap`.
* `xtc_notify_signal` hands each signal to exactly one parked fiber,
  oldest first; `xtc_sem_post(n)` wakes only the waiters the count can
  satisfy; `xtc_gate_drain` on an open gate returns when the count
  reaches 0.
* Migratable work migrates more by default: an executor loop with an
  empty run queue steals even while it owns pending timers.
* TLS peer EOF without close_notify, a reset, or a transport error is
  `XTC_E_IO` (was `XTC_E_INTERNAL`).
* `xtc_blocking_run` may return `XTC_E_AGAIN` (queue full) or
  `XTC_E_RESOURCE` (no pool thread) without running `fn`; it never runs
  `fn` on the loop thread.  `xtc_aio_*` report that as `-EAGAIN` /
  `-ENOMEM`.
* `xtc_svr_call` to a server that dies returns `XTC_E_NOTFOUND`.
* `xtc_send` returns the wake error (the message is still queued) instead
  of `XTC_OK` if waking the receiver failed.
* `xtc_lock_get` / `xtc_lock_upgrade` return `XTC_E_ABORTED` when the
  waiter is killed under an enclosing mask.
* The proc registry supports 1024 live loops (was 64); a full registry is
  `XTC_E_RESOURCE`.
* `xtc_chan_mpsc_try_recv` can return `XTC_E_AGAIN` while
  `xtc_chan_mpsc_len()` is above zero (a sender is mid-write); retry.
* `xtc_rcu_current_epoch()` returns 1 on a fresh rcu (was 0).
* New functions: `xtc_proc_trap_exit`, `xtc_timer_release`,
  `xtc_net_listen_backlog`.  No existing public struct changed.

## NEW (1.55): asynchronous (device-offload) continuous batching

**What it adds.** `xtc_batch_create_async` turns a batch group's step
into a submit/collect pair: `submit` launches one device (GPU/NPU/
thread-pool) operation over the ready vector and returns a completion
descriptor; the driver awaits it without stalling the loop; `collect`
reads the device outputs and decides per-member CONTINUE/DONE at the
next boundary.  Four exec kinds -- FENCE (an fd), FUTURE (an
`xtc_future_t`), BLOCKING (a closure on the blocking pool), and SYNC --
cover the common device-completion mechanisms.  `xtc_batch_submit_mt` /
`_cancel_mt` / `_resume_mt` admit, cancel and resume requests from any
loop or a plain OS thread through a bounded lock-light ring, and
`xtc_batch_loop_for_device` / `xtc_batch_router_*` are advisory
placement helpers (NUMA-nearest loop, keyed sharding).  All of this is
behind `--enable-sched-policy`; a default build returns `XTC_E_NOSYS`
and no existing public struct changed size.  See `xtc_batch(3)`, the
scheduling guide, and `examples/13_gpu_batching` (OpenCL Mandelbrot) and
`examples/14_hetero_batching` (GPU + NPU capstone).

**Limitation: the FENCE exec kind is native-only.**  The simulation
backend has no hook to make an arbitrary registered fd become ready at a
virtual time, so a FENCE group (which parks on a device fd) is not
sim-reachable and is tested natively, like `xtc_accel_run_blocking`.
This is a deliberate scope decision, not a defect: sim coverage of async
offload uses the FUTURE kind, which has no fd and no clock and replays
byte-identically.  A real-fd fence under DST would need a new sim
fd-readiness primitive and is explicitly deferred.

**Limitation (NOT a libxtc bug): Intel compute-runtime 26.18 GPU
readback segfault.**  On a Lunar-Lake Arc iGPU with Intel
compute-runtime 26.18, both `clEnqueueReadBuffer` and the staging path
inside `clEnqueueMapBuffer` crash inside a built-in copy-kernel build
(`NEO::Zebin::ZeInfo::decodeZeInfo`, reached under `call_once`) when
driven by the example's queue-usage pattern.  The same crash hits any
OpenCL program that reads back a buffer this way on that silicon +
runtime, independent of libxtc.  `examples/14_hetero_batching` works
around it by allocating the GPU output with `CL_MEM_USE_HOST_PTR` over a
page-aligned host array and reading that pointer after `clFinish` (the
iGPU is UMA, so it is coherent) -- no read-buffer, no map, so the
crashing built-in copy kernel is never built.  This is a driver fault on
that specific silicon/runtime, documented here so an example user on
that hardware knows the symptom and the workaround.

## RESOLVED (1.50): lock-manager conversions broke mutual exclusion

Present since 1.0; found and fixed in 1.50 (87219d3).  When a locker
asked for a lock on an object it already held (a conversion):

- it was checked only against its OWN held mode, so it could be granted
  beside a conflicting holder (IS holder asks for S while another holds
  IX: granted);
- "stronger" meant a larger enum value, which is not a strength order, so
  an S holder asking for IS was moved to IS and a conflicting IX then
  admitted -- and `xtc_lock_downgrade` refused IX -> IS but allowed IX -> S;
- a conversion queued behind a waiter that was waiting for the same
  locker, an undetectable deadlock;
- `xtc_lock_upgrade` ignored the locker deadline and waited forever, and a
  blocking upgrade left the old lock held beside the new one.

Strength now comes from the conflict matrix, conversions are checked
against every other holder and are never queued behind waiters, and
upgrade is bounded by `xtc_lockmgr_id_set_timeout`.  The DST lock-manager
test gained a mutual-exclusion oracle that catches the old behavior on
its first seed (pinned in the corpus).

## RESOLVED (1.50): TLS host-name checks, secure client default, SIGPIPE

Fixed in 1.50 (PLAN.md 19.27.6-19.27.8):

- `xtc_tls_set_hostname` returned `XTC_E_NOSYS` on GnuTLS, wolfSSL and
  mbedTLS, so a CLIENT on those backends accepted a valid certificate for
  ANY host.  All four non-Windows backends now check the name (cdc3dab),
  and m18 asserts a wrong-name certificate is REJECTED on each.
- A zeroed `xtc_tls_opts_t` meant `XTC_TLS_VERIFY_NONE` for a CLIENT.  A
  client now verifies by default, the verify modes mean the same on every
  backend, and a NULL `ca_file` loads the platform trust store (mbedTLS,
  which has none, refuses a verifying client without `ca_file`) (517f9d5).
  **Behavior change:** a client that relied on the insecure default and
  talks to a self-signed server must now set
  `verify_peer_mode = XTC_TLS_VERIFY_NONE` explicitly.
- A TLS write to a peer that had closed raised `SIGPIPE` and killed the
  host process on all four backends unless the embedder ignored the
  signal.  It now returns an error (5653513); the same for `xtc_net`
  sends (2711c82).

SChannel (Windows) applies the same client verify default since 1.51
(in 1.50 a zeroed opts there still verified nothing).  Still open:
SChannel does not implement `xtc_tls_set_hostname` (`XTC_E_NOSYS`).
wolfSSL refuses to create a SERVER connection from a context with no
certificate (`xtc_tls_create` returns `XTC_E_NOMEM`); the other backends
defer that error to the handshake.

## RESOLVED (1.50): xtc_xproc lifetime, reaping and death classification

Fixed in 1.50 (PLAN.md 19.27.1-19.27.3, 19.27.9):

- `xtc_xproc_destroy` freed the child's state under a monitor's shadow
  fiber (a heap-use-after-free, visible only under ASan) and neither
  signalled nor reaped a running child, which was orphaned and later
  became a zombie.  Destroy now sends SIGTERM, waits up to 2 s, sends
  SIGKILL, and reaps; the shadow holds its own reference (c1841bc).
- A child killed by a signal was reported as `XTC_DOWN_KIND_EXIT` with the
  signal number as its exit code, and every short-lived child's status
  arrived as 96 (a truncated internal NOPROC code, from a spawn-then-
  monitor race).  A monitor now sees CLEAN, EXIT or SIGNAL exactly
  (0f007ca).
- `xtc_xspawn_entry` forked straight into a new runtime, and the exec path
  of `xtc_osproc_spawn` called `setenv` after `fork`: either could leave
  the child of a multithreaded parent blocked forever on a lock another
  parent thread held.  The exec path now does only `execve` after fork,
  and `xtc_xspawn_entry` re-execs the binary when `main()` calls
  `xtc_xproc_win_child_maybe` (b031dfb).  `xtc_xspawn`, which passes a raw
  function pointer, still forks without exec; prefer `xtc_xspawn_entry`
  from a multithreaded parent.

## RESOLVED (1.50): supervisor restart and join lifetime

- Under `XTC_SUP_ONE_FOR_ALL` / `XTC_SUP_REST_FOR_ONE` the replacement was
  spawned while its killed predecessor could still be inside an exit hook
  holding a shared resource.  The supervisor now waits (up to 5 s) until
  each old child has left the process table before respawning (8680179,
  PLAN.md 19.27.4).
- `xtc_sup_join` with a timeout that expired freed the still-running
  supervisor anyway -- a use-after-free, or a silent wedge of the
  supervisor on its freed lock -- and returned `XTC_OK`.  It now returns
  `XTC_E_AGAIN` and frees nothing (f6637ef).

## RESOLVED (1.50): xtc_lock_vec is all-or-none for its GETs

`xtc_lock_vec` left the earlier GETs held when a later one failed, while
the man page promised rollback.  It now releases the GETs issued since the
last non-GET request and reports the retained prefix in `*out_executed`
(340574c, PLAN.md 19.27.5).  The frozen lock ABI is byte-identical to
1.0.0.

## RESOLVED (1.52.x): select backend -- migratable fibers in timed xtc_proc_wait_fd could strand

**Status:** RESOLVED.  Present since the 1.50 backend sweep; fixed in
`src/io/io_select.c`.  The select backend is a portability fallback;
epoll, io_uring, kqueue and poll were unaffected.

**What it was.**  `test/m5/test_exec.c`
`/m5/exec/Blk6_migratable_waitfd_resume` hung on
`--with-io-backend=select`: 16 migratable fibers spawned on one of 8
loops, each parking in `xtc_proc_wait_fd` with a finite timeout on a pipe
that is never written, while peers steal them.  After a few iterations
the executor stopped making progress with every loop spinning in
`select(2)`.

**Root cause.**  The select backend converted a positive `timeout_ns`
to a `struct timeval` with a plain truncating divide
(`tv_usec = (timeout_ns % 1e9) / 1000`).  When a migratable fiber
re-parks with a nearly-elapsed deadline, the loop passes the small
positive remainder (`next_deadline_ns - now_ns`) as `timeout_ns`; any
value under 1000 ns truncated to `{0, 0}`, which makes `select(2)` a
non-blocking poll.  The loop then re-drained its timers (none due yet,
the real deadline being a few hundred ns away that the clock had not
reached), recomputed the same sub-microsecond timeout, and spun -- under
the executor, every loop busy-spun in `select` making no progress while
the lock-holder fiber never got scheduled.  The poll backend never hit
this because it rounds a positive timeout UP (`(timeout_ns + 999999) /
1000000`), so a positive wait is always at least one tick.

**Fix.**  The select backend now rounds a positive timeout UP to the
next whole microsecond and keeps an explicit `timeout_ns == 0 -> {0,0}`
branch, so a positive deadline can no longer collapse to a non-blocking
poll.  `make check` on `--with-io-backend=select` passes, Blk6 passes
repeatedly, and the Blk6 CPU time drops to a small fraction of its wall
time (genuinely blocking in `select`, not spinning).

**Caveat on the evidence.**  The truncation-to-zero spin is a real
defect and the fix is verified non-regressing on the select backend.
The original report was a Linux-only hang that did not reproduce on the
macOS/arm64 host this fix was developed and tested on, so while the
truncation bug fully explains the "every loop stuck in `select`, no
progress" signature, it has not been independently confirmed to be the
sole cause of the specific Linux failure.  The fix is safe regardless:
rounding a sub-microsecond wait up to 1 us cannot strand a fiber or
over-sleep a deadline meaningfully.

## RESOLVED (1.51): FreeBSD -- intermittent test_exec hang in Blk4

**What it was.**  The GitHub FreeBSD 15.1 VM job (`vmactions/freebsd-vm`)
timed out inside `test/m5/test_exec.c` in 1.48 and in two of the eight
CI runs of the 1.50 candidate; the one log that named a test showed
`/m5/exec/Blk4_cross_loop_state_timer` passing and the run stopping
after it.  Blk4 runs migratable fibers in a 1 ms timed `xtc_recv` while
a foreign thread wakes them and peers steal them.

**Cause.**  `xtc_recv` took the calling proc from `__current_proc`, a
thread-local that fiber context save/restore carries across a park, and
that a migration can leave naming a different proc than the fiber
running.  The receive then popped from, armed the waker of, and parked
on another proc's mailbox, and could block forever on that proc's
mailbox lock, taken on the other fiber's behalf by a thread that went
idle.  Linux never hit it in testing.  1.51 (`d4df0bd3`) re-anchors the
proc from the running fiber at receive entry and after every resume, as
`xtc_proc_sleep` and `xtc_proc_wait_fd` already did.

**Evidence.**  On a native FreeBSD 15.1 host (8 CPUs, kqueue, clang),
full `/m5/exec` runs, each bounded at 3 minutes: v1.50.0 hung in Blk4 in
1 of 100 runs on 2 CPUs (`cpuset -l 4-5`) and 1 of 123 on all 8.  The
captured stack: seven executor threads idle in `kevent`, the eighth
blocked for good in `blk4_proc -> xtc_recv -> __do_recv ->
__xtc_mtx_lock`.  v1.51.0: 0 of 100 on 2 CPUs.  Blk4 alone on v1.50.0
did not hang in 1,000 runs (`cpuset -l 0-1`), nor Blk5 in 300; the full
suite's earlier tests are part of the shape.  CI's FreeBSD job has passed
every run since (57 of 57, September 24 to October 26).

The Blk4 timer race fixed in 2.0 ("a fired park timer could release a
newer timer of a migrated fiber", above) is a different defect: it
cannot block a thread on a lock, and this hang did not recur while it
was still present (1.51 to 1.59).

## RESOLVED (1.51, 1.55): xspawn_entry children failed to start on small hosts under ring churn

**What it was.**  A re-exec'd `xtc_xspawn_entry` child that could not
create its own io_uring ring exited at once with 246 (240 minus
`XTC_E_INTERNAL`, see `xtc_xproc_child_main`).  On 4-vCPU CI runners with
8 threads continuously creating and destroying rings, up to 73 of 400
children did.  The cause is the kernel tearing a ring down
asynchronously: the next setup can fail until the earlier ring's memory
is released.  It needs a kernel that charges ring memory to the locked-
memory budget: on a 4-CPU Linux 7.2 host, v1.50.0 loses 300 to 345 of the
400 children of `/m10.10/xproc/entry_mt_parent`; Linux 6.12 never
reproduced it.

**Now.**  The child retries `xtc_loop_init` for about 2 s with a doubling
back-off (1.51), and ring setup itself retries a transient `ENOMEM`
(1.55); only a failure that persists exits 240 minus `XTC_E_*`.  Same
host and test: 0 of 400 in each of 15 runs (pinned to 4 CPUs, and with
only 4 CPUs online).  The test fails if more than 4 of 400 cannot start.
A child cannot fall back to the epoll backend instead: the I/O backend is
chosen at configure time.  See xtc_xproc(3).

## RESOLVED (1.51): timed waits reclaim their timer when it fires or cancels

**Status:** RESOLVED in 1.51 (`5cf69ad`) for the timer-node half; the
fiber-stack retention below is a separate item still open.

Every timed park -- `xtc_proc_sleep`, `xtc_recv` with a timeout,
`xtc_proc_wait_fd` with a timeout -- used to allocate a timer node
(~80 B) that stayed on the loop's `all_timers` list after it fired or was
cancelled, until `xtc_loop_fini`, so a long-lived loop that slept in a
hot path grew without bound.  As of 1.51 a park timer is refcounted (its
two owners are the loop's timer heap and the task's `park_timer` slot)
and freed by the last owner to release it, so a fired or cancelled park
timer is reclaimed during the run instead of at teardown.  The soak
(`test/soak/soak_mem_bound.c`, `make soak-mem`) "tasks" arm now plateaus
at +0 B/gen (was ~80 B/park), and the fix is ASan+LSan+UBSan clean.  (A
separate bug that LEAKED these nodes at `xtc_loop_fini` once
`xtc_timer_set` had been used was fixed earlier in 1.50, 42fe0e2.)

The "procs" arm of that soak still grows: that is the completed-coro
fiber-stack retention documented next, which is unchanged.

## RESOLVED (1.51): xtc_res FDS meters inbound connections

`xtc_net_accept` (new in 1.51) charges each accepted connection against
`XTC_RES_FDS` before accepting it, so at the cap the connection stays in
the kernel backlog (`XTC_E_RESOURCE`) instead of being accepted and
dropped; `xtc_net_close` refunds it.  Descriptors from a raw `accept(2)`
are still not charged -- use `xtc_net_accept`.

## RESOLVED (1.54): clang builds misidentified the running proc after migration

**Symptom.** On clang builds, a migratable fiber that parked in
`xtc_proc_wait_fd`, `xtc_proc_sleep`, `xtc_recv`, or `xtc_blocking_run`
and resumed on another carrier thread could overwrite the previous
thread's current-proc slot. The proc running on that thread then
saved and restored the wrong identity. Under clang ASan, `test_exec`
reported a heap-use-after-free in the resume kill check (6 of 16 runs on
the `Blk2` workload). gcc builds, including all CI jobs, were not
affected.

**Cause.** clang computes a thread-local variable's address once per
function and keeps it in a register or spill slot across the call that
switches stacks. When the fiber returns on another OS thread, the
cached address still names the old thread's slot. gcc re-reads `%fs`
for each access in the TLS models libxtc uses. This is the same hazard
as MSVC caching `__declspec(thread)` across `SwitchToFiber` (below).

**Fix.** Thread-locals accessed after a stack switch on a fiber are
reached through a non-inlinable accessor that passes the address through
a `volatile` local, so each access recomputes it on the current thread.
`test/m5/test_exec.c` `Blk8_migratable_self_identity` checks that
`xtc_self()` still names the caller between parks; on clang -O2 it
fails 10 of 10 runs without the accessor and passes 10 of 10 with it.

## RESOLVED (1.54): loop-relative PIDs misrouted across standalone loops

**Symptom.** Every standalone loop encodes `loop_id` 0 in its PIDs, so two
procs on two standalone loops can carry equal PIDs. Lookups that used the
PID alone could pick the wrong loop:

- `xtc_arena_group_discard` killed an unrelated proc with an equal PID and
  could report a reaped member as still present; `xtc_arena_group_add`
  could drop a second member as a duplicate.
- `xtc_app_shutdown` from a plain thread force-killed an unrelated proc.
- A `one_for_all` supervisor waited out its cleanup bound and stopped
  instead of restarting; `xtc_fsm_join` never returned `XTC_OK`;
  `xtc_sup_add_child` from another standalone loop timed out; stop kicks
  reached the wrong proc.

**Fix.** Each subsystem records the owner loop with the PID (the spawn
loop, which migration does not change) and resolves presence, kills, and
control messages in that loop's table only. Public `xtc_send`,
`xtc_exit_pid`, and `xtc_proc_info` behave as before. Regressions in
`test/m11/test_mctx.c` and `test/m10/test_{sup,fsm,app}.c` fail on 1.53.

**Contract.** Owner loops must outlive the structure that names their
procs: an arena group until discard reports `all_gone` or the group is
destroyed, an fsm until `xtc_fsm_join` returns `XTC_OK`.

## FIXED (2.0): caller-allocated structs grew during 1.x -- do not mix minors

**Status:** FIXED in 2.0 by an API change (see CHANGED (2.0) below).
What follows is the 1.x defect, kept so a packager of a 1.x release
knows the rule for it.

**The 1.x defect.**  `docs/abi-stability.md` said a MINOR bump was
additive-only.  For function signatures that held; for caller-allocated
option and info structs it did not: the caller allocates the struct at
its OWN header's size, and the 1.x library read (or wrote) its own,
larger size.  Measured between v1.0.0 and v1.59.0 (x86-64, gcc):
`xtc_proc_opts_t` 40 -> 56, `xtc_sup_opts_t` 24 -> 32, `xtc_app_opts_t`
48 -> 64, `xtc_tls_opts_t` 48 -> 120, `xtc_proc_info_t` 72 -> 80 with
`mask_depth`/`mask_deferred` INSERTED at offset 24 (`__fill_proc_info`
then wrote 80 bytes into an old caller's 72-byte, typically stack,
object), `xtc_svr_callbacks_t` 40 -> 48 with `handle_continue` INSERTED
before `terminate` (an old caller's `terminate` was called through the
`handle_continue` prototype), `xtc_aio_t` 48 -> 64.

**1.x consumer rule (still true for every 1.x release).**  Recompile
consumers against the headers of the exact minor whose library they
link; the SONAME `libxtc.so.1` is not licence to swap 1.x minors.

**The 2.0 fix.**  Every such struct now starts with `size_t size`, set
by its initializer to the caller's `sizeof`; the library reads an input
and writes an output only up to that size (a field past it takes its
default; size 0 is `XTC_E_INVAL`).  Fields are only ever appended in a
minor.  Three gates hold it: `test/abi/test_abi_sized.c` (an N-1
consumer under ASan: before the fix, `xtc_proc_info` "WRITE of size 88"
into a 24-byte prefix, `xtc_sup_start` "READ of size 56" from a 40-byte
child-spec stride, `xtc_svr_start` and `xtc_slab_create` reads past the
caller's object; all pass after), `test/dist/test_abi_layout.sh` (the
committed sizeof/offsetof table, so no layout change is silent), and
`scripts/abi-check.sh` (abidiff against the previous tag, release-time).
Symbol versions (`XTC_2.0`) and stability tiers complete the contract;
see `docs/abi-stability.md`.

---

## OPEN (1.56): sqlxtc recovery, kaka scope, and other example limits

The example programs are teaching code built on libxtc's public API.
After the 1.55.0 production-readiness review their durability and
isolation defects were fixed (1.56); what remains is recorded here.

* **sqlxtc row and key limits.**  A row (all its columns, encoded) is at
  most 4096 bytes in sqlxtc's native SQL engine (`XS_VMAX` in xstore.c,
  `XS_REC_MAX` in vexec.c).  A longer INSERT or UPDATE is refused with
  "row too large: the native engine stores at most 4096 bytes per row";
  before 1.59 it was refused as "unsupported SQL (native engine)", and
  until 1.59 this entry wrongly gave 65535.  65535 bytes is the B-tree
  layer's limit (its 16-bit value length; values over a quarter page go
  out of line), which the SQL layer does not reach yet.  A key is at most
  `bt_max_key()` bytes (498 on the default 4 KiB page), so an indexed
  TEXT/BLOB value longer than about 470 bytes cannot be indexed; the
  index insert is refused.
* **sqlxtc crash recovery rebuilds from the log.**  Recovery replays the
  write-ahead log onto a fresh page file; it does not yet trust the
  on-disk pages, their double-write buffer, or page LSNs
  (`xstore_recover_inplace` is exercised by tests only).  The log is
  compacted periodically (`--checkpoint-mb`, default 64 MiB, and at 2x
  the last post-checkpoint size), so restart time is proportional to the
  live data plus the writes since the last checkpoint.
* **sqlxtc fail-stops on a log I/O error.**  Any write-ahead-log write or
  fsync error (ENOSPC, EIO, EFBIG) fails the transactions in that batch
  and every later write with an I/O error until the server restarts;
  acknowledged commits are durable.  The superblock (clean flag) is a
  single pwrite at offset 0, not double-written.  Mid-log corruption is
  treated as end-of-log and truncated on reopen without a diagnostic.
* **sqlxtc serialization failures.**  SNAPSHOT, REPEATABLE READ and
  SERIALIZABLE fail a write-write conflict at the conflicting statement
  (1.58: row write intents; before 1.58, at COMMIT) with "could not
  serialize access due to concurrent update".  Clients must retry.
* **kaka is not Kafka.**  It spawns one proc per connection, has no
  consumer-group membership/rebalancing, no time-based retention, and no
  METADATA request.  Produces are acknowledged only after a group-commit
  fdatasync (`--fsync-interval-ms` relaxes this).
* **rexis `--cores` pins; it does not add threads.**  The server runs one
  event loop unless `--loops=N` is given; with N > 1 the connections
  spread over N loops but every command still takes one keyspace latch,
  so writes do not run in parallel.  `--max-memory` bounds the keyspace
  and every client's query/output buffers; a client over its output
  limit is disconnected.  A value of 4 KiB or more that a GET reply is
  still sending stays allocated (and charged to the client's budget)
  after a SET or DEL replaces it, until the reply has left.
* **lorb `test_lob` leaks under LeakSanitizer** (pre-existing):
  `lob_book_destroy` does not free its `xtc_chash` nodes.
* **sqlxtc restart after kill -9.**  For about 50 ms after the killed
  process is reaped, the kernel can still accept a connection on its
  listening socket and then reset it.  Nothing is acknowledged on such a
  connection; a client retries.  A graceful SIGTERM closes the listener
  first and is unaffected.

## OPEN (1.56): late or deferred kills, and poll/select scaling

* `xtc_exit_pid` reaching a proc in an `xtc_aio_*` operation or an
  `xtc_blocking_run` offload is delivered when that operation returns
  (the kernel, or the pool worker, owns the frame until then); see
  "CHANGED (2.0): late kills" for the measured delays.  `xtc_await` and
  every other park deliver at once.
* `xtc_timer_set` with a non-NULL `out_timer`: a handle that is never
  passed to `xtc_timer_release` stays allocated (~128 B) until
  `xtc_loop_fini`.  Pass NULL when no handle is needed.
* The poll and select backends do O(registered fds) work per wait,
  inherent to poll(2)/select(2): measured 216k round-trips/s with no idle
  connections, 57k at 10k idle and 7.5k at 30k idle.  Use epoll or
  io_uring for many mostly-idle connections.
* There is no built-in TLS handshake or idle timeout.  Bound them with
  `xtc_proc_wait_fd` timeouts; `xtc_tls(3)` DEADLINES shows the pattern.

## RESOLVED (2.0): valgrind memcheck reported libxtc fiber stacks as invalid

**What it was.**  libxtc allocates fiber stacks with `mmap` and did not
register them with valgrind, so once a fiber resumed on another loop's
thread after a cross-loop `xtc_amutex` hand-off, memcheck reported its
stack accesses as errors: 1,629 (ucontext) and 1,678 (fcontext) in
`/m9/sync/kill_after_park_while_running`, with "client switching
stacks?" warnings.  It was not a memory error in libxtc (ASan, which
libxtc annotates for fiber switches, reported nothing), but CI's memcheck
job had to skip that case.

**Now.**  When configure finds `<valgrind/valgrind.h>` (header-only; the
`valgrind-devel` / `valgrind` package), every fiber stack is registered
with `VALGRIND_STACK_REGISTER` when its coroutine is created and
deregistered before the stack is pooled or unmapped.  Outside valgrind
the requests are skipped after one `RUNNING_ON_VALGRIND` check per process:
spawn+exit throughput is within 0.4% of a build without the header
(medians of 15 interleaved runs, ranges overlapping).  The same test runs
with 0 errors on both substrates, and the skip is gone; CI's memcheck
list (test_sync, test_chan, test_mctx, test_timer, test_loop, test_svr,
test_lockmgr) is 0 errors with no stack-switch warnings.

**Still not memcheck targets.**  `test_proc`'s fault-containment cases
write to address 0x10 on purpose; its `pid_local_id_ceiling` case holds
100,000 fiber stacks, more mappings than valgrind tracks (`VG_N_SEGMENTS
is too low`).  `test_exec`'s `Blk2_concurrent_commit` spins on a shared
lock across a blocking offload and does not finish in 15 minutes under
valgrind.  The timing tests in `test_sync` still skip under
`XTC_UNDER_VALGRIND` (valgrind serializes threads; those tests measure
scheduling, not memory).

## RESOLVED (1.56): a finished proc fiber is reclaimed at once

**Status:** RESOLVED in 1.56 for processes (`xtc_proc_spawn` and its
variants -- every per-connection unit in the shipped servers).

**What it was.**  A coroutine task stayed on its loop's `all_tasks` list,
with its fiber stack (two mappings: stack + guard page) and coro struct,
until `xtc_loop_fini`.  Memory tracked the number of procs EVER spawned on
the loop, not the number alive: +617 MB RSS and +200,000 mappings after
100,000 short-lived procs with at most 256 live.  On a stock Linux kernel
(`vm.max_map_count` 65530) every spawn failed after about 32,000 lifetime
spawns.

**Now.**  When a proc's fiber finishes (it returns, calls `xtc_exit_self`,
is killed, or faults and is contained) the loop releases it on the
scheduler stack, after switching off the dead fiber.  The stack goes to a
per-thread cache of at most 64 (or is unmapped) and the coro is freed.
The task struct is recycled on its home loop; a proc that finished on a
work-stealing thief is handed back through a lock-free list.  Same test
after the fix: +1.4 MB RSS, +131 mappings.  A 4-loop migratable run with
~480,000 steals stays at +878 mappings at peak and +8 after
`xtc_exec_fini`.

**Still retained until `xtc_loop_fini` (by contract, not a leak):**

* A task created with `xtc_task_spawn` or `xtc_async`.  Its handle is
  documented as valid for the loop's lifetime and `xtc_await` reads the
  finished coroutine's result through it.  Since 2.1 a finished
  `xtc_async` coroutine gives its fiber STACK back at once (to the
  per-thread pool), so what stays is the task and coro structs, a few
  hundred bytes: 4,000 async/await pairs grew `/proc/self/maps` from 44 to
  8,045 lines before and leave it flat now (`test_async`
  `/C11_async_releases_stack`).  A long-lived service should still run
  short-lived work as procs, not as bare `xtc_async` coroutines.
* Task STRUCTS (a few hundred bytes each, no stacks).  Recycled ones are
  kept on the loop's free list up to the high-water count of
  simultaneously live tasks and freed at `xtc_loop_fini`.  They are never
  returned to the allocator mid-run because a waker is a raw
  `{loop, task}` pair: a late wake must land on a valid task, and at worst
  it is one spurious wake, which every wait tolerates.

**Sharp edge for library code.**  State keyed on the running task's
identity must be released when the fiber exits, because the next proc on
that loop usually reuses the struct.  Two in-tree cases were found and
fixed in the same release: a `xtc_cfg` session binding (now unbound when
the proc exits) and the owner of a recursive `xtc_amutex` (now the task
plus the proc's pid, so a later proc cannot re-enter a lock a dead proc
still holds).

**`xtc_loop_fini` with live procs.**  Procs still parked when their loop
is finalized (an executor shut down with idle connections) have their
queued and saved messages, link and monitor entries, and memory context
released.  Their at-exit callbacks are NOT run and no DOWN or exit signal
is sent, because their fibers never resume.  Make procs that hold external
resources exit before shutdown.

---

## RESOLVED (1.49.x): allocator, accounting, cancellation and lifetime defects

**Status:** RESOLVED.  Recorded here because several were previously
open-ended "suspected" items, and a consumer needs to know which release
changed the behaviour it may have worked around.

**Registration lifetime, cfg scoping, arena discard** (`d18481b`):

- io_uring buffer/fd registration had a use-after-free across
  re-registration; the registration lifetime is now correct.
- `xtc_cfg` sessions are **FIBER-scoped**, not per-OS-thread.  A session
  binding now rides with the fiber across a yield and across a
  work-stealing migration; two fibers on one loop can each hold their
  own.  Consumers that assumed per-thread scoping should re-read
  `xtc_cfg(3)`.
- Registry entries are refcounted, so unregistering a variable a live
  session still overrides is safe in EITHER order.
- Integer cfg values from a file are parsed wide then range-checked, so
  an out-of-range value is rejected rather than silently truncated.
- `xtc_arena_group_discard` now waits for a killed member's pid to leave
  the proc table entirely (not merely for its alive flag to clear)
  before resetting the arena, because at-exit callbacks run after the
  flag clears and can still touch arena memory.
- `xtc_mctx_reset` no longer holds the context lock across cleanup
  callbacks, so a callback may introspect or allocate in its own
  context (it used to self-deadlock).

**Cancellation safety in the park paths** (`9f196cb`), five defects:

- An explicit wake is no longer reported as a timeout.
  `xtc_proc_wait_fd` returns `XTC_E_AGAIN` only when the timeout
  actually fired, with `XTC_WAIT_TIMEOUT` in `*out_revents`; a bit-less
  wake returns `XTC_OK`.
- A killed waiter releases its fd registration and timeout timer before
  the unwind completes, so the next waiter on that fd no longer gets
  `XTC_E_INTERNAL` from a duplicate-registration rejection.
- An at-exit hook may now park after a kill without restarting the
  at-exit list.
- The check/arm gap in `wait_fd` is closed: the mailbox observation and
  the waker arming happen under one lock hold, so a send or kill landing
  in that window can no longer be lost (it could park the proc forever
  with `timeout_ns < 0`).
- `xtc_blocking_run` no longer lets a worker outlive the caller's frame.

**Allocator and accounting** (`464f876`):

- `xtc_aligned_alloc` / `__os_aligned_alloc` reject a size whose
  round-up to the alignment would not fit in a `size_t`, with
  `XTC_E_RANGE`.  Previously it WRAPPED: `xtc_aligned_alloc(64,
  SIZE_MAX)` returned a non-NULL 64-byte block, so the first write
  corrupted the heap.
- A slab destructor runs once, not twice.
- `xtc_res_acquire` tests headroom before adding, so a huge request is
  rejected with `XTC_E_RESOURCE` instead of overflowing `int64_t` (which
  was signed-overflow UB and in practice wrapped NEGATIVE, sailing past
  the cap check and landing `used` at `INT64_MIN` -- breaking the
  hard-cap and non-negative invariants at once).
- The allocation redzone honors the requested alignment.
- The allocation auditor keeps its record when a downstream `realloc`
  FAILS (it used to drop the record first, so the original still-live
  block vanished from the auditor and the leak checker reported clean
  exactly when an allocation had failed).
- A slot-size floor fix in the slab.

---

## RESOLVED: fiber strand under migration + blocking offload (kqueue)

**Status:** RESOLVED in 1.48.0.  Root cause found and fixed; the FreeBSD
CI job is gating again.

**What it was.** `xtc_proc_wait_fd` acted on the WRONG PROC.  `self` came
from `__current_proc`, a thread-local that the coroutine layer saves and
restores across every yield -- and under the multi-loop executor the
restored value routinely named a *different* proc than the fiber actually
running.  Measured with a control that involves no second thread-local
(compare `__current_proc`'s task against the task the loop rebinds per
step): **99.2% wrong** (12,120,000 against 99,592).

So `wait_fd` registered another fiber's task as the readiness tag and
then stored into that task's `park_fd`, **displacing its still-live fd
registration**.  The displaced-registration count matched the leaked
count one for one, around 700 per run.  On a backend with a userspace fd
registry (kqueue's `reg_fds`) each orphan leaves one more loop watching
that open file, so several loops raced to dispatch its readiness to their
own tag -- waking a task that was not the parker, while the real parker
stayed blocked on a completion whose result had already been published.
At the wedge, 107 of 117 live fds were registered in more than one of 12
kqueues, one of them in all twelve.

That also explains why the cleanup looked innocent: it was almost never
*skipped*.  The registration was overwritten out of existence before any
cleanup could name it.

**The fix.**  `struct xtc_coro` gained a `proc` back-pointer, published
once by `__proc_entry` from the fiber itself while its identity is
unambiguous; `xtc_proc_wait_fd` re-anchors `self` from the running fiber
when the thread-local disagrees with the running task; and `__proc_free`
clears that back-pointer, because the coro outlives the proc (the loop
steps it once more to observe DONE) and leaving it dangling was a
use-after-free -- caught by ThreadSanitizer, which is why the fix carries
all three parts and not just the first two.

Alongside it, the dispatcher no longer *guesses* which registration
fired: `xtc_io_event_t` now carries the `fd` the event is for, populated
by all nine backends, and `task->park_fd` became atomic so the
unregister is claimed exactly once instead of a torn test-then-use.

**Verified.**  The reproducer went from 0/6 passing to 8/8;
`/m5/exec/Blk2_concurrent_commit` from a 6-hour hang on every run to
`[ OK ]` 6/6; the multi-holder audit from 107-of-117 to **zero**; and
FreeBSD `make check` to rc=0 with 571 tests and no failures for the first
time.  Linux is unaffected (0/12 hangs, `make check` green,
TSan/ASan/UBSan clean).

**If you are on 1.47.0 or earlier** and cannot upgrade: spawning the
offload-heavy fibers with `migratable = 0` avoids it completely, at the
cost of work-stealing for those fibers.  Linux (`epoll`, `io_uring`) was
never affected -- neither keeps a userspace fd registry.

---

## RESOLVED: runtime-thread signal mask (process-directed signal on a scheduler thread)

**Status:** RESOLVED.  The carrier reported a process-directed SIGCHLD
delivered to a libxtc scheduler thread (where MyProcPid == 0) instead of
the thread the embedder designated.

Three layers:

1. Every runtime thread is created with all signals blocked
   (__os_pthread_create_masked).

2. The real residual: the ucontext coroutine substrate restores
   uc_sigmask on every swapcontext, and getcontext captured the CREATING
   thread's mask -- so a fiber created from a thread with a signal
   unblocked (a proc spawned from the embedder's main thread) unblocked
   that signal on whatever runtime loop/worker thread later ran the
   fiber.  (The hand-written fcontext substrate does not touch the
   signal mask, so it was immune -- which is why the forced-fcontext CI
   never caught this.)  Fixed in src/evt/coro_uctx.c: the fiber's
   uc_sigmask blocks process-directed signals but EXEMPTS SIGVTALRM
   (preemption), the synchronous fault signals SIGSEGV/SIGBUS/SIGFPE/
   SIGILL (which the R1 fault guard must catch -- blocking a
   hardware-generated fault is undefined behavior anyway), and SIGABRT
   (assert/panic).

3. A proc fiber's uc_sigmask is inherited across fork(); xtc_osproc's
   child path now resets its own mask to empty immediately after fork so
   the child (and any exec'd image) starts clean, not with the runtime
   mask.

**Evidence:** test/m1/test_thread_sigmask.c (main is the only
SIGUSR1-unblocked thread; multi-loop executor + blocking pool + 200
process-directed SIGUSR1s) reports 0 deliveries to any libxtc thread,
20/20 under CPU load and in the gated parallel make check; R1 fault
containment (test_proc fault_contain/fault_early_contain/
recovery_registry) passes; fork/exec (test_osproc) passes; the three
preemption tests pass; ASan make check is clean.  test_thread_sigmask is
now in the gated make check set.

## RESOLVED: xtc_exec_fini cross-thread-spawn teardown leak (LSan)

**Status:** RESOLVED.  Surfaced 2026-07 via
test/concurrency/repro_idle_uring_wake.c.

**Symptom:** procs spawned CROSS-THREAD (xtc_proc_spawn from an OS thread
that is not on the target loop) onto a service-mode executor that is
stopped mid-flight were not fully reclaimed by xtc_exec_fini --
LeakSanitizer reported the task+coro (xtc_async -> __os_calloc,
coro_uctx.c) as leaked, run-to-run variable (~3-7%).

**Fix, in two parts:**

1. __xtc_inbox_fini now, for each undrained XTC_INB_PUBLISH message,
   runs the carried task's cleanup (releasing the fiber stack + coro
   struct) and frees the task -- exactly as xtc_loop_fini's all_tasks
   walk does for drained tasks.  XTC_INB_WAKE references an
   already-tracked task and is left untouched.  This reclaimed procs
   left sitting in a loop's inbox at fini (the bulk).

2. THE RESIDUAL (the run-queue case) root cause: xtc_async stores
   t->cleanup only AFTER __xtc_task_spawn_ex makes the task visible (it
   pushes an XTC_INB_PUBLISH for a foreign spawn).  A short-lived
   cross-thread-spawned coro can be drained, run, and reach DONE on the
   target loop's thread while the spawning thread has not yet stored
   t->cleanup -- so the DONE path read cleanup==NULL, recycled the task
   as a PLAIN task (freeing the task struct without releasing its
   coro/fiber-stack -> the coro leaked), and left the spawner's pending
   t->cleanup store to land on freed memory (a latent UAF).  Fixed in
   __xtc_loop_step: the recycle-as-plain path now also requires
   t->fn != __xtc_coro_step.  t->fn is set before the task is published
   and never changes, so it is a race-free discriminator: any
   coro-backed task is left on all_tasks for the fini walk (which runs
   its by-then-stored cleanup exactly once); only genuinely plain
   pinned tasks recycle.

**Evidence:** repro_idle_uring_wake under ASan leak-detection goes to
0 leaks across 70+ consecutive runs on both epoll and io_uring (was
~3-7%); the full proc/sup/svr/tnt suites pass under ASan with no
use-after-free or double-free; a drain-to-idle shutdown was already
leak-clean and stays so.

**Why it was not caught earlier:** the leak is only visible with a
WORKING LeakSanitizer -- GitHub's containerized CI runner restricts the
ptrace LSan needs, so LSan silently no-ops there.  The lost-wakeup
guarantee the reproducer checks is covered leak-clean under DST by
test/sim/test_sim_wake_park.c.

## Platform runtime-verification status (1.x readiness, B2)

For an honest 1.x stance, here is exactly which platforms run at
RUNTIME (the full test suite executes) versus which only COMPILE:

- Linux (epoll + io_uring), macOS (kqueue): runtime-verified on every
  commit in CI.
- FreeBSD 15 (clang, kqueue): NOW in per-commit CI via a FreeBSD VM
  on the Linux runner (vmactions/freebsd-vm) -- full gmake check.  Also
  re-verified by hand on the FreeBSD host (nuc, 2026-07, gmake check
  passes).
- RISC-V 64 (Linux, gcc): NOW in per-commit CI via QEMU user-mode
  emulation (riscv64-qemu job: cross-arch build + C unit + property
  suites) -- catches width/endian/atomics bugs.  Also re-verified on a
  native RISC-V host (rv, 2026-07, full make check passes).
- illumos (SunOS 5.11, UltraSPARC v9 / sparcv9 big-endian, gcc, event
  ports): re-verified against the tree (2026-07 host was unreachable
  this round; last full gmake check passed 2026-07, including the
  property suites on big-endian SPARC, OpenSSL 3, and the native
  event-port file-AIO path (SIGEV_PORT -> PORT_SOURCE_AIO) incl.
  /aio/roundtrip).  NOT in per-commit CI -- deliberately: there is no
  GitHub illumos runner, and running OmniOS/OpenIndiana in a nested
  QEMU VM on the Linux runner is slow and flaky enough that it is not
  worth the per-commit cost (unlike FreeBSD's mature vmactions VM or
  RISC-V's fast qemu-user).  illumos stays a periodic manual
  re-verification (an x86_64 illumos-in-CI experiment is a possible
  future item, but not "easy").
- Windows: the IOCP runtime (AFD socket poll, cross-thread wakeup,
  file AIO) was RUNTIME-verified on a Windows host with MinGW (2026-06
  -- see "IOCP backend status" below; three bugs found and fixed).
  Per-commit Windows CI remains an MSVC xtc.lib + smoke build.
- AIX (pollset): compiles, code-reviewed, no test host.

## RESOLVED (partial): native stack backtrace beyond execinfo

**Status:** real backends added, and the Windows one has run on a
Windows host; the libunwind path has still only been forced on glibc.

**Previous issue:** `src/os/os_backtrace.c` had only the execinfo backend
(glibc/macOS/BSD) and a no-op stub everywhere else, so musl and Windows
got an empty C backtrace in `xtc_dump` / the panic+crash handler.

**What changed this round:**
  - **libunwind backend** (`XTC_HAVE_LIBUNWIND`) for libc's lacking
    `<execinfo.h>` (notably musl): `__os_backtrace` walks the calling
    thread with `unw_step`; `__os_backtrace_emit` symbolizes best-effort
    with `dladdr` (`XTC_HAVE_DLADDR`) or prints raw addresses otherwise.
    Detected by `dist/configure.ac` (`--with-libunwind=auto|yes|no|PATH`,
    OPTIONAL); execinfo wins when both are present.
  - **DbgHelp backend** (`_WIN32`): `CaptureStackBackTrace` +
    `SymFromAddr`, linked with `-ldbghelp`.
  - New test `test/m12/test_backtrace.c` drives a 3-deep call chain,
    asserts >= 2 captured frames, and (on a symbolizing platform)
    requires at least one of its own frames to be named.

**Verified on this round's Linux glibc x86_64 host:**
  - execinfo path: full `make check` for m1/m12 green, `test_backtrace`
    green, the existing `test_dump` panic/crash path green.
  - libunwind+dladdr path: built by forcing `XTC_HAVE_LIBUNWIND` and
    linking the system libunwind; produced a REAL symbolized trace and
    passed `test_backtrace`.
  - libunwind addresses-only path (dladdr disabled): `test_backtrace`
    passes on frame count alone.
  - All three Unix variants compile `-Wall -Wextra -Wpedantic` clean.

**NOT runtime-verified (honest gaps):**
  - The libunwind path has not run on an actual musl host yet, only by
    forcing the backend on glibc.
  - Platforms with neither execinfo nor libunwind still get the honest
    no-op stub (`__os_backtrace_supported()` returns 0).

**Verified on Windows (2026-08, cloud Windows Server 2022, MSVC 2022):**
the DbgHelp path ran on the host.  `test/m12/test_backtrace_win.c`, a
plain exit-0/1 driver written for this (munit needs `<sys/wait.h>`),
captured 5 frames from a known call nest and `SymFromAddr` resolved a
function name in the symbolized output.  `m12/test_backtrace` itself is
in the `dist/build_msvc.bat` gate, which has been all-pass on every host
run since.

See `docs/guide/debugging.md` for the per-platform symbolization matrix.

## RESOLVED: xtc_slab SHARED_MEMORY mode cross-process support

**Status:** FIXED in this round.

**Previous issue:** The SHARED_MEMORY mode tests used MAP_PRIVATE | MAP_ANONYMOUS,
which is single-process memory, not actual shared memory.  Additionally, the
slab's shm_cursor was stored in per-process private memory, so two processes
with their own xtc_slab_t structs would each start carving chunks at offset 0,
causing collisions.

**Fix:** The cursor now lives in a 64-byte header at the start of the shared
region, using atomic CAS for coordination.  First attacher initializes the
header (magic=0x5854435F534C4142 "XTC_SLAB", version=1, cursor=64); subsequent
attachers verify magic and use the existing cursor.

**Verification:** New test file test/m11/test_slab_shm.c exercises real
cross-process sharing via fork(2) + POSIX shm_open:
  - test_shm_basic_fork: parent allocs, child reads+modifies via offset
  - test_shm_alloc_in_child: child allocs, parent reads via offset
  - test_shm_concurrent_alloc: 50 concurrent allocs from each process, no overlap
  - test_shm_size_too_small: XTC_E_RESOURCE when region < header+chunk
  - test_shm_resolve_invalid_offset: NULL on junk offsets

The previous misleading tests have been renamed to clarify their scope:
  - test_slab.c: test_shm_offset_resolve -> test_shm_offset_resolve_single_process
  - pbt_slab.c: prop_shm_offset_roundtrip -> prop_shm_offset_roundtrip_single_process

## RESOLVED: Windows fault containment (SEH) + fiber teardown double-free

**Status:** resolved.  `xtc_fault_guard_install` was a no-op on Windows;
it now installs a Vectored Exception Handler that contains a
fiber-attributable hardware fault by restoring the CONTEXT captured at
`xtc_proc_recovery_arm()` (via `EXCEPTION_CONTINUE_EXECUTION` -- no
stack unwinding, which is what makes it safe on a fiber stack; a
`longjmp` driven from a VEH reliably corrupted the CRT heap).
Runtime-verified on a Windows host (santorini, MinGW gcc) by a
dedicated driver: a proc arms recovery, registers resources, and takes
a real access violation -- the VEH contains it (exit 0), the recovery
resource registry releases the proc's fd + callback automatically, and
the monitor observes DOWN(reason).  A companion driver confirms the
ESCALATION half of the contract: a fault inside a critical section is
NOT contained -- the VEH returns EXCEPTION_CONTINUE_SEARCH and the
process dies with 0xC0000005 (EXCEPTION_ACCESS_VIOLATION), preserving
the PG critical-section PANIC semantics.
While wiring this up, a pre-existing Windows double-free was found and
fixed in `coro_winfiber.c` (the done branch destroyed the coro
eagerly *and* via the task cleanup at `loop_fini`), which had made any
loop+process tear down with heap corruption on Windows.

## Windows: `test_proc` (incl. `selective_receive`) -- RESOLVED, now GATED

**Status: RESOLVED (2026-09-09).**  The full munit `m8/test_proc` now
BUILDS AND RUNS under MSVC and is part of the `dist/build_msvc.bat`
hard gate: **18 of 18 cases pass, 1 skips** (`/fault_escalate` only,
which needs `fork()`).  `/selective_receive` -- the historically
suspect case -- passes.  Verified interactively on a cloud Windows
Server 2022 x86_64 host (16 vCPUs, MSVC 19.44.35228), not inferred
from CI.

The earlier note said "the full munit `test_proc` cannot build under
cl.exe (munit uses GCC-isms)" and treated the smoke test as the only
possible Windows guard.  That was WRONG on the cause: munit itself
builds fine (the `MUNIT_ARRAY_PARAM` VLA fix landed long ago).  What
actually blocked it was FOUR test-side portability defects, all fixed:

1. `#include <sys/wait.h>` at file scope, needed only by the one
   `fork()`-based case.  Now `_WIN32`-guarded, and that single case
   returns `MUNIT_SKIP` on Windows (its escalation half is covered by
   the SEH driver -- see "Windows fault containment (SEH)" above).
2. THREE hand-rolled `__attribute__((packed))` mirror structs for the
   DOWN / EXIT signal layouts.  The tree already has the portable
   `XTC_PACK_PUSH` / `XTC_PACKED` / `XTC_PACK_POP` trio for exactly
   this (MSVC needs `#pragma pack`, which an attribute cannot express);
   the test now uses it.
3. `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` in `/recv_inf_parks` (the
   "a parked proc burns no CPU" proof).  Windows DOES have a clean
   equivalent -- `GetProcessTimes` (kernel+user) -- so the case now
   runs on Windows instead of being written off as unportable.  It is
   worth more there than elsewhere: the IOCP backend's 8 ms AFD repoll
   sweep is exactly the kind of thing a regression could turn into a
   spin, and this case would catch it.
4. An LLP64 truncation: `8L * 1024 * 1024 * 1024` overflows a 32-bit
   MSVC `long` (`C4307`).  Now `8LL`.  Same class as the documented
   `test_blocking` `_Atomic long` bug.

Two REAL bugs were found by getting the test to run -- one in the
library, one in the test harness.  Both are documented next.

## Windows: contained-fault DOWN reason was a raw `EXCEPTION_*` code (LIBRARY BUG, FIXED)

**Status: FIXED (2026-09-09).**  Found by running `m8/test_proc` on a
real Windows host for the first time: `/fault_early_contain` asserted
`s.reason == 11` against an actual value of `-1073741819`.

**Root cause:** the SEH vectored handler (`__xtc_veh` in
`src/ptc/proc.c`) stored the raw Win32 exception code into
`p->fault_sig`:

```c
p->fault_sig = (int)code;       /* EXCEPTION_ACCESS_VIOLATION */
```

`EXCEPTION_ACCESS_VIOLATION` is `0xC0000005`, i.e. `-1073741819` as a
signed `int`.  That value became the proc's `exit_reason` and was
delivered to every monitor as the DOWN `reason`.  It broke three
documented promises at once (`src/inc/xtc_proc.h`): the reason is
specified to be a POSITIVE signal number ("e.g. 11 for SIGSEGV"), to
sit inside 1..255, and to be distinguishable from `XTC_DOWN_NOPROC`
(`-100000`) precisely so a supervisor can tell a contained fault from
"target already gone".  A negative, out-of-range, platform-specific
value satisfies none of them -- so a supervisor written to the
documented contract misclassified every contained Windows fault.

**Fix:** a `__xtc_veh_code_to_signo()` mapping applied where the code
is recorded, so Windows reports the same signal numbers POSIX does:
access violation / misalignment / in-page error -> `SIGSEGV`, the two
divide-by-zero codes -> `SIGFPE`, illegal / privileged instruction ->
`SIGILL`.  (`SIGBUS` does not exist on Windows, hence misalignment
folding into `SIGSEGV`, which is what a POSIX kernel reports for the
same fault on the architectures libxtc targets.)

**Evidence:** `/m8/proc/fault_early_contain` went from FAIL
(`-1073741819`) to OK (reason 11) on the host; `/fault_contain` and
`/recovery_registry` (whose reasons flow through the same field) pass;
the POSIX path is untouched (19 of 19 on Linux; the change is inside
`#if defined(_WIN32)`).

## Windows: `close(fd) == -1` as a "was it closed?" probe is FATAL (TEST-HARNESS BUG, FIXED)

**Status: FIXED (2026-09-09).**  `/m8/proc/recovery_registry` did not
merely fail on Windows -- it killed the whole test binary with
`0xC0000409` (`STATUS_STACK_BUFFER_OVERRUN`), so no later case ran.

**Root cause: the TEST, not the library.**  The library closed the
tracked fd correctly; the test proved it had, with the POSIX idiom

```c
munit_assert_int(close(g_rec.fd), ==, -1);   /* expect EBADF */
```

On Windows the MSVC CRT's `_close()` on an unused descriptor invokes
the *invalid-parameter handler*, whose default action is
`__fastfail(FAST_FAIL_INVALID_ARG)`: the process dies immediately and
no assertion is ever evaluated.  Isolated with a 15-line standalone
program (no libxtc linked): a bare double `close()` aborts with
`0xC0000409` every time.  `_get_osfhandle()` on a closed fd was
measured to be JUST AS FATAL, so it is not a safe alternative.

**Fix:** `test/include/fd_probe_compat.h` provides
`xtc_test_fd_is_closed(fd)` -- on POSIX a plain `close(fd) == -1`, on
Windows the same `_close()` bracketed by a no-op thread-local
invalid-parameter handler (`_set_thread_local_invalid_parameter_handler`
with a REAL no-op function; passing `NULL` restores the fatal default),
which was measured to make the CRT return `-1`/`EBADF` exactly as POSIX
does.  A general Windows test hazard, so it lives in `test/include/`
rather than inside one test.

## Windows: `tnt/test_tnt` all-zero counters -- NOT A BUG; the module is compiled out

**Status: RESOLVED as a DOCUMENTATION ERROR (2026-09-09).**  The
previous entry called this "a real cross-shard-wake bug still under
investigation... likely the self-wake pipe's interaction with the IOCP
readiness model."  That diagnosis was wrong in the strongest possible
way: **there is no tnt code on Windows to have a bug in.**

`src/orc/tnt.c` is wrapped in `#if !defined(_WIN32)`; the Windows half
of the file (from the `#else`) is nothing but `XTC_E_NOSYS` stubs, with
the in-source comment "tnt is a POSIX feature (raw socket I/O in the
couriers)".  There is no self-wake pipe, no shard scheduler, and no
cross-shard sender in a Windows build.

**Verified, not reasoned:** a standalone probe on the Windows host
prints `xtc_tnt_start rc=-3` (`XTC_E_NOSYS`).  The all-zero counters
were the arithmetic consequence of a runtime that was never compiled
in -- exactly what a NOSYS stub is supposed to produce.

Two further corrections to the record:

* `test_tnt` had ALREADY grown a `rc == XTC_E_NOSYS -> return 77`
  (SKIP) branch in commit `e41f128` (2026-08-03), so the "all-zero
  counters" symptom the entry described was already gone before this
  investigation; the entry had simply gone stale.
* But that branch was UNREACHABLE on Windows, because a later commit
  (`53e6ea1`, 2026-09-05) added `#include <sys/socket.h>` at file
  scope for the socketpair-staged echo scenario -- so `test_tnt` did
  not even COMPILE under MSVC (`C1083: Cannot open include file:
  'sys/socket.h'`) and the SKIP could never be reported.

**Fix:** the POSIX-only body of `test_tnt.c` is now `_WIN32`-guarded as
a whole, with a small Windows `main()` that prints the SKIP and returns
77.  Deciding it at COMPILE time is what lets `test_tnt` join the MSVC
gate at all: the Windows translation unit never references
`<sys/socket.h>`, so it builds, and it reports its status honestly
instead of failing to compile.  `tnt/test_tnt` is now IN
`dist/build_msvc.bat` (as a standalone, non-munit driver -- it has its
own `main()` and no `munit.c`) and reports SKIP.  On Linux it is
unchanged and still passes the full scenario.

## IOCP backend status (Windows)

**Current status: the Windows IOCP backend is runtime-verified.**  Every
part of it has executed on a real Windows host: the AFD socket poll and
its level-triggered re-arm, the cancel and registration lifetime under
churn, the cross-thread `PostQueuedCompletionStatus` wakeup and its
coalescing, the native file AIO reaped from the completion port, and the
AFD repoll sweep's idle cost.  The `dist/build_msvc.bat` munit subset is
a hard gate (all-pass, 0 warnings under `/WX`) and runs on a Windows
host by hand; per-commit CI builds `xtc.lib` plus the smoke test.  One
open platform defect remains, and it is the AFD driver's, not libxtc's:
an asynchronous AFD poll never completes on a later readiness, which
item 4 below works around and measures.

The verification runs behind that, newest first:

* 2026-11-26, santorini, MSVC native ARM64 and emulated x64, as part of
  the 2.1.8 qualification: the gate green on each, rc 0, 101 passed, 0
  failed, 1 skipped (`tnt/test_tnt`, POSIX-only by construction).
* 2026-09-09, cloud Windows Server 2022 x86-64, MSVC 19.44: the full
  munit `m8/test_proc` runs on the host, 18 of 18 cases passing and 1
  skipping (`/fault_escalate`, which needs `fork()`), including the
  historically suspect `/selective_receive`.  This run found the eighth
  real Windows bug (a contained fault's DOWN reason carried a raw
  `EXCEPTION_*` code).
* 2026-08, cloud Windows Server 2022 VM, 8 vCPUs, MSVC 2022 Build Tools:
  the four IOCP-runtime smoke scenarios all pass on real Windows, which
  is the run that closed the round-2 "not yet executed on Windows"
  gap.  Native IOCP file AIO (8 overlapped pwrite/pread at distinct
  offsets reaped from the port), cross-thread wakeup (256 foreign
  `xtc_send` coalesced through `PostQueuedCompletionStatus`), loopback
  socket echo through the AFD poll with its level-triggered re-arm, and
  the AFD repoll sweep at 256 idle pending sockets (batched, not one
  syscall per socket).  The DbgHelp backtrace backend was
  runtime-verified in the same run (`test/m12/test_backtrace_win.c`: 5
  frames captured, `SymFromAddr` resolved a known function name).
* 2026-07, cloud Windows Server 2022, full MSVC test-surface sweep:
  every `TESTS_C` test built and run individually, and the gate grew
  from a curated 16 tests to the all-pass hard gate it is now.  Seven
  real bugs were found and fixed across two sessions, three of them in
  the IOCP work below and four in the sweep (the poll timeout, the
  pthread return value, thread affinity, and the slab mmap zero-fill);
  the one then-remaining item (`tnt/test_tnt`) turned out not to be a
  bug at all, since `xtc_tnt` is compiled out on Windows (see the tnt
  entry above).
* 2026-07, the same host: the loopback-socket connect/accept/echo over
  the AFD poll path (`smoke_sock_server` / `smoke_sock_client`), a SKIP
  through v1.20.1, passes.  Verified across 5 or more consecutive smoke
  runs, an ASan build (7 of 8 runs clean; the eighth hits the unrelated
  pre-existing flake documented below), and a CPU-scale test at 1,000,
  2,000, 5,000 and 10,000 idle pending sockets (0.00% measured CPU at
  every size).  It is a workaround, not a root-cause fix in the AFD
  driver: see item 4.
* 2026-06, a Windows host with MinGW: the first runtime verification of
  the IOCP runtime (AFD socket poll, cross-thread wakeup, file AIO),
  which found and fixed the first three bugs below.

The four bugs the 2026-07 IOCP round found, and what each fix was:
1. FIXED -- the AFD poll IOCTL code was wrong.  It was built as
   CTL_CODE(0x12, 9, METHOD_BUFFERED, FILE_ANY_ACCESS) = 0x00120024;
   the AFD driver rejected every poll with STATUS_INVALID_DEVICE_REQUEST
   (0xC0000010).  The value the kernel accepts is the wepoll/libuv
   literal 0x00012024.  After the fix NtDeviceIoControlFile returns
   STATUS_SUCCESS/PENDING.
2. FIXED -- a stale-GetLastError loop-killer.  On an empty 0 ms poll,
   GetQueuedCompletionStatusEx returns FALSE with n_done == 0 but
   GetLastError can carry a STALE code (e.g. ERROR_ALREADY_EXISTS 183)
   rather than WAIT_TIMEOUT, so xtc_io_poll wrongly returned
   XTC_E_INTERNAL and killed the loop.  Now treats n_done == 0 as the
   benign timeout it is.
3. FIXED -- synchronous AFD completions.  When the fd is already ready
   the poll IOCTL returns STATUS_SUCCESS and does NOT queue a port
   completion, so accept-ready / connect-complete were never reaped.
   The arm now posts a self-completion for the synchronous case; a
   reg->pending guard makes a duplicate a no-op.  Accept and connect
   readiness now flow (verified: the server accepts, the client
   connects + sends).
4. WORKED AROUND (2026-07-13) -- the ASYNC (STATUS_PENDING) AFD poll
   does not complete when the socket LATER becomes ready.  Root cause
   confirmed with a standalone reproducer that has NO libxtc code in
   it: a ~150-line program opens \Device\Afd directly, arms one async
   IOCTL_AFD_POLL for AFD_POLL_RECEIVE on a not-yet-readable accepted
   socket, sends from the client, and waits on the port -- the poll
   returns STATUS_PENDING and NEVER completes, even though the socket
   is genuinely readable afterward.  A follow-up experiment proved AFD
   CAN always answer with CURRENT readiness synchronously (arming a
   poll on a socket that already has data waiting returns
   STATUS_SUCCESS with the correct event bits, reliably, every time)
   but never notifies of a FUTURE readiness change through this
   driver/version's \Device\Afd handle.  Cancelling a stuck pending
   poll does not help either: NtCancelIoFileEx finalizes the IRP's
   IOSB in-process (STATUS_CANCELLED) but, like every other
   synchronous AFD outcome on this driver, does not post a port
   completion.  This rules out libxtc's IOCP reap loop, registration
   lifetime, base-handle resolution (SIO_BSP_HANDLE_POLL resolves
   correctly and identically every time), and the IOSB/OVERLAPPED
   aliasing as causes -- the defect is in the AFD driver's future-edge
   tracking for this handle, upstream of anything libxtc controls.

   The workaround (`__xtc_iocp_repoll_sweep` in src/io/io_iocp.c):
   xtc_io_poll periodically re-checks every PENDING registration older
   than XTC_IOCP_REPOLL_NS (8 ms) with a single BATCHED, zero-timeout,
   throwaway AFD poll covering up to 64 overdue sockets per syscall
   (confirmed by direct experiment: a second, independent poll on a
   socket that already has its own long-pending poll outstanding does
   not disturb it, and Timeout=0 always resolves synchronously with
   the true current state).  Only the sockets the probe actually
   flags ready are canceled and re-armed on their real registration
   OVERLAPPED, which self-posts through the existing synchronous-arm
   path.  A first per-socket (not batched) version of this workaround
   measured 50%, 90%, and 98% CPU with 1,000, 2,000, and 5,000 idle
   pending sockets respectively (one cancel+rearm syscall pair per
   socket per interval, regardless of readiness); the batched redesign
   measured 0.00% CPU at 1,000/2,000/5,000/10,000 idle pending sockets
   (one cheap syscall per up-to-64 sockets when nothing is ready).

   Latency caveat (measured, not theoretical): GetQueuedCompletionStatusEx's
   millisecond timeout is quantized to the process's current Windows
   timer resolution, which defaults to ~15.6 ms (the classic 64 Hz
   system tick) unless something has raised it.  On the cloud host used
   for this work the observed worst-case echo latency was ~15.6 ms
   regardless of the 8 ms constant; calling timeBeginPeriod(1) (from
   ANY process on the system, not necessarily this one) measured
   ~3-5 ms instead.  libxtc does not call timeBeginPeriod itself -- it
   would raise the SYSTEM's timer resolution for as long as this
   process runs, a global side effect this project does not impose on
   an embedder's behalf (the same reasoning as not pinning threads to
   cores).  An application that wants tighter Windows socket-readiness
   latency than the default tick can call timeBeginPeriod(1) itself.

   This is a workaround, not a fix to the AFD driver's own behavior --
   if a future Windows version or driver starts posting the completion
   correctly, the sweep still works (it only ever refreshes sockets
   that are ALREADY overdue; a socket whose real completion arrives
   promptly never reaches the sweep).  Full repro harness, the batching
   experiments, and the SSH recipe are recorded in
   .agent/AFD_ASYNC_COMPLETION_2026-07.md.

**Update (2026-07, full MSVC test-surface sweep, cloud Windows Server
2022):** the sweep in the history above found four more real bugs on the
host, besides the poll-timeout bug it shares with the IOCP round (the
per-test matrix is in docs/M_WINDOWS_MATRIX.md):

5. FIXED -- `xtc_io_poll` ignored its caller timeout across AFD repoll
   slices.  It capped the wait to the 8 ms sweep interval and returned
   after a SINGLE GetQueuedCompletionStatusEx slice, so a poll armed
   while the socket was not yet readable (bug 4 above) returned XTC_OK
   with zero events even though the caller asked to block up to
   timeout_ns and data had since arrived.  `test/m2/test_io_events`
   E1/E3/E5 (readable/HUP/many-ready) caught it: writable fired (socket
   immediately writable) but readable never did.  Fix: a
   deadline-bounded loop that sweeps + re-arms between 8 ms slices
   until an event/wakeup is emitted or the caller's real deadline
   elapses (src/io/io_iocp.c).
6. FIXED -- the pthread compat shim discarded the thread return value
   (`m1/test_thread` T1/T2); see docs/M_WINDOWS_MATRIX.md.
7. FIXED -- `__os_thread_set_affinity` was XTC_E_NOSYS on Windows
   (`m1/test_cpu`); now SetThreadAffinityMask.
8. FIXED -- test_slab's Windows mmap shim used malloc, not calloc, so
   the shm slab version-check tripped on a reused heap block
   (`m11/test_slab` shm_reclaim); plus test_blocking stored a 64-bit
   clock in `_Atomic long` (LLP64 truncation).

## MSVC ASan: pre-existing, rare thread-startup flake (not the AFD workaround)

**Status:** KNOWN FLAKE, pre-existing, unrelated to any libxtc code.
While validating the AFD workaround above under an MSVC
`/fsanitize=address` build (2026-07-13, cloud Windows Server 2022), the
smoke test's overall pass rate was 7/8 clean runs; the 1/8 failure
reproduces identically with EVERY libxtc change reverted (confirmed by
building and running the unmodified pre-workaround baseline the same
number of times, which flaked at the same ~1-in-6-to-8 rate with the
identical signature):

```
AddressSanitizer: stack-buffer-overflow ... WRITE of size 360
    #0 _asan_wrap_memset (clang_rt.asan_dynamic-x86_64.dll)
    #1 RtlInitializeResource+0x759 (ntdll.dll)
    #2 BaseThreadInitThunk+0xf (KERNEL32.DLL)
    #3 RtlUserThreadStart+0x2a (ntdll.dll)
```

The fault is inside `RtlInitializeResource`, called from a brand-new
OS thread's startup (`BaseThreadInitThunk` -> `RtlUserThreadStart`),
before any libxtc code on that thread runs -- ASan's own
`__asan_handle_no_return`/stack-switch interposition on Windows
fibers/threads is a documented rough edge
(https://github.com/google/sanitizers/issues/189, which the smoke
test's own "ASan is ignoring requested __asan_handle_no_return"
warning already references).  Always occurs, when it occurs, AFTER the
loopback socket echo check has already printed `ok` -- it is a
teardown/thread-creation-path artifact, not a data-path bug.  Non-ASan
MSVC builds (the `/WX` zero-warning gate) and the plain smoke run never
exhibit it.  Tracked as a documented flake, not a release blocker;
re-running the smoke binary passes.

### Round 2 (the current source): native completion port + AFD poll

`src/io/io_iocp.c` was rewritten from the round-1 readiness emulation
to a native completion-port design (details in
`docs/M_WINDOWS_MATRIX.md`):

  - `CreateIoCompletionPort` + `GetQueuedCompletionStatusEx` is the
    only wait primitive; the round-1 64-handle
    `WaitForMultipleObjects` cap is GONE.
  - Socket readiness uses the AFD poll fast path (`\Device\Afd` +
    `IOCTL_AFD_POLL` via `NtDeviceIoControlFile`), re-armed per
    completion (level-triggered).  This is the wepoll/libuv design.
  - Wakeup is `PostQueuedCompletionStatus`; file AIO is overlapped
    `ReadFile`/`WriteFile` reaped from the same port (no hEvent).
  - OVERLAPPED-ownership rule enforced: the kernel owns an OVERLAPPED
    from request-accept to completion-dequeue; deregister cancels with
    `NtCancelIoFileEx` and defers the free to the reap; registration
    nodes have stable heap addresses so the kernel-held back-pointer
    never dangles.  `dist/configure.ac` adds `-lntdll`;
    `dist/build_msvc.bat` links `ntdll.lib`.

The rewrite also cross-compiles clean with mingw-w64 gcc 14.3.0
`-std=c11 -Wall -Wextra`, links into a PE32+ binary against `-lntdll
-lws2_32`, and leaves the Linux build untouched (`io_iocp.c` is
`XTC_IO_BACKEND_IOCP`-only, an empty translation unit on Linux).

Its own runtime verification arrived in the 2026-08 run in the history
above, which is also where `test_proc`'s `/selective_receive` stopped
being a suspected wakeup-ordering flake: the case passes on the host
(2026-09) and is in the gate.  `test/msvc/smoke.c`'s four IOCP-runtime
scenarios are the Windows regression guard for the design:

  - `smoke_aio_proc`: a single overlapped pwrite+pread round-trip at
    offset 0, the file-AIO port round-trip.
  - `smoke_aio_multi_proc`: several positioned overlapped pwrite/pread
    ops at distinct offsets in one loop run, so more than one AIO
    completion is reaped from the port per run (the reap loop, not just
    a single completion).
  - `smoke_xt_worker` + `smoke_xt_sender`: a foreign OS thread bursts
    `xtc_send` at a batch of parked worker procs, exercising the
    cross-thread `PostQueuedCompletionStatus` wakeup and its coalescing
    (`__xtc_io_iocp_wakeup_post`); the loop must reap every delivery and
    return once all workers exit.
  - `smoke_sock_server` + `smoke_sock_client`: a 127.0.0.1
    connect/accept/echo driven entirely by `xtc_proc_wait_fd` on the
    raw Winsock socket fds, which is the AFD poll fast path and its
    level-triggered re-arm (WRITABLE for connect completion, READABLE
    for accept, then READABLE and WRITABLE for the echo).  Send and recv
    are raw Winsock in the test so its error handling does not depend on
    any errno mapping in the library net helpers; if a listen port
    cannot be bound on the runner the scenario SKIPS rather than fails.

### Round 1 (historical): WSAEventSelect emulation, SUPERSEDED

The round-1 backend (WSAEventSelect + WaitForMultipleObjects,
hard-capped at 64 handles, about 60% of native IOCP throughput) passed
the full suite on the reference Windows toolchain (MinGW64: 233 of 233).
Those results describe the superseded source, not the round-2 rewrite
above; they are retained here as the baseline the round-2 code had to
re-establish, which it has.  Round-1 notes that still stand:

  - **Clang64 POSIX-only test ports.**  `test_net_udp` used a bare
    `nanosleep` (absent in the Clang64/MinGW runtime) -- now portable
    (a `test_msleep` shim).  `test_proc_wait_fd` still uses `pipe(2)` +
    `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)` + pthreads; porting it to
    the socket-pipe compat is straightforward but must be verified on
    the host before landing (an unverifiable Windows edit risks a
    silent Linux regression), so it is deferred to a santorini pass.

**Native file AIO (mechanism):** `xtc_io_aio_submit` issues overlapped
`ReadFile`/`WriteFile`; `fsync`/`fdatasync` have no async form on
Windows (FlushFileBuffers is synchronous) and are offloaded.  Round 1
joined the OVERLAPPED.hEvent to the WaitForMultipleObjects set and was
verified on santorini under VS2022 (17) and VS2026 (18) by the smoke
test (an overlapped pwrite+pread round-trip).  Round 2 instead reaps
the AIO completion from the port (no hEvent), which the 2026-08 run
verified with 8 overlapped operations at distinct offsets.

Driving the santorini host non-interactively from CI/automation is not
yet wired (it is configured for an interactive PowerShell session); the
Windows matrix is run by hand via `dist/santorini-matrix.sh`.

## Async file I/O: backend coverage

`xtc_aio_pread/pwrite/fsync/fdatasync` present one portable API; the
native completion mechanism is per backend, with a blocking-pool
offload everywhere else (always correct, just thread-backed).  Native
completion is implemented and validated on:

  - **io_uring** (Linux): `IORING_OP_READ/WRITE/FSYNC`, reaped from the
    CQE ring.  CI `build-and-test` + ASan/UBSan.
  - **IOCP** (Windows): overlapped `ReadFile`/`WriteFile` reaped from
    the completion port; fsync offloaded.  santorini smoke test.
  - **kqueue** (FreeBSD, macOS): POSIX AIO (`aio_read`/`aio_write`/
    `aio_fsync`) with `SIGEV_KEVENT` -> `EVFILT_AIO`.  CI `macos` job
    compiles and runs `test_aio` against it (green).

  - **illumos / Solaris event ports** (SunOS 5.11): POSIX AIO
    (`aio_read`/`aio_write`/`aio_fsync`) with `SIGEV_PORT` posting the
    completion as a `PORT_SOURCE_AIO` event on the loop's existing event
    port, reaped in the `port_getn` drain (`aio_return` -> publish
    `a->res` -> wake `a->tag`).  Implemented in `src/io/io_solaris.c`
    (`xtc_io_aio_submit` + `struct sol_aio`); RUNTIME-verified on the
    illumos/OpenIndiana host (sun) -- full `gmake check` passes,
    including the native `/aio/roundtrip` case.

Still offloaded to the blocking pool (native AIO is a follow-up with
platform-specific completion plumbing -- they are DIFFERENT mechanisms,
not one shared path):

  - **epoll / poll / select** (Linux without io_uring, generic POSIX):
    would need POSIX AIO with `SIGEV_SIGNAL` delivered to a self-pipe /
    signalfd the loop already watches (epoll has no AIO filter).  A new
    shared `io_posixaio.c` submodule.
  - **AIX**: AIX `aio_*` (or the legacy LIO interface).

The offload fallback makes "write storage code once as if AIO is always
available" hold on all of these today; the follow-ups only remove the
thread hop.

**Decision (updated 2026-07): illumos native AIO is now DONE and
verified; epoll/poll/select and AIX stay offload-backed deliberately.**
Assessment of the remaining targets:
- Linux without io_uring (epoll/poll/select): the only ZERO-THREAD
  clean form is libaio (io_submit + an eventfd via IOCB_FLAG_RESFD),
  which adds a dependency; POSIX AIO with SIGEV_SIGNAL is
  signal-safety-hazardous and SIGEV_THREAD reintroduces the very thread
  hop this would remove.  On Linux the zero-thread answer already exists
  and is native: io_uring.  So this target has near-zero value.
- illumos event ports (SIGEV_PORT -> PORT_SOURCE_AIO on the existing
  port): DONE.  It was implemented WITH the illumos host in the loop
  (the bring-up did surface an EINVAL from a stack-local port_notify_t;
  fixed by heap-allocating the notify+aiocb in struct sol_aio so they
  outlive the async call) and now passes the full suite on sun.
- AIX aio_*: no test host at all; remains offload-backed.
The offload path is CORRECT and COMPLETE on the still-offloaded targets
(native AIO is a pure performance optimisation that removes a thread
hop, not a correctness gap).

## Portable block-device I/O layer -- DONE (v1.4.0)

Implemented as xtc_bdev (src/io/io_bdev.c, xtc_bdev.h): open a raw
device / partition (or a regular file), query logical+physical sector
size and capacity via the native per-OS ioctl (BLKSSZGET/BLKGETSIZE64,
DIOCGSECTORSIZE/DIOCGMEDIASIZE, DKIOCGMEDIAINFO, the Windows drive
geometry IOCTL) with a fstat fallback, aligned pread/pwrite through the
xtc_aio path, and flush via xtc_aio_fsync.  See xtc_bdev(3).

## test_alloc M7 -- NOW ENABLED on Windows (the skip was stale)

**Status: RESOLVED (2026-09-09); the documented reason was STALE.**  The
previous entry read: "intentional -- `_aligned_malloc` returns memory
that requires `_aligned_free`, not plain `free`.  The hook surface uses
a single free path.  Keeping the M7 case Windows-skipped is correct."

That premise stopped being true when commit `d10c257` ("os/alloc: fix
UBSan misalignment on cache-line-aligned allocations") gave the
allocator vtable a MATCHED `aligned()` / `aligned_free()` PAIR.  There
is no longer a single free path: `__os_aligned_free()` exists, routes to
`_aligned_free` on Windows and `free` elsewhere, and `src/inc/os_alloc.h`
documents the two as a pair that MUST be used together.  The AGENTS.md
over-aligned-allocation rule depends on that pair existing.

What actually kept M7 unrunnable on Windows was that the TEST released
with the WRONG half -- `__os_free(q)` on memory from
`__os_aligned_alloc()`, which is exactly the mismatched-free bug the
pair exists to prevent and which would corrupt the heap on Windows.  So
the skip was masking a defect IN THE TEST, and the case as written could
never have been simply un-skipped.

**Fix:** M7 releases with `__os_aligned_free()` (the documented pair)
and runs on every platform.  It also gained the case the AGENTS.md rule
actually cares about -- an `XTC_CACHE_LINE` alignment stricter than
`max_align_t` -- plus an `aligned_free(NULL)` no-op check.

**Evidence:** `/m1/alloc/M7_aligned` OK on the Windows host (test_alloc
8 of 8, 0 skipped -- was 7 + 1 skip) and still OK on Linux (8 of 8).

## Windows multi-core scalability: datapoint RE-MEASURED, curve reproduces

**Re-measurement (2026-09-09):** re-run on the same instance shape as
the original datapoint (cloud x86_64 Windows Server 2022, 16
vCPU, MSVC 2022, IOCP backend) with the same `per_loop=30000`, so it is
a like-for-like comparison -- on a newer source tree (v1.43.0):

| loops | 2026-07 (below) | 2026-09 run 1 | 2026-09 run 2 |
|------:|----------------:|--------------:|--------------:|
|     1 |            77 K |          55 K |             - |
|     2 |           102 K |          81 K |             - |
|     4 |     **127 K**   |   **121 K**   |   **124 K**   |
|     8 |            91 K |          97 K |         100 K |
|    16 |            82 K |          80 K |          90 K |

Every run: `spawn_ok == done`, `fail = 0`.  **The documented shape
holds** -- spawn throughput peaks at 4 loops and regresses past it --
and the peak reproduces within ~5%.  The 1- and 2-loop numbers came in
lower than 2026-07 and the 8/16-loop numbers slightly higher, which
narrows the peak-to-tail ratio without changing the finding; repeated
runs at the top three points show a several-percent run-to-run spread,
so the small deltas are not worth attributing to any source change.
The 2026-07 conclusion (the ceiling is cross-loop work-steal cache
thrash + OS thread placement, NOT the slab allocator) stands unmodified.

**Status:** MEASURED on cloud x86_64 Windows Server 2022 (16
vCPU, MSVC 2022, IOCP backend) via bench/bench_win_scale.c -- a
portable spawn-throughput probe buildable under cl.exe (public xtc_*
API + xtc_clock_mono only, no POSIX headers).  The Win32-fiber
substrate corruption blocker is fixed (above), so these numbers are on
a sound runtime.

Spawn throughput (spawn + immediate-exit child, per-loop drivers,
per_loop=30000, all runs done==total, fail=0):

    loops= 1   77 K spawns/s
    loops= 2  102 K spawns/s
    loops= 4  127 K spawns/s   <- peak
    loops= 8   91 K spawns/s
    loops=16   82 K spawns/s

Two honest findings:

1. **Spawn throughput peaks at 4 loops and regresses past it** (as
   measured).  This is NOT the slab allocator: the FlsAlloc fiber-local
   magazine (below) is validated engaging (a slab alloc/free microbench
   on the MSVC host shows fast=2,000,000 slow=256 -- every op hits the
   fast path -- at 26.3 M ops/s), and re-measuring the spawn curve WITH
   the magazine active gives the SAME shape (74K->129K peak at 4 loops
   ->83K at 16).  So the spawn bottleneck past 4 loops is cross-loop
   work-steal cache thrash + OS thread placement (the same NUMA/steal
   placement characteristic documented for the Linux reuse benchmark),
   not allocation.  All runs correct (spawn_ok==done, fail=0).
   The slab magazine is now FlsAlloc-backed on Windows and VALIDATED on
   an MSVC host (Windows Server 2022, 16 vCPUs): FlsAlloc/
   FlsGetValue/FlsSetValue give each fiber its own tls_mag array that
   correctly follows the fiber across SwitchToFiber, unlike the
   __declspec(thread) static TLS (the original corruption cause); the
   FlsAlloc callback frees it on fiber exit.  The MSVC smoke
   (slab round-trip + the xtc_xproc DOWN-reason=42 path, which drives
   __mon_alloc through the slab on a fiber) passes with no crash/hang.

2. **A high-volume ceiling was found AND fixed.**  At per_loop=50000 x
   16 loops (800 K short-lived procs) only ~422 K children ran
   (deterministic), because every accumulated Win32 fiber COMMITTED its
   full 64 KiB working stack, exhausting the process commit charge
   (~27 GiB on a 30 GiB box).  The fibers accumulated because the Win32
   substrate, alone among the three, does not release a finished coro's
   stack early: `coro_winfiber.c`'s DONE path marks the task for reclaim
   but destroys nothing itself, since a Win32 fiber's stack and its
   `DeleteFiber` belong to the task cleanup that runs at `loop_fini`
   (destroying both places double-freed the fiber).  On the fcontext and
   ucontext substrates `__xtc_coro_step` calls `__coro_release_stack` on
   the spot, so a finished coroutine's two mappings go back to the
   thread's stack pool at once and only its task and coro structs wait
   for the loop.  Fixed in coro_winfiber.c: CreateFiberEx now commits
   only a
   small initial 16 KiB and lets the OS grow the stack up to a >= 1 MiB
   reserve, so the commit charge is proportional to actual stack use;
   800 K x 16 loops now completes done==total.  Giving Windows the early
   release the other two substrates have would still be an improvement,
   and it needs the fiber's lifetime moved off the task cleanup first.

A Seastar/Tokio comparison on Windows is now UNBLOCKED but not yet run:
it wants (a) the FlsAlloc magazine so the fast path is measured, and
(b) message-throughput + tasks/sec workloads added to
bench_win_scale.c.  POSIX scalability was measured at scale (cloud Phase
B, 192 vCPU); the Windows curve above is the first cross-platform
datapoint.

## xtc_xproc end-to-end spawn+monitor on Windows -- RESOLVED

**Status:** RESOLVED (2026-07, cloud x86_64 Windows Server 2022 + MSVC
2022).  The full cross-process path now works end to end on Windows:
CreateProcess re-exec + `--xtc-xproc-child` sentinel + loopback-TCP
control connect (nonce) + dedicated reader thread + shadow-proc monitor
+ exit-latch loop wakeup deliver a normal DOWN with the child's exit
reason.  The MSVC smoke test `xtc_xproc: re-exec child
spawn+send+monitor, DOWN reason=42` is now a HARD GATE (was a SKIP);
40/40 non-ASan runs pass and 3/3 MSVC-ASan runs are clean.

Two substrate bugs were the blocker (both fixed), found via MSVC
AddressSanitizer on the box:

1. **coro_winfiber.c fiber stack was undersized.**  `CreateFiberEx` was
   called with `dwStackCommitSize == dwStackReserveSize == 64 KiB`,
   leaving zero growth headroom.  A proc's exit teardown
   (`__proc_entry -> __notify_links_and_monitors -> xtc_send -> slab`)
   plus a Win32 API callback (a ~360-byte ntdll memset seen under ASan)
   overflowed the fiber stack and corrupted adjacent memory (the
   near-NULL slab-pointer AV).  Fix: reserve generously (>= 1 MiB, or
   16x the committed working size) so the OS grows the stack normally,
   committing only the requested size.

2. **The slab per-thread magazine used `__declspec(thread)` (static
   TLS), which is unsafe under Win32 fibers.**  The compiler may cache
   the static-TLS base across a `SwitchToFiber`, so a magazine pointer
   handed to `xtc_slab_alloc` dereferenced a stale TLS block on a
   resumed fiber -- traced to a hang/corruption at
   `mag->slots[--mag->n]` inside `__mon_alloc` (the monitor entry
   allocation), which is exactly the path xtc_xmonitor drives.  Fix:
   `__tls_mag_for` returns NULL on Windows, so every alloc/free takes
   the locked slow path (touches no `__declspec(thread)` state, correct
   on a fiber).  Performance-only tradeoff -- a fiber-local-storage
   (FlsAlloc) magazine is a later optimization; Windows is not the
   throughput target yet.

POSIX xtc_xproc (fork/waitpid) and the fcontext/ucontext substrates are
unchanged.  The reader-thread control channel and the io_wakeup
exit-callback (which fixed the earlier proc-table-SRWLock deadlock) are
kept.

## Fiber-switch sanitizer annotations enable detect_stack_use_after_return=1

**Status:** SHIPPED (v1.13.0 for ASan; TSan fiber-identity added
v1.17.0).  The fcontext and ucontext coro substrates annotate every
user-space stack switch for the sanitizers, using the CORRECT,
mutually-exclusive API for each:
  - **ASan/LSan** (`XTC_FIBER_SWITCH_ANNOTATE`, `__SANITIZE_ADDRESS__` /
    `__has_feature(address_sanitizer)`): the stack-switch API
    `__sanitizer_start_switch_fiber` / `__sanitizer_finish_switch_fiber`
    around every switch, so ASan tracks the fiber stacks instead of
    mis-attributing stack memory.  The full fiber runtime
    (test_fctx/proc/async/svr/fsm) passes ASan with
    `detect_stack_use_after_return=1` on BOTH substrates.
  - **TSan** (`XTC_TSAN_FIBERS`, clang `__has_feature(thread_sanitizer)`
    only): the fiber-IDENTITY API -- `__tsan_create_fiber` at coro
    create, `__tsan_switch_to_fiber` at every switch (into a coro, and
    back to the once-captured scheduler fiber), `__tsan_destroy_fiber`
    at teardown -- so TSan carries per-fiber happens-before across
    cooperative switches instead of seeing one confused thread.  TSan
    does NOT provide `__sanitizer_*_switch_fiber`, so the two guards are
    mutually exclusive (TSan decided first; a TSan build emits ONLY the
    identity calls, an ASan build ONLY the stack-switch calls).  A full
    `clang -fsanitize=thread` libxtc build runs test_fctx/async/proc/
    svr/chan with ZERO TSan warnings.  clang-only by design: gcc's
    libtsan has no fiber support, so a gcc TSan build emits no fiber
    annotations (documented; not a gcc-buildable TSan-with-fibers
    configuration).  Requested by the PG-integration team and delivered.

Compiled to nothing in a non-sanitized build (0 sanitizer references,
verified: `nm libxtc.a | grep __tsan_` is empty).

**CI:** the shared ASan job runs with `detect_stack_use_after_return=1`
on every commit.

## __notify_links_and_monitors DOWN-send vs proc-teardown race (RESOLVED)

**Status:** RESOLVED (v1.13.0) by a teardown refcount on the proc struct.
Surfaced by the fiber-switch annotations under
`detect_stack_use_after_return=1` (which shifts scheduling enough to
widen the window): when a proc exited, `__notify_links_and_monitors`
sent a DOWN to each monitoring proc via `xtc_send`; a monitor proc
concurrently torn down on another thread could be freed between
`__resolve` returning its pointer and `__mbox_deliver_locked` touching
its mailbox -- a heap-use-after-free.  This was the SAME root cause as
the blocking-pool wake UAF and (suspected) the macOS sqlxtc MT-load
flake: `__resolve` handed out a `struct xtc_proc *` after releasing the
table lock, with no lifetime guarantee.

**Fix:** an atomic `refs` on `struct xtc_proc`.  `__table_lookup` takes a
reference WHILE HOLDING the owning table lock -- atomic with the detach
in the teardown path -- so a resolver either pins a live proc or sees
NULL, never a freed pointer.  The owner (spawn) holds one ref; teardown
detaches from the table then drops the owner ref, and the struct's
mailbox-drain / lock-destroy / free happen in `__proc_free` only when the
last ref (owner + any in-flight resolver) is released.  Every `__resolve`
caller (`xtc_send`, `xtc_exit_pid`, `xtc_proc_wake`, the deferred-delivery
callback, link/monitor push, `xtc_proc_mailbox_stats`) releases its ref.
CI now runs the ASan job with `detect_stack_use_after_return=1`;
validated by 5 clean full-`make-check` runs under ASan+SUAR (0 UAF, 0
leaks).  A DST test (test_sim_proc_teardown) models the resolve-vs-exit
race deterministically.

## svr.c branch coverage

**Status:** improved this round with NULL/invalid-argument guard tests
(test/coverage/test_fault_inject.c `/svr/null_guards`), which exercise
the early-return XTC_E_INVAL edges across xtc_svr_start/stop/join/reply/
call/cast that the happy-path server tests skipped, PLUS the reply-path
OOM edge (`/svr/reply_oom`): a new `svr.reply.oom` injection point at
the top of xtc_svr_reply forces the non-empty-reply allocation to fail,
covering the XTC_E_NOMEM return on BOTH reply branches (the synchronous
slot path and the in-proc reply_pid tag+payload path) -- ASan-clean, no
leak on the failure path.

**Targets remaining:** the deeper call-after-stop timing edge (a call
that races xtc_svr_stop) still needs a scheduler-ordering harness
rather than a plain injection point; it is error handling, not mainline
behavior.

## io_common.c coverage

**Status:** improved this round.  The four `io.init.*` fault-injection
points (calloc/pipe/fcntl/backend fail) were already tested; added
`/io/null_guards` (xtc_io_init/fini/wakeup reject NULL with
XTC_E_INVAL) and `/io/wakeup_roundtrip` (the live xtc_io_wakeup post +
coalesced second post) in test/coverage/test_fault_inject.c.  The
remaining uncovered branches are backend-specific cleanup edges in
`xtc_io_fini` and the ENOMEM/EAGAIN corners only reachable on a
particular backend; a per-backend fault-injection sweep is the way to
close them further.

## RESOLVED: macOS/arm64 xtc_dump() SIGBUS when called from a live fiber

**Status:** RESOLVED (fiber-stack-aware backtrace walker, `8034f93`;
fallback hardened so it can never reach the unbounded system
`backtrace()` from a fiber).

`xtc_dump()` captures a C backtrace of the calling thread.  On
macOS/arm64, when called from inside a running fiber (a live `xtc_proc`
body, not the top-of-thread panic/abort path), the system `backtrace()`
walks the frame-pointer chain of the small guard-paged fiber stack and
could run past the stack top into unmapped memory, raising SIGBUS --
intermittently (it depended on what lay just past the fiber stack and
whether that address was mapped), which is why it surfaced only
occasionally in CI's `test_dump/basic`.

**Fix:** `src/os/os_backtrace.c` now uses a fiber-stack-aware frame
walker on Apple targets instead of the system `backtrace()`.  It
discovers the active stack's VM region at call time from its own SP
(`mach_vm_region` -- a query of the task's VM map, which cannot itself
fault) and walks the FP chain manually, stopping the instant the next
frame record would leave the mapped region, is misaligned, or does not
ascend -- so an over-walk past a guard-paged fiber stack top can never
touch an unmapped page.  No coroutine-layer coupling: the bound is
derived from the running SP, so it works whether the caller is on a
fiber mmap or an OS-thread stack.  If the region cannot be resolved (a
rare `mach_vm_region` failure), the walker returns NO frames rather
than falling back to the unbounded system `backtrace()` -- the dump
then prints "backtrace unavailable", which is strictly better than a
SIGBUS.  The symbolization step (`backtrace_symbols_fd`) only resolves
the already-captured, in-bounds return addresses (a dladdr-style
lookup, not a stack walk), so it does not fault.

Other platforms were never affected: Linux uses the EH-ABI unwinder
(`_Unwind_Backtrace`), which terminates cleanly on a fiber stack.
`test_dump/basic` exercises the from-a-fiber path (its `dump_driver`
runs as an `xtc_proc` and calls `xtc_dump`), so the macOS CI runner
covers the fixed path per commit.

## AIX: not a supported target (off the roadmap)

**Status:** UNSUPPORTED / UNMAINTAINED.  An AIX/ppc64 OS-layer port
(os_thread/os_mutex/os_tls + an io_aix.c pollset backend + POSIX AIO
offload) exists in-tree and compiles, but AIX is deliberately NOT a
supported platform: it is never built or run in CI, has no runtime
verification, and is off the roadmap.  AIX is IBM-proprietary
(ppc64-only; PostgreSQL itself dropped AIX in v16), the install media
is licensed, and emulating it under QEMU/TCG is impractical for a
reliable CI gate.  The in-tree port is left in place (it is harmless
and compiles cleanly) but carries no support commitment -- treat any
AIX behavior as unverified.  Do not file AIX as a gap; it is a
decision, not a TODO.

## RESOLVED: macOS now in CI

The `macos` GitHub Actions job (macos-latest, Apple Silicon) builds and
runs the full C munit suite every commit -- kqueue backend, fcontext
substrate (the runner is arm64), GCD dispatch semaphores.  Standing it
up fixed six real portability bugs (Darwin feature macro, rwlock
storage size, unnamed semaphores, _SC_NPROCESSORS_ONLN, hardcoded -lrt,
lrlock slot reclamation teardown order).

## Apple Silicon (macOS arm64): now defaults to the fcontext substrate (macOS x86-64 still ucontext)

**Status:** RESOLVED for Apple Silicon as of 1.23.x -- macOS/arm64 now
defaults to the hand-written fcontext coroutine substrate, closing the
per-switch performance gap.  macOS *x86-64* still uses ucontext (there
is no Mach-O x86-64 fcontext assembly), and involuntary preemption
remains Linux-only everywhere on macOS (see below).

`src/os/asm/fctx_aarch64_aapcs_macho.S` provides the AAPCS64
make/jump_fcontext in the Mach-O assembler dialect (leading-underscore
symbols, `.p2align`, no ELF-only directives), byte-identical in register
discipline to the ELF variant.  `src/evt/coro_fctx.c` and
`src/evt/coro_uctx.c` select it as the default on `__APPLE__ &&
__aarch64__` (equivalent to `-DXTC_CORO_FORCE_FCTX`); build with
`-DXTC_CORO_FORCE_UCONTEXT` to fall back to `swapcontext`.  This removes
the per-switch `sigprocmask` syscall (measured on Apple M-series:
~34 us/task-switch on ucontext under `bench_million_tasks.c` at 1M
fibers -> ~23 us there, with a larger per-switch win masked by memory
pressure at that scale; a 2-fiber micro-bench shows the true delta).
The fcontext path on macOS declines involuntary preemption, so it falls
back to Phase-1 cooperative preemption there.

Involuntary preemption (`src/ptc/preempt.c`, Phase 2) is STILL
Linux-only: it needs a per-thread `SIGVTALRM`-class timer
(`timer_create`/`CLOCK_THREAD_CPUTIME_ID`), which macOS does not offer
(`ITIMER_VIRTUAL` is process-wide, not per-thread).  On macOS,
`xtc_preempt` degrades to cooperative-only: a fiber that never calls a
yield point will not be involuntarily interrupted.  See
`man/man3/xtc_preempt.3` for the per-platform statement.

**Remaining:** a macOS x86-64 Mach-O fcontext variant (low priority --
Apple has moved to arm64), and a GCD dispatch-timer or kqueue
`EVFILT_TIMER` per-worker tick to give Phase-2 preemption a real signal
source on macOS (tracked in PLAN.md).  Neither changes correctness.

## sqlxtc multi-thread load test flakes on the macOS CI runner

**Status:** KNOWN FLAKE (transient, re-run passes).  The
`sqlxtc multi-thread load` CI step (`test/sqlxtc/test_sqlxtc_mt.sh` ->
`test_sqlxtc_concurrent.py`, N clients * M queries against a shared
server on a plain `CREATE TABLE`) intermittently fails on the macOS
runner with all clients timing out and `server CRASHED under multi-loop
load (cores=3)`.  Observed once on 5d78c00 and passed on re-run with no
code change; the 5 preceding commits' macOS jobs were green.

The failing path is the VDBE/connection handling under concurrent load
(the test table is NOT xstore-backed, so it never reaches the vexec
fast path) -- so it is independent of the vexec/Track-B work.  Likely
the same multi-loop cross-thread timing sensitivity seen elsewhere on
the macOS/kqueue runner.  Treat a lone macOS MT-load failure as flaky:
re-run the job (`gh run rerun <id> --failed`) and judge by the other 12
jobs.  A persistent failure across re-runs would indicate a real
concurrency regression and must be chased.

## `pbt_proc::send_recv_roundtrip` and `pbt_proc::fifo_order` flake under `make check`

**Status:** RESOLVED in M11.5b.  The proc registry's `__lt[]` table was
leaking entries on `xtc_loop_fini`; consecutive PBT loops were aliasing
stale entries.  Fix: added `__xtc_proc_loop_unregister(loop)` called from
`xtc_loop_fini`.  Both properties are re-enabled.

## xtc_cfg: feature status (was "missing features")

**Status:** All of it DONE, including per-session scoping -- which this
entry previously declared "out of scope for the runtime."  That is no
longer true and the old text is corrected here rather than left to
mislead.

- Configuration-file parsing (postgresql.conf reader): DONE --
  `xtc_cfg_load_file()` reads `name = value` lines (comments, quotes,
  per-kind parsing, bounds/validators), skipping unknown/bad lines.  As
  of `d18481b` an integer value is parsed WIDE and then range-checked
  against the target C type, so `4294967297` for an `XTC_CFG_INT` knob is
  rejected as invalid rather than truncated to 1.
- SIGHUP-driven reload: DONE as a mechanism -- `xtc_cfg_reload()`
  re-reads the last loaded file.  The app wires SIGHUP to it from the
  event loop (the function is not async-signal-safe, by documentation).
- Hot-path read handles: DONE -- `xtc_cfg_ref()` resolves a name to an
  opaque, pointer-stable `xtc_cfg_ref_t` once; `xtc_cfg_ref_get_*` then
  read with no name lookup and no scan, still observing live
  `xtc_cfg_set_*` updates.  A registry entry is never relocated, so the
  handle can be cached for the process lifetime like a compiled-in
  pointer.
- Per-session / per-database scoping, the transactional override stack,
  and source-precedence tracking: **DONE** (`47443de`, hardened in
  `d18481b`), not out of scope.  `xtc_cfg_session_create/_destroy/_bind/
  _current` manage a session; `_push`/`_commit`/`_abort` give the
  nestable level stack that backs `SET LOCAL`, `SET` inside a
  rolled-back transaction, function-local `SET`, and subtransactions;
  `xtc_cfg_ssn_set_*` set a per-session override carrying a source rank
  (`XTC_CFG_SRC_DEFAULT`..`_OVERRIDE`) that a lower-ranked source cannot
  displace; `_source` reports the winner and `_reset` drops the current
  level's override.  The binding is per-FIBER (it rides a yield and a
  work-stealing migration), and unregistering a variable a live session
  still overrides is safe in either order because entry storage is
  refcounted.  Unscoped `xtc_cfg_get_*` resolve through the bound
  session when there is one and fall straight through to the global value
  when there is not, so bare-name reads work as in PostgreSQL.  See
  `xtc_cfg(3)`.

Nothing in `xtc_cfg` is known missing today.  If something is wanted, it
is a new feature request, not an unfinished one.

## xtc_slab_pressure_stop API incomplete

**Status:** DONE.

Resolved: `xtc_slab_pressure_listen_ex()` returns an opaque
`xtc_slab_pressure_t` handle and `xtc_slab_pressure_stop(handle)` joins
the listener thread, closes its fds, and frees it.  Plain
`xtc_slab_pressure_listen()` delegates to `_ex` and discards the handle
(unchanged fire-and-forget behaviour).

## epoll backend: rare lost blocking-I/O-completion wakeup under heavy churn

**Status:** RESOLVED (pending continued monitoring).  The primary causes
were fixed earlier (see (A)/(A-residual)/(B) below); the last remaining
epoll-only residual in the buffer-manager stress test appears CLOSED by
the v1.8.0 cross-thread prepare/park wake fix.

**The closing fix (v1.8.0):** the residual was the same lost-wake class
as the PostgreSQL carrier's cross-thread fd/latch wake miss -- a
cross-thread wake (here, the blocking pool completing an offloaded fsync
and waking the parked evictor) arriving while the target task was still
RUNNING, between arming its waker and the loop transitioning it to
PARKED on yield, was DROPPED by the XTC_INB_WAKE drain (which only
enqueued PARKED tasks).  The fix latches task->wake_pending when the
task is not yet PARKED and the RUNNING->PARKED transition consumes it
and re-schedules instead of parking (see src/evt/loop.c).

**Evidence:** test_bufmgr_mt, which historically hung ~3-7% of runs on
epoll, now passes 130/130 consecutive runs on the epoll backend with
zero hangs, and the reproducer test/concurrency/repro_blocking_epoll.c
(which hung 8/8 at its worst) passes 10/10.  test_bufmgr_mt is no longer
gated off epoll: the project runs it on both backends.  Note that no CI
job runs it on epoll today: the epoll run of the examples lived on
Codeberg's Forgejo Actions, which Codeberg disabled for this repository
on 2026-10-30, and the GitHub examples job builds with io_uring.  The
library's own epoll coverage is per-commit on GitHub (four jobs
configure `--with-io-backend=epoll`); this example's epoll runs are by
hand.  Kept in this document (rather than deleted) so the
long investigation and the several rejected approaches below stay on
record; if any epoll wake-miss recurs, this is the history to read
first.

<details><summary>Historical investigation (the fixes that led here)</summary>

### (A) FIXED -- xtc_yield / xtc_await did not preserve __current_proc

The primary lost-wakeup was not in the epoll backend at all.  It was a
fiber-context bug: the per-thread "current proc" pointer
(`__current_proc`, an L3 process-layer TLS) was not preserved across a
yield.  When a proc calls `xtc_yield()` (or `xtc_await`) the scheduler
runs OTHER procs in between -- each setting `__current_proc` to itself --
and on resume the public yield primitives did NOT restore it.  Internal
parks (`xtc_proc_wait_fd`, `xtc_proc_sleep`, `xtc_recv`, the amutex)
each restored it by hand, but a plain `xtc_yield()` did not.  A proc
that yielded therefore resumed running as whatever proc ran last; its
next `xtc_blocking_run` -> `wait_fd` then registered the completion fd
under the WRONG task and parked the WRONG task, so the real proc never
woke.

Minimal reproducer: ONE loop, TWO procs, three `xtc_blocking_run` calls
each -- hangs 10/10 on epoll (a trace showed proc P1, after its
worker's bare `xtc_yield()`, registering its pipe fd under proc P2's
task tag and "P2" parking twice without waking).  io_uring masked it:
its completion path re-samples readiness, so the misattributed park
self-healed; epoll's `epoll_wait(-1)` blocked forever.

Fix: preserve the process context across every coro yield via a hook
(`__xtc_fiber_ctx_save` / `__xtc_fiber_ctx_restore`, installed by
`xtc_proc_spawn`, no-op when no process layer is in use, so the L2 coro
layer keeps no hard dependency on L3).  Applied to `xtc_yield` and
`xtc_await` in all three coro substrates (fctx, ucontext, Win32 fiber).
Verified: the pure reproducer goes 0 -> 20/20 on epoll (and the
N-loop/N-proc one 0 -> 20/20); io_uring `make check` + ASan + UBSan +
epoll `make check` all clean; io_uring `bufmgr_mt` 50/50.

### (A-residual) FIXED -- epoll-only hang in test_bufmgr_mt was a pin underflow

After the (A) fix, `test_bufmgr_mt` still hung about 3-7% on the epoll
backend (io_uring far less, and confounded by host load).  The earlier
read of this as a benign "thrash livelock" was WRONG: it was a real
pin-accounting bug in the example's from-scratch buffer manager
(examples/06_sqlxtc/bufmgr.c), traced to ground with armed abort probes
+ post-mortem cores and now fixed at root.

Root cause (swip mode only): a fixer can hold a STALE swip word `w`
pointing at a frame that has since been evicted, freed, and recycled by
the demand-load path for a DIFFERENT slot.  The fixer does
`try_pin(sw_frame(w))` and transiently bumps that recycled frame's pin
(it fails its slot recheck a moment later and unpins -- net zero).  But
the demand-load path claimed the frame with an UNCONDITIONAL
`store(pin, 1)`, which clobbered the fixer's transient increment; the
fixer's matching `unpin` then drove pin to -1.  A frame wedged at
pin == -1 is indistinguishable from an eviction reservation, so every
later fixer spins `try_pin` on it forever -- the hang.  (epoll merely
lost the timing lottery more often; io_uring re-samples readiness and
mostly masked it.)

Fixes, all in bufmgr.c, verified epoll 80/80 + io_uring 30/30 + ASan
12/12 + UBSan 8/8 clean, with the btree/xstore (pid-mode) tests green:

  - The swip demand-load and swip alloc paths claim a recycled frame
    with a CAS loop (`claim_frame`: spin CAS pin 0 -> 1, yielding),
    NOT a blind store, so a fixer's transient stale pin is never
    clobbered.  Scoped to swip mode only: pid-mode (`bm_fix_pid`, the
    B-tree path) has no swip references, so no stale fixer exists; it
    keeps the plain store (a CAS-wait there would deadlock against a
    latch-coupling pin that cannot drain while the claimer spins).
  - Eviction releases a reservation with CAS(-1 -> 0), never a blind
    store, so it cannot clobber a concurrent loader's fresh pin; and it
    re-validates `state == BM_COOL` after reserving (a stale COOL read
    could otherwise reserve a frame already on the free list).
  - `free_push` sets `state = FREE` before clearing pin, closing the
    COOL+pin==0 window an eviction sweep could otherwise reserve in.

Two general robustness improvements landed alongside (they reduce churn
and were part of the original investigation, kept because they are
correct on their own): `bm_fix` yields on a contended `try_pin` retry
so the loop regains control, and a CLOCK second-chance reference bit on
frames spares a recently touched COOL page one eviction sweep.

test_bufmgr_mt is no longer gated: it runs on both backends, io_uring in
CI and epoll by hand (see the status above for why CI no longer carries
the epoll run of the examples).

### (B) FIXED -- buffer-manager load/publish pin-ordering race

While chasing the epoll hang, a genuine buffer-manager race was found
and fixed (examples/06_sqlxtc/bufmgr.c).  In bm_fix's demand-load path
the frame was published as BM_COOL and only THEN pinned
(`state = COOL; pin = 1`).  In that window a concurrent evict_one --
which acts on COOL frames -- could win `try_reserve` (CAS pin 0 -> -1),
and the load's unconditional `pin = 1` store then clobbered the
reservation, leaving the frame both published (in use) and pushed back
onto the free list: a double-owned frame that corrupts the free list
(`free_n` seen at 762 for a 32-frame pool) and livelocks get_free_frame.
Fix: pin the frame BEFORE it is ever visible as COOL/HOT (own it from
get_free_frame on), so eviction's try_reserve always fails on it.  Same
reorder applied to bm_fix_pid.  Verified: io_uring make check + ASan +
UBSan clean, bufmgr_mt 12/12.  This race is normally hidden when the
offloaded load completes fast; it surfaces when completion is slow.

The buffer-manager multi-threaded stress test (`examples/06_sqlxtc`,
`test_bufmgr_mt`) hangs intermittently when libxtc is built with the
epoll I/O backend (`--with-io-backend=epoll`); the same test passes
reliably under io_uring (130+ runs).  It was therefore run only on the
io_uring CI (GitHub) and skipped on the epoll CI, whose container's
seccomp profile blocked io_uring.

Diagnosis (post-mortem core, non-instrumented timing):

  - All executor loop threads are idle in `epoll_wait`, the blocking
    thread-pool workers are idle on their condvar (so every submitted
    disk I/O has COMPLETED and its wakeup byte was written), free
    frames are available (`free_n == 8`), and there are zero data
    mismatches -- yet `xtc_exec_run` never returns because one worker
    proc (`g_workers_done == N_WORKERS - 1`) never finishes.

  - The stuck worker is the buffer-manager EVICTOR: it reserved a
    frame for eviction (`pin == -1`), parked in `xtc_proc_wait_fd` on
    the offloaded flush write, and its completion wakeup was lost, so
    the frame stays `EVICTING` forever.  The loss is rare (~1 in many
    thousands of `xtc_blocking_run` calls) and timing-dependent, which
    is why the heavy-churn stress test triggers it while the lighter
    loop tests (test-vfs-loop, test-xstore, ...) do not.

  - io_uring masks it: its completion path samples current readiness
    rather than blocking indefinitely on a level/edge fd transition,
    so a missed edge self-heals; epoll's `epoll_wait(timeout = -1)`
    blocks forever.

The lost wakeup is in `xtc_proc_wait_fd`'s epoll arm/park/dispatch
path, hit through `xtc_blocking_run`.  A later session built the
minimal isolated reproducer this asked for -- N procs issuing
concurrent `xtc_blocking_run` on an N-loop epoll executor, no buffer
manager (test/concurrency/repro_blocking_epoll.c) -- and it hangs 8/8,
so the bug is purely in the library primitive.  Findings:

  - **It is NOT fd reuse.**  A persistent per-proc wakeup pipe (never
    reused across procs while a registration is live) still hangs, and
    a bounded 50ms re-poll of every loop does not recover the parked
    proc.  Ground truth from a core: stuck procs are PARKED on fds
    that are READABLE (the wake byte was written) yet are NOT in any
    epoll instance -- the fd was unregistered while the proc was still
    parked on it.  The only `del_fd` that can do this is dispatch's
    `del_fd(t->park_fd)`.

  - **Approaches tried, and why each was rejected (none shipped):**

    1. *Cross-thread waker* (pool wakes the proc via xtc_waker_wake):
       fixes the hang but ASan reports a heap-use-after-free -- the
       proc can return from xtc_blocking_run and exit the instant its
       result is read, racing a wake that holds its task pointer.
       NOTE (v1.13.0): this is the SAME root cause as the now-fixed
       resolve-then-deliver UAF (see "proc-teardown race RESOLVED"
       above).  The proc-teardown refcount makes it safe for a peer to
       hold a proc reference across the wake; revisiting this approach
       with the refcount taken around the pool wake is the likely clean
       fix for the lost-wakeup, and should be tried in the dedicated
       session.

    2. *Timer-poll* (proc polls a done flag via xtc_proc_sleep):
       memory-safe and fixes the pure reproducer, but its added
       latency makes test_bufmgr_mt deadlock on BOTH backends (it
       slows completion enough to provoke buffer-manager frame
       exhaustion), i.e. it REGRESSES io_uring, which passes today.

    3. *Persistent per-proc wakeup pipe*: still hangs (ruling out fd
       reuse, as above).

    4. *Remove del_fd from dispatch* (rely on the parker's cleanup +
       run-before-poll): made the reproducer hang 12/12 -- the
       still-readable fd is mishandled, so the dispatch del_fd is
       load-bearing in a way not yet understood.

    5. *Event carries the fired fd* (epoll stores the fd in
       `data.u64`, a per-loop fd->tag map recovers the registrant, and
       dispatch dels exactly `ev->fd` -- the fd that actually fired --
       instead of a possibly-stale `t->park_fd`): implemented across
       all backends, verified to NOT regress io_uring (make check +
       reproducer + bufmgr_mt all green), but the epoll reproducer
       still hangs 15/15.  So the wrong-fd-del was not the root cause;
       reverted rather than ship inert complexity (a per-loop map).

    6. *Non-blocking completion read + re-wait* (set the pipe read end
       O_NONBLOCK and loop wait_fd until the byte is actually read, so
       a wakeup with no byte yet cannot block the loop thread in
       read()): contained to blocking.c, but the epoll reproducer
       still hangs 15/15.  Reverted.

Sharper diagnosis (instrumented, this is where it stands):

  - A parked proc resumes from its wait_fd `xtc_yield()` with
    `wake_revents == 0` AND `park_fd` still set -- i.e. it was
    re-scheduled WITHOUT the fd dispatcher running (dispatch sets
    wake_revents and clears park_fd before waking).  Such "spurious"
    resumes are not rare: tens of thousands per run.  The committed
    blocking_run then does a blocking read() on the not-yet-readable
    pipe, wedging the loop thread so it stops polling -- a plausible
    cascade into the hang -- but making that read non-blocking
    (approach 6) did not fix it, so the spurious resume is not the
    whole story.

  - The spurious resumes are NOT cross-thread: an instrumented
    `__xtc_inbox_push` counted ZERO `XTC_INB_WAKE` pushes for the
    whole run, so no `xtc_waker_wake` cross-thread path fired.  The
    only same-thread enqueue of a PARKED proc is the fd dispatcher,
    which clears park_fd and sets wake_revents -- so a resume with
    neither updated is self-contradictory under the current model and
    indicates the park/dispatch bookkeeping is desynchronised from the
    actual scheduler wakeup in a way the probes perturb rather than
    pin.  Per-fd counters also show stuck fds with `del == reg` and
    `deliv == 0/1` (the fd is unregistered, by the parker's own
    cleanup on a spurious resume, before epoll ever delivers its
    event), consistent with the "readable but not in any epoll"
    post-mortem above.

The bug needs a dedicated redesign rather than a point fix -- most
likely a per-proc wakeup eventfd registered ONCE at spawn with
EPOLLONESHOT re-arm (no per-wait registration churn, memory-safe, and
no cross-thread proc reference), or moving blocking-completion off the
fd-park mechanism entirely.  Until then test_bufmgr_mt runs only on the
io_uring CI and is skipped on the epoll CI, and xtc_blocking_run keeps
its committed pipe + wait_fd path (fast on io_uring).  The reproducer
and this write-up set up that focused effort.

### FIXED -- test_server_storage flaky hang (lost cross-thread wakeup)

`examples/06_sqlxtc/test_server_storage` hangs intermittently (~1 in 8
locally, io_uring backend) in the connection-per-proc + storage
workload.  A SIGABRT core of a hung run shows the scheduler loops
blocked in `io_uring_wait_cqes` while two blocking-pool workers sit in
`fdatasync` -- the WAL group-commit writer (wal.c `flush_io_fn`) and the
double-write buffer (bufmgr.c `dw_io_fn`).  The signature is a lost
cross-thread completion wakeup: a fiber offloaded an fsync via
`xtc_blocking_run`, the worker is (or just finished) running it, but the
loop never observes the completion and idle-waits forever.

Present at the shipped state (e36a68d), so it is NOT caused by the
xtc_aio page-I/O wiring; that work (do_io / bm_sync on xtc_aio) is
orthogonal.  It was surfaced while attempting to convert the WAL writer
and double-write buffer onto xtc_aio: that conversion must wait until
this lost-wakeup is understood, since adding more concurrent
completion traffic to the same hot path would only worsen it.

Likely the same lost-wakeup class as the (A) investigation; needs a
dedicated session with a clean core walk of the parked fiber's waker
state and the blocking-pool -> loop wake path.  Until then it is a
known flake on the io_uring examples CI.

FIXED (commit after b7a6558): the root cause was a cross-thread io_uring
submission.  xtc_proc_wait_fd -- which xtc_blocking_run parks on --
registered its wait fd on self->task->loop->io (the proc's HOME loop),
but under the multi-loop executor a proc runs stolen on another loop, so
the POLL_ADD went to a ring this thread does not own and was silently
dropped.  Fixed by registering/timing/cleaning up on __xtc_current_loop
(the running loop).  test_server_storage 30/30; the WAL/double-write
xtc_aio conversion is now unblocked.

</details>

## RESOLVED: macOS build break: sigev_notify_kqueue (io_kqueue.c)

**Status:** FIXED.  A 2026-06 macOS SDK image dropped the BSD
`struct sigevent` member `sigev_notify_kqueue`, so the native-file-AIO
path added in ce0cacc failed to compile on macOS with "no member named
'sigev_notify_kqueue'".  The `#if` guard
(`defined(EVFILT_AIO) && defined(SIGEV_KEVENT)`) passed, but the member
was absent under the current SDK.

**Fix:** the native kqueue file-AIO path is now restricted to the
platforms that actually provide the member AND honor SIGEV_KEVENT
completion for regular files -- FreeBSD and DragonFly
(`#if ... && (defined(__FreeBSD__) || defined(__DragonFly__))` in
src/io/io_kqueue.c).  macOS is deliberately excluded and falls through
to the blocking-pool offload (the XTC_E_NOSYS path), which is correct
and never blocks the loop -- Darwin's POSIX AIO does not reliably
support SIGEV_KEVENT completion on regular files anyway.  The macOS CI
job (macos-latest, Apple Silicon) builds and runs the full C suite
green on every commit.

## RESOLVED: pbt-hegel CI job failed on ubuntu-24.04 with no output

**Status:** RESOLVED (2.0); the job is a merge gate again (no longer
`continue-on-error`).

The job once exited 2 printing nothing, which could not be reproduced
locally.  The cause was the job itself: `out=$(make ...)` under `set -e`
aborted the step before the captured output was printed.  Once the step
captured the status explicitly and always printed, the last failing runs
(2026-09-15) showed a real property failure (`[PBT] alloc/hook_balanced
FAIL`), fixed that day by a1c57151 (the allocator hook vtable is copied
and all six callbacks are required).  From then to 2026-10-26 the job
passed 54 of 54 GitHub runs (one more was cancelled together with its
whole run), all 36 properties across 17 suites, so `continue-on-error`
was removed: a property failure blocks a merge again.

